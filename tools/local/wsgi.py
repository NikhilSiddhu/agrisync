"""WSGI entry for the LOCAL stack only (up.sh runs gunicorn on `tools.local.wsgi:app`).

The server code is untouched. The one local difference: OTA offers are gated to 09:00-16:00 India time
(src/box/ota.in_window), which would make a smoke run at night find no offer. With LOCAL_OTA_ANYTIME=1
(up.sh sets it) this entry point swaps that single predicate for one that is always true. Every other gate
(battery, power, rssi, settings, stage, expiry, kill switch) stays real. Set LOCAL_OTA_ANYTIME=0 to see the
real window.
"""
import os

from main.app import create_app
from src.box import ota

if os.environ.get("LOCAL_OTA_ANYTIME") == "1":
    ota.in_window = lambda now: True

app = create_app()
