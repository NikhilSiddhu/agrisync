"""PlatformIO pre-script (extra_scripts = pre:tools/build_env.py, every env): the build-time
firmware version, device id and bench fault image, from the environment.

  FW_VERSION   default 1.7.0; must match ^1\\.7\\.[0-9]{1,3}$       -> FIRMWARE_VERSION="<v>"
  DEVICE_ID    default esp32-smoke-01; must match ^[A-Za-z0-9-]{1,32}$ -> DEVICE_ID="<id>"
  BENCH_FAULT  none (default) | ctor_abort | setup_hang | bad_host | bad_chunk
               -> BENCH_FAULT_<NAME> (nothing at all for none)

Any other value stops the build with a message naming the variable. An unset or empty variable
takes its default. The fault images are for the T18/T19 bench only (main.cpp, #if BENCH_FAULT_*):
a default build carries no fault code, and test/fault_guard_check.py proves it.

Bench image commands (with the usual PROV_SEQ0 / CELL_APN exports):
  FW_VERSION=1.7.2 BENCH_FAULT=ctor_abort pio run -e esp32dev
"""
import os
import re
import sys

DEFAULT_VERSION = "1.7.0"
DEFAULT_DEVICE = "esp32-smoke-01"
FAULTS = ("none", "ctor_abort", "setup_hang", "bad_host", "bad_chunk")
VERSION_RE = re.compile(r"1\.7\.[0-9]{1,3}")
DEVICE_RE = re.compile(r"[A-Za-z0-9-]{1,32}")


class BuildEnvError(ValueError):
    pass


def resolve(environ):
    """The checked build settings from an environment mapping. Raises BuildEnvError."""
    version = environ.get("FW_VERSION") or DEFAULT_VERSION
    if not VERSION_RE.fullmatch(version):
        raise BuildEnvError(
            "FW_VERSION=%r is not a 1.7 version: it must match ^1\\.7\\.[0-9]{1,3}$ (e.g. 1.7.2)" % version)
    fault = environ.get("BENCH_FAULT") or "none"
    if fault not in FAULTS:
        raise BuildEnvError("BENCH_FAULT=%r is not one of: %s" % (fault, ", ".join(FAULTS)))
    device = environ.get("DEVICE_ID") or DEFAULT_DEVICE
    if not DEVICE_RE.fullmatch(device):
        raise BuildEnvError("DEVICE_ID=%r must match ^[A-Za-z0-9-]{1,32}$" % device)
    return {"version": version, "fault": fault, "device": device}


def defines(cfg, stringify):
    """CPPDEFINES for cfg. stringify turns a value into a C string literal for the compiler line."""
    out = [("FIRMWARE_VERSION", stringify(cfg["version"])), ("DEVICE_ID", stringify(cfg["device"]))]
    if cfg["fault"] != "none":
        out.append(("BENCH_FAULT_" + cfg["fault"].upper(), 1))
    return out


def apply(env, environ):
    try:
        cfg = resolve(environ)
    except BuildEnvError as e:
        sys.stderr.write("build_env.py: %s\n" % e)
        env.Exit(1)
        return None
    env.Append(CPPDEFINES=defines(cfg, env.StringifyMacro))
    banner = "build_env.py: FIRMWARE_VERSION=%s DEVICE_ID=%s" % (cfg["version"], cfg["device"])
    if cfg["fault"] != "none":
        banner += "  *** BENCH FAULT %s: not a field image ***" % cfg["fault"]
    print(banner)
    return cfg


try:
    Import("env")  # noqa: F821 (SCons builtin, only defined inside a PlatformIO build)
except NameError:
    env = None
if env is not None:
    apply(env, os.environ)
