#!/usr/bin/env bash
# One command: the field-box stack on this Mac, 127.0.0.1 only. See tools/local/LOCAL.md.
#   bash tools/local/up.sh      then      .venv/bin/python tools/local/smoke.py
# Reuses a mongod already listening on 27018 (never restarts it); starts its own only if none is.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
LOCAL=$ROOT/.local
PY=$ROOT/.venv/bin/python

MONGO_HOST=127.0.0.1 MONGO_PORT=27018 MONGO_DB=agrisync_local INGEST_PORT=5001 PUBLIC_PORT=8088
LOCAL_DEVICES="sim-01 esp32-smoke-01"
if [ -f "$LOCAL/env.local" ]; then set -a; . "$LOCAL/env.local"; set +a; fi

mkdir -p "$LOCAL"/{run,logs,mongo,secrets,keys,photos,firmware,public/v1}
die() { echo "up.sh: $*" >&2; exit 1; }
listening() { "$PY" -c 'import socket,sys;s=socket.socket();s.settimeout(0.5);sys.exit(0 if s.connect_ex((sys.argv[1],int(sys.argv[2])))==0 else 1)' "$1" "$2"; }
alive() { [ -f "$1" ] && kill -0 "$(cat "$1")" 2>/dev/null; }
wait_for() { local i; for i in $(seq 1 60); do "$@" && return 0; sleep 0.25; done; return 1; }

# 1. MongoDB
if listening "$MONGO_HOST" "$MONGO_PORT"; then
  echo "mongod: reusing the one already on $MONGO_HOST:$MONGO_PORT"
else
  command -v mongod >/dev/null || die "no mongod on $MONGO_PORT and none installed"
  mongod --bind_ip 127.0.0.1 --port "$MONGO_PORT" --dbpath "$LOCAL/mongo" --logpath "$LOCAL/logs/mongod.log" \
    --pidfilepath "$LOCAL/run/mongod.pid" --fork >/dev/null
  wait_for listening "$MONGO_HOST" "$MONGO_PORT" || die "mongod did not come up (see $LOCAL/logs/mongod.log)"
  echo "mongod: started on $MONGO_HOST:$MONGO_PORT"
fi
MONGO_URI="mongodb://$MONGO_HOST:$MONGO_PORT/$MONGO_DB"

# 2. TEST keys, device documents, indexes
# shellcheck disable=SC2086
DEV_ARGS=$(for d in $LOCAL_DEVICES; do printf -- '--device %s ' "$d"; done)
"$PY" tools/local/keys.py ensure --root "$LOCAL" $DEV_ARGS
"$PY" tools/local/keys.py register --root "$LOCAL" --mongo-uri "$MONGO_URI" $DEV_ARGS

# 2b. Local env the settings CLI, release CLI and ingest all share. OTA_ENABLED=1 is for this stack only
# (the real default is off); FIRMWARE_DIR is where releases are stored and served from.
export ROOTSTOCK_SECRETS_DIR=$LOCAL/secrets MONGO_URI OTA_ENABLED=1 FIRMWARE_DIR=$LOCAL/firmware LOCAL_OTA_ANYTIME=${LOCAL_OTA_ANYTIME:-1}
# Provision each device through the settings CLI: ota_enabled=1 unless it already has an override.
for d in $LOCAL_DEVICES; do
  if "$PY" -m scripts.settings --device "$d" show | grep -q "ota_enabled override: not set"; then
    "$PY" -m scripts.settings --device "$d" set ota_enabled=1 --why local
  fi
done

# 3. Ingest on 127.0.0.1:5001
export ACKS_LOG=$LOCAL/acks.log PHOTO_DIR=$LOCAL/photos
export BIND_HOST=127.0.0.1 FLASK_PORT=$INGEST_PORT DEVICE_API_KEY= DEVICE_HMAC_SECRET=TEST-ONLY-local-legacy-secret
if alive "$LOCAL/run/ingest.pid"; then
  echo "ingest: already running (pid $(cat "$LOCAL/run/ingest.pid"))"
else
  listening 127.0.0.1 "$INGEST_PORT" && die "something else is already on 127.0.0.1:$INGEST_PORT"
  "$ROOT/.venv/bin/gunicorn" -w 1 -b "127.0.0.1:$INGEST_PORT" --pid "$LOCAL/run/ingest.pid" --daemon \
    --no-control-socket --access-logfile "$LOCAL/logs/ingest.access.log" --error-logfile "$LOCAL/logs/ingest.log" \
    "tools.local.wsgi:app" </dev/null >/dev/null 2>&1
  wait_for listening 127.0.0.1 "$INGEST_PORT" || die "ingest did not come up (see $LOCAL/logs/ingest.log)"
fi

# 4. /v1 publisher stand-in (may be empty)
if [ -d "$LOCAL/public/v1" ]; then
  if alive "$LOCAL/run/public.pid"; then
    echo "public: already running"
  elif listening 127.0.0.1 "$PUBLIC_PORT"; then
    echo "public: 127.0.0.1:$PUBLIC_PORT is taken, not serving /v1"
  else
    # The server writes its own pid: the venv python can be a launcher whose $! is not the listener.
    nohup "$PY" -c 'import os,runpy,sys
open(sys.argv[1],"w").write(str(os.getpid()))
os.chdir(sys.argv[3])
sys.argv = ["http.server", sys.argv[2], "--bind", "127.0.0.1"]
runpy.run_module("http.server", run_name="__main__")' "$LOCAL/run/public.pid" "$PUBLIC_PORT" "$LOCAL/public" \
      </dev/null >"$LOCAL/logs/public.log" 2>&1 &
    wait_for alive "$LOCAL/run/public.pid" || true
  fi
fi

cat <<EOF

Field-box stack is up (TEST ONLY, 127.0.0.1):
  ingest   http://127.0.0.1:$INGEST_PORT      (firmware sim base URL)
  mongo    $MONGO_URI
  public   http://127.0.0.1:$PUBLIC_PORT/v1/  (serves $LOCAL/public/v1)
  keys     $LOCAL/keys/<device>/   e.g. ROOTSTOCK_KEY_DIR=$LOCAL/keys/sim-01
  secrets  $LOCAL/secrets          (ROOTSTOCK_SECRETS_DIR)
  firmware $LOCAL/firmware         (FIRMWARE_DIR; OTA_ENABLED=1 for this stack only)
  logs     $LOCAL/logs
Next: bash tools/local/publish_test_release.sh; .venv/bin/python tools/local/smoke.py      Stop: bash tools/local/down.sh
EOF
