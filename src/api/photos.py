"""Canopy image gallery, the upload endpoint, and admin housekeeping.

Goes at:  ~/agrisync/src/api/photos.py

VIEWING
    Dashboard "See the field"  ->  api.agrisync.tech/photos
      -> Cloudflare Access shows its own login. Your app never sees an
         unauthenticated visitor and never handles a password.
      -> granted already?   gallery
      -> requested already? "waiting on approval"
      -> neither?           request form, and your phone gets a notification

    Anyone in ADMIN_EMAILS skips all of that.

UPLOADING
    Board B posts each JPEG over UART to Board A, which signs it and pushes it
    through the modem. The image is written to SD first, so a failed upload
    loses nothing.

    The cellular path sends base64. Measured: a raw JPEG through the A7670C's
    AT+HTTPDATA arrives with the same byte count and a valid header but a
    different hash, so the modem substitutes byte values in flight. Base64
    keeps it inside the ASCII range that JSON readings already survive.

ADMIN
    Download everything as a zip, or select and delete. Restricted to
    ADMIN_EMAILS, checked server side on every request - a hidden button is
    not a permission.

WHAT THE GATE CANNOT DO
    Stop someone saving an image they can see. Anything a browser renders can
    be screenshotted. What it buys you is that the folder is not listable, the
    files are not on a public path, and you know who asked and who you
    approved.
"""
import base64
import io
import re
import zipfile
from functools import wraps
from datetime import datetime, timezone
from pathlib import Path

from flask import (Blueprint, abort, current_app, jsonify, redirect,
                   render_template, request, send_file, send_from_directory,
                   url_for)

from src import notify, visitors, whoami
from src.box import devices, photos as box_photos
from src.box.auth import photo_device_id, require_box_photo
from src.db import get_db

bp = Blueprint("photos", __name__)

# Camera filenames look like img_00062_000004.jpg. Anything outside this set is
# refused outright - rejecting beats sanitising a hostile path.
SAFE_NAME = re.compile(r"^[A-Za-z0-9._-]{5,60}$")
ALLOWED_EXT = {".jpg", ".jpeg", ".png"}
MAX_LISTED = 400
MAX_UPLOAD_BYTES = 1_000_000
# A 1.7 photo is named by its sha256 in the gallery and the image route.
SHA_NAME = re.compile(r"^[0-9a-f]{64}$")

# A zip of everything is built in memory. At ~30KB an image that is 30MB for a
# thousand images, which a Pi handles, but the cap stops a runaway folder from
# taking the API down with it.
MAX_ZIP_FILES = 1500

# What one approved visitor may take in a single request. Generous for
# real use, small enough that nobody can ask a Pi to build a zip of the
# entire season in memory by accident.
MAX_SELECTED_DOWNLOAD = 300


def photo_dir() -> Path:
    return Path(current_app.config.get("PHOTO_DIR") or "data/canopy").expanduser()


def _viewer():
    """Verified email, from a Google session or Cloudflare Access.

    whoami tries Google first, so once the Access application is removed this
    keeps working with no change here.
    """
    return whoami.email(request)


def _require_admin():
    """Server-side check on every admin route. Returns the email or aborts."""
    email = _viewer()
    if not email or not visitors.is_admin(email):
        abort(403)
    return email


def store_root() -> Path:
    """Where 1.7 photos live (<root>/photos/sha256/..): PHOTO_STORE_ROOT, else the parent of PHOTO_DIR."""
    configured = current_app.config.get("PHOTO_STORE_ROOT")
    return Path(configured).expanduser() if configured else photo_dir().parent


def _aware(stamp):
    return stamp if stamp.tzinfo else stamp.replace(tzinfo=timezone.utc)


def _legacy_photos():
    d = photo_dir()
    if not d.is_dir():
        return []
    found = []
    for p in d.iterdir():
        if not p.is_file() or p.suffix.lower() not in ALLOWED_EXT:
            continue
        if not SAFE_NAME.fullmatch(p.name):
            continue
        st = p.stat()
        found.append({
            "name": p.name,
            "label": p.name,
            "bytes": st.st_size,
            "kb": round(st.st_size / 1024, 1),
            "when": datetime.fromtimestamp(st.st_mtime, tz=timezone.utc),
            "shown_at": datetime.fromtimestamp(st.st_mtime).strftime("%d %b %Y, %H:%M"),
        })
    return found


def _box_photos(limit):
    """1.7 photos from the photos collection, newest captured_at first."""
    try:
        docs = list(get_db().photos.find({}).sort("captured_at", -1).limit(limit))
    except Exception:
        current_app.logger.exception("could not read the photos collection")
        return []
    found = []
    for doc in docs:
        when = _aware(doc.get("captured_at") or doc.get("received_at") or datetime.now(timezone.utc))
        found.append({
            "name": doc["_id"],
            "label": doc.get("name") or doc["_id"],
            "bytes": doc.get("bytes", 0),
            "kb": round(doc.get("bytes", 0) / 1024, 1),
            "when": when,
            "shown_at": when.astimezone(_site_tz()).strftime("%d %b %Y, %H:%M"),
        })
    return found


def _site_tz():
    from zoneinfo import ZoneInfo
    try:
        return ZoneInfo(current_app.config.get("SITE_TZ") or "UTC")
    except Exception:
        return timezone.utc


def list_photos(limit: int = MAX_LISTED):
    """Newest first. A 1.7 photo is ordered by its captured_at; a 1.x file has no such record, so it
    is ordered by modification time - the old camera has no clock and its filenames only order within
    a single boot. `name` is what the image route takes: the filename (1.x) or the sha256 (1.7)."""
    found = _box_photos(limit) + _legacy_photos()
    found.sort(key=lambda x: x["when"], reverse=True)
    found = found[:limit]
    for p in found:
        p["captured_at"] = p.pop("when").isoformat()
    return found


def _photo_file(name: str):
    """The file a gallery name stands for, or None. A sha256 resolves inside the store, a filename
    inside the legacy folder; nothing else is ever joined to a path."""
    if SHA_NAME.fullmatch(name):
        path = box_photos.path_for(store_root(), name)
        return path if path.is_file() else None
    if not SAFE_NAME.fullmatch(name) or Path(name).suffix.lower() not in ALLOWED_EXT:
        return None
    d = photo_dir()
    try:
        target = d / name
        return target if target.is_file() and target.resolve().parent == d.resolve() else None
    except OSError:
        return None


# ---------------------------------------------------------------- viewing

@bp.get("/photos")
def gallery():
    email = _viewer()

    if not email:
        # Fail closed rather than guessing who this is.
        state = "anonymous" if whoami.configured() else "unconfigured"
        return render_template("photos.html", state=state)

    try:
        visitors.record(email, path="/photos")
    except Exception:            # logging must never block a page
        pass

    if visitors.is_granted(email):
        photos = list_photos()
        total_bytes = sum(p["bytes"] for p in photos)
        return render_template(
            "photos.html", state="granted", photos=photos,
            total=len(photos), email=email,
            is_admin=visitors.is_admin(email),
            total_mb=round(total_bytes / 1024 / 1024, 1))

    # Not approved. Send them back to the dashboard rather than showing a
    # bare form on a page with no header and no way back. The modal there
    # opens in the right state - "already on the list" if they have asked,
    # the form if they have not.
    return redirect("https://dashboard.agrisync.tech/?request=photos")


@bp.post("/photos/request")
def ask():
    email = _viewer()
    if not email:
        abort(403)

    note = (request.form.get("note") or "").strip()[:500]

    created = False
    try:
        # scope="photos" so the approval screen shows what they came for,
        # rather than every request looking like a dataset request.
        created, _ = visitors.record_request(email, note=note or None,
                                             scope="photos")
    except Exception:
        current_app.logger.exception("could not record photo access request")

    # Only ping the phone on something new. Someone reloading the page should
    # not buzz you again.
    if created:
        who = visitors.get(email) or {}
        name = who.get("name") or email
        phone = who.get("phone") or "no number"
        notify.push(
            title="AgriSync: field images requested",
            message=f"{name} ({phone}) asked to see the canopy photos.\n{email}"
                    + (f"\n\n{note}" if note else ""),
            tags="camera",
        )

    return redirect(url_for("photos.gallery"))


# How many of the newest images anyone signed in may view. The dashboard
# shows these as a taste; the archive still needs approval. Kept small and
# recomputed per request, so it can never drift into "most of the season".
TEASER_COUNT = 4


def _teaser_names():
    """Names of the newest TEASER_COUNT images, newest first."""
    return {p["name"] for p in list_photos(TEASER_COUNT)}


@bp.get("/photos/img/<name>")
def image(name):
    email = _viewer()
    if not email:
        abort(403)

    # Approved sees everything. Everyone else signed in sees the newest few,
    # and the list is rebuilt here rather than trusted from the page - the
    # browser asking for a filename proves nothing about which file it is.
    if not visitors.is_granted(email) and name not in _teaser_names():
        abort(403)

    target = _photo_file(name)
    if target is None:
        abort(404)

    # send_from_directory refuses to escape the directory, so even if the checks
    # above were wrong this cannot reach into the filesystem.
    resp = send_from_directory(target.parent, target.name, max_age=0)
    resp.headers["Cache-Control"] = "private, no-store"
    return resp


@bp.get("/api/v1/photos")
def api_list():
    email = _viewer()
    if not email or not visitors.is_granted(email):
        return jsonify({"error": "forbidden"}), 403
    photos = list_photos()
    return jsonify({"count": len(photos), "photos": photos})


# ------------------------------------------------------------------ admin

@bp.get("/photos/download-all")
def download_all():
    """Every image as one zip. Admins only."""
    email = _require_admin()

    d = photo_dir()
    files = sorted(
        [(p, p.name) for p in d.iterdir()
         if p.is_file() and p.suffix.lower() in ALLOWED_EXT
         and SAFE_NAME.fullmatch(p.name)],
        key=lambda f: f[1],
    ) if d.is_dir() else []
    for doc in get_db().photos.find({}, {"_id": 1}).sort("captured_at", -1).limit(MAX_ZIP_FILES + 1):
        path = _photo_file(doc["_id"])
        if path is not None:
            files.append((path, f"{doc['_id']}.jpg"))

    if not files:
        return jsonify({"error": "nothing to download"}), 404
    if len(files) > MAX_ZIP_FILES:
        return jsonify({"error": f"too many files ({len(files)}), "
                                 f"cap is {MAX_ZIP_FILES}"}), 413

    buf = io.BytesIO()
    # ZIP_STORED, not DEFLATED. JPEGs are already compressed - deflating them
    # again costs Pi CPU and saves a percent or two.
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_STORED) as z:
        for p, arcname in files:
            z.write(p, arcname=arcname)
    buf.seek(0)

    current_app.logger.info("%s downloaded %d images as zip", email, len(files))

    stamp = datetime.now().strftime("%Y%m%d-%H%M")
    return send_file(buf, mimetype="application/zip", as_attachment=True,
                     download_name=f"agrisync-canopy-{stamp}.zip")


@bp.post("/photos/download")
def download_selected():
    """Zip of the images the visitor picked. Any approved account, not just admin.

    Every name is checked against SAFE_NAME and resolved inside the photo
    directory before it is read, so a crafted name cannot reach a file
    elsewhere on the disk. The regex alone would probably do; the resolve()
    check means a mistake in the regex is not enough on its own.
    """
    email = _viewer()
    if not email or not visitors.is_granted(email):
        abort(403)

    names = request.form.getlist("name")
    if not names:
        return redirect(url_for("photos.gallery"))
    if len(names) > MAX_SELECTED_DOWNLOAD:
        return jsonify({"error": f"too many at once, cap is "
                                 f"{MAX_SELECTED_DOWNLOAD}"}), 413

    picked = []
    for name in names:
        target = _photo_file(name)
        if target is not None:
            picked.append((target, f"{name}.jpg" if SHA_NAME.fullmatch(name) else name))

    if not picked:
        return jsonify({"error": "nothing to download"}), 404

    buf = io.BytesIO()
    # ZIP_STORED: JPEGs are already compressed. Deflating them again costs Pi
    # CPU and saves a percent or two.
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_STORED) as z:
        for f, arcname in picked:
            z.write(f, arcname=arcname)
    buf.seek(0)

    current_app.logger.info("%s downloaded %d selected image(s)",
                            email, len(picked))

    stamp = datetime.now().strftime("%Y%m%d-%H%M")
    return send_file(buf, mimetype="application/zip", as_attachment=True,
                     download_name=f"agrisync-canopy-{stamp}.zip")


@bp.post("/photos/delete")
def delete():
    """Delete selected images. Admins only, and irreversible.

    There is no bin and no undo. The camera's SD card is the other copy, and
    only until it wraps - so this genuinely removes data. The button asks for
    confirmation and every deletion is logged with who did it.
    """
    email = _require_admin()

    names = request.form.getlist("name")
    if not names:
        return redirect(url_for("photos.gallery"))

    d = photo_dir()
    removed, skipped = 0, 0

    for name in names:
        if not SAFE_NAME.fullmatch(name) or Path(name).suffix.lower() not in ALLOWED_EXT:
            skipped += 1
            continue
        target = d / name
        # resolve() then compare parents: even a name that slipped the regex
        # cannot point outside the folder.
        try:
            if target.resolve().parent != d.resolve():
                skipped += 1
                continue
            if target.is_file():
                target.unlink()
                removed += 1
        except Exception:
            skipped += 1

    current_app.logger.warning("%s deleted %d image(s), skipped %d",
                               email, removed, skipped)
    return redirect(url_for("photos.gallery"))


# ---------------------------------------------------------------- upload

def _size_guard(fn):
    """413 from the headers alone, before auth reads the body into memory. The limit is the largest
    body that can still decode to MAX_BYTES; a chunked body (no Content-Length) is capped by Flask
    at the same number while it is read."""
    @wraps(fn)
    def wrapper(*args, **kwargs):
        limit = box_photos.MAX_BYTES
        if request.args.get("enc") == "b64":
            limit = box_photos.b64_len(limit)
        if request.content_length is not None and request.content_length > limit:
            return jsonify({"error": "too large"}), 413
        if request.content_length is None and "chunked" in request.headers.get("Transfer-Encoding", "").lower():
            return jsonify({"error": "too large"}), 413          # no length to check: not the camera's way
        request.max_content_length = limit
        return fn(*args, **kwargs)
    return wrapper


@bp.post("/api/v1/photos")
@_size_guard
@require_box_photo
def upload():
    """Board A posts a JPEG here.

        POST /api/v1/photos?name=img_00062_000004.jpg&enc=b64
        X-Sig: <unix_ts>.<hmac_sha256 of "<ts>." + raw body>
        body:  base64 of the JPEG (or raw bytes without enc=b64)

    Same signature scheme as sensor readings, so the secret never travels and
    nobody can drop images onto your disk by finding the URL.

    A 1.7 box adds ?device=<id>&aec=&agc=&mean=&tries=&psram= and signs with its own key
    (src/box/auth.py): the photo then goes to the content-addressed store (src/box/photos.py).
    Anything else is the 1.x upload below, unchanged.
    """
    device_id = photo_device_id()
    if device_id and devices.protocol_of(device_id) == "1.7":
        return _upload17(device_id)
    return _upload_legacy()


def _b64(data: bytes):
    """The decoded bytes, or None. Runs after the signature check, never before."""
    try:
        return base64.b64decode(data, validate=True)
    except Exception:
        return None


def _upload17(device_id: str):
    data = request.get_data()
    if request.args.get("enc") == "b64":
        data = _b64(data)
        if data is None:
            return jsonify({"error": "bad base64"}), 400
    name = (request.args.get("name") or "").strip()
    if not SAFE_NAME.fullmatch(name) or Path(name).suffix.lower() not in ALLOWED_EXT:
        return jsonify({"error": "bad filename"}), 400

    try:
        status, sha = box_photos.store(
            get_db(), store_root(), device_id, data, name, box_photos.parse_meta(request.args),
            datetime.now(timezone.utc),
            quota_bytes=box_photos.quota_from_gb(current_app.config.get("PHOTO_QUOTA_GB", box_photos.DEFAULT_QUOTA_GB)))
    except box_photos.Rejected as rejected:
        current_app.logger.warning("photo from %s refused: %s", device_id, rejected)
        return jsonify({"error": rejected.error}), rejected.status
    except OSError:
        current_app.logger.exception("photo from %s could not be written", device_id)
        return jsonify({"error": "storage"}), 500

    current_app.logger.info("photo %s: %s (%d bytes) from %s", status, sha, len(data), device_id)
    return jsonify({"status": status, "name": name, "sha256": sha, "bytes": len(data)}), \
        201 if status == "stored" else 200


def _upload_legacy():
    data = request.get_data()

    if request.args.get("enc") == "b64":
        data = _b64(data)
        if data is None:
            return jsonify({"error": "bad base64"}), 400
    if not data:
        return jsonify({"error": "empty body"}), 400
    if len(data) > MAX_UPLOAD_BYTES:
        return jsonify({"error": "too large"}), 413

    # A JPEG starts FF D8 FF. Cheap check that stops the endpoint being used as
    # general file storage.
    if data[:3] != b"\xff\xd8\xff":
        return jsonify({"error": "not a jpeg"}), 400

    # Query string first: the cellular path can only carry one custom header
    # and the signature has it. The header form is kept for curl testing.
    name = (request.args.get("name")
            or request.headers.get("X-Filename") or "").strip()
    if not SAFE_NAME.fullmatch(name) or Path(name).suffix.lower() not in ALLOWED_EXT:
        return jsonify({"error": "bad filename"}), 400

    d = photo_dir()
    d.mkdir(parents=True, exist_ok=True)
    target = d / name

    # Already have it. The camera retries after a failed upload and should not
    # be punished for it.
    if target.exists():
        return jsonify({"status": "already_here", "name": name}), 200

    # Write to a temporary file and rename. A rename is atomic, so the gallery
    # can never list a half-written image.
    tmp = d / (name + ".part")
    tmp.write_bytes(data)
    tmp.rename(target)

    current_app.logger.info("photo stored: %s (%d bytes)", name, len(data))
    return jsonify({"status": "stored", "name": name, "bytes": len(data)}), 201
