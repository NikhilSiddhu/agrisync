# AgriSync field box: install sheet for firmware 1.7

This is the one ordered sheet that takes the box from the desk to the field. Follow it top to bottom. Do not skip ahead.

The repo is public. This sheet holds no keys, no passwords, no tokens and no site coordinates. Keys are named by path only (`~/agrisync-keys/...`). When a step needs to compare a secret, it compares a fingerprint (a sha256), never the secret itself.

## Contents

1. [Safety rules](#1-safety-rules)
2. [How to read a step](#2-how-to-read-a-step)
3. [Task 0: season-end buffer dump (before any reflash)](#3-task-0-season-end-buffer-dump-before-any-reflash)
4. [Task 17: desk build](#4-task-17-desk-build)
5. [Task 18: bench test](#5-task-18-bench-test)
   - 5b. [What goes on the field unit](#5b-what-goes-on-the-field-unit)
6. [Task 19: provision, flash and prove the field box](#6-task-19-provision-flash-and-prove-the-field-box)
   - 6A. Real keys
   - 6B. A new device key and the CF Access token
   - 6C. The Pi side
   - 6D. Read PROV_SEQ0
   - 6E. The safe flash order (Board A, then Board B)
   - 6F. The release gate R1 to R10
   - 6F2. The bench OTA rehearsal (mandatory)
   - 6G. Retire the bench keys and the bench checkout
   - 6H. The pre-install checklist
7. [Field mount](#7-field-mount)
8. [First contact](#8-first-contact)
9. [Troubleshooting](#9-troubleshooting)
10. [Where the logs are](#10-where-the-logs-are)

## 1. Safety rules

Read these first. They apply to every step.

1. **Never send `C` or `c` to the box over serial.** It clears the buffer.
2. **Stop `agrisync-serial-bridge` on the Pi before you plug the box into the Pi.**
3. **Never reflash before the buffer is dumped and verified** (Task 0).
4. **Never pull power on the Pi that boots from an SD card.** Shut it down with `sudo shutdown -h now` and wait for the green light to stop.
5. **The box is never cabled again after install.** Field OTA is for emergencies only (section 6F, "Emergency fix").
6. **The HMAC secret is rotated at reflash.** The old `DEVICE_HMAC_SECRET` is in public git history. A 1.7 box must never accept it, and the Pi must reject it.
7. **Never print a secret to the terminal.** No `cat` of a key, no `echo $WIFI_PASSWORD`. Use fingerprints.
8. **No exact field coordinates** go in this file, in a commit, or in a chat.
9. **Do not use the bench keys or the bench worktree for the field build.** The real build uses only the real keys in `~/agrisync-keys/`.
10. If a step prints something you did not expect, stop. Do not improvise.

## 2. How to read a step

Every step has the same four parts.

- **Who:** `[USER]` is hardware, done by hand at the box. `[MAC]` is a command on the Mac. `[PI]` is a command on the Pi.
- **Command:** the exact command, in its own block, one command per block.
- **Success:** the exact line or banner you should see.
- **Rollback:** what to do if it fails.

For Tasks 0, 17 and 18 the full sheets already exist. This file gives the key commands and the success line, and points to the sheet. Read the sheet as you go.

| Task | Sheet |
|---|---|
| 0 | `~/Project/potato-plan-2026/01-firmware-1.7/steps/task-0-season-end-dump.md` |
| 17 | `~/Project/potato-plan-2026/01-firmware-1.7/steps/task-17-desk-build.md` |
| 18 | `~/Project/potato-plan-2026/01-firmware-1.7/steps/bench-steps.md` |
| 19 | No sheet. It is written in full below. |

**This file stands alone.** Every command you must run is written here. The sheets above are only for the long hardware parts (wiring, the pin map, the order of parts). Where this file points to a sheet, it names the file and the section heading.

**Expected output.** Under each step, "Success" gives the exact line to look for. If your screen shows something else, go to section 9 (Troubleshooting). Do not go on.

**The checker scripts.** Two scripts print one `PASS`, `FAIL`, `SKIP` or `INFO` line per check and end with `RESULT PASS` or `RESULT FAIL n_fail=<n>`. `tools/mac_check.sh` runs on the Mac and `tools/pi_check.sh` runs on the Pi (it lives in the Rootstock install, see its `PI_INSTALL.md`, "Final step: pi_check"). They never print a secret, only fingerprints (the first 16 hex characters of a sha256). Run the pair at two points:

1. Before the flash (section 6E, step 19.20a): `mac_check.sh pre`.
2. After the install (section 8, first contact): `mac_check.sh post`.

**The exchange between the two machines.** The Pi's state travels to the Mac as one line of text:

1. On the Pi: `cd "$APP" && bash tools/pi_check.sh --device "$D"`. It ends with a `PI_STATE ...` line, then `RESULT PASS`. Copy the whole `PI_STATE` line.
2. On the Mac: paste that line, in single quotes, after `--pi-state`:

```bash
bash ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/tools/mac_check.sh pre --key-file ~/.agrisync/provision/esp32-smoke-01.hex --device esp32-smoke-01 --fw 1.7.0 --seq0 <N> --keys-dir ~/agrisync-keys --pi-state '<the PI_STATE line>'
```

```bash
bash ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/tools/mac_check.sh post --key-file ~/.agrisync/provision/esp32-smoke-01.hex --device esp32-smoke-01 --fw 1.7.0 --pi http://<pi-lan-ip>:5000 --pi-state '<the PI_STATE line>'
```

`<N>` is your PROV_SEQ0 (19.17). `<pi-lan-ip>` is the Pi's address on your home network. **The Pi's address is `http://<pi-lan-ip>:5000`, with no `:5001` and no `/v1`.** (`:5001` and `/v1` exist only on the Mac's local test stack.) The same options can be set as environment variables (`DEVICE_ID`, `FIRMWARE_VERSION`, `PROV_SEQ0`, `AGRISYNC_KEYS_DIR`, `AGRISYNC_PI_STATE`, `AGRISYNC_PI`); run the script with `--help` to see the list. The script reads only the public `*.pub.pem` files in the keys folder. It never reads a private key.

The Mac script prints a `BOX_STATE` line (`BOX_STATE device=... fw=... seq0=... keyfp=... setfp=... k1fp=... k2fp=...`, with `-` for an unknown value). It compares it with the `PI_STATE` line for you. Compare them by eye as well: `DEV`, `KEYFP`, `SETFP` and `SEQ0` must be identical on both (`K1FP` and `K2FP` are held on the Mac only; the Pi shows `-`).

The checks you will see:

| ID | PASS means |
|---|---|
| `DEV` | the device id is well formed and the same as the Pi's |
| `KEYFP` | the key file is 64 hex characters (prints the fingerprint) and equals the Pi's |
| `SETFP`, `K1FP`, `K2FP` | fingerprints of the settings key and the two release keys, from `src/keys_pub.h` |
| `SEQ0` | PROV_SEQ0 is a whole number and equals the Pi's `next_seq` |
| `KEYS-FIELD` | `keys_pub.h` is marked as field keys and holds no known test key |
| `KEYS-DIFF` | release K1 and K2 are different keys |
| `KEYS-MATCH` | `keys_pub.h` equals the `*.pub.pem` files in the keys folder (SKIP if you gave no `--keys-dir`) |
| `LAST` (post only) | the box contacted the Pi recently |
| `OTA` (post only) | `ota_enabled=0` on the Pi |
| `PIHEALTH` (post only) | the Pi's `/health` gives 200 |
| `PIDB` (post only) | the Pi's `/health/db` gives 200 |
| `SIGGET` (post only) | a signed GET of `/api/v1/firmware/manifest` is accepted: 200, or 404 (nothing on offer, which is a PASS because the signature was good). A `401` is a FAIL: `clock_skew` means this Mac's clock is off, `unauthorized` means the key differs from the Pi's |

There are more lines (for example `BENCH`, `KEYBANNER`, `PISTATE`, `PIFW`); each says what is wrong and how to fix it.

**Success is the last line `RESULT PASS`** (the script exits 0). If any line is `FAIL`, or any value differs between the two machines, STOP. Do not flash and do not install.

The source of truth for the gate rows and the checklist is `~/Project/potato-plan-2026/01-firmware-1.7/plan.md` (Task 19, "Season-final release gate", "Pre-install checklist").

## 3. Task 0: season-end buffer dump (before any reflash)

Sheet: `~/Project/potato-plan-2026/01-firmware-1.7/steps/task-0-season-end-dump.md`. About 30 minutes. Nothing in it deletes anything.

**Do not go to Task 17 until the dump is verified.** The first flash in Task 18 wipes the buffer.

**0.1 [PI] Stop the serial bridge.**

```bash
sudo systemctl stop agrisync-serial-bridge
```

- Success: the next command prints `inactive`.
- Rollback: if it is not `inactive`, do not plug the box in. Run it again.

```bash
systemctl is-active agrisync-serial-bridge
```

**0.2 [USER] Plug Board A (the ESP32 dev board, not the camera) into the Pi by USB.** The battery can stay off. Find the port:

```bash
ls /dev/ttyUSB* /dev/ttyACM* 2>/dev/null
```

- Success: one port, usually `/dev/ttyUSB0`.
- Rollback: no port means a bad cable. Try another cable. Do not open a serial terminal to the box.

**0.3 [PI] Dump the buffer.** It sends one `D` and waits up to 7 minutes of quiet. Leave it alone.

```bash
cd ~/agrisync && .venv/bin/python -m scripts.dump_buffer --port /dev/ttyUSB0
```

- Success: a `.jsonl` file in `data/dumps/`. Its first line has `"expected"` and `"received"`, and they are equal.
- Rollback: if they differ, or it says the dump never ended, run this step again. Do not unplug the box until they match.

**0.4 [MAC] Copy the dump off the Pi.**

```bash
mkdir -p ~/Project/agrisync-backups/dumps
```

```bash
scp '<user>@<pi>:agrisync/data/dumps/*' ~/Project/agrisync-backups/dumps/
```

- Success: the same file names are on the Mac.
- Rollback: copy again. Do not go on without an off-Pi copy.

**0.5 [PI] Dry-run the recovery.** It writes nothing.

```bash
cd ~/agrisync && .venv/bin/python -m scripts.recover_buffer data/dumps/<the .jsonl file>
```

- Success: a summary that says how each line would be placed. Have it checked before any `--write` run.
- Rollback: nothing was written. Fix the input and run again.

**0.6 [USER] Unplug Board A from the Pi.** Leave the serial bridge stopped.

**0.7 [USER] Copy the camera SD card.** Power the box off. Take the microSD out of Board B. Put it in a card reader on the Mac.

```bash
mkdir -p ~/Project/camera-sd-2026-11 && cp -R "/Volumes/<card name>/canopy" ~/Project/camera-sd-2026-11/
```

- Success: the file count in `~/Project/camera-sd-2026-11/canopy` matches the card.
- Rollback: copy again. Eject the card only after the count matches, then put it back in Board B.

**0.8 [USER] Write down three hardware facts:** the modem board name and whether PWRKEY, DTR and RST are broken out; the buck converter marking; whether the charge controller load output is in 24-hour mode (it must not be dusk-to-dawn).

**Task 0 is done when:** expected equals received, a copy is on the Mac, the dry-run summary is checked, the SD photos are copied and the three facts are written down.

## 4. Task 17: desk build

Sheet: `~/Project/potato-plan-2026/01-firmware-1.7/steps/task-17-desk-build.md`. About one day. It covers the fuse, the switches, the pin map, the power-on checks, the measurements and the mount.

Do the parts in this order: A (fuse and switches), B (everything else), C (power-on checks), D (flash the desk image), E (measurements), F (mount prep). All of these are `[USER]` steps at the bench, with one exception, the desk flash in part D, which is `[MAC]`.

**17.1 [USER] Parts A to C, by the sheet.** These are hardware steps. Read `task-17-desk-build.md` at these headings: "You need" (parts and the pin map), "A. Fuse and switches", "B. Everything else" (wiring), "C. Power-on checks". Fit the fuse last. Check the switches and the power-on readings as the sheet says.

- Success: the sheet's power-on checks (its steps 7 and 8) read as listed. The sheet gives the expected voltages.
- Rollback: if a reading is wrong, disconnect the battery. Fix the wiring. Do not flash.

**17.2 [MAC] Build and flash the desk image.** Only Board A is connected, by USB, to the Mac (not the Pi).

The sheet's step 9 leaves out two required variables. Set them first, or the build refuses.

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi
```

```bash
export PROV_SEQ0=1 CELL_APN=jionet
```

Use the APN of the SIM in the box (`jionet` for Jio, `airtelgprs.com` for Airtel). `PROV_SEQ0=1` is right here because this is a desk image. The real value comes in 6D.

```bash
pio run -e esp32dev -t upload
```

- Success: the build ends with `SUCCESS`. The banner line reads `build_env.py: esp32dev FIRMWARE_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01`.
- Rollback: paste the last 20 lines. Do not go on. Nothing is lost, because Task 18 and Task 19 erase everything.

**17.3 [USER] Switch tests over serial.** Open `pio device monitor -b 115200`. Send `?` and read the status. Send `M` (the modem power changes state; send it again to flip back). Send `B` (Board B powers; send it again to flip back). Close the monitor with `Ctrl-C`. **Never send `C` or `c`.**

- Success: `?` prints a status line with `fw` 1.7.x, and each switch changes state and back.
- Rollback: if a switch does nothing, check the pin map in the sheet. Do not edit the firmware at the desk.

**17.4 [USER] Part E measurements** (heading "E. Measurements" in the sheet; the mount is "F. Mount"). Record each number: night current, battery and panel against the multimeter, calibration. The night current feeds the 3-day fog estimate in the checklist (6H).

**Task 17 is done when** every number is recorded and the box passes the switch tests.

## 5. Task 18: bench test

Sheet: `~/Project/potato-plan-2026/01-firmware-1.7/steps/bench-steps.md`. About four to five days. It covers B1 to B16, over WiFi (Part A) and over the box's own modem (Part B). Part C is the real Rootstock run, and it is covered by Task 19's gate (6F).

The bench uses its own throwaway checkout and keys, so the real branch stays clean.

**Sheet sections for the long parts.** In `bench-steps.md`: "Part S: set up" (S1 to S9), "Part A: over WiFi" (A0 and the cases B1 to B16 in the order the sheet lists them), "Part B: over the box's own modem and SIM" (B-S, then the cellular cases), "Clean-up after the bench". The cases are long hardware procedures. Do them from the sheet. Every case ends with a "Paste me" line. With no Claude, just write the results in `bench-results.md`.

**18.1 [MAC] Make the bench checkout (S1).**

```bash
git -C ~/Project/worktrees/firmware-1-7 worktree add --detach ~/Project/worktrees/bench-1-7 firmware-1.7
```

- Success: `HEAD is now at <sha>`.
- Rollback: if the folder exists, `git -C ~/Project/worktrees/firmware-1-7 worktree remove --force ~/Project/worktrees/bench-1-7`, then repeat.

**18.2 [MAC] Make the Python environment (S2).**

```bash
python3 -m venv ~/agrisync-bench-venv
```

```bash
cd ~/Project/worktrees/bench-1-7/firmware/synthetic_wifi && ~/agrisync-bench-venv/bin/pip install -r tools/requirements.txt
```

- Success: pip ends with `Successfully installed ...`.
- Rollback: delete `~/agrisync-bench-venv` and redo.

In every new Terminal window for Task 18, first run:

```bash
cd ~/Project/worktrees/bench-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
```

**18.3 [MAC] Make the throwaway bench keys (S3).** These are never used in the field.

```bash
mkdir -m 700 ~/agrisync-bench-keys ~/agrisync-bench-dist ~/agrisync-bench-dist-cell
```

```bash
python -I tools/keys.py gen --out ~/agrisync-bench-keys --settings
```

```bash
python -I tools/keys.py header --k1 ~/agrisync-bench-keys/release_k1.pem --k2 ~/agrisync-bench-keys/release_k2.pem --settings-pub ~/agrisync-bench-keys/settings_pub.pem --out src/keys_pub.h --banner "// BENCH KEYS - regenerate from the real release keys at Task 19"
```

```bash
python -I tools/provision.py newkey ~/agrisync-bench-keys/bench.hex
```

- Success: the files `release_k1.pem`, `release_k2.pem`, `settings_priv.pem`, `settings_pub.pem` and `bench.hex` exist in `~/agrisync-bench-keys`. `src/keys_pub.h` in the bench checkout starts with `// BENCH KEYS`.
- Rollback: `rm -rf ~/agrisync-bench-keys`, then redo. This touches only the bench checkout, never `~/agrisync-keys`.

**18.4 [USER+MAC] Flash Board B for the bench (S4).** Board B has no USB port. It is flashed through an FTDI programmer. Battery disconnected. Wiring, in short (the sheet's S4 steps 6 to 8 have the full text): FTDI jumper at 5 V; FTDI 5V to Board B 5V; GND to GND; FTDI TX to U0R and RX to U0T (they cross over); a jumper from IO0 to GND.

```bash
cd ~/Project/worktrees/bench-1-7/firmware/esp32cam_capture && pio run -t upload
```

- Success: the output ends with `SUCCESS`. Then remove the IO0 jumper, press RST, unplug the FTDI and put Board B back on Board A's lead.
- Rollback: if it fails, the IO0 jumper is off, the FTDI is not on 5 V, or TX and RX are not crossed. Fix and run again. A failed upload leaves Board B blank, which is safe to re-flash.

**18.5 [MAC] Build settings for this Terminal (S5).** The WiFi password is read without echo and is not saved in the shell history. If the WiFi name has a space or a quote mark, use a different network.

```bash
read -r "WIFI_SSID?WiFi name: "; export WIFI_SSID
```

```bash
read -rs "WIFI_PASSWORD?WiFi password: "; echo; export WIFI_PASSWORD
```

```bash
export PI_HOST=$(ipconfig getifaddr en0):8717; echo $PI_HOST
```

- Success: it prints an address like `192.168.1.23:8717`. If it prints only `:8717`, use `en1` in place of `en0`.
- Rollback: if the Mac's address changes during Part A, rebuild the images.

```bash
export PROV_SEQ0=1 CELL_APN=jionet DEVICE_ID=esp32-smoke-01
```

Use `CELL_APN=airtelgprs.com` for an Airtel SIM. `PROV_SEQ0=1` is right on the bench only. The field value comes in 6D.

**18.6 [USER+MAC] First flash of Board A, WiFi bench image (S6).** Only after Task 0 is verified. Connect only Board A by USB.

```bash
ls /dev/cu.usbserial* /dev/cu.SLAB* /dev/cu.wchusb* 2>/dev/null
```

```bash
python -m esptool --chip esp32 --port <PORT> erase_flash
```

```bash
FW_VERSION=1.7.0 pio run -e bench_wifi
```

```bash
AGRISYNC_HKEY_FILE=~/agrisync-bench-keys/bench.hex python -I tools/provision.py build --env bench_wifi
```

Run the `write_flash` command it prints, exactly as printed. Then:

```bash
python -I tools/provision.py check <IMAGE>
```

```bash
python -I tools/provision.py clean <IMAGE>
```

```bash
FW_VERSION=1.7.0 pio run -e bench_wifi -t upload
```

- Success: `Chip erase completed successfully`; the build banner reads `build_env.py: bench_wifi FIRMWARE_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01` with a `***` BENCH note (expected on the bench); `check` reports the key; the upload ends with `SUCCESS`.
- Rollback: if `check` fails, erase and redo from the `erase_flash`. This order (key image first, then the app) is explained in 6E.

**18.7 [MAC] Start the mock server (S7; Terminal 1; leave it running all of Part A).**

```bash
python -I tools/mock_server.py --host 0.0.0.0 --device esp32-smoke-01=$(cat ~/agrisync-bench-keys/bench.hex) --settings-key ~/agrisync-bench-keys/settings_priv.pem --release-key ~/agrisync-bench-keys/release_k1.pem --dist ~/agrisync-bench-dist --log
```

If macOS asks whether python may accept incoming connections, click Allow.

- Success: it prints a listening line, and later one line per request from the box.
- Rollback: `Ctrl-C` and run it again.

**18.8 [MAC] The state helper (S8).** The script text is in `bench-steps.md`, section "S8. The state helper", step 17. Save it to `~/agrisync-bench-state.py` as that section shows, then run:

```bash
python3 -I ~/agrisync-bench-state.py
```

- Success: a first line `fault ... | release ... | settings_seq ... | photos ...`. Device lines appear once the box has posted.
- Rollback: if it cannot connect, the mock server is not running (18.7).

**18.9 [MAC] Watch the box (S9).**

```bash
pio device monitor -b 115200 -f time
```

Send `?` and read the status line. **Never send `C` or `c`.** Before any upload or `esptool` command, close the monitor with `Ctrl-C`.

- Success: within about 2 minutes the mock server shows `POST /api/v1/sensors/readings/batch`.
- Rollback: if nothing posts, check the WiFi name and password and the Mac address (18.5), then rebuild and re-flash.

**18.10 [MAC] Build and sign the test images.** Do it once, before B1. The sheet's section "Building the test images" (steps 22 to 27) lists seven images (1.7.1 to 1.7.7). Each pair is a build and then a sign. For 1.7.1:

```bash
FW_VERSION=1.7.1 pio run -e bench_wifi
```

```bash
python -I tools/sign_release.py .pio/build/bench_wifi/firmware.bin --version 1.7.1 --min 1.7.0 --seq 1 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist --no-env-check
```

- Success: `signed 1.7.1: ... bytes, seq 1, expires ...` and a `WARNING: --no-env-check` line. The warning is expected for bench images only.
- Rollback: build and sign each image straight away, because the next build overwrites `firmware.bin`. Never use `--no-env-check` in Task 19.

**18.11 [USER] Run B1 to B16.** From the sheet, section by section. Record each in `bench-results.md`. For B1 (good update, in the OTA window), the monitor prints in order:

- `[ota] 1.7.1 offered, ... bytes: downloading between readings`
- `[ota] 1.7.1 checked and installed: rebooting into it on trial`
- `[boot] esp32-smoke-01 fw 1.7.1 ...`
- `[trial] passed: image marked valid` within 30 minutes of the reboot.

The state check then shows `"ota_state": "ok:1.7.1"`. Every other case has its pass line in its own section. B4 needs 1 to 2 days and a start at 09:00 to 09:30. B16 needs the SIM taken out first.

- Success: every case matches its sheet pass line.
- Rollback: a failure goes through debugging, a fix with a new host test, then re-run from the case that failed.

**18.12 [MAC] Clean up (steps 93 to 95).**

```bash
rm -rf ~/agrisync-bench-dist ~/agrisync-bench-dist-cell
```

These hold the WiFi password. Remove the `bench-mock` public hostname from the Cloudflare tunnel. Keep `~/agrisync-bench-keys` and the bench checkout until 6G.

**Task 18 is done when** B1 to B16 all pass and are recorded.

## 5b. What goes on the field unit

The field unit is two boards plus one key image. This section is the whole list. Section 6E runs it in the safe order. **Do not run the uploads here before 6E has done the erase and the key image.**

| Part | Project folder | Env | Goes on by |
|---|---|---|---|
| Board A (sensor node, cellular) | `~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi` | `esp32dev` | USB to the Mac |
| Board B (ESP32-CAM) | `~/Project/worktrees/firmware-1-7/firmware/esp32cam_capture` | `esp32cam`, partitions `huge_app.csv` | FTDI programmer |
| The NVS key image (device key, CF token) | `.../firmware/synthetic_wifi/tools/provision.py` | `--env esp32dev` | `write_flash` from the command it prints |

**Board A.**

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi
```

```bash
pio run -e esp32dev
```

```bash
pio run -e esp32dev -t upload
```

- Success: the banner reads `build_env.py: esp32dev FIRMWARE_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01` with no `***`, and the build ends with `SUCCESS`. The image is at most 1,179,648 bytes.
- Rollback: a `***` is a bench build. See section 9.

**Board B.** Set it up with the FTDI as in 18.4 (5 V, TX and RX crossed, IO0 to GND, battery off).

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/esp32cam_capture
```

```bash
pio run -e esp32cam
```

```bash
pio run -e esp32cam -t upload
```

- Success: the build ends with `SUCCESS` and shows about `513299 of 3145728 bytes (16.3%)` of flash used (this was checked at the branch head; a few bytes either way is normal, a big jump is not). The partition table is `huge_app.csv`. After the upload, remove the IO0 jumper and press RST.
- Rollback: the upload fails when IO0 is not grounded, the FTDI is not on 5 V, or TX and RX are not crossed. Board B holds no secrets and no queue, so it can be re-flashed at any time.

**The NVS key image (made by `tools/provision.py`, only in the order in 6E).**

```bash
AGRISYNC_HKEY_FILE=~/.agrisync/provision/esp32-smoke-01.hex AGRISYNC_CF_FILE=~/.agrisync/provision/cf-access.txt python -I tools/provision.py build --env esp32dev
```

- Success: it prints a `write_flash` command and a WARNING that it wipes the whole nvs partition (correct for a first provisioning). It prints no key.
- Rollback: it writes only a temporary image. Nothing has touched the box yet.

## 6. Task 19: provision, flash and prove the field box

This task has no separate sheet. It is written in full here.

Why it is strict: there is no spare ESP32. Board A runs the whole season on the image that passes R1 to R10 on this exact box. Nothing goes on the pole that has not passed.

Constants used below:

- Device ID: `esp32-smoke-01` (the 1.6 field box ID and the build default). Keep it, so the data stays continuous.
- Field build env: `esp32dev` (cellular). Board A project folder: `~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi`. Board B project folder: `~/Project/worktrees/firmware-1-7/firmware/esp32cam_capture`.
- Slot size is 0x140000 (1,310,720 bytes). The image must be at most 90% of it (1,179,648 bytes).

### 6A. Real keys

These make the release keys and the settings key. The private keys stay in `~/agrisync-keys/`. Only the public keys go into the repo.

**19.1 [MAC] Open a clean shell for the field work.** Use a fresh Terminal window. Do not reuse a bench window.

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
```

The bench venv is only the Python environment here. It holds the tools' requirements. It holds no keys.

**19.2 [MAC] Check the key folder does not exist yet.**

```bash
ls -d ~/agrisync-keys 2>&1
```

- Success: `No such file or directory`.
- Rollback: if it exists, STOP. Do not overwrite it. Someone made keys already. Check that they match the header in 19.4 with `keys.py check` before using them.

**Steps 19.3 to 19.5 are yours alone.** You type them yourself, in your own Terminal. No AI assistant creates, reads or pastes a private key, now or later. If a chatbot is helping you, never give it the contents of anything in `~/agrisync-keys/`.

**19.3 [USER] Generate the keys.**

```bash
python tools/keys.py gen --out ~/agrisync-keys --settings
```

- Success: it writes `release_k1.pem`, `release_k2.pem`, `settings_priv.pem` and `settings_pub.pem` under `~/agrisync-keys/`, and also the public files `release_k1.pub.pem` and `release_k2.pub.pem`. It refuses if K1 equals K2.
- Rollback: if it fails midway, check the folder has no partial set. Move nothing out of it by hand. Remove the empty or partial folder and run it again.

**19.4 [USER] Back up `~/agrisync-keys/` offline now** (an encrypted drive that is not the Mac). The private keys exist nowhere else. Without them there is no emergency OTA.

**19.5 [USER] Write the public header, marked as FIELD keys.**

```bash
python tools/keys.py header --k1 ~/agrisync-keys/release_k1.pem --k2 ~/agrisync-keys/release_k2.pem --settings-pub ~/agrisync-keys/settings_pub.pem --field --out src/keys_pub.h --banner "// RELEASE KEYS: field season 2026-27"
```

<!-- verify flag after tripwire commit -->

- Success: `src/keys_pub.h` starts with the RELEASE banner, not the TEST KEYS banner, and contains the line `#define AGRISYNC_KEYS_FIELD 1`.
- Rollback: `git checkout -- src/keys_pub.h` restores the committed header. Then re-run.

**Before every field build, in the field shell, set the keys folder:**

```bash
export AGRISYNC_KEYS_DIR=~/agrisync-keys
```

The `esp32dev` build refuses to run if the header lacks the FIELD marker, holds a TEST key, or does not match the public keys in that folder. A refusal is the safety working: fix the header (19.5), never the check. Add this export to the field shell (19.20) and to every new Terminal you use for a field build.

**19.6 [MAC] Check the header matches the private keys, three times.**

```bash
python tools/keys.py check --pem ~/agrisync-keys/release_k1.pem --header src/keys_pub.h --name RELEASE_PUB_K1
```

```bash
python tools/keys.py check --pem ~/agrisync-keys/release_k2.pem --header src/keys_pub.h --name RELEASE_PUB_K2
```

```bash
python tools/keys.py check --pem ~/agrisync-keys/settings_priv.pem --header src/keys_pub.h --name SETTINGS_PUB
```

- Success: each prints `MATCH` and exits 0.
- Rollback: if any one does not match, STOP. Redo 19.5. A mismatch means the box could never be given settings or OTA.

**19.7 [MAC] Commit only the public header.**

```bash
git add src/keys_pub.h
```

```bash
git status --short
```

- Success: `src/keys_pub.h` is the only staged path. The `git status` output may also list other modified files that are not yours. Leave them. Do not use `git add -A`.
- Rollback: `git restore --staged src/keys_pub.h` if the wrong file was staged.

```bash
git commit -m "keys: RELEASE public keys for the 2026-27 field season"
```

### 6B. A new device key and the CF Access token

This rotates the burned HMAC secret. The old one is in public git history. A 1.7 box must never accept it.

**19.8 [MAC] Make a new device key.** Put it under `~/.agrisync/provision/`, which is outside git.

```bash
mkdir -p ~/.agrisync/provision
```

```bash
python tools/provision.py newkey ~/.agrisync/provision/esp32-smoke-01.hex
```

- Success: it writes a bare 64-hex key file with mode 0600 and prints no key. It refuses to overwrite a file and refuses any path inside git.
- Rollback: if the file exists, STOP and ask. Do not overwrite a key that a box may already hold.

**19.9 [MAC] Record the key's fingerprint, not the key.**

```bash
python3 -c "import hashlib,sys;print(hashlib.sha256(open(sys.argv[1]).read().strip().encode()).hexdigest())" ~/.agrisync/provision/esp32-smoke-01.hex
```

- Success: a 64-character hex hash. Note it for 6C.
- Rollback: if it fails, the file is not a plain key file. Make a new one with 19.8 under a new name.

**19.10 [MAC] Put the CF Access token in a file.** The box sends the token only over HTTPS. Create the file from your password manager. Do not paste it into chat. Do not type it on a command line.

```bash
umask 077 && nano ~/.agrisync/provision/cf-access.txt
```

The file format is the one `tools/provision.py` reads from `AGRISYNC_CF_FILE`. Run `python tools/provision.py --help` and `python tools/provision.py build --help` to see it. The file is optional if the endpoint does not sit behind CF Access.

- Success: `ls -l ~/.agrisync/provision/` shows mode `-rw-------` on both files.
- Rollback: delete the file and make it again.

### 6C. The Pi side

The Pi must know the new device key, the settings public/private pair, and the device record before the box posts. Do this before flashing.

Set the shell on the Pi. Do it again in every new SSH session.

**19.11 [PI] Set the variables.**

```bash
export D=esp32-smoke-01 APP=$(systemctl cat agrisync-api | sed -n 's/^WorkingDirectory=//p') && export PY=$APP/.venv/bin/python && echo "$APP"
```

- Success: it prints the app folder. The folder has a `.env` (check with `ls "$APP/.env"`; never open it).
- Rollback: if `APP` is empty, STOP and ask. PI_INSTALL.md section 2 explains the variables. The venv path may differ (`.venv` or `.venv-new`).

**19.12 [PI] Stop and think: is a bench entry on the Pi?** If bench Part C ran, the Pi may hold a bench device key for `esp32-smoke-01` in `device-keys.json` and a bench `settings-key.pem`. Look without printing secrets.

```bash
ls -l ~/agrisync-secrets/
```

```bash
$PY -c "import json,os;d=json.load(open(os.path.expanduser('~/agrisync-secrets/device-keys.json')));print(sorted(d))"
```

- Success: you know which device IDs have entries. If `esp32-smoke-01` is absent, the merge in 19.15 is simple. If present, go to the fingerprint rule in 19.14.
- Rollback: read-only, nothing to undo. If `device-keys.json` does not exist, that is also fine.

**19.13 [MAC] Wrap the new key into a fragment, without printing it.**

```bash
python3 -c "import json,os,sys; k=open(sys.argv[1]).read().strip(); assert len(k)==64; int(k,16); fd=os.open(sys.argv[3],os.O_WRONLY|os.O_CREAT|os.O_EXCL,0o600); os.write(fd,json.dumps({sys.argv[2]:{'epoch':1,'key_hex':k}}).encode())" ~/.agrisync/provision/esp32-smoke-01.hex esp32-smoke-01 ~/.agrisync/provision/device-keys.new
```

- Success: no output. The new file has mode `-rw-------`.
- Rollback: `FileExistsError` means a fragment is already there. Look at it. Do not overwrite.

**19.14 [BOTH] The bench-entry fingerprint rule.** Only run this if 19.12 showed an entry for `esp32-smoke-01`, or if `settings-key.pem` already exists on the Pi.

The rule: replace an entry only if its sha256 matches the bench file. Otherwise STOP.

On the Mac, fingerprint the bench device key and the bench settings key. Only the hash is printed.

```bash
python3 -c "import hashlib,sys;print(hashlib.sha256(open(sys.argv[1]).read().strip().encode()).hexdigest())" ~/agrisync-bench-keys/bench.hex
```

```bash
shasum -a 256 ~/agrisync-bench-keys/<the bench settings private key file>
```

On the Pi, fingerprint what is installed.

```bash
$PY -c "import hashlib,json,os;d=json.load(open(os.path.expanduser('~/agrisync-secrets/device-keys.json')));print(hashlib.sha256(d['esp32-smoke-01']['key_hex'].encode()).hexdigest())"
```

```bash
sha256sum ~/agrisync-secrets/settings-key.pem
```

- Success: the Mac and Pi hashes are identical for each pair. Then the Pi holds the bench copy, and it is safe to replace it.
- Rollback: if either pair differs, STOP. The Pi holds something that is not the bench key. It might be the live key of a real box. Do not replace it. Ask.

**19.15 [PI] Back up what is there, then put the new entries in.** The PI_INSTALL merge refuses to replace an entry. After the fingerprint rule passes, use a replace-merge instead. First copy the fragment and the settings key to the Pi under new names.

```bash
cp -p ~/agrisync-secrets/device-keys.json ~/agrisync-secrets/device-keys.json.pre-1.7.bak 2>/dev/null; ls -l ~/agrisync-secrets/
```

On the Mac:

```bash
scp ~/.agrisync/provision/device-keys.new <user>@<pi>:agrisync-secrets/device-keys.new
```

```bash
scp ~/agrisync-keys/settings_priv.pem <user>@<pi>:agrisync-secrets/settings-key.pem.new
```

On the Pi, replace the device entry and the settings key. This only runs once 19.14 has passed (or there was nothing to compare).

```bash
cd ~/agrisync-secrets && python3 - <<'PY'
import json, os
new = json.load(open("device-keys.new"))
try:
    cur = json.load(open("device-keys.json"))
except FileNotFoundError:
    cur = {}
cur.update(new)
fd = os.open("device-keys.tmp", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
os.write(fd, json.dumps(cur).encode()); os.close(fd)
os.replace("device-keys.tmp", "device-keys.json")
print({k: (v["epoch"], len(v["key_hex"])) for k, v in cur.items()})
PY
```

```bash
cd ~/agrisync-secrets && mv settings-key.pem.new settings-key.pem && chmod 600 device-keys.json settings-key.pem && rm -f device-keys.new && ls -l
```

- Success: the printed dict shows `(1, 64)` for `esp32-smoke-01`. Both files are `-rw-------`. No `.new` file is left.
- Rollback: restore from the backup: `cp -p device-keys.json.pre-1.7.bak device-keys.json`. If `settings-key.pem` was replaced and you need the old one back, the old one is the bench key, which you still hold in `~/agrisync-bench-keys/`.

**19.16 [PI] Verify the fingerprints now match the real keys.** On the Mac, fingerprint `~/agrisync-keys/settings_priv.pem` and the new device key. On the Pi, fingerprint the installed ones with the commands from 19.14.

- Success: they match.
- Rollback: if not, redo 19.15.

### 6D. Read PROV_SEQ0

PROV_SEQ0 is the Pi's `next_seq` for the device. It is the first seq the box will send. The Pi's `seq_base` is PROV_SEQ0 minus 1. Never use `ack_through + 1`: a seq stored or lost above `ack_through` would be reused.

**19.17 [PI] Let the old box drain, then read `next_seq`.** The old box is at the desk, so it is no longer posting. If the Pi still shows `q_unacked` above 0, that is old data the box never sent. It was dumped in Task 0. Read `box_status` once.

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

- Success: a line `next_seq (PROV_SEQ0): N`. Write N down as `PROV_SEQ0`. If it says `no such device`, then `PROV_SEQ0 = 1`.
- Rollback: read-only, nothing to undo.

**19.18 [PI] Write the device record.** Look first.

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.devices.findOne({_id: "'"$D"'"}))'
```

- If it prints `null`, the next command creates the record.
- If it shows the legacy protocol, the box is at the desk and not in the field, so go on. The next step flips it, and the Pi then refuses the old shared secret. That is the intent.
- If it shows `protocol: "1.7"` from the bench, go on. The next step moves `seq_base`.

Replace `N` with your PROV_SEQ0 in the command below.

```bash
docker exec mongo mongosh --quiet agrisync --eval 'const D = "'"$D"'", PROV_SEQ0 = N; printjson(db.devices.updateOne({ _id: D }, { $set: { protocol: "1.7", key_id: "e1", key_epoch: 1, status: "active", seq_base: PROV_SEQ0 - 1 } }, { upsert: true })); printjson(db.devices.findOne({ _id: D }));'
```

- Success: `acknowledged: true`, `protocol: '1.7'`, `status: 'active'`, `key_epoch: 1`, and `seq_base` equal to PROV_SEQ0 minus 1.
- Rollback: undo with `db.devices.updateOne({_id: D}, {$set: {protocol: "<the old value you wrote down>"}, $unset: {key_id: "", key_epoch: "", seq_base: ""}})`. A wrong `seq_base` shows up later as a stuck `ack_through` or a permanent `missing` range. Fix it with the same command.

**19.19 [PI] Season setting: OTA off, both switches.** In `$APP/.env` the global line must be `OTA_ENABLED=0` (the offer side reads a missing line as 0, the settings side reads it as 1, so write it explicitly). Edit it by hand with `nano "$APP/.env"`. Do not print the file. Then the per-device switch:

```bash
cd "$APP" && $PY -m scripts.settings --device $D set ota_enabled=0 --why provision
```

Restart the API so the `.env` change is read:

```bash
sudo systemctl restart agrisync-api
```

- Success: `set` prints `esp32-smoke-01: ota_enabled=0; a new signed seq goes out on the next reply`.
- Rollback: `scripts.settings --device $D show` prints the state. If `.env` was wrong, edit it back. Restart.

**Hold R5, R6, R7, R10:** these rows need OTA turned on to test. They use the per-device switch and the global switch as the emergency procedure says. See 6F.

### 6E. The safe flash order (Board A, then Board B)

**Why the order matters.** If the app goes on before the key image is written, the keyless first boot hands out seqs from PROV_SEQ0 into the queue file system. Writing the key image later wipes `seq_hi`. The box then issues the same seqs twice, and the Pi sees duplicates. So the key image goes in before the app boots, always.

The four steps are, in order:

1. `erase_flash`.
2. `pio run -e esp32dev` (build only).
3. `provision.py build`, then `write_flash`, then `check`, then `clean`.
4. `pio run -e esp32dev -t upload`.

**19.20a [MAC] Pre-flash check with `tools/mac_check.sh pre`.** Do this after 19.19 and before 19.20. Run it in the field shell. First run `pi_check.sh` on the Pi (section 2) and copy its `PI_STATE` line.

```bash
bash ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/tools/mac_check.sh pre --key-file ~/.agrisync/provision/esp32-smoke-01.hex --device esp32-smoke-01 --fw 1.7.0 --seq0 <N> --keys-dir ~/agrisync-keys --pi-state '<the PI_STATE line>'
```

- Success: the last line is `RESULT PASS`. `DEV`, `KEYFP`, `SETFP` and `SEQ0` are `PASS` and equal the Pi's values, and `KEYS-FIELD`, `KEYS-DIFF` and `KEYS-MATCH` are `PASS`. The `BOX_STATE` line matches the `PI_STATE` line.
- Rollback: any `FAIL` or any mismatch is a STOP. Fix the cause (keys: 6A and 6B; seq: 6D; Pi entries: 6C) and run both scripts again. Do not flash.

**19.20 [MAC] Open a fresh Terminal and clear the bench variables.** This is the field shell. The bench shell would leak bench settings into a field build.

```bash
unset BENCH_FAULT BENCH_CELL_HOST WIFI_SSID WIFI_PASSWORD PI_HOST
```

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
```

```bash
export PROV_SEQ0=N CELL_APN=jionet FW_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01 AGRISYNC_KEYS_DIR=~/agrisync-keys
```

Use your real PROV_SEQ0 from 19.17 for `N`, and the APN of the season SIM. `AGRISYNC_KEYS_DIR` is the field-key check from 19.5.

**19.21 [USER] Connect only Board A to the Mac by USB.** Close any open serial monitor. Find the port:

```bash
ls /dev/cu.usbserial* /dev/cu.SLAB* /dev/cu.wchusb* 2>/dev/null
```

- Success: one port. Use it as `<PORT>` below.
- Rollback: no port means a bad cable.

**19.22 [MAC] Step 1: erase the whole flash.** Task 0 must be verified before this. This removes every bench trace: `man_seq`, `ver_floor`, `ota_bad`, the bench seq and the bench keys.

```bash
python -m esptool --chip esp32 --port <PORT> erase_flash
```

- Success: `Chip erase completed successfully`.
- Rollback: run it again. A partial erase is safe to repeat.

**19.23 [MAC] Step 2: build only, and read the banner.**

```bash
pio run -e esp32dev
```

- Success: the build ends in `SUCCESS` and prints exactly `build_env.py: esp32dev FIRMWARE_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01`. **There must be no `***` anywhere in the banner.** A `***` means a BENCH build. STOP, check that 19.20 ran in this shell, and rebuild.
- Rollback: a missing `PROV_SEQ0` or `CELL_APN` stops the build with a message. Set it and rebuild.

**19.24 [MAC] Scan the image for secrets before it goes anywhere.** `tools/sign_release.py` does this check later with the `.env`. Do a first pass by eye on the size, and run the signing tool's secret check on the 1.7.1 image in 6F. For now, check the size is within the slot.

```bash
ls -l .pio/build/esp32dev/firmware.bin
```

- Success: the size is at most 1,179,648 bytes (90% of the slot).
- Rollback: if it is larger, STOP. Do not flash. Tell the coordinator.

**19.25 [MAC] Step 3: write the key image into NVS.**

```bash
AGRISYNC_HKEY_FILE=~/.agrisync/provision/esp32-smoke-01.hex AGRISYNC_CF_FILE=~/.agrisync/provision/cf-access.txt python -I tools/provision.py build --env esp32dev
```

If you made no CF file, leave out `AGRISYNC_CF_FILE`.

- Success: it prints a `write_flash` command and a WARNING that it wipes the whole nvs partition (correct for a first provisioning). It prints no key.
- Rollback: it writes only a temp image. Nothing has touched the box yet.

Run the `write_flash` command exactly as printed. Then check the image file it named, then clean it.

```bash
python -I tools/provision.py check <IMAGE>
```

```bash
python -I tools/provision.py clean <IMAGE>
```

- Success: `check` reports the namespace `ps17` holds `hkey` (64 hex), and `cfid` and `cfsec` if you gave a CF file. `clean` removes the temp image, and only an image whose folder starts with `agrisync-prov-`.
- Rollback: if `check` fails, run `erase_flash` (19.22) and redo from 19.25.

**19.26 [MAC] Step 4: flash the app.**

```bash
pio run -e esp32dev -t upload
```

It reuses the build from 19.23, so it is quick.

- Success: `SUCCESS`. Then open `pio device monitor -b 115200`. The boot lines show `[seq] first boot: seq starts at PROV_SEQ0 N` with your N. Send `?` once. **Never send `C` or `c`.** Close the monitor with `Ctrl-C` before the next flash.
- Rollback: if the `[seq]` line shows a different number, `erase_flash` and redo from 19.22.

**19.27 [USER+MAC] Flash Board B (the camera).** Board B has no USB port. Wire the FTDI as in 18.4: voltage jumper at 5 V, FTDI 5V to 5V, GND to GND, TX to U0R, RX to U0T (crossed), IO0 jumpered to GND, battery off.

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/esp32cam_capture && pio run -e esp32cam -t upload
```

- Success: `SUCCESS`, with flash use about `513299 of 3145728 bytes (16.3%)`. Then remove the IO0 jumper, press RST, unplug the FTDI, put the SD card in, and put Board B back on Board A's lead.
- Rollback: if the upload hangs, check IO0 is grounded, the FTDI is on 5 V and TX/RX are crossed, then retry. Board B holds no secrets and no queue, so re-flashing is safe at any time.

**19.28 [MAC] Fit everything and power from the battery.** Close the lid, except for the USB lead used for `D` and `?`. The box now runs on the 12 V battery through the controller, the A7670C with the season SIM, every sensor fitted.

### 6F. The release gate R1 to R10

Run every row. Every row must pass. Record each result in `bench-results.md` with the image SHA-256. A failure goes to systematic debugging, a fix in the owning task with a new host test, a new image, and the gate from R1 again.

**The rig:** the box exactly as it will hang on the pole, with the real Pi and the real endpoints, and the field device ID.

#### 6F.0 Signing chain and release commands

Each OTA image goes through the same chain. For an image of version `V` with manifest seq `S`:

1. Build it with `FW_VERSION=V` in the shell. The embedded version must match `--version`, or `sign_release.py` refuses.
2. Firmware tools sign it. The default `--env` is the main checkout's `.env`, which a worktree does not have, so give the path.
3. The Rootstock tool builds the release folder.
4. Copy the folder to the Pi.
5. Publish it on the Pi. It lands at stage `bench`, which is never offered.
6. Stage it to `field`.

After a full erase, the Pi's manifest seqs are 1.7.1 = 1, 1.7.2 = 2, 1.7.3 = 3, 1.7.4 = 4, 1.7.5 = 5.

Expected behaviour of the signing tool: it refuses an image that contains an `.env` secret, an image that is not an ESP image, an image over the slot, an image that contains BENCH strings, and an image whose embedded version does not match `--version`. For the two R6 images (which are built from a BENCH env on purpose), see the note in R6.

The commands for one image (shown for 1.7.1, seq 1). Replace the version and seq for the others.

**G.1 [MAC] Build (field shell, 19.20 in effect).**

```bash
FW_VERSION=1.7.1 pio run -e esp32dev
```

- Success: banner `build_env.py: esp32dev FIRMWARE_VERSION=1.7.1 DEVICE_ID=esp32-smoke-01`, no `***`.
- Rollback: fix the shell, rebuild.

**G.2 [MAC] Firmware tools sign it.**

```bash
python tools/sign_release.py .pio/build/esp32dev/firmware.bin --version 1.7.1 --min 1.7.0 --seq 1 --expires-days 30 --key ~/agrisync-keys/release_k1.pem --out ~/agrisync-dist-1.7.1 --env <path to the main AgriSync .env>
```

- Success: it writes `firmware-1.7.1.signed.bin` and a manifest in the folder. It prints a fingerprint.
- Rollback: if it refuses (an `.env` secret in the image, BENCH strings, a version mismatch, size), STOP. Do not bypass it. Fix the cause and rebuild.

**G.3 [MAC] Rootstock builds the release folder.** The tool needs the `cryptography` package. If it says `ModuleNotFoundError`, install the requirement into the venv you are using.

```bash
python ~/Project/worktrees/rootstock-2/scripts/sign_release.py --image ~/agrisync-dist-1.7.1/firmware-1.7.1.signed.bin --elf .pio/build/esp32dev/firmware.elf --fw 1.7.1 --min 1.7.0 --seq 1 --expires-days 30 --key ~/agrisync-keys/release_k1.pem --out ~/agrisync-rel-1.7.1
```

- Success: `signed 1.7.1: sha256 <16 hex>... -> <folder>`. The folder holds `image.bin`, `manifest.kv`, `manifest.sig`, `firmware.elf` and `release.json`.
- Rollback: `--out` must not exist or be empty. Remove the folder and run again. Archive the ELF on the Mac too.

**G.4 [MAC] Copy to the Pi.**

```bash
scp -r ~/agrisync-rel-1.7.1 <user>@<pi>:agrisync-rel-1.7.1
```

**G.5 [PI] Publish it. It lands at stage `bench`.**

```bash
cd "$APP" && $PY scripts/publish_firmware.py --release ~/agrisync-rel-1.7.1 && $PY -m scripts.release list
```

- Success: `installed 1.7.1 (sha256 <16 hex>...) at stage bench`, and a list line with the version.
- Rollback: `refused: ...` means the same sha256 is already in the store. Its stage and pin are never replaced. Sign a new build if you need a change.

**G.6 [PI] Stage it to field.** Use the full 64-character sha256 (the folder name in the firmware store).

```bash
cd "$APP" && $PY -m scripts.release stage <full sha256> field --why "gate 1.7.1"
```

- Success: `1.7.1 -> field`.
- Rollback: `release stage <sha> halted` stops it being offered.

#### How the offer reaches the box

An offer is made only when all of these hold: global `OTA_ENABLED=1` in `.env` and an API restart, per-device `ota_enabled=1` (or a force-offer), the window 09:00 to 16:00 IST, battery at least 12.4 V, `power_state` 0, `rssi` at least -93, and the release not expired.

Force-offer skips only the per-device setting and the 24 h install gate. The kill switch, the window, battery, power, rssi and an open P1 still apply. It is one offer, for one box, within an hour:

```bash
cd "$APP" && $PY -m scripts.release force-offer <full sha256> --device $D --once
```

A reading with `reset: "ota"` in the last 24 h blocks a normal offer. That is why R6 and R7 use force-offer.

For R5 to R9, turn the global switch on and keep the per-device override unset or at 1. That differs from the season setting (0), which is applied in R10. Work from the Pi with the commands in PI_INSTALL.md section 10 (`~/Project/worktrees/rootstock-2/PI_INSTALL.md`).

#### The rows

All gate checks read the Pi with these two commands. Use them for every "pass when" below.

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

```bash
cd "$APP" && $PY -m scripts.settings --device $D show
```

**R1 Boot.** [USER] Cold boot from the battery (lead connected by hand).

- Success: on the first reading `reset` is `poweron`, `firmware` is `1.7.0`, and the seq equals PROV_SEQ0. The first acked upload arrives within 10 minutes. `sens` is all `ok` or `absent` as fitted. `crash` is null.
- Rollback: if the seq is not PROV_SEQ0, STOP. Go back to 6E from the erase. If no upload within 10 minutes, check the SIM and the CF token. Do not go on.

**The old-key 401 test** (do it right after R1, on the Pi). The Pi must reject the old key. This confirms the rotation worked.

The legacy `DEVICE_HMAC_SECRET` from the Pi `.env` is the old key. A 1.7 key is `bytes.fromhex(key_hex)`. The request is a POST to `127.0.0.1:5000/api/v1/sensors/readings/batch`, with body `{"device_id":"esp32-smoke-01","readings":[]}` and header `X-Sig: <ts>.<hmac_sha256(key, b"<ts>." + body)>`. Build the signature with a small script that reads the key from the environment and prints nothing but the HTTP status. Also try the bench key the same way (it is also an old key).

- Success: both attempts return **401**. Pass only on 401.
- Rollback: a 200 means the Pi still accepts the old key. STOP. Check the device record (19.18) and `device-keys.json` (19.15). Do not go on with R2.

**R2 Sensors.** [USER] Compare one reading with the room and the multimeter. Put a water drop on each rain plate. Take 3 camera shots at the mount angle.

- Success: SHT45 against BME280 within 3% RH and 0.5 C. DS18B20 against SHT45 within 0.5 C. Battery and panel within 50 mV of the multimeter. Each plate reads dry, then wet. Shots usable (mean 40 to 215).
- Rollback: if a sensor is off, fix the wiring or the calibration. Re-run R2.

**R3 Queue under power cuts.** [USER] Cut power by hand 10 times at random moments over 2 hours. At least 3 cuts during an upload and 2 during a photo relay.

- Success: `box_status` shows `missing` empty and `ack_through` equal to the last allocated seq. No duplicates stored. No `lost` declared. The `D` count matches the held lines.
- Rollback: a gap or duplicate is a firmware bug. STOP and go through debugging.

**R4 Upload outage.** [USER] Antenna off for 2 hours, then on.

- Success: the queue drains with no hands on the box. `missing` is empty. `q_unacked` is back to 0.
- Rollback: refit the antenna and watch for 30 minutes. If it does not drain, debug.

**R5 OTA apply over 4G.** Publish 1.7.1 (the same source as 1.7.0, only the version bumped, signed with the release key) as in G.1 to G.6. Turn the global switch on and restart the API. The offer needs a window, so start between 09:00 and 15:00 IST.

- Success: the download completes and the trial ends `ota_state` = `ok:1.7.1` within 30 minutes. **1.7.1 is the season image.** Pin it so it is never deleted:

```bash
cd "$APP" && $PY -m scripts.release pin <full sha256 of 1.7.1>
```

- Rollback: a `fail:*` or `rolled_back` makes the Pi halt the release. The box still runs 1.7.0. Find the cause, then build and publish the next unused version.

**R6 Rollback over 4G.** Publish 1.7.2 (the constructor-crash image). After it rolls back, publish 1.7.3 (the wrong-host image).

Build commands (these are bench envs on purpose; the banner shows `BENCH IMAGE` and that is expected):

```bash
FW_VERSION=1.7.2 BENCH_FAULT=ctor_abort pio run -e cell_bench
```

```bash
FW_VERSION=1.7.3 BENCH_FAULT=bad_host pio run -e cell_bench
```

Leave `BENCH_CELL_HOST` unset, so the host stays the real ingest host. After these two builds, run the `unset` line from 19.20 again before building anything else.

Note on signing: the signing tool is meant to refuse an image with BENCH strings. These two images need the explicit override that the tool provides for bench test images. Run `python tools/sign_release.py --help` to see it. If there is no override, STOP and ask. Do not strip the strings or use `--no-env-check` to get round it. Use the manifest seqs 2 for 1.7.2 and 3 for 1.7.3. The ELF for the cell_bench build is under `.pio/build/cell_bench/firmware.elf`.

Because R5 left a recent `reset: "ota"`, the 24 h quiet applies. Use force-offer for both.

- Success for 1.7.2: `ota_state` = `rolled_back:1.7.2` within 2 boots, and the box runs 1.7.1 after.
- Success for 1.7.3: it never reaches the server, so it rolls back at the **4 hour cap** (`fail:fetch`, an unproven rollback), **not at 30 minutes**. The trial is 30 minutes of link time, capped at 4 hours since boot. The box runs 1.7.1 after. It is blamed (`rolled_back`, NVS `ota_bad`) on the second occurrence.
- **This corrects plan R6.** The plan row says `rolled_back:1.7.3` at 30 min. That is wrong. The 4 h cap is right. Do not expect it earlier. Do not fail the row for taking up to 4 h.
- The Pi halts a release on `rolled_back`, `fail:sig` and `fail:sha`. To prove the box-side `ota_bad`, re-stage the release to field and force-offer it again. Then watch 2 hours: there must be no chunk GET for it in the Pi log.

```bash
journalctl -u agrisync-api --since "2 hours ago" --no-pager | grep -i chunk
```

- Success: the grep prints nothing for the rolled-back version.
- Rollback: if it is downloaded again, STOP. That means `ota_bad` is not working. Debug before anything goes on the pole.

After both: set the Pi's current version back to 1.7.1 by staging the 1.7.1 release to `field` again, and stage the two bad releases to `retired` (retire 1.7.2 and 1.7.3).

```bash
cd "$APP" && $PY -m scripts.release stage <full sha256 of 1.7.1> field --why "back to season image"
```

**R7 Power cut during field OTA.** Build 1.7.4 as 1.7.1 with only the version bumped (field shell, `FW_VERSION=1.7.4`, seq 4), publish it and force-offer it. [USER] Cut power at about 50% of the download. Cut again 5 seconds into its trial boot.

- Success: never bricked. 1.7.1 keeps running after the first cut and the download restarts. After the second cut it boots in trial or rolls back. It ends on `ok:1.7.4` or back on 1.7.1, with the outcome reported. If it ended on 1.7.4, that is the season image from here (same code as 1.7.1). In that case pin the 1.7.4 sha, and keep it published.
- Rollback: a brick is impossible by design (the bootloader keeps the last valid image). If the box does not boot, power it off for 10 seconds and on. Report the case. Do not cable it.

**R8 Watchdog and crash home.** [USER] Open the serial monitor on the USB lead. Send `P`, then `Y` when it asks. The box panics. Later send `W`, then `Y`. This stalls the sampler. **Never send `C`.** Close the monitor.

- Success: the box resets. The next upload carries `crash{}` and `reset: "watchdog"`. The coredump is erased after the ack. The season image is still running (a crash is not a rollback once the image is valid).
- Rollback: if there is no crash record in the next upload, STOP and debug.

**R9 Power and brownout, 48 hours.** [USER] Battery only, panel disconnected, normal schedule. Then (a) at the end of the 48 hours, with the battery at its lowest, watch the next scheduled upload and the next photo relay that the shedding state allows. (b) Tap the battery lead off and on 10 times in about 5 seconds, once during boot, once during a queue write burst, once during an upload. (c) Take the battery lead off for 1 hour, reconnect it with the battery still low and the panel still off.

- Success: load shedding steps as the plan table says. The night current is measured. At 3 noon photos a day, at least 90% have mean 40 to 215 with the exposure fields logged. (a) No reset during the modem's TX bursts (the `reset` count is unchanged). (b) Every bounce ends in a normal boot, `reset` is `brownout` or `poweron`, never a boot loop, and the queue is intact (`missing` empty after the next drain). (c) The box restarts by itself. The modem stays off until the battery is above the current shedding floor. At most 2 resets in the first 10 minutes. Uploads resume. `missing` is empty.
- Rollback: a boot loop means STOP. Debug the supervisor and the crash-loop guard. Re-run R9 after the fix.

**R10 Kill switch and season setting.** Build 1.7.5 (field shell, `FW_VERSION=1.7.5`, seq 5), publish it and stage it to `field`.

```bash
cd "$APP" && $PY -m scripts.settings --device $D set ota_enabled=0 --why "season setting"
```

Wait until `settings show` reports `signed seq` equal to `applied seq`. Then force-offer 1.7.5:

```bash
cd "$APP" && $PY -m scripts.release force-offer <full sha256 of 1.7.5> --device $D --once
```

Wait 2 hours. Then retire 1.7.5:

```bash
cd "$APP" && $PY -m scripts.release stage <full sha256 of 1.7.5> retired --why "gate done"
```

- Success: the offer is in a reply, yet 1.7.5 is never downloaded (no chunk GET in the Pi log, and `ota_state` is unchanged). The setting's `set_seq` is acked. **The box goes up with `ota_enabled=0`.** Leave it at 0 for the season.
- Rollback: if 1.7.5 is downloaded, STOP. The kill switch does not work. Do not install the box.

Also set the global switch back: `OTA_ENABLED=0` in `$APP/.env` (edit by hand, never print the file), then `sudo systemctl restart agrisync-api`. The season runs with both switches off.

**Emergency fix (the only field OTA this season).** (1) Build the fix as the next unused 1.7.x, with host tests and a mock run. (2) On the Pi, set the global `OTA_ENABLED=1`, restart, and `set ota_enabled=1`; wait for the setting to be applied. (3) Stage the release to `field` in daylight with the battery at least 12.4 V. (4) Watch the trial to `ok:<ver>`. A failure rolls back by itself. The Pi halts the release, and the box never retries it. (5) Set `ota_enabled=0` again, and the global switch back to 0. The pinned season image stays published.

Record the SHA-256 of the image that passed R1 to R10 (1.7.1, or 1.7.4 if R7 ended there) in `bench-results.md`.

### 6F2. The bench OTA rehearsal (MANDATORY)

**This step is mandatory.** The emergency OTA is the only way to fix the box once it is on the pole, and it has never been tried on this box with the real keys. Do it here at the desk, on the same box, while the USB cable is still available. **If any part fails, do not mount the box.** Fix the cause, then redo the failed part.

It follows the Rootstock sheet `PI_INSTALL.md`, section "10. Emergency OTA procedure". Do it after R10 and before 6G. The box must end on a good field image with `ota_enabled=0`.

**Rules for this rehearsal.**

- Every push needs a higher `fw` version and a higher manifest `seq` than anything the Pi or the box has seen. A downgrade and a replay are refused. The gate used 1.7.1 to 1.7.5 (seq 1 to 5). Use **1.7.6 with seq 6** for the good image and **1.7.7 with seq 7** for the rollback image. If you already used those, take the next unused numbers.
- Set the version with `FW_VERSION` at build time. `sign_release.py` refuses a `--version` the image was not built with.
- An offer is made only when all of these hold: the time is **09:00 to 16:00 IST**; the battery is **12.4 V or more** (the bench supply must give that); the signal is **-93 dBm or better**; the box sent a reading **within the last hour**; `OTA_ENABLED=1` is in the Pi `.env` and the API was restarted; and the per-device `ota_enabled` is 1. Do the rehearsal inside the window.
- The box has the USB lead on. Never send `C` or `c`.

**Part 1: the good push (the success path).**

**R11.1 [MAC] Build the good image in the field shell** (19.20 in effect, `AGRISYNC_KEYS_DIR` set, no `***` in the banner).

```bash
FW_VERSION=1.7.6 pio run -e esp32dev
```

- Success: banner `build_env.py: esp32dev FIRMWARE_VERSION=1.7.6 DEVICE_ID=esp32-smoke-01`.
- Rollback: a refusal about the keys means 19.5 or `AGRISYNC_KEYS_DIR` is wrong. Fix it and rebuild.

**R11.2 [MAC] Sign it, then build the release folder** (the same two steps as G.2 and G.3, with `--header` added on the Rootstock tool).

```bash
python tools/sign_release.py .pio/build/esp32dev/firmware.bin --version 1.7.6 --min 1.7.0 --seq 6 --expires-days 30 --key ~/agrisync-keys/release_k1.pem --out ~/agrisync-dist-1.7.6 --env <path to the main AgriSync .env>
```

```bash
python ~/Project/worktrees/rootstock-2/scripts/sign_release.py --image ~/agrisync-dist-1.7.6/firmware-1.7.6.signed.bin --elf .pio/build/esp32dev/firmware.elf --fw 1.7.6 --min 1.7.0 --seq 6 --expires-days 30 --key ~/agrisync-keys/release_k1.pem --header ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/src/keys_pub.h --out ~/agrisync-rel-1.7.6
```

- Success: `signed 1.7.6: sha256 <16 hex>... -> <folder>`. The Rootstock tool refuses the key unless it matches the header the box was flashed with.
- Rollback: `--out` must not exist. Remove it and run again.

Copy it to the Pi (`scp -r ~/agrisync-rel-1.7.6 <user>@<pi>:agrisync-rel-1.7.6`), then on the Pi:

**R11.3 [PI] Publish and stage.**

```bash
cd "$APP" && $PY -m scripts.publish_firmware --release ~/agrisync-rel-1.7.6
```

```bash
cd "$APP" && $PY -m scripts.release stage <full sha256> field --why "bench rehearsal"
```

- Success: `installed 1.7.6 ... at stage bench`, then `1.7.6 -> field`.
- Rollback: `release stage <sha> halted` stops it being offered.

**R11.4 [PI] Switch OTA on, in this order.** Global first, then per device.

Edit `$APP/.env` by hand to `OTA_ENABLED=1` (never print the file), then:

```bash
sudo systemctl restart agrisync-api
```

```bash
cd "$APP" && $PY -m scripts.settings --device $D set ota_enabled=1 --why "bench rehearsal"
```

Repeat every few minutes until the box has applied it:

```bash
cd "$APP" && $PY -m scripts.settings --device $D show
```

- Success: `ota_enabled override: 1 (set)`, `global OTA_ENABLED: 1`, and `signed seq` equal to `applied seq`.
- Rollback: if it never applies, the box is not sending batches. Check the link first (section 9).

**R11.5 [PI] Watch the box take it.**

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

```bash
cd "$APP" && bash tools/pi_check.sh --device "$D"
```

- Success: the `PI_STATE` line shows `ota_state=ok:1.7.6`, and `box_status` shows `firmware` 1.7.6. On the serial monitor the box reports the new version.
- Rollback: no offer means a gate above is not met (time, battery, signal, a reading in the last hour, the switches, an open P1 alert from `scripts.release alerts --device $D`). Do not touch the box. Wait for a fresh reading in the window. If `ota_state` is `fail:sig` or `fail:sha`, STOP: the signing chain is wrong. Do not mount.

**Part 2: the rollback check (the failure path).**

The aim is to prove the box returns to a good image when a new image fails its trial. Prefer a bench fault image:

**R11.6 [MAC] Build a bench fault image from the same code** (a bench env, in a separate shell, with the version bumped).

```bash
BENCH_FAULT=ctor_abort FW_VERSION=1.7.7 pio run -e cell_bench
```

Sign it as in R11.2 with `--version 1.7.7 --seq 7`, adding `--allow-bench-fault-image` to `tools/sign_release.py` (it refuses a bench image without that flag). Publish it as in R11.3. **Stage it to `field` only for this bench test, and retire it right after (R11.8).**

- Success: the sign step prints the fingerprint and the release folder builds. The image carries BENCH strings, so the main tool would normally refuse it. That is why the flag exists, and why it must never be staged anywhere but here.
- Rollback: if the bench build or the signing refuses, use the fallback below instead of forcing it.

Force the offer once (it skips only the per-device and 24 hour gates; the window, battery, signal and reading-age gates still apply):

```bash
cd "$APP" && $PY -m scripts.release force-offer <full sha256 of 1.7.7> --device $D --once
```

- Success: the box downloads 1.7.7, boots it in trial, the fault fires, and the bootloader returns to 1.7.6. The next `PI_STATE` shows `ota_state=rolled_back:1.7.7` and the box runs 1.7.6 again. The Pi halts that release by itself.
- Rollback: if `ota_state` is `fail:fetch:1.7.7`, the trial was not proven either way (a link problem). Retire it, wait, and redo this part with a new version and seq (1.7.8, seq 8). Never stage the same image twice.

*Fallback if there is no usable bench fault:* push a release whose image sha does not match its manifest (a corrupted copy of the 1.7.7 image with a new seq), force-offer it, and expect `ota_state=fail:sha:<ver>` with the old firmware (1.7.6) still running. This proves a bad download is refused, but not a bad boot.

The full trial rollback (the boot that fails to confirm) is also proven on the host by the simulator's `ota_rollback` scenario in `test/run_all.sh`. This bench part proves it on the real box.

**Part 3: put everything back.**

**R11.7 [PI] Switch OTA off, in the reverse order.**

```bash
cd "$APP" && $PY -m scripts.settings --device $D set ota_enabled=0 --why "rehearsal over"
```

Wait until `settings show` reports `signed seq` equal to `applied seq`. Then edit `$APP/.env` back to `OTA_ENABLED=0` and restart:

```bash
sudo systemctl restart agrisync-api
```

**R11.8 [PI] Retire the bench image, and pin the season image.**

```bash
cd "$APP" && $PY -m scripts.release stage <full sha256 of 1.7.7> retired --why "rehearsal done"
```

```bash
cd "$APP" && $PY -m scripts.release pin <full sha256 of 1.7.6>
```

**R11.9 [PI] Prove the end state.**

```bash
cd "$APP" && bash tools/pi_check.sh --device "$D"
```

- Success: `RESULT PASS`, the `PI_STATE` line shows `ota_enabled=0` and `fw=1.7.6`, and `OTA_ENABLED=0` is back in `.env`. No release is staged to `field` apart from the pinned season image. The box runs 1.7.6, a good field image (the same code as the gate image, version bumped, as in R7). Record its sha256 in `bench-results.md`: it is the season image from here, so use its sha when you tick 6H.
- Rollback: if the box is not on 1.7.6, or `ota_enabled` is not 0, you are not done. Do not mount the box.

**Do not mount the box until all of Part 1, Part 2 and Part 3 pass.**

### 6G. Retire the bench keys and the bench checkout

Do this after the gate passes and before the box leaves the desk.

**19.29 [MAC] Remove the bench checkout.**

```bash
git -C ~/Project/worktrees/firmware-1-7 worktree remove --force ~/Project/worktrees/bench-1-7
```

- Success: the folder is gone and `git worktree list` no longer lists it.
- Rollback: if it fails, the folder is in use. Close any Terminal inside it.

**19.30 [MAC] Remove the bench keys and the bench venv.** They have served their purpose, and the old bench device key is no longer accepted by the Pi.

```bash
rm -rf ~/agrisync-bench-keys ~/agrisync-bench-venv
```

- Success: both are gone. Make sure you made the offline backup in 19.4 first. This does not touch `~/agrisync-keys/`.
- Rollback: not possible. They are throwaway. That is the point.

**19.31 [MAC] Remove the wrapped fragment and tidy the provisioning folder.** Keep the bare device key in your offline store, not on the Mac.

```bash
rm -f ~/.agrisync/provision/device-keys.new
```

### 6H. The pre-install checklist

Every line must be ticked before the box leaves the desk. This is the checklist from the plan.

- [ ] Task 0 dump verified, and a copy is off the Pi. The camera SD is copied.
- [ ] `test/run_all.sh` passes (run it from `~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi`; see `LOCAL.md`). `pio run` passes for both boards. The image is at most 90% of the slot. The ELF is archived on the Mac and uploaded to Rootstock for crash symbolisation (G.3 keeps it).
- [ ] B1 to B16 and R1 to R10 all pass, recorded in `bench-results.md` with the SHA-256 of the image that passed R1 to R10. The image running on the box is that one.
- [ ] `ota_enabled=0` is applied and acked. The season image stays published and pinned on the Pi.
- [ ] The bench OTA rehearsal (6F2) passed: a good push ended on `ota_state=ok:<ver>`, the rollback check ended on `rolled_back:<ver>` (or `fail:sha:<ver>` for the fallback), and the box ends on a good field image with `ota_enabled=0` and `OTA_ENABLED=0` in the Pi `.env`.
- [ ] Chip revision recorded (`espefuse summary`). **No eFuses burned.**
- [ ] NVS holds the new HMAC key and the CF token. The old key is rejected by the server (the 401 test after R1).
- [ ] The release private keys are in `~/agrisync-keys/` plus an offline backup. They are not in git. `keys_pub.h` matches them (the three `keys.py check` runs in 19.6).
- [ ] `SETTINGS_PUB` matches the Pi's settings key: the box applied one live signed setting from the real server (`signed seq` equals `applied seq`).
- [ ] The season image is published on the Pi as the current version, so the trial's chunk check and any emergency fix work.
- [ ] Battery calibration done. Resting voltage and `power_state` look right on the dashboard.
- [ ] Night current measured, and the 3-day fog estimate recomputed with it. If it is under 3 days, buy the LiFePO4 now.
- [ ] The modem P-FET and DTR work. PWRKEY works if wired.
- [ ] One live reading shows every sensor field present: values where fitted, null where not. `sens` is all `ok` or `absent`.
- [ ] Three camera test shots at the mount angle are usable.
- [ ] The rain plates and the comparator boards are coated (not the sensing faces). Glands are sealed. Silica gel is in. The fuse is fitted.
- [ ] The SIM data pack lasts at least 30 days, and the expiry alert is set on the server.
- [ ] The serial `C` command has not been used, and the `C`/`Y`/ID gate is present.
- [ ] Rootstock: port 5000 is closed to the outside, the four alerts fire on test, and `ack_through` and `missing` work.
- [ ] The bench keys and the bench checkout are gone (6G).

If one line is not ticked, the box does not go.

## 7. Field mount

Sheet for the build parts: Task 17 part F. Do the mount only after 6H is fully ticked.

**7.1 [USER] Power the box down and unplug the USB lead.** The box is never cabled again after install.

- Success: the box is off, the lid is closed.
- Rollback: if you need the cable again, the box is not ready. Go back to the gate.

**7.2 [USER] Carry the box to the pole.** Do not open the lid in the field. Fit it at the mount angle used for the three camera test shots. Seal the glands. Check the silica gel.

**7.3 [USER] Connect the 12 V battery lead by hand and close up.** The box does a cold boot, as in R1.

- Success: the modem LED shows activity within a minute. The box is on.
- Rollback: if nothing powers, check the fuse and the lead. Do not cable the box. Do not open it for a serial lead.

**7.4 [USER] Do not touch it again.**

## 8. First contact

Do this from the Pi, from the first minutes after the box is powered on the pole. First contact is a pass only when all of these hold.

1. **Readings arrive and the seq continues without a gap.** The first reading of the gate (R1) was seq PROV_SEQ0, checked in R1. At the pole, new readings must continue after the last gate seq, with `missing` empty and no repeat. This is the field-side check. If the box was cold-booted from erase straight at the pole, the first reading would be exactly PROV_SEQ0.
2. **`fw` is 1.7.x** (the season image).
3. **The trial is proven:** an acked upload, a healthy sample, and the OTA path ok (`ota_state` `ok:<ver>`, or no trial pending).
4. **Photos arrive from Board B.**
5. **`rssi` and battery are in range** (rssi at least -93, battery at least 12.4 V in daylight, `power_state` 0).

What to watch on the Pi, and with which command:

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

Run it every few minutes for the first hour. Watch these fields: `ack_through` rising between two runs, `missing` showing `none`, `max_seq` at or just above `ack_through`, `q_unacked` small and falling, `firmware` (1.7.x), `ota_state`, `rssi`, battery and `power_state`.

```bash
cd "$APP" && $PY -m scripts.settings --device $D show
```

Check that `signed seq` equals `applied seq`, and that it shows `ota_enabled override: 0 (set)`.

```bash
journalctl -u agrisync-api -n 50 --no-pager
```

Check there are no tracebacks, and that there is no `no key for device` or 401 line for the device. A 401 means the key on the box and the key on the Pi differ. A `no key for device` means the `device-keys.json` entry or the secrets folder is wrong.

```bash
ls -lt "$APP/data/canopy" | head -5
```

A new photo file arrives (the photo store is under `PHOTO_STORE_ROOT`; use the folder you set in `.env`).

```bash
cd "$APP" && $PY -m scripts.release alerts --device $D
```

It must list no open P1.

Run the checker pair once more, now that the box is installed. On the Pi, run `cd "$APP" && bash tools/pi_check.sh --device "$D"` and copy its `PI_STATE` line. On the Mac:

```bash
bash ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/tools/mac_check.sh post --key-file ~/.agrisync/provision/esp32-smoke-01.hex --device esp32-smoke-01 --fw <season fw> --pi http://<pi-lan-ip>:5000 --pi-state '<the PI_STATE line>'
```

- Success: the last line is `RESULT PASS`. `LAST` shows a recent contact, `OTA` shows `ota_enabled=0`, `PIHEALTH` and `PIDB` pass, and `SIGGET` passes (`200`, or `404` meaning nothing on offer). `DEV`, `KEYFP`, `SETFP` and `SEQ0` match the Pi's `PI_STATE` line.
- Rollback: a FAIL or a mismatch means the Pi and the box disagree. A `SIGGET` `401` with `clock_skew` means this Mac's clock is off; with `unauthorized` it means a wrong key. See section 9.

Check the dashboard: the live reading shows every sensor field, `sens` is all `ok` or `absent`, and the battery and `power_state` look right.

**First contact is done when** all five conditions hold for at least 24 hours, including one noon photo and one full queue drain. Keep `ota_enabled=0` for the season. Keep the season image pinned and published.

## 9. Troubleshooting

Find the symptom. Try the fix. If it is not on the list, stop and do not improvise. A general chatbot can help you read an error message, but it does not know this box. Never paste a key, a password or a token into one.

| Symptom | Likely cause | Fix |
|---|---|---|
| The build banner shows `***` | A BENCH build. `BENCH_FAULT`, `BENCH_CELL_HOST` or the WiFi variables are set in this shell, or you built a bench env. | Open a fresh Terminal. Run `unset BENCH_FAULT BENCH_CELL_HOST WIFI_SSID WIFI_PASSWORD PI_HOST`. Build `-e esp32dev`. The field banner must have no `***`. |
| The build stops and says `PROV_SEQ0` is missing (or `CELL_APN`) | The variable is not set in this shell. | `export PROV_SEQ0=<N> CELL_APN=<apn>` (N from 19.17), then build again. Every new Terminal needs it again. |
| The build refuses `FW_VERSION` | The version is not `1.7.x` with up to 3 digits. | Use for example `FW_VERSION=1.7.1`. |
| `keys.py check` does not print `MATCH` | `src/keys_pub.h` does not match the private key you passed, or it is still the TEST or BENCH header. | Redo 19.5 (with `--field`) using the real keys in `~/agrisync-keys/`. Run all three checks again. Do not flash until all match. |
| `keys.py gen` refuses | The output folder already has keys, or K1 equals K2. | Do not overwrite. Use the existing set only if all three checks match. |
| `sign_release.py` refuses | One of: an `.env` secret is inside the image; the image has BENCH strings; the embedded version differs from `--version`; the image is over the slot; the file is not an ESP image. | Read the message. Rebuild from a clean field shell with the same `FW_VERSION` you pass to `--version`. Never bypass with `--no-env-check` in Task 19. For the R6 bench images, see R6. |
| `esptool` cannot connect (`Failed to connect`, `No serial data received`) | Wrong port, a charge-only cable, a serial monitor still open, or the other board is plugged in. | Close any monitor (`Ctrl-C`). Use a data cable. Plug in only one board. Re-run `ls /dev/cu.usbserial* /dev/cu.SLAB* /dev/cu.wchusb*`. Hold the BOOT button on the board while it says `Connecting...`. |
| Board B upload fails | IO0 not grounded, FTDI not on 5 V, TX and RX not crossed. | Fix the wiring as in 18.4. Remove the IO0 jumper only after the upload. |
| The box does not appear on the Pi | No signal or no data on the SIM, a wrong `CELL_APN`, the device record missing on the Pi, or the API down. | On the Pi: `box_status` (section 8). Check `journalctl -u agrisync-api -n 50 --no-pager` for a `rejected POST` line. Check the SIM and the antenna. Check `docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.devices.findOne({_id:"esp32-smoke-01"}))'`. Wait 10 minutes first (the first upload takes up to 10). |
| `401` with `clock_skew` | The box clock is off by more than the server allows (for example no network time yet). | Wait: the box re-posts with the clock fields wiped, and the next upload usually fixes it. If it stays for an hour, check the modem has a network time. The key is not the problem. |
| `401` with a bad signature (`rejected POST ... unauthorized`, `no key for device`, `malformed X-Sig`) | The key on the box and the Pi's `device-keys.json` entry differ, the `key_epoch` and `epoch` differ, or the device record is missing. | `no key for device`: redo 19.15 and 19.18 (no restart needed). A real mismatch: the Pi entry and the box key must be the same file. Redo 6B and 6E from the erase. |
| No photos arrive | Board B has no SD card, was not flashed, is not powered by Board A, or the photo folder on the Pi is not writable. | Check the SD card is in. Re-flash Board B (19.27). Check `PHOTO_DIR` in the Pi `.env` and its permissions. Look in `journalctl -u agrisync-api` for a photo error or `507 photo quota full`. |
| A duplicate-seq warning, or `ack_through` stalls, or `missing` shows a permanent range | Either the key image was written after the app booted (the same seqs were issued twice), or `seq_base` on the Pi does not equal PROV_SEQ0 minus 1. | If the first seq was not PROV_SEQ0: `erase_flash` and redo 6E in order. If `seq_base` is wrong: fix it with the 19.18 command, then watch `box_status`. |
| Low `rssi` (below -93) | The antenna is loose or badly placed, or coverage is poor. | Check the antenna is tight and the SIM is seated. Move the mount if you can. OTA offers need -93 or better, so the box simply will not get an offer. |
| Low battery (below 12.4 V, or `power_state` not 0) | The panel is off or shaded, the battery is flat, or a lead is loose. | Check the panel lead, the fuse and the controller. The load-shedding steps will cut the modem and photos until it recovers. Do not cable the box. |
| `mac_check.sh` cannot reach the Pi (`PIHEALTH` or `PIDB` FAIL) | A wrong `--pi` address, the Pi is off, or you are not on its network. | Use `http://<pi-lan-ip>:5000` exactly: no `:5001`, no `/v1`. On the Pi: `systemctl status agrisync-api`. |
| `SIGGET` FAIL with `401` | `clock_skew`: this Mac's clock is off. `unauthorized`: the key file on the Mac is not the key in the Pi's `device-keys.json`. | Fix the Mac clock, or compare `KEYFP` with the Pi's (section 2). A `404` is a PASS: nothing is on offer. |
| The build refuses the keys (FIELD marker, TEST key, or no match with `AGRISYNC_KEYS_DIR`) | `src/keys_pub.h` is a test or bench header, or the shell has no `AGRISYNC_KEYS_DIR`. | `export AGRISYNC_KEYS_DIR=~/agrisync-keys`, redo 19.5 with `--field`, then run the three checks in 19.6. |
| The Pi returns 200 to the old key | The device record or `device-keys.json` still holds the old key. | STOP. Redo 19.15 and 19.18. Do not install. |
| A bench entry on the Pi fails the fingerprint match | The Pi holds something that is not the bench key. | STOP. Do not replace it. |
| The dump's expected and received differ | An interrupted dump. | Run 0.3 again. Do not reflash. |
| A release rolled back or failed `sig` or `sha` | Working as designed. | The Pi halts it and the box never retries it. Do not stage it again. |
| You are about to send `C` or `c` | It clears the buffer. | Don't. |

## 10. Where the logs are

**The Mac build output.** It is the terminal where you ran `pio run`. The first lines show the banner `build_env.py: <env> FIRMWARE_VERSION=<v> DEVICE_ID=<id>` (a `***` means a BENCH build). The last lines show `SUCCESS` and the flash use. Copy the last 20 lines if you need help. The built files are in `.pio/build/<env>/` (`firmware.bin` and `firmware.elf`). Keep the ELF.

**The box's serial boot log.** This is for the bench and for the desk only. Open `pio device monitor -b 115200` with the USB lead. The lines to look for: `[boot] esp32-smoke-01 fw <version> ...`, `[seq] first boot: seq starts at PROV_SEQ0 <N>`, `[ota] ...` and `[trial] ...`. Send `?` for a one-line status. **Never send `C` or `c`.** After install the lid stays closed and the lead is gone, so on the pole you watch the Pi instead.

**The Pi.** The exact commands are in `~/Project/worktrees/rootstock-2/PI_INSTALL.md`; section 9 there ("Health checks with the bench box") shows the log lines for a good and a bad batch, and section 10 covers the emergency OTA procedure. The units are:

```bash
journalctl -u agrisync-api -n 80 --no-pager
```

```bash
journalctl -u agrisync-api -f
```

```bash
systemctl is-active agrisync-api agrisync-dashboard agrisync-serial-bridge
```

In the API log, a good batch is a `POST /api/v1/sensors/readings/batch` line with `200`. A bad one is a `401` line followed by `rejected POST ... (device esp32-smoke-01): <reason>`. The serial bridge unit is stopped on purpose and stays stopped for the season.

The acks log is the file named by `ACKS_LOG` in the Pi `.env` (set in PI_INSTALL.md section 5a). Its lines look like `{"at":"...","device":"esp32-smoke-01","event":"ack","ack_through":N}`.
