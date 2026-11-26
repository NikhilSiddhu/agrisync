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


def test_concurrent_same_seq_different_content_is_one_reading_one_conflict_one_p1(real_db):
    now = datetime.now(timezone.utc)
    barrier = threading.Barrier(2)
    errors = []

    def run(temp):
        item = dict(_rec(5), air_temp_c=temp)
        try:
            barrier.wait()
            ingest.store_batch(real_db, DEV, [item], now)
        except Exception as exc:        # pragma: no cover
            errors.append(exc)

    threads = [threading.Thread(target=run, args=(t,)) for t in (28.3, 31.9)]
    [t.start() for t in threads]
    [t.join() for t in threads]
    assert not errors
    assert real_db.readings.count_documents({"device_id": DEV, "seq": 5}) == 1
    assert real_db.quarantine.count_documents({"device_id": DEV, "seq": 5, "reason": "seq_conflict"}) == 1
    p1 = list(real_db.box_alerts.find({"severity": "P1"}))
    assert len(p1) == 1 and p1[0]["kind"] == "seq_conflict" and p1[0]["count"] == 1


def test_acks_on_real_mongo_walk_lost_and_race_safe_max(real_db):
    from src.box import acks
    now = datetime.now(timezone.utc)
    ingest.store_batch(real_db, DEV, [_rec(s) for s in range(1, 13)], now)
    ingest.store_batch(real_db, DEV, [_rec(s) for s in (20, 21)], now)
    real_db.lost.insert_one({"device_id": DEV, "from": 13, "through": 18, "received_at": now})
    results = []
    threads = [threading.Thread(target=lambda: results.append(acks.advance(real_db, DEV))) for _ in range(4)]
    [t.start() for t in threads]
    [t.join() for t in threads]
    assert results == [18] * 4
    assert acks.missing(real_db, DEV) == [[19, 19]]
    assert real_db.devices.find_one({"_id": DEV})["ack_through"] == 18


def test_two_threads_advance_with_a_stale_read_never_lower_ack_through(real_db):
    from src.box import acks
    from tests.box.test_acks import _StaleDb
    ingest.store_batch(real_db, DEV, [_rec(s) for s in range(1, 21)], datetime.now(timezone.utc))
    real_db.devices.update_one({"_id": DEV}, {"$set": {"ack_through": 50}})
    stale = {"_id": DEV, "ack_through": 10, "seq_base": 0}
    barrier, results = threading.Barrier(2), []

    def run(handle):
        barrier.wait()
        results.append(acks.advance(handle, DEV))

    threads = [threading.Thread(target=run, args=(_StaleDb(real_db, stale),)), threading.Thread(target=run, args=(real_db,))]
    [t.start() for t in threads]
    [t.join() for t in threads]
    assert results == [50, 50]
    assert real_db.devices.find_one({"_id": DEV})["ack_through"] == 50
