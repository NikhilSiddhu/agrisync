#!/usr/bin/env bash
# Stop only what up.sh started (pid files in .local/run). A mongod that was already running is never touched.
set -uo pipefail
RUN=$(cd "$(dirname "$0")/../.." && pwd)/.local/run
[ -d "$RUN" ] || { echo "down.sh: nothing running"; exit 0; }
for name in public ingest mongod; do
  pidf=$RUN/$name.pid
  [ -f "$pidf" ] || continue
  pid=$(cat "$pidf")
  if kill -0 "$pid" 2>/dev/null; then
    kill "$pid"
    for _ in $(seq 1 40); do kill -0 "$pid" 2>/dev/null || break; sleep 0.25; done
    kill -0 "$pid" 2>/dev/null && { echo "down.sh: $name (pid $pid) did not stop" >&2; continue; }
    echo "stopped $name (pid $pid)"
  fi
  rm -f "$pidf"
done
