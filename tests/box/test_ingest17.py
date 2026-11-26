"""Task 4: 1.7 batch ingest (design 7.3, 7.4). TEST-ONLY keys only."""
import copy
import json
from datetime import datetime, timezone

import pytest

from src.box import ingest, quarantine
from tests.box.test_auth import BATCH, NOW, _keys, box17, client, sign  # noqa: F401

DEV = "TEST-BOX-1"
SAMPLED = NOW - 2340


def rec(seq=1, **over):
    r = {"device_id": DEV, "seq": seq, "tq": "synced", "ts_src": "cntp", "boot": 7, "up_s": 300 * (seq if isinstance(seq, int) else 0),
         "sampled_at": SAMPLED + 60 * (seq if isinstance(seq, int) else 0), "sht_rh_pct": 61.2, "sht_heater_s_ago": 3600, "air_temp_c": 28.3,
         "humidity_pct": 61.0, "soil_kpa": 31.5, "rain_tips": 0, "reset": None, "firmware": "1.7.0",
         "sens": {"sht": "ok", "bme": "ok", "mlx": "ok", "soil": "ok", "leaf": "ok", "rain": "ok"}}
    r.update(over)
    return {k: v for k, v in r.items() if v is not ...}


def send(client, body, device=DEV, ts=NOW):
    raw = json.dumps(body, separators=(",", ":")).encode()
    return client.post(BATCH, data=raw, content_type="application/json",
                       headers={"X-Sig": sign(_keys()[device], ts, raw)})


def post_batch(client, seqs=None, records=None, **over):
    records = records if records is not None else [rec(s, **over) for s in seqs]
    return send(client, records)


def stored(client, **q):
    return list(client.db.readings.find(q).sort("seq", 1))


def flags(doc):
    return doc.get("quality_flags", [])


def test_batch_stores_each_seq_once(box17):
    post_batch(box17, seqs=[1, 2, 3])
    j = post_batch(box17, seqs=[2, 3, 4]).get_json()
    assert j["stored"] == 1 and j["duplicate"] == 2 and j["quarantined"] == 0
    assert [d["seq"] for d in stored(box17)] == [1, 2, 3, 4]


def test_record_without_seq_is_quarantined_rest_stored(box17):
    j = post_batch(box17, records=[rec(5), rec(seq=...)]).get_json()
    assert j["stored"] == 1 and j["quarantined"] == 1
    q = box17.db.quarantine.find_one({})
    assert q["reason"] == "no_seq" and q["seq"] is None and q["raw"]["device_id"] == DEV


def test_reused_seq_with_new_values_is_seq_conflict_and_p1(box17):
    post_batch(box17, seqs=[1])
    j = post_batch(box17, records=[rec(1, air_temp_c=31.0)]).get_json()
    assert j["stored"] == 0 and j["duplicate"] == 0 and j["quarantined"] == 1
    assert box17.db.quarantine.find_one({"seq": 1})["reason"] == "seq_conflict"
    assert stored(box17)[0]["air_temp_c"] == 28.3
    alert = box17.db.box_alerts.find_one({"kind": "seq_conflict"})
    assert alert["severity"] == "P1" and alert["device_id"] == DEV


def test_resend_differing_only_in_send_time_fields_is_a_duplicate(box17):
    post_batch(box17, records=[rec(1, q_unacked=5, ota_state=None, set_seq=0)])
    j = post_batch(box17, records=[rec(1, q_unacked=0, ota_state="ok:1.7.1", set_seq=3)]).get_json()
    assert j["duplicate"] == 1 and j["quarantined"] == 0


@pytest.mark.parametrize("over,reason", [
    ({"humidity_pct": 340}, "range:humidity_pct"),
    ({"sht_rh_pct": 105.1}, "range:sht_rh_pct"),
    ({"air_temp_c": "warm"}, "type:air_temp_c"),
    ({"air_temp_c": True}, "type:air_temp_c"),
    ({"tq": None}, "type:tq"),
])
def test_invalid_record_is_quarantined_and_counted_received(box17, over, reason):
    j = post_batch(box17, records=[rec(5, **over)]).get_json()
    assert j["stored"] == 0 and j["quarantined"] == 1
    assert box17.db.quarantine.find_one({})["reason"] == reason
    assert box17.db.readings.count_documents({}) == 0
    assert box17.db.devices.find_one({"_id": DEV})["high_water"]["seq"] == 5


def test_string_seq_is_quarantined_as_bad_seq(box17):
    j = post_batch(box17, records=[{**rec(5), "seq": "5"}]).get_json()
    assert j["quarantined"] == 1
    assert box17.db.quarantine.find_one({})["reason"] == "bad_seq"


def test_non_object_item_cannot_name_a_device_so_auth_refuses_the_batch(box17):
    assert send(box17, [rec(1), 7]).status_code == 401


def test_quarantined_record_resent_is_a_duplicate_not_a_second_row(box17):
    post_batch(box17, records=[rec(5, humidity_pct=340)])
    j = post_batch(box17, records=[rec(5, humidity_pct=340)]).get_json()
    assert j["duplicate"] == 1 and box17.db.quarantine.count_documents({}) == 1


def test_unknown_field_kept_under_extra(box17):
    post_batch(box17, records=[rec(1, new_gizmo=7)])
    d = stored(box17)[0]
    assert d["extra"] == {"new_gizmo": 7} and "field:unknown" in flags(d) and "new_gizmo" not in d


def test_enum_values_flagged_not_quarantined(box17):
    j = post_batch(box17, records=[rec(1, tq="drifting"), rec(2, ts_src="gps"), rec(3, reset="mystery")]).get_json()
    assert j["stored"] == 3 and j["quarantined"] == 0
    d = stored(box17)
    assert "tq:enum" in flags(d[0]) and "ts_src:enum" in flags(d[1]) and "reset:enum" in flags(d[2])


def test_null_sensors_stored(box17):
    assert post_batch(box17, records=[rec(1, sht_rh_pct=None, soil_kpa=None)]).get_json()["stored"] == 1


def test_trusted_time_and_holdover(box17):
    post_batch(box17, records=[rec(1), rec(2, tq="holdover")])
    a, b = stored(box17)
    assert a["ts"].replace(tzinfo=timezone.utc).timestamp() == SAMPLED + 60 and a["ts_source"] == "device"
    assert "ts:holdover" in flags(b) and "ts:holdover" not in flags(a)


def test_implausible_synced_time_is_stored_unplaced(box17):
    post_batch(box17, records=[rec(1, sampled_at=NOW + 86400 * 400)])
    d = stored(box17)[0]
    assert "ts:unknown" in flags(d)


def test_no_clock_without_anchor_is_ts_unknown(box17):
    post_batch(box17, records=[rec(1, tq="none", ts_src="none", sampled_at=None, boot=9, up_s=100)])
    assert "ts:unknown" in flags(stored(box17)[0])


def test_no_clock_is_placed_by_uptime_against_stored_anchor(box17):
    post_batch(box17, records=[rec(1, up_s=300, sampled_at=NOW - 600)])
    post_batch(box17, records=[rec(2, tq="none", ts_src="none", sampled_at=None, up_s=600)])
    d = stored(box17, seq=2)[0]
    assert d["ts_source"] == "device_uptime" and d["ts"].replace(tzinfo=timezone.utc).timestamp() == NOW - 300
    assert "ts:unknown" not in flags(d)


def test_no_clock_is_placed_against_anchor_in_the_same_batch(box17):
    post_batch(box17, records=[rec(2, tq="none", ts_src="none", sampled_at=None, up_s=600),
                               rec(1, up_s=300, sampled_at=NOW - 600)])
    d = stored(box17, seq=2)[0]
    assert d["ts_source"] == "device_uptime" and d["ts"].replace(tzinfo=timezone.utc).timestamp() == NOW - 300


def test_rain_tips_differenced_within_boot_and_reset_on_new_boot(box17):
    post_batch(box17, records=[rec(1, rain_tips=10), rec(2, rain_tips=14), rec(3, boot=8, rain_tips=2)])
    assert [d["rain_tips_delta"] for d in stored(box17)] == [10, 4, 2]


def test_rain_delta_of_late_arriving_gap_fills_corrects_the_successor(box17):
    post_batch(box17, records=[rec(1, rain_tips=10), rec(3, rain_tips=16)])
    assert stored(box17, seq=3)[0]["rain_tips_delta"] == 6
    post_batch(box17, records=[rec(2, rain_tips=13)])
    assert [d["rain_tips_delta"] for d in stored(box17)] == [10, 3, 3]


def test_rain_counter_going_down_within_a_boot_is_flagged(box17):
    post_batch(box17, records=[rec(1, rain_tips=10), rec(2, rain_tips=4)])
    d = stored(box17, seq=2)[0]
    assert d.get("rain_tips_delta") is None and "rain_tips:decreased" in flags(d)


def test_null_rain_tips_has_no_delta(box17):
    post_batch(box17, records=[rec(1, rain_tips=None)])
    assert stored(box17)[0].get("rain_tips_delta") is None


def test_humidity_censored_from_99_and_overshoot_stored(box17):
    post_batch(box17, records=[rec(1, humidity_pct=98.9), rec(2, humidity_pct=99.4), rec(3, humidity_pct=104.2)])
    a, b, c = stored(box17)
    assert "humidity_pct:censored" not in flags(a)
    assert "humidity_pct:censored" in flags(b) and "humidity_pct:censored" in flags(c)


def test_heater_and_sens_flags(box17):
    post_batch(box17, records=[rec(1, sht_heater_s_ago=12), rec(2, sht_heater_s_ago=30),
                               rec(3, sens={"sht": "ok", "bme": "dead", "soil": "guarded"})])
    a, b, c = stored(box17)
    assert {"sht:heater", "sht_rh_pct:heater"} <= set(flags(a))
    assert "sht:heater" not in flags(b)
    assert {"humidity_pct:sens_dead", "air_temp_c:sens_dead", "soil_kpa:sens_guarded"} <= set(flags(c))
    assert "sht_rh_pct:sens_ok" not in flags(c)


def test_replay_of_old_batch_increments_replays_and_stores_nothing(box17):
    post_batch(box17, seqs=[1, 2, 3])
    post_batch(box17, seqs=[4, 5])
    j = post_batch(box17, seqs=[1, 2, 3]).get_json()
    assert j["stored"] == 0 and j["duplicate"] == 3
    assert box17.db.devices.find_one({"_id": DEV})["replays"] == 1
    assert box17.db.readings.count_documents({}) == 5


def test_last_batch_resent_is_not_a_replay(box17):
    post_batch(box17, seqs=[1, 2, 3])
    post_batch(box17, seqs=[1, 2, 3])
    assert box17.db.devices.find_one({"_id": DEV}).get("replays", 0) == 0


def test_gap_fill_below_high_water_is_not_a_replay(box17):
    post_batch(box17, seqs=[1, 2, 5])
    post_batch(box17, seqs=[3, 4])
    assert box17.db.devices.find_one({"_id": DEV}).get("replays", 0) == 0


def test_high_water_follows_boot_then_seq(box17):
    post_batch(box17, records=[rec(9, boot=7), rec(2, boot=8)])
    assert box17.db.devices.find_one({"_id": DEV})["high_water"] == {"boot": 8, "seq": 2}


def test_batch_of_32_is_stored_and_33_is_413(box17):
    assert post_batch(box17, seqs=range(1, 33)).get_json()["stored"] == 32
    assert post_batch(box17, seqs=range(40, 73)).status_code == 413
    assert box17.db.readings.count_documents({}) == 32


def test_readings_carry_season_free_identity_fields(box17):
    post_batch(box17, seqs=[1])
    d = stored(box17)[0]
    assert d["device_id"] == DEV and d["boot"] == 7 and d["firmware"] == "1.7.0"
    assert d["received_at"].replace(tzinfo=timezone.utc).timestamp() == NOW


# ---------------------------------------------------------------- object body and lost

def obj(readings, lost, device=DEV):
    return {"device_id": device, "readings": readings, "lost": lost}


def test_lost_range_is_stored_once_and_counted(box17):
    post_batch(box17, seqs=[1, 2, 3, 9])
    r = send(box17, obj([], [[5, 7]]))
    assert r.status_code == 200 and r.get_json()["stored"] == 0
    send(box17, obj([], [[5, 7]]))
    docs = list(box17.db.lost.find({}))
    assert len(docs) == 1 and (docs[0]["from"], docs[0]["through"]) == (5, 7)
    assert docs[0]["device_id"] == DEV and "received_at" in docs[0]
    assert box17.db.devices.find_one({"_id": DEV})["lost_count"] == 3


def test_lost_above_high_water_after_this_bodys_readings_is_400_and_nothing_stored(box17):
    post_batch(box17, seqs=[1, 2])
    r = send(box17, obj([rec(3), rec(4)], [[5, 6]]))
    assert r.status_code == 400 and r.get_json() == {"error": "lost_above_high_water"}
    assert box17.db.readings.count_documents({}) == 2 and box17.db.lost.count_documents({}) == 0


def test_lost_range_may_reach_this_bodys_own_high_water(box17):
    post_batch(box17, seqs=[1, 2])
    r = send(box17, obj([rec(6)], [[3, 5]]))
    assert r.status_code == 200 and box17.db.lost.count_documents({}) == 1


def test_lost_never_hides_a_stored_reading_and_a_late_one_lowers_the_count(box17):
    post_batch(box17, seqs=[1, 2, 6, 9])
    send(box17, obj([], [[4, 7]]))
    assert box17.db.devices.find_one({"_id": DEV})["lost_count"] == 3
    assert box17.db.readings.count_documents({}) == 4
    post_batch(box17, seqs=[5])
    assert box17.db.devices.find_one({"_id": DEV})["lost_count"] == 2
    assert box17.db.readings.count_documents({"seq": 5}) == 1


def test_overlapping_lost_ranges_count_each_seq_once(box17):
    post_batch(box17, seqs=[1, 12])
    send(box17, obj([], [[3, 6]]))
    send(box17, obj([], [[5, 9]]))
    assert box17.db.devices.find_one({"_id": DEV})["lost_count"] == 7


def test_lost_part_at_or_below_ack_through_is_ignored(box17):
    post_batch(box17, seqs=[1, 12])
    box17.db.devices.update_one({"_id": DEV}, {"$set": {"ack_through": 6}})
    send(box17, obj([], [[3, 5], [4, 8]]))
    docs = list(box17.db.lost.find({}))
    assert [(d["from"], d["through"]) for d in docs] == [(7, 8)]


@pytest.mark.parametrize("body", [
    obj([], []), {"device_id": DEV, "readings": []}, obj([], [[8, 6]]), obj([], [[0, 3]]),
    obj([], [["6", "8"]]), obj([], [[1, 2]] * 9), obj([], [[1, 2, 3]]), obj([], [[True, 2]]),
    obj([rec(1, device_id="TEST-BOX-2")], [[1, 1]]), {"device_id": DEV, "lost": [[1, 1]]},
    obj("x", [[1, 1]]),
])
def test_malformed_object_body_is_400(box17, body):
    post_batch(box17, seqs=[1, 2, 3])
    assert send(box17, body).status_code == 400
    assert box17.db.readings.count_documents({}) == 3 and box17.db.lost.count_documents({}) == 0


def test_object_body_with_readings_over_32_is_413(box17):
    assert send(box17, obj([rec(s) for s in range(1, 34)], [[1, 1]])).status_code == 413


def test_parse_body_accepts_array_and_object():
    raw = json.dumps([rec(1)]).encode()
    body = ingest.parse_body(raw)
    assert body.device_id == DEV and len(body.readings) == 1 and body.lost == []
    body = ingest.parse_body(json.dumps(obj([], [[2, 3]])).encode())
    assert body.readings == [] and body.lost == [[2, 3]]
    with pytest.raises(ingest.BodyError):
        ingest.parse_body(b"not json")


def test_legacy_device_still_takes_the_old_path(client):
    raw = json.dumps([{"device_id": "esp32-legacy-01", "air_temp_c": 20.0}]).encode()
    r = client.post(BATCH, data=raw, content_type="application/json")
    assert r.status_code == 401        # shared-secret check, no signature


# ---------------------------------------------------------------- units

def test_store_batch_result_shape(box17):
    now = datetime.fromtimestamp(NOW, timezone.utc)
    res = ingest.store_batch(box17.db, DEV, [rec(1), rec(2), rec(seq=...)], now)
    assert (res.stored, res.duplicate, res.quarantined, res.max_seq) == (2, 0, 1, 2)
    assert res.newest["seq"] == 2


def test_quarantine_put_is_idempotent_per_seq(box17):
    now = datetime.fromtimestamp(NOW, timezone.utc)
    box17.db.quarantine.create_index([("device_id", 1), ("seq", 1)], unique=True,
                                     partialFilterExpression={"seq": {"$type": "int"}})
    assert quarantine.put(box17.db, DEV, 4, "range:humidity_pct", {"seq": 4}, now) is True
    assert quarantine.put(box17.db, DEV, 4, "range:humidity_pct", {"seq": 4}, now) is False
    assert quarantine.put(box17.db, DEV, None, "no_seq", {}, now) is True
    assert quarantine.put(box17.db, DEV, None, "no_seq", {}, now) is True


def test_one_p2_per_reason_per_day(box17):
    now = datetime.fromtimestamp(NOW, timezone.utc)
    for seq in (1, 2, 3):
        quarantine.put(box17.db, DEV, seq, "range:humidity_pct", {}, now)
    quarantine.put(box17.db, DEV, 4, "type:air_temp_c", {}, now)
    p2 = list(box17.db.box_alerts.find({"severity": "P2"}))
    assert len(p2) == 2 and sorted(a["count"] for a in p2) == [1, 3]


def test_indexes_are_declared():
    from src import db as db_module
    names = {(c, tuple(k for k, _ in keys)) for c, keys, _ in db_module.BOX_INDEXES}
    assert ("readings", ("device_id", "seq")) in names and ("quarantine", ("device_id", "seq")) in names
    assert ("lost", ("device_id", "from", "through")) in names
    for c, keys, opts in db_module.BOX_INDEXES:
        if c in ("readings", "quarantine"):
            assert opts["unique"] and opts["partialFilterExpression"] == {"seq": {"$type": ["int", "long"]}}


def test_ranges_come_from_the_registry():
    from src.box import registry
    spec = registry.fields()["humidity_pct"]
    assert (spec["min"], spec["max"]) == (0.0, 105.0)
    assert ingest.validate(rec(1, humidity_pct=105.0))[0] is not None
    assert ingest.validate(rec(1, humidity_pct=105.01))[0] is None


def test_input_record_is_not_mutated(box17):
    r = rec(1, new_gizmo=7)
    before = copy.deepcopy(r)
    ingest.store_batch(box17.db, DEV, [r], datetime.fromtimestamp(NOW, timezone.utc))
    assert r == before


# ---------------------------------------------------------------- review 1: fixes

import mongomock.collection  # noqa: E402
from bson.errors import InvalidDocument  # noqa: E402
from pymongo.errors import BulkWriteError, DuplicateKeyError  # noqa: E402


def _bulk_failing(monkeypatch, details, insert_first=None):
    """insert_many raises BulkWriteError(details) after optionally storing a competing document."""
    def fake(self, docs, *a, **kw):
        if insert_first is not None and self.name == "readings":
            self.insert_one(insert_first(docs))
        raise BulkWriteError(details)
    monkeypatch.setattr(mongomock.collection.Collection, "insert_many", fake)


@pytest.mark.parametrize("details", [
    {"writeErrors": [{"index": 0, "code": 11000}], "writeConcernErrors": [{"code": 64, "errmsg": "wc"}]},
    {"writeErrors": [], "writeConcernErrors": [{"code": 64, "errmsg": "journal"}]},
    {"writeErrors": [], "writeConcernErrors": []},
    {"writeErrors": [{"index": 0, "code": 121}], "writeConcernErrors": []},
    {"writeErrors": [{"index": 0, "code": 11000}, {"index": 1, "code": 121}], "writeConcernErrors": []},
])
def test_write_concern_or_other_write_errors_are_raised_not_acked(box17, monkeypatch, details):
    _bulk_failing(monkeypatch, details)
    now = datetime.fromtimestamp(NOW, timezone.utc)
    with pytest.raises(BulkWriteError):
        ingest.store_batch(box17.db, DEV, [rec(1), rec(2)], now)
    assert box17.db.devices.find_one({"_id": DEV}).get("high_water", {}).get("seq", 0) == 0


def test_pure_duplicate_key_race_with_same_content_is_a_duplicate(box17, monkeypatch):
    now = datetime.fromtimestamp(NOW, timezone.utc)
    real = mongomock.collection.Collection.insert_many

    def fake(self, docs, *a, **kw):
        if self.name == "readings":
            self.insert_one({**docs[1], "_id": "rival"})     # a rival stored seq 2, same content
            real(self, [docs[0]] + docs[2:], *a, **kw)
            raise BulkWriteError({"writeErrors": [{"index": 1, "code": 11000}], "writeConcernErrors": []})
        return real(self, docs, *a, **kw)
    monkeypatch.setattr(mongomock.collection.Collection, "insert_many", fake)
    res = ingest.store_batch(box17.db, DEV, [rec(1), rec(2), rec(3)], now)
    assert (res.stored, res.duplicate, res.quarantined) == (2, 1, 0)


def test_duplicate_key_race_with_different_content_is_seq_conflict_and_p1(box17, monkeypatch):
    now = datetime.fromtimestamp(NOW, timezone.utc)
    real = mongomock.collection.Collection.insert_many

    def fake(self, docs, *a, **kw):
        if self.name == "readings":
            self.insert_one({**docs[1], "_id": "rival", "payload_sha": "other"})
            real(self, [docs[0]], *a, **kw)
            raise BulkWriteError({"writeErrors": [{"index": 1, "code": 11000}], "writeConcernErrors": []})
        return real(self, docs, *a, **kw)
    monkeypatch.setattr(mongomock.collection.Collection, "insert_many", fake)
    res = ingest.store_batch(box17.db, DEV, [rec(1), rec(2)], now)
    assert (res.stored, res.duplicate, res.quarantined) == (1, 0, 1)
    assert box17.db.quarantine.find_one({})["reason"] == "seq_conflict"
    assert box17.db.box_alerts.find_one({"severity": "P1"}) is not None


def test_concurrent_lost_upsert_duplicate_key_is_not_a_500(box17, monkeypatch):
    real = mongomock.collection.Collection.update_one

    def fake(self, *a, **kw):
        if self.name == "lost":
            raise DuplicateKeyError("E11000")
        return real(self, *a, **kw)
    monkeypatch.setattr(mongomock.collection.Collection, "update_one", fake)
    r = send(box17, {"device_id": DEV, "readings": [rec(1), rec(2), rec(4)], "lost": [[3, 3]]})
    assert r.status_code == 200 and r.get_json()["stored"] == 3


def test_unencodable_value_quarantines_that_record_only(box17):
    r = send(box17, [rec(1), rec(2, zzz=10**30), rec(3)])
    j = r.get_json()
    assert r.status_code == 200 and (j["stored"], j["quarantined"]) == (2, 1)
    q = box17.db.quarantine.find_one({})
    assert q["reason"] == "unencodable" and q["seq"] == 2
    assert [d["seq"] for d in stored(box17)] == [1, 3]
    assert box17.db.devices.find_one({"_id": DEV})["high_water"]["seq"] == 3


def test_unencodable_value_in_an_invalid_record_still_quarantines(box17):
    j = send(box17, [rec(1, humidity_pct=340, zzz=10**30)]).get_json()
    assert j["quarantined"] == 1 and box17.db.quarantine.count_documents({}) == 1


def test_unencodable_check_is_bson_invalid_document(box17, monkeypatch):
    import bson
    real = bson.encode

    def fake(doc, *a, **kw):
        if isinstance(doc, dict) and doc.get("seq") == 2 and "payload_sha" in doc:
            raise InvalidDocument("nope")
        return real(doc, *a, **kw)
    monkeypatch.setattr(bson, "encode", fake)
    j = send(box17, [rec(1), rec(2)]).get_json()
    assert (j["stored"], j["quarantined"]) == (1, 1)


def test_seq_above_int32_is_stored_and_quarantinable(box17):
    big = 3_000_000_000
    assert send(box17, [rec(big, up_s=5, sampled_at=SAMPLED)]).get_json()["stored"] == 1
    assert quarantine.put(box17.db, DEV, big + 1, "range:x", {"seq": big + 1}, datetime.now(timezone.utc)) is True
    assert quarantine.put(box17.db, DEV, big + 1, "range:x", {"seq": big + 1}, datetime.now(timezone.utc)) is False


def test_sens_flag_skips_fields_the_record_does_not_carry(box17):
    send(box17, [rec(1, sens={"sht": "absent"}, sht_rh_pct=None, sht_temp_c=20.0)])
    f = flags(stored(box17)[0])
    assert "sht_temp_c:sens_absent" in f and "sht_rh_pct:sens_absent" not in f


# surviving-mutant tests

def test_humidity_exactly_99_is_censored_and_98_9_is_not(box17):
    send(box17, [rec(1, humidity_pct=99.0), rec(2, humidity_pct=98.9)])
    a, b = stored(box17)
    assert "humidity_pct:censored" in flags(a) and "humidity_pct:censored" not in flags(b)


def test_previous_boots_higher_rain_count_does_not_touch_the_new_boots_delta(box17):
    send(box17, [rec(1, boot=6, rain_tips=50)])
    send(box17, [rec(2, boot=7, rain_tips=3)])
    d = stored(box17, seq=2)[0]
    assert d.get("rain_tips_delta") == 3 and "rain_tips:decreased" not in flags(d)


def test_tq_none_never_trusts_sampled_at(box17):
    send(box17, [rec(1, tq="none")])
    d = stored(box17)[0]
    assert "ts:unknown" in flags(d) and d["ts_source"] != "device"


def test_tq_none_is_placed_by_uptime_not_by_its_sampled_at(box17):
    send(box17, [rec(1, boot=7, up_s=300)])
    send(box17, [rec(2, tq="none", boot=7, up_s=600, sampled_at=SAMPLED - 5000)])
    d = stored(box17, seq=2)[0]
    assert d["ts_source"] == "device_uptime"
    assert d["ts"].replace(tzinfo=timezone.utc).timestamp() == SAMPLED + 60 + 300


def test_batch_is_written_at_w1_j_true(box17, monkeypatch):
    seen = []
    real = mongomock.collection.Collection.insert_many

    def spy(self, docs, *a, **kw):
        if self.name == "readings":
            seen.append(self.write_concern.document)
        return real(self, docs, *a, **kw)
    monkeypatch.setattr(mongomock.collection.Collection, "insert_many", spy)
    send(box17, [rec(1)])
    assert seen == [{"w": 1, "j": True}]


def test_same_seq_twice_in_one_batch_with_different_content_is_seq_conflict(box17):
    j = send(box17, [rec(1), rec(1, air_temp_c=1.0)]).get_json()
    assert (j["stored"], j["duplicate"], j["quarantined"]) == (1, 0, 1)
    assert box17.db.quarantine.find_one({})["reason"] == "seq_conflict"


def test_backfill_window_is_30_days(box17):
    send(box17, [rec(1, sampled_at=NOW - 30 * 86400), rec(2, sampled_at=NOW - 31 * 86400)])
    a, b = stored(box17)
    assert a["ts_source"] == "device" and "ts:unknown" not in flags(a)
    assert "ts:unknown" in flags(b)


def _desynced(seq=1, **over):
    return rec(seq, tq="none", ts_src="none", sync_age_s=None, sampled_at=None, **over)


def test_desynced_resend_of_a_synced_record_is_a_duplicate_and_keeps_the_first(box17):
    post_batch(box17, records=[rec(1, sync_age_s=30)])
    j = post_batch(box17, records=[_desynced(1)]).get_json()
    assert (j["stored"], j["duplicate"], j["quarantined"]) == (0, 1, 0)
    d = stored(box17)[0]
    assert d["tq"] == "synced" and d["ts_source"] == "device"


def test_original_resend_after_the_desynced_copy_is_a_duplicate_and_keeps_the_first(box17):
    post_batch(box17, records=[_desynced(1)])
    j = post_batch(box17, records=[rec(1, sync_age_s=30)]).get_json()
    assert (j["stored"], j["duplicate"], j["quarantined"]) == (0, 1, 0)
    assert stored(box17)[0]["tq"] == "none"


def test_desynced_copy_with_a_changed_value_is_seq_conflict(box17):
    post_batch(box17, records=[rec(1)])
    j = post_batch(box17, records=[_desynced(1, air_temp_c=1.0)]).get_json()
    assert (j["duplicate"], j["quarantined"]) == (0, 1)
    assert box17.db.quarantine.find_one({})["reason"] == "seq_conflict"


def test_desynced_copy_in_the_same_batch_is_a_duplicate(box17):
    j = send(box17, [rec(1), _desynced(1)]).get_json()
    assert (j["stored"], j["duplicate"], j["quarantined"]) == (1, 1, 0)


def test_batch_path_writes_acks_log(box17):
    path = box17.application.config["ACKS_LOG"]
    assert post_batch(box17, [1, 2, 3]).status_code == 200
    lines = [json.loads(x) for x in open(path).read().splitlines()]
    assert [(r["event"], r["device"], r["ack_through"]) for r in lines] == [("ack", DEV, 3)]
