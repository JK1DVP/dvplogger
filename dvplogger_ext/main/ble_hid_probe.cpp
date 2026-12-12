/*
 * DVPlogger BLE HID discovery experiment.
 * Copyright (c) 2026 Eiichiro Araki
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "ble_hid_probe.h"

// Set to 1 only for the BLE discovery experiment. Default is inert.
#ifndef DVP_BLE_HID_PROBE
#define DVP_BLE_HID_PROBE 1
#endif

#if DVP_BLE_HID_PROBE
#include <Arduino.h>
#include <string.h>
#include "esp_gap_ble_api.h"
#include "esp_bt_main.h"
#include "esp_gattc_api.h"
#include "esp_hidh.h"
#include "esp_hid_common.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <atomic>
#include "mux_transport.h"
#include "BluetoothSerial.h"
#include "esp_gap_bt_api.h"
#include <Preferences.h>
extern BluetoothSerial SerialBT;
#include "keyboard.h"

struct BleProbeEvent {
  uint8_t addr[6];
  int8_t rssi;
  uint8_t addr_type;
  uint8_t name[25];
};
static QueueHandle_t events;
struct ClassicDiscoveryEvent { char addr[18]; char name[48]; int8_t rssi; };
static QueueHandle_t classic_results = nullptr;
static bool classic_scan_requested = false;
static bool classic_scanning = false;
static uint32_t classic_scan_start_ms = 0;
static bool classic_store_pending = false;
static bool classic_forget_requested = false;
static char classic_saved_mac[18] = {};
static bool classic_saved_ready = false;
static char classic_forget_mac[18] = {};
// Shared default-on auto reconnect: only the last successful HID transport is tried.
// Keep the existing Classic NVS keys and MUX commands for compatibility.
static char ble_saved_mac[18] = {};
static uint8_t ble_saved_type = 0;
static bool saved_is_ble = false;
static bool ble_store_pending = false;
static uint8_t ble_store_addr[6] = {};
static uint8_t ble_store_type = 0;
static bool connected_close_requested = false;
static bool classic_auto_enabled = true;
static bool classic_auto_suspended = false; // manual Disconnect pauses until next enable/connect/reboot
static uint32_t classic_auto_next_ms = 0;
static uint32_t hid_open_started_ms = 0;
static uint32_t classic_auto_retry_ms = 500;
static bool classic_auto_report_pending = false;
static bool classic_auto_save_pending = false;
static bool classic_auto_save_value = false;
static bool classic_auto_pending_request = false;
static bool classic_auto_pending_value = false;
static void classic_auto_schedule(uint32_t delay_ms) {
  classic_auto_next_ms = millis() + delay_ms;
}
static void auto_retry_failed() {
  // Fast first reconnect, then progressively back off.
  // Avoid repeated blocking HID open attempts.
  if (classic_auto_retry_ms < 1000)
    classic_auto_retry_ms = 1000;
  else if (classic_auto_retry_ms < 5000)
    classic_auto_retry_ms = 5000;
  else if (classic_auto_retry_ms < 15000)
    classic_auto_retry_ms = 15000;
  else if (classic_auto_retry_ms < 30000)
    classic_auto_retry_ms = 30000;
  else
    classic_auto_retry_ms = 60000;

  classic_auto_schedule(classic_auto_retry_ms);
}

// BluetoothSerial owns the Classic GAP callback; discoverAsync delegates to it.
// This callback only enqueues data, never writes to the MUX.
static void classic_discovery_cb(BTAdvertisedDevice *d) {
  if (!d || !classic_results) return;
  ClassicDiscoveryEvent e = {};
  String mac = d->getAddress().toString(true);
  snprintf(e.addr, sizeof(e.addr), "%s", mac.c_str());
  const std::string name = d->getName();
  snprintf(e.name, sizeof(e.name), "%s", name.c_str());
  e.rssi = d->haveRSSI() ? d->getRSSI() : -127;
  xQueueSend(classic_results, &e, 0);
}

// Diagnostics are queued inside Bluetooth callbacks and delivered to MAIN
// from ble_hid_probe_loop(), never from a BT stack callback.
struct BleDiagEvent { char message[112]; };
static QueueHandle_t diagnostics = nullptr;
static void diag_enqueue(const char *line) {
  if (!diagnostics || !line) return;
  BleDiagEvent item = {};
  snprintf(item.message, sizeof(item.message), "%s", line);
  xQueueSend(diagnostics, &item, 0);
}
static void diag_status(const char *stage, int code) {
  char line[112];
  snprintf(line, sizeof(line), "%s code=%d hex=0x%X", stage, code, (unsigned)code);
  diag_enqueue(line);
}
static void diagnostic_gattc_cb(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                 esp_ble_gattc_cb_param_t *p) {
  // Observe only the useful events and preserve HIDH's original handler.
  if (p) {
    switch (event) {
      case ESP_GATTC_REG_EVT: diag_status("GATTC REG", p->reg.status); break;
      case ESP_GATTC_OPEN_EVT: diag_status("GATTC OPEN", p->open.status); break;
      case ESP_GATTC_CONNECT_EVT: diag_enqueue("GATTC CONNECT physical link"); break;
      case ESP_GATTC_SEARCH_RES_EVT: {
        char line[112];
        snprintf(line, sizeof(line), "GATTC SERVICE uuid_len=%u uuid16=0x%04X",
                 (unsigned)p->search_res.srvc_id.uuid.len,
                 p->search_res.srvc_id.uuid.len == ESP_UUID_LEN_16 ?
                   (unsigned)p->search_res.srvc_id.uuid.uuid.uuid16 : 0U);
        diag_enqueue(line); break;
      }
      case ESP_GATTC_SEARCH_CMPL_EVT: diag_status("GATTC SEARCH COMPLETE", p->search_cmpl.status); break;
      case ESP_GATTC_CLOSE_EVT: {
        char line[112];
        snprintf(line, sizeof(line), "GATTC CLOSE status=0x%X reason=0x%X",
                 (unsigned)p->close.status, (unsigned)p->close.reason);
        diag_enqueue(line); break;
      }
      case ESP_GATTC_DISCONNECT_EVT: {
        char line[112];
        snprintf(line, sizeof(line), "GATTC DISCONNECT reason=0x%X", (unsigned)p->disconnect.reason);
        diag_enqueue(line); break;
      }
      default: break;
    }
  }
  esp_hidh_gattc_event_handler(event, gattc_if, p);
}
static bool scan_configured = false;
static bool scan_active = false;
static bool connect_deferred = false;
static bool connected = false;
static bool connecting = false;
// Only the SUB loop starts/consumes an open. The worker publishes its result
// atomically; callbacks may clear connecting before esp_hidh_dev_open returns.
// Keep target_addr/transport/type stable until the result is consumed.
enum HidOpenState { HID_OPEN_IDLE, HID_OPEN_RUNNING, HID_OPEN_OK, HID_OPEN_FAILED };
static std::atomic<int> hid_open_state{HID_OPEN_IDLE};
static bool hid_open_busy() {
  return hid_open_state.load() != HID_OPEN_IDLE;
}

static bool hidh_ready = false;
static uint8_t target_addr[6] = {};
static uint8_t target_type = 0;
static esp_hid_transport_t target_transport = ESP_HID_TRANSPORT_BLE;
static esp_hidh_dev_t *active_dev = nullptr;
static void hid_open_worker(void *) {
  esp_hidh_dev_t *dev = esp_hidh_dev_open(target_addr, target_transport, target_type);
  hid_open_state.store(dev ? HID_OPEN_OK : HID_OPEN_FAILED);
  vTaskDelete(nullptr);
}
static char status_message[105] = {};
static volatile bool status_pending = false;
static unsigned input_reports = 0;
// Phase 4: only keyboard-page, eight-byte boot-compatible reports are injected.
// HIDH events run in a BT/event task: enqueue there, process on the SUB main loop.
struct BtKeyboardEvent {
  uint8_t kind;  // 1=boot, 2=release-all (CLOSE), 3=consumer function row
  uint8_t bytes[8];
};
static QueueHandle_t key_reports = nullptr;
static uint8_t last_boot_report[8] = {};
static bool have_boot_report = false;
static volatile bool keyboard_queue_overflow = false;
static unsigned keyboard_report_accepted = 0;
// Diagnostic only: non-keyboard HID input reports forwarded to MAIN.
// Never send MUX packets from ESP-IDF's HID callback.
struct BtRawEvent {
  uint8_t usage;
  uint8_t report_id;
  uint8_t length;
  uint32_t ms;
  uint16_t original_length;
  uint8_t data[32];
};
static QueueHandle_t bt_raw_queue = nullptr;
struct MouseWire { uint32_t ms; uint16_t seq; uint8_t source, buttons, x, y; };
static QueueHandle_t mouse_wire_queue = nullptr;
static uint16_t mouse_wire_seq = 0;
static void mouse_wire_enqueue(uint8_t source, const uint8_t *data) {
  MouseWire r = {millis(), ++mouse_wire_seq, source, 0, 0, 0};
  if (data) { r.buttons=data[0]; r.x=data[1]; r.y=data[2]; }
  if (mouse_wire_queue) xQueueSend(mouse_wire_queue, &r, 0);
}
static volatile bool bt_raw_enabled = false; // OFF on every boot
// iClever IC-BK20 SE only: Fn-less media row -> ordinary F1..F12.
// Persistent auto reconnect setting; callbacks only enqueue, processing is in SUB loop.
static volatile bool bt_fnlock_enabled = false;
static volatile bool bt_fnlock_pending = false;
static volatile int bt_fnlock_requested = -1; // -1=status, 0=off, 1=on
static bool bt_fnlock_report_pending = false;
static uint16_t bt_fnlock_consumer_held = 0;
static constexpr uint8_t ICLEVER_ADDR[6] = {0x15,0x14,0xB0,0x71,0xC2,0xE7};
static bool is_iclever() {
  return target_transport == ESP_HID_TRANSPORT_BT &&
         memcmp(target_addr, ICLEVER_ADDR, sizeof(ICLEVER_ADDR)) == 0;
}
// F1-F9: measured three-byte Consumer Control bit field (usage=32, ID=2).
static constexpr uint32_t ICLEVER_FN_BITS[9] = {
  0x000008, // F1  08 00 00
  0x008000, // F2  00 80 00
  0x004000, // F3  00 40 00
  0x000020, // F4  20 00 00
  0x010000, // F5  00 00 01
  0x080000, // F6  00 00 08
  0x020000, // F7  00 00 02
  0x200000, // F8  00 00 20
  0x100000  // F9  00 00 10
};
static void release_consumer_keys() {
  for (unsigned i=0; i<9; ++i)
    if (bt_fnlock_consumer_held & (1U << i))
      keyboard_send_hid_event(0x3A + i, false);
  bt_fnlock_consumer_held = 0;
}
static void apply_consumer_fnrow(const uint8_t b[3]) {
  const uint32_t bits = (uint32_t)b[0] | ((uint32_t)b[1]<<8) | ((uint32_t)b[2]<<16);
  uint16_t next=0;
  for (unsigned i=0; i<9; ++i)
    if (bits & ICLEVER_FN_BITS[i]) next |= (1U << i);
  // Release first, then press, including simultaneous media keys.
  for (unsigned i=0; i<9; ++i)
    if ((bt_fnlock_consumer_held & (1U<<i)) && !(next & (1U<<i)))
      keyboard_send_hid_event(0x3A + i, false);
  for (unsigned i=0; i<9; ++i)
    if (!(bt_fnlock_consumer_held & (1U<<i)) && (next & (1U<<i)))
      keyboard_send_hid_event(0x3A + i, true);
  bt_fnlock_consumer_held = next;
}
static void remap_iclever_boot(uint8_t report[8]) {
  for (unsigned i=2; i<8; ++i) {
    if (report[i] == 0x46) report[i] = 0x43; // Print Screen -> F10
    else if (report[i] == 0x87) report[i] = 0x44; // International1 -> F11
    else if (report[i] == 0x89) report[i] = 0x45; // International3 -> F12
  }
}


static bool boot_report_contains(const uint8_t report[8], uint8_t code) {
  for (unsigned i = 2; i < 8; ++i) if (report[i] == code) return true;
  return false;
}
static void release_boot_keys() {
  if (!have_boot_report) return;
  for (unsigned bit = 0; bit < 8; ++bit) {
    if (last_boot_report[0] & (1U << bit)) keyboard_send_hid_event(0xE0 + bit, false);
  }
  for (unsigned i = 2; i < 8; ++i) {
    uint8_t code = last_boot_report[i];
    if (!code || code <= 3) continue;
    bool seen = false;
    for (unsigned j = 2; j < i; ++j) if (last_boot_report[j] == code) seen = true;
    if (!seen) keyboard_send_hid_event(code, false);
  }
  memset(last_boot_report, 0, sizeof(last_boot_report));
  have_boot_report = false;
}
static void apply_boot_report(const uint8_t next[8]) {
  // HID rollover (0x01) is not a valid release signal; preserve old state.
  for (unsigned i=2; i<8; ++i) if (next[i] >= 1 && next[i] <= 3) return;
  if (!have_boot_report) {
    memset(last_boot_report, 0, sizeof(last_boot_report));
    have_boot_report = true;
  }
  const uint8_t old_mod = last_boot_report[0], new_mod = next[0];
  // Release ordinary keys, then modifiers. Press modifiers before ordinary keys.
  for (unsigned i=2; i<8; ++i) {
    const uint8_t code = last_boot_report[i];
    if (!code || boot_report_contains(next, code)) continue;
    bool earlier=false;
    for (unsigned j=2;j<i;++j) if (last_boot_report[j]==code) earlier=true;
    if (!earlier) keyboard_send_hid_event(code, false);
  }
  for (unsigned bit=0;bit<8;++bit)
    if ((old_mod & (1U<<bit)) && !(new_mod & (1U<<bit)))
      keyboard_send_hid_event(0xE0+bit, false);
  for (unsigned bit=0;bit<8;++bit)
    if (!(old_mod & (1U<<bit)) && (new_mod & (1U<<bit)))
      keyboard_send_hid_event(0xE0+bit, true);
  for (unsigned i=2;i<8;++i) {
    const uint8_t code=next[i];
    if (!code || boot_report_contains(last_boot_report, code)) continue;
    bool earlier=false;
    for (unsigned j=2;j<i;++j) if (next[j]==code) earlier=true;
    if (!earlier) keyboard_send_hid_event(code, true);
  }
  memcpy(last_boot_report, next, 8);
}

static void set_status(const char *s) {
  snprintf(status_message, sizeof(status_message), "%s", s);
  status_pending = true;
}
static bool parse_mac(const char *text, uint8_t addr[6]) {
  unsigned b[6]; char extra;
  if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x%c",
    &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &extra) != 6) return false;
  for (unsigned i=0;i<6;++i) addr[i]=(uint8_t)b[i];
  return true;
}
static void hidh_cb(void *, esp_event_base_t, int32_t event_id, void *event_data) {
  esp_hidh_event_data_t *e = (esp_hidh_event_data_t *)event_data;
  if (event_id == ESP_HIDH_OPEN_EVENT) {
    char timing[112];
    snprintf(timing, sizeof(timing), "HID OPEN event status=0x%X elapsed=%lu ms",
             (unsigned)e->open.status, (unsigned long)(millis() - hid_open_started_ms));
    diag_enqueue(timing);
    if (e->open.status == ESP_OK) {
      active_dev = e->open.dev;
      connected = true;
      connecting = false;
      classic_auto_retry_ms = 500;
      if (target_transport == ESP_HID_TRANSPORT_BT) {
        classic_store_pending = true;
      } else {
        memcpy(ble_store_addr, target_addr, sizeof(ble_store_addr));
        ble_store_type = target_type;
        ble_store_pending = true;
      }
      set_status(target_transport == ESP_HID_TRANSPORT_BT ?
                 "Classic HID connected (keyboard input enabled)" :
                 "BLE HID connected (keyboard input enabled)");
    } else {
      connecting = false;
      connected = false;
      auto_retry_failed();
      char line[100];
      snprintf(line, sizeof(line), "connection failed HIDH status=0x%X", (unsigned)e->open.status);
      set_status(line);
      diag_enqueue(line);
    }
  } else if (event_id == ESP_HIDH_START_EVENT) {
    diag_status("Classic HID host started", e->start.status);
  } else if (event_id == ESP_HIDH_INPUT_EVENT) {
    ++input_reports;
    if (connected && e->input.dev == active_dev && e->input.data &&
        e->input.usage == ESP_HID_USAGE_MOUSE &&
        (e->input.length == 3 || e->input.length == 4)) {
      mouse_wire_enqueue(target_transport == ESP_HID_TRANSPORT_BT ? 1 : 2,
                         e->input.data);
    }
    // ESP-IDF reports the report ID separately; 8 payload bytes correspond
    // to the standard keyboard modifier/reserved/6-key array layout.
    // Ignore consumer control, mouse and non-boot reports.
    if (connected &&
        e->input.dev == active_dev && e->input.usage == ESP_HID_USAGE_KEYBOARD &&
        e->input.length == 8 && e->input.data && key_reports) {
      BtKeyboardEvent item = {};
      item.kind = 1;
      memcpy(item.bytes, e->input.data, 8);
      if (xQueueSend(key_reports, &item, 0) != pdTRUE)
        keyboard_queue_overflow = true;
    }
    // Fn-less F1-F9: enqueue the 3-byte Consumer Control bitmap in the
    // same queue as boot reports to preserve press/release ordering.
    if (bt_fnlock_enabled && connected && is_iclever() &&
        e->input.dev == active_dev &&
        (unsigned)e->input.usage == 32U &&
        e->input.report_id == 2 && e->input.length == 3 &&
        e->input.data && key_reports) {
      BtKeyboardEvent item = {};
      item.kind = 3;
      memcpy(item.bytes, e->input.data, 3);
      if (xQueueSend(key_reports, &item, 0) != pdTRUE)
        keyboard_queue_overflow = true;
    }
    // Fn-less function-row keys may arrive as Consumer Control reports,
    // not as boot keyboard usage. Capture only *non-boot* reports.
    if (bt_raw_enabled && e->input.dev == active_dev &&
        e->input.data && e->input.length && bt_raw_queue &&
        !(e->input.usage == ESP_HID_USAGE_KEYBOARD && e->input.length == 8)) {
      BtRawEvent raw = {};
      raw.ms = millis();
      raw.original_length = e->input.length;
      raw.usage = (uint8_t)e->input.usage;
      raw.report_id = (uint8_t)e->input.report_id;
      raw.length = e->input.length > sizeof(raw.data) ?
                   sizeof(raw.data) : (uint8_t)e->input.length;
      memcpy(raw.data, e->input.data, raw.length);
      xQueueSend(bt_raw_queue, &raw, 0); // drop on overflow; diagnostic only
    }
    if (input_reports <= 5 || input_reports % 50 == 0) {
      char m[100];
      snprintf(m,sizeof(m),"connected hid reports=%u usage=%u id=%u len=%u",
       input_reports,(unsigned)e->input.usage,(unsigned)e->input.report_id,
       (unsigned)e->input.length);
      set_status(m);
    }
  } else if (event_id == ESP_HIDH_CLOSE_EVENT) {
    mouse_wire_enqueue(0, nullptr); // cancel gestures on disconnect
    // Defer key releases to the regular SUB loop (never send MUX in callback).
    if (key_reports) {
      BtKeyboardEvent release = {};
      release.kind = 2;
      if (xQueueSend(key_reports, &release, 0) != pdTRUE)
        keyboard_queue_overflow = true;
    }
    connected = false;
    connecting = false;
    classic_auto_retry_ms = 500;
    classic_auto_schedule(500);
    connected_close_requested = false;
    active_dev = nullptr;
    // ESP-IDF 4.4 explicitly requires freeing on CLOSE.
    esp_hidh_dev_free(e->close.dev);
    set_status("disconnected");
  }
}
static bool callback_registered = false;
static bool initial_status_pending = false;
static volatile bool scan_finished_pending = false;
static esp_ble_scan_params_t scan_params = {
  .scan_type = BLE_SCAN_TYPE_PASSIVE,
  .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
  .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
  .scan_interval = 0x80,
  .scan_window = 0x20,
  .scan_duplicate = BLE_SCAN_DUPLICATE_ENABLE,
};

static void on_ble_gap(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
  if (event == ESP_GAP_BLE_SCAN_START_COMPLETE_EVT) {
    scan_active = param->scan_start_cmpl.status == ESP_BT_STATUS_SUCCESS;
    return;
  }
  if (event == ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT) {
    scan_active = false;
    return;
  }
  if (event == ESP_GAP_BLE_SEC_REQ_EVT) {
    diag_enqueue("GAP SECURITY REQUEST received, accepting");
    esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
    return;
  }
  if (event == ESP_GAP_BLE_PASSKEY_REQ_EVT) {
    diag_enqueue("GAP PASSKEY REQUEST: unsupported in phase2");
    set_status("pairing requires passkey: unsupported");
    return;
  }
  if (event == ESP_GAP_BLE_AUTH_CMPL_EVT) {
    diag_status(param->ble_security.auth_cmpl.success ? "GAP AUTH SUCCESS" : "GAP AUTH FAILURE",
                param->ble_security.auth_cmpl.fail_reason);
    set_status(param->ble_security.auth_cmpl.success ? "security authenticated" : "security authentication failed");
    return;
  }
  if (event == ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT) {
    scan_configured = (param->scan_param_cmpl.status == ESP_BT_STATUS_SUCCESS);
    if (scan_configured) {
      scan_active = true;
      if (esp_ble_gap_start_scanning(10) != ESP_OK) scan_active = false;
    }
    return;
  }
  if (event == ESP_GAP_BLE_SCAN_RESULT_EVT &&
      param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_CMPL_EVT) {
    scan_active = false;
    scan_finished_pending = true;
    return;
  }
  if (event == ESP_GAP_BLE_SCAN_RESULT_EVT &&
      param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_RES_EVT && events) {
    BleProbeEvent item = {};
    memcpy(item.addr, param->scan_rst.bda, 6);
    item.rssi = param->scan_rst.rssi;
    item.addr_type = (uint8_t)param->scan_rst.ble_addr_type;
    uint8_t name_len = 0;
    uint8_t *name = esp_ble_resolve_adv_data(param->scan_rst.ble_adv,
                                             ESP_BLE_AD_TYPE_NAME_CMPL, &name_len);
    if (!name) name = esp_ble_resolve_adv_data(param->scan_rst.ble_adv,
                                                ESP_BLE_AD_TYPE_NAME_SHORT, &name_len);
    if (name && name_len) {
      size_t n = name_len < sizeof(item.name) - 1 ? name_len : sizeof(item.name) - 1;
      memcpy(item.name, name, n);
      item.name[n] = 0;
    }
    // Never transmit MUX packets from a Bluetooth callback.
    xQueueSend(events, &item, 0);
  }
}

void ble_hid_probe_init()
{
  // BluetoothSerial.begin() initializes the shared Bluedroid stack.
  if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_ENABLED) return;
  events = xQueueCreate(12, sizeof(BleProbeEvent));
  classic_results = xQueueCreate(20, sizeof(ClassicDiscoveryEvent));
  Preferences p;
  if (p.begin("dvphid", true)) {
    String saved = p.isKey("classic") ? p.getString("classic", "") : String();
    classic_auto_enabled = p.isKey("auto") ? p.getBool("auto", true) : true;
    bt_fnlock_enabled = p.isKey("fnlock") ? p.getBool("fnlock", false) : false;
    if (saved.length() == 17) snprintf(classic_saved_mac, sizeof(classic_saved_mac), "%s", saved.c_str());
    // One 7-byte record: address + address type. Keep bond keys in Bluedroid.
    uint8_t record[7] = {};
    if (p.getBytesLength("blepeer") == sizeof(record) &&
        p.getBytes("blepeer", record, sizeof(record)) == sizeof(record) && record[6] <= 3) {
      snprintf(ble_saved_mac, sizeof(ble_saved_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
               record[0],record[1],record[2],record[3],record[4],record[5]);
      ble_saved_type = record[6];
    }
    saved_is_ble = p.getBool("lastble", false) && ble_saved_mac[0];
    p.end();
  }
  classic_saved_ready = true;
  classic_auto_schedule(2000); // short initial SPP/MUX settling interval
  classic_auto_report_pending = true;
  bt_fnlock_report_pending = true;
  diagnostics = xQueueCreate(24, sizeof(BleDiagEvent));
  key_reports = xQueueCreate(32, sizeof(BtKeyboardEvent));
  bt_raw_queue = xQueueCreate(24, sizeof(BtRawEvent));
  mouse_wire_queue = xQueueCreate(64, sizeof(MouseWire));
  if (!events || !diagnostics || !key_reports || !classic_results || !bt_raw_queue) return;
  if (esp_ble_gap_register_callback(on_ble_gap) != ESP_OK) return;
  // BluetoothSerial already owns controller/Bluedroid initialization.
  // Register only GATTC and HIDH; do NOT call esp_hid_gap_init().
  if (esp_ble_gattc_register_callback(diagnostic_gattc_cb) != ESP_OK) {
    set_status("GATTC registration failed"); return;
  }
  esp_hidh_config_t hcfg = {};
  hcfg.callback = hidh_cb;
  hcfg.event_stack_size = 4096;
  if (esp_hidh_init(&hcfg) != ESP_OK) {
    set_status("HID host init failed"); return;
  }
  hidh_ready = true;
  // Just Works pairing when supported; no automatic 'forget' of existing bonds.
  esp_ble_auth_req_t auth_req = ESP_LE_AUTH_BOND;
  esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(auth_req));
  uint8_t io_cap = ESP_IO_CAP_NONE;
  esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &io_cap, sizeof(io_cap));
  callback_registered = true;
  initial_status_pending = true;
  esp_ble_gap_set_scan_params(&scan_params);
}

bool ble_hid_probe_rescan()
{
  if (!callback_registered || !scan_configured || hid_open_busy() || connecting || connected ||
      classic_scanning || classic_scan_requested || scan_active) return false;
  scan_active = true;
  if (esp_ble_gap_start_scanning(10) == ESP_OK) {
    classic_auto_schedule(90000);
    return true;
  }
  scan_active = false;
  return false;
}

bool ble_hid_probe_connect(const char *mac, int addr_type)
{
  if (!hidh_ready || hid_open_busy() || connecting || connected || classic_scanning || classic_scan_requested || !mac || addr_type<0 || addr_type>3) return false;
  if (!parse_mac(mac,target_addr)) return false;
  classic_auto_suspended = false;
  classic_auto_report_pending = true;
  connected_close_requested = false;
  target_type = (uint8_t)addr_type;
  target_transport = ESP_HID_TRANSPORT_BLE;
  connecting = true;
  connect_deferred = true;
  set_status("connecting");
  if (scan_active) esp_ble_gap_stop_scanning();
  return true;
}
bool ble_hid_probe_classic_scan() {
  if (!hidh_ready || hid_open_busy() || classic_scanning || connecting || connected || scan_active) return false;
  classic_scan_requested = true;
  classic_auto_schedule(90000);
  return true;
}
bool ble_hid_probe_classic_forget(const char *mac) {
  if (!mac || hid_open_busy() || connected || connecting) return false;
  uint8_t addr[6];
  if (!parse_mac(mac, addr)) return false;
  snprintf(classic_forget_mac, sizeof(classic_forget_mac), "%s", mac);
  classic_forget_requested = true;
  return true;
}
bool ble_hid_probe_connect_classic(const char *mac)
{
#if CONFIG_BT_HID_HOST_ENABLED
  if (!hidh_ready || hid_open_busy() || connecting || connected || classic_scanning || classic_scan_requested || !mac) return false;
  if (!parse_mac(mac, target_addr)) return false;
  // Discard stale reports from a previous connection before opening a new one.
  if (key_reports) xQueueReset(key_reports);
  release_boot_keys();
  release_consumer_keys();
  classic_auto_suspended = false;
  classic_auto_report_pending = true;
  connected_close_requested = false;
  target_type = 0; // ignored for Classic BR/EDR
  target_transport = ESP_HID_TRANSPORT_BT;
  connecting = true;
  connect_deferred = true;
  set_status("Classic HID connecting");
  if (scan_active) esp_ble_gap_stop_scanning();
  return true;
#else
  (void)mac;
  set_status("Classic HID Host disabled in sdkconfig");
  return false;
#endif
}
bool ble_hid_probe_disconnect()
{
  // Explicit user disconnect must not cause an immediate automatic reconnect.
  classic_auto_suspended = true;
  classic_auto_report_pending = true;
  if (connecting || hid_open_busy()) {
    // Cancel a deferred open, or close it from the loop if it succeeds later.
    if (connect_deferred) {
      connect_deferred = false;
      connecting = false;
    } else {
      connected_close_requested = true;
    }
    set_status("disconnect requested; auto reconnect paused");
    return true;
  }
  if (!connected || !active_dev) return false;
  set_status("disconnect requested");
  return esp_hidh_dev_close(active_dev) == ESP_OK;
}
void ble_hid_probe_classic_auto_set(bool enabled) {
  // Called by the existing SUB control packet handler; persist in regular loop.
  classic_auto_pending_value = enabled;
  classic_auto_pending_request = true;
}
void ble_hid_probe_classic_auto_status() {
  classic_auto_report_pending = true;
}
void ble_hid_probe_bt_fnlock_set(int value) {
  if (value < -1 || value > 1) return;
  bt_fnlock_requested = value;
  bt_fnlock_pending = true;
}
void ble_hid_probe_bt_raw_set(bool enabled) {
  bt_raw_enabled = enabled;
  if (bt_raw_queue) xQueueReset(bt_raw_queue);
  diag_enqueue(enabled ? "BT raw diagnostic ON (non-boot HID only)" :
                         "BT raw diagnostic OFF");
}
void ble_hid_probe_loop()
{
  if (!callback_registered || !f_mux_transport) return;
  if (bt_fnlock_pending) {
    const int request = bt_fnlock_requested;
    bt_fnlock_pending = false;
    if (request >= 0) {
      // Drop outstanding events under the previous mapping; release all held
      // keys so disabling FnLock cannot leave a CW macro or modifier pressed.
      if (key_reports) xQueueReset(key_reports);
      release_boot_keys();
      release_consumer_keys();
      bt_fnlock_enabled = request != 0;
      Preferences p;
      if (p.begin("dvphid", false)) {
        p.putBool("fnlock", bt_fnlock_enabled);
        p.end();
      }
    }
    bt_fnlock_report_pending = true;
  }
  if (bt_fnlock_report_pending) {
    bt_fnlock_report_pending = false;
    char msg[110];
    snprintf(msg,sizeof(msg),"bleprobe:diag BT FnLock enabled=%d target=15:14:B0:71:C2:E7 active=%d",
             bt_fnlock_enabled ? 1 : 0, (connected && is_iclever()) ? 1 : 0);
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL, MUX_PORT_MAIN_BRD_CTRL,
                           (unsigned char *)msg, strlen(msg));
  }
  if (keyboard_queue_overflow) {
    keyboard_queue_overflow = false;
    // Dropped transitions cannot be reconstructed; fail safe, release held keys.
    if (key_reports) xQueueReset(key_reports);
    release_boot_keys();
    release_consumer_keys();
    diag_enqueue("BT keyboard queue overflow: keys released");
  }
  BtKeyboardEvent key_event;
  for (unsigned i=0; i<12 && key_reports &&
       xQueueReceive(key_reports, &key_event, 0)==pdTRUE; ++i) {
    if (key_event.kind == 2) {
      release_boot_keys();
      release_consumer_keys();
    } else if (key_event.kind == 3) {
      if (bt_fnlock_enabled && is_iclever()) apply_consumer_fnrow(key_event.bytes);
    } else if (key_event.kind == 1) {
      if (bt_fnlock_enabled && is_iclever()) remap_iclever_boot(key_event.bytes);
      apply_boot_report(key_event.bytes);
      ++keyboard_report_accepted;
      if (keyboard_report_accepted == 1 || keyboard_report_accepted % 100 == 0) {
        char report_msg[100];
        snprintf(report_msg, sizeof(report_msg),
                 "BT keyboard injected reports=%u modifiers=0x%02X",
                 keyboard_report_accepted, last_boot_report[0]);
        diag_enqueue(report_msg);
      }
    }
  }

  // Compact binary mouse input, independent of raw diagnostics.
  MouseWire mw;
  for (int i=0; i<12 && mouse_wire_queue &&
       xQueueReceive(mouse_wire_queue, &mw, 0)==pdTRUE; ++i) {
    unsigned char frame[15] = {'m','o','u','s','e',mw.source,
      (uint8_t)mw.seq,(uint8_t)(mw.seq>>8),
      (uint8_t)mw.ms,(uint8_t)(mw.ms>>8),(uint8_t)(mw.ms>>16),(uint8_t)(mw.ms>>24),
      mw.buttons,mw.x,mw.y};
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL, MUX_PORT_MAIN_BRD_CTRL, frame, sizeof(frame));
  }
  // Process a bounded number of diagnostic reports per SUB loop.
  // Identical relative-motion reports are meaningful; do not deduplicate.
  static uint32_t raw_dropped = 0;
  BtRawEvent raw = {};
  for (int i = 0; i < 4 && bt_raw_queue &&
       xQueueReceive(bt_raw_queue, &raw, 0) == pdTRUE; ++i) {
    if (!bt_raw_enabled) continue;
    char msg[210];
    int n = snprintf(msg, sizeof(msg), "bleprobe:raw t=%lu usage=%u id=%u len=%u captured=%u data=",
                     (unsigned long)raw.ms,
                     (unsigned)raw.usage, (unsigned)raw.report_id,
                     (unsigned)raw.original_length, (unsigned)raw.length);
    for (unsigned j = 0; j < raw.length && n > 0 &&
         (size_t)n + 4 < sizeof(msg); ++j) {
      n += snprintf(msg + n, sizeof(msg) - n, "%02X", raw.data[j]);
      if (j + 1 < raw.length && (size_t)n + 2 < sizeof(msg))
        n += snprintf(msg + n, sizeof(msg) - n, " ");
    }
    if (n > 0 && (size_t)n < sizeof(msg)) {
      mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL, MUX_PORT_MAIN_BRD_CTRL,
                             (unsigned char*)msg, strlen(msg));
    } else {
      ++raw_dropped;
    }
  }

  if (classic_auto_pending_request) {
    classic_auto_pending_request = false;
    classic_auto_enabled = classic_auto_pending_value;
    classic_auto_suspended = false;
    classic_auto_retry_ms = 500;
    classic_auto_schedule(0);
    classic_auto_save_value = classic_auto_enabled;
    classic_auto_save_pending = true;
    classic_auto_report_pending = true;
  }
  if (classic_auto_save_pending) {
    classic_auto_save_pending = false;
    Preferences prefs;
    if (prefs.begin("dvphid", false)) {
      prefs.putBool("auto", classic_auto_save_value);
      prefs.end();
    }
  }
  if (classic_auto_report_pending) {
    classic_auto_report_pending = false;
    char msg[150];
    const char *mac = saved_is_ble ? ble_saved_mac : classic_saved_mac;
    snprintf(msg, sizeof(msg), "bleprobe:btauto enabled=%d suspended=%d transport=%s mac=%s",
             classic_auto_enabled ? 1 : 0, classic_auto_suspended ? 1 : 0,
             saved_is_ble ? "BLE" : "Classic", mac[0] ? mac : "none");
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL,MUX_PORT_MAIN_BRD_CTRL,
                           (unsigned char *)msg, strlen(msg));
  }
  if (classic_store_pending && classic_saved_ready) {
    classic_store_pending = false;
    char mac[18];
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             target_addr[0],target_addr[1],target_addr[2],target_addr[3],target_addr[4],target_addr[5]);
    Preferences prefs;
    if (saved_is_ble || strcmp(classic_saved_mac, mac) != 0) {
      if (prefs.begin("dvphid", false)) {
        if (prefs.putString("classic", mac) == strlen(mac)) prefs.putBool("lastble", false);
        prefs.end();
      }
    }
    saved_is_ble = false;
    snprintf(classic_saved_mac, sizeof(classic_saved_mac), "%s", mac);
    classic_auto_report_pending = true;
  }
  if (ble_store_pending && classic_saved_ready) {
    ble_store_pending = false;
    uint8_t record[7];
    memcpy(record, ble_store_addr, 6);
    record[6] = ble_store_type;
    char mac[18];
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             record[0],record[1],record[2],record[3],record[4],record[5]);
    // Do not rewrite flash on every successful reconnect.
    if (!saved_is_ble || strcmp(ble_saved_mac, mac) != 0 || ble_saved_type != record[6]) {
      Preferences prefs;
      if (prefs.begin("dvphid", false)) {
        if (prefs.putBytes("blepeer", record, sizeof(record)) == sizeof(record))
          prefs.putBool("lastble", true);
        prefs.end();
      }
    }
    snprintf(ble_saved_mac, sizeof(ble_saved_mac), "%s", mac);
    ble_saved_type = record[6];
    saved_is_ble = true;
    classic_auto_report_pending = true;
  }
  if (!hid_open_busy() && connected_close_requested && connected && active_dev) {
    connected_close_requested = false;
    esp_hidh_dev_close(active_dev);
  }
  if (classic_forget_requested) {
    classic_forget_requested = false;
    uint8_t addr[6] = {};
    if (parse_mac(classic_forget_mac, addr)) {
      esp_err_t result = esp_bt_gap_remove_bond_device(addr);
      if (result == ESP_OK && strcmp(classic_forget_mac, classic_saved_mac) == 0) {
        Preferences prefs;
        if (prefs.begin("dvphid", false)) { prefs.remove("classic"); prefs.end(); }
        classic_saved_mac[0] = 0;
        classic_auto_report_pending = true;
      }
      char note[100]; snprintf(note,sizeof(note),"Classic forget status=%d",(int)result);
      set_status(note);
    }
  }
  if (classic_scan_requested && !classic_scanning && !hid_open_busy() && !connecting && !connected && !scan_active) {
    classic_scan_requested = false;
    // discoverAsync() reuses BluetoothSerial's own Classic GAP callback.
    classic_scanning = SerialBT.discoverAsync(classic_discovery_cb, 10 * SerialBT.INQ_TIME);
    classic_scan_start_ms = millis();
    const char *msg = classic_scanning ? "bleprobe:btscan started" : "bleprobe:btscan failed";
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL,MUX_PORT_MAIN_BRD_CTRL,(unsigned char*)msg,strlen(msg));
  }
  if (classic_scanning && millis() - classic_scan_start_ms >= 14500) {
    SerialBT.discoverAsyncStop();
    classic_scanning = false;
    const char *msg = "bleprobe:btscan complete";
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL,MUX_PORT_MAIN_BRD_CTRL,(unsigned char*)msg,strlen(msg));
  }
  ClassicDiscoveryEvent ce = {};
  for (int i=0; i<2 && classic_results && xQueueReceive(classic_results,&ce,0)==pdTRUE; ++i) {
    char msg[150];
    snprintf(msg,sizeof(msg),"bleprobe:btdev %s rssi=%d name=%s",ce.addr,(int)ce.rssi,ce.name);
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL,MUX_PORT_MAIN_BRD_CTRL,(unsigned char*)msg,strlen(msg));
  }
  // Try only when idle. Wrap-safe unsigned subtraction works across millis rollover.
  const char *auto_mac = saved_is_ble ? ble_saved_mac : classic_saved_mac;
  if (hidh_ready && classic_auto_enabled && !classic_auto_suspended && auto_mac[0] &&
      !hid_open_busy() && !connecting && !connected && !connect_deferred && !classic_scanning &&
      !classic_scan_requested && !scan_active &&
      (int32_t)(millis() - classic_auto_next_ms) >= 0) {
    // Only one transport is attempted; no background scan.
    bool accepted = saved_is_ble ? ble_hid_probe_connect(auto_mac, ble_saved_type)
                                 : ble_hid_probe_connect_classic(auto_mac);
    if (accepted) {
      diag_enqueue(saved_is_ble ? "BLE HID auto reconnect requested" :
                                  "Classic HID auto reconnect requested");
    } else {
      auto_retry_failed();
    }
  }
  // Consume completion on the SUB loop; no MUX or status writes by worker.
  const int open_result = hid_open_state.load();
  if (open_result == HID_OPEN_OK || open_result == HID_OPEN_FAILED) {
    char timing[112];
    snprintf(timing, sizeof(timing), "HID open returned %s after %lu ms",
             open_result == HID_OPEN_OK ? "OK" : "NULL",
             (unsigned long)(millis() - hid_open_started_ms));
    diag_enqueue(timing);
    if (open_result == HID_OPEN_FAILED) {
      if (connecting) {
        connecting = false;
        auto_retry_failed();
      }
      connected_close_requested = false;
      set_status(target_transport == ESP_HID_TRANSPORT_BT ?
                 "Classic HID open request failed" :
                 "BLE HID open request failed (see diagnostics)");
    }
    hid_open_state.store(HID_OPEN_IDLE);
  }
  if (connect_deferred && !scan_active && !hid_open_busy()) {
    connect_deferred = false;
    hid_open_started_ms = millis();
    diag_enqueue(target_transport == ESP_HID_TRANSPORT_BT ?
                 "Classic HID open start (worker)" : "BLE HID open start (worker)");
    hid_open_state.store(HID_OPEN_RUNNING);
    // Allocate only during an attempt. Never fall back to a blocking open.
    if (xTaskCreate(hid_open_worker, "hid_open", 4096, nullptr, 1, nullptr) != pdPASS) {
      hid_open_state.store(HID_OPEN_IDLE);
      connecting = false;
      auto_retry_failed();
      set_status("HID open worker allocation failed; retry backed off");
    }
  }
  BleDiagEvent diagnostic;
  for (int i=0; i<4 && diagnostics && xQueueReceive(diagnostics, &diagnostic, 0)==pdTRUE; ++i) {
    char msg[140];
    snprintf(msg, sizeof(msg), "bleprobe:diag %s", diagnostic.message);
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL,MUX_PORT_MAIN_BRD_CTRL,
                           (unsigned char *)msg, strlen(msg));
  }
  if (status_pending) {
    status_pending = false;
    char msg[140];
    snprintf(msg,sizeof(msg),"bleprobe:conn %s",status_message);
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL,MUX_PORT_MAIN_BRD_CTRL,
                           (unsigned char*)msg,strlen(msg));
  }
  if (initial_status_pending) {
    initial_status_pending = false;
    const char *msg = "bleprobe:BLE scan requested (10 s)";
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL,
                           MUX_PORT_MAIN_BRD_CTRL,
                           (unsigned char *)msg, strlen(msg));
  }
  if (scan_finished_pending) {
    scan_finished_pending = false;
    const char *msg = "bleprobe:scan complete";
    mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL, MUX_PORT_MAIN_BRD_CTRL,
                           (unsigned char *)msg, strlen(msg));
  }
  BleProbeEvent item;
  // Limit work per pass to preserve MAIN/SUBCPU MUX latency.
  for (int i = 0; i < 2 && xQueueReceive(events, &item, 0) == pdTRUE; ++i) {
    char msg[140];
    int n = snprintf(msg, sizeof(msg),
       "bleprobe:%02X:%02X:%02X:%02X:%02X:%02X rssi=%d type=%u name=%s",
       item.addr[0], item.addr[1], item.addr[2], item.addr[3],
       item.addr[4], item.addr[5], (int)item.rssi, (unsigned)item.addr_type, (const char*)item.name);
    if (n > 0) mux_transport.send_pkt(MUX_PORT_EXT_BRD_CTRL,
       MUX_PORT_MAIN_BRD_CTRL, (unsigned char*)msg, strlen(msg));
  }
}

#else
void ble_hid_probe_init() {}
void ble_hid_probe_loop() {}
bool ble_hid_probe_rescan() { return false; }
bool ble_hid_probe_connect(const char *, int) { return false; }
bool ble_hid_probe_connect_classic(const char *) { return false; }
bool ble_hid_probe_classic_scan() { return false; }
bool ble_hid_probe_classic_forget(const char *) { return false; }
bool ble_hid_probe_disconnect() { return false; }
void ble_hid_probe_classic_auto_set(bool) {}
void ble_hid_probe_classic_auto_status() {}
void ble_hid_probe_bt_raw_set(bool) {}
void ble_hid_probe_bt_fnlock_set(int) {}
#endif

