# AgriSync Phytoplex field box: the complete guide, from bare parts to field-ready

Firmware 1.7.0 (Board A, ESP32-WROOM-32D) and 1.2.0 (Board B, ESP32-CAM), with the Rootstock Pi at commit `070f5fd12887a475f8c953a66854f32c58322588` (branch `rootstock-2`). Written against `firmware-1.7` at `8e4b5dd`. Site: a family field in Hapur, western Uttar Pradesh. No coordinates appear anywhere in this guide, and none must ever be added.

**Step 0 is:** every part is unwired on your table.
**The last step is:** the whole box is field-ready and only needs carrying to the field.

You do every physical step yourself, alone. This guide never runs anything for you. Every command is for you to type, in your own Terminal.

---

## Contents

| Part | Title |
|---|---|
| 0 | Read this first: how steps are written, the hard rules, using Gemini, the order |
| 1 | Parts, tools, and the buffer dump of last season (Task 0) |
| 2 | Wiring: every connection, with power-off checks and first voltages |
| 3 | Mac setup: tools, bench venv, real keys, device key |
| 4 | Pi update: `rootstock-2`, secrets, device record, `PROV_SEQ0`, OTA off |
| 5 | The desk image: first power-up, switch tests, measurements |
| 6 | Bench test B1 to B16 (Task 18) |
| 7 | The field flash, first power-up with the real Pi, how to read every reading, the photo |
| 8 | The two check scripts, until every line is PASS |
| 9 | The release gate R1 to R10 |
| 10 | The bench over-the-air rehearsal (mandatory) |
| 11 | The 31 hardware-pending `READY.md` rows as a checklist |
| 12 | Retire the bench, seal, mount prep, pre-departure checklist (**the box is field-ready here**) |
| 13 | Field placement and first-day checks |
| 14 | Troubleshooting |
| A, B, C | Where sources disagree or are silent; where every secret lives; glossary |

---

## Part 0. Read this first

### 0.1 How every step is written

Each step has four things, always in this order:

- **Who** does it: `[USER]` is hands-on hardware, `[MAC]` is a command in a Terminal on your Mac, `[PI]` is a command on the Raspberry Pi over SSH.
- **Do** / the exact command, one command per block.
- **Expect**: what you should see. If the screen shows something else, you did not succeed. Do not go on.
- **If not**: what to do.

Anything marked **NOT IN SOURCES** means the repo and the docs do not say. I have not guessed. The step tells you what to check yourself.

### 0.2 Where each fact comes from (source tags)

Every pin, voltage, address and sensor in this guide carries a tag. Open the file at that line to see it yourself.

| Tag | File |
|---|---|
| `cfg:N` | `firmware/synthetic_wifi/src/config.h` line N (the Board A pin map) |
| `sens:N` | `firmware/synthetic_wifi/src/sensors.h` |
| `modem:N` | `firmware/synthetic_wifi/src/modem.h` |
| `main:N` | `firmware/synthetic_wifi/src/main.cpp` |
| `ml:N` | `firmware/synthetic_wifi/src/mainlogic.h` |
| `pw:N` | `firmware/synthetic_wifi/src/power.h` |
| `set:N` | `firmware/synthetic_wifi/src/settings.h` |
| `sup:N` | `firmware/synthetic_wifi/src/supervisor.h` |
| `ctl:N` | `firmware/synthetic_wifi/src/camctl.h` |
| `pl:N` | `firmware/synthetic_wifi/src/photolink.h` (identical copy in Board B) |
| `camB:N` | `firmware/esp32cam_capture/src/main.cpp` |
| `cap:N` | `firmware/esp32cam_capture/src/capture.h` |
| `ini` | `firmware/synthetic_wifi/platformio.ini` (or `firmware/esp32cam_capture/platformio.ini`, said in the step) |
| `INS x` | `INSTALL.md`, step or section x |
| `HAND` | `HANDOFF.md` |
| `RDY` | `READY.md` |
| `BOM` | `hardware/README.md` (the parts list; it is older than 1.7, so where it disagrees with `config.h`, `config.h` wins) |
| `S17` | `~/Project/potato-plan-2026/01-firmware-1.7/steps/task-17-desk-build.md` (outside git; `INSTALL.md` points to it for the wiring) |
| `S18` | `~/Project/potato-plan-2026/01-firmware-1.7/steps/bench-steps.md` (outside git) |
| `PI x` | `~/Project/worktrees/rootstock-2/PI_INSTALL.md`, step x |
| `reg` | `~/Project/worktrees/rootstock-2/protocol/1.7/fields.json` (the Pi's field list and limits) |

### 0.3 The hard rules (every one is a stop sign)

1. **Never send `C` or `c` to the box over serial.** It clears the buffer. (`main:1410`) The serial command letters you may use are only `?`, `D`, `K`, `M`, `B`, and `P`/`W` where a step says so.
2. **Never plug the box into the Pi while `agrisync-serial-bridge` is running.** Stop it first (step 1.1).
3. **Never reflash before the buffer dump (Part 1C).** The first flash wipes the buffer for good.
4. **Never pull power on the Pi that boots from an SD card.** Shut it down with `sudo shutdown -h now` and wait for the green light to stop.
5. **Rotate the device HMAC secret at reflash.** The old one is burned (it is in public git history). You make a new one in step 3.12. The box must never accept the old one and the Pi must reject it.
6. **Never commit a private key, a `.env`, the HMAC secret, a Wi-Fi password or a token.** Only the public key halves are committed.
7. **Never print a secret.** No `cat` of a key file, no `echo $WIFI_PASSWORD`. Compare fingerprints (a sha256), never the secret.
8. **No exact field coordinates** in any file, commit, chat or web search. "Hapur, western Uttar Pradesh" is fine.
9. **`PROV_SEQ0` must equal the Pi's `next_seq`.** Never flash a lower one.
10. **Never flash a bench or fault image to the field box.** A `***` in a build banner means a bench build.
11. **No eFuses are ever burned.**
12. **Do not use bench keys or the bench checkout for the field build.**
13. **Do not push `main`, ever.** The only push this guide ever asks for is the `firmware-1.7` branch over SSH (Part 12.10).
14. If a step prints something you did not expect: stop. Do not improvise.

### 0.4 No AI assistant creates, reads or pastes a private key

Steps 3.7 to 3.9 (key generation, backup, header) are yours alone. If Gemini (or anything else) is helping you, never give it the contents of anything in `~/agrisync-keys/`, `~/.agrisync/` or `~/agrisync-bench-keys/`, a `.env` file, a Wi-Fi password, a CF token or a SIM PIN. You may paste command output **only after** reading it for secrets. Fingerprints (16 hex characters) are safe to paste.

### 0.5 Using this guide with Google Gemini

Paste this to Gemini first, then paste this whole file (or the part you are on):

> I am building an off-grid sensor box ("AgriSync Phytoplex field box", firmware 1.7) for my family farm in Hapur, western Uttar Pradesh, and I am doing it alone. I will follow FIELD_GUIDE.md step by step. Do not skip or reorder steps. Never suggest: sending `C` or `c` to the box over serial; flashing before the buffer dump; pulling power on the Pi; flashing a PROV_SEQ0 lower than the Pi's next_seq; burning eFuses; pushing `main`; putting keys, passwords, tokens or the field location anywhere public. Where the guide says NOT IN SOURCES, tell me what to check on my parts and do not guess a pin number. Help me one step at a time and ask me to paste the exact output of each command before moving on. I will never paste a private key, a password or a token to you.

When a step fails: paste the step number, the exact command, and the last 20 lines of output.

### 0.6 The order you will follow

I moved two things from the order you listed, because the code forces it:

- **The field flash comes after the Pi update.** The first number the box ever sends (`PROV_SEQ0`) is read from the Pi, and the Pi must know the box's new key first (`INS 6D`, `INS 6E`).
- **The bench test (B1 to B16) comes before the field flash.** `INSTALL.md` does it that way: the bench uses throwaway keys and wipes the flash. Doing it after the field flash would force a second erase and a second `PROV_SEQ0`.

| Part | What | Time (from the docs) |
|---|---|---|
| 1 | Parts, tools, and the buffer dump of last season | 30 min for the dump `INS 3` |
| 2 | Wiring, power-off checks, first voltages | part of "about one day" `INS 4` |
| 3 | Mac setup: tools, venv, real keys, device key | 1 h |
| 4 | Pi update, device record, `PROV_SEQ0`, OTA off | 1 to 2 h |
| 5 | Desk image: first power-up, switch tests, measurements | rest of the day |
| 6 | Bench test B1 to B16 (WiFi, then modem) | 4 to 5 days `INS 5` |
| 7 | Field flash, first power-up with the real Pi (R1), how to read every reading | 2 h |
| 8 | The two check scripts until every line is PASS | 30 min |
| 9 | Release gate R2 to R10 | days (R6 up to 4 h wait, R9 48 h) |
| 10 | Bench OTA rehearsal (mandatory) | half a day, inside 09:00 to 16:00 IST |
| 11 | The 31 hardware-pending rows of `READY.md` as a checklist | ticking |
| 12 | Retire the bench, seal, mount prep, pre-departure checklist | 1 day |
| 13 | Field placement and first-day checks | 1 day + 24 h |
| 14 | Troubleshooting | when needed |

The ten topics you asked for are all here: parts (1), wiring (2), Mac setup (3), Pi update (4), first power-up and every reading (5, 7), check scripts (8), OTA rehearsal (10), READY rows (11), sealing and field (12, 13), troubleshooting (14).

### 0.7 Conventions used in every Terminal

Your Mac shell is zsh. Many steps start from the **field shell**:

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
```

The Pi variables (set again in every new SSH session; step 4.2 explains them):

```bash
export D=esp32-smoke-01 APP=$(systemctl cat agrisync-api | sed -n 's/^WorkingDirectory=//p')
```

`D` is the device id. `esp32-smoke-01` is the id the 1.6 box used and the build default; you keep it so the data stays continuous (`INS 6`).

---

## Part 1. Parts, tools, and the dump of last season

### 1A. Parts checklist

Tick each part when it is on the table. The "check" column is what you confirm on the part itself. Where a model name is not in the sources, the table says so: write the real model on the part's bag with a marker.

| ☐ | Part | Qty | What the sources say | Source | Check before you start |
|---|---|---|---|---|---|
| ☐ | **Board A**: ESP32-WROOM-32D dev board with its own USB | 1 | The main board. It is a WROOM-32D (not a WROVER): the pin map uses GPIO16 and GPIO17, which a WROVER uses for PSRAM. | `HAND` §1, `cfg:35-36`, `pl:102` | Marking on the module reads `ESP32-WROOM-32D`. USB connector type is NOT IN SOURCES: look at yours and buy the matching data cable. |
| ☐ | **Board B**: ESP32-CAM, AI-Thinker pin map, OV2640 camera, no USB | 1 | Camera board. It has no USB port; it is flashed through an FTDI programmer. | `camB:41`, `BOM` #2, `ini` (esp32cam) | Camera ribbon is seated (a loose ribbon prints "unrecognised - suspect a loose ribbon cable", `camB` sensorName). |
| ☐ | **microSD card**, 32 GB or smaller, FAT32, class 10 | 1 | Board B's photo buffer. Larger than 32 GB or not FAT32 fails to mount. | `camB` comment, `BOM` #7 | Format FAT32 on the Mac (Disk Utility, "MS-DOS (FAT)"), not exFAT. |
| ☐ | **FTDI / USB-to-TTL programmer** with a 3.3 V / 5 V voltage jumper | 1 | Flashes Board B. Jumper must be at 5 V for that. (A 3.3 V setting is used once, in bench case B10(b).) | `ini` (esp32cam header), `S18` S4, B10 | Test the jumper moves. |
| ☐ | **Jumper wires** (female-female or what your boards need) | at least 4, plus spares | FTDI wiring: 5V, GND, TX, RX, plus one wire IO0 to GND. | `ini` (esp32cam header) | |
| ☐ | **BME280** I2C module | 1 | Air temperature, humidity, pressure. Address 0x76 or 0x77. | `sens:25`, `sens:196` | Note which address your module uses (SDO pin level). |
| ☐ | **SHT45** I2C sensor | 1 | Second temperature and humidity, with a heater policy. Address 0x44. | `sens:27`, `sens:82` | |
| ☐ | **MLX90614** I2C IR thermometer | 1 | Sky and ambient temperature. Address 0x5A. Used as a **sky** sensor, pointing up. | `sens:31`, `sens:83` | It is SMBus: the code runs I2C at 100 kHz for it (`sens:236`). |
| ☐ | **ADS1115** 16-bit ADC (I2C) | 1 | Reads the leaf grid (A0), battery (A2), panel (A3). Address 0x48. | `sens:28`, `sens:81` | ADDR pin to GND for 0x48. |
| ☐ | **DS18B20** 1-Wire temperature probes, waterproof | 2 | First = canopy, second = soil. Both on GPIO14 with one 4.7 kΩ pull-up. | `sens:32`, `cfg:39` | Label the two cables "CANOPY" and "SOIL" now. See step 7.6: the roles are pinned at the first boot. |
| ☐ | **Rain plates / raindrop modules** | 2 | Plate #1 is the leaf-wetness grid (excitation GPIO25, read on ADS A0). Plate #2 is the rain wet/dry plate (power GPIO2, analog GPIO35). The READY checklist mentions "comparator boards" on the plates. | `S17` table, `cfg:27-29`, `RDY`/`INS 6H` | |
| ☐ | **Rain-gauge pulse port** connector (tipping bucket optional) | 1 port | GPIO32 is a pulse input with pull-up; `rain_tips` stays null until the first tip. The BOM calls the raindrop module a "placeholder rain gauge". | `cfg:41`, `sens:321-322`, `health.h` PulseCounter | A tipping bucket is NOT IN SOURCES as a part. The port can stay empty. |
| ☐ | **A7670C 4G modem board** | 1 | SIMCOM A7670C on UART2. Draws up to 2 A in bursts. | `modem:3`, `modem:40-42` | Modem board make, its supply voltage, its UART voltage (1.8 V or 3.3 V), and whether PWRKEY, DTR and RST are broken out are **NOT IN SOURCES**. Task 0 (step 1.8) makes you write them down. Read the marking on the board. |
| ☐ | **SIM card** with a data pack | 1 | Jio (APN `jionet`) or Airtel (APN `airtelgprs.com`). The pack must last at least 30 days. | `ini`, `INS 6H` | Know its APN. If it has a PIN, disable the PIN on a phone first: PIN handling is NOT IN SOURCES. |
| ☐ | **4G antenna** | 1 | Fitted **before** power, every time. | `modem:44-45` | Matches the modem's connector (type NOT IN SOURCES). |
| ☐ | **Solar panel**: WAAREE 10 W | 1 | About 17 to 21 V open circuit. | `BOM` #10 | |
| ☐ | **Charge controller**: Skypearll 20 A PWM | 1 | 12 V lead-acid profile. The load output must be in 24-hour mode, **not** dusk-to-dawn. | `BOM` #11, `INS 0.8` | Set the load mode now (controller manual). |
| ☐ | **Battery**: 12 V 7 Ah sealed lead-acid | 1 | Must be 12 V lead-acid. If the night current later gives under 3 days of fog autonomy, the docs say buy a LiFePO4. | `BOM` #12, `INS 6H` | Rested voltage above 12.4 V before you start. |
| ☐ | **Buck converter 12 V to 5 V, 3 A** | 1 | The 5 V rail. Set it to 5.0 V; 4.9 to 5.2 V is accepted. | `BOM` #13, `S17` C6 | |
| ☐ | **Capacitor, at least 1000 µF**, across the buck's 5 V output | 1 | Observe polarity (stripe is minus). | `BOM` #13, `S17` A3 | |
| ☐ | **Capacitor, low-ESR 1000 to 2200 µF** across the modem's power pins | 0 or 1 | Needed only if the modem board has none, or under 470 µF. | `S17` A3, `modem:38` | Step 2.9 tells you. |
| ☐ | **Inline fuse holder + 3 A fuse** | 1 | On the battery **+** lead, as close to the battery as it reaches. Fitted **last**. | `S17` A1, `INS 17.1` | |
| ☐ | **Two P-FET power-switch boards** (or P-FET + NPN built on the zero PCB) | 2 | One switches the modem (GPIO23), one switches Board B (GPIO16). A 10 kΩ from gate to source holds each off while the ESP32 resets. | `S17` A2, `cfg:32,35` | Exact part numbers are NOT IN SOURCES. Switch ON level in the code is HIGH (`modem:96-99`, `main:154`). |
| ☐ | **NPN transistor** (small signal) | 1 to 3 | Modem PWRKEY (GPIO4) drive, and the P-FET stage if you build it yourself. | `cfg:33`, `S17` A2 | Part number NOT IN SOURCES. |
| ☐ | **TPL5010 watchdog timer** board | 1 | External watchdog: DONE on GPIO15, its RST to the ESP32 EN pin. Period about 2 hours. | `cfg:42`, `sup:13`, `S17` table | The delay setting that gives about 2 h is on the breakout (resistor or pin): NOT IN SOURCES. Read its datasheet. |
| ☐ | **TVS diodes** | one per outdoor lead | Across each outdoor lead (leaf grid, DS18B20, the ports): stripe to the signal or + side, other end to GND. | `S17` B4 | Part number NOT IN SOURCES. |
| ☐ | **Resistors**: 10 kΩ (about 6), 4.7 kΩ (2 to 3), 1 kΩ (2), and the divider resistors | see step 2.4 | 10 kΩ: GPIO19 series, switch gates, NPN bases, GPIO12. 4.7 kΩ: 1-Wire pull-up, I2C pull-ups. 1 kΩ: GPIO17 to IO0. Battery and panel dividers: 5 × 10 kΩ in series on top, 10 kΩ to GND, one set each. | `S17`, `cfg` | Buy a few of each. |
| ☐ | **Perfboard / zero PCB**, wire, connectors for the outdoor ports | as needed | **No breadboard outdoors.** | `BOM` #17 and note | Wire colour, gauge and connector type are NOT IN SOURCES. Pick one colour code, write it on a sheet, and keep to it. |
| ☐ | **ABS enclosure** 200 × 155 × 80 mm, opaque white, IP65+ | 1 | The housing. | `BOM` #14 | |
| ☐ | **PG cable glands (IP68)** | several | PG7 for sensor cables, PG9 to PG11 for solar. | `BOM` #15 | |
| ☐ | **Conformal coating spray** | 1 | After the bench passes. Never on sensing faces. | `BOM` #16, `INS 6H` | |
| ☐ | **Silica gel** | 1 pack | Goes inside the box. | `INS 6H` | |
| ☐ | **DIY radiation shield** for SHT45, BME280 and DS18B20 | 1 | The BME280 must never be sealed inside the box: in sun it reads 5 to 15 °C hot. | `BOM` warning, `S17` F18 | |
| ☐ | **25 mm tube** for the MLX90614 | 1 | MLX points straight up inside it. | `S17` F20 | |
| ☐ | **Camera bracket** ("SG90 bracket") | 1 | Camera sits 30 to 45° down at the canopy, no sky in frame. There is no servo code in the firmware: the bracket is a fixed mount. | `S17` F19 | |
| ☐ | **Grey/white balance card** | 1 | Colour reference in the camera frame. | `BOM` #8 | |
| ☐ | **Mount**: pole, clamps, cable ties | as needed | NOT IN SOURCES. | | |

**Not fitted in 1.7 (leave unwired):** Watermark soil sensor (GPIO5/GPIO12 and ADS A1; the firmware does not read it, `sens:28-30,401`, so `soil_kpa` is always null), the soil RS485 sensor (dropped), the SGP40 VOC sensor (the code never reads it), and the battery divider on GPIO39 (`cfg:26`, "backup only": the firmware reads the battery through ADS A2).

### 1B. Tools checklist

| ☐ | Tool | Why |
|---|---|---|
| ☐ | **Multimeter** with DC volts, ohms, continuity buzzer, and a DC current range (10 A or mA) | Every check in Part 2 and the current measurements in Part 5 |
| ☐ | Soldering iron, solder, heat-shrink or insulating tape, wire strippers, small screwdrivers | Wiring |
| ☐ | **Mac** with: `python3`, `git`, `ssh`/`scp`, `pio` (PlatformIO Core) | All `[MAC]` steps |
| ☐ | A **USB data cable** for Board A (not charge-only) | Flashing and serial |
| ☐ | A **microSD card reader** for the Mac | Task 0 (copy the old photos) and reading photos back |
| ☐ | A second **USB cable or SSH access to the Pi**, and the Pi's LAN IP address written down (`<pi-lan-ip>`) | All `[PI]` steps |
| ☐ | A jar with a lid, table salt, water; a bowl of ice water | Bench calibration B15 |
| ☐ | A 1 kΩ resistor | Bench case B10(b) |
| ☐ | A phone with a clock | Compare the box's `time:` line |
| ☐ | An **encrypted drive that is not the Mac** | The offline backup of `~/agrisync-keys` (step 3.8) |
| ☐ | A password manager | The Cloudflare Access token lives there, never in chat |

`pio` check (the sources do not say how it was installed; this guide never touches `~/.platformio`):

```bash
pio --version
```

Expect: `PlatformIO Core, version <x.y.z>`. If the command is not found, install PlatformIO Core from its own official instructions before going on, and do not edit anything under `~/.platformio` by hand.

### 1C. Task 0: dump last season's buffer (BEFORE anything is flashed)

This is `INS 3`. Nothing in it deletes anything. About 30 minutes. **Do not flash anything (Part 5 onward) until the dump is verified.** The first flash in Part 5 wipes the buffer.

> **My note, not from `INSTALL.md`:** if Board A has never run AgriSync firmware at all (it came factory-new out of the bag), there is no buffer to dump. Then skip 1.2 to 1.6, but still do 1.7 and 1.8 and write "Board A is new, no buffer" in your notes. If you are not sure, do the dump.

**1.1 [PI] Stop the serial bridge.**

```bash
sudo systemctl stop agrisync-serial-bridge
```

```bash
systemctl is-active agrisync-serial-bridge
```

Expect: `inactive`. If not: run the first command again. Do not plug the box in until it says `inactive`.

**1.2 [USER] Plug Board A (the ESP32 dev board, not the camera) into the Pi by USB.** The battery can stay off. Then:

```bash
ls /dev/ttyUSB* /dev/ttyACM* 2>/dev/null
```

Expect: one port, usually `/dev/ttyUSB0`. If none: bad cable. Try another cable. Do not open a serial terminal to the box.

**1.3 [PI] Dump the buffer.** It sends one `D` and waits up to 7 minutes of quiet. Leave it alone.

```bash
cd ~/agrisync && .venv/bin/python -m scripts.dump_buffer --port /dev/ttyUSB0
```

Expect: a `.jsonl` file in `data/dumps/`. Its first line has `"expected"` and `"received"`, and they are **equal**. If they differ, or it says the dump never ended: run it again. Do not unplug the box until they match.

**1.4 [MAC] Copy the dump off the Pi.**

```bash
mkdir -p ~/Project/agrisync-backups/dumps
```

```bash
scp '<user>@<pi>:agrisync/data/dumps/*' ~/Project/agrisync-backups/dumps/
```

Expect: the same file names are on the Mac. If not: copy again. Do not go on without an off-Pi copy.

**1.5 [PI] Dry-run the recovery.** It writes nothing.

```bash
cd ~/agrisync && .venv/bin/python -m scripts.recover_buffer data/dumps/<the .jsonl file>
```

Expect: a summary of how each line would be placed. Have it checked before any `--write` run. Nothing was written, so if it errors there is nothing to undo.

**1.6 [USER] Unplug Board A from the Pi.** Leave the serial bridge stopped. (It stays stopped for the whole season, `INS 10`.)

**1.7 [USER] Copy the camera SD card.** Power the box off. Take the microSD out of Board B and put it in the Mac's card reader.

```bash
mkdir -p ~/Project/camera-sd-2026-11 && cp -R "/Volumes/<card name>/canopy" ~/Project/camera-sd-2026-11/
```

Expect: the file count in `~/Project/camera-sd-2026-11/canopy` matches the card. Eject the card only after the counts match, then keep it for Board B.

**1.8 [USER] Write down three hardware facts** (`INS 0.8`): (1) the modem board name and whether PWRKEY, DTR and RST are broken out; (2) the buck converter marking; (3) whether the charge controller's load output is in 24-hour mode (it must **not** be dusk-to-dawn).

**Task 0 is done when:** `expected` equals `received`, a copy is on the Mac, the dry-run summary is checked, the SD photos are copied, and the three facts are written down.

- [ ] Task 0 done and I wrote the date: ____________


---

## Part 2. Wiring: every connection, with checks

Read all of Part 2 once before you solder anything.

### 2A. Ground rules for the wiring

- **Battery lead disconnected and the 3 A fuse out of its holder** for every wiring step. Reconnect only where a step says so (`S17` header, `INS 17.1`).
- **Reversed polarity kills an ESP32 instantly.** Meter every pair before it touches a board (`BOM`, "Power chain order").
- **Battery first, panel second.** Some controllers are damaged if the panel is connected with no battery attached (`BOM`).
- **No breadboard outdoors.** Vibration and damp kill breadboard joints within weeks. Solder onto perfboard (`BOM`).
- **Wire colours, wire gauge and connector types are NOT IN SOURCES.** Choose a colour code before you start (suggested, your choice: red for battery/panel +, black for GND, yellow for SDA, green for SCL), write it on paper, and tape the paper inside the lid.
- **If the code and the BOM disagree on a pin, `config.h` wins** (`BOM` is from an older firmware: it lists the modem as "parked" on 26/27 and a soil RS485 on 25/33/4, which 1.7 does not use).
- **Strap pins.** GPIO12 (Watermark B), GPIO15 (TPL5010 DONE) and GPIO2 (rain plate power) are ESP32 boot-strap pins: they must be low or floating at reset (`cfg:7-9`). That is why GPIO12 goes through a 10 kΩ if you ever fit the Watermark.

### 2B. The power chain (from the battery to the 5 V rail)

Order of connection (`BOM` "Power chain order", `S17` A and C):

1. Battery **+** → **3 A fuse** (fuse fitted last) → controller **BAT +**. Battery **−** → controller **BAT −**.
2. Solar panel → controller **PV** terminals (panel connected **after** the battery).
3. Controller **LOAD** terminals → buck converter **input**. The load output must be in 24-hour mode, **not** dusk-to-dawn (`INS 0.8`).
4. Buck **output** → measure and set **5.0 V** (accepted range **4.9 to 5.2 V**, `S17` C6). Then solder the **≥ 1000 µF capacitor across the 5 V output** (stripe = minus).
5. Only now connect the 5 V rail and GND to the boards.

```
  Solar panel (WAAREE 10 W) ──────────────► PV ┐
                                               │   Skypearll 20 A PWM controller
  12 V battery + ──► [3 A FUSE] ───────────► BAT ┤   (LOAD in 24 h mode)
  12 V battery − ─────────────────────────► BAT − │
                                               │
                                  LOAD + / − ──┘
                                       │
                                  Buck 12 V → 5 V, 3 A   (set 5.0 V; 4.9 to 5.2 V is OK)
                                       │
                        ┌──────────────┴─────────── 5 V rail ─── ≥1000 µF capacitor (stripe = −) across it
                        │
        ┌───────────────┼──────────────────────────┬─────────────────────────────┐
        │               │                          │                             │
   Board A 5V/VIN   P-FET switch #1            P-FET switch #2         (the dividers read the
   (always on)      driven by GPIO16           driven by GPIO23         12 V side, not the 5 V rail)
                        │                          │
                  Board B 5V                  A7670C modem supply
                                              + 1000–2200 µF at its power pins
```

Divider for the two voltage readings, **one set for the battery and one for the panel** (`S17` table):

```
  battery + (controller BAT +) ──[10k]─[10k]─[10k]─[10k]─[10k]──┬── ADS1115 A2
                                                                  │
                                                               [10k]
                                                                  │
  GND ────────────────────────────────────────────────────────────┴
  (same again for the panel: controller PV + → 5 × 10 kΩ → ADS1115 A3 → 10 kΩ → GND)
```

The firmware multiplies the ADS millivolts by **6** (`sens:50-51`, `sens:418`): 5 × 10 kΩ on top and 10 kΩ at the bottom divides by exactly 6. **Which controller terminal each divider top connects to is NOT IN SOURCES.** The labels say "battery" and "panel": connect the A2 top to the controller's BAT + and the A3 top to its PV +, then check against the multimeter in step 5.9 (they must agree within 50 mV, `INS` R2).

An alternative the sheet allows (`S17` E16): feed Board A from the controller's own USB 5 V output instead of the buck. Wire the buck first; step 5.8 measures both and you keep the lower-current one.

### 2C. Board A (ESP32-WROOM-32D): every pin, from `config.h`

Board A is fed 5 V on its VIN/5V pin from the buck (**the dev board's pin name is NOT IN SOURCES: read the silkscreen on your board**), GND to GND. Its own 3V3 pin feeds the pull-ups. Logic is 3.3 V on every GPIO.

| GPIO | Signal | Goes to | Level / part | Notes | Source |
|---|---|---|---|---|---|
| **21** | I2C SDA | SDA of BME280, SHT45, MLX90614, ADS1115 (all four in parallel) | 3.3 V | 4.7 kΩ pull-up to 3V3 only if your breakouts have none (`BOM`) | `cfg:13` |
| **22** | I2C SCL | SCL of the same four | 3.3 V | same | `cfg:14` |
| **33** | I2C sensor power | **VCC of the four I2C sensors** | 3.3 V HIGH = on | The firmware drops it low 500 ms to power-cycle all I2C sensors. Whether your breakouts are fed straight from the pin or through a small switch is NOT IN SOURCES: the four together draw a few mA (datasheets, not in the repo). If any breakout carries LEDs or a regulator that draws more, put a small switch in between and drive its input from GPIO33. | `cfg:40`, `sens:52-54,256-258` |
| **26** | Modem UART TX (ESP32 TX2) | modem **RXD** | 3.3 V | Level-shift if your modem board's UART is 1.8 V (NOT IN SOURCES: read your board) | `cfg:17`, `modem:35` |
| **27** | Modem UART RX (ESP32 RX2) | modem **TXD** | | same | `cfg:18`, `modem:36` |
| **23** | Modem supply switch | gate drive of **P-FET switch #2** (modem power) | ON = HIGH | 10 kΩ from the P-FET gate to its source (the supply side) holds it off during reset. If an NPN pulls the gate down, also 10 kΩ from the NPN base to GND (`S17` A2) | `cfg:32`, `modem:37,96-99` |
| **4** | Modem PWRKEY | through an **NPN**: GPIO4 → base (series resistor value NOT IN SOURCES), emitter GND, collector → modem PWRKEY | | Only if the modem board brings PWRKEY out. Pulling PWRKEY to GND is what bench case B10(d) does by hand. If unwired the ladder skips that step (`RDY` T8) | `cfg:33`, `modem:37`, `S17` table |
| **13** | Modem DTR | modem **DTR** | 3.3 V | HIGH lets the modem sleep, LOW wakes it (`modem:276-281`) | `cfg:34`, `modem:37` |
| **16** | Board B supply switch | gate drive of **P-FET switch #1** (Board B power) | ON = HIGH | same 10 kΩ rule as GPIO23 | `cfg:35`, `main:154`, `S17` A2 |
| **17** | Board B IO0 ("the update wire") | **1 kΩ** in series → Board B **IO0** | HIGH = normal boot | Board A drives it HIGH before powering Board B (`ctl:204`). Never ground it while Board A is attached | `cfg:36`, `ctl:11` |
| **18** | Photo link RX (ESP32 RX1) | Board B **U0T** (GPIO1) | 3.3 V | | `cfg:22`, `pl:14` |
| **19** | Photo link TX (ESP32 TX1) | **10 kΩ** in series → Board B **U0R** (GPIO3) | 3.3 V | The 10 kΩ stops a powered-off Board B being back-powered through its RX pin | `cfg:20-23`, `pl:15`, `S17` table |
| **25** | Leaf-grid excitation | rain/leaf plate **#1** excitation | 3.3 V, 50 ms pulse | Plate #1 output goes to **ADS1115 A0** | `cfg:27`, `sens:28`, `S17` table |
| **2** | Rain plate #2 power | plate **#2** VCC | 3.3 V, on 10 ms per sample | Strap pin: low at rest. Keep it floating or low at reset | `cfg:28`, `sens:465-468` |
| **35** | Rain plate #2 analog | plate **#2** AO | 0 to 3.3 V, ADC1, input-only | Dry reads about raw 3600, wet about raw 1500 | `cfg:29`, `sens:320`, `health.h` |
| **32** | Rain-gauge pulse port | a two-wire switch (reed / tipping bucket) to GND | INPUT_PULLUP, falling edge, 200 ms debounce | Leave open if no gauge is fitted: `rain_tips` stays null | `cfg:41`, `sens:321-322` |
| **14** | 1-Wire | DATA of both **DS18B20** probes (in parallel) | 3.3 V | **One 4.7 kΩ from DATA to 3V3.** Probes are **not** on the switched sensor supply: feed their VDD from 3V3 | `cfg:39`, `sens:32,54` |
| **15** | TPL5010 DONE | TPL5010 **DONE** | 3.3 V, 1 ms HIGH pulse | Strap pin. If the board will not boot with this connected, unplug it and retest. TPL5010 **RST → Board A EN** (`S17`) | `cfg:42`, `sup:124-129` |
| **5, 12** | Watermark pair | **not fitted in 1.7** | | leave unconnected. If ever fitted, GPIO12 goes through 10 kΩ | `cfg:43-44` |
| **39** | Battery ADC | **not used** | | "backup only"; the firmware reads the battery on ADS A2 | `cfg:26` |
| **EN** | Reset | TPL5010 RST | | The EN button also works for the test in step 2.17 | `S17` table |
| **3V3 / GND** | Supply | pull-ups, DS18B20 VDD, TPL5010 (its supply pin and voltage are NOT IN SOURCES: read its datasheet), common ground for everything | | one star point for GND is easiest to check | |
| **USB** | Serial / flashing | Mac (never the Pi while the bridge runs) | 115200 baud | | `ini` monitor_speed |

### 2D. The ADS1115 and the four voltage points

| ADS1115 pin | Connects to | Source |
|---|---|---|
| VDD, GND | switched sensor supply (GPIO33), GND | `sens:52-56` |
| SDA, SCL | GPIO21, GPIO22 | `cfg:13-14` |
| ADDR | GND (address **0x48**) | `sens:81` |
| **A0** | plate #1 output (leaf-grid wetness, volts) | `sens:28,410` |
| A1 | Watermark: not read in 1.7, leave open | `sens:28-30` |
| **A2** | battery divider middle (÷ 6) | `sens:413,418` |
| **A3** | panel divider middle (÷ 6) | `sens:413,418` |

The ADS is configured for ±4.096 V full scale (`sens:130`). **Its inputs must never exceed its own supply plus 0.3 V** (datasheet fact, not in the repo). With a 6:1 divider a 21 V panel gives 3.5 V at A3, which is close to that limit: measure A3 with the panel in full sun the first time (step 5.9) and stop if it reads above 3.6 V.

### 2E. The A7670C modem and the SIM

| Modem pin | Goes to | Notes | Source |
|---|---|---|---|
| RXD | Board A GPIO26 | | `modem:35` |
| TXD | Board A GPIO27 | | `modem:36` |
| DTR | Board A GPIO13 | | `modem:37` |
| PWRKEY | collector of the NPN driven by GPIO4 | only if broken out | `modem:37` |
| RST | **not connected** | the firmware does not use a modem reset pin | `cfg` has none |
| Power input | **P-FET switch #2 output** (5 V rail, switched by GPIO23) | A7670C modem boards differ on whether they take 5 V or 3.4 to 4.2 V: **NOT IN SOURCES**. Read your board's marking before you connect it. The docs say only "modem on its own supply with 1000 µF at its pins". | `modem:37-38` |
| Capacitor | 1000 to 2200 µF low-ESR across the modem's power and GND, stripe = minus | A supply that sags resets the modem mid-request, which looks exactly like a firmware bug (`modem:40-42`). Measure what is on the board first: step 2.9 | `S17` A3 |
| GND | common ground | | `modem:38` |
| SIM holder | the season SIM (Jio or Airtel), contacts down per the holder's drawing | Insert with the box **off** | `ini` |
| Antenna | the 4G antenna, **screwed on before any power**, every time | | `modem:44-45` |

### 2F. Board B (ESP32-CAM, AI-Thinker) and the photo link

Board B has no secrets and no OTA. Its pins (`camB:41-59`, from the AI-Thinker layout) are inside the module; you wire only these:

| Board B pin | Goes to | Notes | Source |
|---|---|---|---|
| **5V** | output of **P-FET switch #1** (Board A GPIO16) | Board A powers Board B only for a photo. Never leave it on by hand while the modem is on (the firmware refuses: "G3") | `ctl:11`, `main:736` |
| **GND** | common ground | | `pl:16` |
| **U0T** (GPIO1) | Board A **GPIO18** | | `pl:14` |
| **U0R** (GPIO3) | Board A **GPIO19** through a **10 kΩ** | | `pl:15`, `cfg:20-23` |
| **IO0** | Board A **GPIO17** through a **1 kΩ** | HIGH = normal boot. For flashing, this wire is **off** and IO0 is jumpered to GND instead | `cfg:36` |
| microSD slot | the SD card, FAT32, 32 GB or smaller | Photos are also kept on the card in `/canopy` | `camB` startSD |
| Flash LED (GPIO4, white) | on board | held LOW by the firmware from the first line of `setup()` | `cap:41` |
| Status LED (GPIO33, small, active LOW) | on board | lit while the camera is healthy and a shot is running; off before sleep | `camB:59` |

The camera uses its U0 pins (also its flashing port). **Disconnect the U0T and U0R wires, and Board A's IO0 wire, before flashing the camera** (`pl:19-20`, `S18` S4). Putting them back is the last step of the flash.

### 2G. The sensors and where they sit

| Sensor | I2C address / pin | Where it goes | Source |
|---|---|---|---|
| BME280 | 0x76 or 0x77 | Radiation shield, **outside the box** | `sens:196`, `BOM` warning |
| SHT45 | 0x44 | In or below the DIY radiation shield | `sens:82`, `S17` F18 |
| MLX90614 | 0x5A | In a 25 mm tube pointing **straight up** | `sens:83`, `S17` F20 |
| ADS1115 | 0x48 | Inside the box | `sens:81` |
| DS18B20 canopy | 1-Wire, GPIO14 | In or below the shield | `sens:32`, `S17` F18 |
| DS18B20 soil | 1-Wire, GPIO14 | In the soil | `sens:32` |
| Leaf-grid plate #1 | GPIO25 → ADS A0 | At the canopy | `S17` table |
| Rain plate #2 | GPIO2 / GPIO35 | Open to the sky | `S17` table |
| Camera (Board B) | | On the bracket, 30 to 45° down at the canopy, no sky in frame | `S17` F19 |

**TVS diodes** go across each outdoor lead (leaf grid, DS18B20, the ports), stripe to the signal or + side, the other end to GND (`S17` B4). **Port connectors** (`S17` B4): pulse (GPIO32), analog (ADS A1), 1-Wire (GPIO14), and the I2C spur.

### 2H. The whole picture, as text

```
                    ┌──────────────────── BOARD A (ESP32-WROOM-32D) ────────────────────┐
  5 V rail ────────►│ VIN/5V                                                      GND   │◄──── GND (common)
                    │                                                                   │
  4 I2C sensors ◄───┤ GPIO33 (sensor power)                                             │
  SDA bus ◄────────►│ GPIO21                                        GPIO22 ◄───────────►│ SCL bus
                    │                                                                   │
  modem RXD ◄───────┤ GPIO26 (TX2)                                   GPIO27 (RX2) ◄─────┤ modem TXD
  modem DTR ◄───────┤ GPIO13                                                            │
  NPN→PWRKEY ◄──────┤ GPIO4                                                             │
  modem P-FET ◄─────┤ GPIO23                                                            │
                    │                                                                   │
  Board B P-FET ◄───┤ GPIO16                                                            │
  [1k] → B IO0 ◄────┤ GPIO17                                                            │
  [10k] → B U0R ◄───┤ GPIO19 (TX1)                                   GPIO18 (RX1) ◄─────┤ B U0T
                    │                                                                   │
  plate #1 excite ◄─┤ GPIO25                                                            │
  plate #2 power ◄──┤ GPIO2                                         GPIO35 ◄────────────┤ plate #2 AO
  pulse port ───────┤ GPIO32 (pull-up)                                                  │
  DS18B20 DATA ◄───►│ GPIO14  (4.7k to 3V3)                                             │
  TPL5010 DONE ◄────┤ GPIO15                                                    EN ◄────┤ TPL5010 RST
                    │                                              USB ────────────────► Mac
                    └───────────────────────────────────────────────────────────────────┘

  I2C bus (GPIO21/22) ── BME280 0x76/77 ── SHT45 0x44 ── MLX90614 0x5A ── ADS1115 0x48
  ADS1115: A0 plate #1   A1 (unused)   A2 battery ÷6   A3 panel ÷6

  BOARD B (ESP32-CAM):  5V ◄── P-FET #1    U0T ──► A GPIO18    U0R ◄── [10k] ◄── A GPIO19    IO0 ◄── [1k] ◄── A GPIO17
```

### 2I. Wiring order (do these in order; battery stays disconnected unless a step says so)

**2.1 [USER] Fit the fuse holder** on the battery **+** lead, as close to the battery terminal as it reaches. **Fuse OUT of the holder.**

Expect: the holder is in series with the + lead, fuse in your pocket.

**2.2 [USER] Controller and buck.** Wire battery → fuse holder → controller BAT; controller LOAD → buck input. **Do not connect the panel yet. Do not connect the battery yet.** Check the controller's load mode is 24 h, not dusk-to-dawn.

**2.3 [USER] Build the two switch boards** (`S17` A2): one for Board B (GPIO16), one for the modem (GPIO23). On each P-FET add a **10 kΩ from gate to source** (the supply side). If an NPN pulls the gate down, add a **10 kΩ from the NPN base to GND**. If your switch module already has these, measure: gate to source should read about 10 kΩ with the battery off.

**2.4 [USER] Buy or find the resistors** now: you need six 10 kΩ (two P-FET gates, up to two NPN bases, one GPIO19 series, plus spares), a 1 kΩ for GPIO17 → IO0, a 4.7 kΩ for the 1-Wire pull-up (and two more if your I2C breakouts have no pull-ups), and the 12 divider resistors (2 × (5 + 1) × 10 kΩ).

**2.5 [USER] Power-chain test with no boards connected** (this is `S17` C6 and `BOM` steps 3 and 4).

1. Put the **multimeter on DC volts** across the buck's output.
2. **Connect the battery. Fit the fuse last.**
3. Read the buck output.

Expect: **4.9 to 5.2 V**; adjust the buck's trim to 5.0 V. If it reads outside that, **fuse out, battery off**, and fix the buck. If anything smokes or gets hot: battery off at once.

4. Solder the **≥ 1000 µF capacitor across the buck's 5 V output** (stripe to GND). Re-measure: still 4.9 to 5.2 V.
5. **Fuse out. Battery off.**

**2.6 [USER] Wire Board A's power** (5 V rail to VIN/5V, GND to GND) but **leave the 5 V rail disconnected from the buck** until the continuity checks in 2K pass.

**2.7 [USER] Wire the I2C bus** (SDA GPIO21, SCL GPIO22, switched VCC GPIO33, GND) to the four sensors, with the sensors on short leads first. Set the BME280 and ADS1115 address pins (ADS ADDR to GND; the BME280 address is whichever your module gives, 0x76 or 0x77).

**2.8 [USER] Wire the ADS1115 inputs:** A0 to plate #1, A2 to the battery divider middle, A3 to the panel divider middle.

**2.9 [USER] Modem power capacitor** (`S17` A3). Look at the modem board near its VBAT / power input for a large electrolytic capacitor (a can marked `470µF` or `1000µF`). **Write its value down.** If there is none, or it is below 470 µF, fit a low-ESR 1000 to 2200 µF across VBAT and GND, observing polarity (stripe = minus).

**2.10 [USER] Wire the modem:** GPIO26 → RXD, GPIO27 → TXD, GPIO13 → DTR, GPIO4 → NPN → PWRKEY (if broken out), P-FET #2 output → modem power, common ground. **Insert the SIM with the box off. Screw the antenna on.**

**2.11 [USER] Wire Board B's links:** P-FET #1 output → 5V, GND, U0T → GPIO18, U0R ← 10 kΩ ← GPIO19, IO0 ← 1 kΩ ← GPIO17. Put the SD card in. For now leave this lead **unplugged at Board B** so you can flash it (Part 3 and Part 7).

**2.12 [USER] Wire the outdoor ports** (`S17` B4): 1-Wire (GPIO14, 4.7 kΩ to 3V3), pulse (GPIO32), analog (ADS A1), the I2C spur, plate #2 (GPIO2, GPIO35), plate #1 (GPIO25, ADS A0). Fit the **TVS diodes** across each outdoor lead.

**2.13 [USER] Wire the TPL5010:** DONE → GPIO15, RST → EN, supply per its datasheet.

**2.14 [USER] Wire the two voltage dividers** (battery on A2, panel on A3) as in 2B.

### 2J. Power-off continuity and polarity check (before the first power-up)

**Everything off: battery disconnected, fuse out, panel disconnected, USB unplugged.** Use the continuity (beep) range unless told otherwise. If any line below fails, **stop and fix it. Do not power up.**

| ☐ | Check | Expect | Source |
|---|---|---|---|
| ☐ | Battery **+** (after the fuse holder) to GND, at the board | **Not a short**: more than about 1 kΩ | `S17` B5 |
| ☐ | **ADS A2 to GND**, and **A3 to GND** | about **10 kΩ each** | `S17` B5 |
| ☐ | Each **P-FET gate to source** | about **10 kΩ** | `S17` A2 |
| ☐ | **5 V rail to GND** at Board A, Board B and the modem | not a short (more than about 1 kΩ) | check added by me (general practice) |
| ☐ | **3V3 to GND** on Board A | not a short | added |
| ☐ | **Capacitor polarity**: the stripe side of each electrolytic is on GND | confirm by eye and by the diode range (the − side goes to GND) | `BOM`, `S17` A3 |
| ☐ | **TVS orientation**: stripe on the signal or + side, other end GND | confirm by eye | `S17` B4 |
| ☐ | **Pin-by-pin**: from every GPIO in table 2C to its one destination | beeps to the intended pin only | check added by me |
| ☐ | **No unintended joins**: SDA to SCL; GPIO26 to GPIO27; GPIO18 to GPIO19; 5 V to GND; 3V3 to GND; GPIO16 to GPIO23; plate leads to each other | **no beep** on every pair | added |
| ☐ | **Battery polarity** at the fuse holder and at the controller BAT terminals | red lead on +, black on −, nothing reversed | `BOM` |
| ☐ | **Panel polarity** at the controller PV terminals | the panel's + on PV + (panel still disconnected) | `BOM` |
| ☐ | **FTDI** voltage jumper is on **5 V** | | `ini` (esp32cam) |
| ☐ | **SIM** is seated, **antenna** is screwed on | | `modem:44-45` |
| ☐ | **The lead to Board B** is **unplugged at Board B** | | `pl:19-20` |

### 2K. First power-on, with the boards (voltage checks only)

**2.15 [USER] Connect the 5 V rail to Board A only** (Board B's and the modem's switches stay off by design). Connect the **battery, fuse last**. Panel stays disconnected.

**2.16 [USER] Measure** the buck output with the multimeter, boards connected.

Expect: **4.9 to 5.2 V**. If it sags below 4.9 V with only Board A on, stop: disconnect the battery and recheck the wiring.

**2.17 [USER] Switch-default check (G13), `S17` C7.** Press and **hold** Board A's EN/RST button.

Expect: while you hold it, the modem's power LED is **off** and Board B is **off** (no LED, no warmth). Release it: both stay off until the firmware turns them on. Write down "pass" or "fail". If either switch turns a load on while EN is held: **fuse out, stop.** The 10 kΩ gate resistors (step 2.3) are missing or wrong.

**2.18 [USER] Disconnect the battery** (fuse out first, then the lead) and the 5 V rail from the boards. You will power them again in Part 5 with the USB cable attached.

- [ ] Wiring done, all checks in 2J ticked, 2.5 read 4.9 to 5.2 V, 2.17 passed. Modem capacitor value written down: ________ µF.


---

## Part 3. Mac setup: tools, bench venv, real keys, device key

Everything here is `[MAC]` unless marked. You never print a key.

**3.1 [MAC] Check the tools.**

```bash
python3 --version && git --version && ssh -V && pio --version
```

Expect: a Python 3 version, a git version, an OpenSSH version, and `PlatformIO Core, version ...`. If `pio` is missing, see 1B. If anything else is missing, install it before going on.

**3.2 [MAC] Check you are on the right branch.**

```bash
git -C ~/Project/worktrees/firmware-1-7 status -sb
```

```bash
git -C ~/Project/worktrees/firmware-1-7 log --oneline -3
```

Expect: `## firmware-1.7` (it may say `...origin/firmware-1.7` too), no modified files, and the log starts with the commit that added this guide (or `8e4b5dd READY: zero OPEN rows ...` if this guide is not committed yet). If the tree is dirty, stop and find out why. Do not use `git add -A` anywhere in this guide.

**3.3 [MAC] Make the Python environment ("the bench venv").** (`INS 18.2`) It holds only the tools' requirements: `cryptography`, `pytest`, `esp-idf-nvs-partition-gen`, `esptool 4.12.0` (`tools/requirements.txt`). It holds no keys.

```bash
python3 -m venv ~/agrisync-bench-venv
```

```bash
~/agrisync-bench-venv/bin/pip install -r ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/tools/requirements.txt
```

Expect: pip ends with `Successfully installed ...` and lists `esptool-4.12.0`. If not: `rm -rf ~/agrisync-bench-venv` and redo. Keep this venv for the whole job (see 12.2): it is needed for the field build and for any emergency fix later.

**3.4 [MAC] Run the host tests once** (`INS 6H` asks for it). It needs two Homebrew packages (`mbedtls@3`, not 4.x, and `openssl@3`) and PlatformIO's copy of ArduinoJson; `LOCAL.md` section 1 explains how to install them. This guide never uses `brew services`.

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate && bash test/run_all.sh 2>&1 | tail -5
```

(The venv from 3.3 matters here: the `keys`, `sign_release` and `mac_check` suites need `cryptography` and `pytest`.)

Expect: the last lines read `suites passed: 24, failed: 0` (`RDY` footnote a). If a suite fails, copy the `TEST FAILED:` line. Do not flash anything until it is understood.

**3.5 [MAC] Open the field shell** in a fresh Terminal window (do not reuse a window that held bench variables):

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
```

Expect: the prompt shows `(agrisync-bench-venv)`. Check the esptool version:

```bash
python -m esptool --help | head -2
```

Expect: a first line naming `esptool.py v4.12.0` (the version pinned in `tools/requirements.txt`).

**3.6 [MAC] Check the key folder does not exist yet.** (`INS 19.2`)

```bash
ls -d ~/agrisync-keys 2>&1
```

Expect: `No such file or directory`. If it exists: **STOP. Do not overwrite.** Someone made keys already. You may use them only if all three `keys.py check` runs in step 3.10 print `MATCH`.

> **Steps 3.7, 3.8 and 3.9 are yours alone.** You type them yourself. No assistant creates, reads or pastes a private key, now or later. If a chatbot is helping you, **never give it the contents of anything in `~/agrisync-keys/`**.

**3.7 [USER, MAC] Generate the keys.** (`INS 19.3`)

```bash
python tools/keys.py gen --out ~/agrisync-keys --settings
```

Expect: it writes `release_k1.pem`, `release_k2.pem`, `settings_priv.pem`, `settings_pub.pem` (private ones mode 600) and the public files `release_k1.pub.pem`, `release_k2.pub.pem` under `~/agrisync-keys/`. It refuses if K1 equals K2 and never overwrites a file. Check the file names only (never open them):

```bash
ls -l ~/agrisync-keys
```

If it fails midway: check the folder has no partial set, remove the empty or partial folder (never move files out by hand) and run it again.

**3.8 [USER] Back up `~/agrisync-keys/` offline, now.** (`INS 19.4`) Use an encrypted drive that is **not** the Mac. The private keys exist nowhere else; without them there is no emergency OTA. Plug the drive in, then copy:

```bash
mkdir -p "/Volumes/<drive>/agrisync-keys-backup" && cp -p ~/agrisync-keys/* "/Volumes/<drive>/agrisync-keys-backup/"
```

Prove the copy matches **without printing any key** (`cmp -s` prints nothing but a verdict; do not use `diff`, which would print key lines):

```bash
for f in ~/agrisync-keys/*; do cmp -s "$f" "/Volumes/<drive>/agrisync-keys-backup/$(basename "$f")" && echo "same $(basename "$f")" || echo "DIFFERENT $(basename "$f")"; done
```

Expect: `same` on all six files. If any says `DIFFERENT` or a file is missing: copy again. Eject the drive and put it somewhere safe that is not with the Mac.

**3.9 [USER, MAC] Write the public header, marked as FIELD keys.** (`INS 19.5`) Run it from the field shell, in the `firmware/synthetic_wifi` folder:

```bash
python tools/keys.py header --k1 ~/agrisync-keys/release_k1.pem --k2 ~/agrisync-keys/release_k2.pem --settings-pub ~/agrisync-keys/settings_pub.pem --field --out src/keys_pub.h --banner "// RELEASE KEYS: field season 2026-27"
```

Expect: `src/keys_pub.h` starts with the `RELEASE KEYS` banner (not `TEST KEYS`) and contains the line `#define AGRISYNC_KEYS_FIELD 1`. Check without opening any key file:

```bash
head -3 src/keys_pub.h && grep -n "AGRISYNC_KEYS_FIELD" src/keys_pub.h
```

If it is wrong: `git checkout -- src/keys_pub.h` restores the committed TEST header, then re-run the command.

**3.10 [MAC] Check the header matches the private keys, three times.** (`INS 19.6`)

```bash
python tools/keys.py check --pem ~/agrisync-keys/release_k1.pem --header src/keys_pub.h --name RELEASE_PUB_K1
```

```bash
python tools/keys.py check --pem ~/agrisync-keys/release_k2.pem --header src/keys_pub.h --name RELEASE_PUB_K2
```

```bash
python tools/keys.py check --pem ~/agrisync-keys/settings_priv.pem --header src/keys_pub.h --name SETTINGS_PUB
```

Expect: each prints `MATCH` and exits 0. If any one does not match: **STOP.** Redo 3.9. A mismatch means the box could never be given settings or OTA.

**3.11 [MAC] Commit only the public header.** (`INS 19.7`) You may also add `-- the header only` in the message. Never `git add -A`.

```bash
git add src/keys_pub.h
```

```bash
git status --short
```

Expect: `src/keys_pub.h` is the only staged path (`M ` in the first column). If another path is staged: `git restore --staged <that path>`.

```bash
git commit -m "keys: RELEASE public keys for the 2026-27 field season"
```

This is a local commit. You do not need to push it for anything in this guide. If you ever push it, push **only** the `firmware-1.7` branch and **never `main`** (see 12.10 for the exact command).

**3.12 [MAC] Make a NEW device key.** (`INS 19.8`) This rotates the burned HMAC secret (rule 5). It goes under `~/.agrisync/provision/`, outside git.

```bash
mkdir -p ~/.agrisync/provision
```

```bash
python tools/provision.py newkey ~/.agrisync/provision/esp32-smoke-01.hex
```

Expect: it writes a bare 64-hex key file with mode 0600 and prints no key. It refuses to overwrite a file and refuses any path inside git. If the file exists: **STOP and ask.** Do not overwrite a key that a box may already hold.

**3.13 [MAC] Record the key's fingerprint, not the key.** (`INS 19.9`) Write down the printed 64-character hash. You compare it with the Pi's in step 4.13.

```bash
python3 -c "import hashlib,sys;print(hashlib.sha256(open(sys.argv[1]).read().strip().encode()).hexdigest())" ~/.agrisync/provision/esp32-smoke-01.hex
```

Expect: a 64-hex-character hash. If it errors, the file is not a plain key file: make a new one with a new name in 3.12.

**3.14 [MAC] Put the Cloudflare Access token in a file.** (`INS 19.10`) The box sends the token only over HTTPS. Create the file from your password manager. **Do not paste it into chat. Do not type it on a command line.** The file is **exactly two lines: the token id, then the token secret** (`provision.py` docstring).

```bash
umask 077 && nano ~/.agrisync/provision/cf-access.txt
```

```bash
ls -l ~/.agrisync/provision/
```

Expect: mode `-rw-------` on both files. If the endpoint does not sit behind CF Access, the file is optional; if you have one, make it.

**3.15 [MAC] Wrap the new key into a fragment for the Pi, without printing it.** (`INS 19.13`)

```bash
python3 -c "import json,os,sys; k=open(sys.argv[1]).read().strip(); assert len(k)==64; int(k,16); fd=os.open(sys.argv[3],os.O_WRONLY|os.O_CREAT|os.O_EXCL,0o600); os.write(fd,json.dumps({sys.argv[2]:{'epoch':1,'key_hex':k}}).encode())" ~/.agrisync/provision/esp32-smoke-01.hex esp32-smoke-01 ~/.agrisync/provision/device-keys.new
```

Expect: no output; the new file has mode `-rw-------`. `FileExistsError` means a fragment is already there: look at it (`ls -l`), do not overwrite.

- [ ] Keys made, backed up offline (six `same` lines), header FIELD and committed, three `MATCH`, device key made, CF file made, fragment made.

---

## Part 4. Pi update: the `rootstock-2` branch, secrets, device record, `PROV_SEQ0`, OTA off

This is `PI_INSTALL.md` steps 1 to 9 with the extra key rules from `INSTALL.md` 6B and 6C. The Pi's code is checked out as a **detached commit on purpose** (`PI 2`): the Pi is pinned to exactly one commit and nothing moves it by accident.

**The one rule above the rest** (`PI` header): the API is stopped for a short time in step 4.14 (30 to 60 seconds). From the moment you stop it, never stop partway. Finish with the restart, or run the rollback (`PI 11`). The box keeps its readings queued while the API is down.

**Never pull power on the Pi that boots from an SD card** (rule 4). All of Part 4 is `[PI]` over SSH unless it says `[MAC]`.

**4.1 [PI] Prerequisites** (`PI` "Prerequisites").

```bash
python3 --version
python3 -c "import venv, ensurepip"
docker ps --format '{{.Names}}' | grep -x mongo
```

Expect: Python **3.11 or newer**, no output from the second command, and `mongo`. If the second errors: `sudo apt install python3-venv`. If the Mongo container has another name, use that name wherever this guide says `mongo`.

**4.2 [PI] Set the variables** (every new SSH session; `PI` "Set these once"):

```bash
export D=esp32-smoke-01
export SHA=070f5fd12887a475f8c953a66854f32c58322588
export APP=$(systemctl cat agrisync-api | sed -n 's/^WorkingDirectory=//p')
echo "$APP"; ls "$APP/.env"
systemctl cat agrisync-api | grep -E '^User='
export PY=$APP/.venv/bin/python
```

Expect: an app folder path (for example `/home/pi/AgriSync`), `.env` listed there, and the service user. **Never open or print `.env`.** If `APP` is empty or has no `.env`: STOP and ask. (`SHA` is the full commit of `rootstock-2` this guide was written against. If a later commit is announced, use that one instead and say so in your notes.)

**4.3 [PI] Take a database backup and prove it restores** (`PI 1a`, `1b`).

```bash
cd "$APP"
bash scripts/backup_mongo.sh
ls -lh ~/agrisync-backups | tail -3
```

Expect: a line `... wrote .../agrisync-backups/agrisync-YYYYMMDD-HHMM.archive.gz (NNM)` and a non-zero file. If `No such container: mongo`: find the real name with `docker ps`.

```bash
LATEST=$(ls -t ~/agrisync-backups/agrisync-*.archive.gz | head -1)
docker exec -i mongo mongorestore --archive --gzip \
  --nsFrom='agrisync.*' --nsTo='restorecheck.*' < "$LATEST" 2>&1 | tail -3
docker exec mongo mongosh --quiet --eval '
  print("live readings:    " + db.getSiblingDB("agrisync").readings.countDocuments({}));
  print("restored readings:" + db.getSiblingDB("restorecheck").readings.countDocuments({}));'
```

Expect: the two counts match (the restored one may be smaller only by readings that arrived in the last few minutes). If the restored count is 0 or far lower, the backup is bad: **stop**. Then drop the scratch database:

```bash
docker exec mongo mongosh --quiet --eval 'db.getSiblingDB("restorecheck").dropDatabase()'
```

**4.4 [PI] Back up the current code and write down where it is** (`PI 1c`). The tarball contains `.env` (secrets): keep it mode 600.

```bash
cd "$APP"
BEFORE=$(git rev-parse HEAD)
BRANCH=$(git symbolic-ref -q --short HEAD || true)
echo "BEFORE=$BEFORE"; echo "BRANCH=${BRANCH:-<detached>}"
tar --exclude=.venv -czf ~/agrisync-code-$(date +%Y%m%d-%H%M).tar.gz -C "$(dirname "$APP")" "$(basename "$APP")"
chmod 600 ~/agrisync-code-*.tar.gz
ls -lh ~/agrisync-code-*.tar.gz
```

Expect: a 40-character commit and a branch name (or `<detached>`). **Write both down on paper.** They are your rollback target. If `tar` says "file changed as we read it", run it again.

**4.5 [MAC] Copy the dump off the Pi** (`PI 1d`). One copy on the Pi is not a backup.

```bash
mkdir -p ~/agrisync-offpi
scp "<user>@<pi>:agrisync-backups/agrisync-*.archive.gz" ~/agrisync-offpi/
scp "<user>@<pi>:<APP>/data/acks.log" ~/agrisync-offpi/ 2>/dev/null || echo "no acks.log yet (fine on a first install)"
```

Expect: the dump is listed in `~/agrisync-offpi/`. Keep the copies until the install has been healthy for a week.

**4.6 [PI] Get the code onto the Pi, as a detached commit** (`PI 2`). **Never run `deploy/update.sh` for this install**: it cannot pin a commit.

```bash
cd "$APP"
git status --short | grep -v '^??' | grep -v ' data/field_log.csv$'
git fetch origin
git checkout --detach $SHA
git log -1 --format='%H %s'
```

Expect: **no output from the status line**, then the full `SHA` and its subject line (`docs: PI_INSTALL known issues state what is done and what is open`). That `git log -1` line is how you confirm the right code is on the Pi. If `git status` lists any other modified tracked file: someone changed code by hand, **stop and ask**. If `git checkout` refuses because of `data/field_log.csv`: stop and ask (never `git checkout -f` or `git reset`: that file is the field notebook). If it says `reference is not a tree`: the commit is not on GitHub: run `git fetch origin rootstock-2` once more, and if it still fails, ask for the branch to be pushed. `.env`, `data/` and the backups are untracked and not touched.

Check the commit has the 1.7 pieces:

```bash
git cat-file -t $SHA
git ls-tree -r --name-only $SHA | grep -E '^scripts/(settings|release|sign_release|publish_firmware)\.py$|^src/box/(settings|ota|photos)\.py$'
```

Expect: `commit`, then seven file names (`scripts/publish_firmware.py`, `release.py`, `settings.py`, `sign_release.py`, `src/box/ota.py`, `photos.py`, `settings.py`).

**4.7 [PI] Build the new Python environment beside the old one** (`PI 3`). Nothing stops yet.

```bash
cd "$APP"
if [ -e .venv-old ] || [ -e .venv-new ]; then echo "STOP: .venv-old or .venv-new already exists. Ask before going on."; else
  python3 -m venv .venv-new
  .venv-new/bin/pip install --require-hashes -r requirements.lock
fi
```

Expect: pip ends with `Successfully installed ...`. If it says `THESE PACKAGES DO NOT MATCH THE HASHES`, do not work around it: stop and ask. If it printed `STOP`, a previous attempt left a folder: stop and ask (do not delete it yourself).

```bash
.venv-new/bin/python -c "from main.app import create_app as a; a(); from dashboard.app import create_app as d; d(); print('api and dashboard load')"
.venv-new/bin/pip list 2>/dev/null | grep -iE '^(gunicorn|cryptography|pymongo) '
export PY=$APP/.venv-new/bin/python
```

Expect: `api and dashboard load` and three package lines. If the load check fails, nothing has been stopped: tell your helper, and go to `PI 11` to put the checkout back. `PY` now points at the new environment until step 4.14.

**4.8 [PI] Mongo: check it listens only on loopback, then create the 1.7 indexes** (`PI 4`).

```bash
docker exec mongo mongod --version | head -1
ss -ltnp | grep 27017
```

Expect: a version line and `127.0.0.1:27017`, **nothing** on `0.0.0.0:27017` or `[::]:27017`. If `ss` shows `0.0.0.0` or `[::]`, Mongo is open to the network with no password: **stop** and follow `PI 4a` (re-publish on loopback; Docker bypasses `ufw`, so `ufw deny` does not help).

```bash
cd "$APP"
$PY - <<'PY'
from pymongo import MongoClient
from src.config import Config
from src.db import ensure_box_indexes
db = MongoClient(Config.MONGO_URI, serverSelectionTimeoutMS=3000).get_default_database()
ensure_box_indexes(db)
for c in ("readings", "quarantine", "lost", "photos", "box_alerts"):
    print(c, sorted(db[c].index_information()))
PY
```

Expect: five lines. `readings` and `quarantine` list `device_id_1_seq_1`; `lost` lists `device_id_1_from_1_through_1`; `photos` lists `bytes_1` and `captured_at_-1`; `box_alerts` lists `device_id_1_kind_1_day_1_seq_1`. If it raises `ServerSelectionTimeoutError`, Mongo is down or `MONGO_URI` is wrong; if `DuplicateKeyError`/`IndexOptionsConflict`, stop and send the message unedited to your helper. Re-running is safe.

**4.9 [PI] Folders and `.env` lines** (`PI 5a`).

```bash
install -d -m 0700 -o "$(id -un)" ~/agrisync-secrets
install -d "$APP/data" "$APP/data/canopy"
touch "$APP/data/acks.log"
ls -ld ~/agrisync-secrets "$APP/data/canopy" "$APP/data/acks.log"
echo "$HOME/agrisync-secrets"; echo "$APP/data/acks.log"; echo "$APP/data/canopy"
df -h "$APP/data"
```

Expect: `drwx------` on the secrets folder, the three full paths printed, and free space (the photo store may use up to 20 GB). If you are not the service user, `chown` these to that user. Then add these three lines to `.env` **by hand** (`nano "$APP/.env"`; nothing prints `.env` for you), with the full paths printed above (a service does not expand `~`):

```
ROOTSTOCK_SECRETS_DIR=<full path to agrisync-secrets>
ACKS_LOG=<full path to acks.log>
PHOTO_DIR=<full path to canopy>
```

Optional: `PHOTO_STORE_ROOT`, `PHOTO_QUOTA_GB` (default 20), `FIRMWARE_DIR`. A `.env` change needs the restart in step 4.14.

**4.10 [PI] Is there an old bench entry on the Pi?** (`INS 19.12`) Look without printing secrets.

```bash
ls -l ~/agrisync-secrets/
```

```bash
$PY -c "import json,os;d=json.load(open(os.path.expanduser('~/agrisync-secrets/device-keys.json')));print(sorted(d))"
```

Expect: you now know which device ids have entries. A `FileNotFoundError` traceback only means there is no `device-keys.json` yet: that is fine. If `esp32-smoke-01` is already listed, or `settings-key.pem` already exists, you do the fingerprint rule below; otherwise skip 4.11.

**4.11 [BOTH] The bench-entry fingerprint rule** (`INS 19.14`). **Only if 4.10 showed an entry for `esp32-smoke-01`, or `settings-key.pem` exists.** The rule: replace an entry only if its sha256 matches a bench file you hold. Otherwise STOP: it may be the live key of a real box.

On the Mac, fingerprint the bench device key and the bench settings private key (only hashes are printed; if you have no `~/agrisync-bench-keys` yet because Part 6 has not run, then **any** existing entry is not yours to replace: **STOP and ask**):

```bash
python3 -c "import hashlib,sys;print(hashlib.sha256(open(sys.argv[1]).read().strip().encode()).hexdigest())" ~/agrisync-bench-keys/bench.hex
```

```bash
shasum -a 256 ~/agrisync-bench-keys/<the bench settings private key file>
```

On the Pi:

```bash
$PY -c "import hashlib,json,os;d=json.load(open(os.path.expanduser('~/agrisync-secrets/device-keys.json')));print(hashlib.sha256(d['esp32-smoke-01']['key_hex'].encode()).hexdigest())"
```

```bash
sha256sum ~/agrisync-secrets/settings-key.pem
```

Expect: the Mac and Pi hashes are identical for each pair. Then the Pi holds the bench copy and it is safe to replace. If either pair differs: **STOP.**

**4.12 [MAC, PI] Copy the new device key and the settings key to the Pi, then merge** (`INS 19.15`, `PI 5b`, `5c`). The settings key is the **one** private key that goes to the Pi: the Pi signs the box's settings with it (`HAND` §4). **The release private keys (`release_k1.pem`, `release_k2.pem`) never go to the Pi.**

First, on the Pi, back up what is there:

```bash
cp -p ~/agrisync-secrets/device-keys.json ~/agrisync-secrets/device-keys.json.pre-1.7.bak 2>/dev/null; ls -l ~/agrisync-secrets/
```

On the Mac, copy as **new names** (never `scp` over a live file):

```bash
scp ~/.agrisync/provision/device-keys.new <user>@<pi>:agrisync-secrets/device-keys.new
```

```bash
scp ~/agrisync-keys/settings_priv.pem <user>@<pi>:agrisync-secrets/settings-key.pem.new
```

On the Pi, merge the device entry (this replaces an entry only after 4.11 passed or there was nothing to compare):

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

Expect: the printed dict shows `(1, 64)` for `esp32-smoke-01` (never the key itself); both files are `-rw-------`; no `.new` file is left. If wrong: restore with `cp -p device-keys.json.pre-1.7.bak device-keys.json`.

**4.13 [MAC, PI] Prove the fingerprints now match the real keys** (`INS 19.16`).

On the Mac:

```bash
python3 -c "import hashlib,sys;print(hashlib.sha256(open(sys.argv[1]).read().strip().encode()).hexdigest())" ~/.agrisync/provision/esp32-smoke-01.hex
```

```bash
shasum -a 256 ~/agrisync-keys/settings_priv.pem
```

On the Pi, the same two commands as in 4.11 (device key hash and `sha256sum ~/agrisync-secrets/settings-key.pem`).

Expect: both pairs are identical. If not: redo 4.12.

**4.14 [PI] Read `PROV_SEQ0`, register the device, switch OTA off, swap the environment, restart.** This is one block. **Do not stop partway** (see the rule at the top of Part 4).

*a) Read `PROV_SEQ0`* (`INS 19.17`, `PI 6b`). The Pi's `next_seq` is the first seq the box will send. **Never use `ack_through + 1`.**

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

Expect: a line `next_seq (PROV_SEQ0): N`. **Write N on paper as PROV_SEQ0.** If it says `no such device`, then `PROV_SEQ0 = 1`. If `q_unacked` is above 0, that is old data the box never sent (it was dumped in Part 1C); read `box_status` once more and take N from the fresh output.

*b) Look at the device record first* (`PI 6a`):

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.devices.findOne({_id: "'"$D"'"}))'
```

- `null`: the next command creates it.
- A legacy `protocol` (the old 1.6 box is at the desk, not in the field): go on. The next command flips it, and the Pi then **refuses the old shared secret**. That is the intent. **Write the old values down** so you can undo.
- If that box is in the field right now with a legacy protocol: **STOP** (`PI 6a`).

*c) Write the record.* Replace `N` with your PROV_SEQ0:

```bash
docker exec mongo mongosh --quiet agrisync --eval 'const D = "'"$D"'", PROV_SEQ0 = N; printjson(db.devices.updateOne({ _id: D }, { $set: { protocol: "1.7", key_id: "e1", key_epoch: 1, status: "active", seq_base: PROV_SEQ0 - 1 } }, { upsert: true })); printjson(db.devices.findOne({ _id: D }));'
```

Expect: `acknowledged: true`, `protocol: '1.7'`, `status: 'active'`, `key_epoch: 1`, and `seq_base` equal to **PROV_SEQ0 minus 1**. A wrong `seq_base` shows up later as a stuck `ack_through` or a permanent `missing` range: fix it by running this command again with the right N. Undo: `db.devices.deleteOne({_id: D})` if it was created, or restore the old `protocol` and `$unset` the three new fields if it existed.

*d) OTA off for the season, both switches* (`PI 7`, `INS 19.19`). Edit `.env` **by hand** so the line exists exactly:

```
OTA_ENABLED=0
```

```bash
grep -E '^OTA_ENABLED=' "$APP/.env"
```

Expect: `OTA_ENABLED=0`. Then the per-device switch:

```bash
cd "$APP" && $PY -m scripts.settings --device $D set ota_enabled=0 --why provision
cd "$APP" && $PY -m scripts.settings --device $D show
```

Expect: `set` prints `esp32-smoke-01: ota_enabled=0; a new signed seq goes out on the next reply`. `show` prints `signed seq:`, `applied seq:`, `ota_enabled override: 0 (set)`, `global OTA_ENABLED: 0`. Exit codes: 1 means no such device or not protocol 1.7 (redo step c), 3 means the database cannot be reached.

*e) Swap the environment and restart* (`PI 8`):

```bash
systemctl is-enabled agrisync-api agrisync-dashboard
docker inspect mongo --format '{{.HostConfig.RestartPolicy.Name}}'
```

Expect: `enabled` twice and `unless-stopped` or `always`. If not: `sudo systemctl enable agrisync-api agrisync-dashboard` and `docker update --restart unless-stopped mongo`. Now:

```bash
cd "$APP"
sudo systemctl stop agrisync-api agrisync-dashboard
mv .venv .venv-old && mv .venv-new .venv
export PY=$APP/.venv/bin/python
sudo systemctl daemon-reload
sudo systemctl start agrisync-api
sleep 5
curl -fsS localhost:5000/health ; echo
curl -fsS localhost:5000/health/db ; echo
sudo systemctl start agrisync-dashboard
systemctl is-active agrisync-api agrisync-dashboard
journalctl -u agrisync-api -n 30 --no-pager
```

Expect: `{"service":"agrisync-api","status":"ok"}`, `{"db":"reachable","status":"ok"}`, `active` twice, and the log contains `mongo indexes ready` and no tracebacks. If `/health/db` says `unreachable`: `docker ps`, start the container. If a unit says `failed`: `journalctl -u agrisync-api -n 80 --no-pager`. If you cannot fix it in a minute, follow `PI 11` (roll back).

**4.15 [PI] Check the route from outside, too.** (`PI 8`) A `curl` from the Pi only proves the service is up. The box reaches the Pi through your tunnel or reverse proxy at the ingest host (the firmware's `CELL_HOST` is `ingest.agrisync.tech`, `ini` comment). Check that route from a machine that is not the Pi (for example, your Mac): `curl -si https://ingest.agrisync.tech/health | head -3`. The exact public path your tunnel exposes is NOT IN SOURCES: if that URL is not the one you use, test the one you do use.

**4.16 [PI] First `pi_check`** (`PI` "Final step"). The box is not on yet, so `LAST`, `SEQ`, `PHOTO` and `SETTINGS` may FAIL or SKIP. That is expected for now; every other line should PASS.

```bash
cd "$APP" && bash tools/pi_check.sh --device "$D"; echo "exit code: $?"
```

Expect: one line per check (`PASS`, `SKIP` or `FAIL <ID> <text> -- fix: <hint>`), then a `PI_STATE ...` line and `RESULT PASS` or `RESULT FAIL n_fail=<n>`. **Copy the `PI_STATE` line**: you paste it into `mac_check.sh` in Part 7. `K1FP`/`K2FP` and `BIND` show as `-`/SKIP on the Pi: normal (the Pi holds no OTA key). Part 8 explains every ID.

- [ ] Pi on commit `070f5fd…`, backups made and copied off the Pi, secrets placed, device record has `seq_base = PROV_SEQ0 − 1`, `OTA_ENABLED=0` both switches, health checks pass. **PROV_SEQ0 = ________** (on paper, not in this file).


---

## Part 5. The desk image: first power-up of the firmware, switch tests, measurements

This is Task 17 parts D and E (`INS 4`, `S17`). The image you flash here is a **desk image** with `PROV_SEQ0=1`. It has **no device key**, so the modem stays off and nothing posts anywhere. Part 7 erases all of it before the field image goes on. That is why `PROV_SEQ0=1` is right here and **only** here.

**5.1 [USER] Connect Board A to the Mac by USB, and only Board A.** Close any open serial monitor. The Pi stays out of this: rule 2. Board B's lead may stay connected (Board B stays off until you send `B`).

Find the port:

```bash
ls /dev/cu.usbserial* /dev/cu.SLAB* /dev/cu.wchusb* 2>/dev/null
```

Expect: one port. Use it as `<PORT>` wherever a step needs it. No port: bad (charge-only) cable, or a missing USB driver for your board's serial chip (the chip type is NOT IN SOURCES: look at the chip near the USB socket).

**5.2 [USER] Connect the battery (fuse last), with the USB cable still attached. Panel stays disconnected.** The project's bench steps assume the USB cable and the battery are both connected at the same time (`S18` B6 says a power cut means pulling "both"), so that is how it is described here. If your dev board has no protection between its USB 5 V and VIN pins and you are unsure, flash first with the battery disconnected, then connect the battery for 5.6 onward.

**5.3 [MAC] Build and flash the desk image.** `esp32dev` is the field environment. It **refuses** a TEST header, a missing `AGRISYNC_KEYS_DIR`, and a missing `PROV_SEQ0` or `CELL_APN` (`INS 6A`, `ini`). You made the real header in 3.9, so it builds. In the **field shell**:

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
```

```bash
unset BENCH_FAULT BENCH_CELL_HOST WIFI_SSID WIFI_PASSWORD PI_HOST
```

```bash
export PROV_SEQ0=1 CELL_APN=jionet FW_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01 AGRISYNC_KEYS_DIR=~/agrisync-keys
```

Use `CELL_APN=airtelgprs.com` for an Airtel SIM (`ini`).

```bash
pio run -e esp32dev -t upload
```

Expect: the build prints `build_env.py: esp32dev FIRMWARE_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01` with **no `***`**, and ends with `SUCCESS`. If the banner says `(default: ... unset)`, you forgot an `export` above. If the build stops with a keys message (FIELD marker, TEST key, or no match with `AGRISYNC_KEYS_DIR`): the safety is working; redo 3.9 and 3.10, never edit the check. If it stops on `PROV_SEQ0` or `CELL_APN`: export it. If upload fails to connect: close any serial monitor, use a data cable, plug in only one board, and hold the BOOT button on the board while it says `Connecting...`.

**5.4 [MAC] Open the serial monitor and read the status.**

```bash
pio device monitor -b 115200
```

(`monitor_rts`/`monitor_dtr` are off in `platformio.ini` so opening the monitor does not reset the board.) Press the board's EN button once if you want to see the boot lines. Expect lines like these (values differ):

```
[boot] heap <n> -> <n> after BT release
[boot] light sleep ...
[seq] first boot: seq starts at PROV_SEQ0 1
[key] NO DEVICE KEY in ps17: provision it at the desk (the modem stays off)
[boot] esp32-smoke-01 fw 1.7.0 hw phytoplex-a-wroom32d core <v> idf <v> boot <n> reset <reason> prev up_s <s>
[boot] modem gate <mV> mV, hold <ms> ms; trial no; key MISSING; modem identity printed at first power-up
```

(`main:1487-1595`.) The `[key] NO DEVICE KEY` and `key MISSING` lines are **correct** on the desk image. Now type `?` and press Enter. **Never type `C` or `c`.**

```
esp32-smoke-01  fw 1.7.0  core <v>  idf <v>  boot <n>  up_s <s>  reset <reason>
modem: off  IMEI ?  ICCID ?  fw ?  rssi <n>  steps <json>
time: tq <none|synced|holdover|stepped>  src <none|cntp|nitz|date>  age <s>  epoch <n>  net <0|1>
power: state <0-3>  rest <mV> mV  raw batt <mV> panel <mV> mV  gains 1.0000 1.0000  gate <open|closed> (<mV> mV)
settings: seq <n> interval <s> upload <s> (eff <s>/<s>) batch <n> ota <0|1>
queue: unacked <n> held <n> dropped <a>/<b> seq <oldest>..<newest> skipped <n>  last seq <n>
photo: set aside this boot <n> (latest in /photo/bad.q)
cam: state <ok|dead|...>  frame f=<4..12>  floor <hit|no>  last shot min <n>
health: twdt <ok|OFF>  crash <none|pending>  dump-erase <ok|FAILED>  guard <none|...>  trial <no|active> mask <n>  ota_state <null|...>  ota <...>
loads: cam <0|1> modem <0|1>  key <stored|MISSING>  heap <n> min <n>
```

(`main:1277-1312`.) On the desk image expect: `fw 1.7.0`, `modem: off`, `time: tq none ... net 0` (no modem, so no network time), `gains 1.0000 1.0000`, `settings: seq 0 interval 300 upload 900 ... batch 12 ota 0` (the defaults, `set:64-71`), `twdt ok`, `loads: cam 0 modem 0  key MISSING`. If `twdt OFF` shows: tell your helper; the task watchdog failed to start. If you see nothing at all: wrong port, or the board is stuck in bootloader mode (`waiting for download`): see 5.10.

**5.5 [MAC] Read every sensor with the `D` dump.** The firmware samples every **300 s** by default (`set:64`) and keeps each record in its flash queue even with no key. Wait **at least 6 minutes** after a boot, then in the monitor type `D` and press Enter. It pauses the sampler, prints every held record, then resumes. It **deletes and changes nothing**.

Expect:

```
--- queue dump ---
<8 hex digits><TAB>{"device_id":"esp32-smoke-01","firmware":"1.7.0", ... "sens":{...} ...}
--- <n> records ---
```

To read one record nicely: select one line in the Terminal, copy it, then in a **second** Terminal run:

```bash
pbpaste | cut -f2 | python3 -m json.tool
```

Every field is always present; an absent or failed sensor is `null`, never zero (`rec`, header of `record.h`). The full meaning of each field is in Part 7C. For the desk, check:

| ☐ | Check | Pass |
|---|---|---|
| ☐ | `sens` | every entry (`bme`, `sht`, `ads`, `mlx`, `canopy`, `soil`, `rain`) is `"ok"`, or `"absent"` for a part you did not fit |
| ☐ | `air_temp_c` against `sht_temp_c` | within 0.5 °C (`INS` R2) |
| ☐ | `humidity_pct` against `sht_rh_pct` | within 3 % RH (`INS` R2) |
| ☐ | `pressure_hpa` | a plausible air pressure (the Pi rejects anything outside 850 to 1080, `reg`) |
| ☐ | `canopy_temp_c` against `sht_temp_c` | within 0.5 °C (`INS` R2) |
| ☐ | `battery_v`, `panel_v` | battery near what your multimeter says (calibrate in 5.9); panel near 0 with the panel off |
| ☐ | `rain_wet` | 0 when dry; goes towards 1 with a water drop on plate #2 |
| ☐ | `leaf_wet_mv` | a number between 0 and 3300 that changes when you mist plate #1 (which direction is NOT IN SOURCES: just note dry and wet values) |
| ☐ | `rain_tips` | `null` until the first tip. Touch a wire from GPIO32 to GND once: the next record shows `1` (a falling edge counts, 200 ms debounce, `sens:322`, `health.h`) |
| ☐ | `sky_temp_c`, `ir_amb_c` | at the desk both are about room temperature (the MLX sees the ceiling) |
| ☐ | `soil_kpa` | always `null` in 1.7 (Watermark not fitted/read) |

If a sensor is `suspect`, `dead` or `absent` when it should be `ok`: check its wiring in 2C/2G and its supply (GPIO33). A sensor that fails is retried by the recovery ladder; an absent or dead one is re-probed once an hour (`sens:43-46`).

**5.6 [MAC, USER] Modem switch test** (`S17` step 11). In the monitor type `M` and Enter.

Expect: the modem's power LED changes state and the monitor prints `M: modem supply ON (comms held 10 min)`. Type `M` again: `M: modem supply OFF ...` and the LED changes back. If the modem is on while the SIM is **out** or the antenna is **off**, turn it off again at once. If `M` does nothing: check the P-FET wiring and its 10 kΩ resistor (2.3). If the LED does the **opposite** of the text (on when it says OFF), the P-FET stage inverts: **do not edit the firmware**. Stop and ask (`modem:96-99`: the code assumes ON = HIGH).

**5.7 [MAC, USER] Board B switch test** (`S17` step 12). Type `B` and Enter.

Expect: `B: Board B supply ON (comms held 10 min)` and Board B's LED lights. `B` again: `B: Board B supply OFF ...`, LED off. If the modem is on you get `B: refused, the modem is on (G3)`: send `M` first. The camera and modem are **never** powered together (G3). Close the monitor with `Ctrl-C`.

**5.8 [USER] Measurements** (`S17` E14 to E16, `INS 17.4`). Use a multimeter **in series** on the DC current range (the correct jack for the current you expect: start on the 10 A range, then move down if the reading is small; putting the meter on a current range across a battery is a short circuit). Write each number down.

| ☐ | Measurement | How | Write here |
|---|---|---|---|
| ☐ | **Buck idle draw** | Buck output disconnected. Current into the buck from 12 V, times the battery voltage | ______ mW |
| ☐ | **Night current** | Everything connected, box idle (no upload running, camera off). Current at the battery **+** lead | ______ mA |
| ☐ | **Board feed A** | Repeat the night-current measurement with the board fed from the controller's USB 5 V output | ______ mA |
| ☐ | **Board feed B** | Repeat it with the board fed from the buck | ______ mA |

**Keep whichever feed is lower** (`S17` E16). The night current feeds the "3-day fog" estimate in the checklist: if the battery cannot last 3 days at that current, `INS 6H` says buy the LiFePO4 now.

**5.9 [MAC, USER] Battery and panel calibration** (`S17` E17, `INS` 6H and `RDY` T10). Reconnect the monitor (`pio device monitor -b 115200`) and type `K`. It prints:

```
K: raw now batt <mV> panel <mV>. Type: b|p rawA meterA rawB meterB (mV)
```

You give it **two points** for one channel, on **one line**: `b` or `p`, then the raw value the box reads and the value your multimeter reads, for point A, then the same for point B.

1. Point A: read `raw batt` from the `K` line, and **at the same moment** read the battery terminals with the multimeter (in mV).
2. Point B: the battery on the charger or the panel in sun (a different voltage), read both again.
3. Type the line, for example `b 12080 12130 13720 13810`, and Enter (your numbers, not these).

Expect: `K: battery gain <1.0xxx> saved`. The gain must be between 0.8 and 1.2 (`pw:63-69`); otherwise `K: points refused`. If `K: bad input`: check you typed 5 values. Repeat with `p` and the panel's raw and meter values. After it, `?` shows the new `gains` line. Then compare `battery_v` and `panel_v` in the next `D` dump with the meter: they must agree within **50 mV** (`INS` R2). **First time you read the panel in full sun, also measure the ADS1115's A3 pin to GND: it must stay below 3.6 V (2D).**

If a reading is wildly different from the meter before calibration (more than about 20 %), the divider is wrong (not 5 × 10 kΩ over 10 kΩ), or A2 and A3 are swapped: fix the wiring, not the gain.

**5.10 [USER] Boot strap check, five power cycles** (`S17` C8, `RDY` row "Boot strap check"). Five times, about 10 s apart: **disconnect USB and the battery lead**, wait 10 s, **reconnect the battery then USB**, wait 10 s, open the monitor and type `?`.

Expect each time: the board answers `?`, `reset poweron`, and the `boot` counter is one higher. **Never** the line `waiting for download` and never silence. Tell yourself: 5/5 or the count. If one cycle fails to boot: a strap pin is held wrong at reset (GPIO2, GPIO12, GPIO15 are the ones the code warns about, `cfg:7-9`): disconnect the TPL5010 DONE wire and the rain plate #2 power wire and retest; fix what pulls the pin.

- [ ] Desk image flashed, `?` read, `D` shows every sensor `ok`/`absent`, `M` and `B` switch on and off, 5/5 boot cycles, calibration saved, four measurements written down.

---

## Part 6. Bench test B1 to B16 (Task 18)

`INS 5`, `S18`. About four to five days. The box runs on your **home Wi-Fi** against a **mock server on the Mac** (Part A of the sheet), then over its **own modem** (Part B). Bench builds use their own throwaway checkout and keys so the real branch stays clean. **Never plug the box into the Pi in this part** (`S18` header). Every case ends in a pass line you check yourself and tick.

**Rules that apply all through Part 6:** never send `C`/`c`; close the monitor (`Ctrl-C`) before any upload or `esptool` command; the Wi-Fi password is read without echo and never printed; if the Wi-Fi name has a space or a quote mark, use another network; **OTA cases B1 to B8 run only 09:00 to 15:00 IST with the battery resting at 12.4 V or more** (charger on or battery full). Outside that window or below that voltage the box waits and does not download: that is correct behaviour, not a failure.

Two Terminal windows: **Terminal 1** = the mock server; **Terminal 2** = builds, the serial monitor and checks.

**6.1 [MAC] Make the bench checkout.** (`INS 18.1`)

```bash
git -C ~/Project/worktrees/firmware-1-7 worktree add --detach ~/Project/worktrees/bench-1-7 firmware-1.7
```

Expect: `HEAD is now at <sha>`. If the folder exists: `git -C ~/Project/worktrees/firmware-1-7 worktree remove --force ~/Project/worktrees/bench-1-7`, then repeat.

In every new Terminal for Part 6, first run:

```bash
cd ~/Project/worktrees/bench-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
```

**6.2 [MAC] Make the throwaway bench keys** (never used in the field, `INS 18.3`).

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

Expect: `release_k1.pem`, `release_k2.pem`, `settings_priv.pem`, `settings_pub.pem` and `bench.hex` exist in `~/agrisync-bench-keys`, and `src/keys_pub.h` **in the bench checkout** starts with `// BENCH KEYS`. This touches only the bench checkout, never `~/agrisync-keys`. If it fails: `rm -rf ~/agrisync-bench-keys` and redo.

**6.3 [USER, MAC] Flash Board B for the bench** (`INS 18.4`, `S18` S4). Board B has no USB port. **Battery disconnected. Unplug Board B's lead from Board A** (or lift Board B out) so only the FTDI talks to it: the photo link shares the flashing port (`pl:19-20`).

1. FTDI voltage jumper to **5 V**.
2. FTDI **5V → Board B 5V**, **GND → GND**, **FTDI TX → Board B U0R**, **FTDI RX → Board B U0T** (TX and RX cross over).
3. A jumper from Board B **IO0 to GND**.
4. Plug the FTDI into the Mac.

```bash
cd ~/Project/worktrees/bench-1-7/firmware/esp32cam_capture && pio run -t upload
```

Expect: the output ends with `SUCCESS`. Then **remove the IO0 jumper, press Board B's RST, unplug the FTDI, put the SD card in and put Board B back on Board A's lead.** If it fails: IO0 not grounded, FTDI not on 5 V, or TX/RX not crossed. A failed upload leaves Board B blank, which is safe to re-flash.

**6.4 [MAC] Set the build settings for this Terminal** (`INS 18.5`). Terminal 2:

```bash
read -r "WIFI_SSID?WiFi name: "; export WIFI_SSID
```

```bash
read -rs "WIFI_PASSWORD?WiFi password: "; echo; export WIFI_PASSWORD
```

```bash
export PI_HOST=$(ipconfig getifaddr en0):8717; echo $PI_HOST
```

Expect: an address like `192.168.1.23:8717`. If it prints only `:8717`, use `en1` instead of `en0`. The Mac **must keep this address for all of Part A**; if the router changes it, tell yourself the images need rebuilding.

```bash
export PROV_SEQ0=1 CELL_APN=jionet DEVICE_ID=esp32-smoke-01
```

(`airtelgprs.com` for Airtel.) `PROV_SEQ0=1` is right on the bench only.

**6.5 [USER, MAC] First flash of Board A, Wi-Fi bench image** (`INS 18.6`). **Only after Part 1C's dump is verified.** This wipes the buffer. Connect only Board A by USB, close the monitor.

```bash
ls /dev/cu.usbserial* /dev/cu.SLAB* /dev/cu.wchusb* 2>/dev/null
```

```bash
python -m esptool --chip esp32 --port <PORT> erase_flash
```

```bash
FW_VERSION=1.7.0 pio run -e bench_wifi
```

Write the **device key into the box before the firmware** (the other order makes the box issue the same seq twice, `INS 6E`):

```bash
AGRISYNC_HKEY_FILE=~/agrisync-bench-keys/bench.hex python -I tools/provision.py build --env bench_wifi
```

It prints a `write_flash` command and a WARNING that it wipes the whole nvs partition (correct for a first provisioning). **Run the `write_flash` command exactly as printed.** Then:

```bash
python -I tools/provision.py check <IMAGE>
```

```bash
python -I tools/provision.py clean <IMAGE>
```

```bash
FW_VERSION=1.7.0 pio run -e bench_wifi -t upload
```

Expect: `Chip erase completed successfully`; the build banner reads `build_env.py: bench_wifi FIRMWARE_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01` with a `***` BENCH note (expected **on the bench**); `check` reports `ps17` holds `hkey` (64 hex); the upload ends with `SUCCESS`. If `check` fails: `erase_flash` and redo from there.

**6.6 [MAC] Start the mock server (Terminal 1; leave it running all of Part A).** (`INS 18.7`)

```bash
cd ~/Project/worktrees/bench-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
python -I tools/mock_server.py --host 0.0.0.0 --device esp32-smoke-01=$(cat ~/agrisync-bench-keys/bench.hex) --settings-key ~/agrisync-bench-keys/settings_priv.pem --release-key ~/agrisync-bench-keys/release_k1.pem --dist ~/agrisync-bench-dist --log
```

(The device key is read inside `$( )` and never printed.) If macOS asks whether python may accept incoming connections: **Allow**. Expect: a listening line, and later one line per request from the box.

**6.7 [MAC] The state helper** (`INS 18.8`, `S18` S8). Terminal 2, once:

```bash
cat > ~/agrisync-bench-state.py <<'EOF'
import json, sys, urllib.request
base = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:8717"
s = json.load(urllib.request.urlopen(base + "/_state", timeout=5))
print("fault", s["fault"], "| release", s["release"], "| settings_seq", s["settings_seq"], "| photos", s["photos"])
for dev, d in s["devices"].items():
    print(dev, "ack_through", d["ack_through"], "high_water", d["high_water"], "stored", d["stored"], "lost_count", d["lost_count"], "quarantined", d["quarantined"], "missing", d["missing"])
    print("  last", json.dumps(d.get("last")))
    print("  ota_log (last 5)", d["ota_log"][-5:])
    print("  chunk_gets", d["chunk_gets"])
EOF
```

From now on **"run the state check"** means:

```bash
python3 -I ~/agrisync-bench-state.py
```

Expect: a first line `fault ... | release ... | settings_seq ... | photos ...`; device lines appear once the box has posted. If it cannot connect, the mock server is not running (6.6).

**6.8 [MAC] Watch the box** (`INS 18.9`). Terminal 2:

```bash
pio device monitor -b 115200 -f time
```

Type `?`. **Never `C`/`c`.** Expect: within about 2 minutes Terminal 1 shows `POST /api/v1/sensors/readings/batch`. If nothing posts: check the Wi-Fi name and password, the Mac address (6.4), and rebuild and re-flash.

**6.9 [MAC] Faster cycles for the bench** (this is the first B9 check):

```bash
curl -s 'localhost:8717/_settings?u=300&i=60'; echo
```

Expect: on the box's next upload the monitor prints `[set] seq 2: ok` (the number may be higher). After that the box samples every minute and uploads every 5 minutes.

**6.10 [MAC] Build and sign the seven test images, once, before B1** (`INS 18.10`, `S18` steps 22 to 28). Each image is built and then **signed straight away**, because the next build overwrites `firmware.bin`. Run these 14 commands one at a time, in order, in Terminal 2 (the WiFi/PI_HOST/PROV_SEQ0 variables from 6.4 must be set):

```bash
FW_VERSION=1.7.1 pio run -e bench_wifi
python -I tools/sign_release.py .pio/build/bench_wifi/firmware.bin --version 1.7.1 --min 1.7.0 --seq 1 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist --no-env-check
FW_VERSION=1.7.2 BENCH_FAULT=ctor_abort pio run -e bench_wifi
python -I tools/sign_release.py .pio/build/bench_wifi/firmware.bin --version 1.7.2 --min 1.7.0 --seq 2 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist --no-env-check
FW_VERSION=1.7.3 BENCH_FAULT=setup_hang pio run -e bench_wifi
python -I tools/sign_release.py .pio/build/bench_wifi/firmware.bin --version 1.7.3 --min 1.7.0 --seq 3 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist --no-env-check
FW_VERSION=1.7.4 BENCH_FAULT=bad_chunk pio run -e bench_wifi
python -I tools/sign_release.py .pio/build/bench_wifi/firmware.bin --version 1.7.4 --min 1.7.0 --seq 4 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist --no-env-check
FW_VERSION=1.7.5 pio run -e bench_wifi
python -I tools/sign_release.py .pio/build/bench_wifi/firmware.bin --version 1.7.5 --min 1.7.0 --seq 5 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist --no-env-check
FW_VERSION=1.7.6 pio run -e bench_wifi
python -I tools/sign_release.py .pio/build/bench_wifi/firmware.bin --version 1.7.6 --min 1.7.0 --seq 6 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist --no-env-check
FW_VERSION=1.7.7 BENCH_FAULT=bad_host pio run -e bench_wifi
python -I tools/sign_release.py .pio/build/bench_wifi/firmware.bin --version 1.7.7 --min 1.7.0 --seq 7 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist --no-env-check
```

Expect after each sign: `signed 1.7.x: ... bytes, seq N, expires ...` and a `WARNING: --no-env-check` line (expected **for bench images only**; **never** use `--no-env-check` in the field flow). Check all seven exist:

```bash
ls ~/agrisync-bench-dist
```

Expect: `firmware-1.7.1.signed.bin` to `firmware-1.7.7.signed.bin` and `manifest-1.7.1.txt` to `manifest-1.7.7.txt`.

**"Publish 1.7.x"** below means:

```bash
curl -s 'localhost:8717/_release?v=1.7.x'; echo
```

It replies `{"release": "1.7.x", "seq": N, "sha256": "…"}`. To withdraw the release: `v=none`. The `[ota] offer: start A, manifest B` line appears at every upload while a release is published:

| Line | Means |
|---|---|
| `start 0, manifest 0` | accepted: the download starts |
| `start 2, …` | a download is already running |
| `start 3, …` | backing off after a failed fetch; it retries by itself |
| `start 4, manifest 6` | the published version is not newer than the running one (normal once installed) |
| `start 4, manifest 1…5` | the manifest was refused (B8) |
| `start 5, manifest 0` | this version is marked bad on this box and is never fetched again |

Download progress (a spare tab; `Ctrl-C` to stop; put the published version in place of `1.7.x`):

```bash
SIZE=$(stat -f %z ~/agrisync-bench-dist/firmware-1.7.x.signed.bin); while sleep 5; do curl -s localhost:8717/_state | python3 -I -c "import json,sys; c=json.load(sys.stdin)['devices']['esp32-smoke-01']['chunk_gets']; print(c['last_off']*100//$SIZE, '%')"; done
```

**6.11 The cases.** Each is a checkbox. Write the result in a notes file called `bench-results.md` **outside the repo** (for example in `~/Project/agrisync-backups/`), with times and the SHA-256 of the image where the case needs one.

- [ ] **B1 Good update** (09:00 to 15:00 IST; battery ≥ 12.4 V). Publish 1.7.1. The monitor prints, in order: `[ota] 1.7.1 offered, … bytes: downloading between readings`; `[ota] 1.7.1 checked and installed: rebooting into it on trial`; `[boot] esp32-smoke-01 fw 1.7.1 …`; `[trial] 1.7.1 on trial: …`; `[trial] passed: image marked valid` within 30 minutes of the reboot. The state check shows `"firmware": "1.7.1"` and `"ota_state": "ok:1.7.1"`.
- [ ] **B2 Crash before setup** (1.7.2). Publish 1.7.2. After `checked and installed`, the box reboots into 1.7.2, crashes at once, and within 2 boots is back on 1.7.1: `[trial] 1.7.2 did not survive its trial (…): rolled back to 1.7.1`. State check: `rolled_back:1.7.2`. The next offer prints `[ota] offer: start 5, manifest 0`.
- [ ] **B3 Hang in setup** (1.7.3). About 20 s after install the task watchdog resets it and it rolls back to 1.7.1. State check: `rolled_back:1.7.3`.
- [ ] **B5 Broken update path** (1.7.4). After install, every chunk fetch prints `[ota] BENCH FAULT bad_chunk: chunk path mangled`. About 30 minutes after the reboot: `[trial] 1.7.4 did not survive its trial (…): rolled back to 1.7.1`; state check `rolled_back:1.7.4`.
- [ ] **B6 Power cut during a download** (1.7.5). A power cut here means **both** USB unplugged **and** the battery lead pulled (USB alone keeps the ESP32 powered); close the monitor first. Publish 1.7.5, start the progress loop. Cut at about **10 %**, wait 10 s, reconnect battery then USB, reopen the monitor: the box boots on **1.7.1** and the download starts again. Repeat at about **50 %** and about **99 %**. After the third cut let it finish (B7 starts from this).
- [ ] **B7 Power cut on the first boot of the new image** (1.7.5). When the chunk lines stop (last chunk fetched), count about **15 s**, then cut as in B6. Wait 10 s, reconnect. If `?` still shows `trial active`, cut once more about 30 s after reconnecting. Pass: it ends on `ok:1.7.5` **or** `rolled_back:1.7.5` with 1.7.1 running, and keeps posting readings. Never a silent box.
- [ ] **B8 Bad manifests** (1.7.6; USB can stay connected). Note `chunk_gets` first. For each row set the fault, publish 1.7.6 once after the first fault, wait for the next upload: the monitor prints the refusal and `chunk_gets` is **unchanged**.

| Fault | Command | Expected monitor line |
|---|---|---|
| bad signature | `curl -s 'localhost:8717/_fault?mode=badsig_manifest'` | `[ota] offer: start 4, manifest 1` |
| expired | `curl -s 'localhost:8717/_fault?mode=stale_manifest'` | `[ota] offer: start 4, manifest 2` |
| wrong board | `curl -s 'localhost:8717/_fault?mode=wrong_hw'` | `[ota] offer: start 4, manifest 3` |
| replayed seq | `curl -s 'localhost:8717/_fault?mode=replay_manifest'` | `[ota] offer: start 4, manifest 4` |
| downgrade | `curl -s 'localhost:8717/_fault?mode=downgrade_manifest'` | `[ota] offer: start 4, manifest 6` |

  Clear: `curl -s 'localhost:8717/_fault?mode=ok'; echo`. The genuine 1.7.6 installs as in B1 and ends `ok:1.7.6`.
- [ ] **B9 Signed settings.** Valid: `curl -s 'localhost:8717/_settings?u=300&i=120'` → next upload `[set] seq N: ok`, `set_seq` rises. Tampered: `curl -s 'localhost:8717/_fault?mode=badsig_settings'` then `curl -s 'localhost:8717/_settings?u=300&i=90'` → `[set] seq N: badsig`. Stale: `_fault?mode=stale_settings` → `[set] seq N: old`. Replayed: `_fault?mode=replay_settings` → `[set] seq N: old`. Clear the fault (`mode=ok`): the next upload applies `i=90` (`[set] … ok`). Then set it back: `curl -s 'localhost:8717/_settings?u=300&i=60'`.
- [ ] **Photo at the bench** (daylight, panel connected so the panel reads ≥ 6.0 V). Move a photo slot to about 10 minutes ahead with `curl -s 'localhost:8717/_settings?ct=<minute of day IST>'` (11:20 is `ct=680`), wait for the slot, and read Part 7F: the monitor prints `[cam] slot ...` and `[cam] <name>: <n> B jpeg kept`, the state check's `photos` count rises, and the JPEG is on Board B's SD card. Put the defaults back: `curl -s 'localhost:8717/_settings?ct=630,735,840'; echo`.
- [ ] **B11 Watchdogs and crash home** (on 1.7.6, after its trial passed). In the monitor type `P`, Enter, then within 5 s `Y`, Enter: the box panics and restarts; the next upload carries `crash` (not null) in the state check `last`; then `?` shows `crash none` and `dump-erase ok` once the server acked it. Then `W`, Enter, `Y`, Enter: the sampler stalls; within about 60 s the watchdog resets the box and the state check shows `"reset": "watchdog"` (or similar) on the next upload. **Never `C`.**
- [ ] **B12 Sensors at runtime.** Unplug the SHT45 while the box runs: `sens` shows it suspect, then recovering or dead; `sht_temp_c` and `sht_rh_pct` are absent/null, **never** a number like −45 or 130. Re-plug: within an hour `sens` shows it `ok`. Short SDA (GPIO21) to GND with a jumper for 10 s, remove it: every I2C sensor goes suspect and recovers; no garbage values stored. Pull the BME280's VCC for 1 minute, reconnect: same rule.
- [ ] **B13 Queue under faults.** Server down 2 hours: `curl -s 'localhost:8717/_fault?mode=500'; echo`; after 2 hours `mode=ok` and the box drains. While it drains make about 10 power cuts as in B6, a minute or two apart. Then each of `mode=trunc`, `mode=drop_ack`, `mode=resend_from=1` for 20 minutes, with `mode=ok` after each. Around a photo time (10:30, 12:15 or 14:00 IST) make about 10 more cuts while Board B is on (its LED is lit). Leave it on `mode=ok` for an hour, then the state check: **`missing []`, `lost_count 0`, `stored` equals `high_water`**.
- [ ] **B15 Desk calibration.** **Salt jar (6 h):** 3 tablespoons of salt with just enough water to make a wet slush (undissolved salt stays visible); the BME280 and SHT45 inside above the slush, not touching it; lid shut as tight as the wires allow (tape the gap); leave 6 hours. State check: the **SHT45 `sht_rh_pct` should read 73.3 to 77.3 %**; note `humidity_pct` (BME280) too. **Leaf grid:** note `leaf_wet_mv` dry; mist it; note again at the next reading; note a third time after an hour dry. **MLX:** point it into the bowl of ice water from about 5 cm for two readings; note `sky_temp_c` (**the MLX object temperature; it should be within ±1 °C of 0**), `ir_amb_c`, and `sht_temp_c` beside it. *(The bench sheet says `canopy_temp_c` here; in the firmware the MLX object temperature is `sky_temp_c` and `canopy_temp_c` is the DS18B20, `sens:433,454`. Use `sky_temp_c`.)*
- [ ] **B4 Never reaches the server** (1.7.7; one or two days; **start at 09:00 to 09:30**). The trial only counts time while the box can reach the server; 1.7.7 never can, so this ends at the **4-hour cap**, not at 30 minutes (by design). Publish 1.7.7. About 4 hours after the reboot into 1.7.7 it rolls back to 1.7.6; state check `fail:fetch:1.7.7` (not blamed the first time). It downloads 1.7.7 once more (same day if the window is open, else the next morning); after the second 4-hour trial it rolls back again and now marks it bad: `rolled_back:1.7.7`, and the next offer prints `[ota] offer: start 5, manifest 0`. Withdraw: `curl -s 'localhost:8717/_release?v=none'`.
- [ ] **B16 Flash file system** (take the **SIM out first**: this image dials the real server). Close the monitor, then `pio run -e bench_fs_selftest -t upload`. Reopen the monitor: the boot prints `[fs-selftest] rename-replace x50: PASS (0 bad)`. Make 20 power cuts, each **1 to 2 s** after the box starts booting; after each reconnect, the boot prints the `PASS (0 bad)` line again (20/20). After the last cut type `?`: the queue line is sane (no huge numbers).

**6.12 Part B: over the box's own modem and SIM** (`S18` "Part B").

- [ ] **B-S Set up for cellular.** (1) A public address for the mock: in the Cloudflare Zero Trust dashboard, Networks → Tunnels → your tunnel → Public Hostname → Add: subdomain `bench-mock`, domain `agrisync.tech`, path `^/api/`; service HTTP, URL `<the Mac's address from 6.4, without :8717>:8717`. Only `/api/` paths go through, so the mock's control pages stay private on the Mac. **If your tunnel has no Public Hostname tab (it is configured from a file on the Pi), stop: do not edit the Pi.** (2) Put the SIM back in the modem. (3) Stop the mock (Terminal 1, `Ctrl-C`) and start it again with the cellular dist folder:

```bash
python -I tools/mock_server.py --host 0.0.0.0 --device esp32-smoke-01=$(cat ~/agrisync-bench-keys/bench.hex) --settings-key ~/agrisync-bench-keys/settings_priv.pem --release-key ~/agrisync-bench-keys/release_k1.pem --dist ~/agrisync-bench-dist-cell --log
```

  (4) Close the monitor. Erase, build, write the key, then flash, **in this order** (the key goes in before the firmware):

```bash
python -m esptool --chip esp32 --port <PORT> erase_flash
```

```bash
FW_VERSION=1.7.0 BENCH_CELL_HOST=bench-mock.agrisync.tech pio run -e cell_bench
```

```bash
AGRISYNC_HKEY_FILE=~/agrisync-bench-keys/bench.hex python -I tools/provision.py build --env cell_bench
```

  Run the `write_flash` command it prints, then `check` and `clean` as in 6.5, then:

```bash
FW_VERSION=1.7.0 BENCH_CELL_HOST=bench-mock.agrisync.tech pio run -e cell_bench -t upload
```

  Reopen the monitor: `?` shows the bench banner and the `modem:` line with the **IMEI and ICCID**. Within a few minutes (the first attach can take up to 5 minutes) Terminal 1 shows a `POST /api/v1/sensors/readings/batch`. Faster cycles: `curl -s 'localhost:8717/_settings?u=300&i=60'`. Build and sign 1.7.1 for cellular:

```bash
FW_VERSION=1.7.1 BENCH_CELL_HOST=bench-mock.agrisync.tech pio run -e cell_bench
```

```bash
python -I tools/sign_release.py .pio/build/cell_bench/firmware.bin --version 1.7.1 --min 1.7.0 --seq 1 --key ~/agrisync-bench-keys/release_k1.pem --out ~/agrisync-bench-dist-cell --no-env-check
```

- [ ] **B1 and B6 over cellular:** run them again with 1.7.1 (same pass rules; for B6 cut during the 1.7.1 download). **B9 over cellular:** one valid and one tampered settings (6.11 B9).
- [ ] **B10 Modem recovery** (on the running cellular image). In each case you do the fault, then **take your hands off**: the box must recover alone. After each, run the state check; `last.modem_steps` shows which ladder steps it used.
  - [ ] (a) **Antenna off 1 h**, then refit: the queue drains, `missing []`.
  - [ ] (b) **UART flooded with junk.** Set the FTDI jumper to **3.3 V** (5 V here can damage Board A). FTDI GND → box GND. FTDI TX → **through the 1 kΩ resistor** → Board A **GPIO27**. With the FTDI's port as `<FTDI>`:

```bash
python -I -c "import os,serial,time; p=serial.Serial('<FTDI>',115200); t=time.time()
while time.time()-t<60: p.write(os.urandom(64)); time.sleep(0.01)"
```

    Remove the wires afterwards. The box recovers within the next few uploads.
  - [ ] (c) **SIM out 20 min** (power stays on), then back in: it re-attaches and the queue drains.
  - [ ] (d) **Modem frozen:** hold the modem's **PWRKEY** pin to GND with a jumper for 30 s, remove it: the box notices and power-cycles the modem.
  - [ ] (e) **Unresolvable host:** close the monitor; `FW_VERSION=1.7.1 BENCH_CELL_HOST=nohost.invalid pio run -e cell_bench -t upload`; watch 15 minutes. After two DNS errors it sends `AT+CDNSCFG="1.1.1.1","8.8.8.8"`. Note whether the reply is `OK` or `ERROR`. Flash back: `FW_VERSION=1.7.1 BENCH_CELL_HOST=bench-mock.agrisync.tech pio run -e cell_bench -t upload`.
- [ ] **B13 over cellular:** `mode=500` for 2 hours, then `mode=ok`, with 5 power cuts during the drain. Pass as in B13.
- [ ] **Things to note** (no action): does the box's clock come out right (the `time:` line in `?` against your phone)? After a power cut does the modem start by itself before Board A asks? Do you ever see Board B's LED blink once at the end of a photo (the "DONE pulse")?

**6.13 [MAC] Clean up the bench** (`INS 18.12`):

```bash
rm -rf ~/agrisync-bench-dist ~/agrisync-bench-dist-cell
```

These hold your Wi-Fi password. Remove the `bench-mock` public hostname from the Cloudflare tunnel. **Keep `~/agrisync-bench-keys` and the bench checkout until step 12.1.**

**Task 18 is done when B1 to B16 all pass and are written in `bench-results.md`.**


---

## Part 7. The field flash, first power-up with the real Pi, and how to read every reading

This is `INS 6E` (the safe flash order) plus R1. **Why the order matters:** if the app goes on before the key image is written, the keyless first boot hands out seqs from `PROV_SEQ0` into the queue; writing the key image later wipes `seq_hi`, and the box then issues the same seqs twice and the Pi sees duplicates. So the order is always: **erase, build, key image, then the app.**

Have ready: PROV_SEQ0 (from 4.14a), the Pi's LAN address, the season SIM's APN.

### 7A. Build both boards and run the pre-flash checks

**7.1 [MAC] Open a fresh Terminal and clear the bench variables** (`INS 19.20`). The bench shell would leak bench settings into a field build.

```bash
unset BENCH_FAULT BENCH_CELL_HOST WIFI_SSID WIFI_PASSWORD PI_HOST
```

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi && source ~/agrisync-bench-venv/bin/activate
```

```bash
export PROV_SEQ0=<N> CELL_APN=jionet FW_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01 AGRISYNC_KEYS_DIR=~/agrisync-keys
```

Replace `<N>` with your real PROV_SEQ0 (digits only, no leading zero) and `jionet` with the season SIM's APN. **Check what you exported** (this prints no secret):

```bash
echo "PROV_SEQ0=$PROV_SEQ0 CELL_APN=$CELL_APN FW_VERSION=$FW_VERSION DEVICE_ID=$DEVICE_ID"; env | grep -c -E '^(BENCH_FAULT|BENCH_CELL_HOST|WIFI_SSID|WIFI_PASSWORD|PI_HOST)=' || true
```

Expect: your four values and a final `0` (no bench variable set).

**7.2 [MAC] Build Board B (build only)** (`mac_check` needs `firmware.bin` for both boards):

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/esp32cam_capture && pio run -e esp32cam
```

Expect: `SUCCESS` and flash use about `513299 of 3145728 bytes (16.3%)`; partition table `huge_app.csv`. A few bytes either way is normal; a big jump is not (`INS 5b`).

**7.3 [MAC] Build Board A (build only) and read the banner** (`INS 19.23`, `19.24`):

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi && pio run -e esp32dev
```

Expect: it ends in `SUCCESS` and prints exactly `build_env.py: esp32dev FIRMWARE_VERSION=1.7.0 DEVICE_ID=esp32-smoke-01`. **There must be no `***` anywhere in the banner.** A `***` is a bench build: stop, check 7.1 ran in this shell, rebuild. A missing `PROV_SEQ0` or `CELL_APN` stops the build with a message: export it.

```bash
ls -l .pio/build/esp32dev/firmware.bin
```

Expect: a size of at most **1,179,648 bytes** (90 % of the 1,310,720-byte slot, `INS 6`). If larger: STOP, do not flash.

**7.4 [PI] Run `pi_check` and copy its `PI_STATE` line** (`INS 2`, `19.20a`):

```bash
cd "$APP" && bash tools/pi_check.sh --device "$D"
```

Expect: lines of `PASS`/`SKIP`/`FAIL`, then `PI_STATE device=... fw=... next_seq=... ack_through=... max_seq=... settings_seq=... settings_applied_seq=... ota_state=... last_contact_utc=... keyfp=... setfp=... k1fp=- k2fp=- ota_enabled=0`, then `RESULT PASS`. **Copy the whole `PI_STATE` line.** `LAST`, `SEQ`, `PHOTO` and `SETTINGS` can still FAIL before the box has reported.

**7.5 [MAC] Run `mac_check.sh pre`** (`INS 19.20a`; the exchange of state between the two machines is in `INS 2`). Paste the `PI_STATE` line **in single quotes**:

```bash
bash ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/tools/mac_check.sh pre --key-file ~/.agrisync/provision/esp32-smoke-01.hex --device esp32-smoke-01 --fw 1.7.0 --seq0 <N> --keys-dir ~/agrisync-keys --pi-state '<the PI_STATE line>'
```

Expect: lines `PASS DEV`, `PASS KEYFP`, `PASS SETFP`, `PASS K1FP`, `PASS K2FP`, `PASS SEQ0`, a `BOX_STATE device=... fw=... seq0=... keyfp=... setfp=... k1fp=... k2fp=...` line, `PASS PIDEV`, `PASS PIKEYFP`, `PASS PISETFP`, `SKIP PIK1FP`/`PIK2FP`, `INFO PIFW`, `PASS PISEQ0`, `PASS BINA`, `PASS BINB`, `PASS BENCH`, `PASS KEYBANNER`, `PASS KEYS-FIELD`, `PASS KEYS-DIFF`, `PASS KEYS-MATCH`, `SKIP REL`, `SKIP NVS`, and the last line **`RESULT PASS`**. By eye, `DEV`, `KEYFP`, `SETFP` and `SEQ0` must be **identical** in the `BOX_STATE` and `PI_STATE` lines. **Any `FAIL` or any mismatch is a STOP.** Fix the cause (keys: Part 3; seq: 4.14; Pi entries: 4.12) and run both scripts again. **Do not flash.** Part 8 explains every line.

### 7B. Flash the field box: erase, key image, app, camera

**7.6 [USER, MAC] Connect only Board A to the Mac by USB.** Close any serial monitor. Battery off.

**Disconnect the SOIL DS18B20 probe now. Leave only the CANOPY probe on the 1-Wire bus.** Why (from `health.h` `dsAssign`): the firmware pins the two probes **by their ROM id** the **first time it sees them**, and on first discovery of two probes it assigns the **first one the bus search returns to "canopy" and the second to "soil"**. That bus order has nothing to do with your cable labels. With only the canopy probe fitted at first boot, only it is pinned (as canopy); a second probe that appears later becomes soil (`health.h`, `sens:32-35`). The erase in 7.7 wipes the pins, so you must do this **before the first boot of the field image**. There is **no serial command in 1.7 to reset the pins** (`dsRomReset()` exists but nothing calls it, `main:1383-1424`); the only reset is another `erase_flash`.

```bash
ls /dev/cu.usbserial* /dev/cu.SLAB* /dev/cu.wchusb* 2>/dev/null
```

Expect: one port: use it as `<PORT>`. No port: bad cable.

**7.7 [MAC] Step 1: erase the whole flash.** **Part 1C must be verified first.** This removes every bench and desk trace: `man_seq`, `ver_floor`, `ota_bad`, the bench seq, the bench keys, the desk calibration (you will redo it in 9.1).

```bash
python -m esptool --chip esp32 --port <PORT> erase_flash
```

Expect: `Chip erase completed successfully`. A partial erase is safe to repeat.

**7.8 [MAC] Step 2 is done (7.3). Step 3: write the key image into NVS.**

```bash
AGRISYNC_HKEY_FILE=~/.agrisync/provision/esp32-smoke-01.hex AGRISYNC_CF_FILE=~/.agrisync/provision/cf-access.txt python -I tools/provision.py build --env esp32dev
```

(Leave out `AGRISYNC_CF_FILE=...` if you made no CF file.) Expect: it prints a `write_flash` command and a WARNING that it wipes the whole nvs partition (correct for a first provisioning). It prints **no key**. **Run the `write_flash` command exactly as printed.** Then check the image file it named, then clean it:

```bash
python -I tools/provision.py check <IMAGE>
```

```bash
python -I tools/provision.py clean <IMAGE>
```

Expect: `check` reports that namespace `ps17` holds `hkey` (64 hex), and `cfid` and `cfsec` if you gave a CF file. `clean` removes the temp image. If `check` fails: `erase_flash` (7.7) and redo from here.

**7.9 [MAC] Step 4: flash the app.**

```bash
pio run -e esp32dev -t upload
```

It reuses the build from 7.3, so it is quick. Expect: `SUCCESS`. **Right now, before any other build in this folder overwrites it,** archive this image's ELF and note its hash (the ELF is for crash symbolisation, `INS 6H`; the hash is "the image that passed R1 to R10"):

```bash
mkdir -p ~/agrisync-elf && cp .pio/build/esp32dev/firmware.elf ~/agrisync-elf/firmware-1.7.0.elf && shasum -a 256 .pio/build/esp32dev/firmware.bin
```

Write the printed sha256 in `bench-results.md`. Then open the monitor:

```bash
pio device monitor -b 115200
```

Expect, among the boot lines: **`[seq] first boot: seq starts at PROV_SEQ0 <your N>`** (your number exactly) and **no** `[key] NO DEVICE KEY` line; `?` shows `key stored`. Send `?` once. **Never `C`/`c`.** Close the monitor with `Ctrl-C` before the next flash. If the `[seq]` line shows a different number: `erase_flash` and redo from 7.7.

**7.10 [USER, MAC] Flash Board B (the camera)** (`INS 19.27`). Same wiring as 6.3: **disconnect Board B's lead from Board A**, voltage jumper at 5 V, FTDI 5V → 5V, GND → GND, TX → U0R, RX → U0T (crossed), IO0 jumpered to GND, battery off.

```bash
cd ~/Project/worktrees/firmware-1-7/firmware/esp32cam_capture && pio run -e esp32cam -t upload
```

Expect: `SUCCESS` with flash use about `513299 of 3145728 bytes (16.3%)`. Then **remove the IO0 jumper, press RST, unplug the FTDI, put the SD card in, and put Board B back on Board A's lead.** If the upload hangs: IO0 not grounded, FTDI not on 5 V, TX/RX not crossed. Board B holds no secrets and no queue, so it can be re-flashed any time. **Board B cannot be updated over the air**: after the box goes up the pole this firmware is final (`HAND` §3).

**7.11 [USER] Fit everything and power from the battery** (`INS 19.28`). The SIM is in, the antenna is on, every sensor is fitted (the **soil probe still unplugged for now**). Connect the 12 V battery (fuse last) through the controller. Leave the USB lead to the Mac connected (for `D` and `?`).

### 7C. R1: the first boot with the real Pi

**7.12 [USER, MAC] Watch the cold boot.** Open `pio device monitor -b 115200 -f time`. Cold boot from the battery: unplug USB, connect the battery lead by hand, then plug USB back and open the monitor (R1).

Expect on the serial: the `[boot]` lines (`reset poweron`), `[modem] IMEI <15 digits>  ICCID <digits>  fw <version>` at the first modem power-up (`main:499`), the modem LED showing activity, and later `[batch] <n> records, <n> lost ranges, ts <epoch>: <status> <code>` lines (`main:1046`) with a **2xx** status after each upload. The first modem attach can take **up to 5 minutes** (`S18`). The batch is held back at first by the boot gate: the modem stays off until the resting battery is above the gate (`[boot] modem gate <mV>`; `pw:42` floors 11.8/11.6/11.3 V).

**7.13 [PI] Check the first acked upload within 10 minutes.**

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

Expect (`box_status` fields): `ack_through` **rising** between two runs a few minutes apart, `missing` showing `none`, `max_seq` at or just above `ack_through`, `q_unacked` small and falling, `firmware 1.7.0`, `settings_seq / applied` converging. Show the **first reading** of this boot (replace `N` with PROV_SEQ0):

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.readings.find({device_id:"'"$D"'", seq: N}).toArray())'
```

**R1 pass** (`INS 6F` R1): the first reading has `reset` = `poweron`, `firmware` = `1.7.0`, and **`seq` equals PROV_SEQ0**; the first acked upload arrives within **10 minutes**; `sens` is all `ok` or `absent` as fitted; `crash` is null. If the seq is not PROV_SEQ0: **STOP**, go back to 7.7. If there is no upload within 10 minutes: check the SIM, the antenna, the APN and the CF token; read the Pi log (Part 14). Do not go on.

**7.14 [USER, then check] Fit the soil probe.** Power the box off completely (battery lead and USB), plug the **soil** DS18B20 in, power on again. The soil channel is re-probed (an absent channel is retried hourly, `sens:43-46`; a power-up probes at boot). Within an hour the next readings show `soil_temp_c` and `sens.soil` = `ok`. Cross-check: soil temperature should change **slowly**; if `canopy_temp_c` is the one that looks slow and soil follows the air, the roles are swapped: unfortunately only `erase_flash` and a redo of 7.7 to 7.11 fixes it (swap which probe you fit first).

**7.15 [PI] The old-key 401 test.** The Pi must reject the old key and the bench key. This confirms the rotation worked (rule 5). It sends one empty POST (`{"device_id":"esp32-smoke-01","readings":[]}`) signed the way the box signs (`X-Sig: <ts>.<hmac-sha256(key, "<ts>." + body)>`, `src/box/auth.py`), and prints **only the HTTP status**, never a key.

Save this script once on the Pi (it is not in git, and holds no secret):

```bash
cat > ~/old_key_test.py <<'EOF'
import hashlib, hmac, json, os, urllib.error, urllib.request
base = os.environ.get("BASE", "http://127.0.0.1:5000")
def key_from_hexfile(path):
    return bytes.fromhex(open(os.path.expanduser(path)).read().strip())
def key_from_envfile(path, name):
    for line in open(os.path.expanduser(path)):
        line = line.strip()
        if line.startswith(name + "="):
            return line.split("=", 1)[1].strip().strip('"').strip("'").encode()
    return None
if os.environ.get("KEYFILE"):
    key = key_from_hexfile(os.environ["KEYFILE"])
else:
    key = key_from_envfile(os.environ["ENVFILE"], os.environ.get("ENVNAME", "DEVICE_HMAC_SECRET"))
if key is None:
    print("no such value in the env file: nothing to test"); raise SystemExit(0)
body = json.dumps({"device_id": "esp32-smoke-01", "readings": []}, separators=(",", ":")).encode()
ts = "0"
sig = hmac.new(key, ts.encode() + b"." + body, hashlib.sha256).hexdigest()
req = urllib.request.Request(base + "/api/v1/sensors/readings/batch", data=body, method="POST",
                             headers={"Content-Type": "application/json", "X-Sig": ts + "." + sig})
try:
    print(urllib.request.urlopen(req, timeout=10).status)
except urllib.error.HTTPError as e:
    print(e.code)
EOF
```

Run the legacy secret from the Pi's `.env` (read inside the script, never printed):

```bash
ENVFILE="$APP/.env" ENVNAME=DEVICE_HMAC_SECRET python3 -I ~/old_key_test.py
```

Expect: `401`. (If it says "no such value", the legacy secret is no longer in `.env`: nothing to test for this key.) Then the **bench key**, from the Mac, against the Pi's LAN address (copy the script to the Mac with `scp <user>@<pi>:old_key_test.py ~/old_key_test.py`):

```bash
BASE=http://<pi-lan-ip>:5000 KEYFILE=~/agrisync-bench-keys/bench.hex python3 -I ~/old_key_test.py
```

Expect: `401`. **Control (my addition, so you know the script itself works):** the same with the **real new** key must be **anything but 401** (for example 200 or 400):

```bash
BASE=http://<pi-lan-ip>:5000 KEYFILE=~/.agrisync/provision/esp32-smoke-01.hex python3 -I ~/old_key_test.py
```

**Pass only on 401 for the two old keys.** A `200` for an old key means the Pi still accepts it: **STOP**, redo 4.12 and 4.14c, and do not go on. A `401` from the control means the script (or the Pi's key entry) is wrong: fix that first, or the test proves nothing.

### 7D. How to read EVERY reading the box produces

A reading is one JSON object, sampled every **300 s** by default (`i`, 60 to 1800 s, `set:64`) and uploaded in batches every **900 s** by default (`u`, 300 to 3600 s). **Every field is always present; a sensor that is missing or failed is `null`, never zero** (`record.h`). The Pi's registry rejects values outside the ranges below (`reg`) and flags suspicious ones.

**Where each value shows up** (commands in 7E):

| Where | What you see | Notes |
|---|---|---|
| Serial `?` on Board A | a status snapshot (queue, power, modem, time, cam, health) | bench and desk only; the box is never cabled in the field |
| Serial `D` on Board A | every held reading as one JSON line | read-only; bench and desk only |
| Serial `[batch]`, `[photo]`, `[cam]`, `[ota]`, `[set]`, `[power]` lines | events | bench and desk |
| Pi: `box_status` | seq state, `firmware`, settings seqs, `q_unacked` | the quickest health view |
| Pi: Mongo `readings` | **every field of every reading** | the authoritative full view |
| Pi API `GET /api/v1/sensors/readings` | the same documents as JSON | LAN, port 5000 |
| Pi API `GET /api/v1/devices/<id>` | online / status assessment | LAN, port 5000 |
| Pi dashboard (port 8080) | tiles and charts for a subset of values | see the caution below |
| Pi: `journalctl -u agrisync-api` | one line per POST, `rejected ...` for refusals | |
| Pi: `data/acks.log` | one JSON line per ack | |
| Photos | Board B's SD card, the Pi photo store, the `/photos` page | 7F |

**Caution about the dashboard.** The public dashboard code (`dashboard/data.py`) reads the 1.6 field names (`leaf_temp_c`, `leaf_wetness`, `rain_analog`, `dew_point_c`). A 1.7 reading is stored with its own names (`sht_temp_c`, `canopy_temp_c`, `leaf_wet_mv`, `rain_wet`, `battery_v`, ...). So some dashboard tiles may stay empty and battery and panel volts are **not** on the dashboard at all. That is a display matter on the Rootstock side, not a box fault: **the Mongo document and the API are the truth.** Verify on your dashboard rather than assuming.

**What each field means and what normal looks like.** "Pi limit" is the range the Pi accepts (`reg`); outside it the reading is **quarantined** and is not stored as a reading. "Normal" is physical common sense for your site and is **not** in the repo.

| Field | What it is / where it comes from | Pi limit | Normal |
|---|---|---|---|
| `device_id` | `esp32-smoke-01` | | exactly that |
| `firmware` | `1.7.0` (or the OTA version) | | `1.7.x` |
| `core`, `idf` | Arduino core and ESP-IDF versions | | text |
| `boot` | reboot counter | ≥ 0 | goes up by 1 per reboot; a fast climb is a boot loop |
| `up_s` | seconds since this boot | ≥ 0 | rises between readings |
| `seq` | the reading's number; first is PROV_SEQ0 | 0 to 4294967295 | rises by 1 per reading, **no gaps, no repeats** |
| `sampled_at` | Unix seconds of the sample; `null` if the box has no time yet | | convert: `date -r <sampled_at>` on the Mac. The box's clock is UTC; you read local time as +05:30 |
| `tq` | time quality: `synced`, `holdover`, `none`, `stepped` | enum | `synced` in the field; `none` just after boot |
| `ts_src` | time source: `cntp` (network time), `nitz`, `date`, `none` | enum | `cntp` or `nitz` |
| `sync_age_s` | seconds since the last time sync | ≥ 0 or null | small |
| `power_state` | load-shedding state 0 to 3 | 0 to 3 | **0**. 1 = camera off and hourly uploads; 2 = slower sampling; 3 = modem off (`pw:170-179`) |
| `air_temp_c` | BME280 temperature, °C | −10 to 55 | near the SHT45 value (within 0.5 °C on the desk) |
| `humidity_pct` | BME280 relative humidity, % | 0 to 105 | 20 to 100; **≥ 99 is flagged `censored`** by the Pi |
| `pressure_hpa` | BME280 pressure, hPa | 850 to 1080 | steady, moving only slowly with weather |
| `sht_temp_c`, `sht_rh_pct` | SHT45 temperature and humidity | −10 to 55 / 0 to 105 | agree with the BME280: within 0.5 °C and 3 % RH |
| `sht_heater_s_ago` | seconds since the SHT45 heater last ran (it runs to clear condensation when RH ≥ 95 % for 30 min by default, `set:70`) | ≥ 0 | large or null; a reading taken within 30 s of a pulse is flagged `heater` |
| `canopy_temp_c` | DS18B20 #1, the canopy probe | −15 to 70 | follows the air, a little slower |
| `soil_temp_c` | DS18B20 #2, the soil probe | −15 to 60 | changes slowly |
| `soil_kpa` | Watermark soil tension, **not fitted/read in 1.7** | 0 to 239 | **always `null`** |
| `leaf_wet_mv` | leaf-grid plate #1 on ADS A0, millivolts | 0 to 3300 | rises or falls when the plate is wet; the server needs `LW_DRY_MV`/`LW_WET_MV` in its `.env` to turn it into wetness (`platformio.ini` comment) |
| `rain_tips` | rain-gauge tip count since boot (GPIO32) | ≥ 0 | `null` until the first tip, then rises |
| `rain_wet` | plate #2 wet fraction: 0 = dry (raw ADC about 3600), 1 = wet (about 1500) (`health.h`) | 0 to 1 | 0 dry, towards 1 in rain or dew |
| `sky_temp_c` | MLX90614 **object** temperature, pointing up | −90 to 60 | clear sky is **much colder** than the air; cloud is warmer; at the desk it reads the ceiling |
| `ir_amb_c` | MLX90614 ambient (its own) temperature | −15 to 70 | near the air temperature |
| `battery_v` | battery volts from ADS A2 × 6 (calibrated) | 0 to 20 | about 12.0 to 14.4 V for a 12 V lead-acid battery; **≥ 12.4 V rested** is the OTA gate |
| `panel_v` | panel volts from ADS A3 × 6 | 0 to 30 | near 0 at night; in sun between the battery voltage and about 21 V depending on the controller |
| `rssi` | signal strength, dBm | −120 to 0 | **−93 or better** for OTA; closer to 0 is better. A value like −75 is fine, −105 is poor |
| `free_heap`, `min_heap` | bytes of free memory now / lowest seen | ≥ 0 | stable; watch `min_heap` for a downward trend |
| `flash_free_kb` | free flash, kB | ≥ 0 | stable |
| `interval_s` | the sampling interval in force | 60 to 1800 | 300 normally; larger when load-shedding |
| `reset` | why the box last restarted | `poweron`, `brownout`, `panic`, `watchdog`, `software`, `deepsleep`, `external`, `other`, `ota` | `poweron` after you connect the battery; `ota` after an update; **`panic`/`watchdog` mean a crash**; repeated `brownout` means a weak supply |
| `sens` | per-sensor health: `bme`, `sht`, `ads`, `mlx`, `canopy`, `soil`, `rain` → `ok`, `suspect`, `recovering`, `dead`, `absent`, `heating`, `guarded` | object | all `ok` (or `absent` for what you did not fit) |
| `modem_steps` | counters of modem recovery steps used | object | quiet; counting up means the modem needed recovery |
| `crash` | the crash record from the last crash; `null` when none | object or null | `null` |
| `q_unacked` | readings the Pi has not acked yet (reported at send time) | ≥ 0 | small (0 to about 12); a big number is a backlog draining |
| `set_seq` | the settings sequence the box has applied | ≥ 0 | equals `signed seq` in `settings show` |
| `ota_state` | last OTA result | | `null`; `ok:<ver>` after a good update; `fail:<stage>:<ver>` or `rolled_back:<ver>` = see Part 14 |

### 7E. The commands, all in one place

**On the Pi** (set `D` and `APP` first, 0.7):

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

Expect fields `ack_through`, `max_seq`, `lost through`, `missing`, `resend_from`, `q_unacked (N s ago)`, `firmware`, `settings_seq / applied`, `next_seq (PROV_SEQ0)`.

```bash
cd "$APP" && $PY -m scripts.settings --device $D show
```

Expect `signed seq` equal to `applied seq`, `ota_enabled override: 0 (set)`, `global OTA_ENABLED: 0`.

**The newest reading, every field:**

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.readings.find({device_id:"'"$D"'"}).sort({seq:-1}).limit(1).toArray())'
```

**The last five readings, the headline fields:**

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.readings.find({device_id:"'"$D"'"},{_id:0,seq:1,sampled_at:1,air_temp_c:1,humidity_pct:1,sht_temp_c:1,canopy_temp_c:1,soil_temp_c:1,battery_v:1,panel_v:1,rssi:1,power_state:1,reset:1,ota_state:1,q_unacked:1,sens:1}).sort({seq:-1}).limit(5).toArray())'
```

**Through the API** (from the Pi, or from the Mac with the LAN address instead of `127.0.0.1`):

```bash
curl -s 'http://127.0.0.1:5000/api/v1/sensors/readings?device_id=esp32-smoke-01&limit=1&clean=1' | python3 -m json.tool
```

If it answers `401 unauthorized`, the Pi has a `READ_API_KEY`; send it without typing it in your history:

```bash
read -rs "RK?Read key: "; echo; curl -s -H "X-Read-Key: $RK" 'http://127.0.0.1:5000/api/v1/sensors/readings?device_id=esp32-smoke-01&limit=1&clean=1' | python3 -m json.tool; unset RK
```

```bash
curl -s 'http://127.0.0.1:5000/api/v1/devices/esp32-smoke-01?window_hours=6' | python3 -m json.tool
```

Expect an `ok` status for the device (a `207` means "attention").

**The dashboard.** It listens only on `127.0.0.1:8080` on the Pi. To see it from the Mac, tunnel (in a spare Terminal; `Ctrl-C` ends it):

```bash
ssh -L 8080:127.0.0.1:8080 <user>@<pi>
```

Then open `http://localhost:8080/` in a browser, and `http://localhost:8080/data.json` for the raw numbers behind it. The public site (the dashboard's own page links to `https://dashboard.agrisync.tech`) shows the same page. **The photos gallery (`/photos`) needs a signed-in, approved visitor.**

**The logs:**

```bash
journalctl -u agrisync-api -n 50 --no-pager
```

A good batch is a `POST /api/v1/sensors/readings/batch` line with `200`. A bad one is a `401` line followed by `rejected POST ... (device esp32-smoke-01): <reason>`.

```bash
tail -3 "$APP/data/acks.log"
```

Lines look like `{"at":"...","device":"esp32-smoke-01","event":"ack","ack_through":N}`.

```bash
cd "$APP" && $PY -m scripts.release alerts --device $D
```

Expect: **no open P1**.

**On the box's serial** (bench and desk only): `?` for the snapshot, `D` for every held reading (read-only).

### 7F. The photo, end to end

**What happens.** Board A powers Board B for one shot per slot (`ctl` header): at the scheduled local minutes (default **10:30, 12:15 and 14:00 IST**, `ct=630,735,840`, `set:66`), ±5 minutes, **only** when the box's time is known, the power state is 0, and there is daylight (**panel ≥ 6.0 V**, or no panel at all, `ctl` header). Board B warms the sensor up, takes one JPEG, **saves it on its SD card in `/canopy`**, relays it to Board A over the photo link (115200 baud, framed with the magic `AGS1` and a CRC, `pl`), and idles until Board A cuts its power. Board A keeps it in its flash buffer and the modem uploads it later (`POST /api/v1/photos`). A photo over **45,000 bytes** is refused and Board A asks for a smaller picture size next time (`pl`, `ctl`). The camera and the modem are **never powered at the same time**.

**What a good photo looks like.** Board B retries exposure until the picture is neither too bright nor too dark: the average brightness (`mean`) is **40 to 215** (`cap:44-45`). The photo carries its exposure numbers (`aec`, `agc`, `mean`, `tries`, `psram`).

**Where to see it:**

1. **On Board B's SD card:** `/canopy/<file>.jpg`. Take the card out, put it in the Mac's card reader, open the file. (Power the box off first.)
2. **On the Pi, in the photo store** (a 1.7 box's photos go here, not into `canopy/`):

```bash
find "$APP/data/photos" -name '*.jpg' -mmin -90 | head -3
```

3. **In Mongo:**

```bash
docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.photos.find({}, {device_id:1, name:1, bytes:1, captured_at:1}).sort({captured_at:-1}).limit(2).toArray())'
```

4. **In the log:**

```bash
journalctl -u agrisync-api --since '60 min ago' | grep -E 'POST /api/v1/photos|photo (stored|already_here)|photo from'
```

Expect an access line `201` (new photo) or `200` (the same bytes were already here) and `photo stored: <sha256> (N bytes)`. Refusals: `400 bad filename`, `400 not a jpeg`, `413 too large` (over 1,000,000 bytes), `507 photo quota full`, `500 storage` (folder not writable): see Part 14.
5. **On the `/photos` page** of the dashboard (signed-in, approved visitors only).

**To get a photo without waiting for noon.** The camera only shoots at the scheduled minutes and only with the panel ≥ 6.0 V (or no panel), so you need the real panel in daylight.

- **Against the bench mock server (Part 6):** move a slot to about 10 minutes from now. The mock accepts `ct` (a comma list of minutes after local midnight, IST; up to 4 entries). For 11:20 that is 11 × 60 + 20 = 680:

```bash
curl -s 'localhost:8717/_settings?ct=680'; echo
```

  The next upload applies it (`[set] seq N: ok`). **Afterwards put the defaults back:** `curl -s 'localhost:8717/_settings?ct=630,735,840'; echo`.
- **Against the real Pi you cannot move the slot.** The Pi's `scripts.settings` command can set only `ota_enabled` (`scripts/settings.py`, `SETTABLE`), so the photo times are the defaults: **10:30, 12:15 and 14:00 IST, ±5 minutes**. Plan the first real photo for one of those, with the panel in daylight. Do not edit the database to force one.

On the serial the box prints `[cam] slot <n>: <result>, state <state>, f=<n>` and `[cam] <name>: <n> B jpeg kept`, then `[photo] ...` lines as it uploads (`main:873`, `main:816`, `main:989`). The Board B LED: the code lights the status LED while the camera is healthy and a shot runs, and switches it off before sleeping (`camB:365,393`). I found **no separate "DONE" blink** in Board B's code: just note what you see (this is the `RDY` row "Photo done pulse seen on Board B LED").

- [ ] R1 passed: first reading `poweron`, `1.7.0`, seq = PROV_SEQ0, first ack within 10 minutes.
- [ ] Old-key 401 test: legacy `401`, bench `401`, control not `401`.
- [ ] I can read every field above in Mongo and I have seen one photo (SD card or Pi store).

---

## Part 8. The two check scripts, until every line is PASS

Two scripts print one line per check:

```
PASS <ID> <text>
FAIL <ID> <text> -- fix: <hint>
SKIP <ID> <text>
INFO <ID> <text>
```

and end with `RESULT PASS` (exit 0) or `RESULT FAIL n_fail=<n>` (exit 1). They never print a secret, only the first 16 hex characters of a sha256 (a fingerprint). **Success = last line `RESULT PASS`.** `SKIP` and `INFO` lines are fine where the script explains why; **any `FAIL` is a STOP.** Fix the first FAIL, run again.

- `tools/mac_check.sh` runs on the **Mac**. `pre` = before the flash (run in 7.5). `post` = after the box is on and talking to the Pi. It reads only files and the Pi's HTTP; it never reads a private key and never reads live box state.
- `tools/pi_check.sh` runs on the **Pi**, from `$APP`, and is read-only.

**The state exchange** (`INS 2`): `pi_check.sh` ends with a `PI_STATE ...` line. Paste that whole line, in single quotes, after `--pi-state` on the Mac. `mac_check.sh` prints a `BOX_STATE ...` line. By eye, `DEV`, `KEYFP`, `SETFP` and `SEQ0` must be identical in both (`K1FP`/`K2FP` are the Mac's only; the Pi shows `-`).

**The Pi's address is `http://<pi-lan-ip>:5000`, with no `:5001` and no `/v1`.** (`:5001` and `/v1` exist only in the Mac's local test stack.)

**8.1 [PI] then [MAC] Run the pair, post-install** (run again after Part 9, before leaving the desk; run once more at the field, 13.5):

```bash
cd "$APP" && bash tools/pi_check.sh --device "$D"
```

```bash
bash ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/tools/mac_check.sh post --key-file ~/.agrisync/provision/esp32-smoke-01.hex --device esp32-smoke-01 --fw 1.7.0 --pi http://<pi-lan-ip>:5000 --pi-state '<the PI_STATE line>'
```

(Use the season image's version for `--fw` once it differs from 1.7.0, for example `1.7.6` after the rehearsal.)

**`mac_check.sh` IDs** (`INS 2`, script source):

| ID | PASS means | If FAIL |
|---|---|---|
| `DEV` | device id is well formed and equals the Pi's | `--device esp32-smoke-01`, or rebuild with the right `DEVICE_ID` |
| `KEYFP` | the key file is 64 lowercase hex (prints the fingerprint) and equals the Pi's | make a new one with `provision.py newkey`, outside the repo; re-provision |
| `SETFP`, `K1FP`, `K2FP` | fingerprints of the settings key and the two release keys, read from `src/keys_pub.h` | regenerate `keys_pub.h` (3.9) |
| `SEQ0` | `PROV_SEQ0` is a whole number ≥ 1 | `export PROV_SEQ0=<next_seq>` and rebuild |
| `PIDEV`, `PIKEYFP`, `PISETFP`, `PIK1FP`, `PIK2FP` | the Pi's value equals the Mac's (`PIK1FP`/`PIK2FP` are SKIP: the Pi holds no OTA key) | the Pi holds a different key: redo 4.12 |
| `PIFW` | the Pi reports the same firmware as `--fw` (`INFO` in `pre` mode) | the box runs an old image: reflash |
| `PISEQ0` | `PROV_SEQ0` equals the Pi's `next_seq` | rebuild with `PROV_SEQ0=next_seq`; **never flash a lower one** |
| `BINA`, `BINB` | `firmware.bin` of each board exists and is under 90 % of its slot | build it (7.2, 7.3) |
| `BENCH` | Board A's image contains no BENCH banner or fault names | rebuild the field env in a clean shell |
| `KEYBANNER` | `keys_pub.h` has no TEST/BENCH banner | 3.9 |
| `KEYS-FIELD` | `keys_pub.h` is marked field keys and holds no known test key | 3.9 |
| `KEYS-DIFF` | release K1 and K2 are different keys | 3.7 (gen refuses K1 = K2) |
| `KEYS-MATCH` | `keys_pub.h` equals the `*.pub.pem` files in the keys folder (SKIP without `--keys-dir`) | 3.9, 3.10 |
| `REL`, `NVS` | optional: a release folder or a provisioning image verifies (`--release`, `--nvs`) | SKIP if not given |
| `LAST` (post) | the box contacted the Pi recently | check power, SIM, antenna, CF token; wait one upload |
| `OTA` (post) | `ota_enabled=0` on the Pi | 4.14d |
| `OTASTATE` (post) | the box's last OTA state is `null` or `ok:<ver>` | a failed/rolled-back OTA: read the Pi's OTA log; keep OTA off |
| `PIHEALTH`, `PIDB` (post) | the Pi's `/health` and `/health/db` give 200 | `--pi` wrong, Pi off, not on the LAN; `systemctl status agrisync-api` |
| `SIGGET` (post) | a signed GET of `/api/v1/firmware/manifest` is accepted: **200**, or **404** (nothing on offer: still a PASS, the signature was good) | **401 `clock_skew`**: this Mac's clock is off by over 15 minutes, fix System Settings → General → Date & Time. **401 `unauthorized`**: the key file on the Mac is not the key in the Pi's `device-keys.json` |
| `PISTATE` | the pasted `--pi-state` has device/keyfp/next_seq fields | paste the whole `PI_STATE` line, in quotes |

**`pi_check.sh` IDs** (`PI` "Final step"):

| ID | PASS means | If FAIL |
|---|---|---|
| `DEV` | device document is `protocol: "1.7"`, `status: "active"` | step 4.14c |
| `KEYFP` | a usable key exists, epoch equals `key_epoch` | 4.12, 4.14c |
| `SETFP` | `settings-key.pem` is a P-256 key | 4.12; check `ROOTSTOCK_SECRETS_DIR`; restart |
| `SETKEY-MODE` | `settings-key.pem` is mode 600 | `chmod 600` the path it prints |
| `SEQ0` | `seq_base` is a whole number ≥ 0 | 4.14c |
| `LAST` | newest reading younger than `--max-age-min` (60) | box offline or rejected: Part 14 |
| `OTA` | OTA is off for the device (prints `0`) | `.env` `OTA_ENABLED=0`, restart, `settings set ota_enabled=0`. During 10 it is expected to be 1 |
| `SVC`, `SVC-DASH` | the API and dashboard units are active | `sudo systemctl restart agrisync-api`; `journalctl -u agrisync-api -n 50` |
| `MONGO` | container `mongo` runs and `/health/db` is 200 | `docker start mongo`; `docker logs --tail 30 mongo` |
| `HEALTH` | `/health` gives 200 | restart the API; `ss -ltnp \| grep 5000` |
| `V1` | the `--v1` URL gives 200 | the tunnel/proxy that serves the public URL (SKIP without `--v1`) |
| `BIND` | always SKIP today (the ingest split is not built) | nothing |
| `SEQ` | at least 2 readings in the last 2 h; at most 3 missing ranges / 64 missing seqs | box not sending, or a gap that resends by itself |
| `ACKS` | `ack_through` within 32 of `max_seq` | a gap blocks acks: `box_status` shows `missing`; wait for the resend |
| `PHOTO` | a photo arrived in the last 24 h | the box shoots only at its slots; wait and rerun (7F) |
| `SETTINGS` | `settings_applied_seq` equals `settings_seq` (SKIP while under 2 h old) | key present with mode 600; box sending batches |
| `ALERTS` | no open P1 alert | `scripts.release alerts --device $D`; read it; fix the cause; then `resolve` |
| `KILL` | SKIP when the kill switch is off | informational |
| `FIELD` | SKIP only: a release is at stage `field` while `OTA_ENABLED=0` | nothing is offered now; retire it if unwanted |
| `OTA_STATE` | newest reading's `ota_state` is not `fail:...`/`rolled_back:...` | `release alerts`; do not stage that release again |
| `DB` | (only on failure) Mongo cannot be read | start the container; check `MONGO_URI` |

- [ ] `mac_check.sh pre` ended `RESULT PASS` before the flash (7.5).
- [ ] `pi_check.sh` ended `RESULT PASS` with the box connected, and `mac_check.sh post` ended `RESULT PASS`, with DEV/KEYFP/SETFP/SEQ0 matching.


---

## Part 9. The release gate: R1 to R10 on the real box

`INS 6F`. **Every row must pass.** Why it is strict (`INS 6`): there is no spare ESP32. Board A runs the whole season on the image that passes R1 to R10 on this exact box, and nothing goes on the pole that has not passed. **The rig is the box exactly as it will hang on the pole, with the real Pi, the real endpoints and the field device ID.** Record each result in `bench-results.md` with the **image SHA-256**. A failure goes to debugging, a fix with a new host test, a new image, and the gate again from R1.

R1 was Part 7C. Do the old-key test (7.15) too.

**9.1 [MAC, USER] Recalibrate battery and panel on this image.** The erase in 7.7 wiped the desk calibration. Redo 5.9 on the field image (monitor, `K`, `b ...`, then `p ...`), now with the soil probe fitted and everything as it will hang. Expect `K: battery gain <g> saved` and `K: panel gain <g> saved`, and `battery_v`/`panel_v` within 50 mV of the meter.

**9.2 [MAC] Check the ELF and the hash of the image that is on the box (1.7.0) were archived in 7.9.**

```bash
ls -l ~/agrisync-elf/
```

Expect: `firmware-1.7.0.elf`. If it is missing and you have not built anything else since 7.3, run the archive command from 7.9 now. If you have already built another version in this folder, rebuild 1.7.0 (`FW_VERSION=1.7.0 pio run -e esp32dev`; nothing is flashed) and archive that. The sha256 you wrote down in 7.9 is "the image that passed R1 to R10" as long as the gate does not change code (the R5 and R7 images are the same source with a bumped version).

### 9A. The signing chain and release commands (used by R5, R6, R7, R10, and Part 10)

Each OTA image goes through the same chain. For an image of version **V** with manifest seq **S**: build with `FW_VERSION=V` (the embedded version must match `--version` or `sign_release.py` refuses); the firmware tool signs it; the Rootstock tool builds the release folder; you copy the folder to the Pi; publish it (it lands at stage `bench`, which is never offered); stage it to `field`. After a full erase the Pi's manifest seqs are: **1.7.1 = 1, 1.7.2 = 2, 1.7.3 = 3, 1.7.4 = 4, 1.7.5 = 5** (and the rehearsal uses 1.7.6 = 6, 1.7.7 = 7).

The signing tool refuses: an image containing an `.env` secret, a non-ESP image, an image over the slot, an image containing BENCH strings, and an image whose embedded version differs from `--version`.

Shown for 1.7.1, seq 1. Replace the version and seq for the others. **Work in the field shell (7.1 in effect, `AGRISYNC_KEYS_DIR` set).**

**G.1 [MAC] Build.**

```bash
FW_VERSION=1.7.1 pio run -e esp32dev
```

Expect: `build_env.py: esp32dev FIRMWARE_VERSION=1.7.1 DEVICE_ID=esp32-smoke-01`, no `***`.

**G.2 [MAC] Firmware tools sign it.** `--env` is the AgriSync project's `.env` on the Mac (the file `sign_release.py` scans the image against). A worktree has none, so give the path. Never print it.

```bash
python tools/sign_release.py .pio/build/esp32dev/firmware.bin --version 1.7.1 --min 1.7.0 --seq 1 --expires-days 30 --key ~/agrisync-keys/release_k1.pem --out ~/agrisync-dist-1.7.1 --env <path to the main AgriSync .env on the Mac>
```

Expect: it writes `firmware-1.7.1.signed.bin` and a manifest in the folder, and prints a fingerprint. If it refuses (an `.env` secret in the image, BENCH strings, a version mismatch, size): **STOP.** Do not bypass it (never `--no-env-check` in the field flow). Fix the cause and rebuild.

**G.3 [MAC] Rootstock builds the release folder.** It needs the `cryptography` package (it is in your venv). `--header` is **required**: the Rootstock tool refuses the key unless its public half equals `RELEASE_PUB_K1` in the header the box was flashed with, so it never writes a release the box would reject (`PI 10a`). *(`INSTALL.md` G.3 leaves `--header` out; `PI 10a` and the Rootstock tool require it. Use it.)*

```bash
python ~/Project/worktrees/rootstock-2/scripts/sign_release.py --image ~/agrisync-dist-1.7.1/firmware-1.7.1.signed.bin --elf .pio/build/esp32dev/firmware.elf --fw 1.7.1 --min 1.7.0 --seq 1 --expires-days 30 --key ~/agrisync-keys/release_k1.pem --header ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/src/keys_pub.h --out ~/agrisync-rel-1.7.1
```

Expect: `signed 1.7.1: sha256 <16 hex>... -> <folder>`; the folder holds `image.bin`, `manifest.kv`, `manifest.sig`, `firmware.elf` and `release.json`. `--out` must not exist or be empty. Archive the ELF on the Mac too.

**G.4 [MAC] Copy to the Pi.**

```bash
scp -r ~/agrisync-rel-1.7.1 <user>@<pi>:agrisync-rel-1.7.1
```

**G.5 [PI] Publish. It lands at stage `bench`, which is never offered.**

```bash
cd "$APP" && $PY -m scripts.publish_firmware --release ~/agrisync-rel-1.7.1 && $PY -m scripts.release list
```

Expect: `installed 1.7.1 (sha256 <16 hex>...) at stage bench`, and a list line with the version. `refused: ...` means the same sha256 is already in the store (never replaced): sign a new build if you need a change.

**G.6 [PI] Stage it to `field`.** Use the **full 64-character** sha256 (the folder name under the firmware store: `ls "${FIRMWARE_DIR:-$APP/data/firmware}"`).

```bash
cd "$APP" && $PY -m scripts.release stage <full sha256> field --why "gate 1.7.1"
```

Expect: `1.7.1 -> field`. To stop a release being offered: `release stage <sha> halted`.

**How the offer reaches the box.** An offer is made only when **all** of these hold (`INS 6F`, `PI 10`, `ml:177-181`): global `OTA_ENABLED=1` in `.env` **and an API restart**; the per-device `ota_enabled=1` (or a force-offer); the time is **09:00 to 16:00 IST**; the battery is **at least 12.4 V**; `power_state` is 0; `rssi` is **−93 or better**; the box's queue holds **fewer than 100 unacked readings** (`ml:181`); the reading the box just sent was sampled within the **last hour**; the release has not expired; no open P1 alert; the kill switch is off; and no `reset: "ota"` reading in the last 24 h (that is why R6 and R7 use force-offer).

Force-offer skips **only** the per-device setting and the 24 h install gate. The kill switch, the window, battery, power, rssi and an open P1 still apply. It is one offer, for one box, within an hour:

```bash
cd "$APP" && $PY -m scripts.release force-offer <full sha256> --device $D --once
```

The two commands every "pass when" below uses:

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

```bash
cd "$APP" && $PY -m scripts.settings --device $D show
```

### 9B. The rows

- [ ] **R1 Boot.** Done in 7.12 to 7.14. First reading `poweron`, `1.7.0`, seq = PROV_SEQ0, first ack within 10 minutes, `sens` ok/absent, `crash` null.
- [ ] **The old-key 401 test.** Done in 7.15: both old keys `401`.
- [ ] **R2 Sensors.** Compare one reading with the room and the multimeter. Put a water drop on each rain plate. Take **3 camera shots at the mount angle** (the bracket at 30 to 45° down, no sky; shots come at 10:30, 12:15 or 14:00 IST with the panel in daylight, 7F). **Pass:** SHT45 against BME280 within **3 % RH and 0.5 °C**; DS18B20 against SHT45 within **0.5 °C**; battery and panel within **50 mV** of the multimeter; each plate reads dry, then wet; shots usable (**mean 40 to 215**: the `mean` in the photo's exposure fields, `cap:44-45`). If a sensor is off: fix wiring or calibration, rerun R2.
- [ ] **R3 Queue under power cuts.** Cut power by hand **10 times at random moments over 2 hours**, **at least 3 during an upload** (modem LED busy / `[batch]` on serial) and **2 during a photo relay** (Board B on, `[cam]` on serial). A cut means pull the battery lead (and the USB lead if attached), wait about 10 s, reconnect. **Pass:** `box_status` shows `missing` **none** and `ack_through` equal to the last allocated seq; no duplicates stored; no `lost` declared; the `D` count matches the held lines. A gap or duplicate is a firmware bug: **STOP**.
- [ ] **R4 Upload outage.** Antenna **off for 2 hours**, then on. **Pass:** the queue drains with no hands on the box; `missing` is empty; `q_unacked` is back to 0. If it does not drain, refit the antenna, watch 30 minutes, then debug.
- [ ] **R5 OTA apply over 4G.** Publish **1.7.1** (the same source as 1.7.0, version bumped, signed with the release key) as in G.1 to G.6. Start **between 09:00 and 15:00 IST**. Turn the global switch on: edit `$APP/.env` **by hand** to `OTA_ENABLED=1`, then `sudo systemctl restart agrisync-api`; then `cd "$APP" && $PY -m scripts.settings --device $D set ota_enabled=1 --why "R5"` and repeat `settings show` every few minutes until `signed seq` equals `applied seq`. **Pass:** the download completes and the trial ends `ota_state` = **`ok:1.7.1`** within 30 minutes. **1.7.1 is the season image** (unless R7 ends on 1.7.4): pin it so it is never deleted:

```bash
cd "$APP" && $PY -m scripts.release pin <full sha256 of 1.7.1>
```

  A `fail:*` or `rolled_back` makes the Pi halt the release; the box still runs 1.7.0. Find the cause, then build and publish the next unused version.
- [ ] **R6 Rollback over 4G.** Publish **1.7.2** (constructor crash) then, after it rolls back, **1.7.3** (wrong host). These are **bench envs on purpose**; the banner shows `BENCH IMAGE` and that is expected:

```bash
FW_VERSION=1.7.2 BENCH_FAULT=ctor_abort pio run -e cell_bench
```

```bash
FW_VERSION=1.7.3 BENCH_FAULT=bad_host pio run -e cell_bench
```

  Leave `BENCH_CELL_HOST` unset. Sign each (seq 2 and 3, `.pio/build/cell_bench/firmware.elf` for the ELF). The signing tool refuses BENCH strings unless you give its explicit override; check the exact flag name first:

```bash
python tools/sign_release.py --help
```

  The flag is `--allow-bench-fault-image` (`INS` R11.6). **Never** strip the strings or use `--no-env-check`. If there is no override: STOP and ask. Because R5 left a recent `reset: "ota"`, use **force-offer** for both. **Pass for 1.7.2:** `ota_state` = `rolled_back:1.7.2` within 2 boots, and the box runs 1.7.1 after. **Pass for 1.7.3:** it never reaches the server, so it rolls back at the **4-hour cap** (`fail:fetch`, an unproven rollback), **not at 30 minutes**; the box runs 1.7.1 after; do not fail the row for taking up to 4 h (this corrects the plan row, `RDY` §3). It is blamed (`rolled_back`, NVS `ota_bad`) on the second occurrence. The Pi halts a release on `rolled_back`, `fail:sig`, `fail:sha`. To prove the box-side `ota_bad`: re-stage that release to field, force-offer again, then watch 2 hours: **there must be no chunk GET for it** in the Pi log:

```bash
journalctl -u agrisync-api --since "2 hours ago" --no-pager | grep -i chunk
```

  Expect: the grep prints nothing for the rolled-back version. If it is downloaded again: **STOP**, `ota_bad` is not working. After both: stage the 1.7.1 release to `field` again (`cd "$APP" && $PY -m scripts.release stage <full sha256 of 1.7.1> field --why "back to season image"`) and **retire** 1.7.2 and 1.7.3 (`stage <sha> retired --why ...`). Run `unset BENCH_FAULT BENCH_CELL_HOST` before building anything else.
- [ ] **R7 Power cut during field OTA.** Build **1.7.4** as 1.7.1 with only the version bumped (field shell, `FW_VERSION=1.7.4`, seq 4), publish it and **force-offer** it. Cut power at about **50 %** of the download. Cut again **5 seconds into its trial boot**. **Pass:** never bricked: 1.7.1 keeps running after the first cut and the download restarts; after the second cut it boots in trial or rolls back; it ends on `ok:1.7.4` or back on 1.7.1, with the outcome reported. If it ended on 1.7.4, that is the season image from here (same code): **pin the 1.7.4 sha** and keep it published. A brick is impossible by design (the bootloader keeps the last valid image); if the box does not boot, power it off for 10 s and on. Do not cable it.
- [ ] **R8 Watchdog and crash home.** Open the serial monitor on the USB lead. Send **`P`**, then **`Y`** when it asks: the box panics. Later send **`W`**, then **`Y`**: this stalls the sampler. **Never send `C`.** Close the monitor. **Pass:** the box resets; the next upload carries `crash{}` and `reset: "watchdog"`/`"panic"`; the coredump is erased after the ack; the season image is still running (a crash is not a rollback once the image is valid). If there is no crash record in the next upload: **STOP**.
- [ ] **R9 Power and brownout, 48 hours.** Battery only, panel disconnected, normal schedule. (a) At the end of the 48 hours, with the battery at its lowest, watch the next scheduled upload and the next photo relay the shedding state allows. (b) Tap the battery lead off and on **10 times in about 5 seconds**, once during boot, once during a queue write burst, once during an upload. (c) Take the battery lead off for 1 hour, reconnect it with the battery still low and the panel still off. **Pass:** load shedding steps as the plan table says (state 1 → camera off, hourly uploads; 2 → slower; 3 → modem off, `pw:170-179`); the night current is measured; at 3 noon photos a day at least 90 % have mean 40 to 215 with exposure fields logged. (a) No reset during the modem's TX bursts (the `reset` count is unchanged). (b) Every bounce ends in a normal boot (`reset` is `brownout` or `poweron`), never a boot loop, and the queue is intact (`missing` empty after the next drain). (c) The box restarts by itself; the modem stays off until the battery is above the current shedding floor; at most 2 resets in the first 10 minutes; uploads resume; `missing` is empty. A boot loop is a STOP.
- [ ] **R10 Kill switch and season setting.** Build **1.7.5** (field shell, `FW_VERSION=1.7.5`, seq 5), publish it and stage it to `field`. Then:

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

  **Pass:** the offer is in a reply, yet 1.7.5 is **never downloaded** (no chunk GET in the Pi log, `ota_state` unchanged). The setting's `set_seq` is acked. **The box goes up with `ota_enabled=0`.** If 1.7.5 is downloaded: **STOP**, the kill switch does not work; do not install the box. Also set the global switch back: edit `$APP/.env` back to `OTA_ENABLED=0` **by hand**, then `sudo systemctl restart agrisync-api`. The season runs with **both switches off**.

**Emergency fix** (the only field OTA this season, for a fault that makes the box unusable, `INS 6F`, `PI 10b`): (1) build the fix as the next unused 1.7.x, with host tests and a mock run; (2) on the Pi set `OTA_ENABLED=1`, restart, and `set ota_enabled=1`; wait for the setting to be applied; (3) stage the release to `field` in daylight with the battery ≥ 12.4 V; (4) watch the trial to `ok:<ver>` (a failure rolls back by itself; the Pi halts the release and the box never retries it); (5) set `ota_enabled=0` again, then the global switch back to 0. The pinned season image stays published. `scripts.release kill` stops all offers at once.

Record the SHA-256 of the image that passed R1 to R10 (1.7.1, or 1.7.4 if R7 ended there) in `bench-results.md`.

---

## Part 10. The bench over-the-air rehearsal (MANDATORY)

`INS 6F2`. **This step is mandatory.** The emergency OTA is the only way to fix the box once it is on the pole, and it has never been tried on this box with the real keys. Do it here, at the desk, on the same box, while the USB cable is still available. **If any part fails, do not mount the box.** Fix the cause, then redo the failed part. Do it **after R10 and before Part 12**. The box must end on a good field image with `ota_enabled=0`.

**Rules for this rehearsal:**

- Every push needs a **higher `fw` version and a higher manifest `seq`** than anything the Pi or the box has seen (a downgrade and a replay are refused). The gate used 1.7.1 to 1.7.5 (seq 1 to 5). Use **1.7.6 with seq 6** for the good image and **1.7.7 with seq 7** for the rollback image. If those are used, take the next unused numbers.
- Set the version with `FW_VERSION` at build time; `sign_release.py` refuses a `--version` the image was not built with.
- An offer is made only when **all** hold: the time is **09:00 to 16:00 IST**; the battery is **12.4 V or more** (the bench supply must give that); the signal is **−93 dBm or better**; the box sent a reading **within the last hour**; `OTA_ENABLED=1` is in the Pi `.env` and the API was restarted; the per-device `ota_enabled` is 1; and the unacked queue is under 100. Do the rehearsal **inside the window**.
- The box has the USB lead on. Never send `C` or `c`.

### Rehearsal stage 1: the good push (the success path)

**10.1 [MAC] Build the good image in the field shell** (7.1 in effect, `AGRISYNC_KEYS_DIR` set, no `***` in the banner). `INS R11.1`:

```bash
FW_VERSION=1.7.6 pio run -e esp32dev
```

Expect: `build_env.py: esp32dev FIRMWARE_VERSION=1.7.6 DEVICE_ID=esp32-smoke-01`. A refusal about the keys means 3.9 or `AGRISYNC_KEYS_DIR` is wrong: fix it and rebuild.

**10.2 [MAC] Sign it, then build the release folder** (G.2 and G.3 with `--header`, `INS R11.2`):

```bash
python tools/sign_release.py .pio/build/esp32dev/firmware.bin --version 1.7.6 --min 1.7.0 --seq 6 --expires-days 30 --key ~/agrisync-keys/release_k1.pem --out ~/agrisync-dist-1.7.6 --env <path to the main AgriSync .env on the Mac>
```

```bash
python ~/Project/worktrees/rootstock-2/scripts/sign_release.py --image ~/agrisync-dist-1.7.6/firmware-1.7.6.signed.bin --elf .pio/build/esp32dev/firmware.elf --fw 1.7.6 --min 1.7.0 --seq 6 --expires-days 30 --key ~/agrisync-keys/release_k1.pem --header ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/src/keys_pub.h --out ~/agrisync-rel-1.7.6
```

Expect: `signed 1.7.6: sha256 <16 hex>... -> <folder>`. `--out` must not exist: remove it and rerun if it does. Copy it to the Pi:

```bash
scp -r ~/agrisync-rel-1.7.6 <user>@<pi>:agrisync-rel-1.7.6
```

**10.3 [PI] Publish and stage** (`INS R11.3`):

```bash
cd "$APP" && $PY -m scripts.publish_firmware --release ~/agrisync-rel-1.7.6
```

```bash
cd "$APP" && $PY -m scripts.release stage <full sha256> field --why "bench rehearsal"
```

Expect: `installed 1.7.6 ... at stage bench`, then `1.7.6 -> field`.

**10.4 [PI] Switch OTA on, in this order: global first, then per device** (`INS R11.4`). Edit `$APP/.env` **by hand** to `OTA_ENABLED=1` (never print the file), then:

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

Expect: `ota_enabled override: 1 (set)`, `global OTA_ENABLED: 1`, and `signed seq` equal to `applied seq`. If it never applies, the box is not sending batches: check the link first (Part 14).

**10.5 [PI] Watch the box take it** (`INS R11.5`):

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

```bash
cd "$APP" && bash tools/pi_check.sh --device "$D"
```

On the serial monitor you see `[ota] offer: start 0, manifest 0`, `[ota] 1.7.6 offered, ... downloading between readings`, `[ota] 1.7.6 checked and installed: rebooting into it on trial`, `[boot] ... fw 1.7.6 ...`, then `[trial] passed: image marked valid`.

**Pass:** the `PI_STATE` line shows `ota_state=ok:1.7.6`, `box_status` shows `firmware 1.7.6`, and the serial reports the new version. No offer means a gate above is not met (time, battery, signal, a reading in the last hour, the switches, an open P1 from `scripts.release alerts --device $D`): do not touch the box; wait for a fresh reading in the window. **`ota_state` `fail:sig` or `fail:sha` means STOP: the signing chain is wrong. Do not mount.**

### Rehearsal stage 2: the rollback check (the failure path)

The aim is to prove the box returns to a good image when a new image fails its trial.

**10.6 [MAC] Build a bench fault image from the same code** (a bench env, with the version bumped; `INS R11.6`):

```bash
BENCH_FAULT=ctor_abort FW_VERSION=1.7.7 pio run -e cell_bench
```

Sign it as in 10.2 with `--version 1.7.7 --seq 7`, adding **`--allow-bench-fault-image`** to `tools/sign_release.py` (it refuses a bench image without it). Build the Rootstock release folder, copy it, publish it as in 10.3. **Stage it to `field` only for this bench test, and retire it right after (10.8).** The image carries BENCH strings, which the main tool would normally refuse: that is why the flag exists and why it must never be staged anywhere but here. If the bench build or the signing refuses, use the fallback below instead of forcing it.

Force the offer once (it skips only the per-device and 24-hour gates):

```bash
cd "$APP" && $PY -m scripts.release force-offer <full sha256 of 1.7.7> --device $D --once
```

**Pass:** the box downloads 1.7.7, boots it in trial, the fault fires, and the bootloader returns to 1.7.6. The next `PI_STATE` shows **`ota_state=rolled_back:1.7.7`** and the box runs 1.7.6 again. The Pi halts that release by itself. If `ota_state` is `fail:fetch:1.7.7`, the trial was not proven either way (a link problem): retire it, wait, and redo this part with a new version and seq (1.7.8, seq 8). **Never stage the same image twice.**

**Fallback if there is no usable bench fault:** push a release whose image sha does not match its manifest (a corrupted copy of the 1.7.7 image with a new seq), force-offer it, and expect `ota_state=fail:sha:<ver>` with the old firmware (1.7.6) still running. This proves a bad download is refused, but not a bad boot. (The full trial rollback is also proven on the host by the simulator's `ota_rollback` scenario; this bench part proves it on the real box.)

### Rehearsal stage 3: put everything back

**10.7 [PI] Switch OTA off, in the reverse order** (`INS R11.7`):

```bash
cd "$APP" && $PY -m scripts.settings --device $D set ota_enabled=0 --why "rehearsal over"
```

Wait until `settings show` reports `signed seq` equal to `applied seq`. Then edit `$APP/.env` back to `OTA_ENABLED=0` **by hand** and restart:

```bash
sudo systemctl restart agrisync-api
```

**10.8 [PI] Retire the bench image, and pin the season image** (`INS R11.8`):

```bash
cd "$APP" && $PY -m scripts.release stage <full sha256 of 1.7.7> retired --why "rehearsal done"
```

```bash
cd "$APP" && $PY -m scripts.release pin <full sha256 of 1.7.6>
```

(If a pin from R5 or R7 exists, the season image is the **last good** one: 1.7.6 after this rehearsal. `release pin` marks it so it is never deleted and cannot be retired until unpinned.)

**10.9 [PI] Prove the end state** (`INS R11.9`):

```bash
cd "$APP" && bash tools/pi_check.sh --device "$D"
```

**Pass:** `RESULT PASS`, the `PI_STATE` line shows `ota_enabled=0` and `fw=1.7.6`, and `OTA_ENABLED=0` is back in `.env` (check with `grep -E '^OTA_ENABLED=' "$APP/.env"`). No release is staged to `field` apart from the pinned season image. **The box runs 1.7.6, a good field image** (the same code as the gate image, version bumped, as in R7). **Record its sha256 in `bench-results.md`: it is the season image from here.** If the box is not on 1.7.6, or `ota_enabled` is not 0, you are not done: **do not mount the box.**

**Do not mount the box until all three stages pass.**

- [ ] Rehearsal stage 1 passed: `ok:1.7.6`.
- [ ] Rehearsal stage 2 passed: `rolled_back:1.7.7` (or `fail:sha:<ver>` for the fallback).
- [ ] Rehearsal stage 3 passed: `ota_enabled=0`, `OTA_ENABLED=0`, 1.7.6 running and pinned, `pi_check` `RESULT PASS`. Season image sha256 written in `bench-results.md`.


---

## Part 11. The 31 hardware-pending rows of `READY.md`, as a checklist

`READY.md` has **126 rows PROVEN-HOST** (a test already passes on the host), **31 HARDWARE-PENDING** and **0 OPEN**. The 31 below can only be proven by you, on the hardware. Tick each when you have the proof in `bench-results.md`. The right-hand column says where this guide proves it.

**2.1 Build and safety**

- [ ] **Bluetooth memory released, CPU 80 MHz.** Proof: the boot line `[boot] heap <a> -> <b> after BT release` has `b` larger than `a` (`main:1487`), and the night current in 5.8 is the real low figure. *(Part 5, 5.4 and 5.8.)*
- [ ] **Bench-only filesystem self-test.** Proof: `[fs-selftest] rename-replace x50: PASS (0 bad)` after each of 20 power cuts. *(Part 6, B16.)*
- [ ] **Switches default off at reset (G13).** Proof: holding EN keeps the modem LED off and Board B off; both stay off after release until the firmware turns them on. *(2.17.)*
- [ ] **Boot strap check, five power cycles.** Proof: 5/5 normal boots, never `waiting for download`. *(5.10.)*

**2.3 Auth and keys**

- [ ] **Real release and settings keys generated, backed up offline, public header committed with the FIELD marker.** Proof: three `keys.py check` runs print `MATCH`; `mac_check` shows `PASS KEYS-FIELD`, `KEYS-DIFF`, `KEYS-MATCH`; six `same` lines for the offline backup. *(3.7 to 3.11, 7.5.)*

**2.5 OTA and trial**

- [ ] **Rollback on real hardware.** Proof: B2, B3, B5 show `rolled_back:<ver>` with 1.7.1 running, and the rehearsal shows `rolled_back:1.7.7` (or `fail:sha`). *(Part 6 and Part 10, 10.6.)*

**2.6 Modem, sensors, power**

- [ ] **T8 modem recovery on a real cell link (ladder, DNS fallback).** Proof: B10 (a) to (e): each recovers alone; (e) shows the `AT+CDNSCFG="1.1.1.1","8.8.8.8"` line and whether the reply is `OK` or `ERROR`. *(6.12.)*
- [ ] **T9 sensors on real hardware.** Proof: `sens` all `ok`/`absent`, plausible values (5.5), the B12 faults recover with no garbage numbers, and R2 agrees. *(5.5, 6.11 B12, R2.)*
- [ ] **T10 battery calibration against a meter.** Proof: `K` saved gains for `b` and `p`; `battery_v` and `panel_v` within 50 mV of the meter. *(5.9, 9.1.)*

**2.7 Camera**

- [ ] **Photo "done" pulse seen on Board B's LED.** Proof: note what the status LED does at the end of a shot. The Board B code lights it while the camera is healthy and switches it off before sleeping; I found no separate blink in the source (`camB:365,393`). Write down exactly what you see. *(6.12 "things to note", 7F.)*
- [ ] **Camera mount, aim, no sky in frame.** Proof: three test shots at the mount angle, mean 40 to 215, no sky visible. *(12.7, R2.)*

**2.8 Sim and end-to-end**

- [ ] **Bench Wi-Fi transport.** Proof: the mock server shows `POST /api/v1/sensors/readings/batch` from the box within 2 minutes of the first flash, and B1 completes. *(6.5 to 6.8.)*
- [ ] **Bench cases B1 to B16.** Proof: each case's pass line in Part 6 ticked. *(Part 6.)*

**2.9 Release gate**

- [ ] **R1** Boot. *(7.12 to 7.14, 9B.)*
- [ ] **R2** Sensors. *(9B.)*
- [ ] **R3** Queue under power cuts. *(9B.)*
- [ ] **R4** Upload outage. *(9B.)*
- [ ] **R5** OTA apply over 4G, `ok:1.7.1`. *(9B.)*
- [ ] **R6** Rollback over 4G; **1.7.3 (bad host) rolls back at the 4-hour cap, not at 30 minutes.** *(9B.)*
- [ ] **R7** Power cut during field OTA. *(9B.)*
- [ ] **R8** Watchdog and crash home. *(9B.)*
- [ ] **R9** Power and brownout, 48 hours. *(9B.)*
- [ ] **R10** Kill switch and season setting. *(9B.)*

**2.10 Install**

- [ ] **Desk build: fuse, switch resistors, modem capacitor.** Proof: fuse fitted on the + lead (and out until last), 10 kΩ gate-source on both switches, modem capacitor value written down. *(2.1, 2.3, 2.9.)*
- [ ] **Desk build: wiring, TVS diodes, connectors, resistance checks.** Proof: every box in 2J ticked. *(2.7 to 2.14, 2J.)*
- [ ] **Desk build: buck output 4.9 to 5.2 V.** Proof: the multimeter reading, with and without the boards. *(2.5, 2.16.)*
- [ ] **Desk image flash and switch test (`M` and `B` commands).** Proof: both toggle on and off with the monitor text. *(5.3 to 5.7.)*
- [ ] **Desk build: idle and night current, feed choice.** Proof: four numbers written down and the lower feed chosen. *(5.8.)*
- [ ] **Mount sensors.** Proof: SHT45 and DS18B20 in or below the shield, camera on the bracket, MLX in the tube pointing up. *(12.7.)*
- [ ] **Pre-install checklist (plan).** Proof: every box in 12.4 ticked. *(12.4.)*
- [ ] **Bench OTA rehearsal** (one good push `ok:<ver>`, one rollback `rolled_back:<ver>`, before the field mount). *(Part 10.)*

---

## Part 12. Retire the bench, seal the box, mount prep, pre-departure checklist

### 12A. Retire the bench keys and checkout (`INS 6G`)

Do this after the gate passes and the rehearsal passes, before the box leaves the desk.

**12.1 [MAC] Remove the bench checkout.**

```bash
git -C ~/Project/worktrees/firmware-1-7 worktree remove --force ~/Project/worktrees/bench-1-7
```

Expect: the folder is gone and `git -C ~/Project/worktrees/firmware-1-7 worktree list` no longer lists it. If it fails: close any Terminal inside it.

**12.2 [MAC] Remove the bench keys.** They have served their purpose and the old bench device key is no longer accepted by the Pi. **Make sure the offline backup in 3.8 exists first.** This does not touch `~/agrisync-keys/`.

```bash
rm -rf ~/agrisync-bench-keys
```

*(`INSTALL.md` 19.30 also removes the bench venv. **I suggest you keep `~/agrisync-bench-venv`**: it holds no key (3.3), and an emergency OTA later needs `cryptography` and `esptool`. If you delete it, rebuild it with the two commands in 3.3.)*

**12.3 [MAC] Tidy the provisioning folder.** Remove the wrapped fragment (`INS 19.31`). **Keep the bare device key** (`esp32-smoke-01.hex`) on the Mac for `mac_check post`, **and** copy it and the CF file to your offline drive (`PI 5b` says keep the bare key in your offline store):

```bash
rm -f ~/.agrisync/provision/device-keys.new
```

```bash
cp -p ~/.agrisync/provision/esp32-smoke-01.hex ~/.agrisync/provision/cf-access.txt "/Volumes/<drive>/agrisync-keys-backup/"
```

```bash
for f in esp32-smoke-01.hex cf-access.txt; do cmp -s ~/.agrisync/provision/$f "/Volumes/<drive>/agrisync-keys-backup/$f" && echo "same $f" || echo "DIFFERENT $f"; done
```

Expect: `same` twice.

### 12B. Chip revision (`INS 6H`): read-only, no eFuses burned

**12.3a [MAC] Record the chip revision.** Close the monitor. This only **reads**:

```bash
python -m espefuse --chip esp32 --port <PORT> summary
```

Expect: a table of eFuse fields and the chip revision. **Never run any `burn_*` subcommand** (rule 11). If `-m espefuse` is not found in your venv, run `python -m espefuse --help` and tell your helper: do not install anything to get around it. *(`INSTALL.md` says only "espefuse summary"; the exact command line is mine.)*

### 12C. The pre-install checklist (`INS 6H`): every line, with how to check

**If one line is not ticked, the box does not go.**

**12.4 Checklist.**

- [ ] **Task 0 dump verified and a copy is off the Pi; the camera SD is copied.** *(1.3, 1.4, 1.7.)*
- [ ] **`test/run_all.sh` passes, `pio run` passes for both boards, the image is at most 90 % of the slot, the ELF is archived on the Mac.** Proof: `suites passed: 24, failed: 0` (3.4); both builds `SUCCESS` (7.2, 7.3); `ls -l .pio/build/esp32dev/firmware.bin` at most 1,179,648 bytes; `~/agrisync-elf/` has the ELF (9.2). The "uploaded to Rootstock for crash symbolisation" part: the Rootstock `sign_release.py` takes the ELF into the release folder, which is published to the Pi (G.3 to G.5).
- [ ] **B1 to B16 and R1 to R10 all pass, recorded in `bench-results.md` with the SHA-256 of the image that passed R1 to R10; the image on the box is that one.** *(Parts 6 and 9, 10.9.)*
- [ ] **`ota_enabled=0` is applied and acked; the season image stays published and pinned on the Pi.** Proof: `settings show` has `signed seq` = `applied seq` and `ota_enabled override: 0 (set)`; `scripts.release list` shows the season image at `field` with a pin. *(10.7 to 10.9.)*
- [ ] **The bench OTA rehearsal passed.** *(Part 10.)*
- [ ] **Chip revision recorded; no eFuses burned.** *(12.3a.)*
- [ ] **NVS holds the new HMAC key and the CF token; the old key is rejected by the server.** Proof: `provision.py check` printed `hkey` (and `cfid`/`cfsec`) in 7.8; the 401 test in 7.15.
- [ ] **The release private keys are in `~/agrisync-keys/` plus an offline backup, not in git; `keys_pub.h` matches them.** Proof: `git -C ~/Project/worktrees/firmware-1-7 ls-files | grep -iE '\.pem$'` prints **nothing**; three `MATCH` (3.10); `cmp` backup lines `same`.
- [ ] **`SETTINGS_PUB` matches the Pi's settings key: the box applied one live signed setting from the real server.** Proof: `settings show` has `signed seq` equal to `applied seq` (it did, after R10 and in 10.7).
- [ ] **The season image is published on the Pi as the current version** (so the trial's chunk check and any emergency fix work). Proof: `scripts.release list`.
- [ ] **Battery calibration done; resting voltage and `power_state` look right on the dashboard.** Proof: 9.1; `power_state` is 0 in the newest reading (battery and panel volts are not on the dashboard: read them from Mongo, 7E).
- [ ] **Night current measured, and the 3-day fog estimate recomputed with it; if under 3 days, buy the LiFePO4 now.** *(5.8.)* How to compute: battery capacity (7 Ah × usable fraction) ÷ night current in A, in hours; 3 days is 72 hours. The usable fraction of a lead-acid battery is NOT IN SOURCES: ask before trusting the estimate.
- [ ] **The modem P-FET and DTR work; PWRKEY works if wired.** Proof: `M` toggles the modem supply (5.6); sleep/wake works in B1 over cellular; B10(d) for PWRKEY.
- [ ] **One live reading shows every sensor field present: values where fitted, null where not; `sens` is all `ok` or `absent`.** *(7E, newest reading.)*
- [ ] **Three camera test shots at the mount angle are usable.** *(R2, 12.7.)*
- [ ] **The rain plates and the comparator boards are coated (not the sensing faces); glands sealed; silica gel in; fuse fitted.** *(12.5.)*
- [ ] **The SIM data pack lasts at least 30 days, and the expiry alert is set on the server.** The SIM pack's remaining days are on your operator's app. **The server-side expiry alert has no procedure in the sources I was given**: do not tick it silently; note "no procedure found" and tell your helper.
- [ ] **The serial `C` command has not been used, and the `C`/`Y`/ID gate is present.** The gate is in the code: `C` asks for `Y`, then for the device id, before it formats the queue (`main:1410-1419`). You never used `C`.
- [ ] **Rootstock: port 5000 is closed to the outside, the four alerts fire on test, and `ack_through` and `missing` work.** *Port 5000:* the box reaches the Pi through your tunnel (4.15); on the Pi `ss -ltnp | grep 5000` shows the API listening on `0.0.0.0:5000` (LAN); check your **router has no port-forward for 5000** and, from a phone on **mobile data (not Wi-Fi)**, `http://<your public IP>:5000/health` does not answer (a test I added; there is no scripted check). *"The four alerts fire on test":* **there is no test procedure for this in the sources I was given** (`PI` lists the alert router as not built); `scripts.release alerts --device $D` lists alerts. Write "no procedure found" and tell your helper. *`ack_through` and `missing` work:* proven by `box_status` (R3 and R4).
- [ ] **The bench keys and the bench checkout are gone.** *(12.1, 12.2.)*

### 12D. Seal the box and prepare the mount

The lid is never opened in the field and the box is never cabled again (`INS 7.1`, `7.2`). **Everything inside is finished at the desk.**

**12.5 [USER] Coating and sealing at the desk.** (`BOM` #16, `INS 6H`.) Only after the bench and the gate pass.

| ☐ | Item | What to do | Source |
|---|---|---|---|
| ☐ | Solder joints and boards | Conformal-coat the boards and solder joints | `BOM` #16 |
| ☐ | **Rain plates and the comparator boards** | Coat them, but **not the sensing faces** | `INS 6H` |
| ☐ | Sensing faces, sensor openings, the camera lens, the SIM holder, the SD slot, the USB socket, the EN button, antenna and all connectors you still need to touch | **Do not coat.** Mask them before spraying (general practice; my addition) | |
| ☐ | **Cable glands (IP68)** | PG7 for sensor cables, PG9 to PG11 for the solar cable. Tighten each so the cable cannot slide; plug every unused gland hole | `BOM` #15, `INS 6H` |
| ☐ | **Drip loops** | Let every cable hang in a low U before it enters a gland, so water runs off it, not in | general practice; my addition |
| ☐ | **Silica gel** | Put a fresh pack inside, last, just before the lid closes | `INS 6H` |
| ☐ | **Fuse fitted** | The 3 A fuse is in its holder on the battery + lead, and the lead is secure | `INS 6H`, `S17` A1 |
| ☐ | **Enclosure** | ABS, opaque white, IP65 or better, with its gasket seated and every lid screw tight | `BOM` #14 |
| ☐ | **BME280 is OUTSIDE the box**, in the radiation shield | Never sealed inside; in sun it reads 5 to 15 °C hot | `BOM` warning |
| ☐ | **Labels** | Write the colour code (2A) and the device id on a card; put it inside the lid | my addition |
| ☐ | **Photograph** the inside of the box (before closing) and every connection | for your records (my addition; keep the photos private) | |

**12.6 [USER] Final bench state before sealing.** With the lid still open, the box connected, one last cold boot from the battery and the USB lead on:

- [ ] `?` shows `fw` the season image (1.7.6 after the rehearsal), `key stored`, `ota 0`, `twdt ok`, `crash none`, `trial no`.
- [ ] The newest reading in Mongo has `sens` all `ok` or `absent`.
- [ ] `bash tools/pi_check.sh --device "$D"` ends `RESULT PASS`; `mac_check.sh post ... --fw <season fw>` ends `RESULT PASS` (8.1).
- [ ] No `FAIL` anywhere; nothing in `release alerts`.

**12.7 [USER] Mount prep** (`S17` F18 to F20, `RDY`). Do a dry run on the table or a stand:

- [ ] **SHT45, BME280 and the DS18B20 canopy probe in or below the DIY radiation shield** (the BME280 outside the box).
- [ ] **The camera on its bracket, 30 to 45° down at the canopy, with no sky in the frame.** Take the three test shots at that angle (R2): mean 40 to 215, the grey/white balance card in frame. Fix the angle now, not on the pole.
- [ ] **The MLX90614 in the 25 mm tube, pointing straight up.**
- [ ] **The soil DS18B20 cable length and burial depth decided.** *(Depth is NOT IN SOURCES: decide it yourself and write it down.)*
- [ ] **The antenna:** position and cable routed so it is not shielded by the metal pole and not pinched (placement guidance is NOT IN SOURCES; the modem has to reach `rssi` of −93 or better for OTA, so check `rssi` after mounting, 13.5).
- [ ] **The panel and its cable** routed to the controller through the PG9 to PG11 gland (solar cable gland size per `BOM` #15).
- [ ] The **pole, clamps, cable ties and stand-offs** are packed (the mount hardware is NOT IN SOURCES).

**12.8 [USER] Final pre-departure checklist.** Tick every one. If one is not ticked, the box does not go.

- [ ] 12.4 is fully ticked.
- [ ] The box runs the **season image**, `ota_enabled=0`, `OTA_ENABLED=0` in the Pi `.env`, the season image pinned on the Pi.
- [ ] I have **PROV_SEQ0** and the season-image **sha256** on paper (not in a file that goes into git).
- [ ] The **Pi is healthy**: `pi_check.sh` `RESULT PASS`; backups copied off the Pi and kept.
- [ ] **No private key, `.env`, HMAC secret, Wi-Fi password or CF token** is in the repo: `git -C ~/Project/worktrees/firmware-1-7 status --short` shows nothing unexpected.
- [ ] The **soil probe is fitted** and the roles are right (canopy follows the air; soil changes slowly).
- [ ] The **SIM** is seated and its data pack has at least 30 days left.
- [ ] The **antenna** is screwed on.
- [ ] **Battery fully charged** (rested above 12.4 V).
- [ ] **The lid is closed** except that the battery lead is the last thing to connect in the field.
- [ ] I will **not** bring a laptop to the pole for the box: it is never cabled again (`INS 7.1`).
- [ ] **No exact coordinates** are written in any file I have pushed or any chat.

**12.9 [USER] The box is field-ready.** The whole box is assembled, proven and sealed; it only needs carrying to the field.

**12.10 [MAC] (optional) Push this guide.** If you edit `FIELD_GUIDE.md`, commit it, then push **only** the `firmware-1.7` branch, over SSH (the HTTPS origin has no credentials). **Never push `main`.**

```bash
git -C ~/Project/worktrees/firmware-1-7 push git@github.com:NikhilSiddhu/AgriSync.git firmware-1.7:refs/heads/firmware-1.7
```

---

## Part 13. Field placement and first-day checks

`INS 7` and `INS 8`. Do the mount only after Part 12 is fully ticked.

**13.1 [USER] Power the box down and unplug the USB lead.** The box is never cabled again after install. Expect: the box is off, the lid is closed. If you need the cable again, the box is not ready: go back to the gate.

**13.2 [USER] Carry the box to the pole.** **Do not open the lid in the field.** Fit it at the mount angle used for the three camera test shots. Seal the glands. Check the silica gel. Fit the shield, the MLX tube, the camera bracket and the panel as prepared in 12.7.

**13.3 [USER] Connect the 12 V battery lead by hand and close up.** The box does a **cold boot**, as in R1. Expect: the modem LED shows activity within a minute. If nothing powers: check the fuse and the lead. **Do not cable the box. Do not open it for a serial lead.**

**13.4 [USER] Do not touch it again.**

**13.5 [PI] First contact, from the Pi, from the first minutes after power-on.** First contact is a pass only when **all five** hold:

1. **Readings arrive and the seq continues without a gap**: new readings continue after the last gate seq, `missing` empty, no repeat.
2. **`fw` is 1.7.x** (the season image).
3. **The trial is proven**: an acked upload, a healthy sample, and the OTA path ok (`ota_state` `ok:<ver>`, or no trial pending).
4. **Photos arrive from Board B.**
5. **`rssi` and the battery are in range**: `rssi` at least −93, battery at least 12.4 V in daylight, `power_state` 0.

Run every few minutes for the first hour:

```bash
cd "$APP" && $PY -m scripts.box_status --device $D
```

Watch: `ack_through` **rising** between runs, `missing` **none**, `max_seq` at or just above `ack_through`, `q_unacked` small and falling, `firmware` 1.7.x, `ota_state`.

```bash
cd "$APP" && $PY -m scripts.settings --device $D show
```

Check `signed seq` equals `applied seq` and that it shows `ota_enabled override: 0 (set)`.

```bash
journalctl -u agrisync-api -n 50 --no-pager
```

Check there are **no tracebacks**, and **no `no key for device` or 401 line for the device**. A 401 means the key on the box and the key on the Pi differ (`signature mismatch`); `no key for device` means the `device-keys.json` entry or the secrets folder is wrong; `clock_skew` a few times at first contact is normal.

**Photos.** A new photo file arrives at the next slot (10:30, 12:15 or 14:00 IST). A 1.7 box's photos are in the photo store (not `canopy/`; `INSTALL.md` 8 names `canopy`, `PI 9d` and the code use `photos/sha256/`; use this):

```bash
find "$APP/data/photos" -name '*.jpg' -mmin -180 | head -5
```

```bash
cd "$APP" && $PY -m scripts.release alerts --device $D
```

Expect: **no open P1**.

Run the checker pair once more. On the Pi:

```bash
cd "$APP" && bash tools/pi_check.sh --device "$D"
```

On the Mac:

```bash
bash ~/Project/worktrees/firmware-1-7/firmware/synthetic_wifi/tools/mac_check.sh post --key-file ~/.agrisync/provision/esp32-smoke-01.hex --device esp32-smoke-01 --fw <season fw> --pi http://<pi-lan-ip>:5000 --pi-state '<the PI_STATE line>'
```

Expect: `RESULT PASS`; `LAST` a recent contact, `OTA` shows `ota_enabled=0`, `PIHEALTH` and `PIDB` pass, `SIGGET` passes (200, or 404 meaning nothing on offer). `DEV`, `KEYFP`, `SETFP` and `SEQ0` match the Pi's `PI_STATE`. A FAIL or a mismatch means the Pi and the box disagree: see Part 8 and Part 14.

**13.6 First-day timetable.**

| When | Check | Pass |
|---|---|---|
| Power-on | modem LED active within 1 minute | |
| +10 min | first acked upload (`ack_through` moves) | within 10 minutes |
| +1 h | `box_status` every few minutes: no gap, `rssi` ≥ −93, `q_unacked` small | |
| First slot (10:30, 12:15 or 14:00 IST) | one **photo** arrives; mean looks right; no sky in frame | 4 of the 5 conditions |
| End of day | battery ≥ 12.4 V in daylight, `power_state` 0, `sens` all `ok`, no open P1 | |
| +24 h | all five conditions held for 24 hours, **including one noon photo and one full queue drain** | **first contact done** |

Keep `ota_enabled=0` for the season. Keep the season image pinned and published. Check the dashboard: the live reading shows every sensor field (battery and panel volts via Mongo, 7E), `sens` is all `ok` or `absent`, `power_state` is 0.

- [ ] First contact: all five conditions for 24 hours, including a noon photo and a full queue drain.

---

## Part 14. Troubleshooting: the top failures and their fixes

Find the symptom. Try the fix. **If it is not on the list, stop and do not improvise.** A chatbot can help you read an error message, but it does not know this box. **Never paste a key, a password or a token into one.** Logs: the build output in your Terminal (`***` = bench build); the box's serial boot log (bench and desk only: `[boot]`, `[seq]`, `[key]`, `[modem]`, `[batch]`, `[cam]`, `[photo]`, `[ota]`, `[trial]`, `[set]`, `[power]`, `?`); the Pi: `journalctl -u agrisync-api -n 80 --no-pager`, `journalctl -u agrisync-api -f`, `systemctl is-active agrisync-api agrisync-dashboard agrisync-serial-bridge` (the serial bridge stays **inactive** for the season), `docker logs --tail 50 mongo`, `$APP/data/acks.log`.

### 14A. Building and flashing

| Symptom | Likely cause | Fix |
|---|---|---|
| Build banner shows `***` | A BENCH build: `BENCH_FAULT`, `BENCH_CELL_HOST` or the Wi-Fi variables are set in this shell, or you built a bench env | Fresh Terminal; `unset BENCH_FAULT BENCH_CELL_HOST WIFI_SSID WIFI_PASSWORD PI_HOST`; build `-e esp32dev` |
| Build stops: `PROV_SEQ0` (or `CELL_APN`) missing | Not set in this shell | `export PROV_SEQ0=<N> CELL_APN=<apn>`; every new Terminal needs it again |
| Build stops: `AGRISYNC_KEYS_DIR` not set, FIELD marker, TEST key, or no match | `keys_pub.h` is a test/bench header, or the shell has no keys dir | `export AGRISYNC_KEYS_DIR=~/agrisync-keys`; redo 3.9 with `--field`; the three checks in 3.10. **Never edit the check** |
| Build refuses `FW_VERSION` | Not `1.7.x` with up to 3 digits | e.g. `FW_VERSION=1.7.1` |
| `keys.py check` does not print `MATCH` | Header does not match the private key, or is still the TEST/BENCH header | Redo 3.9 with the real keys; run all three checks; do not flash until all match |
| `keys.py gen` refuses | Output folder already has keys, or K1 = K2 | Never overwrite; use the existing set only if all three checks match |
| `sign_release.py` refuses | `.env` secret inside the image, BENCH strings, version differs from `--version`, over the slot, not an ESP image | Rebuild from a clean field shell with the same `FW_VERSION`; never `--no-env-check` in the field flow |
| Rootstock `sign_release.py` refuses the key | `--header` missing, or the key does not match the header the box was flashed with | Give `--header .../src/keys_pub.h` and the right key |
| `esptool` cannot connect (`Failed to connect`, `No serial data received`) | Wrong port, charge-only cable, a serial monitor open, or the other board plugged in | `Ctrl-C` the monitor; data cable; one board only; re-run `ls /dev/cu.usbserial* /dev/cu.SLAB* /dev/cu.wchusb*`; hold BOOT while it says `Connecting...` |
| Board B upload fails or hangs | IO0 not grounded, FTDI not on 5 V, TX/RX not crossed, or Board A's lead still connected | Fix as in 6.3; remove the IO0 jumper only after the upload |
| Board A prints `waiting for download` or will not boot | A strap pin (GPIO2, GPIO12, GPIO15) is held wrong at reset | Disconnect the TPL5010 DONE wire and the rain plate #2 power wire; retest; fix what pulls the pin |
| No output on the serial monitor | Wrong port; the board is in the bootloader; a charge-only cable | `Ctrl-C`, re-find the port, press EN |
| `[key] NO DEVICE KEY` after the field flash | The key image was never written or was erased by the app flash | `erase_flash` and redo 7.7 to 7.9 in order |
| `[seq] first boot` shows the wrong number | The key image went on after the app, or `PROV_SEQ0` was wrong | `erase_flash` and redo from 7.7 with the right `PROV_SEQ0` |

### 14B. Hardware and sensors

| Symptom | Likely cause | Fix |
|---|---|---|
| `M` or `B` does nothing | P-FET wiring, or the switch module is inverted | Check the P-FET and its 10 kΩ; if the LED does the opposite of the text, **stop and ask: do not edit firmware** (`modem:96-99`) |
| A load is on while EN is held | The 10 kΩ gate-source resistor is missing | Fuse out; fix 2.3 |
| `B: refused, the modem is on (G3)` | By design: camera and modem are never on together | `M` first |
| A sensor shows `absent` or `dead` | Wrong address, wiring, or no power from GPIO33 | Measure GPIO33 (about 3.3 V after boot); check SDA/SCL and the pull-ups; it is re-probed hourly |
| All I2C sensors go `suspect` | SDA or SCL shorted, or GPIO33 supply sags | Check for shorts; the ladder power-cycles the I2C supply by itself |
| `sht_*` readings are −45 or 130 | Should be impossible: bad values are rejected | Report it; check B12 was done |
| `battery_v` is far from the meter | Divider is not 5 × 10 kΩ over 10 kΩ, or A2/A3 swapped | Fix the divider; then `K` |
| `K: points refused` | The fitted gain is outside 0.8 to 1.2 | Fix the divider, not the gain |
| Canopy and soil temperatures look swapped | The DS18B20 roles were pinned in the wrong order at first boot | Only `erase_flash` resets them: redo 7.6 to 7.11 fitting the canopy probe first |
| Modem never prints an IMEI | No power, UART voltage mismatch, TX/RX swapped, SIM not seated, antenna off | Check 2E; a 1.8 V UART needs a level shifter; antenna on before power |
| Modem resets during an upload | The supply sags in TX bursts (up to 2 A) | Check the buck (3 A) and the capacitors at the buck and the modem (2.5, 2.9) |
| Registered but the POST fails | Wrong `CELL_APN`; CF token wrong; HTTPS handshake (`715`) or DNS (`713`) errors | Rebuild with the right APN; check the token file; `713` twice makes the box set public DNS by itself |
| Board B `[sd] mount failed` | Card not FAT32 or larger than 32 GB | Reformat FAT32, 32 GB or smaller |
| Board B `[cam] sensor PID ... unrecognised - suspect a loose ribbon cable` | The camera ribbon is loose | Reseat the ribbon |
| No photo on the Pi | Board B has no SD card, was not flashed, is not powered (the modem was on, `power_state` above 0, panel below 6.0 V, or no time yet), or a refusal (`413 too large`, `507 photo quota full`, `500 storage`) | Check the SD card, re-flash Board B (7.10), check `PHOTO_DIR`/quota/permissions, then the slot rules in 7F |
| Photos are black or white | Exposure outside `mean` 40 to 215 | The camera retries by itself; check the angle and the sky in the frame (12.7) |
| `reset` shows `brownout` repeatedly | Weak supply or battery | Check the controller, the fuse and the leads; the box sheds load by itself |
| `power_state` above 0 | Battery low (shed thresholds 12.0 / 11.8 / 11.5 V defaults, hard floors 11.8 / 11.6 / 11.3 V, `set:71`, `pw:42`) | Check the panel, shading and the controller; the box recovers by itself |

### 14C. Pi, keys and OTA

| Symptom | Likely cause | Fix |
|---|---|---|
| The box does not appear on the Pi | No signal or data, wrong `CELL_APN`, device record missing, or the API down | `box_status`; `journalctl -u agrisync-api -n 50 --no-pager` for a `rejected POST` line; check the SIM and antenna; `docker exec mongo mongosh --quiet agrisync --eval 'printjson(db.devices.findOne({_id:"esp32-smoke-01"}))'`. **Wait 10 minutes first** (the first upload takes up to 10) |
| `401` with `clock_skew` | The box clock is off by more than the server allows (no network time yet) | Wait: the box re-posts with the clock fields wiped; the next upload usually fixes it. If it lasts an hour, check the modem has network time. The key is not the problem |
| `401`: `signature mismatch`, `no key for device`, `malformed X-Sig` | The key on the box and the Pi's `device-keys.json` entry differ, `key_epoch` ≠ `epoch`, or the device record is missing | `no key for device`: redo 4.12 and 4.14c (no restart needed). A real mismatch: the Pi entry and the box key must be the same file: redo Part 3, 4.12 and 7.7 to 7.9. **Never retry a mismatch in a loop** |
| Duplicate-seq warning, `ack_through` stalls, or `missing` shows a permanent range | The key image was written after the app booted, or `seq_base` ≠ PROV_SEQ0 − 1 | If the first seq was not PROV_SEQ0: `erase_flash` and redo 7.7 in order. If `seq_base` is wrong: fix it with the 4.14c command, then watch `box_status`. Do not edit the database any other way |
| Low `rssi` (below −93) | Antenna loose or badly placed, or poor coverage | Antenna tight, SIM seated; move the mount if you can. OTA offers need −93 or better |
| Low battery (below 12.4 V, or `power_state` not 0) | Panel off or shaded, battery flat, loose lead | Check the panel lead, the fuse and the controller; load-shedding cuts the modem and photos until it recovers; do not cable the box |
| `mac_check.sh` cannot reach the Pi | Wrong `--pi`, Pi off, or not on its LAN | `http://<pi-lan-ip>:5000` exactly (no `:5001`, no `/v1`); on the Pi `systemctl status agrisync-api` |
| `SIGGET` FAIL `401` | `clock_skew`: this Mac's clock is off. `unauthorized`: the key file on the Mac is not the Pi's key | Fix the Mac clock; compare `KEYFP` with the Pi's. A `404` is a PASS |
| The Pi returns 200 to the old key | Device record or `device-keys.json` still holds the old key | **STOP.** Redo 4.12 and 4.14c. Do not install |
| A bench entry on the Pi fails the fingerprint match | The Pi holds something that is not the bench key | **STOP.** Do not replace it |
| The dump's `expected` and `received` differ | An interrupted dump | Run 1.3 again. **Do not reflash** |
| A release rolled back or failed `sig`/`sha` | Working as designed | The Pi halts it and the box never retries it. Do not stage it again |
| No OTA offer appears | One of the gates is closed | Go through "How the offer reaches the box" (9A) and `PI 10`'s list |
| API will not start / port 5000 busy / Mongo down / disk full | See `PI 13` | `ss -ltnp \| grep 5000`; `docker ps -a`; `df -h "$APP/data" /`. Do not kill processes you do not recognise; do not delete `data/field_log.csv`, `acks.log`, `data/photos` or `data/firmware` |
| Pi update went wrong | | **Roll back with `PI 11`**, the targeted undo first, a database restore last |
| You are about to send `C` or `c` | It clears the buffer | Don't |

---

## Appendix A. Where the sources disagree, or are silent (read these)

1. **`INSTALL.md` runs `mac_check.sh pre` (19.20a) before the build (19.23)**, but `pre` needs both `firmware.bin` files (`BINA`, `BINB`). This guide builds both first (7.2, 7.3).
2. **`INSTALL.md` G.3 leaves out `--header`** on the Rootstock `sign_release.py`; `PI 10a` says it refuses to run without it. This guide includes it.
3. **The bench sheet B15 says the MLX shows up in `canopy_temp_c`.** In the firmware the MLX90614 object temperature is `sky_temp_c` and `canopy_temp_c` is the DS18B20 (`sens:433,454`). This guide uses `sky_temp_c`.
4. **Rootstock's `SENS_FIELDS` grouping** (`src/box/ingest.py`) puts `canopy_temp_c` under `mlx` and uses `leaf` where the firmware's `sens` key is `ads`. It says itself it is the one place to change if firmware disagrees. It only affects which readings get a `sens_<state>` flag. Not a box fault; tell the Rootstock side.
5. **The public dashboard reads 1.6 field names**; a 1.7 box's battery and panel volts are not on it (7D). The Mongo document and the API are the truth.
6. **`hardware/README.md` (the parts list) is older than 1.7.** Its pin table (modem "parked", soil RS485) is superseded by `config.h`.
7. **`INSTALL.md` 8 says photos arrive in `data/canopy`**; for a 1.7 box they go to `data/photos/sha256/<aa>/<sha>.jpg` (`PI 9d`). Use the `find` in 13.5.
8. **`scripts.settings` can set only `ota_enabled`** (`SETTABLE` in `scripts/settings.py`), so the photo times on the real Pi are the defaults; the mock server can change them (7F).
9. **There is no "DONE" blink in Board B's source.** The status LED is on while the camera is healthy and off before sleep (`camB:365,393`).
10. **The 6H items "four alerts fire on test" and "SIM expiry alert is set on the server" have no procedure in the sources** (and `PI` lists the alert router as not built). Do not tick them silently.
11. **The old-key 401 test script (7.15) is mine**: `INSTALL.md` describes it but does not give the script. It signs exactly as `src/box/auth.py` verifies (`X-Sig: <ts>.<hex>`, HMAC-SHA256 over `"<ts>." + body`), and I added a positive control so a broken script cannot pass by returning 401 for the wrong reason.
12. **Not in any source, so not guessed:** wire colours and gauge; connector types; the modem board's make, supply and UART voltages; USB connector type; part numbers of the P-FET, NPN, TVS and TPL5010 breakout; which controller terminal each divider top goes to; SIM PIN handling; pole, mount and antenna placement; soil probe depth; lead-acid usable capacity.
13. **The `espefuse` command line in 12.3a is mine** (`INSTALL.md` says only "espefuse summary").
14. **`INSTALL.md` 19.30 deletes the bench venv**; this guide suggests keeping it (12.2).

## Appendix B. Where every secret lives, and where it must never go

| Secret | Lives at | Also at | Never |
|---|---|---|---|
| Release private keys `release_k1.pem`, `release_k2.pem` | `~/agrisync-keys/` (Mac, mode 600) | an **offline encrypted drive** | git, the Pi, chat, an assistant |
| Settings private key `settings_priv.pem` | `~/agrisync-keys/` | the Pi as `~/agrisync-secrets/settings-key.pem` (mode 600); the offline drive | git, chat |
| Public keys `*.pub.pem`, `settings_pub.pem`, `src/keys_pub.h` | `~/agrisync-keys/`, the repo | | (public halves are the only keys that may be committed) |
| Device HMAC key (64 hex) | `~/.agrisync/provision/esp32-smoke-01.hex` (mode 600); the box's NVS `ps17/hkey`; the Pi's `device-keys.json` | the offline drive | git, chat, a command line, the terminal |
| Cloudflare Access token | `~/.agrisync/provision/cf-access.txt` (two lines, mode 600); the box's NVS `ps17/cfid`, `cfsec`; your password manager | the offline drive | git, chat, a command line |
| Wi-Fi password (bench only) | typed with `read -rs`; compiled into bench images only | | git, history, chat; delete `~/agrisync-bench-dist*` after the bench |
| The Pi's `.env` | on the Pi | | printed, `cat`ed, committed, pasted |
| Bench keys | `~/agrisync-bench-keys/` | | the field build; delete in 12.2 |
| The old (burned) HMAC secret | in public git history | | accepted by anything: the Pi must return 401 for it |

## Appendix C. Glossary

- **seq**: the number of each reading; `PROV_SEQ0` is the first. **ack_through**: the highest seq the Pi has acknowledged. **missing**: seq ranges the Pi lacks (the box resends them). **q_unacked**: readings the Pi has not acked yet.
- **OTA**: over-the-air update of Board A from the Pi, signed with the release keys; **trial**: the box boots the new image on trial and rolls back by itself if it fails; **`ok:<ver>`**, **`rolled_back:<ver>`**, **`fail:<stage>:<ver>`**: its results.
- **HMAC**: the signature on every post, made with the device key. **CF Access token**: the Cloudflare service token the box sends over HTTPS.
- **power_state**: 0 normal to 3 modem off, set from the resting battery voltage. **G3**: the rule that the camera and the modem are never powered together.
- **Board A / Board B**: the ESP32 main board / the ESP32-CAM. **Rootstock**: the Raspberry Pi 5 at home. **Phytoplex**: the solar field box.
- **IST**: India Standard Time, UTC + 5:30. The OTA window is 09:00 to 16:00 IST.
