#!/usr/bin/env bash
# Read-only health check of the Pi after install. It changes nothing.
#   bash tools/pi_check.sh --device <D> [--api http://127.0.0.1:5000] [--v1 URL] [--max-age-min 60]
# Prints PASS|FAIL|SKIP lines (a FAIL ends with " -- fix: <hint>"). Exit 0 = no FAIL.
# APP = the app folder (holds .env). Taken from the agrisync-api unit unless you set APP yourself.
set -u
if [ -z "${APP:-}" ]; then
  APP=$(systemctl cat agrisync-api 2>/dev/null | sed -n 's/^WorkingDirectory=//p' | head -1)
fi
if [ -z "${APP:-}" ] || [ ! -x "$APP/.venv/bin/python" ]; then
  echo "FAIL app-folder cannot find the app folder or its .venv (APP='${APP:-}') -- fix: run: export APP=<folder that holds .env> (PI_INSTALL, 'Set these once')"
  exit 1
fi
cd "$APP" || exit 1
exec .venv/bin/python -m scripts.pi_check "$@"
