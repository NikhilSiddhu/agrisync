#!/usr/bin/env bash
# Local end-to-end harness for the 1.7 firmware logic. See LOCAL.md at the worktree root.
#
#   run_e2e.sh mock                  every scenario against tools/mock_server.py
#   run_e2e.sh rootstock <base-url>  steady outage crash against a real server (ROOTSTOCK_KEY_DIR, see LOCAL.md)
#   run_e2e.sh vectors <protocol-dir> the real headers against Rootstock's 1.7 vectors
#
# Env: E2E_PY (python with `cryptography`, default python3), E2E_SCRATCH (work dir, default a
# fresh mktemp dir), E2E_SCENARIOS (space list to run a subset), CURL_PREFIX (libcurl prefix
# override), CXX. Generated keys are TEST keys and live only in the scratch dir.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
TOOLS=$ROOT/tools
PY=${E2E_PY:-python3}
CXX=${CXX:-c++}
SCRATCH=${E2E_SCRATCH:-$(mktemp -d "${TMPDIR:-/tmp}/e2e.XXXXXX")}
mkdir -p "$SCRATCH"
SERVER_PID=""
cleanup() { [ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null || true; }
trap cleanup EXIT

die() { echo "run_e2e: $*" >&2; exit 2; }

build() {
  local AJ=$ROOT/.pio/libdeps/esp32dev/ArduinoJson/src
  [ -d "$AJ" ] || die "ArduinoJson not found at $AJ (run 'pio run -e esp32dev' once, see LOCAL.md)"
  local MBED SSL CURLP
  MBED=$(brew --prefix mbedtls@3 2>/dev/null) || die "brew mbedtls@3 missing"
  SSL=$(brew --prefix openssl@3 2>/dev/null) || die "brew openssl@3 missing"
  local curl_inc="" curl_lib=""
  if [ -n "${CURL_PREFIX:-}" ]; then curl_inc="-I $CURL_PREFIX/include"; curl_lib="-L $CURL_PREFIX/lib"; fi
  echo "== building box_sim (ASan + UBSan)"
  $CXX -std=c++17 -O1 -Wall -fsanitize=address,undefined -fno-sanitize-recover=undefined -g \
    -I "$ROOT/sim" -I "$ROOT/src" -I "$ROOT/test" -isystem "$AJ" -I "$MBED/include" -I "$SSL/include" $curl_inc \
    "$ROOT/sim/box_sim.cpp" -o "$SCRATCH/box_sim" \
    -L "$MBED/lib" -L "$SSL/lib" $curl_lib -lmbedcrypto -lmbedtls -lmbedx509 -lcrypto -lcurl
  if [ "$(uname)" = Darwin ]; then
    $CXX -std=c++17 -O1 -Wall -fsanitize=undefined -fno-sanitize-recover=undefined -g \
      -I "$ROOT/sim" -I "$ROOT/src" -I "$ROOT/test" -isystem "$AJ" -I "$MBED/include" -I "$SSL/include" $curl_inc \
      "$ROOT/sim/box_sim.cpp" -o "$SCRATCH/box_sim_leaks" \
      -L "$MBED/lib" -L "$SSL/lib" $curl_lib -lmbedcrypto -lmbedtls -lmbedx509 -lcrypto -lcurl
  fi
}

freeport() { "$PY" -I -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1])'; }

# Run box_sim under ASan+UBSan. Where LSan is unsupported (macOS) the same scenario is run again
# from a non-ASan build under leaks(1), which is the leak check there.
runbox() {
  local log=$1; shift
  local rc=0
  if [ "$(uname)" = Darwin ]; then
    # LeakSanitizer is unsupported on macOS: ASan runs with leak detection off, and leaks(1) checks
    # a UBSan-only build of the same scenario instead.
    ASAN_OPTIONS=detect_leaks=0 "$SCRATCH/box_sim" "$@" >"$log" 2>&1 || rc=$?
    [ $rc -eq 0 ] || return $rc
    if [ -x "$SCRATCH/box_sim_leaks" ] && [ -z "${E2E_NO_LEAKS:-}" ] && [ -z "${E2E_LEAKS_SKIP:-}" ]; then
      leaks --atExit -- "$SCRATCH/box_sim_leaks" "$@" >"$log.leaks" 2>&1 || true
      if grep -Eq "[1-9][0-9]* leaks for" "$log.leaks"; then echo "LEAKS found, see $log.leaks" >>"$log"; return 1; fi
      grep -Eq "0 leaks for" "$log.leaks" || { echo "leaks(1) gave no verdict, see $log.leaks" >>"$log"; return 1; }
      echo "leaks(1): 0 leaks (LSan unsupported on this platform)" >>"$log"
    fi
    return 0
  fi
  ASAN_OPTIONS=detect_leaks=1 "$SCRATCH/box_sim" "$@" >"$log" 2>&1 || rc=$?
  return $rc
}

prep_keys() {
  K=$SCRATCH/keys; mkdir -p "$K" "$SCRATCH/dist"
  if [ ! -f "$K/settings_priv.pem" ]; then
    "$PY" -I "$TOOLS/keys.py" gen --out "$K" --settings >/dev/null
    for k in release_k1 release_k2; do openssl ec -in "$K/$k.pem" -pubout -out "$K/$k.pub.pem" 2>/dev/null; done
    openssl rand -hex 32 | tr -d '\n' >"$K/hmac.txt"
    "$PY" -I "$HERE/mkdist.py" --tools "$TOOLS" --keys "$K" --out "$SCRATCH/dist" >/dev/null
  fi
  # A throwaway FIELD key set (the ota_trust_* scenarios: the box trusts these and nothing else), made with
  # tools/keys.py the way a real field set is. keys.py header --field and check prove the points the sim loads
  # from the PEMs are the ones a field header would carry. Scratch only.
  F=$SCRATCH/keys_field; mkdir -p "$F" "$SCRATCH/dist-field"
  if [ ! -f "$F/settings_priv.pem" ]; then
    "$PY" -I "$TOOLS/keys.py" gen --out "$F" --settings >/dev/null
    for k in release_k1 release_k2; do openssl ec -in "$F/$k.pem" -pubout -out "$F/$k.pub.pem" 2>/dev/null; done
    "$PY" -I "$TOOLS/keys.py" header --k1 "$F/release_k1.pem" --k2 "$F/release_k2.pem" --settings-pub "$F/settings_pub.pem" --out "$F/keys_pub.h" --field >/dev/null
    "$PY" -I "$TOOLS/keys.py" check --pem "$F/release_k1.pem" --header "$F/keys_pub.h" --name RELEASE_PUB_K1 >/dev/null
    "$PY" -I "$TOOLS/keys.py" check --pem "$F/settings_priv.pem" --header "$F/keys_pub.h" --name SETTINGS_PUB >/dev/null
    "$PY" -I "$HERE/mkdist.py" --tools "$TOOLS" --keys "$F" --other "$K" --out "$SCRATCH/dist-field" >/dev/null
  fi
}

# Whose keys the server signs with, and whose the box trusts, and the dist it serves, per scenario.
# Default: both the scratch TEST set. Sets SSK RK BSP BRP DISTDIR.
pick_keys() {
  local scn=$1
  SSK=$K/settings_priv.pem; RK=$K/release_k1.pem; BSP=$K/settings_pub.pem; BRP=$K/release_k1.pub.pem; DISTDIR=$SCRATCH/dist
  case "$scn" in
    ota_trust_field)    SSK=$F/settings_priv.pem; RK=$F/release_k1.pem; BSP=$F/settings_pub.pem; BRP=$F/release_k1.pub.pem
                        DISTDIR=$SCRATCH/dist-field ;;
    # settings field-signed, releases from the TEST key (the dist holds TEST-signed 1.7.4 and a TEST image trailer in 1.7.2)
    ota_trust_release)  SSK=$F/settings_priv.pem; RK=$K/release_k1.pem; BSP=$F/settings_pub.pem; BRP=$F/release_k1.pub.pem
                        DISTDIR=$SCRATCH/dist-field ;;
    # settings signed with the TEST settings key
    ota_trust_settings) BSP=$F/settings_pub.pem; BRP=$F/release_k1.pub.pem; DISTDIR=$SCRATCH/dist-field ;;
  esac
}

case "${1:-}" in
mock)
  build
  prep_keys
  DEV=esp32-smoke-01
  SCN=${E2E_SCENARIOS:-"steady outage settings ota ota_bad ota_enable ota_rollback ota_bad_image ota_trust_field ota_trust_release ota_trust_settings resend crash soak"}
  fails=0
  for scn in $SCN; do
    PORT=$(freeport)
    # A loaded release makes the mock offer OTA at seq 1, so only the OTA scenarios get one.
    otaargs=()
    case "$scn" in
      ota|ota_bad) otaargs=(--manifest "$SCRATCH/dist/manifest-1.7.1.txt" --image "$SCRATCH/dist/firmware-1.7.1.signed.bin" --ota-key k1) ;;
      # these load their releases themselves, through /_release?v=, from --dist
      ota_enable|ota_rollback|ota_bad_image) otaargs=(--dist "$SCRATCH/dist" --ota-key k1) ;;
    esac
    pick_keys "$scn"
    case "$scn" in ota_trust_*) otaargs=(--dist "$DISTDIR" --ota-key k1) ;; esac
    "$PY" -I "$TOOLS/mock_server.py" --port "$PORT" --device "$DEV=$(cat "$K/hmac.txt")" \
      --settings-key "$SSK" --release-key "$RK" \
      ${otaargs[@]+"${otaargs[@]}"} --now 1794974400 >"$SCRATCH/mock-$scn.log" 2>&1 &
    SERVER_PID=$!
    for _ in $(seq 1 50); do curl -fs "http://127.0.0.1:$PORT/_state" >/dev/null 2>&1 && break; sleep 0.1; done
    rm -rf "$SCRATCH/state-$scn"; mkdir -p "$SCRATCH/state-$scn"
    t0=$(date +%s)
    set +e
    runbox "$SCRATCH/scn-$scn.log" --base "http://127.0.0.1:$PORT" --key-file "$K/hmac.txt" \
      --settings-pub "$BSP" --release-pub "$BRP" \
      --state-dir "$SCRATCH/state-$scn" --scenario "$scn"
    rc=$?
    set -e
    kill "$SERVER_PID" 2>/dev/null || true; wait "$SERVER_PID" 2>/dev/null || true; SERVER_PID=""
    t1=$(date +%s)
    if [ $rc -eq 0 ]; then echo "PASS $scn ($((t1 - t0)) s)"; else echo "FAIL $scn rc=$rc"; fails=$((fails + 1)); fi
    tail -n 6 "$SCRATCH/scn-$scn.log" | sed 's/^/    /'
  done
  echo "scratch: $SCRATCH"
  [ $fails -eq 0 ] || { echo "$fails scenario(s) failed"; exit 1; }
  echo "ALL PASS"
  ;;
rootstock)
  base=${2:-}
  build
  RSROOT=${ROOTSTOCK_TREE:-/Users/nikhilsiddhu/Project/worktrees/rootstock-2}
  if [ -n "$base" ]; then
    # A stack that is already up (the real clock, no /_ control routes): only what runs without them.
    if ! curl -s -o /dev/null --max-time 5 "$base/"; then
      echo "run_e2e rootstock: $base is unreachable. Rootstock's stack is not up; this mode is PENDING." >&2
      exit 3
    fi
    K=${ROOTSTOCK_KEY_DIR:-}
    [ -n "$K" ] && [ -f "$K/hmac.txt" ] && [ -f "$K/settings_pub.pem" ] && [ -f "$K/release_pub.pem" ] \
      || die "set ROOTSTOCK_KEY_DIR to a dir with hmac.txt, settings_pub.pem, release_pub.pem (a registered test device)"
    # A real server keeps state, so the box must carry its seq forward across runs (a real box does, in NVS).
    # The next seq is kept in a file per device; a first run needs ROOTSTOCK_SEQ0 (the server's next_seq).
    DEV=${ROOTSTOCK_DEVICE:-esp32-smoke-01}
    SEQF=${E2E_SEQ_FILE:-${TMPDIR:-/tmp}/agrisync-e2e-seq-$DEV}
    [ -f "$SEQF" ] || echo "${ROOTSTOCK_SEQ0:-1}" >"$SEQF"
    fails=0
    for scn in ${E2E_SCENARIOS:-steady outage crash}; do
      rm -rf "$SCRATCH/state-rs-$scn"; mkdir -p "$SCRATCH/state-rs-$scn"
      set +e
      E2E_LEAKS_SKIP=1 runbox "$SCRATCH/scn-rs-$scn.log" --base "$base" --key-file "$K/hmac.txt" --settings-pub "$K/settings_pub.pem" \
        --release-pub "$K/release_pub.pem" --state-dir "$SCRATCH/state-rs-$scn" --scenario "$scn" --no-ctl \
        --device "$DEV" --wall-epoch --seq-file "$SEQF"
      rc=$?
      set -e
      if [ $rc -eq 0 ]; then echo "PASS $scn (live stack, real clock)"; else echo "FAIL $scn rc=$rc"; fails=$((fails + 1)); fi
      tail -n 4 "$SCRATCH/scn-rs-$scn.log" | sed 's/^/    /'
    done
    [ $fails -eq 0 ] || exit 1
    exit 0
  fi
  # No URL: a private instance of Rootstock's real code on a fake clock, with the mock's /_ routes (sim/rs_stack.py),
  # per scenario, on a scratch database. Nothing is edited in the Rootstock tree and the shared stack is not touched.
  GUNI=$RSROOT/.venv/bin/gunicorn
  [ -x "$GUNI" ] || die "no $GUNI (ROOTSTOCK_TREE=<a Rootstock checkout with a .venv>)"
  MONGO=${E2E_MONGO:-mongodb://127.0.0.1:27018}
  prep_keys
  DEV=esp32-smoke-01
  SCN=${E2E_SCENARIOS:-"steady outage crash ota_enable ota_rollback ota_bad_image ota_trust_field ota_trust_release ota_trust_settings"}
  fails=0; unsup=0
  for scn in $SCN; do
    PORT=$(freeport)
    pick_keys "$scn"
    RSR=$SCRATCH/rs-$scn; mkdir -p "$RSR"
    PYTHONDONTWRITEBYTECODE=1 RS_ROOTSTOCK=$RSROOT RS_ROOT=$RSR RS_MONGO="$MONGO/agrisync_e2e_$$" RS_DEVICE=$DEV \
      RS_HMAC_FILE=$K/hmac.txt RS_SETTINGS_KEY=$SSK RS_DIST=$DISTDIR RS_QUIET_HOURS=${RS_QUIET_HOURS:-0} \
      "$GUNI" -w 1 -b "127.0.0.1:$PORT" --chdir "$HERE" --no-control-socket --timeout 120 \
        --access-logfile "$RSR/access.log" --error-logfile "$RSR/error.log" rs_stack:app >"$RSR/gunicorn.out" 2>&1 &
    SERVER_PID=$!
    for _ in $(seq 1 100); do curl -fs "http://127.0.0.1:$PORT/_state" >/dev/null 2>&1 && break; sleep 0.1; done
    curl -fs "http://127.0.0.1:$PORT/_state" >/dev/null 2>&1 || { echo "FAIL $scn: rs_stack did not start, see $RSR/error.log"; fails=$((fails + 1)); kill "$SERVER_PID" 2>/dev/null || true; continue; }
    rm -rf "$SCRATCH/state-rs-$scn"; mkdir -p "$SCRATCH/state-rs-$scn"
    t0=$(date +%s)
    set +e
    E2E_LEAKS_SKIP=1 runbox "$SCRATCH/scn-rs-$scn.log" --base "http://127.0.0.1:$PORT" --key-file "$K/hmac.txt" \
      --settings-pub "$BSP" --release-pub "$BRP" --state-dir "$SCRATCH/state-rs-$scn" --scenario "$scn"
    rc=$?
    set -e
    curl -fs "http://127.0.0.1:$PORT/_state" >"$RSR/final-state.json" 2>/dev/null || true
    kill "$SERVER_PID" 2>/dev/null || true; wait "$SERVER_PID" 2>/dev/null || true; SERVER_PID=""
    "$PY" -I -c 'import pymongo,sys;pymongo.MongoClient(sys.argv[1],serverSelectionTimeoutMS=2000).drop_database(sys.argv[2])' "$MONGO" "agrisync_e2e_$$" 2>/dev/null || true
    t1=$(date +%s)
    if [ $rc -eq 0 ]; then echo "PASS $scn (rootstock code, fake clock) ($((t1 - t0)) s)"
    elif [ $rc -eq 78 ]; then echo "UNSUPPORTED $scn: $(grep -h 'UNSUPPORTED' "$SCRATCH/scn-rs-$scn.log" | head -1)"; unsup=$((unsup + 1))
    else echo "FAIL $scn rc=$rc"; fails=$((fails + 1)); fi
    tail -n 6 "$SCRATCH/scn-rs-$scn.log" | sed 's/^/    /'
    "$PY" -I -c 'import json,sys
try: d=json.load(open(sys.argv[1]))
except Exception: sys.exit(0)
print("    server: releases=%s halts=%s open_alerts=%s" % (d.get("releases"), [h["why"][:40] for h in d.get("halts",[])], d.get("open_alerts")))' "$RSR/final-state.json" || true
  done
  echo "scratch: $SCRATCH"
  [ $fails -eq 0 ] || { echo "$fails scenario(s) failed"; exit 1; }
  [ $unsup -eq 0 ] || { echo "$unsup scenario(s) UNSUPPORTED by the Rootstock stack (not skipped, not passed)"; exit 4; }
  echo "ALL PASS"
  ;;
vectors)
  pd=${2:-}
  [ -d "$pd/protocol/1.7" ] || [ -d "$pd/1.7" ] || die "usage: run_e2e.sh vectors <protocol-dir>  (the dir holding protocol/1.7, or protocol itself)"
  [ -d "$pd/protocol/1.7" ] && pd=$pd/protocol
  build
  set +e
  PROTOCOL_DIR="$pd/1.7" ASAN_OPTIONS=detect_leaks=0 "$SCRATCH/box_sim" --vectors "$pd/1.7"
  rc=$?
  set -e
  exit $rc
  ;;
*)
  echo "usage: run_e2e.sh mock | rootstock <base-url> | vectors <protocol-dir>" >&2
  exit 2
  ;;
esac
