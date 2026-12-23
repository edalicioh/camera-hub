# Camera Hub DVR — Hybrid Local + Google Drive Guide

Camera Hub records both cameras 24/7 using a two-tier modular architecture:

1. **Hot Local Tier (`camera-hub-dvr` → `/mnt/Storage/camera-hub-dvr`):**
   - Records **5-minute crash-safe fMP4 segments** (`movflags=+frag_keyframe+empty_moov+default_base_moof`, `-tag:v hvc1`).
   - Zero video transcoding (`-c:v copy`); only `garagem`'s 16 kHz mono G.711 audio is converted to AAC 32 kbps for browser MP4 compatibility.
   - Circular FIFO retention: **`3 days`** / **`32 GB`** cap (90% hysteresis, protects active files modified within the last 90 seconds).
   - Serves the offline **DVR Web UI** on **`http://192.168.1.150:8580`** (LAN-only, never expose port `8580` to the internet).

2. **Cloud Archive Tier (`camera-hub-rclone` → `camera-hub-rclone:camera-hub-dvr`):**
   - Runs in an isolated `rclone/rclone:1.76.1` container with **0 host ports**, read-only `/recordings:ro`, and shares the single rclone configuration directory `/mnt/Storage/projetos/edalicio/rclone/config`.
   - Every **5 minutes**: uploads closed `.mp4` segments (`--min-age 6m`, `--bwlimit 2M`).
   - Every **60 minutes**: deletes remote `.mp4` segments older than **`15 days`** and prunes empty folders.
   - Serves an internal-only read-only HTTP bridge (`http://camera-hub-rclone:8081`) so the DVR Web UI can list, seek (HTTP `206`), and download days 4–15 directly from Google Drive without ever accessing `rclone.conf`.

## Activating Google Drive Sync (One-Time Setup)

The DVR records locally immediately even before Google Drive is configured. When you are ready to activate the 15-day Google Drive archive:

1. Run interactive `rclone config` using your existing standalone `rclone` container (saving into the single shared `/mnt/Storage/projetos/edalicio/rclone/config/rclone.conf`):
   ```bash
   docker exec -it rclone rclone config --config=/config/rclone/rclone.conf
   ```
2. Create a new remote named **`gdrive`** (`n` → `gdrive` → choose **Google Drive** → leave `client_id`/`client_secret` blank or use your own → scope `drive.file` or `drive` → follow headless OAuth instructions using `rclone authorize "drive"` on a machine with a browser).
3. Verify the remote is visible:
   ```bash
   docker exec rclone rclone listremotes --config=/config/rclone/rclone.conf
   ```
   Expected output: `gdrive:`
4. Within 30 seconds, `camera-hub-rclone` detects `gdrive:` automatically (no restart required!) and starts syncing closed segments to `gdrive:camera-hub-dvr`. Check progress with:
   ```bash
   docker logs -f camera-hub-rclone
   ```

## Adjusting Retention & Quotas

Edit environment variables in `docker-compose.yml` and apply with `docker compose up -d`:
- `DVR_LOCAL_MAX_DAYS=3` — local retention window in days (`0` disables age limit)
- `DVR_LOCAL_MAX_GB=32` — local hard cap in GiB
- `DVR_SEGMENT_SECONDS=300` — segment length in seconds (default 5 min)
- `DVR_CLOUD_MAX_DAYS=15` — Google Drive retention window in days
- `DVR_CLOUD_BWLIMIT=2M` — upload bandwidth cap to avoid saturating home internet

## HTTP API Endpoints (`http://192.168.1.150:8580`)

| Endpoint | Description |
|---|---|
| `GET /` | DVR Timeline Web UI (offline SPA) |
| `GET /api/health` | Fast non-blocking healthcheck JSON |
| `GET /api/status` | Camera recorder status, local disk usage, and Google Drive online status |
| `GET /api/days/<cam>` | Merged local + cloud list of recorded dates |
| `GET /api/segments/<cam>/<YYYY-MM-DD>` | Merged 5-min segment list with `local`/`cloud`/`both` source flags |
| `GET /media/<cam>/<YYYY-MM-DD>/<HH-MM-SS.mp4>` | MP4 streaming with HTTP `206 Partial Content` Byte-Range support (`?download=1` forces download) |
| `GET /api/play-h264/<cam>/<YYYY-MM-DD>/<HH-MM-SS.mp4>` | On-demand H.264 compatibility stream for browsers without native H.265 playback |
