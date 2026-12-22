# Third-Party Notices and Attributions

Camera Hub incorporates or builds upon the following open-source projects:

1. **prsyahmi/v380**
   - Source: https://github.com/prsyahmi/v380
   - License: MIT License (Copyright (c) 2019 Syahmi Azhar)
   - Usage: V380/NV LAN protocol handshake, AES-128-ECB password encryption scheme, and bundled `aes.h`/`aes.cpp`.

2. **tiny-AES-c** (bundled as `src/v380-stream/aes.h` and `src/v380-stream/aes.cpp`)
   - Source: https://github.com/kokke/tiny-AES-c
   - License: The Unlicense (Public Domain)
   - Usage: Lightweight AES-128-ECB implementation for V380 authentication and optional v31 stream decryption.

3. **go2rtc**
   - Source: https://github.com/AlexxIT/go2rtc
   - License: MIT License (Copyright (c) 2022 Alex Khit)
   - Usage: Base runtime container (`alexxit/go2rtc:1.9.9`) providing RTSP, WebRTC, MSE, and HTTP API streaming.

4. **FFmpeg**
   - Source: https://ffmpeg.org/
   - License: LGPLv2.1+ / GPLv2+ (provided via Alpine Linux packages inside `alexxit/go2rtc:1.9.9`)
   - Usage: Zero-transcode bitstream encapsulation (`-c:v copy`) for raw Annex-B HEVC/H.264 streams.

5. **V380 LAN Wire Protocol Documentation (plartemyev/V380-restreamer)**
   - Source: https://github.com/plartemyev/V380-restreamer
   - Usage: Reference documentation for the 520-byte `cmd 1167` login packet, `cmd 377/477` heartbeat, and 16-byte media header structure.
