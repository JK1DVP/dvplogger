# v0.1.7 — Improved contest operation reliability and serial number retransmission

2026-12-12

Main changes since v0.1.6.

## 1. Improved responsiveness when using USB and Bluetooth keyboards together

**Previous issue**

When USB and BLE keyboards were connected simultaneously, the USB keyboard could become unresponsive or respond very slowly unless the BLE keyboard was used.

When the BLE keyboard was asleep or powered off, automatic reconnection could also block normal SUB CPU processing for up to approximately 30 seconds, resulting in lost keystrokes and DUPE lookup timeouts.

**Changes**

Bluetooth connection processing now runs in a separate task, allowing normal logger functions to continue regardless of the Bluetooth connection state.

## 2. Improved automatic Bluetooth keyboard reconnection

**Previous issue**

When a Bluetooth keyboard was powered off or otherwise unavailable, reconnection attempts were repeatedly made at short intervals.

**Changes**

The retry interval now increases progressively after consecutive connection failures.

## 3. Fixed DUPE lookup issues when creating or switching QSO logs

**Previous issue**

Running NEWQSOLOG or SWITCHLOG could switch the DUPE database to the SUB CPU even when the MAIN CPU was configured as its location.

On the Wide in particular, this could result in repeated DUPE lookup timeouts after creating a new log, delaying callsign entry and Bandmap updates.

**Changes**

The configured MAIN/SUB CPU DUPE database placement is now preserved when creating or switching logs.

## 4. Improved contest exchange retransmission immediately after logging a QSO

**Previous issue**

In serial-number contests such as ARRL 10m, ALL JA0 and KCWA, pressing F2 in response to an NR? request immediately after sending the exchange and logging the QSO with Enter would send the serial number for the next QSO instead of the number just sent.

For example, after sending 025 and logging the QSO, pressing F2 would send 026, potentially giving the other station an incorrect exchange.

**Changes**

Following the operating conventions of contest loggers such as N1MM Logger+, the `$C` and `$W` macros now recall the previous QSO's callsign and transmitted exchange when the entry fields are empty.

Once a new callsign is entered, the exchange for the current QSO is sent as usual. Existing CW message settings do not need to be changed.

SO2R operation, independent per-band serial numbers and shared serial numbers are supported.

## 5. Fix serial number restoration after MAKEDUPE

**Previous problem**

If the SUB CPU DUPE rebuild failed, the per-band serial counters restored from the QSO log could also be cleared, causing the next transmitted serial number to return to 001 despite existing QSOs.

**Changes**

Preserve the restored serial counters even if the DUPE rebuild fails.

## 6. Improve serial number restoration and QSO editing

**Previous problem**

The shared serial number (`$S`) was restored from the internal QSO sequence rather than the transmitted exchange. Gaps and edited QSOs could therefore cause previously transmitted numbers to be reused after MAKEDUPE. Saving an edited QSO could also consume a new serial and replace the original transmitted exchange with the current exchange.

**Changes**

Separate the internal QSO sequence from transmitted serials and restore shared and per-band serials using the recorded exchange. Preserve the original exchange when editing a QSO without consuming a new serial. Single-serial-macro exchange formats are supported; use `$S` for shared serials such as ARRL 10m and `$Q` for independent per-band serials.
