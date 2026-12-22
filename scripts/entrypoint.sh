#!/bin/sh
# Minimal entrypoint: exports optional Docker secrets into go2rtc env vars
# without storing credentials in YAML, Compose files, or CLI arguments.
set -eu

load_secret() {
    var_name="$1"
    secret_path="$2"
    if [ -r "$secret_path" ]; then
        val="$(head -n 1 "$secret_path" | tr -d '\r\n')"
        export "$var_name=$val"
        unset val
    fi
}

load_secret GARAGEM_USER /run/secrets/garagem_user
load_secret GARAGEM_PASS /run/secrets/garagem_pass

exec /usr/local/bin/go2rtc "$@"
