#!/usr/bin/env python3
"""A fault-injecting mock of the Rootstock 1.7 box API, for the box simulator and the soak.

  mock_server.py [--port 8717] [--host 127.0.0.1]
                 [--device-keys device-keys.json] [--device ID=HEXKEY ...]
                 [--settings-key settings-key.pem] [--release-key ota-k1.pem]
                 [--manifest manifest-1.7.1.txt --image firmware-1.7.1.signed.bin --ota-key k1]
                 [--dist DIR]   serve DIR/manifest-X.Y.Z.txt + DIR/firmware-X.Y.Z.signed.bin on demand
                                (switch with GET /_release?v=X.Y.Z; no release until the first switch)
                 [--log]        one line per request on stdout (no X-Sig, bodies or keys)
                 [--now EPOCH] [--slow-seconds 30]

Routes (the protocol/1.7/PROTOCOL.md contract; records are kept in memory):
  POST /api/v1/sensors/readings/batch   X-Sig: <ts>.<hex HMAC(key, "<ts>." + raw body)>.
        The +/-900 s window applies only when the newest reading (highest seq) is tq=synced;
        a failure is 401 {"error":"clock_skew"}. Reply: status, stored, duplicate,
        quarantined, ack_through, missing (8 lowest gap ranges), resend_from, and settings{} /
        ota{} when due. Array body (1..32) or object body with a "lost" declaration.
  GET  /api/v1/firmware/chunk?v=&off=&len=&device=<id>   X-Sig over the raw path+query as
        received. The device is the LAST query parameter. Always held to +/-900 s, ts=0 too.
        Reply: base64 of image[off:off+len].
  POST /api/v1/photos?device=<id>&name=&enc=b64&aec=&agc=&mean=&tries=&psram=   X-Sig over the
        raw body. 201 stored, 200 already_here, 400, 401, 413 (over 1 MB), 507 (photo_quota).
  Every reply carries a Date header (the mock clock).

What the mock deliberately does NOT model (the real Pi does; test those on the Pi side):
  - the OTA-offer and settings gates: battery, charging window, kill-switch, halt flags. The
    mock offers whenever a release is loaded and the box reports an older version.
  - the legacy 1.x vectors (pre-1.7 bodies and replies).
  - type checks on non-RH fields: only seq and the RH fields (sht_rh_pct, humidity_pct) are
    checked for quarantine; other fields are stored as given.
Bad / negative / oversized Content-Length gives 400 / 413, a short or slow body 400 (body_timeout).

Control routes (no auth, for tests and the simulator):
  GET /_fault?mode=M        M in: ok, 500, slow30, trunc, badsig_settings, stale_manifest,
                            bad_image, drop_ack, resend_from=N, clock_skew, photo_quota,
                            and three extras for the OTA-negative scenarios: badsig_manifest,
                            wrong_hw, replay_manifest. A mode stays until the next /_fault.
                            Bench modes (the box must refuse each; they need a key):
                            downgrade_manifest  (--release-key) re-signs the release with fw = min = the
                                running version minus one patch (floor x.y.0), exp = now + 1 day and
                                seq = release seq + 1000, so only NOT_NEWER is left to refuse it. It
                                is offered even though it is not newer: the one mode that skips the
                                older-version gate. Expected verdict MAN_NOT_NEWER; the box's
                                ver_floor (the min of its last install) can still pre-empt that with
                                MAN_BELOW_FLOOR.
                            replay_settings     (--settings-key) re-offers the exact body+sig the box
                                last applied (its set_seq), even when set_seq >= settings seq.
                                Expected SET_OLD.
                            stale_settings      (--settings-key) a fresh signed body, current values,
                                seq = box set_seq - 1; nothing is offered while set_seq < 2
                                (seq 1 would be newer than 0 and applied). Expected SET_OLD.
  GET /_time?now=EPOCH|real set or release the mock clock (Date header and the window).
  GET /_settings?k=v&...    change settings values; the seq goes up by exactly 1 and the box is
                            re-offered. Refused with 400 (nothing changes) what the Pi signer
                            refuses: out of range, s1-s3 over 14000, steps not 200 mV apart.
                            Add force=1 to sign out-of-bounds values anyway (to prove the box
                            itself rejects them).
  GET /_release?v=X.Y.Z     load DIR/manifest-X.Y.Z.txt + firmware-X.Y.Z.signed.bin from --dist as
                            the current release (v=none withdraws it). v must be N.N.N (1-4 digits
                            each); 400 and the old release kept if --dist is unset, v is bad or a
                            file is missing. Replies {"release", "seq", "sha256"}. Devices' ack and
                            missing state is untouched.
  GET /_state               what the server holds, as JSON: per device also last (the highest-seq
                            reading's seq, firmware, ota_state, reset, crash, sens, set_seq,
                            modem_steps, power_state, battery_v, boot, up_s), ota_log ([seq, ota_state]
                            on each change, last 200) and chunk_gets {count, last_off, versions};
                            top level release {fw, seq} or null.
  GET /_reset               forget everything.
"""
import argparse
import base64
import binascii
import bisect
import datetime
import hashlib
import hmac
import json
import re
import socket
import sys
import threading
import time
from email.utils import formatdate
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, unquote, urlsplit

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature

WINDOW_S = 900
MAX_BATCH = 32
MAX_LOST_RANGES = 8
MAX_MISSING = 8
PHOTO_MAX_BYTES = 1024 * 1024
BODY_HARD_CAP = 4 * 1024 * 1024
BODY_TIMEOUT_S = 10.0
RH_CEILING = 105.0
HW_ID = "phytoplex-a-wroom32d"
MANIFEST_ORDER = ("fw", "min", "size", "sha256", "seq", "exp", "hw")
SETTINGS_DEFAULTS = (("i", "300"), ("u", "900"), ("b", "12"), ("ct", "630,735,840"), ("ce", "0"),
                     ("cg", "4"), ("hr", "95"), ("hm", "30"), ("s1", "12000"), ("s2", "11800"),
                     ("s3", "11500"), ("ota_enabled", "1"))
FAULT_MODES = ("ok", "500", "slow30", "trunc", "badsig_settings", "stale_manifest", "bad_image",
               "drop_ack", "clock_skew", "photo_quota", "badsig_manifest", "wrong_hw",
               "replay_manifest", "downgrade_manifest", "replay_settings", "stale_settings")
LAST_FIELDS = ("seq", "firmware", "ota_state", "reset", "crash", "sens", "set_seq", "modem_steps",
               "power_state", "battery_v", "boot", "up_s",
               "tq", "ts_src", "air_temp_c", "humidity_pct", "pressure_hpa", "sht_temp_c", "sht_rh_pct",
               "canopy_temp_c", "soil_temp_c", "soil_kpa", "leaf_wet_mv", "rain_wet", "sky_temp_c",
               "ir_amb_c", "panel_v")
_LOG_DEVICE = re.compile(r"^[A-Za-z0-9_.:-]{1,64}$")
_LOG_NUM = re.compile(r"^[0-9]{1,12}$")
DOWNGRADE_SEQ_BUMP = 1000
_LOG_LOCK = threading.Lock()
OTA_LOG_MAX = 200
_RELEASE_V = re.compile(r"^\d{1,4}\.\d{1,4}\.\d{1,4}$", re.ASCII)
_UNSET = object()
# Reading field types (copied from rootstock protocol/1.7/fields.json; a test compares them).
FIELD_TYPES = {
    "device_id": "str", "seq": "int", "tq": "str", "ts_src": "str", "sync_age_s": "int", "boot": "int",
    "up_s": "int", "sampled_at": "int", "sht_temp_c": "float", "sht_rh_pct": "float",
    "sht_heater_s_ago": "int", "air_temp_c": "float", "humidity_pct": "float", "pressure_hpa": "float",
    "canopy_temp_c": "float", "soil_temp_c": "float", "soil_kpa": "float", "leaf_wet_mv": "float",
    "rain_tips": "int", "rain_wet": "float", "sky_temp_c": "float", "ir_amb_c": "float",
    "panel_v": "float", "battery_v": "float", "power_state": "int", "sens": "object",
    "modem_steps": "object", "crash": "object", "reset": "str", "core": "str", "idf": "str",
    "firmware": "str", "rssi": "float", "q_unacked": "int", "free_heap": "int", "min_heap": "int",
    "flash_free_kb": "int", "interval_s": "int", "set_seq": "int", "ota_state": "str"}
NULLABLE = {"sync_age_s", "sampled_at", "sht_temp_c", "sht_rh_pct", "sht_heater_s_ago", "air_temp_c",
            "humidity_pct", "pressure_hpa", "canopy_temp_c", "soil_temp_c", "soil_kpa", "leaf_wet_mv",
            "rain_tips", "rain_wet", "sky_temp_c", "ir_amb_c", "panel_v", "battery_v", "crash", "reset",
            "rssi", "ota_state"}
_PY_TYPES = {"str": (str,), "int": (int,), "float": (int, float), "object": (dict,)}
# Settings bounds (from protocol/1.7/settings.json) that /_settings enforces unless force=1.
SETTINGS_BOUNDS = {"i": (60, 1800), "u": (300, 3600), "b": (1, 12), "ce": (-2, 2), "cg": (0, 6),
                   "hr": (90, 99), "hm": (10, 120), "s1": (11800, 14000), "s2": (11600, 14000),
                   "s3": (11300, 14000), "ota_enabled": (0, 1)}
_XSIG = re.compile(r"^(\d{1,12})\.([0-9a-fA-F]{64})$")


def _version(v):
    try:
        return tuple(int(x) for x in str(v).split("."))
    except ValueError:
        return ()


def sig_hex_for(key, body: bytes) -> str:
    r, s = decode_dss_signature(key.sign(body, ec.ECDSA(hashes.SHA256())))
    return f"{r:064x}{s:064x}"


def flip_last_nibble(h: str) -> str:
    return h[:-1] + ("0" if h[-1] != "0" else "1")


def hmac_sig(key: bytes, ts, payload: bytes) -> str:
    """The X-Sig header value a box would send."""
    return f"{ts}." + hmac.new(key, f"{ts}.".encode() + payload, hashlib.sha256).hexdigest()


def parse_kv(body):
    return dict(p.split("=", 1) for p in body.split(";"))


def join_kv(order, values):
    return ";".join(f"{k}={values[k]}" for k in order if k in values)


def settings_refusal(s):
    """Why the Pi signer would refuse this settings set, or None. Mirrors settings.json."""
    iv = {}
    for k, (lo, hi) in SETTINGS_BOUNDS.items():
        try:
            iv[k] = int(str(s[k]))
        except (KeyError, ValueError):
            return f"{k}_not_int"
        if not lo <= iv[k] <= hi:
            return f"{k}_out_of_range"
    try:
        ct = [int(x) for x in str(s["ct"]).split(",") if x != ""]
    except (KeyError, ValueError):
        return "ct_bad"
    if len(ct) > 4 or any(not 0 <= x <= 1439 for x in ct):
        return "ct_out_of_range"
    if iv["s1"] - iv["s2"] < 200 or iv["s2"] - iv["s3"] < 200:
        return "steps_not_descending_by_200"
    return None


class Release:
    def __init__(self, body, sig, image, key_id="k1"):
        self.body, self.sig, self.image, self.key_id = body, sig, image, key_id
        self.fields = parse_kv(body)

    @classmethod
    def from_files(cls, manifest_path, image_path, key_id="k1"):
        lines = Path(manifest_path).read_text().split("\n")
        return cls(lines[0], lines[1], Path(image_path).read_bytes(), key_id)

    @classmethod
    def from_dist(cls, dist, v, key_id="k1"):
        """v must already have passed _RELEASE_V; the path is built from nothing else."""
        rel = cls.from_files(Path(dist) / f"manifest-{v}.txt", Path(dist) / f"firmware-{v}.signed.bin", key_id)
        f = rel.fields
        if any(k not in f for k in MANIFEST_ORDER):
            raise ValueError("manifest_missing_key")
        if f["fw"] != v:
            raise ValueError("manifest_fw_mismatch")
        if f["sha256"] != hashlib.sha256(rel.image).hexdigest():
            raise ValueError("manifest_sha256_mismatch")
        if f["size"] != str(len(rel.image)):
            raise ValueError("manifest_size_mismatch")
        return rel

    def summary(self):
        try:
            seq = int(self.fields.get("seq"))
        except (TypeError, ValueError):
            seq = None
        return {"release": self.fields.get("fw"), "seq": seq, "sha256": self.fields.get("sha256")}


class State:
    """Everything the server remembers. One lock guards all of it."""

    def __init__(self, device_keys, settings_key=None, release_key=None, release=None, now=None,
                 slow_seconds=30.0, body_timeout=BODY_TIMEOUT_S, dist=None, ota_key_id="k1"):
        self.dist, self.ota_key_id = dist, ota_key_id
        self.body_timeout = body_timeout
        self.lock = threading.RLock()
        self.device_keys = dict(device_keys)           # id -> bytes
        self.settings_key = settings_key
        self.release_key = release_key
        self.release = release
        self.fixed_now = now
        self.slow_seconds = slow_seconds
        self.fault = "ok"
        self.resend_n = None
        self.reset()

    def reset(self):
        with self.lock:
            self.devices = {}
            self.photos = {}                           # sha256 -> (device, name)
            self.photo_quarantine = []
            self.settings = dict(SETTINGS_DEFAULTS)
            self.settings_seq = 1
            self.offered_settings = {}                 # settings seq -> (body, sig) as first offered
            self.requests = 0

    def now(self):
        return int(self.fixed_now if self.fixed_now is not None else time.time())

    def dev(self, device):
        # "iv" = sorted disjoint [a, b] intervals of every received seq (stored, quarantined or
        # lost), so a huge seq or a huge lost range costs O(intervals), never O(seq).
        return self.devices.setdefault(device, {"readings": {}, "sseq": [], "iv": [], "lost": [],
                                                "ack": 0, "hw": 0, "quarantine_log": [],
                                                "ota_log": [], "ota_prev": _UNSET,
                                                "chunks": {"count": 0, "last_off": None, "versions": {}}})

    # ---- fault -----------------------------------------------------------------------------
    def set_fault(self, mode):
        if mode.startswith("resend_from="):
            n = mode.split("=", 1)[1]
            if not n.isdigit() or int(n) < 1:
                return False
            self.fault, self.resend_n = "resend_from", int(n)
            return True
        if mode in FAULT_MODES:
            self.fault, self.resend_n = mode, None
            return True
        return False

    # ---- ack and missing -------------------------------------------------------------------
    @staticmethod
    def _add(iv, a, b, adjacent):
        """Merge [a, b] into the sorted disjoint interval list (adjacent ones too if asked)."""
        adj = 1 if adjacent else 0
        lo = bisect.bisect_left(iv, a - adj, key=lambda x: x[1])
        hi = bisect.bisect_right(iv, b + adj, key=lambda x: x[0])
        if lo < hi:
            a, b = min(a, iv[lo][0]), max(b, iv[hi - 1][1])
        iv[lo:hi] = [[a, b]]

    @staticmethod
    def recompute(d):
        iv = d["iv"]
        d["ack"] = iv[0][1] if iv and iv[0][0] == 1 else 0

    @staticmethod
    def missing(d):
        out, cursor = [], 0
        for a, b in d["iv"]:
            if a > cursor + 1:
                out.append([cursor + 1, a - 1])
                if len(out) == MAX_MISSING:
                    break
            cursor = b
        return out

    @staticmethod
    def lost_count(d):
        """Declared-lost seqs that were never stored (a stored reading is not lost)."""
        n, ss = 0, d["sseq"]
        for a, b in d["lost"]:
            n += (b - a + 1) - (bisect.bisect_right(ss, b) - bisect.bisect_left(ss, a))
        return n

    # ---- batch -----------------------------------------------------------------------------
    @staticmethod
    def _quarantine_reason(r):
        if not isinstance(r, dict) or not isinstance(r.get("seq"), int) or isinstance(r.get("seq"), bool) \
                or r["seq"] < 1:
            return "no_seq"
        for f, t in FIELD_TYPES.items():
            if f not in r:
                continue
            v = r[f]
            if v is None:
                if f not in NULLABLE:
                    return "type"
            elif isinstance(v, bool) or not isinstance(v, _PY_TYPES[t]):
                return "type"
        for f in ("sht_rh_pct", "humidity_pct"):
            v = r.get(f)
            if v is not None and v > RH_CEILING:
                return "impossible_value"
        return None

    def ingest(self, device, readings, lost):
        """Returns (http status, dict). Nothing is stored on a 400."""
        d = self.dev(device)
        # classify without committing
        stored, dup, quar = [], 0, []
        seen = {}
        for r in readings:
            why = self._quarantine_reason(r)
            if why:
                quar.append((r, why))
                continue
            s = r["seq"]
            prior = d["readings"].get(s, seen.get(s))
            if prior is None:
                seen[s] = r
                stored.append(r)
            elif prior == r:
                dup += 1
            else:
                quar.append((r, "seq_conflict"))
        hw_after = max([d["hw"], *(r["seq"] for r in stored),
                        *(r["seq"] for r, w in quar if w in ("impossible_value", "type", "seq_conflict")
                          and isinstance(r.get("seq"), int))])
        if lost and any(b > hw_after for _, b in lost):
            return 400, {"error": "lost_above_high_water"}
        # ota_prev follows arrival order across batches (within one batch, seq order)
        for r in sorted(stored, key=lambda x: x["seq"]):
            s = r["seq"]
            d["readings"][s] = r
            if "ota_state" in r and r["ota_state"] != d["ota_prev"]:
                d["ota_prev"] = r["ota_state"]
                d["ota_log"].append([s, r["ota_state"]])
                del d["ota_log"][:-OTA_LOG_MAX]
            bisect.insort(d["sseq"], s)
            self._add(d["iv"], s, s, True)
        for r, why in quar:
            d["quarantine_log"].append(why)
            if why not in ("no_seq", "seq_conflict"):   # a conflict's seq is already stored
                self._add(d["iv"], r["seq"], r["seq"], True)
        d["hw"] = hw_after
        self.recompute(d)
        if lost:
            for a, b in lost:
                a = max(a, d["ack"] + 1)
                if a <= b:
                    self._add(d["lost"], a, b, False)
                    self._add(d["iv"], a, b, True)
            self.recompute(d)
        return 200, {"status": "ok", "stored": len(stored), "duplicate": dup, "quarantined": len(quar)}

    # ---- the optional reply parts ----------------------------------------------------------
    def settings_block(self, newest):
        if self.settings_key is None:
            return None
        set_seq = (newest or {}).get("set_seq", 0)
        if not isinstance(set_seq, int) or isinstance(set_seq, bool):
            set_seq = 0
        mode = self.fault
        if mode == "replay_settings":                  # what the box applied last, whatever its seq
            old = self.offered_settings.get(set_seq)
            return {"body": old[0], "sig": old[1], "seq": set_seq} if old else None
        if mode == "stale_settings":
            if set_seq < 2:
                return None
            seq = set_seq - 1
            body = join_kv(["seq", *(k for k, _ in SETTINGS_DEFAULTS)], {"seq": seq, **self.settings})
            return {"body": body, "sig": sig_hex_for(self.settings_key, body.encode()), "seq": seq}
        if set_seq >= self.settings_seq:
            return None
        body = join_kv(["seq", *(k for k, _ in SETTINGS_DEFAULTS)], {"seq": self.settings_seq, **self.settings})
        sig = sig_hex_for(self.settings_key, body.encode())
        self.offered_settings[self.settings_seq] = (body, sig)
        if mode == "badsig_settings":
            sig = flip_last_nibble(sig)
        return {"body": body, "sig": sig, "seq": self.settings_seq}

    def manifest_for(self, running=()):
        """(body, sig) as the current fault wants it, or None if there is no release."""
        rel = self.release
        if rel is None:
            return None
        body, sig = rel.body, rel.sig
        mode = self.fault
        if mode == "downgrade_manifest" and self.release_key is not None and len(running) == 3:
            f = dict(rel.fields)
            f["fw"] = f["min"] = f"{running[0]}.{running[1]}.{max(0, running[2] - 1)}"
            f["exp"] = str(self.now() + 86400)
            try:
                seq = int(f["seq"]) + DOWNGRADE_SEQ_BUMP
            except (KeyError, ValueError):
                seq = DOWNGRADE_SEQ_BUMP
            f["seq"] = str(min(seq, 2**32 - 2))               # a u32 in 1..2^32-1, never the top
            body = join_kv(MANIFEST_ORDER, f)
            sig = sig_hex_for(self.release_key, body.encode())
        elif mode in ("stale_manifest", "wrong_hw", "replay_manifest") and self.release_key is not None:
            f = dict(rel.fields)
            if mode == "stale_manifest":
                f["exp"] = str(self.now() - 3600)
            elif mode == "wrong_hw":
                f["hw"] = "some-other-board"
            else:
                f["seq"] = "1"
            body = join_kv(MANIFEST_ORDER, f)
            sig = sig_hex_for(self.release_key, body.encode())
        elif mode == "badsig_manifest":
            sig = flip_last_nibble(sig)
        return body, sig

    def ota_block(self, newest):
        if self.release is None:
            return None
        running = _version((newest or {}).get("firmware", ""))
        if not running:
            return None
        if self.fault == "downgrade_manifest":
            if self.release_key is None:
                return None
        elif running >= _version(self.release.fields.get("fw", "")):
            return None
        mf = self.manifest_for(running)
        return {"body": mf[0], "sig": mf[1], "key": self.release.key_id}

    def batch_reply(self, device, newest, base):
        d = self.dev(device)
        reply = dict(base)
        reply["ack_through"] = d["ack"]
        reply["missing"] = self.missing(d)
        resend = None
        if self.fault == "resend_from" and d["ack"] < self.resend_n:
            resend = self.resend_n
        reply["resend_from"] = resend
        s = self.settings_block(newest)
        if s:
            reply["settings"] = s
        o = self.ota_block(newest)
        if o:
            reply["ota"] = o
        return reply

    def snapshot(self):
        out = {}
        for dev, d in self.devices.items():
            out[dev] = {"ack_through": d["ack"], "high_water": d["hw"], "stored": len(d["readings"]),
                        "stored_seqs": list(d["sseq"]), "quarantined": len(d["quarantine_log"]),
                        "lost": [list(r) for r in d["lost"]], "lost_count": self.lost_count(d),
                        "missing": self.missing(d), "ota_log": [list(x) for x in d["ota_log"]],
                        "chunk_gets": {**d["chunks"], "versions": dict(d["chunks"]["versions"])}}
            if d["sseq"]:
                r = d["readings"][d["sseq"][-1]]
                out[dev]["last"] = {k: r[k] for k in LAST_FIELDS if k in r}
        rel = self.release
        return {"release": {"fw": rel.fields.get("fw"), "seq": rel.summary()["seq"]} if rel else None,
                "fault": self.fault if self.fault != "resend_from" else f"resend_from={self.resend_n}",
                "now": self.now(), "settings_seq": self.settings_seq, "devices": out,
                "photos": len(self.photos), "requests": self.requests}


class Handler(BaseHTTPRequestHandler):
    server_version = "AgriSyncMock/1.7"
    protocol_version = "HTTP/1.0"                      # one request per connection

    _status = None
    _device = None

    def log_message(self, *a):
        pass

    def logged(self, fn):
        """Run a request handler; with --log print one line afterwards (never X-Sig or a body)."""
        try:
            fn()
        finally:
            if getattr(self.server, "log_requests", False):
                url = urlsplit(self.path)
                path = re.sub(r"[^\x21-\x7e]", "?", url.path)
                if path == "/api/v1/firmware/chunk":
                    q = parse_qs(url.query)
                    ok = {"v": _RELEASE_V, "off": _LOG_NUM}
                    kept = [f"{k}={q[k][0] if ok[k].fullmatch(q[k][0]) else '?'}" for k in ok if k in q]
                    path += ("?" + "&".join(kept)) if kept else ""
                dev = self._device if self._device and _LOG_DEVICE.fullmatch(self._device) else None
                if self._device and dev is None:
                    dev = "?"
                with _LOG_LOCK:                              # one write per line, never interleaved
                    sys.stdout.write(f"{datetime.datetime.now().isoformat(timespec='seconds')} "
                                     f"{self.client_address[0]} {self.command} {path} "
                                     f"{self._status if self._status is not None else '-'} {dev or '-'}\n")
                    sys.stdout.flush()

    @property
    def st(self) -> State:
        return self.server.state

    # ---- plumbing --------------------------------------------------------------------------
    def date_time_string(self, timestamp=None):
        """send_response() writes the Date header from this: it is the mock clock."""
        return formatdate(self.st.now(), usegmt=True)

    def reply(self, status, obj=None, text=None, headers=None):
        self._status = status
        raw = text.encode() if text is not None else json.dumps(obj).encode()
        ctype = "text/plain" if text is not None else "application/json"
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(raw)))
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.st.fault == "trunc" and status < 300 and not self.path.startswith("/_"):
            self.wfile.write(raw[:max(1, len(raw) // 2)])
            self.wfile.flush()
            self.close_connection = True
            return                                     # cut: Content-Length is not met
        self.wfile.write(raw)

    def drop(self):
        self.close_connection = True
        try:
            self.connection.shutdown(2)
        except OSError:
            pass

    def read_body(self):
        """The raw body, read once (also before a fault reply, so the client is never reset).

        Returns bytes, or None after answering 400 (bad Content-Length / short or slow body) or
        413 (over the hard cap). Callers must stop on None; the reply is already sent.
        """
        if hasattr(self, "_body"):
            return self._body
        self._body = None
        cl = (self.headers.get("Content-Length") or "0").strip()
        if not cl.isdigit() or not cl.isascii():
            self.close_connection = True
            self.reply(400, {"error": "bad_content_length"})
            return None
        n = int(cl) if len(cl) <= 18 else BODY_HARD_CAP + 1
        if n > BODY_HARD_CAP:
            self.close_connection = True
            self.reply(413, {"error": "too_large"})
            return None
        try:
            self.connection.settimeout(self.st.body_timeout)
            data = self.rfile.read(n)
        except (socket.timeout, OSError):
            data = b""
        if len(data) != n:
            self.close_connection = True
            self.reply(400, {"error": "short_body"})
            return None
        self._body = data
        return data

    def pre_fault(self):
        """True when the fault answered the request already."""
        if self.path.startswith("/_"):
            return False
        mode = self.st.fault
        if mode == "slow30":
            time.sleep(self.st.slow_seconds)
        if mode == "500":
            self.reply(500, {"error": "injected"})
            return True
        return False

    # ---- auth ------------------------------------------------------------------------------
    def check_sig(self, device, ts_payload, header):
        """401 reply sent and False on a bad signature; else (True, ts)."""
        m = _XSIG.match(header or "")
        key = self.st.device_keys.get(device)
        if not m or key is None:
            return None
        ts, given = int(m.group(1)), m.group(2).lower()
        want = hmac.new(key, f"{m.group(1)}.".encode() + ts_payload, hashlib.sha256).hexdigest()
        return ts if hmac.compare_digest(given, want) else None

    def skewed(self, ts):
        return abs(self.st.now() - ts) > WINDOW_S or self.st.fault == "clock_skew"

    def unauthorized(self):
        self.reply(401, {"error": "unauthorized"})

    def clock_skew(self):
        self.reply(401, {"error": "clock_skew"})

    # ---- routes ----------------------------------------------------------------------------
    def do_GET(self):
        self.logged(self._get)

    def do_POST(self):
        self.logged(self._post)

    def _get(self):
        with self.st.lock:
            self.st.requests += 1
        url = urlsplit(self.path)
        if url.path.startswith("/_"):
            return self.control(url)
        if self.pre_fault():
            return
        if url.path == "/api/v1/firmware/chunk":
            return self.chunk(url)
        self.reply(404, {"error": "not_found"})

    def _post(self):
        with self.st.lock:
            self.st.requests += 1
        url = urlsplit(self.path)
        if self.read_body() is None:
            return                                      # already answered 400 / 413
        if self.pre_fault():
            return
        if url.path == "/api/v1/sensors/readings/batch":
            return self.batch()
        if url.path == "/api/v1/photos":
            return self.photo(url)
        self.reply(404, {"error": "not_found"})

    def control(self, url):
        q = parse_qs(url.query, keep_blank_values=True)
        st = self.st
        with st.lock:
            if url.path == "/_fault":
                mode = (q.get("mode") or [""])[0]
                if not st.set_fault(mode):
                    return self.reply(400, {"error": "unknown_mode", "modes": list(FAULT_MODES) + ["resend_from=N"]})
                return self.reply(200, {"mode": mode})
            if url.path == "/_time":
                v = (q.get("now") or [""])[0]
                if v == "real":
                    st.fixed_now = None
                elif v.isdigit():
                    st.fixed_now = int(v)
                else:
                    return self.reply(400, {"error": "bad_now"})
                return self.reply(200, {"now": st.now()})
            if url.path == "/_settings":
                force = q.pop("force", [""])[0] == "1"       # explicit: sign out-of-bounds anyway
                known = {k for k, _ in SETTINGS_DEFAULTS}
                if any(k not in known for k in q):
                    return self.reply(400, {"error": "unknown_key"})
                if not force:
                    why = settings_refusal({**st.settings, **{k: v[0] for k, v in q.items()}})
                    if why:
                        return self.reply(400, {"error": "settings_refused", "why": why})
                for k, v in q.items():
                    st.settings[k] = v[0]
                st.settings_seq += 1
                return self.reply(200, {"seq": st.settings_seq})
            if url.path == "/_release":
                v = (q.get("v") or [""])[0]
                if st.dist is None:
                    return self.reply(400, {"error": "no_dist"})
                if v == "none":
                    st.release = None
                    return self.reply(200, {"release": None, "seq": None, "sha256": None})
                if not _RELEASE_V.fullmatch(v):
                    return self.reply(400, {"error": "bad_version"})
                try:
                    rel = Release.from_dist(st.dist, v, st.ota_key_id)
                except (OSError, IndexError, ValueError):
                    return self.reply(400, {"error": "release_unreadable"})
                st.release = rel
                return self.reply(200, rel.summary())
            if url.path == "/_state":
                return self.reply(200, st.snapshot())
            if url.path == "/_reset":
                st.reset()
                return self.reply(200, {"reset": True})
        self.reply(404, {"error": "not_found"})

    def batch(self):
        raw = self.read_body()
        try:
            doc = json.loads(raw)
        except ValueError:
            return self.unauthorized()                 # no device to name, so no key to check
        if isinstance(doc, list):
            readings, lost = doc, None
            device = next((r.get("device_id") for r in readings if isinstance(r, dict)), None)
        elif isinstance(doc, dict):
            readings, lost = doc.get("readings"), doc.get("lost")
            device = doc.get("device_id")
        else:
            return self.unauthorized()
        if not isinstance(device, str) or not readings and isinstance(doc, list):
            return self.unauthorized()                 # empty array: 401 too
        self._device = device
        ts = self.check_sig(device, raw, self.headers.get("X-Sig"))
        if ts is None:
            return self.unauthorized()
        st = self.st
        with st.lock:
            seqd = [r for r in (readings if isinstance(readings, list) else [])
                    if isinstance(r, dict) and isinstance(r.get("seq"), int) and not isinstance(r.get("seq"), bool)]
            newest = max(seqd, key=lambda r: r["seq"]) if seqd else None
            if newest is not None and newest.get("tq") == "synced" and self.skewed(ts):
                return self.clock_skew()
            if isinstance(doc, list) and len(doc) > MAX_BATCH:
                return self.reply(413, {"error": "too_many"})
            if isinstance(doc, dict):
                err = self.validate_object(doc, device)
                if err:
                    return self.reply(400, {"error": err})
                if len(doc["readings"]) > MAX_BATCH:
                    return self.reply(413, {"error": "too_many"})
                lost = [tuple(x) for x in doc["lost"]]
            status, base = st.ingest(device, readings, lost)
            if status != 200:
                return self.reply(status, base)
            if st.fault == "drop_ack":
                return self.drop()
            self.reply(200, st.batch_reply(device, newest, base))

    @staticmethod
    def validate_object(doc, device):
        if not isinstance(doc.get("readings"), list):
            return "bad_readings"
        lost = doc.get("lost")
        if not isinstance(lost, list) or not lost or len(lost) > MAX_LOST_RANGES:
            return "bad_lost"
        for x in lost:
            if (not isinstance(x, list) or len(x) != 2
                    or any(not isinstance(v, int) or isinstance(v, bool) for v in x)
                    or not 1 <= x[0] <= x[1]):
                return "bad_lost"
        if any(isinstance(r, dict) and r.get("device_id") != device for r in doc["readings"]):
            return "device_mismatch"
        return None

    def chunk(self, url):
        # The device is the LAST query parameter; the signature covers the path as received.
        parts = self.path.partition("?")[2].split("&")     # raw: a fragment is not stripped
        if not parts or not parts[-1].startswith("device="):
            return self.unauthorized()
        device = unquote(parts[-1][len("device="):])
        self._device = device
        ts = self.check_sig(device, self.path.encode(), self.headers.get("X-Sig"))
        if ts is None:
            return self.unauthorized()
        if self.skewed(ts):                             # a GET is always windowed, ts=0 included
            return self.clock_skew()
        q = parse_qs("&".join(parts[:-1]))
        rel = self.st.release
        try:
            off, ln = int(q["off"][0]), int(q["len"][0])
        except (KeyError, ValueError, IndexError):
            return self.reply(400, {"error": "bad_range"})
        if rel is None or q.get("v", [""])[0] != rel.fields.get("fw"):
            return self.reply(404, {"error": "no_such_release"})
        if off < 0 or ln < 1 or off >= len(rel.image):
            return self.reply(400, {"error": "bad_range"})
        piece = bytearray(rel.image[off:off + ln])
        with self.st.lock:
            g = self.st.dev(device)["chunks"]
            g["count"] += 1
            g["last_off"] = off
            g["versions"][rel.fields.get("fw")] = g["versions"].get(rel.fields.get("fw"), 0) + 1
        if self.st.fault == "bad_image":
            piece[0] ^= 0xFF
        self.reply(200, text=base64.b64encode(bytes(piece)).decode())

    def photo(self, url):
        q = parse_qs(url.query, keep_blank_values=True)
        device = (q.get("device") or [""])[0]
        self._device = device
        raw = self.read_body()
        if self.check_sig(device, raw, self.headers.get("X-Sig")) is None:
            return self.unauthorized()
        if (q.get("enc") or [""])[0] == "b64":
            try:
                img = base64.b64decode(raw, validate=True)
            except (binascii.Error, ValueError):
                return self.reply(400, {"error": "bad_base64"})
        else:
            img = raw
        if len(img) > PHOTO_MAX_BYTES:
            return self.reply(413, {"error": "too_large"})
        st = self.st
        with st.lock:
            if not img.startswith(b"\xff\xd8"):
                st.photo_quarantine.append(device)
                return self.reply(400, {"error": "not_jpeg"})
            sha = hashlib.sha256(img).hexdigest()
            if sha in st.photos:
                return self.reply(200, {"status": "already_here"})
            if st.fault == "photo_quota":
                return self.reply(507, {"error": "quota"})
            st.photos[sha] = (device, (q.get("name") or [""])[0])
            if st.fault == "drop_ack":
                return self.drop()
            self.reply(201, {"status": "stored", "sha256": sha})


class MockServer:
    """Start and stop the mock on an ephemeral port (port=0) for tests and the simulator."""

    def __init__(self, device_keys, host="127.0.0.1", port=0, log=False, **state_kw):
        self.state = State(device_keys, **state_kw)
        self.httpd = ThreadingHTTPServer((host, port), Handler)
        self.httpd.log_requests = log
        self.httpd.daemon_threads = True
        self.httpd.state = self.state
        self.thread = None

    @property
    def port(self):
        return self.httpd.server_address[1]

    @property
    def url(self):
        return f"http://127.0.0.1:{self.port}"

    def start(self):
        self.thread = threading.Thread(target=lambda: self.httpd.serve_forever(poll_interval=0.02), daemon=True)
        self.thread.start()
        return self

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        if self.thread:
            self.thread.join(5)

    def __enter__(self):
        return self.start()

    def __exit__(self, *a):
        self.stop()


def _load_key(path):
    return serialization.load_pem_private_key(Path(path).read_bytes(), password=None)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8717)
    ap.add_argument("--device-keys", type=Path, help='JSON {"ID": {"epoch": 2, "key_hex": "..."}}')
    ap.add_argument("--device", action="append", default=[], metavar="ID=HEXKEY")
    ap.add_argument("--settings-key", type=Path, help="settings signing key (PEM); without it no settings are offered")
    ap.add_argument("--release-key", type=Path, help="release key (PEM); only the manifest fault modes need it")
    ap.add_argument("--manifest", type=Path, help="manifest-<ver>.txt from sign_release.py")
    ap.add_argument("--image", type=Path, help="firmware-<ver>.signed.bin from sign_release.py")
    ap.add_argument("--ota-key", default="k1", choices=("k1", "k2"))
    ap.add_argument("--dist", type=Path, help="dir of manifest-X.Y.Z.txt / firmware-X.Y.Z.signed.bin; "
                    "pick the release with GET /_release?v=X.Y.Z")
    ap.add_argument("--log", action="store_true", help="print one line per request to stdout")
    ap.add_argument("--now", type=int, help="freeze the mock clock at this epoch")
    ap.add_argument("--slow-seconds", type=float, default=30.0)
    a = ap.parse_args(argv)
    keys = {}
    if a.device_keys:
        keys.update({k: bytes.fromhex(v["key_hex"]) for k, v in json.loads(a.device_keys.read_text()).items()})
    for item in a.device:
        k, _, v = item.partition("=")
        keys[k] = bytes.fromhex(v)
    if not keys:
        ap.error("give --device-keys or --device ID=HEXKEY")
    if bool(a.manifest) != bool(a.image):
        ap.error("--manifest and --image go together")
    srv = MockServer(
        keys, host=a.host, port=a.port, now=a.now, slow_seconds=a.slow_seconds, log=a.log,
        dist=a.dist, ota_key_id=a.ota_key,
        settings_key=_load_key(a.settings_key) if a.settings_key else None,
        release_key=_load_key(a.release_key) if a.release_key else None,
        release=Release.from_files(a.manifest, a.image, a.ota_key) if a.manifest else None)
    print(f"mock server on http://{a.host}:{srv.port}  devices: {', '.join(keys)}", flush=True)
    try:
        srv.httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
