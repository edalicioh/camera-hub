#!/bin/sh
# Camera Hub Cloud Archive Worker (runs inside rclone/rclone:1.76.1)
# - Uses the single shared rclone.conf at /config/rclone/rclone.conf
# - Waits cleanly in standby until the configured remote exists
# - Copies closed .mp4 segments (--min-age 6m) every DVR_CLOUD_SYNC_INTERVAL sec
# - Deletes cloud segments older than DVR_CLOUD_MAX_DAYS every hour
# - Serves internal read-only HTTP (:8081) on Docker bridge for DVR Web UI playback
set -eu

CONF="/config/rclone/rclone.conf"
REMOTE="${DVR_RCLONE_REMOTE:-camera-hub-rclone:camera-hub-dvr}"
REMOTE_NAME="${REMOTE%%:*}"
SYNC_INTERVAL="${DVR_CLOUD_SYNC_INTERVAL:-300}"
MAX_DAYS="${DVR_CLOUD_MAX_DAYS:-15}"
BWLIMIT="${DVR_CLOUD_BWLIMIT:-2M}"
MIN_AGE="${DVR_CLOUD_MIN_AGE:-6m}"

SERVE_PID=""
STOP=0

cleanup() {
    STOP=1
    if [ -n "$SERVE_PID" ] && kill -0 "$SERVE_PID" 2>/dev/null; then
        kill -TERM "$SERVE_PID" 2>/dev/null || true
        wait "$SERVE_PID" 2>/dev/null || true
    fi
}

trap 'cleanup; exit 0' TERM INT

log() {
    printf '[%s] [rclone-sync] %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$1" >&2
}

has_remote() {
    [ -r "$CONF" ] && rclone --config "$CONF" listremotes 2>/dev/null | grep -qx "${REMOTE_NAME}:"
}

log "Starting Camera Hub rclone archive worker (remote=${REMOTE}, max_days=${MAX_DAYS}d, interval=${SYNC_INTERVAL}s, bwlimit=${BWLIMIT})"

WAIT_LOGGED=0
while [ "$STOP" -eq 0 ] && ! has_remote; do
    if [ "$WAIT_LOGGED" -eq 0 ]; then
        log "Remote '${REMOTE_NAME}:' not yet configured in ${CONF}. Standing by (DVR local recording works normally)."
        WAIT_LOGGED=1
    fi
    sleep 30 &
    wait $! || true
done

if [ "$STOP" -ne 0 ]; then
    exit 0
fi

log "Remote '${REMOTE_NAME}:' detected! Ensuring destination folder exists and starting internal HTTP :8081..."
rclone --config "$CONF" mkdir "$REMOTE" --contimeout 15s --timeout 30s || true

rclone --config "$CONF" serve http "$REMOTE" \
    --addr :8081 \
    --read-only \
    --dir-cache-time 2m \
    --vfs-cache-mode off &
SERVE_PID=$!

LAST_PRUNE=0

while [ "$STOP" -eq 0 ]; do
    if ! kill -0 "$SERVE_PID" 2>/dev/null; then
        log "Restarting internal read-only HTTP server on :8081..."
        rclone --config "$CONF" serve http "$REMOTE" \
            --addr :8081 \
            --read-only \
            --dir-cache-time 2m \
            --vfs-cache-mode off &
        SERVE_PID=$!
    fi

    if [ -d /recordings ]; then
        log "Syncing closed segments to ${REMOTE}..."
        rclone --config "$CONF" copy /recordings "$REMOTE" \
            --min-age "$MIN_AGE" \
            --include "*.mp4" \
            --transfers 2 \
            --drive-chunk-size 16M \
            --bwlimit "$BWLIMIT" \
            --contimeout 15s \
            --timeout 60s \
            --retries 2 \
            --low-level-retries 3 \
            --stats 60s \
            --stats-one-line \
            -v || log "WARN: rclone copy returned non-zero (will retry)"
    fi

    NOW="$(date +%s)"
    if [ "$((NOW - LAST_PRUNE))" -ge 3600 ]; then
        log "Pruning cloud segments older than ${MAX_DAYS}d on ${REMOTE}..."
        rclone --config "$CONF" delete "$REMOTE" \
            --min-age "${MAX_DAYS}d" \
            --include "*.mp4" \
            --contimeout 15s \
            --timeout 60s || log "WARN: rclone delete returned non-zero"
        rclone --config "$CONF" rmdirs "$REMOTE" --leave-root --contimeout 15s --timeout 60s || true
        LAST_PRUNE="$NOW"
    fi

    sleep "$SYNC_INTERVAL" &
    wait $! || true
done

cleanup
