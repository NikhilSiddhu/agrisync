"""Central config. Everything comes from .env so no secret is ever in git."""
import os
from dotenv import load_dotenv

load_dotenv()

# The one default for the global OTA switch: off (fail closed). src/box/ota.py, src/box/settings.py,
# src/device_link.py and scripts/settings.py all read it through ota_enabled_global().
OTA_ENABLED_DEFAULT = "0"


def ota_enabled_global() -> bool:
    return os.getenv("OTA_ENABLED", OTA_ENABLED_DEFAULT) == "1"


class Config:
    MONGO_URI = os.getenv("MONGO_URI", "mongodb://localhost:27017/agrisync")
    DEVICE_API_KEY = os.getenv("DEVICE_API_KEY", "")
    DEVICE_HMAC_SECRET = os.getenv("DEVICE_HMAC_SECRET", "")
    # Directory holding device-keys.json (per-device 1.7 keys). Falls back to $CREDENTIALS_DIRECTORY.
    # src/box/devices.py reads the environment itself at call time; this records the setting.
    ROOTSTOCK_SECRETS_DIR = os.getenv("ROOTSTOCK_SECRETS_DIR", "")
    PHOTO_DIR = os.getenv("PHOTO_DIR", "/home/agrisync/agrisync/data/canopy")
    # 1.7 photos go to <PHOTO_STORE_ROOT>/photos/sha256/<aa>/<sha>.jpg. Empty: the parent of PHOTO_DIR.
    PHOTO_STORE_ROOT = os.getenv("PHOTO_STORE_ROOT", "")
    PHOTO_QUOTA_GB = float(os.getenv("PHOTO_QUOTA_GB", "20"))
    # Where the box acknowledgement log is appended (src/box/acks.py). Outside the database on purpose.
    ACKS_LOG = os.getenv("ACKS_LOG", "/home/agrisync/agrisync/data/acks.log")
    # Optional. When empty, GET endpoints are open. Set it before you expose
    # the API through a tunnel or a port forward.
    READ_API_KEY = os.getenv("READ_API_KEY", "")

    # 0.0.0.0 accepts connections from anywhere on the network, which the
    # ESP32 needs over WiFi. Once cloudflared fronts the app, change this to
    # 127.0.0.1 so the tunnel is the ONLY way in and nothing on your LAN can
    # reach the API directly.
    BIND_HOST = os.getenv("BIND_HOST", "0.0.0.0")  # nosec B104  (LAN bind is the default; set BIND_HOST for the tunnel)

    # A reading is about 300 bytes. Anything near this is abuse or a bug.
    MAX_CONTENT_LENGTH = 2 * 1024 * 1024  # 2MB. Images are ~40KB

    SITE_NAME = os.getenv("SITE_NAME", "Hapur")
    SITE_LAT = float(os.getenv("SITE_LAT", "28.7170"))
    SITE_LON = float(os.getenv("SITE_LON", "77.7740"))
    SITE_TZ = os.getenv("SITE_TZ", "Asia/Kolkata")

    FLASK_PORT = int(os.getenv("FLASK_PORT", "5000"))

    # Cloudflare Access. Needed to verify who is signed in. Without both of
    # these, identity is unavailable and everyone is treated as anonymous —
    # which is the safe direction to fail in.
    CF_ACCESS_TEAM_DOMAIN = os.getenv("CF_ACCESS_TEAM_DOMAIN", "")
    CF_ACCESS_AUD = os.getenv("CF_ACCESS_AUD", "")
    ADMIN_EMAILS = os.getenv("ADMIN_EMAILS", "")

    SECRET_KEY = os.getenv("SECRET_KEY", "")
    GOOGLE_CLIENT_ID = os.getenv("GOOGLE_CLIENT_ID", "")
