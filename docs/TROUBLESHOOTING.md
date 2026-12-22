# Troubleshooting Guide

## 1. Authentication Rejected (`loginResult=1012` / `1011` / `1018`)

Check container logs (`docker logs --tail 50 camera-hub`):
- **`1012` (Invalid password):** Verify `secrets/fora_pass` contains the camera's **local device password** (set in V380 Pro app → Camera Settings → Device Password), NOT the V380 cloud account password. Ensure there are no unintended leading/trailing spaces.
- **`1011` (Invalid username):** Verify `secrets/fora_user` contains `admin`.
- **`1018` (Invalid device ID):** Confirm the numeric Device ID via UDP discovery (`NVDEVSEARCH^100` to port `10008`).

## 2. Camera Unreachable / Wi-Fi Drop

- Test connectivity from the host:
  ```bash
  ping -c 3 192.168.1.92
  nmap -sT -Pn -T3 -p 8800 192.168.1.92
  ```
- Avoid aggressive `-T4 -p-` scans against the V3-DP01; its embedded TCP stack temporarily rate-limits/drops SYNs under high scan rates.
- If the camera DHCP IP changes, reserve a static DHCP lease for MAC `A8:A0:92:2D:EA:BE` on the router (`192.168.1.254`) so `192.168.1.92` stays fixed.

## 3. H.265 / HEVC Playback in Browsers

The `fora` stream is native **H.265/HEVC** (`1088x1080`, zero transcoding):
- **Supported natively:** RTSP clients (Home Assistant Generic Camera/ONVIF, VLC, FFmpeg, mpv), Safari, Chrome/Edge on hardware with HEVC decode, Home Assistant iOS/Android companion apps.
- **If an older browser shows a black screen on WebRTC/MSE:** Check `http://127.0.0.1:1984/stream.html?src=fora&mode=mse` first. Only if H.264 is strictly needed for an unsupported browser, you can optionally add a separate on-demand transcoded alias in `config/go2rtc.yaml` (e.g. `fora_h264: ffmpeg:fora#video=h264`), keeping the primary `fora` stream in pure HEVC copy mode.

## 4. Verifying On-Demand Teardown & No Orphan Processes

When no clients are connected (wait ~6 seconds after closing viewers):
```bash
docker exec camera-hub ps -o pid,ppid,stat,args
```
Only `/sbin/tini` and `go2rtc` should be running. If `v380-stream` or `ffmpeg` remains active, check `curl -s http://127.0.0.1:1984/api/streams` to see if a consumer is still connected.

## 5. Accessing go2rtc Web UI From Another Device on LAN

By default, `docker-compose.yml` binds ports strictly to `127.0.0.1` for security. To access the Web UI from another machine on your local network:
- **Recommended (no port exposure):** Use SSH local port forwarding:
  ```bash
  ssh -L 1984:127.0.0.1:1984 edalicio@192.168.1.150
  ```
  Then open `http://127.0.0.1:1984/` locally.
- **Alternative (LAN-only bind):** Change `127.0.0.1:1984:1984/tcp` to `192.168.1.150:1984:1984/tcp` in `docker-compose.yml`. Never forward ports `1984`, `8554`, or `8555` on your router to the internet.
