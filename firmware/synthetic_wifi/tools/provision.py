#!/usr/bin/env python3
"""Desk provisioning for AgriSync firmware 1.7 Board A: the device key and the Cloudflare Access token.

  provision.py newkey OUT_FILE
      Make a fresh 32-byte device key (64 hex) in OUT_FILE, mode 0600. Refuses an existing file and
      any path inside a git work tree.

  provision.py build [--env esp32dev] [--partitions PATH]
      Build an NVS image for namespace "ps17" and print how to flash it. Secrets come ONLY from the
      environment, never argv (argv leaks to shell history and ps):
        AGRISYNC_HKEY_FILE   path to a 0600 file holding the 64-hex device key   (required)
        AGRISYNC_CF_FILE     path to a 0600 file of exactly two lines: the Cloudflare Access
                             service token id, then its secret                    (optional)
      Without AGRISYNC_CF_FILE the image holds the hkey only and `contents:` says so. The old
      AGRISYNC_CF_ID / AGRISYNC_CF_SECRET variables are gone; if either is set, build refuses.
      The image replaces the WHOLE nvs partition: first provisioning only (see the WARNING line).
      The nvs offset and size are read from .pio/build/<env>/partitions.bin.

  provision.py check IMAGE
      Report which ps17 keys an image holds and whether they pass the firmware's tests. No values.

  provision.py clean IMAGE
      Overwrite the image with zeros, unlink it, remove its temp directory.

Firmware rules this mirrors (src/main.cpp hex64, src/modem.h tokenOk and loadAccess):
  ps17/hkey          string, exactly 64 hex digits (isxdigit, so either case; stored lower-case)
  ps17/cfid, cfsec   strings, 1..47 and 1..79 chars, each 0x21..0x7E, no '"' or '\\'; both or neither

No secret, nor any piece of one, is ever printed. Errors name the variable, never the value.
The image holds the key in clear text: delete it as soon as it is flashed.
`clean` zeroing is best-effort only (APFS and SSD wear levelling can keep old blocks). The real
protection is that the image only ever lives in a 0700 temp directory and is deleted right after
flashing.
"""
import argparse
import io
import os
import re
import secrets
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zlib

NS = "ps17"
TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)  # firmware/synthetic_wifi
TMP_PREFIX = "agrisync-prov-"

CF_ID_CAP = 48   # char _cfId[48]  (modem.h)
CF_SEC_CAP = 80  # char _cfSec[80]
PAGE = 4096
MIN_NVS = 3 * PAGE  # the nvs library needs at least three pages

ENV_KEYFILE = "AGRISYNC_HKEY_FILE"
ENV_CF_FILE = "AGRISYNC_CF_FILE"
OLD_ENV_CF = ("AGRISYNC_CF_ID", "AGRISYNC_CF_SECRET")  # removed: refused loudly
ENV_CF_ID, ENV_CF_SEC = OLD_ENV_CF  # names used in validate_cf messages


class ProvisionError(Exception):
    """A refusal. The message may name a variable or a path, never a secret."""


# ------------------------------------------------------------------ validation (mirrors the firmware)

_HEX = set("0123456789abcdefABCDEF")


def validate_hkey(k):
    """hex64() in main.cpp: exactly 64 isxdigit chars. Returns the lower-case form."""
    if not isinstance(k, str) or len(k) != 64 or any(c not in _HEX for c in k):
        raise ProvisionError("device key must be exactly 64 hex digits")
    return k.lower()


def _token_ok(v, cap):
    """tokenOk() in modem.h."""
    if not isinstance(v, str) or len(v) == 0 or len(v) >= cap:
        return False
    return all(0x21 <= ord(c) <= 0x7E and c not in '"\\' for c in v)


def validate_cf(cf_id, cf_sec):
    """None when both are empty or absent; (id, secret) when both are valid; otherwise a refusal."""
    if not cf_id and not cf_sec:
        return None
    if not cf_id:
        raise ProvisionError(f"{ENV_CF_FILE}: the id line is empty")
    if not cf_sec:
        raise ProvisionError(f"{ENV_CF_FILE}: the secret line is empty")
    if not _token_ok(cf_id, CF_ID_CAP):
        raise ProvisionError(f"{ENV_CF_FILE}: the id (line 1) must be 1-{CF_ID_CAP - 1} printable ASCII chars, no space, quote or backslash")
    if not _token_ok(cf_sec, CF_SEC_CAP):
        raise ProvisionError(f"{ENV_CF_FILE}: the secret (line 2) must be 1-{CF_SEC_CAP - 1} printable ASCII chars, no space, quote or backslash")
    return cf_id, cf_sec


# ------------------------------------------------------------------ partition table

def partitions_path(env):
    if not env or env in (".", "..") or "/" in env or "\\" in env or "\0" in env:
        raise ProvisionError("--env must be a plain PlatformIO environment name")
    return os.path.join(PROJECT_DIR, ".pio", "build", env, "partitions.bin")


def find_nvs(table):
    """(offset, size) of the data/nvs partition in a built partitions.bin (32-byte entries, magic 0xAA50)."""
    if len(table) < 32:
        raise ProvisionError("partition table is empty or truncated")
    found = None
    for pos in range(0, len(table) - 31, 32):
        ent = table[pos:pos + 32]
        magic = struct.unpack_from("<H", ent, 0)[0]
        if magic != 0xAA50:
            if magic in (0xEBEB, 0xFFFF):  # md5 record or end of table
                break
            raise ProvisionError("partition table has a bad entry (not a partitions.bin?)")
        ptype, subtype, off, size = struct.unpack_from("<BBII", ent, 2)
        name = ent[12:28].split(b"\0", 1)[0]
        if ptype == 1 and subtype == 2 and name == b"nvs":
            found = (off, size)
            break
    if found is None:
        raise ProvisionError("partition table has no nvs partition (data/nvs)")
    off, size = found
    if size % PAGE or off % PAGE:
        raise ProvisionError("nvs partition is not 4 KB aligned")
    if size < MIN_NVS:
        raise ProvisionError(f"nvs partition (0x{size:x}) is too small: the image would not fit (needs 0x{MIN_NVS:x})")
    return off, size


# ------------------------------------------------------------------ image build and read-back

def build_nvs_image(hkey, cf_id, cf_sec, size):
    """The full-partition NVS image: namespace ps17 with hkey (and cfid, cfsec when given), all strings."""
    key = validate_hkey(hkey)
    cf = validate_cf(cf_id, cf_sec)
    from esp_idf_nvs_partition_gen import nvs_partition_gen as gen
    buf = io.BytesIO()
    try:
        nv = gen.nvs_open(buf, size - PAGE, gen.Page.VERSION2)  # one page is held back for the reserved page
        gen.write_entry(nv, NS, "namespace", "", "")
        gen.write_entry(nv, "hkey", "data", "string", key)
        if cf:
            gen.write_entry(nv, "cfid", "data", "string", cf[0])
            gen.write_entry(nv, "cfsec", "data", "string", cf[1])
        gen.nvs_close(nv)
    except (gen.InsufficientSizeError, gen.PageFullError):
        raise ProvisionError("the image would not fit in the nvs partition")
    out = buf.getvalue()
    if len(out) != size:
        raise ProvisionError("generated image has the wrong size")
    return out


_T_U8, _T_STR = 0x01, 0x21
_TYPE_NAMES = {0x01: "u8", 0x02: "u16", 0x04: "u32", 0x08: "u64", 0x11: "i8", 0x12: "i16", 0x14: "i32",
               0x18: "i64", 0x21: "string", 0x41: "blob", 0x42: "blob_data", 0x48: "blob_idx"}


def _records(img):
    """Yield (namespace, key, type_code, payload_bytes) for every written entry in an NVS image."""
    if len(img) < PAGE or len(img) % PAGE:
        raise ProvisionError("not an NVS image (size is not a whole number of 4 KB pages)")
    names = {}
    recs = []
    live_pages = 0
    for pg in range(0, len(img), PAGE):
        page = img[pg:pg + PAGE]
        state = struct.unpack_from("<I", page, 0)[0]
        if state == 0xFFFFFFFF:
            continue
        if state not in (0xFFFFFFFE, 0xFFFFFFFC, 0xFFFFFFF8):
            raise ProvisionError("not an NVS image (bad page state)")
        live_pages += 1
        bitmap = page[32:64]
        i = 0
        while i < 126:
            st = (bitmap[i // 4] >> (2 * (i % 4))) & 3
            if st != 2:
                i += 1
                continue
            e = page[64 + 32 * i:64 + 32 * i + 32]
            ns, typ, span = e[0], e[1], e[2]
            hdr_crc = struct.unpack_from("<I", e, 4)[0]
            if zlib.crc32(e[0:4] + e[8:32], 0xFFFFFFFF) != hdr_crc:
                raise ProvisionError("NVS entry failed its CRC")
            key = e[8:24].split(b"\0", 1)[0].decode("ascii", "replace")
            data = e[24:32]
            payload = b""
            if typ == _T_STR:
                size = struct.unpack_from("<H", data, 0)[0]
                dcrc = struct.unpack_from("<I", data, 4)[0]
                start = 64 + 32 * (i + 1)
                payload = page[start:start + 32 * (span - 1)][:size]
                if len(payload) != size or zlib.crc32(payload, 0xFFFFFFFF) != dcrc:
                    raise ProvisionError("NVS string failed its CRC")
            else:
                payload = data
            if ns == 0 and typ == _T_U8:
                names[data[0]] = key
            else:
                recs.append((ns, key, typ, payload))
            i += max(span, 1)
    if not live_pages:
        raise ProvisionError("not an NVS image (no written page)")
    return [(names.get(ns, f"#{ns}"), k, t, p) for ns, k, t, p in recs]


def read_nvs_image(img):
    """{namespace: {key: (type_name, value)}}; strings decode like Preferences::getString (NUL dropped)."""
    out = {}
    for ns, key, typ, payload in _records(img):
        if typ == _T_STR:
            val = payload.rstrip(b"\0").decode("utf-8", "replace")
        else:
            val = payload
        out.setdefault(ns, {})[key] = (_TYPE_NAMES.get(typ, f"0x{typ:02x}"), val)
    return out


def raw_string_size(img, ns, key):
    """The stored length of a string including its NUL, as written in the entry."""
    for n, k, t, p in _records(img):
        if n == ns and k == key and t == _T_STR:
            return len(p)
    raise ProvisionError(f"{ns}/{key} not found")


# ------------------------------------------------------------------ secret inputs

def _read_secret_file(path, var, limit=513):
    """Bytes of a secret file: regular file (no symlink), owner-only mode, small. Errors name var."""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
    except OSError as e:
        raise ProvisionError(f"{var}: cannot open the file ({e.strerror})")
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise ProvisionError(f"{var}: not a regular file")
        if st.st_mode & 0o077:
            raise ProvisionError(
                f"{var}: file mode is {stat.S_IMODE(st.st_mode):04o}; make it owner-only (chmod 600)")
        return os.read(fd, limit)
    finally:
        os.close(fd)


def read_key_file(path):
    """The hex key from AGRISYNC_HKEY_FILE: one line, LF or CRLF ending allowed."""
    raw = _read_secret_file(path, ENV_KEYFILE, 257)
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError:
        raise ProvisionError(f"{ENV_KEYFILE}: the file must hold exactly 64 hex digits")
    if text.endswith("\r\n"):
        text = text[:-2]
    elif text.endswith("\n"):
        text = text[:-1]
    try:
        return validate_hkey(text)
    except ProvisionError:
        raise ProvisionError(f"{ENV_KEYFILE}: the file must hold exactly 64 hex digits (one line)")


def read_cf_file(path):
    """(id, secret) from AGRISYNC_CF_FILE: exactly two non-empty lines, one trailing newline allowed."""
    raw = _read_secret_file(path, ENV_CF_FILE)
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError:
        raise ProvisionError(f"{ENV_CF_FILE}: the file must be two printable ASCII lines")
    text = text.replace("\r\n", "\n")
    if text.endswith("\n"):
        text = text[:-1]
    lines = text.split("\n")
    if len(lines) != 2 or not lines[0] or not lines[1]:
        raise ProvisionError(f"{ENV_CF_FILE}: the file must be exactly two non-empty lines (id, then secret)")
    cf = validate_cf(lines[0], lines[1])
    return cf


def _inputs(environ):
    path = environ.get(ENV_KEYFILE)
    if not path:
        raise ProvisionError(f"{ENV_KEYFILE} is not set (path to the file holding the 64-hex device key)")
    for old in OLD_ENV_CF:
        if environ.get(old) is not None:
            raise ProvisionError(f"{old} is no longer used: put the token in a 0600 file and set {ENV_CF_FILE}")
    key = read_key_file(path)
    cf_path = environ.get(ENV_CF_FILE)
    cf = read_cf_file(cf_path) if cf_path else None
    return key, cf


# ------------------------------------------------------------------ subcommands

def cmd_build(args, environ, out):
    ptab = args.partitions or partitions_path(args.env)
    try:
        with open(ptab, "rb") as f:
            table = f.read(0x1000)
    except OSError as e:
        raise ProvisionError(f"cannot read the partition table {ptab} ({e.strerror}); build the firmware first")
    offset, size = find_nvs(table)
    key, cf = _inputs(environ)
    img = build_nvs_image(key, cf[0] if cf else None, cf[1] if cf else None, size)
    d = tempfile.mkdtemp(prefix=TMP_PREFIX)  # 0700
    path = os.path.join(d, "nvs_ps17.bin")
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "wb") as f:
            f.write(img)
        os.chmod(path, 0o600)
    except BaseException:
        shutil.rmtree(d, ignore_errors=True)
        raise
    print(f"image: {path}", file=out)
    print(f"offset: 0x{offset:x}", file=out)
    print(f"size: 0x{size:x}", file=out)
    if cf:
        print("contents: hkey + cf token", file=out)
    else:
        print("contents: hkey only (NO CF token: uploads through Cloudflare Access will get 401)", file=out)
    print("WARNING: flashing this image erases the WHOLE nvs partition: seq_hi, settings, pcal, the OTA flags, "
          "boots and Wi-Fi data. First provisioning only (after a full erase); never flash it onto a unit in "
          "service before its queue is drained and PROV_SEQ0 is taken.", file=out)
    print(f"python -m esptool --chip esp32 --port <PORT> write_flash 0x{offset:x} {shlex.quote(path)}", file=out)
    print(f"The image holds the key in clear text: delete it after flashing: "
          f"provision.py clean {shlex.quote(path)}", file=out)
    return 0


def _inside_git(directory):
    """True inside a work tree, inside a .git directory, or inside a bare repo."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    for flag in ("--is-inside-work-tree", "--is-inside-git-dir"):
        try:
            r = subprocess.run(["git", "rev-parse", flag], cwd=directory, env=env,
                               capture_output=True, text=True)
        except OSError:
            raise ProvisionError("cannot run git to check that the key file is outside a repository")
        if r.returncode == 0 and r.stdout.strip() == "true":
            return True
    return False


def cmd_newkey(args, environ, out):
    path = os.path.abspath(args.out_file)
    parent = os.path.dirname(path)
    if not os.path.isdir(parent):
        raise ProvisionError("the directory for the key file does not exist")
    if os.path.lexists(path):
        raise ProvisionError("the key file already exists; refusing to overwrite it")
    if _inside_git(parent):
        raise ProvisionError("the key file would be inside a git repository (work tree, .git or bare); "
                             "put it outside any repository")
    # write a temp file beside it, then link it into place: a failed write never leaves a partial key
    fd, tmp = tempfile.mkstemp(prefix=".newkey-", dir=parent)  # 0600
    try:
        with os.fdopen(fd, "w") as f:
            f.write(secrets.token_bytes(32).hex() + "\n")
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, 0o600)
        try:
            os.link(tmp, path)  # fails if path appeared meanwhile; never clobbers
        except FileExistsError:
            raise ProvisionError("the key file already exists; refusing to overwrite it")
    finally:
        try:
            os.unlink(tmp)
        except FileNotFoundError:
            pass
    print(f"wrote a new device key to {path} (mode 600)", file=out)
    return 0


def cmd_check(args, environ, out):
    try:
        with open(args.image, "rb") as f:
            img = f.read()
    except OSError as e:
        raise ProvisionError(f"cannot read the image ({e.strerror})")
    try:
        ns = read_nvs_image(img).get(NS)
    except ProvisionError as e:
        print(f"image: corrupt or not an NVS image ({e})", file=out)
        return 1
    if ns is None:
        raise ProvisionError(f"the image has no {NS} namespace")
    ok = True

    def string_of(k):
        v = ns.get(k)
        return v[1] if v and v[0] == "string" else None

    print(f"namespace {NS}: keys {', '.join(sorted(ns)) or 'none'}", file=out)
    if "hkey" not in ns:
        print("hkey: missing", file=out)
        ok = False
    else:
        try:
            if ns["hkey"][0] != "string":
                raise ProvisionError("not a string")
            k = ns["hkey"][1]
            if validate_hkey(k) != k:
                raise ProvisionError("upper-case")
            print("hkey: present, well-formed", file=out)
        except ProvisionError:
            print("hkey: present, malformed (needs a string of 64 lower-case hex digits)", file=out)
            ok = False
    cid, csec = string_of("cfid"), string_of("cfsec")
    if "cfid" not in ns and "cfsec" not in ns:
        print("cf token: absent (allowed)", file=out)
    else:
        good = cid is not None and csec is not None and _token_ok(cid, CF_ID_CAP) and _token_ok(csec, CF_SEC_CAP)
        print(f"cfid: {'present' if 'cfid' in ns else 'missing'}", file=out)
        print(f"cfsec: {'present' if 'cfsec' in ns else 'missing'}", file=out)
        print("cf token: well-formed" if good else "cf token: malformed or incomplete", file=out)
        ok = ok and good
    return 0 if ok else 1


def cmd_clean(args, environ, out):
    path = os.path.abspath(args.image)
    d = os.path.dirname(path)
    if not os.path.basename(d).startswith(TMP_PREFIX):
        raise ProvisionError("refusing: not an image made by provision.py build")
    try:
        st = os.lstat(path)
    except OSError as e:
        raise ProvisionError(f"cannot clean ({e.strerror})")
    if not stat.S_ISREG(st.st_mode):
        raise ProvisionError("refusing: not a regular file")
    if st.st_uid != os.geteuid():
        raise ProvisionError("refusing: the file is not owned by you")
    with open(path, "r+b") as f:
        f.write(b"\x00" * st.st_size)
        f.flush()
        os.fsync(f.fileno())
    os.unlink(path)
    try:
        os.rmdir(d)
    except OSError:
        print("note: the temp directory holds other files and was left in place", file=out)
    print("image zeroed and deleted", file=out)
    return 0


class _QuietParser(argparse.ArgumentParser):
    """argparse echoes unknown arguments in its errors; someone may have typed a secret there."""

    def error(self, message):
        self.exit(2, "provision.py: bad arguments (values not shown); see the usage in the file header\n")


def _parser():
    p = _QuietParser(prog="provision.py", description="Desk NVS provisioning for firmware 1.7 Board A")
    sub = p.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="build the ps17 NVS image from the environment")
    b.add_argument("--env", default="esp32dev")
    b.add_argument("--partitions", help="partitions.bin to use instead of .pio/build/<env>/partitions.bin")
    k = sub.add_parser("newkey", help="generate a fresh device key file")
    k.add_argument("out_file")
    c = sub.add_parser("check", help="report the ps17 keys in an image")
    c.add_argument("image")
    z = sub.add_parser("clean", help="zero (best effort) and delete an image")
    z.add_argument("image")
    return p


def main(argv=None, environ=None):
    environ = os.environ if environ is None else environ
    args = _parser().parse_args(argv)
    fn = {"build": cmd_build, "newkey": cmd_newkey, "check": cmd_check, "clean": cmd_clean}[args.cmd]
    try:
        return fn(args, environ, sys.stdout)
    except ProvisionError as e:
        print(f"provision.py: {e}", file=sys.stderr)
        return 2
    except Exception as e:  # never let a library message (which could carry a value) through
        print(f"provision.py: internal error ({type(e).__name__}); no details are shown to protect secrets",
              file=sys.stderr)
        return 3


if __name__ == "__main__":
    sys.exit(main())
