"""The protocol registry files under protocol/1.7/ (design 7.3, 7.5, 8.2)."""
import json

import pytest

from src.box import registry

# Design 7.3, verbatim, plus the identity field 7.2 says the body carries.
DESIGN_7_3 = {
    "seq", "tq", "ts_src", "sync_age_s", "boot", "up_s", "sampled_at",
    "sht_temp_c", "sht_rh_pct", "sht_heater_s_ago", "air_temp_c", "humidity_pct",
    "pressure_hpa", "canopy_temp_c", "soil_temp_c", "soil_kpa", "leaf_wet_mv",
    "rain_tips", "battery_v", "power_state", "sens", "modem_steps", "crash",
    "reset", "core", "idf", "firmware", "rssi",
}
# design 7.3 lists buffered_count; firmware 1.7 does not send it (q_unacked replaces it, alerts only),
# and the Pi must not depend on it.


def test_fields_cover_design_7_3():
    got = registry.fields()
    assert DESIGN_7_3 <= set(got)
    assert "device_id" in got


def test_every_field_spec_is_complete():
    for name, spec in registry.fields().items():
        assert {"type", "unit", "min", "max", "nullable", "owner"} <= set(spec), name
        assert spec["type"] in {"float", "int", "str", "object"}, name
        assert isinstance(spec["nullable"], bool), name
        if spec["min"] is not None and spec["max"] is not None:
            assert spec["min"] <= spec["max"], name
        if spec["type"] in {"str", "object"}:
            assert spec["min"] is None and spec["max"] is None, name


def test_sensor_fields_are_nullable_and_identity_is_not():
    f = registry.fields()
    for name in ("sht_temp_c", "air_temp_c", "soil_kpa", "canopy_temp_c", "rain_tips"):
        assert f[name]["nullable"], name
    for name in ("device_id", "seq", "boot", "tq"):
        assert not f[name]["nullable"], name


def test_fields_returns_a_copy():
    registry.fields()["seq"]["min"] = 999
    assert registry.fields()["seq"]["min"] != 999


def test_manifest_order_is_fixed():
    assert registry.manifest_order() == ["fw", "min", "size", "sha256", "seq", "exp", "hw"]
    assert registry.manifest_hw() == "phytoplex-a-wroom32d"


def test_settings_order_matches_firmware_body_keys_plus_ota_enabled():
    assert registry.settings_order() == [
        "seq", "i", "u", "b", "ct", "ce", "cg", "hr", "hm", "s1", "s2", "s3", "ota_enabled"]


def test_settings_clamps_match_firmware_table():
    s = registry.settings_spec()
    assert (s["i"]["min"], s["i"]["max"]) == (60, 1800)
    assert (s["u"]["min"], s["u"]["max"]) == (300, 3600)
    assert (s["b"]["min"], s["b"]["max"]) == (1, 12)
    assert (s["ce"]["min"], s["ce"]["max"]) == (-2, 2)
    assert (s["cg"]["min"], s["cg"]["max"]) == (0, 6)
    assert (s["hr"]["min"], s["hr"]["max"]) == (90, 99)
    assert (s["hm"]["min"], s["hm"]["max"]) == (10, 120)
    assert s["ct"]["max_items"] == 4
    assert (s["s1"]["min"], s["s2"]["min"], s["s3"]["min"]) == (11800, 11600, 11300)
    assert (s["s1"]["max"], s["s2"]["max"], s["s3"]["max"]) == (14000, 14000, 14000)
    assert (s["ota_enabled"]["min"], s["ota_enabled"]["max"]) == (0, 1)
    assert set(s) == set(registry.settings_order())


def test_enums_and_humidity_ceiling():
    f = registry.fields()
    assert f["ts_src"]["enum"] == ["none", "cntp", "nitz", "date"]
    assert f["tq"]["enum"] == ["synced", "holdover", "none", "stepped"]
    assert f["reset"]["enum"] == ["poweron", "brownout", "panic", "watchdog", "software", "deepsleep",
                                  "external", "other", "ota"]
    assert f["sht_rh_pct"]["max"] == f["humidity_pct"]["max"] == 105.0


def test_fields_firmware_sends_that_are_not_in_design_7_3():
    f = registry.fields()
    assert "buffered_count" not in f
    assert f["q_unacked"]["optional"] and not f["q_unacked"]["nullable"] and f["q_unacked"]["min"] == 0
    assert f["set_seq"]["type"] == "int" and f["set_seq"]["min"] == 0
    assert f["ota_state"]["optional"] and f["ota_state"]["nullable"]
    assert "pattern" in f["ota_state"]


def test_batch_spec_describes_both_body_shapes():
    bs = registry.batch_spec()
    assert bs["array_form"] == {"max_items": 32, "min_items": 1}
    obj = bs["object_form"]
    assert obj["device_id"]["required"] and obj["lost"]["required"]
    assert obj["lost"]["max_ranges"] == 8 and obj["lost"]["min_items"] == 1
    assert obj["readings"]["min_items"] == 0 and obj["readings"]["max_items"] == 32


def test_registry_orders_are_copies():
    registry.settings_order().append("x")
    assert "x" not in registry.settings_order()


def test_json_files_are_what_the_loader_reads():
    root = registry.PROTOCOL_DIR
    assert json.loads((root / "manifest.json").read_text())["order"] == registry.manifest_order()
    assert json.loads((root / "settings.json").read_text())["order"] == registry.settings_order()


@pytest.mark.parametrize("name", ["fields", "settings", "manifest"])
def test_json_files_are_canonical(name):
    text = (registry.PROTOCOL_DIR / f"{name}.json").read_text()
    assert text.endswith("\n") and text == json.dumps(json.loads(text), indent=2) + "\n"
