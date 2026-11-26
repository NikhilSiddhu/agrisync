# AgriSync field box 1.7: start here

This is the single start page for installing the AgriSync field box (firmware 1.7) and running it for the season. Everything you need is linked below, in order.

## 0. Current state: read this first

[READY.md](READY.md) is the live checklist. Each requirement there is marked:
- PROVEN-HOST: a test proves it on the host.
- HARDWARE-PENDING: a bench or field step proves it.
- OPEN: not proven yet.

**Do not flash the field box while READY.md has any OPEN row.** The OPEN rows are work still in progress on the firmware, the OTA proof, the check scripts and these docs. READY.md section 4 lists them. When section 4 is empty and the summary line says OPEN 0, the firmware is final.

## 1. Where everything is

| What | Path |
|---|---|
| Firmware worktree (Mac) | `~/Project/worktrees/firmware-1-7` |
| Firmware branch | `firmware-1.7` |
| Board A (main board, ESP32-WROOM-32D) source | `firmware/synthetic_wifi/` |
| Board B (camera, ESP32-CAM) source | `firmware/esp32cam_capture/` |
| Provisioning tool | `firmware/synthetic_wifi/tools/provision.py` |
| Mac check script | `firmware/synthetic_wifi/tools/mac_check.sh` |
| Host tests | `bash firmware/synthetic_wifi/test/run_all.sh` |
| Simulator and end-to-end harness | `firmware/synthetic_wifi/sim/run_e2e.sh`, explained in [LOCAL.md](LOCAL.md) |
| Pi platform worktree (Mac) | `~/Project/worktrees/rootstock-2`, branch `rootstock-2` |
| Pi install guide | `~/Project/worktrees/rootstock-2/PI_INSTALL.md` |
| Pi check script | `~/Project/worktrees/rootstock-2/tools/pi_check.sh` (it runs on the Pi) |
| Plan and step sheets (not in git) | `~/Project/potato-plan-2026/01-firmware-1.7/steps/` |

## 2. The order to follow

1. **[INSTALL.md](INSTALL.md)**, the install sheet for the box. It goes from the season-end buffer dump, through the desk build, bench test, keys, provisioning, flashing Board A and Board B, and the bench OTA rehearsal, to the field mount and first contact. Each step gives the command, the success line and the rollback.
2. **PI_INSTALL.md** (Rootstock), the Pi side: install, register the device, and set its seq base. INSTALL.md says at which step to switch to it and back.
3. **pi_check.sh** on the Pi and **mac_check.sh** on the Mac, before the flash and again after first contact. Each one prints a state line. Pass each script's state line to the other: `mac_check.sh --pi-state '<PI_STATE line>'` and `pi_check.sh --box-state '<BOX_STATE line>'`. Every line must say PASS (or SKIP where the script explains why). The last line must say `RESULT PASS`.

## 3. Updating after install

- **Board A can be updated over the air (OTA) from the Pi.** OTA is off in the field image (`ota_enabled=0`). Treat it as an emergency path only.
  - To use it, the Pi first sends signed settings that turn OTA on. It then offers a release signed with the release key on the Mac.
  - The box checks the manifest and image signatures and installs into the spare slot. It boots the new image on trial, and rolls back to the old one by itself if the trial fails.
  - Turn OTA off again afterwards.
  - INSTALL.md has a mandatory bench rehearsal of exactly this, done before the box goes up the pole.
- **Board B (the camera) cannot be updated over the air.** It has no OTA code, and its partition table (`huge_app.csv`) has one app slot.
  - It can only be changed with a cable, and the box is not cabled again after install.
  - **Board B's firmware must therefore be final at install.**

## 4. Safety rules (keep these)

- Dump the box's buffer before any reflash. Never send `C` or `c` to the box over serial; that clears the buffer.
- Don't plug the box into a Pi while the `agrisync-serial-bridge` service is running.
- Don't pull power on the SD-card Pi.
- Never commit secrets: `.env`, the device HMAC secret, Wi-Fi passwords, tokens, or private keys. The release private keys (`release_k1.pem`, `release_k2.pem`) live only in `~/agrisync-keys/` on the Mac and its offline backup, never in git and never on the Pi. The settings private key is the one exception: it is also copied to the Pi as `settings-key.pem` (PI_INSTALL.md step 5c), because the Pi signs the box's settings.
- The real keys do not exist yet. You make them yourself at INSTALL.md 19.3 to 19.5, and back them up offline. No AI assistant should create, read or paste a private key. The field build refuses the TEST keys that are in the repo now.
- Rotate the device HMAC secret when the box is reflashed. The old one is in public git history.
- Keep the exact field coordinates out of the repo, public pages and web searches.
- `PROV_SEQ0` must be the Pi's `next_seq`. Never flash a lower one.
- Never flash a bench or fault image to the field box. `sign_release` refuses them.

## 5. Paste this to Gemini

> I am installing an off-grid sensor box ("AgriSync field box", firmware 1.7) on my farm, and I am doing it alone. The box has two ESP32 boards. Board A (ESP32-WROOM-32D) logs sensors, buffers readings in flash, and posts them over a cellular modem to a Raspberry Pi at home ("Rootstock"). Each post is signed with HMAC and carries a sequence number. Board B (ESP32-CAM) takes photos and passes them to Board A over a serial link.
>
> All the instructions are in the git worktree `~/Project/worktrees/firmware-1-7` on my Mac:
> - start page: HANDOFF.md;
> - install sheet: INSTALL.md;
> - requirement checklist: READY.md.
>
> The Pi side is in `~/Project/worktrees/rootstock-2`: PI_INSTALL.md and tools/pi_check.sh.
>
> Follow INSTALL.md step by step and do not skip or reorder steps. Never suggest:
> - sending `C` or `c` to the box over serial;
> - reflashing before the buffer dump;
> - pulling power on the Pi;
> - flashing a PROV_SEQ0 lower than the Pi's next_seq;
> - putting keys, passwords, tokens or the field location into git or anywhere public.
>
> After install, Board A can only be updated over the air from the Pi, and only via signed settings that enable OTA plus a signed release. Board B can't be updated after install.
>
> When something fails, use the troubleshooting table in INSTALL.md section 9 and the logs listed in section 10. Run tools/mac_check.sh on the Mac and tools/pi_check.sh on the Pi, then read their FAIL lines and fix hints.
>
> Help me one step at a time, and ask me to paste the exact output of each command before moving on.

## 6. Known issues

Only host-side items that can wait until after install are listed here. Nothing that runs on the box is on this list. Anything on the box that is not proven stays OPEN in READY.md and blocks install.

- Key file names differ between the two repos. The firmware docs use `~/agrisync-keys/release_k1.pem`, while Rootstock's `scripts/sign_release.py` docstring shows `~/.agrisync/ota-k1.pem`. Both name the same key. Use the path INSTALL.md gives, and pass it with `--key`.
