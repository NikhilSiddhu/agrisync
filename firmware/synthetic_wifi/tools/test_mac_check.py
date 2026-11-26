"""Tests for mac_check.sh. Run: python -I -B -m pytest tools/test_mac_check.py

All keys are generated in a tmp dir. Nothing here touches ~/agrisync-keys, a .env, pio or a serial port.
"""
import hashlib
import hmac as hm
import json
import os
import subprocess
import sys
import threading
import time
from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, HTTPServer

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import keys as keys_mod  # noqa: E402
import provision  # noqa: E402
from cryptography.hazmat.primitives import hashes  # noqa: E402
from cryptography.hazmat.primitives import serialization as ser  # noqa: E402
from cryptography.hazmat.primitives.asymmetric import ec  # noqa: E402
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature  # noqa: E402

SCRIPT = os.path.join(HERE, "mac_check.sh")
KEY = "0123456789abcdeffedcba98765432100f1e2d3c4b5a69788796a5b4c3d2e1f0"
DEV = "esp32-test-01"


def fp(b):
    return hashlib.sha256(b).hexdigest()[:16]


@pytest.fixture
def world(tmp_path):
    """A project dir with bins, header and keys, a key file, and a signed release."""
    proj = tmp_path / "fw" / "synthetic_wifi"
    camp = tmp_path / "fw" / "esp32cam_capture"
    (proj / "src").mkdir(parents=True)
    (proj / ".pio/build/esp32dev").mkdir(parents=True)
    (camp / ".pio/build/esp32cam").mkdir(parents=True)
    (proj / "platformio.ini").write_text("board_build.partitions = default.csv\n")
    (camp / "platformio.ini").write_text("board_build.partitions = huge_app.csv\n")
    (proj / ".pio/build/esp32dev/firmware.bin").write_bytes(b"\xe9" + b"clean image" * 1000)
    (camp / ".pio/build/esp32cam/firmware.bin").write_bytes(b"\xe9" + b"cam" * 1000)
    kd = tmp_path / "keysdir"
    assert keys_mod.main(["gen", "--out", str(kd), "--settings"]) == 0
    hdr = proj / "src" / "keys_pub.h"
    assert keys_mod.main(["header", "--k1", str(kd / "release_k1.pem"), "--k2", str(kd / "release_k2.pem"),
                          "--settings-pub", str(kd / "settings_pub.pem"), "--out", str(hdr)]) == 0
    hdr.write_text(hdr.read_text() + "\n#define AGRISYNC_KEYS_FIELD 1\n")
    for n, f in (("release_k1.pem", "release_k1.pub.pem"), ("release_k2.pem", "release_k2.pub.pem")):
        pk = ser.load_pem_private_key((kd / n).read_bytes(), password=None).public_key()
        (kd / f).write_bytes(pk.public_bytes(ser.Encoding.PEM, ser.PublicFormat.SubjectPublicKeyInfo))
    kf = tmp_path / "devkey"
    kf.write_text(KEY + "\n")
    pts = {n: keys_mod.load_public_point(str(kd / p)) for n, p in
           (("k1", "release_k1.pem"), ("k2", "release_k2.pem"), ("set", "settings_pub.pem"))}
    return dict(proj=proj, kd=kd, hdr=hdr, kf=kf, tmp=tmp_path, pts=pts)


def make_release(w, fw="1.7.1", exp=None, key="release_k1.pem", tamper=False):
    d = w["tmp"] / "rel"
    d.mkdir(exist_ok=True)
    img = b"\xe9release-image"
    (d / "image.bin").write_bytes(img)
    exp = int(time.time()) + 86400 if exp is None else exp
    body = "fw=%s;min=1.7.0;size=%d;sha256=%s;seq=3;exp=%d;hw=x" % (fw, len(img), hashlib.sha256(img).hexdigest(), exp)
    priv = ser.load_pem_private_key((w["kd"] / key).read_bytes(), password=None)
    r, s = decode_dss_signature(priv.sign(body.encode(), ec.ECDSA(hashes.SHA256())))
    (d / "manifest.kv").write_text(body + (";x=1" if tamper else ""))
    (d / "manifest.sig").write_text("%064x%064x" % (r, s))
    return d


def run(w, mode="pre", *extra, env=None, key=True, dev=DEV, seq0="7", base=True):
    cmd = ["bash", SCRIPT, mode]
    if key:
        cmd += ["--key-file", str(w["kf"])]
    if dev:
        cmd += ["--device", dev]
    if seq0:
        cmd += ["--seq0", seq0]
    if base:
        cmd += ["--project-dir", str(w["proj"]), "--keys-dir", str(w["kd"])]
    cmd += list(extra)
    e = {"PATH": os.environ["PATH"], "HOME": str(w["tmp"]), "MAC_CHECK_PY": sys.executable}
    e.update(env or {})
    p = subprocess.run(cmd, capture_output=True, text=True, env=e, timeout=60)
    lines = {}
    for ln in p.stdout.splitlines():
        parts = ln.split(" ", 2)
        if parts[0] in ("PASS", "FAIL", "SKIP", "INFO") and len(parts) > 1:
            lines[parts[1]] = ln
    return p, lines


def status(lines, i):
    return lines[i].split(" ", 1)[0]


# ---------------------------------------------------------------- pre
def test_pre_all_pass(world):
    w = world
    rel = make_release(w)
    from provision import build_nvs_image
    nvs = w["tmp"] / "nvs.bin"
    nvs.write_bytes(build_nvs_image(KEY, None, None, 0x6000))
    p, L = run(w, "pre", "--release", str(rel), "--nvs", str(nvs))
    assert p.returncode == 0, p.stdout
    assert p.stdout.splitlines()[-1] == "RESULT PASS"
    for i in ("DEV", "KEYFP", "SETFP", "K1FP", "K2FP", "SEQ0", "BINA", "BINB", "BENCH", "KEYBANNER",
              "KEYS-FIELD", "KEYS-DIFF", "KEYS-MATCH", "REL", "NVS"):
        assert status(L, i) == "PASS", (i, p.stdout)
    assert L["KEYFP"] == "PASS KEYFP " + fp(KEY.encode())
    assert L["K1FP"] == "PASS K1FP " + fp(w["pts"]["k1"])
    assert L["SETFP"] == "PASS SETFP " + fp(w["pts"]["set"])
    assert L["K2FP"] == "PASS K2FP " + fp(w["pts"]["k2"])
    assert ("BOX_STATE device=%s fw=- seq0=7 keyfp=%s setfp=%s k1fp=%s k2fp=%s" %
            (DEV, fp(KEY.encode()), fp(w["pts"]["set"]), fp(w["pts"]["k1"]), fp(w["pts"]["k2"]))) in p.stdout


def test_missing_bin_fails_with_hint(world):
    (world["proj"] / ".pio/build/esp32dev/firmware.bin").unlink()
    p, L = run(world)
    assert p.returncode == 1 and status(L, "BINA") == "FAIL" and " -- fix: " in L["BINA"]
    assert "RESULT FAIL n_fail=" in p.stdout


def test_bin_over_90_percent(world):
    p, L = run(world, "pre", "--slot-a", "1000")
    assert status(L, "BINA") == "FAIL" and "90" in L["BINA"] and p.returncode == 1


def test_bin_slot_from_partitions_csv(world):
    (world["proj"] / "default.csv").write_text("app0, app, ota_0, 0x10000, 0x2000,\n")
    p, L = run(world)
    assert status(L, "BINA") == "FAIL" and "0x2000" in L["BINA"]


def test_bench_banner_fails(world):
    (world["proj"] / ".pio/build/esp32dev/firmware.bin").write_bytes(b"\xe9 *** BENCH IMAGE cell_bench ***\x00")
    p, L = run(world)
    assert status(L, "BENCH") == "FAIL" and "BENCH" in L["BENCH"] and p.returncode == 1


def test_fault_name_fails(world):
    (world["proj"] / ".pio/build/esp32dev/firmware.bin").write_bytes(b"\xe9 junk setup_hang junk\x00")
    p, L = run(world)
    assert status(L, "BENCH") == "FAIL"


@pytest.mark.parametrize("banner", ["TEST KEYS - x", "BENCH KEYS"])
def test_key_banner_fails(world, banner):
    h = world["hdr"]
    h.write_text(h.read_text().replace("#include <stdint.h>", "// %s\n#include <stdint.h>" % banner))
    p, L = run(world)
    assert status(L, "KEYBANNER") == "FAIL" and p.returncode == 1


def test_key_mismatch_fails(world):
    other = world["tmp"] / "other"
    keys_mod.main(["gen", "--out", str(other)])
    p, L = run(world, "pre", "--keys-dir", str(other))
    assert status(L, "KEYS-MATCH") == "FAIL" and p.returncode == 1


def test_release_bad_signature(world):
    rel = make_release(world, tamper=True)
    p, L = run(world, "pre", "--release", str(rel))
    assert status(L, "REL") == "FAIL" and p.returncode == 1


def test_release_signed_by_k2_per_release_json(world):
    rel = make_release(world, key="release_k2.pem")
    p, L = run(world, "pre", "--release", str(rel))
    assert status(L, "REL") == "FAIL"           # no release.json: K1 is assumed
    (rel / "release.json").write_text(json.dumps({"key": "k2"}))
    p, L = run(world, "pre", "--release", str(rel))
    assert status(L, "REL") == "PASS"


def test_release_expired(world):
    rel = make_release(world, exp=1000)
    p, L = run(world, "pre", "--release", str(rel))
    assert status(L, "REL") == "FAIL" and "expired" in L["REL"]


def test_release_skipped_without_flag(world):
    p, L = run(world)
    assert status(L, "REL") == "SKIP" and status(L, "NVS") == "SKIP"


def test_nvs_bad(world):
    bad = world["tmp"] / "bad.bin"
    bad.write_bytes(b"\xff" * 0x6000)
    p, L = run(world, "pre", "--nvs", str(bad))
    assert status(L, "NVS") == "FAIL" and p.returncode == 1


def test_bad_key_file_and_seq0_and_dev(world):
    world["kf"].write_text("NOTAKEY\n")
    p, L = run(world, "pre", dev="", seq0="0")
    for i in ("KEYFP", "SEQ0", "DEV"):
        assert status(L, i) == "FAIL" and " -- fix: " in L[i]


def test_uppercase_key_rejected(world):
    world["kf"].write_text(KEY.upper() + "\n")
    p, L = run(world)
    assert status(L, "KEYFP") == "FAIL"


def test_no_secret_printed(world):
    rel = make_release(world)
    pem = (world["kd"] / "release_k1.pem").read_text()
    body = "".join(pem.splitlines()[1:-1])
    for kwargs in ({}, {"seq0": "0"}):
        p, _ = run(world, "pre", "--release", str(rel), **kwargs)
        out = p.stdout + p.stderr
        for secret in (KEY, KEY[:32], KEY[32:], body[:40]):
            assert secret not in out
    world["kf"].write_text(KEY[:40] + "zz" + KEY[42:] + "\n")   # a malformed key must not be echoed either
    p, _ = run(world)
    assert KEY[:30] not in p.stdout + p.stderr


def test_unknown_flag_is_not_echoed(world):
    p = subprocess.run(["bash", SCRIPT, "pre", "--bogus", KEY], capture_output=True, text=True)
    assert p.returncode == 2 and KEY not in p.stdout + p.stderr


def test_help():
    p = subprocess.run(["bash", SCRIPT, "--help"], capture_output=True, text=True)
    assert p.returncode == 0 and "usage: mac_check.sh" in p.stdout


# ---------------------------------------------------------------- pi-state mirror
def pistate(w, **over):
    v = dict(device=DEV, fw="1.7.0", next_seq="7", ack_through="6", max_seq="6", settings_seq="1",
             settings_applied_seq="1", ota_state="null", last_contact_utc="-", keyfp=fp(KEY.encode()),
             setfp=fp(w["pts"]["set"]), k1fp=fp(w["pts"]["k1"]), k2fp=fp(w["pts"]["k2"]), ota_enabled="0",
             future_key="whatever")
    v.update(over)
    return "PI_STATE " + " ".join("%s=%s" % kv for kv in v.items())


def iso(minutes_ago):
    return (datetime.now(timezone.utc) - timedelta(minutes=minutes_ago)).strftime("%Y-%m-%dT%H:%M:%SZ")


def test_pre_mirror_all_agree(world):
    p, L = run(world, "pre", "--fw", "1.7.1", "--pi-state", pistate(world))
    for i in ("PIDEV", "PIKEYFP", "PISETFP", "PIK1FP", "PIK2FP", "PISEQ0", "OTA", "OTASTATE"):
        assert status(L, i) == "PASS", (i, p.stdout)
    assert status(L, "PIFW") == "INFO"        # the Pi has not seen the new fw yet
    assert "LAST" not in L                    # not a post check


@pytest.mark.parametrize("field,ident", [("device", "PIDEV"), ("keyfp", "PIKEYFP"), ("setfp", "PISETFP"),
                                         ("k1fp", "PIK1FP"), ("k2fp", "PIK2FP")])
def test_mirror_mismatch(world, field, ident):
    p, L = run(world, "pre", "--pi-state", pistate(world, **{field: "deadbeefdeadbeef" if field != "device" else "other"}))
    assert status(L, ident) == "FAIL" and " -- fix: " in L[ident] and p.returncode == 1


def test_mirror_k1_k2_skip_when_dash(world):
    p, L = run(world, "pre", "--pi-state", pistate(world, k1fp="-", k2fp="-"))
    assert status(L, "PIK1FP") == "SKIP" and status(L, "PIK2FP") == "SKIP"


def test_seq0_must_equal_next_seq(world):
    p, L = run(world, "pre", "--pi-state", pistate(world, next_seq="9"))
    assert status(L, "PISEQ0") == "FAIL"
    assert "PROV_SEQ0=next_seq; never flash a lower one" in L["PISEQ0"]


def test_post_last_ota_and_state(world):
    ps = pistate(world, last_contact_utc=iso(5), fw="1.7.1", ota_state="ok:1.7.1")
    p, L = run(world, "post", "--fw", "1.7.1", "--pi-state", ps, "--pi", "http://127.0.0.1:9", seq0="")
    assert status(L, "LAST") == "PASS" and status(L, "OTA") == "PASS" and status(L, "OTASTATE") == "PASS"
    assert status(L, "PIFW") == "PASS"
    assert "PISEQ0" not in L                  # contact already happened: next_seq has moved on


def test_post_last_stale(world):
    p, L = run(world, "post", "--pi-state", pistate(world, last_contact_utc=iso(61)), "--pi", "http://127.0.0.1:9")
    assert status(L, "LAST") == "FAIL"


def test_post_no_contact(world):
    p, L = run(world, "post", "--pi-state", pistate(world), "--pi", "http://127.0.0.1:9")
    assert status(L, "LAST") == "FAIL"


def test_post_fw_mismatch_fails(world):
    p, L = run(world, "post", "--fw", "1.7.2", "--pi-state", pistate(world, last_contact_utc=iso(1)),
               "--pi", "http://127.0.0.1:9")
    assert status(L, "PIFW") == "FAIL"


@pytest.mark.parametrize("val", ["1", "-"])
def test_ota_must_be_zero(world, val):
    p, L = run(world, "post", "--pi-state", pistate(world, last_contact_utc=iso(1), ota_enabled=val),
               "--pi", "http://127.0.0.1:9")
    assert status(L, "OTA") == "FAIL"


@pytest.mark.parametrize("val,expect", [("null", "PASS"), ("ok:1.7.1", "PASS"), ("fail:chunk:1.7.1", "FAIL"),
                                        ("rolled_back:1.7.1", "FAIL"), ("-", "INFO")])
def test_ota_state(world, val, expect):
    p, L = run(world, "post", "--pi-state", pistate(world, last_contact_utc=iso(1), ota_state=val),
               "--pi", "http://127.0.0.1:9")
    assert status(L, "OTASTATE") == expect


def test_post_without_pi_state_skips_last_and_ota(world):
    p, L = run(world, "post", "--pi", "http://127.0.0.1:9")
    assert status(L, "LAST") == "SKIP" and status(L, "OTA") == "SKIP"
    assert "run pi_check.sh on the Pi and pass its PI_STATE line" in L["LAST"]


# ---------------------------------------------------------------- post: local http stub
class Stub:
    def __init__(self, key=KEY, health=200, db=200, offer=404):
        self.key, self.health, self.db, self.offer, self.seen = key, health, db, offer, []
        outer = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def send(self, code, obj):
                b = json.dumps(obj).encode()
                self.send_response(code)
                self.send_header("Content-Length", str(len(b)))
                self.end_headers()
                self.wfile.write(b)

            def do_GET(self):
                outer.seen.append(self.path)
                if self.path == "/health":
                    return self.send(outer.health, {"status": "ok"})
                if self.path == "/health/db":
                    return self.send(outer.db, {"status": "ok" if outer.db == 200 else "error"})
                if self.path.startswith("/api/v1/firmware/manifest"):
                    hdr = self.headers.get("X-Sig", "")
                    ts, _, sig = hdr.partition(".")
                    want = hm.new(bytes.fromhex(outer.key), ts.encode() + b"." + self.path.encode(), hashlib.sha256).hexdigest()
                    if not self.path.endswith("&device=%s" % DEV) and "?device=%s" % DEV not in self.path:
                        return self.send(401, {"error": "unauthorized"})
                    if not hm.compare_digest(sig, want):
                        return self.send(401, {"error": "unauthorized"})
                    if abs(time.time() - int(ts)) > 900:
                        return self.send(401, {"error": "clock_skew"})
                    if outer.offer == 200:
                        return self.send(200, {"version": "1.7.1"})
                    return self.send(404, {"error": "nothing is on offer"})
                self.send(404, {})

        self.srv = HTTPServer(("127.0.0.1", 0), H)
        self.url = "http://127.0.0.1:%d" % self.srv.server_port
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def close(self):
        self.srv.shutdown()


@pytest.fixture
def stub():
    s = Stub()
    yield s
    s.close()


def test_post_all_good(world, stub):
    p, L = run(world, "post", "--pi", stub.url)
    assert status(L, "PIHEALTH") == "PASS" and status(L, "PIDB") == "PASS" and status(L, "SIGGET") == "PASS"
    assert p.returncode == 0 or "LAST" in L          # LAST/OTA are SKIP without --pi-state
    assert status(L, "LAST") == "SKIP"
    assert p.returncode == 0, p.stdout
    # the device parameter is last, and is inside the signed target
    assert any(s == "/api/v1/firmware/manifest?device=%s" % DEV for s in stub.seen)


def test_post_signed_get_200_when_offer(world):
    s = Stub(offer=200)
    try:
        p, L = run(world, "post", "--pi", s.url)
        assert status(L, "SIGGET") == "PASS"
    finally:
        s.close()


def test_post_wrong_key_401(world):
    s = Stub(key="ff" * 32)
    try:
        p, L = run(world, "post", "--pi", s.url)
        assert status(L, "SIGGET") == "FAIL" and "KEYFP" in L["SIGGET"] and p.returncode == 1
    finally:
        s.close()


def test_post_health_down(world):
    s = Stub(health=500, db=503)
    try:
        p, L = run(world, "post", "--pi", s.url)
        assert status(L, "PIHEALTH") == "FAIL" and status(L, "PIDB") == "FAIL" and p.returncode == 1
    finally:
        s.close()


def test_post_unreachable(world):
    p, L = run(world, "post", "--pi", "http://127.0.0.1:1")
    assert status(L, "PIHEALTH") == "FAIL" and status(L, "SIGGET") == "FAIL"


def test_post_requires_pi_flag(world):
    p, L = run(world, "post")
    assert status(L, "PIHEALTH") == "FAIL" and "--pi" in L["PIHEALTH"] and p.returncode == 1


def test_post_bad_key_skips_signed_get(world, stub):
    world["kf"].write_text("nope\n")
    p, L = run(world, "post", "--pi", stub.url)
    assert status(L, "SIGGET") == "SKIP" and status(L, "KEYFP") == "FAIL"


def test_all_mode_runs_both(world, stub):
    p, L = run(world, "all", "--pi", stub.url)
    assert "BINA" in L and "SIGGET" in L


# ---------------------------------------------------------------- Rootstock contract (scripts/pi_check.py)
def real_pi_state(w, **over):
    """Exactly the key order scripts/pi_check.py _finish() prints, with '-' for unknowns."""
    keys = ("fw", "next_seq", "ack_through", "max_seq", "settings_seq", "settings_applied_seq", "ota_state",
            "last_contact_utc", "keyfp", "setfp", "k1fp", "k2fp", "ota_enabled")
    v = dict(fw="-", next_seq="7", ack_through="-", max_seq="-", settings_seq="-", settings_applied_seq="-",
             ota_state="-", last_contact_utc="-", keyfp=fp(KEY.encode()), setfp=fp(w["pts"]["set"]),
             k1fp=fp(w["pts"]["k1"]), k2fp=fp(w["pts"]["k2"]), ota_enabled="0")
    v.update(over)
    return "PI_STATE device=%s " % DEV + " ".join("%s=%s" % (k, v[k]) for k in keys)


def test_pi_check_format_before_first_contact(world):
    p, L = run(world, "pre", "--pi-state", real_pi_state(world))
    for i in ("PIDEV", "PIKEYFP", "PISETFP", "PIK1FP", "PIK2FP", "PISEQ0", "OTA"):
        assert status(L, i) == "PASS", (i, p.stdout)
    assert status(L, "OTASTATE") in ("INFO", "PASS", "SKIP")
    assert p.returncode == 0


def test_pi_check_format_after_contact(world):
    ps = real_pi_state(world, fw="1.7.1", next_seq="12", ack_through="11", max_seq="11", settings_seq="2",
                       settings_applied_seq="2", ota_state="ok:1.7.1", last_contact_utc=iso(3))
    p, L = run(world, "post", "--fw", "1.7.1", "--pi-state", ps, "--pi", "http://127.0.0.1:9")
    assert status(L, "LAST") == "PASS" and status(L, "PIFW") == "PASS" and status(L, "OTA") == "PASS"


def test_release_must_match_header_key(world):
    """A release signed by a key that is not the one baked into keys_pub.h must fail."""
    other = world["tmp"] / "other2"
    keys_mod.main(["gen", "--out", str(other)])
    rel = make_release(world)
    d = dict(world)
    d["kd"] = other
    rel = make_release(d)                       # signed by other/release_k1.pem, header has the original K1
    p, L = run(world, "pre", "--release", str(rel))
    assert status(L, "REL") == "FAIL" and p.returncode == 1


def test_fingerprint_method_matches_rootstock():
    """pi_check.fp is sha256(data)[:16]; the key fingerprint hashes the ASCII hex string (no newline)."""
    assert fp(KEY.encode("ascii")) == hashlib.sha256(KEY.encode("ascii")).hexdigest()[:16]


# ---------------------------------------------------------------- key checks
def test_keys_match_skip_without_dir(world):
    cmd = ["bash", SCRIPT, "pre", "--project-dir", str(world["proj"])]
    p = subprocess.run(cmd, capture_output=True, text=True,
                       env={"PATH": os.environ["PATH"], "HOME": str(world["tmp"]), "MAC_CHECK_PY": sys.executable})
    line = [x for x in p.stdout.splitlines() if " KEYS-MATCH " in x][0]
    assert line.startswith("SKIP") and "pass --keys-dir ~/agrisync-keys" in line


def test_keys_match_pub_pem_differs(world):
    (world["kd"] / "release_k2.pub.pem").write_bytes((world["kd"] / "release_k1.pub.pem").read_bytes())
    p, L = run(world)
    assert status(L, "KEYS-MATCH") == "FAIL" and "RELEASE_PUB_K2" in L["KEYS-MATCH"]


def test_keys_match_never_reads_private_pem(world):
    for f in world["kd"].glob("*.pub.pem"):
        f.unlink()
    p, L = run(world)
    assert status(L, "KEYS-MATCH") == "FAIL" and "unreadable" in L["KEYS-MATCH"]


def test_keys_field_missing_marker(world):
    h = world["hdr"]
    h.write_text(h.read_text().replace("#define AGRISYNC_KEYS_FIELD 1", ""))
    p, L = run(world)
    assert status(L, "KEYS-FIELD") == "FAIL" and "INSTALL.md 19.3" in L["KEYS-FIELD"]


def test_keys_field_test_marker(world):
    h = world["hdr"]
    h.write_text(h.read_text() + "\n#define AGRISYNC_KEYS_TEST 1\n")
    p, L = run(world)
    assert status(L, "KEYS-FIELD") == "FAIL"


def test_keys_field_known_test_fingerprint(world):
    fpfile = os.path.join(HERE, "test_key_fps.txt")
    existed = os.path.exists(fpfile)
    assert not existed, "test_key_fps.txt now exists: make this test use a copy of the tools dir"
    try:
        open(fpfile, "w").write("# test keys\n%s\n" % fp(world["pts"]["k2"]))
        p, L = run(world)
    finally:
        os.unlink(fpfile)
    assert status(L, "KEYS-FIELD") == "FAIL" and "RELEASE_PUB_K2" in L["KEYS-FIELD"]


def test_keys_k1_equals_k2(world):
    d = dict(world)
    h = world["hdr"]
    import re
    txt = h.read_text()
    k1 = re.search(r"RELEASE_PUB_K1\[65\] = \{(.*?)\};", txt, re.S).group(1)
    txt = re.sub(r"(RELEASE_PUB_K2\[65\] = \{).*?\};", lambda m: m.group(1) + k1 + "};", txt, flags=re.S)
    h.write_text(txt)
    h.write_text(h.read_text() + "\n#define AGRISYNC_KEYS_FIELD 1\n")
    p, L = run(world)
    assert status(L, "KEYS-DIFF") == "FAIL" and p.returncode == 1
