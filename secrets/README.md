# Secrets Directory

Place camera credentials here with restrictive permissions (`chmod 700 secrets && chmod 600 secrets/*`).
All secret files in this directory are excluded from Git via `.gitignore` and mounted read-only under `/run/secrets/` inside the container.

Required files for camera `fora` (V3-DP01):
- `secrets/fora_user` — local camera username (e.g. `admin`)
- `secrets/fora_pass` — local camera password

Required files for camera `garagem` (Technology IPC / Yoosee):
- `secrets/garagem_user` — local camera username (e.g. `admin`)
- `secrets/garagem_pass` — local camera password

Example creation without shell history exposure:
```bash
mkdir -p secrets && chmod 700 secrets
(umask 077; printf 'admin\n' > secrets/fora_user)
read -rs -p "Camera Fora local password: " p && echo && (umask 077; printf '%s\n' "$p" > secrets/fora_pass) && unset p
(umask 077; printf 'admin\n' > secrets/garagem_user)
read -rs -p "Camera Garagem local password: " p && echo && (umask 077; printf '%s\n' "$p" > secrets/garagem_pass) && unset p
```
