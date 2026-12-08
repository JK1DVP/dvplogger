#pragma once
// Phase 1: optional BLE advertising discovery only, no connection or HID input.
void ble_hid_probe_init();
void ble_hid_probe_loop();

// Rescan is discovery-only; it does NOT connect/pair.
bool ble_hid_probe_rescan();

// BLE HID Host connection to an explicitly selected address (no automatic pairing).
bool ble_hid_probe_connect(const char *mac, int addr_type);
bool ble_hid_probe_disconnect();

// Connect by known public Bluetooth Classic address (BR/EDR HID Host).
// Does not affect Classic SPP or start device discovery.
bool ble_hid_probe_connect_classic(const char *mac);
bool ble_hid_probe_classic_scan();
bool ble_hid_probe_classic_forget(const char *mac);

// Persistent opt-in Classic HID reconnect settings.
void ble_hid_probe_classic_auto_set(bool enabled);
void ble_hid_probe_classic_auto_status();

// Diagnostic forwarding of non-boot HID reports to MAIN (off by default).
void ble_hid_probe_bt_raw_set(bool enabled);

// iClever IC-BK20 SE Fn-less F1-F12 remapping (-1=status, 0=off, 1=on).
void ble_hid_probe_bt_fnlock_set(int value);
