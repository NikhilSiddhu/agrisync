"""PlatformIO pre-script (extra_scripts = pre:tools/build_env.py, every env): the build-time
firmware version, device id, cellular host and bench image settings, from the environment.

  FW_VERSION       default 1.7.0; must match ^1\\.7\\.[0-9]{1,3}$       -> FIRMWARE_VERSION="<v>"
  DEVICE_ID        default esp32-smoke-01; must match ^[A-Za-z0-9-]{1,32}$ -> DEVICE_ID="<id>"
  BENCH_FAULT      none (default) | ctor_abort | setup_hang | bad_host | bad_chunk
                   -> BENCH_FAULT_<NAME> (nothing at all for none)
  BENCH_CELL_HOST  a lower-case DNS hostname (cell_bench only) -> CELL_HOST="<host>" and
                   BENCH_CELL_HOST="<host>"; otherwise CELL_HOST="ingest.agrisync.tech"

What each env ($PIOENV) honours:
  esp32dev and any other env: the field. BENCH_FAULT must be unset, empty or none and
      BENCH_CELL_HOST unset, empty or none, or the build stops.
  bench_fs_selftest (the field build plus the B16 LittleFS self-test, TEST keys): as the field for
      BENCH_FAULT / BENCH_CELL_HOST, but BENCH_IMAGE is always defined, so its banner marks it and
      sign_release.py refuses it.
  bench_wifi: BENCH_FAULT optional; BENCH_CELL_HOST refused (WiFi does not use the cellular host).
  cell_bench (cellular bench image): BENCH_FAULT and BENCH_CELL_HOST optional, and BENCH_IMAGE
      is always defined, so the image says it is a bench image even with neither.
PROV_SEQ0 and CELL_APN are expanded into the compiler line by platformio.ini (${sysenv.*}), so a
space or quote in them would add flags of their own: when set, PROV_SEQ0 must be digits only
(1..4294967295, no leading zero) and CELL_APN letters, digits and . _ - (at most 63). Unset PROV_SEQ0
is refused by main.cpp (#ifndef PROV_SEQ0, static_assert >= 1). A field env (not bench_wifi,
cell_bench or bench_fs_selftest) also stops on an unset or empty CELL_APN (field_apn).
The banner marks a version or device id that took its default: "(default: FW_VERSION unset)".
A build flag from the environment (PLATFORMIO_BUILD_FLAGS and the like) naming BENCH_FAULT,
BENCH_IMAGE or BENCH_CELL_HOST stops the build in every env: those come only from here.

Any bad value stops the build with a message naming the variable. An unset or empty variable
takes its default. The fault images are for the T18/T19 bench only (main.cpp, #if BENCH_FAULT_*):
a field build carries no fault code, and test/fault_guard_check.py proves it.

Field keys (every env but bench_wifi, cell_bench and bench_fs_selftest): keys_pub.h in the source dir
the build compiles ($PROJECT_SRC_DIR, normally src/; comments ignored) must be a
FIELD header (keys.py header --field: #define AGRISYNC_KEYS_FIELD 1, no AGRISYNC_KEYS_TEST), with
three distinct points none of which is in tools/test_key_fps.txt (the TEST and bench keys), and
AGRISYNC_KEYS_DIR must name the dir whose release_k1.pub.pem, release_k2.pub.pem and settings_pub.pem
are those points. Only public PEMs are read. Otherwise the build stops (INSTALL.md 19.3-19.5).

Bench image commands (with the usual PROV_SEQ0 / CELL_APN exports):
  FW_VERSION=1.7.2 BENCH_FAULT=ctor_abort pio run -e cell_bench                 (R6 at T19)
  BENCH_CELL_HOST=bench.example.org pio run -e cell_bench                       (B-runs over 4G)
"""
import base64
import binascii
import hashlib
import os
import re
import sys

DEFAULT_VERSION = "1.7.0"
DEFAULT_DEVICE = "esp32-smoke-01"
FIELD_CELL_HOST = "ingest.agrisync.tech"
FAULTS = ("none", "ctor_abort", "setup_hang", "bad_host", "bad_chunk")
FAULT_ENVS = ("bench_wifi", "cell_bench")   # the only envs that honour BENCH_FAULT
HOST_ENVS = ("cell_bench",)                 # the only env that honours BENCH_CELL_HOST
IMAGE_ENVS = ("cell_bench", "bench_fs_selftest")   # always define BENCH_IMAGE (cellular TEST-key images)
VERSION_RE = re.compile(r"1\.7\.[0-9]{1,3}")
DEVICE_RE = re.compile(r"[A-Za-z0-9-]{1,32}")
_LABEL = r"[a-z0-9](?:[a-z0-9-]*[a-z0-9])?"
HOST_RE = re.compile(r"(?=.{1,63}\Z)%s(?:\.%s)+" % (_LABEL, _LABEL))
PROV_SEQ0_RE = re.compile(r"[1-9][0-9]{0,9}")
APN_RE = re.compile(r"[A-Za-z0-9._-]{1,63}")
BENCH_FLAG_RE = re.compile(r"BENCH_(?:FAULT|IMAGE|CELL_HOST)")
TEST_KEY_ENVS = ("bench_wifi", "cell_bench", "bench_fs_selftest")   # may carry the TEST keys
KEY_FILES = (("RELEASE_PUB_K1", "release_k1.pub.pem"), ("RELEASE_PUB_K2", "release_k2.pub.pem"),
             ("SETTINGS_PUB", "settings_pub.pem"))
# DER SubjectPublicKeyInfo of a P-256 key, up to its 65-byte uncompressed point.
P256_SPKI = bytes.fromhex("3059301306072a8648ce3d020106082a8648ce3d030107034200")
KEYS_HELP = "the field keys (INSTALL.md 19.3-19.5)"


class BuildEnvError(ValueError):
    pass


def _unset(v):
    return v in (None, "", "none")


def flag_vars(environ):
    """Names of the PLATFORMIO_*FLAGS* variables in environ that name a bench macro."""
    return sorted(k for k, v in environ.items()
                  if k.startswith("PLATFORMIO_") and "FLAGS" in k and BENCH_FLAG_RE.search(v or ""))


def resolve(environ, pioenv=None):
    """The checked build settings for env pioenv from an environment mapping. Raises BuildEnvError."""
    for k in flag_vars(environ):
        raise BuildEnvError("%s names a bench macro (BENCH_FAULT/BENCH_IMAGE/BENCH_CELL_HOST): bench "
                            "images come only from BENCH_FAULT / BENCH_CELL_HOST and the env; unset %s" % (k, k))
    seq0 = environ.get("PROV_SEQ0")
    if seq0 and not (PROV_SEQ0_RE.fullmatch(seq0) and seq0.isascii() and int(seq0) <= 0xFFFFFFFF):
        raise BuildEnvError("PROV_SEQ0=%r must be digits only, 1..4294967295 with no leading zero "
                            "(the Pi's next_seq): it is pasted into the compiler line" % seq0)
    apn = environ.get("CELL_APN")
    if apn and not (APN_RE.fullmatch(apn) and apn.isascii()):
        raise BuildEnvError("CELL_APN=%r must be 1-63 of A-Z a-z 0-9 . _ - (e.g. jionet): it is pasted "
                            "into the compiler line" % apn)
    version = environ.get("FW_VERSION") or DEFAULT_VERSION
    if not VERSION_RE.fullmatch(version):
        raise BuildEnvError(
            "FW_VERSION=%r is not a 1.7 version: it must match ^1\\.7\\.[0-9]{1,3}$ (e.g. 1.7.2)" % version)
    fault = environ.get("BENCH_FAULT") or "none"
    if fault != "none" and pioenv not in FAULT_ENVS:
        raise BuildEnvError("BENCH_FAULT=%r in env %s: a field env never takes a bench fault; build it with "
                            "-e cell_bench (or bench_wifi), or unset BENCH_FAULT" % (fault, pioenv))
    if fault not in FAULTS:
        raise BuildEnvError("BENCH_FAULT=%r is not one of: %s" % (fault, ", ".join(FAULTS)))
    host = environ.get("BENCH_CELL_HOST")
    if _unset(host):
        host = None
    elif pioenv not in HOST_ENVS:
        raise BuildEnvError("BENCH_CELL_HOST=%r in env %s: only -e cell_bench takes a bench host; "
                            "unset BENCH_CELL_HOST" % (host, pioenv))
    elif not HOST_RE.fullmatch(host):
        raise BuildEnvError("BENCH_CELL_HOST=%r must be a lower-case DNS hostname: labels of a-z 0-9 '-' "
                            "(no leading or trailing '-'), at least one dot, at most 63 characters, "
                            "no port, no scheme, no trailing dot" % host)
    elif fault == "bad_host":
        raise BuildEnvError("BENCH_FAULT=bad_host replaces the host; unset BENCH_CELL_HOST")
    device = environ.get("DEVICE_ID") or DEFAULT_DEVICE
    if not DEVICE_RE.fullmatch(device):
        raise BuildEnvError("DEVICE_ID=%r must match ^[A-Za-z0-9-]{1,32}$" % device)
    return {"version": version, "fault": fault, "device": device, "host": host,
            "image": pioenv in IMAGE_ENVS}


def defines(cfg, stringify):
    """CPPDEFINES for cfg. stringify turns a value into a C string literal for the compiler line."""
    out = [("FIRMWARE_VERSION", stringify(cfg["version"])), ("DEVICE_ID", stringify(cfg["device"])),
           ("CELL_HOST", stringify(cfg["host"] or FIELD_CELL_HOST))]
    if cfg["image"]:
        out.append(("BENCH_IMAGE", 1))
    if cfg["host"]:
        out.append(("BENCH_CELL_HOST", stringify(cfg["host"])))
    if cfg["fault"] != "none":
        out.append(("BENCH_FAULT_" + cfg["fault"].upper(), 1))
    return out


def banner(cfg, pioenv, environ):
    """The build-log line: what this image is, with defaulted values and bench images marked."""
    def val(name, var, v):
        return "%s=%s%s" % (name, v, "" if environ.get(var) else " (default: %s unset)" % var)
    out = "build_env.py: %s %s %s" % (pioenv, val("FIRMWARE_VERSION", "FW_VERSION", cfg["version"]),
                                      val("DEVICE_ID", "DEVICE_ID", cfg["device"]))
    if cfg["image"]:
        out += "  *** BENCH IMAGE: not a field image ***"
    if cfg["host"]:
        out += "  *** BENCH HOST %s ***" % cfg["host"]
    if cfg["fault"] != "none":
        out += "  *** BENCH FAULT %s: not a field image ***" % cfg["fault"]
    return out


def key_fp(point):
    """sha256-16: the first 16 hex digits of sha256(65-byte point), as tools/mac_check.sh prints it."""
    return hashlib.sha256(point).hexdigest()[:16]


def parse_denylist(text):
    """tools/test_key_fps.txt: one "<sha256-16> <label>" per line; # comments and blanks skipped."""
    out = set()
    for n, line in enumerate(text.splitlines(), 1):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        fp = line.split()[0].lower()
        if not re.fullmatch(r"[0-9a-f]{16}", fp):
            raise BuildEnvError("test_key_fps.txt line %d is not a sha256-16 fingerprint" % n)
        out.add(fp)
    return out


def strip_c_comments(text):
    """text with // (and its backslash-continued lines) and /* */ comments blanked, newlines kept."""
    return re.sub(r"/\*.*?(?:\*/|\Z)|//(?:[^\n\\]|\\.)*", lambda m: "\n" * m.group(0).count("\n"),
                  text, flags=re.S)


def header_points(text):
    """{name: 65-byte point} for each `NAME[65] = { 0x.., ... };` in keys_pub.h, comments ignored."""
    text = strip_c_comments(text)
    out = {}
    for name, _ in KEY_FILES:
        m = re.search(r"\b%s\s*\[\s*65\s*\]\s*=\s*\{([^}]*)\}" % name, text)
        if not m:
            continue
        b = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{1,2})\b", m.group(1)))
        if len(b) == 65 and b[0] == 4:
            out[name] = b
    return out


def pem_point(path):
    """The 65-byte point of a P-256 public-key PEM (no cryptography needed)."""
    with open(path) as f:
        text = f.read()
    m = re.search(r"-----BEGIN PUBLIC KEY-----(.*?)-----END PUBLIC KEY-----", text, re.S)
    if not m:
        raise BuildEnvError("%s is not a public-key PEM" % os.path.basename(path))
    try:
        der = base64.b64decode("".join(m.group(1).split()), validate=True)
    except (binascii.Error, ValueError):
        raise BuildEnvError("%s is not valid base64" % os.path.basename(path))
    if len(der) != 91 or not der.startswith(P256_SPKI) or der[26] != 4:
        raise BuildEnvError("%s is not a P-256 public key" % os.path.basename(path))
    return der[26:]


def field_apn(pioenv, environ):
    """Stop a field build (every TRANSPORT=2 env but the bench ones) with no valid CELL_APN: the modem
    would register with APN "" (platformio.ini pastes ${sysenv.CELL_APN} as is). None when it may go on."""
    if pioenv in TEST_KEY_ENVS:
        return None
    apn = environ.get("CELL_APN")
    if not apn:
        raise BuildEnvError("%s: CELL_APN is unset or empty: a field image needs the SIM's APN "
                            "(export CELL_APN=jionet, or airtelgprs.com for Airtel)" % pioenv)
    if not (APN_RE.fullmatch(apn) and apn.isascii()):
        raise BuildEnvError("%s: CELL_APN=%r must be 1-63 of A-Z a-z 0-9 . _ -" % (pioenv, apn))
    return None


def field_keys(pioenv, environ, project_dir, src_dir=None):
    """Stop a field build that does not carry the field keys. None when the env may go on. src_dir is the
    dir the build compiles ($PROJECT_SRC_DIR: src_dir / PLATFORMIO_SRC_DIR move it); default project/src."""
    if pioenv in TEST_KEY_ENVS:
        return None
    try:
        _field_keys(environ, project_dir, src_dir or os.path.join(project_dir, "src"))
    except BuildEnvError as e:
        raise BuildEnvError("%s: %s. Make and use %s; bench envs (%s) build with the TEST header"
                            % (pioenv, e, KEYS_HELP, ", ".join(TEST_KEY_ENVS)))
    return None


def _field_keys(environ, project_dir, src_dir):
    with open(os.path.join(project_dir, src_dir, "keys_pub.h")) as f:
        text = strip_c_comments(f.read())
    if re.search(r"^\s*#\s*define\s+AGRISYNC_KEYS_TEST\b", text, re.M):
        raise BuildEnvError("src/keys_pub.h holds TEST keys (AGRISYNC_KEYS_TEST)")
    if not re.search(r"^\s*#\s*define\s+AGRISYNC_KEYS_FIELD\s+1\s*$", text, re.M):
        raise BuildEnvError("src/keys_pub.h is not a field header (no #define AGRISYNC_KEYS_FIELD 1)")
    points = header_points(text)
    for name, _ in KEY_FILES:
        if name not in points:
            raise BuildEnvError("src/keys_pub.h has no 65-byte point %s" % name)
    if len(set(points.values())) != len(points):
        raise BuildEnvError("src/keys_pub.h uses the same key twice (K1, K2 and SETTINGS must differ)")
    try:
        with open(os.path.join(project_dir, "tools", "test_key_fps.txt")) as f:
            deny = parse_denylist(f.read())
    except OSError:
        raise BuildEnvError("tools/test_key_fps.txt (the TEST key denylist) is missing")
    for name, _ in KEY_FILES:
        if key_fp(points[name]) in deny:
            raise BuildEnvError("src/keys_pub.h %s is a TEST or bench key (tools/test_key_fps.txt)" % name)
    kd = environ.get("AGRISYNC_KEYS_DIR")
    if not kd:
        raise BuildEnvError("AGRISYNC_KEYS_DIR is not set (the dir of the field public PEMs)")
    if not os.path.isdir(kd):
        raise BuildEnvError("AGRISYNC_KEYS_DIR is not a directory")
    for name, fn in KEY_FILES:
        path = os.path.join(kd, fn)
        if not os.path.isfile(path):
            raise BuildEnvError("AGRISYNC_KEYS_DIR has no %s" % fn)
        if pem_point(path) != points[name]:
            raise BuildEnvError("src/keys_pub.h %s is not AGRISYNC_KEYS_DIR's %s" % (name, fn))


def apply(env, environ):
    pioenv = env["PIOENV"]
    try:
        cfg = resolve(environ, pioenv)
        field_apn(pioenv, environ)
        field_keys(pioenv, environ, env["PROJECT_DIR"], env.subst("$PROJECT_SRC_DIR"))
    except BuildEnvError as e:
        sys.stderr.write("build_env.py: %s\n" % e)
        env.Exit(1)
        return None
    env.Append(CPPDEFINES=defines(cfg, env.StringifyMacro))
    print(banner(cfg, pioenv, environ))
    return cfg


try:
    Import("env")  # noqa: F821 (SCons builtin, only defined inside a PlatformIO build)
except NameError:
    env = None
if env is not None:
    apply(env, os.environ)
