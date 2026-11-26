"""Every protocol/1.7 vector, byte for byte (design 17.2).

Both this suite and the firmware's host tests must pass the same files.
Vectors the current server cannot satisfy are xfail(strict) with the number of
the task that owns them; that task clears the mark and the vector then has to
pass. See protocol/1.7/PROTOCOL.md.
"""
import hashlib
import hmac
import importlib.util
import json
import re
import shutil
from pathlib import Path

import pytest

from src.box import kv, registry
from tests.box import harness
from tests.box.harness import (KEY_DIR, PROTOCOL_DIR, TEST_ONLY_DIR, load_vectors,
                               pending_mark, subset)

HTTP = [pytest.param(v, id=v["id"], marks=pending_mark(v)) for v in load_vectors({"http"})]
KV = [pytest.param(v, id=v["id"]) for v in load_vectors({"kv"})]
SIGN = [pytest.param(v, id=v["id"]) for v in load_vectors({"sign"})]
SETTINGS_SIGN = [pytest.param(v, id=v["id"], marks=pending_mark(v)) for v in load_vectors({"settings_sign"})]
ALL = load_vectors()


# ---------------------------------------------------------------- replay

def replay(client, db, vec):
    """Setup steps run first. A step with its own `expect` is checked like the main request;
    any other must merely not be a 5xx."""
    for step in vec.get("setup") or []:
        resp = harness.send(client, step)
        assert resp.status_code < 500, f"setup step failed: {resp.status_code} {resp.data[:200]!r}"
        if step.get("expect"):
            problems = harness.check_response(resp, db, step["expect"])
            assert not problems, "setup step: " + "; ".join(problems)
    return harness.send(client, vec["request"])


@pytest.mark.parametrize("vec", HTTP)
def test_http_vector(vec, vector_env):
    for key in harness.UNSUPPORTED:
        if key in (vec.get("state") or {}) or key in vec["expect"]:
            pytest.fail(f"the harness cannot yet load/check {key!r} (owned by Task {vec['task']})")
    client, db = vector_env(vec)
    resp = replay(client, db, vec)
    problems = harness.check_response(resp, db, vec["expect"])
    assert not problems, "; ".join(problems)


@pytest.mark.parametrize("vec", KV)
def test_kv_vector(vec):
    if vec["op"] == "encode":
        if vec.get("expect_error"):
            with pytest.raises(ValueError):
                kv.encode(vec["values"], vec["order"])
        else:
            assert kv.encode(vec["values"], vec["order"]) == vec["expect"]
    else:
        assert vec["op"] == "decode"
        if vec.get("expect_error"):
            with pytest.raises(ValueError):
                kv.decode(vec["body"])
        else:
            assert kv.decode(vec["body"]) == vec["expect"]


@pytest.mark.parametrize("vec", SETTINGS_SIGN)
def test_settings_sign_vector(vec, monkeypatch):
    """The signer contract (Task 6 builds `src.box.settings.sign_settings`): full values, the new seq and
    the last signed seq in; `{"body", "sig"}` out, or ValueError when the box would clamp or the seq jumps."""
    monkeypatch.setenv("ROOTSTOCK_SECRETS_DIR", str(TEST_ONLY_DIR))
    signer = importlib.import_module("src.box.settings").sign_settings
    if vec["expect"] == "refused":
        with pytest.raises(ValueError):
            signer(vec["values"], seq=vec["seq"], last_seq=vec["last_seq"])
        return
    out = signer(vec["values"], seq=vec["seq"], last_seq=vec["last_seq"])
    assert out["body"] == vec["expect_body"]
    assert kv.verify_body((KEY_DIR / "settings.pub.pem").read_bytes(), out["body"], out["sig"])


@pytest.mark.parametrize("vec", SIGN)
def test_sign_vector(vec):
    pub = (KEY_DIR / vec["pub"]).read_bytes()
    assert kv.verify_body(pub, vec["body"], vec["sig_hex"]) is vec["expect"]


# ---------------------------------------------------------------- the vector set itself

def test_vector_ids_match_filenames_and_are_unique():
    files = sorted(p.stem for p in harness.VECTOR_DIR.glob("*.json"))
    assert files == sorted(v["id"] for v in ALL)
    assert len(set(files)) == len(files)


def test_at_least_40_vectors_and_every_design_17_2_case_is_present():
    assert len(ALL) >= 40
    ids = {v["id"] for v in ALL}
    required = {                       # design 17.2, by name
        "batch-normal-12", "batch-single", "batch-duplicate", "ack-gap-missing",
        "replay-identical-batch", "auth-wrong-key", "auth-wrong-epoch",
        "auth-tampered-body", "auth-unsynced-outside-window-accepted",
        "batch-oversized-33", "unknown-field-extra", "quarantine-impossible-value",
        "photo-good", "photo-bad-signature", "reply-settings-first",
        "reply-ota-offer", "reply-resend-from", "crash-record",
        "ota-state-ok", "ota-state-rolled-back", "ota-state-fail-begin",
        "ota-state-fail-chunk", "ota-state-fail-fetch", "ota-state-fail-write",
        "ota-state-fail-sha", "ota-state-fail-end", "ota-state-fail-sig",
        # review 1
        "auth-unsynced-ts-zero-accepted", "auth-synced-window-edge-900", "clock-skew-401-then-ts0-accepted",
        "enum-unknown-tq-flagged-stored", "enum-unknown-ts-src-flagged-stored", "rh-overshoot-stored",
        "photo-same-name-different-bytes", "ota-chunk-served", "ota-chunk-wrong-path-signature-401",
        "ota-halts-release-on-firmware-regression",
        "ota-offer-ignores-q_unacked", "ota-offer-without-optional-fields",
        "settings-reoffered-until-set_seq", "settings-not-reoffered-when-set_seq-current",
        "gap-stays-missing-without-lost", "lost-advances-ack", "lost-only-batch-empty-readings",
        "lost-above-high-water-400", "lost-object-device-mismatch-400", "lost-does-not-hide-stored",
        "lost-then-late-reading-stored", "restore-resend-from-then-lost-clears",
        "object-body-without-lost-400", "object-body-empty-lost-400",
        # review 2
        "ota-no-offer-settings-ota_enabled-0", "ota-no-offer-rssi-below-floor", "ota-offer-at-rssi-floor",
        "ota-probation-trips-on-one-crash", "ota-probation-no-trip-on-ota-or-software-reset",
        "ota-probation-trips-on-repeated-brownout",
        "ota-probation-no-trip-on-single-brownout", "ota-probation-no-trip-on-brownout-with-low-battery",
        "ota-probation-trips-on-watchdog", "ota-probation-trips-on-other", "ota-probation-trips-on-unknown-reset", "ota-halts-when-firmware-unchanged-after-3-windows",
        "enum-unknown-reset-flagged-stored", "settings-refuse-s1-above-14000", "settings-refuse-not-descending",
        "ota-chunk-wrong-device-key-401", "ota-chunk-ts0-401", "ota-chunk-unknown-device-401",
    }
    # the void-gap inference was replaced by explicit `lost` declarations
    assert not {"ack-through-skips-void-gap-after-reboot", "ack-through-void-gap-inside-batch",
                "restore-sends-resend-from-before-voiding", "ota-no-offer-buffer-full",
                "ota-halts-release-on-crash-loop"} & ids
    assert required <= ids, sorted(required - ids)


def test_every_vector_has_the_required_shape():
    for v in ALL:
        assert {"id", "kind", "description", "task", "spec"} <= set(v), v["id"]
        assert v["task"] is None or (isinstance(v["task"], int) and 3 <= v["task"] <= 9), v["id"]
        if v["kind"] == "http":
            assert {"now", "state", "setup", "request", "expect", "signed_with", "sig_check"} <= set(v), v["id"]
            assert {"method", "path", "headers", "body"} <= set(v["request"]), v["id"]
            assert "status" in v["expect"], v["id"]
            if v["id"].startswith("legacy-"):
                assert v["task"] is None
            else:
                assert "Date" in v["expect"]["headers"], v["id"]
        elif v["kind"] == "kv":
            assert v["op"] in {"encode", "decode"}, v["id"]
        elif v["kind"] == "sign":
            assert {"pub", "body", "sig_hex", "expect"} <= set(v), v["id"]
        elif v["kind"] == "settings_sign":
            assert {"values", "seq", "last_seq", "expect"} <= set(v), v["id"]
            assert v["expect"] in {"signed", "refused"} and (v["expect"] == "refused" or "expect_body" in v), v["id"]
        else:
            pytest.fail(f"unknown kind in {v['id']}")


def _keys():
    out = {}
    for dev, rec in json.loads((TEST_ONLY_DIR / "device-keys.json").read_text()).items():
        out[f"{dev}@{rec['epoch']}"] = bytes.fromhex(rec["key_hex"])
    for label, hexkey in json.loads((TEST_ONLY_DIR / "extra-keys.json").read_text()).items():
        out[label] = bytes.fromhex(hexkey)
    out["legacy"] = (TEST_ONLY_DIR / "legacy-secret.txt").read_text().strip().encode()
    return out


def _expected_header(label, ts, signed):
    return f"{ts}." + hmac.new(_keys()[label], f"{ts}.".encode() + signed.encode(), hashlib.sha256).hexdigest()


def _hmac_requests(vec):
    for step in (vec.get("setup") or []) + [vec["request"]]:
        yield step, step.get("signed_with") or vec["signed_with"], step.get("sig_check") or vec["sig_check"]


@pytest.mark.parametrize("vec", [v for v in ALL if v["kind"] == "http"], ids=lambda v: v["id"])
def test_x_sig_in_every_request_is_what_the_vector_says_it_is(vec):
    for step, label, check in _hmac_requests(vec):
        header = step["headers"].get("X-Sig")
        if check == "absent":
            assert header is None
        elif check == "malformed":
            assert header is not None and not re.fullmatch(r"\d+\.[0-9a-f]{64}", header)
        else:
            ts = int(header.split(".", 1)[0])
            signed = step["path"] if step["method"] == "GET" else step["body"]   # a GET signs path + query
            matches = header == _expected_header(label, ts, signed)
            assert matches is (check == "valid"), (vec["id"], label, check)


def test_signed_bodies_in_vectors_verify_and_keep_registry_order():
    seen = 0
    for v in ALL:
        if v["kind"] == "sign" and v["expect"] is True:
            assert kv.verify_body((KEY_DIR / v["pub"]).read_bytes(), v["body"], v["sig_hex"])
            assert re.fullmatch(r"[0-9a-f]{128}", v["sig_hex"]), v["id"]
            seen += 1
        bodies = []
        if v["kind"] == "http":
            for rel in (v.get("state") or {}).get("releases") or []:
                assert kv.verify_body((KEY_DIR / "ota-k1.pub.pem").read_bytes(),
                                      rel["manifest_body"], rel["manifest_sig"])
                bodies.append((rel["manifest_body"], registry.manifest_order()))
            expect_json = v["expect"].get("json") or {}
            if isinstance(expect_json.get("settings"), dict) and "body" in expect_json["settings"]:
                bodies.append((expect_json["settings"]["body"], registry.settings_order()))
            if isinstance(expect_json.get("ota"), dict) and "body" in expect_json["ota"]:
                bodies.append((expect_json["ota"]["body"], registry.manifest_order()))
        for body, order in bodies:
            keys = list(kv.decode(body))
            assert keys == [k for k in order if k in keys], (v["id"], body)
            assert not body.endswith(";")
    assert seen >= 3


def test_no_private_key_or_device_secret_outside_test_only():
    for path in PROTOCOL_DIR.rglob("*"):
        if not path.is_file() or TEST_ONLY_DIR in path.parents:
            continue
        text = path.read_text(encoding="utf-8", errors="ignore")
        assert "PRIVATE KEY" not in text, path
    readme = (TEST_ONLY_DIR / "README").read_text()
    assert "TEST ONLY — never provisioned to a real box" in readme
    for pub in ("settings.pub.pem", "ota-k1.pub.pem", "ota-k2.pub.pem"):
        assert "PUBLIC KEY" in (KEY_DIR / pub).read_text()


def test_pending_marks_are_strict_xfail_with_a_task_number():
    marked = [p for p in HTTP if p.marks]
    assert marked, "expected some vectors pending a later task"
    for p in marked:
        (mark,) = p.marks
        assert mark.kwargs["strict"] is True
        assert re.fullmatch(r"Task [3-9]", mark.kwargs["reason"])


# ---------------------------------------------------------------- harness unit tests

def test_subset_semantics():
    assert subset({"a": 1, "b": 2}, {"a": 1})
    assert not subset({"a": 1}, {"a": 2})
    assert not subset({"a": 1}, {"b": 1})
    assert subset([1, 2, 3], [3, 1])
    assert not subset([1, 2], [3])
    assert subset({"x": [{"k": 1, "z": 9}]}, {"x": [{"k": 1}]})
    assert subset(1.0, 1)
    assert not subset(True, 1) and not subset(1, True)
    assert not subset("a", ["a"])


def test_verifies_body_matcher_checks_the_sibling_body():
    priv = (TEST_ONLY_DIR / "settings-key.pem").read_bytes()
    body = "seq=1;i=300"
    sig = kv.sign_body(priv, body)
    want = {"settings": {"body": body, "sig": {"$verifies_body_with": "settings.pub.pem"}}}
    assert subset({"settings": {"body": body, "sig": sig}}, want)
    assert not subset({"settings": {"body": "seq=2;i=300", "sig": sig}}, want)
    assert not subset({"settings": {"body": body, "sig": sig}},
                      {"settings": {"body": body, "sig": {"$verifies_body_with": "ota-k1.pub.pem"}}})


def test_doc_matches_reads_flags_from_either_place():
    assert harness.doc_matches({"seq": 1, "qc": {"flags": ["a"]}}, {"seq": 1, "$flags": ["a"]})
    assert harness.doc_matches({"seq": 1, "quality_flags": ["a"]}, {"$flags": ["a"]})
    assert not harness.doc_matches({"seq": 1}, {"$flags": ["a"]})


def test_frozen_clock_pins_datetime_and_time(monkeypatch):
    import time as time_mod
    from datetime import timezone

    import src.api.sensors as sensors
    harness.freeze_clock(monkeypatch, 1795586400)
    assert time_mod.time() == 1795586400
    assert sensors.datetime.now(timezone.utc).timestamp() == 1795586400


def test_regeneration_is_idempotent(tmp_path):
    spec = importlib.util.spec_from_file_location(
        "make_vectors", Path(__file__).resolve().parents[2] / "tools" / "make_vectors.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    work = tmp_path / "1.7"
    shutil.copytree(PROTOCOL_DIR, work)
    mod.main(work)
    for path in sorted(PROTOCOL_DIR.rglob("*")):
        if path.is_file():
            assert (work / path.relative_to(PROTOCOL_DIR)).read_bytes() == path.read_bytes(), path
    assert {p.relative_to(work) for p in work.rglob("*") if p.is_file()} == \
           {p.relative_to(PROTOCOL_DIR) for p in PROTOCOL_DIR.rglob("*") if p.is_file()}


def test_regeneration_from_nothing_makes_a_complete_valid_tree(tmp_path):
    spec = importlib.util.spec_from_file_location(
        "make_vectors2", Path(__file__).resolve().parents[2] / "tools" / "make_vectors.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    work = tmp_path / "1.7"
    shutil.copytree(PROTOCOL_DIR, work, ignore=shutil.ignore_patterns("keys", "vectors"))
    mod.main(work)
    for name in ("settings-key.pem", "ota-k1.pem", "ota-k2.pem", "device-keys.json",
                 "extra-keys.json", "legacy-secret.txt", "signatures.json", "README"):
        assert (work / "keys" / "TEST-ONLY" / name).is_file(), name
    for name in ("settings.pub.pem", "ota-k1.pub.pem", "ota-k2.pub.pem"):
        assert (work / "keys" / name).is_file(), name
    assert len(list((work / "vectors").glob("*.json"))) == len(ALL)


def test_ts_marker_seeds_and_matches_datetimes():
    import datetime
    seeded = harness.revive({"a": [{"signed_at": {"$ts": 1795586400}}], "b": 1})
    stamp = seeded["a"][0]["signed_at"]
    assert stamp == datetime.datetime(2026, 11, 25, 6, 0, tzinfo=datetime.timezone.utc)
    assert subset({"ts": stamp}, {"ts": {"$ts": 1795586400}})
    assert subset({"ts": stamp.replace(tzinfo=None)}, {"ts": {"$ts": 1795586400}})   # naive = UTC
    assert not subset({"ts": stamp}, {"ts": {"$ts": 1795586401}})
    assert not subset({"ts": "x"}, {"ts": {"$ts": 1795586400}})
