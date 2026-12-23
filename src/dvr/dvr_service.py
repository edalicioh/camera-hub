#!/usr/bin/env python3
"""
Camera Hub DVR Service
- Continuous 24/7 zero-video-transcode fMP4 segment recorder (FFmpeg -c:v copy)
- Circular local retention worker (max days + max GB FIFO with active-file guard)
- Optional read-only HTTP bridge to standalone camera-hub-rclone for 4..15d cloud playback
- Offline single-page DVR Web UI + HTTP 206 Partial Content streaming + MP4 download
"""
from __future__ import annotations

import datetime
import html.parser
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Dict, List, Optional, Tuple

CAM_RE = re.compile(r"^[a-z0-9_-]{1,32}$")
DAY_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
FILE_RE = re.compile(r"^\d{2}-\d{2}-\d{2}\.mp4$")
RANGE_RE = re.compile(r"^bytes=(\d*)-(\d*)$")

RECORDINGS_DIR = Path(os.environ.get("DVR_RECORDINGS_DIR", "/recordings")).resolve()
STATIC_DIR = Path(os.environ.get("DVR_STATIC_DIR", "/app/static")).resolve()
LISTEN_HOST = os.environ.get("DVR_LISTEN_HOST", "0.0.0.0")
LISTEN_PORT = int(os.environ.get("DVR_LISTEN_PORT", "8580"))
SEGMENT_SECONDS = max(10, int(os.environ.get("DVR_SEGMENT_SECONDS", "300")))
LOCAL_MAX_DAYS = max(0, int(os.environ.get("DVR_LOCAL_MAX_DAYS", "3")))
LOCAL_MAX_GB = max(1.0, float(os.environ.get("DVR_LOCAL_MAX_GB", "32")))
RETENTION_INTERVAL = max(15, int(os.environ.get("DVR_RETENTION_INTERVAL", "60")))
ACTIVE_GUARD_SEC = max(15, int(os.environ.get("DVR_ACTIVE_GUARD_SEC", "90")))
CLOUD_HTTP_URL = os.environ.get("DVR_CLOUD_HTTP_URL", "http://camera-hub-rclone:8081").rstrip("/")
CLOUD_MAX_DAYS = max(0, int(os.environ.get("DVR_CLOUD_MAX_DAYS", "15")))

STOP_EVENT = threading.Event()


def log(level: str, msg: str) -> None:
    ts = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    sys.stderr.write(f"[{ts}] [{level}] {msg}\n")
    sys.stderr.flush()


def parse_cameras_env(raw: str) -> List[Dict[str, str]]:
    """Parse DVR_CAMERAS='name|rtsp_url|audio_mode,...' or legacy 'name:rtsp://...:audio_mode'."""
    cams: List[Dict[str, str]] = []
    for item in [x.strip() for x in raw.split(",") if x.strip()]:
        if "|" in item:
            parts = item.split("|")
            if len(parts) < 2:
                continue
            name = parts[0].strip()
            url = parts[1].strip()
            audio = parts[2].strip() if len(parts) >= 3 else "noaudio"
        else:
            # Format: name:rtsp://host:port/path:audio_mode
            first_colon = item.find(":")
            last_colon = item.rfind(":")
            if first_colon <= 0 or last_colon <= first_colon:
                continue
            name = item[:first_colon].strip()
            url = item[first_colon + 1 : last_colon].strip()
            audio = item[last_colon + 1 :].strip()
        if not CAM_RE.match(name):
            log("WARN", f"Skipping invalid camera name: {name!r}")
            continue
        cams.append({"name": name, "url": url, "audio": audio})
    return cams


def ensure_day_dirs(base: Path, cam: str) -> None:
    today = datetime.date.today()
    for delta in (0, 1):
        d = (today + datetime.timedelta(days=delta)).strftime("%Y-%m-%d")
        (base / cam / d).mkdir(parents=True, exist_ok=True)


def run_retention(
    recordings_dir: Path,
    max_days: int,
    max_gb: float,
    active_guard_sec: int = 90,
    now_ts: Optional[float] = None,
) -> Dict[str, int]:
    """
    Circular FIFO retention:
    1. Delete segments older than max_days (if max_days > 0).
    2. If total bytes exceed max_gb, delete oldest segments until <= 90% of max_gb (hysteresis).
    Never deletes files modified within active_guard_sec.
    Cleans empty date folders older than today.
    """
    now = now_ts if now_ts is not None else time.time()
    today_str = datetime.date.fromtimestamp(now).strftime("%Y-%m-%d")
    tomorrow_str = (datetime.date.fromtimestamp(now) + datetime.timedelta(days=1)).strftime("%Y-%m-%d")

    entries: List[Tuple[str, float, int, Path]] = []
    total_bytes = 0

    if not recordings_dir.exists():
        return {"deleted_files": 0, "freed_bytes": 0, "remaining_bytes": 0}

    for cam_dir in sorted(recordings_dir.iterdir()):
        if not cam_dir.is_dir() or not CAM_RE.match(cam_dir.name):
            continue
        for day_dir in sorted(cam_dir.iterdir()):
            if not day_dir.is_dir() or not DAY_RE.match(day_dir.name):
                continue
            for seg in sorted(day_dir.iterdir()):
                if not seg.is_file() or not FILE_RE.match(seg.name):
                    continue
                try:
                    st = seg.stat()
                except OSError:
                    continue
                total_bytes += st.st_size
                sort_key = f"{day_dir.name}_{seg.name}"
                entries.append((sort_key, st.st_mtime, st.st_size, seg))

    entries.sort(key=lambda x: x[0])

    deleted_files = 0
    freed_bytes = 0
    cutoff_ts = now - (max_days * 86400) if max_days > 0 else 0.0
    high_bytes = int(max_gb * (1024 ** 3))
    low_bytes = int(high_bytes * 0.90)

    remaining: List[Tuple[str, float, int, Path]] = []

    # Phase 1: age-based expiration
    for sort_key, mtime, size, path in entries:
        is_active = (now - mtime) < active_guard_sec
        if max_days > 0 and not is_active and mtime < cutoff_ts:
            try:
                path.unlink()
                deleted_files += 1
                freed_bytes += size
                total_bytes -= size
            except OSError as exc:
                log("WARN", f"Retention unlink failed for {path}: {exc}")
                remaining.append((sort_key, mtime, size, path))
        else:
            remaining.append((sort_key, mtime, size, path))

    # Phase 2: GB quota FIFO with hysteresis
    if total_bytes > high_bytes:
        for sort_key, mtime, size, path in remaining:
            if total_bytes <= low_bytes:
                break
            if (now - mtime) < active_guard_sec:
                continue
            try:
                path.unlink()
                deleted_files += 1
                freed_bytes += size
                total_bytes -= size
            except OSError as exc:
                log("WARN", f"Retention quota unlink failed for {path}: {exc}")

    # Phase 3: prune empty date directories (keep today/tomorrow)
    for cam_dir in recordings_dir.iterdir():
        if not cam_dir.is_dir() or not CAM_RE.match(cam_dir.name):
            continue
        for day_dir in cam_dir.iterdir():
            if not day_dir.is_dir() or not DAY_RE.match(day_dir.name):
                continue
            if day_dir.name in (today_str, tomorrow_str):
                continue
            try:
                if not any(day_dir.iterdir()):
                    day_dir.rmdir()
            except OSError:
                pass

    return {
        "deleted_files": deleted_files,
        "freed_bytes": freed_bytes,
        "remaining_bytes": max(0, total_bytes),
    }


class RecorderWorker(threading.Thread):
    def __init__(self, cam_cfg: Dict[str, str]) -> None:
        super().__init__(name=f"rec-{cam_cfg['name']}", daemon=True)
        self.name_id = cam_cfg["name"]
        self.url = cam_cfg["url"]
        self.audio = cam_cfg["audio"]
        self.proc: Optional[subprocess.Popen] = None
        self.lock = threading.Lock()
        self.state = "starting"
        self.restarts = 0
        self.started_at: Optional[float] = None
        self.last_error = ""

    def stop(self) -> None:
        with self.lock:
            proc = self.proc
        if proc and proc.poll() is None:
            try:
                proc.terminate()
                proc.wait(timeout=5)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass

    def build_ffmpeg_cmd(self) -> List[str]:
        out_pattern = str(RECORDINGS_DIR / self.name_id / "%Y-%m-%d" / "%H-%M-%S.mp4")
        cmd = [
            "ffmpeg",
            "-hide_banner",
            "-loglevel",
            "error",
            "-rtsp_transport",
            "tcp",
            "-timeout",
            "10000000",
        ]
        if self.audio == "aac":
            cmd += ["-fflags", "+genpts+discardcorrupt"]
        else:
            cmd += ["-fflags", "+genpts"]

        cmd += ["-i", self.url]

        if self.audio == "aac":
            cmd += [
                "-map", "0:v:0",
                "-map", "0:a:0?",
                "-c:v", "copy",
                "-tag:v", "hvc1",
                "-c:a", "aac",
                "-b:a", "32k",
                "-ar", "16000",
                "-ac", "1",
            ]
        elif self.audio == "copy":
            cmd += [
                "-map", "0:v:0",
                "-map", "0:a:0?",
                "-c:v", "copy",
                "-tag:v", "hvc1",
                "-c:a", "copy",
            ]
        else:
            cmd += [
                "-map", "0:v:0",
                "-c:v", "copy",
                "-tag:v", "hvc1",
                "-an",
            ]

        cmd += [
            "-f", "segment",
            "-segment_time", str(SEGMENT_SECONDS),
            "-segment_atclocktime", "1",
            "-reset_timestamps", "1",
            "-strftime", "1",
            "-segment_format", "mp4",
            "-segment_format_options", "movflags=+frag_keyframe+empty_moov+default_base_moof",
            out_pattern,
        ]
        return cmd

    def run(self) -> None:
        backoff = 2
        while not STOP_EVENT.is_set():
            try:
                ensure_day_dirs(RECORDINGS_DIR, self.name_id)
                cmd = self.build_ffmpeg_cmd()
                log("INFO", f"[{self.name_id}] Starting FFmpeg DVR recorder (segment={SEGMENT_SECONDS}s, audio={self.audio})")
                start_t = time.time()
                proc = subprocess.Popen(
                    cmd,
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                with self.lock:
                    self.proc = proc
                    self.state = "recording"
                    self.started_at = start_t
                    self.last_error = ""

                last_dir_check = time.time()
                # Drain stderr without blocking forever on shutdown
                assert proc.stderr is not None
                for line in proc.stderr:
                    line = line.strip()
                    if line:
                        self.last_error = line
                        log("WARN", f"[{self.name_id}] ffmpeg: {line}")
                    if time.time() - last_dir_check > 1800:
                        ensure_day_dirs(RECORDINGS_DIR, self.name_id)
                        last_dir_check = time.time()
                    if STOP_EVENT.is_set():
                        break

                rc = proc.wait(timeout=5) if proc.poll() is None else proc.returncode
                with self.lock:
                    self.proc = None

                if STOP_EVENT.is_set():
                    self.state = "stopped"
                    break

                uptime = time.time() - start_t
                if uptime >= 60:
                    backoff = 2
                self.restarts += 1
                self.state = "reconnecting"
                log("WARN", f"[{self.name_id}] FFmpeg exited (rc={rc}) after {uptime:.1f}s; retrying in {backoff}s")
            except Exception as exc:
                self.state = "reconnecting"
                self.last_error = str(exc)
                self.restarts += 1
                log("ERROR", f"[{self.name_id}] Recorder exception: {exc}; retrying in {backoff}s")

            STOP_EVENT.wait(backoff)
            backoff = min(backoff * 2, 30)

        self.state = "stopped"

    def status_dict(self) -> Dict[str, object]:
        return {
            "name": self.name_id,
            "state": self.state,
            "audio": self.audio,
            "restarts": self.restarts,
            "uptime_sec": int(time.time() - self.started_at) if (self.state == "recording" and self.started_at) else 0,
            "last_error": self.last_error,
        }


class RetentionWorker(threading.Thread):
    def __init__(self, cameras: List[Dict[str, str]]) -> None:
        super().__init__(name="retention", daemon=True)
        self.cameras = cameras
        self.last_run: Optional[float] = None
        self.last_stats: Dict[str, int] = {"deleted_files": 0, "freed_bytes": 0, "remaining_bytes": 0}

    def run(self) -> None:
        while not STOP_EVENT.is_set():
            try:
                for c in self.cameras:
                    ensure_day_dirs(RECORDINGS_DIR, c["name"])
                stats = run_retention(RECORDINGS_DIR, LOCAL_MAX_DAYS, LOCAL_MAX_GB, ACTIVE_GUARD_SEC)
                self.last_run = time.time()
                self.last_stats = stats
                if stats["deleted_files"] > 0:
                    freed_mb = stats["freed_bytes"] / (1024 * 1024)
                    rem_gb = stats["remaining_bytes"] / (1024 ** 3)
                    log("INFO", f"[retention] Pruned {stats['deleted_files']} files ({freed_mb:.1f} MiB freed, {rem_gb:.2f} GiB remaining)")
            except Exception as exc:
                log("ERROR", f"[retention] Error: {exc}")
            STOP_EVENT.wait(RETENTION_INTERVAL)


class _HrefParser(html.parser.HTMLParser):
    def __init__(self) -> None:
        super().__init__()
        self.hrefs: List[str] = []

    def handle_starttag(self, tag: str, attrs: List[Tuple[str, Optional[str]]]) -> None:
        if tag.lower() == "a":
            for k, v in attrs:
                if k.lower() == "href" and v:
                    self.hrefs.append(v)


class CloudIndexClient:
    """Optional read-only HTTP client for camera-hub-rclone (rclone serve http)."""

    def __init__(self, base_url: str, ttl_sec: int = 60) -> None:
        self.base_url = base_url
        self.ttl_sec = ttl_sec
        self._lock = threading.Lock()
        self._cache: Dict[str, Tuple[float, List[str]]] = {}
        self.online = False
        self.last_check = 0.0

    def _list_hrefs(self, rel_path: str) -> Optional[List[str]]:
        now = time.time()
        with self._lock:
            cached = self._cache.get(rel_path)
            if cached and (now - cached[0]) < self.ttl_sec:
                return cached[1]

        url = f"{self.base_url}/{rel_path.lstrip('/')}"
        try:
            req = urllib.request.Request(url, method="GET")
            with urllib.request.urlopen(req, timeout=1.5) as resp:
                body = resp.read(512 * 1024).decode("utf-8", errors="replace")
            parser = _HrefParser()
            parser.feed(body)
            self.online = True
            self.last_check = now
            with self._lock:
                self._cache[rel_path] = (now, parser.hrefs)
            return parser.hrefs
        except urllib.error.HTTPError as exc:
            # 404 means rclone HTTP is reachable, just no folder yet for that camera/day
            if exc.code == 404:
                self.online = True
                self.last_check = now
                with self._lock:
                    self._cache[rel_path] = (now, [])
                return []
            self.online = False
            self.last_check = now
            return None
        except Exception:
            self.online = False
            self.last_check = now
            return None

    def check_online(self) -> bool:
        if time.time() - self.last_check < 30:
            return self.online
        self._list_hrefs("")
        return self.online

    def list_days(self, cam: str) -> List[str]:
        hrefs = self._list_hrefs(f"{cam}/")
        if not hrefs:
            return []
        days = []
        for h in hrefs:
            clean = urllib.parse.unquote(h).strip("/")
            if DAY_RE.match(clean):
                days.append(clean)
        return sorted(set(days), reverse=True)

    def list_segments(self, cam: str, day: str) -> List[str]:
        hrefs = self._list_hrefs(f"{cam}/{day}/")
        if not hrefs:
            return []
        segs = []
        for h in hrefs:
            clean = urllib.parse.unquote(h).strip("/")
            if FILE_RE.match(clean):
                segs.append(clean)
        return sorted(set(segs))


def compute_local_usage(recordings_dir: Path) -> Dict[str, object]:
    total_bytes = 0
    total_files = 0
    oldest: Optional[str] = None
    newest: Optional[str] = None
    per_cam: Dict[str, Dict[str, int]] = {}

    if recordings_dir.exists():
        for cam_dir in sorted(recordings_dir.iterdir()):
            if not cam_dir.is_dir() or not CAM_RE.match(cam_dir.name):
                continue
            c_bytes = 0
            c_files = 0
            for day_dir in sorted(cam_dir.iterdir()):
                if not day_dir.is_dir() or not DAY_RE.match(day_dir.name):
                    continue
                for seg in sorted(day_dir.iterdir()):
                    if not seg.is_file() or not FILE_RE.match(seg.name):
                        continue
                    try:
                        sz = seg.stat().st_size
                    except OSError:
                        continue
                    c_bytes += sz
                    c_files += 1
                    stamp = f"{day_dir.name} {seg.name[:-4].replace('-', ':')}"
                    if oldest is None or stamp < oldest:
                        oldest = stamp
                    if newest is None or stamp > newest:
                        newest = stamp
            per_cam[cam_dir.name] = {"bytes": c_bytes, "files": c_files}
            total_bytes += c_bytes
            total_files += c_files

    disk = shutil.disk_usage(recordings_dir if recordings_dir.exists() else "/")
    return {
        "used_bytes": total_bytes,
        "used_gb": round(total_bytes / (1024 ** 3), 2),
        "max_gb": LOCAL_MAX_GB,
        "max_days": LOCAL_MAX_DAYS,
        "total_files": total_files,
        "oldest": oldest,
        "newest": newest,
        "disk_free_gb": round(disk.free / (1024 ** 3), 1),
        "disk_total_gb": round(disk.total / (1024 ** 3), 1),
        "per_camera": per_cam,
    }


def safe_segment_path(cam: str, day: str, filename: str) -> Optional[Path]:
    if not (CAM_RE.match(cam) and DAY_RE.match(day) and FILE_RE.match(filename)):
        return None
    target = (RECORDINGS_DIR / cam / day / filename).resolve()
    try:
        target.relative_to(RECORDINGS_DIR)
    except ValueError:
        return None
    return target


class DVRState:
    def __init__(self, cameras: List[Dict[str, str]]) -> None:
        self.cameras = cameras
        self.camera_names = {c["name"] for c in cameras}
        self.recorders = [RecorderWorker(c) for c in cameras]
        self.retention = RetentionWorker(cameras)
        self.cloud = CloudIndexClient(CLOUD_HTTP_URL)


STATE: Optional[DVRState] = None


class DVRHTTPHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt: str, *args: object) -> None:
        # Suppress noisy access logs on stderr unless error
        pass

    def _send_json(self, code: int, payload: object) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        try:
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _send_error_json(self, code: int, message: str) -> None:
        self._send_json(code, {"error": message})

    def _serve_local_mp4(self, path: Path, download: bool) -> None:
        try:
            st = path.stat()
        except OSError:
            self._send_error_json(HTTPStatus.NOT_FOUND, "Segment not found")
            return

        file_size = st.st_size
        range_hdr = self.headers.get("Range")
        start = 0
        end = file_size - 1
        status = HTTPStatus.OK

        if range_hdr and file_size > 0:
            m = RANGE_RE.match(range_hdr.strip())
            if not m:
                self.send_response(HTTPStatus.REQUESTED_RANGE_NOT_SATISFIABLE)
                self.send_header("Content-Range", f"bytes */{file_size}")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            s_str, e_str = m.groups()
            if s_str and e_str:
                start, end = int(s_str), int(e_str)
            elif s_str:
                start = int(s_str)
                end = file_size - 1
            elif e_str:
                suffix = int(e_str)
                start = max(0, file_size - suffix)
                end = file_size - 1
            if start > end or start >= file_size:
                self.send_response(HTTPStatus.REQUESTED_RANGE_NOT_SATISFIABLE)
                self.send_header("Content-Range", f"bytes */{file_size}")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            end = min(end, file_size - 1)
            status = HTTPStatus.PARTIAL_CONTENT

        length = (end - start + 1) if file_size > 0 else 0
        self.send_response(status)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(length))
        if status == HTTPStatus.PARTIAL_CONTENT:
            self.send_header("Content-Range", f"bytes {start}-{end}/{file_size}")
        if download:
            dl_name = f"{path.parent.parent.name}_{path.parent.name}_{path.name}"
            self.send_header("Content-Disposition", f'attachment; filename="{dl_name}"')
        self.end_headers()

        if length == 0:
            return

        try:
            with open(path, "rb") as f:
                f.seek(start)
                remaining = length
                while remaining > 0:
                    chunk = f.read(min(65536, remaining))
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    remaining -= len(chunk)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _proxy_cloud_mp4(self, cam: str, day: str, filename: str, download: bool) -> None:
        assert STATE is not None
        url = f"{STATE.cloud.base_url}/{cam}/{day}/{filename}"
        headers = {}
        if self.headers.get("Range"):
            headers["Range"] = self.headers["Range"]
        req = urllib.request.Request(url, headers=headers, method="GET")
        try:
            with urllib.request.urlopen(req, timeout=15) as resp:
                self.send_response(resp.status)
                self.send_header("Content-Type", "video/mp4")
                self.send_header("Accept-Ranges", "bytes")
                if resp.headers.get("Content-Length"):
                    self.send_header("Content-Length", resp.headers["Content-Length"])
                if resp.headers.get("Content-Range"):
                    self.send_header("Content-Range", resp.headers["Content-Range"])
                if download:
                    self.send_header("Content-Disposition", f'attachment; filename="{cam}_{day}_{filename}"')
                self.end_headers()
                while True:
                    chunk = resp.read(65536)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
        except urllib.error.HTTPError as exc:
            self._send_error_json(exc.code, "Cloud segment unavailable")
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as exc:
            log("WARN", f"Cloud proxy error for {cam}/{day}/{filename}: {exc}")
            self._send_error_json(HTTPStatus.BAD_GATEWAY, "Cloud backend unreachable")

    def _stream_stamped_mp4(self, src_input: str, cam: str, day: str, filename: str) -> None:
        # Compute local epoch timestamp for segment start (respects container TZ)
        hh, mm, ss = [int(x) for x in filename[:-4].split("-")]
        y, mo, d = [int(x) for x in day.split("-")]
        start_dt = datetime.datetime(y, mo, d, hh, mm, ss)
        start_epoch = int(time.mktime(start_dt.timetuple()))
        label = cam.upper()
        font = "/usr/share/fonts/dejavu/DejaVuSansMono-Bold.ttf"
        drawtext = (
            f"drawtext=fontfile={font}:"
            f"text='{label} %{{pts\\:localtime\\:{start_epoch}\\:%d/%m/%Y %H\\\\\\:%M\\\\\\:%S}}':"
            f"x=20:y=20:fontsize=28:fontcolor=white:"
            f"box=1:boxcolor=black@0.55:boxborderw=8"
        )
        cmd = [
            "ffmpeg",
            "-hide_banner",
            "-loglevel", "error",
            "-i", src_input,
            "-vf", drawtext,
            "-c:v", "libx264",
            "-preset", "ultrafast",
            "-crf", "24",
            "-pix_fmt", "yuv420p",
            "-c:a", "copy",
            "-movflags", "frag_keyframe+empty_moov+default_base_moof",
            "-f", "mp4",
            "pipe:1",
        ]
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        dl_name = f"{cam}_{day}_{filename[:-4]}_com_hora.mp4"
        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Content-Disposition", f'attachment; filename="{dl_name}"')
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            assert proc.stdout is not None
            while True:
                chunk = proc.stdout.read(32768)
                if not chunk:
                    break
                self.wfile.write(f"{len(chunk):x}\r\n".encode("ascii") + chunk + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except Exception:
                    proc.kill()

    def _stream_h264_compat(self, src_input: str) -> None:
        cmd = [
            "ffmpeg",
            "-hide_banner",
            "-loglevel", "error",
            "-i", src_input,
            "-c:v", "libx264",
            "-preset", "ultrafast",
            "-crf", "26",
            "-pix_fmt", "yuv420p",
            "-c:a", "copy",
            "-movflags", "frag_keyframe+empty_moov+default_base_moof",
            "-f", "mp4",
            "pipe:1",
        ]
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            assert proc.stdout is not None
            while True:
                chunk = proc.stdout.read(32768)
                if not chunk:
                    break
                self.wfile.write(f"{len(chunk):x}\r\n".encode("ascii") + chunk + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except Exception:
                    proc.kill()

    def do_GET(self) -> None:
        assert STATE is not None
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        qs = urllib.parse.parse_qs(parsed.query)

        if path in ("/", "/index.html"):
            index_file = STATIC_DIR / "index.html"
            if not index_file.is_file():
                self._send_error_json(HTTPStatus.NOT_FOUND, "UI missing")
                return
            data = index_file.read_bytes()
            self.send_response(HTTPStatus.OK)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            self.wfile.write(data)
            return

        if path == "/api/health":
            rec_status = [r.status_dict() for r in STATE.recorders]
            self._send_json(HTTPStatus.OK, {
                "status": "ok",
                "cameras": rec_status,
                "cloud_online": STATE.cloud.online,
            })
            return

        if path == "/api/status":
            usage = compute_local_usage(RECORDINGS_DIR)
            self._send_json(HTTPStatus.OK, {
                "cameras": [r.status_dict() for r in STATE.recorders],
                "segment_seconds": SEGMENT_SECONDS,
                "local": usage,
                "cloud": {
                    "online": STATE.cloud.check_online(),
                    "max_days": CLOUD_MAX_DAYS,
                },
            })
            return

        if path.startswith("/api/days/"):
            cam = path[len("/api/days/"):].strip("/")
            if not CAM_RE.match(cam) or cam not in STATE.camera_names:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid camera")
                return

            days_map: Dict[str, Dict[str, object]] = {}
            cam_dir = RECORDINGS_DIR / cam
            if cam_dir.is_dir():
                for d in sorted(cam_dir.iterdir(), reverse=True):
                    if not d.is_dir() or not DAY_RE.match(d.name):
                        continue
                    segs = [f for f in d.iterdir() if f.is_file() and FILE_RE.match(f.name)]
                    if not segs:
                        continue
                    sz = sum(f.stat().st_size for f in segs)
                    days_map[d.name] = {
                        "day": d.name,
                        "local_count": len(segs),
                        "local_bytes": sz,
                        "has_local": True,
                        "has_cloud": False,
                    }

            for cd in STATE.cloud.list_days(cam):
                if cd in days_map:
                    days_map[cd]["has_cloud"] = True
                else:
                    days_map[cd] = {
                        "day": cd,
                        "local_count": 0,
                        "local_bytes": 0,
                        "has_local": False,
                        "has_cloud": True,
                    }

            result = [days_map[k] for k in sorted(days_map.keys(), reverse=True)]
            self._send_json(HTTPStatus.OK, {"camera": cam, "days": result})
            return

        if path.startswith("/api/segments/"):
            parts = path[len("/api/segments/"):].strip("/").split("/")
            if len(parts) != 2:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Expected /api/segments/<cam>/<day>")
                return
            cam, day = parts
            if cam not in STATE.camera_names or not DAY_RE.match(day):
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid camera or day")
                return

            now = time.time()
            seg_map: Dict[str, Dict[str, object]] = {}
            day_dir = RECORDINGS_DIR / cam / day
            if day_dir.is_dir():
                for f in sorted(day_dir.iterdir()):
                    if not f.is_file() or not FILE_RE.match(f.name):
                        continue
                    try:
                        st = f.stat()
                    except OSError:
                        continue
                    hh, mm, ss = [int(x) for x in f.name[:-4].split("-")]
                    seg_map[f.name] = {
                        "filename": f.name,
                        "time": f"{hh:02d}:{mm:02d}:{ss:02d}",
                        "start_sec": hh * 3600 + mm * 60 + ss,
                        "size_bytes": st.st_size,
                        "source": "local",
                        "is_active": (now - st.st_mtime) < 15,
                    }

            for cf in STATE.cloud.list_segments(cam, day):
                if cf in seg_map:
                    seg_map[cf]["source"] = "both"
                else:
                    hh, mm, ss = [int(x) for x in cf[:-4].split("-")]
                    seg_map[cf] = {
                        "filename": cf,
                        "time": f"{hh:02d}:{mm:02d}:{ss:02d}",
                        "start_sec": hh * 3600 + mm * 60 + ss,
                        "size_bytes": 0,
                        "source": "cloud",
                        "is_active": False,
                    }

            result = [seg_map[k] for k in sorted(seg_map.keys())]
            self._send_json(HTTPStatus.OK, {
                "camera": cam,
                "day": day,
                "segment_seconds": SEGMENT_SECONDS,
                "segments": result,
            })
            return

        if path.startswith("/media/"):
            parts = path[len("/media/"):].strip("/").split("/")
            if len(parts) != 3:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid media path")
                return
            cam, day, filename = parts
            if cam not in STATE.camera_names:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid camera")
                return
            target = safe_segment_path(cam, day, filename)
            if target is None:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid segment path")
                return
            download = qs.get("download", ["0"])[0] == "1"
            if target.is_file():
                self._serve_local_mp4(target, download=download)
            else:
                self._proxy_cloud_mp4(cam, day, filename, download=download)
            return

        if path.startswith("/api/download-stamped/"):
            parts = path[len("/api/download-stamped/"):].strip("/").split("/")
            if len(parts) != 3:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid path")
                return
            cam, day, filename = parts
            if cam not in STATE.camera_names:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid camera")
                return
            target = safe_segment_path(cam, day, filename)
            if target is None:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid segment path")
                return
            if target.is_file():
                self._stream_stamped_mp4(str(target), cam, day, filename)
            elif STATE.cloud.check_online():
                self._stream_stamped_mp4(f"{STATE.cloud.base_url}/{cam}/{day}/{filename}", cam, day, filename)
            else:
                self._send_error_json(HTTPStatus.NOT_FOUND, "Segment not found")
            return

        if path.startswith("/api/play-h264/"):
            parts = path[len("/api/play-h264/"):].strip("/").split("/")
            if len(parts) != 3:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid path")
                return
            cam, day, filename = parts
            if cam not in STATE.camera_names:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid camera")
                return
            target = safe_segment_path(cam, day, filename)
            if target is None:
                self._send_error_json(HTTPStatus.BAD_REQUEST, "Invalid segment path")
                return
            if target.is_file():
                self._stream_h264_compat(str(target))
            elif STATE.cloud.check_online():
                self._stream_h264_compat(f"{STATE.cloud.base_url}/{cam}/{day}/{filename}")
            else:
                self._send_error_json(HTTPStatus.NOT_FOUND, "Segment not found")
            return

        self._send_error_json(HTTPStatus.NOT_FOUND, "Not found")


def main() -> int:
    global STATE

    def handle_sig(signum: int, _frame: object) -> None:
        log("INFO", f"Received signal {signum}; shutting down DVR cleanly...")
        STOP_EVENT.set()

    signal.signal(signal.SIGTERM, handle_sig)
    signal.signal(signal.SIGINT, handle_sig)

    raw_cams = os.environ.get(
        "DVR_CAMERAS",
        "fora|rtsp://camera-hub:8554/fora|noaudio,garagem|rtsp://camera-hub:8554/garagem|aac",
    )
    cameras = parse_cameras_env(raw_cams)
    if not cameras:
        log("ERROR", "No valid cameras configured in DVR_CAMERAS")
        return 1

    RECORDINGS_DIR.mkdir(parents=True, exist_ok=True)
    STATE = DVRState(cameras)

    for rec in STATE.recorders:
        rec.start()
    STATE.retention.start()

    server = ThreadingHTTPServer((LISTEN_HOST, LISTEN_PORT), DVRHTTPHandler)
    server.daemon_threads = True
    log(
        "INFO",
        f"Camera Hub DVR listening on http://{LISTEN_HOST}:{LISTEN_PORT} "
        f"(cameras={[c['name'] for c in cameras]}, local={LOCAL_MAX_DAYS}d/{LOCAL_MAX_GB}GB, cloud={CLOUD_MAX_DAYS}d)",
    )

    server_thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.5}, daemon=True)
    server_thread.start()

    try:
        while not STOP_EVENT.is_set():
            STOP_EVENT.wait(0.5)
    finally:
        server.shutdown()
        server.server_close()
        for rec in STATE.recorders:
            rec.stop()
        log("INFO", "Camera Hub DVR stopped cleanly")
    return 0


if __name__ == "__main__":
    sys.exit(main())
