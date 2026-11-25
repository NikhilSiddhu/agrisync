"""Task 4 against a real MongoDB (set MONGO_TEST_URI; skipped otherwise)."""
import threading
import uuid
from datetime import datetime, timezone

import pytest

from src import db as db_module
from src.box import ingest

pytestmark = pytest.mark.mongo
DEV = "TEST-BOX-1"


@pytest.fixture
def real_db():
    import os
    from pymongo import MongoClient
    client = MongoClient(os.environ["MONGO_TEST_URI"], serverSelectionTimeoutMS=3000)
    db = client[f"agrisync_t4_{uuid.uuid4().hex[:8]}"]
    db_module.ensure_box_indexes(db)
    db.devices.insert_one({"_id": DEV, "protocol": "1.7", "status": "active", "high_water": {"boot": 0, "seq": 0}})
    yield db
    client.drop_database(db.name)
    client.close()


def _rec(seq):
    return {"device_id": DEV, "seq": seq, "tq": "synced", "ts_src": "cntp", "boot": 7, "up_s": 300 * seq,
            "sampled_at": 1795584000 + 60 * seq, "air_temp_c": 28.3, "humidity_pct": 61.0, "rain_tips": 0,
            "sens": {"sht": "ok"}}


def test_concurrent_identical_batches_both_succeed_one_insert(real_db):
    now = datetime.now(timezone.utc)
    items = [_rec(s) for s in range(1, 13)]
    results, errors = [], []

    def run():
        try:
            results.append(ingest.store_batch(real_db, DEV, [dict(i) for i in items], now))
        except Exception as exc:        # pragma: no cover
            errors.append(exc)

    threads = [threading.Thread(target=run) for _ in range(4)]
    [t.start() for t in threads]
    [t.join() for t in threads]
    assert not errors
    assert real_db.readings.count_documents({}) == 12
    assert sum(r.stored for r in results) == 12 and sum(r.duplicate for r in results) == 36
