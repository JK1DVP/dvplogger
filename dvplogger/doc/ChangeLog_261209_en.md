# v0.1.6 — Improved keyboard operation, Bluetooth reconnection and Wi-Fi management

2026-12-09

Main changes since v0.1.5.

## Improved keyboard operation

- Added Up/Down arrow key navigation for configuration selection.
- Improved selection of contests, rigs, RST values, transmit power and Wi-Fi access points.
- Contest and rig selection now preserve the active configuration while browsing candidates and apply changes upon confirmation.
- Added Enter to confirm and Escape to cancel selection.
- Included user-defined contests stored on the SD card in the contest selection list.

## Bluetooth HID

- Extended automatic reconnection support from Classic HID to BLE HID devices.
- Automatic reconnection uses the transport and address of the last successfully connected HID device.
- Introduced progressively longer retry intervals following connection failures.
- Improved automatic reconnection handling after manual disconnection.
- Avoided unnecessary flash writes on successful reconnection.
- Improved the Bluetooth HID web interface and connection status display.

Compatibility with all Bluetooth HID devices is not guaranteed.

## Mouse and touchpad (experimental)

- Improved mouse and touchpad operation of the Bandmap.
- Improved selection and display updates when performing QSY from the Bandmap.
- Improved coordination with CAT frequency confirmation.

## Wi-Fi connection management

- Added Up/Down arrow key selection of detected Wi-Fi access points.
- Improved indication of registered and unregistered access points.
- Added preferred access point selection and persistent storage on the SD card.
- Improved access point registration, updating and reconnection.
- Improved Wi-Fi configuration file replacement and backup recovery.
- Improved the Wi-Fi configuration web interface.

## Contest and logging

- Avoided unnecessary configuration changes and DUPE rebuilding while browsing contest candidates.
- Improved selection of built-in and user-defined contests.
- Revised handling of contest message settings during contest changes.
- Improved contest configuration management and display handling.

## Bandmap and CAT

- Revised Bandmap memory allocation.
- Added diagnostics for memory allocation failures.
- Improved diagnostics for DUPE reevaluation and internal memory usage.
- Improved immediate display of selected QSY targets.
- Improved coordination between CAT frequency confirmation and Bandmap updates.

## Other improvements

- Improved internal web interface processing.
- Improved memory usage diagnostics.
- Minor operational fixes and improvements.

## Updating

Use binaries.zip for the corresponding Mini (HW1) or Wide (HW3) model.

For both Mini and Wide, update the MAIN CPU and SUB CPU firmware to v0.1.6.

Back up logs and configuration files on the SD card before updating.

After updating the MAIN CPU, use the flasher terminal command to install the embedded SUB CPU firmware image.

If a SPIFFS update is required, use subcpu/spiffs.bin for the corresponding hardware model.

After restarting, verify the MAIN firmware version using the version command or the Web /status page.

CRC32SUMS.txt is provided for verification of the distributed binary files.

Refer to the repository README for detailed firmware installation instructions.

## v0.1.6 Revised Release (2026-12-09)

### Fix for SUBCPU-based MAKEDUPE processing

- Fixed a missing callsign field in the MAKEDUPE
  acknowledgement packet sent from the SUBCPU to the MAIN CPU.
- Corrected an issue affecting QSO counts, multiplier counts,
  and score reconstruction on Mini (HW1) and Wide (HW3)
  when using the SUBCPU DUPE backend.
- The MAIN CPU PSRAM-based DUPE backend is not affected
  by this packet format issue.
- Users who installed the initial v0.1.6 release should
  download the revised release and update both the MAIN CPU
  and SUBCPU firmware.
- Existing settings and QSO logs can be retained.

