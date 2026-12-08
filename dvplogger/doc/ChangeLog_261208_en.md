# v0.1.5 — Bluetooth HID, SO2R and contest operation improvements

Main changes since v0.1.4 (2026-09-30). Bluetooth HID and mouse operation are experimental.

## Bluetooth HID and keyboard

- Added Bluetooth Classic HID and BLE HID discovery and connection, separate from the existing Bluetooth SPP path.
- Added device management via the Web `/ble` page, including scanning, connecting, disconnecting and Classic HID automatic reconnection. Device compatibility is not guaranteed.
- Added key repeat for alphanumeric, editing and navigation keys (500 ms initial delay, 50 ms interval). Transmission and other sensitive shortcuts are excluded.

## Mouse and touchpad (experimental)

Enable with `mouse 1` in the terminal; disabled at boot. Use `mouse 0` to disable and `mouse status` to inspect the state.

| Gesture | Action |
|---|---|
| Left click | Switch radio 1/2 focus |
| Left double-click | QSY to selected Bandmap spot |
| Vertical movement without buttons | Select Bandmap entry |
| Fast upward movement | Jump to first entry |
| Horizontal movement without buttons | Switch Bandmap between radio 1/2 bands |
| Right click | Select PHONE submode while already in PHONE (USB/LSB/FM as applicable) |
| Right hold (500 ms or longer) or middle click | Switch CW/PHONE frequency bank |

Adjust gesture thresholds with `mouse sensitivity 40` and `mouse fast 80` (default values). Mouse operation is inhibited during transmission and satellite operation.

## SO2R / Dueling CQ

- Improved alternating CQ transmission and coordination of TX/RX switching, PTT and CW keying.
- Configure an SO2R pair, then enter `ALTCQ` in the callsign field to start; `ALTCQOFF` stops it.
- Callsign entry or Escape pauses Dueling CQ; Ctrl+Enter resumes it when the radio and entry state permit.

## Contest and logging

- Added independent ALL JA0 definitions `JA0-35` (3.5 MHz), `JA0-7` (7 MHz), and `JA0-18` (1.8 MHz), with callsign-based multiplier/scoring and band checks.
- Revised JA9 HF area-dependent multiplier handling and added diagnostics for discrepancies.
- Added All Kyushu `JA6Int` and `JA6Out` definitions.
- Improved KCWA exchange validation.

## Bandmap and DX Cluster

- Improved spot preservation across contest changes and coordination of Bandmap DUPE reevaluation with MAKEDUPE.
- Added callsign validation and JA-only, CALLHIST-only and portable-call filtering. Configure the filters in the Web Cluster settings and save them.
- Added `spotfilter` and `spotfilter reset` terminal commands to inspect and reset filtering statistics.

## CAT / ATU / PTT

- Improved Yaesu FTX-1 internal ATU and Alt+T operation.
- Revised timing of external tuner control, temporary mode switching and PTT.
- Improved SO2R transmission and keying coordination.

## Improvements from the October 7 release candidate

- Reduced Mini (HW1) DUPECHECK/CALLHIST memory usage and revised MAIN/SUBCPU data placement.
- Reduced peak memory use for Web, network and SD operations through shared buffers and streaming.
- Revised READQSO, DUMPQSO, ADIF, CSV, JARL log and Cabrillo export processing; Cabrillo supports contest selection.
- Improved ZMERGE/ZMERGENEW performance, stability and duplicate handling; reorganized QSO log writing around a single writer.
- Improved satellite AOS display and TLE updates; retain valid TLE data if an update fails.
- Added Rig option `NP:1` to disable periodic CAT polling (intended for ICOM transceive operation).
- Improved automatic saving of contest settings.
- MAIN release number and build time are visible through `version`, Web `/status` and the startup display.

## Updating

Select the correct Mini (HW1) or Wide (HW3) image from `binaries.zip`. Update MAIN and SUBCPU together; back up logs and settings before updating. On supported hardware, `flasher` programs the embedded SUBCPU images. If SPIFFS needs updating, upload the matching `subcpu/spiffs.bin` to SD and run `flashersd spiffs`. Restart and check MAIN with `version` or Web `/status`. See the repository README for flashing instructions. `CRC32SUMS.txt` is provided for each hardware model.
