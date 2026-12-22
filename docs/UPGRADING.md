# Upgrade & Maintenance Procedure

## Pinned Dependencies

All base images and build tools are version-pinned in `Dockerfile`:
- Builder stage: `alpine:3.21.3` with `g++=14.2.0-r4`, `make=4.4.1-r2`
- Runtime stage: `alexxit/go2rtc:1.9.9`

## Updating `go2rtc` or `v380-stream`

1. Review release notes at https://github.com/AlexxIT/go2rtc/releases before changing the tag in `Dockerfile`.
2. Update the pinned image version in `Dockerfile` (and bump `image: camera-hub:<version>` in `docker-compose.yml`).
3. Rebuild and recreate the container without affecting secrets or Home Assistant:
   ```bash
   docker compose build --pull
   docker compose up -d --force-recreate
   ```
4. Verify healthcheck and RTSP stream:
   ```bash
   docker ps --filter name=camera-hub
   curl -s http://127.0.0.1:1984/api
   ```
5. Verify idle teardown after closing test viewers (`docker exec camera-hub ps aux`).

## Rotating Camera Credentials

1. Update the local device password in the V380 Pro app.
2. Overwrite `secrets/fora_pass` without shell history exposure:
   ```bash
   read -rs -p "New Camera Fora local password: " p && echo && (umask 077; printf '%s\n' "$p" > secrets/fora_pass) && unset p
   ```
3. Because `v380-stream` re-reads `/run/secrets/fora_pass` on each new connection and Docker bind-mounted secret files reflect updates on restart, run:
   ```bash
   docker compose restart camera-hub
   ```

## Rollback

If an update introduces issues, revert `Dockerfile` and `docker-compose.yml` to the previous pinned tag and run:
```bash
docker compose up -d --force-recreate
```
