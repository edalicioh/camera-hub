# Camera Hub

Self-hosted, lightweight, local-only camera streaming hub built with **Docker**, **go2rtc**, and a native C++17 **V380/NV** extractor (`v380-stream`).

Designed to run 24/7 on a low-resource Linux/CasaOS host with **zero cloud dependency**, **zero video transcoding**, and **on-demand resource usage** (~`3–4 MiB` RAM and `0%` CPU in standby).

## Features

- **Native V380/NV LAN extractor (`v380-stream`)**:
  - 520-byte `cmd 1167` authentication (with 256-byte fallback), credentials read exclusively from secret files and wiped from memory after handshake.
  - Supports **H.264/AVC** (`0x00`/`0x01`) and **H.265/HEVC** (`0x34`/`0x35`, `0x28`/`0x29`), plus optional v31 AES-128-ECB media decryption.
  - Strips 16-byte media headers and outputs clean Annex-B video starting on a keyframe (`VPS`/`SPS`/`PPS` + IDR).
  - Persistent `cmd 377/477` control channel with `0xbc` heartbeat every 2.5s.
  - Non-blocking connect/read timeouts, exponential backoff reconnect, graceful `SIGTERM`/`SIGINT` exit, and kernel-enforced `PR_SET_PDEATHSIG` for embedded FFmpeg remux (zero orphan processes).
- **Zero-transcode remux (`-c:v copy`)**: packages raw Annex-B HEVC into MPEG-TS for `go2rtc`, serving RTSP, MSE/MP4, and WebRTC to multiple simultaneous viewers from a single camera connection.
- **Security by default**:
  - Loopback-only host bindings (`127.0.0.1:1984`, `127.0.0.1:8554`, `127.0.0.1:8555`) — nothing exposed to the internet.
  - Secrets stored in `secrets/` (`0700` dir, `0600` files), excluded from Git (`.gitignore`) and Docker build context (`.dockerignore`), mounted read-only at `/run/secrets/`.
  - `no-new-privileges:true`, pinned image/compiler versions, JSON log rotation (`10m` x 3), and Docker healthcheck.

## Project Structure

```text
camera-hub/
├── Dockerfile                 # Multi-stage build (alpine:3.21.3 -> alexxit/go2rtc:1.9.9)
├── docker-compose.yml         # Service definition, secrets, loopback ports, limits, log rotation
├── config/
│   ├── go2rtc.yaml            # Active go2rtc configuration
│   └── go2rtc.yaml.example    # Version-safe template
├── secrets/
│   ├── README.md              # Instructions for secret file creation
│   ├── fora_user              # (gitignored, chmod 600)
│   └── fora_pass              # (gitignored, chmod 600)
├── src/v380-stream/
│   ├── Makefile               # Hardened C++17 build
│   ├── main.cpp               # Production V380/NV extractor + PR_SET_PDEATHSIG remux bridge
│   ├── aes.h / aes.cpp        # Bundled tiny-AES-c (Public Domain)
├── docs/
│   ├── PROTOCOL_V380.md       # V380/NV LAN protocol specification and V3-DP01 specifics
│   ├── TROUBLESHOOTING.md     # Common issues and diagnostics
│   ├── BENCHMARKS.md          # Measured CPU, RAM, bitrate, latency, and resilience results
│   └── UPGRADING.md           # Pinned version upgrade and rollback procedure
├── LICENSE                    # MIT License (preserving prsyahmi/v380 attribution)
└── THIRD_PARTY_NOTICES.md     # Full third-party license notices
```

## Quick Start

1. **Create camera secret files** (never commit or pass passwords via CLI args):
   ```bash
   mkdir -p secrets && chmod 700 secrets
   (umask 077; printf 'admin\n' > secrets/fora_user)
   read -rs -p "Camera Fora local password: " p && echo && (umask 077; printf '%s\n' "$p" > secrets/fora_pass) && unset p
   ```

2. **Review `config/go2rtc.yaml`** (copy from `config/go2rtc.yaml.example` if needed) and verify camera IP, port (`8800`), and Device ID (`79722716`).

3. **Build and start**:
   ```bash
   docker compose build
   docker compose up -d
   ```

4. **Verify health, streams, and DVR**:
   ```bash
   docker ps --filter name=camera-hub
   curl -s http://127.0.0.1:1984/api/streams
   curl -s http://192.168.1.150:8580/api/health
   ```
   - **Câmera Fora (V3-DP01, HEVC 1088x1080 @ 20fps):** `rtsp://127.0.0.1:8554/fora` · snapshot `http://127.0.0.1:1984/api/frame.jpeg?src=fora`
   - **Câmera Garagem (Yoosee/ONVIF, HEVC 1920x1080 @ 15fps + G.711 A-law):** `rtsp://127.0.0.1:8554/garagem` · snapshot `http://127.0.0.1:1984/api/frame.jpeg?src=garagem`
   - **Câmera Garagem SubStream (HEVC 640x360 @ 15fps):** `rtsp://127.0.0.1:8554/garagem_sub`
   - **DVR Web UI (LAN — timeline 24h, player & download MP4):** `http://192.168.1.150:8580/`
   - **go2rtc Web UI (local):** `http://127.0.0.1:1984/`

## Adding More Cameras Later (Modular Design)

To add another camera (for example, a standard RTSP/ONVIF camera like Yoosee over UDP, or a second V380 camera):
1. Add its secret files under `secrets/` (`chmod 600`) and register them in `docker-compose.yml` under `secrets:`.
2. Add a new entry under `streams:` in `config/go2rtc.yaml`.
3. Restart with `docker compose up -d`.

## Documentation

- [Hybrid DVR Guide (Local 3d + Google Drive 15d)](docs/DVR.md)
- [V380/NV Protocol Notes](docs/PROTOCOL_V380.md)
- [Troubleshooting Guide](docs/TROUBLESHOOTING.md)
- [Benchmarks & Validation Report](docs/BENCHMARKS.md)
- [Upgrade Procedure](docs/UPGRADING.md)
- [Third-Party Notices](THIRD_PARTY_NOTICES.md)
