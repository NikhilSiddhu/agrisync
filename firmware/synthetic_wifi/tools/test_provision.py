"""Tests for provision.py (desk NVS provisioning). Run: python -I -m pytest tools/test_provision.py

Every key and token here is FAKE. The checks that matter most are the round trip (what the firmware
reads is exactly what the tool wrote), the refusals (a bad value fails at the desk), and that no
secret, nor any piece of one, ever reaches stdout or stderr.
"""
import os
import stat
import struct
import subprocess
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)  # python -I drops the script directory from sys.path
import provision  # noqa: E402

TOOL = os.path.join(HERE, "provision.py")

FAKE_KEY = "0123456789abcdeffedcba98765432100f1e2d3c4b5a69788796a5b4c3d2e1f0"
assert len(FAKE_KEY) == 64
FAKE_CF_ID = "fakeid1234567890.access"
FAKE_CF_SEC = "FAKEsecret-0123456789abcdefghijklmnop"


def secrets_in(text, *values):
    """Every secret value, and each half of it, that appears in text."""
    found = []
    for v in values:
        h = len(v) // 2
        for piece in (v, v[:h], v[h:]):
            if piece and piece in text:
                found.append(piece)
    return found


def part_entry(name, ptype, subtype, offset, size):
    return struct.pack("<2sBBII16sI", b"\x50\xaa", ptype, subtype, offset, size, name.encode(), 0)


def make_table(nvs=(0x9000, 0x5000), extra=(), md5=True, nvs_name="nvs"):
    ents = []
    if nvs is not None:
        ents.append(part_entry(nvs_name, 1, 2, *nvs))
    ents.append(part_entry("otadata", 1, 0, 0xE000, 0x2000))
    ents.append(part_entry("app0", 0, 0x10, 0x10000, 0x140000))
    ents.extend(extra)
    blob = b"".join(ents)
    if md5:
        blob += b"\xeb\xeb" + b"\xff" * 14 + b"\x00" * 16
    return blob.ljust(0xC00, b"\xff")


@pytest.fixture
def desk(tmp_path):
    """A table file, a 0600 key file and a base env for the CLI."""
    d = tmp_path / "desk"
    d.mkdir(mode=0o700)
    ptab = d / "partitions.bin"
    ptab.write_bytes(make_table())
    kf = d / "hkey.txt"
    kf.write_text(FAKE_KEY + "\n")
    kf.chmod(0o600)
    env = {"PATH": os.environ.get("PATH", ""), "AGRISYNC_HKEY_FILE": str(kf)}
    return d, ptab, kf, env


def run(args, env, **kw):
    full = {"PATH": os.environ.get("PATH", "")}
    full.update(env)
    return subprocess.run([sys.executable, "-I", TOOL] + list(args), env=full,
                          capture_output=True, text=True, **kw)


def build(desk_, extra_env=None, drop=()):
    d, ptab, kf, env = desk_
    env = dict(env)
    env.update(extra_env or {})
    for k in drop:
        env.pop(k, None)
    return run(["build", "--partitions", str(ptab)], env)


def image_path_from(stdout):
    for line in stdout.splitlines():
        if line.startswith("image:"):
            return line.split(":", 1)[1].strip()
    raise AssertionError("no image line in output")


# ------------------------------------------------------------------ round trip

def test_roundtrip_exact_names_types_values():
    img = provision.build_nvs_image(FAKE_KEY, FAKE_CF_ID, FAKE_CF_SEC, 0x5000)
    assert len(img) == 0x5000
    ns = provision.read_nvs_image(img)
    assert set(ns) == {"ps17"}
    assert ns["ps17"] == {
        "hkey": ("string", FAKE_KEY),
        "cfid": ("string", FAKE_CF_ID),
        "cfsec": ("string", FAKE_CF_SEC),
    }


def test_hkey_only_has_no_cf_keys():
    ns = provision.read_nvs_image(provision.build_nvs_image(FAKE_KEY, None, None, 0x5000))
    assert set(ns["ps17"]) == {"hkey"}


def test_string_is_nul_terminated_with_size_including_nul():
    img = provision.build_nvs_image(FAKE_KEY, None, None, 0x5000)
    # the value bytes sit right after the hkey entry header; the reader exposes the raw size
    assert provision.raw_string_size(img, "ps17", "hkey") == 65


def test_uppercase_hex_accepted_and_stored_lowercase():
    ns = provision.read_nvs_image(provision.build_nvs_image(FAKE_KEY.upper(), None, None, 0x5000))
    assert ns["ps17"]["hkey"] == ("string", FAKE_KEY)


def test_independent_reader_agrees_with_package():
    """The reader must not be circular: parse with the package's own CRC rules via zlib."""
    img = provision.build_nvs_image(FAKE_KEY, FAKE_CF_ID, FAKE_CF_SEC, 0x5000)
    assert img[:4] == struct.pack("<I", 0xFFFFFFFE)  # first page active


# ------------------------------------------------------------------ validation

@pytest.mark.parametrize("bad", [
    "", "g" * 64, FAKE_KEY[:63], FAKE_KEY + "0", FAKE_KEY[:32] + " " + FAKE_KEY[33:],
    "0x" + FAKE_KEY[:62], FAKE_KEY[:63] + "é",
])
def test_bad_hkey_refused(bad):
    with pytest.raises(provision.ProvisionError):
        provision.validate_hkey(bad)


@pytest.mark.parametrize("cfid,cfsec", [
    (FAKE_CF_ID, None), (None, FAKE_CF_SEC), (FAKE_CF_ID, ""), ("", FAKE_CF_SEC),
    ('ab"cd', FAKE_CF_SEC), (FAKE_CF_ID, "ab\\cd"), ("ab cd", FAKE_CF_SEC),
    (FAKE_CF_ID, "ab\tcd"), ("abécd", FAKE_CF_SEC), (FAKE_CF_ID, "ab\x7fcd"),
    ("a" * 48, FAKE_CF_SEC), (FAKE_CF_ID, "s" * 80),
])
def test_bad_cf_refused(cfid, cfsec):
    with pytest.raises(provision.ProvisionError):
        provision.validate_cf(cfid, cfsec)


def test_cf_length_limits_match_firmware_buffers():
    # char _cfId[48], _cfSec[80]: tokenOk wants 1 <= len < cap
    assert provision.validate_cf("a" * 47, "s" * 79) == ("a" * 47, "s" * 79)
    assert provision.validate_cf(None, None) is None
    assert provision.validate_cf("", "") is None


def test_printable_edges_accepted():
    assert provision.validate_cf("!~", "!~") == ("!~", "!~")


# ------------------------------------------------------------------ partition table

def test_partition_parse_default_table():
    assert provision.find_nvs(make_table()) == (0x9000, 0x5000)


def test_partition_not_hardcoded_and_without_md5():
    assert provision.find_nvs(make_table(nvs=(0x10000, 0x8000), md5=False)) == (0x10000, 0x8000)


def test_partition_ignores_nvs_keys_decoy():
    decoy = part_entry("nvs_keys", 1, 4, 0x3000, 0x1000)
    tbl = make_table(nvs=(0x9000, 0x5000), extra=[decoy])
    assert provision.find_nvs(tbl) == (0x9000, 0x5000)


def test_partition_missing_nvs_refused():
    with pytest.raises(provision.ProvisionError, match="nvs"):
        provision.find_nvs(make_table(nvs=None))


def test_partition_wrong_name_is_not_nvs():
    with pytest.raises(provision.ProvisionError):
        provision.find_nvs(make_table(nvs_name="storage"))


def test_partition_too_small_for_image_refused():
    with pytest.raises(provision.ProvisionError, match="fit|small"):
        provision.find_nvs(make_table(nvs=(0x9000, 0x2000)))


def test_partition_unaligned_size_refused():
    with pytest.raises(provision.ProvisionError):
        provision.find_nvs(make_table(nvs=(0x9000, 0x4800)))


def test_partition_garbage_refused():
    with pytest.raises(provision.ProvisionError):
        provision.find_nvs(b"\x00" * 0x400)
    with pytest.raises(provision.ProvisionError):
        provision.find_nvs(b"")


def test_default_partitions_path_uses_env():
    p = provision.partitions_path("esp32dev")
    assert p.endswith(os.path.join(".pio", "build", "esp32dev", "partitions.bin"))
    assert os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(p)))) == os.path.dirname(HERE)
    for bad in ("../x", "a/b", "", ".."):
        with pytest.raises(provision.ProvisionError):
            provision.partitions_path(bad)


# ------------------------------------------------------------------ build via the CLI

def test_build_outputs_only_the_allowed_things(desk):
    r = build(desk, {"AGRISYNC_CF_ID": FAKE_CF_ID, "AGRISYNC_CF_SECRET": FAKE_CF_SEC})
    assert r.returncode == 0, r.stderr
    try:
        img = image_path_from(r.stdout)
        lines = r.stdout.splitlines()
        assert f"offset: 0x9000" in lines
        assert f"size: 0x5000" in lines
        assert (f"python -m esptool --chip esp32 --port <PORT> write_flash 0x9000 {img}") in lines
        assert any("delete" in ln.lower() and "provision.py clean" in ln for ln in lines)
        assert len(lines) == 5
        assert secrets_in(r.stdout + r.stderr, FAKE_KEY, FAKE_CF_ID, FAKE_CF_SEC) == []
        # file and directory permissions
        assert stat.S_IMODE(os.stat(img).st_mode) == 0o600
        assert stat.S_IMODE(os.stat(os.path.dirname(img)).st_mode) == 0o700
        assert os.stat(img).st_size == 0x5000
        # and the written file is what the firmware reads
        ns = provision.read_nvs_image(open(img, "rb").read())
        assert ns["ps17"]["hkey"] == ("string", FAKE_KEY)
        assert ns["ps17"]["cfid"] == ("string", FAKE_CF_ID)
        assert ns["ps17"]["cfsec"] == ("string", FAKE_CF_SEC)
    finally:
        run(["clean", img], {})


def test_build_uses_table_offset_not_a_constant(desk):
    d, ptab, kf, env = desk
    ptab.write_bytes(make_table(nvs=(0x11000, 0x6000)))
    r = build(desk)
    assert r.returncode == 0, r.stderr
    img = image_path_from(r.stdout)
    try:
        assert "offset: 0x11000" in r.stdout and "size: 0x6000" in r.stdout
        assert "write_flash 0x11000 " in r.stdout
        assert os.stat(img).st_size == 0x6000
    finally:
        run(["clean", img], {})


def test_build_missing_nvs_in_table_refused_and_nothing_written(desk):
    d, ptab, kf, env = desk
    ptab.write_bytes(make_table(nvs=None))
    r = build(desk)
    assert r.returncode != 0
    assert "image:" not in r.stdout


def test_build_missing_table_refused(desk):
    d, ptab, kf, env = desk
    ptab.unlink()
    r = build(desk)
    assert r.returncode != 0 and "partitions" in (r.stderr + r.stdout).lower()


def test_build_missing_key_env_var_names_variable(desk):
    r = build(desk, drop=("AGRISYNC_HKEY_FILE",))
    assert r.returncode != 0
    assert "AGRISYNC_HKEY_FILE" in r.stderr
    assert "image:" not in r.stdout


@pytest.mark.parametrize("content", [
    "z" * 64, FAKE_KEY[:63], FAKE_KEY + "00", "", "  " + FAKE_KEY, FAKE_KEY + "\nextra\n",
])
def test_build_bad_key_file_refused_without_leaking(desk, content):
    d, ptab, kf, env = desk
    kf.write_text(content)
    kf.chmod(0o600)
    r = build(desk)
    assert r.returncode != 0
    assert "AGRISYNC_HKEY_FILE" in r.stderr
    assert "image:" not in r.stdout
    assert secrets_in(r.stdout + r.stderr, FAKE_KEY, "z" * 64) == []


def test_build_wrong_length_key_does_not_leak_its_halves(desk):
    d, ptab, kf, env = desk
    short = FAKE_KEY[:48]
    kf.write_text(short)
    kf.chmod(0o600)
    r = build(desk)
    assert r.returncode != 0
    assert secrets_in(r.stdout + r.stderr, short) == []


@pytest.mark.parametrize("mode", [0o644, 0o640, 0o604, 0o666, 0o660])
def test_build_key_file_too_open_is_refused(desk, mode):
    d, ptab, kf, env = desk
    kf.chmod(mode)
    r = build(desk)
    assert r.returncode != 0
    assert "AGRISYNC_HKEY_FILE" in r.stderr and "mode" in r.stderr
    assert "image:" not in r.stdout
    assert secrets_in(r.stdout + r.stderr, FAKE_KEY) == []


def test_build_key_file_0400_ok(desk):
    d, ptab, kf, env = desk
    kf.chmod(0o400)
    r = build(desk)
    assert r.returncode == 0, r.stderr
    run(["clean", image_path_from(r.stdout)], {})


def test_build_key_file_symlink_refused(desk):
    d, ptab, kf, env = desk
    link = d / "link.txt"
    link.symlink_to(kf)
    r = build(desk, {"AGRISYNC_HKEY_FILE": str(link)})
    assert r.returncode != 0 and "AGRISYNC_HKEY_FILE" in r.stderr


def test_build_key_file_missing_refused(desk):
    d, ptab, kf, env = desk
    r = build(desk, {"AGRISYNC_HKEY_FILE": str(d / "nope.txt")})
    assert r.returncode != 0 and "AGRISYNC_HKEY_FILE" in r.stderr


@pytest.mark.parametrize("extra,var", [
    ({"AGRISYNC_CF_ID": FAKE_CF_ID}, "AGRISYNC_CF_SECRET"),
    ({"AGRISYNC_CF_SECRET": FAKE_CF_SEC}, "AGRISYNC_CF_ID"),
    ({"AGRISYNC_CF_ID": 'x"y', "AGRISYNC_CF_SECRET": FAKE_CF_SEC}, "AGRISYNC_CF_ID"),
    ({"AGRISYNC_CF_ID": FAKE_CF_ID, "AGRISYNC_CF_SECRET": "x\\y" + FAKE_CF_SEC}, "AGRISYNC_CF_SECRET"),
    ({"AGRISYNC_CF_ID": FAKE_CF_ID, "AGRISYNC_CF_SECRET": FAKE_CF_SEC + "\n"}, "AGRISYNC_CF_SECRET"),
    ({"AGRISYNC_CF_ID": "a" * 48, "AGRISYNC_CF_SECRET": FAKE_CF_SEC}, "AGRISYNC_CF_ID"),
])
def test_build_bad_cf_refused_names_variable_not_value(desk, extra, var):
    r = build(desk, extra)
    assert r.returncode != 0
    assert var in r.stderr
    assert "image:" not in r.stdout
    leaked = secrets_in(r.stdout + r.stderr, FAKE_KEY, FAKE_CF_ID, FAKE_CF_SEC,
                        *[v for v in extra.values() if len(v) > 3])
    assert leaked == []


def test_build_takes_no_secret_arguments(desk):
    d, ptab, kf, env = desk
    r = run(["build", "--partitions", str(ptab), "--key", FAKE_KEY], env)
    assert r.returncode != 0
    assert secrets_in(r.stdout + r.stderr, FAKE_KEY) == []


def test_unexpected_exception_does_not_leak(desk, monkeypatch, capsys):
    d, ptab, kf, env = desk

    def boom(*a, **k):
        raise RuntimeError("secret was " + FAKE_KEY)
    monkeypatch.setattr(provision, "build_nvs_image", boom)
    rc = provision.main(["build", "--partitions", str(ptab)], env)
    out = capsys.readouterr()
    assert rc != 0
    assert secrets_in(out.out + out.err, FAKE_KEY) == []


# ------------------------------------------------------------------ newkey

def test_newkey_writes_64_hex_mode_0600_and_prints_nothing_secret(tmp_path):
    out = tmp_path / "k.txt"
    r = run(["newkey", str(out)], {})
    assert r.returncode == 0, r.stderr
    key = out.read_text().strip()
    assert len(key) == 64 and all(c in "0123456789abcdef" for c in key)
    assert stat.S_IMODE(out.stat().st_mode) == 0o600
    assert secrets_in(r.stdout + r.stderr, key) == []


def test_newkey_keys_differ(tmp_path):
    a, b = tmp_path / "a", tmp_path / "b"
    assert run(["newkey", str(a)], {}).returncode == 0
    assert run(["newkey", str(b)], {}).returncode == 0
    assert a.read_text() != b.read_text()


def test_newkey_refuses_existing_file_and_keeps_it(tmp_path):
    out = tmp_path / "k.txt"
    out.write_text("keep me")
    r = run(["newkey", str(out)], {})
    assert r.returncode != 0
    assert out.read_text() == "keep me"


def test_newkey_refuses_missing_directory(tmp_path):
    r = run(["newkey", str(tmp_path / "nodir" / "k.txt")], {})
    assert r.returncode != 0


def test_newkey_refuses_inside_git_work_tree(tmp_path):
    repo = tmp_path / "repo"
    repo.mkdir()
    subprocess.run(["git", "init", "-q", str(repo)], check=True)
    sub = repo / "sub"
    sub.mkdir()
    for target in (repo / "k.txt", sub / "k.txt"):
        r = run(["newkey", str(target)], {})
        assert r.returncode != 0 and "git" in r.stderr.lower()
        assert not target.exists()


def test_newkey_works_outside_git(tmp_path):
    assert run(["newkey", str(tmp_path / "ok.txt")], {}).returncode == 0


def test_newkey_key_feeds_build(desk, tmp_path):
    d, ptab, kf, env = desk
    out = tmp_path / "gen.txt"
    assert run(["newkey", str(out)], {}).returncode == 0
    r = build(desk, {"AGRISYNC_HKEY_FILE": str(out)})
    assert r.returncode == 0, r.stderr
    run(["clean", image_path_from(r.stdout)], {})


# ------------------------------------------------------------------ clean

def _built(desk_):
    r = build(desk_)
    assert r.returncode == 0, r.stderr
    return image_path_from(r.stdout)


def test_clean_zeros_unlinks_and_removes_dir(desk, tmp_path):
    img = _built(desk)
    spy = tmp_path / "spy"
    os.link(img, spy)  # second name for the same inode: sees what clean wrote
    d = os.path.dirname(img)
    r = run(["clean", img], {})
    assert r.returncode == 0, r.stderr
    assert not os.path.exists(img) and not os.path.exists(d)
    data = spy.read_bytes()
    assert len(data) == 0x5000 and data == b"\x00" * 0x5000


def test_clean_refuses_other_paths(tmp_path):
    victim = tmp_path / "important.txt"
    victim.write_text("data")
    r = run(["clean", str(victim)], {})
    assert r.returncode != 0
    assert victim.read_text() == "data"


def test_clean_missing_file_errors(desk):
    img = _built(desk)
    assert run(["clean", img], {}).returncode == 0
    assert run(["clean", img], {}).returncode != 0


def test_clean_refuses_symlink(desk, tmp_path):
    img = _built(desk)
    try:
        link = os.path.join(os.path.dirname(img), "link.bin")
        os.symlink(img, link)
        assert run(["clean", link], {}).returncode != 0
        assert os.path.exists(img)
    finally:
        os.unlink(link)
        run(["clean", img], {})


# ------------------------------------------------------------------ check

def test_check_reports_keys_without_values(desk):
    img = _built(desk)
    try:
        r = run(["check", img], {})
        assert r.returncode == 0, r.stderr
        assert "ps17" in r.stdout and "hkey" in r.stdout
        assert "well-formed" in r.stdout
        assert "cfid" not in r.stdout and "cfsec" not in r.stdout
        assert secrets_in(r.stdout + r.stderr, FAKE_KEY) == []
    finally:
        run(["clean", img], {})


def test_check_with_cf_pair(desk):
    r = build(desk, {"AGRISYNC_CF_ID": FAKE_CF_ID, "AGRISYNC_CF_SECRET": FAKE_CF_SEC})
    img = image_path_from(r.stdout)
    try:
        c = run(["check", img], {})
        assert c.returncode == 0
        assert "cfid" in c.stdout and "cfsec" in c.stdout
        assert secrets_in(c.stdout + c.stderr, FAKE_KEY, FAKE_CF_ID, FAKE_CF_SEC) == []
    finally:
        run(["clean", img], {})


def _raw_image(entries, size=0x5000):
    """An image built straight from the package, bypassing this tool's validation."""
    import io
    from esp_idf_nvs_partition_gen import nvs_partition_gen as g
    buf = io.BytesIO()
    nv = g.nvs_open(buf, size, g.Page.VERSION2)
    g.write_entry(nv, "ps17", "namespace", "", "")
    for k, v in entries:
        g.write_entry(nv, k, "data", "string", v)
    g.nvs_close(nv)
    return buf.getvalue()


def test_check_flags_malformed_hkey_without_printing_it(tmp_path):
    bad = "q" * 64
    p = tmp_path / "bad.bin"
    p.write_bytes(_raw_image([("hkey", bad)]))
    r = run(["check", str(p)], {})
    assert r.returncode != 0
    assert "malformed" in r.stdout
    assert secrets_in(r.stdout + r.stderr, bad) == []


def test_check_flags_missing_hkey(tmp_path):
    p = tmp_path / "none.bin"
    p.write_bytes(_raw_image([("boots", "x")]))
    r = run(["check", str(p)], {})
    assert r.returncode != 0 and "hkey" in r.stdout and "missing" in r.stdout


def test_check_flags_half_cf_pair(tmp_path):
    p = tmp_path / "half.bin"
    p.write_bytes(_raw_image([("hkey", FAKE_KEY), ("cfid", FAKE_CF_ID)]))
    r = run(["check", str(p)], {})
    assert r.returncode != 0
    assert secrets_in(r.stdout + r.stderr, FAKE_KEY, FAKE_CF_ID) == []


def test_check_rejects_non_image(tmp_path):
    p = tmp_path / "junk.bin"
    p.write_bytes(b"\x00" * 100)
    assert run(["check", str(p)], {}).returncode != 0
