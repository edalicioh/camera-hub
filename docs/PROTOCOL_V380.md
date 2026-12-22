# V380/NV LAN Protocol Notes (V3-DP01)

This document summarizes the local LAN wire protocol observed on the **V3-DP01** camera (`192.168.1.92:8800`, Device ID `79722716`) and implemented in `v380-stream`.

## 1. LAN Discovery (UDP 10008 / 10009)

- Client binds UDP `10009` and sends ASCII `NVDEVSEARCH^100` to UDP `10008` (unicast or broadcast).
- V3-DP01 replies with:
  ```text
  NVDEVRESULT^200^a8:a0:92:2d:ea:be^192.168.1.92^255.255.255.0^192.168.1.254^5040^5050^5051^8800^7050^5040^79722716^0^1
  ```
- Fields used: MAC (`v[2]`), IP (`v[3]`), TCP service port (`v[9] = 8800`), numeric Device ID (`v[12] = 79722716`).
- `v380-stream` connects directly via configured IP/port/Device ID and does not depend on UDP broadcasts at runtime.

## 2. Authentication (`cmd 1167` → `cmd 1168`, TCP 8800)

- Short-lived TCP connection; client sends **520 bytes** (little-endian):
  - `+0` (`int32`): `1167` (`NEW_USERVERIFY`)
  - `+4` (`uint32`): `120` (legacy 256B fallback uses `1022`)
  - `+8` (`uint8`): `0x1f` (legacy fallback uses `2`)
  - `+9` (`uint32`): `1`
  - `+13` (`uint32`): `deviceId` (`79722716`)
  - `+49` (`char[32]`): `username` (`admin`)
  - `+81` (`char[16]`): `randomKey` (`[A-Za-z0-9]`, generated from `/dev/urandom`)
  - `+97` (`uint8[48]`): password zero-padded to 48 bytes, encrypted with **AES-128-ECB(`macrovideo+*#!^@`)** followed by **AES-128-ECB(`randomKey`)**.
- Camera responds with **256 bytes** (`cmd = 1168`):
  - `loginResult = 1001` (success), `1011` (invalid username), `1012` (invalid password), `1018` (invalid device ID).
  - `version = 3` on V3-DP01 (`<= 30` indicates plaintext media; `> 30` uses v31 AES-128-ECB 64/80-byte stride encryption).
  - Returns opaque 32-bit `authTicket` used by control and media connections.

## 3. Control / Heartbeat Channel (`cmd 377` → `cmd 477`, TCP 8800)

- Separate persistent TCP connection opened after auth:
  - Send 256 bytes: `cmd=377`, `deviceId`, `authTicket`.
  - Expect 16 bytes: `cmd=477`, `result=1001`.
- Keep open for the duration of the stream and send the 16-byte heartbeat `bc 00 00 ... 00` every ~2.5s. If this socket closes or errors, tear down and reconnect.

## 4. Media Channel (`cmd 301` → `cmd 401`, then `cmd 303`, TCP 8800)

- Third TCP connection with `TCP_NODELAY`:
  - Send 256 bytes: `cmd=301`, `deviceId`, `requestFps=20`, `authTicket`, `audioSelector=0x1000`, `quality=1` (HD) or `0` (SD), flags `01 01 01`.
  - Read 32-byte `cmd=401` response (skipping optional 6-byte zero ack if present): V3-DP01 negotiates `result=1001`, `width=1088`, `height=1080`, `fps=20`.
  - Send 256 bytes: `cmd=303`, start token (`result` for `v <= 30`, `0x00003001` for `v > 30`).

## 5. Framing, Media Header, and Codec

- Fragments begin with a 12-byte outer header starting with `0x7f`:
  - `hdr[1]`: frame subtype:
    - `0x00` / `0x01`: H.264 I-frame / P-frame
    - `0x34` / `0x35`: **H.265/HEVC I-frame / P-frame (observed on V3-DP01)**
    - `0x16` / `0x1a`: Audio (drained and ignored for video-only output)
  - `hdr[3..4]` (`uint16`): `totalFragments`
  - `hdr[5..6]` (`uint16`): `currentFragment` (0-based)
  - `hdr[7..8]` (`uint16`): `payloadLength`
- After reassembling all fragments (`0 .. totalFragments-1`), each V3-DP01 video frame begins with a **16-byte plaintext media header**:
  - `+0..3`: monotonic frame ID
  - `+4..5`: media type (`0x0034` / `0x0035`)
  - `+6..7`: rate hint
  - `+8..15`: 64-bit timestamp
- Immediately at offset `+16` starts the unencrypted **H.265/HEVC Annex-B** bitstream (`00 00 00 01 40 01...` VPS, `00 00 00 01 42 01...` SPS, PPS, IDR).

## 6. Why FFmpeg Remux (`-c:v copy`) Is Used

Raw Annex-B HEVC carries no container timestamps, so `go2rtc`'s `exec:` source expects a containerized stream (MPEG-TS or RTSP). `v380-stream --remux mpegts --codec hevc` forks `ffmpeg` directly using a Linux pipe with `prctl(PR_SET_PDEATHSIG, SIGTERM)` and packages the Annex-B bitstream into MPEG-TS with `-c:v copy` (zero transcoding), preserving `VPS`/`SPS`/`PPS` and monotonic timestamps while guaranteeing zero orphan processes when `go2rtc` stops an on-demand producer.
