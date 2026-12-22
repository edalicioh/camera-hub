# Stage 1: Build v380-stream natively against Alpine 3.21.3 (musl 1.2.5)
FROM alpine:3.21.3 AS builder

RUN apk add --no-cache g++=14.2.0-r4 make=4.4.1-r2

WORKDIR /build
COPY src/v380-stream/Makefile src/v380-stream/aes.h src/v380-stream/aes.cpp src/v380-stream/main.cpp ./

RUN make && strip v380-stream

# Stage 2: Minimal runtime based on pinned go2rtc (Alpine 3.21.3 + FFmpeg)
FROM alexxit/go2rtc:1.9.9

COPY --from=builder /build/v380-stream /usr/local/bin/v380-stream
COPY scripts/entrypoint.sh /usr/local/bin/entrypoint.sh

RUN chmod 0755 /usr/local/bin/v380-stream /usr/local/bin/entrypoint.sh

ENTRYPOINT ["/sbin/tini", "--", "/usr/local/bin/entrypoint.sh"]
CMD ["-config", "/config/go2rtc.yaml"]

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD wget -q -T 3 -O /dev/null http://127.0.0.1:1984/api || exit 1
