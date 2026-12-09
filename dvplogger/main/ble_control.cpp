#include "ble_control.h"
#include "display.h"
#include <ESPAsyncWebServer.h>
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "mux_transport.h"
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <Preferences.h>

namespace {
constexpr int MAX_BLE = 20;
struct Device { char address[18]; char name[25]; int rssi; uint8_t addr_type; };
static Device devices[MAX_BLE] = {};
static uint8_t device_count = 0;
static int selected = -1;
static char state[32] = "idle";
static bool rescan_queued = false;
static bool connect_queued = false;
static bool classic_connect_queued = false;
static bool classic_scan_queued = false;
static bool classic_forget_queued = false;
static char classic_forget_address[18] = {};
static Device classic_devices[MAX_BLE] = {};
static uint8_t classic_count = 0;
static int classic_selected = -1;
static char classic_scan_state[32] = "idle";
static char classic_pending_address[18] = {};
static bool disconnect_queued = false;
static bool auto_queued = true; // query saved SUB setting once MUX becomes available
static int auto_command = -1;  // -1=status, 0=off, 1=on
static char auto_status[100] = "unknown (query pending)";
static char pending_address[18]={};
static uint8_t pending_type=0;
static char connection[100]="not connected";
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
enum PickerPhase : uint8_t { PICK_OFF, PICK_SCAN, PICK_SELECT, PICK_CONNECT, PICK_RESULT };
static PickerPhase picker = PICK_OFF;
static bool picker_classic = false;
static int picker_index = 0;
static uint32_t picker_since = 0, picker_hash = 0;
static bool picker_dirty = false;
static void picker_service();
// Persist a user-supplied name using the canonical MAC (12 hex digits).
// GAP discovery remains owned by BluetoothSerial, so no conflicting callbacks.
static bool valid_mac(const char *mac) {
  if (!mac || strlen(mac) != 17) return false;
  for (int i=0;i<17;++i)
    if ((i%3==2 && mac[i]!=':') || (i%3!=2 && !isxdigit((unsigned char)mac[i]))) return false;
  return true;
}
static String label_key(const char *mac) {
  String key="n";
  for (int i=0;mac[i];++i) if (mac[i]!=':') key+=(char)toupper((unsigned char)mac[i]);
  return key; // 13 characters, fits NVS's 15-character key limit
}
static String classic_alias(const char *mac) {
  if(!valid_mac(mac)) return String();
  Preferences prefs;
  if (!prefs.begin("btlabels", true)) return String();
  const String key = label_key(mac);
  // A device without a user-defined alias is normal. Avoid calling
  // Preferences::getString() on a missing NVS key, which logs NOT_FOUND
  // on every /api/ble/classic/status poll.
  if (!prefs.isKey(key.c_str())) {
    prefs.end();
    return String();
  }
  String name=prefs.getString(key.c_str(), "");
  prefs.end();
  return name;
}
static bool classic_set_alias(const char *mac, const String &name) {
  if(!valid_mac(mac) || name.length()>24) return false;
  for(unsigned i=0;i<name.length();++i) {
    unsigned char c=(unsigned char)name[i];
    if(c<32 || c>126) return false;
  }
  Preferences prefs;
  if (!prefs.begin("btlabels", false)) return false;
  const String key=label_key(mac);
  bool ok = name.isEmpty() ? true : prefs.putString(key.c_str(),name)>0;
  if (name.isEmpty()) prefs.remove(key.c_str());
  prefs.end();
  return ok;
}
static void json_escape(String &s, const char *src) {
  for (; *src; ++src) {
    const unsigned char c = (unsigned char)*src;
    if (c == '"' || c == '\\') {s += '\\'; s += (char)c;}
    else if (c >= 32 && c < 127) s += (char)c;
    else if (c >= 128) s += '?';
  }
}
}
void ble_handle_sub_report(const char *s) {
  if (!s) return;
  if (strncmp(s,"btauto ",7)==0) {
    portENTER_CRITICAL(&lock);
    snprintf(auto_status,sizeof(auto_status),"%s",s+7);
    portEXIT_CRITICAL(&lock);
    return;
  }
  if (strncmp(s,"btdev ",6)==0) {
    char mac[18]={},name[25]={}; int rssi=-127;
    if (sscanf(s+6,"%17s rssi=%d name=%24[^\n]",mac,&rssi,name)<2) return;
    if (strlen(mac)!=17) return;
    portENTER_CRITICAL(&lock);
    int at=-1;
    for (unsigned i=0;i<classic_count;++i) if (!strcmp(classic_devices[i].address,mac)) {at=i;break;}
    if (at<0 && classic_count<MAX_BLE) at=classic_count++;
    if (at>=0) {
      snprintf(classic_devices[at].address,sizeof(classic_devices[at].address),"%s",mac);
      snprintf(classic_devices[at].name,sizeof(classic_devices[at].name),"%s",name);
      classic_devices[at].rssi=rssi;
    }
    portEXIT_CRITICAL(&lock);
    return;
  }
  if (strncmp(s,"btscan ",7)==0) {
    portENTER_CRITICAL(&lock);
    snprintf(classic_scan_state,sizeof(classic_scan_state),"%s",s+7);
    portEXIT_CRITICAL(&lock); return;
  }
  if (strncmp(s, "conn ", 5) == 0) {
    portENTER_CRITICAL(&lock);
    strncpy(connection,s+5,sizeof(connection)-1);
    connection[sizeof(connection)-1]=0;
    portEXIT_CRITICAL(&lock);
    return;
  }
  if (strncmp(s, "scan", 4) == 0 || strncmp(s, "BLE scan", 8) == 0) {
    portENTER_CRITICAL(&lock);
    strncpy(state, s, sizeof(state)-1); state[sizeof(state)-1] = 0;
    portEXIT_CRITICAL(&lock);
    return;
  }
  char mac[18] = {}, name[25] = {};
  int rssi=0, type=0;
  if (sscanf(s, "%17s rssi=%d type=%d name=%24[^\n]",mac,&rssi,&type,name)<3) return;
  if(type<0 || type>3) return;
  // Only MAC-formatted devices are inserted.
  if (strlen(mac) != 17 || mac[2]!=':' || mac[5]!=':' || mac[8]!=':' ||
      mac[11]!=':' || mac[14]!=':') return;
  portENTER_CRITICAL(&lock);
  int at = -1;
  for (int i=0; i<device_count; ++i) if (!strcmp(devices[i].address, mac)) {at=i;break;}
  if (at < 0 && device_count < MAX_BLE) at = device_count++;
  if (at >= 0) {
    strncpy(devices[at].address, mac, 17); devices[at].address[17]=0;
    strncpy(devices[at].name, name, 24); devices[at].name[24]=0;
    devices[at].rssi = rssi;
    devices[at].addr_type=(uint8_t)type;
  }
  portEXIT_CRITICAL(&lock);
}
void ble_queue_rescan() {
  portENTER_CRITICAL(&lock);
  device_count = 0; selected = -1; rescan_queued = true;
  strncpy(state, "scan requested", sizeof(state)-1);
  portEXIT_CRITICAL(&lock);
}
bool ble_queue_connect() {
  portENTER_CRITICAL(&lock);
  bool ok=selected>=0 && selected<device_count;
  if(ok) {
    strncpy(pending_address,devices[selected].address,sizeof(pending_address)-1);
    pending_type=devices[selected].addr_type;
    connect_queued=true;
    strncpy(connection,"connect queued",sizeof(connection)-1);
  }
  portEXIT_CRITICAL(&lock);
  return ok;
}
bool ble_queue_classic_connect(const char *mac) {
  if (!mac || strlen(mac) != 17) return false;
  for (int i=0; i<17; ++i) {
    if (i==2 || i==5 || i==8 || i==11 || i==14) {
      if (mac[i]!=':') return false;
    } else if (!isxdigit((unsigned char)mac[i])) return false;
  }
  portENTER_CRITICAL(&lock);
  memcpy(classic_pending_address,mac,17);
  classic_pending_address[17]=0;
  classic_connect_queued=true;
  strncpy(connection,"Classic HID connect queued",sizeof(connection)-1);
  portEXIT_CRITICAL(&lock);
  return true;
}
void ble_queue_classic_scan() {
  portENTER_CRITICAL(&lock);
  classic_scan_queued=true; classic_count=0; classic_selected=-1;
  snprintf(classic_scan_state,sizeof(classic_scan_state),"requested");
  portEXIT_CRITICAL(&lock);
}
bool ble_select_classic(int index) {
  portENTER_CRITICAL(&lock);
  bool ok=index>=0 && index<classic_count;
  if(ok) classic_selected=index;
  portEXIT_CRITICAL(&lock);
  return ok;
}
bool ble_queue_classic_selected() {
  char mac[18]={};
  portENTER_CRITICAL(&lock);
  bool ok=classic_selected>=0 && classic_selected<classic_count;
  if(ok) snprintf(mac,sizeof(mac),"%s",classic_devices[classic_selected].address);
  portEXIT_CRITICAL(&lock);
  return ok && ble_queue_classic_connect(mac);
}
bool ble_queue_classic_forget(const char *mac) {
  if (!mac || strlen(mac)!=17) return false;
  for(int i=0;i<17;++i) if((i%3==2 && mac[i]!=':') || (i%3!=2 && !isxdigit((unsigned char)mac[i]))) return false;
  portENTER_CRITICAL(&lock);
  snprintf(classic_forget_address,sizeof(classic_forget_address),"%s",mac);
  classic_forget_queued=true;
  portEXIT_CRITICAL(&lock);
  return true;
}
void ble_queue_classic_auto(int value) {
  if (value < -1 || value > 1) return;
  portENTER_CRITICAL(&lock);
  auto_command = value;
  auto_queued = true;
  portEXIT_CRITICAL(&lock);
}
void ble_queue_disconnect() {
  portENTER_CRITICAL(&lock);
  disconnect_queued=true;
  portEXIT_CRITICAL(&lock);
}
void ble_service() {
  bool scan,connect,disconnect,classic_connect,classic_scan,classic_forget,auto_cmd;
  int auto_value;
  char mac[18], classic_mac[18], forget_mac[18]; unsigned type;
  portENTER_CRITICAL(&lock);
  auto_cmd=auto_queued; auto_queued=false;
  auto_value=auto_command;
  scan=rescan_queued; rescan_queued=false;
  connect=connect_queued; connect_queued=false;
  classic_connect=classic_connect_queued; classic_connect_queued=false;
  classic_scan=classic_scan_queued; classic_scan_queued=false;
  classic_forget=classic_forget_queued; classic_forget_queued=false;
  memcpy(forget_mac,classic_forget_address,sizeof(forget_mac));
  memcpy(classic_mac,classic_pending_address,sizeof(classic_mac));
  disconnect=disconnect_queued; disconnect_queued=false;
  memcpy(mac,pending_address,sizeof(mac)); type=pending_type;
  portEXIT_CRITICAL(&lock);
  if (!f_mux_transport) {
    if(scan||connect||classic_connect||classic_scan||classic_forget||disconnect||auto_cmd) ble_handle_sub_report("conn MUX unavailable");
    picker_service();
    return;
  }
  if (auto_cmd) {
    const char *cmd = auto_value < 0 ? "btauto:?" : (auto_value ? "btauto:1" : "btauto:0");
    mux_transport.send_pkt(MUX_PORT_MAIN_BRD_CTRL,MUX_PORT_EXT_BRD_CTRL,
                           (unsigned char*)cmd,strlen(cmd));
  }
  if (scan) {
    const char *cmd="blescan";
    mux_transport.send_pkt(MUX_PORT_MAIN_BRD_CTRL,MUX_PORT_EXT_BRD_CTRL,
                           (unsigned char*)cmd,strlen(cmd));
  }
  if(connect) {
    char cmd[40]; snprintf(cmd,sizeof(cmd),"bleconnect:%s:%u",mac,type);
    mux_transport.send_pkt(MUX_PORT_MAIN_BRD_CTRL,MUX_PORT_EXT_BRD_CTRL,
                           (unsigned char*)cmd,strlen(cmd));
  }
  if(classic_scan) {
    const char *cmd="btscan";
    mux_transport.send_pkt(MUX_PORT_MAIN_BRD_CTRL,MUX_PORT_EXT_BRD_CTRL,(unsigned char*)cmd,strlen(cmd));
  }
  if(classic_forget) {
    char cmd[32]; snprintf(cmd,sizeof(cmd),"btforget:%s",forget_mac);
    mux_transport.send_pkt(MUX_PORT_MAIN_BRD_CTRL,MUX_PORT_EXT_BRD_CTRL,(unsigned char*)cmd,strlen(cmd));
  }
  if(classic_connect) {
    char cmd[32]; snprintf(cmd,sizeof(cmd),"btconnect:%s",classic_mac);
    mux_transport.send_pkt(MUX_PORT_MAIN_BRD_CTRL,MUX_PORT_EXT_BRD_CTRL,
                           (unsigned char*)cmd,strlen(cmd));
  }
  if(disconnect) {
    const char *cmd="bledisconnect";
    mux_transport.send_pkt(MUX_PORT_MAIN_BRD_CTRL,MUX_PORT_EXT_BRD_CTRL,
                           (unsigned char*)cmd,strlen(cmd));
  }
  picker_service();
}
bool ble_select_index(int index) {
  portENTER_CRITICAL(&lock);
  const bool ok = index >= 0 && index < device_count;
  if (ok) selected = index;
  portEXIT_CRITICAL(&lock);
  return ok;
}
void ble_print_list(Stream *out) {
  if (!out) return;
  Device snap[MAX_BLE]; uint8_t n; char st[32]; char con[100]; int sel;
  portENTER_CRITICAL(&lock);
  n=device_count; sel=selected; memcpy(snap,devices,n*sizeof(Device));
  strncpy(st,state,sizeof(st)); st[sizeof(st)-1]=0;
  strncpy(con,connection,sizeof(con)); con[sizeof(con)-1]=0;
  portEXIT_CRITICAL(&lock);
  out->printf("BLE state=%s connection=%s devices=%u\n",st,con,(unsigned)n);
  for (unsigned i=0;i<n;++i) out->printf("BLE %u %s RSSI=%d name=%s%s\n",i,snap[i].address,snap[i].rssi,snap[i].name,(int)i==sel?" [SELECTED]":"");
}
void ble_print_classic_list(Stream *out) {
  if(!out)return;
  Device snap[MAX_BLE]; uint8_t n; int sel; char state[32];
  portENTER_CRITICAL(&lock);
  n=classic_count;sel=classic_selected;
  memcpy(snap,classic_devices,n*sizeof(Device));
  snprintf(state,sizeof(state),"%s",classic_scan_state);
  portEXIT_CRITICAL(&lock);
  out->printf("Classic scan=%s count=%u\n",state,(unsigned)n);
  for(unsigned i=0;i<n;++i) {
    String alias=classic_alias(snap[i].address);
    out->printf("BT %u %s RSSI=%d name=%s%s\n",i,snap[i].address,snap[i].rssi,alias.length()?alias.c_str():snap[i].name,(int)i==sel?" [SELECTED]":"");
  }
}
bool ble_picker_active() { return picker != PICK_OFF; }
static void picker_phase(PickerPhase phase) {
  picker = phase;
  picker_since = millis();
  picker_dirty = true;
}
static void picker_close() {
  picker_phase(PICK_OFF);
  display_ble_picker_end();
}
void ble_picker_start(bool classic, bool scan) {
  picker_classic = classic;
  picker_index = 0;
  if (scan) {
    if (classic) ble_queue_classic_scan(); else ble_queue_rescan();
  }
  picker_phase(scan ? PICK_SCAN : PICK_SELECT);
  picker_service();
}
bool ble_picker_key(uint8_t key) {
  if (!ble_picker_active()) return false;
  if (key == 0x29) {
    if (picker == PICK_CONNECT) ble_queue_disconnect();
    picker_close();
    return true;
  }
  if (picker == PICK_RESULT && key == 0x28) { picker_close(); return true; }
  if (picker != PICK_SELECT) return true;
  int n;
  portENTER_CRITICAL(&lock);
  n = picker_classic ? classic_count : device_count;
  portEXIT_CRITICAL(&lock);
  if (key == 0x52 || key == 0x51) {
    if (n > 0) picker_index = (picker_index + n + (key == 0x52 ? -1 : 1)) % n;
    picker_since = millis();
    picker_dirty = true;
  } else if (key == 0x28 && n > 0) {
    bool ok = picker_classic ? (ble_select_classic(picker_index) && ble_queue_classic_selected()) :
                               (ble_select_index(picker_index) && ble_queue_connect());
    if (ok) picker_phase(PICK_CONNECT);
  }
  picker_service();
  return true;
}
namespace {
static void picker_service() {
  if (picker == PICK_OFF) return;
  Device d{};
  char st[32], con[100], aut[100];
  int n;
  portENTER_CRITICAL(&lock);
  n = picker_classic ? classic_count : device_count;
  if (picker_index >= n) picker_index = 0;
  if (n) d = picker_classic ? classic_devices[picker_index] : devices[picker_index];
  snprintf(st,sizeof(st),"%s",picker_classic ? classic_scan_state : state);
  snprintf(con,sizeof(con),"%s",connection);
  snprintf(aut,sizeof(aut),"%s",auto_status);
  portEXIT_CRITICAL(&lock);
  const char *kind = picker_classic ? "Classic" : "BLE";
  char text[160];
  const uint32_t age = millis() - picker_since;
  if (picker == PICK_SCAN) {
    if (strstr(st,"complete")) picker_phase(PICK_SELECT);
    else if (strstr(st,"failed") || strstr(st,"unavailable") || age > 25000 || !f_mux_transport) {
      picker_phase(PICK_RESULT);
      // Preserve a useful local failure reason rather than stale connection state.
      portENTER_CRITICAL(&lock);
      snprintf(connection,sizeof(connection),"Scan failed / timeout");
      portEXIT_CRITICAL(&lock);
      snprintf(con,sizeof(con),"Scan failed / timeout");
    }
  }
  if (picker == PICK_CONNECT) {
    if (strstr(con,"connected (keyboard") || !strncmp(con,"connected hid",13) ||
        strstr(con,"failed") || strstr(con,"rejected") || strstr(con,"unsupported") ||
        !strcmp(con,"disconnected") || strstr(con,"unavailable")) picker_phase(PICK_RESULT);
    else if (age > 45000) {
      ble_queue_disconnect();
      picker_phase(PICK_RESULT);
      portENTER_CRITICAL(&lock);
      snprintf(connection,sizeof(connection),"Connect timeout");
      portEXIT_CRITICAL(&lock);
      snprintf(con,sizeof(con),"Connect timeout");
    }
  }
  if (picker == PICK_RESULT && millis()-picker_since > 5000) { picker_close(); return; }
  if (picker == PICK_SELECT && millis()-picker_since > 60000) { picker_close(); return; }
  switch (picker) {
    case PICK_SCAN:
      snprintf(text,sizeof(text),"%s SCAN\nScanning...\nFound: %d\nESC: Cancel",kind,n); break;
    case PICK_SELECT:
      if (!n) snprintf(text,sizeof(text),"%s SELECT\nNo devices found\nPair device first\nESC: Exit",kind);
      else snprintf(text,sizeof(text),"%s SELECT %d/%d\n%.19s\n%.5s\n%s\nRSSI: %d\nUP/DN ENTER ESC",kind,picker_index+1,n,d.name[0]?d.name:"(unnamed)",strlen(d.name)>19?d.name+19:"",d.address,d.rssi);
      break;
    case PICK_CONNECT:
      snprintf(text,sizeof(text),"%s CONNECTING\n%.19s\n%s\nESC: Cancel",kind,d.name,d.address); break;
    case PICK_RESULT:
      if (strstr(con,"connected (keyboard") || !strncmp(con,"connected hid",13))
        snprintf(text,sizeof(text),"%s CONNECTED\n%.19s\n%s\nAuto: %s\nENTER / ESC",kind,d.name,d.address,strstr(aut,"enabled=1")?"ON":strstr(aut,"enabled=0")?"OFF":"?");
      else snprintf(text,sizeof(text),"%s RESULT\n%.19s\n%.19s\nAuto: %s\nENTER / ESC",kind,con,strlen(con)>19?con+19:"",strstr(aut,"enabled=1")?"ON":strstr(aut,"enabled=0")?"OFF":"?");
      break;
    default: return;
  }
  uint32_t hash = 2166136261u;
  for (const char *c=text; *c; ++c) hash=(hash^(uint8_t)*c)*16777619u;
  if (picker_dirty || hash != picker_hash) {
    picker_dirty = false;
    picker_hash = hash;
    display_ble_picker(text);
  }
}
}
void ble_setup_web(AsyncWebServer &server) {
  server.on("/ble",HTTP_GET,[](AsyncWebServerRequest *req){
    req->send(200,"text/html; charset=utf-8",R"HTML(<!doctype html>
<html lang="ja">
<head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Bluetooth Keyboard | DVPlogger</title>
<style>
:root{font-family:system-ui,-apple-system,"Noto Sans JP",sans-serif;color:#172338;background:#f4f6fa}
*{box-sizing:border-box}body{margin:0}header{background:#142844;color:white;padding:17px max(18px,calc((100vw - 1020px)/2))}header a{color:#e1eeff;text-decoration:none}header h1{font-size:1.35rem;margin:9px 0 3px}header p{color:#d5e1f2;margin:0;font-size:.9rem}
main{max-width:1020px;margin:20px auto;padding:0 16px 42px}.tabs{display:flex;gap:8px;margin-bottom:16px}.tabs button{flex:1;background:#e7ecf3;border:1px solid #cbd4e1;color:#293a52;font-weight:700}.tabs button.active{background:#1f569b;color:white;border-color:#1f569b}.panel{background:#fff;border:1px solid #dbe2ea;border-radius:11px;padding:18px;margin:0 0 16px;box-shadow:0 2px 9px #1827400a}.panel h2{font-size:1.1rem;margin:0 0 8px}.panel h3{font-size:1rem;margin:0 0 8px}.row{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin:10px 0}.muted{color:#596779;font-size:.89rem}.status{background:#f0f5fc;padding:11px;border-radius:7px;overflow-wrap:anywhere}button{border:1px solid #b9c7d8;background:#fff;border-radius:7px;color:#1b365c;padding:9px 13px;cursor:pointer;font:inherit}button.primary{background:#215ba2;color:white;border-color:#215ba2}button.danger{color:#9e2631;border-color:#e1aab1}button:disabled{opacity:.55;cursor:default}button:hover:not(:disabled){filter:brightness(.96)}input{font:inherit;padding:9px;border:1px solid #aebbcb;border-radius:6px;max-width:100%}table{width:100%;border-collapse:collapse;font-size:.93rem}th,td{text-align:left;border-bottom:1px solid #e4eaf1;padding:10px 7px;vertical-align:middle}th{color:#445269;background:#f5f7fa}td.actions{min-width:230px}td.actions button{margin:2px;padding:7px 9px}tr.chosen{background:#eaf3ff}.scroll{overflow-x:auto}.tag{background:#e4edf8;border-radius:5px;padding:3px 7px;font-size:.82rem}details{margin-top:12px;border-top:1px solid #e1e8ef;padding-top:12px}summary{cursor:pointer;font-weight:600}.hidden{display:none}#notice{min-height:1.4em}#notice.error{color:#a5222c}#notice.ok{color:#136d44}@media(max-width:650px){main{padding:0 10px}.panel{padding:12px}td.actions{min-width:180px}header{padding:14px}}
</style>
</head>
<body>
<header><a href="/">← HOME</a><h1>Bluetooth Keyboard</h1><p>DVPlogger · キーボード接続・管理</p></header>
<main>
<div class="tabs" role="tablist" aria-label="Bluetooth transport">
 <button type="button" id="tabClassic" class="active" role="tab" aria-selected="true" onclick="showTab('classic')">Classic HID <span class="tag">推奨</span></button>
 <button type="button" id="tabBle" role="tab" aria-selected="false" onclick="showTab('ble')">BLE HID <span class="tag">試験中</span></button>
</div>
<p id="notice" role="status" aria-live="polite"></p>
 <div class="panel"><h2>自動再接続</h2><div class="status" id="auto">状態を取得中...</div><div class="row"><button class="primary" onclick="request('/api/ble/classic/auto?enabled=1','自動再接続を有効化しました')">Enable</button><button onclick="request('/api/ble/classic/auto?enabled=0','自動再接続を無効化しました')">Disable</button><button onclick="request('/api/ble/classic/auto/status','状態照会を送信しました')">Refresh status</button></div><p class="muted">Classic / BLE共通設定です。最後に接続に成功したHID機器1台を対象とします。設定はSUBCPUのNVSに保持されます。手動切断すると再接続は一時停止します。</p></div>
<section id="classicPane" role="tabpanel">
 <div class="panel"><h2>Classic HID 接続状態</h2><div class="status" id="conn">接続状態を取得中...</div><p class="muted">iCleverなどのBluetooth Classicキーボードはこちらを使用します。接続・切断状態は両方式で共有します。</p>
 <div class="row"><button onclick="request('/api/ble/disconnect','切断を要求しました')">Disconnect</button><button onclick="refreshAll()">Refresh</button></div></div>
 <div class="panel"><h2>キーボードを探す・接続する</h2><p class="muted">キーボードをペアリング待機状態にして「Scan Classic」を押し、一覧からSelectして接続します。名前が空欄でもMACアドレスで選べます。</p>
 <div class="row"><button class="primary" onclick="request('/api/ble/classic/scan','Classic探索を開始しました')">Scan Classic</button><button onclick="request('/api/ble/classic/pair','選択した機器への接続を要求しました')">Pair / Connect selected</button></div>
 <div id="classicScan" class="muted" aria-live="polite">探索状態を取得中...</div>
 <div class="scroll"><table><thead><tr><th>機器名</th><th>RSSI</th><th>MACアドレス</th><th>操作</th></tr></thead><tbody id="classicRows"><tr><td colspan="4">読み込み中...</td></tr></tbody></table></div>
 <p class="muted">Rename は表示名をMAIN CPUのNVSへ保存します。Forget はBluetoothのボンド情報を削除します。PIN入力を求める機器では追加対応が必要な場合があります。</p></div>

 <div class="panel"><details><summary>詳細操作・診断</summary><h3>MACアドレスを直接指定</h3><div class="row"><input id="mac" aria-label="Classic MAC address" placeholder="AA:BB:CC:DD:EE:FF" maxlength="17"><button onclick="connectMac()">Connect MAC</button></div><h3>コンソールコマンド</h3><p class="muted"><code>BTSCAN</code> / <code>BTLIST</code> / <code>BTAUTOSTATUS</code> / <code>BTFNLOCKSTATUS</code> / <code>BTFNLOCKON</code> / <code>BTFNLOCKOFF</code>。Fn Lock変換はiCleverの指定MACのみに適用されます。キーデバッグは <code>keydebug 1</code> / <code>keydebug 0</code>、HID生レポートは <code>BTRAWON</code> / <code>BTRAWOFF</code>。</p><p class="muted">Fn Lock設定やHID診断の状態はこの画面では表示しません。MAINコンソールで確認してください。</p></details></div>
</section>
<section id="blePane" role="tabpanel" class="hidden">
 <div class="panel"><h2>BLE HID（キーボード対応）</h2><p class="muted">BLE（Bluetooth Low Energy）のHID機器向けの接続機能です。標準8バイトのキーボード入力に対応します。Classic HIDとは別方式です。</p>
 <div class="status" id="bleScan">BLE探索状態を取得中...</div><div class="row"><button class="primary" onclick="request('/api/ble/scan','BLE探索を開始しました')">Scan BLE</button><button onclick="request('/api/ble/connect','BLE接続を要求しました')">Connect selected</button><button onclick="request('/api/ble/disconnect','切断を要求しました')">Disconnect</button></div>
 <div class="scroll"><table><thead><tr><th>機器名</th><th>RSSI</th><th>MACアドレス</th><th>操作</th></tr></thead><tbody id="bleRows"><tr><td colspan="4">読み込み中...</td></tr></tbody></table></div><p class="muted">BLEスキャンでClassicキーボードは見つかりません。BLE HID接続機能は試験中であり、すべての機器での動作を保証しません。</p></div>
</section>
</main>
<script>
let active='classic';let busy=false;
const $=id=>document.getElementById(id);
function showTab(tab){active=tab;const classic=tab==='classic';$('classicPane').classList.toggle('hidden',!classic);$('blePane').classList.toggle('hidden',classic);$('tabClassic').classList.toggle('active',classic);$('tabBle').classList.toggle('active',!classic);$('tabClassic').setAttribute('aria-selected',String(classic));$('tabBle').setAttribute('aria-selected',String(!classic));refreshAll();}
function notice(msg,error=false){const el=$('notice');el.textContent=msg;el.className=error?'error':'ok';}
async function request(url,message){if(busy)return;busy=true;try{const r=await fetch(url,{method:'POST',cache:'no-store'});if(!r.ok)throw Error((await r.text())||('HTTP '+r.status));notice(message||'操作を送信しました');await refreshAll();}catch(e){notice('操作できません: '+e.message,true);}finally{busy=false;}}
function cell(tr,value){const td=document.createElement('td');td.textContent=String(value);tr.appendChild(td);return td;}
function button(td,label,action,danger=false){const b=document.createElement('button');b.textContent=label;if(danger)b.className='danger';b.onclick=action;td.appendChild(b);return b;}
function renderRows(tbody,items,selected,classic){tbody.replaceChildren();if(!items.length){const tr=document.createElement('tr');cell(tr,'機器がありません。Scanを実行してください。').colSpan=4;tbody.appendChild(tr);return;}for(const x of items){const tr=document.createElement('tr');if(selected===x.index)tr.className='chosen';cell(tr,x.name||'(unnamed)');cell(tr,x.rssi+' dBm');cell(tr,x.address);const actions=cell(tr,'');actions.textContent='';actions.className='actions';button(actions,selected===x.index?'Selected':'Select',()=>request(classic?'/api/ble/classic/select?index='+x.index:'/api/ble/select?index='+x.index,'選択しました'));if(classic){button(actions,'Rename',()=>rename(x));button(actions,'Forget',()=>forget(x),true);}tbody.appendChild(tr);}}
function rename(x){const name=prompt('表示名（空欄で登録名を削除）: '+x.address,x.name||'');if(name!==null)request('/api/ble/classic/name?mac='+encodeURIComponent(x.address)+'&name='+encodeURIComponent(name),'表示名を更新しました');}
function forget(x){if(confirm(x.address+' のBluetoothボンド情報を削除しますか？接続中なら先に切断してください。'))request('/api/ble/classic/forget?mac='+encodeURIComponent(x.address),'Forgetを要求しました');}
function connectMac(){const mac=$('mac').value.trim();if(!/^([0-9a-f]{2}:){5}[0-9a-f]{2}$/i.test(mac)){notice('MACアドレス形式が正しくありません',true);return;}request('/api/ble/classic/connect?mac='+encodeURIComponent(mac),'接続を要求しました');}
async function refreshAll(){try{const url=active==='classic'?'/api/ble/classic/status':'/api/ble/status';const r=await fetch(url,{cache:'no-store'});if(!r.ok)throw Error('HTTP '+r.status);const j=await r.json();if(active==='classic'){$('classicScan').textContent='探索: '+j.scan+' · '+j.devices.length+' 台';renderRows($('classicRows'),j.devices,j.selected,true);}else{$('bleScan').textContent='探索: '+j.state+' · '+j.devices.length+' 台';renderRows($('bleRows'),j.devices,j.selected,false);}const c=active==='classic'?await fetch('/api/ble/status',{cache:'no-store'}):null;if(!c||c.ok){const state=c?await c.json():j;$('conn').textContent='Connection: '+state.connection;$('auto').textContent='Auto reconnect: '+state.auto;}}catch(e){notice('状態の取得に失敗しました: '+e.message,true);}}
refreshAll();setInterval(()=>{if(!document.hidden&&!busy)refreshAll();},2500);
</script>
</body>
</html>)HTML");
  });
  server.on("/api/ble/status",HTTP_GET,[](AsyncWebServerRequest *req){
    Device snap[MAX_BLE]; uint8_t n; char st[32]; char con[100]; char aut[100]; int sel;
    portENTER_CRITICAL(&lock);
    n=device_count; sel=selected; memcpy(snap,devices,n*sizeof(Device));
    strncpy(st,state,sizeof(st)); st[sizeof(st)-1]=0;
    strncpy(con,connection,sizeof(con)); con[sizeof(con)-1]=0;
    snprintf(aut,sizeof(aut),"%s",auto_status);
    portEXIT_CRITICAL(&lock);
    String json; json.reserve(260+n*110);
    json += "{\"state\":\"";json_escape(json,st);json += "\",\"connection\":\"";json_escape(json,con);json += "\",\"auto\":\"";json_escape(json,aut);json += "\",\"selected\":";json+=String(sel);json+=",\"devices\":[";
    for (uint8_t i=0;i<n;++i) {
      if(i)json+=',';
      json+="{\"index\":";json+=String(i);json+=",\"address\":\"";json_escape(json,snap[i].address);
      json+="\",\"name\":\"";json_escape(json,snap[i].name);
      json+="\",\"rssi\":";json+=String(snap[i].rssi);json+='}';
    }
    json+="]}";
    req->send(200,"application/json",json);
  });
  server.on("/api/ble/classic/status",HTTP_GET,[](AsyncWebServerRequest *req){
    Device snap[MAX_BLE];uint8_t n;int selected;char st[32];char aut[100];
    portENTER_CRITICAL(&lock);
    n=classic_count;selected=classic_selected;
    memcpy(snap,classic_devices,n*sizeof(Device));
    snprintf(st,sizeof(st),"%s",classic_scan_state);
    snprintf(aut,sizeof(aut),"%s",auto_status);
    portEXIT_CRITICAL(&lock);
    String out="{\"scan\":\"";json_escape(out,st);
    out+="\",\"auto\":\"";json_escape(out,aut);
    out+="\",\"selected\":";out+=String(selected);out+=",\"devices\":[";
    for(unsigned i=0;i<n;++i) {
      if(i)out+=',';
      out+="{\"index\":";out+=String(i);out+=",\"address\":\"";
      json_escape(out,snap[i].address);out+="\",\"name\":\"";
      String alias=classic_alias(snap[i].address);
      json_escape(out,alias.length()?alias.c_str():snap[i].name);out+="\",\"rssi\":"+String(snap[i].rssi)+"}";
    }
    out+="]}";req->send(200,"application/json",out);
  });
  // Alias only affects display; it does not change Bluetooth bond information.
  server.on("/api/ble/classic/name",HTTP_POST,[](AsyncWebServerRequest *req){
    if(!req->hasParam("mac") || !req->hasParam("name")) {
      req->send(400,"text/plain","missing mac or name");return;
    }
    const String mac=req->getParam("mac")->value();
    const String name=req->getParam("name")->value();
    if (!classic_set_alias(mac.c_str(),name)) {
      req->send(400,"text/plain","invalid MAC/name or NVS write failed");return;
    }
    req->send(200,"text/plain","name saved");
  });
  server.on("/api/ble/classic/auto/status",HTTP_POST,[](AsyncWebServerRequest *req){
    ble_queue_classic_auto(-1);
    req->send(202,"text/plain","auto reconnect status queued");
  });
  server.on("/api/ble/classic/auto",HTTP_POST,[](AsyncWebServerRequest *req){
    if (!req->hasParam("enabled")) {req->send(400,"text/plain","missing enabled");return;}
    const String value=req->getParam("enabled")->value();
    if (value!="0" && value!="1") {req->send(400,"text/plain","expected 0 or 1");return;}
    ble_queue_classic_auto(value=="1" ? 1 : 0);
    req->send(202,"text/plain","auto reconnect setting queued");
  });
  server.on("/api/ble/classic/scan",HTTP_POST,[](AsyncWebServerRequest *req){
    ble_queue_classic_scan();req->send(202,"text/plain","Classic scan queued");
  });
  server.on("/api/ble/classic/select",HTTP_POST,[](AsyncWebServerRequest *req){
    if(!req->hasParam("index")){req->send(400,"text/plain","missing index");return;}
    const String x=req->getParam("index")->value();
    if(x.isEmpty()||x.length()>2){req->send(400,"text/plain","bad index");return;}
    for(unsigned i=0;i<x.length();++i) if(!isdigit((unsigned char)x[i])){req->send(400,"text/plain","bad index");return;}
    req->send(ble_select_classic(x.toInt())?200:404,"text/plain","Classic select processed");
  });
  server.on("/api/ble/classic/pair",HTTP_POST,[](AsyncWebServerRequest *req){
    req->send(ble_queue_classic_selected()?202:409,"text/plain","Classic HID connection/pairing requested");
  });
  server.on("/api/ble/classic/forget",HTTP_POST,[](AsyncWebServerRequest *req){
    if(!req->hasParam("mac")){req->send(400,"text/plain","missing mac");return;}
    req->send(ble_queue_classic_forget(req->getParam("mac")->value().c_str())?202:400,"text/plain","Forget queued (disconnect first)");
  });
  server.on("/api/ble/select",HTTP_POST,[](AsyncWebServerRequest *req){
    if (!req->hasParam("index")) { req->send(400,"text/plain","missing index");return; }
    const String v = req->getParam("index")->value();
    if (v.isEmpty() || v.length()>2) {req->send(400,"text/plain","invalid index");return;}
    for (unsigned j=0;j<v.length();++j) if (v[j]<'0'||v[j]>'9') {req->send(400,"text/plain","invalid index");return;}
    int i = v.toInt();
    if (!ble_select_index(i)) { req->send(404,"text/plain","device not in list");return; }
    req->send(200,"text/plain","candidate selected (not paired)");
  });
  server.on("/api/ble/classic/connect",HTTP_POST,[](AsyncWebServerRequest *req){
    if (!req->hasParam("mac")) {req->send(400,"text/plain","missing mac");return;}
    const String mac=req->getParam("mac")->value();
    if (!ble_queue_classic_connect(mac.c_str())) {
      req->send(400,"text/plain","invalid Classic MAC");return;
    }
    req->send(202,"application/json","{\"accepted\":true}");
  });
  server.on("/api/ble/connect",HTTP_POST,[](AsyncWebServerRequest *req){
    if(!ble_queue_connect()) {req->send(409,"text/plain","select a device first");return;}
    req->send(202,"application/json","{\"accepted\":true}");
  });
  server.on("/api/ble/disconnect",HTTP_POST,[](AsyncWebServerRequest *req){
    ble_queue_disconnect();
    req->send(202,"application/json","{\"accepted\":true}");
  });
  server.on("/api/ble/scan",HTTP_POST,[](AsyncWebServerRequest *req){
    ble_queue_rescan(); // queued only: MUX TX runs in MAIN loop
    req->send(202,"application/json","{\"accepted\":true}");
  });
}
