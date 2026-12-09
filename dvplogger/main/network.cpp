/*
 * dvplogger - field companion for ham radio operator
 * dvplogger - アマチュア無線家のためのフィールド支援ツール
 * Copyright (c) 2021-2026 Eiichiro Araki
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
// Copyright (c) 2021-2024 Eiichiro Araki
// SPDX-FileCopyrightText: 2025 2021-2025 Eiichiro Araki
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Arduino.h"
#include "decl.h"
#include "variables.h"
#include "main.h"
#include "network.h"
#include "timekeep.h"
#include "cluster.h"
#include "display.h"
#include "tcp_server.h"
#include "zserver.h"
#include "AsyncTCP.h"
#include "SD.h"
#include "settings.h"
#include "misc.h"
#include "edit_buf.h"

#include "ESP32FtpServer.h"
//FtpServer ftpSrv;   //set #define FTP_DEBUG in ESP32FtpServer.h to see ftp verbose on serial


#include <WiFi.h>  // for WiFi shield

#include <espwmap.h>
#include <ESPmDNS.h>

#include <WiFiUdp.h>
#include <esp_sntp.h>


//#include <ESP_Mail_Client.h>

// Parse one /wifiset.txt line.
// New format: <SSID><TAB><password>, so spaces are legal in SSID.
// Legacy "<SSID> <password>" lines remain readable.
static bool parse_wifiset_line(char *line, char **ssid, char **pass)
{
  if (!line || !ssid || !pass) return false;
  *ssid = NULL;
  *pass = NULL;

  char *sep = strchr(line, '\t');
  if (sep) {
    *sep = '\0';
    *ssid = line;
    *pass = sep + 1;
  } else {
    // Backward compatibility with the historical first-space separator.
    sep = strchr(line, ' ');
    if (!sep) return false;
    *sep = '\0';
    *ssid = line;
    *pass = sep + 1;
    while (**pass == ' ' || **pass == '\t') ++(*pass);
  }

  // TAB format preserves leading spaces in passwords; legacy format does not.
  return **ssid != '\0';
}

// network 関連の管理について
// check_wifi() handles automatic reconnection; the main loop services the
// manual selector first. An AP preference affects the next connection only;
// a working connection is not changed merely because a preferred AP appears.

// network 利用のプロセスは、それぞれで、wifi をチェックするのでなく、wifi_status を確認してTrue の時だけ実行するようにする。

static bool wifi_recover_file(const char *path, const char *bak);
static bool wifi_read_line(File& in, char *line, size_t cap, bool& valid);
static void wifi_set_edit_ssid(const char *name);

void init_multiwifi() {
  // Diagnostic split of WiFi memory cost:
  //   SD file handling / each AP registration / ESPWMAP.begin().
  // Load existing AP registrations before applying the saved preference.
  memtrace_event("wifi cfg before SD open");
  wifi_recover_file("/wifiset.txt", "/wifiset.bak");
  f=SD.open("/wifiset.txt","r");
  memtrace_event("wifi cfg after SD open");
  char *ssid,*pass;
  unsigned wifi_ap_index = 0;
  
  if (f) {
    // read from wifiset.txt to add all listed ssid
    char line[128]; bool valid;
    while (wifi_read_line(f, line, sizeof(line), valid)) {
      if (valid && parse_wifiset_line(line, &ssid, &pass)) {
        ++wifi_ap_index;
        plogw->ostream->print("setting wifi:");
        plogw->ostream->println(ssid);

        char tag[40];
        snprintf(tag, sizeof(tag), "wifi add %u before", wifi_ap_index);
        memtrace_event(tag);
        ESPWMAP.add(ssid, pass);
        snprintf(tag, sizeof(tag), "wifi add %u after", wifi_ap_index);
        memtrace_event(tag);
      } else {
        plogw->ostream->println("wifiset: ignored malformed entry");
      }
    }

    memtrace_event("wifi cfg before SD close");
    f.close();
    memtrace_event("wifi cfg after SD close");
  } else {
    plogw->ostream->println("fail opening wifi setting file /wifiset.txt");
  }

  plogw->ostream->printf("WIFI MEMDIAG: registered APs=%u\n",
                         wifi_ap_index);

  memtrace_event("wifi begin before");
  ESPWMAP.begin();
  memtrace_event("wifi begin after");
  wifi_recover_file("/wifipref.txt", "/wifipref.bak");
  File pref = SD.open("/wifipref.txt", "r");
  char name[33]; bool valid;
  if (pref && wifi_read_line(pref, name, sizeof(name), valid) && valid && ESPWMAP.registered(name)) {
    ESPWMAP.prefer(name);
    // The edit buffer is already initialized; display is not necessarily ready at boot.
    strlcpy(plogw->wifi_ssid + 2, name, LEN_WIFI_SSID_WINDOW + 1);
    plogw->wifi_ssid[1] = 0;
  }
  if (pref) pref.close();
}

// The SD file is a line-oriented format: tabs/newlines cannot be encoded.
static bool wifi_valid_name(const char *name) {
  return name && *name && strlen(name) <= LEN_WIFI_SSID_WINDOW &&
         !strpbrk(name, "\t\r\n");
}

static bool wifi_valid_password(const char *pass) {
  if (!pass || strpbrk(pass, "\t\r\n")) return false;
  const size_t n = strlen(pass);
  if (n == 0 || (n >= 8 && n <= 63)) return true;
  if (n != 64) return false;
  for (size_t i = 0; i < n; ++i)
    if (!isxdigit((unsigned char)pass[i])) return false;
  return true;
}

static void wifi_set_edit_ssid(const char *name) {
  if (name != plogw->wifi_ssid + 2)
    strlcpy(plogw->wifi_ssid + 2, name, LEN_WIFI_SSID_WINDOW + 1);
  plogw->wifi_ssid[1] = strlen(plogw->wifi_ssid + 2);
  adjust_cursor_buf(plogw->wifi_ssid);
  request_display_update_on_demand();
}

// Read full lines (including an empty line or a final line without newline).
// Reject oversized entries rather than truncating a credential on rewrite.
static bool wifi_read_line(File& in, char *line, size_t cap, bool& valid) {
  size_t n = 0;
  valid = true;
  if (!in.available()) return false;
  while (in.available()) {
    const int c = in.read();
    if (c < 0 || c == '\n') break;
    if (c == '\r') continue;
    if (n + 1 < cap && c != 0) line[n++] = (char)c;
    else valid = false;
  }
  line[n] = 0;
  return true;
}

static bool wifi_recover_file(const char *path, const char *bak) {
  return SD.exists(path) || !SD.exists(bak) || SD.rename(bak, path);
}

static bool wifi_replace_file(const char *path, const char *tmp, const char *bak) {
  if (!wifi_recover_file(path, bak)) return false;
  if (SD.exists(bak) && !SD.remove(bak)) return false;
  if (SD.exists(path) && !SD.rename(path, bak)) return false;
  if (!SD.rename(tmp, path)) {
    wifi_recover_file(path, bak);
    return false;
  }
  if (SD.exists(bak)) SD.remove(bak);
  return true;
}

static bool wifi_save_preference(const char *name) {
  const char *path = "/wifipref.txt", *tmp = "/wifipref.new", *bak = "/wifipref.bak";
  if (!wifi_recover_file(path, bak)) return false;
  if (SD.exists(tmp) && !SD.remove(tmp)) return false;
  File out = SD.open(tmp, "w");
  if (!out) return false;
  const bool ok = out.println(name) == strlen(name) + 2;
  out.flush(); out.close();
  return ok && wifi_replace_file(path, tmp, bak);
}

static bool wifi_save_ap(const char *name, const char *pass) {
  const char *path = "/wifiset.txt", *tmp = "/wifiset.new", *bak = "/wifiset.bak";
  if (!wifi_recover_file(path, bak)) return false;
  if (SD.exists(tmp) && !SD.remove(tmp)) return false;
  File out = SD.open(tmp, "w");
  if (!out) return false;
  File in = SD.open(path, "r");
  bool ok = !SD.exists(path) || bool(in);
  char line[128], copy[128];
  bool valid;
  while (ok && in && wifi_read_line(in, line, sizeof(line), valid)) {
    if (!valid) { ok = false; break; }
    strlcpy(copy, line, sizeof(copy));
    char *old_name, *old_pass;
    if (parse_wifiset_line(copy, &old_name, &old_pass) && !strcmp(name, old_name)) continue;
    ok = out.println(line) == strlen(line) + 2;
  }
  if (in) in.close();
  if (ok) ok = out.print(name) == strlen(name) && out.print('\t') == 1 &&
               out.println(pass) == strlen(pass) + 2;
  out.flush(); out.close();
  memset(line, 0, sizeof(line)); memset(copy, 0, sizeof(copy));
  return ok && wifi_replace_file(path, tmp, bak);
}

// All scan/connection operations are serialized with the automatic manager.
// Keep only a bounded list on Mini: strongest 24 unique SSIDs.
static constexpr int WIFI_PICK_MAX = 24;
struct WifiPick { char name[33]; int8_t rssi; bool open; };
static WifiPick wifi_picks[WIFI_PICK_MAX];
static int wifi_pick_count = 0, wifi_pick_index = 0, wifi_pick_direction = 1;
static bool wifi_pick_active = false, wifi_pick_pending = false;
static bool wifi_scan_owned = false;
static char wifi_original[33] = "", wifi_target[33] = "";
static bool wifi_new_from_scan = false, wifi_ssid_focused = false;
static bool wifi_force_pending = false, wifi_force_disconnect_started = false;
static bool wifi_manual_attempt = false;
static uint32_t wifi_pick_started = 0, wifi_scan_retry_at = 0, wifi_disconnect_started = 0, wifi_manual_started = 0;
static void wifi_reset_link_services();

static void wifi_show_pick() {
  const WifiPick& ap = wifi_picks[wifi_pick_index];
  wifi_set_edit_ssid(ap.name);
  snprintf(dp->lcdbuf, sizeof(dp->lcdbuf), "WiFi AP %d/%d\n%.32s\n%lddBm %s\nUP/DN ENTER ESC",
           wifi_pick_index + 1, wifi_pick_count, ap.name, (long)ap.rssi,
           ESPWMAP.registered(ap.name) ? "SAVED" : (ap.open ? "OPEN" : "NEW"));
  upd_display_info_flash(dp->lcdbuf);
}

void wifi_select_step(int direction) {
  if (wifi_force_pending || wifi_manual_attempt) { upd_display_info_flash("WiFi connecting"); return; }
  if (wifi_pick_pending) return;
  if (wifi_pick_active && wifi_pick_count) {
    wifi_pick_index = (wifi_pick_index + direction + wifi_pick_count) % wifi_pick_count;
    wifi_show_pick();
    return;
  }
  strlcpy(wifi_original, plogw->wifi_ssid + 2, sizeof(wifi_original));
  wifi_pick_direction = direction;
  wifi_new_from_scan = false;
  wifi_pick_active = wifi_pick_pending = true;
  wifi_pick_count = 0;
  wifi_pick_started = millis();
  wifi_scan_retry_at = wifi_pick_started;
  if (!wifi_enable) {
    wifi_enable = 1;
    ESPWMAP.begin();
  }
  upd_display_info_flash("WiFi Scan...\nESC:Cancel");
}

bool wifi_select_cancel() {
  if (!wifi_pick_active) return false;
  wifi_pick_active = wifi_pick_pending = false;
  wifi_set_edit_ssid(wifi_original);
  upd_display_info_flash("WiFi selection\ncancelled");
  return true;
}

void wifi_cancel_password() {
  clear_buf(plogw->wifi_passwd);
  if (wifi_new_from_scan) wifi_set_edit_ssid(wifi_original);
  wifi_new_from_scan = false;
  upd_display_info_flash("WiFi entry cancelled");
}

void wifi_select_finish_edit() {
  // Direct editing keeps the selected SSID but ends browsing.
  wifi_pick_active = wifi_pick_pending = false;
}

static void wifi_pick_memdiag(const char *phase,int count) {
  const uint32_t caps=MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT;
  if (console) console->printf("[WIFI-PICK-MEM] %s count=%d internal=%u min=%u largest=%u psram=%u picks=%u\n",
    phase,count,(unsigned)heap_caps_get_free_size(caps),
    (unsigned)heap_caps_get_minimum_free_size(caps),
    (unsigned)heap_caps_get_largest_free_block(caps),
    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),(unsigned)sizeof(wifi_picks));
}
static void wifi_collect_picks(int count) {
  wifi_pick_count = 0;
  for (int i = 0; i < count; ++i) {
    const String name = WiFi.SSID(i);
    if (!wifi_valid_name(name.c_str())) continue;
    const int32_t rssi = WiFi.RSSI(i);
    int at = 0;
    while (at < wifi_pick_count && strcmp(wifi_picks[at].name, name.c_str())) ++at;
    if (at < wifi_pick_count && wifi_picks[at].rssi >= rssi) continue;
    if (at == wifi_pick_count) {
      if (wifi_pick_count < WIFI_PICK_MAX) ++wifi_pick_count;
      else {
        at = 0;
        for (int k = 1; k < wifi_pick_count; ++k)
          if (wifi_picks[k].rssi < wifi_picks[at].rssi) at = k;
        if (wifi_picks[at].rssi >= rssi) continue;
      }
    }
    strlcpy(wifi_picks[at].name, name.c_str(), sizeof(wifi_picks[at].name));
    wifi_picks[at].rssi = (int8_t)(rssi < -127 ? -127 : rssi > 0 ? 0 : rssi);
    wifi_picks[at].open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
  }
  std::sort(wifi_picks, wifi_picks + wifi_pick_count,
            [](const WifiPick& a, const WifiPick& b) { return a.rssi > b.rssi; });
}

static bool wifi_queue_selected(const char *name) {
  if (!ESPWMAP.isPreferred(name) && !wifi_save_preference(name)) {
    upd_display_info_flash("WiFi preference\nsave failed");
    return false;
  }
  ESPWMAP.prefer(name);
  strlcpy(wifi_target, name, sizeof(wifi_target));
  wifi_new_from_scan = false;
  wifi_force_pending = true;
  wifi_force_disconnect_started = false;
  wifi_manual_attempt = false;
  wifi_select_finish_edit();
  wifi_set_edit_ssid(name);
  clear_buf(plogw->wifi_passwd);
  if (!wifi_enable) { wifi_enable = 1; ESPWMAP.begin(); }
  upd_display_info_flash("WiFi connecting\nPlease wait");
  return true;
}

bool wifi_select_enter() {
  if (wifi_pick_pending) { upd_display_info_flash("WiFi Scan...\nESC:Cancel"); return false; }
  if (wifi_force_pending || wifi_manual_attempt) { upd_display_info_flash("WiFi connecting"); return false; }
  char name[LEN_WIFI_SSID_WINDOW + 1];
  strlcpy(name, plogw->wifi_ssid + 2, sizeof(name));
  if (!wifi_valid_name(name)) { upd_display_info_flash("Set valid SSID"); return false; }
  if (ESPWMAP.registered(name)) { wifi_queue_selected(name); return false; }
  wifi_new_from_scan = wifi_pick_active;
  wifi_select_finish_edit();
  clear_buf(plogw->wifi_passwd);
  upd_display_info_flash("New WiFi AP\nEnter password\n(or empty if OPEN)");
  return true;
}

bool multiwifi_addap(const char *ssid, const char *passwd) {
  if (!wifi_valid_name(ssid) || !wifi_valid_password(passwd)) {
    upd_display_info_flash("Invalid WiFi entry\nSSID 1-32 bytes\nPass 8-63 / 64 hex\nEmpty for OPEN");
    return false;
  }
  if (!*passwd) {
    bool open_found = false;
    for (int i = 0; i < wifi_pick_count; ++i)
      if (!strcmp(ssid, wifi_picks[i].name) && wifi_picks[i].open) open_found = true;
    if (!open_found) {
      upd_display_info_flash("Password required\nScan OPEN AP first");
      return false;
    }
  }
  if (wifi_force_pending || wifi_manual_attempt) {
    upd_display_info_flash("WiFi connecting");
    return false;
  }
  char name[LEN_WIFI_SSID_WINDOW + 1], pass[LEN_WIFI_PASSWD_WINDOW + 1];
  strlcpy(name, ssid, sizeof(name));
  strlcpy(pass, passwd, sizeof(pass));
  const bool saved = wifi_save_ap(name, pass);
  if (saved) ESPWMAP.add(name, pass);
  memset(pass, 0, sizeof(pass));
  if (!saved) {
    upd_display_info_flash("WiFi AP save failed");
    return false;
  }
  return wifi_queue_selected(name);
}

void wifi_select_service(bool ssid_focused) {
  wifi_ssid_focused = ssid_focused;
  if (!ssid_focused && wifi_pick_active) wifi_select_cancel();
  if (!wifi_enable) return;
  if (wifi_manual_attempt) {
    if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == wifi_target) {
      wifi_manual_attempt = false;
      wifi_pick_memdiag("connected",0);
    } else if ((uint32_t)(millis() - wifi_manual_started) >= 15000) {
      wifi_manual_attempt = false;
      upd_display_info_flash("Preferred AP failed\nTrying other APs");
    }
  }
  if (!wifi_pick_pending && !wifi_scan_owned && !wifi_force_pending) return;
  int n = WiFi.scanComplete();
  if (wifi_pick_pending) {
    if (n == WIFI_SCAN_RUNNING) wifi_scan_owned = true;
    else if (n >= 0) {
      wifi_pick_memdiag("scan complete",n);
      wifi_collect_picks(n);
      WiFi.scanDelete(); wifi_scan_owned = false; wifi_pick_pending = false;
      wifi_pick_memdiag("scan released",n);
      if (wifi_pick_count) {
        wifi_pick_index = wifi_pick_direction > 0 ? 0 : wifi_pick_count - 1;
        wifi_show_pick();
      } else {
        wifi_pick_active = false;
        upd_display_info_flash("No WiFi AP found\nEnter SSID manually");
      }
    } else if (!ESPWMAP.connecting() && (int32_t)(millis() - wifi_scan_retry_at) >= 0) {
      wifi_scan_retry_at = millis() + 1000;
      wifi_pick_memdiag("scan start",0);
      n = WiFi.scanNetworks(true);
      wifi_scan_owned = n == WIFI_SCAN_RUNNING || n >= 0;
    }
    if (wifi_pick_pending && (uint32_t)(millis() - wifi_pick_started) >= 30000) {
      wifi_select_cancel();
      upd_display_info_flash("WiFi scan timeout");
    }
  }
  if (wifi_scan_owned && !wifi_pick_pending && WiFi.scanComplete() != WIFI_SCAN_RUNNING) {
    WiFi.scanDelete(); wifi_scan_owned = false;
  }
  if (wifi_force_pending && WiFi.scanComplete() != WIFI_SCAN_RUNNING) {
    WiFi.scanDelete(); wifi_scan_owned = false;
    if (!wifi_force_disconnect_started) {
      wifi_force_disconnect_started = true;
      wifi_disconnect_started = millis();
      wifi_reset_link_services();
      WiFi.disconnect(false);
      return; // wait for disconnect event before WiFi.begin
    }
    if ((uint32_t)(millis() - wifi_disconnect_started) < 100) return;
    if (WiFi.status() == WL_CONNECTED) {
      if ((uint32_t)(millis() - wifi_disconnect_started) >= 3000) {
        wifi_force_pending = wifi_force_disconnect_started = false;
        upd_display_info_flash("WiFi disconnect\ntimeout");
      }
      return;
    }
    wifi_force_pending = wifi_force_disconnect_started = false;
    wifi_manual_attempt = ESPWMAP.connectSelected(wifi_target);
    wifi_manual_started = millis();
  }
}

void print_wifiinfo() {
  plogw->ostream->print(WiFi.localIP().toString());
  plogw->ostream->print(" ");
  plogw->ostream->print(WiFi.SSID());
  plogw->ostream->print(" ");
  plogw->ostream->println(WiFi.RSSI());
}

void localip_to_string(char *buf)
{
  WiFi.localIP().toString().toCharArray(buf, 16);
}


static volatile bool ntp_sync_event_pending = false;

void time_sync_notification_cb(struct timeval *tv)
{
  (void)tv;
  // Keep the lwIP/SNTP callback minimal.  LCD/log work is done later from
  // service_network_background() in the normal application context.
  ntp_sync_event_pending = true;
}


void init_network() {
  plogw->ostream->println("init_network()");
  sprintf(dp->lcdbuf, "init_network()\nPlease Wait");
  upd_display_info_flash(dp->lcdbuf);
  
  memtrace_event("network before multiwifi");
  init_multiwifi() ;
  memtrace_event("network after multiwifi");
  //  WiFi.begin(ssid, password);
  memtrace_event("network before wifi check");
  check_wifi();
  memtrace_event("network after wifi check");
  // mDNS is intentionally deferred until Wi-Fi has actually associated and
  // obtained an address.  check_wifi()/service_network_background() starts it.
  console->println("mDNS: deferred until WiFi link is connected");

  // older 
  //  timeClient.begin();
  //  plogw->ostream->println("timeclient started");
  // now uses system sntp

  // NTP is started by service_network_background() only after the local
  // Wi-Fi link has remained stable for 30 seconds.  The production path uses
  // the ESP-IDF/lwIP SNTP implementation directly.
  memtrace_event("network ntp deferred");
  
  
  memtrace_event("before init_cluster_info");
  init_cluster_info();
  memtrace_event("after init_cluster_info");
  plogw->ostream->println("inited cluster info");
  
  memtrace_event("before init_zserver_info");
  init_zserver_info();
  memtrace_event("after init_zserver_info");
  plogw->ostream->println("inited zserver info");
  
  //  for (int i = 0; i < MAX_SRV_CLIENTS; i++) serverClients_status[i] = 0;
  
  memtrace_event("before init_tcpserver");
  init_tcpserver();
  memtrace_event("after init_tcpserver");
  sprintf(dp->lcdbuf, "init_network()\nFinished");
  upd_display_info_flash(dp->lcdbuf);
  
  print_wifiinfo();
  plogw->ostream->println("tcp server start ");
  plogw->ostream->println("init_network() end");


  //  ftpSrv.begin("esp32","esp32");    //username, password for ftp.  set ports in ESP32FtpServer.h  (default 21, 50009 for PASV)
  //  plogw->ostream->println("ftp server start");
  
  
}

void ftp_service_loop()
{
  //  ftpSrv.handleFTP();        //make sure in loop you call handleFTP()!!   
  
}


namespace {
// Local-link age and external-service staging.  Internet reachability is not
// used to decide whether Wi-Fi itself is connected.
uint32_t wifi_link_connected_since_ms = 0;

// mDNS must be started only after STA has an address.  At boot ESPWMAP may
// still be connecting, so init_network() cannot safely start mDNS once and
// forget it.  Keep explicit state and restart it after every Wi-Fi reconnect.
bool mdns_started = false;
uint32_t mdns_next_retry_ms = 0;
constexpr uint32_t MDNS_RETRY_MS = 5000;

void stop_mdns_service() {
  if (!mdns_started) return;
  MDNS.end();
  mdns_started = false;
  mdns_next_retry_ms = 0;
  console->println("mDNS: stopped");
}

void ensure_mdns_service() {
  if (!wifi_enable || WiFi.status() != WL_CONNECTED || wifi_status == 0) return;
  if (mdns_started) return;

  const uint32_t now = millis();
  if (mdns_next_retry_ms != 0 && (int32_t)(now - mdns_next_retry_ms) < 0) return;
  mdns_next_retry_ms = now + MDNS_RETRY_MS;

  const char *host = plogw->hostname + 2;
  console->printf("mDNS: starting %s.local ip=%s\n",
                  host, WiFi.localIP().toString().c_str());
  if (!MDNS.begin(host)) {
    console->println("mDNS: begin failed; retry scheduled");
    return;
  }
  MDNS.addService("http", "tcp", 80);
  mdns_started = true;
  mdns_next_retry_ms = 0;
  console->printf("mDNS: ready http://%s.local/\n", host);
}

// ESP-IDF/lwIP SNTP is run as a short one-shot attempt.  On success DVPlogger
// stops SNTP and schedules the next refresh for 30 minutes later.  On failure
// it stops SNTP and backs off for five minutes, avoiding background DNS/UDP
// retry traffic when Internet access is unavailable.
constexpr uint32_t NTP_START_DELAY_MS = 30000;
constexpr const char *NTP_SERVER_HOST = "pool.ntp.org";
constexpr uint32_t NTP_SYNC_TIMEOUT_MS = 20000;
constexpr uint32_t NTP_NORMAL_INTERVAL_MS = 1800UL * 1000UL;
constexpr uint32_t NTP_RETRY_BACKOFF_MS = 300UL * 1000UL;
constexpr uint32_t NTP_STATUS_INTERVAL_MS = 1000;

bool ntp_client_started = false;
bool ntp_synced_state = false;
uint32_t ntp_client_started_ms = 0;
uint32_t ntp_next_attempt_ms = 0;
uint32_t ntp_last_status_ms = 0;

// Wi-Fi timing diagnostics use the common performance/timing verbose bit.
constexpr uint32_t ESPWMAP_SLOW_US = 10000;
constexpr uint32_t ESPWMAP_SUMMARY_MS = 30000;

void flush_espwmap_memdiag() {
  ESPWMAPDiagEvent e;
  static uint32_t last_dropped = 0;
  while (ESPWMAP.popDiag(&e)) {
    console->printf("[ESPWMAP-MEM] %-20s internal=%lu largest=%lu min=%lu\n",
                    e.phase ? e.phase : "?",
                    (unsigned long)e.free8,
                    (unsigned long)e.largest8,
                    (unsigned long)e.min8);
  }
  const uint32_t dropped = ESPWMAP.diagDropped();
  if (dropped != last_dropped) {
    console->printf("[ESPWMAP-MEM] event ring dropped=%lu (+%lu)\n",
                    (unsigned long)dropped,
                    (unsigned long)(dropped - last_dropped));
    last_dropped = dropped;
  }
}

wl_status_t timed_espwmap_handle(const char *phase) {
  static uint32_t max_us = 0;
  static uint32_t calls = 0;
  static uint32_t slow_calls = 0;
  static uint32_t last_summary_ms = 0;

  const wl_status_t before = WiFi.status();
  const uint32_t started_us = micros();
  const wl_status_t handled = ESPWMAP.handle();
  const uint32_t elapsed_us = micros() - started_us;
  flush_espwmap_memdiag();
  const wl_status_t after = WiFi.status();

  calls++;
  if (elapsed_us > max_us) max_us = elapsed_us;
  if (elapsed_us >= ESPWMAP_SLOW_US) slow_calls++;

  // A slow call is always reported because it can directly explain an
  // input/display stall.  Verbose mode additionally reports state changes
  // and a periodic summary, while avoiding one log line per normal call.
  const bool state_changed = before != after || handled != after;
  if (elapsed_us >= ESPWMAP_SLOW_US ||
      ((verbose & VERBOSE_PERF) && state_changed)) {
    const int rssi = (after == WL_CONNECTED) ? WiFi.RSSI() : 0;
    snprintf(buf, 128,
             "ESPWMAP timing phase=%s dt=%luus max=%luus calls=%lu slow=%lu "
             "before=%d handled=%d after=%d wifi_status=%d count=%d rssi=%d",
             phase,
             (unsigned long)elapsed_us,
             (unsigned long)max_us,
             (unsigned long)calls,
             (unsigned long)slow_calls,
             (int)before, (int)handled, (int)after,
             wifi_status, wifi_count, rssi);
    console->println(buf);
  }

  const uint32_t now_ms = millis();
  if ((verbose & VERBOSE_PERF) &&
      now_ms - last_summary_ms >= ESPWMAP_SUMMARY_MS) {
    last_summary_ms = now_ms;
    snprintf(buf, 128,
             "ESPWMAP summary calls=%lu slow=%lu max=%luus status=%d "
             "wifi_status=%d count=%d rssi=%d",
             (unsigned long)calls,
             (unsigned long)slow_calls,
             (unsigned long)max_us,
             (int)after, wifi_status, wifi_count,
             after == WL_CONNECTED ? WiFi.RSSI() : 0);
    console->println(buf);
  }

  return handled;
}

void stop_ntp_service() {
  if (esp_sntp_enabled()) esp_sntp_stop();
  ntp_client_started = false;
  ntp_client_started_ms = 0;
  ntp_last_status_ms = 0;
  ntp_sync_event_pending = false;
}

void start_ntp_service() {
  stop_ntp_service();

  esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
  esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
  esp_sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
  esp_sntp_set_time_sync_notification_cb(time_sync_notification_cb);
  esp_sntp_setservername(0, NTP_SERVER_HOST);

  ntp_client_started = true;
  ntp_client_started_ms = millis();
  ntp_last_status_ms = 0;
  ntp_next_attempt_ms = 0;

  console->printf("NTP: starting ESP-IDF SNTP server=%s timeout=%lu ms\n",
                  NTP_SERVER_HOST, (unsigned long)NTP_SYNC_TIMEOUT_MS);
  esp_sntp_init();
}

void service_ntp_attempt() {
  if (!ntp_client_started) return;

  const uint32_t now = millis();
  const uint32_t age_ms = now - ntp_client_started_ms;
  const sntp_sync_status_t status = esp_sntp_get_sync_status();
  const uint8_t reach = sntp_getreachability(0);

  if ((verbose & VERBOSE_PERF) &&
      (ntp_last_status_ms == 0 ||
       (uint32_t)(now - ntp_last_status_ms) >= NTP_STATUS_INTERVAL_MS)) {
    ntp_last_status_ms = now;
    console->printf(
        "NTP: waiting age=%lu ms status=%d reach=0x%02x enabled=%d\n",
        (unsigned long)age_ms, (int)status, (unsigned)reach,
        esp_sntp_enabled() ? 1 : 0);
  }

  // Prefer the callback flag so a short-lived COMPLETED status cannot be
  // missed.  Keep the status test as a harmless fallback.
  if (ntp_sync_event_pending || status == SNTP_SYNC_STATUS_COMPLETED) {
    const bool was_synced = ntp_synced_state;
    ntp_sync_event_pending = false;
    console->printf("NTP: synchronized after %lu ms reach=0x%02x\n",
                    (unsigned long)age_ms, (unsigned)reach);
    stop_ntp_service();
    ntp_synced_state = true;
    ntp_next_attempt_ms = millis() + NTP_NORMAL_INTERVAL_MS;

    if (!was_synced) {
      snprintf(dp->lcdbuf, sizeof(dp->lcdbuf), "NTP\nSynchronized");
      upd_display_info_flash(dp->lcdbuf);
    }
    return;
  }

  if (age_ms >= NTP_SYNC_TIMEOUT_MS) {
    const bool was_synced = ntp_synced_state;
    console->printf(
        "NTP: sync timeout after %lu ms status=%d reach=0x%02x; "
        "retry in 300 s\n",
        (unsigned long)age_ms, (int)status, (unsigned)reach);
    stop_ntp_service();
    ntp_synced_state = false;
    ntp_next_attempt_ms = millis() + NTP_RETRY_BACKOFF_MS;

    // Initial inability to reach NTP is quiet.  Only a real
    // SYNCHRONIZED -> UNSYNCHRONIZED transition interrupts the LCD.
    if (was_synced)
      network_display_error("NETWORK ERROR\nNTP lost\nRetry in 5 min");
  }
}
}  // namespace

void network_display_error(const char *message) {
  if (message == nullptr || *message == '\0') return;

  // Async network callbacks may report the same transition more than once.
  // Suppress only identical messages in a short interval; different failures
  // are still shown immediately.  upd_display_info_flash() safely queues the
  // request when called outside the main loop.
  static char last_message[96] = {0};
  static uint32_t last_message_ms = 0;
  const uint32_t now = millis();
  if (strncmp(last_message, message, sizeof(last_message) - 1) == 0 &&
      (uint32_t)(now - last_message_ms) < 3000) {
    return;
  }

  strncpy(last_message, message, sizeof(last_message) - 1);
  last_message[sizeof(last_message) - 1] = '\0';
  last_message_ms = now;
  upd_display_info_flash(last_message);
}

static void wifi_reset_link_services() {
  wifi_status = 0;
  wifi_link_connected_since_ms = 0;
  stop_mdns_service();
  stop_ntp_service();
  ntp_next_attempt_ms = 0;
  ntp_synced_state = false;
  cluster.stat = 0;
}

int check_wifi() {
  // Keep a valid local Wi-Fi link even when the tethering phone has no
  // Internet route.  ESPWMAP.handle() may scan/reselect APs, so calling it
  // while already associated can tear down a perfectly usable local link.
  static uint32_t next_connect_attempt_ms = 0;
  static wl_status_t last_reported_status = WL_NO_SHIELD;
  constexpr uint32_t WIFI_CONNECT_RETRY_MS = 5000;

  if (!wifi_enable) {
    wifi_status = 0;
    return 0;
  }

  if (wifi_force_disconnect_started) return 0;
  const wl_status_t current = WiFi.status();

  if (current == WL_CONNECTED) {
    ESPWMAP.connected();
    const bool newly_connected = (wifi_status == 0);
    wifi_count = 0;
    wifi_status = 1;
    next_connect_attempt_ms = 0;

    if (newly_connected) {
      wifi_link_connected_since_ms = millis();
      ntp_next_attempt_ms = 0;
      if (!wifi_ssid_focused && !wifi_pick_active && !wifi_force_pending && !plogw->wifi_ssid[2]) wifi_set_edit_ssid(WiFi.SSID().c_str());
      snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
               "WiFi Connected\n%.32s\n%s\n%ddBm",
               WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
      upd_display_info_flash(dp->lcdbuf);
      memtrace_event("wifi connected");
      console->printf("WIFI: link connected ssid=%s ip=%s rssi=%d; Internet not required\n",
                      WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
      ensure_mdns_service();
    }
    return 1;
  }

  // The station link is really down.  Do not treat DNS, NTP, cluster, or
  // zserver failures as Wi-Fi failures; only WiFi.status() controls this path.
  const bool link_was_up = (wifi_status == 1 || wifi_link_connected_since_ms != 0);
  wifi_status = 0;
  wifi_link_connected_since_ms = 0;
  if (mdns_started) stop_mdns_service();
  if (link_was_up) {
    memtrace_event("wifi link lost");
    snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
             "NETWORK ERROR\nWiFi link lost\nReconnecting...");
    network_display_error(dp->lcdbuf);
  }
  if (ntp_client_started || esp_sntp_enabled()) {
    stop_ntp_service();
    ntp_next_attempt_ms = 0;
    ntp_synced_state = false;
    console->println("NTP: stopped because local Wi-Fi link is down");
  }

  if (wifi_pick_pending || wifi_scan_owned || wifi_force_pending) return 0;
  const uint32_t now = millis();
  if ((int32_t)(now - next_connect_attempt_ms) < 0) return 0;
  next_connect_attempt_ms = now + WIFI_CONNECT_RETRY_MS;

  memtrace_event("wifi retry before");
  const wl_status_t status = timed_espwmap_handle("connect");
  memtrace_event("wifi retry after");
  if (status == WL_CONNECTED || WiFi.status() == WL_CONNECTED) {
    ESPWMAP.connected();
    wifi_count = 0;
    wifi_status = 1;
    wifi_link_connected_since_ms = millis();
    if (!wifi_ssid_focused && !wifi_pick_active && !plogw->wifi_ssid[2]) wifi_set_edit_ssid(WiFi.SSID().c_str());
    next_connect_attempt_ms = 0;
    ntp_next_attempt_ms = 0;
    snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
             "WiFi Connected\n%.32s\n%s\n%ddBm",
             WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
    upd_display_info_flash(dp->lcdbuf);
    memtrace_event("wifi connected");
    ensure_mdns_service();
    return 1;
  }

  // Report only on state change or every fifth retry.  Repeated OLED updates
  // and logs made an Internet outage look like a system-wide failure.
  if (status != last_reported_status || (wifi_count % 5) == 0) {
    console->printf("WIFI: link retry count=%d status=%d mode=%d; local AP not connected\n",
                    wifi_count, (int)status, (int)WiFi.getMode());
    last_reported_status = status;
  }
  wifi_count++;

  // Do not disable Wi-Fi after a fixed number of failures.  A tethering AP may
  // return later, and local Web access should recover automatically.
  return 0;
}



bool network_external_service_ready(uint32_t delay_ms) {
  if (!wifi_enable || WiFi.status() != WL_CONNECTED || wifi_status == 0)
    return false;
  if (wifi_link_connected_since_ms == 0) return false;
  return (uint32_t)(millis() - wifi_link_connected_since_ms) >= delay_ms;
}

void service_network_background() {
  // mDNS is a local-link service and should become available as soon as the
  // station has an address; it must not wait for the 30 s NTP staging delay.
  ensure_mdns_service();

  if (!network_external_service_ready(NTP_START_DELAY_MS)) return;

  const uint32_t now = millis();

  if (ntp_client_started) {
    service_ntp_attempt();
    return;
  }

  if (ntp_next_attempt_ms != 0 &&
      (int32_t)(now - ntp_next_attempt_ms) < 0) {
    return;
  }

  start_ntp_service();
}

bool network_ntp_started() { return ntp_client_started; }
bool network_ntp_synced() { return ntp_synced_state; }

void set_wifi_enabled(int enabled) {
  wifi_count = 0;
  wifi_status = 0;
  cluster.stat = 0;

  if (!enabled) {
    wifi_enable = 0;
    wifi_select_finish_edit();
    wifi_force_pending = wifi_force_disconnect_started = wifi_manual_attempt = wifi_scan_owned = false;
    wifi_link_connected_since_ms = 0;
    if (mdns_started) stop_mdns_service();
    if (ntp_client_started || esp_sntp_enabled()) {
      stop_ntp_service();
    }
    ntp_next_attempt_ms = 0;
    ntp_synced_state = false;
    console->println("WIFI: disabling station and disconnecting");
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    WiFi.scanDelete();
    return;
  }

  wifi_enable = 1;
  console->println("WIFI: enabling station and restarting ESPWMAP");

  // WIFI_OFF cannot be recovered by ESPWMAP.handle() alone.  Restore STA
  // mode and restart the multi-AP manager before attempting a connection.
  WiFi.mode(WIFI_STA);
  delay(100);
  ESPWMAP.begin();

  int result = check_wifi();
  snprintf(buf, 128, "WIFI: reconnect attempt result=%d status=%d mode=%d",
           result, (int)WiFi.status(), (int)WiFi.getMode());
  console->println(buf);
}

/// AsyncTCP comm related routines
int println_tcpserver(void *arg,const char *s)
{
  AsyncClient *client = reinterpret_cast<AsyncClient *>(arg);
  // send s 
  if (client->space() > strlen(s)+2 && client->canSend())    {
    client->add(s, strlen(s));
    client->add("\r\n", 2);    
    client->send();
    return 1;
  } else {
    return 0;
  }
}
