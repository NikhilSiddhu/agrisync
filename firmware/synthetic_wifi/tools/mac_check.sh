#!/usr/bin/env bash
# mac_check.sh - desk check for firmware 1.7 Board A/B, run on the Mac. macOS bash 3.2 is fine.
#
# usage: mac_check.sh pre  --key-file F [--device ID] [--fw V] [--seq0 N] [--keys-dir D]
#                          [--release DIR] [--nvs FILE] [--pi-state 'PI_STATE ...']
#        mac_check.sh post --key-file F --device ID --pi http://HOST:5000 [--fw V] [--pi-state 'PI_STATE ...']
#        mac_check.sh all  (pre + post; needs the flags of both)
#
# Output, one line per check (same shape as Rootstock's pi_check.sh):
#   PASS <ID> <text>
#   FAIL <ID> <text> -- fix: <hint>
#   SKIP <ID> <text>      INFO <ID> <text>
#   BOX_STATE device= fw= seq0= keyfp= setfp= k1fp= k2fp=     (- = unknown)
#   RESULT PASS | RESULT FAIL n_fail=<n>        exit 0 only when there is no FAIL
# Never prints a secret: only the first 16 hex chars of a sha256 (fingerprints).
# The box is never cabled: this script reads files and the Pi's HTTP, never live box state.
#
# Inputs (flag, or env): --device/DEVICE_ID  --fw/FIRMWARE_VERSION  --seq0/PROV_SEQ0
#   --keys-dir/AGRISYNC_KEYS_DIR (only *.pub.pem files are read, never a private PEM; KEYS-MATCH is SKIP without it)
#   --pi-state/AGRISYNC_PI_STATE: the PI_STATE line from pi_check.sh (last contact, ota_enabled, mirror checks)
#   --pi/AGRISYNC_PI: base URL of the Pi's agrisync-api, e.g. http://<pi-lan-ip>:5000 (no default; post only)
#   Overrides: --project-dir --bin-a --bin-b --slot-a --slot-b --signed-path (default /api/v1/firmware/manifest;
#   "?device=<id>" is appended last and signed, as the box does)
# Python: $MAC_CHECK_PY (default python3), always run with -I -B.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
TOOLS=$HERE
PY=${MAC_CHECK_PY:-python3}
FAILS=0
TMPD=""
cleanup() { [ -n "$TMPD" ] && rm -rf "$TMPD"; }
trap cleanup EXIT

usage() {
  sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'
}

emit() { # status id text [fix]
  if [ "$1" = FAIL ]; then
    FAILS=$((FAILS + 1))
    printf 'FAIL %s %s -- fix: %s\n' "$2" "$3" "${4:-see the text above}"
  else
    printf '%s %s %s\n' "$1" "$2" "$3"
  fi
}
relay() { # passes helper lines through and counts FAILs
  local l
  while IFS= read -r l; do
    printf '%s\n' "$l"
    case "$l" in FAIL\ *) FAILS=$((FAILS + 1)) ;; esac
  done
}

MODE=${1:-}
case "$MODE" in -h | --help | help) usage; exit 0 ;; esac
[ -n "$MODE" ] || { usage >&2; exit 2; }
shift
case "$MODE" in pre | post | all) ;; *) usage >&2; exit 2 ;; esac

KEYFILE="" ; KEYS_DIR=${AGRISYNC_KEYS_DIR:-}
DEVICE=${DEVICE_ID:-} ; FW=${FIRMWARE_VERSION:-} ; SEQ0=${PROV_SEQ0:-}
RELEASE="" ; NVS="" ; PISTATE=${AGRISYNC_PI_STATE:-} ; PI=${AGRISYNC_PI:-}
SIGNED_PATH=/api/v1/firmware/manifest
PROJECT=$(cd "$HERE/.." && pwd) ; BIN_A="" ; BIN_B="" ; SLOT_A="" ; SLOT_B=""
while [ $# -gt 0 ]; do
  case "$1" in -h | --help) usage; exit 0 ;; esac
  [ $# -ge 2 ] || { usage >&2; exit 2; }
  case "$1" in
    --key-file) KEYFILE=$2 ;; --keys-dir) KEYS_DIR=$2 ;; --device) DEVICE=$2 ;;
    --fw) FW=$2 ;; --seq0) SEQ0=$2 ;; --release) RELEASE=$2 ;; --nvs) NVS=$2 ;;
    --pi-state) PISTATE=$2 ;; --pi) PI=$2 ;; --signed-path) SIGNED_PATH=$2 ;;
    --project-dir) PROJECT=$2 ;; --bin-a) BIN_A=$2 ;; --bin-b) BIN_B=$2 ;;
    --slot-a) SLOT_A=$2 ;; --slot-b) SLOT_B=$2 ;;
    *) usage >&2; exit 2 ;;   # never echo the argument: it might be a secret
  esac
  shift 2
done
HEADER=$PROJECT/src/keys_pub.h
[ -n "$BIN_A" ] || BIN_A=$PROJECT/.pio/build/esp32dev/firmware.bin
[ -n "$BIN_B" ] || BIN_B=$PROJECT/../esp32cam_capture/.pio/build/esp32cam/firmware.bin
PROJECT_B=$PROJECT/../esp32cam_capture

read -r -d '' HELPER <<'PYEOF'
import hashlib, hmac, json, os, re, sys, time, urllib.error, urllib.request
from datetime import datetime, timezone

def out(st, i, detail, fix=None):
    if st == "FAIL":
        print("FAIL %s %s -- fix: %s" % (i, detail, fix or "see the text above"))
    else:
        print("%s %s %s" % (st, i, detail))

def fp(b):
    return hashlib.sha256(b).hexdigest()[:16]

def keys_module():
    sys.path.insert(0, os.environ["MC_TOOLS"])
    try:
        import keys
        return keys
    except ImportError:
        return None

PIPFIX = "python3 -m pip install -r firmware/synthetic_wifi/tools/requirements.txt"

def read_points(header):
    km = keys_module()
    if km is None:
        return None, "the cryptography package is missing"
    try:
        with open(header) as f:
            arr = km.parse_header(f.read())
    except OSError:
        return None, "cannot read keys_pub.h"
    return arr, ""

def parse_state(text):
    d = {}
    for tok in text.split():
        if "=" in tok:
            k, _, v = tok.partition("=")
            d[k] = v
    return d

def core(a):
    mode, device, keyfile, header, seq0, fw, pistate = a
    st = {"device": "-", "fw": fw or "-", "seq0": "-", "keyfp": "-", "setfp": "-", "k1fp": "-", "k2fp": "-"}
    if not device:
        out("FAIL", "DEV", "no device id", "pass --device <id> or export DEVICE_ID (the id the image was built with)")
    elif not re.fullmatch(r"[A-Za-z0-9-]{1,32}", device):
        out("FAIL", "DEV", "device id is malformed", "use 1-32 letters, digits or '-' (same rule as build_env.py)")
    else:
        st["device"] = device
        out("PASS", "DEV", device)
    if not keyfile:
        out("FAIL", "KEYFP", "no key file given", "pass --key-file <file made by: python3 tools/provision.py newkey FILE>")
    else:
        try:
            with open(keyfile, "rb") as f:
                raw = f.read(4096)
        except OSError:
            raw = None
        if raw is None:
            out("FAIL", "KEYFP", "cannot read the key file", "check the --key-file path exists and is readable")
        else:
            k = raw.decode("latin-1").strip()
            if re.fullmatch(r"[0-9a-f]{64}", k):
                st["keyfp"] = fp(k.encode("ascii"))
                out("PASS", "KEYFP", st["keyfp"])
            else:
                out("FAIL", "KEYFP", "the key file is not 64 lowercase hex characters",
                    "make a new one with: python3 tools/provision.py newkey FILE (outside the repo)")
    arr, why = read_points(header)
    for ident, name, field in (("SETFP", "SETTINGS_PUB", "setfp"), ("K1FP", "RELEASE_PUB_K1", "k1fp"),
                               ("K2FP", "RELEASE_PUB_K2", "k2fp")):
        if arr is None:
            if mode != "post":
                out("FAIL", ident, why, PIPFIX if "cryptography" in why else "check src/keys_pub.h exists")
            else:
                out("SKIP", ident, "keys_pub.h not read")
        elif name in arr and len(arr[name]) == 65:
            st[field] = fp(arr[name])
            out("PASS", ident, st[field])
        elif mode != "post":
            out("FAIL", ident, name + " is missing from keys_pub.h",
                "regenerate it: python3 tools/keys.py header --k1 .. --k2 .. --settings-pub .. --out src/keys_pub.h")
        else:
            out("SKIP", ident, name + " absent")
    if seq0 and re.fullmatch(r"[0-9]{1,10}", seq0) and int(seq0) >= 1:
        st["seq0"] = str(int(seq0))
        out("PASS", "SEQ0", st["seq0"])
    elif mode != "post" or seq0:
        out("FAIL", "SEQ0", "PROV_SEQ0 is not set to a whole number >= 1",
            "export PROV_SEQ0=<next_seq from the Pi's pi_check.sh PI_STATE line> (or --seq0 N), then rebuild")
    print("BOX_STATE device=%(device)s fw=%(fw)s seq0=%(seq0)s keyfp=%(keyfp)s setfp=%(setfp)s k1fp=%(k1fp)s k2fp=%(k2fp)s" % st)
    if pistate:
        mirror(mode, st, parse_state(pistate))
    elif mode != "pre":
        hint = "run pi_check.sh on the Pi and pass its PI_STATE line"
        out("SKIP", "LAST", "no --pi-state: " + hint)
        out("SKIP", "OTA", "no --pi-state: " + hint)

def known(v):
    return v is not None and v != "-" and v != ""

def mirror(mode, st, pi):
    if not any(k in pi for k in ("device", "keyfp", "next_seq")):
        out("FAIL", "PISTATE", "the --pi-state text has no device/keyfp/next_seq fields",
            "paste the whole PI_STATE line that pi_check.sh printed, in quotes")
        return
    if not known(pi.get("device")):
        out("FAIL", "PIDEV", "the Pi state has no device", "run pi_check.sh with --device <id>")
    elif st["device"] == "-":
        out("SKIP", "PIDEV", "our device id is unknown")
    elif pi["device"] == st["device"]:
        out("PASS", "PIDEV", "Pi and Mac agree on the device id")
    else:
        out("FAIL", "PIDEV", "device differs: Mac %s, Pi %s" % (st["device"], pi["device"][:40]),
            "rebuild with DEVICE_ID set to the id the Pi has, or run pi_check.sh for the right id")
    fixes = {
        "keyfp": "the Pi holds a different device key: re-provision with provision.py using the Pi's key, or update the Pi's key for this box",
        "setfp": "keys_pub.h carries a different settings key than the Pi signs with: regenerate keys_pub.h from the Pi's settings public key and rebuild",
        "k1fp": "keys_pub.h carries a different release key K1 than the Pi: regenerate keys_pub.h from ~/agrisync-keys and rebuild",
        "k2fp": "keys_pub.h carries a different release key K2 than the Pi: regenerate keys_pub.h from ~/agrisync-keys and rebuild",
    }
    for ident, field in (("PIKEYFP", "keyfp"), ("PISETFP", "setfp"), ("PIK1FP", "k1fp"), ("PIK2FP", "k2fp")):
        theirs = pi.get(field)
        if not known(theirs):
            if field in ("k1fp", "k2fp"):
                out("SKIP", ident, "the Pi gave no " + field)
            else:
                out("FAIL", ident, "the Pi state has no " + field,
                    "fix pi_check.sh on the Pi so it can read the " + field + " source, then re-run it")
        elif st[field] == "-":
            out("SKIP", ident, "our " + field + " is unknown (see the FAIL above)")
        elif theirs == st[field]:
            out("PASS", ident, "Pi and Mac agree on " + field)
        else:
            out("FAIL", ident, "%s differs: Mac %s, Pi %s" % (field, st[field], theirs[:16]), fixes[field])
    pfw = pi.get("fw")
    if st["fw"] == "-":
        out("INFO", "PIFW", "built fw unknown (pass --fw or export FIRMWARE_VERSION)")
    elif not known(pfw):
        out("INFO", "PIFW", "the Pi has no reading on fw %s yet" % st["fw"])
    elif pfw == st["fw"]:
        out("PASS", "PIFW", "Pi reports fw " + pfw)
    elif mode == "pre":
        out("INFO", "PIFW", "the Pi still sees fw %s; the new fw %s is not flashed yet" % (pfw[:20], st["fw"]))
    else:
        out("FAIL", "PIFW", "the box reports fw %s but the build is %s" % (pfw[:20], st["fw"]),
            "the box is running an old image: re-flash the new firmware.bin, or pass the right --fw")
    first = not known(pi.get("last_contact_utc"))
    if mode == "pre" or first:
        ns = pi.get("next_seq")
        if st["seq0"] == "-":
            out("SKIP", "PISEQ0", "our seq0 is unknown (see the FAIL above)")
        elif not known(ns) or not ns.isdigit():
            out("FAIL", "PISEQ0", "the Pi state has no next_seq", "re-run pi_check.sh on the Pi (it prints next_seq)")
        elif int(ns) == int(st["seq0"]):
            out("PASS", "PISEQ0", "PROV_SEQ0 equals the Pi's next_seq (%s)" % ns)
        else:
            out("FAIL", "PISEQ0", "PROV_SEQ0 %s but the Pi's next_seq is %s" % (st["seq0"], ns),
                "rebuild with PROV_SEQ0=next_seq; never flash a lower one")
    if mode != "pre":
        lc = pi.get("last_contact_utc")
        if not known(lc):
            out("FAIL", "LAST", "the box has not contacted the Pi",
                "check power, the link and the Cloudflare token; wait one send interval, re-run pi_check.sh")
        else:
            try:
                t = datetime.fromisoformat(lc.replace("Z", "+00:00"))
                if t.tzinfo is None:
                    t = t.replace(tzinfo=timezone.utc)
                age = (datetime.now(timezone.utc) - t).total_seconds() / 60.0
            except ValueError:
                age = None
            fwtxt = pi.get("fw") if known(pi.get("fw")) else "-"
            if age is None:
                out("FAIL", "LAST", "last_contact_utc is not an ISO8601Z time", "re-run pi_check.sh; paste its PI_STATE line unedited")
            elif age < 60:
                out("PASS", "LAST", "%.0f min ago, fw %s" % (max(age, 0), fwtxt))
            else:
                out("FAIL", "LAST", "%.0f min ago, fw %s" % (age, fwtxt),
                    "the box is silent for over an hour: check power and signal, then re-run pi_check.sh")
    ota = pi.get("ota_enabled")
    if mode != "pre" or known(ota):
        if ota == "0":
            out("PASS", "OTA", "ota_enabled=0")
        elif not known(ota):
            out("FAIL", "OTA", "ota_enabled is unknown", "on the Pi: python3 -m scripts.settings set ota_enabled=0 (device " + st["device"] + ")")
        else:
            out("FAIL", "OTA", "ota_enabled=%s" % ota[:8], "turn OTA off on the Pi: python3 -m scripts.settings set ota_enabled=0 (device " + st["device"] + ")")
    os_ = pi.get("ota_state")
    if not known(os_):
        out("INFO", "OTASTATE", "unknown")
    elif os_ == "null" or re.fullmatch(r"ok:[^:\s]+", os_):
        out("PASS", "OTASTATE", os_[:40])
    elif re.match(r"(fail|rolled_back):", os_):
        out("FAIL", "OTASTATE", os_[:60], "the last OTA failed or rolled back: read the Pi's OTA log, fix the cause, and keep ota_enabled=0 until it is understood")
    else:
        out("FAIL", "OTASTATE", "unrecognised ota_state", "expected null or ok:<ver>; re-run pi_check.sh and paste its line unedited")

def parse_size(s):
    m = re.fullmatch(r"(0[xX][0-9a-fA-F]+|[0-9]+)([KkMm]?)", s.strip())
    if not m:
        return None
    return int(m.group(1), 0) * {"": 1, "k": 1024, "m": 1048576}[m.group(2).lower()]

BUILTIN = {"default.csv": 0x140000, "huge_app.csv": 0x300000}

def slot_from(projdir, override):
    if override:
        n = parse_size(override)
        return (n, "given") if n else (None, "bad slot size")
    name = None
    try:
        with open(os.path.join(projdir, "platformio.ini")) as f:
            for line in f:
                m = re.match(r"\s*board_build\.partitions\s*=\s*(\S+)", line)
                if m:
                    name = m.group(1)
                    break
    except OSError:
        pass
    if name is None:
        return None, "no board_build.partitions in platformio.ini"
    for c in (os.path.join(projdir, name),
              os.path.expanduser("~/.platformio/packages/framework-arduinoespressif32/tools/partitions/" + name)):
        if os.path.isfile(c):
            with open(c) as f:
                for line in f:
                    cols = [x.strip() for x in line.split("#")[0].split(",")]
                    if len(cols) >= 5 and cols[1] == "app" and cols[2] in ("ota_0", "factory"):
                        n = parse_size(cols[4])
                        if n:
                            return n, name
    if name in BUILTIN:
        return BUILTIN[name], name + " (built-in table)"
    return None, "cannot find the partitions file " + name

def binsize(a):
    ident, binpath, projdir, override, build = a
    try:
        size = os.path.getsize(binpath)
    except OSError:
        out("FAIL", ident, "firmware.bin not found", "build it: " + build)
        return
    slot, src = slot_from(projdir, override)
    if not slot:
        out("FAIL", ident, "cannot tell the app slot size: " + src, "pass --slot-a/--slot-b <bytes> or fix platformio.ini")
    elif size * 100 >= slot * 90:
        out("FAIL", ident, "%d bytes is %.0f%% of the 0x%x slot (limit 90%%)" % (size, size * 100.0 / slot, slot),
            "shrink the image (drop features/logging) or use a bigger partition table")
    else:
        out("PASS", ident, "%d bytes, %.0f%% of the 0x%x slot (%s)" % (size, size * 100.0 / slot, slot, src))

def release(a):
    rdir, header = a
    def bad(why, fix):
        out("FAIL", "REL", why, fix)
    try:
        body = open(os.path.join(rdir, "manifest.kv"), "rb").read()
        sig = open(os.path.join(rdir, "manifest.sig")).read().strip()
    except OSError:
        return bad("manifest.kv or manifest.sig not found in the release dir",
                   "point --release at the dir written by scripts/sign_release.py on the Mac")
    arr, why = read_points(header)
    if arr is None:
        return bad(why, PIPFIX)
    kid = "k1"
    try:
        kid = json.load(open(os.path.join(rdir, "release.json"))).get("key", "k1")
    except (OSError, ValueError, AttributeError):
        pass
    name = {"k1": "RELEASE_PUB_K1", "k2": "RELEASE_PUB_K2"}.get(kid)
    if name is None or name not in arr:
        return bad("release.json names an unknown key", "re-sign with scripts/sign_release.py --key-id k1")
    if not re.fullmatch(r"[0-9a-f]{128}", sig):
        return bad("manifest.sig is not 128 lowercase hex characters (raw r||s)", "re-sign with scripts/sign_release.py")
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature
    try:
        pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), arr[name])
        pub.verify(encode_dss_signature(int(sig[:64], 16), int(sig[64:], 16)), body, ec.ECDSA(hashes.SHA256()))
    except (InvalidSignature, ValueError):
        return bad("the manifest signature does not verify against %s in keys_pub.h" % name,
                   "keys_pub.h and the signing key differ: regenerate keys_pub.h from ~/agrisync-keys, rebuild, and re-sign")
    try:
        kvs = dict(p.split("=", 1) for p in body.decode("ascii").split(";") if p)
    except (UnicodeDecodeError, ValueError):
        return bad("manifest.kv is not k=v;k=v text", "re-sign with scripts/sign_release.py")
    img = os.path.join(rdir, "image.bin")
    if os.path.isfile(img):
        data = open(img, "rb").read()
        if kvs.get("sha256") != hashlib.sha256(data).hexdigest() or kvs.get("size") != str(len(data)):
            return bad("image.bin does not match the signed manifest (size/sha256)", "re-sign this exact image with scripts/sign_release.py")
    exp = kvs.get("exp", "")
    if exp.isdigit() and int(exp) < time.time():
        return bad("the manifest has expired", "sign again with a later --expires-days")
    out("PASS", "REL", "manifest signature verifies against %s, fw %s" % (name, kvs.get("fw", "?")[:20]))

def http(url, headers=None):
    op = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with op.open(urllib.request.Request(url, headers=headers or {}), timeout=5) as r:
            return r.status, r.read(65536)
    except urllib.error.HTTPError as e:
        return e.code, e.read(65536)
    except Exception as e:
        return None, type(e).__name__.encode()

def jfield(body, name):
    try:
        v = json.loads(body).get(name)
        return v if isinstance(v, str) else ""
    except (ValueError, AttributeError):
        return ""

def post(a):
    device, keyfile, pi, signed = a
    if not re.fullmatch(r"https?://[^/\s]+", pi or ""):
        out("FAIL", "PIHEALTH", "no valid --pi URL", "pass --pi http://<pi-lan-ip>:5000 (the Pi's agrisync-api)")
        out("FAIL", "PIDB", "no valid --pi URL", "pass --pi http://<pi-lan-ip>:5000")
        out("SKIP", "SIGGET", "needs --pi")
        return
    base = pi.rstrip("/")
    s, b = http(base + "/health")
    if s == 200:
        out("PASS", "PIHEALTH", "Pi /health 200")
    elif s is None:
        out("FAIL", "PIHEALTH", "cannot reach the Pi (%s)" % b.decode(), "check --pi, that the Pi is on, and that you are on its LAN")
    else:
        out("FAIL", "PIHEALTH", "Pi /health answered %d" % s, "on the Pi: systemctl status agrisync-api")
    s, b = http(base + "/health/db")
    if s == 200 and jfield(b, "status") == "ok":
        out("PASS", "PIDB", "Pi /health/db ok")
    elif s is None:
        out("FAIL", "PIDB", "cannot reach the Pi (%s)" % b.decode(), "check --pi and your network")
    else:
        out("FAIL", "PIDB", "Pi /health/db answered %d" % s, "on the Pi: systemctl status mongod agrisync-api")
    try:
        key = open(keyfile, "rb").read(4096).decode("latin-1").strip() if keyfile else ""
    except OSError:
        key = ""
    if not re.fullmatch(r"[0-9a-f]{64}", key) or not re.fullmatch(r"[A-Za-z0-9-]{1,32}", device or ""):
        out("SKIP", "SIGGET", "needs a valid --key-file and --device (see the FAIL above)")
        return
    path = "%s?device=%s" % (signed, device)
    ts = int(time.time())
    sig = hmac.new(bytes.fromhex(key), ("%d." % ts).encode() + path.encode(), hashlib.sha256).hexdigest()
    s, b = http(base + path, {"X-Sig": "%d.%s" % (ts, sig)})
    if s == 200:
        out("PASS", "SIGGET", "signed GET accepted (200)")
    elif s == 404 and jfield(b, "error") == "nothing is on offer":
        out("PASS", "SIGGET", "signed GET accepted (404 nothing on offer: the signature was good)")
    elif s == 401 and jfield(b, "error") == "clock_skew":
        out("FAIL", "SIGGET", "401 clock_skew", "this Mac's clock is off by over 15 minutes: fix System Settings > General > Date & Time")
    elif s == 401:
        out("FAIL", "SIGGET", "401 unauthorized",
            "the Pi does not accept this key for %s: compare KEYFP with pi_check.sh and check the device id" % device)
    elif s is None:
        out("FAIL", "SIGGET", "cannot reach the Pi (%s)" % b.decode(), "check --pi and your network")
    else:
        out("FAIL", "SIGGET", "unexpected answer %d" % s, "check --signed-path matches the Pi's firmware manifest route")

def keys(a):
    header, kdir, fpfile = a
    try:
        text = open(header, encoding="latin-1").read()
    except OSError:
        out("FAIL", "KEYS-FIELD", "src/keys_pub.h not found", "generate the real keys and header: INSTALL.md 19.3-19.5")
        return
    arr, why = read_points(header)
    if arr is None:
        out("FAIL", "KEYS-FIELD", why, "generate the real keys and header: INSTALL.md 19.3-19.5")
        return
    names = ("RELEASE_PUB_K1", "RELEASE_PUB_K2", "SETTINGS_PUB")
    pts = {n: arr[n] for n in names if n in arr and len(arr[n]) == 65}
    test_fps = set()
    try:
        for ln in open(fpfile):
            for tok in ln.split("#")[0].split():
                if re.fullmatch(r"[0-9a-f]{16}", tok):
                    test_fps.add(tok)
    except OSError:
        pass
    fix = "generate the real keys and header: INSTALL.md 19.3-19.5"
    hit = [n for n, p in pts.items() if fp(p) in test_fps]
    if "AGRISYNC_KEYS_TEST" in text or re.search(r"TEST KEYS|BENCH KEYS", text, re.I):
        out("FAIL", "KEYS-FIELD", "keys_pub.h is marked as test keys", fix)
    elif "AGRISYNC_KEYS_FIELD" not in text:
        out("FAIL", "KEYS-FIELD", "keys_pub.h lacks AGRISYNC_KEYS_FIELD", fix)
    elif hit:
        out("FAIL", "KEYS-FIELD", "published test key in keys_pub.h: " + ",".join(hit), fix)
    elif len(pts) != 3:
        out("FAIL", "KEYS-FIELD", "keys_pub.h is missing a key point", fix)
    else:
        out("PASS", "KEYS-FIELD", "keys_pub.h is marked field keys and holds no known test key")
    if len(pts) == 3:
        if pts["RELEASE_PUB_K1"] == pts["RELEASE_PUB_K2"]:
            out("FAIL", "KEYS-DIFF", "release K1 and K2 are the same key",
                "K2 is the spare: generate a separate key, INSTALL.md 19.3-19.5")
        else:
            out("PASS", "KEYS-DIFF", "K1 and K2 differ")
    if not kdir:
        out("SKIP", "KEYS-MATCH", "no --keys-dir: pass --keys-dir ~/agrisync-keys")
        return
    from cryptography.hazmat.primitives import serialization as ser
    from cryptography.hazmat.primitives.asymmetric import ec
    bad = []
    for n, f in (("RELEASE_PUB_K1", "release_k1.pub.pem"), ("RELEASE_PUB_K2", "release_k2.pub.pem"),
                 ("SETTINGS_PUB", "settings_pub.pem")):
        try:
            pub = ser.load_pem_public_key(open(os.path.join(kdir, f), "rb").read())
            raw = pub.public_bytes(ser.Encoding.X962, ser.PublicFormat.UncompressedPoint)
        except (OSError, ValueError, TypeError):
            bad.append(f + " unreadable")
            continue
        if pts.get(n) != raw:
            bad.append(n + " differs from " + f)
    if bad:
        out("FAIL", "KEYS-MATCH", "; ".join(bad),
            "regenerate keys_pub.h from the .pub.pem files in --keys-dir, then rebuild (INSTALL.md 19.3-19.5)")
    else:
        out("PASS", "KEYS-MATCH", "keys_pub.h equals release_k1.pub.pem, release_k2.pub.pem, settings_pub.pem")


def main():
    cmd, args = sys.argv[1], sys.argv[2:]
    {"core": core, "bin": binsize, "release": release, "post": post, "keys": keys}[cmd](args)
main()
PYEOF

# a helper crash must show up as a FAIL, never as silence
hrun() {
  local o rc
  o=$(MC_TOOLS=$TOOLS "$PY" -I -B -c "$HELPER" "$@" 2>/dev/null); rc=$?
  if [ $rc -ne 0 ]; then
    emit FAIL "$1" "the python helper crashed (exit $rc)" "python3 -m pip install -r firmware/synthetic_wifi/tools/requirements.txt, then re-run"
  fi
  [ -n "$o" ] && relay <<<"$o"
}

hrun core "$MODE" "$DEVICE" "$KEYFILE" "$HEADER" "$SEQ0" "$FW" "$PISTATE"

bench_check() {
  local hits="" pat
  TMPD=${TMPD:-$(mktemp -d)}
  LC_ALL=C strings -a "$BIN_A" >"$TMPD/strings.txt" 2>/dev/null
  for pat in BENCH '***' ctor_abort setup_hang bad_host bad_chunk; do
    grep -qF -e "$pat" "$TMPD/strings.txt" && hits="$hits $pat"
  done
  if [ -z "$hits" ]; then
    emit PASS BENCH "Board A has no BENCH banner or fault names"
  else
    emit FAIL BENCH "Board A image contains:$hits" "this is a bench image: rebuild the field env: cd firmware/synthetic_wifi && pio run -e esp32dev (no BENCH_FAULT, not bench_wifi/cell_bench)"
  fi
}

pre_checks() {
  hrun bin BINA "$BIN_A" "$PROJECT" "$SLOT_A" "cd firmware/synthetic_wifi && pio run -e esp32dev"
  hrun bin BINB "$BIN_B" "$PROJECT_B" "$SLOT_B" "cd firmware/esp32cam_capture && pio run -e esp32cam"
  if [ -f "$BIN_A" ]; then bench_check; else emit FAIL BENCH "Board A firmware.bin not found" "build it: cd firmware/synthetic_wifi && pio run -e esp32dev"; fi
  if [ ! -f "$HEADER" ]; then
    emit FAIL KEYBANNER "src/keys_pub.h not found" "generate it: python3 tools/keys.py header --k1 .. --k2 .. --settings-pub .. --out src/keys_pub.h"
  elif grep -qiE 'TEST KEYS|BENCH KEYS' "$HEADER"; then
    emit FAIL KEYBANNER "keys_pub.h carries a TEST KEYS / BENCH KEYS banner" "regenerate it from the real keys: python3 tools/keys.py header --k1 \$KEYS/release_k1.pem --k2 \$KEYS/release_k2.pem --settings-pub \$KEYS/settings_pub.pem --out src/keys_pub.h"
  else
    emit PASS KEYBANNER "keys_pub.h has no test/bench banner"
  fi
  hrun keys "$HEADER" "$KEYS_DIR" "$TOOLS/test_key_fps.txt"
  if [ -n "$RELEASE" ]; then hrun release "$RELEASE" "$HEADER"; else emit SKIP REL "no --release DIR given"; fi
  if [ -n "$NVS" ]; then
    if o=$("$PY" -I -B "$TOOLS/provision.py" check "$NVS" 2>&1); then
      emit PASS NVS "provisioning image is valid"
    else
      emit FAIL NVS "provisioning image failed provision.py check: $(printf '%s' "$o" | tr '\n' ';' | cut -c1-160)" "rebuild it: AGRISYNC_HKEY_FILE=<key file> python3 tools/provision.py build"
    fi
  else
    emit SKIP NVS "no --nvs FILE given"
  fi
}

if [ "$MODE" = pre ] || [ "$MODE" = all ]; then pre_checks; fi
if [ "$MODE" = post ] || [ "$MODE" = all ]; then
  hrun post "$DEVICE" "$KEYFILE" "$PI" "$SIGNED_PATH"
fi

if [ "$FAILS" -eq 0 ]; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL n_fail=$FAILS"
exit 1
