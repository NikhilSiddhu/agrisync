"""Request authentication for 1.7 boxes (design 7.2, 7.3).

POST  X-Sig = <ts>.<64 lowercase hex>, HMAC-SHA256 over b"<ts>." + body with the
      device's own key. The +/-900 s window applies only when the newest reading
      says tq == "synced": a box with no clock signs with ts 0.
GET   the signed string is the path and query exactly as received, `&device=<id>`
      last. A GET always carries a clock, so the window always applies.

Devices that are not 1.7 (protocol "1.x", or no document) keep the shared secret
and src.hmac_auth. A 1.7 device never accepts it. The reason for a failure goes
to the log, never to the response body, except clock_skew, which the box needs
in order to drop to tq none.
"""
import hashlib
import hmac
import re
import time
from dataclasses import dataclass
from functools import wraps
from urllib.parse import parse_qsl, unquote_plus

from flask import current_app, g, jsonify, request

from src import hmac_auth
from src.box import devices
from src.db import get_db

WINDOW_S = 900
SOURCE_WARN_AT = 5
_XSIG = re.compile(r"^(\d{1,12})\.([0-9a-f]{64})$")


@dataclass(frozen=True)
class AuthResult:
    ok: bool
    device_id: str | None = None
    reason: str = ""


def _fail(device_id, reason):
    return AuthResult(False, device_id, reason)


def _check(key, header, signed: bytes, window: bool, now: int, device_id):
    m = _XSIG.match(header or "")
    if not m:
        return _fail(device_id, "malformed X-Sig")
    ts_text, sig = m.groups()
    if key is None:
        return _fail(device_id, "no key for device")
    expected = hmac.new(key, ts_text.encode() + b"." + signed, hashlib.sha256).hexdigest()
    if not hmac.compare_digest(sig, expected):
        return _fail(device_id, "signature mismatch")
    if window and abs(now - int(ts_text)) > WINDOW_S:
        return _fail(device_id, "clock_skew")
    return AuthResult(True, device_id)


def verify_post(body: bytes, header: str, device_id: str, newest_tq: str | None, now: int) -> AuthResult:
    return _check(devices.key_for(device_id), header, body, newest_tq == "synced", now, device_id)


def _raw_target() -> str:
    environ = request.environ
    raw = environ.get("RAW_URI") or environ.get("REQUEST_URI")
    if raw:
        return raw
    query = request.query_string.decode("latin-1")
    return request.path + ("?" + query if query else "")


def _device_param(target: str):
    """The id when `device=` appears exactly once and is the last query parameter, else None."""
    _, _, query = target.partition("?")
    parts = query.split("&") if query else []
    named = [p for p in parts if unquote_plus(p.partition("=")[0]) == "device"]
    if len(named) != 1 or parts[-1] is not named[0]:
        return None
    return named[0].partition("=")[2] or None


def verify_get(path_with_query: str, header: str, now: int) -> AuthResult:
    device_id = _device_param(path_with_query)
    if device_id is None:
        return _fail(None, "device param missing, repeated or not last")
    return _check(devices.key_for(device_id), header, path_with_query.encode(), True, now, device_id)


# ---------------------------------------------------------------- responses

def _source() -> str:
    return request.headers.get("CF-Connecting-IP") or request.remote_addr or "unknown"


def _count_failure(source: str, now: int):
    """auth_failures {source, hour, count}: read by Task 10."""
    try:
        hour = now // 3600
        db = get_db()
        db.auth_failures.update_one({"source": source, "hour": hour}, {"$inc": {"count": 1}}, upsert=True)
        count = db.auth_failures.find_one({"source": source, "hour": hour}).get("count", 0)
        if count >= SOURCE_WARN_AT:
            current_app.logger.warning("auth: %d failures from %s this hour", count, source)
    except Exception:
        current_app.logger.exception("auth: could not count a failure")


def _reject(device_id, reason):
    now = int(time.time())
    source = _source()
    current_app.logger.warning("rejected %s %s from %s (device %s): %s",
                               request.method, request.path, source, device_id, reason)
    _count_failure(source, now)
    return jsonify({"error": "clock_skew" if reason == "clock_skew" else "unauthorized"}), 401


# ---------------------------------------------------------------- decorators

def _newest_tq(items):
    """tq of the reading with the newest (boot, seq): the vectors decide by seq, newest listed first or not."""
    best, best_key = None, None
    for r in items:
        if not isinstance(r, dict):
            continue
        boot, seq = r.get("boot"), r.get("seq")
        k = (boot if isinstance(boot, int) else -1, seq if isinstance(seq, int) else -1)
        if best_key is None or k >= best_key:
            best, best_key = r, k
    return best.get("tq") if best else None


def _did(value):
    """The device id as sensors.build_reading stores it: str(), and None where it would refuse the reading."""
    return str(value) if value else None


def _post_identity(body: bytes):
    """(device_id, newest_tq) from a batch body, or None when it names no device."""
    import json
    try:
        data = json.loads(body)
    except (ValueError, RecursionError):      # RecursionError: absurdly nested JSON, which no box sends
        return None
    if isinstance(data, list):
        ids = {_did(r.get("device_id")) for r in data if isinstance(r, dict)}
        if not data or len(ids) != 1 or not all(isinstance(r, dict) for r in data):
            return None
        (device_id,) = ids
        return (device_id, _newest_tq(data)) if device_id else None
    if isinstance(data, dict):
        device_id = _did(data.get("device_id"))
        readings = data.get("readings")
        if not device_id:
            return None
        return device_id, _newest_tq(readings if isinstance(readings, list) else [])
    return None


def device_of_post(body: bytes):
    """The one device a batch body names, or None."""
    identity = _post_identity(body)
    return identity[0] if identity else None


def _named_ids():
    import json
    try:
        data = json.loads(request.get_data())
    except (ValueError, RecursionError):
        return set()
    items = data if isinstance(data, list) else [data] if isinstance(data, dict) else []
    if isinstance(data, dict) and isinstance(data.get("readings"), list):
        items = items + data["readings"]
    return {i for i in (_did(r.get("device_id")) for r in items if isinstance(r, dict)) if i}


def _box_post(identity_of, legacy_auth):
    """identity_of() -> (device_id, newest_tq) | None (names no device: 401) | LEGACY (no id to look up)."""
    def decorate(fn):
        legacy = legacy_auth(fn)

        @wraps(fn)
        def wrapper(*args, **kwargs):
            identity = identity_of()
            if identity is AMBIGUOUS:
                return _reject(None, "ambiguous device")
            if identity is LEGACY:
                return legacy(*args, **kwargs)
            if identity is None:
                # No single device to name. A 1.7 box never gets in this way; anything else is for the
                # legacy check, which refuses what it cannot verify and leaves shape errors to the route.
                if any(devices.protocol_of(i) == "1.7" for i in _named_ids()):
                    return _reject(None, "no single device named")
                return legacy(*args, **kwargs)
            device_id, newest_tq = identity
            if devices.protocol_of(device_id) != "1.7":
                return legacy(*args, **kwargs)
            result = verify_post(request.get_data(), request.headers.get("X-Sig", ""),
                                 device_id, newest_tq, int(time.time()))
            if not result.ok:
                return _reject(device_id, result.reason)
            return fn(*args, **kwargs)
        return wrapper
    return decorate


LEGACY = object()


def require_box_post(fn):
    """Batch route: the device comes from the body; 1.x devices keep the shared secret (or API key)."""
    return _box_post(lambda: _post_identity(request.get_data()), hmac_auth.require_device_auth)(fn)


AMBIGUOUS = object()


def photo_device_id():
    """The device a photo request names: `device` or `device_id`, in the query or a form field.

    A 1.7 device named anywhere must prove itself with its own key, so it wins over any other name
    (and the route stores under the id that was verified). AMBIGUOUS when several ids are named and one is
    1.7; None when nothing is named."""
    request.get_data()                       # cache the body first, so reading the form does not consume it
    named = []
    for source in (request.args, request.form):
        for field in ("device", "device_id"):
            value = source.get(field)
            if value and value not in named:
                named.append(value)
    boxes = [i for i in named if devices.protocol_of(i) == "1.7"]
    if boxes and len(named) > 1:
        return AMBIGUOUS                     # a 1.7 id beside any other id: no way to know whose key to ask for
    return boxes[0] if boxes else (named[0] if named else None)


def _photo_identity():
    device_id = photo_device_id()
    if device_id is AMBIGUOUS:
        return AMBIGUOUS
    return (device_id, None) if device_id else LEGACY      # a photo has no tq: no window


def require_box_photo(fn):
    """Photo route: the device comes from ?device= (or device_id, query or form); naming none is a 1.x upload."""
    return _box_post(_photo_identity, hmac_auth.require_hmac_only)(fn)


def require_box_get(fn):
    """Firmware GETs: `device=` selects the per-device scheme, otherwise the 1.6 shared secret."""
    legacy = hmac_auth.require_signed_get(fn)

    @wraps(fn)
    def wrapper(*args, **kwargs):
        target = _raw_target()
        if "device" not in {k for k, _ in parse_qsl(target.partition("?")[2], keep_blank_values=True)}:
            return legacy(*args, **kwargs)
        result = verify_get(target, request.headers.get("X-Sig", ""), int(time.time()))
        if not result.ok:
            return _reject(result.device_id, result.reason)
        g.verified_device_id = result.device_id        # routes use this, never a re-read of the query
        return fn(*args, **kwargs)
    return wrapper
