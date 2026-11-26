"""Mongo connection.

Deliberately tolerant: if Mongo is unreachable the app still starts, so
/health answers and /health/db is the endpoint that tells you the truth.
An API that refuses to boot when the database is down is much harder to
debug from a field site.
"""
from pymongo import MongoClient, ASCENDING, DESCENDING

_client = None
_db = None

# Task 4 (1.7 ingest). The partial filter keeps records without an integer seq (and 1.x
# readings, which have none) out of the unique indexes.
_INT_SEQ = {"seq": {"$type": ["int", "long"]}}    # fields.json allows seq up to 4294967295
BOX_INDEXES = [
    ("readings", [("device_id", ASCENDING), ("seq", ASCENDING)],
     {"unique": True, "partialFilterExpression": _INT_SEQ}),
    ("quarantine", [("device_id", ASCENDING), ("seq", ASCENDING)],
     {"unique": True, "partialFilterExpression": _INT_SEQ}),
    ("lost", [("device_id", ASCENDING), ("from", ASCENDING), ("through", ASCENDING)], {"unique": True}),
    ("photos", [("captured_at", DESCENDING)], {}),
    ("photos", [("bytes", ASCENDING)], {}),        # the quota $sum is answered from the index
    ("box_alerts", [("device_id", ASCENDING), ("kind", ASCENDING), ("day", ASCENDING), ("seq", ASCENDING)], {}),
]


def ensure_box_indexes(db):
    for coll, keys, opts in BOX_INDEXES:
        db[coll].create_index(keys, **opts)


def init_db(app):
    global _client, _db
    _client = MongoClient(
        app.config["MONGO_URI"],
        serverSelectionTimeoutMS=3000,
        connectTimeoutMS=3000,
    )
    _db = _client.get_default_database()
    try:
        _db.readings.create_index([("device_id", ASCENDING), ("ts", DESCENDING)])
        _db.readings.create_index([("ts", DESCENDING)])
        # Finds a re-sent reading, and the reference for one queued before
        # the board's clock was set (src/api/sensors.py).
        _db.readings.create_index([("device_id", ASCENDING), ("boot", ASCENDING), ("up_s", ASCENDING)])
        ensure_box_indexes(_db)
        app.logger.info("mongo indexes ready")
    except Exception as exc:  # Mongo down at boot - not fatal
        app.logger.warning("could not create indexes yet: %s", exc)


def get_db():
    if _db is None:
        raise RuntimeError("init_db() was never called")
    return _db


def ping():
    """Raises if Mongo is unreachable. Used by /health/db."""
    _client.admin.command("ping")
    return True
