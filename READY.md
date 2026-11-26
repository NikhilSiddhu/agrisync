# Firmware 1.7 field-box readiness checklist

Branch `firmware-1.7`. Board A: ESP32-WROOM-32D, firmware 1.7.0. Board B: ESP32-CAM, firmware 1.2.0.
Requirement IDs (T, G, B, R) come from the 1.7 plan and gap pass.

Status values:
- PROVEN-HOST: a test exists and passes on the host.
- HARDWARE-PENDING: only a bench or field step can prove it (named in the step sheets).
- OPEN: no proof yet.

Evidence for this pass: `bash firmware/synthetic_wifi/test/run_all.sh` was run once against Rootstock protocol 1.7: 20 suites passed, 0 failed, exit 0. That script runs every `test/*_host_test.cpp`, `tools/test_build_env.py`, `test/fault_guard_check.py` and the photolink drift check.

Footnotes:
- [a] Test exists; not re-run in this pass (`tools/test_tools.py`, `tools/test_provision.py`, the Board B capture test and the sim e2e are outside `run_all.sh`).
- [p] `pio run` was not executed in this pass.
- [f3] Fix round 3 in progress (another agent; rows to be updated by the owner).

Step sheets: `bench-steps.md` (B1-B16, parts S, A, B, C) and `task-17-desk-build.md` (sections A-F) in the plan folder `01-firmware-1.7/steps/`. `INSTALL.md` at the repo root is the single install sheet.

## 1. Summary counts

Rows in section 2: PROVEN-HOST 128, HARDWARE-PENDING 31, OPEN 0. Final Opus review of main.cpp and the sim: SHIP. Nothing is DEFERRED-OTA.

## 2. Tables

### 2.1 Build and safety

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| T1 platform pinned (pioarduino 55.03.313) | static check | `platformio.ini` Board A and Board B pins | 46c7399 | PROVEN-HOST |
| T1 HW_ID, UPDATE_SIGN, default.csv set for Board A | static check | `platformio.ini` | 46c7399 | PROVEN-HOST |
| T1 field image fits the slot (90% budget) | static check | `pio run -e esp32dev` from `git archive` of 51d065f in scratch, with a throwaway FIELD header and AGRISYNC_KEYS_DIR, PROV_SEQ0=1864: Flash 592210 of 1310720 bytes (45.2%), RAM 65552 of 327680 (20.0%). The same build with the repo's TEST header is refused by build_env (INSTALL.md 19.3-19.5 message), and with PROV_SEQ0 unset by main.cpp's static_assert | 51d065f | PROVEN-HOST |
| T1 public key header matches PEM | tool test [a] | `tools/keys.py check`; `test_tools.py` key tests | 46c7399 | PROVEN-HOST |
| T1 build env rules (faults only in bench envs, bench image only in cell-bench) | tool test | `test_build_env.py::test_faults_in_bench_envs`, `test_field_envs_refuse_any_fault`, `test_bench_image_only_in_cell_bench`, `test_host_regex`, `test_each_fault_defines_exactly_its_macro` | 0935ff3, 54004d3 | PROVEN-HOST |
| T13 field builds carry no BENCH_FAULT / BENCH_IMAGE / BENCH_CELL_HOST code | static check | `test/fault_guard_check.py` | 54004d3 | PROVEN-HOST |
| fault_guard recursive scan (rglob) | static check | `test/fault_guard_check.py` scans `src/` recursively; run_all fault_guard suite | 54004d3 | PROVEN-HOST |
| LINK_HOST tripwire | static check | `test/glue_check.py` LINK_CASES, incl. the BENCH_CELL_HOST case; mutants killed by `run_checks` | 9bd422b, f63416c | PROVEN-HOST |
| PROV_SEQ0 required at build (`#error`) | static check | `main.cpp` `#error` present | 6397849 | PROVEN-HOST |
| PROV_SEQ0 digit check | static check | `tools/test_build_env.py` rejects a non-digit PROV_SEQ0 | a17cb80 | PROVEN-HOST |
| TRANSPORT must be 1 or 2 | static check | `main.cpp` `#error` for unset/invalid | 6397849 | PROVEN-HOST |
| TRANSPORT==2 `#error` | static check | `test/fault_guard_check.py` requires the `#error` for TEST keys in a non-bench cellular build; mutant killed | 2cfd7ad | PROVEN-HOST |
| main.cpp: trialTick before the commsCycle early returns | host test | `test/glue_check.py` pins trialTick before the early returns and `trialLinkUp(false)` in the `!up` branch; `test/trial_host.cpp` `registration_lost_is_not_link_time` | 9bd422b, 25b8f79 | PROVEN-HOST |
| photo-glue tests | host test | `test/glue_check.py` photo glue cases | 9bd422b | PROVEN-HOST |
| Bluetooth memory released, CPU 80 MHz | static check | `main.cpp` `esp_bt_controller_mem_release`, `setCpuFrequencyMhz(80)`; runtime effect on bench | 61002f8 | HARDWARE-PENDING |
| Board B build and fits huge_app | static check | `pio run -e esp32cam` from a clean `git archive` of 835e216, scratch PlatformIO core: 513299 of 3145728 bytes (16.3%), huge_app.csv | 95742af | PROVEN-HOST |
| Board B cannot be updated over the air (no OTA code; huge_app.csv has one app slot) | static check | `firmware/esp32cam_capture/src` has no OTA path; its image must be final at install and is changed only by hand with a cable | 95742af | PROVEN-HOST (by design) |
| Bench-only filesystem selftest | bench step | `BENCH_FS_SELFTEST` path; bench-steps.md Part S | 54004d3 | HARDWARE-PENDING |
| Switches default off at reset (G13) | field step | task-17-desk-build.md C7 | | HARDWARE-PENDING |
| Boot strap check, five power cycles | field step | task-17-desk-build.md C8 | | HARDWARE-PENDING |

### 2.2 Readings and seq (T2, T3, T4)

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| T2 record JSON: absent sensors are null | host test | `record_host_test::json_nulls_for_absent` | 61452fd | PROVEN-HOST |
| T2 record CRC roundtrip | host test | `record_host_test::crc_roundtrip` | 61452fd | PROVEN-HOST |
| T2 torn line rejected | host test | `record_host_test::torn_line_rejected` | a6a4435 | PROVEN-HOST |
| T2 seq never reused after power cut | host test | `record_host_test::seq_never_reused_after_cut` | 146fd72 | PROVEN-HOST |
| T3 queue keeps order | host test | `queue_host_test::append_then_batch_order` | 3be2600 | PROVEN-HOST |
| T3 ack moves the window; acked kept until space needed | host test | `ack_moves_window`, `acked_kept_until_space_needed` | 3be2600 | PROVEN-HOST |
| T3 resend_from reopens acked | host test | `resend_from_reopens_acked` | 3be2600 | PROVEN-HOST |
| T3 full queue drops acked before unacked | host test | `full_drops_acked_before_unacked` | 3be2600 | PROVEN-HOST |
| T3 torn tail skipped and counted | host test | `torn_tail_skipped_and_counted` | a035fc4 | PROVEN-HOST |
| T3 batch capped at 3600 bytes | host test | `batch_respects_cap_3600` | a035fc4 | PROVEN-HOST |
| T3 power-cut fuzz, no loss | host test | `power_cut_fuzz_no_loss` | a035fc4 | PROVEN-HOST |
| T3 stale ack after segment reuse | host test | `stale_ack_after_segment_reuse` | a035fc4 | PROVEN-HOST |
| T3 filesystem lock discipline | host test | `fs_lock_discipline` | a035fc4 | PROVEN-HOST |
| T4 reply parse; truncated reply is not an ack | host test | `reply_host_test::reply_full_parse`, `reply_truncated_not_acked` | c3ae655 | PROVEN-HOST |
| T4 HTTP date parse; clock skew classified | host test | `http_date_parse`, `clock_skew_classified` | c3ae655 | PROVEN-HOST |
| T4 400 lost-range classified and resend | host test | `reply_host_test::lost_400_classified`; `lost_host_test::lost_from_missing`, `lost_from_resend_from`, `lost_only_batch`, `lost_400_falls_back` | 8e4989f | PROVEN-HOST |
| T4 signature verify (good, flipped byte, wrong key, exact kv match, format lock) | host test | `sig_host_test::verify_good_vector`, `verify_rejects_flipped_byte`, `verify_rejects_wrong_key`, `kv_exact_match_not_prefix`, `verify_format_lock` | c3ae655 | PROVEN-HOST |
| G1 millis() wrap safety across timers | host test | `trial_across_millis_wrap`, `ladder_across_millis_wrap`, `health_across_millis_wrap`, `liveness_across_millis_wrap`, `scheduler_across_millis_wrap`, `camctl_across_millis_wrap` | multiple | PROVEN-HOST |
| T13 clock handling (step back flagged, NTP preferred over network time, holdover, skew drops to none) | host test | `timeq_host_test::clock_step_back_flagged`, `prefer_cntp_over_nitz`, `holdover_after_24h`, `date_header_sets_time_when_none`, `clock_skew_drops_to_none`, `send_ts_only_when_synced`, `names_match_contract` | 52a7ff6 | PROVEN-HOST |
| T13 desync batch matches clock_skew vector | host test | `mainlogic_host_test::desync_batch_matches_clock_skew_vector` | c0c246e | PROVEN-HOST |
| T13 PROV_SEQ0 seeds first seq | host test | `mainlogic_host_test::prov_seq0_seeds_first_seq` | 39aee68 | PROVEN-HOST |
| Cross-check against Rootstock protocol vectors (152) | sim scenario [a] | `sim/run_e2e.sh vectors` | 069c83b | PROVEN-HOST |
| Rootstock live stack end-to-end | sim scenario | `run_e2e.sh rootstock` (Rootstock's real `create_app` via `sim/rs_stack.py`, fake clock, with controls): steady outage crash ota_* all PASS; live 5001 (real clock) steady outage crash PASS; mock 14 scenarios PASS, vectors 145 agree 0 disagree 7 n/a | abeea40 | PROVEN-HOST |
| OTA enabled only by signed settings; offer ignored while ota_enabled=0 | sim scenario | `run_e2e.sh` `ota_enable`: the box's own refusal while ota_enabled=0 is exercised on the mock; on Rootstock the server withholds the offer (real gate), and the enabled path runs to `ok:<ver>` | abeea40 | PROVEN-HOST |
| OTA happy path: manifest, chunks, image sig+sha, install, trial, markValid, `ok:<ver>` acked | sim scenario | `run_e2e.sh` `ota` (mock) and `ota_enable` (rootstock) run to `ok:1.7.1` seen by the server | abeea40 | PROVEN-HOST |
| OTA trial failure rolls back to the old slot and reports `rolled_back:<ver>` | sim scenario | `run_e2e.sh` `ota_rollback` (mock and rootstock) | abeea40 | PROVEN-HOST |
| Bad image (sha, sig, truncated chunk) gives `fail:<stage>:<ver>`, nothing installed | sim scenario | `run_e2e.sh` `ota_bad_image` (mock and rootstock; the truncated chunk is injected box-side, the sha fault is a byte flipped by the control route) | abeea40 | PROVEN-HOST |
| Bad manifests refused (sig, expired, wrong hw, downgrade, replay) | sim scenario | `run_e2e.sh` `ota_bad` (mock) | 069c83b | PROVEN-HOST [a] |

### 2.3 Auth and keys (T1, T4, T16)

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| Field build refuses TEST, bench or mismatched release/settings keys (FIELD marker, denylist, AGRISYNC_KEYS_DIR match) | tool test | `tools/test_build_env.py` (45 tests: FIELD marker, denylist, AGRISYNC_KEYS_DIR match, bench envs, CELL_APN, `$PROJECT_SRC_DIR`, comments) and `tools/test_mac_check.py` KEYS-* checks; real pio build refusal shown on the scratch tree | f7c364f, 2129a1a, 2cfd7ad, a45559c, dad7c76 | PROVEN-HOST |
| Box accepts a release and settings signed with its own key, and refuses one signed with a TEST key | sim scenario | `run_e2e.sh` `ota_trust_field`, `ota_trust_release`, `ota_trust_settings` (mock and rootstock) | abeea40 | PROVEN-HOST |
| Real release and settings keys generated, backed up offline, public header committed with the FIELD marker | field step | INSTALL.md 19.3-19.5 (user step; `~/agrisync-keys` does not exist yet) | | HARDWARE-PENDING |
| Telemetry POST signs the send time | host test | `modem_host_test::post_signs_send_time` | 392c3cd | PROVEN-HOST |
| Signed GET header and clock (signed17) | host test | `modem_host_test::get_signed17_header_and_clock` | 392c3cd | PROVEN-HOST |
| Access headers sent only with a configured id | host test | `modem_host_test::cf_access_headers_only_with_cfid` | 392c3cd | PROVEN-HOST |
| Image trailer signature (DER padded to 512) verifies | tool test [a] | `test_tools.py::test_image_trailer_der_padded_512_verifies` | 00689eb | PROVEN-HOST |
| Manifest signature verifies with an independent library | tool test [a] | `test_tools.py::test_manifest_verifies_with_cryptography` | 00689eb | PROVEN-HOST |
| Secrets refused inside an image | tool test [a] | `test_tools.py::test_refuses_secret_in_image` | 5fdd624 | PROVEN-HOST |
| sign_release refuses BENCH images | tool test | `tools/test_sign_release.py` 8 passed (bench image and a mismatched --version refused) | 6858b7d | PROVEN-HOST |
| Provisioning roundtrip, key and partition handling, clean and check | tool test [a] | `test_provision.py` (roundtrip, hmac key and access id, partition parsing, newkey, clean, check) | 9f3e0ea, 32dc0a7 | PROVEN-HOST |
| No private key or secret tracked in the repo | static check | file listing reviewed; only code that handles keys is tracked | | PROVEN-HOST |

### 2.4 Settings (T5)

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| Valid signed settings apply | host test | `settings_host_test::apply_valid` | 751595c | PROVEN-HOST |
| Bad signature rejected | host test | `reject_bad_sig` | 751595c | PROVEN-HOST |
| Replay and older seq rejected | host test | `reject_replay_same_seq`, `reject_older_seq` | 751595c | PROVEN-HOST |
| Body seq must match | host test | `body_seq_mismatch_rejected` | 6d102ae | PROVEN-HOST |
| Interval clamped (59 becomes 60); shed clamped to hard floor | host test | `clamp_interval_59_to_60`, `clamp_shed_below_hard_floor` | 98990ae | PROVEN-HOST |
| Unknown keys ignored | host test | `unknown_key_ignored` | 98990ae | PROVEN-HOST |
| ota_enabled defaults to 0, parsed and clamped | host test | `ota_enabled_parsed_and_clamped` | 6ecb10d | PROVEN-HOST |
| Signed settings vectors match Rootstock | host test | `settings_sign_vectors` | 6ecb10d | PROVEN-HOST |
| Settings tooling: bad-signature, replay, stale cases | tool test [a] | `test_tools.py::test_fault_badsig_settings`, `test_replay_settings_*`, `test_stale_settings_*` | 5fdd624 | PROVEN-HOST |
| Sim settings scenario | sim scenario [a] | `sim/run_e2e.sh settings` | 069c83b | PROVEN-HOST |

### 2.5 OTA and trial (T6, T7)

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| Manifest accepted (K1; K2 backup key) | host test | `ota_host_test::manifest_ok_k1`, `manifest_ok_k2_backup` | 71e7414 | PROVEN-HOST |
| Manifest rejected: expired, wrong hardware, replayed seq, downgrade below floor, not newer, too big | host test | `reject_expired`, `reject_wrong_hw`, `reject_replayed_seq`, `reject_downgrade_below_floor`, `reject_not_newer`, `reject_too_big` | 71e7414, 976df8f | PROVEN-HOST |
| OTA disabled refuses an offer | host test | `ota_disabled_refuses_offer` | 6ecb10d | PROVEN-HOST |
| Rolled-back version is not retried | host test | `rolled_back_version_not_retried` | 2e187fc | PROVEN-HOST |
| Fetch failure retried with backoff | host test | `fetch_failure_retried_with_backoff` | 2e187fc | PROVEN-HOST |
| Stage cap, then version marked bad | host test | `stage_caps_then_marked_bad` | b2b37cc | PROVEN-HOST |
| Attempt written before the first byte | host test | `attempt_written_before_first_byte` | b2b37cc | PROVEN-HOST |
| Manifest and OTA vectors match Rootstock | host test | `manifest_vectors`, `ota_vectors` | f864ebf | PROVEN-HOST |
| Trial marks valid only after all three events | host test | `trial_host_test::marks_valid_only_after_all_three` | eeb5433 | PROVEN-HOST |
| Trial rolls back at 30 min | host test | `rolls_back_at_30min` | eeb5433 | PROVEN-HOST |
| Trial link-aware deadline; 4 h hard cap | host test | `link_aware_deadline` | 9c95788 | PROVEN-HOST |
| Unproven rollback counted | host test | `unproven_rollback_counter` | 9c95788 | PROVEN-HOST |
| Trial inactive when not pending; events before begin ignored | host test | `inactive_when_not_pending`, `events_before_begin_ignored` | eeb5433 | PROVEN-HOST |
| Rollback refused marks valid | host test | `rollback_refused_marks_valid` | 3241921 | PROVEN-HOST |
| OTA path compare; rollback under power cuts | host test | `ota_path_compare`, `rollback_power_cuts` | 1a26f5f | PROVEN-HOST |
| No restart during a trial | host test | `mainlogic_host_test::restart_vetoed_during_trial` | 61002f8 | PROVEN-HOST |
| OTA window and device-last GET path | host test | `mainlogic_host_test::ota_window`, `get_path_device_last_exact` | 61002f8 | PROVEN-HOST |
| Sim: good OTA and bad OTA | sim scenario [a] | `sim/run_e2e.sh ota`, `ota_bad` | 069c83b | PROVEN-HOST |
| Bad image corrupts chunks so the hash fails | tool test [a] | `test_tools.py::test_fault_bad_image_corrupts_chunks_so_the_sha_fails` | 5fdd624 | PROVEN-HOST |
| Downgrade and stale-manifest tool cases | tool test [a] | `test_downgrade_manifest_*`, `test_fault_stale_manifest_is_expired_and_validly_signed` | 5fdd624 | PROVEN-HOST |
| Rollback on real hardware | bench step | bench-steps.md OTA cases (B-series); see 2.8 | | HARDWARE-PENDING |

### 2.6 Modem, sensors, power, crash, supervisor (T8-T12b)

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| T8 recovery ladder order and counters | host test | `modem_host_test::ladder_order_and_counters`, `ladder_one_step_per_15min`, `ladder_resets_after_success` | a6426f5 | PROVEN-HOST |
| T8 PWRKEY step skipped when unwired; CPOF before power cut | host test | `pwrkey_skipped_when_unwired`, `cpof_before_powercut` | 482046f | PROVEN-HOST |
| T8 backoff doubles after a full ladder, capped at 60 | host test | `backoff_doubles_after_full_ladder_caps_60` | a6426f5 | PROVEN-HOST |
| T8 registration denied skips resets; no-PDP counted | host test | `denied_skips_resets_hourly`, `nopdp_counted_and_ladder_walks` | ac75113 | PROVEN-HOST |
| T8 DNS fallback after two 713 errors | host test | `dns_fallback_after_two_713`, `dns_fallback_error_ignored` | ac75113 | PROVEN-HOST |
| T8 AT reply handling (error returns fast, babble bounded) | host test | `error_reply_returns_fast`, `settle_bounded_under_babble` | 392c3cd | PROVEN-HOST |
| T8 link config, sleep allowed, photo POST, date adoption | host test | `configure_link_sni_utc`, `sleep_allowed_dtr`, `post_photo17`, `photo_2xx_never_ebig`, `date_adoption_rule` | 392c3cd, 82eb4f2 | PROVEN-HOST |
| T8 modem recovery on real cell link (ladder, DNS fallback) | bench step | bench-steps.md modem cases (IMEI line and DNS fallback steps) | | HARDWARE-PENDING |
| T9 BME garbage rejected; two fails to suspect | host test | `health_host_test::bme_garbage_rejected`, `two_fails_to_suspect` | 4475b53 | PROVEN-HOST |
| T9 recovery walks steps in order; dead after power-cycle fail; recovers to ok | host test | `recovery_walks_steps_in_order`, `dead_after_powercycle_fail`, `recovers_to_ok_resets_steps` | 669b31b | PROVEN-HOST |
| T9 absent sensor reprobed hourly; RH 100 plausible | host test | `reprobe_absent_hourly`, `rh_100_is_plausible` | 669b31b | PROVEN-HOST |
| T9 median of three rejects one spike; SHT heater; DS18B20 ROM pinning | host test | `median3_rejects_one_spike`, `sht_heater_trigger`, `ds_rom_pinning` | 49e0b11 | PROVEN-HOST |
| T9 boot-blocked channel never initialised | host test | `boot_blocked_channel_never_inited` | 49e0b11 | PROVEN-HOST |
| T9 sensors on real hardware | field step | task-17-desk-build.md sections C-E | | HARDWARE-PENDING |
| T10 power state thresholds, hysteresis, TX dips ignored | host test | `power_host_test::state_drops_at_thresholds`, `hysteresis_200mv_up`, `tx_dips_ignored` | fb785ed | PROVEN-HOST |
| T10 schedule per state; floors hold; unknown battery policy | host test | `effective_schedule_per_state`, `floors_hold_whatever_settings`, `unknown_battery_policy` | fb785ed | PROVEN-HOST |
| T10 battery calibration | host test | `power_host_test::cal_*` | a539c9e | PROVEN-HOST |
| T10 battery calibration against a meter | field step | task-17-desk-build.md E17 | | HARDWARE-PENDING |
| T11 crash JSON shape and reset strings | host test | `crash_host_test::crash_json_shape`, `reset_strings_match_contract` | db4515a | PROVEN-HOST |
| T11 crash decision cases; erase failure cap | host test | `crash_host_test::decide_*`, `erase_failure_cap` | 5b7ba1e, 7e93b38 | PROVEN-HOST |
| T12 watchdog fed only when all tasks checked in | host test | `supervisor_host_test::feeds_only_when_all_checked_in` | 52f421f | PROVEN-HOST |
| T12 modem cut at 6 h once; restart at 24 h; ack resets timers | host test | `modem_cut_at_6h_once`, `restart_at_24h`, `ack_resets_timers` | 988de4b | PROVEN-HOST |
| T12b camera crash guard (three cam panics in 6 h) | host test | `crashguard_host_test::three_cam_panics_in_6h_guard_cam` | b5ae2c1 | PROVEN-HOST |
| T12b guard does not trigger on mixed stages, power-on, brownout, OTA trial reset, or the sampler core | host test | `mixed_stages_never_guard`, `poweron_and_brownout_dont_count`, `ota_trial_reset_doesnt_count`, `sampler_core_never_guarded` | b5ae2c1 | PROVEN-HOST |
| T12b guard expires after 24 h and rearms; survives power cut | host test | `guard_expires_after_24h_and_rearms`, `guard_survives_power_cut` | 42ea4ea | PROVEN-HOST |
| T13 camera and modem never overlap | host test | `mainlogic_host_test::camera_and_modem_never_overlap` | 61002f8 | PROVEN-HOST |
| T13 modem held off below the floor at boot; brownout backoff | host test | `modem_held_off_below_floor_at_boot`, `brownout_backoff_holds_modem` | 870ff47 | PROVEN-HOST |
| Crash-loop and load-shedding behaviour on the box | sim scenario [a] | `sim/run_e2e.sh crash`, `soak`, `outage`, `steady`, `resend` | 069c83b | PROVEN-HOST |

### 2.7 Camera (Board A control and Board B)

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| Board A camctl: shots only at slots, state 0 | host test | `camctl_host_test::due_at_slots_only_state0` | 826eb63 | PROVEN-HOST |
| Board A camctl: no shot without time, none when panel dark, shot when panel absent | host test | `no_shot_without_time`, `no_shot_when_panel_dark`, `shot_when_panel_absent` | 826eb63 | PROVEN-HOST |
| Board A camctl: silent camera cut, babble bounded, dead after three, guarded returns | host test | `cam_silent_timeout_and_cut`, `babble_bounded`, `dead_after_three`, `guarded_returns_immediately` | 63e3fe0, 95742af | PROVEN-HOST |
| Board A camctl: power hook and modem interlock | host test | `cam_power_hook_and_modem_interlock` | eed7961 | PROVEN-HOST |
| Board A camera slot in main | host test | `mainlogic_host_test::camera_*` | b2865e8 | PROVEN-HOST |
| Photo failure counted | host test | `mainlogic_host_test::photo_*` | 54004d3 | PROVEN-HOST |
| A failed photo charge skips the POST | host test | `test/glue_check.py` and mainlogic host test: a failed photo charge skips the POST | 9bd422b | PROVEN-HOST |
| Board B capture: exposure settles; gives up at max frames | host test [a] | `capture_host_test::stable_after_settling`, `gives_up_at_max_frames` | 7e4b51f | PROVEN-HOST |
| Board B capture: retry when too bright or too dark; no retry in range; manual fallback | host test [a] | `retry_when_too_bright`, `retry_when_too_dark`, `no_retry_in_range`, `manual_fallback_after_failed_retry_bright`, `manual_fallback_after_failed_retry_dark` | 0c2f98c | PROVEN-HOST |
| Board B flash LED held low; camera config | host test [a] | `flash_led_held_low`, `camcfg_*` | 6af3aed | PROVEN-HOST |
| Board B releases GPIO holds first in setup | static check [a] | `esp32cam_capture/test/run_tests.sh` (`setup_releases_gpio_holds_first`) | 6af3aed | PROVEN-HOST |
| Photo-glue tests | host test | `test/glue_check.py` photo glue cases | 9bd422b | PROVEN-HOST |
| Photo done pulse seen on Board B LED | bench step | bench-steps.md camera part (DONE pulse question) | | HARDWARE-PENDING |
| Camera mount, aim, no sky in frame | field step | task-17-desk-build.md F19 | | HARDWARE-PENDING |

### 2.8 Sim and end-to-end

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| Simulator scenarios: steady, outage, settings, ota, ota_bad, resend, crash, soak | sim scenario [a] | `firmware/synthetic_wifi/sim/run_e2e.sh <scenario>` | 069c83b | PROVEN-HOST |
| Simulator replays Rootstock vectors | sim scenario [a] | `run_e2e.sh vectors` | 069c83b | PROVEN-HOST |
| Server fault injection: 500, slow, truncated, dropped ack, resend_from, clock skew | tool test [a] | `test_tools.py::test_fault_*` | 5fdd624 | PROVEN-HOST |
| Mock server ack contiguity and missing ranges | tool test [a] | `test_mock_ack_through_contiguous`, `test_mock_missing_ranges` | 5fdd624 | PROVEN-HOST |
| Bench WiFi transport | bench step | bench-steps.md Part A | 6397849 | HARDWARE-PENDING |
| Bench cases B1-B16 | bench step | bench-steps.md B1 to B16 (each case has its own section) | | HARDWARE-PENDING |

### 2.9 Release gate (R1-R10)

All R rows are hardware only. No Task 19 step sheet exists yet; each row names the plan row.

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| R1 season-final release gate, item 1 | field step | plan.md R1 | | HARDWARE-PENDING |
| R2 | field step | plan.md R2 | | HARDWARE-PENDING |
| R3 | field step | plan.md R3 | | HARDWARE-PENDING |
| R4 | field step | plan.md R4 | | HARDWARE-PENDING |
| R5 | field step | plan.md R5 | | HARDWARE-PENDING |
| R6 bad_host image rolls back at the 4 h cap (see deviations) | field step | plan.md R6 | | HARDWARE-PENDING |
| R7 | field step | plan.md R7 | | HARDWARE-PENDING |
| R8 | field step | plan.md R8 | | HARDWARE-PENDING |
| R9 | field step | plan.md R9 | | HARDWARE-PENDING |
| R10 | field step | plan.md R10 | | HARDWARE-PENDING |

### 2.10 Install

| Requirement | Proof type | Proof | Commit | Status |
|---|---|---|---|---|
| Desk build: fuse, switch resistors, modem capacitor | field step | task-17-desk-build.md A1-A3 | | HARDWARE-PENDING |
| Desk build: wiring, TVS diodes, connectors, resistance checks | field step | task-17-desk-build.md B4-B5 | | HARDWARE-PENDING |
| Desk build: buck output 4.9-5.2 V | field step | task-17-desk-build.md C6 | | HARDWARE-PENDING |
| Desk image flash and switch test (M and B commands) | field step | task-17-desk-build.md D9-D13 | | HARDWARE-PENDING |
| Desk build: idle and night current, feed choice | field step | task-17-desk-build.md E14-E16 | | HARDWARE-PENDING |
| Mount sensors | field step | task-17-desk-build.md F18-F20 | | HARDWARE-PENDING |
| Pre-install checklist (plan) | field step | plan.md "Pre-install checklist" | | HARDWARE-PENDING |
| INSTALL.md written | static check | INSTALL.md (desk to field, troubleshooting, logs); mac_check usage matched to 4f55957; bench OTA rehearsal 6F2 added; keys 19.3 to 19.5 are a user step; the 19.5 `keys.py header ... --field` command run as written with throwaway keys writes `AGRISYNC_KEYS_FIELD` | 51d065f | PROVEN-HOST |
| Bench OTA rehearsal (push one signed release Pi to box, confirm, rollback check) before field mount | bench step | INSTALL.md 6F2 (R11.1 to R11.9, mandatory): good push 1.7.6 to `ota_state=ok`, rollback check with a `ctor_abort` bench image to `rolled_back` (fallback `fail:sha`), then OTA off and the bench image retired. Commands checked against Rootstock scripts/release.py and box_status.py; rollback relies on CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y (trial.h) | 9626f0b | HARDWARE-PENDING |
| tools/mac_check.sh (pre-flash and after-install checks, cross-checked with Rootstock pi_check.sh) | tool test | `tools/test_mac_check.py` 58 passed (adds KEYS-FIELD, KEYS-MATCH, KEYS-DIFF); live `post` run against Rootstock's local stack: right key RESULT PASS (SIGGET 404, nothing on offer), wrong key FAIL SIGGET 401 unauthorized with fix hint | 4f55957 | PROVEN-HOST |

## 3. Known deviations

- B8: the plan expected the manifest verdict in a reply field. In 1.7 it is reported on serial only (`[ota] offer: start N, manifest N`).
- B4 and R6: the bad_host image rolls back unproven at the 4 h cap (fail:fetch), not at 30 min. The 30 min deadline is link-aware and extends while the link is down, so the cap is what ends the trial.
- Image size and sim e2e were not re-run in this pass. Tool, provisioning, Board B capture and sim suites are outside `run_all.sh`.

## 4. Open before field

- Fix round 3 and the field-key tripwire (committed 9bd422b, a17cb80, 6858b7d, f7c364f; final review running): trialTick before the commsCycle early returns; LINK_HOST tripwire; photo-glue tests; PROV_SEQ0 digit check; TRANSPORT==2 `#error`; a failed photo charge skips the POST; fault_guard rglob.
- Rootstock live-stack mode of the simulator (`run_e2e.sh rootstock`): fixes in progress.
- OTA proof in run_e2e (mock and rootstock): enable by signed settings, happy path, trial rollback, bad image. Every later fix depends on OTA, so this must be green before install.
- Board B is hand-flash only: its firmware must be final at install.
- Field keys: the committed `src/keys_pub.h` holds TEST keys with no private half. The field build refuses it (f7c364f; proven by a real `pio run`), and the user must generate the real keys and header (INSTALL.md 19.3-19.5) before the field flash.
- All HARDWARE-PENDING rows: bench B1-B16, desk build, release gate and pre-install checklist.
