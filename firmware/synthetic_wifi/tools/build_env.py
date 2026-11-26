"""PlatformIO pre-script (extra_scripts = pre:tools/build_env.py, every env): the build-time
firmware version, device id, cellular host and bench image settings, from the environment.

  FW_VERSION       default 1.7.0; must match ^1\\.7\\.[0-9]{1,3}$       -> FIRMWARE_VERSION="<v>"
  DEVICE_ID        default esp32-smoke-01; must match ^[A-Za-z0-9-]{1,32}$ -> DEVICE_ID="<id>"
  BENCH_FAULT      none (default) | ctor_abort | setup_hang | bad_host | bad_chunk
                   -> BENCH_FAULT_<NAME> (nothing at all for none)
  BENCH_CELL_HOST  a lower-case DNS hostname (cell_bench only) -> CELL_HOST="<host>" and
                   BENCH_CELL_HOST="<host>"; otherwise CELL_HOST="ingest.agrisync.tech"

What each env ($PIOENV) honours:
  esp32dev, bench_fs_selftest and any other env: the field. BENCH_FAULT must be unset, empty or
      none and BENCH_CELL_HOST unset, empty or none, or the build stops.
  bench_wifi: BENCH_FAULT optional; BENCH_CELL_HOST refused (WiFi does not use the cellular host).
  cell_bench (cellular bench image): BENCH_FAULT and BENCH_CELL_HOST optional, and BENCH_IMAGE
      is always defined, so the image says it is a bench image even with neither.
PROV_SEQ0 and CELL_APN are expanded into the compiler line by platformio.ini (${sysenv.*}), so a
space or quote in them would add flags of their own: when set, PROV_SEQ0 must be digits only
(1..4294967295, no leading zero) and CELL_APN letters, digits and . _ - (at most 63). Unset PROV_SEQ0
is refused by main.cpp (#ifndef PROV_SEQ0, static_assert >= 1).
The banner marks a version or device id that took its default: "(default: FW_VERSION unset)".
A build flag from the environment (PLATFORMIO_BUILD_FLAGS and the like) naming BENCH_FAULT,
BENCH_IMAGE or BENCH_CELL_HOST stops the build in every env: those come only from here.

Any bad value stops the build with a message naming the variable. An unset or empty variable
takes its default. The fault images are for the T18/T19 bench only (main.cpp, #if BENCH_FAULT_*):
a field build carries no fault code, and test/fault_guard_check.py proves it.

Bench image commands (with the usual PROV_SEQ0 / CELL_APN exports):
  FW_VERSION=1.7.2 BENCH_FAULT=ctor_abort pio run -e cell_bench                 (R6 at T19)
  BENCH_CELL_HOST=bench.example.org pio run -e cell_bench                       (B-runs over 4G)
"""
import os
import re
import sys

DEFAULT_VERSION = "1.7.0"
DEFAULT_DEVICE = "esp32-smoke-01"
FIELD_CELL_HOST = "ingest.agrisync.tech"
FAULTS = ("none", "ctor_abort", "setup_hang", "bad_host", "bad_chunk")
FAULT_ENVS = ("bench_wifi", "cell_bench")   # the only envs that honour BENCH_FAULT
HOST_ENVS = ("cell_bench",)                 # the only env that honours BENCH_CELL_HOST
IMAGE_ENVS = ("cell_bench",)                # always define BENCH_IMAGE
VERSION_RE = re.compile(r"1\.7\.[0-9]{1,3}")
DEVICE_RE = re.compile(r"[A-Za-z0-9-]{1,32}")
_LABEL = r"[a-z0-9](?:[a-z0-9-]*[a-z0-9])?"
HOST_RE = re.compile(r"(?=.{1,63}\Z)%s(?:\.%s)+" % (_LABEL, _LABEL))
PROV_SEQ0_RE = re.compile(r"[1-9][0-9]{0,9}")
APN_RE = re.compile(r"[A-Za-z0-9._-]{1,63}")
BENCH_FLAG_RE = re.compile(r"BENCH_(?:FAULT|IMAGE|CELL_HOST)")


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


def apply(env, environ):
    pioenv = env["PIOENV"]
    try:
        cfg = resolve(environ, pioenv)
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
