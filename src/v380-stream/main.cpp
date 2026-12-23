// v380-stream: Production-grade local V380/NV Annex-B video extractor
// Outputs clean H.264 / H.265 Annex-B video to stdout; logs exclusively to stderr.
// Protocol foundation based on prsyahmi/v380 (MIT License) and open V380 LAN documentation.

#include "aes.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

volatile sig_atomic_t g_stop = 0;

void handleSignal(int /*sig*/) {
    g_stop = 1;
}

enum class LogLevel : int {
    Error = 0,
    Warn = 1,
    Info = 2,
    Debug = 3,
};

LogLevel g_logLevel = LogLevel::Info;

void logMsg(LogLevel level, const char* fmt, ...) {
    if (static_cast<int>(level) > static_cast<int>(g_logLevel)) {
        return;
    }
    const char* tag = "INFO";
    switch (level) {
        case LogLevel::Error: tag = "ERROR"; break;
        case LogLevel::Warn:  tag = "WARN";  break;
        case LogLevel::Info:  tag = "INFO";  break;
        case LogLevel::Debug: tag = "DEBUG"; break;
    }
    char ts[32] = {0};
    std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
    gmtime_r(&now, &tmBuf);
    std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmBuf);

    std::fprintf(stderr, "[%s] [%s] ", ts, tag);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

void secureWipe(void* ptr, size_t len) {
    volatile uint8_t* p = reinterpret_cast<volatile uint8_t*>(ptr);
    while (len--) {
        *p++ = 0;
    }
}

void secureWipeString(std::string& s) {
    if (!s.empty()) {
        secureWipe(&s[0], s.size());
        s.clear();
    }
}

struct Config {
    std::string host;
    uint16_t port = 8800;
    uint32_t deviceId = 0;
    std::string userFile;
    std::string passFile;
    uint32_t quality = 1; // 1 = HD, 0 = SD
    uint16_t requestFps = 20;
    int connectTimeoutSec = 5;
    int readTimeoutSec = 5;
    int backoffInitialSec = 1;
    int backoffMaxSec = 30;
    int maxRetries = 0; // 0 = infinite
    std::string mode = "continuous"; // continuous | on-demand
    std::string remux = "raw";       // raw | mpegts | rtsp
    std::string codec = "hevc";      // hevc | h264 (used when remux != raw)
    std::string rtspOut;             // required when remux == rtsp
    bool enableAudio = false;        // decode 0x16 IMA ADPCM 8kHz mono and mux AAC
};

int g_outFd = STDOUT_FILENO;
int g_audioFd = -1;
pid_t g_remuxPid = -1;

// Standard IMA ADPCM tables (for V380 legacy 0x16 8kHz mono audio blocks)
static const int kImaStepTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
    34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
    157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544,
    598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707,
    1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871,
    5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

static const int kImaIndexTable[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

// Decode one V380 0x16 IMA ADPCM block (4-byte header + nibbles) into s16le PCM
static void decodeImaAdpcmBlock(const uint8_t* block, size_t len, std::vector<int16_t>& outPcm) {
    outPcm.clear();
    if (len <= 4) return;
    int pred = static_cast<int16_t>(static_cast<uint16_t>(block[0]) | (static_cast<uint16_t>(block[1]) << 8));
    int idx = static_cast<int>(block[2]);
    if (idx < 0 || idx > 88) idx = 0;

    outPcm.reserve(1 + (len - 4) * 2);
    outPcm.push_back(static_cast<int16_t>(pred));

    for (size_t i = 4; i < len; i++) {
        uint8_t b = block[i];
        for (int nib = 0; nib < 2; nib++) {
            int code = nib ? ((b >> 4) & 0x0f) : (b & 0x0f);
            int step = kImaStepTable[idx];
            int diff = step >> 3;
            if (code & 4) diff += step;
            if (code & 2) diff += step >> 1;
            if (code & 1) diff += step >> 2;
            pred += (code & 8) ? -diff : diff;
            if (pred > 32767) pred = 32767;
            if (pred < -32768) pred = -32768;
            idx += kImaIndexTable[code];
            if (idx < 0) idx = 0;
            if (idx > 88) idx = 88;
            outPcm.push_back(static_cast<int16_t>(pred));
        }
    }
}

bool startRemuxChild(const Config& cfg) {
    if (cfg.remux == "raw") {
        g_outFd = STDOUT_FILENO;
        g_audioFd = -1;
        return true;
    }

    int pfd[2] = {-1, -1};
    if (::pipe(pfd) != 0) {
        logMsg(LogLevel::Error, "pipe() failed: %s", std::strerror(errno));
        return false;
    }

    int afd[2] = {-1, -1};
    if (cfg.enableAudio) {
        if (::pipe(afd) != 0) {
            logMsg(LogLevel::Error, "audio pipe() failed: %s", std::strerror(errno));
            ::close(pfd[0]);
            ::close(pfd[1]);
            return false;
        }
    }

    pid_t parentPid = ::getpid();
    pid_t pid = ::fork();
    if (pid < 0) {
        logMsg(LogLevel::Error, "fork() failed: %s", std::strerror(errno));
        ::close(pfd[0]);
        ::close(pfd[1]);
        if (cfg.enableAudio) {
            ::close(afd[0]);
            ::close(afd[1]);
        }
        return false;
    }

    if (pid == 0) {
        // Child: die automatically if parent exits or is SIGKILL'd
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parentPid) {
            ::_exit(1);
        }

        ::dup2(pfd[0], STDIN_FILENO);
        ::close(pfd[0]);
        ::close(pfd[1]);

        if (cfg.enableAudio) {
            if (afd[0] != 3) {
                ::dup2(afd[0], 3);
                ::close(afd[0]);
            }
            ::close(afd[1]);
        }

        std::string fpsStr = std::to_string(cfg.requestFps);
        std::vector<const char*> args;
        args.push_back("ffmpeg");
        args.push_back("-hide_banner");
        args.push_back("-loglevel");
        args.push_back("warning");
        args.push_back("-fflags");
        args.push_back("+genpts+nobuffer");
        args.push_back("-flags");
        args.push_back("low_delay");
        args.push_back("-f");
        args.push_back(cfg.codec.c_str());
        args.push_back("-r");
        args.push_back(fpsStr.c_str());
        args.push_back("-i");
        args.push_back("pipe:0");
        if (cfg.enableAudio) {
            args.push_back("-thread_queue_size");
            args.push_back("256");
            args.push_back("-f");
            args.push_back("s16le");
            args.push_back("-ar");
            args.push_back("8000");
            args.push_back("-ac");
            args.push_back("1");
            args.push_back("-i");
            args.push_back("pipe:3");
            args.push_back("-map");
            args.push_back("0:v:0");
            args.push_back("-map");
            args.push_back("1:a:0");
            args.push_back("-c:v");
            args.push_back("copy");
            args.push_back("-c:a");
            args.push_back("aac");
            args.push_back("-b:a");
            args.push_back("32k");
            args.push_back("-ar");
            args.push_back("8000");
            args.push_back("-ac");
            args.push_back("1");
        } else {
            args.push_back("-c:v");
            args.push_back("copy");
        }
        if (cfg.remux == "rtsp") {
            args.push_back("-f");
            args.push_back("rtsp");
            args.push_back("-rtsp_transport");
            args.push_back("tcp");
            args.push_back(cfg.rtspOut.c_str());
        } else {
            args.push_back("-f");
            args.push_back("mpegts");
            args.push_back("pipe:1");
        }
        args.push_back(nullptr);

        ::execvp("ffmpeg", const_cast<char* const*>(args.data()));
        std::fprintf(stderr, "execvp(ffmpeg) failed: %s\n", std::strerror(errno));
        ::_exit(127);
    }

    // Parent: close read ends and release STDOUT_FILENO so only ffmpeg owns go2rtc's stdout pipe
    ::close(pfd[0]);
    if (cfg.enableAudio) {
        ::close(afd[0]);
        // Non-blocking write on audio pipe prevents any dual-pipe deadlock during FFmpeg probe
        int aflags = ::fcntl(afd[1], F_GETFL, 0);
        if (aflags >= 0) {
            ::fcntl(afd[1], F_SETFL, aflags | O_NONBLOCK);
        }
        g_audioFd = afd[1];
    }
    int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        ::dup2(devnull, STDOUT_FILENO);
        ::close(devnull);
    }
    g_outFd = pfd[1];
    g_remuxPid = pid;
    logMsg(LogLevel::Info, "Started embedded FFmpeg remux child (pid=%d format=%s codec=%s audio=%s)",
           static_cast<int>(pid), cfg.remux.c_str(), cfg.codec.c_str(), cfg.enableAudio ? "aac" : "off");
    return true;
}

void stopRemuxChild() {
    if (g_audioFd >= 0) {
        ::close(g_audioFd);
        g_audioFd = -1;
    }
    if (g_remuxPid > 0) {
        if (g_outFd != STDOUT_FILENO && g_outFd >= 0) {
            ::close(g_outFd);
            g_outFd = -1;
        }
        ::kill(g_remuxPid, SIGTERM);
        for (int i = 0; i < 20; i++) {
            int status = 0;
            pid_t r = ::waitpid(g_remuxPid, &status, WNOHANG);
            if (r == g_remuxPid || r < 0) {
                g_remuxPid = -1;
                return;
            }
            ::usleep(100000);
        }
        ::kill(g_remuxPid, SIGKILL);
        ::waitpid(g_remuxPid, nullptr, 0);
        g_remuxPid = -1;
    }
}

#pragma pack(push, 1)
struct TLoginResp {
    int32_t command;
    int32_t loginResult;
    int32_t resultValue;
    uint8_t version;
    uint32_t authTicket;
    uint32_t session;
    uint8_t deviceType;
    uint8_t camType;
    uint16_t vendorId;
    uint16_t isDomainExists;
    char domain[32];
    int32_t recDevId;
    uint8_t nChannels;
    uint8_t nAudioPri;
    uint8_t nVideoPri;
    uint8_t nSpeaker;
    uint8_t nPtzPri;
    uint8_t nReversePri;
    uint8_t nPtzXPri;
    uint8_t nPtzXCount;
    char settings[32];
    uint16_t panoX;
    uint16_t panoY;
    uint16_t panoRad;
    uint32_t unknown1;
    uint8_t canUpdateDevice;
};

struct TStreamLogin401 {
    int32_t command;
    int32_t result;
    uint16_t fps;
    uint32_t width;
    uint32_t height;
};
#pragma pack(pop)

class TcpSocket {
public:
    TcpSocket() = default;
    ~TcpSocket() { close(); }

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    bool connect(const std::string& host, uint16_t port, int timeoutSec, bool noDelay = false) {
        close();

        struct addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        std::string portStr = std::to_string(port);
        struct addrinfo* res = nullptr;
        int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
        if (rc != 0 || !res) {
            logMsg(LogLevel::Error, "DNS/address resolution failed for %s:%u (%s)",
                   host.c_str(), port, gai_strerror(rc));
            return false;
        }

        int sock = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (sock < 0) {
            freeaddrinfo(res);
            logMsg(LogLevel::Error, "socket() failed: %s", std::strerror(errno));
            return false;
        }

        int flags = fcntl(sock, F_GETFL, 0);
        if (flags >= 0) {
            fcntl(sock, F_SETFL, flags | O_NONBLOCK);
        }

        int cr = ::connect(sock, res->ai_addr, res->ai_addrlen);
        freeaddrinfo(res);

        if (cr < 0 && errno != EINPROGRESS) {
            logMsg(LogLevel::Warn, "connect(%s:%u) failed immediately: %s",
                   host.c_str(), port, std::strerror(errno));
            ::close(sock);
            return false;
        }

        if (cr < 0) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
            while (!g_stop) {
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    logMsg(LogLevel::Warn, "connect(%s:%u) timed out after %ds", host.c_str(), port, timeoutSec);
                    ::close(sock);
                    return false;
                }
                int waitMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                if (waitMs > 250) waitMs = 250;

                struct pollfd pfd{};
                pfd.fd = sock;
                pfd.events = POLLOUT;
                int pr = ::poll(&pfd, 1, waitMs);
                if (pr > 0) {
                    int soErr = 0;
                    socklen_t len = sizeof(soErr);
                    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
                        logMsg(LogLevel::Warn, "connect(%s:%u) failed: %s",
                               host.c_str(), port, std::strerror(soErr ? soErr : errno));
                        ::close(sock);
                        return false;
                    }
                    break;
                } else if (pr < 0 && errno != EINTR) {
                    ::close(sock);
                    return false;
                }
            }
            if (g_stop) {
                ::close(sock);
                return false;
            }
        }

        int keepalive = 1;
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
        if (noDelay) {
            int one = 1;
            setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        }

        fd_ = sock;
        return true;
    }

    bool sendAll(const uint8_t* data, size_t len, int timeoutSec) {
        if (fd_ < 0) return false;
        size_t sent = 0;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);

        while (sent < len && !g_stop) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            int waitMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (waitMs > 250) waitMs = 250;

            struct pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLOUT;
            int pr = ::poll(&pfd, 1, waitMs);
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;

            ssize_t n = ::send(fd_, data + sent, len - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<size_t>(n);
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                continue;
            } else {
                return false;
            }
        }
        return sent == len;
    }

    ssize_t recvSome(uint8_t* dst, size_t maxLen, int timeoutSec) {
        if (fd_ < 0) return -1;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);

        while (!g_stop) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return -2; // timeout
            int waitMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (waitMs > 250) waitMs = 250;

            struct pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLIN;
            int pr = ::poll(&pfd, 1, waitMs);
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (pfd.revents & (POLLERR | POLLNVAL)) return -1;

            ssize_t n = ::recv(fd_, dst, maxLen, 0);
            if (n > 0) return n;
            if (n == 0) return 0; // EOF
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            return -1;
        }
        return -3; // interrupted by stop
    }

    bool recvExact(uint8_t* dst, size_t len, int timeoutSec) {
        size_t got = 0;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);

        while (got < len && !g_stop) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            int remSec = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(deadline - now).count()) + 1;
            ssize_t n = recvSome(dst + got, len - got, remSec);
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
        }
        return got == len;
    }

    // Non-blocking drain and liveness check (for persistent control channel)
    bool checkAliveAndDrain() {
        if (fd_ < 0) return false;
        struct pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 0);
        if (pr < 0) return errno == EINTR;
        if (pr == 0) return true;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
        if (pfd.revents & POLLIN) {
            uint8_t tmp[256];
            ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
            if (n == 0) return false;
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return false;
        }
        return true;
    }

    void close() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    bool isOpen() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

// Buffered TCP reader to avoid syscall-per-byte during 0x7f resync
class BufferedReader {
public:
    explicit BufferedReader(TcpSocket& sock, int timeoutSec)
        : sock_(sock), timeoutSec_(timeoutSec), buf_(65536) {}

    bool readByte(uint8_t& out) {
        if (pos_ >= end_) {
            if (!refill()) return false;
        }
        out = buf_[pos_++];
        return true;
    }

    bool readExact(uint8_t* dst, size_t len) {
        size_t copied = 0;
        while (copied < len) {
            if (pos_ < end_) {
                size_t avail = end_ - pos_;
                size_t take = std::min(avail, len - copied);
                std::memcpy(dst + copied, buf_.data() + pos_, take);
                pos_ += take;
                copied += take;
            } else {
                if (!refill()) return false;
            }
        }
        return true;
    }

private:
    bool refill() {
        pos_ = 0;
        end_ = 0;
        ssize_t n = sock_.recvSome(buf_.data(), buf_.size(), timeoutSec_);
        if (n <= 0) return false;
        end_ = static_cast<size_t>(n);
        return true;
    }

    TcpSocket& sock_;
    int timeoutSec_;
    std::vector<uint8_t> buf_;
    size_t pos_ = 0;
    size_t end_ = 0;
};

bool readSecretFile(const std::string& path, std::string& out) {
    std::ifstream f(path);
    if (!f) {
        logMsg(LogLevel::Error, "Failed to open secret file: %s", path.c_str());
        return false;
    }
    std::getline(f, out);
    while (!out.empty() && (out.back() == '\r' || out.back() == '\n')) {
        out.pop_back();
    }
    return true;
}

std::string generateRandomAlnum(size_t len) {
    static const char kSet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    constexpr size_t kSetLen = sizeof(kSet) - 1;
    std::string s(len, 'A');

    uint8_t rnd[64] = {0};
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t got = ::read(fd, rnd, std::min(len, sizeof(rnd)));
        ::close(fd);
        if (got == static_cast<ssize_t>(len)) {
            for (size_t i = 0; i < len; i++) {
                s[i] = kSet[rnd[i] % kSetLen];
            }
            secureWipe(rnd, sizeof(rnd));
            return s;
        }
    }
    // Fallback if /dev/urandom unavailable
    std::srand(static_cast<unsigned int>(std::time(nullptr) ^ ::getpid()));
    for (size_t i = 0; i < len; i++) {
        s[i] = kSet[std::rand() % kSetLen];
    }
    return s;
}

void encryptPassword48(uint8_t out64[64], const std::string& password) {
    static const char kStaticKey[17] = "macrovideo+*#!^@";
    std::string randomKey = generateRandomAlnum(16);

    uint8_t buf[48] = {0};
    std::memcpy(buf, password.data(), std::min<size_t>(password.size(), 48));

    AES_ctx ctx1{}, ctx2{};
    AES_init_ctx(&ctx1, reinterpret_cast<const uint8_t*>(kStaticKey));
    AES_init_ctx(&ctx2, reinterpret_cast<const uint8_t*>(randomKey.data()));
    for (int i = 0; i < 3; i++) {
        AES_ECB_encrypt(&ctx1, buf + i * 16);
        AES_ECB_encrypt(&ctx2, buf + i * 16);
    }

    std::memcpy(out64, randomKey.data(), 16);
    std::memcpy(out64 + 16, buf, 48);

    secureWipe(buf, sizeof(buf));
    secureWipe(&ctx1, sizeof(ctx1));
    secureWipe(&ctx2, sizeof(ctx2));
    secureWipeString(randomKey);
}

void decryptVideoV31(uint8_t* data, size_t len, uint32_t authTicket) {
    uint8_t key[16];
    key[0] = static_cast<uint8_t>(authTicket & 0xff);
    key[1] = static_cast<uint8_t>((authTicket >> 8) & 0xff);
    key[2] = static_cast<uint8_t>((authTicket >> 16) & 0xff);
    key[3] = static_cast<uint8_t>((authTicket >> 24) & 0xff);
    uint64_t k2 = 0x618123462c14795cULL;
    std::memcpy(key + 4, &k2, 8);
    uint32_t k3 = 0x82800df0U;
    std::memcpy(key + 12, &k3, 4);

    AES_ctx ctx{};
    AES_init_ctx(&ctx, key);
    for (size_t off = 0; off + 64 <= len; off += 80) {
        for (size_t b = 0; b < 64; b += 16) {
            AES_ECB_decrypt(&ctx, data + off + b);
        }
    }
    secureWipe(key, sizeof(key));
    secureWipe(&ctx, sizeof(ctx));
}

inline bool hasStartCodeAt(const uint8_t* p, size_t len) {
    if (len >= 4 && p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x00 && p[3] == 0x01) return true;
    if (len >= 3 && p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x01) return true;
    return false;
}

inline bool isVideoFrameType(uint8_t type, bool& isKeyFrame, bool& isHevcHint) {
    switch (type) {
        case 0x00: isKeyFrame = true;  isHevcHint = false; return true;
        case 0x01: isKeyFrame = false; isHevcHint = false; return true;
        case 0x34: isKeyFrame = true;  isHevcHint = true;  return true;
        case 0x35: isKeyFrame = false; isHevcHint = true;  return true;
        case 0x28: isKeyFrame = true;  isHevcHint = true;  return true;
        case 0x29: isKeyFrame = false; isHevcHint = true;  return true;
        default:   isKeyFrame = false; isHevcHint = false; return false;
    }
}

// Write all bytes to output fd (stdout or FFmpeg remux pipe); sets pipeBroken=true on EPIPE
bool writeStdoutAll(const uint8_t* data, size_t len, bool& pipeBroken) {
    pipeBroken = false;
    size_t written = 0;
    while (written < len && !g_stop) {
        ssize_t n = ::write(g_outFd, data + written, len - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            if (errno == EPIPE) {
                pipeBroken = true;
            } else {
                logMsg(LogLevel::Warn, "output write error: %s", std::strerror(errno));
            }
            return false;
        }
    }
    return written == len;
}

enum class SessionResult {
    GracefulStop,
    ConsumerClosed,
    AuthFailedPermanent,
    TransientError,
};

bool authenticate(const Config& cfg, TLoginResp& outResp, bool& authRejected) {
    authRejected = false;
    std::string username;
    std::string password;
    if (!readSecretFile(cfg.userFile, username) || !readSecretFile(cfg.passFile, password)) {
        secureWipeString(username);
        secureWipeString(password);
        return false;
    }

    auto tryMode = [&](bool mode520) -> bool {
        TcpSocket sock;
        if (!sock.connect(cfg.host, cfg.port, cfg.connectTimeoutSec)) {
            return false;
        }

        uint8_t pw64[64] = {0};
        encryptPassword48(pw64, password);

        std::vector<uint8_t> req(mode520 ? 520 : 256, 0);
        int32_t cmd = 1167;
        uint32_t u1 = mode520 ? 120 : 1022;
        uint8_t u2 = mode520 ? 0x1f : 2;
        uint32_t u3 = 1;
        std::memcpy(req.data() + 0, &cmd, 4);
        std::memcpy(req.data() + 4, &u1, 4);
        std::memcpy(req.data() + 8, &u2, 1);
        std::memcpy(req.data() + 9, &u3, 4);
        std::memcpy(req.data() + 13, &cfg.deviceId, 4);
        std::memcpy(req.data() + 49, username.data(), std::min<size_t>(username.size(), 31));
        std::memcpy(req.data() + 81, pw64, mode520 ? 64 : 32);

        secureWipe(pw64, sizeof(pw64));

        if (!sock.sendAll(req.data(), req.size(), cfg.connectTimeoutSec)) {
            logMsg(LogLevel::Warn, "Failed to send auth request (%s)", mode520 ? "520B" : "256B");
            return false;
        }

        uint8_t rbuf[256] = {0};
        ssize_t r = sock.recvSome(rbuf, sizeof(rbuf), cfg.readTimeoutSec);
        sock.close();
        if (r < static_cast<ssize_t>(sizeof(TLoginResp))) {
            logMsg(LogLevel::Warn, "Short or failed auth response (%zd bytes)", r);
            return false;
        }

        std::memcpy(&outResp, rbuf, sizeof(TLoginResp));
        if (outResp.command == 1168 && outResp.loginResult == 1001) {
            logMsg(LogLevel::Info, "Authenticated (%s) device=%u version=%u channels=%u",
                   mode520 ? "520B" : "256B", cfg.deviceId, outResp.version, outResp.nChannels);
            return true;
        }
        if (outResp.command == 1168) {
            if (outResp.loginResult == 1011) {
                logMsg(LogLevel::Error, "Authentication rejected: invalid username (1011)");
                authRejected = true;
            } else if (outResp.loginResult == 1012) {
                logMsg(LogLevel::Error, "Authentication rejected: invalid password (1012)");
                authRejected = true;
            } else if (outResp.loginResult == 1018) {
                logMsg(LogLevel::Error, "Authentication rejected: invalid device ID (1018)");
                authRejected = true;
            } else {
                logMsg(LogLevel::Warn, "Authentication returned loginResult=%d", outResp.loginResult);
            }
        }
        return false;
    };

    bool ok = tryMode(true);
    if (!ok && !authRejected && !g_stop) {
        ok = tryMode(false);
    }

    secureWipeString(username);
    secureWipeString(password);
    return ok;
}

SessionResult runStreamSession(const Config& cfg, bool& hadHealthyVideo) {
    hadHealthyVideo = false;
    TLoginResp authResp{};
    bool authRejected = false;
    if (!authenticate(cfg, authResp, authRejected)) {
        if (g_stop) return SessionResult::GracefulStop;
        return authRejected ? SessionResult::AuthFailedPermanent : SessionResult::TransientError;
    }

    // Persistent prelogin/control channel (cmd 377 / 477 + 0xbc heartbeat)
    TcpSocket ctrlSock;
    bool ctrlActive = false;
    if (ctrlSock.connect(cfg.host, cfg.port, cfg.connectTimeoutSec)) {
        uint8_t cbuf[256] = {0};
        int32_t c377 = 377;
        std::memcpy(cbuf + 0, &c377, 4);
        std::memcpy(cbuf + 4, &cfg.deviceId, 4);
        std::memcpy(cbuf + 8, &authResp.authTicket, 4);
        if (ctrlSock.sendAll(cbuf, sizeof(cbuf), cfg.connectTimeoutSec)) {
            uint8_t cr[16] = {0};
            if (ctrlSock.recvExact(cr, sizeof(cr), cfg.readTimeoutSec)) {
                int32_t rcmd = 0, rres = 0;
                std::memcpy(&rcmd, cr, 4);
                std::memcpy(&rres, cr + 4, 4);
                if (rcmd == 477 && rres == 1001) {
                    ctrlActive = true;
                    logMsg(LogLevel::Debug, "Control channel established (477/1001)");
                }
            }
        }
        if (!ctrlActive) {
            ctrlSock.close();
            logMsg(LogLevel::Debug, "Control channel 377/477 unavailable; continuing with media channel");
        }
    }

    // Media channel (cmd 301 / 401 -> cmd 303)
    TcpSocket mediaSock;
    if (!mediaSock.connect(cfg.host, cfg.port, cfg.connectTimeoutSec, /*noDelay=*/true)) {
        return g_stop ? SessionResult::GracefulStop : SessionResult::TransientError;
    }

    uint8_t req301[256] = {0};
    int32_t c301 = 301;
    uint32_t audSel = cfg.enableAudio ? 0x1001U : 0x1000U;
    std::memcpy(req301 + 0, &c301, 4);
    std::memcpy(req301 + 4, &cfg.deviceId, 4);
    std::memcpy(req301 + 12, &cfg.requestFps, 2);
    std::memcpy(req301 + 14, &authResp.authTicket, 4);
    std::memcpy(req301 + 22, &audSel, 4);
    std::memcpy(req301 + 26, &cfg.quality, 4);
    req301[30] = 1;
    req301[31] = 1;
    req301[32] = 1;

    if (!mediaSock.sendAll(req301, sizeof(req301), cfg.connectTimeoutSec)) {
        logMsg(LogLevel::Warn, "Failed to send media login (301)");
        return g_stop ? SessionResult::GracefulStop : SessionResult::TransientError;
    }

    uint8_t respBuf[512] = {0};
    ssize_t sr = mediaSock.recvSome(respBuf, sizeof(respBuf), cfg.readTimeoutSec);
    if (sr < 16) {
        logMsg(LogLevel::Warn, "Short or failed media login response (%zd bytes)", sr);
        return g_stop ? SessionResult::GracefulStop : SessionResult::TransientError;
    }

    size_t off401 = 0;
    int32_t firstWord = 0;
    std::memcpy(&firstWord, respBuf, 4);
    if (firstWord == 0 && sr >= 22) {
        int32_t shifted = 0;
        std::memcpy(&shifted, respBuf + 6, 4);
        if (shifted == 401) {
            off401 = 6;
        }
    }

    TStreamLogin401 sResp{};
    std::memcpy(&sResp, respBuf + off401, sizeof(TStreamLogin401));
    if (sResp.command != 401) {
        logMsg(LogLevel::Warn, "Unexpected media login response cmd=%d (expected 401)", sResp.command);
        return SessionResult::TransientError;
    }
    if (sResp.result != 1001 && sResp.result != 402 && sResp.result != -11 && sResp.result != -12) {
        logMsg(LogLevel::Warn, "Media login rejected result=%d", sResp.result);
        return SessionResult::TransientError;
    }

    logMsg(LogLevel::Info, "Stream negotiated: %ux%u @ %u fps (result=%d, encrypted=%s)",
           sResp.width, sResp.height, sResp.fps, sResp.result,
           authResp.version > 30 ? "yes" : "no");

    // Send cmd 303 (stream start)
    uint8_t req303[256] = {0};
    int32_t c303 = 303;
    uint32_t startTok = (authResp.version > 30) ? 0x00003001U : static_cast<uint32_t>(sResp.result);
    std::memcpy(req303 + 0, &c303, 4);
    std::memcpy(req303 + 4, &startTok, 4);
    if (!mediaSock.sendAll(req303, sizeof(req303), cfg.connectTimeoutSec)) {
        logMsg(LogLevel::Warn, "Failed to send stream start (303)");
        return g_stop ? SessionResult::GracefulStop : SessionResult::TransientError;
    }

    if (cfg.enableAudio) {
        // Explicit sound-enable frame (0x1001 = audio on) matching official V380 app
        const uint8_t sndOn[16] = {0x01, 0x21, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                   0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        mediaSock.sendAll(sndOn, sizeof(sndOn), 2);
    }

    BufferedReader reader(mediaSock, cfg.readTimeoutSec);
    std::vector<uint8_t> payload;
    std::vector<uint8_t> vframe;
    std::vector<uint8_t> aframe;
    std::vector<int16_t> pcmBuf;
    payload.reserve(1024);
    vframe.reserve(131072);
    aframe.reserve(1024);
    pcmBuf.reserve(1024);

    bool waitingForKeyFrame = true;
    bool loggedCodec = false;
    uint16_t expectedCur = 0;
    bool assembling = false;
    uint8_t assemblingType = 0;
    uint64_t framesOut = 0;
    auto sessionStart = std::chrono::steady_clock::now();
    auto lastHb = sessionStart;

    while (!g_stop) {
        auto now = std::chrono::steady_clock::now();
        if (ctrlActive && std::chrono::duration_cast<std::chrono::milliseconds>(now - lastHb).count() >= 2500) {
            if (!ctrlSock.checkAliveAndDrain()) {
                logMsg(LogLevel::Warn, "Control channel closed by camera; reconnecting");
                return SessionResult::TransientError;
            }
            uint8_t hb[16] = {0xbc};
            if (!ctrlSock.sendAll(hb, sizeof(hb), 2)) {
                logMsg(LogLevel::Warn, "Control channel heartbeat send failed; reconnecting");
                return SessionResult::TransientError;
            }
            lastHb = now;
        }

        uint8_t b0 = 0;
        if (!reader.readByte(b0)) {
            if (g_stop) return SessionResult::GracefulStop;
            logMsg(LogLevel::Warn, "Media socket read timeout or EOF");
            return SessionResult::TransientError;
        }
        if (b0 != 0x7f) {
            // Skip control/padding bytes (0x1f, 0x6f, etc.) cleanly byte-by-byte
            continue;
        }

        uint8_t hdr[12];
        hdr[0] = b0;
        if (!reader.readExact(hdr + 1, 11)) {
            if (g_stop) return SessionResult::GracefulStop;
            logMsg(LogLevel::Warn, "Incomplete fragment header; reconnecting");
            return SessionResult::TransientError;
        }

        uint8_t type = hdr[1];
        uint16_t totalFrame = 0, curFrame = 0, len = 0;
        std::memcpy(&totalFrame, &hdr[3], 2);
        std::memcpy(&curFrame, &hdr[5], 2);
        std::memcpy(&len, &hdr[7], 2);

        if (len == 0 || len > 16384 || totalFrame == 0 || totalFrame > 4096 || curFrame >= totalFrame) {
            logMsg(LogLevel::Debug, "Skipping invalid 0x7f header (type=0x%02x total=%u cur=%u len=%u)",
                   type, totalFrame, curFrame, len);
            assembling = false;
            vframe.clear();
            continue;
        }

        payload.resize(len);
        if (!reader.readExact(payload.data(), len)) {
            if (g_stop) return SessionResult::GracefulStop;
            logMsg(LogLevel::Warn, "Incomplete fragment payload; reconnecting");
            return SessionResult::TransientError;
        }

        bool isKey = false, isHevcHint = false;
        if (!isVideoFrameType(type, isKey, isHevcHint)) {
            if (cfg.enableAudio && g_audioFd >= 0 && type == 0x16) {
                if (curFrame == 0) aframe.clear();
                if (aframe.size() + len <= 4096) {
                    aframe.insert(aframe.end(), payload.begin(), payload.end());
                }
                if (curFrame == totalFrame - 1 && !waitingForKeyFrame && aframe.size() > 20) {
                    decodeImaAdpcmBlock(aframe.data() + 16, aframe.size() - 16, pcmBuf);
                    if (!pcmBuf.empty()) {
                        const uint8_t* p = reinterpret_cast<const uint8_t*>(pcmBuf.data());
                        size_t bytes = pcmBuf.size() * sizeof(int16_t);
                        ssize_t nw = ::write(g_audioFd, p, bytes);
                        if (nw < 0 && errno == EPIPE) {
                            logMsg(LogLevel::Info, "Audio pipe closed (EPIPE); exiting cleanly");
                            return SessionResult::ConsumerClosed;
                        }
                    }
                    aframe.clear();
                } else if (curFrame == totalFrame - 1) {
                    aframe.clear();
                }
            }
            continue;
        }

        if (curFrame == 0) {
            vframe.clear();
            assembling = true;
            assemblingType = type;
            expectedCur = 0;
        } else if (!assembling || type != assemblingType || curFrame != expectedCur) {
            // Out-of-order or missing fragment: drop partial frame
            assembling = false;
            vframe.clear();
            continue;
        }

        // Prevent unbounded growth on malformed frames (> 4 MiB)
        if (vframe.size() + len > 4 * 1024 * 1024) {
            assembling = false;
            vframe.clear();
            continue;
        }

        vframe.insert(vframe.end(), payload.begin(), payload.end());
        expectedCur = static_cast<uint16_t>(curFrame + 1);

        if (curFrame == totalFrame - 1) {
            assembling = false;

            const uint8_t* outPtr = nullptr;
            size_t outLen = 0;

            if (vframe.size() > 20 && hasStartCodeAt(vframe.data() + 16, vframe.size() - 16)) {
                // Standard 16-byte plaintext media header followed by Annex-B NALUs
                outPtr = vframe.data() + 16;
                outLen = vframe.size() - 16;
            } else if (hasStartCodeAt(vframe.data(), vframe.size())) {
                // Legacy firmware without 16-byte media header
                outPtr = vframe.data();
                outLen = vframe.size();
            } else if (authResp.version > 30 && vframe.size() > 20) {
                // Newer v31 encrypted media payload after 16-byte plaintext header
                decryptVideoV31(vframe.data() + 16, vframe.size() - 16, authResp.authTicket);
                if (hasStartCodeAt(vframe.data() + 16, vframe.size() - 16)) {
                    outPtr = vframe.data() + 16;
                    outLen = vframe.size() - 16;
                }
            }

            if (outPtr && outLen > 4) {
                if (waitingForKeyFrame) {
                    if (!isKey) {
                        vframe.clear();
                        continue;
                    }
                    waitingForKeyFrame = false;
                }

                if (!loggedCodec) {
                    loggedCodec = true;
                    // Identify codec from first NAL byte after start code
                    size_t scLen = (outPtr[2] == 0x01) ? 3 : 4;
                    uint8_t nal0 = (outLen > scLen) ? outPtr[scLen] : 0;
                    const char* codec = isHevcHint ? "H.265/HEVC" : "H.264/AVC";
                    if (((nal0 >> 1) & 0x3f) == 32 || ((nal0 >> 1) & 0x3f) == 33) {
                        codec = "H.265/HEVC";
                    } else if ((nal0 & 0x1f) == 7 || (nal0 & 0x1f) == 5) {
                        codec = "H.264/AVC";
                    }
                    logMsg(LogLevel::Info, "Streaming Annex-B video: codec=%s type=0x%02x firstFrame=%zuB",
                           codec, type, outLen);
                }

                bool pipeBroken = false;
                if (!writeStdoutAll(outPtr, outLen, pipeBroken)) {
                    if (g_stop) return SessionResult::GracefulStop;
                    if (pipeBroken) {
                        logMsg(LogLevel::Info, "Downstream consumer closed stdout (EPIPE); exiting cleanly");
                        return SessionResult::ConsumerClosed;
                    }
                    return SessionResult::TransientError;
                }

                framesOut++;
                if (!hadHealthyVideo && framesOut >= 30 &&
                    std::chrono::duration_cast<std::chrono::seconds>(now - sessionStart).count() >= 5) {
                    hadHealthyVideo = true;
                }
            }

            vframe.clear();
        }
    }

    return SessionResult::GracefulStop;
}

void printUsage() {
    std::fprintf(stderr,
        "Usage: v380-stream [OPTIONS]\n"
        "  --host <ip>               Camera IPv4/host (or V380_HOST)\n"
        "  --port <port>             Camera TCP port (default: 8800, or V380_PORT)\n"
        "  --device-id <id>          Camera numeric Device ID (or V380_DEVICE_ID)\n"
        "  --user-file <path>        Secret file containing username (or V380_USER_FILE)\n"
        "  --pass-file <path>        Secret file containing password (or V380_PASS_FILE)\n"
        "  --quality <hd|sd>         Stream quality (default: hd)\n"
        "  --fps <10..30>            Requested FPS (default: 20)\n"
        "  --mode <continuous|on-demand> Execution mode (default: continuous)\n"
        "  --connect-timeout <sec>   Socket connect timeout (default: 5)\n"
        "  --read-timeout <sec>      Socket read timeout (default: 5)\n"
        "  --backoff-initial <sec>   Initial reconnect backoff (default: 1)\n"
        "  --backoff-max <sec>       Max reconnect backoff (default: 30)\n"
        "  --max-retries <n>         Max reconnect attempts, 0=infinite (default: 0)\n"
        "  --remux <raw|mpegts|rtsp> Output packaging: raw Annex-B or FFmpeg copy remux (default: raw)\n"
        "  --codec <hevc|h264>       Input codec hint for FFmpeg remux (default: hevc)\n"
        "  --audio                   Decode V380 0x16 IMA ADPCM 8kHz audio and mux AAC (requires --remux)\n"
        "  --rtsp-out <url>          Destination RTSP URL when --remux rtsp\n"
        "  --log-level <error|warn|info|debug> Log verbosity on stderr (default: info)\n");
}

void sleepInterruptible(int seconds) {
    for (int i = 0; i < seconds * 4 && !g_stop; i++) {
        ::usleep(250000);
    }
}

} // namespace

int main(int argc, char* argv[]) {
    struct sigaction sa{};
    sa.sa_handler = handleSignal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    Config cfg;
    if (const char* v = std::getenv("V380_HOST")) cfg.host = v;
    if (const char* v = std::getenv("V380_PORT")) cfg.port = static_cast<uint16_t>(std::atoi(v));
    if (const char* v = std::getenv("V380_DEVICE_ID")) cfg.deviceId = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
    if (const char* v = std::getenv("V380_USER_FILE")) cfg.userFile = v;
    if (const char* v = std::getenv("V380_PASS_FILE")) cfg.passFile = v;
    if (const char* v = std::getenv("V380_MODE")) cfg.mode = v;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto needVal = [&](const char* opt) -> const char* {
            if (i + 1 >= argc) {
                logMsg(LogLevel::Error, "Missing value for %s", opt);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--host") cfg.host = needVal("--host");
        else if (a == "--port") cfg.port = static_cast<uint16_t>(std::atoi(needVal("--port")));
        else if (a == "--device-id") cfg.deviceId = static_cast<uint32_t>(std::strtoul(needVal("--device-id"), nullptr, 10));
        else if (a == "--user-file") cfg.userFile = needVal("--user-file");
        else if (a == "--pass-file") cfg.passFile = needVal("--pass-file");
        else if (a == "--quality") {
            std::string q = needVal("--quality");
            cfg.quality = (q == "sd" || q == "0") ? 0 : 1;
        }
        else if (a == "--fps") cfg.requestFps = static_cast<uint16_t>(std::atoi(needVal("--fps")));
        else if (a == "--mode") cfg.mode = needVal("--mode");
        else if (a == "--connect-timeout") cfg.connectTimeoutSec = std::max(1, std::atoi(needVal("--connect-timeout")));
        else if (a == "--read-timeout") cfg.readTimeoutSec = std::max(1, std::atoi(needVal("--read-timeout")));
        else if (a == "--backoff-initial") cfg.backoffInitialSec = std::max(1, std::atoi(needVal("--backoff-initial")));
        else if (a == "--backoff-max") cfg.backoffMaxSec = std::max(1, std::atoi(needVal("--backoff-max")));
        else if (a == "--max-retries") cfg.maxRetries = std::max(0, std::atoi(needVal("--max-retries")));
        else if (a == "--remux") cfg.remux = needVal("--remux");
        else if (a == "--codec") cfg.codec = needVal("--codec");
        else if (a == "--audio") cfg.enableAudio = true;
        else if (a == "--rtsp-out") cfg.rtspOut = needVal("--rtsp-out");
        else if (a == "--log-level") {
            std::string lv = needVal("--log-level");
            if (lv == "error") g_logLevel = LogLevel::Error;
            else if (lv == "warn") g_logLevel = LogLevel::Warn;
            else if (lv == "debug") g_logLevel = LogLevel::Debug;
            else g_logLevel = LogLevel::Info;
        }
        else if (a == "-h" || a == "--help") {
            printUsage();
            return 0;
        } else {
            logMsg(LogLevel::Error, "Unknown option: %s", a.c_str());
            printUsage();
            return 2;
        }
    }

    if (cfg.host.empty() || cfg.deviceId == 0 || cfg.userFile.empty() || cfg.passFile.empty()) {
        logMsg(LogLevel::Error, "Required parameters: --host, --device-id, --user-file, --pass-file");
        printUsage();
        return 2;
    }

    if (cfg.mode == "on-demand" && cfg.maxRetries == 0) {
        cfg.maxRetries = 5;
    }

    if (cfg.remux != "raw" && cfg.remux != "mpegts" && cfg.remux != "rtsp") {
        logMsg(LogLevel::Error, "Invalid --remux value: %s (expected raw|mpegts|rtsp)", cfg.remux.c_str());
        return 2;
    }
    if (cfg.remux == "rtsp" && cfg.rtspOut.empty()) {
        logMsg(LogLevel::Error, "--rtsp-out is required when --remux rtsp");
        return 2;
    }

    if (!startRemuxChild(cfg)) {
        return 1;
    }

    logMsg(LogLevel::Info, "Starting v380-stream host=%s port=%u device=%u mode=%s remux=%s quality=%s fps=%u",
           cfg.host.c_str(), cfg.port, cfg.deviceId, cfg.mode.c_str(), cfg.remux.c_str(),
           cfg.quality ? "hd" : "sd", cfg.requestFps);

    int backoff = cfg.backoffInitialSec;
    int attempts = 0;

    while (!g_stop) {
        bool hadHealthyVideo = false;
        SessionResult res = runStreamSession(cfg, hadHealthyVideo);

        if (res == SessionResult::GracefulStop) {
            logMsg(LogLevel::Info, "Received shutdown signal; exiting cleanly");
            stopRemuxChild();
            return 0;
        }
        if (res == SessionResult::ConsumerClosed) {
            stopRemuxChild();
            return 0;
        }
        if (res == SessionResult::AuthFailedPermanent) {
            logMsg(LogLevel::Error, "Stopping due to rejected credentials (check secret files)");
            stopRemuxChild();
            return 3;
        }

        if (hadHealthyVideo) {
            backoff = cfg.backoffInitialSec;
            attempts = 0;
        } else {
            attempts++;
            if (cfg.maxRetries > 0 && attempts >= cfg.maxRetries) {
                logMsg(LogLevel::Error, "Max retries (%d) reached in %s mode; exiting",
                       cfg.maxRetries, cfg.mode.c_str());
                stopRemuxChild();
                return 1;
            }
        }

        logMsg(LogLevel::Warn, "Reconnecting in %ds (attempt %d)...", backoff, attempts);
        sleepInterruptible(backoff);
        backoff = std::min(backoff * 2, cfg.backoffMaxSec);
    }

    stopRemuxChild();
    logMsg(LogLevel::Info, "Shutdown complete");
    return 0;
}
