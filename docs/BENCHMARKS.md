# Benchmarks & Validation Report

Measured on host `edalicio` (`192.168.1.150`, x86_64 Linux / CasaOS) streaming **V3-DP01 (`fora`, `192.168.1.92:8800`, Device ID `79722716`)** via `camera-hub:1.0.0` (`alexxit/go2rtc:1.9.9` + `v380-stream`).

## 1. Stream Validation

| Check | Result |
|---|---|
| **RTSP URL** | `rtsp://127.0.0.1:8554/fora` |
| **FFprobe (`rtsp_transport=tcp`)** | `codec_name=hevc`, `profile=Main`, `1088x1080`, `pix_fmt=yuv420p`, `avg_frame_rate=20/1` |
| **RTSP SDP parameters** | `a=rtpmap:96 H265/90000`, `profile-id=1`, `sprop-vps`, `sprop-sps`, `sprop-pps` preserved intact |
| **FFmpeg 10s RTSP decode (`-loglevel warning`)** | **0 warnings, 0 errors** (strictly monotonic DTS/PTS, zero transcoding `-c:v copy`) |
| **go2rtc Web UI (`http://127.0.0.1:1984/`)** | HTTP `200 OK`, `/api` JSON responsive |
| **go2rtc MSE/MP4 (`/api/stream.mp4?src=fora`)** | Valid `hevc` `1088x1080` stream (`94 KB` in ~6s) |

## 2. Latency & Bitrate

| Metric | Measured Value |
|---|---|
| **Cold-start latency (standby → first FFprobe metadata)** | ~`5.7 – 6.0 s` (includes TCP auth `1167`, prelogin `377`, media login `301`, waiting for first HEVC keyframe + FFmpeg probe) |
| **Warm-start latency (already active → new RTSP client)** | ~`1.8 – 2.0 s` |
| **Observed MPEG-TS / HEVC bitrate** | ~`292 kbps` (`364,554 bytes` received over `10 s` at `1088x1080 @ 20 fps`) |

## 3. CPU, RAM, and Memory Leak Check

| State | CPU % | RAM Usage (Limit: 256 MiB) | PIDs | Active Processes |
|---|---:|---:|---:|---|
| **Idle / Standby (initial)** | `0.00%` | `2.69 MiB` | `9` | `tini`, `go2rtc` |
| **Active — 3 simultaneous RTSP clients (T=0s)** | `3.18%` | `27.05 MiB` | `15` | `tini`, `go2rtc`, **1x** `v380-stream`, **1x** `ffmpeg` (`copy`) |
| **Active — 3 simultaneous RTSP clients (T=5s)** | `3.59%` | `27.31 MiB` | `15` | same single producer fanning out to 3 consumers |
| **Active — 3 simultaneous RTSP clients (T=10s)** | `3.27%` | `27.65 MiB` | `15` | stable flat memory (no leak) |
| **Post-teardown Idle (after 1 client)** | `0.01%` | `4.27 MiB` | `10` | `tini`, `go2rtc` (0 orphans) |
| **Post-teardown Idle (after 3 clients)** | `0.01%` | `7.39 MiB` | `11` | `tini`, `go2rtc` (0 orphans) |
| **Post-restart Idle** | `0.01%` | `3.90 MiB` | `10` | `tini`, `go2rtc` (0 orphans) |

## 4. Resilience & Security Checks

- **Multi-consumer fan-out:** 3 simultaneous RTSP clients (`C1`, `C2`, `C3`) all exited with code `0`, sharing **1 single camera connection** (`Producers: 1, Consumers: 3`).
- **Mid-stream crash / disconnect (`SIGKILL` on `v380-stream`):** Linux `PR_SET_PDEATHSIG` immediately terminated the child `ffmpeg` process (0 orphans after 2s), and the next RTSP request immediately reconnected and decoded `hevc,1088,1080`.
- **Unreachable camera backoff:** Tested against `192.0.2.1:8800` with `--connect-timeout 1 --backoff-initial 1 --max-retries 2`; timed out cleanly in 1s per attempt, applied reconnect backoff, and exited cleanly after max retries.
- **Container restart (`docker compose restart camera-hub`):** Recreated cleanly in ~2.2s, passed Docker `HEALTHCHECK`, and immediately served `rtsp://127.0.0.1:8554/fora`.
- **Security audit:**
  - `secrets/` permissions: `0700` directory, `0600` files (`fora_user`, `fora_pass`), ignored by `.gitignore` and `.dockerignore`.
  - Process list (`ps`): zero passwords exposed in command-line arguments.
  - Container logs (`docker logs`): `0` credential matches.
  - Host ports: bound exclusively to `127.0.0.1` (`1984`, `8554`, `8555`); zero internet exposure.
  - Existing services: Home Assistant (`big-bear-home-assistant`) untouched.

## 5. Camera `garagem` (v1.1.0 — Technology IPC / Yoosee, `192.168.1.76`)

| Check | Result |
|---|---|
| **RTSP MainStream (`rtsp://127.0.0.1:8554/garagem`, TCP)** | `hevc` (`Main`), `1920x1080`, `15 fps` + `pcm_alaw` `16 kHz` mono |
| **RTSP SubStream (`rtsp://127.0.0.1:8554/garagem_sub`, TCP)** | `hevc`, `640x360`, `15 fps` |
| **Snapshot JPEG (`http://127.0.0.1:1984/api/frame.jpeg?src=garagem`)** | HTTP `200 OK`, `309 KB`, `1920x1080` JPEG |
| **Active streaming (native go2rtc, 0 extra processes)** | `2.33%` CPU · `19.96 MiB` RAM · `11` PIDs (`tini` + `go2rtc` only) |
| **Idle after teardown (both cameras configured)** | `0.01%` CPU · `20.68 MiB` RAM · `0` orphans |
| **Security check** | `secrets/garagem_{user,pass}` `0600` (gitignored), `0` credentials in `ps`, `docker logs`, or Git |

## 6. Hybrid 24/7 DVR (`camera-hub-dvr:1.0.0` + `camera-hub-rclone:1.76.1`)

Measured while recording **both `fora` and `garagem` continuously in HD** (`-c:v copy`, fMP4 `hvc1` 5-min segments) on Intel Core i3-3110M:

| Container | CPU % (of 1 core) | RAM Usage | PIDs | Role |
|---|---:|---:|---:|---|
| `camera-hub` | `8.90%` | `35.08 MiB / 256 MiB` | `16` | `go2rtc` + `v380-stream` multiplexing both cameras |
| `camera-hub-dvr` | `6.19%` | `64.76 MiB / 256 MiB` | `15` | 2x FFmpeg fMP4 recorders + FIFO retention + HTTP Web UI (`:8580`) |
| `camera-hub-rclone` | `0.00%` | `0.56 MiB / 128 MiB` | `2` | Standby until `gdrive:` is configured in shared `rclone.conf` |
| **Total (24/7 Dual-Cam DVR)** | **~`3.7%` host CPU** | **~`100.4 MiB`** | **33** | Zero video transcoding |

- **fMP4 Crash Resilience (`SIGKILL` mid-recording):** Both interrupted `.mp4` segments remained 100% readable via `ffprobe` (`30.0s` and `35.7s`), and both FFmpeg workers auto-restarted in ~2s.
- **Retention Unit Test:** Verified FIFO age deletion (`> 3d`), empty date-dir pruning, GB quota enforcement, and active-file protection (`< 90s`).
- **HTTP API & Security:** `GET /` (`200`), Byte-Range `Range: bytes=0-1023` (`206 Partial Content`), `?download=1` (`Content-Disposition: attachment`), path traversal blocked (`HTTP 400`), `0` credential leaks in container logs.
- **Home Assistant Warm-Start Regression:** `fora` (`3.1s`) and `garagem` (`1.8s`) verified directly from `big-bear-home-assistant` while DVR recording was active.
