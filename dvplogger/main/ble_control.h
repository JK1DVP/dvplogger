#pragma once
#include <Arduino.h>
class AsyncWebServer;
// MAIN-side bounded BLE discovery cache and command queue.
void ble_handle_sub_report(const char *report);
void ble_queue_rescan();
void ble_service();
void ble_print_list(Stream *output);
bool ble_select_index(int index);
void ble_setup_web(AsyncWebServer &server);

bool ble_queue_connect();
void ble_queue_disconnect();

// Queue a Classic BR/EDR HID connect by MAC (no Classic discovery).
bool ble_queue_classic_connect(const char *mac);
void ble_queue_classic_scan();
void ble_print_classic_list(Stream *out);
bool ble_select_classic(int index);
bool ble_queue_classic_selected();
bool ble_queue_classic_forget(const char *mac);

// -1 = request status; 0 = disable; 1 = enable (persisted on SUBCPU).
void ble_queue_classic_auto(int value);

// Main-loop-only local HID picker.
void ble_picker_start(bool classic, bool scan);
bool ble_picker_active();
bool ble_picker_key(uint8_t key);
