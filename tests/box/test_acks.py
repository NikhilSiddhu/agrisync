"""Task 5: ack_through, missing, resend_from (design 7.4). Direct tests on a mongomock db;
the HTTP behaviour is covered by the ack/lost/resend vectors."""
import json
from datetime import datetime, timezone

import mongomock
import pytest
from hypothesis import HealthCheck, given, settings, strategies as st

from src.box import acks, quarantine

DEV = "TEST-BOX-1"
NOW = datetime(2026, 11, 26, 12, 0, tzinfo=timezone.utc)


@pytest.fixture
def db():
    d = mongomock.MongoClient()["acks"]
    d.lost.create_index([("device_id", 1), ("from", 1), ("through", 1)], unique=True)
    d.devices.insert_one({"_id": DEV, "protocol": "1.7", "status": "active", "seq_base": 0})
    return d


def store(db, *seqs):
    for s in seqs:
        db.readings.insert_one({"device_id": DEV, "seq": s, "received_at": NOW})


def lost(db, a, b):
    db.lost.insert_one({"device_id": DEV, "from": a, "through": b, "received_at": NOW})


def ack(db):
    return db.devices.find_one({"_id": DEV}).get("ack_through", 0)


@settings(max_examples=40, deadline=None, suppress_health_check=[HealthCheck.function_scoped_fixture])
@given(st.permutations(list(range(1, 60))), st.integers(1, 59))
def test_ack_through_is_highest_contiguous_for_any_arrival_order(order, cut):
    db = mongomock.MongoClient()["acks_prop"]
    db.devices.insert_one({"_id": DEV, "seq_base": 0})
    arrived = set(order[:cut])
    for s in order[:cut]:
        db.readings.insert_one({"device_id": DEV, "seq": s})
        acks.advance(db, DEV)
    want = 0
    while want + 1 in arrived:
        want += 1
    assert acks.advance(db, DEV) == want == ack(db)


def test_advance_walks_blocks_of_500(db):
    store(db, *range(1, 1201))
    assert acks.advance(db, DEV) == 1200


def test_advance_starts_from_seq_base(db):
    db.devices.update_one({"_id": DEV}, {"$set": {"seq_base": 100}})
    store(db, 101, 102)
    assert acks.advance(db, DEV) == 102


def test_advance_never_lowers_ack_through(db):
    db.devices.update_one({"_id": DEV}, {"$set": {"ack_through": 50}})
    store(db, 1, 2)
    assert acks.advance(db, DEV) == 50 and ack(db) == 50


def test_quarantined_seq_counts_as_received(db):
    store(db, 1, 2, 4)
    quarantine.put(db, DEV, 3, "range:air_temp_c", {"seq": 3}, NOW)
    assert acks.advance(db, DEV) == 4
    assert acks.missing(db, DEV) == []


def test_missing_lists_at_most_8_ranges_below_max(db):
    store(db, *range(1, 40, 2))                 # 1,3,...,39: gaps 2,4,...,38
    acks.advance(db, DEV)
    assert acks.missing(db, DEV) == [[s, s] for s in range(2, 18, 2)]
    assert acks.missing(db, DEV, limit_ranges=3) == [[2, 2], [4, 4], [6, 6]]


def test_missing_is_limited_to_the_window_above_ack(db):
    store(db, 1, 50)
    acks.advance(db, DEV)
    assert acks.missing(db, DEV, window=10) == [[2, 11]]
    assert acks.missing(db, DEV) == [[2, 49]]


def test_resend_from_appears_until_gap_closes(db, tmp_path):
    log = tmp_path / "acks.log"
    store(db, *range(1, 41))
    acks.advance(db, DEV, log_path=log)
    acks.set_resend(db, DEV, 41, log_path=log, now=NOW)
    store(db, 45)
    assert acks.reply_fields(db, DEV, log_path=log)["resend_from"] == 41
    store(db, 41, 42, 43, 44)
    acks.advance(db, DEV, log_path=log)
    f = acks.reply_fields(db, DEV, log_path=log)
    assert f == {"ack_through": 45, "missing": [], "resend_from": None}
    assert "resend_from" not in db.devices.find_one({"_id": DEV}) or db.devices.find_one({"_id": DEV})["resend_from"] is None
    events = [json.loads(line)["event"] for line in log.read_text().splitlines()]
    assert events.count("set_resend") == 1 and events.count("clear_resend") == 1


def test_resend_target_is_the_last_ack_in_the_log(db, tmp_path):
    """A restore rolls ack_through back; the log outside the database remembers what the box was told."""
    log = tmp_path / "acks.log"
    store(db, *range(1, 49))
    acks.advance(db, DEV, log_path=log)                      # logs ack 48
    db.devices.update_one({"_id": DEV}, {"$set": {"ack_through": 40}})
    db.readings.delete_many({"seq": {"$gt": 40}})            # the restore
    acks.set_resend(db, DEV, 41, log_path=log, now=NOW)
    assert db.devices.find_one({"_id": DEV})["resend_target"] == 48
    store(db, 43, 44, 45, 46, 47, 48)
    acks.advance(db, DEV, log_path=log)
    assert acks.reply_fields(db, DEV, log_path=log)["resend_from"] == 41     # 41..42 still open
    lost(db, 41, 42)
    acks.advance(db, DEV, log_path=log)
    assert acks.reply_fields(db, DEV, log_path=None) == {"ack_through": 48, "missing": [], "resend_from": None}


def test_lost_range_counts_as_received_but_never_hides_a_reading(db):
    store(db, 1, 2, 3, 6, 7, 8)
    lost(db, 4, 7)                                           # 6 and 7 are stored as well
    assert acks.advance(db, DEV) == 8
    assert acks.missing(db, DEV) == []
    assert sorted(d["seq"] for d in db.readings.find({"device_id": DEV})) == [1, 2, 3, 6, 7, 8]
    assert db.lost.count_documents({}) == 1


def test_undeclared_gap_stays_missing_and_raises_stall_p2_after_6(db):
    store(db, 1, 2, 3, 9)
    acks.advance(db, DEV)
    for n in range(1, 6):
        assert acks.reply_fields(db, DEV)["missing"] == [[4, 8]]
        assert db.box_alerts.count_documents({"severity": "P2"}) == 0, n
    acks.reply_fields(db, DEV)                               # the sixth identical reply
    alerts = list(db.box_alerts.find({"severity": "P2"}))
    assert len(alerts) == 1 and alerts[0]["device_id"] == DEV and alerts[0]["kind"] == "ack_stall"
    for _ in range(10):                                      # exactly one while the stall lasts
        acks.reply_fields(db, DEV)
    assert db.box_alerts.count_documents({"severity": "P2"}) == 1 and db.box_alerts.find_one()["count"] == 1


def test_stall_counter_resets_when_missing_changes(db):
    store(db, 1, 9)
    acks.advance(db, DEV)
    for _ in range(5):
        acks.reply_fields(db, DEV)
    store(db, 12)                                            # missing changes: [2,8],[10,11]
    for _ in range(5):
        acks.reply_fields(db, DEV)
    assert db.box_alerts.count_documents({}) == 0
    store(*[db], *range(2, 9), 10, 11)                       # gap closes
    assert acks.reply_fields(db, DEV)["missing"] == []
    store(db, 20)
    for _ in range(5):
        acks.reply_fields(db, DEV)
    assert db.box_alerts.count_documents({}) == 0


def test_box_status_next_seq_is_above_every_stored_quarantined_or_lost_seq(db):
    from scripts import box_status
    store(db, 1, 2, 3, 5)
    quarantine.put(db, DEV, 9, "range:air_temp_c", {"seq": 9}, NOW)
    lost(db, 10, 14)
    db.readings.update_one({"seq": 5}, {"$set": {"q_unacked": 7, "firmware": "1.7.0", "received_at": NOW}})
    db.devices.update_one({"_id": DEV}, {"$set": {"settings_seq": 4, "settings_applied_seq": 3}})
    acks.advance(db, DEV)
    before = {c: list(db[c].find()) for c in db.list_collection_names()}
    st_ = box_status.status(db, DEV, now=NOW)
    assert st_["max_seq"] == 9 and st_["lost_through"] == 14 and st_["ack_through"] == 3
    assert st_["next_seq"] == 15
    assert st_["missing"] == [[4, 4], [6, 8]]
    assert st_["q_unacked"] == 7 and st_["firmware"] == "1.7.0" and st_["q_unacked_age_s"] == 0
    assert (st_["settings_seq"], st_["settings_applied_seq"]) == (4, 3)
    assert "next_seq" in box_status.render(st_)
    assert before == {c: list(db[c].find()) for c in db.list_collection_names()}      # read-only


def test_box_status_next_seq_uses_ack_through_when_it_is_highest(db):
    from scripts import box_status
    db.devices.update_one({"_id": DEV}, {"$set": {"ack_through": 77}})
    assert box_status.status(db, DEV, now=NOW)["next_seq"] == 78


def test_set_resend_script_sets_and_logs(db, tmp_path, monkeypatch, capsys):
    from scripts import set_resend
    log = tmp_path / "acks.log"
    monkeypatch.setattr(set_resend, "_connect", lambda: db)
    assert set_resend.main(["--device", DEV, "--from-seq", "41", "--log", str(log), "--target", "48"]) == 0
    assert db.devices.find_one({"_id": DEV})["resend_target"] == 48
    assert db.devices.find_one({"_id": DEV})["resend_from"] == 41
    assert json.loads(log.read_text().splitlines()[-1])["event"] == "set_resend"
    assert set_resend.main(["--device", "NOPE", "--from-seq", "1", "--log", str(log), "--target", "1"]) == 1


class _StaleDevices:
    """A devices collection whose first find_one answers with a doc read before another batch moved ack_through."""
    def __init__(self, coll, stale):
        self._c, self._stale = coll, stale

    def find_one(self, *a, **k):
        if self._stale is not None:
            doc, self._stale = self._stale, None
            return doc
        return self._c.find_one(*a, **k)

    def __getattr__(self, name):
        return getattr(self._c, name)


class _StaleDb:
    def __init__(self, db, stale):
        self._db, self.devices = db, _StaleDevices(db.devices, stale)

    def __getattr__(self, name):
        return getattr(self._db, name)


def test_advance_with_stale_read_keeps_stored_ack_and_returns_it(db):
    store(db, *range(1, 21))
    db.devices.update_one({"_id": DEV}, {"$set": {"ack_through": 50}})
    stale = {"_id": DEV, "ack_through": 10, "seq_base": 0}
    assert acks.advance(_StaleDb(db, stale), DEV) == 50          # the stored value, not the local walk (20)
    assert ack(db) == 50


def test_set_resend_script_zero_from_seq_is_usage_error(db, tmp_path, monkeypatch):
    from scripts import set_resend
    monkeypatch.setattr(set_resend, "_connect", lambda: db)
    assert set_resend.main(["--device", DEV, "--from-seq", "0", "--log", str(tmp_path / "a.log"), "--target", "5"]) == 2
    assert "resend_from" not in db.devices.find_one({"_id": DEV})


@pytest.mark.parametrize("log", ["missing", "unset", "no_entry"])
def test_set_resend_refuses_without_a_readable_log(db, tmp_path, monkeypatch, capsys, log):
    from scripts import set_resend
    monkeypatch.setattr(set_resend, "_connect", lambda: db)
    path = {"missing": str(tmp_path / "nope.log"), "unset": "", "no_entry": str(tmp_path / "empty.log")}[log]
    (tmp_path / "empty.log").write_text("")
    argv = ["--device", DEV, "--from-seq", "41", "--log", path]
    assert set_resend.main(argv) == 3
    assert "--target" in capsys.readouterr().err
    assert "resend_from" not in db.devices.find_one({"_id": DEV})
    assert set_resend.main(argv + ["--target", "60"]) == 0
    assert db.devices.find_one({"_id": DEV})["resend_target"] == 60


def test_box_status_next_seq_includes_seq_base(db):
    from scripts import box_status
    db.devices.update_one({"_id": DEV}, {"$set": {"seq_base": 200}})
    assert box_status.status(db, DEV, now=NOW)["next_seq"] == 201


def test_box_status_q_unacked_comes_from_the_highest_seq_reading(db):
    from scripts import box_status
    from datetime import timedelta
    db.readings.insert_one({"device_id": DEV, "seq": 5, "q_unacked": 9, "firmware": "1.7.0",
                            "received_at": NOW - timedelta(seconds=300)})
    db.readings.insert_one({"device_id": DEV, "seq": 3, "q_unacked": 1, "firmware": "1.6.0", "received_at": NOW})
    s = box_status.status(db, DEV, now=NOW)
    assert (s["q_unacked"], s["firmware"], s["q_unacked_age_s"]) == (9, "1.7.0", 300)
    assert "300 s ago" in box_status.render(s)
