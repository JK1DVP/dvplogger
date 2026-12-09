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
// SPDX-FileCopyrightText: 2025 2021-2025 Eiichiro Araki
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include <Arduino.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "web_server.h"
#include "ble_control.h"
#include "decl.h"
#include "cluster.h"
#include "zserver.h"
#include "network.h"
#include "SD.h"
#include "variables.h"
#include "qso.h"
//#include <SPIFFS.h>
#include <math.h>
#include <maidenhead.h>
#include "settings.h"
#include "misc.h"
#include "cat.h"
#include <map>  // std::mapを使用するためにインクルード
#include "so2r.h"
#include "log.h"
#include "contest.h"
#include "user_contest_md.h"
#include "timekeep.h"
#include "esp_heap_caps.h"
#include "bandmap.h"
#include "dupechk.h"
#include "callhist.h"
#include "antenna.h"
#include "satellite.h"
#include "ui.h"
#include "network_arena.h"
#include "Plan13.h"
#include "multi_process.h"
#include "iambic_keyer.h"
#include "cw_keying.h"
#include <algorithm>
#include <memory>


#ifndef BANDMAP_TRACE
#define BANDMAP_TRACE 0
#endif
#include <stdarg.h>
#include <stdio.h>

// ui.cpp currently does not expose this display helper in ui.h.
// Declare it here so the Web WPM command can reuse the LCD speed display.
void show_cw_spd();

namespace {
constexpr size_t WEB_LOG_LINE_SIZE = 192;
constexpr uint8_t WEB_LOG_QUEUE_LEN = 4;

struct WebLogLine {
  char text[WEB_LOG_LINE_SIZE];
};

static WebLogLine web_log_queue[WEB_LOG_QUEUE_LEN];
static volatile uint8_t web_log_head = 0;
static volatile uint8_t web_log_tail = 0;
static volatile uint32_t web_log_dropped = 0;
static portMUX_TYPE web_log_mux = portMUX_INITIALIZER_UNLOCKED;

static void enqueue_web_log_line(const char *text) {
  if (!text) return;
  portENTER_CRITICAL(&web_log_mux);
  uint8_t next = (uint8_t)((web_log_head + 1) % WEB_LOG_QUEUE_LEN);
  if (next == web_log_tail) {
    ++web_log_dropped;
    portEXIT_CRITICAL(&web_log_mux);
    return;
  }
  strlcpy(web_log_queue[web_log_head].text, text, WEB_LOG_LINE_SIZE);
  web_log_head = next;
  portEXIT_CRITICAL(&web_log_mux);
}

class DeferredWebLogPrint : public Print {
public:
  size_t write(uint8_t c) override {
    portENTER_CRITICAL(&mux_);
    if (c == '\r') {
      portEXIT_CRITICAL(&mux_);
      return 1;
    }
    if (c == '\n' || len_ >= sizeof(line_) - 1) {
      line_[len_] = '\0';
      if (len_ > 0) enqueue_web_log_line(line_);
      len_ = 0;
      if (c != '\n') line_[len_++] = (char)c;
    } else {
      line_[len_++] = (char)c;
    }
    portEXIT_CRITICAL(&mux_);
    return 1;
  }

  size_t write(const uint8_t *buffer, size_t size) override {
    if (!buffer) return 0;
    for (size_t i = 0; i < size; ++i) write(buffer[i]);
    return size;
  }

private:
  char line_[WEB_LOG_LINE_SIZE];
  size_t len_ = 0;
  portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
};

static DeferredWebLogPrint webLog;

static String normalize_op_value(int index, const String &source) {
  String out;
  out.reserve(source.length());
  for (size_t i = 0; i < source.length(); ++i) {
    unsigned char uc = (unsigned char)source[i];
    char c = (char)uc;
    if (index == 0 || index == 1 || index == 4 || index == 5 ||
        index == 10 || index == 11 || index == 12) {
      if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    }
    bool accept = false;
    switch (index) {
      case 0: case 1:
        accept = ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '.' || c == '-');
        break;
      case 4:
        // Sent Exch is a CW macro source.  Preserve characters such as '$'
        // exactly as entered; expansion is performed only when transmitting.
        accept = (uc >= 0x21 && uc <= 0x7e);
        break;
      case 2: case 3:
        accept = (c >= '0' && c <= '9');
        break;
      case 5: case 10: case 11: case 12:
        accept = (uc >= 0x21 && uc <= 0x7e);  // printable ASCII except space
        break;
      case 13:
        accept = (uc >= 0x21 && uc <= 0x7e);  // contest name: keep case, omit spaces
        break;
      default:
        accept = (uc >= 0x20 && uc <= 0x7e);
        break;
    }
    if (accept) out += c;
  }
  return out;
}

static void normalize_op_cstr(int index, char *dst, size_t dst_size, const String &source) {
  String value = normalize_op_value(index, source);
  strlcpy(dst, value.c_str(), dst_size);
}

enum WebUiCommandType : uint8_t {
  WEB_UI_KEY=1,
  WEB_UI_CONTROL,
  WEB_UI_ENTER,
  WEB_UI_SET,
  WEB_UI_CW_SEND,
  WEB_UI_WPM_SET,
  WEB_UI_RADIO_MODE,
  WEB_UI_TONE_CW,
  WEB_UI_CQSP_TOGGLE,
  WEB_UI_FREQ_STEP,
  WEB_UI_PRECHECK
};
struct WebUiCommand {
  uint8_t type;
  int16_t value;
  int8_t index;
  int8_t radio_index;  // focused radio captured when the Web command was queued
  char name[12];
  // input0 is also used for Sent Exch, which is longer than recv_exch.
  char input0[100];
  char input1[LEN_DUAL_EXCH_WINDOW + 1];
};
static QueueHandle_t s_web_ui_queue = nullptr;
struct OpPrecheck {
  char call[LEN_CALLSIGN + 1];
  char exch[LEN_EXCH + 1];
  int8_t radio;
  uint32_t generation;
  uint8_t state; // 0 idle, 1 queued, 2 waiting, 3 ready, 4 unavailable
  bool dupe;
  int8_t multi;
  uint32_t queued_at;
};
static OpPrecheck s_op_check{};
static portMUX_TYPE s_op_check_mux = portMUX_INITIALIZER_UNLOCKED;


static bool enqueue_web_ui(const WebUiCommand &cmd) {
  if (!s_web_ui_queue) s_web_ui_queue = xQueueCreate(8, sizeof(WebUiCommand));
  return s_web_ui_queue && xQueueSend(s_web_ui_queue, &cmd, 0) == pdTRUE;
}
}

// Called only from the main loop by the Bandmap DUPE service.
bool web_op_precheck_busy() {
  return s_op_check.state == 1 || s_op_check.state == 2;
}

namespace { static void web_trace_poll(); }

void process_web_ui_queue() {
  web_trace_poll();
  if (s_op_check.state == 2) {
    bool confirmed = false, is_dupe = false;
    if (dupechk_background_exact_poll(&confirmed, &is_dupe)) {
      OpPrecheck snapshot;
      portENTER_CRITICAL(&s_op_check_mux);
      snapshot = s_op_check;
      portEXIT_CRITICAL(&s_op_check_mux);
      int8_t multi = -1;
      if (confirmed && snapshot.exch[0] &&
          snapshot.radio >= 0 && snapshot.radio < N_RADIO) {
        struct radio *r = &radio_list[snapshot.radio];
        if (r->bandid > 0 && r->bandid <= N_BAND) {
          char exchange[LEN_EXCH + 1];
          strlcpy(exchange, snapshot.exch, sizeof(exchange));
          int idx = multi_check_qso(exchange, snapshot.call, r->bandid, r->modetype);
          if (idx >= 0 && multi_list.multi[r->bandid - 1] &&
              idx < (plogw->contest_id == ARRL10M_ID ? 2 * ARRL10M_STRIDE : multi_list.n_multi[r->bandid - 1]))
            multi = multi_worked_get(&multi_list, r->bandid - 1, idx) ? 0 : 1;
        }
      }
      portENTER_CRITICAL(&s_op_check_mux);
      if (s_op_check.generation == snapshot.generation) {
        s_op_check.dupe = is_dupe;
        s_op_check.multi = multi;
        s_op_check.state = confirmed ? 3 : 4;
      }
      portEXIT_CRITICAL(&s_op_check_mux);
    }
  }
  if (!s_web_ui_queue) return;
  WebUiCommand cmd;
  int budget=8;
  while (budget-- > 0 && xQueueReceive(s_web_ui_queue, &cmd, 0) == pdTRUE) {
    struct radio *radio = so2r.radio_selected();
    if (cmd.type == WEB_UI_KEY) {
      if (cmd.value >= 112 && cmd.value <= 116) {
        so2r.cancel_msg_tx();
        so2r.set_msg_tx_to_focused();
        so2r.set_rx_in_sending_msg();
        function_keys(cmd.value - 54, 0);
      } else if (cmd.value == 27) {
        so2r.cancel_msg_tx();
        switch (so2r.radio_mode) {
          case SO2R::RADIO_MODE_SO2R: so2r.sequence_mode(SO2R::SO2R_CQSandP); break;
          case SO2R::RADIO_MODE_SO1R:
          case SO2R::RADIO_MODE_SAT: so2r.sequence_mode(SO2R::Manual); break;
        }
        so2r.sequence_stat(SO2R::Default);
      }
    } else if (cmd.type == WEB_UI_CONTROL) {
      if (!strcmp(cmd.name,"Radio")) {
        so2r.change_focused_radio(cmd.value);
      } else if (!strcmp(cmd.name,"Mode")) {
        radio=so2r.radio_selected();
        int mt=modetype_string(cmd.input0);
        int filt=radio->filtbank[radio->bandid][radio->cq[mt]][mt];
        if (!filt) filt=default_filt(cmd.input0);
        set_mode(cmd.input0,filt,radio);
        send_mode_set_civ(cmd.input0,filt);
        upd_display();
      } else if (!strcmp(cmd.name,"Band")) {
        radio=so2r.radio_selected();
        if (cmd.value>=1 && cmd.value<N_BAND && (((1<<(cmd.value-1)) & radio->band_mask)==0))
          band_change_from(cmd.value, radio, "WEB");
      }
    } else if (cmd.type == WEB_UI_ENTER) {
      // Keep the radio selected on /op when Enter was pressed.  The queue is
      // processed later in the main loop, so relying on the then-current
      // focus can apply the command to a different radio.
      if (cmd.radio_index >= 0 && cmd.radio_index < N_RADIO &&
          cmd.radio_index != so2r.focused_radio()) {
        so2r.change_focused_radio(cmd.radio_index);
      }
      radio = so2r.radio_selected();

      // Populate the same edit buffers used by the LCD/keyboard UI, then run
      // the common Enter interpreter.  This preserves command, frequency and
      // mode parsing (for example, "7030" sets 7030 kHz).  When the Call
      // field is not a recognised command, process_enter() continues through
      // the normal ESM behavior.
      set_callsign_and_request_dupe(radio, cmd.input0, true);
      strlcpy(radio->recv_exch + 2, cmd.input1, LEN_DUAL_EXCH_WINDOW + 1);
      radio->ptr_curr = (cmd.index == 1) ? 1 : 0;
      // value=1 is the /op "Log (No TX)" action: commit the QSO using
      // the normal Enter path, but suppress ESM exchange/TU transmission.
      process_enter(cmd.value ? 1 : 0);
    } else if (cmd.type == WEB_UI_CW_SEND) {
      if (cmd.radio_index < 0 || cmd.radio_index >= N_RADIO) continue;

      // The browser supplies the /op-selected radio explicitly.  Do not move
      // focused_radio here: in SO2R the RX/focus may legitimately move during
      // transmission, while msg_tx_radio/tx must remain fixed.
      radio = &radio_list[cmd.radio_index];

      const bool send_as_cw =
          (radio->modetype == LOG_MODETYPE_CW) || radio->f_tone_keying;
      const bool send_as_voice = (radio->modetype == LOG_MODETYPE_PH);

      if (!send_as_cw && !send_as_voice) {
        upd_display_info_flash("CW/Voice unavailable\nfor this mode");
        continue;
      }
      if (send_as_voice && plogw->voice_memory_enable < 3) {
        upd_display_info_flash("Voice text requires\nVoiceMemory=3");
        continue;
      }

      so2r.cancel_msg_tx();
      so2r.set_msg_tx_to_radio(cmd.radio_index);
      so2r.set_tx_to_msg_tx();
      so2r.set_rx_in_sending_msg();

      if (send_as_cw) {
        // Feed the normal CW buffer so case, punctuation and $ macros are
        // handled exactly like LCD/function-key CW messages.
        append_cwbuf_string(cmd.input0);
        append_cwbuf('$');
      } else {
        // PHONE arbitrary text uses the existing SUBCPU voice-synthesis macro
        // path.  Its pronunciation normalization is intentionally voice-only.
        so2r.play_string_macro(cmd.input0);
      }
      so2r.sequence_stat(SO2R::Sending_Msg);
    } else if (cmd.type == WEB_UI_WPM_SET) {
      cw_spd = cmd.value;
      clamp_cw_speed();
      loadWPM(cw_spd);
      save_settings("");
      show_cw_spd();
    } else if (cmd.type == WEB_UI_FREQ_STEP) {
      if (cmd.radio_index < 0 || cmd.radio_index >= N_RADIO) continue;
      radio = &radio_list[cmd.radio_index];
      if (!radio->enabled || !radio->rig_spec || radio->ptt_stat != 0 ||
          so2r.sequence_stat() != SO2R::Default) continue;
      const int32_t unit_step = (cmd.value == -1 || cmd.value == 1)
          ? (100 / FREQ_UNIT) : freq_width_mode(radio->opmode);
      if (unit_step <= 0) continue;
      const int64_t target = (int64_t)radio->freq +
          (cmd.value < 0 ? -unit_step : unit_step);
      if (target <= 0 || target > UINT32_MAX) continue;
      if (freq2bandid((unsigned int)target) != radio->bandid) continue;
      set_frequency_rig_radio((unsigned int)target, radio);
      request_display_update_on_demand();
      request_bandmap_update_on_demand();
    } else if (cmd.type == WEB_UI_PRECHECK) {
      OpPrecheck snapshot;
      portENTER_CRITICAL(&s_op_check_mux);
      snapshot = s_op_check;
      portEXIT_CRITICAL(&s_op_check_mux);
      if (snapshot.state != 1 || snapshot.radio != cmd.radio_index ||
          snapshot.radio < 0 || snapshot.radio >= N_RADIO) continue;
      radio = &radio_list[snapshot.radio];
      // MAIN-local DUPE DB (HW3 AUTO or explicit MAIN) must be queried
      // locally.  The background exact API is SUBCPU-only.
      if (dupechk && dupechk->dupechk_at == 0) {
        bool valid = radio->enabled && radio->bandid > 0;
        bool is_dupe = false;
        if (valid) {
          is_dupe = dupe_check_nocallhist(
              snapshot.call, bandmode_param(radio->bandid, radio->modetype),
              plogw->mask);
        }
        int8_t multi = -1;
        if (valid && snapshot.exch[0] && radio->bandid <= N_BAND) {
          char exchange[LEN_EXCH + 1];
          strlcpy(exchange, snapshot.exch, sizeof(exchange));
          int idx = multi_check_qso(exchange, snapshot.call, radio->bandid, radio->modetype);
          if (idx >= 0 && multi_list.multi[radio->bandid - 1] &&
              idx < (plogw->contest_id == ARRL10M_ID ? 2 * ARRL10M_STRIDE : multi_list.n_multi[radio->bandid - 1]))
            multi = multi_worked_get(&multi_list, radio->bandid - 1, idx) ? 0 : 1;
        }
        portENTER_CRITICAL(&s_op_check_mux);
        if (s_op_check.generation == snapshot.generation) {
          s_op_check.dupe = is_dupe;
          s_op_check.multi = multi;
          s_op_check.state = valid ? 3 : 4;
        }
        portEXIT_CRITICAL(&s_op_check_mux);
        continue;
      }
      // SUBCPU mode: a Bandmap query may own the remote slot.
      bandmap_dupe_yield_to_op();
      bool started = radio->enabled && radio->bandid > 0 &&
          dupechk_background_exact_start(
              snapshot.call, bandmode_param(radio->bandid, radio->modetype),
              plogw->mask);
      portENTER_CRITICAL(&s_op_check_mux);
      if (s_op_check.generation == snapshot.generation) {
        // A busy slot/backoff is transient, not an unavailable result.
        s_op_check.state = started ? 2 :
            ((uint32_t)(millis() - snapshot.queued_at) > 4500U ? 4 : 1);
      }
      portEXIT_CRITICAL(&s_op_check_mux);
      if (!started && s_op_check.state == 1) {
        // Retry in a later main-loop iteration, not a tight loop.
        enqueue_web_ui(cmd);
      }
    } else if (cmd.type == WEB_UI_CQSP_TOGGLE) {
      if (cmd.radio_index < 0 || cmd.radio_index >= N_RADIO) continue;
      radio = &radio_list[cmd.radio_index];

      // Match the normal Alt-Q CQ/S&P transition: preserve the current
      // frequency/mode/filter bank, switch the operating state, remember it
      // for this band/mode, then recall the corresponding bank.
      save_freq_mode_filt(radio);
      radio->cq[radio->modetype] =
          (radio->cq[radio->modetype] == LOG_CQ) ? LOG_SandP : LOG_CQ;
      radio->cq_bank[radio->bandid][radio->modetype] = radio->cq[radio->modetype];
      recall_freq_mode_filt(radio);

      request_display_update_on_demand();
      request_bandmap_update_on_demand();
      upd_display_stat();
      bandmap_disp.f_update = 0;
      upd_display();
    } else if (cmd.type == WEB_UI_TONE_CW) {
      if (cmd.radio_index < 0 || cmd.radio_index >= N_RADIO) continue;
      radio = &radio_list[cmd.radio_index];
      radio->f_tone_keying = !radio->f_tone_keying;
      set_tone_keying(radio);
      set_tone(0, 0);
      keying(0);
      clear_cwbuf();
      if (radio->f_tone_keying) {
        radio->modetype = LOG_MODETYPE_CW;
      } else {
        radio->modetype = modetype_string(radio->opmode);
      }
      set_log_rst(radio);
      snprintf(dp->lcdbuf, sizeof(dp->lcdbuf), "Tone CW=%d\nRadio %d",
               radio->f_tone_keying ? 1 : 0, cmd.radio_index);
      upd_display_info_flash(dp->lcdbuf);
      upd_display();
    } else if (cmd.type == WEB_UI_RADIO_MODE) {
      if (cmd.value != SO2R::RADIO_MODE_SO1R && cmd.value != SO2R::RADIO_MODE_SO2R) continue;
      bool transmitting = (so2r.sequence_stat() != SO2R::Default);
      for (int i = 0; i < N_RADIO && !transmitting; ++i) transmitting = radio_list[i].ptt_stat != 0;
      if (transmitting) { upd_display_info_flash("RADIO MODE BUSY\nTX/sequence active"); continue; }
      so2r.cancel_msg_tx();
      so2r.radio_mode = static_cast<SO2R::RadioMode>(cmd.value);
      if (so2r.radio_mode == SO2R::RADIO_MODE_SO2R) {
        so2r.validate_so2r_pairs();
        so2r.sequence_mode(SO2R::SO2R_CQSandP);
      } else {
        so2r.sequence_mode(SO2R::Manual);
      }
      so2r.sequence_stat(SO2R::Default);
      so2r.set_status();
      save_settings("");
      snprintf(dp->lcdbuf, sizeof(dp->lcdbuf), "RADIO MODE\n%s\nSaved",
               so2r.radio_mode == SO2R::RADIO_MODE_SO2R ? "SO2R" : "SO1R");
      request_display_update_on_demand();
      request_bandmap_update_on_demand();
      upd_display_info_flash(dp->lcdbuf);
    } else if (cmd.type == WEB_UI_SET) {
      switch (cmd.index) {
        case 0:
          set_callsign_and_request_dupe(radio, cmd.input0, true);
          break;
        case 1: strlcpy(radio->recv_exch+2, cmd.input0, LEN_DUAL_EXCH_WINDOW + 1); break;
        case 2: strlcpy(radio->recv_rst+2, cmd.input0, LEN_RST_WINDOW + 1); break;
        case 3: strlcpy(radio->sent_rst+2, cmd.input0, LEN_RST_WINDOW + 1); break;
        case 4:
          // Keep the unexpanded macro text (for example, "11$P") in the
          // runtime setting.  expand_sent_exch() expands it only for output.
          strlcpy(plogw->sent_exch + 2, cmd.input0, LEN_SENT_EXCH_WINDOW + 1);
          plogw->sent_exch[1] = strlen(plogw->sent_exch + 2);
          // Keep the currently selected contest preset in sync with /op.
          if (!save_selected_contest_messages())
            upd_display_info_flash("Contest save failed");
          break;
        case 5: strlcpy(plogw->my_callsign+2, cmd.input0, LEN_CALL_WINDOW + 1); break;
      }
      upd_display();
    }
  }
}

void process_web_terminal_log_queue() {
  for (;;) {
    WebLogLine line;
    bool have_line = false;
    uint32_t dropped = 0;

    portENTER_CRITICAL(&web_log_mux);
    if (web_log_tail != web_log_head) {
      line = web_log_queue[web_log_tail];
      web_log_tail = (uint8_t)((web_log_tail + 1) % WEB_LOG_QUEUE_LEN);
      have_line = true;
    } else if (web_log_dropped != 0) {
      dropped = web_log_dropped;
      web_log_dropped = 0;
    }
    portEXIT_CRITICAL(&web_log_mux);

    if (have_line) {
      console->print("[WEB] ");
      console->println(line.text);
      continue;
    }
    if (dropped) {
      console->printf("[WEB] %lu log message(s) dropped\n", (unsigned long)dropped);
    }
    break;
  }
}


AsyncWebServer web_server(80);

// Low-memory Web lifetime diagnostics.  This deliberately avoids Arduino
// String allocation and does not hook AsyncClient callbacks (which belong to
// ESPAsyncWebServer).  BEGIN/QUEUED/CHUNK/EOF identify response lifetime;
// delayed SNAP records show whether heap/AsyncTCP resources recover after it.
namespace {
static portMUX_TYPE web_trace_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t web_trace_next_id = 0;
struct WebTraceSlot {
  uint32_t id = 0;
  uint32_t t0 = 0;
  uint32_t last = 0;
  uint8_t snap_mask = 0;
  char path[24] = {0};
};
static WebTraceSlot web_trace_slots[6];

static void web_trace_heap(uint32_t id, const char *event, const char *path,
                           size_t total = 0) {
  if (!f_low_memory_mode || !lowmem_trace || !console) return;
  multi_heap_info_t info;
  heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const uint32_t awm = asyncTCPStackHighWaterMark();
  const uint32_t astack = asyncTCPStackConfiguredSize();
  const uint32_t aused = (awm && awm <= astack) ? astack - awm : 0;
  console->printf("[WEBTRACE] #%lu %-6s %-20s free=%u largest=%u min=%u async_used~=%u q=%u total=%u\n",
                  (unsigned long)id, event ? event : "?", path ? path : "?",
                  (unsigned)info.total_free_bytes, (unsigned)info.largest_free_block,
                  (unsigned)info.minimum_free_bytes, (unsigned)aused,
                  (unsigned)asyncTCPQueueMessagesWaiting(), (unsigned)total);
}

static uint32_t web_trace_begin(const char *path) {
  if (!f_low_memory_mode || !lowmem_trace) return 0;
  uint32_t id;
  portENTER_CRITICAL(&web_trace_mux);
  id = ++web_trace_next_id;
  WebTraceSlot &slot = web_trace_slots[id % 6];
  slot.id = id;
  slot.t0 = slot.last = millis();
  slot.snap_mask = 0;
  strlcpy(slot.path, path ? path : "?", sizeof(slot.path));
  portEXIT_CRITICAL(&web_trace_mux);
  web_trace_heap(id, "BEGIN", path);
  return id;
}

static void web_trace_touch(uint32_t id, const char *path, const char *event,
                            size_t total = 0) {
  if (!id) return;
  portENTER_CRITICAL(&web_trace_mux);
  WebTraceSlot &slot = web_trace_slots[id % 6];
  if (slot.id == id) slot.last = millis();
  portEXIT_CRITICAL(&web_trace_mux);
  web_trace_heap(id, event, path, total);
}

static void sat_web_diag(const char *event, const char *path) {
  if (!f_low_memory_mode || !lowmem_trace || !console) return;
  multi_heap_info_t info;
  heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  console->printf("[SATWEB] %-7s %-20s free=%u largest=%u min=%u async_q=%u\n",
                  event ? event : "?", path ? path : "?",
                  (unsigned)info.total_free_bytes, (unsigned)info.largest_free_block,
                  (unsigned)info.minimum_free_bytes,
                  (unsigned)asyncTCPQueueMessagesWaiting());
}

static void web_trace_poll() {
  if (!f_low_memory_mode || !lowmem_trace) return;
  const uint32_t now = millis();
  static const uint32_t delay_ms[3] = {250, 1000, 3000};
  for (auto &slot : web_trace_slots) {
    if (!slot.id) continue;
    for (uint8_t n = 0; n < 3; ++n) {
      if (!(slot.snap_mask & (1U << n)) && now - slot.last >= delay_ms[n]) {
        slot.snap_mask |= (1U << n);
        char event[8];
        snprintf(event, sizeof(event), "S%ums", (unsigned)delay_ms[n]);
        web_trace_heap(slot.id, event, slot.path);
      }
    }
  }
}
} // namespace

// HW1 protection against slow-client / weak-WiFi response pile-up.
// Refuse only memory-heavy streamed responses when internal RAM is already
// tight; small control/API requests remain available.  The browser can retry.
static bool web_lowmem_admit_heavy(AsyncWebServerRequest *request,
                                   const char *path) {
  // LOWMEM admission guard disabled.
  //
  // The old 14 KiB / 7 KiB thresholds were rejecting normal Web functions
  // even when the current heap still had a healthy contiguous block
  // (for example free~=13 KiB, largest~=9.7 KiB, AsyncTCP queue empty).
  //
  // Heavy Web formatting is now serialized by Network Arena, so let the
  // request proceed and allow the actual allocator / arena ownership to be
  // authoritative.  Keep the function so existing handlers need no changes.
  (void)request;
  (void)path;
  return true;
}

// HW1 POTA/SOTA nearest-search admission control.  These handlers scan SD
// files and then keep an AsyncTCP response alive; on a weak link repeated
// searches can otherwise accumulate faster than TCP can drain them.
static bool web_lowmem_admit_near(AsyncWebServerRequest *request,
                                  const char *path) {
  // Same policy as heavy Web responses: Network Arena / AsyncTCP now provide
  // the real serialization/backpressure.  Do not reject solely because HW1
  // happens to be below a conservative historical heap threshold.
  (void)request;
  (void)path;
  return true;
}

// Shared network formatting workspace.  Web keeps the whole 6144-byte arena
// exclusively while a response is being formatted.  Telnet reuses the same
// physical bytes as fixed 512-byte TX blocks whenever no Web lease is active.
static constexpr size_t WEB_SHARED_SCRATCH_SIZE = NETWORK_SHARED_ARENA_SIZE;
#define web_shared_scratch ((char *)network_arena_data())

static bool web_shared_scratch_acquire(AsyncWebServerRequest *request,
                                       const char *path,
                                       uint32_t *lease_out) {
  bool stale_reclaimed = false;
  const char *old_owner = nullptr;
  uint32_t old_age = 0;
  uint32_t lease = 0;
  NetworkArenaStatus busy = {};

  const bool acquired = network_arena_web_acquire(
      path, &lease, &stale_reclaimed, &old_owner, &old_age, &busy);

  if (stale_reclaimed && console) {
    console->printf("[NETARENA] STALE web release owner=%s age=%u ms\n",
                    old_owner ? old_owner : "?", (unsigned)old_age);
  }
  if (acquired) {
    if (lease_out) *lease_out = lease;
    if (lowmem_trace && console)
      console->printf("[NETARENA] web acquire %-20s lease=%u\n",
                      path ? path : "?", (unsigned)lease);
    return true;
  }

  if (lowmem_trace && console) {
    if (busy.mode == NETWORK_ARENA_TELNET) {
      console->printf("[NETARENA] web busy %-20s telnet_blocks=%u\n",
                      path ? path : "?", (unsigned)busy.telnet_blocks);
    } else {
      console->printf("[NETARENA] web busy %-20s owner=%s age=%u ms lease=%u\n",
                      path ? path : "?", busy.owner ? busy.owner : "?",
                      (unsigned)busy.age_ms, (unsigned)busy.web_lease);
    }
  }
  AsyncWebServerResponse *response =
      request->beginResponse(503, "text/plain",
                             "Network formatter busy; retry shortly");
  response->addHeader("Retry-After", "1");
  response->addHeader("Cache-Control", "no-store");
  request->send(response);
  return false;
}

static void web_shared_scratch_release(uint32_t lease) {
  if (!lease) return;
  const char *owner = nullptr;
  uint32_t age = 0;
  const bool released = network_arena_web_release(lease, &owner, &age);
  if (released && lowmem_trace && console)
    console->printf("[NETARENA] web release %-20s lease=%u age=%u ms\n",
                    owner ? owner : "?", (unsigned)lease, (unsigned)age);
}

static size_t web_stream_chunk_limit(size_t maxLen) {
  // Do not impose the old HW1=512/HW3=1024 producer cap.  AsyncWebServer's
  // maxLen already provides bounded back-pressure; the common 6144-byte
  // formatter is used only as transient/static workspace.
  return std::min(maxLen, WEB_SHARED_SCRATCH_SIZE);
}

const char* PARAM_MESSAGE = "message";

void notFound(AsyncWebServerRequest *request) {
    request->send(404, "text/plain", "Not found");
}


void rebootESP(String message) {
  webLog.print("Rebooting ESP32: "); webLog.println(message);
  ESP.restart();
}

String humanReadableSize(const size_t bytes);

// Format a byte count without allocating Arduino String objects.
static void humanReadableSizeToBuffer(size_t bytes, char *out, size_t out_size) {
  if (!out || out_size == 0) return;
  if (bytes < 1024) {
    snprintf(out, out_size, "%u B", (unsigned)bytes);
  } else if (bytes < (1024UL * 1024UL)) {
    snprintf(out, out_size, "%.1f KB", (double)bytes / 1024.0);
  } else if (bytes < (1024UL * 1024UL * 1024UL)) {
    snprintf(out, out_size, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
  } else {
    snprintf(out, out_size, "%.1f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
  }
}

// Build the SD-card directory listing outside the AsyncTCP callback on HW1.
// The old beginChunkedResponse() implementation called openNextFile() from the
// response producer and repeatedly created/destroyed FS objects while AsyncTCP
// buffers were live.  v20 moved this work to the main loop, but kept the root
// directory and output File open across several loop passes.  That allowed TLE
// parsing and other SD/network work to interleave with the directory scan.
//
// v20a keeps the prepare/download split, but performs the complete directory
// open -> scan -> output close transaction in ONE main-loop call.  It starts
// only when TLE work is idle, the AsyncTCP event queue is empty, and the HW1
// heap has enough contiguous space.  No File object survives the call.
namespace {
enum WebFileListPhase : uint8_t {
  WEB_FILELIST_IDLE = 0,
  WEB_FILELIST_START,
  WEB_FILELIST_READY,
  WEB_FILELIST_FAILED
};

struct WebFileListJob {
  volatile WebFileListPhase phase = WEB_FILELIST_IDLE;
  uint32_t generation = 0;
  uint32_t entries = 0;
  uint32_t bytes = 0;
  uint32_t started_ms = 0;
  uint32_t last_defer_log_ms = 0;
};

static WebFileListJob web_filelist_job;
static constexpr const char *WEB_FILELIST_TMP = "/WEBFL.TMP";
static constexpr const char *WEB_FILELIST_OUT = "/WEBFL.HTM";

static bool web_filelist_write(File &dst, uint32_t &bytes, const char *text) {
  if (!text || !dst) return false;
  const size_t n = strlen(text);
  if (!n) return true;
  const size_t wrote = dst.write((const uint8_t *)text, n);
  if (wrote != n) return false;
  bytes += wrote;
  return true;
}

static void web_filelist_fail(const char *reason) {
  web_filelist_job.phase = WEB_FILELIST_FAILED;
  if (console) {
    console->printf("WEB FILELIST failed: %s free=%u largest=%u\n",
                    reason ? reason : "?",
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
}

static uint32_t web_filelist_request_generation() {
  // If a build is already waiting to start, let all callers wait for that
  // generation. READY/FAILED requests create a fresh listing.
  if (web_filelist_job.phase == WEB_FILELIST_START) {
    return web_filelist_job.generation;
  }
  ++web_filelist_job.generation;
  web_filelist_job.entries = 0;
  web_filelist_job.bytes = 0;
  web_filelist_job.started_ms = millis();
  web_filelist_job.last_defer_log_ms = 0;
  web_filelist_job.phase = WEB_FILELIST_START;
  if (console) {
    console->printf("WEB FILELIST prepare requested gen=%lu free=%u largest=%u\n",
                    (unsigned long)web_filelist_job.generation,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  return web_filelist_job.generation;
}

static bool web_filelist_heap_ready(size_t free_now, size_t largest,
                                    uint32_t async_q) {
#if JK1DVPLOG_HWVER == 1
  return free_now >= 16384 && largest >= 9216 && async_q == 0;
#else
  return free_now >= 24576 && largest >= 12288 && async_q == 0;
#endif
}

static void process_web_filelist_job_internal() {
  if (web_filelist_job.phase != WEB_FILELIST_START) return;

  const uint32_t now = millis();

  // The browser starts prepare only after /api/storage has completed, but its
  // AsyncTCP/lwIP resources can remain alive briefly afterwards.  Give them a
  // little extra settling time before opening the SD directory.
  if ((uint32_t)(now - web_filelist_job.started_ms) < 600) return;

  const size_t free_now =
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t largest =
      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const uint32_t async_q = asyncTCPQueueMessagesWaiting();
  const bool tle_busy = sat_tle_work_pending();

  if (tle_busy || !web_filelist_heap_ready(free_now, largest, async_q)) {
    if (console && (web_filelist_job.last_defer_log_ms == 0 ||
                    now - web_filelist_job.last_defer_log_ms >= 2000)) {
      web_filelist_job.last_defer_log_ms = now;
      console->printf(
          "WEB FILELIST deferred gen=%lu tle=%u free=%u largest=%u async_q=%u\n",
          (unsigned long)web_filelist_job.generation, tle_busy ? 1U : 0U,
          (unsigned)free_now, (unsigned)largest, (unsigned)async_q);
    }
    return;
  }

  uint32_t entries = 0;
  uint32_t bytes = 0;
  bool ok = true;
  const char *fail_reason = nullptr;

  if (SD.exists(WEB_FILELIST_TMP)) SD.remove(WEB_FILELIST_TMP);

  // Keep all File objects inside this scope.  No return to the main loop until
  // root, every entry, and dst have all been closed/destroyed.
  {
    File root = SD.open("/");
    if (!root) {
      ok = false;
      fail_reason = "cannot open SD root";
    }

    File dst;
    if (ok) {
      dst = SD.open(WEB_FILELIST_TMP, FILE_WRITE);
      if (!dst) {
        ok = false;
        fail_reason = "cannot create temp file";
      }
    }

    if (ok && !web_filelist_write(
                  dst, bytes,
                  "<table><tr><th align='left'>Name</th><th align='left'>Size</th><th align='left'>Modified</th></tr>")) {
      ok = false;
      fail_reason = "header write error";
    }

    while (ok) {
      File entry = root.openNextFile();
      if (!entry) break;

      char size_text[32];
      char modified_text[32] = "-";
      char row[320];
      humanReadableSizeToBuffer(entry.size(), size_text, sizeof(size_text));
      time_t modified = entry.getLastWrite();
      if (modified > 0) {
        struct tm tm_info;
        if (localtime_r(&modified, &tm_info) != nullptr) {
          strftime(modified_text, sizeof(modified_text), "%Y-%m-%d %H:%M:%S", &tm_info);
        }
      }
      snprintf(row, sizeof(row),
               "<tr align='left'><td>%s</td><td>%s</td><td>%s</td></tr>",
               entry.name(), size_text, modified_text);
      entry.close();

      if (!web_filelist_write(dst, bytes, row)) {
        ok = false;
        fail_reason = "row write error";
        break;
      }
      ++entries;
    }

    if (ok && !web_filelist_write(dst, bytes, "</table>")) {
      ok = false;
      fail_reason = "footer write error";
    }

    if (dst) {
      dst.flush();
      dst.close();
    }
    if (root) root.close();
  }

  if (!ok) {
    if (SD.exists(WEB_FILELIST_TMP)) SD.remove(WEB_FILELIST_TMP);
    web_filelist_fail(fail_reason);
    return;
  }

  if (SD.exists(WEB_FILELIST_OUT)) SD.remove(WEB_FILELIST_OUT);
  if (!SD.rename(WEB_FILELIST_TMP, WEB_FILELIST_OUT)) {
    web_filelist_fail("rename failed");
    return;
  }

  {
    File f = SD.open(WEB_FILELIST_OUT, FILE_READ);
    if (!f) {
      web_filelist_fail("cannot reopen output");
      return;
    }
    bytes = f.size();
    f.close();
  }

  web_filelist_job.entries = entries;
  web_filelist_job.bytes = bytes;
  web_filelist_job.phase = WEB_FILELIST_READY;
  if (console) {
    console->printf(
        "WEB FILELIST ready gen=%lu entries=%lu bytes=%lu ms=%lu free=%u largest=%u\n",
        (unsigned long)web_filelist_job.generation,
        (unsigned long)web_filelist_job.entries,
        (unsigned long)web_filelist_job.bytes,
        (unsigned long)(millis() - web_filelist_job.started_ms),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
}
} // namespace

// Make size of files human readable.  Used only for the three small storage
// values inserted into the top page; the directory itself is streamed above.
String humanReadableSize(const size_t bytes) {
  char text[32];
  humanReadableSizeToBuffer(bytes, text, sizeof(text));
  return String(text);
}

// Upload to an 8.3-compatible temporary name first.  The existing target
// remains untouched until the complete request has been received, flushed,
// closed, reopened, and its stored size has been verified.
//
// Example:
//   app0.bin   -> app0.tmp   (incoming upload)
//                app0.bak   (old target during commit)
//   spiffs.bin -> spiffs.tmp / spiffs.bak
//
// This intentionally assumes an 8.3 target filename.  Using the same base
// name with TMP/BAK extensions keeps all sidecar names within the same limit.
static bool makeUploadSidecarNames(const String& filename,
                                   String& targetPath,
                                   String& tempPath,
                                   String& backupPath) {
  String name = filename;

  // Browsers normally send only a basename, but discard any client-side path
  // defensively before constructing an SD-card path.
  int slash = name.lastIndexOf('/');
  int backslash = name.lastIndexOf('\\');
  int cut = slash > backslash ? slash : backslash;
  if (cut >= 0) name = name.substring(cut + 1);

  if (name.length() == 0) return false;

  int dot = name.lastIndexOf('.');
  String base = (dot > 0) ? name.substring(0, dot) : name;
  String ext = (dot > 0) ? name.substring(dot + 1) : String("");

  // The SD configuration used by DVPlogger is limited to 8.3 names.  Reject
  // a name that cannot be represented rather than silently truncating it and
  // possibly overwriting another file.
  if (base.length() == 0 || base.length() > 8 || ext.length() > 3) {
    return false;
  }

  targetPath = "/" + name;
  tempPath = "/" + base + ".tmp";
  backupPath = "/" + base + ".bak";
  return true;
}

// Progress logging is deliberately sparse.  Logging every TCP-sized chunk can
// enqueue thousands of messages during a firmware image upload and starve the
// asynchronous web/TCP processing that is receiving the file.
void handleUpload(AsyncWebServerRequest *request, String filename, size_t index,
                  uint8_t *data, size_t len, bool final) {
  String targetPath;
  String tempPath;
  String backupPath;
  if (!makeUploadSidecarNames(filename, targetPath, tempPath, backupPath)) {
    if (index == 0) {
      webLog.print("Upload Error: filename is not 8.3 compatible: ");
      webLog.println(filename);
    }
    return;
  }

  if (index == 0) {
    // A stale .tmp means a previous HTTP upload was interrupted.  Removing it
    // is safe because the committed target was never touched by that request.
    if (SD.exists(tempPath)) {
      SD.remove(tempPath);
    }
    request->_tempFile = SD.open(tempPath, "w");

    webLog.print("Upload Start: ");
    webLog.print(filename);
    webLog.print(" temp=");
    webLog.print(tempPath);
    webLog.print(" client=");
    webLog.println(request->client()->remoteIP().toString());

    if (!request->_tempFile) {
      webLog.print("Upload Error: cannot open ");
      webLog.println(tempPath);
      return;
    }
  }

  if (len != 0) {
    // After an unrecoverable write error the file is closed.  The HTTP stack
    // still delivers the remaining body chunks, so discard them silently.
    if (!request->_tempFile) {
      return;
    }

    // SD writes can occasionally return zero while another task or the card is
    // briefly busy.  Retry the same chunk for a few milliseconds.  No bytes
    // are skipped: a partial write resumes from data + written.
    size_t written = 0;
    uint8_t retry_count = 0;
    static const uint8_t max_write_retries = 8;
    while (written < len) {
      const size_t n = request->_tempFile.write(data + written, len - written);
      if (n != 0) {
        written += n;
        retry_count = 0;
        continue;
      }

      if (++retry_count > max_write_retries) {
        break;
      }
      delay(2);
      yield();
    }

    if (written != len) {
      webLog.print("Upload Error: SD write stalled file=");
      webLog.print(filename);
      webLog.print(" index=");
      webLog.print(index);
      webLog.print(" requested=");
      webLog.print(len);
      webLog.print(" written=");
      webLog.println(written);
      request->_tempFile.close();
      // Leave the incomplete .tmp in place for post-mortem inspection.  A
      // later upload of the same filename removes it before starting.
      return;
    }

    static const size_t flush_step = 256 * 1024;
    const size_t end_index = index + len;
    if (index / flush_step != end_index / flush_step) {
      request->_tempFile.flush();
    }

    static const size_t progress_step = 64 * 1024;
    if (index == 0 || index / progress_step != end_index / progress_step) {
      webLog.print("Upload Progress: ");
      webLog.print(filename);
      webLog.print(" received=");
      webLog.println(end_index);
    }
  }

  if (!final) return;

  const size_t receivedSize = index + len;
  if (!request->_tempFile) {
    webLog.print("Upload Error: incomplete file=");
    webLog.println(filename);
    return;
  }

  request->_tempFile.flush();
  request->_tempFile.close();

  // Reopen the temporary file after close/flush.  This verifies the size that
  // is actually recorded in the filesystem rather than trusting HTTP index.
  File verify = SD.open(tempPath, "r");
  if (!verify) {
    webLog.print("Upload Error: cannot reopen temp file ");
    webLog.println(tempPath);
    return;
  }
  const size_t storedSize = verify.size();
  verify.close();

  webLog.print("Upload Verify: ");
  webLog.print(filename);
  webLog.print(" received=");
  webLog.print(receivedSize);
  webLog.print(" stored=");
  webLog.println(storedSize);

  if (storedSize != receivedSize) {
    webLog.print("Upload Error: size mismatch file=");
    webLog.print(filename);
    webLog.print(" received=");
    webLog.print(receivedSize);
    webLog.print(" stored=");
    webLog.println(storedSize);
    // Do not replace the previous known-good target.
    return;
  }

  // Transactional replacement using only 8.3 filenames.  Keep the old target
  // as .bak until the verified .tmp has been promoted successfully.
  if (SD.exists(backupPath)) {
    SD.remove(backupPath);
  }

  bool hadOldTarget = SD.exists(targetPath);
  if (hadOldTarget && !SD.rename(targetPath, backupPath)) {
    webLog.print("Upload Error: cannot backup ");
    webLog.print(targetPath);
    webLog.print(" -> ");
    webLog.println(backupPath);
    return;
  }

  if (!SD.rename(tempPath, targetPath)) {
    webLog.print("Upload Error: cannot commit ");
    webLog.print(tempPath);
    webLog.print(" -> ");
    webLog.println(targetPath);
    if (hadOldTarget) {
      if (!SD.rename(backupPath, targetPath)) {
        webLog.print("Upload Error: rollback failed ");
        webLog.print(backupPath);
        webLog.print(" -> ");
        webLog.println(targetPath);
      }
    }
    return;
  }

  // Verify the committed name as a final guard.  If it somehow differs, put
  // the previous target back when possible.
  File committed = SD.open(targetPath, "r");
  const size_t committedSize = committed ? committed.size() : 0;
  if (committed) committed.close();

  if (committedSize != receivedSize) {
    webLog.print("Upload Error: committed size mismatch file=");
    webLog.print(filename);
    webLog.print(" expected=");
    webLog.print(receivedSize);
    webLog.print(" actual=");
    webLog.println(committedSize);

    SD.remove(targetPath);
    if (hadOldTarget) SD.rename(backupPath, targetPath);
    return;
  }

  if (hadOldTarget && SD.exists(backupPath)) {
    SD.remove(backupPath);
  }

  callhist_source_updated(targetPath.c_str());

  webLog.print("Upload Complete: ");
  webLog.print(filename);
  webLog.print(" received=");
  webLog.print(receivedSize);
  webLog.print(" stored=");
  webLog.println(committedSize);
}

String processor(const String& var) {
  if (var == "FREESPIFFS") {
    return humanReadableSize((SD.totalBytes() - SD.usedBytes()));
  }

  if (var == "USEDSPIFFS") {
    return humanReadableSize(SD.usedBytes());
  }

  if (var == "TOTALSPIFFS") {
    return humanReadableSize(SD.totalBytes());
  }

  if (var == "GRID_LOCATOR") {
    if (plogw!=NULL) {
      return String(plogw->grid_locator_set);
    } else {
      return String("");
    }
  }

  return String();
}


// Maidenhead Grid Locator → 緯度・経度 (中心点)
void gridToLatLon(const char* grid, double& lat, double& lon) {
  if (!grid || strlen(grid) < 4) {
    lat = 0;
    lon = 0;
    return;
  }
  lon = (grid[0] - 'A') * 20 - 180;
  lat = (grid[1] - 'A') * 10 - 90;

  lon += (grid[2] - '0') * 2;
  lat += (grid[3] - '0') * 1;

  if (strlen(grid) >= 6) {
    lon += (grid[4] - 'A') * (2.0 / 24.0);
    lat += (grid[5] - 'A') * (1.0 / 24.0);

    // 中心に合わせる
    lon += (2.0 / 24.0) / 2.0;
    lat += (1.0 / 24.0) / 2.0;
  } else {
    // 4文字グリッドなら中央に補正
    lon += 1.0;
    lat += 0.5;
  }
}


// ハバーサイン距離（km）
double haversine(double lat1, double lon1, double lat2, double lon2) {
  double R = 6371.0;
  double dLat = radians(lat2 - lat1);
  double dLon = radians(lon2 - lon1);
  lat1 = radians(lat1);
  lat2 = radians(lat2);
  double a = sin(dLat/2) * sin(dLat/2) +
             sin(dLon/2) * sin(dLon/2) * cos(lat1) * cos(lat2);
  double c = 2 * atan2(sqrt(a), sqrt(1-a));
  return R * c;
}

// 2地点間の初期方位（北=0°, 東=90°…）を度で返す
double calculateBearing(double lat1, double lon1, double lat2, double lon2) {
  double dLon = (lon2 - lon1) * DEG_TO_RAD;
  lat1 *= DEG_TO_RAD;
  lat2 *= DEG_TO_RAD;

  double y = sin(dLon) * cos(lat2);
  double x = cos(lat1) * sin(lat2) - sin(lat1) * cos(lat2) * cos(dLon);
  double bearing = atan2(y, x) * RAD_TO_DEG;

  // 0～360度に正規化
  return fmod((bearing + 360.0), 360.0);
}


struct ParkInfo {
  double dist;
  char code[20];
  char name[96];
  double bearing;
};

struct SummitInfo {
  double dist;
  char code[24];
  char name[96];
  int alt;
  double bearing;
};

static bool read_csv_line(File &f, char *buf, size_t buflen) {
  if (!buf || buflen < 2 || !f.available()) return false;
  size_t n = f.readBytesUntil('\n', buf, buflen - 1);
  buf[n] = '\0';
  if (n && buf[n - 1] == '\r') buf[--n] = '\0';
  // If a malformed/oversize line did not fit, discard the remainder so the
  // next call always starts at a record boundary.
  if (n == buflen - 1 && f.available()) {
    int c;
    while ((c = f.read()) >= 0 && c != '\n') yield();
  }
  return true;
}

static bool split_csv5(char *line, char **field) {
  if (!line || !field) return false;
  field[0] = line;
  for (int i = 1; i < 5; ++i) {
    char *comma = strchr(field[i - 1], ',');
    if (!comma) return false;
    *comma = '\0';
    field[i] = comma + 1;
  }
  return true;
}

static size_t json_append_escaped(char *dst, size_t cap, size_t pos,
                                  const char *src) {
  if (!dst || !cap) return pos;
  for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p; ++p) {
    const char *esc = nullptr;
    char one[2] = {(char)*p, '\0'};
    if (*p == '"') esc = "\\\"";
    else if (*p == '\\') esc = "\\\\";
    else if (*p == '\n') esc = "\\n";
    else if (*p == '\r') esc = "\\r";
    else if (*p == '\t') esc = "\\t";
    else esc = one;
    const size_t n = strlen(esc);
    if (pos + n + 1 >= cap) break;
    memcpy(dst + pos, esc, n); pos += n;
  }
  dst[pos < cap ? pos : cap - 1] = '\0';
  return pos;
}

static size_t json_appendf(char *dst, size_t cap, size_t pos,
                           const char *fmt, ...) {
  if (!dst || pos >= cap) return pos;
  va_list ap; va_start(ap, fmt);
  int n = vsnprintf(dst + pos, cap - pos, fmt, ap);
  va_end(ap);
  if (n < 0) return pos;
  if ((size_t)n >= cap - pos) return cap - 1;
  return pos + (size_t)n;
}

static bool json_appendf_checked(char *dst, size_t cap, size_t &pos,
                                 const char *fmt, ...) {
  if (!dst || pos >= cap) return false;
  va_list ap; va_start(ap, fmt);
  const int n = vsnprintf(dst + pos, cap - pos, fmt, ap);
  va_end(ap);
  if (n < 0 || (size_t)n >= cap - pos) { if (cap) dst[cap - 1] = '\0'; return false; }
  pos += (size_t)n;
  return true;
}

struct FixedJsonState {
  char *data = web_shared_scratch;
  size_t len = 0;
  bool owns_scratch = false;
  uint32_t scratch_lease = 0;
  ~FixedJsonState() { if (owns_scratch) web_shared_scratch_release(scratch_lease); }
};

static void send_fixed_json_state(AsyncWebServerRequest *request,
                                  const std::shared_ptr<FixedJsonState> &state) {
  AsyncWebServerResponse *response = request->beginChunkedResponse(
    "application/json",
    [state](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
      if (index >= state->len) return 0;
      const size_t n = std::min(state->len - index, web_stream_chunk_limit(maxLen));
      memcpy(buffer, state->data + index, n);
      return n;
    });
  response->addHeader("Cache-Control", "no-store");
  request->send(response);
}

static bool web_grid_to_latlon(AsyncWebServerRequest *request,
                               float &lat, float &lon) {
  if (!request->hasParam("grid")) return false;
  char grid[10] = {0};
  // Copy directly into a bounded buffer; avoid retaining another Arduino
  // String while the SD scan and response are active.
  snprintf(grid, sizeof(grid), "%s", request->getParam("grid")->value().c_str());
  size_t begin = 0, end = strlen(grid);
  while (begin < end && isspace((unsigned char)grid[begin])) ++begin;
  while (end > begin && isspace((unsigned char)grid[end - 1])) --end;
  if (begin) memmove(grid, grid + begin, end - begin);
  grid[end - begin] = '\0';
  const size_t grid_len = strlen(grid);
  if (grid_len < 4 || grid_len > 8) return false;
  for (size_t i = 0; i < grid_len; ++i)
    grid[i] = (char)toupper((unsigned char)grid[i]);
  lat = mh2lat(grid); lon = mh2lon(grid);
  webLog.print("grid="); webLog.print(grid);
  webLog.print(" lat,lon="); webLog.print(lat); webLog.print(" "); webLog.println(lon);
  return isfinite(lat) && isfinite(lon);
}

static void build_park_json(const ParkInfo *best, int found,
                            char *json, size_t json_size) {
  size_t pos = 0; json[0] = '\0';
  pos = json_appendf(json, json_size, pos, "[");
  for (int i = 0; i < found; ++i) {
    pos = json_appendf(json, json_size, pos, "%s{\"code\":\"", i ? "," : "");
    pos = json_append_escaped(json, json_size, pos, best[i].code);
    pos = json_appendf(json, json_size, pos, "\",\"name\":\"");
    pos = json_append_escaped(json, json_size, pos, best[i].name);
    pos = json_appendf(json, json_size, pos,
                       "\",\"distance_km\":%.2f,\"bearing_deg\":%.1f}",
                       best[i].dist, best[i].bearing);
  }
  json_appendf(json, json_size, pos, "]");
}

static void build_summit_json(const SummitInfo *best, int found,
                              char *json, size_t json_size) {
  size_t pos = 0; json[0] = '\0';
  pos = json_appendf(json, json_size, pos, "[");
  for (int i = 0; i < found; ++i) {
    pos = json_appendf(json, json_size, pos, "%s{\"code\":\"", i ? "," : "");
    pos = json_append_escaped(json, json_size, pos, best[i].code);
    pos = json_appendf(json, json_size, pos, "\",\"name\":\"");
    pos = json_append_escaped(json, json_size, pos, best[i].name);
    pos = json_appendf(json, json_size, pos,
                       "\",\"alt\":%d,\"distance_km\":%.2f,\"bearing_deg\":%.1f}",
                       best[i].alt, best[i].dist, best[i].bearing);
  }
  json_appendf(json, json_size, pos, "]");
}

// `/nearest?grid=PM95ru`
void setupNearestHandler(AsyncWebServer &server) {
  server.on("/nearest", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_lowmem_admit_near(request, "/nearest")) return;
    float myLat = 0, myLon = 0;
    if (!web_grid_to_latlon(request, myLat, myLon)) {
      request->send(400, "text/plain", "Invalid or missing grid param"); return;
    }
    File f = SD.open("/pota-jp.csv", "r");
    if (!f) { request->send(500, "text/plain", "File open error"); return; }

    ParkInfo top3[3] = {};
    int found = 0;
    char line[256];
    while (read_csv_line(f, line, sizeof(line))) {
      if (!strncmp(line, "reference", 9)) continue;
      char *v[5]; if (!split_csv5(line, v)) continue;
      const double lat = atof(v[2]), lon = atof(v[3]);
      if (lat == 0 || lon == 0) continue;
      const double dist = haversine(myLat, myLon, lat, lon);
      const double bearing = calculateBearing(myLat, myLon, lat, lon);
      int slot = -1;
      if (found < 3) slot = found++;
      else {
        int far = 0;
        for (int i = 1; i < 3; ++i) if (top3[i].dist > top3[far].dist) far = i;
        if (dist < top3[far].dist) slot = far;
      }
      if (slot >= 0) {
        top3[slot].dist = dist; top3[slot].bearing = bearing;
        strlcpy(top3[slot].code, v[0], sizeof(top3[slot].code));
        strlcpy(top3[slot].name, v[1], sizeof(top3[slot].name));
      }
      yield();
    }
    f.close();
    for (int i = 0; i < found - 1; ++i) for (int j = i + 1; j < found; ++j)
      if (top3[i].dist > top3[j].dist) std::swap(top3[i], top3[j]);
    uint32_t scratch_lease = 0;
    if (!web_shared_scratch_acquire(request, "/nearest", &scratch_lease)) return;
    std::shared_ptr<FixedJsonState> json = std::make_shared<FixedJsonState>();
    if (!json) { web_shared_scratch_release(scratch_lease); request->send(503, "text/plain", "Not enough memory"); return; }
    json->owns_scratch = true;
    json->scratch_lease = scratch_lease;
    build_park_json(top3, found, json->data, WEB_SHARED_SCRATCH_SIZE);
    json->len = strlen(json->data);
    send_fixed_json_state(request, json);
  });
}

void setupNearestSummit(AsyncWebServer &server) {
  server.on("/nearest_summit", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_lowmem_admit_near(request, "/nearest_summit")) return;
    float myLat = 0, myLon = 0;
    if (!web_grid_to_latlon(request, myLat, myLon)) {
      request->send(400, "text/plain", "Invalid or missing grid param"); return;
    }
    File f = SD.open("/ja_sota.csv", "r");
    if (!f) { request->send(500, "text/plain", "SOTA CSV open err"); return; }
    webLog.println("open ja_sota.csv");

    SummitInfo best[3] = {};
    int found = 0;
    char line[256];
    while (read_csv_line(f, line, sizeof(line))) {
      if (!strncmp(line, "summitCode", 10)) continue;
      char *v[5]; if (!split_csv5(line, v)) continue;
      const double lat = atof(v[2]), lon = atof(v[3]);
      if (lat == 0 || lon == 0) continue;
      const double dist = haversine(myLat, myLon, lat, lon);
      const double bearing = calculateBearing(myLat, myLon, lat, lon);
      int slot = -1;
      if (found < 3) slot = found++;
      else {
        int far = 0;
        for (int i = 1; i < 3; ++i) if (best[i].dist > best[far].dist) far = i;
        if (dist < best[far].dist) slot = far;
      }
      if (slot >= 0) {
        best[slot].dist = dist; best[slot].bearing = bearing; best[slot].alt = atoi(v[4]);
        strlcpy(best[slot].code, v[0], sizeof(best[slot].code));
        strlcpy(best[slot].name, v[1], sizeof(best[slot].name));
      }
      yield();
    }
    f.close();
    for (int i = 0; i < found - 1; ++i) for (int j = i + 1; j < found; ++j)
      if (best[i].dist > best[j].dist) std::swap(best[i], best[j]);
    uint32_t scratch_lease = 0;
    if (!web_shared_scratch_acquire(request, "/nearest_summit", &scratch_lease)) return;
    std::shared_ptr<FixedJsonState> json = std::make_shared<FixedJsonState>();
    if (!json) { web_shared_scratch_release(scratch_lease); request->send(503, "text/plain", "Not enough memory"); return; }
    json->owns_scratch = true;
    json->scratch_lease = scratch_lease;
    build_summit_json(best, found, json->data, WEB_SHARED_SCRATCH_SIZE);
    json->len = strlen(json->data);
    send_fixed_json_state(request, json);
  });
}

//#include <AsyncTCP.h>
//#include <ESPAsyncWebServer.h>

// 必要な外部参照
//extern const char *pwin_index(int i);         // 編集する文字列
//extern const char *pwin_name_index(int i);    // 項目名

enum InputRestrict { Allowall, Callsign, Nospace };

static bool normalize_web_mdns_hostname(char *name)
{
  if (!name || !*name) return false;
  const size_t len = strlen(name);
  if (len == 0 || len > LEN_HOST_NAME) return false;
  if (name[0] == '-' || name[len - 1] == '-') return false;

  for (size_t i = 0; i < len; ++i) {
    unsigned char c = (unsigned char)name[i];
    if (c >= 'A' && c <= 'Z') {
      name[i] = (char)(c - 'A' + 'a');
      c = (unsigned char)name[i];
    }
    if (!((c >= 'a' && c <= 'z') ||
          (c >= '0' && c <= '9') || c == '-'))
      return false;
  }
  return true;
}

InputRestrict pwin_type_index(int i) {
  switch (i) {
  case 0:return Callsign; // My Call
  case 1:return Nospace; // SentExch
  case 7:return Nospace; // Cluster Name
  case 8:return Allowall; // Cluster Cmd
  case 20:return Nospace; // Cluster2 Name
  case 21:return Allowall; // Cluster2 Cmd
  case 22:
  case 23:
  case 24:
  case 25:
  case 26:return Allowall; // Cluster2 startup commands
  case 5:return Allowall; // "Wifi_SSID" may legally contain spaces
  case 6:return Allowall; // "Wifi_Passwd";
  default : return Allowall;
  }
}  

const int N_EDITWIN=28;
const char *pwin_name_index(int i) {
  switch (i) {
  case 0:return "My Call";
  case 1:return "Sent Exch";
  case 2:return "Contest Name";
  case 3:return "Power Code";    
  case 4:return "JCC/JCG POTA/ SOTA/";
  case 5:return "Wifi_SSID";
  case 6:return "Wifi_Passwd";
  case 7:return "Cluster Name";        
  case 8:return "Cluster Cmd";    
  case 9:return "Sat Name";
  case 10:return "Grid Locator";    
  case 11:return "My Name";
  case 12:return "zServer Name";        
  case 13:return "CW Message 0 F1";
  case 14:return "CW Message 1 F2";
  case 15:return "CW Message 2 F3";
  case 16:return "CW Message 3 F4";
  case 17:return "CW Message 4 F5";
  case 18:return "CW Message 5 F6";
  case 19:return "CW Message 6 F7";        
  case 20:return "Cluster2 Name";
  case 21:return "Cluster2 Cmd";
  case 22:return "Cluster2 Startup Command 1";
  case 23:return "Cluster2 Startup Command 2";
  case 24:return "Cluster2 Startup Command 3";
  case 25:return "Cluster2 Startup Command 4";
  case 26:return "Cluster2 Startup Command 5";
  case 27:return "Hostname (mDNS)";
  default : return "--";
  }
  
}

char *pwin_index(int i) {
  switch (i) {
  case 0:return plogw->my_callsign;
  case 1:return plogw->sent_exch;
  case 2:return plogw->contest_entry;  // normalized Main[,Sub] definition
  case 3:return plogw->power_code;// "Power Code";    
  case 4:return plogw->jcc;  // "JCC/JCG POTA/ SOTA/";
  case 5:return plogw->wifi_ssid; //"Wifi_SSID";
  case 6:return plogw->wifi_passwd; //"Wifi_Passwd";
  case 7:return plogw->cluster_name; //"Cluster Name";
  case 8:return plogw->cluster_cmd; //"Cluster Cmd";
  case 9:return plogw->sat_name;//"Sat Name";
  case 10:return plogw->grid_locator; //"Grid Locator";    
  case 11:return plogw->my_name; //"My Name";
  case 12:return plogw->zserver_name; //"zServer Name";        
  case 13:return plogw->cw_msg[0]; // cw_msg[0]
  case 14:return plogw->cw_msg[1]; // cw_msg[1]
  case 15:return plogw->cw_msg[2]; // cw_msg[2]
  case 16:return plogw->cw_msg[3]; // cw_msg[3]
  case 17:return plogw->cw_msg[4]; // cw_msg[4]
  case 18:return plogw->cw_msg[5]; // cw_msg[5]                    
  case 19:return plogw->cw_msg[6]; // cw_msg[6]                    
  case 20:return plogw->cluster2_name;
  case 21:return plogw->cluster2_cmd;
  case 22:return cluster2_startup_cmd[0];
  case 23:return cluster2_startup_cmd[1];
  case 24:return cluster2_startup_cmd[2];
  case 25:return cluster2_startup_cmd[3];
  case 26:return cluster2_startup_cmd[4];
  case 27:return plogw->hostname;
  default:return NULL;
  }
}



const char *settings_page_html = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>DVPlogger Settings</title>
  <style>
    body { font-family: sans-serif; margin: 20px; }
    input[type="text"] { width: min(60%, 42em); padding: 8px; margin: 5px 0; font-size:16px; }
    button { min-height: 42px; margin: 4px; }
    label { display: block; margin-top: 10px; font-weight: bold; }
    .setting { margin-bottom: 15px; }
    #status { min-height: 1.4em; font-weight: bold; }
    .saved { color: #176b2c; }
    .dirty { color: #9a6700; }
    .error { color: #b42318; }
  </style>
</head>
<body>
  <h2>DVPlogger Settings</h2>
<button onclick="fetch('/save_settings').then(() => alert('Settings saved'));">Save</button>
<button onclick="fetch('/load_settings').then(() => {
  alert('Settings loaded');
  location.reload();  // ページを再読み込み
});">Load</button>

  <div class="setting">
    <label>Clock Display</label>
    <label style="display:inline; font-weight:normal;"><input type="radio" name="clockMode" value="0"> JST</label>
    <label style="display:inline; font-weight:normal; margin-left:16px;"><input type="radio" name="clockMode" value="1"> UTC</label>
  </div>

  <div class="setting">
    <label><input id="call_stack_mode" type="checkbox"> Call Stack Mode</label>
    <div>CALL欄でカンマ区切りの局を保持し、カーソル位置の局をEnterで選択します。</div>
  </div>

  <div class="setting">
    <label for="bandmap_lifetime">Bandmap spot lifetime (minutes)</label>
    <input id="bandmap_lifetime" type="number" min="1" max="1440"
           value="%BANDMAP_LIFETIME%" style="width:10em">
    <button type="button" onclick="updateBandmapLifetime()">Apply and save</button>
    <div>Equivalent keyboard command: <code>OLDEST10</code> for 10 minutes.</div>
  </div>

  <div class="setting">
    <label>Cluster spot filter (both connections)</label>
    <label><input type="checkbox" id="spot_ja"> JA calls only</label>
    <label><input type="checkbox" id="spot_hist"> CALLHIST calls only</label>
    <label><input type="checkbox" id="spot_port"> Allow /1, /P, etc.</label>
    <button type="button" onclick="applySpotFilter()">Apply</button>
    <small>Use the existing Save button to persist this setting.</small>
    <span id="spot_filter_status"></span>
  </div>
  <div class="setting">
    <label for="callhist_web_file">Call History file (MAIN)</label>
    <input id="callhist_web_file" type="text" maxlength="12" value="CALLHIST.PCK"
           style="width:12em" placeholder="NAME.PCK">
    <button type="button" onclick="loadCallhistWeb()">Load Callhist</button>
    <button type="button" onclick="callhistWebStatus()">Status</button>
    <small>Upload .PCK on the Home page first. No automatic polling.</small>
    <span id="callhist_web_status" role="status"></span>
  </div>
  <form id="settingsForm">
    %SETTINGS_INPUTS%
  </form>
  <p id="status"></p>
<script>
function callhistWebStatus() {
  fetch('/api/callhist/status', {cache:'no-store'}).then(r=>r.text())
    .then(t=>document.getElementById('callhist_web_status').textContent=t)
    .catch(()=>document.getElementById('callhist_web_status').textContent='Status unavailable');
}
function loadCallhistWeb() {
  const name=document.getElementById('callhist_web_file').value.trim();
  const status=document.getElementById('callhist_web_status');
  status.textContent='Submitting...';
  fetch('/api/callhist/load?name='+encodeURIComponent(name),{cache:'no-store'})
    .then(r=>r.text().then(t=>{status.textContent=t;}))
    .catch(()=>status.textContent='Request failed');
}
function applySpotFilter() {
  let flags = (document.getElementById('spot_ja').checked ? 1 : 0) |
              (document.getElementById('spot_hist').checked ? 2 : 0) |
              (document.getElementById('spot_port').checked ? 4 : 0);
  fetch('/set_cluster_spot_filter?flags=' + flags)
    .then(r=>r.text()).then(t=>document.getElementById('spot_filter_status').textContent=t)
    .catch(()=>document.getElementById('spot_filter_status').textContent='Failed');
}
fetch('/get_cluster_spot_filter').then(r=>r.text()).then(t=>{
  const f = Number(t);
  document.getElementById('spot_ja').checked = !!(f & 1);
  document.getElementById('spot_hist').checked = !!(f & 2);
  document.getElementById('spot_port').checked = !!(f & 4);
}).catch(()=>{});
function updateBandmapLifetime() {
  const input = document.getElementById('bandmap_lifetime');
  const value = encodeURIComponent(input.value);
  fetch(`/set_bandmap_lifetime?minutes=${value}`)
    .then(res => res.text().then(text => ({ok: res.ok, text})))
    .then(result => {
      const status = document.getElementById("status");
      status.innerText = result.text;
      status.className = result.ok ? "saved" : "error";
    });
}

function updateSetting(index) {
  const input = document.getElementById('edit_' + index);
  const value = encodeURIComponent(input.value);
  fetch(`/set_edit?index=${index}&value=${value}`)
    .then(res => res.text())
    .then(msg => {
      document.getElementById("status").innerText = msg;
      if (Number(index) === 6) input.value = "";
    });
}

document.addEventListener("DOMContentLoaded", () => {
  fetch('/call_stack_mode')
    .then(res => res.text())
    .then(value => {
      document.getElementById('call_stack_mode').checked = value.trim() === '1';
    });
  document.getElementById('call_stack_mode').addEventListener('change', function() {
    fetch(`/set_call_stack_mode?enabled=${this.checked ? 1 : 0}`)
      .then(res => res.text())
      .then(msg => { document.getElementById('status').innerText = msg; });
  });
  fetch('/clock_display_mode')
    .then(res => res.text())
    .then(mode => {
      const item = document.querySelector(`input[name="clockMode"][value="${mode.trim()}"]`);
      if (item) item.checked = true;
    });
  document.querySelectorAll('input[name="clockMode"]').forEach(item => {
    item.addEventListener('change', function() {
      fetch(`/set_clock_display_mode?mode=${this.value}`)
        .then(res => res.text())
        .then(msg => { document.getElementById('status').innerText = msg; });
    });
  });
  const inputs = document.querySelectorAll("input[type=text], input[type=password]");
  inputs.forEach(input => {
    input.addEventListener("keydown", function(event) {
      if (event.key === "Enter") {
        event.preventDefault();
        const index = this.dataset.index;
        updateSetting(index);
      }
    });
  });
});
</script>
</body>
</html>
)rawliteral";


static const char rigs_page_header[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>DVPlogger RIG Settings</title>
  <style>
    body { font-family: sans-serif; margin: 20px; }
    input[type="text"] { width: min(70%, 48em); padding: 8px; margin: 5px 0; font-size:16px; }
    button { min-height: 42px; margin: 4px; }
    label { display: block; margin-top: 10px; font-weight: bold; }
    .setting { margin-bottom: 15px; }
  </style>
</head>
<body>
  <h2>DVPlogger RIG Settings</h2>
<p>Separated args by ,(comma)</p>
<ul>
  <li><strong>CW:<em>port</em></strong> CW key output:
    0=LED/GPIO, 1=KEY1, 2=KEY2, 3=USB DTR, 4=USB RTS.
    For USB rigs, select the line matching the rig's PC KEYING setting.</li>
  <li><strong>FSK:<em>port</em></strong> RTTY FSK key output:
    0=LED/GPIO, 1=KEY1, 2=KEY2, 3=USB DTR, 4=USB RTS.
    CW and FSK are independent. If omitted, FSK uses the CW port for backward compatibility.</li>
  <li><strong>RP:<em>0|1</em></strong> per-rig RTTY polarity:
    0=normal, 1=reverse. If omitted, the legacy/global <code>rttyinvert</code> setting is used.</li>
  <li><strong>PTT:<em>0..4</em></strong> additional PTT method:
    0/1=don't care (none), 2=CAT/CI-V, 3=USB DTR, 4=USB RTS.<br>
    Hardware MIC/PTT is independent of this setting:
    Radio0&rarr;PTT1, Radio1&rarr;PTT2, Radio2&rarr;PTT3.
    Therefore <code>PTT:2</code> means hardware PTT plus CAT/CI-V PTT.</li>
  <li><strong>T:<em>0..5</em></strong> antenna tuner control:
    0=disabled/legacy Alt-T, 1=KEY1, 2=KEY2, 3=USB DTR, 4=USB RTS,
    5=rig internal tuner by CAT/CI-V.</li>
  <li><strong>SWR:<em>ratio x 100</em></strong> automatic tune threshold.
    For example <code>SWR:200</code> means 2.00:1. Omit or use 0 to disable automatic action.</li>
  <li><strong>TH:<em>milliseconds</em></strong> external tuner contact hold time
    (500..3000, default 1500).</li>
  <li><strong>NP:<em>0|1</em></strong> normal periodic CAT/CI-V polling:
    0=enabled (default), 1=disabled. Existing Yaesu query queues are left intact.
    After a DVPlogger frequency/mode SET, one confirmation readback is allowed
    in the corresponding existing interval-query slot.</li>
  <li><strong>B:<em>baudrate</em></strong></li>
  <li><strong>P:<em>catport_number</em></strong> ((-2:Manual) ‑1:USB, 1:Bluetooth, 2:CI‑V, 3:CAT, 4:CAT2)</li>
  <li><strong>ADR:<em>CI‑V_address</em></strong></li>
  <li><strong>NAME:<em>rig_name</em></strong></li>
  <li><strong>XVTR:<em>transverter_frequencies</em></strong> Frequencies joined by `_` from index 0: IFlo_0 IFhi_0 RFlo_0 RFhi_0 IFlo_1 …</li>
  <li><strong>R:<em>CAT_reverse_polarity</em></strong> (0/1)</li>
  <li><strong>BM:<em>band_mask</em></strong> in HEX (0 = enabled, 1 = disabled)<br>
    <strong>Typical values:</strong><br>
    0xFE00 &nbsp; Binary: 1111 1110 0000 0000 &nbsp; = 1.8/3.5/7/14/21/28/50/144/430 MHz (WARC excluded)<br>
    0xFFC0 &nbsp; Binary: 1111 1111 1100 0000 &nbsp; = 1.8/3.5/7/14/21/28 MHz (WARC excluded)<br>
    0xF07F &nbsp; Binary: 1111 0000 0111 1111 &nbsp; = 144/430/1200/2400/5600 MHz
  </li>
  <li><strong>TP:<em>cat_type</em>_<em>rig_type</em></strong><br>
    <strong>cat_type</strong> (CAT protocol/transport handler):<br>
    0 ICOM CI-V, 1 Yaesu New CAT, 2 Kenwood CAT, 3 Manual (No CAT),
    4 Yaesu Old CAT, 5 Elecraft KX, 6 Yaesu FT-817/818, 7 QRP Labs QMX USB CAT,
    8 ATS Mini USB remote protocol<br>
    <strong>rig_type</strong> (model-specific behavior):<br>
    0 IC-705, 1 IC-9700, 2 Yaesu, 3 Kenwood, 4 Manual,
    5 IC-7300, 6 Elecraft KX, 7 Xiegu X6100, 8 QRP Labs QMX, 9 ATS Mini<br>
    <strong>Typical combinations:</strong>
    IC-705 = TP:0_0, IC-9700 = TP:0_1, IC-7300 = TP:0_5,
    Yaesu New = TP:1_2, Yaesu Old = TP:4_2, FT-817/818 = TP:6_2,
    Kenwood = TP:2_3, Elecraft KX = TP:5_6, X6100 = TP:0_7,
    Manual = TP:3_4, QMX = TP:7_8, ATS Mini = TP:8_9
  </li>
</ul>
<h3>CW / RTTY example</h3>
<p><code>CW:4,FSK:3,PTT:2,RP:0</code> means CW=USB RTS, RTTY FSK=USB DTR,
RADIO-associated hardware PTT + CAT/CI-V PTT, and normal RTTY polarity.</p>
<p>If MARK/SPACE polarity is reversed, change <code>RP:0</code> to <code>RP:1</code>.</p>
<p>Press Enter or tap Apply beside an input box to reflect changes.</p>
<p><a href="/" >go back to Home</a></p>
<button type="button" onclick="saveRigs();">Save RIGs</button>
<button type="button" onclick="loadRigs();">Load RIGs</button>
  <form id="settingsForm">
)rawliteral";

static const char rigs_page_footer[] PROGMEM = R"rawliteral(
  </form>
  <p id="status"></p>
<script>
let rigsDirty = false;
let rigUpdateInProgress = false;

function setRigStatus(message, state) {
  const status = document.getElementById("status");
  status.textContent = message;
  status.className = state || "";
}

async function updateBandmapLifetime() {
  const input = document.getElementById('bandmap_lifetime');
  const value = encodeURIComponent(input.value);
  fetch(`/set_bandmap_lifetime?minutes=${value}`)
    .then(res => res.text().then(text => ({ok: res.ok, text})))
    .then(result => {
      const status = document.getElementById("status");
      status.innerText = result.text;
      status.className = result.ok ? "saved" : "error";
    });
}

async function updateSetting(index) {
  const input = document.getElementById('edit_' + index);
  if (!input || rigUpdateInProgress) return;

  const requested = input.value;
  rigUpdateInProgress = true;
  input.disabled = true;
  try {
    const params = new URLSearchParams({
      index: String(index),
      value: requested
    });
    const res = await fetch(`/rig_edit?${params.toString()}`, { cache: 'no-store' });
    const canonical = await res.text();
    if (!res.ok) throw new Error(canonical || `HTTP ${res.status}`);

    // rig_spec[] is the single source of truth.  Always show the string
    // regenerated from the RAM structure, never a browser-only edit.
    input.value = canonical;
    input.dataset.canonical = canonical;
    rigsDirty = true;
    setRigStatus(`RIG ${index} updated in RAM (not saved yet).`, "dirty");
  } catch (error) {
    // Keep the browser field consistent with the unchanged RAM setting when
    // the update is rejected (for example, a duplicate NAME).
    if (input.dataset.canonical !== undefined) {
      input.value = input.dataset.canonical;
    }
    setRigStatus(`Update failed: ${error.message}`, "error");
  } finally {
    rigUpdateInProgress = false;
    input.disabled = false;
    input.focus();
    input.select();
  }
}

async function saveRigs() {
  if (rigUpdateInProgress) {
    setRigStatus("RIG update is still in progress. Press Save again after it completes.", "error");
    return;
  }
  try {
    const res = await fetch('/save_rigs', { cache: 'no-store' });
    const msg = await res.text();
    if (!res.ok) throw new Error(msg || `HTTP ${res.status}`);
    rigsDirty = false;
    setRigStatus(msg, "saved");
  } catch (error) {
    setRigStatus(`Save failed: ${error.message}`, "error");
  }
}

async function loadRigs() {
  try {
    const res = await fetch('/load_rigs', { cache: 'no-store' });
    const msg = await res.text();
    if (!res.ok) throw new Error(msg || `HTTP ${res.status}`);
    rigsDirty = false;
    setRigStatus(msg, "saved");
    setTimeout(() => location.reload(), 200);
  } catch (error) {
    setRigStatus(`Load failed: ${error.message}`, "error");
  }
}

window.addEventListener('beforeunload', event => {
  if (!rigsDirty) return;
  event.preventDefault();
  event.returnValue = '';
});
document.addEventListener("DOMContentLoaded", () => {
  const inputs = document.querySelectorAll("input[type=text]");
  inputs.forEach(input => {
    if (input.id && input.id.startsWith("edit_")) {
      input.dataset.canonical = input.value;
    }
    input.addEventListener("keydown", function(event) {
      if (event.key === "Enter") {
        event.preventDefault();
        const index = this.dataset.index;
        updateSetting(index);
      }
    });
  });
});
</script>
</body>
</html>
)rawliteral";

const char *example_input_html = R"rawliteral(
<div class="setting">
  <label for="edit_%d">%s</label>
  <input type="%s" id="edit_%d" data-index="%d" value="%s" maxlength="%d"
    enterkeyhint="done" autocomplete="off" spellcheck="false" %s>
  <button type="button" onclick="updateSetting(%d)">Apply</button>
</div>
)rawliteral";


const char *pattern_upper = "oninput=\"this.value = this.value.toUpperCase()\"";
const char *pattern_no_space = "oninput=\"this.value = this.value.replace(/[ \\t]/g,'')\"";



// また組み合わせパターン
const char *pattern_both = 
  "oninput=\"this.value = this.value.toUpperCase().replace(/[^A-Z0-9\\/]/g,'')\"";


// settings_page_htmlとexample_input_html は前述の定数文字列

static const char contests_page_header[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="ja"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DVPlogger コンテスト設定</title>
<style>
body{font-family:sans-serif;margin:18px;max-width:1250px}
table{border-collapse:collapse;width:100%;margin:12px 0 24px}
th,td{border:1px solid #aaa;padding:6px;text-align:left;vertical-align:middle}
tr.current{font-weight:bold;background:#e8f3ff}
input{box-sizing:border-box;padding:5px;font-size:.95em;width:100%;min-width:9em}
button{padding:5px 10px;white-space:nowrap}.dupe-ok{color:#075f16;font-weight:bold}.dupe-ng{color:#9b1c1c;font-weight:bold}
#status{min-height:1.4em;font-weight:bold}.note{font-size:.9em}.name{white-space:nowrap}
.contest-wrap{overflow-x:auto;width:100%}.contest-table{table-layout:fixed;min-width:1180px}
.contest-table .col-id{width:38px}.contest-table .col-name{width:220px}.contest-table .col-dupe{width:80px}
.contest-table .col-f1{width:175px}.contest-table .col-f2,.contest-table .col-f3{width:135px}
.contest-table .col-f5{width:160px}.contest-table .col-exch{width:145px}
.contest-name-field{display:flex;align-items:center;gap:8px;white-space:nowrap}.contest-name-field .name-text{flex:1;min-width:0}
.nav-links{display:flex;gap:1rem;align-items:center;margin:.2rem 0 1rem}.nav-links a{white-space:nowrap}
.user-table{table-layout:fixed;min-width:1200px}
.user-table .col-user-name{width:220px}.user-table .col-msg{width:175px}
.user-table .col-exch{width:150px}.user-table .col-dupe{width:110px}
.user-name-field{display:flex;align-items:center;gap:4px;white-space:nowrap}
.user-name-field input{min-width:0;flex:1}
.guide{max-width:1000px;border:1px solid #bbb;border-radius:8px;padding:12px 16px;margin:12px 0;background:#fafafa}.guide h3{margin:.4rem 0}.guide ul{margin:.5rem 0;padding-left:1.4rem}.warn{background:#fff4d6;border-left:5px solid #d29a00;padding:8px 12px;margin:10px 0}.help{max-width:900px}.help th:first-child,.help td:first-child{white-space:nowrap}.examples code{white-space:nowrap}
</style></head><body><h2>コンテスト設定</h2>
<nav class="nav-links"><a href="/">ホーム</a><a href="/op">運用画面</a><a href="/bandmap">バンドマップ</a><a href="/contests?lang=en">English</a></nav>
<p>現在選択中: <strong>%CURRENT_CONTEST%</strong></p>
<p class="note"><strong>%SD_STATUS%</strong><br>直前の処理: %LAST_STATUS%</p><p id="status"></p>
<div class="guide"><h3>このページの使い方</h3>
<ul><li>参加するコンテストの行で、必要に応じてCWメッセージと送出ナンバーを編集します。</li>
<li>コンテスト名の右にある「選択して保存」を押すと、その行の設定をSDカードの <code>/CONTEST.TXT</code> に保存し、直ちにそのコンテストへ切り替えます。</li>
<li>コンテストを切り替えると、選択したコンテスト名に対応する過去QSOだけを使ってデュープ・マルチと連番を再構築します。複数コンテストを往復して運用できます。</li>
<li><strong>Ctrl-2</strong>：登録されているコンテストを順番に切り替えます。</li>
<li><strong>Ctrl-Shift-2</strong>：現在のコンテストと直前に使用していたコンテストを交互に切り替えます。2つのコンテストを並行して運用するときに便利です。</li></ul>
<p class="note"><strong>Web画面とキーボードの設定は共通です。</strong>どちらから切り替えても、そのコンテスト用のCWメッセージ、送出ナンバー、連番が復元され、デュープ・マルチ情報が再構築されます。</p>
<div class="warn"><strong>コンテスト内／外の区別：</strong>通常QSOをコンテスト集計から除外したいときは、端末のコール欄に <code>OFFCONTEST</code> と入力します。再び現在のコンテストへ戻すときは <code>ONCONTEST</code> と入力します。OFFCONTEST中のQSOはRemarksに区別情報が記録され、コンテスト別のデュープ集計から除外されます。</div>
<p class="note"><strong>選び方の目安：</strong><code>NOMULTI</code> はマルチを使用しない一般QSO向けです。交換ナンバー形式が近い既定コンテストを選ぶか、一覧にない場合は下の「ユーザー定義コンテスト」を使用してください。</p></div>
<div class="contest-wrap"><table class="contest-table"><colgroup>
<col class="col-id"><col class="col-name"><col class="col-dupe">
<col class="col-f1"><col class="col-f2"><col class="col-f3"><col class="col-f5">
<col class="col-exch"></colgroup>
<thead><tr><th>ID</th><th>コンテスト／選択</th><th>デュープ規則</th><th>CW F1（CQ）</th><th>CW F2</th><th>CW F3</th><th>CW F5</th><th>送出ナンバー</th></tr></thead><tbody>
)rawliteral";

static const char contests_page_footer[] PROGMEM = R"rawliteral(
</tbody></table></div><h3>ユーザー定義コンテスト（.MD）</h3>
<div class="guide"><p>CTESTWIN等のMD定義ファイルを本体トップページのFile Uploadから、8.3形式の <code>FILENAME.MD</code> としてSDカードへアップロードして使用します。</p>
<ul><li>ファイル名欄には <code>User</code> と <code>.MD</code> を除いた部分だけを入力します。例：<code>TOKYO.MD</code> なら <code>TOKYO</code>。</li>
<li>2行は独立した切替枠です。別々のMDファイルとCWメッセージを保存し、ボタン一つで切り替えられます。</li>
<li>MDファイルが見つからない場合でも、マルチなしのコンテストとして開始できます。デュープ規則は左のチェック欄で指定します。</li></ul></div>
<div class="contest-wrap"><table class="user-table"><colgroup>
<col class="col-user-name"><col class="col-dupe"><col class="col-msg"><col class="col-msg"><col class="col-msg"><col class="col-msg"><col class="col-exch">
</colgroup><thead><tr><th>MDファイル名／選択</th><th>CW／Phoneデュープ</th><th>CW F1（CQ）</th><th>CW F2</th><th>CW F3</th><th>CW F5</th><th>送出ナンバー</th></tr></thead><tbody>
<tr%USER1_CLASS%>
<td><form id="user_contest_form_1" method="GET" action="/select_user_contest"><input type="hidden" name="lang" value="%LANG%"><input type="hidden" name="slot" value="0"></form><div class="user-name-field"><span>User</span><input form="user_contest_form_1" name="filename" maxlength="8" value="%USER1_FILENAME%" placeholder="PRESET1" oninput="this.value=this.value.toUpperCase().replace(/[^A-Z0-9_-]/g,'')"><button form="user_contest_form_1" type="submit">%USER1_ACTION%</button></div></td>
<td><label><input form="user_contest_form_1" type="checkbox" name="dupe_separate" value="1" %USER1_DUPE_CHECKED% style="width:auto;min-width:0"> CWとPhoneを別交信として許可</label></td>
<td><input form="user_contest_form_1" name="f1" maxlength="30" value="%USER1_F1%"></td><td><input form="user_contest_form_1" name="f2" maxlength="30" value="%USER1_F2%"></td><td><input form="user_contest_form_1" name="f3" maxlength="30" value="%USER1_F3%"></td><td><input form="user_contest_form_1" name="f5" maxlength="30" value="%USER1_F5%"></td><td><input form="user_contest_form_1" name="exch" maxlength="17" value="%USER1_EXCH%"></td></tr>
<tr%USER2_CLASS%>
<td><form id="user_contest_form_2" method="GET" action="/select_user_contest"><input type="hidden" name="lang" value="%LANG%"><input type="hidden" name="slot" value="1"></form><div class="user-name-field"><span>User</span><input form="user_contest_form_2" name="filename" maxlength="8" value="%USER2_FILENAME%" placeholder="PRESET2" oninput="this.value=this.value.toUpperCase().replace(/[^A-Z0-9_-]/g,'')"><button form="user_contest_form_2" type="submit">%USER2_ACTION%</button></div></td>
<td><label><input form="user_contest_form_2" type="checkbox" name="dupe_separate" value="1" %USER2_DUPE_CHECKED% style="width:auto;min-width:0"> CWとPhoneを別交信として許可</label></td>
<td><input form="user_contest_form_2" name="f1" maxlength="30" value="%USER2_F1%"></td><td><input form="user_contest_form_2" name="f2" maxlength="30" value="%USER2_F2%"></td><td><input form="user_contest_form_2" name="f3" maxlength="30" value="%USER2_F3%"></td><td><input form="user_contest_form_2" name="f5" maxlength="30" value="%USER2_F5%"></td><td><input form="user_contest_form_2" name="exch" maxlength="17" value="%USER2_EXCH%"></td></tr>
</tbody></table></div>
<p class="note"><code>/FILENAME.MD</code> がない場合はマルチチェックなしで開始しますが、デュープチェックは有効です。ファイル名に使用できる文字は A-Z、0-9、_、- です。</p>

<h3>CWメッセージのマクロ</h3>
<p class="note"><strong>送出ナンバー</strong>欄には、実際に送る値（例：<code>11</code>、<code>1115</code>）を入力します。CWメッセージ中の <code>$W</code> がこの値へ展開されます。数字の短縮送信はDVPlogger本体のCW数字短縮設定に従います。</p>
<table class="help"><thead><tr><th>マクロ</th><th>展開内容</th></tr></thead><tbody>
<tr><td><code>$I</code></td><td>自局コールサイン</td></tr>
<tr><td><code>$C</code></td><td>相手局コールサイン</td></tr>
<tr><td><code>$U</code></td><td>CW／Digital時の <code>CQ</code></td></tr>
<tr><td><code>$T</code></td><td>CW／Digital時の <code>TEST</code></td></tr>
<tr><td><code>$A</code></td><td>CW／Digital時の <code>TU</code></td></tr>
<tr><td><code>$V</code></td><td>送信RST。CWでは通常 <code>5NN</code> に短縮</td></tr>
<tr><td><code>$W</code></td><td>この表の「送出ナンバー」欄</td></tr>
<tr><td><code>$P</code></td><td>バンドごとの電力コード</td></tr>
<tr><td><code>$J</code></td><td>本体設定の自局JCC／JCG番号</td></tr>
<tr><td><code>$S</code></td><td>現在の通しQSO番号</td></tr>
<tr><td><code>$Q</code></td><td>バンド別の次の連番（3桁）</td></tr>
<tr><td><code>$N</code></td><td>オペレータ名</td></tr>
</tbody></table>

<h3>設定例</h3>
<table class="help examples"><thead><tr><th>キー</th><th>入力例</th><th>送信例</th></tr></thead><tbody>
<tr><td>F1</td><td><code>$U $T DE $I $I $T</code></td><td><code>CQ TEST DE JK1DVP JK1DVP TEST</code></td></tr>
<tr><td>F2</td><td><code>$C $V $W</code></td><td><code>JA1ABC 5NN 1115</code></td></tr>
<tr><td>F3</td><td><code>$A $I $T</code></td><td><code>TU JK1DVP TEST</code></td></tr>
<tr><td>F5</td><td><code>$C $V$W</code></td><td><code>JA1ABC 5NN1115M</code></td></tr>
</tbody></table>
<p class="note">メッセージ中の空白は語間として送信されます。<code>$V$W</code> のように、マクロを空白なしで連結することもできます。</p>
</body></html>
)rawliteral";


static const char contests_page_header_en[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DVPlogger Contest Settings</title>
<style>
body{font-family:sans-serif;margin:18px;max-width:1250px}table{border-collapse:collapse;width:100%;margin:12px 0 24px}th,td{border:1px solid #aaa;padding:6px;text-align:left;vertical-align:middle}tr.current{font-weight:bold;background:#e8f3ff}input{box-sizing:border-box;padding:5px;font-size:.95em;width:100%;min-width:9em}button{padding:5px 10px;white-space:nowrap}.dupe-ok{color:#075f16;font-weight:bold}.dupe-ng{color:#9b1c1c;font-weight:bold}#status{min-height:1.4em;font-weight:bold}.note{font-size:.9em}.name{white-space:nowrap}.contest-wrap{overflow-x:auto;width:100%}.contest-table{table-layout:fixed;min-width:1180px}.contest-table .col-id{width:38px}.contest-table .col-name{width:220px}.contest-table .col-dupe{width:80px}.contest-table .col-f1{width:175px}.contest-table .col-f2,.contest-table .col-f3{width:135px}.contest-table .col-f5{width:160px}.contest-table .col-exch{width:145px}.contest-name-field{display:flex;align-items:center;gap:8px;white-space:nowrap}.contest-name-field .name-text{flex:1;min-width:0}.nav-links{display:flex;gap:1rem;align-items:center;margin:.2rem 0 1rem}.nav-links a{white-space:nowrap}.user-table{table-layout:fixed;min-width:1200px}.user-table .col-user-name{width:220px}.user-table .col-msg{width:175px}.user-table .col-exch{width:150px}.user-table .col-dupe{width:110px}.user-name-field{display:flex;align-items:center;gap:4px;white-space:nowrap}.user-name-field input{min-width:0;flex:1}.guide{max-width:1000px;border:1px solid #bbb;border-radius:8px;padding:12px 16px;margin:12px 0;background:#fafafa}.guide h3{margin:.4rem 0}.guide ul{margin:.5rem 0;padding-left:1.4rem}.warn{background:#fff4d6;border-left:5px solid #d29a00;padding:8px 12px;margin:10px 0}.help{max-width:900px}.help th:first-child,.help td:first-child{white-space:nowrap}.examples code{white-space:nowrap}
</style></head><body><h2>Contest Settings</h2>
<nav class="nav-links"><a href="/">Home</a><a href="/op">Operation</a><a href="/bandmap">Band map</a><a href="/contests?lang=ja">日本語</a></nav>
<p>Current contest: <strong>%CURRENT_CONTEST%</strong></p>
<p class="note"><strong>%SD_STATUS%</strong><br>Last action: %LAST_STATUS%</p><p id="status"></p>
<div class="guide"><h3>How to use this page</h3><ul>
<li>Edit the CW messages and sent exchange in the desired contest row when necessary.</li>
<li>Press “Select &amp; Save” to save the row to <code>/CONTEST.TXT</code> on the SD card and immediately switch contests.</li>
<li>When switching, DVPlogger rebuilds dupe, multiplier and serial-number information from QSOs tagged with that contest name. You can move back and forth between several contests.</li>
<li><strong>Ctrl-2</strong>: cycle through registered contests.</li>
<li><strong>Ctrl-Shift-2</strong>: toggle between the current and previously used contest; useful for operating two contests in parallel.</li></ul>
<p class="note"><strong>Web and keyboard settings are shared.</strong> Either method restores the contest-specific CW messages, sent exchange and serial number, then rebuilds dupe and multiplier information.</p>
<div class="warn"><strong>Contest / non-contest QSOs:</strong> Enter <code>OFFCONTEST</code> in the callsign field to exclude ordinary QSOs from contest scoring. Enter <code>ONCONTEST</code> to return to the active contest. OFFCONTEST QSOs are marked in Remarks and excluded from contest-specific dupe counting.</div>
<p class="note"><strong>Selection hint:</strong> <code>NOMULTI</code> is suitable for ordinary QSOs without multipliers. Select a built-in contest with a similar exchange, or use a User-defined contest below.</p></div>
<div class="contest-wrap"><table class="contest-table"><colgroup><col class="col-id"><col class="col-name"><col class="col-dupe"><col class="col-f1"><col class="col-f2"><col class="col-f3"><col class="col-f5"><col class="col-exch"></colgroup>
<thead><tr><th>ID</th><th>Contest / Select</th><th>Dupe rule</th><th>CW F1 (CQ)</th><th>CW F2</th><th>CW F3</th><th>CW F5</th><th>Sent exchange</th></tr></thead><tbody>
)rawliteral";

static const char contests_page_footer_en[] PROGMEM = R"rawliteral(
</tbody></table></div><h3>User-defined contests (.MD)</h3>
<div class="guide"><p>Upload a CTESTWIN-compatible MD definition file from File Upload on the home page. Store it on the SD card as an 8.3 filename such as <code>FILENAME.MD</code>.</p><ul>
<li>Enter only the part between <code>User</code> and <code>.MD</code>. Example: enter <code>TOKYO</code> for <code>TOKYO.MD</code>.</li>
<li>The two rows are independent presets. Each can store a different MD file and CW messages for one-button switching.</li>
<li>If the MD file is missing, DVPlogger can still start the contest without multiplier checking. Set the dupe rule using the checkbox.</li></ul></div>
<div class="contest-wrap"><table class="user-table"><colgroup><col class="col-user-name"><col class="col-dupe"><col class="col-msg"><col class="col-msg"><col class="col-msg"><col class="col-msg"><col class="col-exch"></colgroup>
<thead><tr><th>MD filename / Select</th><th>CW/Phone dupe</th><th>CW F1 (CQ)</th><th>CW F2</th><th>CW F3</th><th>CW F5</th><th>Sent exchange</th></tr></thead><tbody>
<tr%USER1_CLASS%><td><form id="user_contest_form_1" method="GET" action="/select_user_contest"><input type="hidden" name="lang" value="%LANG%"><input type="hidden" name="slot" value="0"></form><div class="user-name-field"><span>User</span><input form="user_contest_form_1" name="filename" maxlength="8" value="%USER1_FILENAME%" placeholder="PRESET1" oninput="this.value=this.value.toUpperCase().replace(/[^A-Z0-9_-]/g,'')"><button form="user_contest_form_1" type="submit">%USER1_ACTION%</button></div></td><td><label><input form="user_contest_form_1" type="checkbox" name="dupe_separate" value="1" %USER1_DUPE_CHECKED% style="width:auto;min-width:0"> Allow separate CW and Phone QSOs</label></td><td><input form="user_contest_form_1" name="f1" maxlength="30" value="%USER1_F1%"></td><td><input form="user_contest_form_1" name="f2" maxlength="30" value="%USER1_F2%"></td><td><input form="user_contest_form_1" name="f3" maxlength="30" value="%USER1_F3%"></td><td><input form="user_contest_form_1" name="f5" maxlength="30" value="%USER1_F5%"></td><td><input form="user_contest_form_1" name="exch" maxlength="17" value="%USER1_EXCH%"></td></tr>
<tr%USER2_CLASS%><td><form id="user_contest_form_2" method="GET" action="/select_user_contest"><input type="hidden" name="lang" value="%LANG%"><input type="hidden" name="slot" value="1"></form><div class="user-name-field"><span>User</span><input form="user_contest_form_2" name="filename" maxlength="8" value="%USER2_FILENAME%" placeholder="PRESET2" oninput="this.value=this.value.toUpperCase().replace(/[^A-Z0-9_-]/g,'')"><button form="user_contest_form_2" type="submit">%USER2_ACTION%</button></div></td><td><label><input form="user_contest_form_2" type="checkbox" name="dupe_separate" value="1" %USER2_DUPE_CHECKED% style="width:auto;min-width:0"> Allow separate CW and Phone QSOs</label></td><td><input form="user_contest_form_2" name="f1" maxlength="30" value="%USER2_F1%"></td><td><input form="user_contest_form_2" name="f2" maxlength="30" value="%USER2_F2%"></td><td><input form="user_contest_form_2" name="f3" maxlength="30" value="%USER2_F3%"></td><td><input form="user_contest_form_2" name="f5" maxlength="30" value="%USER2_F5%"></td><td><input form="user_contest_form_2" name="exch" maxlength="17" value="%USER2_EXCH%"></td></tr></tbody></table></div>
<p class="note">If <code>/FILENAME.MD</code> is not found, the contest starts without multiplier checking, while dupe checking remains enabled. Valid filename characters are A-Z, 0-9, _ and -.</p>
<h3>CW message macros</h3><p class="note">Enter the value actually sent (for example <code>11</code> or <code>1115</code>) in “Sent exchange”. <code>$W</code> expands to this value. Abbreviated CW numerals follow the DVPlogger CW-number setting.</p>
<table class="help"><thead><tr><th>Macro</th><th>Expansion</th></tr></thead><tbody>
<tr><td><code>$I</code></td><td>Your callsign</td></tr><tr><td><code>$C</code></td><td>Other station's callsign</td></tr><tr><td><code>$U</code></td><td><code>CQ</code> in CW/Digital modes</td></tr><tr><td><code>$T</code></td><td><code>TEST</code> in CW/Digital modes</td></tr><tr><td><code>$A</code></td><td><code>TU</code> in CW/Digital modes</td></tr><tr><td><code>$V</code></td><td>Sent RST; normally shortened to <code>5NN</code> in CW</td></tr><tr><td><code>$W</code></td><td>Sent exchange in this table</td></tr><tr><td><code>$P</code></td><td>Band-specific power code</td></tr><tr><td><code>$J</code></td><td>Your JCC/JCG number from settings</td></tr><tr><td><code>$S</code></td><td>Current overall QSO serial number</td></tr><tr><td><code>$Q</code></td><td>Next band-specific serial number (3 digits)</td></tr><tr><td><code>$N</code></td><td>Operator name</td></tr></tbody></table>
<h3>Examples</h3><table class="help examples"><thead><tr><th>Key</th><th>Input</th><th>Sent text</th></tr></thead><tbody><tr><td>F1</td><td><code>$U $T DE $I $I $T</code></td><td><code>CQ TEST DE JK1DVP JK1DVP TEST</code></td></tr><tr><td>F2</td><td><code>$C $V $W</code></td><td><code>JA1ABC 5NN 1115</code></td></tr><tr><td>F3</td><td><code>$A $I $T</code></td><td><code>TU JK1DVP TEST</code></td></tr><tr><td>F5</td><td><code>$C $V$W</code></td><td><code>JA1ABC 5NN1115M</code></td></tr></tbody></table>
<p class="note">Spaces in a message are sent as word spaces. Macros may also be concatenated without spaces, as in <code>$V$W</code>.</p></body></html>
)rawliteral";

struct ContestWebPreset {
  bool used;
  char name[LEN_CONTEST_NAME + 1];
  char f1[LEN_CWMSG_WINDOW + 1];
  char f2[LEN_CWMSG_WINDOW + 1];
  char f3[LEN_CWMSG_WINDOW + 1];
  char f5[LEN_CWMSG_WINDOW + 1];
  char exch[LEN_SENT_EXCH_WINDOW + 1];
  bool dupe_separate;
  bool extended;
  char extra_cw[3][LEN_CWMSG_WINDOW + 1]; // F4,F6,F7
  char rtty[N_CWMSG][LEN_CWMSG_WINDOW + 1];
};
static ContestWebPreset contest_defaults;
static bool contest_defaults_valid = false;
static void capture_contest_messages(ContestWebPreset &p);
static void set_current_contest_messages(const ContestWebPreset &p);
void capture_default_contest_messages() {
  capture_contest_messages(contest_defaults);
  contest_defaults_valid = true;
}
const char *default_contest_setting_value(const char *value) {
  if (!contest_defaults_valid) return value;
  if (value == plogw->sent_exch + 2) return contest_defaults.exch;
  const char *cw[] = {contest_defaults.f1, contest_defaults.f2,
    contest_defaults.f3, contest_defaults.extra_cw[0], contest_defaults.f5,
    contest_defaults.extra_cw[1], contest_defaults.extra_cw[2]};
  for (int i=0;i<N_CWMSG;++i) {
    if (value == plogw->cw_msg[i]+2) return cw[i];
    if (value == plogw->rtty_msg[i]+2) return contest_defaults.rtty[i];
  }
  return value;
}

// Only historical User Contest masks are needed in the per-QSO rebuild path.
// 0=absent, 1=combined CW/Phone, 2=separate. Indexed by persistent runtime ID.
static uint8_t contest_user_masks[USER_MD_RUNTIME_ID_LAST - USER_MD_RUNTIME_ID_FIRST + 1];
static char contest_exch_name[LEN_CONTEST_NAME + 1];
static char contest_exch_value[LEN_SENT_EXCH_WINDOW + 1];
static bool contest_exch_cached = false, contest_exch_found = false;
// One bounded row on the stack, not a permanent image of the entire file.
static constexpr size_t CONTEST_ROW_BYTES = 512;
static ContestWebPreset contest_web_scratch;
static ContestWebPreset *contest_web_pending_save = NULL;
static bool contest_web_presets_loaded = false;
static constexpr int N_USER_CONTEST_SLOTS = 2;
static char contest_web_user_slot[N_USER_CONTEST_SLOTS][9];
static const char *CONTEST_PRESET_FILE = "/CONTEST.TXT";
static String contest_web_last_status = "No contest action has been received since boot.";
static bool contest_web_file_loaded = false;
static size_t contest_web_file_size = 0;

static bool valid_web_user_md_basename(const String &filename);

static void set_contest_web_status(const String &message) {
  contest_web_last_status = message;
  if (console) console->printf("WEB CONTEST: %s\n", message.c_str());
}

static String contest_web_sd_status() {
  String s = "microSD: ";
  if (SD.cardType() == CARD_NONE) return s + "not mounted / no card";
  s += "mounted, preset=";
  if (SD.exists(CONTEST_PRESET_FILE)) {
    File f = SD.open(CONTEST_PRESET_FILE, FILE_READ);
    if (f) {
      s += CONTEST_PRESET_FILE;
      s += " (";
      s += String(f.size());
      s += " bytes)";
      f.close();
    } else {
      s += "exists but cannot open";
    }
  } else {
    s += "not created yet";
  }
  return s;
}

static void copy_web_value(char *dst, size_t dst_size, const String &src) {
  if (!dst || dst_size == 0) return;
  size_t n = 0;
  while (n + 1 < dst_size && n < src.length()) {
    char c = src.charAt(n);
    dst[n] = (c == '\r' || c == '\n' || c == '\t') ? ' ' : c;
    ++n;
  }
  dst[n] = '\0';
}

static void copy_web_span(char *dst, size_t dst_size,
                          const char *src, size_t src_len) {
  if (!dst || dst_size == 0) return;
  size_t n = 0;
  while (n + 1 < dst_size && n < src_len) {
    const char c = src[n];
    dst[n] = (c == '\r' || c == '\n' || c == '\t') ? ' ' : c;
    ++n;
  }
  dst[n] = '\0';
}

static bool web_span_equals_ignore_case(const char *src, size_t len,
                                        const char *wanted) {
  if (!src || !wanted) return false;
  const size_t wanted_len = strlen(wanted);
  if (len != wanted_len) return false;
  for (size_t i = 0; i < len; ++i) {
    char a = src[i];
    char b = wanted[i];
    if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
    if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
    if (a != b) return false;
  }
  return true;
}

static int web_span_to_int(const char *src, size_t len) {
  size_t i = 0;
  while (i < len && (src[i] == ' ' || src[i] == '\t')) ++i;
  int sign = 1;
  if (i < len && (src[i] == '+' || src[i] == '-')) {
    if (src[i++] == '-') sign = -1;
  }
  int value = 0;
  bool have_digit = false;
  while (i < len && src[i] >= '0' && src[i] <= '9') {
    have_digit = true;
    value = value * 10 + (src[i++] - '0');
  }
  return have_digit ? sign * value : 0;
}

static bool parse_contest_preset_line(const char *line, size_t line_len,
                                      const char *wanted_name,
                                      ContestWebPreset *out) {
  if (!line || !wanted_name || !out) return false;
  if (line_len && line[line_len - 1] == '\r') --line_len;

  size_t tab[16];
  size_t ntabs = 0;
  for (size_t i = 0; i < line_len && ntabs < 16; ++i) {
    if (line[i] == '\t') tab[ntabs++] = i;
  }
  if (ntabs < 3 || tab[0] < 1) return false;
  if (!web_span_equals_ignore_case(line, tab[0], wanted_name)) return false;

  memset(out, 0, sizeof(*out));
  out->used = true;
  copy_web_span(out->name, sizeof(out->name), line, tab[0]);
  copy_web_span(out->f1, sizeof(out->f1),
                line + tab[0] + 1, tab[1] - tab[0] - 1);

  if (ntabs >= 5) {
    copy_web_span(out->f2, sizeof(out->f2),
                  line + tab[1] + 1, tab[2] - tab[1] - 1);
    copy_web_span(out->f3, sizeof(out->f3),
                  line + tab[2] + 1, tab[3] - tab[2] - 1);
    copy_web_span(out->f5, sizeof(out->f5),
                  line + tab[3] + 1, tab[4] - tab[3] - 1);
    if (ntabs >= 6) {
      copy_web_span(out->exch, sizeof(out->exch),
                    line + tab[4] + 1, tab[5] - tab[4] - 1);
      out->dupe_separate =
          web_span_to_int(line + tab[5] + 1,
              (ntabs>6?tab[6]:line_len) - tab[5] - 1) != 0;
      if (ntabs == 16) {
        out->extended = true;
        for (size_t i=0;i<10;++i) {
          char *dest = i<3 ? out->extra_cw[i] : out->rtty[i-3];
          size_t end = i==9 ? line_len : tab[7+i];
          copy_web_span(dest, LEN_CWMSG_WINDOW+1, line+tab[6+i]+1,
                        end-tab[6+i]-1);
        }
      }
    } else {
      copy_web_span(out->exch, sizeof(out->exch),
                    line + tab[4] + 1, line_len - tab[4] - 1);
    }
  } else {
    copy_web_span(out->f3, sizeof(out->f3),
                  line + tab[1] + 1, tab[2] - tab[1] - 1);
    copy_web_span(out->exch, sizeof(out->exch),
                  line + tab[2] + 1, line_len - tab[2] - 1);
  }
  return true;
}

static void initialize_user_contest_slot_defaults() {
  static const char *default_filename[N_USER_CONTEST_SLOTS] = {
    "PRESET1", "PRESET2"
  };
  for (int i = 0; i < N_USER_CONTEST_SLOTS; ++i) {
    if (!contest_web_user_slot[i][0]) {
      strlcpy(contest_web_user_slot[i], default_filename[i],
              sizeof(contest_web_user_slot[i]));
    }
  }
}

// Consume an entire line even when it exceeds the supported row size.
// -1 = overflow or read error; 0 = EOF; 1 = complete row.
static int read_contest_row(File &f, char *line, size_t cap, size_t &len) {
  len=0; bool overflow=false;
  while (f.available()) {
    int c=f.read();
    if (c<0) return -1;
    if (c=='\n') { line[len]=0; return overflow ? -1 : 1; }
    if (len+1<cap) line[len++]=(char)c; else overflow=true;
  }
  line[len]=0;
  if (f.position() < f.size()) return -1; // premature EOF / read failure
  return overflow ? -1 : (len ? 1 : 0);
}
static void parse_user_slot_row(const char *line, size_t line_len) {
  if (line_len && line[line_len-1]=='\r') --line_len;
    for (int i = 0; i < N_USER_CONTEST_SLOTS; ++i) {
      char prefix[16];
      const int prefix_len = snprintf(prefix, sizeof(prefix), "#USER_SLOT%d=", i + 1);
      if (prefix_len <= 0 || (size_t)prefix_len > line_len ||
          memcmp(line, prefix, (size_t)prefix_len) != 0)
        continue;
      const char *value = line + prefix_len;
      size_t value_len = line_len - (size_t)prefix_len;
      while (value_len && (*value == ' ' || *value == '\t')) { ++value; --value_len; }
      while (value_len && (value[value_len - 1] == ' ' || value[value_len - 1] == '\t')) --value_len;
      if (value_len < 1 || value_len > 8) continue;
      bool valid = true;
      for (size_t j = 0; j < value_len; ++j) {
        char c = value[j];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
          valid = false;
          break;
        }
        contest_web_user_slot[i][j] = c;
      }
      if (valid) contest_web_user_slot[i][value_len] = '\0';
      else contest_web_user_slot[i][0] = '\0';
    }
}
static void contest_memdiag(const char *phase) {
  const uint32_t caps=MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT;
  if (console) console->printf("[CONTEST-MEM] %s internal=%u min=%u largest=%u psram=%u mask=%u\n",
    phase,(unsigned)heap_caps_get_free_size(caps),
    (unsigned)heap_caps_get_minimum_free_size(caps),
    (unsigned)heap_caps_get_largest_free_block(caps),
    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
    (unsigned)sizeof(contest_user_masks));
}
static void load_contest_web_presets() {
  if (contest_web_presets_loaded) return;
  contest_web_presets_loaded=true;
  contest_exch_cached=false;
  memset(contest_user_masks,0,sizeof(contest_user_masks));
  memset(contest_web_user_slot,0,sizeof(contest_web_user_slot));
  if (!SD.exists(CONTEST_PRESET_FILE) && SD.exists("/CONTEST.BAK"))
    SD.rename("/CONTEST.BAK",CONTEST_PRESET_FILE);
  // Resolve IDs before opening the row reader (the ID loader can open SD).
  user_md_runtime_id("UserPRESET1",false);
  File f=SD.open(CONTEST_PRESET_FILE,FILE_READ);
  contest_web_file_loaded=!!f;
  contest_web_file_size=f ? f.size() : 0;
  if (f) {
    char line[CONTEST_ROW_BYTES]; size_t len; int rc;
    while ((rc=read_contest_row(f,line,sizeof(line),len))!=0) {
      if (rc<0) { contest_web_file_loaded=false; break; }
      parse_user_slot_row(line,len);
      const char *tab=(const char*)memchr(line,'\t',len);
      if (!tab || tab-line>LEN_CONTEST_NAME || tab==line) continue;
      char name[LEN_CONTEST_NAME+1]; copy_web_span(name,sizeof(name),line,tab-line);
      if (!is_user_md_contest_name(name)) continue;
      uint8_t id=user_md_runtime_id(name,false);
      if (id<USER_MD_RUNTIME_ID_FIRST || id>USER_MD_RUNTIME_ID_LAST) continue;
      // Read only the sixth tab field (mask); older records default to combined.
      unsigned tabs=0; const char *v=nullptr;
      for (size_t i=0;i<len;++i) if (line[i]=='\t' && ++tabs==6) {v=line+i+1;break;}
      if (tabs<3) continue;
      contest_user_masks[id-USER_MD_RUNTIME_ID_FIRST]=v && web_span_to_int(v,line+len-v)!=0 ? 2 : 1;
    }
    f.close();
  }
  initialize_user_contest_slot_defaults();
  if (!contest_web_file_loaded && contest_web_file_size)
    set_contest_web_status("preset scan incomplete (read error or oversized row)");
}
static ContestWebPreset *find_contest_web_preset(const char *name, bool create) {
  if (!name || !*name) return NULL;
  load_contest_web_presets();
  File f=SD.open(CONTEST_PRESET_FILE,FILE_READ);
  bool have=false, complete=true;
  if (f) {
    char line[CONTEST_ROW_BYTES]; size_t len; int rc;
    while ((rc=read_contest_row(f,line,sizeof(line),len))!=0) {
      if (rc<0) {complete=false;break;}
      if (parse_contest_preset_line(line,len,name,&contest_web_scratch)) have=true;
    }
    f.close();
  } else if (SD.exists(CONTEST_PRESET_FILE)) complete=false;
  if (!complete) return NULL;
  if (have) return &contest_web_scratch;
  if (!create) return NULL;
  memset(&contest_web_scratch,0,sizeof(contest_web_scratch));
  contest_web_scratch.used=true;
  strlcpy(contest_web_scratch.name,name,sizeof(contest_web_scratch.name));
  return &contest_web_scratch;
}
void reload_contest_runtime_presets() {
  contest_memdiag("MAKEDUPE before");
  contest_web_presets_loaded=false;
  contest_web_pending_save=NULL;
  load_contest_web_presets();
  contest_memdiag("MAKEDUPE masks loaded");
}
void finish_contest_runtime_presets() { contest_memdiag("MAKEDUPE finished"); }

static bool save_contest_web_presets() {
  if (SD.cardType() == CARD_NONE) {
    set_contest_web_status("save failed: microSD is not mounted");
    return false;
  }
  load_contest_web_presets();
  if (!contest_web_file_loaded && SD.exists(CONTEST_PRESET_FILE)) {
    set_contest_web_status("save refused: CONTEST.TXT not completely readable");
    return false;
  }
  const char *tmp_name = "/CONTEST.NEW";
  const char *bak_name = "/CONTEST.BAK";
  if (SD.exists(tmp_name)) SD.remove(tmp_name);
  File out = SD.open(tmp_name, FILE_WRITE);
  if (!out) {
    set_contest_web_status("save failed: cannot create /CONTEST.NEW");
    return false;
  }

  // Stream old rows to a temporary file. Never replace the original on a
  // read/write error or unsupported row; no total-file-size limit.
  File in=SD.open(CONTEST_PRESET_FILE,FILE_READ);
  bool copy_ok=!!in || !SD.exists(CONTEST_PRESET_FILE);
  if (in) {
    char line[CONTEST_ROW_BYTES]; size_t len; int rc;
    while ((rc=read_contest_row(in,line,sizeof(line),len))!=0) {
      if (rc<0) {copy_ok=false;break;}
      if (len && line[len-1]=='\r') --len;
      bool skip=(len>=12 && (!memcmp(line,"#USER_SLOT1=",12) || !memcmp(line,"#USER_SLOT2=",12)));
      if (!skip && contest_web_pending_save) {
        const char *tab=(const char*)memchr(line,'\t',len);
        if (tab && web_span_equals_ignore_case(line,tab-line,contest_web_pending_save->name)) skip=true;
      }
      if (!skip && (out.write((const uint8_t*)line,len)!=len || out.write((uint8_t)'\n')!=1)) {copy_ok=false;break;}
    }
    in.close();
  }
  if (!copy_ok) {
    out.close(); SD.remove(tmp_name);
    contest_web_pending_save=NULL;
    set_contest_web_status("save refused: preset read/write error or oversized row");
    return false;
  }
  out.printf("#USER_SLOT1=%s\n#USER_SLOT2=%s\n",
             contest_web_user_slot[0], contest_web_user_slot[1]);
  if (contest_web_pending_save) {
    const ContestWebPreset &p = *contest_web_pending_save;
    out.printf("%s\t%s\t%s\t%s\t%s\t%s\t%d",
               p.name, p.f1, p.f2, p.f3, p.f5, p.exch,
               p.dupe_separate ? 1 : 0);
    if (p.extended) {
      for (int i=0;i<3;++i) out.printf("\t%s",p.extra_cw[i]);
      for (int i=0;i<N_CWMSG;++i) out.printf("\t%s",p.rtty[i]);
    }
    out.println();
  }
  out.flush();
  const bool write_failed = out.getWriteError() != 0;
  out.close();
  if (write_failed) {
    SD.remove(tmp_name);
    set_contest_web_status("save refused: preset write error");
    return false;
  }

  if (!SD.exists(CONTEST_PRESET_FILE) && SD.exists(bak_name)) {
    SD.remove(tmp_name);
    set_contest_web_status("save refused: recover CONTEST.BAK first");
    return false;
  }
  if (SD.exists(bak_name)) SD.remove(bak_name);
  if (SD.exists(CONTEST_PRESET_FILE) &&
      !SD.rename(CONTEST_PRESET_FILE, bak_name)) {
    if (SD.exists(tmp_name)) SD.remove(tmp_name);
    set_contest_web_status("save failed: cannot preserve CONTEST.TXT");
    return false;
  }
  if (!SD.rename(tmp_name, CONTEST_PRESET_FILE)) {
    if (SD.exists(bak_name)) SD.rename(bak_name, CONTEST_PRESET_FILE);
    set_contest_web_status("save failed: cannot install CONTEST.TXT");
    return false;
  }
  if (SD.exists(bak_name)) SD.remove(bak_name);

  contest_web_pending_save=NULL;
  contest_web_presets_loaded=false;
  load_contest_web_presets();
  set_contest_web_status(String("saved ")+CONTEST_PRESET_FILE+" ("+String(contest_web_file_size)+" bytes)");
  return true;
}

static void capture_contest_messages(ContestWebPreset &value) {
  ContestWebPreset *p = &value;
  copy_web_span(p->f1, sizeof(p->f1), plogw->cw_msg[0] + 2, strlen(plogw->cw_msg[0] + 2));
  copy_web_span(p->f2, sizeof(p->f2), plogw->cw_msg[1] + 2, strlen(plogw->cw_msg[1] + 2));
  copy_web_span(p->f3, sizeof(p->f3), plogw->cw_msg[2] + 2, strlen(plogw->cw_msg[2] + 2));
  copy_web_span(p->f5, sizeof(p->f5), plogw->cw_msg[4] + 2, strlen(plogw->cw_msg[4] + 2));
  copy_web_span(p->exch, sizeof(p->exch), plogw->sent_exch + 2, strlen(plogw->sent_exch + 2));
  p->dupe_separate = plogw->mask == CW_PH_DUPE_OK;
  p->extended = true;
  const int extra[] = {3,5,6};
  for (int i=0;i<3;++i)
    copy_web_span(p->extra_cw[i], sizeof(p->extra_cw[i]), plogw->cw_msg[extra[i]]+2,
                  strlen(plogw->cw_msg[extra[i]]+2));
  for (int i=0;i<N_CWMSG;++i)
    copy_web_span(p->rtty[i], sizeof(p->rtty[i]), plogw->rtty_msg[i]+2,
                  strlen(plogw->rtty_msg[i]+2));
}

bool save_contest_runtime_preset(const char *contest_name) {
  if (!contest_name || !*contest_name || !plogw) return false;
  // The history writer also modifies CONTEST.TXT; refresh before rewriting.
  contest_web_presets_loaded = false;
  ContestWebPreset *p = find_contest_web_preset(contest_name, true);
  if (!p) return false;
  capture_contest_messages(*p);
  contest_web_pending_save = p;
  return save_contest_web_presets();
}

bool save_selected_contest_messages() {
  if (user_md_contest_loading()) return false;
  const char *name = confirmed_contest_name();
  if (!name) {
    capture_default_contest_messages();
    return save_settings("") != 0;
  }
  return save_contest_runtime_preset(name);
}

static void set_current_contest_messages(const ContestWebPreset &p) {
  strlcpy(plogw->cw_msg[0] + 2, p.f1, LEN_CWMSG_WINDOW + 1);
  plogw->cw_msg[0][1] = strlen(plogw->cw_msg[0] + 2);
  strlcpy(plogw->cw_msg[1] + 2, p.f2, LEN_CWMSG_WINDOW + 1);
  plogw->cw_msg[1][1] = strlen(plogw->cw_msg[1] + 2);
  strlcpy(plogw->cw_msg[2] + 2, p.f3, LEN_CWMSG_WINDOW + 1);
  plogw->cw_msg[2][1] = strlen(plogw->cw_msg[2] + 2);
  strlcpy(plogw->cw_msg[4] + 2, p.f5, LEN_CWMSG_WINDOW + 1);
  plogw->cw_msg[4][1] = strlen(plogw->cw_msg[4] + 2);
  strlcpy(plogw->sent_exch + 2, p.exch, LEN_SENT_EXCH_WINDOW + 1);
  plogw->sent_exch[1] = strlen(plogw->sent_exch + 2);
  if (p.extended) {
    const int extra[] = {3,5,6};
    for (int i=0;i<3;++i) {
      char *dst=plogw->cw_msg[extra[i]];
      strlcpy(dst+2,p.extra_cw[i],LEN_CWMSG_WINDOW+1);
      dst[1]=strlen(dst+2);
    }
    for (int i=0;i<N_CWMSG;++i) {
      char *dst=plogw->rtty_msg[i];
      strlcpy(dst+2,p.rtty[i],LEN_CWMSG_WINDOW+1);
      dst[1]=strlen(dst+2);
    }
  }
}

bool apply_contest_runtime_preset(const char *contest_name) {
  if (!contest_name || !*contest_name || !plogw) return false;
  if (!contest_defaults_valid) capture_default_contest_messages();
  set_current_contest_messages(contest_defaults);
  if (!strcasecmp(contest_name,"NOMULTI")) return true;
  ContestWebPreset *p = find_contest_web_preset(contest_name, false);
  if (!p) return false; // default messages already applied
  set_current_contest_messages(*p);
  return true;
}

bool get_contest_runtime_sent_exch(const char *contest_name,
                                   char *out, size_t out_size) {
  if (out && out_size) out[0] = '\0';
  if (!contest_name || !*contest_name || !out || out_size == 0) return false;
  load_contest_web_presets();
  if (!contest_exch_cached || strcasecmp(contest_exch_name,contest_name)) {
    ContestWebPreset *p=find_contest_web_preset(contest_name,false);
    contest_exch_found=p!=NULL;
    strlcpy(contest_exch_name,contest_name,sizeof(contest_exch_name));
    strlcpy(contest_exch_value,p?p->exch:"",sizeof(contest_exch_value));
    contest_exch_cached=true;
  }
  if (!contest_exch_found) return false;
  strlcpy(out,contest_exch_value,out_size);
  return true;
}

bool get_contest_runtime_dupe_mask(const char *contest_name, int *mask) {
  if (!contest_name || !*contest_name || !mask) return false;
  load_contest_web_presets();
  uint8_t id=user_md_runtime_id(contest_name,false);
  if (id<USER_MD_RUNTIME_ID_FIRST || id>USER_MD_RUNTIME_ID_LAST) return false;
  uint8_t value=contest_user_masks[id-USER_MD_RUNTIME_ID_FIRST];
  if (!value) return false;
  *mask=value==2 ? CW_PH_DUPE_OK : CW_PH_DUPE_NG;
  return true;
}

static AsyncWebParameter *contest_request_param(AsyncWebServerRequest *request, const char *name) {
  if (request->hasParam(name, true)) return request->getParam(name, true);
  if (request->hasParam(name)) return request->getParam(name);
  return NULL;
}

static bool update_preset_from_request(AsyncWebServerRequest *request, const char *name, ContestWebPreset **result) {
  AsyncWebParameter *f1 = contest_request_param(request, "f1");
  AsyncWebParameter *f2 = contest_request_param(request, "f2");
  AsyncWebParameter *f3 = contest_request_param(request, "f3");
  AsyncWebParameter *f5 = contest_request_param(request, "f5");
  AsyncWebParameter *exch = contest_request_param(request, "exch");
  AsyncWebParameter *dupe_separate = contest_request_param(request, "dupe_separate");
  if (!f1 || !f2 || !f3 || !f5 || !exch) return false;
  contest_web_presets_loaded = false;
  ContestWebPreset *p = find_contest_web_preset(name, true);
  if (!p) return false;
  copy_web_value(p->f1, sizeof(p->f1), f1->value());
  copy_web_value(p->f2, sizeof(p->f2), f2->value());
  copy_web_value(p->f3, sizeof(p->f3), f3->value());
  copy_web_value(p->f5, sizeof(p->f5), f5->value());
  copy_web_value(p->exch, sizeof(p->exch), exch->value());
  p->dupe_separate = dupe_separate && dupe_separate->value() == "1";
  contest_web_pending_save = p;
  if (result) *result = p;
  return true;
}

static bool valid_web_user_md_basename(const String &filename) {
  if (filename.length() < 1 || filename.length() > 8) return false;
  for (size_t i = 0; i < filename.length(); ++i) {
    const char c = filename.charAt(i);
    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
  }
  return true;
}

static void setupContestPageHandler() {
  load_contest_web_presets();

  web_server.on("/contests", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_lowmem_admit_heavy(request, "/contests")) return;
    const bool japanese = request->hasParam("lang") && request->getParam("lang")->value().equalsIgnoreCase("ja");
    struct State {
      enum Stage:uint8_t {Header,Entry,Footer,Done} stage=Header;
      size_t source_pos=0, repl_pos=0, repl_len=0, row_pos=0, row_len=0;
      int index=0;
      bool japanese=false;
      uint32_t trace_id=0;
      size_t trace_total=0;
      bool trace_eof=false;
      bool owns_scratch=false;
      uint32_t scratch_lease=0;
      char *row=web_shared_scratch;
      char *repl=web_shared_scratch + 1024;
      ~State(){ if(owns_scratch) web_shared_scratch_release(scratch_lease); }
    };
    uint32_t scratch_lease = 0;
    if (!web_shared_scratch_acquire(request, "/contests", &scratch_lease)) return;
    std::shared_ptr<State> state = std::make_shared<State>();
    if (!state) { web_shared_scratch_release(scratch_lease); request->send(503, "text/plain", "Not enough memory to build contest page"); return; }
    state->owns_scratch=true;
    state->scratch_lease=scratch_lease;
    state->japanese = japanese;
    state->trace_id = web_trace_begin("/contests");

    AsyncWebServerResponse *response=request->beginChunkedResponse("text/html",
      [state](uint8_t *buffer,size_t maxLen,size_t chunkIndex) mutable -> size_t {
        (void)chunkIndex; size_t written=0;
        auto put_escaped=[](char *dst,size_t cap,const char *src)->size_t {
          if (!dst || !cap) return 0;
          size_t n = 0;
          if (!src) src = "";
          while(*src && n+1<cap){
            const char *e=nullptr;
            switch(*src){case '&':e="&amp;";break;case '"':e="&quot;";break;case '<':e="&lt;";break;case '>':e="&gt;";break;}
            if(e){while(*e && n+1<cap) dst[n++]=*e++;} else dst[n++]=*src;
            ++src;
          } dst[n]='\0'; return n;
        };
        auto resolve=[&](const char *tok)->void {
          state->repl[0]='\0'; state->repl_len=0; state->repl_pos=0;
          const char *v=""; char tmp[96]; tmp[0]='\0';
          if(!strcmp(tok,"CURRENT_CONTEST")) v=plogw->contest_name+2;
          else if(!strcmp(tok,"LAST_STATUS")) v=contest_web_last_status.c_str();
          else if(!strcmp(tok,"SD_STATUS")) {
            if(SD.cardType()==CARD_NONE) snprintf(tmp,sizeof(tmp),"microSD: not mounted / no card");
            else if(SD.exists(CONTEST_PRESET_FILE)) snprintf(tmp,sizeof(tmp),"microSD: mounted, preset=%s (%u bytes)",CONTEST_PRESET_FILE,(unsigned)contest_web_file_size);
            else snprintf(tmp,sizeof(tmp),"microSD: mounted, preset=not created yet");
            v=tmp;
          } else if(!strcmp(tok,"LANG")) v=state->japanese?"ja":"en";
          else if(!strncmp(tok,"USER",4) && tok[4]>='1' && tok[4]<='2' && tok[5]=='_') {
            int i=tok[4]-'1'; const char *field=tok+6;
            char filename[9]; strlcpy(filename,contest_web_user_slot[i],sizeof(filename));
            if(!filename[0] && i==0 && !contest_web_user_slot[1][0] && is_user_md_contest_name(plogw->contest_name+2)) strlcpy(filename,plogw->contest_name+6,sizeof(filename));
            char cname[16]; cname[0]='\0'; if(filename[0]) snprintf(cname,sizeof(cname),"User%s",filename);
            bool current=cname[0] && strcasecmp(plogw->contest_name+2,cname)==0;
            ContestWebPreset *p=cname[0]?find_contest_web_preset(cname,false):NULL;
            if(!strcmp(field,"CLASS")) v=current?" class=\"current\"":"";
            else if(!strcmp(field,"FILENAME")) v=filename;
            else if(!strcmp(field,"F1")) v=p?p->f1:(current?plogw->cw_msg[0]+2:"");
            else if(!strcmp(field,"F2")) v=p?p->f2:(current?plogw->cw_msg[1]+2:"");
            else if(!strcmp(field,"F3")) v=p?p->f3:(current?plogw->cw_msg[2]+2:"");
            else if(!strcmp(field,"F5")) v=p?p->f5:(current?plogw->cw_msg[4]+2:"");
            else if(!strcmp(field,"EXCH")) v=p?p->exch:(current?plogw->sent_exch+2:"");
            else if(!strcmp(field,"DUPE_CHECKED")) v=(p&&p->dupe_separate)?"checked":"";
            else if(!strcmp(field,"ACTION")) v=state->japanese?(current?"保存して再選択":"選択して保存"):(current?"Save & re-select":"Select & save");
          }
          state->repl_len=put_escaped(state->repl,256,v);
          // CLASS and DUPE_CHECKED are markup, not attribute values.
          if(!strcmp(tok,"USER1_CLASS")||!strcmp(tok,"USER2_CLASS")||!strcmp(tok,"USER1_DUPE_CHECKED")||!strcmp(tok,"USER2_DUPE_CHECKED")) {
            strlcpy(state->repl,v,256); state->repl_len=strlen(state->repl);
          }
        };
        auto stream_template=[&](const char *src)->bool {
          while(written<maxLen){
            if(state->repl_pos<state->repl_len){buffer[written++]=state->repl[state->repl_pos++];continue;}
            char c=pgm_read_byte(src+state->source_pos);
            if(!c){state->source_pos=0;return true;}
            if(c!='%'){buffer[written++]=c;++state->source_pos;continue;}
            char tok[40];
            size_t n = 0;
            size_t p = state->source_pos + 1;
            char t = '\0';
            while (n + 1 < sizeof(tok) && (t = pgm_read_byte(src + p)) && t != '%') {
              tok[n++] = t;
              ++p;
            }
            if (t != '%') {
              buffer[written++] = c;
              ++state->source_pos;
              continue;
            }
            tok[n]='\0'; state->source_pos=p+1; resolve(tok);
          }
          return false;
        };
        auto append=[&](size_t &n,const char *x,bool esc){
          if (!x) x = "";
          if (esc) {
            char e[192];
            put_escaped(e, sizeof(e), x);
            size_t l = strlen(e);
            if (n + l < 1024) {
              memcpy(state->row + n, e, l);
              n += l;
              state->row[n] = 0;
            }
          } else {
            size_t l = strlen(x);
            if (n + l < 1024) {
              memcpy(state->row + n, x, l);
              n += l;
              state->row[n] = 0;
            }
          }
        };
        auto build_row=[&](){
          int id=contest_definition_id(state->index); const char *name=contest_definition_name(state->index);
          bool current=plogw->contest_id==id && strcasecmp(plogw->contest_name+2,name)==0;
          ContestWebPreset *p=id==0 ? NULL : find_contest_web_preset(name,false);
          if (!p && contest_defaults_valid) p=&contest_defaults;
          const char *f1=p?p->f1:plogw->cw_msg[0]+2,*f2=p?p->f2:plogw->cw_msg[1]+2,*f3=p?p->f3:plogw->cw_msg[2]+2,*f5=p?p->f5:plogw->cw_msg[4]+2,*ex=p?p->exch:plogw->sent_exch+2;
          bool dupe=contest_definition_mask(state->index)==CW_PH_DUPE_OK; size_t n=0; state->row[0]=0;
          char a[160];
          append(n, current ? "<tr class=\"current\"><td>" : "<tr><td>", false);
          snprintf(a, sizeof(a), "<form id=\"contest_form_%d\" method=\"GET\" action=\"/select_contest\">", state->index);
          append(n, a, false);
          snprintf(a, sizeof(a), "<input type=\"hidden\" name=\"lang\" value=\"%s\"><input type=\"hidden\" name=\"id\" value=\"%d\"></form>%d", state->japanese ? "ja" : "en", id, id);
          append(n, a, false);
          append(n, "</td><td class=\"name\"><div class=\"contest-name-field\"><span class=\"name-text\">", false);
          append(n, name, true);
          append(n, "</span><button form=\"contest_form_", false);
          snprintf(a, sizeof(a), "%d\" type=\"submit\">", state->index);
          append(n, a, false);
          append(n, state->japanese ? (current ? "保存して再選択" : "選択して保存") : (current ? "Save & re-select" : "Select & save"), false);
          append(n, "</button></div></td><td class=\"", false);
          append(n, dupe ? "dupe-ok" : "dupe-ng", false);
          append(n, "\">", false);
          append(n, state->japanese ? (dupe ? "CW/Phone別" : "モード共通") : (dupe ? "CW/Phone separate" : "All modes"), false);
          append(n, "</td>", false);
          const char *keys[]={"f1","f2","f3","f5","exch"}; const char *vals[]={f1,f2,f3,f5,ex}; const int ml[]={30,30,30,30,17};
          for(int k=0;k<5;k++){snprintf(a,sizeof(a),"<td><input form=\"contest_form_%d\" name=\"%s\" maxlength=\"%d\" value=\"",state->index,keys[k],ml[k]);append(n,a,false);append(n,vals[k],true);append(n,"\"></td>",false);} append(n,"</tr>\n",false);
          state->row_len=n; state->row_pos=0;
        };
        while(written<maxLen && state->stage!=State::Done){
          if(state->stage==State::Header){if(stream_template(state->japanese?contests_page_header:contests_page_header_en))state->stage=State::Entry;continue;}
          if(state->stage==State::Entry){
            if(state->index>=contest_definition_count()){state->stage=State::Footer;continue;}
            if (!state->row_len) build_row();
            size_t r = state->row_len - state->row_pos;
            size_t room = maxLen - written;
            size_t n = r < room ? r : room;
            if (n) {
              memcpy(buffer + written, state->row + state->row_pos, n);
              written += n;
              state->row_pos += n;
            }
            if (state->row_pos == state->row_len) {
              state->row_len = 0;
              state->row_pos = 0;
              ++state->index;
            }
            continue;
          }
          if(state->stage==State::Footer){if(stream_template(state->japanese?contests_page_footer:contests_page_footer_en))state->stage=State::Done;continue;}
        }
        state->trace_total += written;
        if (state->stage == State::Done && written == 0 && !state->trace_eof) {
          state->trace_eof = true;
          web_trace_touch(state->trace_id, "/contests", "EOF", state->trace_total);
        }
        return written;
      });
    response->addHeader("Cache-Control","no-store");
    request->send(response);
    web_trace_touch(state->trace_id, "/contests", "QUEUED");
  });

  web_server.on("/contest_preset", HTTP_GET, [](AsyncWebServerRequest *request) {
    if(!request->hasParam("name")){request->send(400,"text/plain","Missing name");return;}
    ContestWebPreset *p=find_contest_web_preset(request->getParam("name")->value().c_str(),false);
    char json[512];
    auto esc=[](char *dst,size_t cap,const char *src)->size_t{size_t n=0;if(!src)src="";while(*src&&n+2<cap){char c=*src++;const char *e=nullptr;switch(c){case '\\':e="\\\\";break;case '"':e="\\\"";break;case '\r':e="\\r";break;case '\n':e="\\n";break;case '\t':e="\\t";break;}if(e){while(*e&&n+1<cap)dst[n++]=*e++;}else dst[n++]=c;}dst[n]=0;return n;};
    char e1[80],e2[80],e3[80],e5[80],ex[64]; esc(e1,sizeof(e1),p?p->f1:"");esc(e2,sizeof(e2),p?p->f2:"");esc(e3,sizeof(e3),p?p->f3:"");esc(e5,sizeof(e5),p?p->f5:"");esc(ex,sizeof(ex),p?p->exch:"");
    snprintf(json,sizeof(json),"{\"f1\":\"%s\",\"f2\":\"%s\",\"f3\":\"%s\",\"f5\":\"%s\",\"exch\":\"%s\"}",e1,e2,e3,e5,ex);
    request->send(200,"application/json",json);
  });

  web_server.on("/select_contest", HTTP_GET, [](AsyncWebServerRequest *request) {
    console->printf("WEB CONTEST: request /select_contest params=%u\n", (unsigned)request->params());
    AsyncWebParameter *id_param=contest_request_param(request,"id");
    if(!id_param){set_contest_web_status("request rejected: missing contest id");request->send(400,"text/plain",contest_web_last_status);return;}
    int id=id_param->value().toInt(); int index=-1;
    for(int i=0;i<contest_definition_count();++i) if(contest_definition_id(i)==id){index=i;break;}
    if(index<0){set_contest_web_status(String("request rejected: invalid contest id ")+String(id));request->send(400,"text/plain",contest_web_last_status);return;}
    console->printf("WEB CONTEST: built-in id=%d name=%s\n", id, contest_definition_name(index));
    ContestWebPreset *p=NULL;
    if(!update_preset_from_request(request,contest_definition_name(index),&p)){set_contest_web_status(String("request rejected: missing preset values for ")+contest_definition_name(index));request->send(400,"text/plain",contest_web_last_status);return;}
    // NOMULTI is the shared settings.txt default, not an independent preset.
    if (id == 0) {
      if (!contest_defaults_valid) capture_default_contest_messages();
      ContestWebPreset updated = contest_defaults;
      strlcpy(updated.f1,p->f1,sizeof(updated.f1));
      strlcpy(updated.f2,p->f2,sizeof(updated.f2));
      strlcpy(updated.f3,p->f3,sizeof(updated.f3));
      strlcpy(updated.f5,p->f5,sizeof(updated.f5));
      strlcpy(updated.exch,p->exch,sizeof(updated.exch));
      contest_defaults = updated;
      contest_web_pending_save = NULL;
      plogw->contest_id=0; set_contest_id();
      contest_entry_set_single(plogw->contest_name+2);
      if (!save_settings("")) {request->send(500,"text/plain","Default settings save failed");return;}
      request->redirect(request->hasParam("lang") && request->getParam("lang")->value().equalsIgnoreCase("ja") ? "/contests?lang=ja" : "/contests?lang=en");
      return;
    }
    console->println("WEB CONTEST: preset values received; saving");
    if(!save_contest_web_presets()){request->send(500,"text/plain",contest_web_last_status);return;}
    console->println("WEB CONTEST: preset saved; applying contest");
    plogw->contest_id=id; set_contest_id();
    contest_entry_set_single(plogw->contest_name + 2);
    upd_display_info_contest_settings(so2r.radio_selected());
    set_contest_web_status(String("selected ") + (plogw->contest_name+2) + ", F2=\"" + (plogw->cw_msg[1]+2) + "\", EXCH=\"" + (plogw->sent_exch+2) + "\"");
    request->redirect(request->hasParam("lang") && request->getParam("lang")->value().equalsIgnoreCase("ja") ? "/contests?lang=ja" : "/contests?lang=en");
  });

  web_server.on("/select_user_contest", HTTP_GET, [](AsyncWebServerRequest *request) {
    console->printf("WEB CONTEST: request /select_user_contest params=%u\n", (unsigned)request->params());
    AsyncWebParameter *filename_param=contest_request_param(request,"filename");
    AsyncWebParameter *slot_param=contest_request_param(request,"slot");
    if(!filename_param){set_contest_web_status("User request rejected: missing filename");request->send(400,"text/plain",contest_web_last_status);return;}
    if(!slot_param){set_contest_web_status("User request rejected: missing slot");request->send(400,"text/plain",contest_web_last_status);return;}
    int slot=slot_param->value().toInt();
    if(slot<0 || slot>=N_USER_CONTEST_SLOTS){set_contest_web_status(String("User request rejected: invalid slot ")+slot_param->value());request->send(400,"text/plain",contest_web_last_status);return;}
    String filename=filename_param->value(); filename.toUpperCase();
    if(!valid_web_user_md_basename(filename)){set_contest_web_status(String("User request rejected: invalid filename ")+filename);request->send(400,"text/plain",contest_web_last_status);return;}
    if(user_md_contest_loading()){request->send(409,"text/plain","Another User contest is still loading");return;}
    if (!SD.exists((String("/")+filename+".MD").c_str())) {request->send(404,"text/plain","User MD file not found");return;}
    String contestName=String("User")+filename;
    ContestWebPreset *p=NULL;
    if(!update_preset_from_request(request,contestName.c_str(),&p)){request->send(400,"text/plain","Missing or invalid preset values");return;}
    strlcpy(contest_web_user_slot[slot],filename.c_str(),sizeof(contest_web_user_slot[slot]));
    if(!save_contest_web_presets()){request->send(500,"text/plain",contest_web_last_status);return;}
    const bool separate = p->dupe_separate;
    strncpy(plogw->contest_name+2,contestName.c_str(),LEN_CONTEST_NAME); plogw->contest_name[2+LEN_CONTEST_NAME]='\0';
    set_user_md_fallback_dupe_mask(separate ? CW_PH_DUPE_OK : CW_PH_DUPE_NG);
    plogw->contest_id = USER_MD_CONTEST_ID;
    set_contest_id();
    contest_entry_set_single(plogw->contest_name + 2);
    upd_display_info_contest_settings(so2r.radio_selected());
    set_contest_web_status(String("saved preset and started loading /")+filename+".MD, F2=\""+(plogw->cw_msg[1]+2)+"\", EXCH=\""+(plogw->sent_exch+2)+"\"");
    request->redirect(request->hasParam("lang") && request->getParam("lang")->value().equalsIgnoreCase("ja") ? "/contests?lang=ja" : "/contests?lang=en");
  });
}

//AsyncWebServer web_server(80);

// Only fixed-size state is shared between AsyncTCP and the main loop.
// The loader is deferred until its HTTP response has drained and heap is safe.
static portMUX_TYPE web_callhist_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint8_t web_callhist_state = 0; // idle, queued, loading, done, failed
static char web_callhist_name[13] = "";
static int web_callhist_count = 0;
static uint32_t web_callhist_queued_ms = 0;

void process_web_callhist_load() {
  if (web_callhist_state != 1) return;
  if ((uint32_t)(millis() - web_callhist_queued_ms) < 800) return;
  // Do not compete with outstanding AsyncTCP messages or a tight internal heap.
  if (asyncTCPQueueMessagesWaiting() != 0 ||
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 24576 ||
      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 12288)
    return;
  char name[13];
  portENTER_CRITICAL(&web_callhist_mux);
  if (web_callhist_state != 1) {
    portEXIT_CRITICAL(&web_callhist_mux);
    return;
  }
  strlcpy(name, web_callhist_name, sizeof(name));
  web_callhist_state = 2;
  portEXIT_CRITICAL(&web_callhist_mux);

  // The cluster filter uses MAIN's callhist_lookup_exact. Do not silently
  // switch storage modes or allocate a second table when SUBCPU is selected.
  if (callhist_at != 0) {
    web_callhist_state = 4;
    return;
  }
  // Reuse PKB/SD runtime. This legacy loader is synchronous; expect a brief
  // main-loop pause during the actual load, but never inside AsyncTCP.
  set_callhistfn(name);
  const int count = read_callhist_list(callhistfn);
  portENTER_CRITICAL(&web_callhist_mux);
  web_callhist_count = count;
  web_callhist_state = count > 0 ? 3 : 4;
  portEXIT_CRITICAL(&web_callhist_mux);
}

void setupSettingsPageHandler() {
  web_server.on("/settings", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_lowmem_admit_heavy(request, "/settings")) return;
    // The old implementation built two large Arduino Strings (the complete
    // HTML page plus a separately concatenated input-list) before send().
    // On HWVER=1 this can require several large contiguous INTERNAL-RAM
    // allocations and causes severe heap fragmentation / latency.  Stream the
    // same page incrementally instead, as /rigs and /contests already do.
    struct SettingsPageState {
      enum Stage : uint8_t {
        Prefix, Lifetime, Middle, Inputs, Suffix, Done
      } stage = Prefix;
      size_t offset = 0;
      size_t length = 0;
      size_t display_pos = 0;
      char line[512];
      char lifetime[16];
      uint32_t trace_id = 0;
      size_t trace_total = 0;
      size_t trace_next = 4096;
      bool trace_eof = false;
    };

    std::shared_ptr<SettingsPageState> state =
        std::make_shared<SettingsPageState>();
    if (!state) {
      request->send(503, "text/plain", "Not enough memory for Settings page");
      return;
    }
    state->trace_id = web_trace_begin("/settings");
    snprintf(state->lifetime, sizeof(state->lifetime), "%d",
             bandmap_lifetime_minutes);

    const size_t free_internal =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t largest_internal =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (plogw && plogw->ostream) {
      plogw->ostream->printf(
          "[WEB] settings streaming begin internal_free=%u largest=%u\n",
          (unsigned)free_internal, (unsigned)largest_internal);
    }

    AsyncWebServerResponse *response = request->beginChunkedResponse(
      "text/html",
      [state](uint8_t *buffer, size_t maxLen, size_t index) mutable -> size_t {
        (void)index;
        size_t written = 0;
        const size_t chunkLimit = web_stream_chunk_limit(maxLen);

        static const uint8_t display_order[] = {
          0, 1, 2, 3, 4, 5, 6, 27,
          7, 8, 20, 21, 22, 23, 24, 25, 26,
          9, 10, 11, 12,
          13, 14, 15, 16, 17, 18, 19
        };
        static const char lifetime_marker[] = "%BANDMAP_LIFETIME%";
        static const char inputs_marker[] = "%SETTINGS_INPUTS%";

        const char *life = strstr(settings_page_html, lifetime_marker);
        const char *inputs = strstr(settings_page_html, inputs_marker);
        if (!life || !inputs || life >= inputs) {
          state->stage = SettingsPageState::Done;
          return 0;
        }

        auto copy_range = [&](const char *src, size_t len) -> bool {
          if (state->offset > len) state->offset = len;
          const size_t remain = len - state->offset;
          const size_t room = chunkLimit - written;
          const size_t n = remain < room ? remain : room;
          if (n) {
            memcpy(buffer + written, src + state->offset, n);
            written += n;
            state->offset += n;
          }
          if (state->offset == len) {
            state->offset = 0;
            return true;
          }
          return false;
        };

        auto copy_cstr = [&](const char *src) -> bool {
          return copy_range(src, strlen(src));
        };

        while (written < chunkLimit && state->stage != SettingsPageState::Done) {
          switch (state->stage) {
          case SettingsPageState::Prefix:
            if (copy_range(settings_page_html,
                           (size_t)(life - settings_page_html)))
              state->stage = SettingsPageState::Lifetime;
            break;

          case SettingsPageState::Lifetime:
            if (copy_cstr(state->lifetime))
              state->stage = SettingsPageState::Middle;
            break;

          case SettingsPageState::Middle: {
            const char *mid = life + strlen(lifetime_marker);
            if (copy_range(mid, (size_t)(inputs - mid)))
              state->stage = SettingsPageState::Inputs;
            break;
          }

          case SettingsPageState::Inputs:
            if (state->length == 0) {
              while (state->display_pos < sizeof(display_order)) {
                const int i = display_order[state->display_pos++];
                if (i >= N_EDITWIN || pwin_index(i) == NULL) continue;
                const char *attr = "";
                switch (pwin_type_index(i)) {
                case Allowall: attr = ""; break;
                case Callsign: attr = pattern_both; break;
                case Nospace: attr = pattern_no_space; break;
                }
                char ssid_html[LEN_WIFI_SSID_WINDOW * 6 + 1];
                const char *field_value = i == 6 ? "" : pwin_index(i) + 2;
                if (i == 5) {
                  size_t used = 0;
                  for (size_t k = 0; k < LEN_WIFI_SSID_WINDOW && field_value[k]; ++k) {
                    const char ch = field_value[k];
                    const char *entity = ch == '&' ? "&amp;" : ch == '"' ? "&quot;" :
                                         ch == '<' ? "&lt;" : ch == '>' ? "&gt;" : nullptr;
                    if (entity) {
                      size_t len = strlen(entity);
                      memcpy(ssid_html + used, entity, len); used += len;
                    } else ssid_html[used++] = ch;
                  }
                  ssid_html[used] = 0;
                  field_value = ssid_html;
                }
                const int n = snprintf(state->line, sizeof(state->line),
                                       example_input_html,
                                       i, pwin_name_index(i), i == 6 ? "password" : "text", i, i,
                                       field_value,
                                       (i == 5 || i == 6) ? pwin_index(i)[0] : pwin_index(i)[0] - 1, attr, i);
                state->length = n > 0
                    ? ((size_t)n < sizeof(state->line)
                       ? (size_t)n : sizeof(state->line) - 1)
                    : 0;
                state->offset = 0;
                if (state->length) break;
              }
              if (state->display_pos >= sizeof(display_order) &&
                  state->length == 0) {
                state->stage = SettingsPageState::Suffix;
                break;
              }
            }
            if (state->length && copy_range(state->line, state->length)) {
              state->length = 0;
              if (state->display_pos >= sizeof(display_order))
                state->stage = SettingsPageState::Suffix;
            }
            break;

          case SettingsPageState::Suffix: {
            const char *tail = inputs + strlen(inputs_marker);
            if (copy_cstr(tail)) state->stage = SettingsPageState::Done;
            break;
          }

          case SettingsPageState::Done:
            break;
          }
        }
        state->trace_total += written;
        if (state->trace_total >= state->trace_next) {
          web_trace_touch(state->trace_id, "/settings", "CHUNK", state->trace_total);
          state->trace_next += 4096;
        }
        if (state->stage == SettingsPageState::Done && !state->trace_eof) {
          state->trace_eof = true;
          web_trace_touch(state->trace_id, "/settings", "EOF", state->trace_total);
        }
        return written;
      });

    response->addHeader("Cache-Control", "no-store");
    request->send(response);
    web_trace_touch(state->trace_id, "/settings", "QUEUED");
  });


  web_server.on("/rigs", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!web_lowmem_admit_heavy(request, "/rigs")) return;
    struct RigsPageState {
      enum Stage : uint8_t { Header, RigEntry, Footer, Done } stage = Header;
      size_t offset = 0;
      size_t line_length = 0;
      int rig_index = 0;
      char line[640];
    };

    RigsPageState state;
    AsyncWebServerResponse *response = request->beginChunkedResponse(
      "text/html",
      [state](uint8_t *buffer, size_t maxLen, size_t index) mutable -> size_t {
        (void)index;
        size_t written = 0;

        // Copy as much as possible from a NUL-terminated source while
        // remembering the current offset between chunk callbacks.
        auto copy_text = [&](const char *src) -> bool {
          const size_t length = strlen(src);
          const size_t remain = length - state.offset;
          const size_t ncopy = (remain < (maxLen - written))
                               ? remain : (maxLen - written);
          if (ncopy > 0) {
            memcpy(buffer + written, src + state.offset, ncopy);
            written += ncopy;
            state.offset += ncopy;
          }
          if (state.offset == length) {
            state.offset = 0;
            return true;
          }
          return false;
        };

        while (written < maxLen && state.stage != RigsPageState::Done) {
          switch (state.stage) {
          case RigsPageState::Header:
            if (copy_text(rigs_page_header)) {
              state.stage = RigsPageState::RigEntry;
            }
            break;

          case RigsPageState::RigEntry:
            if (state.line_length == 0) {
              while (state.rig_index < N_RIG &&
                     *rig_spec[state.rig_index].name == '\0') {
                state.rig_index = N_RIG;
              }

              if (state.rig_index >= N_RIG) {
                state.stage = RigsPageState::Footer;
                break;
              }

              char spec_buf[300];
              spec_buf[0] = '\0';
              print_rig_spec_str(state.rig_index, spec_buf);
              spec_buf[sizeof(spec_buf) - 1] = '\0';

              char rig_label[40];
              snprintf(rig_label, sizeof(rig_label), "RIG %d: %s",
                       state.rig_index,
                       rig_spec[state.rig_index].name);

              const int len = snprintf(state.line, sizeof(state.line),
                                       example_input_html,
                                       state.rig_index,
                                       rig_label,
                                       "text",
                                       state.rig_index,
                                       state.rig_index,
                                       spec_buf,
                                       300,
                                       "",
                                       state.rig_index);
              if (len < 0) {
                state.line[0] = '\0';
                state.line_length = 0;
                ++state.rig_index;
                break;
              }

              state.line_length = strnlen(state.line, sizeof(state.line));
              state.offset = 0;
            }

            {
              const size_t remain = state.line_length - state.offset;
              const size_t ncopy = (remain < (maxLen - written))
                                   ? remain : (maxLen - written);
              if (ncopy > 0) {
                memcpy(buffer + written, state.line + state.offset, ncopy);
                written += ncopy;
                state.offset += ncopy;
              }
              if (state.offset == state.line_length) {
                state.offset = 0;
                state.line_length = 0;
                ++state.rig_index;
              }
            }
            break;

          case RigsPageState::Footer:
            if (copy_text(rigs_page_footer)) {
              state.stage = RigsPageState::Done;
            }
            break;

          case RigsPageState::Done:
            break;
          }
        }

        return written;
      });

    response->addHeader("Cache-Control", "no-store");
    request->send(response);
  });

  web_server.on("/api/callhist/load", HTTP_GET,
    [](AsyncWebServerRequest *request) {
      if (!request->hasParam("name")) {
        request->send(400,"text/plain","Missing name"); return;
      }
      const String &input=request->getParam("name")->value();
      const size_t n=input.length();
      if (n<1 || n>12) {
        request->send(400,"text/plain","Use NAME or NAME.PCK"); return;
      }
      char name[13];
      for (size_t i=0;i<n;i++) {
        char c=input[i];
        if (c>='a' && c<='z') c-='a'-'A';
        if (!((c>='A' && c<='Z') || (c>='0' && c<='9') || c=='_' || c=='.')) {
          request->send(400,"text/plain","Invalid filename"); return;
        }
        name[i]=c;
      }
      name[n]=0;
      const char *dot=strchr(name,'.');
      if ((dot && (strcmp(dot,".PCK")!=0 || dot==name || (size_t)(dot-name)>8)) ||
          (!dot && n>8)) {
        request->send(400,"text/plain","Expected NAME or NAME.PCK"); return;
      }
      if (callhist_at != 0) {
        request->send(409,"text/plain","CALLHIST is configured for SUBCPU; MAIN is required for spot filter"); return;
      }
      portENTER_CRITICAL(&web_callhist_mux);
      const bool available=web_callhist_state!=1 && web_callhist_state!=2;
      if (available) {
        strlcpy(web_callhist_name,name,sizeof(web_callhist_name));
        web_callhist_count=0;
        web_callhist_queued_ms=millis();
        web_callhist_state=1;
      }
      portEXIT_CRITICAL(&web_callhist_mux);
      request->send(available?202:409,"text/plain",available?"Queued; press Status to check":"Load already pending");
    });
  web_server.on("/api/callhist/status", HTTP_GET,
    [](AsyncWebServerRequest *request) {
      char result[96];
      char name[13];
      int count;
      uint8_t state;
      portENTER_CRITICAL(&web_callhist_mux);
      state=web_callhist_state;
      count=web_callhist_count;
      strlcpy(name,web_callhist_name,sizeof(name));
      portEXIT_CRITICAL(&web_callhist_mux);
      if (state==0) snprintf(result,sizeof(result),"No Web load requested");
      else if (state==1) snprintf(result,sizeof(result),"Queued %s (waiting for safe heap)",name);
      else if (state==2) snprintf(result,sizeof(result),"Loading %s",name);
      else if (state==3) snprintf(result,sizeof(result),"Loaded %s: %d entries",name,count);
      else snprintf(result,sizeof(result),"Load failed for %s (check console / CALLHIST mode)",name);
      request->send(200,"text/plain",result);
    });

  // Only update an integer: no SD I/O or settings serialization in this callback.
  web_server.on("/get_cluster_spot_filter", HTTP_GET,
    [](AsyncWebServerRequest *request) {
      char buf[8];
      snprintf(buf, sizeof(buf), "%d", cluster_spot_filter_flags & 7);
      request->send(200, "text/plain", buf);
    });
  web_server.on("/set_cluster_spot_filter", HTTP_GET,
    [](AsyncWebServerRequest *request) {
      if (!request->hasParam("flags")) {
        request->send(400, "text/plain", "Missing flags"); return;
      }
      const String &v = request->getParam("flags")->value();
      if (v.length() != 1 || v[0] < '0' || v[0] > '7') {
        request->send(400, "text/plain", "Invalid flags (0..7)"); return;
      }
      cluster_spot_filter_flags = v[0] - '0';
      request->send(200, "text/plain", "Applied; press Save to persist");
    });

  web_server.on("/set_bandmap_lifetime", HTTP_GET,
                [](AsyncWebServerRequest *request) {
    if (!request->hasParam("minutes")) {
      request->send(400, "text/plain", "minutes is required");
      return;
    }
    const String value = request->getParam("minutes")->value();
    char *endp = nullptr;
    const long minutes = strtol(value.c_str(), &endp, 10);
    if (endp == value.c_str() || *endp != '\0' ||
        minutes < 1 || minutes > 1440) {
      request->send(400, "text/plain",
                    "Bandmap lifetime must be 1..1440 minutes");
      return;
    }
    bandmap_lifetime_minutes = (int)minutes;
    save_settings("");
    request->send(200, "text/plain",
                  String("Bandmap lifetime saved: ") +
                  bandmap_lifetime_minutes + " minutes");
  });

  web_server.on("/save_settings", HTTP_GET, [](AsyncWebServerRequest *request){
    release_memory();
    save_settings(""); 
    request->send(200, "text/plain", "Settings saved");
  });
  
  web_server.on("/load_settings", HTTP_GET, [](AsyncWebServerRequest *request){
    load_settings(""); 
    request->send(200, "text/plain", "Settings loaded");
  });

  web_server.on("/clock_display_mode", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send(200, "text/plain", String(clock_display_mode));
  });

  web_server.on("/set_clock_display_mode", HTTP_GET, [](AsyncWebServerRequest *request){
    if (!request->hasParam("mode")) {
      request->send(400, "text/plain", "Missing mode");
      return;
    }
    int mode = request->getParam("mode")->value().toInt();
    if (mode != 0 && mode != 1) {
      request->send(400, "text/plain", "Invalid mode");
      return;
    }
    clock_display_mode = mode;
    save_settings("");
    request->send(200, "text/plain", mode == 1 ? "Clock display: UTC (saved)" : "Clock display: JST (saved)");
  });

  web_server.on("/call_stack_mode", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send(200, "text/plain", String(plogw->call_stack_mode ? 1 : 0));
  });

  web_server.on("/set_call_stack_mode", HTTP_GET, [](AsyncWebServerRequest *request){
    if (!request->hasParam("enabled")) {
      request->send(400, "text/plain", "Missing enabled");
      return;
    }
    const int enabled = request->getParam("enabled")->value().toInt();
    if (enabled != 0 && enabled != 1) {
      request->send(400, "text/plain", "Invalid enabled");
      return;
    }
    set_call_stack_mode(enabled != 0);
    save_settings("");
    request->send(200, "text/plain",
                  enabled ? "Call Stack Mode: ON (saved)"
                          : "Call Stack Mode: OFF (saved)");
  });


  web_server.on("/save_rigs", HTTP_GET, [](AsyncWebServerRequest *request){
    save_rigs("RIGS"); 
    request->send(200, "text/plain", "RIG Settings saved");
  });
  
  web_server.on("/load_rigs", HTTP_GET, [](AsyncWebServerRequest *request){
    load_rigs("RIGS");
    request->send(200, "text/plain", "RIG settings loaded from /RIGS.txt");
  });
  

  // 設定更新ハンドラ
  web_server.on("/set_edit", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (request->hasParam("index") && request->hasParam("value")) {
      int index = request->getParam("index")->value().toInt();
      String value = request->getParam("value")->value();
      if (index >= 0 && index < N_EDITWIN) {
        if (pwin_index(index) != NULL) {
          if (index == 27) {
            char hostname[LEN_HOST_NAME + 1];
            strlcpy(hostname, value.c_str(), sizeof(hostname));
            if (!normalize_web_mdns_hostname(hostname)) {
              request->send(400, "text/plain",
                            "Invalid hostname. Use letters, digits and '-' only; "
                            "'-' cannot be first or last.");
              return;
            }
            strlcpy(plogw->hostname + 2, hostname, LEN_HOST_NAME + 1);
            plogw->hostname[1] = strlen(plogw->hostname + 2);
            request->send(
                200, "text/plain",
                String("Hostname updated to ") + plogw->hostname + 2 +
                ".local in RAM. Press Save, then restart for mDNS.");
            return;
          }

          char *field = pwin_index(index);
          const size_t capacity = (index == 5 || index == 6) ? field[0] : field[0] - 1;
          strlcpy(field + 2, value.c_str(), capacity + 1);
          field[1] = strlen(field + 2);
          // Settings page indices: 5=Sent EXCH, 10..16=CW F1..F7.
          if (index == 5 || (index >= 10 && index < 10 + N_CWMSG) ||
              (index >= 30 && index < 30 + N_CWMSG)) {
            if (!save_selected_contest_messages()) {
              request->send(500, "text/plain", "Settings save failed");
              return;
            }
          }
        }
        request->send(200, "text/plain", "Updated setting.");
        return;
      }
    }
    request->send(400, "text/plain", "Invalid parameters.");
  });



  // RIG設定更新ハンドラ
  web_server.on("/rig_edit", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("index") || !request->hasParam("value")) {
      request->send(400, "text/plain", "Missing index or value");
      return;
    }

    const int index = request->getParam("index")->value().toInt();
    const String value = request->getParam("value")->value();
    if (index < 0 || index >= N_RIG) {
      request->send(400, "text/plain", "RIG index out of range");
      return;
    }
    if (value.length() == 0 || value.length() >= 300) {
      request->send(400, "text/plain", "RIG specification must be 1-299 characters");
      return;
    }

    char rig_update_err[96];
    if (!update_rig_spec(index, value.c_str(),
                         rig_update_err, sizeof(rig_update_err))) {
      request->send(409, "text/plain", rig_update_err);
      return;
    }

    char spec_buf[300];
    spec_buf[0] = '\0';
    print_rig_spec_str(index, spec_buf);
    spec_buf[sizeof(spec_buf) - 1] = '\0';
    request->send(200, "text/plain", spec_buf);
  });
}

struct QsoDumpState {
  File file;
  size_t pos = 0;
  bool isCurrent = false;
  char fname[20] = {0};
  bool finished = false;
  union qso_union_tag qso;
  int type = 0; // 0:dump 1:txt 2:adif 3:csv 4:jarllog 5:cabrillo
  char *pendingLine = web_shared_scratch;
  size_t pendingLen = 0;
  size_t pendingOff = 0;
  char *dumpbuf = web_shared_scratch + 1024;
  bool owns_scratch = false;
  uint32_t scratch_lease = 0;
  bool headerWritten = false;  // added
  // Optional bounded range used by the browser READQSO pager.  Keeping each
  // HTTP response short avoids holding one AsyncTCP response open for the
  // entire multi-megabyte QSO log.
  size_t recordsRemaining = SIZE_MAX;
  bool suppressFooter = false;
  ~QsoDumpState() { if (file) file.close(); if (owns_scratch) web_shared_scratch_release(scratch_lease); }
  char park[24] = {0};
  char summit[24] = {0};
  char cabrilloContest[40] = {0};
  char cabrilloCall[LEN_QSO_CALLSIGN + 1] = {0};
  char cabrilloSourceContest[40] = {0};
  
};

size_t readQsoChunk( struct QsoDumpState& state, uint8_t* buffer, size_t maxLen) {

#define RECORD_SIZE sizeof(state.qso.all)
  size_t bytesWritten = 0;
  // Keep each AsyncWebServer producer callback small on low-memory ESP32.
  // This provides back-pressure instead of filling AsyncTCP buffers eagerly.
  const size_t chunkLimit = web_stream_chunk_limit(maxLen);
  //  char raw[RECORD_SIZE + 1];  // 1レコード分
  //  raw[RECORD_SIZE] = '\0';

  //  char linebuf[2048];

  // 1. Header: format directly into the shared fixed workspace.
  if (!state.headerWritten) {
    char *header = web_shared_scratch + 2048;
    size_t headerLen = 0;
    if (state.type == 4) {
      int n = snprintf(header, 1024,
        "<body onload=\"document.getElementById('form').submit()\"><form id=\"form\" method=\"POST\" action=\"https://contest.jarl.org/cgi-bin/logsheetform.cgi\"> <input type=\"hidden\" name=\"command\" value=\"load\" />    <textarea name=\"logsheet_file\" cols=\"80\" rows=\"10\">\r\nDVPlogger text log follows; time:%s\r\n",
        plogw->tm);
      headerLen = n > 0 ? std::min((size_t)n, (size_t)1023) : 0;
    } else if (state.type == 2) {
      strlcpy(header, "<eoh>\n", 1024);
      headerLen = 6;
    } else if (state.type == 5) {
      int n = snprintf(header, 1024,
        "START-OF-LOG: 3.0\r\nCALLSIGN: %s\r\nCONTEST: %s\r\nCREATED-BY: DVPlogger\r\n",
        state.cabrilloCall[0] ? state.cabrilloCall : plogw->my_callsign + 2,
        state.cabrilloContest[0] ? state.cabrilloContest : "UNKNOWN");
      headerLen = n > 0 ? std::min((size_t)n, (size_t)1023) : 0;
      const char *email = plogw->email_addr + 2;
      if (email[0] && strcasecmp(email, "email@address") != 0 && headerLen < 1023) {
        n = snprintf(header + headerLen, 1024 - headerLen, "EMAIL: %s\r\n", email);
        if (n > 0) headerLen += std::min((size_t)n, (size_t)(1023 - headerLen));
      }
      const char *name = plogw->my_name + 2;
      if (name[0] && strcasecmp(name, "NoName") != 0 && headerLen < 1023) {
        n = snprintf(header + headerLen, 1024 - headerLen, "NAME: %.75s\r\n", name);
        if (n > 0) headerLen += std::min((size_t)n, (size_t)(1023 - headerLen));
      }
    }
    const size_t ncopy = std::min(headerLen, chunkLimit);
    if (ncopy) memcpy(buffer, header, ncopy);
    bytesWritten = ncopy;
    state.headerWritten = true;
  }

  // 2. pendingLine の処理（前回入らなかった行）
  if (state.pendingLen > state.pendingOff) {
    const size_t remain = state.pendingLen - state.pendingOff;
    const size_t room = chunkLimit - bytesWritten;
    const size_t ncopy = std::min(remain, room);
    if (ncopy) {
      memcpy(buffer + bytesWritten, state.pendingLine + state.pendingOff, ncopy);
      bytesWritten += ncopy;
      state.pendingOff += ncopy;
    }
    if (state.pendingOff == state.pendingLen) {
      state.pendingLen = 0;
      state.pendingOff = 0;
      state.pendingLine[0] = '\0';
    } else {
      // The pending line itself fills this 1 KiB chunk.  Return it directly;
      // no dummy byte and no temporary String allocation are needed.
      return bytesWritten;
    }
  }

  // 2. ファイル終端 / bounded-page 終端チェック
  if (!state.file || state.finished || state.pos >= state.file.size() ||
      state.recordsRemaining == 0) {
    state.finished = true;
    return 0;
  }

  // main qso read & dump loop
  while (bytesWritten < chunkLimit) {
    //  while ((bytesWritten < maxLen)) {
    if (state.pos >= state.file.size() || state.recordsRemaining == 0) {
      state.finished = true;
      webLog.print("chk state.pos:");      webLog.print(state.pos);
      webLog.print(" state.file.size():");      webLog.println(state.file.size());      
      break;
    }

    state.file.seek(state.pos);
    size_t n = state.file.read((uint8_t*)state.qso.all, RECORD_SIZE);
    if (n < RECORD_SIZE) {
      state.finished = true;
      webLog.println("n<record_size");
      break;
    }
    state.pos += n;
    if (state.recordsRemaining != SIZE_MAX) --state.recordsRemaining;

    // 整形処理
    state.dumpbuf[0]='\0';
    if (state.type==0) {
      // dump
      strcat(state.dumpbuf,(char *)state.qso.all1);
    } else {
      reformat_qso_entry(&state.qso);
      if (state.type == 5) {
        if (state.qso.entry.type[0] != 'Q') continue;
        char qcontest[40];
        if (state.cabrilloSourceContest[0]) {
          if (!qso_contest_name(&state.qso, qcontest, sizeof(qcontest)) ||
              strcasecmp(qcontest, state.cabrilloSourceContest) != 0) continue;
        }
      }

      // check park number
      char *p1;
      if (state.park[0] != '\0') {
	if ((p1=strstr(state.qso.entry.remarks,"POTA_MY:"))!=NULL) { // my park information in POTA activation
	  char tmpbuf1[100];
	  strcpy(tmpbuf1,p1+8);
	  p1=strtok(tmpbuf1," ");
	  if (p1!=NULL) {
	    if (strcmp(state.park, p1) != 0) {
	      // match
	      continue;
	    }
	  } else {
	    continue;
	  }
	} else {
	  continue;
	}
      }

      if (state.summit[0] != '\0') {
	if ((p1=strstr(state.qso.entry.remarks,"SOTA_MY:"))!=NULL) { // my park information in SOTA activation
	  char tmpbuf1[100];
	  strcpy(tmpbuf1,p1+8);
	  p1=strtok(tmpbuf1," ");
	  if (p1!=NULL) {
	    if (strcmp(state.summit, p1) != 0) {
	      // match
	      continue;
	    }
	  } else {
	    continue;
	  }
	} else {
	  continue;
	}
      }
      
      if (state.type==1) {
	// txt
	sprint_qso_entry(state.dumpbuf,&state.qso);
      } else if (state.type==2) {
	// adif
	sprint_qso_entry_adif(state.dumpbuf,&state.qso);
      } else if (state.type==3) {
	// hamlogcsv
	sprint_qso_entry_hamlogcsv(state.dumpbuf,&state.qso);	
      } else if (state.type==4) {
	// jarllog
	sprint_qso_entry(state.dumpbuf,&state.qso);	
      } else if (state.type==5) {
        // Cabrillo 3.0 QSO line; sent/received exchanges come from the QSO record.
        sprint_qso_entry_cabrillo(state.dumpbuf, &state.qso);
      } else {
	// error
	webLog.print("errortic state.type=");webLog.println(state.type);
	state.finished = true;
	break;
      }
    }
    const size_t lineLen = strnlen(state.dumpbuf, 1024);
    if (bytesWritten + lineLen <= chunkLimit) {
      memcpy(buffer + bytesWritten, state.dumpbuf, lineLen);
      bytesWritten += lineLen;
    } else {
      // Cache the formatted line in fixed storage.  This avoids String heap
      // allocation/fragmentation and lets the next callback drain it in pieces.
      const size_t cacheLen = std::min(lineLen, (size_t)(1024 - 1));
      memcpy(state.pendingLine, state.dumpbuf, cacheLen);
      state.pendingLine[cacheLen] = '\0';
      state.pendingLen = cacheLen;
      state.pendingOff = 0;

      // Use any room left in this chunk immediately; do not enqueue a dummy byte.
      const size_t room = chunkLimit - bytesWritten;
      const size_t ncopy = std::min(state.pendingLen, room);
      if (ncopy) {
        memcpy(buffer + bytesWritten, state.pendingLine, ncopy);
        bytesWritten += ncopy;
        state.pendingOff = ncopy;
      }
      return bytesWritten;
    }
  }

  // 終了処理
  if (state.finished) {
    webLog.println("state.finished reached");
    char *footer = web_shared_scratch + 2048;
    size_t footerTotal = 0;
    if (state.suppressFooter) {
      footer[0] = '\0';
      footerTotal = 0;
    } else
    if (state.type == 5) {
      strlcpy(footer, "END-OF-LOG:\r\n", 1024);
      footerTotal = strlen(footer);
    } else if (state.type != 2 && state.type != 3) {
      int n = snprintf(footer, 1024, "---- end of file %s -----\n",
                       state.isCurrent ? "(current)" : state.fname);
      footerTotal = n > 0 ? std::min((size_t)n, (size_t)1023) : 0;
    } else {
      footer[0] = '\0';
    }
    if (state.type == 4 && footerTotal < 1023) {
      const char *tail = "</textarea> <br /><input type=\"submit\" value=\"send to logsheetform\" /></form></body>";
      strlcpy(footer + footerTotal, tail, 1024 - footerTotal);
      footerTotal = strlen(footer);
    }
    const size_t room = chunkLimit - bytesWritten;
    const size_t footerLen = std::min(room, footerTotal);
    if (footerLen) {
      memcpy(buffer + bytesWritten, footer, footerLen);
      bytesWritten += footerLen;
    }
    if (footerLen < footerTotal) {
      const size_t remain = std::min(footerTotal - footerLen, (size_t)1023);
      memcpy(state.pendingLine, footer + footerLen, remain);
      state.pendingLine[remain] = '\0';
      state.pendingLen = remain;
      state.pendingOff = 0;
    }

    if (!state.isCurrent) state.file.close();
  } else {
    if (bytesWritten==0) {
      // dummy write here
      webLog.println("dummy write");
      memcpy(buffer, "\n", 1);
      return 1;
    }
  }
  return bytesWritten;
}

void handleQsoLogDump(AsyncWebServerRequest* request, const String& numstr, int type) {
    if (!web_lowmem_admit_heavy(request, "/qso-export")) return;
    // Keep the large QSO streaming state off the AsyncTCP task stack and avoid
    // copying File/String objects into the chunked-response lambda.
    uint32_t scratch_lease = 0;
    if (!web_shared_scratch_acquire(request, "/qso-export", &scratch_lease)) return;
    std::shared_ptr<QsoDumpState> state = std::make_shared<QsoDumpState>();
    if (!state) {
      web_shared_scratch_release(scratch_lease);
      request->send(503, "text/plain", "Not enough memory for QSO export");
      return;
    }
    state->owns_scratch = true;
    state->scratch_lease = scratch_lease;
    state->type = type;
    state->qso.all1[sizeof(state->qso.all)]='\0';

    if (request->hasParam("park")) {
      strlcpy(state->park, request->getParam("park")->value().c_str(), sizeof(state->park));
    }
    if (request->hasParam("summit")) {
      strlcpy(state->summit, request->getParam("summit")->value().c_str(), sizeof(state->summit));
    }

    if (numstr.isEmpty()) {
      // Open a dedicated read-only handle for web export.  Do not copy the
      // logger's long-lived append handle (qsologf) into QsoDumpState: its
      // destructor closes state->file when the async response finishes.
      state->file = SD.open(qsologfn, FILE_READ);
      state->isCurrent = true;
      strlcpy(state->fname, qsologfn, sizeof(state->fname));
    } else {
      snprintf(state->fname, sizeof(state->fname), "/qsobak.%s", numstr.c_str());
      if (!SD.exists(state->fname)) {
        request->send(404, "text/plain", "Log file not found.");
        return;
      }
      state->file = SD.open(state->fname, "r");
    }

    if (!state->file) {
      request->send(500, "text/plain", "Failed to open log file.");
      return;
    }

    // Browser READQSO uses short, bounded responses.  _start/_count are
    // intentionally private-ish query names so normal export URLs retain
    // their historical all-record behavior.
    size_t qso_total_records = state->file.size() / sizeof(state->qso.all);
    if (type == 1 && request->hasParam("_count")) {
      unsigned long start = request->hasParam("_start")
          ? request->getParam("_start")->value().toInt() : 0;
      unsigned long count = request->getParam("_count")->value().toInt();
      if (count == 0) count = 512;
      // Browser READQSO deliberately uses fairly large pages.  Very small
      // pages caused excessive AsyncWebServer/AsyncTCP response churn on HW1
      // (7,848 QSOs at 64/page meant ~123 separate responses).  512 records
      // is still a bounded/short response, but reduces that churn to ~16.
      if (count > 512) count = 512;
      if (start > qso_total_records) start = qso_total_records;
      state->pos = (size_t)start * sizeof(state->qso.all);
      state->recordsRemaining = (size_t)count;
      if (state->recordsRemaining > qso_total_records - start)
        state->recordsRemaining = qso_total_records - start;
      state->suppressFooter = true;
    }

    if (type == 5) {
      // Cabrillo is a contest log, unlike /readqso.  Export only QSOs tagged
      // with the currently selected contest.  If no contest is selected, use
      // the first C: tag found in the file as a fallback.
      if (plogw->contest_name[2])
        strlcpy(state->cabrilloSourceContest, plogw->contest_name + 2,
                sizeof(state->cabrilloSourceContest));
      size_t save_pos = state->file.position();
      union qso_union_tag probe;
      probe.all1[sizeof(probe.all)] = '\0';
      for (size_t p = 0; p + sizeof(probe.all) <= state->file.size(); p += sizeof(probe.all)) {
        state->file.seek(p);
        if (state->file.read((uint8_t*)probe.all, sizeof(probe.all)) < sizeof(probe.all)) break;
        reformat_qso_entry(&probe);
        if (probe.entry.type[0] != 'Q') continue;
        if (!state->cabrilloCall[0] && probe.entry.mycall[0])
          strlcpy(state->cabrilloCall, probe.entry.mycall, sizeof(state->cabrilloCall));
        char contest[40];
        if (qso_contest_name(&probe, contest, sizeof(contest))) {
          if (!state->cabrilloSourceContest[0])
            strlcpy(state->cabrilloSourceContest, contest, sizeof(state->cabrilloSourceContest));
          if (strcasecmp(contest, state->cabrilloSourceContest) != 0) continue;
          if (strcasecmp(contest, "ARRL10m") == 0 || strcasecmp(contest, "ARRL10") == 0)
            strlcpy(state->cabrilloContest, "ARRL-10", sizeof(state->cabrilloContest));
          else if (strcasecmp(contest, "CQWWRTTY") == 0)
            strlcpy(state->cabrilloContest, "CQ-WW-RTTY", sizeof(state->cabrilloContest));
          else if (strcasecmp(contest, "ARRLDX") == 0)
            strlcpy(state->cabrilloContest,
                    (strncmp(probe.entry.mode, "CW", 2) == 0) ? "ARRL-DX-CW" : "ARRL-DX-SSB",
                    sizeof(state->cabrilloContest));
          else {
            size_t j = 0;
            for (size_t i = 0; contest[i] && j + 1 < sizeof(state->cabrilloContest); ++i) {
              unsigned char c = (unsigned char)contest[i];
              if (isalnum(c)) state->cabrilloContest[j++] = toupper(c);
              else if (c == '-' || c == '_') state->cabrilloContest[j++] = '-';
            }
            state->cabrilloContest[j] = '\0';
          }
          break;
        }
      }
      state->file.seek(save_pos);
    }

    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    char qso_diag[112];
    snprintf(qso_diag, sizeof(qso_diag),
             "QSO export begin type=%d size=%u free=%u largest=%u",
             type, (unsigned)state->file.size(), (unsigned)free_internal,
             (unsigned)largest_internal);
    webLog.println(qso_diag);

    AsyncWebServerResponse* response = request->beginChunkedResponse(
      type == 4 ? "text/html" : (type == 3 ? "text/csv; charset=utf-8" : "text/plain; charset=utf-8"),
      [state](uint8_t* buffer, size_t maxLen, size_t index) mutable -> size_t {
        (void)index;
        return readQsoChunk(*state, buffer, web_stream_chunk_limit(maxLen));
      });

    if (type == 5) response->addHeader("Content-Disposition", "attachment; filename=contest.log");
    response->addHeader("Server", "ESP Async Web Server");
    response->addHeader("Cache-Control", "no-store");
    if (type == 1 && request->hasParam("_count")) {
      char total_buf[24];
      snprintf(total_buf, sizeof(total_buf), "%u", (unsigned)qso_total_records);
      response->addHeader("X-QSO-Total", total_buf);
    }
    request->send(response);
  }



// Dedicated lightweight READQSO Web stream.  Unlike handleQsoLogDump(), this
// state does not hold the shared Network Arena for the lifetime of a long HTTP
// response.  The source File is opened once and consumed strictly forward;
// there is no record offset/seek protocol and no application-level ACK/FIFO.
struct ReadQsoStreamState {
  File file;
  union qso_union_tag qso;
  char pending[512];
  size_t pending_len = 0;
  size_t pending_off = 0;
  uint32_t records_total = 0;
  uint32_t records_done = 0;
  uint32_t q_records = 0;
  uint32_t deleted_records = 0;
  uint32_t other_records = 0;
  uint32_t bytes_sent = 0;
  uint32_t started_ms = 0;
  bool finished = false;
  bool read_error = false;
  char source_name[20] = {0};

  ~ReadQsoStreamState() {
    if (file) file.close();
  }
};

static size_t readQsoSequentialStreamChunk(ReadQsoStreamState& state,
                                           uint8_t *buffer,
                                           size_t maxLen) {
  if (!buffer || maxLen == 0 || state.finished) return 0;

  // Keep each AsyncTCP producer invocation modest.  TCP itself supplies the
  // ACK/retransmit/back-pressure; this cap only limits work done in one callback.
  const size_t chunkLimit = std::min(web_stream_chunk_limit(maxLen),
                                     (size_t)2048);
  size_t written = 0;

  while (written < chunkLimit) {
    // Finish a formatted line that did not fit in the previous TCP buffer.
    if (state.pending_off < state.pending_len) {
      size_t n = state.pending_len - state.pending_off;
      size_t room = chunkLimit - written;
      if (n > room) n = room;
      memcpy(buffer + written, state.pending + state.pending_off, n);
      state.pending_off += n;
      written += n;
      state.bytes_sent += (uint32_t)n;
      if (state.pending_off < state.pending_len) break;
      state.pending_len = 0;
      state.pending_off = 0;
      continue;
    }

    if (state.records_done >= state.records_total) {
      state.finished = true;
      if (state.file) state.file.close();
      if (console) {
        console->printf("WEB READQSO complete: source=%lu Q=%lu D=%lu other=%lu bytes=%lu ms=%lu\n",
                        (unsigned long)state.records_done,
                        (unsigned long)state.q_records,
                        (unsigned long)state.deleted_records,
                        (unsigned long)state.other_records,
                        (unsigned long)state.bytes_sent,
                        (unsigned long)(millis() - state.started_ms));
      }
      break;
    }

    // Sequential source read only: never seek and never reopen per chunk.
    if (state.file.read(state.qso.all, sizeof(state.qso.all)) != sizeof(state.qso.all)) {
      state.read_error = true;
      state.finished = true;
      if (state.file) state.file.close();
      if (console) {
        console->printf("WEB READQSO stream read error at %lu/%lu\n",
                        (unsigned long)state.records_done,
                        (unsigned long)state.records_total);
      }
      break;
    }
    state.records_done++;

    const char record_type = state.qso.entry.type[0];
    if (record_type == 'Q') {
      state.q_records++;
    } else if (record_type == 'D') {
      state.deleted_records++;
      continue;
    } else {
      state.other_records++;
      // Keep READQSO semantics conservative for now: unknown record types are
      // not exported.  Report the first few so we can distinguish old-format
      // records from record-boundary/corruption problems without a second pass.
      if (console && state.other_records <= 8) {
        const unsigned char t = (unsigned char)record_type;
        console->printf("WEB READQSO non-Q record #%lu source_index=%lu type=0x%02X '%c'\n",
                        (unsigned long)state.other_records,
                        (unsigned long)state.records_done,
                        (unsigned)t,
                        (t >= 32 && t < 127) ? (char)t : '.');
      }
      continue;
    }
    reformat_qso_entry(&state.qso);
    state.pending[0] = '\0';
    sprint_qso_entry(state.pending, &state.qso);
    state.pending_len = strnlen(state.pending, sizeof(state.pending));
    state.pending_off = 0;

    if (state.pending_len >= sizeof(state.pending) - 1) {
      // A normal READQSO line is far smaller than this.  Stop rather than risk
      // emitting a truncated/unterminated record if a corrupt QSO expands badly.
      state.read_error = true;
      state.finished = true;
      if (state.file) state.file.close();
      if (console) console->println("WEB READQSO stream: formatted line too long");
      break;
    }
  }

  return written;
}

// /readqso intentionally has no JavaScript staging page.  Export output is
// sent directly as an HTTP attachment so the browser can write it to disk
// while bytes arrive instead of retaining the entire log in a Blob.


static void handleReadQsoSequentialDownload(AsyncWebServerRequest *request) {
  if (!request) return;
  if (!web_lowmem_admit_heavy(request, "/readqso")) return;

  std::shared_ptr<ReadQsoStreamState> state = std::make_shared<ReadQsoStreamState>();
  if (!state) {
    request->send(503, "text/plain", "Not enough memory for READQSO stream state");
    return;
  }

  if (request->hasParam("num")) {
    String numstr = request->getParam("num")->value();
    char *endp = nullptr;
    long n = strtol(numstr.c_str(), &endp, 10);
    if (endp == numstr.c_str() || *endp != '\0' || n < 0 || n > 999) {
      request->send(400, "text/plain", "Invalid QSO backup number");
      return;
    }
    snprintf(state->source_name, sizeof(state->source_name), "/qsobak.%03ld", n);
  } else {
    strlcpy(state->source_name, qsologfn, sizeof(state->source_name));
  }

  state->file = SD.open(state->source_name, FILE_READ);
  if (!state->file) {
    request->send(404, "text/plain", "QSO log not found");
    return;
  }
  state->records_total = (uint32_t)(state->file.size() / QSO_RECORD_SIZE);
  state->started_ms = millis();

  if (console) {
    console->printf("WEB READQSO download started: source_records=%lu source=%s free=%u largest=%u\n",
                    (unsigned long)state->records_total,
                    state->source_name,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }

  AsyncWebServerResponse *response = request->beginChunkedResponse(
      "text/plain; charset=utf-8",
      [state](uint8_t *buffer, size_t maxLen, size_t index) mutable -> size_t {
        (void)index;
        return readQsoSequentialStreamChunk(*state, buffer, maxLen);
      });
  response->addHeader("Cache-Control", "no-store");
  response->addHeader("Content-Disposition", "attachment; filename=READQSO.TXT");
  request->send(response);
}


// READQSO download from the completed intermediate file.  The generator has
// already written the exact bytes to /READQSO.TXT.  Use a lightweight custom
// response here instead of AsyncFileResponse so HW1 does not accumulate large
// response-side allocations.  Only one READQSO download may be active at a
// time.  The response reports separately how many body bytes were queued and
// how many bytes were acknowledged before the response object is destroyed.
namespace {

static volatile bool paced_download_active = false;
static uint32_t readqso_download_generation = 0;

class ReadQsoAckFileResponse : public AsyncWebServerResponse {
public:
  explicit ReadQsoAckFileResponse(File file, const char *download_name,
                                  const char *content_type = "text/plain; charset=utf-8",
                                  const char *log_label = "READQSO",
                                  bool attachment = true)
      : _file(file),
        _download_name(download_name ? download_name : "EXPORT.DAT"),
        _log_label(log_label ? log_label : "EXPORT"),
        _attachment(attachment) {
    _code = 200;
    _contentType = content_type ? content_type : "application/octet-stream";
    _contentLength = _file ? _file.size() : 0;
    _sendContentLength = true;
    _chunked = false;
    _state = RESPONSE_SETUP;
    _generation = ++readqso_download_generation;

    addHeader("Cache-Control", "no-store");
    addHeader("Connection", "close");
    if (_attachment) {
      String disposition = String("attachment; filename=") + _download_name;
      addHeader("Content-Disposition", disposition.c_str());
    }

    paced_download_active = true;
  }

  ~ReadQsoAckFileResponse() override {
    if (_file) _file.close();
    paced_download_active = false;

    if (console) {
      const size_t ack_body = acknowledgedBodyBytes();
      const bool complete = (_contentLength > 0 && ack_body >= _contentLength);
      console->printf(
          "WEB %s response destroy gen=%lu result=%s state=%u content=%lu "
          "queued=%lu written=%lu ack_raw=%lu ack_body=%lu outstanding=%lu remain=%lu free=%u largest=%u\\n",
          _log_label.c_str(), (unsigned long)_generation, complete ? "COMPLETE" : "ABORTED",
          (unsigned)_state, (unsigned long)_contentLength,
          (unsigned long)_sentLength, (unsigned long)_writtenLength,
          (unsigned long)_ackedLength, (unsigned long)ack_body,
          (unsigned long)(_sentLength > ack_body ? _sentLength - ack_body : 0),
          (unsigned long)(_contentLength > ack_body ? _contentLength - ack_body : 0),
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
  }

  bool _sourceValid() const override { return (bool)_file; }

  void _respond(AsyncWebServerRequest *request) override {
    if (!request || !_file) {
      _state = RESPONSE_FAILED;
      if (request && request->client()) request->client()->close();
      return;
    }

    _head = _assembleHead(request->version());
    _head_offset = 0;
    _state = RESPONSE_HEADERS;
    _last_reported_ack = 0;
    _start_ms = millis();

    if (console) {
      console->printf(
          "WEB %s paced download begin gen=%lu file=%lu head=%lu free=%u largest=%u\\n",
          _log_label.c_str(), (unsigned long)_generation, (unsigned long)_contentLength,
          (unsigned long)_headLength,
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }

    pumpOne(request);
  }

  size_t _ack(AsyncWebServerRequest *request, size_t len, uint32_t time) override {
    (void)time;
    _ackedLength += len;

    const size_t ack_body = acknowledgedBodyBytes();
    if (console && (ack_body == _contentLength || ack_body >= _last_reported_ack + 32768U)) {
      _last_reported_ack = ack_body;
      console->printf(
          "WEB %s ACK gen=%lu body=%lu/%lu raw=%lu queued=%lu outstanding=%lu remain=%lu ms=%lu\\n",
          _log_label.c_str(), (unsigned long)_generation,
          (unsigned long)ack_body, (unsigned long)_contentLength,
          (unsigned long)_ackedLength, (unsigned long)_sentLength,
          (unsigned long)(_sentLength > ack_body ? _sentLength - ack_body : 0),
          (unsigned long)(_contentLength > ack_body ? _contentLength - ack_body : 0),
          (unsigned long)(millis() - _start_ms));
    }

    const size_t target = _headLength + _contentLength;
    if (_sentLength >= _contentLength && _ackedLength >= target) {
      _state = RESPONSE_END;
      if (console) {
        console->printf(
            "WEB %s fully ACKed gen=%lu body=%lu/%lu raw=%lu target=%lu ms=%lu\\n",
            _log_label.c_str(), (unsigned long)_generation, (unsigned long)ack_body,
            (unsigned long)_contentLength, (unsigned long)_ackedLength,
            (unsigned long)target, (unsigned long)(millis() - _start_ms));
      }
      return 0;
    }

    return pumpOne(request);
  }

private:
  static constexpr size_t SEND_SLICE = 1024;
  File _file;
  String _download_name;
  String _log_label;
  bool _attachment = true;
  String _head;
  size_t _head_offset = 0;
  uint8_t _pending[SEND_SLICE];
  size_t _pending_len = 0;
  size_t _pending_off = 0;
  size_t _last_reported_ack = 0;
  uint32_t _start_ms = 0;
  uint32_t _generation = 0;

  size_t acknowledgedBodyBytes() const {
    if (_ackedLength <= _headLength) return 0;
    const size_t n = _ackedLength - _headLength;
    return n > _contentLength ? _contentLength : n;
  }

  size_t queueBytes(AsyncWebServerRequest *request, const uint8_t *data, size_t len) {
    if (!request || !request->client() || !data || !len) return 0;
    const size_t room = request->client()->space();
    if (!room) return 0;
    const size_t n = len < room ? len : room;
    const size_t added = request->client()->add((const char *)data, n);
    if (added) {
      request->client()->send();
      _writtenLength += added;
    }
    return added;
  }

  size_t pumpOne(AsyncWebServerRequest *request) {
    if (!request || !request->client()) return 0;

    if (_state == RESPONSE_HEADERS) {
      if (_head_offset < _head.length()) {
        const size_t added = queueBytes(
            request, (const uint8_t *)_head.c_str() + _head_offset,
            _head.length() - _head_offset);
        _head_offset += added;
        if (_head_offset < _head.length()) return added;
      }
      _head = String();
      _state = RESPONSE_CONTENT;
    }

    if (_state != RESPONSE_CONTENT && _state != RESPONSE_WAIT_ACK) return 0;

    // Keep the first body chunk out of AsyncTCP until the complete HTTP head
    // has been acknowledged.  This minimizes peak outstanding bytes.
    if (_ackedLength < _headLength) {
      _state = RESPONSE_WAIT_ACK;
      return 0;
    }

    // Strict one-chunk-in-flight pacing: do not queue another body byte until
    // every body byte previously queued has been acknowledged by TCP.
    const size_t ack_body_now = acknowledgedBodyBytes();
    if (_sentLength > ack_body_now) {
      _state = RESPONSE_WAIT_ACK;
      return 0;
    }
    if (_state == RESPONSE_WAIT_ACK) _state = RESPONSE_CONTENT;

    // If a previous File.read() was only partially accepted by AsyncTCP, send
    // the remainder first.  _sentLength counts only bytes actually queued.
    if (_pending_off < _pending_len) {
      const size_t added = queueBytes(request, _pending + _pending_off,
                                      _pending_len - _pending_off);
      _pending_off += added;
      _sentLength += added;
      if (_pending_off >= _pending_len) _pending_len = _pending_off = 0;
      if (added) _state = RESPONSE_WAIT_ACK;
      return added;
    }

    if (_sentLength >= _contentLength) {
      _state = RESPONSE_WAIT_ACK;
      return 0;
    }

    const size_t room = request->client()->space();
    if (!room) return 0;
    size_t want = _contentLength - _sentLength;
    if (want > SEND_SLICE) want = SEND_SLICE;
    if (want > room) want = room;
    if (!want) return 0;

    const size_t got = _file.read(_pending, want);
    if (!got) {
      _state = RESPONSE_FAILED;
      if (console) {
        console->printf("WEB %s paced download read error gen=%lu queued=%lu/%lu\n",
                        _log_label.c_str(), (unsigned long)_generation, (unsigned long)_sentLength,
                        (unsigned long)_contentLength);
      }
      request->client()->close();
      return 0;
    }

    _pending_len = got;
    _pending_off = 0;

    const size_t added = queueBytes(request, _pending, _pending_len);
    _pending_off = added;
    _sentLength += added;
    if (_pending_off >= _pending_len) _pending_len = _pending_off = 0;
    if (added) _state = RESPONSE_WAIT_ACK;
    if (_sentLength >= _contentLength && _pending_len == 0) {
      _state = RESPONSE_WAIT_ACK;
    }
    return added;
  }
};

}  // namespace

static void handle_web_filelist_download(AsyncWebServerRequest *request) {
  if (!request) return;
  if (web_filelist_job.phase != WEB_FILELIST_READY) {
    request->send(409, "text/plain", "File list is not ready");
    return;
  }
  if (request->hasParam("generation")) {
    const uint32_t g = strtoul(request->getParam("generation")->value().c_str(), nullptr, 10);
    if (g != web_filelist_job.generation) {
      request->send(409, "text/plain", "Stale file list generation");
      return;
    }
  }
  if (paced_download_active) {
    request->send(409, "text/plain", "Another paced download is active");
    return;
  }
  File f = SD.open(WEB_FILELIST_OUT, FILE_READ);
  if (!f) {
    request->send(404, "text/plain", "Prepared file list missing");
    return;
  }
  ReadQsoAckFileResponse *response = new (std::nothrow) ReadQsoAckFileResponse(
      f, "WEBFL.HTM", "text/html; charset=utf-8", "FILELIST", false);
  if (!response) {
    f.close();
    request->send(503, "text/plain", "Not enough memory for file list response");
    return;
  }
  request->send(response);
}

static void handleReadQsoFixedDownload(AsyncWebServerRequest *request) {
  if (!request) return;
  if (!web_lowmem_admit_heavy(request, "/readqso/download")) return;

  if (paced_download_active) {
    if (console) console->println("WEB READQSO download rejected: previous response still active");
    AsyncWebServerResponse *busy = request->beginResponse(
        409, "text/plain", "Previous READQSO download is still active; retry after it closes.");
    busy->addHeader("Connection", "close");
    request->send(busy);
    return;
  }

  struct qso_web_export_info info;
  get_read_qso_web_export_info(&info);
  if (!info.complete || info.failed || info.cancelled) {
    request->send(409, "text/plain", "READQSO file is not ready yet");
    return;
  }
  if (!SD.exists("/READQSO.TXT")) {
    request->send(404, "text/plain", "READQSO.TXT not found");
    return;
  }

  File f = SD.open("/READQSO.TXT", FILE_READ);
  if (!f) {
    request->send(404, "text/plain", "Cannot open READQSO.TXT");
    return;
  }
  const size_t file_bytes = f.size();

  if (console) {
    console->printf(
        "WEB READQSO download request: file_bytes=%lu prepared_bytes=%lu free=%u largest=%u\\n",
        (unsigned long)file_bytes, (unsigned long)info.bytes,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }

  ReadQsoAckFileResponse *response =
      new (std::nothrow) ReadQsoAckFileResponse(f, "READQSO.TXT");
  if (!response) {
    f.close();
    request->send(503, "text/plain", "Not enough memory for READQSO download response");
    return;
  }
  if (!response->_sourceValid()) {
    delete response;
    request->send(500, "text/plain", "READQSO download source invalid");
    return;
  }

  request->send(response);
}

static void handleReadQsoPreparePage(AsyncWebServerRequest *request) {
  if (!request) return;
  if (!web_lowmem_admit_heavy(request, "/readqso")) return;

  String numstr = request->hasParam("num") ? request->getParam("num")->value() : "";
  String conteststr = request->hasParam("contest") ? request->getParam("contest")->value() : "";
  if (!start_read_qso_web_file_job(numstr.c_str(), conteststr.c_str())) {
    request->send(409, "text/plain", "QSO file operation busy or source log unavailable");
    return;
  }

  String suffix = numstr.length() ? (String("?num=") + numstr) : String("");
  String html;
  html.reserve(900);
  html += F("<!doctype html><meta charset=utf-8><title>READQSO</title><pre id=s>Preparing READQSO");
  if (conteststr.length()) { html += F(" contest="); html += conteststr; }
  html += F("...</pre><script>");
  html += F("const S=document.getElementById('s');const U='/api/readqso/status';async function p(){try{const r=await fetch(U,{cache:'no-store'});const j=await r.json();S.textContent=`Preparing READQSO: ${j.done}/${j.total} records\\n${j.bytes} bytes`;if(j.failed||j.cancelled){S.textContent+='\\nFailed';return;}if(j.complete){location.href='/api/readqso/download");
  html += suffix;
  html += F("';return;}}catch(e){S.textContent='Status retry: '+e;}setTimeout(p,500);}p();</script>");
  request->send(200, "text/html; charset=utf-8", html);
}


// Generic prepared Web export.  Large QSO-derived downloads are generated
// sequentially on the main loop into a small SD intermediate file and then
// sent through the same 1 KiB strict one-in-flight ACK-paced response used by
// READQSO.  Only one prepared export job is active at a time.
namespace {

enum WebPreparedExportType {
  WEB_EXPORT_DUMP = 0,
  WEB_EXPORT_ADIF = 2,
  WEB_EXPORT_CSV = 3,
  WEB_EXPORT_JARL = 4,
  WEB_EXPORT_CABRILLO = 5
};

enum WebPreparedExportPhase {
  WEB_EXPORT_IDLE = 0,
  WEB_EXPORT_SCAN_META,
  WEB_EXPORT_OPEN_OUTPUT,
  WEB_EXPORT_GENERATE,
  WEB_EXPORT_FINISH,
  WEB_EXPORT_READY,
  WEB_EXPORT_FAILED
};

struct WebPreparedExportJob {
  WebPreparedExportPhase phase = WEB_EXPORT_IDLE;
  int type = WEB_EXPORT_DUMP;
  File src;
  File dst;
  union qso_union_tag qso;
  char source_name[24] = {0};
  char temp_name[20] = "/WEBEXP.TMP";
  char final_name[20] = "/WEBEXP.OUT";
  char download_name[40] = "EXPORT.DAT";
  char content_type[48] = "application/octet-stream";
  char log_label[20] = "EXPORT";
  char park[24] = {0};
  char summit[24] = {0};
  char cabrillo_source_contest[40] = {0};
  char cabrillo_contest[40] = {0};
  char cabrillo_call[LEN_QSO_CALLSIGN + 1] = {0};
  uint32_t generation = 0;
  uint32_t started_ms = 0;
  uint32_t records_total = 0;
  uint32_t records_done = 0;
  uint32_t q_records = 0;
  uint32_t d_records = 0;
  uint32_t other_records = 0;
  uint32_t bytes = 0;
  bool attachment = true;
  bool header_done = false;
  bool footer_done = false;
};

static WebPreparedExportJob web_prepared_export;
static uint32_t web_prepared_export_generation = 0;

static void web_export_close_files() {
  if (web_prepared_export.src) web_prepared_export.src.close();
  if (web_prepared_export.dst) web_prepared_export.dst.close();
}

static void web_export_fail(const char *msg) {
  web_export_close_files();
  if (SD.exists(web_prepared_export.temp_name)) SD.remove(web_prepared_export.temp_name);
  web_prepared_export.phase = WEB_EXPORT_FAILED;
  if (console) console->printf("WEB %s export failed: %s\n",
                               web_prepared_export.log_label,
                               msg ? msg : "unknown");
}

static bool web_export_write(const void *data, size_t len) {
  if (!len) return true;
  if (!web_prepared_export.dst) return false;
  const size_t nw = web_prepared_export.dst.write((const uint8_t *)data, len);
  if (nw != len) return false;
  web_prepared_export.bytes += (uint32_t)nw;
  return true;
}

static bool web_export_write_text(const char *text) {
  return text ? web_export_write(text, strlen(text)) : true;
}

static bool web_export_match_location(const union qso_union_tag *qso) {
  if (!qso) return false;
  if (web_prepared_export.park[0]) {
    const char *p = strstr(qso->entry.remarks, "POTA_MY:");
    if (!p) return false;
    p += 8;
    char code[24]; size_t i = 0;
    while (*p && !isspace((unsigned char)*p) && i + 1 < sizeof(code)) code[i++] = *p++;
    code[i] = '\0';
    if (strcmp(code, web_prepared_export.park) != 0) return false;
  }
  if (web_prepared_export.summit[0]) {
    const char *p = strstr(qso->entry.remarks, "SOTA_MY:");
    if (!p) return false;
    p += 8;
    char code[24]; size_t i = 0;
    while (*p && !isspace((unsigned char)*p) && i + 1 < sizeof(code)) code[i++] = *p++;
    code[i] = '\0';
    if (strcmp(code, web_prepared_export.summit) != 0) return false;
  }
  return true;
}

// Return contest-tag state for Cabrillo export.
//   1: explicit C:<name>
//   0: legacy record without C: (belongs to the selected contest)
//  -1: explicit C:- (OFFCONTEST; exclude from Cabrillo)
static int web_cabrillo_contest_tag_state(const union qso_union_tag *qso,
                                          char *out, size_t out_size) {
  if (out && out_size) out[0] = '\0';
  if (!qso || !out || out_size == 0) return 0;
  const char *p = strstr(qso->entry.remarks, "C:");
  if (!p) return 0;
  p += 2;
  size_t n = 0;
  while (*p && *p != ' ' && *p != '\r' && *p != '\n') {
    if (n + 1 < out_size) out[n++] = *p;
    ++p;
  }
  out[n] = '\0';
  if (n == 0) return 0;
  if (strcmp(out, "-") == 0) {
    out[0] = '\0';
    return -1;
  }
  return 1;
}

static void web_export_set_cabrillo_name(const char *contest, const char *mode) {
  if (!contest || !*contest) {
    strlcpy(web_prepared_export.cabrillo_contest, "UNKNOWN",
            sizeof(web_prepared_export.cabrillo_contest));
    return;
  }
  if (strcasecmp(contest, "ARRL10m") == 0 || strcasecmp(contest, "ARRL10") == 0)
    strlcpy(web_prepared_export.cabrillo_contest, "ARRL-10", sizeof(web_prepared_export.cabrillo_contest));
  else if (strcasecmp(contest, "CQWWRTTY") == 0)
    strlcpy(web_prepared_export.cabrillo_contest, "CQ-WW-RTTY", sizeof(web_prepared_export.cabrillo_contest));
  else if (strcasecmp(contest, "ARRLDX") == 0)
    strlcpy(web_prepared_export.cabrillo_contest,
            (mode && strncmp(mode, "CW", 2) == 0) ? "ARRL-DX-CW" : "ARRL-DX-SSB",
            sizeof(web_prepared_export.cabrillo_contest));
  else {
    size_t j = 0;
    for (size_t i = 0; contest[i] && j + 1 < sizeof(web_prepared_export.cabrillo_contest); ++i) {
      const unsigned char c = (unsigned char)contest[i];
      if (isalnum(c)) web_prepared_export.cabrillo_contest[j++] = toupper(c);
      else if (c == '-' || c == '_') web_prepared_export.cabrillo_contest[j++] = '-';
    }
    web_prepared_export.cabrillo_contest[j] = '\0';
  }
}

static bool web_export_open_source() {
  if (web_prepared_export.src) web_prepared_export.src.close();
  web_prepared_export.src = SD.open(web_prepared_export.source_name, FILE_READ);
  return (bool)web_prepared_export.src;
}

static bool start_web_prepared_export(AsyncWebServerRequest *request, int type) {
  if (!request) return false;
  if (web_prepared_export.phase != WEB_EXPORT_IDLE &&
      web_prepared_export.phase != WEB_EXPORT_READY &&
      web_prepared_export.phase != WEB_EXPORT_FAILED) return false;
  if (paced_download_active) return false;

  web_export_close_files();
  if (SD.exists("/WEBEXP.TMP")) SD.remove("/WEBEXP.TMP");
  if (SD.exists("/WEBEXP.OUT")) SD.remove("/WEBEXP.OUT");
  web_prepared_export = WebPreparedExportJob();
  web_prepared_export.type = type;
  web_prepared_export.generation = ++web_prepared_export_generation;
  web_prepared_export.started_ms = millis();

  String numstr = request->hasParam("num") ? request->getParam("num")->value() : "";
  if (numstr.length())
    snprintf(web_prepared_export.source_name, sizeof(web_prepared_export.source_name), "/qsobak.%s", numstr.c_str());
  else
    strlcpy(web_prepared_export.source_name, qsologfn, sizeof(web_prepared_export.source_name));

  if (!SD.exists(web_prepared_export.source_name)) {
    web_prepared_export.phase = WEB_EXPORT_FAILED;
    return false;
  }
  if (request->hasParam("park"))
    strlcpy(web_prepared_export.park, request->getParam("park")->value().c_str(), sizeof(web_prepared_export.park));
  if (request->hasParam("summit"))
    strlcpy(web_prepared_export.summit, request->getParam("summit")->value().c_str(), sizeof(web_prepared_export.summit));

  switch (type) {
    case WEB_EXPORT_DUMP:
      strlcpy(web_prepared_export.download_name, "DUMPQSO.BIN", sizeof(web_prepared_export.download_name));
      strlcpy(web_prepared_export.content_type, "application/octet-stream", sizeof(web_prepared_export.content_type));
      strlcpy(web_prepared_export.log_label, "DUMPQSO", sizeof(web_prepared_export.log_label));
      break;
    case WEB_EXPORT_ADIF:
      strlcpy(web_prepared_export.download_name, "DVPLOGGER.ADI", sizeof(web_prepared_export.download_name));
      strlcpy(web_prepared_export.content_type, "text/plain; charset=utf-8", sizeof(web_prepared_export.content_type));
      strlcpy(web_prepared_export.log_label, "ADIF", sizeof(web_prepared_export.log_label));
      break;
    case WEB_EXPORT_CSV:
      strlcpy(web_prepared_export.download_name, "HAMLOG.CSV", sizeof(web_prepared_export.download_name));
      strlcpy(web_prepared_export.content_type, "text/csv; charset=utf-8", sizeof(web_prepared_export.content_type));
      strlcpy(web_prepared_export.log_label, "CSV", sizeof(web_prepared_export.log_label));
      break;
    case WEB_EXPORT_JARL:
      strlcpy(web_prepared_export.download_name, "JARLLOG.HTML", sizeof(web_prepared_export.download_name));
      strlcpy(web_prepared_export.content_type, "text/html; charset=utf-8", sizeof(web_prepared_export.content_type));
      strlcpy(web_prepared_export.log_label, "JARLLOG", sizeof(web_prepared_export.log_label));
      web_prepared_export.attachment = false; // preserve auto-submit behavior
      break;
    case WEB_EXPORT_CABRILLO:
      strlcpy(web_prepared_export.download_name, "CONTEST.LOG", sizeof(web_prepared_export.download_name));
      strlcpy(web_prepared_export.content_type, "text/plain; charset=utf-8", sizeof(web_prepared_export.content_type));
      strlcpy(web_prepared_export.log_label, "CABRILLO", sizeof(web_prepared_export.log_label));
      strlcpy(web_prepared_export.cabrillo_call, plogw->my_callsign + 2, sizeof(web_prepared_export.cabrillo_call));
      if (request->hasParam("contest") && request->getParam("contest")->value().length())
        strlcpy(web_prepared_export.cabrillo_source_contest,
                request->getParam("contest")->value().c_str(),
                sizeof(web_prepared_export.cabrillo_source_contest));
      else if (plogw->contest_name[2])
        strlcpy(web_prepared_export.cabrillo_source_contest, plogw->contest_name + 2,
                sizeof(web_prepared_export.cabrillo_source_contest));
      break;
    default:
      return false;
  }

  if (type == WEB_EXPORT_ADIF) {
    if (web_prepared_export.park[0]) {
      snprintf(web_prepared_export.download_name, sizeof(web_prepared_export.download_name),
               "pota_log_%s.adi", web_prepared_export.park);
    } else if (web_prepared_export.summit[0]) {
      char safe[24]; strlcpy(safe, web_prepared_export.summit, sizeof(safe));
      for (size_t i=0; safe[i]; ++i) if (safe[i] == '/') safe[i] = '_';
      snprintf(web_prepared_export.download_name, sizeof(web_prepared_export.download_name),
               "sota_log_%s.adi", safe);
    }
  }

  if (!web_export_open_source()) {
    web_prepared_export.phase = WEB_EXPORT_FAILED;
    return false;
  }
  web_prepared_export.records_total = web_prepared_export.src.size() / sizeof(web_prepared_export.qso.all);
  web_prepared_export.records_done = 0;
  web_prepared_export.phase = (type == WEB_EXPORT_CABRILLO) ? WEB_EXPORT_SCAN_META : WEB_EXPORT_OPEN_OUTPUT;
  if (console) console->printf("WEB %s export generation started: source=%s records=%lu\n",
                               web_prepared_export.log_label,
                               web_prepared_export.source_name,
                               (unsigned long)web_prepared_export.records_total);
  return true;
}

static bool web_export_write_header() {
  char buf[1024]; buf[0] = '\0';
  if (web_prepared_export.type == WEB_EXPORT_ADIF) {
    strlcpy(buf, "<eoh>\n", sizeof(buf));
  } else if (web_prepared_export.type == WEB_EXPORT_JARL) {
    snprintf(buf, sizeof(buf),
      "<body onload=\"document.getElementById('form').submit()\"><form id=\"form\" method=\"POST\" action=\"https://contest.jarl.org/cgi-bin/logsheetform.cgi\"> <input type=\"hidden\" name=\"command\" value=\"load\" />    <textarea name=\"logsheet_file\" cols=\"80\" rows=\"10\">\r\nDVPlogger text log follows; time:%s\r\n",
      plogw->tm);
  } else if (web_prepared_export.type == WEB_EXPORT_CABRILLO) {
    int n = snprintf(buf, sizeof(buf),
      "START-OF-LOG: 3.0\r\nCALLSIGN: %s\r\nCONTEST: %s\r\nCREATED-BY: DVPlogger\r\n",
      web_prepared_export.cabrillo_call[0] ? web_prepared_export.cabrillo_call : plogw->my_callsign + 2,
      web_prepared_export.cabrillo_contest[0] ? web_prepared_export.cabrillo_contest : "UNKNOWN");
    size_t used = n > 0 ? std::min((size_t)n, sizeof(buf)-1) : 0;
    const char *email = plogw->email_addr + 2;
    if (email[0] && strcasecmp(email, "email@address") != 0 && used < sizeof(buf)-1) {
      n = snprintf(buf + used, sizeof(buf)-used, "EMAIL: %s\r\n", email);
      if (n > 0) used += std::min((size_t)n, sizeof(buf)-1-used);
    }
    const char *name = plogw->my_name + 2;
    if (name[0] && strcasecmp(name, "NoName") != 0 && used < sizeof(buf)-1)
      snprintf(buf + used, sizeof(buf)-used, "NAME: %.75s\r\n", name);
  }
  return web_export_write_text(buf);
}

static bool web_export_write_footer() {
  if (web_prepared_export.type == WEB_EXPORT_CABRILLO)
    return web_export_write_text("END-OF-LOG:\r\n");
  if (web_prepared_export.type == WEB_EXPORT_JARL) {
    char footer[96];
    const char *src_label = (strcmp(web_prepared_export.source_name, qsologfn) == 0)
        ? "(current)" : web_prepared_export.source_name;
    snprintf(footer, sizeof(footer), "---- end of file %s -----\n", src_label);
    if (!web_export_write_text(footer)) return false;
    return web_export_write_text("</textarea> <br /><input type=\"submit\" value=\"send to logsheetform\" /></form></body>");
  }
  return true;
}

static void process_web_prepared_export_job_internal() {
  static const unsigned BATCH = 16;
  if (web_prepared_export.phase == WEB_EXPORT_IDLE ||
      web_prepared_export.phase == WEB_EXPORT_READY ||
      web_prepared_export.phase == WEB_EXPORT_FAILED) return;

  if (web_prepared_export.phase == WEB_EXPORT_SCAN_META) {
    for (unsigned b=0; b<BATCH; ++b) {
      if (!web_prepared_export.src.available()) {
        if (!web_prepared_export.cabrillo_source_contest[0])
          strlcpy(web_prepared_export.cabrillo_source_contest, "UNKNOWN", sizeof(web_prepared_export.cabrillo_source_contest));
        if (!web_prepared_export.cabrillo_contest[0])
          web_export_set_cabrillo_name(web_prepared_export.cabrillo_source_contest, "");
        web_prepared_export.src.close();
        if (!web_export_open_source()) { web_export_fail("cannot reopen source"); return; }
        web_prepared_export.records_done = 0;
        web_prepared_export.phase = WEB_EXPORT_OPEN_OUTPUT;
        return;
      }
      if (web_prepared_export.src.read(web_prepared_export.qso.all, sizeof(web_prepared_export.qso.all)) != sizeof(web_prepared_export.qso.all)) {
        web_export_fail("metadata scan read error"); return;
      }
      union qso_union_tag probe = web_prepared_export.qso;
      reformat_qso_entry(&probe);
      if (probe.entry.type[0] != 'Q') continue;
      if (!web_prepared_export.cabrillo_call[0] && probe.entry.mycall[0])
        strlcpy(web_prepared_export.cabrillo_call, probe.entry.mycall, sizeof(web_prepared_export.cabrillo_call));
      char contest[40];
      const int contest_tag = web_cabrillo_contest_tag_state(&probe, contest, sizeof(contest));
      if (contest_tag < 0) continue;  // explicit C:- / OFFCONTEST
      if (contest_tag > 0) {
        if (!web_prepared_export.cabrillo_source_contest[0])
          strlcpy(web_prepared_export.cabrillo_source_contest, contest, sizeof(web_prepared_export.cabrillo_source_contest));
        if (strcasecmp(contest, web_prepared_export.cabrillo_source_contest) != 0) continue;
        if (!web_prepared_export.cabrillo_contest[0])
          web_export_set_cabrillo_name(contest, probe.entry.mode);
      } else {
        // Legacy QSO without C: belongs to the selected contest, matching
        // MAKEDUPE compatibility behavior.  Do not discard it.
        if (!web_prepared_export.cabrillo_contest[0] && web_prepared_export.cabrillo_source_contest[0])
          web_export_set_cabrillo_name(web_prepared_export.cabrillo_source_contest, probe.entry.mode);
      }
    }
    return;
  }

  if (web_prepared_export.phase == WEB_EXPORT_OPEN_OUTPUT) {
    if (SD.exists(web_prepared_export.temp_name)) SD.remove(web_prepared_export.temp_name);
    web_prepared_export.dst = SD.open(web_prepared_export.temp_name, FILE_WRITE);
    if (!web_prepared_export.dst) { web_export_fail("cannot create temp file"); return; }
    web_prepared_export.bytes = 0;
    if (!web_export_write_header()) { web_export_fail("header write error"); return; }
    web_prepared_export.phase = WEB_EXPORT_GENERATE;
    return;
  }

  if (web_prepared_export.phase == WEB_EXPORT_GENERATE) {
    char line[1024];
    for (unsigned b=0; b<BATCH; ++b) {
      if (!web_prepared_export.src.available()) {
        web_prepared_export.phase = WEB_EXPORT_FINISH;
        return;
      }
      if (web_prepared_export.src.read(web_prepared_export.qso.all, sizeof(web_prepared_export.qso.all)) != sizeof(web_prepared_export.qso.all)) {
        web_export_fail("source read error"); return;
      }
      web_prepared_export.records_done++;
      if (web_prepared_export.type == WEB_EXPORT_DUMP) {
        if (!web_export_write(web_prepared_export.qso.all, sizeof(web_prepared_export.qso.all))) {
          web_export_fail("dump write error"); return;
        }
        continue;
      }
      const char record_type = web_prepared_export.qso.entry.type[0];
      if (record_type == 'Q') web_prepared_export.q_records++;
      else if (record_type == 'D') web_prepared_export.d_records++;
      else web_prepared_export.other_records++;
      reformat_qso_entry(&web_prepared_export.qso);
      if (!web_export_match_location(&web_prepared_export.qso)) continue;
      line[0] = '\0';
      if (web_prepared_export.type == WEB_EXPORT_ADIF) {
        sprint_qso_entry_adif(line, &web_prepared_export.qso);
      } else if (web_prepared_export.type == WEB_EXPORT_CSV) {
        sprint_qso_entry_hamlogcsv(line, &web_prepared_export.qso);
      } else if (web_prepared_export.type == WEB_EXPORT_JARL) {
        sprint_qso_entry(line, &web_prepared_export.qso);
      } else if (web_prepared_export.type == WEB_EXPORT_CABRILLO) {
        if (record_type != 'Q') continue;
        char contest[40];
        const int contest_tag = web_cabrillo_contest_tag_state(&web_prepared_export.qso, contest, sizeof(contest));
        if (contest_tag < 0) continue;  // explicit C:- / OFFCONTEST
        if (contest_tag > 0 && web_prepared_export.cabrillo_source_contest[0] &&
            strcasecmp(contest, web_prepared_export.cabrillo_source_contest) != 0) continue;
        // contest_tag == 0 is a legacy QSO without C:.  Keep it as part of
        // the currently selected contest, same as MAKEDUPE compatibility.
        sprint_qso_entry_cabrillo(line, &web_prepared_export.qso);
      }
      const size_t n = strnlen(line, sizeof(line));
      if (n >= sizeof(line)-1) { web_export_fail("formatted line too large"); return; }
      if (!web_export_write(line, n)) { web_export_fail("formatted write error"); return; }
    }
    return;
  }

  if (web_prepared_export.phase == WEB_EXPORT_FINISH) {
    if (!web_export_write_footer()) { web_export_fail("footer write error"); return; }
    if (web_prepared_export.dst) { web_prepared_export.dst.flush(); web_prepared_export.dst.close(); }
    if (web_prepared_export.src) web_prepared_export.src.close();
    if (SD.exists(web_prepared_export.final_name)) SD.remove(web_prepared_export.final_name);
    if (!SD.rename(web_prepared_export.temp_name, web_prepared_export.final_name)) {
      web_export_fail("rename temp file failed"); return;
    }
    File f = SD.open(web_prepared_export.final_name, FILE_READ);
    if (f) { web_prepared_export.bytes = f.size(); f.close(); }
    web_prepared_export.phase = WEB_EXPORT_READY;
    if (console) console->printf(
      "WEB %s export ready: source=%lu Q=%lu D=%lu other=%lu bytes=%lu ms=%lu\n",
      web_prepared_export.log_label,
      (unsigned long)web_prepared_export.records_total,
      (unsigned long)web_prepared_export.q_records,
      (unsigned long)web_prepared_export.d_records,
      (unsigned long)web_prepared_export.other_records,
      (unsigned long)web_prepared_export.bytes,
      (unsigned long)(millis()-web_prepared_export.started_ms));
  }
}

static void handle_web_prepared_export_status(AsyncWebServerRequest *request) {
  char json[320];
  const bool ready = web_prepared_export.phase == WEB_EXPORT_READY;
  const bool failed = web_prepared_export.phase == WEB_EXPORT_FAILED;
  const bool active = !ready && !failed && web_prepared_export.phase != WEB_EXPORT_IDLE;
  snprintf(json, sizeof(json),
    "{\"generation\":%lu,\"active\":%s,\"ready\":%s,\"failed\":%s,\"done\":%lu,\"total\":%lu,\"bytes\":%lu}",
    (unsigned long)web_prepared_export.generation,
    active?"true":"false", ready?"true":"false", failed?"true":"false",
    (unsigned long)web_prepared_export.records_done,
    (unsigned long)web_prepared_export.records_total,
    (unsigned long)web_prepared_export.bytes);
  request->send(200, "application/json", json);
}

static void handle_web_prepared_export_download(AsyncWebServerRequest *request) {
  if (!request) return;
  if (web_prepared_export.phase != WEB_EXPORT_READY) {
    request->send(409, "text/plain", "Export is not ready"); return;
  }
  if (request->hasParam("generation")) {
    const uint32_t g = strtoul(request->getParam("generation")->value().c_str(), nullptr, 10);
    if (g != web_prepared_export.generation) { request->send(409, "text/plain", "Stale export generation"); return; }
  }
  if (paced_download_active) {
    request->send(409, "text/plain", "Another paced download is active"); return;
  }
  File f = SD.open(web_prepared_export.final_name, FILE_READ);
  if (!f) { request->send(404, "text/plain", "Prepared export file missing"); return; }
  ReadQsoAckFileResponse *response = new (std::nothrow) ReadQsoAckFileResponse(
      f, web_prepared_export.download_name, web_prepared_export.content_type,
      web_prepared_export.log_label, web_prepared_export.attachment);
  if (!response) { f.close(); request->send(503, "text/plain", "Not enough memory for export response"); return; }
  request->send(response);
}

static void handle_web_prepared_export_page(AsyncWebServerRequest *request, int type) {
  if (!web_lowmem_admit_heavy(request, "/export")) return;
  if (!start_web_prepared_export(request, type)) {
    request->send(409, "text/plain", "Export busy or source unavailable"); return;
  }
  const uint32_t generation = web_prepared_export.generation;
  char html[900];
  snprintf(html, sizeof(html),
    "<!doctype html><meta charset=utf-8><title>Export</title><pre id=s>Preparing %s...</pre>"
    "<script>const S=document.getElementById('s'),G=%lu;async function p(){try{const r=await fetch('/api/export/status',{cache:'no-store'});const j=await r.json();if(j.generation!==G){S.textContent='Export replaced';return;}S.textContent='Preparing %s: '+j.done+'/'+j.total+' records\\n'+j.bytes+' bytes';if(j.failed){S.textContent+='\\nFailed';return;}if(j.ready){location.href='/api/export/download?generation='+G;return;}}catch(e){S.textContent='Status retry: '+e;}setTimeout(p,500);}p();</script>",
    web_prepared_export.log_label, (unsigned long)generation, web_prepared_export.log_label);
  request->send(200, "text/html; charset=utf-8", html);
}

} // namespace

void process_web_prepared_export_job() {
  process_web_prepared_export_job_internal();
}

void process_web_filelist_job() {
  process_web_filelist_job_internal();
}

struct ReadQsoChunkLease {
  uint32_t sequence;
  explicit ReadQsoChunkLease(uint32_t s) : sequence(s) {}
  ~ReadQsoChunkLease() { release_read_qso_web_chunk(sequence); }
};


const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE HTML>
<html lang="en">
<head>
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <meta charset="UTF-8">
</head>
<body>
  <p><h1>DVPlogger Usage</h1></p>
<p><a href="/jarllog">/jarllog</a> to send log to JARL Log Maker.</p>
<p><a href="/readqso">/readqso</a> to read QSO data in text.</p>
<p><a href="/cabrillo">/cabrillo</a> to download Cabrillo 3.0 contest log.</p>
<p><a href="/csv">/csv</a> to read QSO data in HAMLOG csv.</p>
<p><a href="/adif">/adif</a> to read QSO data in ADIF format.</p>
<p><a href="/dumpqso">/dumpqso</a> to dump backup qso data\n(*) </p>
<p>jarllog,readqso,cabrillo,dumpqso,csv,adif?num=QSOFILENUM(001,...) to process backup QSO files.</p>
<p>?contest=CONTEST でreadqso/cabrilloをRemarksのC:タグで絞り込みます。readqsoはcontest=なしなら全QSOを出力します。</p>
<p>?park=PARK# でPARK#からQRVしたログ(Remarks にPOTA_MY:PARK#)のみ出力します。</p>
<p>?summit=SUMMIT# でSOTA SUMMIT#からQRVしたログ(Remarks にSOTA_MY:SUMMIT#)のみ出力します。</p>
<p><a href="/potahelp?lang=ja">POTA helper (jp)</a> <a href="/potahelp?lang=en">(en)</a> Nearest-park search / ADIF export</p>
<p><a href="/sotahelp?lang=ja">SOTA helper (jp)</a> <a href="/sotahelp?lang=en">(en)</a> Nearest-summit search / ADIF export</p>
<p><a href="/settings">/settings</a> View/Edit Logger Settings</p>
<p><a href="/status">/status</a> DVPlogger Status</p>
<p><a href="/contests?lang=ja">Contest settings (jp)</a> <a href="/contests?lang=en">(en)</a></p>
<p><a href="/rigs">/rigs</a> View/Edit RIG Settings</p>
<p><a href="/bandmap">/bandmap</a> Multi-band Bandmap</p>
<p><a href="/ble">/ble</a> Bluetooth keyboard settings (Classic HID / BLE HID)</p>
<p><a href="https://github.com/JK1DVP/dvplogger/blob/main/DVPlogger_manual_260827.pdf">Manual DVPlogger_manual_260827.pdf</a></p>
<p><a href="/op">/op</a> Web Opeartion Window</p>
<p><a href="/sat">/sat</a> Satellite Operation Helper</p>
<p><a href="/location">/location</a> Smartphone / map location setup</p>

  <p><h1>File Upload</h1></p>
  <p>SD Free: <span id="sdFree">...</span> | SD Used: <span id="sdUsed">...</span> | SD Total: <span id="sdTotal">...</span></p>
  <form method="POST" action="/upload" enctype="multipart/form-data"><input type="file" name="data"/><input type="submit" name="upload" value="Upload" title="Upload File"></form>
<p>パーシャルチェックのファイルはname.pck (8.3形式)でアップロードしてください。</p>
<p>CALLHISTnameとコマンドを入力すると、name.pckを読み込みます。</p>
  <p>ファイルアップロードの開始終了は表示されませんので、ファイルリスト更新までお待ちください。</p>
<p>After clicking upload it will take some time for the file to firstly upload and then be written to the SD card, there is no indicator that the upload began.  Please be patient.</p>
  <p>Once uploaded the page will refresh and the newly uploaded file will appear in the file list.</p>
  <p>If a file does not appear, it will be because the file was too big, or had unusual characters in the file name (like spaces).</p>
  <p>You can see the progress of the upload by watching the serial output.</p>
  <div id="filelist">Loading SD file list...</div>
<script>
// Fetch small dynamic values only after the static root page has completed.
// Do these sequentially on low-memory hardware so two AsyncTCP responses do
// not compete for the same small internal-RAM send window.
new Promise(function(resolve){ setTimeout(resolve, 500); })
  .then(function(){ return fetch('/api/storage', {cache:'no-store'}); })
  .then(function(r){ if(!r.ok) throw new Error('HTTP '+r.status); return r.json(); })
  .then(function(j){
    document.getElementById('sdFree').textContent=j.free;
    document.getElementById('sdUsed').textContent=j.used;
    document.getElementById('sdTotal').textContent=j.total;
    return new Promise(function(resolve){ setTimeout(resolve, 1000); });
  })
  .then(function(){ return fetch('/api/filelist/prepare', {cache:'no-store'}); })
  .then(function(r){ if(!r.ok) throw new Error('HTTP '+r.status); return r.json(); })
  .then(function(j){
    const g=j.generation;
    return new Promise(function(resolve,reject){
      function poll(){
        fetch('/api/filelist/status?generation='+g,{cache:'no-store'})
          .then(function(r){ if(!r.ok) throw new Error('HTTP '+r.status); return r.json(); })
          .then(function(s){
            if(s.failed){ reject(new Error('file list failed')); return; }
            if(s.ready){ resolve(g); return; }
            setTimeout(poll,350);
          }).catch(reject);
      }
      poll();
    });
  })
  .then(function(g){ return fetch('/api/filelist/download?generation='+g, {cache:'no-store'}); })
  .then(function(r){ if(!r.ok) throw new Error('HTTP '+r.status); return r.text(); })
  .then(function(html){ document.getElementById('filelist').innerHTML=html; })
  .catch(function(e){ document.getElementById('filelist').textContent='SD info error: '+e; });
</script>
</body>
</html>
)rawliteral";



static String selectedParkCode  = "";
static String selectedParkName  = "";
static String selectedGrid      = ""; // pota variables

static String selSotaCode="", selSotaName="", selGrid=""; // sota variables

// replace target char * for the given *param_name with *param_value , delimiter *delim (allow single delimiter)
void replace_string(char *target,const char *param_name, const char *param_value,const char *delim)
{
  char *p;char tmpbuf[200];int replaced=0;
  *tmpbuf='\0';
  p=strtok(target,delim);  
  while (p!=NULL) {
    // check if start with param_name
    if (strncmp(p,param_name,strlen(param_name))==0) {
      // this arg start with param_name
      if (!replaced) {
	strcat(tmpbuf,param_name);
	strcat(tmpbuf,param_value);
	strcat(tmpbuf,delim);
	replaced=1;
      }
    } else {
      // other param
      strcat(tmpbuf,p);
      strcat(tmpbuf,delim);
    }
    // next arg
    p=strtok(NULL,delim);
  }
  if (!replaced) {
    // add param and value
    strcat(tmpbuf,param_name);
    strcat(tmpbuf,param_value);
  }
  // copy back to the target
  strcpy(target,tmpbuf);
}



// HIDキーコードに対応するマッピング（JavaScriptのキーコードをUSB HIDキーコードに変換）
const std::map<int, int> keycodeToHid = {
  {8, 0x2A},   // Backspace
  {9, 0x2B},   // Tab
  {13, 0x28},  // Enter
  {27, 0x29},  // Escape
  {32, 0x2C},  // Space
  {65, 0x04},  // 'A'
  {66, 0x05},  // 'B'
  {67, 0x06},  // 'C'
  {68, 0x07},  // 'D'
  {69, 0x08},  // 'E'
  {70, 0x09},  // 'F'
  {71, 0x0A},  // 'G'
  {72, 0x0B},  // 'H'
  {73, 0x0C},  // 'I'
  {74, 0x0D},  // 'J'
  {75, 0x0E},  // 'K'
  {76, 0x0F},  // 'L'
  {77, 0x10},  // 'M'
  {78, 0x11},  // 'N'
  {79, 0x12},  // 'O'
  {80, 0x13},  // 'P'
  {81, 0x14},  // 'Q'
  {82, 0x15},  // 'R'
  {83, 0x16},  // 'S'
  {84, 0x17},  // 'T'
  {85, 0x18},  // 'U'
  {86, 0x19},  // 'V'
  {87, 0x1A},  // 'W'
  {88, 0x1B},  // 'X'
  {89, 0x1C},  // 'Y'
  {90, 0x1D},  // 'Z'
  {48, 0x27},  // '0'
  {49, 0x1E},  // '1'
  {50, 0x1F},  // '2'
  {51, 0x20},  // '3'
  {52, 0x21},  // '4'
  {53, 0x22},  // '5'
  {54, 0x23},  // '6'
  {55, 0x24},  // '7'
  {56, 0x25},  // '8'
  {57, 0x26},  // '9'
  {189, 0x2D}, // '-' (minus)
  {187, 0x3D}, // '=' (equals)
  {192, 0x35}, // '`' (backtick)
  {219, 0x2F}, // '[' (left bracket)
  {221, 0x30}, // ']' (right bracket)
  {220, 0x31}, // '\' (backslash)
  {188, 0x36}, // ',' (comma)
  {190, 0x37}, // '.' (period)
  {191, 0x38}, // '/' (slash)
  {38, 0x52},  // Arrow Up
  {40, 0x51},  // Arrow Down
  {37, 0x50},  // Arrow Left
  {39, 0x4F},  // Arrow Right
};


const char antenna_page_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>DVPlogger Antenna Settings</title>
<style>body{font-family:sans-serif;margin:16px}table{border-collapse:collapse}th,td{border:1px solid #aaa;padding:5px}input{font-size:15px} .wide{width:360px;max-width:80vw}</style>
</head><body><h2>Antenna Settings</h2>
<p>DVPlogger allocates antennas in radio-number order. Each preference string follows the DVPlogger band order: 1.8, 3.5, 7, 14, 21, 28, 50, 144, 430, 1200, 2400, 5600, 10G, 10, 18, 24 MHz. 0 means no antenna.</p>
<form id="f">
<table><tr><th>Enable</th><td><input id="enable" type="checkbox"></td></tr>
<tr><th>OTRSP host</th><td><input id="host" class="wide"></td></tr><tr><th>Port</th><td><input id="port" type="number"></td></tr>
<tr><th>1st preference</th><td><input id="pref1" class="wide" maxlength="16"></td></tr>
<tr><th>2nd preference</th><td><input id="pref2" class="wide" maxlength="16"></td></tr>
<tr><th>3rd preference</th><td><input id="pref3" class="wide" maxlength="16"></td></tr></table>
<h3>Antenna names</h3><table><thead><tr><th>ID</th><th>Name</th></tr></thead><tbody id="names"></tbody></table>
<p><button type="button" onclick="saveConfig()">Save</button> <span id="msg"></span></p></form>
<p><a href="/op">Back to Operation</a></p>
<script>
async function loadConfig(){const r=await fetch('/antenna_config');const d=await r.json();enable.checked=d.enable;host.value=d.host;port.value=d.port;pref1.value=d.pref[0];pref2.value=d.pref[1];pref3.value=d.pref[2];names.innerHTML=d.names.map((n,i)=>`<tr><td>${i+1}</td><td><input id="name${i+1}" class="wide" maxlength="23" value="${n.replace(/&/g,'&amp;').replace(/"/g,'&quot;')}"></td></tr>`).join('');}
async function saveConfig(){const q=new URLSearchParams();q.set('enable',enable.checked?'1':'0');q.set('host',host.value);q.set('port',port.value);q.set('pref1',pref1.value);q.set('pref2',pref2.value);q.set('pref3',pref3.value);for(let i=1;i<=9;i++)q.set('name'+i,document.getElementById('name'+i).value);const r=await fetch('/antenna_config?'+q.toString(),{method:'POST'});msg.textContent=await r.text();}
loadConfig();
</script></body></html>
)rawliteral";


const char location_page_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="ja"><head><meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DVPlogger Location</title>
<link rel="stylesheet" href="https://unpkg.com/leaflet@1.9.4/dist/leaflet.css">
<style>
body{font-family:sans-serif;margin:14px;max-width:900px}nav a{margin-right:12px}
.card{border:1px solid #aaa;border-radius:8px;padding:12px;margin-top:12px}
.fields{display:grid;grid-template-columns:auto 1fr;gap:8px;align-items:center}
input,button{font-size:1.05rem;padding:8px;box-sizing:border-box}input{width:100%}
button{margin:4px 4px 4px 0}.primary{font-weight:bold}#map{height:52vh;min-height:320px;border:1px solid #888}
#msg{white-space:pre-wrap}.ok{color:#075;font-weight:bold}.err{color:#b00;font-weight:bold}
@media(max-width:520px){body{margin:8px}.fields{grid-template-columns:1fr}.fields label{margin-top:4px}#map{height:48vh}}
</style></head><body>
<nav><a href="/">ホーム</a><a href="/op">運用画面</a><a href="/sat">衛星</a><a href="/location">位置設定</a></nav>
<h1>現在位置の設定</h1>
<div class="card"><div class="fields">
<label for="lat">緯度</label><input id="lat" type="number" min="-90" max="90" step="0.000001" inputmode="decimal">
<label for="lon">経度</label><input id="lon" type="number" min="-180" max="180" step="0.000001" inputmode="decimal">
<label for="grid">Grid Locator</label><input id="grid" maxlength="6" autocapitalize="characters">
</div>
<p><button class="primary" onclick="saveLatLon()">緯度・経度を設定・保存</button>
<button onclick="saveGrid()">Gridを設定・保存</button>
<button onclick="phoneLocation()">スマホの現在位置</button></p>
<div id="msg">読み込み中...</div></div>
<div class="card"><h2>地図から指定</h2><p><small>地図をタップするとマーカーと入力値が移動します。地図表示にはインターネット接続が必要です。</small></p>
<div id="map"></div></div>
<script src="https://unpkg.com/leaflet@1.9.4/dist/leaflet.js"></script>
<script>
const latEl=document.getElementById('lat'),lonEl=document.getElementById('lon'),gridEl=document.getElementById('grid'),msgEl=document.getElementById('msg');
let map=null,marker=null;
function maidenhead(lat,lon){
  lat=Math.max(-89.999999,Math.min(89.999999,Number(lat)));lon=Math.max(-179.999999,Math.min(179.999999,Number(lon)));
  let x=lon+180,y=lat+90;
  return String.fromCharCode(65+Math.floor(x/20))+String.fromCharCode(65+Math.floor(y/10))+
    Math.floor((x%20)/2)+Math.floor(y%10)+
    String.fromCharCode(65+Math.floor((x%2)*12))+String.fromCharCode(65+Math.floor((y%1)*24));
}
function gridCenter(g){
  g=String(g).trim().toUpperCase();if(!/^[A-R]{2}[0-9]{2}([A-X]{2})?$/.test(g))return null;
  let lon=(g.charCodeAt(0)-65)*20-180,lat=(g.charCodeAt(1)-65)*10-90;
  lon+=Number(g[2])*2;lat+=Number(g[3]);
  if(g.length===6){lon+=(g.charCodeAt(4)-65)/12+1/24;lat+=(g.charCodeAt(5)-65)/24+1/48;}
  else{lon+=1;lat+=0.5;}return {lat,lon};
}
function setPoint(lat,lon,move=true){
  lat=Number(lat);lon=Number(lon);if(!Number.isFinite(lat)||!Number.isFinite(lon))return;
  latEl.value=lat.toFixed(6);lonEl.value=lon.toFixed(6);gridEl.value=maidenhead(lat,lon);
  if(map){if(!marker)marker=L.marker([lat,lon]).addTo(map);else marker.setLatLng([lat,lon]);if(move)map.setView([lat,lon],Math.max(map.getZoom(),11));}
}
function initMap(lat,lon){
  if(typeof L==='undefined'){msgEl.className='err';msgEl.textContent+='\n地図ライブラリを取得できません。数値またはGrid入力は使用できます。';return;}
  map=L.map('map').setView([lat,lon],11);L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png',{maxZoom:19,attribution:'&copy; OpenStreetMap contributors'}).addTo(map);
  marker=L.marker([lat,lon]).addTo(map);map.on('click',e=>setPoint(e.latlng.lat,e.latlng.lng,false));
}
async function loadLocation(){try{const r=await fetch('/api/location',{cache:'no-store'});if(!r.ok)throw new Error(await r.text());const d=await r.json();setPoint(d.lat,d.lon,false);gridEl.value=d.grid;msgEl.className='';msgEl.textContent=`現在: ${d.grid}  ${Number(d.lat).toFixed(6)}, ${Number(d.lon).toFixed(6)}`;initMap(Number(d.lat),Number(d.lon));}catch(e){msgEl.className='err';msgEl.textContent='現在位置の取得失敗: '+e;initMap(35.681236,139.767125);}}
async function post(q){const r=await fetch('/api/location?'+q,{method:'POST'});const t=await r.text();if(!r.ok)throw new Error(t);const d=JSON.parse(t);setPoint(d.lat,d.lon);gridEl.value=d.grid;msgEl.className='ok';msgEl.textContent=`保存しました: ${d.grid}  ${Number(d.lat).toFixed(6)}, ${Number(d.lon).toFixed(6)}`;}
async function saveLatLon(){try{await post(new URLSearchParams({lat:latEl.value,lon:lonEl.value}));}catch(e){msgEl.className='err';msgEl.textContent='保存失敗: '+e.message;}}
async function saveGrid(){try{const g=gridEl.value.trim().toUpperCase(),p=gridCenter(g);if(!p)throw new Error('Gridは4文字または6文字で入力してください');await post(new URLSearchParams({grid:g}));}catch(e){msgEl.className='err';msgEl.textContent='保存失敗: '+e.message;}}
function phoneLocation(){
  if(!navigator.geolocation){msgEl.className='err';msgEl.textContent='このブラウザでは位置情報を利用できません';return;}
  msgEl.className='';msgEl.textContent='スマホの位置を取得中...';
  navigator.geolocation.getCurrentPosition(p=>{setPoint(p.coords.latitude,p.coords.longitude);msgEl.textContent=`取得精度: 約${Math.round(p.coords.accuracy)} m（確認後「設定・保存」を押してください）`;},e=>{msgEl.className='err';msgEl.textContent='位置取得失敗: '+e.message+'\nHTTP接続ではブラウザに拒否される場合があります。';},{enableHighAccuracy:true,timeout:15000,maximumAge:30000});
}
latEl.addEventListener('change',()=>setPoint(latEl.value,lonEl.value));lonEl.addEventListener('change',()=>setPoint(latEl.value,lonEl.value));
gridEl.addEventListener('change',()=>{const p=gridCenter(gridEl.value);if(p)setPoint(p.lat,p.lon);});loadLocation();
</script></body></html>
)rawliteral";


const char sat_page_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="ja"><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>DVPlogger Satellite Helper</title>
<style>body{font-family:sans-serif;margin:16px;max-width:1100px}nav a{margin-right:12px}.cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(260px,1fr));gap:12px}.card{border:1px solid #aaa;border-radius:8px;padding:12px}table{border-collapse:collapse;width:100%}th,td{border:1px solid #bbb;padding:5px;text-align:left}button,select,input{font-size:1rem;padding:6px}.mono{font-family:monospace}.status-large{font-family:monospace;font-size:1.15rem;line-height:1.55}.ok{color:#075;font-weight:bold}.warn{color:#a50;font-weight:bold}.err{color:#b00;font-weight:bold}.sat-on{display:inline-block;padding:4px 10px;border:2px solid #080;font-weight:bold}.sat-off{display:inline-block;padding:4px 10px;border:2px solid #900;font-weight:bold}
.passrow{cursor:pointer}.passrow:hover{background:#eee}.passrow.sel{font-weight:bold;background:#eef}
.pass-detail{margin-top:10px;padding:10px;border:1px solid #999;border-radius:8px}
.pass-grid{display:grid;grid-template-columns:minmax(280px,380px) 1fr;gap:14px;align-items:start}
.pass-grid>div:nth-child(2){font-size:1.15rem;line-height:1.55}
.pass-grid>div:nth-child(2) h3{font-size:1.5rem;margin-top:0;margin-bottom:.8rem}
.pass-grid>div:nth-child(2) .mono{font-size:1em;line-height:1.55}
#passcanvas{width:100%;max-width:360px;height:auto;background:#111;border:1px solid #666}
@media(max-width:700px){.pass-grid{grid-template-columns:1fr}}</style>
</head><body><nav><a href="/">ホーム</a><a href="/op">運用画面</a><a href="/sat">衛星</a><a href="/location">位置設定</a></nav>
<h1>衛星運用ヘルパー</h1>
<p><small>衛星位置・Doppler追尾計算はDVPlogger本体で約500 ms周期で更新されます。</small></p>
<div class="cards"><section class="card"><h2>衛星選択</h2><p>現在: <span id="satmode" class="sat-off">SAT OFF</span></p><select id="sat"></select> <button onclick="selectSat()">選択</button> <button onclick="satOn()">Satellite mode ON</button> <button onclick="satOff()">OFF</button><p id="selectmsg"></p></section>
<section class="card"><h2>現在の追尾状態</h2><div id="status" class="status-large">読み込み中...</div></section>
</div>
<section class="card"><h2>次回パス</h2><p><button onclick="recalcAos()">AOS再計算</button> <span id="aosstate"></span></p>
<table><thead><tr><th>衛星</th><th>AOS</th><th>LOS</th><th>最大仰角</th></tr></thead><tbody id="aos"></tbody></table>
<div id="passdetail" class="pass-detail" hidden>
<div class="pass-grid"><div><canvas id="passcanvas" width="360" height="360"></canvas></div>
<div><h3 id="passname"></h3><div id="passtimes" class="mono"></div><hr>
<div id="passnow" class="mono"></div><div id="passfreq" class="mono"></div>
<p><button onclick="closePass()">閉じる</button></p></div></div>
</div></section>
<div class="cards">
<section class="card"><h2>運用制御</h2>
<p>追尾: <select id="tracking"><option value="0">RX FIX</option><option value="1">TX FIX</option><option value="2">SAT FIX</option><option value="3">NO TRACK</option></select> <button onclick="setTracking()">設定</button></p>
<p>VFO: <select id="vfomode"><option value="0">R_B_T_A / Single: TX=A (IC-9700 DUAL: RX=SUB, TX=MAIN)</option><option value="1">R_A_T_B / Single: RX=A (IC-9700 SAT: RX=MAIN, TX=SUB)</option><option value="2">TX=Radio0 / RX=Radio1</option><option value="3">TX=Radio1 / RX=Radio0</option></select> <button onclick="setVfo()">設定</button> <button onclick="autoVfo()">Auto VFO</button></p><p id="autovfomsg" class="mono"></p>
<p><button onclick="action('center')">Center</button> <button onclick="action('beacon')">Beacon</button></p>
<p>Offset: <button onclick="offset(-100)">-100</button> <button onclick="offset(-10)">-10</button> <button onclick="offset(10)">+10</button> <button onclick="offset(100)">+100</button> Hz</p>
<p id="opmsg"></p></section>
<section class="card"><h2>現在位置・時刻</h2>
<p>Grid Locator: <input id="gridloc" maxlength="8" size="10"> <button onclick="saveLocation()">設定・保存</button></p>
<div id="locstatus" class="status-large">読み込み中...</div>
<div id="clockstatus" class="status-large">読み込み中...</div>
<p><small>標高は現状の衛星計算実装に合わせて50 m固定です。</small></p>
</section></div>
<section class="card"><h2>衛星データ管理</h2>
<p><small>Name はTLE内の衛星名と一致させてください。周波数は MHz、Offset は Hz です。最大26エントリ。</small></p>
<div style="overflow-x:auto"><table><thead><tr><th></th><th>Name</th><th>Up MHz</th><th>Mode</th><th>Down MHz</th><th>Mode</th><th>Beacon MHz</th><th>Offset Hz</th><th>TLE</th><th></th></tr></thead><tbody id="satdbbody"></tbody></table></div>
<h3 id="satdbtitle">新規追加</h3>
<input type="hidden" id="satdbindex" value="-1">
<p>Name <input id="satdbname" size="16" maxlength="19">
 Up <input id="satup0" size="9"> - <input id="satup1" size="9"> MHz
 <input id="satupmode" size="5" maxlength="9" placeholder="LSB"></p>
<p>Down <input id="satdn0" size="9"> - <input id="satdn1" size="9"> MHz
 <input id="satdnmode" size="5" maxlength="9" placeholder="USB">
 Beacon <input id="satbeacon" size="9"> MHz
 Offset <input id="satoffset" size="7"> Hz</p>
<p><button onclick="newSatDb()">新規</button> <button onclick="saveSatDb()">保存</button> <span id="satdbmsg"></span></p>
</section>
<section class="card"><h2>TLE管理</h2>
<p><small>「TLE更新」はネットワークから取得してSDへ保存し、成功後にTLEを再読込します。HTTP 200は取得成功です。</small></p>
<label>URL <input id="tleurl" style="width:80%"></label>
<p><button onclick="saveTleUrl()">URL保存</button> <button onclick="updateTle()">TLE更新</button> <span id="tlestate"></span></p></section>
<script>
const esc=s=>String(s??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
const satEl=document.getElementById('sat');
const statusEl=document.getElementById('status');
const selectMsgEl=document.getElementById('selectmsg');
const satModeEl=document.getElementById('satmode');
const trackingEl=document.getElementById('tracking');
const vfoModeEl=document.getElementById('vfomode');
const opMsgEl=document.getElementById('opmsg');
const autoVfoMsgEl=document.getElementById('autovfomsg');
const gridLocEl=document.getElementById('gridloc');
const locStatusEl=document.getElementById('locstatus');
const clockStatusEl=document.getElementById('clockstatus');
const tleUrlEl=document.getElementById('tleurl');
const tleStateEl=document.getElementById('tlestate');
const aosStateEl=document.getElementById('aosstate');
const aosEl=document.getElementById('aos');
const passDetailEl=document.getElementById('passdetail');
const passCanvasEl=document.getElementById('passcanvas');
const passNameEl=document.getElementById('passname');
const passTimesEl=document.getElementById('passtimes');
const passNowEl=document.getElementById('passnow');
const passFreqEl=document.getElementById('passfreq');
let expandedPassIndex=-1, expandedPassData=null;
let trackingDirty=false, vfoDirty=false;
let lastTleTime=null;
let satEnabled=false;
let tleUpdateActive=false;
let aosCalculationActive=false;
let satRefreshTimer=null;
let satRefreshTick=0;
trackingEl.addEventListener('change',()=>trackingDirty=true);
vfoModeEl.addEventListener('change',()=>vfoDirty=true);
async function loadList(){const d=await (await fetch('/api/sat/list',{cache:'no-store'})).json();satEl.innerHTML=d.satellites.map(x=>`<option value="${x.index}" ${x.selected?'selected':''}>${esc(x.name)}</option>`).join('');}
async function loadStatus(){try{const r=await fetch('/api/sat/status',{cache:'no-store'});if(!r.ok)throw new Error('HTTP '+r.status);const d=await r.json();satEnabled=!!d.enabled;satModeEl.textContent=d.enabled?'SAT ON':'SAT OFF';satModeEl.className=d.enabled?'sat-on':'sat-off';statusEl.innerHTML=`衛星: <b>${esc(d.name)}</b><br>衛星運用: ${d.enabled?'ON':'OFF'}<br>方位: ${Number(d.az).toFixed(1)}°<br>仰角: ${Number(d.el).toFixed(1)}°<br>距離速度: ${Number(d.rr).toFixed(3)} km/s<br>追尾モード: ${esc(d.tracking_name)}<br>VFOモード: ${esc(d.vfo_name)}<br>Uplink: ${d.up_hz} Hz<br>Downlink: ${d.down_hz} Hz<br>Sat Uplink: ${d.sat_up_hz} Hz<br>Sat Downlink: ${d.sat_down_hz} Hz<br>Offset: ${d.offset_hz} Hz`;if(!trackingDirty)trackingEl.value=String(d.tracking_mode);if(!vfoDirty)vfoModeEl.value=String(d.vfo_mode);if(document.activeElement!==gridLocEl)gridLocEl.value=d.grid;locStatusEl.textContent=`Lat: ${Number(d.lat).toFixed(5)}°  Lon: ${Number(d.lon).toFixed(5)}°`;clockStatusEl.textContent=`JST: ${d.jst}   UTC: ${d.utc}`;return d;}catch(e){statusEl.textContent='状態取得失敗: '+e.message;return null;}}
async function loadAos(){try{const r=await fetch('/api/sat/aos',{cache:'no-store'});if(!r.ok)throw new Error('HTTP '+r.status);const d=await r.json();aosCalculationActive=!!d.calculating;aosStateEl.textContent=d.calculating?`計算中 ${d.completed}/${d.total}: ${d.current_name} (${d.state_name})`:(d.passes.length?`計算完了 (${d.total} satellites / showing ${d.passes.length})`:'有効な計算結果はありません');aosEl.innerHTML=d.passes.map(x=>`<tr class="passrow ${x.index===expandedPassIndex?'sel':''}" onclick="togglePass(${x.index})" title="クリックしてパス詳細を表示"><td>${esc(x.name)}</td><td>${esc(x.aos)}</td><td>${esc(x.los)}</td><td>${Number(x.max_el).toFixed(0)}°</td></tr>`).join('');if(expandedPassIndex>=0&&!d.passes.some(x=>x.index===expandedPassIndex))closePass();return d;}catch(e){aosStateEl.textContent='AOS状態取得失敗: '+e.message;return null;}}

function skyXY(az,el,R,cx,cy){const rr=R*Math.max(0,Math.min(1,(90-el)/90));const a=az*Math.PI/180;return [cx+rr*Math.sin(a),cy-rr*Math.cos(a)];}
function drawSky(points,nowp){
  const c=passCanvasEl,ctx=c.getContext('2d'),w=c.width,h=c.height,cx=w/2,cy=h/2,R=Math.min(w,h)/2-26;
  ctx.clearRect(0,0,w,h);ctx.fillStyle='#111';ctx.fillRect(0,0,w,h);
  ctx.strokeStyle='#aaa';ctx.lineWidth=1;
  [0,30,60].forEach(el=>{ctx.beginPath();ctx.arc(cx,cy,R*(90-el)/90,0,Math.PI*2);ctx.stroke();});
  ctx.beginPath();ctx.moveTo(cx-R,cy);ctx.lineTo(cx+R,cy);ctx.moveTo(cx,cy-R);ctx.lineTo(cx,cy+R);ctx.stroke();
  ctx.fillStyle='#ddd';ctx.font='14px sans-serif';ctx.fillText('N',cx-5,16);ctx.fillText('E',w-17,cy+5);ctx.fillText('S',cx-5,h-8);ctx.fillText('W',5,cy+5);
  if(points&&points.length){
    ctx.strokeStyle='#f33';ctx.lineWidth=3;ctx.beginPath();
    points.forEach((p,k)=>{const q=skyXY(Number(p.az),Number(p.el),R,cx,cy);if(k===0)ctx.moveTo(q[0],q[1]);else ctx.lineTo(q[0],q[1]);});ctx.stroke();
    const qa=skyXY(Number(points[0].az),Number(points[0].el),R,cx,cy),ql=skyXY(Number(points[points.length-1].az),Number(points[points.length-1].el),R,cx,cy);
    ctx.fillStyle='#6cf';ctx.beginPath();ctx.arc(qa[0],qa[1],5,0,Math.PI*2);ctx.fill();
    ctx.fillStyle='#fc6';ctx.beginPath();ctx.arc(ql[0],ql[1],5,0,Math.PI*2);ctx.fill();
  }
  if(nowp&&Number(nowp.el)>=0){
    const q=skyXY(Number(nowp.az),Number(nowp.el),R,cx,cy);ctx.fillStyle='#0ff';ctx.beginPath();ctx.arc(q[0],q[1],7,0,Math.PI*2);ctx.fill();ctx.strokeStyle='#fff';ctx.lineWidth=1;ctx.stroke();
  }
}
function closePass(){expandedPassIndex=-1;expandedPassData=null;passDetailEl.hidden=true;passNowEl.textContent='';document.querySelectorAll('.passrow').forEach(r=>r.classList.remove('sel'));}
async function togglePass(idx){
  if(expandedPassIndex===idx){closePass();return;}
  expandedPassIndex=idx;expandedPassData=null;passDetailEl.hidden=false;passNameEl.textContent='読み込み中...';passTimesEl.textContent='';passNowEl.textContent='';passFreqEl.textContent='';
  try{
    const r=await fetch('/api/sat/pass?index='+idx,{cache:'no-store'});if(!r.ok)throw new Error(await r.text());
    const d=await r.json();expandedPassData=d;passNameEl.textContent=d.name;
    passTimesEl.innerHTML=`AOS: ${esc(d.aos)} &nbsp; AZ ${Number(d.aos_az).toFixed(0)}°<br>MEL: ${esc(d.mel)} &nbsp; AZ ${Number(d.mel_az).toFixed(0)}° &nbsp; EL ${Number(d.mel_el).toFixed(1)}°<br>LOS: ${esc(d.los)} &nbsp; AZ ${Number(d.los_az).toFixed(0)}°`;
    passFreqEl.innerHTML=`UP: ${Number(d.up0/1e6).toFixed(5)}-${Number(d.up1/1e6).toFixed(5)} MHz ${esc(d.upmode)}<br>DN: ${Number(d.dn0/1e6).toFixed(5)}-${Number(d.dn1/1e6).toFixed(5)} MHz ${esc(d.dnmode)}${d.beacon?`<br>Beacon: ${Number(d.beacon/1e6).toFixed(5)} MHz`:''}`;
    drawSky(d.points,null);await updateExpandedNow();
  }catch(e){passNameEl.textContent='パス詳細取得失敗';passTimesEl.textContent=String(e);}
}
async function updateExpandedNow(){
  if(expandedPassIndex<0||!expandedPassData)return;
  try{
    const r=await fetch('/api/sat/nowpos?index='+expandedPassIndex,{cache:'no-store'});if(!r.ok)return;
    const d=await r.json();
    passNowEl.innerHTML=`NOW ${esc(d.jst)}<br>AZ: ${Number(d.az).toFixed(1)}° / EL: ${Number(d.el).toFixed(1)}°${d.active?' &nbsp; <b>PASS ACTIVE</b>':''}${d.selected?`<br>Rig UP: ${d.up_hz} Hz / DN: ${d.down_hz} Hz`:''}`;
    drawSky(expandedPassData.points,d);
  }catch(e){}
}
async function selectSat(){const q=new URLSearchParams({index:satEl.value});const r=await fetch('/api/sat/select?'+q,{method:'POST'});selectMsgEl.textContent=await r.text();trackingDirty=false;vfoDirty=false;await loadStatus();await loadList();}
async function satOn(){
  // Enter SAT mode first.  Satellite selection is a separate operation.
  const r=await fetch('/api/sat/enable?enabled=1',{method:'POST'});
  const msg=await r.text();
  selectMsgEl.textContent=r.ok?msg:`SAT ON失敗 (HTTP ${r.status}): ${msg}`;
  trackingDirty=false;vfoDirty=false;
  if(r.ok){await loadList();await loadAos();}
  await loadStatus();
  if(r.ok)startSatPolling();
}
async function satOff(){const r=await fetch('/api/sat/enable?enabled=0',{method:'POST'});selectMsgEl.textContent=await r.text();await loadStatus();if(!tleUpdateActive)stopSatPolling();}
async function setTracking(){const r=await fetch('/api/sat/tracking?mode='+trackingEl.value,{method:'POST'});opMsgEl.textContent=await r.text();if(r.ok)trackingDirty=false;await loadStatus();}
async function setVfo(){const r=await fetch('/api/sat/vfo?mode='+vfoModeEl.value,{method:'POST'});opMsgEl.textContent=await r.text();if(r.ok)vfoDirty=false;await loadStatus();}
async function autoVfo(){const r=await fetch('/api/sat/vfo/auto',{method:'POST'});autoVfoMsgEl.textContent=await r.text();if(r.ok)vfoDirty=false;await loadStatus();}
async function action(name){const r=await fetch('/api/sat/action?name='+encodeURIComponent(name),{method:'POST'});opMsgEl.textContent=await r.text();await loadStatus();}
async function offset(hz){const r=await fetch('/api/sat/offset?hz='+hz,{method:'POST'});opMsgEl.textContent=await r.text();await loadStatus();}
async function saveLocation(){const q=new URLSearchParams({grid:gridLocEl.value.trim().toUpperCase()});const r=await fetch('/api/sat/location?'+q,{method:'POST'});locStatusEl.textContent=await r.text();if(r.ok)await loadStatus();}
async function recalcAos(){const r=await fetch('/api/sat/aos/recalculate',{method:'POST'});if(!r.ok){aosStateEl.textContent=`AOS再計算開始失敗 (HTTP ${r.status})`;return;}aosCalculationActive=true;await loadAos();if(satEnabled)startSatPolling();}
let satDbRows=[];
function mhz(v){return (Number(v)/1000000).toFixed(6);}
async function loadSatDb(){try{const [db,status]=await Promise.all([(await fetch('/api/sat/db',{cache:'no-store'})).json(),(await fetch('/api/sat/status',{cache:'no-store'})).json()]);satDbRows=db.satellites;satdbbody.innerHTML=db.satellites.map(x=>`<tr><td><button onclick="selectSatDb(${x.index})" ${x.index===status.index?'disabled':''}>${x.index===status.index?'選択中':'選択'}</button></td><td>${esc(x.name)}</td><td>${mhz(x.up0)}-${mhz(x.up1)}</td><td>${esc(x.upmode)}</td><td>${mhz(x.dn0)}-${mhz(x.dn1)}</td><td>${esc(x.dnmode)}</td><td>${mhz(x.beacon)}</td><td>${x.offset}</td><td>${x.tle?'OK':'--'}</td><td><button onclick="editSatDb(${x.index})">編集</button> <button onclick="deleteSatDb(${x.index})">削除</button></td></tr>`).join('');}catch(e){satdbmsg.textContent='一覧取得失敗: '+e.message;}}
async function selectSatDb(idx){const r=await fetch('/api/sat/select?index='+idx,{method:'POST'});satdbmsg.textContent=await r.text();if(!r.ok)return;trackingDirty=false;vfoDirty=false;await Promise.all([loadStatus(),loadList(),loadSatDb()]);}
function newSatDb(){satdbindex.value='-1';satdbtitle.textContent='新規追加';satdbname.value='';satup0.value='0';satup1.value='0';satupmode.value='';satdn0.value='0';satdn1.value='0';satdnmode.value='';satbeacon.value='0';satoffset.value='0';}
function editSatDb(idx){const x=satDbRows.find(v=>v.index===idx);if(!x)return;satdbindex.value=String(idx);satdbtitle.textContent='編集: '+x.name;satdbname.value=x.name;satup0.value=mhz(x.up0);satup1.value=mhz(x.up1);satupmode.value=x.upmode;satdn0.value=mhz(x.dn0);satdn1.value=mhz(x.dn1);satdnmode.value=x.dnmode;satbeacon.value=mhz(x.beacon);satoffset.value=String(x.offset);}
async function saveSatDb(){const q=new URLSearchParams({index:satdbindex.value,name:satdbname.value.trim(),up0:satup0.value,up1:satup1.value,upmode:satupmode.value.trim().toUpperCase(),dn0:satdn0.value,dn1:satdn1.value,dnmode:satdnmode.value.trim().toUpperCase(),beacon:satbeacon.value,offset:satoffset.value});const r=await fetch('/api/sat/db/save?'+q,{method:'POST'});satdbmsg.textContent=await r.text();if(r.ok){newSatDb();await loadSatDb();await loadList();}}
async function deleteSatDb(idx){const x=satDbRows.find(v=>v.index===idx);if(!x||!confirm('削除しますか: '+x.name+' ?'))return;const r=await fetch('/api/sat/db/delete?index='+idx,{method:'POST'});satdbmsg.textContent=await r.text();if(r.ok){newSatDb();await loadSatDb();await loadList();}}

async function loadTle(){try{const r=await fetch('/api/sat/tle/status',{cache:'no-store'});if(!r.ok)throw new Error('HTTP '+r.status);const d=await r.json();tleUpdateActive=!!d.busy;if(document.activeElement!==tleUrlEl)tleUrlEl.value=d.url;if(d.in_progress){tleStateEl.className='warn';tleStateEl.textContent='TLE更新中...';}else if(d.requested){tleStateEl.className='warn';tleStateEl.textContent='TLE更新待機中...';}else if(d.busy){tleStateEl.className='warn';tleStateEl.textContent='TLE解析・反映中...';}else if(d.last_result===200){tleStateEl.className='ok';tleStateEl.textContent=`TLE更新成功 (HTTP 200 / 読込 ${d.valid_satellites}衛星)`;}else if(d.last_result){tleStateEl.className='err';tleStateEl.textContent=d.last_result>0?`TLE更新失敗 (HTTP ${d.last_result})`:`TLE更新失敗 (${d.last_result})`;}else{tleStateEl.className='';tleStateEl.textContent=d.tle_time?`SD上のTLE読込済 (${d.valid_satellites}衛星)`:'TLE未読込';}
// Do not publish a new satellite list while the TLE job is still pending or
// parsing.  tle_unixtime may change before readtlefile() has finished filling
// all sat_info[] entries, so only accept the generation once busy becomes false.
if(!d.busy){const firstReady=(lastTleTime===null);const changed=(!firstReady&&d.tle_time!==lastTleTime);lastTleTime=d.tle_time;if(firstReady||changed){await loadList();if(changed)await loadAos();}}return d;}catch(e){tleStateEl.className='err';tleStateEl.textContent='TLE状態取得失敗: '+e.message;return null;}}
async function saveTleUrl(){const q=new URLSearchParams({url:tleUrlEl.value});const r=await fetch('/api/sat/tle/config?'+q,{method:'POST'});const msg=await r.text();tleStateEl.className=r.ok?'ok':'err';tleStateEl.textContent=r.ok?'TLE URL保存完了':`URL保存失敗 (HTTP ${r.status}): ${msg}`;}
async function updateTle(){const r=await fetch('/api/sat/tle/update',{method:'POST'});const msg=await r.text();if(r.status===202){tleUpdateActive=true;tleStateEl.className='warn';tleStateEl.textContent='TLE更新要求を受け付けました';startSatPolling();}else{tleStateEl.className='err';tleStateEl.textContent=`TLE更新開始失敗 (HTTP ${r.status}): ${msg}`;}await loadTle();}
let satRefreshRunning=false;
function stopSatPolling(){if(satRefreshTimer!==null){clearTimeout(satRefreshTimer);satRefreshTimer=null;}}
function scheduleSatPolling(delay=1000){
  if(!(satEnabled||tleUpdateActive)){stopSatPolling();return;}
  stopSatPolling();
  satRefreshTimer=setTimeout(satRefreshLoop,delay);
}
function startSatPolling(){scheduleSatPolling(1000);}
async function satRefreshLoop(){
  satRefreshTimer=null;
  if(satRefreshRunning){scheduleSatPolling(1000);return;}
  if(!(satEnabled||tleUpdateActive))return;
  satRefreshRunning=true;
  try{
    satRefreshTick++;
    if(satEnabled){
      await loadStatus();
      await updateExpandedNow();
      // During a manually requested AOS calculation, poll every cycle so the
      // completed result is reflected promptly.  Otherwise keep the low-rate
      // 5-tick refresh used for normal display updates.
      if(aosCalculationActive||(satRefreshTick%5)===0)await loadAos();
      // TLE state changes slowly. During an update, keep 1-second polling even
      // with SAT OFF so completion is visible; otherwise refresh every 10 s.
      if(tleUpdateActive||(satRefreshTick%10)===0)await loadTle();
    }else if(tleUpdateActive){
      await loadTle();
    }
  }finally{
    satRefreshRunning=false;
  }
  if(satEnabled||tleUpdateActive)scheduleSatPolling(1000);
}
async function initialSatPageLoad(){
  // Preserve the proven HW1 startup sequence: populate the page once in full
  // regardless of SAT ON/OFF. Only the recurring polling is gated afterwards.
  // If the first status request fails, retry the whole initial sequence instead
  // of leaving the page permanently idle (an older HW1 failure mode).
  const status=await loadStatus();
  await loadAos();
  await loadTle();
  await updateExpandedNow();
  if(status===null){satRefreshTimer=setTimeout(initialSatPageLoad,1500);return;}
  if(satEnabled||tleUpdateActive)startSatPolling();
}
initialSatPageLoad();
setTimeout(loadSatDb,1500);
</script></body></html>
)rawliteral";

const char oppage_html[] PROGMEM =R"rawliteral(
<!DOCTYPE html>
<!-- saved from url=(0021)http://192.168.1.2/op -->
<html lang="en"><head><meta http-equiv="Content-Type" content="text/html; charset=UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  
 <style>
  div {
      margin-bottom: 3px; /* div要素の下に10pxの隙間を追加 */
      padding: 5px;
      background-color: #ffffff;
      border: 1px solid #ccc;
    }
.button-container {
  width: 100vw;              /* 画面の横幅にフィット */
  display: flex;             /* 横並びにする */
  flex-wrap: wrap;           /* 折り返しを許可 */
  gap: 8px;                  /* ボタン間のすき間（任意） */
  padding: 8px;              /* 画面端との余白（任意） */
  box-sizing: border-box;    /* paddingも含めて100vwとする */
}

.button-container button {
  flex: 0 1 auto;            /* 自然な大きさ、必要に応じて縮む */
  min-width: 80px;           /* 必要に応じて指定（任意） */
  font-size: 16px;           /* スマホでも押しやすく */
  background-color: #a0a0a0;
  color: black;
}

    button {
      padding: 10px 20px;
      font-size: 16px;
      background-color: #a0a0a0;
      color: black;
      border: none;
      border-radius: 4px;
      cursor: pointer;
    }

 .form-container {
  width: 100vw;              /* 画面の横幅にフィット */
  display: flex;             /* 横並びにする */
  flex-wrap: wrap;           /* 折り返しを許可 */
  gap: 8px;                  /* ボタン間のすき間（任意） */
  padding: 8px;              /* 画面端との余白（任意） */
  box-sizing: border-box;    /* paddingも含めて100vwとする */
    }

    label {
      font-size: 14px;
      font-weight: bold;
    }

    input#edit_2 {
      padding: 10px;
      font-size: 14px;
      border: 1px solid #ccc;
      border-radius: 4px;
      width: 50px;
    }


    input#edit_0 {
      padding: 10px;
      font-size: 16px;
      border: 1px solid #ccc;
      border-radius: 4px;
      width: 200px;
    }


    input#edit_1 {
      padding: 10px;
      font-size: 16px;
      border: 1px solid #ccc;
      border-radius: 4px;
      width: 200px;
    }

    button {
      padding: 10px 20px;
      font-size: 16px;
      background-color: #a0a0a0;
      color: black;
      border: none;
      border-radius: 4px;
      cursor: pointer;
    }

    button:hover {
      background-color: #a0a0a0;
    }
  
  .ant-section { padding: 8px; }
  .ant-section table { border-collapse: collapse; width: 100%; max-width: 900px; }
  .ant-section th, .ant-section td { border: 1px solid #aaa; padding: 5px 7px; text-align: left; }
  .ant-ready { background: #d9f2d9; }
  .ant-waiting { background: #fff2b3; }
  .ant-tx, .ant-disconnected { background: #f7cccc; }
  .ant-disabled { background: #eeeeee; }
</style>
</head>

<body>
  <h3>DVPlogger Operation</h3>

  <form id="settingsForm" onsubmit="return false;">
    
  <div class="button-container">
 <label "="">Radio:</label>
    <button id="b_radio_0" type="button" onclick="selectRadio(0)" style="background-color: green;">0</button>
   <input type="text" id="edit_10" data-index="10" size="6" enterkeyhint="done" autocomplete="off" autocapitalize="characters" spellcheck="false">
   <button type="button" onclick="sendEnter(10)">Set</button> <!-- radio_name 0 -->
    <button id="b_radio_1" type="button" onclick="selectRadio(1)" style="background-color: gray;">1</button>
   <input type="text" id="edit_11" data-index="11" size="6" enterkeyhint="done" autocomplete="off" autocapitalize="characters" spellcheck="false">
   <button type="button" onclick="sendEnter(11)">Set</button> <!-- radio_name 1 -->
    <button id="b_radio_2" type="button" onclick="selectRadio(2)" style="background-color: gray;">2</button>
   <input type="text" id="edit_12" data-index="12" size="6" enterkeyhint="done" autocomplete="off" autocapitalize="characters" spellcheck="false">
   <button type="button" onclick="sendEnter(12)">Set</button> <!-- radio_name 2 -->

</div>
<div class="button-container">
  <label>Operation:</label>
  <button id="b_radio_mode_0" type="button" onclick="selectRadioMode(0)" style="background-color:gray">SO1R</button>
  <button id="b_radio_mode_2" type="button" onclick="selectRadioMode(2)" style="background-color:gray">SO2R</button>
  <button id="b_cqsp" type="button" onclick="toggleCqSp()" title="Toggle CQ / S&amp;P" style="background-color:gray">CQ/S&amp;P</button>
  <span id="radioModeMessage"></span>
</div>
  <div class="button-container">
 <label "="">Mode:</label>
    <button id="b_mode_CW" type="button" onclick="selectMode(&#39;CW&#39;)" style="background-color: gray;">CW</button>
    <button id="b_mode_USB" type="button" onclick="selectMode(&#39;USB&#39;)" style="background-color: green;">USB</button>
    <button id="b_mode_LSB" type="button" onclick="selectMode(&#39;LSB&#39;)" style="background-color: gray;">LSB</button>
    <button id="b_mode_FM" type="button" onclick="selectMode(&#39;FM&#39;)" style="background-color: gray;">FM</button>
</div>
  <div class="button-container">
 <label "="">Band:</label>
    <button id="b_band_1" type="button" onclick="selectBand(1)" style="background-color: green;">1.9</button>
    <button id="b_band_2" type="button" onclick="selectBand(2)" style="background-color: gray;">3.5</button>
    <button id="b_band_3" type="button" onclick="selectBand(3)" style="background-color: gray;">7</button>
    <button id="b_band_4" type="button" onclick="selectBand(4)" style="background-color: gray;">14</button>
    <button id="b_band_5" type="button" onclick="selectBand(5)" style="background-color: gray;">21</button>
    <button id="b_band_6" type="button" onclick="selectBand(6)" style="background-color: gray;">28</button>
    <button id="b_band_7" type="button" onclick="selectBand(7)" style="background-color: gray;">50</button>
    <button id="b_band_8" type="button" onclick="selectBand(8)" style="background-color: gray;">144</button>
    <button id="b_band_9" type="button" onclick="selectBand(9)" style="background-color: gray;">430</button>
    <button id="b_band_10" type="button" onclick="selectBand(10)" style="background-color: gray;">1200</button>
</div>

<div id="radioDisplay">10:08:07       Radio:0 S&amp;P Freq:   1.801.00 Hz Mode: USB</div>
<div class="button-container" aria-label="Frequency tuning">
  <label>Frequency:</label>
  <button type="button" onclick="stepFrequency(-1)">-100 Hz</button>
  <button type="button" onclick="stepFrequency(1)">+100 Hz</button>
  <button type="button" onclick="stepFrequency(-2)">-MODE STEP</button>
  <button type="button" onclick="stepFrequency(2)">+MODE STEP</button>
  <span id="freqStepMessage" aria-live="polite"></span>
</div> <!-- Radio 状態を表示する部分 -->

<div class="button-container">
    <button type="button" onclick="sendKeyCode(27)">ESC</button>
    <button type="button" onclick="sendKeyCode(112)">F1 CQ</button> <!-- F1キー -->
    <button type="button" onclick="sendKeyCode(113)">F2 Exch</button> <!-- F2キー -->
    <button type="button" onclick="sendKeyCode(114)">F3 TU </button> <!-- F3キー -->
    <button type="button" onclick="sendKeyCode(115)">F4 MyCALL</button> <!-- F4キー -->
    <button type="button" onclick="sendKeyCode(116)">F5 Call&amp;Exch</button> <!-- F5キー -->
</div>

<div class="form-container">
   <label for="edit_0">Call:</label>
   <input type="text" id="edit_0" data-index="0" size="11" enterkeyhint="go" autocomplete="off" autocapitalize="characters" spellcheck="false">
   <button type="button" onclick="sendEnter(0)"> ⏎ </button> <span id="opDupeStatus">DUPE: —</span>
</div>
<div class="form-container">
   <label for="edit_1">Recv:</label>
   <input type="text" id="edit_2" data-index="2" size="3" inputmode="numeric" enterkeyhint="next"> <!-- received rst -->
   <input type="text" id="edit_1" data-index="1" size="11" enterkeyhint="go" autocomplete="off" autocapitalize="characters" spellcheck="false"> <!-- received exch -->
   <button type="button" onclick="sendEnter(1)"> ⏎ </button> <span id="opMultiStatus">MULTI: —</span>
   <button type="button" onclick="sendEnter(1, true)">Log (No TX)</button>
</div>
<div class="form-container" style="display:flex;flex-wrap:wrap;gap:0.35em;align-items:center;">
   <label for="cw_message">CW / Voice:</label>
   <input type="text" id="cw_message" size="28" maxlength="99"
          enterkeyhint="send" autocomplete="off" autocapitalize="characters" spellcheck="false"
          placeholder="$C $V $W">
   <button type="button" onclick="sendCwMessage()">Send</button>
   <label for="cw_wpm">WPM:</label>
   <input type="number" id="cw_wpm" size="4" min="5" max="80" inputmode="numeric" enterkeyhint="done">
   <button type="button" onclick="setCwWpm()">Set</button>
   <button id="toneCwButton" type="button" onclick="toggleToneCw()" style="background-color:gray">Tone CW OFF</button>
</div>
<div class="form-container macro-help">
   CW: keyed as entered. PHONE: synthesized voice when VoiceMemory=3.<br>
   Tone CW ON sends CW while the rig remains in a PHONE mode.<br>
   Macros (CW/Voice): $I MyCall / $C Call / $V RST / $W Exch / $U CQ / $T TEST / $A TU / $P Power / $J JCC / $S Serial / $Q Band serial / $N Name
</div>
<div class="form-container">
   <label for="edit_5">MyCall:</label>
   <input type="text" id="edit_5" data-index="5" size="11" enterkeyhint="done" autocomplete="off" autocapitalize="characters" spellcheck="false">
   <button type="button" onclick="sendEnter(5)">Set</button> <!-- sent rst -->
   <label for="edit_4">Sent:</label>
   <input type="text" id="edit_3" data-index="3" size="3" inputmode="numeric" enterkeyhint="next"> <!-- sent rst -->
   <input type="text" id="edit_4" data-index="4" size="11" enterkeyhint="done" autocomplete="off" autocapitalize="characters" spellcheck="false">
   <button type="button" onclick="sendEnter(3); sendEnter(4)">Set Sent</button> <!-- sent number -->
</div>
<div class="form-container">
        <label>Contest:</label>
   <input type="text" id="edit_13" data-index="13" size="20" enterkeyhint="done" autocomplete="off" spellcheck="false">
   <button type="button" onclick="sendEnter(13)">Set</button> <!-- contest_name 0 -->
    </div>
<div class="form-container" id="cwkeyingDisplay"></div> <!-- CW keying ticker display -->
<div class="ant-section">
  <h4>SO2R active pair</h4>
  <p>The selected two radios always alternate. Keyboard in CALLSIGN: Ctrl+Enter = pair with next enabled radio, Ctrl+Shift+Enter = pair with previous enabled radio.</p>
  <table>
    <thead><tr><th>Active pair</th><th>Choose pair</th></tr></thead>
    <tbody id="so2rPairRows"><tr><td colspan="2">Loading...</td></tr></tbody>
  </table>
</div>
<div class="ant-section">
  <h4>Network services</h4>
  <p>Mode is saved independently of host/IP settings. AUTO reconnects in the background; OFF keeps the address but makes no connection attempts.</p>
  <table>
    <thead><tr><th>Service</th><th>Mode</th><th>Connection</th><th>Control</th></tr></thead>
    <tbody id="networkServiceRows"><tr><td colspan="4">Loading...</td></tr></tbody>
  </table>
  <p>CALLSIGN commands: <code>ZSERVERON/OFF</code>, <code>CLUSTER1ON/OFF</code>, <code>CLUSTER2ON/OFF</code>.</p>
</div>
<div class="ant-section">
  <h4>Antenna</h4>
  <table>
    <tbody>
      <tr><th>Controller</th><td id="antController">-</td><th>Connection</th><td id="antConnection">-</td></tr>
      <tr><th>Host</th><td id="antHost">-</td><th>State</th><td id="antState">-</td></tr>
      <tr><th>Reason</th><td id="antReason" colspan="3">-</td></tr>
    </tbody>
  </table>
  <table style="margin-top:6px">
    <thead><tr><th>Radio</th><th>Band</th><th>Current</th><th>Requested</th><th>Pref</th><th>Status</th></tr></thead>
    <tbody id="antRadioRows"><tr><td colspan="6">Loading...</td></tr></tbody>
  </table>
  <p><a href="/antenna">Antenna settings</a></p>
</div>
    <p><a href="/bandmap">Open Bandmap</a> | <a href="/contests">Contest settings</a> | <a href="/">go back to Home</a></p>

  </form>

<script>
function normalizeOpValue(index, value) {
  let v = String(value || '');
  if ([0,1,4,5,10,11,12].includes(index)) v = v.toUpperCase();
  if ([0,1].includes(index)) return v.replace(/[^A-Z0-9\/.]/g, '');
  if ([2,3].includes(index)) return v.replace(/[^0-9]/g, '');
  // Sent Exch (index 4) accepts the same visible ASCII macro characters
  // as CW message fields, including '$', '#', '%', '&', '*', '+', etc.
  if ([4,5,10,11,12,13].includes(index)) return v.replace(/[^\x21-\x7E]/g, '');
  return v.replace(/[^\x20-\x7E]/g, '');
}
function normalizeOpInput(input) {
  const index = Number(input.dataset.index);
  const normalized = normalizeOpValue(index, input.value);
  if (input.value !== normalized) input.value = normalized;
  return normalized;
}

document.addEventListener('DOMContentLoaded', () => {
  document.querySelectorAll('input[data-index]').forEach(input => {
    input.addEventListener('input', () => normalizeOpInput(input));
    input.addEventListener('change', () => normalizeOpInput(input));
  });
});

function setSelectedButton(prefix, value) {
  const selectedId = `${prefix}_${value}`;
  document.querySelectorAll(`[id^="${prefix}_"]`).forEach(el => {
    el.style.backgroundColor = (el.id === selectedId) ? "green" : "gray";
  });
}

async function sendControl(type, value, buttonPrefix) {
  requestFastOpPolling();
  // Reflect the user's operation immediately.  The periodic status poll later
  // corrects the display if the command is rejected or the rig reports a
  // different state.
  if (buttonPrefix) setSelectedButton(buttonPrefix, value);
  try {
    const response = await fetch(`/control?type=${encodeURIComponent(type)}&value=${encodeURIComponent(value)}`,
                                 { cache: 'no-store' });
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    // Do not wait for the normal long polling cycle.  Give the main loop a
    // short opportunity to consume the queue, then reconcile this button.
    setTimeout(() => {
      const index = type === 'Radio' ? 7 : (type === 'Mode' ? 8 : 9);
      fetchStatus_button(index, buttonPrefix);
      fetchStatus(99, 'radioDisplay');
    }, 120);
  } catch (error) {
    console.error(`Control ${type} failed:`, error);
    // Restore the authoritative state promptly after an enqueue/network error.
    const index = type === 'Radio' ? 7 : (type === 'Mode' ? 8 : 9);
    fetchStatus_button(index, buttonPrefix);
  }
}

function selectRadio(name) {
  opSelectedRadio = Number(name);
  opRadioSelectionPendingUntil = Date.now() + 1500;
  sendControl('Radio', name, 'b_radio');
}
function selectMode(name) {
  sendControl('Mode', name, 'b_mode');
}
function selectBand(name) {
  sendControl('Band', name, 'b_band');
}
async function selectRadioMode(mode) {
  requestFastOpPolling(2000);
  selectStatusButton('b_radio_mode', mode);
  const message = document.getElementById('radioModeMessage');
  if (message) message.textContent = ' Queuing...';
  try {
    const response = await fetch(`/radio_mode?mode=${mode}`, {cache:'no-store'});
    const text = await response.text();
    if (!response.ok) throw new Error(text || `HTTP ${response.status}`);
    if (message) message.textContent = ' Saved';
    setTimeout(fetchOpStatus, 150);
  } catch (error) {
    if (message) message.textContent = ` ${error.message}`;
    setTimeout(fetchOpStatus, 150);
  }
}

function updateCqSpButtonFromRadioText(text) {
  const button = document.getElementById('b_cqsp');
  if (!button) return;
  const isSp = String(text || '').includes(' S&P Freq:');
  const isCq = String(text || '').includes(' CQ Freq:');
  button.textContent = isSp ? 'S&P' : (isCq ? 'CQ' : 'CQ/S&P');
  button.style.backgroundColor = (isSp || isCq) ? 'green' : 'gray';
}

async function toggleCqSp() {
  requestFastOpPolling(2000);
  try {
    const response = await fetch(`/rig_key?command=cqsp&radio=${encodeURIComponent(opSelectedRadio)}`,
                                 {cache:'no-store'});
    const text = await response.text();
    if (!response.ok) throw new Error(text || `HTTP ${response.status}`);
    setTimeout(fetchOpStatus, 120);
  } catch (error) {
    console.error('CQ/S&P toggle failed:', error);
    setTimeout(fetchOpStatus, 120);
  }
}

// /opの主要状態を1回のHTTP要求で取得する。
let forceOpInputSyncUntil = 0;
let qsoFieldSyncing = [false, false];
let suppressQsoBlurOnce = [false, false];
let lastSyncedQsoValue = ['', ''];
let opStatusFetching = false;
let opFastPollUntil = 0;
let opPollTimer = null;
let opSelectedRadio = 0;
async function stepFrequency(step) {
  const message = document.getElementById('freqStepMessage');
  try {
    const response = await fetch(
      `/rig_key?command=freq_step&radio=${encodeURIComponent(opSelectedRadio)}&step=${step}`,
      {cache:'no-store'});
    if (!response.ok) throw new Error(await response.text());
    message.textContent = '';
    setTimeout(() => fetchStatus(99, 'radioDisplay'), 200);
  } catch (error) {
    message.textContent = 'QSY failed: ' + error.message;
  }
}
let opCheckTimer = null;
let opCheckSerial = 0;
function scheduleOpPrecheck() {
  clearTimeout(opCheckTimer);
  const serial = ++opCheckSerial;
  const call = document.getElementById('edit_0').value.trim().toUpperCase();
  const exch = document.getElementById('edit_1').value.trim().toUpperCase();
  const dupe = document.getElementById('opDupeStatus');
  const multi = document.getElementById('opMultiStatus');
  dupe.textContent = call.length >= 3 ? 'DUPE: checking...' : 'DUPE: —';
  multi.textContent = 'MULTI: —';
  if (call.length < 3) return;
  const radio = opSelectedRadio;
  opCheckTimer = setTimeout(async () => {
    const url = `/op_precheck?call=${encodeURIComponent(call)}&exch=${encodeURIComponent(exch)}&radio=${radio}`;
    for (let n = 0; n < 40 && serial === opCheckSerial; ++n) {
      try {
        const response = await fetch(url, {cache:'no-store'});
        if (serial !== opCheckSerial) return;
        if (response.status === 409 || response.status === 202) {
          await new Promise(r => setTimeout(r, 150)); continue;
        }
        if (!response.ok) throw new Error('HTTP ' + response.status);
        const data = await response.json();
        if (data.status === 'checking') {
          await new Promise(r => setTimeout(r, 150)); continue;
        }
        dupe.textContent = data.status === 'ready'
          ? (data.dupe ? 'DUPE' : 'NEW') : 'CHECK UNAVAILABLE';
        multi.textContent = data.status === 'ready'
          ? (data.multi === 1 ? 'NEW MULTI' : data.multi === 0 ? 'WORKED MULTI' : 'MULTI: —')
          : 'MULTI: —';
        return;
      } catch (e) { dupe.textContent = 'CHECK UNAVAILABLE'; return; }
    }
    if (serial === opCheckSerial) dupe.textContent = 'CHECK UNAVAILABLE';
  }, 200);
}
let opRadioSelectionPendingUntil = 0;
const OP_DEBUG = false;

function opDebug(...args) {
  if (OP_DEBUG) console.log(...args);
}

function setTextIfChanged(id, value) {
  const el = document.getElementById(id);
  if (el && el.textContent !== value) el.textContent = value;
}

function requestFastOpPolling(durationMs = 1500) {
  opFastPollUntil = Math.max(opFastPollUntil, Date.now() + durationMs);
}

function selectStatusButton(prefix, value) {
  const selectedId = `${prefix}_${value}`;
  document.querySelectorAll(`[id^="${prefix}_"]`).forEach(el => {
    const color = el.id === selectedId ? "green" : "gray";
    if (el.style.backgroundColor !== color) el.style.backgroundColor = color;
  });
}

async function fetchOpStatus() {
  if (opStatusFetching) return;
  opStatusFetching = true;
  try {
    const response = await fetch('/op_status', {cache: 'no-store'});
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    const fields = (await response.text()).split('\t');
    if (fields.length < 19) return;
    const force = Date.now() < forceOpInputSyncUntil;
    const active = document.activeElement;
    const inputIndexes = [0,1,2,3,4,5,10,11,12,13];
    inputIndexes.forEach((idx, pos) => {
      const el = document.getElementById(`edit_${idx}`);
      const syncing = (idx === 0 || idx === 1) && qsoFieldSyncing[idx];
      if (idx === 0 || idx === 1) lastSyncedQsoValue[idx] = fields[pos];
      if (el && !syncing && (force || active !== el) && el.value !== fields[pos]) {
        el.value = fields[pos];
      }
    });
    setTextIfChanged('radioDisplay', fields[10]);
    updateCqSpButtonFromRadioText(fields[10]);
    setTextIfChanged('cwkeyingDisplay', fields[11]);
    selectStatusButton('b_radio', fields[12]);
    if (Date.now() >= opRadioSelectionPendingUntil) {
      opSelectedRadio = Number(fields[12]);
    }
    selectStatusButton('b_mode', fields[13]);
    selectStatusButton('b_band', fields[14]);
    selectStatusButton('b_radio_mode', fields[16]);
    const wpmInput = document.getElementById('cw_wpm');
    if (wpmInput && document.activeElement !== wpmInput && Date.now() >= wpmPendingUntil && wpmInput.value !== fields[17]) {
      wpmInput.value = fields[17];
    }
    updateToneCwButton(fields[18]);
  } catch (error) {
    console.error('op status fetch failed:', error);
  } finally {
    opStatusFetching = false;
  }
}

function scheduleNextOpStatusPoll(delayMs) {
  if (opPollTimer !== null) clearTimeout(opPollTimer);
  opPollTimer = setTimeout(pollOpStatus, delayMs);
}

async function pollOpStatus() {
  await fetchOpStatus();
  const interval = document.hidden ? 5000 : (Date.now() < opFastPollUntil ? 500 : 1000);
  scheduleNextOpStatusPoll(interval);
}

async function fetchNetworkServices() {
  try {
    const response = await fetch('/network_services_status', {cache:'no-store'});
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    const data = await response.json();
    const rows = [
      ['Zserver','zserver',data.zserver],
      ['Cluster 1','cluster1',data.cluster1],
      ['Cluster 2','cluster2',data.cluster2]
    ].map(([label,key,item]) => {
      const connected = item.connected ? 'CONNECTED' : item.state;
      const mode = item.auto ? 'AUTO' : 'OFF';
      const style = item.connected ? 'background-color:green;color:white' :
                    (item.auto ? 'background-color:#ddd' : 'background-color:#eee;color:#777');
      return `<tr><td>${label}</td><td>${mode}</td><td>${connected}</td><td><button type="button" style="${style}" onclick="setNetworkServiceMode('${key}',${item.auto ? 0 : 1})">${item.auto ? 'Set OFF' : 'Set AUTO'}</button></td></tr>`;
    });
    rows.push(`<tr><td>NTP</td><td>AUTO</td><td>${data.ntp.synced ? 'SYNCHRONIZED' : (data.ntp.started ? 'SYNCING' : 'OFFLINE / RETRY WAIT')}</td><td>-</td></tr>`);
    document.getElementById('networkServiceRows').innerHTML = rows.join('');
  } catch (error) {
    document.getElementById('networkServiceRows').innerHTML =
      '<tr><td colspan="4">Status unavailable</td></tr>';
  }
}

async function setNetworkServiceMode(service, autoMode) {
  try {
    const response = await fetch(`/network_service_mode?service=${encodeURIComponent(service)}&auto=${autoMode}`, {cache:'no-store'});
    if (!response.ok) throw new Error(await response.text());
    await fetchNetworkServices();
  } catch (error) {
    console.error('Network service mode update failed:', error);
  }
}

async function fetchAntennaStatus() {
  try {
    const response = await fetch('/antenna_status');
    const data = await response.json();
    document.getElementById('antController').textContent = data.controller;
    document.getElementById('antConnection').textContent = data.connection;
    document.getElementById('antHost').textContent = data.host;
    document.getElementById('antState').textContent = data.state + (data.pending ? ' (Pending)' : '');
    document.getElementById('antReason').textContent = data.reason;
    const rows = data.radios.map(r => {
      let pref = r.pref > 0 ? (r.pref === 1 ? '1st' : (r.pref === 2 ? '2nd' : '3rd')) : '-';
      if (r.blockedBy >= 0 && r.pref > 1) pref += ` (R${r.blockedBy} using earlier choice)`;
      const cls = 'ant-' + r.status.toLowerCase();
      const current = r.current > 0 ? `${r.current} / ${r.currentName}` : (r.current < 0 ? 'Unknown' : 'None');
      const requested = r.requested > 0 ? `${r.requested} / ${r.requestedName}` : 'None';
      return `<tr class="${cls}"><td>R${r.radio}</td><td>${r.band}</td><td>${current}</td><td>${requested}</td><td>${pref}</td><td>${r.status}</td></tr>`;
    }).join('');
    document.getElementById('antRadioRows').innerHTML = rows;
  } catch (error) {
    document.getElementById('antConnection').textContent = 'Status unavailable';
  }
}

async function fetchSo2rPairs() {
  try {
    const response = await fetch('/so2r_pair_status', {cache: 'no-store'});
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    const data = await response.json();
    const buttons = [];
    // Always show every possible two-radio combination.  A pair is selectable
    // only when both radios are enabled; the active pair remains green.
    for (let a = 0; a < data.enabled.length; ++a) {
      for (let b = a + 1; b < data.enabled.length; ++b) {
        const usable = !!data.enabled[a] && !!data.enabled[b];
        const selected = (a === data.a && b === data.b) ||
                         (a === data.b && b === data.a);
        let style = selected ? 'background-color:green;color:white' :
                    (usable ? 'background-color:gray;color:white' :
                              'background-color:#ddd;color:#888');
        buttons.push(`<button type="button" style="${style}" ${usable ? '' : 'disabled'} onclick="setSo2rPair(${a},${b})">R${a}-R${b}</button>`);
      }
    }
    document.getElementById('so2rPairRows').innerHTML =
      `<tr><td>R${data.a} &harr; R${data.b}</td><td>${buttons.join(' ')}</td></tr>`;
  } catch (error) {
    document.getElementById('so2rPairRows').innerHTML =
      '<tr><td colspan="2">Status unavailable</td></tr>';
  }
}

async function setSo2rPair(tx, rx) {
  try {
    const response = await fetch(`/so2r_pair?tx=${tx}&rx=${rx}`, {cache: 'no-store'});
    if (!response.ok) throw new Error(await response.text());
    await fetchSo2rPairs();
  } catch (error) {
    console.error('SO2R pair update failed:', error);
  }
}

pollOpStatus();
fetchSo2rPairs();
fetchNetworkServices();
fetchAntennaStatus();
setInterval(fetchSo2rPairs, 3000);
setInterval(fetchNetworkServices, 3000);
setInterval(fetchAntennaStatus, 3000);
document.addEventListener('visibilitychange', () => {
  scheduleNextOpStatusPoll(document.hidden ? 5000 : 0);
});

// F1〜F5ボタンを押したときにキーコードを送信
function sendKeyCode(keyCode) {
  requestFastOpPolling();
  opDebug(`Sending key code: ${keyCode}`);
  fetch(`/rig_key?keycode=${keyCode}`)
    .then(response => response.text())
    .then(data => opDebug("Sent key code:", keyCode, "Response:", data))
    .catch(error => console.error("Error sending keycode:", error));
}

// フォーカス移動と入力内容送信
function sendEnter(inputIndex, noTx = false) {

  // inputIndex = 0  Call 1 Exch 6 Radio0 name  7 Radio1 name 8 Radio2 name
  requestFastOpPolling();
  opDebug('sendEnter called',inputIndex);
  if (inputIndex == 0 || inputIndex == 1 ) {
    // 入力内容を送信
    const input1 = normalizeOpInput(document.getElementById('edit_0'));
    const input2 = normalizeOpInput(document.getElementById('edit_1'));

    fetch(`/rig_key?keycode=13&input0=${encodeURIComponent(input1)}&input1=${encodeURIComponent(input2)}&index=${inputIndex}${noTx ? "&no_tx=1" : ""}`)
      .then(res => res.text())
      .then(msg => opDebug('→ rig_key response:', msg))
      .catch(err => console.error('fetch error:', err));
  } else {
    // set remote variable in general
    const value = normalizeOpInput(document.getElementById(`edit_${inputIndex}`));
    fetch(`/rig_key?command=set&index=${inputIndex}&value=${encodeURIComponent(value)}`)
      .then(res => res.text())
      .then(msg => opDebug('→ rig_key response to radio setting:', msg))
      .catch(err => console.error('fetch error:', err));
  }

  // フォーカスを次のinputに移動（ループ）
  if (inputIndex === 0) {  // callsign
    document.getElementById('edit_1').focus();
  } else if (inputIndex === 1) {  // recv exch
    document.getElementById('edit_0').focus();
  }
  if (inputIndex === 0 || inputIndex === 1) {
    forceOpInputSyncUntil = Date.now() + 1200;
    requestFastOpPolling();
    scheduleNextOpStatusPoll(100);
  }
}

function sendCwMessage() {
  const input = document.getElementById('cw_message');
  const message = String(input.value || '').replace(/[^\x20-\x7E]/g, '');
  if (!message) return;
  requestFastOpPolling();
  fetch(`/rig_key?command=cw_send&radio=${encodeURIComponent(opSelectedRadio)}&value=${encodeURIComponent(message)}`)
    .then(res => res.text().then(text => ({ok: res.ok, text})))
    .then(result => { if (!result.ok) throw new Error(result.text); })
    .catch(error => console.error('CW / Voice send failed:', error));
}

let wpmPendingUntil = 0;
function setCwWpm() {
  const input = document.getElementById('cw_wpm');
  const value = Number(input.value);
  if (!Number.isFinite(value)) return;
  wpmPendingUntil = Date.now() + 2500;
  requestFastOpPolling(2000);
  fetch(`/rig_key?command=wpm&value=${encodeURIComponent(value)}`)
    .then(res => res.text().then(text => ({ok: res.ok, text})))
    .then(result => {
      if (!result.ok) throw new Error(result.text);
      setTimeout(fetchOpStatus, 2600);
    })
    .catch(error => { wpmPendingUntil = 0; console.error('WPM update failed:', error); });
}

function updateToneCwButton(enabled) {
  const button = document.getElementById('toneCwButton');
  if (!button) return;
  const on = Number(enabled) !== 0;
  button.textContent = on ? 'Tone CW ON' : 'Tone CW OFF';
  button.style.backgroundColor = on ? 'green' : 'gray';
  button.style.color = on ? 'white' : '';
}

function toggleToneCw() {
  requestFastOpPolling(2000);
  fetch(`/rig_key?command=tone_cw&radio=${encodeURIComponent(opSelectedRadio)}`)
    .then(res => res.text().then(text => ({ok: res.ok, text})))
    .then(result => {
      if (!result.ok) throw new Error(result.text);
      setTimeout(fetchOpStatus, 100);
    })
    .catch(error => console.error('Tone CW update failed:', error));
}

function clearInputs() {
  document.getElementById('edit_0').value = '';  // callsignをクリア
  document.getElementById('edit_1').value = '';  // recv exchをクリア
  document.getElementById('edit_2').value = '';  // recv rstをクリア
}

async function syncQsoFieldWithoutEnter(index) {
  index = Number(index);
  if (index !== 0 && index !== 1) return;

  if (suppressQsoBlurOnce[index]) {
    suppressQsoBlurOnce[index] = false;
    return;
  }

  const input = document.getElementById(`edit_${index}`);
  if (!input) return;

  const value = normalizeOpInput(input);
  if (value === lastSyncedQsoValue[index]) return;

  qsoFieldSyncing[index] = true;
  requestFastOpPolling();
  try {
    const response = await fetch(
      `/rig_key?command=set&index=${index}&value=${encodeURIComponent(value)}`,
      { cache: 'no-store' });
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    lastSyncedQsoValue[index] = value;
  } catch (error) {
    console.error(`QSO field ${index} blur sync failed:`, error);
  } finally {
    // The response means queued, not yet applied by the main loop.  Prevent
    // /op_status from restoring the old value during that short interval.
    setTimeout(() => {
      qsoFieldSyncing[index] = false;
      fetchOpStatus();
    }, 300);
  }
}

// keydownイベントの監視
document.addEventListener("DOMContentLoaded", () => {
  const callInput = document.getElementById('edit_0');
  const exchInput = document.getElementById('edit_1');
  if (callInput) {
    callInput.addEventListener('blur', () => syncQsoFieldWithoutEnter(0));
    callInput.addEventListener('input', scheduleOpPrecheck);
  }
  if (exchInput) {
    exchInput.addEventListener('blur', () => syncQsoFieldWithoutEnter(1));
    exchInput.addEventListener('input', scheduleOpPrecheck);
  }
  const cwMessage = document.getElementById('cw_message');
  const cwWpm = document.getElementById('cw_wpm');
  if (cwMessage) cwMessage.addEventListener('keydown', event => {
    if (event.key === 'Enter') { event.preventDefault(); sendCwMessage(); }
  });
  if (cwWpm) cwWpm.addEventListener('keydown', event => {
    if (event.key === 'Enter') { event.preventDefault(); setCwWpm(); }
  });

  document.addEventListener("keydown", event => {
    const key = event.key;
    const code = event.keyCode || event.which;
    const focused = document.activeElement;
    const idx = focused && focused.dataset ? focused.dataset.index || "" : "";
    if (focused && (focused.id === 'cw_message' || focused.id === 'cw_wpm')) return;

    opDebug('keydown idx=', idx, 'key=', key);

    // Shiftキーが押されたとき
    if (key === "Shift") {
      handleShiftKey(event);
    }

    // TabキーまたはSpaceキーが押された場合にデフォルト動作を防ぐ
    if (key === "Tab" || key === " ") {
      event.preventDefault();  // フォーカス移動を防止
      if (idx === "0") {
        document.getElementById('edit_1').focus();
      } else if (idx === "1") {
        document.getElementById('edit_0').focus();
      }
    }

    // Enterキーが押された場合、両方のinput欄の内容を送信
    if (key === "Enter") {
      event.preventDefault();  // フォーム送信を防ぐ

      // sendEnter() already commits both QSO fields and runs the normal
      // Call/EXCH Enter operation.  Suppress the blur-only update caused by
      // the focus move performed inside sendEnter().
      if (idx === "0" || idx === "1") suppressQsoBlurOnce[Number(idx)] = true;
      sendEnter(Number(idx));
      return;  // Enter is already queued by sendEnter(); do not send it twice.
    }

    // fetchでキー送信（Space、Tabも含む）
    fetch(`/rig_key?keycode=${code}${idx !== "" ? "&index=" + idx : ""}`)
      .then(res => res.text())
      .then(msg => opDebug('→ rig_key response:', msg))
      .catch(err => console.error('fetch error:', err));
  });
});

function handleShiftKey(event) {
  if (event.location === 0 && !shiftLeftPressed) {  // 左Shift
    shiftLeftPressed = true;
    fetch(`/rig_key?shiftState=pressed&shiftKey=left`);
  } else if (event.location === 1 && !shiftRightPressed) {  // 右Shift
    shiftRightPressed = true;
    fetch(`/rig_key?shiftState=pressed&shiftKey=right`);
  }
}

</script>
</body></html>
)rawliteral";

static void web_heap_point(const char *tag)
{
  if (!lowmem_trace) return;
  webLog.printf("[MEM] %-22s internal=%u largest=%u min=%u psram=%u\n",
                  tag,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}



namespace {
constexpr int WEB_BANDMAP_BANDS = N_BAND - 1;
constexpr int WEB_BANDMAP_MAX_ENTRIES = 200;
constexpr int WEB_BANDMAP_NO_PSRAM_MAX_ENTRIES = 20;
constexpr int WEB_BANDMAP_COLUMNS = 4;
constexpr uint32_t WEB_BANDMAP_REFRESH_MS = 1000;
constexpr uint8_t WEB_BANDMAP_COMMAND_QUEUE_LEN = 8;

struct WebBandmapEntry {
  uint32_t freq;
  int32_t time;
  char station[LEN_CALLSIGN + 1];
  uint8_t mode;
  uint8_t flag;
};

struct WebBandmapSnapshot {
  uint16_t count[WEB_BANDMAP_BANDS];
  WebBandmapEntry *entry;
  uint16_t capacity_per_band;
  uint32_t band_generation[WEB_BANDMAP_BANDS];
  uint32_t generation;
  uint8_t sort_type;
};

enum WebBandmapCommandType : uint8_t {
  WEB_BANDMAP_COMMAND_SELECT = 0,
  WEB_BANDMAP_COMMAND_DELETE,
  WEB_BANDMAP_COMMAND_CORRECT
};

struct WebBandmapCommand {
  WebBandmapCommandType type;
  uint8_t bandid;
  uint8_t mode;
  uint32_t freq;
  int32_t time;
  char station[LEN_CALLSIGN + 1];
  char new_station[LEN_CALLSIGN + 1];
};

static WebBandmapSnapshot *web_bandmap_snapshots[2] = {nullptr, nullptr};
static uint8_t web_bandmap_snapshot_count = 0;
static bool web_bandmap_has_psram = false;
static bool web_bandmap_memory_mode_logged = false;
static volatile uint8_t web_bandmap_active_snapshot = 0;
static volatile uint32_t web_bandmap_published_generation = 0;
static volatile bool web_bandmap_snapshot_ready = false;
static SemaphoreHandle_t web_bandmap_snapshot_mutex = nullptr;
static uint32_t web_bandmap_next_refresh_ms = 0;

static WebBandmapCommand web_bandmap_command_queue[WEB_BANDMAP_COMMAND_QUEUE_LEN];
static volatile uint8_t web_bandmap_command_head = 0;
static volatile uint8_t web_bandmap_command_tail = 0;
static portMUX_TYPE web_bandmap_command_mux = portMUX_INITIALIZER_UNLOCKED;

static uint32_t web_bandmap_hash_mix(uint32_t hash, uint32_t value) {
  hash ^= value;
  hash *= 16777619UL;
  return hash;
}

static bool web_bandmap_entry_less(const WebBandmapEntry &a,
                                   const WebBandmapEntry &b,
                                   uint8_t sort_type) {
  if (sort_type == 1) {
    if (a.freq != b.freq) return a.freq < b.freq;
    return a.time > b.time;
  }

  const int32_t dt = b.time - a.time;
  if (abs(dt) < 60) {
    const bool a_multi = (a.flag & BANDMAP_ENTRY_FLAG_NEWMULTI) != 0;
    const bool b_multi = (b.flag & BANDMAP_ENTRY_FLAG_NEWMULTI) != 0;
    if (a_multi != b_multi) return a_multi;
  }
  if (a.time != b.time) return a.time > b.time;
  return a.freq < b.freq;
}

static WebBandmapEntry *web_bandmap_entry_at(WebBandmapSnapshot *snapshot,
                                                int band_index,
                                                int entry_index) {
  return snapshot->entry +
    static_cast<size_t>(band_index) * snapshot->capacity_per_band + entry_index;
}

static void *web_bandmap_alloc(size_t size, bool prefer_psram) {
  if (prefer_psram) {
    return heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  return heap_caps_calloc(1, size, MALLOC_CAP_8BIT);
}

static void web_bandmap_heap_trace(const char *tag) {
  if (!lowmem_trace) return;
  #if BANDMAP_TRACE
  webLog.printf("[BANDMAPTRACE] web %-22s free=%u largest=%u min=%u snapshots=%u\n",
                tag,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)web_bandmap_snapshot_count);
  #endif
}

static void free_web_bandmap_snapshots() {
  for (uint8_t i = 0; i < web_bandmap_snapshot_count; ++i) {
    if (!web_bandmap_snapshots[i]) continue;
    free(web_bandmap_snapshots[i]->entry);
    free(web_bandmap_snapshots[i]);
    web_bandmap_snapshots[i] = nullptr;
  }
  web_bandmap_snapshot_count = 0;
}

static bool allocate_web_bandmap_snapshots(bool use_psram,
                                            uint16_t capacity) {
  constexpr uint8_t required_count = 2;
  for (uint8_t i = 0; i < required_count; ++i) {
    WebBandmapSnapshot *snapshot = static_cast<WebBandmapSnapshot *>(
      web_bandmap_alloc(sizeof(WebBandmapSnapshot), use_psram));
    web_bandmap_heap_trace("after snapshot alloc");
    if (!snapshot) break;

    const size_t entries_size = sizeof(WebBandmapEntry) *
      static_cast<size_t>(WEB_BANDMAP_BANDS) * capacity;
    snapshot->entry = static_cast<WebBandmapEntry *>(
      web_bandmap_alloc(entries_size, use_psram));
    web_bandmap_heap_trace("after entries alloc");
    if (!snapshot->entry) {
      free(snapshot);
      break;
    }

    snapshot->capacity_per_band = capacity;
    web_bandmap_snapshots[i] = snapshot;
    ++web_bandmap_snapshot_count;
  }

  if (web_bandmap_snapshot_count == required_count) return true;
  free_web_bandmap_snapshots();
  return false;
}

static bool ensure_web_bandmap_snapshots() {
  web_bandmap_heap_trace("ensure enter");
  if (!web_bandmap_snapshot_mutex) {
    web_bandmap_snapshot_mutex = xSemaphoreCreateMutex();
    web_bandmap_heap_trace("after mutex create");
    if (!web_bandmap_snapshot_mutex) return false;
  }
  if (web_bandmap_snapshot_count == 2) {
    web_bandmap_heap_trace("ensure already ready");
    return true;
  }

  // ESP.getPsramSize() can report zero even when ESP-IDF has already added
  // PSRAM to the capability heap.  The heap capability is the authoritative
  // test for allocations made with MALLOC_CAP_SPIRAM.
  const size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
  const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  web_bandmap_has_psram = psram_total > 0;

  if (lowmem_trace) {
    #if BANDMAP_TRACE
    webLog.printf("[BANDMAPTRACE] layout snapshot=%u entry=%u bands=%u psram_total=%u psram_free=%u\n",
                  (unsigned)sizeof(WebBandmapSnapshot),
                  (unsigned)sizeof(WebBandmapEntry),
                  (unsigned)WEB_BANDMAP_BANDS,
                  (unsigned)psram_total,
                  (unsigned)psram_free);
    #endif
  }

  bool allocated = false;
  uint16_t capacity = WEB_BANDMAP_NO_PSRAM_MAX_ENTRIES;
  const char *memory_name = "internal RAM";

  if (web_bandmap_has_psram) {
    capacity = WEB_BANDMAP_MAX_ENTRIES;
    allocated = allocate_web_bandmap_snapshots(true, capacity);
    if (allocated) memory_name = "PSRAM";
  }

  // The time-sliced builder requires an inactive snapshot.  If the large
  // PSRAM pair cannot be allocated, retain functionality with two compact
  // internal-RAM snapshots instead of falling back to one unusable snapshot.
  if (!allocated) {
    capacity = WEB_BANDMAP_NO_PSRAM_MAX_ENTRIES;
    allocated = allocate_web_bandmap_snapshots(false, capacity);
    memory_name = "internal RAM";
    web_bandmap_has_psram = false;
  }

  if (!allocated) {
    static uint32_t last_error_ms = 0;
    const uint32_t now = millis();
    if (now - last_error_ms >= 5000U) {
      last_error_ms = now;
      webLog.printf("bandmap: two-snapshot allocation failed psram_total=%u psram_free=%u free_internal=%u largest_internal=%u\n",
                    (unsigned)psram_total,
                    (unsigned)psram_free,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL |
                                                      MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(
                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    return false;
  }

  if (!web_bandmap_memory_mode_logged) {
    web_bandmap_memory_mode_logged = true;
    webLog.printf("bandmap: snapshots=%u entries_per_band=%u memory=%s\n",
                  web_bandmap_snapshot_count, capacity, memory_name);
  }
  web_bandmap_heap_trace("ensure success");
  return true;
}

static constexpr uint32_t WEB_BANDMAP_JOB_BUDGET_US = 3000U;
static constexpr uint8_t WEB_BANDMAP_JOB_MAX_ENTRIES = 4;

enum WebBandmapJobState : uint8_t {
  WEB_BANDMAP_JOB_IDLE = 0,
  WEB_BANDMAP_JOB_PREPARE,
  WEB_BANDMAP_JOB_SCAN,
  WEB_BANDMAP_JOB_FINISH_BAND,
  WEB_BANDMAP_JOB_PUBLISH
};

struct WebBandmapBuildJob {
  WebBandmapJobState state = WEB_BANDMAP_JOB_IDLE;
  uint8_t snapshot_index = 0;
  uint8_t band_index = 0;
  uint16_t source_index = 0;
  uint16_t output_count = 0;
  uint32_t hash = 2166136261UL;
};

static WebBandmapBuildJob web_bandmap_job;

static void web_bandmap_finish_current_band() {
  WebBandmapSnapshot *snapshot =
      web_bandmap_snapshots[web_bandmap_job.snapshot_index];
  const int bandid = web_bandmap_job.band_index + 1;
  snapshot->count[web_bandmap_job.band_index] = web_bandmap_job.output_count;
  WebBandmapEntry *entries =
      web_bandmap_entry_at(snapshot, web_bandmap_job.band_index, 0);
  std::sort(entries, entries + web_bandmap_job.output_count,
            [snapshot](const WebBandmapEntry &a, const WebBandmapEntry &b) {
              return web_bandmap_entry_less(a, b, snapshot->sort_type);
            });

  uint32_t band_hash = 2166136261UL;
  band_hash = web_bandmap_hash_mix(band_hash, snapshot->sort_type);
  band_hash = web_bandmap_hash_mix(band_hash, bandid);
  band_hash = web_bandmap_hash_mix(band_hash, web_bandmap_job.output_count);
  for (uint16_t i = 0; i < web_bandmap_job.output_count; ++i) {
    const WebBandmapEntry &entry = entries[i];
    band_hash = web_bandmap_hash_mix(band_hash, entry.freq);
    band_hash = web_bandmap_hash_mix(band_hash,
                                     static_cast<uint32_t>(entry.time));
    band_hash = web_bandmap_hash_mix(band_hash, entry.mode);
    band_hash = web_bandmap_hash_mix(band_hash, entry.flag);
    for (const char *q = entry.station; *q; ++q)
      band_hash = web_bandmap_hash_mix(band_hash,
                                       static_cast<uint8_t>(*q));
  }
  snapshot->band_generation[web_bandmap_job.band_index] = band_hash;
  web_bandmap_job.hash = web_bandmap_hash_mix(web_bandmap_job.hash, band_hash);

  ++web_bandmap_job.band_index;
  web_bandmap_job.source_index = 0;
  web_bandmap_job.output_count = 0;
  web_bandmap_job.state = web_bandmap_job.band_index < WEB_BANDMAP_BANDS
      ? WEB_BANDMAP_JOB_SCAN : WEB_BANDMAP_JOB_PUBLISH;
}

static bool start_web_bandmap_snapshot_job() {
  web_bandmap_heap_trace("job start");
  if (!ensure_web_bandmap_snapshots()) return false;

  // Time-sliced snapshot construction requires an inactive snapshot.
  // The normal PSRAM configuration has two snapshots; low-memory/single-
  // snapshot configurations defer refresh rather than blocking the loop.
  if (web_bandmap_snapshot_count < 2) {
    static uint32_t last_warning_ms = 0;
    if (millis() - last_warning_ms >= 5000U) {
      last_warning_ms = millis();
      webLog.println("bandmap: time-sliced snapshot requires two snapshots");
    }
    return false;
  }

  web_bandmap_job = WebBandmapBuildJob{};
  web_bandmap_job.state = WEB_BANDMAP_JOB_PREPARE;
  web_bandmap_job.snapshot_index = web_bandmap_active_snapshot ^ 1U;
  web_bandmap_job.hash = 2166136261UL;
  return true;
}

static void process_web_bandmap_snapshot_job() {
  if (web_bandmap_job.state == WEB_BANDMAP_JOB_IDLE) return;
  const uint32_t started_us = micros();
  uint8_t entries_processed = 0;

  while (web_bandmap_job.state != WEB_BANDMAP_JOB_IDLE &&
         entries_processed < WEB_BANDMAP_JOB_MAX_ENTRIES &&
         (uint32_t)(micros() - started_us) < WEB_BANDMAP_JOB_BUDGET_US) {
    WebBandmapSnapshot *snapshot =
        web_bandmap_snapshots[web_bandmap_job.snapshot_index];

    switch (web_bandmap_job.state) {
    case WEB_BANDMAP_JOB_PREPARE:
      memset(snapshot->count, 0, sizeof(snapshot->count));
      memset(snapshot->band_generation, 0, sizeof(snapshot->band_generation));
      snapshot->generation = 0;
      snapshot->sort_type = bandmap_disp.sort_type;
      web_bandmap_job.hash = web_bandmap_hash_mix(
          2166136261UL, snapshot->sort_type);
      web_bandmap_job.state = WEB_BANDMAP_JOB_SCAN;
      break;

    case WEB_BANDMAP_JOB_SCAN: {
      if (web_bandmap_job.band_index >= WEB_BANDMAP_BANDS) {
        web_bandmap_job.state = WEB_BANDMAP_JOB_PUBLISH;
        break;
      }
      if (web_bandmap_job.source_index >=
              bandmap[web_bandmap_job.band_index].nentry ||
          web_bandmap_job.output_count >= snapshot->capacity_per_band) {
        web_bandmap_job.state = WEB_BANDMAP_JOB_FINISH_BAND;
        break;
      }

      const uint16_t source_index = web_bandmap_job.source_index++;
      const struct bandmap_entry *source =
          bandmap[web_bandmap_job.band_index].entry + source_index;
      ++entries_processed;
      if (source->station[0] == '\0' || source->mode >= NMODEID) break;

      // bandmap[] is the single authoritative DUPE state for both LCD and
      // Web.  Pending entries are hidden until the background Bandmap DUPE
      // worker resolves them; WORKED entries remain hidden.
      if (source->flag & (BANDMAP_ENTRY_FLAG_DUPE_PENDING |
                          BANDMAP_ENTRY_FLAG_WORKED))
        break;

      WebBandmapEntry entry{};
      entry.freq = source->freq;
      entry.time = source->time;
      strlcpy(entry.station, source->station, sizeof(entry.station));
      entry.mode = source->mode;
      entry.flag = source->flag;
      *web_bandmap_entry_at(snapshot, web_bandmap_job.band_index,
                            web_bandmap_job.output_count++) = entry;
      break;
    }

    case WEB_BANDMAP_JOB_FINISH_BAND:
      web_bandmap_finish_current_band();
      break;

    case WEB_BANDMAP_JOB_PUBLISH:
      snapshot->generation = web_bandmap_job.hash;
      if (xSemaphoreTake(web_bandmap_snapshot_mutex,
                         pdMS_TO_TICKS(5)) != pdTRUE)
        return;
      web_bandmap_active_snapshot = web_bandmap_job.snapshot_index;
      web_bandmap_published_generation = snapshot->generation;
      web_bandmap_snapshot_ready = true;
      xSemaphoreGive(web_bandmap_snapshot_mutex);
      web_bandmap_job.state = WEB_BANDMAP_JOB_IDLE;
      web_bandmap_heap_trace("job publish");
      break;

    default:
      dupechk_background_exact_cancel();
      web_bandmap_job.state = WEB_BANDMAP_JOB_IDLE;
      break;
    }
  }
}

static bool enqueue_web_bandmap_command(const WebBandmapCommand &command) {
  bool queued = false;
  portENTER_CRITICAL(&web_bandmap_command_mux);
  const uint8_t next = static_cast<uint8_t>(
    (web_bandmap_command_head + 1) % WEB_BANDMAP_COMMAND_QUEUE_LEN);
  if (next != web_bandmap_command_tail) {
    web_bandmap_command_queue[web_bandmap_command_head] = command;
    web_bandmap_command_head = next;
    queued = true;
  }
  portEXIT_CRITICAL(&web_bandmap_command_mux);
  return queued;
}

static bool dequeue_web_bandmap_command(WebBandmapCommand *command) {
  bool available = false;
  portENTER_CRITICAL(&web_bandmap_command_mux);
  if (web_bandmap_command_tail != web_bandmap_command_head) {
    *command = web_bandmap_command_queue[web_bandmap_command_tail];
    web_bandmap_command_tail = static_cast<uint8_t>(
      (web_bandmap_command_tail + 1) % WEB_BANDMAP_COMMAND_QUEUE_LEN);
    available = true;
  }
  portEXIT_CRITICAL(&web_bandmap_command_mux);
  return available;
}

static bool valid_web_bandmap_callsign(const char *station) {
  if (!station || !station[0]) return false;
  const size_t length = strlen(station);
  if (length > LEN_CALLSIGN) return false;
  bool has_alnum = false;
  for (size_t i = 0; i < length; ++i) {
    const unsigned char c = static_cast<unsigned char>(station[i]);
    if (isalnum(c)) has_alnum = true;
    else if (c != '/') return false;
  }
  return has_alnum;
}

static void update_web_bandmap_entry_flags(struct bandmap_entry *entry,
                                           uint8_t bandid) {
  if (!entry || entry->mode >= NMODEID) return;
  // WORKED is monotonic during a contest.  Preserve it across refreshes;
  // a transient DUPE-query timeout must not expose the spot again.
  entry->flag &= ~BANDMAP_ENTRY_FLAG_NEWMULTI;
  entry->arrl10m_multi_idx = -1;

  char *exch_history = nullptr;
  const int bandmode = bandmode_param(bandid, modetype[entry->mode]);
  if (dupe_callhist_check(entry->station, bandmode, plogw->mask, 1,
                          &exch_history)) {
    entry->flag |= BANDMAP_ENTRY_FLAG_WORKED;
  }
  if (exch_history || plogw->contest_id == ARRL10M_ID) {
    const int multi = multi_check_qso(exch_history, entry->station, bandid, modetype[entry->mode], true);
    entry->arrl10m_multi_idx = plogw->contest_id == ARRL10M_ID ? multi : -1;
    if (multi >= 0 && !multi_worked_get(&multi_list, bandid - 1, multi)) {
      entry->flag |= BANDMAP_ENTRY_FLAG_NEWMULTI;
    }
  }
}

static struct bandmap_entry *find_web_bandmap_entry(
    const WebBandmapCommand &command) {
  if (command.bandid < 1 || command.bandid >= N_BAND) return nullptr;
  const int band_index = command.bandid - 1;
  for (int i = 0; i < bandmap[band_index].nentry; ++i) {
    struct bandmap_entry *entry = bandmap[band_index].entry + i;
    if (entry->station[0] == '\0') continue;
    if (entry->freq == command.freq &&
        entry->mode == command.mode &&
        entry->time == command.time &&
        strcasecmp(entry->station, command.station) == 0) {
      return entry;
    }
  }
  return nullptr;
}

static void process_web_bandmap_command_queue() {
  WebBandmapCommand command;
  while (dequeue_web_bandmap_command(&command)) {
    struct bandmap_entry *entry = find_web_bandmap_entry(command);
    if (!entry) {
      webLog.printf("bandmap: requested spot no longer exists: %s\n",
                    command.station);
      continue;
    }

    if (command.type == WEB_BANDMAP_COMMAND_DELETE) {
      char old_station[LEN_CALLSIGN + 1];
      strlcpy(old_station, entry->station, sizeof(old_station));
      entry->station[0] = '\0';
      webLog.printf("bandmap: deleted %s %lu\n", old_station,
                    static_cast<unsigned long>(entry->freq));
      web_bandmap_next_refresh_ms = 0;
      continue;
    }

    if (command.type == WEB_BANDMAP_COMMAND_CORRECT) {
      if (!valid_web_bandmap_callsign(command.new_station)) {
        webLog.println("bandmap: invalid corrected callsign");
        continue;
      }
      char old_station[LEN_CALLSIGN + 1];
      strlcpy(old_station, entry->station, sizeof(old_station));
      strlcpy(entry->station, command.new_station, sizeof(entry->station));
      update_web_bandmap_entry_flags(entry, command.bandid);
      webLog.printf("bandmap: corrected %s -> %s\n", old_station,
                    entry->station);
      web_bandmap_next_refresh_ms = 0;
      continue;
    }

    update_web_bandmap_entry_flags(entry, command.bandid);
    if (entry->flag & BANDMAP_ENTRY_FLAG_WORKED) {
      webLog.printf("bandmap: %s is already worked\n", entry->station);
      web_bandmap_next_refresh_ms = 0;
      continue;
    }
    if (!select_appropriate_radio(command.bandid)) {
      webLog.printf("bandmap: no appropriate radio for band %u\n",
                    command.bandid);
      continue;
    }

    struct radio *radio = so2r.radio_selected();
    // Web selection needs DUPE/CALLHIST state, but partial-check results
    // belong to the operator LCD workflow and must not cover the bandmap.
    set_station_entry(radio, entry->station, entry->freq,
                      mode_str[entry->mode], false);
    webLog.printf("bandmap: selected %s %lu\n", entry->station,
                  static_cast<unsigned long>(entry->freq));
  }
}

static const char web_bandmap_page[] PROGMEM = R"rawliteral(
<!doctype html><html lang="ja"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DVPlogger Bandmap</title>
<style>
body{font-family:sans-serif;margin:10px;background:#f4f4f4;color:#111}
h1{font-size:1.35rem;margin:.3rem 0 .35rem}.nav-links{display:flex;gap:1rem;align-items:center;margin:0 0 .8rem}.nav-links a{white-space:nowrap}.toolbar{display:flex;gap:.5rem;flex-wrap:wrap;margin-bottom:.7rem}
select,button{font-size:1rem;padding:.35rem}.maps{display:flex;gap:10px;overflow-x:auto;align-items:flex-start;padding-bottom:8px}
.band{flex:0 0 285px;background:#fff;border:1px solid #bbb;border-radius:5px;max-height:78vh;overflow-y:auto}
.band h2{position:sticky;top:0;background:#e8e8e8;margin:0;padding:.45rem;font-size:1.05rem;border-bottom:1px solid #bbb;z-index:1}
.spot{display:grid;grid-template-columns:78px 1fr 42px 34px 30px;gap:4px;padding:.28rem .4rem;border-bottom:1px solid #eee;cursor:pointer}
.spot:hover{background:#fff4c4}.spot.newmulti{background:#fff3a8;border-left:5px solid #d07800;padding-left:calc(.4rem - 5px)}
.spot.newmulti:hover{background:#ffe57a}.freq{font-family:monospace}.call{font-weight:bold}.multi{color:#a00018;font-weight:bold;text-align:center}.age{text-align:right;color:#555}.empty{padding:.8rem;color:#777}
#status{font-size:.85rem;color:#555;margin-left:.3rem}.more{border:0;background:transparent;padding:0;font-size:1.25rem;line-height:1;cursor:pointer}.menu{position:fixed;display:none;z-index:20;background:#fff;border:1px solid #999;border-radius:5px;box-shadow:0 3px 14px #5558;min-width:170px}.menu button{display:block;width:100%;border:0;background:#fff;text-align:left;padding:.65rem}.menu button:hover{background:#eee}.modal{display:none;position:fixed;inset:0;background:#0007;z-index:30;align-items:center;justify-content:center}.dialog{background:#fff;border-radius:7px;padding:1rem;min-width:min(310px,88vw);box-shadow:0 5px 20px #0008}.dialog h3{margin:.1rem 0 .8rem}.dialog input{box-sizing:border-box;width:100%;font-size:1.1rem;padding:.45rem;text-transform:uppercase}.actions{display:flex;justify-content:flex-end;gap:.6rem;margin-top:1rem}.danger{color:#a00018;font-weight:bold}
</style></head><body><h1>DVPlogger Bandmap</h1>
<nav class="nav-links"><a href="/">Home</a><a href="/contests">Contest</a></nav>
<div class="toolbar"><select id="b0"></select><select id="b1"></select><select id="b2"></select><select id="b3"></select>
<button id="reload">更新</button><span id="status"></span></div><div id="maps" class="maps"></div><div id="spotMenu" class="menu"><button id="menuDelete" class="danger">Delete Spot</button><button id="menuCorrect">Callsign correction</button></div><div id="spotModal" class="modal"><div class="dialog"><h3 id="modalTitle"></h3><div id="modalText"></div><input id="callInput" maxlength="12" autocomplete="off" autocapitalize="characters"><div class="actions"><button id="modalCancel">Cancel</button><button id="modalApply">Apply</button></div></div></div>
<script>
const defaults=[3,4,5,6];let bandGeneration={};let loadingBands=new Set();let menuSpot=null;let modalAction=null;
function esc(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function selected(){return [0,1,2,3].map(i=>Number(document.getElementById('b'+i).value));}
function save(){localStorage.setItem('dvploggerBandmapBands',JSON.stringify(selected()));}
function sleep(ms){return new Promise(resolve=>setTimeout(resolve,ms));}
async function fetchJson(url,retry=true){try{const r=await fetch(url,{cache:'no-store'});const text=await r.text();
if(!r.ok)throw new Error('HTTP '+r.status+': '+text.slice(0,80));
try{return JSON.parse(text);}catch(e){console.error('bandmap JSON parse error',e,'length',text.length,'tail',text.slice(-160));throw new Error('JSON不正 len='+text.length);}}
catch(e){if(retry){await sleep(300);return fetchJson(url,false);}throw e;}}
function columnsForBand(bandid){const cols=[];for(let i=0;i<4;i++)if(Number(document.getElementById('b'+i).value)===Number(bandid))cols.push(i);return cols;}
function ensureColumns(){const maps=document.getElementById('maps');while(maps.children.length<4){const col=document.createElement('section');col.className='band';col.innerHTML='<h2>Loading...</h2>';maps.appendChild(col);}}
function renderBand(b,columns){ensureColumns();for(const column of columns){const col=document.getElementById('maps').children[column];const oldScroll=col.scrollTop;
let h='<h2>'+esc(b.label)+' ('+b.spots.length+')</h2>';if(!b.spots.length)h+='<div class="empty">未交信スポットなし</div>';
for(const s of b.spots){const cls=s.multi?'spot newmulti':'spot';h+='<div class="'+cls+'" data-band="'+b.id+'" data-freq="'+s.freq+'" data-mode="'+s.mode+'" data-time="'+s.time+'" data-call="'+esc(s.call)+'">'+
'<span class="freq">'+esc(s.freqText)+'</span><span class="call">'+esc(s.call)+'</span><span class="multi">'+(s.multi?'M':'')+'</span><span class="age">'+s.age+'m</span><button class="more" aria-label="Spot menu">⋮</button></div>';}
col.innerHTML=h;col.scrollTop=oldScroll;col.querySelectorAll('.spot').forEach(e=>{e.onclick=()=>selectSpot(e);const m=e.querySelector('.more');m.onclick=ev=>{ev.stopPropagation();openSpotMenu(e,m);};});}}
async function loadBand(bandid,force=false){bandid=Number(bandid);if(loadingBands.has(bandid))return;loadingBands.add(bandid);
try{const j=await fetchJson('/api/bandmap/data?band='+bandid);if(!j.bands||!j.bands.length)throw new Error('band data missing');
bandGeneration[bandid]=Number(j.bandGeneration);renderBand(j.bands[0],columnsForBand(bandid));}
catch(e){console.error('bandmap band load failed',bandid,e);document.getElementById('status').textContent='取得失敗: '+e.message;}finally{loadingBands.delete(bandid);}}
async function loadSelected(force=false){const unique=[...new Set(selected())];document.getElementById('status').textContent='更新中…';await Promise.all(unique.map(b=>loadBand(b,force)));document.getElementById('status').textContent='更新 '+new Date().toLocaleTimeString();}
async function loadBands(){const j=await fetchJson('/api/bandmap/bands');let saved;try{saved=JSON.parse(localStorage.getItem('dvploggerBandmapBands'));}catch(e){}
const valid=new Set(j.bands.map(b=>Number(b.id)));if(!Array.isArray(saved)||saved.length!==4)saved=defaults.slice();
saved=saved.map((v,n)=>{v=Number(v);return valid.has(v)?v:(valid.has(defaults[n])?defaults[n]:Number(j.bands[0].id));});
for(let n=0;n<4;n++){const s=document.getElementById('b'+n);s.innerHTML='';for(const b of j.bands){const o=document.createElement('option');o.value=String(b.id);o.textContent=b.label;s.appendChild(o);}s.value=String(saved[n]);s.onchange=()=>{save();loadBand(Number(s.value),true);};}save();ensureColumns();}
async function selectSpot(e){const p=new URLSearchParams({band:e.dataset.band,freq:e.dataset.freq,mode:e.dataset.mode,time:e.dataset.time,call:e.dataset.call});
const r=await fetch('/api/bandmap/select',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p});document.getElementById('status').textContent=await r.text();}
function spotParams(e){return {band:e.dataset.band,freq:e.dataset.freq,mode:e.dataset.mode,time:e.dataset.time,call:e.dataset.call};}
function closeSpotMenu(){document.getElementById('spotMenu').style.display='none';menuSpot=null;}
function openSpotMenu(spot,button){menuSpot=spot;const menu=document.getElementById('spotMenu');const r=button.getBoundingClientRect();menu.style.left=Math.max(6,Math.min(window.innerWidth-180,r.right-170))+'px';menu.style.top=Math.min(window.innerHeight-110,r.bottom+3)+'px';menu.style.display='block';}
function closeModal(){document.getElementById('spotModal').style.display='none';modalAction=null;}
function showDeleteDialog(){if(!menuSpot)return;const p=spotParams(menuSpot);closeSpotMenu();menuSpot={dataset:p};modalAction='delete';document.getElementById('modalTitle').textContent='Delete Spot';document.getElementById('modalText').textContent=p.call+'  '+p.freq;document.getElementById('callInput').style.display='none';document.getElementById('modalApply').textContent='Delete';document.getElementById('modalApply').className='danger';document.getElementById('spotModal').style.display='flex';}
function showCorrectDialog(){if(!menuSpot)return;const p=spotParams(menuSpot);closeSpotMenu();menuSpot={dataset:p};modalAction='correct';document.getElementById('modalTitle').textContent='Callsign correction';document.getElementById('modalText').textContent='Current: '+p.call;const input=document.getElementById('callInput');input.style.display='block';input.value=p.call;document.getElementById('modalApply').textContent='Apply';document.getElementById('modalApply').className='';document.getElementById('spotModal').style.display='flex';setTimeout(()=>{input.focus();input.select();},0);}
async function postSpotAction(path,extra={}){if(!menuSpot)return;const p=new URLSearchParams({...spotParams(menuSpot),...extra});const r=await fetch(path,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p});const text=await r.text();if(!r.ok)throw new Error('HTTP '+r.status+': '+text);document.getElementById('status').textContent=text;}
async function applyModal(){try{if(modalAction==='delete')await postSpotAction('/api/bandmap/delete');else if(modalAction==='correct'){const v=document.getElementById('callInput').value.trim().toUpperCase();if(!/^[A-Z0-9/]+$/.test(v))throw new Error('Invalid callsign');await postSpotAction('/api/bandmap/correct',{newcall:v});}closeModal();}catch(e){document.getElementById('status').textContent='操作失敗: '+e.message;}}
document.getElementById('menuDelete').onclick=showDeleteDialog;document.getElementById('menuCorrect').onclick=showCorrectDialog;document.getElementById('modalCancel').onclick=closeModal;document.getElementById('modalApply').onclick=applyModal;document.getElementById('spotModal').onclick=e=>{if(e.target.id==='spotModal')closeModal();};document.addEventListener('click',e=>{if(!e.target.closest('#spotMenu')&&!e.target.closest('.more'))closeSpotMenu();});
async function checkVersion(){try{const j=await fetchJson('/api/bandmap/version',false);if(!j.ready)return;for(const b of [...new Set(selected())]){const next=Number(j.bands[String(b)]);if(Number.isFinite(next)&&bandGeneration[b]!==undefined&&next!==bandGeneration[b])loadBand(b);}}catch(e){console.debug('bandmap version check failed',e);}}
document.getElementById('reload').onclick=()=>loadSelected(true);(async()=>{await loadBands();await loadSelected(true);setInterval(checkVersion,1000);})();
</script></body></html>)rawliteral";

static constexpr uint16_t WEB_BANDMAP_MAX_DISPLAY_ENTRIES = 20;

struct WebBandmapApiState {
  struct BandData {
    uint8_t bandid;
    uint16_t count;
    WebBandmapEntry *entries;
  } band[WEB_BANDMAP_COLUMNS]{};
  uint8_t band_count = 0;
  uint8_t stage = 0;
  uint8_t band_index = 0;
  uint16_t entry_index = 0;
  size_t offset = 0;
  uint32_t generation = 0;
  char line[256];

  ~WebBandmapApiState() {
    for (int i = 0; i < WEB_BANDMAP_COLUMNS; ++i) free(band[i].entries);
  }
};

static uint8_t parse_web_bandmap_band(AsyncWebServerRequest *request) {
  int bandid = 3;
  if (request->hasParam("band")) {
    bandid = request->getParam("band")->value().toInt();
  }
  if (bandid < 1 || bandid >= N_BAND) bandid = 3;
  return static_cast<uint8_t>(bandid);
}

static WebBandmapApiState *make_web_bandmap_api_state(uint8_t bandid) {
  if (!ensure_web_bandmap_snapshots()) return nullptr;
  WebBandmapApiState *state = new (std::nothrow) WebBandmapApiState;
  if (!state) return nullptr;

  if (!web_bandmap_snapshot_ready ||
      xSemaphoreTake(web_bandmap_snapshot_mutex, portMAX_DELAY) != pdTRUE) {
    delete state;
    return nullptr;
  }
  const uint8_t active = web_bandmap_active_snapshot;
  WebBandmapSnapshot *snapshot = web_bandmap_snapshots[active];
  state->generation = snapshot->band_generation[bandid - 1];
  const uint16_t count = std::min<uint16_t>(
    snapshot->count[bandid - 1], WEB_BANDMAP_MAX_DISPLAY_ENTRIES);
  state->band[0].bandid = bandid;
  state->band[0].count = count;
  if (count) {
    state->band[0].entries = static_cast<WebBandmapEntry *>(
      heap_caps_malloc(sizeof(WebBandmapEntry) * count,
                       web_bandmap_has_psram
                         ? (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                         : MALLOC_CAP_8BIT));
    if (!state->band[0].entries) {
      xSemaphoreGive(web_bandmap_snapshot_mutex);
      delete state;
      return nullptr;
    }
    memcpy(state->band[0].entries,
           web_bandmap_entry_at(snapshot, bandid - 1, 0),
           sizeof(WebBandmapEntry) * count);
  }
  xSemaphoreGive(web_bandmap_snapshot_mutex);
  state->band_count = 1;
  return state;
}

static void web_bandmap_json_safe_copy(char *dest, size_t dest_size,
                                       const char *source) {
  if (!dest || dest_size == 0) return;
  size_t out = 0;
  if (!source) source = "";
  while (*source && out + 1 < dest_size) {
    const unsigned char c = static_cast<unsigned char>(*source++);
    // Callsigns and band labels should be printable ASCII.  Replace JSON
    // metacharacters/control bytes rather than allowing malformed JSON.
    if (c < 0x20 || c == '"' || c == '\\') dest[out++] = '?';
    else dest[out++] = static_cast<char>(c);
  }
  dest[out] = '\0';
}

// Stream large static PROGMEM bodies in bounded chunks on every hardware
// revision.  This avoids AsyncWebServer staging a multi-kilobyte response in
// internal RAM before TCP can drain it.  Keep the chunk deliberately small so
// HW1 and HW3 exercise the same low-peak-memory path.
static void send_progmem_stream(AsyncWebServerRequest *request,
                                const char *content_type,
                                const char *body,
                                size_t body_len,
                                const char *trace_path = nullptr) {
  if (!web_lowmem_admit_heavy(request, trace_path ? trace_path : "/stream")) return;
  struct ProgmemStreamState {
    const char *body = nullptr;
    size_t length = 0;
    uint32_t trace_id = 0;
    const char *trace_path = nullptr;
    bool eof_logged = false;
  };
  std::shared_ptr<ProgmemStreamState> state = std::make_shared<ProgmemStreamState>();
  if (!state) {
    request->send(503, "text/plain", "Not enough memory for streamed page");
    return;
  }
  state->body = body;
  state->length = body_len;
  state->trace_path = trace_path;
  if (trace_path) state->trace_id = web_trace_begin(trace_path);

  AsyncWebServerResponse *response = request->beginChunkedResponse(
    content_type,
    [state](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
      if (index >= state->length) {
        if (state->trace_id && !state->eof_logged) {
          state->eof_logged = true;
          web_trace_touch(state->trace_id, state->trace_path, "EOF", state->length);
        }
        return 0;
      }
      const size_t remain = state->length - index;
      size_t chunk_limit = web_stream_chunk_limit(maxLen);
#if JK1DVPLOG_HWVER == 1
      // HW1 has very little contiguous internal RAM once Wi-Fi/AsyncTCP are
      // active.  Keep static PROGMEM page producer chunks small so / and /sat
      // do not transiently consume most of the largest free heap block.
      chunk_limit = std::min(chunk_limit, static_cast<size_t>(1024));
#endif
      const size_t ncopy = std::min(remain, chunk_limit);
      memcpy_P(buffer, state->body + index, ncopy);
      return ncopy;
    });
  response->addHeader("Cache-Control", "no-store");
  request->send(response);
  if (state->trace_id) web_trace_touch(state->trace_id, trace_path, "QUEUED");
}

template <size_t N>
static void send_progmem_stream(AsyncWebServerRequest *request,
                                const char *content_type,
                                const char (&body)[N],
                                const char *trace_path = nullptr) {
  send_progmem_stream(request, content_type, body, N ? N - 1 : 0, trace_path);
}


// Stream a large HTML template without first materialising it as a String.
// The two replacement values are deliberately copied into fixed-size storage;
// the response callback can therefore render directly from flash + small RAM.
static void send_progmem_template2_stream(AsyncWebServerRequest *request,
                                          const char *body,
                                          const char *token1, const char *value1,
                                          const char *token2, const char *value2) {
  if (!web_lowmem_admit_heavy(request, "/template")) return;
  struct Template2State {
    const char *seg[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    size_t len[5] = {0, 0, 0, 0, 0};
    char value1[96] = {0};
    char value2[96] = {0};
    size_t total = 0;
  };
  std::shared_ptr<Template2State> state = std::make_shared<Template2State>();
  if (!state) {
    request->send(503, "text/plain", "Not enough memory for streamed template");
    return;
  }
  strlcpy(state->value1, value1 ? value1 : "", sizeof(state->value1));
  strlcpy(state->value2, value2 ? value2 : "", sizeof(state->value2));
  const char *p1 = strstr(body, token1);
  const char *p2 = strstr(body, token2);
  if (!p1 || !p2 || p1 == p2) {
    request->send(500, "text/plain", "HTML template token missing");
    return;
  }

  // Render tokens in their actual HTML order.  Callers need not know which
  // placeholder appears first in the template.
  const char *first_p = p1;
  const char *first_token = token1;
  const char *first_value = state->value1;
  const char *second_p = p2;
  const char *second_token = token2;
  const char *second_value = state->value2;
  if (p2 < p1) {
    first_p = p2; first_token = token2; first_value = state->value2;
    second_p = p1; second_token = token1; second_value = state->value1;
  }
  const char *after_first = first_p + strlen(first_token);
  const char *after_second = second_p + strlen(second_token);
  state->seg[0] = body;          state->len[0] = (size_t)(first_p - body);
  state->seg[1] = first_value;   state->len[1] = strlen(first_value);
  state->seg[2] = after_first;   state->len[2] = (size_t)(second_p - after_first);
  state->seg[3] = second_value;  state->len[3] = strlen(second_value);
  state->seg[4] = after_second;  state->len[4] = strlen(state->seg[4]);
  for (int i = 0; i < 5; ++i) state->total += state->len[i];
  AsyncWebServerResponse *response = request->beginChunkedResponse(
    "text/html; charset=utf-8",
    [state](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
      if (index >= state->total) return 0;
      size_t want = web_stream_chunk_limit(maxLen);
      size_t out = 0, base = 0;
      for (int i = 0; i < 5 && out < want; ++i) {
        const size_t end = base + state->len[i];
        if (index + out < end) {
          const size_t off = (index + out > base) ? (index + out - base) : 0;
          const size_t n = std::min(want - out, state->len[i] - off);
          memcpy(buffer + out, state->seg[i] + off, n);
          out += n;
        }
        base = end;
      }
      return out;
    });
  response->addHeader("Cache-Control", "no-store");
  request->send(response);
}

static void add_bandmap_api_headers(AsyncWebServerResponse *response) {
  if (!response) return;
  response->addHeader("Cache-Control", "no-store");
  response->addHeader("Access-Control-Allow-Origin", "*");
}

static void send_bandmap_api_text(AsyncWebServerRequest *request, int code,
                                  const char *content_type,
                                  const String &body) {
  AsyncWebServerResponse *response =
    request->beginResponse(code, content_type, body);
  add_bandmap_api_headers(response);
  request->send(response);
}

static void send_web_band_list_json(AsyncWebServerRequest *request) {
  char json[768];
  size_t pos = 0;
  bool ok = json_appendf_checked(json, sizeof(json), pos, "{\"bands\":[");
  for (int bandid = 1; ok && bandid < N_BAND; ++bandid) {
    char label[24];
    snprintf(label, sizeof(label), "%s", bandid_str[bandid - 1]);
    size_t n = strlen(label);
    while (n && isspace((unsigned char)label[n - 1])) label[--n] = '\0';
    ok = json_appendf_checked(json, sizeof(json), pos,
                              "%s{\"id\":%d,\"label\":\"%s\"}",
                              bandid > 1 ? "," : "", bandid, label);
  }
  if (ok) ok = json_appendf_checked(json, sizeof(json), pos, "]}");
  if (!ok) { request->send(507, "text/plain", "Band list JSON too large"); return; }
  AsyncWebServerResponse *response = request->beginResponse(200, "application/json", json);
  add_bandmap_api_headers(response);
  request->send(response);
}

static void setup_web_bandmap_handlers() {
  web_server.on("/bandmap", HTTP_GET, [](AsyncWebServerRequest *request) {
    send_progmem_stream(request, "text/html; charset=utf-8",
                        web_bandmap_page, "/bandmap");
  });

  web_server.on("/api/bandmap/bands", HTTP_GET, [](AsyncWebServerRequest *request) {
    send_web_band_list_json(request);
  });

  // Even Hub applications use the same compact band list.
  web_server.on("/api/g2/bands", HTTP_GET, [](AsyncWebServerRequest *request) {
    send_web_band_list_json(request);
  });

  web_server.on("/api/bandmap/version", HTTP_GET, [](AsyncWebServerRequest *request) {
    const bool ready = web_bandmap_snapshot_ready;
    char json[768];
    size_t used = snprintf(json, sizeof(json),
                           "{\"ready\":%s,\"bands\":{",
                           ready ? "true" : "false");
    if (ready &&
        xSemaphoreTake(web_bandmap_snapshot_mutex, portMAX_DELAY) == pdTRUE) {
      const WebBandmapSnapshot *snapshot =
        web_bandmap_snapshots[web_bandmap_active_snapshot];
      for (int band_index = 0; band_index < WEB_BANDMAP_BANDS; ++band_index) {
        used += snprintf(json + used, sizeof(json) - used,
                         "%s\"%d\":%lu",
                         band_index ? "," : "", band_index + 1,
                         static_cast<unsigned long>(
                           snapshot->band_generation[band_index]));
      }
      xSemaphoreGive(web_bandmap_snapshot_mutex);
    }
    snprintf(json + used, sizeof(json) - used, "}}");
    send_bandmap_api_text(request, 200, "application/json", String(json));
  });

  web_server.on("/api/bandmap/data", HTTP_GET, [](AsyncWebServerRequest *request) {
    const uint8_t bandid = parse_web_bandmap_band(request);
    WebBandmapApiState *state = make_web_bandmap_api_state(bandid);
    if (!state) {
      request->send(503, "text/plain", "bandmap snapshot unavailable");
      return;
    }

    uint32_t scratch_lease = 0;
    if (!web_shared_scratch_acquire(request, "/api/bandmap/data", &scratch_lease)) { delete state; return; }
    auto json = std::make_shared<FixedJsonState>();
    if (!json) { delete state; web_shared_scratch_release(scratch_lease); request->send(503, "text/plain", "Not enough memory"); return; }
    json->owns_scratch = true;
    json->scratch_lease = scratch_lease;
    size_t &pos = json->len;
    char label[24];
    snprintf(label, sizeof(label), "%s", bandid_str[state->band[0].bandid - 1]);
    size_t label_len = strlen(label);
    while (label_len && isspace((unsigned char)label[label_len - 1])) label[--label_len] = '\0';
    char safe_label[32];
    web_bandmap_json_safe_copy(safe_label, sizeof(safe_label), label);
    bool ok = json_appendf_checked(json->data, WEB_SHARED_SCRATCH_SIZE, pos,
        "{\"bandGeneration\":%lu,\"bands\":[{\"id\":%d,\"label\":\"%s\",\"spots\":[",
        (unsigned long)state->generation, state->band[0].bandid, safe_label);
    const int now = my_rtc.unixtime();
    for (uint16_t i=0; ok && i<state->band[0].count; ++i) {
      const WebBandmapEntry &entry=state->band[0].entries[i];
      const int age=max(0,(now-entry.time)/60);
      const unsigned long hz=(unsigned long)entry.freq*FREQ_UNIT;
      char freq_text[24], safe_station[sizeof(entry.station)];
      snprintf(freq_text,sizeof(freq_text),"%lu.%01lu",hz/1000UL,(hz%1000UL)/100UL);
      web_bandmap_json_safe_copy(safe_station,sizeof(safe_station),entry.station);
      ok=json_appendf_checked(json->data,WEB_SHARED_SCRATCH_SIZE,pos,
          "%s{\"freq\":%lu,\"freqText\":\"%s\",\"call\":\"%s\",\"mode\":%d,\"time\":%ld,\"age\":%d,\"multi\":%s}",
          i?",":"",(unsigned long)entry.freq,freq_text,safe_station,entry.mode,(long)entry.time,age,
          (entry.flag&BANDMAP_ENTRY_FLAG_NEWMULTI)?"true":"false");
    }
    if(ok) ok=json_appendf_checked(json->data,WEB_SHARED_SCRATCH_SIZE,pos,"]}]}");
    delete state;
    if(!ok){ request->send(507,"text/plain","Bandmap JSON exceeds shared Web buffer"); return; }
    send_fixed_json_state(request,json);
  });

  // /api/g2/bandmap is a lightweight alias intended for Even Hub clients.
  web_server.on("/api/g2/bandmap", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->redirect("/api/bandmap/data?band=" +
                      String(parse_web_bandmap_band(request)));
  });

  web_server.on("/api/bandmap/select", HTTP_POST,
    [](AsyncWebServerRequest *request) {
      const char *required[] = {"band", "freq", "mode", "time", "call"};
      for (const char *name : required) {
        if (!request->hasParam(name, true)) {
          request->send(400, "text/plain", "missing parameter");
          return;
        }
      }

      WebBandmapCommand command{};
      command.type = WEB_BANDMAP_COMMAND_SELECT;
      command.bandid = request->getParam("band", true)->value().toInt();
      command.freq = request->getParam("freq", true)->value().toInt();
      command.mode = request->getParam("mode", true)->value().toInt();
      command.time = request->getParam("time", true)->value().toInt();
      strlcpy(command.station,
              request->getParam("call", true)->value().c_str(),
              sizeof(command.station));

      if (command.bandid < 1 || command.bandid >= N_BAND ||
          command.station[0] == '\0'  || command.mode >= NMODEID) {
        request->send(400, "text/plain", "invalid spot");
        return;
      }
      if (!enqueue_web_bandmap_command(command)) {
        request->send(503, "text/plain", "bandmap command queue full");
        return;
      }
      send_bandmap_api_text(request, 202, "text/plain",
                            String("spot selection queued"));
    });

  // G2 uses the same no-confirmation selection queue as the web bandmap.
  web_server.on("/api/g2/select", HTTP_POST,
    [](AsyncWebServerRequest *request) {
      const char *required[] = {"band", "freq", "mode", "time", "call"};
      for (const char *name : required) {
        if (!request->hasParam(name, true)) {
          send_bandmap_api_text(request, 400, "text/plain",
                                String("missing parameter"));
          return;
        }
      }

      WebBandmapCommand command{};
      command.type = WEB_BANDMAP_COMMAND_SELECT;
      command.bandid = request->getParam("band", true)->value().toInt();
      command.freq = request->getParam("freq", true)->value().toInt();
      command.mode = request->getParam("mode", true)->value().toInt();
      command.time = request->getParam("time", true)->value().toInt();
      String call = request->getParam("call", true)->value();
      call.trim();
      call.toUpperCase();
      strlcpy(command.station, call.c_str(), sizeof(command.station));

      if (command.bandid < 1 || command.bandid >= N_BAND ||
          !valid_web_bandmap_callsign(command.station) ||
          command.mode >= NMODEID) {
        send_bandmap_api_text(request, 400, "text/plain",
                              String("invalid spot"));
        return;
      }
      if (!enqueue_web_bandmap_command(command)) {
        send_bandmap_api_text(request, 503, "text/plain",
                              String("bandmap command queue full"));
        return;
      }
      send_bandmap_api_text(request, 202, "text/plain",
                            String("spot selection queued"));
    });

  auto enqueue_edit_command = [](AsyncWebServerRequest *request,
                                 WebBandmapCommandType type) {
    const char *required[] = {"band", "freq", "mode", "time", "call"};
    for (const char *name : required) {
      if (!request->hasParam(name, true)) {
        request->send(400, "text/plain", "missing parameter");
        return;
      }
    }

    WebBandmapCommand command{};
    command.type = type;
    command.bandid = request->getParam("band", true)->value().toInt();
    command.freq = request->getParam("freq", true)->value().toInt();
    command.mode = request->getParam("mode", true)->value().toInt();
    command.time = request->getParam("time", true)->value().toInt();
    String old_call = request->getParam("call", true)->value();
    old_call.trim(); old_call.toUpperCase();
    strlcpy(command.station, old_call.c_str(), sizeof(command.station));

    if (type == WEB_BANDMAP_COMMAND_CORRECT) {
      if (!request->hasParam("newcall", true)) {
        request->send(400, "text/plain", "missing newcall");
        return;
      }
      String new_call = request->getParam("newcall", true)->value();
      new_call.trim(); new_call.toUpperCase();
      strlcpy(command.new_station, new_call.c_str(),
              sizeof(command.new_station));
      if (!valid_web_bandmap_callsign(command.new_station)) {
        request->send(400, "text/plain", "invalid callsign");
        return;
      }
    }

    if (command.bandid < 1 || command.bandid >= N_BAND ||
        command.station[0] == '\0' || command.mode >= NMODEID) {
      request->send(400, "text/plain", "invalid spot");
      return;
    }
    if (!enqueue_web_bandmap_command(command)) {
      request->send(503, "text/plain", "bandmap command queue full");
      return;
    }
    request->send(202, "text/plain",
                  type == WEB_BANDMAP_COMMAND_DELETE
                    ? "spot deletion queued"
                    : "callsign correction queued");
  };

  web_server.on("/api/bandmap/delete", HTTP_POST,
    [enqueue_edit_command](AsyncWebServerRequest *request) {
      enqueue_edit_command(request, WEB_BANDMAP_COMMAND_DELETE);
    });
  web_server.on("/api/bandmap/correct", HTTP_POST,
    [enqueue_edit_command](AsyncWebServerRequest *request) {
      enqueue_edit_command(request, WEB_BANDMAP_COMMAND_CORRECT);
    });
}
}

void process_web_bandmap() {
  if (f_low_memory_mode) return;

  // User commands are handled first.  Snapshot rebuilding then advances only
  // within its per-loop time/entry budget.
  time_measure_start_name(PROF_WEB_BAND_CMD, "web_cmd");
  process_web_bandmap_command_queue();
  time_measure_stop(PROF_WEB_BAND_CMD);

  time_measure_start_name(PROF_WEB_BAND_SNAPSHOT, "web_snap");
  process_web_bandmap_snapshot_job();
  time_measure_stop(PROF_WEB_BAND_SNAPSHOT);

  const uint32_t now = millis();
  if (web_bandmap_job.state == WEB_BANDMAP_JOB_IDLE &&
      (int32_t)(now - web_bandmap_next_refresh_ms) >= 0) {
    time_measure_start_name(PROF_WEB_BAND_START, "web_start");
    if (start_web_bandmap_snapshot_job())
      web_bandmap_next_refresh_ms = now + WEB_BANDMAP_REFRESH_MS;
    else
      web_bandmap_next_refresh_ms = now + 1000U;
    time_measure_stop(PROF_WEB_BAND_START);
  }
}


static bool web_sat_calc_point(int idx, const DateTime &jst_time,
                               double *az, double *el, double *rr) {
  if (idx < 0 || idx >= N_SATELLITES || sat_info[idx].YEAR == 0) return false;
  Plan13 calc;
  calc.setElements(
    sat_info[idx].YEAR, sat_info[idx].EPOCH, sat_info[idx].INCLINATION,
    sat_info[idx].RAAN, sat_info[idx].ECCENTRICITY * ONEPPTM,
    sat_info[idx].ARGUMENT_PEDIGREE, sat_info[idx].MEAN_ANOMALY,
    sat_info[idx].MEAN_MOTION, sat_info[idx].TIME_MOTION_D,
    sat_info[idx].EPOCH_ORBIT, 180);
  calc.setLocation(mh2lon(plogw->grid_locator_set),
                   mh2lat(plogw->grid_locator_set), 50);
  const uint32_t jst_epoch = jst_time.unixtime();
  const uint32_t utc_epoch = jst_epoch >= 9UL * 3600UL
                               ? jst_epoch - 9UL * 3600UL : 0;
  DateTime utc_time(utc_epoch);
  calc.setTime(utc_time.year(), utc_time.month(), utc_time.day(),
               utc_time.hour(), utc_time.minute(), utc_time.second());
  calc.initSat();
  calc.satvec();
  calc.rangevec();
  if (az) *az = calc.AZ;
  if (el) *el = calc.EL;
  if (rr) *rr = calc.RR;
  return true;
}

static void web_sat_format_datetime(const DateTime &t, char *buf, size_t n) {
  snprintf(buf, n, "%04d-%02d-%02d %02d:%02d:%02d",
           t.year(), t.month(), t.day(), t.hour(), t.minute(), t.second());
}

static bool valid_web_grid(const String &grid) {
  if (!(grid.length() == 4 || grid.length() == 6)) return false;
  if (grid[0] < 'A' || grid[0] > 'R' || grid[1] < 'A' || grid[1] > 'R' ||
      !isdigit((unsigned char)grid[2]) || !isdigit((unsigned char)grid[3]))
    return false;
  return grid.length() == 4 ||
         (grid[4] >= 'A' && grid[4] <= 'X' &&
          grid[5] >= 'A' && grid[5] <= 'X');
}

static void apply_web_location(double latitude, double longitude,
                               const char *grid) {
  strlcpy(plogw->grid_locator + 2, grid, LEN_GL + 1);
  strlcpy(plogw->grid_locator_set, grid, LEN_GL + 1);
  plogw->lat = latitude;
  plogw->lon = longitude;
  plogw->latitude = latitude;
  plogw->longitude = longitude;
  p13.setLocation(longitude, latitude, 50);
  save_settings("");
  if (plogw->sat) {
    set_sat_info_calc();
    set_sat_freq_calc();
  }
}

static void send_web_location_json(AsyncWebServerRequest *request) {
  char payload[160];
  snprintf(payload, sizeof(payload),
           "{\"grid\":\"%s\",\"lat\":%.6f,\"lon\":%.6f}",
           plogw->grid_locator_set, plogw->latitude, plogw->longitude);
  request->send(200, "application/json", payload);
}

void init_webserver() {
  web_heap_point("before web handlers");
  ble_setup_web(web_server);

  web_server.on("/api/storage", HTTP_GET, [](AsyncWebServerRequest *request) {
    const uint32_t trace_id = web_trace_begin("/api/storage");
    char free_text[24], used_text[24], total_text[24], payload[128];
    humanReadableSizeToBuffer(SD.totalBytes() - SD.usedBytes(), free_text, sizeof(free_text));
    humanReadableSizeToBuffer(SD.usedBytes(), used_text, sizeof(used_text));
    humanReadableSizeToBuffer(SD.totalBytes(), total_text, sizeof(total_text));
    snprintf(payload, sizeof(payload),
             "{\"free\":\"%s\",\"used\":\"%s\",\"total\":\"%s\"}",
             free_text, used_text, total_text);
    AsyncWebServerResponse *response = request->beginResponse(200, "application/json", payload);
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
    web_trace_touch(trace_id, "/api/storage", "QUEUED");
  });

  web_server.on("/api/filelist/prepare", HTTP_GET, [](AsyncWebServerRequest *request) {
    const uint32_t generation = web_filelist_request_generation();
    char json[80];
    snprintf(json, sizeof(json), "{\"generation\":%lu}", (unsigned long)generation);
    request->send(200, "application/json", json);
  });

  web_server.on("/api/filelist/status", HTTP_GET, [](AsyncWebServerRequest *request) {
    const bool ready = web_filelist_job.phase == WEB_FILELIST_READY;
    const bool failed = web_filelist_job.phase == WEB_FILELIST_FAILED;
    const bool active = !ready && !failed && web_filelist_job.phase != WEB_FILELIST_IDLE;
    char json[160];
    snprintf(json, sizeof(json),
             "{\"generation\":%lu,\"active\":%s,\"ready\":%s,\"failed\":%s,\"entries\":%lu,\"bytes\":%lu}",
             (unsigned long)web_filelist_job.generation,
             active ? "true" : "false", ready ? "true" : "false", failed ? "true" : "false",
             (unsigned long)web_filelist_job.entries, (unsigned long)web_filelist_job.bytes);
    request->send(200, "application/json", json);
  });

  web_server.on("/api/filelist/download", HTTP_GET, [](AsyncWebServerRequest *request) {
    handle_web_filelist_download(request);
  });

  // Compatibility: direct /filelist starts a refresh and returns its generation.
  // The home page uses the explicit /api/filelist/* sequence above.
  web_server.on("/filelist", HTTP_GET, [](AsyncWebServerRequest *request) {
    const uint32_t generation = web_filelist_request_generation();
    char text[96];
    snprintf(text, sizeof(text), "File list preparation started (generation %lu).", (unsigned long)generation);
    request->send(202, "text/plain", text);
  });

  web_server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
    webLog.println("Client:/");
    send_progmem_stream(request, "text/html; charset=utf-8", index_html, "/");
  });


  web_server.on("/sat", HTTP_GET, [](AsyncWebServerRequest *request) {
    send_progmem_stream(request, "text/html; charset=utf-8", sat_page_html, "/sat");
  });

  web_server.on("/location", HTTP_GET, [](AsyncWebServerRequest *request) {
    send_progmem_stream(request, "text/html; charset=utf-8", location_page_html, "/location");
  });

  web_server.on("/api/location", HTTP_GET,
                [](AsyncWebServerRequest *request) {
    send_web_location_json(request);
  });

  web_server.on("/api/location", HTTP_POST,
                [](AsyncWebServerRequest *request) {
    if (request->hasParam("lat") && request->hasParam("lon")) {
      const String lat_text = request->getParam("lat")->value();
      const String lon_text = request->getParam("lon")->value();
      char *lat_end = nullptr;
      char *lon_end = nullptr;
      const double latitude = strtod(lat_text.c_str(), &lat_end);
      const double longitude = strtod(lon_text.c_str(), &lon_end);
      if (lat_end == lat_text.c_str() || *lat_end != '\0' ||
          lon_end == lon_text.c_str() || *lon_end != '\0' ||
          !isfinite(latitude) || !isfinite(longitude) ||
          latitude < -90.0 || latitude > 90.0 ||
          longitude < -180.0 || longitude > 180.0) {
        request->send(400, "text/plain", "Invalid latitude or longitude");
        return;
      }
      char grid[LEN_GL + 1];
      strlcpy(grid, get_mh(latitude, longitude, 6), sizeof(grid));
      apply_web_location(latitude, longitude, grid);
      send_web_location_json(request);
      return;
    }

    if (request->hasParam("grid")) {
      String grid = request->getParam("grid")->value();
      grid.trim();
      grid.toUpperCase();
      if (!valid_web_grid(grid)) {
        request->send(400, "text/plain",
                      "Grid must be a valid 4 or 6 character locator");
        return;
      }
      // maidenhead.h predates const-correct interfaces and requires char *.
      // Keep String's const buffer untouched and parse a writable copy.
      char grid_buf[LEN_GL + 1];
      strlcpy(grid_buf, grid.c_str(), sizeof(grid_buf));
      apply_web_location(mh2lat(grid_buf), mh2lon(grid_buf), grid_buf);
      send_web_location_json(request);
      return;
    }
    request->send(400, "text/plain", "Missing lat/lon or grid");
  });

  web_server.on("/api/sat/status", HTTP_GET, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/status");
    const int idx = plogw->sat_idx_selected;
    const char *name = (idx >= 0 && idx < N_SATELLITES) ? sat_info[idx].name : "";
    char payload[768];
    const char *tracking_name = plogw->sat_freq_tracking_mode == SAT_RX_FIX ? "RX FIX" :
                                plogw->sat_freq_tracking_mode == SAT_TX_FIX ? "TX FIX" :
                                plogw->sat_freq_tracking_mode == SAT_SAT_FIX ? "SAT FIX" : "NO TRACK";
    char vfo_name[80];
    sat_vfo_mode_label(vfo_name, sizeof(vfo_name));
    const int offset_hz = (idx >= 0 && idx < N_SATELLITES) ? sat_info[idx].offset_freq : 0;
    DateTime utc_time((uint32_t)(my_rtc.unixtime() - 9UL * 3600UL));
    char jst[80], utc[80];
    snprintf(jst,sizeof(jst),"%04d-%02d-%02d %02d:%02d:%02d",my_rtc.year(),my_rtc.month(),my_rtc.day(),my_rtc.hour(),my_rtc.minute(),my_rtc.second());
    snprintf(utc,sizeof(utc),"%04d-%02d-%02d %02d:%02d:%02d",utc_time.year(),utc_time.month(),utc_time.day(),utc_time.hour(),utc_time.minute(),utc_time.second());
    snprintf(payload, sizeof(payload),
             "{\"index\":%d,\"name\":\"%s\",\"enabled\":%s,"
             "\"az\":%.3f,\"el\":%.3f,\"rr\":%.5f,"
             "\"tracking_mode\":%d,\"tracking_name\":\"%s\","
             "\"vfo_mode\":%d,\"vfo_name\":\"%s\","
             "\"up_hz\":%d,\"down_hz\":%d,\"sat_up_hz\":%d,\"sat_down_hz\":%d,\"offset_hz\":%d,"
             "\"grid\":\"%s\",\"lat\":%.6f,\"lon\":%.6f,\"jst\":\"%s\",\"utc\":\"%s\"}",
             idx, name, plogw->sat ? "true" : "false",
             p13.AZ, p13.EL, p13.RR,
             plogw->sat_freq_tracking_mode, tracking_name, plogw->sat_vfo_mode, vfo_name,
             plogw->up_f, plogw->dn_f, plogw->satup_f, plogw->satdn_f, offset_hz,
             plogw->grid_locator_set, plogw->latitude, plogw->longitude, jst, utc);
    request->send(200, "application/json", payload);
    sat_web_diag("QUEUED", "/api/sat/status");
  });

  web_server.on("/api/sat/db", HTTP_GET, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/db");

    // Do not build the complete satellite database JSON in an
    // AsyncResponseStream.  On HW1 that temporarily duplicated several KB of
    // JSON into internal RAM and, together with AsyncTCP buffers, drove the
    // largest free block down to only a few KB.  Produce one small record at a
    // time instead.
    struct SatDbStreamState {
      int next_index = 0;
      bool first = true;
      bool prefix_sent = false;
      bool suffix_sent = false;
      char pending[320] = {0};
      size_t pending_len = 0;
      size_t pending_off = 0;
    };

    std::shared_ptr<SatDbStreamState> state = std::make_shared<SatDbStreamState>();
    if (!state) {
      request->send(503, "text/plain", "Not enough memory for satellite DB stream");
      return;
    }
    sat_web_diag("STREAM", "/api/sat/db");

    AsyncWebServerResponse *response = request->beginChunkedResponse(
      "application/json",
      [state](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
        (void)index;
        if (!buffer || maxLen == 0) return 0;

        size_t limit = web_stream_chunk_limit(maxLen);
#if JK1DVPLOG_HWVER == 1
        limit = std::min(limit, static_cast<size_t>(1024));
#endif
        size_t out = 0;

        while (out < limit) {
          if (state->pending_off < state->pending_len) {
            const size_t avail = state->pending_len - state->pending_off;
            const size_t n = std::min(avail, limit - out);
            memcpy(buffer + out, state->pending + state->pending_off, n);
            state->pending_off += n;
            out += n;
            if (out >= limit) break;
            continue;
          }

          state->pending_len = 0;
          state->pending_off = 0;

          if (!state->prefix_sent) {
            static const char prefix[] = "{\"satellites\":[";
            memcpy(state->pending, prefix, sizeof(prefix) - 1);
            state->pending_len = sizeof(prefix) - 1;
            state->prefix_sent = true;
            continue;
          }

          int i = state->next_index;
          while (i < N_SATELLITES && sat_info[i].name[0] == '\0') ++i;
          if (i < N_SATELLITES) {
            state->next_index = i + 1;
            const int n = snprintf(
              state->pending, sizeof(state->pending),
              "%s{\"index\":%d,\"name\":\"%s\",\"up0\":%d,\"up1\":%d,\"upmode\":\"%s\","
              "\"dn0\":%d,\"dn1\":%d,\"dnmode\":\"%s\",\"beacon\":%d,\"offset\":%d,\"tle\":%s}",
              state->first ? "" : ",",
              i, sat_info[i].name, sat_info[i].up_f0, sat_info[i].up_f1, sat_info[i].up_mode,
              sat_info[i].dn_f0, sat_info[i].dn_f1, sat_info[i].dn_mode,
              sat_info[i].bc_f0, sat_info[i].offset_freq,
              sat_info[i].YEAR ? "true" : "false");
            state->first = false;
            if (n < 0 || static_cast<size_t>(n) >= sizeof(state->pending)) {
              // The fixed buffer is intentionally larger than the maximum
              // sat_info record.  Abort rather than emitting malformed JSON if
              // that assumption ever changes.
              return 0;
            }
            state->pending_len = static_cast<size_t>(n);
            continue;
          }

          if (!state->suffix_sent) {
            state->pending[0] = ']';
            state->pending[1] = '}';
            state->pending_len = 2;
            state->suffix_sent = true;
            continue;
          }

          break;
        }

        return out;
      });
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
    sat_web_diag("QUEUED", "/api/sat/db");
  });

  web_server.on("/api/sat/db/save", HTTP_POST, [](AsyncWebServerRequest *request) {
    const char *required[] = {"index","name","up0","up1","upmode","dn0","dn1","dnmode","beacon","offset"};
    for (const char *p : required) {
      if (!request->hasParam(p)) { request->send(400, "text/plain", String("Missing ") + p); return; }
    }

    int idx = request->getParam("index")->value().toInt();
    String name = request->getParam("name")->value();
    String upmode = request->getParam("upmode")->value();
    String dnmode = request->getParam("dnmode")->value();
    name.trim(); upmode.trim(); dnmode.trim();
    name.toUpperCase(); upmode.toUpperCase(); dnmode.toUpperCase();

    if (name.length() < 1 || name.length() >= sizeof(sat_info[0].name) ||
        upmode.length() >= sizeof(sat_info[0].up_mode) ||
        dnmode.length() >= sizeof(sat_info[0].dn_mode)) {
      request->send(400, "text/plain", "Name or mode is too long"); return;
    }
    for (size_t n=0; n<name.length(); ++n) {
      const char c=name[n];
      if (!(isalnum((unsigned char)c) || c==' ' || c=='-' || c=='_' || c=='/' ||
            c=='(' || c==')' || c=='.' || c=='+')) {
        request->send(400, "text/plain", "Invalid character in name"); return;
      }
    }

    const double up0m = request->getParam("up0")->value().toDouble();
    const double up1m = request->getParam("up1")->value().toDouble();
    const double dn0m = request->getParam("dn0")->value().toDouble();
    const double dn1m = request->getParam("dn1")->value().toDouble();
    const double bcm  = request->getParam("beacon")->value().toDouble();
    if (up0m < 0 || up1m < 0 || dn0m < 0 || dn1m < 0 || bcm < 0 ||
        up0m > 2147.0 || up1m > 2147.0 || dn0m > 2147.0 || dn1m > 2147.0 || bcm > 2147.0) {
      request->send(400, "text/plain", "Frequency out of range"); return;
    }

    if (idx < 0) {
      for (idx = 0; idx < N_SATELLITES; ++idx) if (sat_info[idx].name[0] == '\0') break;
      if (idx >= N_SATELLITES) { request->send(409, "text/plain", "Satellite database is full"); return; }
    } else if (idx >= N_SATELLITES || sat_info[idx].name[0] == '\0') {
      request->send(400, "text/plain", "Invalid index"); return;
    }

    for (int i=0;i<N_SATELLITES;++i) {
      if (i != idx && sat_info[i].name[0] && name.equalsIgnoreCase(sat_info[i].name)) {
        request->send(409, "text/plain", "Satellite name already exists"); return;
      }
    }

    const bool name_changed = strcmp(sat_info[idx].name, name.c_str()) != 0;
    strlcpy(sat_info[idx].name, name.c_str(), sizeof(sat_info[idx].name));
    sat_info[idx].up_f0 = (int)(up0m * 1000000.0 + 0.5);
    sat_info[idx].up_f1 = (int)(up1m * 1000000.0 + 0.5);
    sat_info[idx].dn_f0 = (int)(dn0m * 1000000.0 + 0.5);
    sat_info[idx].dn_f1 = (int)(dn1m * 1000000.0 + 0.5);
    sat_info[idx].bc_f0 = (int)(bcm * 1000000.0 + 0.5);
    sat_info[idx].offset_freq = request->getParam("offset")->value().toInt();
    strlcpy(sat_info[idx].up_mode, upmode.c_str(), sizeof(sat_info[idx].up_mode));
    strlcpy(sat_info[idx].dn_mode, dnmode.c_str(), sizeof(sat_info[idx].dn_mode));

    if (name_changed) {
      sat_info[idx].YEAR = 0;
      sat_info[idx].EPOCH = 0;
      sat_info[idx].nextaos = DateTime((uint32_t)0);
      sat_info[idx].nextlos = DateTime((uint32_t)0);
      sat_info[idx].maxel = 0;
    }
    save_satinfo();
    readtlefile();
    start_calc_nextaos();
    request->send(200, "text/plain", sat_info[idx].YEAR ? "Saved; TLE matched" : "Saved; no matching TLE yet");
  });

  web_server.on("/api/sat/db/delete", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("index")) { request->send(400, "text/plain", "Missing index"); return; }
    const int idx = request->getParam("index")->value().toInt();
    if (idx < 0 || idx >= N_SATELLITES || sat_info[idx].name[0] == '\0') {
      request->send(400, "text/plain", "Invalid index"); return;
    }
    if (plogw->sat_idx_selected == idx) {
      plogw->sat = 0;
      plogw->sat_idx_selected = -1;
      plogw->sat_name_set[0] = '\0';
    }
    struct sat_info empty_sat = {};
    sat_info[idx] = empty_sat;
    save_satinfo();
    start_calc_nextaos();
    request->send(200, "text/plain", "Deleted");
  });

  web_server.on("/api/sat/list", HTTP_GET, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/list");
    bool have_valid_sat = false;
    for (int i = 0; i < N_SATELLITES; ++i) {
      if (sat_info[i].name[0] != '\0' && sat_info[i].YEAR != 0) {
        have_valid_sat = true;
        break;
      }
    }
    if (!have_valid_sat) {
      load_satinfo();
      request_sat_tle_parse(1000);
    }

    // Produce the compact satellite list one record at a time.  The previous
    // AsyncResponseStream version accumulated the whole JSON document in heap
    // before AsyncTCP could drain it, which is unnecessarily expensive on HW1.
    struct SatListStreamState {
      int next_index = 0;
      bool first = true;
      bool prefix_sent = false;
      bool suffix_sent = false;
      char pending[160] = {0};
      size_t pending_len = 0;
      size_t pending_off = 0;
    };

    std::shared_ptr<SatListStreamState> state = std::make_shared<SatListStreamState>();
    if (!state) {
      request->send(503, "text/plain", "Not enough memory for satellite list stream");
      return;
    }
    sat_web_diag("STREAM", "/api/sat/list");

    AsyncWebServerResponse *response = request->beginChunkedResponse(
      "application/json",
      [state](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
        (void)index;
        if (!buffer || maxLen == 0) return 0;

        size_t limit = web_stream_chunk_limit(maxLen);
#if JK1DVPLOG_HWVER == 1
        limit = std::min(limit, static_cast<size_t>(1024));
#endif
        size_t out = 0;

        while (out < limit) {
          if (state->pending_off < state->pending_len) {
            const size_t avail = state->pending_len - state->pending_off;
            const size_t n = std::min(avail, limit - out);
            memcpy(buffer + out, state->pending + state->pending_off, n);
            state->pending_off += n;
            out += n;
            if (out >= limit) break;
            continue;
          }

          state->pending_len = 0;
          state->pending_off = 0;

          if (!state->prefix_sent) {
            static const char prefix[] = "{\"satellites\":[";
            memcpy(state->pending, prefix, sizeof(prefix) - 1);
            state->pending_len = sizeof(prefix) - 1;
            state->prefix_sent = true;
            continue;
          }

          int i = state->next_index;
          while (i < N_SATELLITES &&
                 (sat_info[i].name[0] == '\0' || sat_info[i].YEAR == 0)) ++i;
          if (i < N_SATELLITES) {
            state->next_index = i + 1;
            const int n = snprintf(state->pending, sizeof(state->pending),
                                   "%s{\"index\":%d,\"name\":\"%s\",\"selected\":%s}",
                                   state->first ? "" : ",", i, sat_info[i].name,
                                   i == plogw->sat_idx_selected ? "true" : "false");
            state->first = false;
            if (n < 0 || static_cast<size_t>(n) >= sizeof(state->pending)) return 0;
            state->pending_len = static_cast<size_t>(n);
            continue;
          }

          if (!state->suffix_sent) {
            state->pending[0] = ']';
            state->pending[1] = '}';
            state->pending_len = 2;
            state->suffix_sent = true;
            continue;
          }
          break;
        }
        return out;
      });
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
    sat_web_diag("QUEUED", "/api/sat/list");
  });

  web_server.on("/api/sat/select", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("index")) { request->send(400, "text/plain", "Missing index"); return; }
    const int idx = request->getParam("index")->value().toInt();
    if (idx < 0 || idx >= N_SATELLITES || sat_info[idx].name[0] == '\0' || sat_info[idx].YEAR == 0) {
      request->send(400, "text/plain", "Invalid satellite"); return;
    }
    plogw->sat_idx_selected = idx;
    strlcpy(plogw->sat_name + 2, sat_info[idx].name, LEN_SATNAME_WINDOW + 1);
    sat_name_entered();
    set_sat_info_calc();
    set_sat_freq_calc();
    request->send(200, "text/plain", "Satellite selected");
  });

  web_server.on("/api/sat/enable", HTTP_POST, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/enable");
    if (!request->hasParam("enabled")) { request->send(400, "text/plain", "Missing enabled"); return; }
    const bool enabled = request->getParam("enabled")->value().toInt() != 0;
    if (!set_satellite_operation(enabled)) {
      request->send(409, "text/plain", "Select a satellite first");
      return;
    }
    request->send(200, "text/plain",
                  enabled ? "Satellite operation ON" : "Satellite operation OFF");
    sat_web_diag(enabled ? "ON" : "OFF", "/api/sat/enable");
  });

  web_server.on("/api/sat/tracking", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("mode")) { request->send(400, "text/plain", "Missing mode"); return; }
    const int mode = request->getParam("mode")->value().toInt();
    if (mode < SAT_RX_FIX || mode > SAT_NO_TRACK) { request->send(400, "text/plain", "Invalid tracking mode"); return; }
    plogw->sat_freq_tracking_mode = mode; set_sat_freq_calc();
    request->send(200, "text/plain", "Tracking mode changed");
  });

  web_server.on("/api/sat/vfo/auto", HTTP_POST, [](AsyncWebServerRequest *request) {
    char reason[192];
    const int mode = auto_select_sat_vfo_mode(reason, sizeof(reason));
    if (mode >= 0) {
      sat_apply_vfo_mode_to_rig();
      set_sat_freq_calc();
      sat_apply_default_opmode();
      request->send(200, "text/plain", String("Auto VFO: ") + reason);
    } else {
      request->send(409, "text/plain", String("Auto VFO: ") + reason);
    }
  });

  web_server.on("/api/sat/vfo", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("mode")) { request->send(400, "text/plain", "Missing mode"); return; }
    const int mode = request->getParam("mode")->value().toInt();
    if (mode < SAT_VFO_SINGLE_A_TX || mode > SAT_VFO_MULTI_TX_1) { request->send(400, "text/plain", "Invalid VFO mode"); return; }
    plogw->sat_vfo_mode = mode;
    sat_apply_vfo_mode_to_rig();
    set_sat_freq_calc();
    sat_apply_default_opmode();
    request->send(200, "text/plain", "VFO mode changed");
  });

  web_server.on("/api/sat/action", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("name")) { request->send(400, "text/plain", "Missing action"); return; }
    const String name = request->getParam("name")->value();
    if (name == "center") { set_sat_center_frequency(); request->send(200, "text/plain", "Center frequency selected"); }
    else if (name == "beacon") { set_sat_beacon_frequency(); request->send(200, "text/plain", "Beacon frequency selected"); }
    else request->send(400, "text/plain", "Invalid action");
  });

  web_server.on("/api/sat/offset", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("hz")) { request->send(400, "text/plain", "Missing hz"); return; }
    const int hz = request->getParam("hz")->value().toInt();
    if (!(hz == -100 || hz == -10 || hz == 10 || hz == 100)) { request->send(400, "text/plain", "Invalid offset"); return; }
    if (!plogw->sat) { request->send(409, "text/plain", "Satellite operation is OFF"); return; }
    adjust_sat_offset(hz);
    request->send(200, "text/plain", "Offset adjusted");
  });

  web_server.on("/api/sat/location", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("grid")) { request->send(400, "text/plain", "Missing grid"); return; }
    String grid = request->getParam("grid")->value();
    grid.trim(); grid.toUpperCase();
    if (grid.length() < 4 || grid.length() > LEN_GL) { request->send(400, "text/plain", "Grid must be 4-7 characters"); return; }
    for (size_t i=0;i<grid.length();++i) {
      const char c=grid[i];
      if (!isalnum((unsigned char)c)) { request->send(400, "text/plain", "Invalid grid"); return; }
    }
    strlcpy(plogw->grid_locator + 2, grid.c_str(), LEN_GL + 1);
    set_grid_locator_information();
    save_settings("");
    if (plogw->sat) {
      set_sat_info_calc();
      set_sat_freq_calc();
    }
    request->send(200, "text/plain", "Location updated and saved");
  });

  web_server.on("/api/sat/pass", HTTP_GET, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/pass");
    if (!request->hasParam("index")) { request->send(400, "text/plain", "Missing index"); return; }
    const int idx = request->getParam("index")->value().toInt();
    if (idx < 0 || idx >= N_SATELLITES || sat_info[idx].name[0] == '\0' || sat_info[idx].YEAR == 0) {
      request->send(400, "text/plain", "Invalid satellite"); return;
    }
    const DateTime aos = sat_info[idx].nextaos;
    const DateTime los = sat_info[idx].nextlos;
    if (compare_datetime(los, aos) <= 0) {
      request->send(409, "text/plain", "No valid calculated pass"); return;
    }

    const uint32_t aos_epoch = aos.unixtime();
    const uint32_t los_epoch = los.unixtime();
    const uint32_t duration = los_epoch - aos_epoch;
    uint32_t step = duration / 36U;
    if (step < 15U) step = 15U;
    if (step > 60U) step = 60U;

    char aos_text[40], los_text[40], mel_text[40];
    web_sat_format_datetime(aos, aos_text, sizeof(aos_text));
    web_sat_format_datetime(los, los_text, sizeof(los_text));

    AsyncResponseStream *res = request->beginResponseStream("application/json");
    sat_web_diag("STREAM", "/api/sat/pass");
    res->printf("{\"index\":%d,\"name\":\"%s\",\"aos\":\"%s\",\"los\":\"%s\","
                "\"up0\":%d,\"up1\":%d,\"upmode\":\"%s\",\"dn0\":%d,\"dn1\":%d,"
                "\"dnmode\":\"%s\",\"beacon\":%d,\"offset\":%d,\"points\":[",
                idx, sat_info[idx].name, aos_text, los_text,
                sat_info[idx].up_f0, sat_info[idx].up_f1, sat_info[idx].up_mode,
                sat_info[idx].dn_f0, sat_info[idx].dn_f1, sat_info[idx].dn_mode,
                sat_info[idx].bc_f0, sat_info[idx].offset_freq);

    bool first = true;
    double max_el = -90.0, mel_az = 0.0, aos_az = 0.0, los_az = 0.0;
    DateTime mel_time = aos;
    uint32_t last_off = 0;
    for (uint32_t off = 0; off <= duration; off += step) {
      const DateTime t(aos_epoch + off);
      double az = 0, el = 0, rr = 0;
      if (!web_sat_calc_point(idx, t, &az, &el, &rr)) continue;
      if (off == 0) aos_az = az;
      if (el > max_el) { max_el = el; mel_az = az; mel_time = t; }
      if (!first) res->print(',');
      first = false;
      res->printf("{\"t\":%lu,\"az\":%.3f,\"el\":%.3f}", (unsigned long)t.unixtime(), az, el);
      last_off = off;
      if (duration - off < step) break;
    }
    if (last_off != duration) {
      double az = 0, el = 0, rr = 0;
      if (web_sat_calc_point(idx, los, &az, &el, &rr)) {
        if (!first) res->print(',');
        res->printf("{\"t\":%lu,\"az\":%.3f,\"el\":%.3f}", (unsigned long)los.unixtime(), az, el);
        los_az = az;
        if (el > max_el) { max_el = el; mel_az = az; mel_time = los; }
      }
    } else {
      double el = 0, rr = 0;
      web_sat_calc_point(idx, los, &los_az, &el, &rr);
    }
    web_sat_format_datetime(mel_time, mel_text, sizeof(mel_text));
    res->printf("],\"aos_az\":%.3f,\"mel\":\"%s\",\"mel_az\":%.3f,\"mel_el\":%.3f,\"los_az\":%.3f}",
                aos_az, mel_text, mel_az, max_el, los_az);
    request->send(res);
    sat_web_diag("QUEUED", "/api/sat/pass");
  });

  web_server.on("/api/sat/nowpos", HTTP_GET, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/nowpos");
    if (!request->hasParam("index")) { request->send(400, "text/plain", "Missing index"); return; }
    const int idx = request->getParam("index")->value().toInt();
    if (idx < 0 || idx >= N_SATELLITES || sat_info[idx].name[0] == '\0' || sat_info[idx].YEAR == 0) {
      request->send(400, "text/plain", "Invalid satellite"); return;
    }
    double az = 0, el = 0, rr = 0;
    if (!web_sat_calc_point(idx, my_rtc, &az, &el, &rr)) {
      request->send(500, "text/plain", "Position calculation failed"); return;
    }
    char now_text[40];
    web_sat_format_datetime(my_rtc, now_text, sizeof(now_text));
    const bool active = compare_datetime(my_rtc, sat_info[idx].nextaos) >= 0 &&
                        compare_datetime(sat_info[idx].nextlos, my_rtc) >= 0;
    const bool selected = idx == plogw->sat_idx_selected && plogw->sat;
    char payload[320];
    snprintf(payload, sizeof(payload),
             "{\"index\":%d,\"jst\":\"%s\",\"az\":%.3f,\"el\":%.3f,\"rr\":%.5f,"
             "\"active\":%s,\"selected\":%s,\"up_hz\":%d,\"down_hz\":%d}",
             idx, now_text, az, el, rr,
             active ? "true" : "false", selected ? "true" : "false",
             selected ? plogw->up_f : 0, selected ? plogw->dn_f : 0);
    request->send(200, "application/json", payload);
    sat_web_diag("QUEUED", "/api/sat/nowpos");
  });

  web_server.on("/api/sat/aos", HTTP_GET, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/aos");

    // Snapshot only the small amount of ordering/progress metadata needed for
    // this response, then format one pass record at a time.  This avoids the
    // whole-document AsyncResponseStream allocation while keeping AOS
    // calculation itself unchanged.
    struct SatAosStreamState {
      bool calculating = false;
      int completed = 0;
      int total = 0;
      int current_index = -1;
      int state_code = 0;
      char current_name[32] = {0};
      char state_name[20] = {0};
      int aos_idx[N_SATELLITES] = {0};
      int shown_count = 0;
      int next_pass = 0;
      bool prefix_sent = false;
      bool suffix_sent = false;
      char pending[256] = {0};
      size_t pending_len = 0;
      size_t pending_off = 0;
    };

    std::shared_ptr<SatAosStreamState> state = std::make_shared<SatAosStreamState>();
    if (!state) {
      request->send(503, "text/plain", "Not enough memory for AOS stream");
      return;
    }

    state->calculating = plogw->f_nextaos != 0;
    state->current_index = plogw->nextaos_satidx;
    state->state_code = plogw->f_nextaos;
    const char *state_name = plogw->f_nextaos == 1 ? "prepare" :
                             plogw->f_nextaos == 2 ? "AOS search" :
                             plogw->f_nextaos == 3 ? "LOS search" :
                             plogw->f_nextaos == 4 ? "finalize" :
                             plogw->f_nextaos == 5 ? "next satellite" : "idle";
    strlcpy(state->state_name, state_name, sizeof(state->state_name));
    if (state->current_index >= 0 && state->current_index < N_SATELLITES &&
        sat_info[state->current_index].name[0]) {
      strlcpy(state->current_name, sat_info[state->current_index].name,
              sizeof(state->current_name));
    }

    int aos_count = 0;
    for (int i = 0; i < N_SATELLITES; ++i) {
      if (!(sat_info[i].name[0] && sat_info[i].YEAR)) continue;
      state->total++;
      if (!plogw->f_nextaos || i < plogw->nextaos_satidx) state->completed++;
      if (plogw->f_nextaos && i >= plogw->nextaos_satidx) continue;
      if (compare_datetime(sat_info[i].nextlos, my_rtc) <= 0) continue;
      if (compare_datetime(sat_info[i].nextlos, sat_info[i].nextaos) <= 0) continue;
      state->aos_idx[aos_count++] = i;
    }

    for (int a = 1; a < aos_count; ++a) {
      const int key = state->aos_idx[a];
      int b = a - 1;
      while (b >= 0 &&
             compare_datetime(sat_info[state->aos_idx[b]].nextaos,
                              sat_info[key].nextaos) > 0) {
        state->aos_idx[b + 1] = state->aos_idx[b];
        --b;
      }
      state->aos_idx[b + 1] = key;
    }
    const int max_show = 15;
    state->shown_count = aos_count < max_show ? aos_count : max_show;
    sat_web_diag("STREAM", "/api/sat/aos");

    AsyncWebServerResponse *response = request->beginChunkedResponse(
      "application/json",
      [state](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
        (void)index;
        if (!buffer || maxLen == 0) return 0;

        size_t limit = web_stream_chunk_limit(maxLen);
#if JK1DVPLOG_HWVER == 1
        limit = std::min(limit, static_cast<size_t>(1024));
#endif
        size_t out = 0;

        while (out < limit) {
          if (state->pending_off < state->pending_len) {
            const size_t avail = state->pending_len - state->pending_off;
            const size_t n = std::min(avail, limit - out);
            memcpy(buffer + out, state->pending + state->pending_off, n);
            state->pending_off += n;
            out += n;
            if (out >= limit) break;
            continue;
          }

          state->pending_len = 0;
          state->pending_off = 0;

          if (!state->prefix_sent) {
            const int n = snprintf(
              state->pending, sizeof(state->pending),
              "{\"calculating\":%s,\"completed\":%d,\"total\":%d,"
              "\"current_index\":%d,\"current_name\":\"%s\","
              "\"state\":%d,\"state_name\":\"%s\",\"passes\":[",
              state->calculating ? "true" : "false", state->completed, state->total,
              state->current_index, state->current_name, state->state_code,
              state->state_name);
            if (n < 0 || static_cast<size_t>(n) >= sizeof(state->pending)) return 0;
            state->pending_len = static_cast<size_t>(n);
            state->prefix_sent = true;
            continue;
          }

          if (state->next_pass < state->shown_count) {
            const int i = state->aos_idx[state->next_pass];
            char aos[24], los[24];
            snprintf(aos, sizeof(aos), "%04d-%02d-%02d %02d:%02d",
                     sat_info[i].nextaos.year(), sat_info[i].nextaos.month(),
                     sat_info[i].nextaos.day(), sat_info[i].nextaos.hour(),
                     sat_info[i].nextaos.minute());
            snprintf(los, sizeof(los), "%04d-%02d-%02d %02d:%02d",
                     sat_info[i].nextlos.year(), sat_info[i].nextlos.month(),
                     sat_info[i].nextlos.day(), sat_info[i].nextlos.hour(),
                     sat_info[i].nextlos.minute());
            const int n = snprintf(
              state->pending, sizeof(state->pending),
              "%s{\"index\":%d,\"name\":\"%s\",\"aos\":\"%s\","
              "\"los\":\"%s\",\"max_el\":%.2f}",
              state->next_pass == 0 ? "" : ",", i, sat_info[i].name,
              aos, los, sat_info[i].maxel);
            if (n < 0 || static_cast<size_t>(n) >= sizeof(state->pending)) return 0;
            state->next_pass++;
            state->pending_len = static_cast<size_t>(n);
            continue;
          }

          if (!state->suffix_sent) {
            state->pending[0] = ']';
            state->pending[1] = '}';
            state->pending_len = 2;
            state->suffix_sent = true;
            continue;
          }
          break;
        }
        return out;
      });
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
    sat_web_diag("QUEUED", "/api/sat/aos");
  });


  web_server.on("/api/sat/tle/status", HTTP_GET, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/tle/status");
    int valid_satellites = 0;
    for (int i = 0; i < N_SATELLITES; ++i) {
      if (sat_info[i].name[0] && sat_info[i].YEAR) valid_satellites++;
    }
    char payload[448];
    const bool tle_busy = sat_tle_work_pending();
    snprintf(payload,sizeof(payload),"{\"url\":\"%s\",\"requested\":%s,\"in_progress\":%s,\"busy\":%s,\"last_result\":%d,\"tle_time\":%lu,\"valid_satellites\":%d}",
             sat_tle_url, sat_tle_update_requested?"true":"false", sat_tle_update_in_progress?"true":"false",
             tle_busy?"true":"false", sat_tle_last_result, plogw->tle_unixtime, valid_satellites);
    request->send(200,"application/json",payload);
    sat_web_diag("QUEUED", "/api/sat/tle/status");
  });
  web_server.on("/api/sat/tle/config", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("url")) { request->send(400,"text/plain","Missing URL"); return; }
    String url=request->getParam("url")->value(); url.trim();
    if (!(url.startsWith("http://") || url.startsWith("https://")) || url.length() >= sizeof(sat_tle_url)) { request->send(400,"text/plain","Invalid URL"); return; }
    strlcpy(sat_tle_url,url.c_str(),sizeof(sat_tle_url)); save_settings(""); request->send(200,"text/plain","TLE URL saved");
  });
  web_server.on("/api/sat/tle/update", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (sat_tle_update_in_progress || sat_tle_update_requested) { request->send(409,"text/plain","Already running"); return; }
    request_sat_tle_update(); request->send(202,"text/plain","Queued");
  });

  web_server.on("/api/sat/aos/recalculate", HTTP_POST, [](AsyncWebServerRequest *request) {
    sat_web_diag("BEGIN", "/api/sat/aos/recalc");
    start_calc_nextaos(); request->send(202, "text/plain", "Started");
    sat_web_diag("QUEUED", "/api/sat/aos/recalc");
  });

  // /potahelp
  //  const char pota_page[] PROGMEM = R"rawliteral(
  const char *pota_page = R"rawliteral(
<!DOCTYPE html>
<html lang="ja">
<head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>POTA運用・ログ作成ヘルパー</title>
<style>
body{font-family:sans-serif;line-height:1.6;margin:18px;max-width:920px;color:#222}h1{font-size:1.55rem}h2{font-size:1.2rem;margin-top:1.8rem;border-left:5px solid #555;padding-left:.6rem}.step{border:1px solid #bbb;border-radius:8px;padding:12px 14px;margin:12px 0}.row{display:flex;flex-wrap:wrap;gap:8px;align-items:center}input{font-size:1rem;padding:7px;min-width:14em}button,.button{font-size:1rem;padding:7px 12px;cursor:pointer}.primary{font-weight:bold}.note{background:#f3f3f3;padding:9px 12px;border-radius:6px}.warn{background:#fff4d6;padding:9px 12px;border-radius:6px}.status{font-weight:bold;min-height:1.5em}.small{font-size:.92em;color:#444}code{background:#eee;padding:1px 4px}ul{padding-left:1.4em}a{color:#0645ad}
</style></head>
<body onload="updateDownloadLink()">
<p><a href="/potahelp?lang=en">English</a> | <a href="/">ホーム</a> | <a href="/location">地図で現在位置を設定</a></p>
<h1>POTA運用・ログ作成ヘルパー</h1>
<p>このページでは、現在運用しているPOTA公園をDVPloggerへ設定し、その公園で記録したQSOだけをADIFで取り出してPOTAへアップロードできます。</p>
<div class="warn"><strong>重要：</strong>公園番号を入力しただけではログへ反映されません。必ず「この公園をDVPloggerへ設定」を押してください。設定後のQSOにはRemarksへ <code>POTA_MY:公園番号</code> が自動記録されます。</div>

<h2>1. 運用する公園を設定</h2>
<div class="step">
<label for="park"><strong>POTA公園番号</strong></label>
<div class="row"><input type="text" id="park" %PARK_ID% placeholder="例: JP-1001" oninput="updateDownloadLink()">
<button class="primary" onclick="setCurrentPark()">この公園をDVPloggerへ設定</button>
<button onclick="openParkPage()">公園情報をPOTAで確認</button></div>
<p id="setStatus" class="status"></p>
<p class="small">設定するとDVPloggerのJCC/JCG欄へ <code>POTA/JP-xxxx</code> が入ります。以後に登録したQSOが、この公園からのアクティベーションQSOとして識別されます。</p>
</div>

<h2>公園番号が分からない場合</h2>
<div class="step">
<p>現在地のグリッドロケーターから、近い公園を検索できます。検索結果をクリックすると、その公園を本体へ設定し、公園情報ページも開きます。</p>
<div class="row"><input id="grid" value="%GRID_LOCATOR%" placeholder="Grid例: PM95ru"><button id="nearBtn" onclick="findNearest()">近いPOTA公園を検索</button></div>
<p id="searchStatus" class="status"></p><ul id="results"></ul>
</div>

<h2>2. DVPloggerで通常どおり交信を記録</h2>
<div class="step"><p>CALLSIGN、RST、交換内容などを通常どおり入力してQSOを登録します。公園設定後に登録した各QSOへ、現在の公園番号が自動的に付加されます。</p>
<p class="note">途中で別の公園へ移動した場合は、移動後に新しい公園番号を設定してからQSOを登録してください。公園ごとにログを分けて出力できます。</p></div>

<h2>3. この公園のADIFログを作成</h2>
<div class="step"><p>下のボタンは、Remarksに現在の公園番号が記録されたQSOだけを抽出します。</p>
<a id="dl" class="button primary" href="/adif">この公園のADIFをダウンロード</a>
<p id="status" class="status"></p>
<p class="small">ファイル名は <code>pota_log_JP-xxxx.adi</code> です。ダウンロード前に公園番号が正しいことを確認してください。</p></div>

<h2>4. POTAへアップロード</h2>
<div class="step"><ol><li>先に上のボタンでADIFを保存します。</li><li>「POTAログ管理を開く」を押してPOTAへログインします。</li><li>POTAのログアップロード画面で、保存したADIFファイルを選択またはドラッグ＆ドロップします。</li><li>公園番号、日時、コールサインを確認して登録します。</li></ol>
<button onclick="openPOTA()">POTAログ管理を開く</button></div>

<h2>ボタンの意味</h2>
<ul><li><strong>この公園をDVPloggerへ設定：</strong>これから記録するQSOへ公園番号を付けます。</li><li><strong>公園情報をPOTAで確認：</strong>POTA公式の公園ページを別タブで開きます。本体設定は変更しません。</li><li><strong>近いPOTA公園を検索：</strong>SDカード上の公園一覧から距離順に候補を表示します。</li><li><strong>この公園のADIFをダウンロード：</strong>選択した公園からのQSOだけをADIFへ出力します。</li><li><strong>POTAログ管理を開く：</strong>POTA公式のログ画面を開きます。自動アップロードは行いません。</li></ul>
<p><a href="/">ホームへ戻る</a>　<a href="/sotahelp?lang=ja">SOTAヘルパーへ</a></p>
<script>
function normPark(){return document.getElementById('park').value.trim().toUpperCase();}
let nearBusy=false;
async function findNearest(){
 const grid=document.getElementById('grid').value.trim(),st=document.getElementById('searchStatus'),btn=document.getElementById('nearBtn');
 if(!grid){st.textContent='グリッドロケーターを入力してください。';return;}if(nearBusy)return;nearBusy=true;btn.disabled=true;st.textContent='検索中…';
 try{const r=await fetch(`/nearest?grid=${encodeURIComponent(grid)}`,{cache:'no-store'});if(!r.ok)throw new Error(r.status===503?'本体が通信処理中です。少し待って再検索してください。':'検索に失敗しました');showResults(await r.json());}
 catch(e){st.textContent=e.message;}finally{nearBusy=false;btn.disabled=false;}
}
function showResults(list){
 const ul=document.getElementById('results');ul.innerHTML='';document.getElementById('searchStatus').textContent=list.length?`${list.length}件の候補を表示しました。公園名をクリックすると本体へ設定します。`:'候補が見つかりませんでした。';
 list.forEach(p=>{const li=document.createElement('li'),a=document.createElement('a');a.href='#';a.textContent=`${p.code}: ${p.name}（${p.distance_km} km、方位 ${p.bearing_deg}°）`;a.onclick=(ev)=>{ev.preventDefault();selectPark(p.code,p.name,document.getElementById('grid').value);};li.appendChild(a);ul.appendChild(li);});
}
function notifyPark(code,name,grid){return fetch(`/select?code=${encodeURIComponent(code)}&name=${encodeURIComponent(name||'')}&grid=${encodeURIComponent(grid||'')}`).then(r=>{if(!r.ok)throw new Error('DVPloggerへの設定に失敗しました');return r.text();});}
function setCurrentPark(){
 const code=normPark(),st=document.getElementById('setStatus');if(!code){st.textContent='公園番号を入力してください。';return;}
 notifyPark(code,'',document.getElementById('grid').value).then(()=>{document.getElementById('park').value=code;updateDownloadLink();st.textContent=`${code} を現在の運用公園として設定しました。これ以後のQSOへ記録されます。`;}).catch(e=>st.textContent=e.message);
}
function selectPark(code,name,grid){notifyPark(code,name,grid).then(()=>{document.getElementById('park').value=code;updateDownloadLink();document.getElementById('setStatus').textContent=`${code} ${name} を現在の運用公園として設定しました。`;window.open(`https://pota.app/#/park/${encodeURIComponent(code)}`,'_blank');}).catch(e=>document.getElementById('setStatus').textContent=e.message);}
function openParkPage(){const code=normPark();if(!code){document.getElementById('setStatus').textContent='公園番号を入力してください。';return;}window.open(`https://pota.app/#/park/${encodeURIComponent(code)}`,'_blank');}
function updateDownloadLink(){const park=normPark(),link=document.getElementById('dl'),st=document.getElementById('status');if(!park){link.href='/adif';st.textContent='公園番号を入力し、本体へ設定してください。';}else{link.href=`/adif?park=${encodeURIComponent(park)}`;st.textContent=`${park} のQSOだけを抽出する準備ができています。`;}}
function openPOTA(){window.open('https://pota.app/#/user/logs','_blank');}
</script></body></html>
)rawliteral";  

  
  const char *pota_page_en = R"rawliteral(
<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>POTA Operation and Log Helper</title><style>body{font-family:sans-serif;line-height:1.6;margin:18px;max-width:920px;color:#222}h1{font-size:1.55rem}h2{font-size:1.2rem;margin-top:1.8rem;border-left:5px solid #555;padding-left:.6rem}.step{border:1px solid #bbb;border-radius:8px;padding:12px 14px;margin:12px 0}.row{display:flex;flex-wrap:wrap;gap:8px;align-items:center}input{font-size:1rem;padding:7px;min-width:14em}button,.button{font-size:1rem;padding:7px 12px;cursor:pointer}.primary{font-weight:bold}.note{background:#f3f3f3;padding:9px 12px;border-radius:6px}.warn{background:#fff4d6;padding:9px 12px;border-radius:6px}.status{font-weight:bold;min-height:1.5em}.small{font-size:.92em;color:#444}code{background:#eee;padding:1px 4px}ul{padding-left:1.4em}a{color:#0645ad}</style></head><body onload="updateDownloadLink()"><p><a href="/potahelp?lang=ja">日本語</a> | <a href="/">Home</a> | <a href="/location">Set location on map</a></p><h1>POTA Operation and Log Helper</h1><p>Set the POTA park currently being activated, export only QSOs made from that park as ADIF, and upload the file to POTA.</p><div class="warn"><strong>Important:</strong> Typing a park reference alone does not change the logger. Press “Set this park in DVPlogger”. Subsequent QSOs receive <code>POTA_MY:park-reference</code> in Remarks.</div>
<h2>1. Set the park being activated</h2><div class="step"><label for="park"><strong>POTA park reference</strong></label><div class="row"><input type="text" id="park" %PARK_ID% placeholder="Example: JP-1001" oninput="updateDownloadLink()"><button class="primary" onclick="setCurrentPark()">Set this park in DVPlogger</button><button onclick="openParkPage()">Open park information</button></div><p id="setStatus" class="status"></p><p class="small">DVPlogger stores <code>POTA/JP-xxxx</code> in the JCC/JCG field. QSOs logged afterward are identified as activation QSOs from this park.</p></div>
<h2>Find a nearby park</h2><div class="step"><p>Search for nearby parks using the current grid locator. Clicking a result sets the park in DVPlogger and opens its POTA page.</p><div class="row"><input id="grid" value="%GRID_LOCATOR%" placeholder="Grid example: PM95ru"><button id="nearBtn" onclick="findNearest()">Find nearby POTA parks</button></div><p id="searchStatus" class="status"></p><ul id="results"></ul></div>
<h2>2. Log QSOs normally</h2><div class="step"><p>Enter callsign, RST and exchange normally. Each QSO logged after setting the park is tagged with the current park reference.</p><p class="note">After moving to another park, set the new park before logging more QSOs. Logs can be exported separately for each park.</p></div>
<h2>3. Export this park's ADIF log</h2><div class="step"><p>The button below extracts only QSOs whose Remarks contain the current park reference.</p><a id="dl" class="button primary" href="/adif">Download ADIF for this park</a><p id="status" class="status"></p><p class="small">The filename is <code>pota_log_JP-xxxx.adi</code>. Verify the park reference before downloading.</p></div>
<h2>4. Upload to POTA</h2><div class="step"><ol><li>Save the ADIF file above.</li><li>Open POTA Log Manager and sign in.</li><li>Select or drag the saved ADIF file into the upload page.</li><li>Confirm the park, date/time and callsign before submitting.</li></ol><button onclick="openPOTA()">Open POTA Log Manager</button></div>
<h2>Button reference</h2><ul><li><strong>Set this park in DVPlogger:</strong> tags subsequently logged QSOs with the park reference.</li><li><strong>Open park information:</strong> opens the official POTA park page without changing DVPlogger.</li><li><strong>Find nearby POTA parks:</strong> lists candidates from the park file on the SD card.</li><li><strong>Download ADIF for this park:</strong> exports only QSOs made from the selected park.</li><li><strong>Open POTA Log Manager:</strong> opens the official log page; upload is not automatic.</li></ul><p><a href="/sotahelp?lang=en">SOTA helper</a></p>
<script>function normPark(){return document.getElementById('park').value.trim().toUpperCase();}let nearBusy=false;async function findNearest(){const grid=document.getElementById('grid').value.trim(),st=document.getElementById('searchStatus'),btn=document.getElementById('nearBtn');if(!grid){st.textContent='Enter a grid locator.';return;}if(nearBusy)return;nearBusy=true;btn.disabled=true;st.textContent='Searching...';try{const r=await fetch(`/nearest?grid=${encodeURIComponent(grid)}`,{cache:'no-store'});if(!r.ok)throw new Error(r.status===503?'DVPlogger is busy. Please retry shortly.':'Search failed');showResults(await r.json());}catch(e){st.textContent=e.message;}finally{nearBusy=false;btn.disabled=false;}}function showResults(list){const ul=document.getElementById('results');ul.innerHTML='';document.getElementById('searchStatus').textContent=list.length?`${list.length} candidate(s). Click a park name to set it.`:'No candidates found.';list.forEach(p=>{const li=document.createElement('li'),a=document.createElement('a');a.href='#';a.textContent=`${p.code}: ${p.name} (${p.distance_km} km, bearing ${p.bearing_deg}°)`;a.onclick=(ev)=>{ev.preventDefault();selectPark(p.code,p.name,document.getElementById('grid').value);};li.appendChild(a);ul.appendChild(li);});}function notifyPark(code,name,grid){return fetch(`/select?code=${encodeURIComponent(code)}&name=${encodeURIComponent(name||'')}&grid=${encodeURIComponent(grid||'')}`).then(r=>{if(!r.ok)throw new Error('Failed to set DVPlogger');return r.text();});}function setCurrentPark(){const code=normPark(),st=document.getElementById('setStatus');if(!code){st.textContent='Enter a park reference.';return;}notifyPark(code,'',document.getElementById('grid').value).then(()=>{document.getElementById('park').value=code;updateDownloadLink();st.textContent=`${code} is now the active park. It will be recorded in subsequent QSOs.`;}).catch(e=>st.textContent=e.message);}function selectPark(code,name,grid){notifyPark(code,name,grid).then(()=>{document.getElementById('park').value=code;updateDownloadLink();document.getElementById('setStatus').textContent=`${code} ${name} is now the active park.`;window.open(`https://pota.app/#/park/${encodeURIComponent(code)}`,'_blank');}).catch(e=>document.getElementById('setStatus').textContent=e.message);}function openParkPage(){const code=normPark();if(!code){document.getElementById('setStatus').textContent='Enter a park reference.';return;}window.open(`https://pota.app/#/park/${encodeURIComponent(code)}`,'_blank');}function updateDownloadLink(){const park=normPark(),link=document.getElementById('dl'),st=document.getElementById('status');if(!park){link.href='/adif';st.textContent='Enter a park reference and set it in DVPlogger.';}else{link.href=`/adif?park=${encodeURIComponent(park)}`;st.textContent=`Ready to extract QSOs for ${park}.`;}}function openPOTA(){window.open('https://pota.app/#/user/logs','_blank');}</script></body></html>
)rawliteral";

  web_server.on("/potahelp", HTTP_GET, [pota_page,pota_page_en](AsyncWebServerRequest* request){
    const bool japanese = request->hasParam("lang") && request->getParam("lang")->value().equalsIgnoreCase("ja");
    char park_attr[96] = {0};
    const char *p1 = strstr(plogw->jcc + 2, "POTA/");
    if (p1) {
      char tmpbuf1[100];
      strlcpy(tmpbuf1, p1 + 5, sizeof(tmpbuf1));
      char *park = strtok(tmpbuf1, " ");
      if (park) snprintf(park_attr, sizeof(park_attr), "value=\"%s\"", park);
    }
    send_progmem_template2_stream(request, japanese ? pota_page : pota_page_en,
                                  "%GRID_LOCATOR%", plogw->grid_locator_set,
                                  "%PARK_ID%", park_attr);
  });



  /* ───── /select?code=JA-0001&name=Yoyogi&grid=PM95ru ───── */
  web_server.on("/select", HTTP_GET, [](AsyncWebServerRequest *req) {
    if (req->hasParam("code") && req->hasParam("name") && req->hasParam("grid")) {
      selectedParkCode = req->getParam("code")->value();
      selectedParkName = req->getParam("name")->value();
      selectedGrid     = req->getParam("grid")->value();
      webLog.printf("SELECTED  %s  %s  %s\n",
		    selectedParkCode.c_str(),
		    selectedParkName.c_str(),
		    selectedGrid.c_str());

      // replace park(POTA/) in plogw->jcc+2
      replace_string(plogw->jcc+2,"POTA/",selectedParkCode.c_str()," ");
      webLog.print("jcc modified:");webLog.println(plogw->jcc+2);
      req->send(200, "text/plain", "OK");
    } else {
      req->send(400, "text/plain", "Missing params");
  }
  });


  const char *sota_page = R"rawliteral(
<!DOCTYPE html>
<html lang="ja">
<head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>SOTA運用・ログ作成ヘルパー</title>
<style>
body{font-family:sans-serif;line-height:1.6;margin:18px;max-width:920px;color:#222}h1{font-size:1.55rem}h2{font-size:1.2rem;margin-top:1.8rem;border-left:5px solid #555;padding-left:.6rem}.step{border:1px solid #bbb;border-radius:8px;padding:12px 14px;margin:12px 0}.row{display:flex;flex-wrap:wrap;gap:8px;align-items:center}input{font-size:1rem;padding:7px;min-width:14em}button,.button{font-size:1rem;padding:7px 12px;cursor:pointer}.primary{font-weight:bold}.note{background:#f3f3f3;padding:9px 12px;border-radius:6px}.warn{background:#fff4d6;padding:9px 12px;border-radius:6px}.status{font-weight:bold;min-height:1.5em}.small{font-size:.92em;color:#444}code{background:#eee;padding:1px 4px}ul{padding-left:1.4em}a{color:#0645ad}
</style></head>
<body onload="updateDownloadLinkSOTA()">
<p><a href="/sotahelp?lang=en">English</a> | <a href="/">ホーム</a> | <a href="/location">地図で現在位置を設定</a></p>
<h1>SOTA運用・ログ作成ヘルパー</h1>
<p>このページでは、現在運用しているSOTA山頂をDVPloggerへ設定し、その山頂で記録したQSOだけをADIFで取り出してSOTA Databaseへアップロードできます。</p>
<div class="warn"><strong>重要：</strong>山頂IDを入力しただけではログへ反映されません。必ず「この山頂をDVPloggerへ設定」を押してください。設定後のQSOにはRemarksへ <code>SOTA_MY:山頂ID</code> が自動記録されます。</div>

<h2>1. 運用する山頂を設定</h2>
<div class="step"><label for="summit"><strong>SOTA山頂ID</strong></label>
<div class="row"><input type="text" id="summit" %SUMMIT_ID% placeholder="例: JA/KN-006" oninput="updateDownloadLinkSOTA()">
<button class="primary" onclick="setCurrentSummit()">この山頂をDVPloggerへ設定</button>
<button onclick="openSummitPage()">山頂情報を確認</button></div>
<p id="setStatus" class="status"></p><p class="small">設定するとDVPloggerのJCC/JCG欄へ <code>SOTA/JA/xx-xxx</code> が入ります。以後に登録したQSOが、この山頂からのアクティベーションQSOとして識別されます。</p></div>

<h2>山頂IDが分からない場合</h2>
<div class="step"><p>現在地のグリッドロケーターから近い山頂を検索できます。検索結果をクリックすると、その山頂を本体へ設定し、山頂情報ページも開きます。</p>
<div class="row"><input id="grid" value="%GRID_LOCATOR%" placeholder="Grid例: PM95ru"><button id="nearBtn" onclick="findSota()">近いSOTA山頂を検索</button></div>
<p id="searchStatus" class="status"></p><ul id="sotaResults"></ul></div>

<h2>2. DVPloggerで通常どおり交信を記録</h2>
<div class="step"><p>CALLSIGN、RST、交換内容などを通常どおり入力してQSOを登録します。山頂設定後に登録した各QSOへ、現在の山頂IDが自動的に付加されます。</p>
<p class="note">別の山頂へ移動した場合は、新しい山頂IDを設定してからQSOを登録してください。山頂ごとにログを分けて出力できます。</p></div>

<h2>3. この山頂のADIFログを作成</h2>
<div class="step"><p>下のボタンは、Remarksに現在の山頂IDが記録されたQSOだけを抽出します。</p>
<a id="dl" class="button primary" href="/adif">この山頂のADIFをダウンロード</a><p id="status" class="status"></p>
<p class="small">ファイル名は <code>sota_log_JA_xx-xxx.adi</code> です。ブラウザーによっては山頂ID中の「/」が「_」などへ置換されます。</p></div>

<h2>4. SOTA Databaseへアップロード</h2>
<div class="step"><ol><li>先に上のボタンでADIFを保存します。</li><li>「SOTAログアップロードを開く」を押してログインします。</li><li>Activator logのアップロードを選び、保存したADIFを指定します。</li><li>山頂ID、日時、コールサインを確認して登録します。</li></ol><button onclick="openSOTA()">SOTAログアップロードを開く</button></div>

<h2>ボタンの意味</h2><ul><li><strong>この山頂をDVPloggerへ設定：</strong>これから記録するQSOへ山頂IDを付けます。</li><li><strong>山頂情報を確認：</strong>SOTLASの山頂ページを別タブで開きます。本体設定は変更しません。</li><li><strong>近いSOTA山頂を検索：</strong>SDカード上の山頂一覧から距離順に候補を表示します。</li><li><strong>この山頂のADIFをダウンロード：</strong>選択した山頂からのQSOだけをADIFへ出力します。</li><li><strong>SOTAログアップロードを開く：</strong>SOTA Databaseのアップロード画面を開きます。自動アップロードは行いません。</li></ul>
<p><a href="/">ホームへ戻る</a>　<a href="/potahelp?lang=ja">POTAヘルパーへ</a></p>
<script>
function normSummit(){return document.getElementById('summit').value.trim().toUpperCase();}
let nearBusy=false;async function findSota(){const g=document.getElementById('grid').value.trim(),st=document.getElementById('searchStatus'),btn=document.getElementById('nearBtn');if(!g){st.textContent='グリッドロケーターを入力してください。';return;}if(nearBusy)return;nearBusy=true;btn.disabled=true;st.textContent='検索中…';try{const r=await fetch(`/nearest_summit?grid=${encodeURIComponent(g)}`,{cache:'no-store'});if(!r.ok)throw new Error(r.status===503?'本体が通信処理中です。少し待って再検索してください。':'検索に失敗しました');showSota(await r.json());}catch(e){st.textContent=e.message;}finally{nearBusy=false;btn.disabled=false;}}
function showSota(list){const ul=document.getElementById('sotaResults');ul.innerHTML='';document.getElementById('searchStatus').textContent=list.length?`${list.length}件の候補を表示しました。山頂名をクリックすると本体へ設定します。`:'候補が見つかりませんでした。';list.forEach(s=>{const li=document.createElement('li'),a=document.createElement('a');a.href='#';a.textContent=`${s.code}: ${s.name}（${s.distance_km} km、標高 ${s.alt} m、方位 ${s.bearing_deg}°）`;a.onclick=(ev)=>{ev.preventDefault();selectSota(s.code,s.name,document.getElementById('grid').value);};li.appendChild(a);ul.appendChild(li);});}
function notifySummit(code,name,grid){return fetch(`/select_summit?code=${encodeURIComponent(code)}&name=${encodeURIComponent(name||'')}&grid=${encodeURIComponent(grid||'')}`).then(r=>{if(!r.ok)throw new Error('DVPloggerへの設定に失敗しました');return r.text();});}
function setCurrentSummit(){const code=normSummit(),st=document.getElementById('setStatus');if(!code){st.textContent='山頂IDを入力してください。';return;}notifySummit(code,'',document.getElementById('grid').value).then(()=>{document.getElementById('summit').value=code;updateDownloadLinkSOTA();st.textContent=`${code} を現在の運用山頂として設定しました。これ以後のQSOへ記録されます。`;}).catch(e=>st.textContent=e.message);}
function selectSota(code,name,grid){notifySummit(code,name,grid).then(()=>{document.getElementById('summit').value=code;updateDownloadLinkSOTA();document.getElementById('setStatus').textContent=`${code} ${name} を現在の運用山頂として設定しました。`;window.open(`https://sotl.as/summits/${encodeURIComponent(code)}`,'_blank');}).catch(e=>document.getElementById('setStatus').textContent=e.message);}
function openSummitPage(){const code=normSummit();if(!code){document.getElementById('setStatus').textContent='山頂IDを入力してください。';return;}window.open(`https://sotl.as/summits/${encodeURIComponent(code)}`,'_blank');}
function updateDownloadLinkSOTA(){const summit=normSummit(),link=document.getElementById('dl'),st=document.getElementById('status');if(!summit){link.href='/adif';st.textContent='山頂IDを入力し、本体へ設定してください。';}else{link.href=`/adif?summit=${encodeURIComponent(summit)}`;st.textContent=`${summit} のQSOだけを抽出する準備ができています。`;}}
function openSOTA(){window.open('https://www.sotadata.org.uk/ja/upload','_blank');}
</script></body></html>
)rawliteral";  
  
  const char *sota_page_en = R"rawliteral(
<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>SOTA Operation and Log Helper</title><style>body{font-family:sans-serif;line-height:1.6;margin:18px;max-width:920px;color:#222}h1{font-size:1.55rem}h2{font-size:1.2rem;margin-top:1.8rem;border-left:5px solid #555;padding-left:.6rem}.step{border:1px solid #bbb;border-radius:8px;padding:12px 14px;margin:12px 0}.row{display:flex;flex-wrap:wrap;gap:8px;align-items:center}input{font-size:1rem;padding:7px;min-width:14em}button,.button{font-size:1rem;padding:7px 12px;cursor:pointer}.primary{font-weight:bold}.note{background:#f3f3f3;padding:9px 12px;border-radius:6px}.warn{background:#fff4d6;padding:9px 12px;border-radius:6px}.status{font-weight:bold;min-height:1.5em}.small{font-size:.92em;color:#444}code{background:#eee;padding:1px 4px}ul{padding-left:1.4em}a{color:#0645ad}</style></head><body onload="updateDownloadLinkSOTA()"><p><a href="/sotahelp?lang=ja">日本語</a> | <a href="/">Home</a> | <a href="/location">Set location on map</a></p><h1>SOTA Operation and Log Helper</h1><p>Set the SOTA summit currently being activated, export only QSOs made from that summit as ADIF, and upload the file to SOTA Database.</p><div class="warn"><strong>Important:</strong> Typing a summit reference alone does not change the logger. Press “Set this summit in DVPlogger”. Subsequent QSOs receive <code>SOTA_MY:summit-reference</code> in Remarks.</div>
<h2>1. Set the summit being activated</h2><div class="step"><label for="summit"><strong>SOTA summit reference</strong></label><div class="row"><input type="text" id="summit" %SUMMIT_ID% placeholder="Example: JA/KN-006" oninput="updateDownloadLinkSOTA()"><button class="primary" onclick="setCurrentSummit()">Set this summit in DVPlogger</button><button onclick="openSummitPage()">Open summit information</button></div><p id="setStatus" class="status"></p><p class="small">DVPlogger stores <code>SOTA/JA/xx-xxx</code> in the JCC/JCG field. QSOs logged afterward are identified as activation QSOs from this summit.</p></div>
<h2>Find a nearby summit</h2><div class="step"><p>Search for nearby summits using the current grid locator. Clicking a result sets the summit in DVPlogger and opens its information page.</p><div class="row"><input id="grid" value="%GRID_LOCATOR%" placeholder="Grid example: PM95ru"><button id="nearBtn" onclick="findSota()">Find nearby SOTA summits</button></div><p id="searchStatus" class="status"></p><ul id="sotaResults"></ul></div>
<h2>2. Log QSOs normally</h2><div class="step"><p>Enter callsign, RST and exchange normally. Each QSO logged after setting the summit is tagged with the current summit reference.</p><p class="note">After moving to another summit, set the new reference before logging more QSOs. Logs can be exported separately for each summit.</p></div>
<h2>3. Export this summit's ADIF log</h2><div class="step"><p>The button below extracts only QSOs whose Remarks contain the current summit reference.</p><a id="dl" class="button primary" href="/adif">Download ADIF for this summit</a><p id="status" class="status"></p><p class="small">The filename is <code>sota_log_JA_xx-xxx.adi</code>. A browser may replace “/” in the summit reference with “_”.</p></div>
<h2>4. Upload to SOTA Database</h2><div class="step"><ol><li>Save the ADIF file above.</li><li>Open SOTA log upload and sign in.</li><li>Select Activator log upload and choose the saved ADIF file.</li><li>Confirm the summit, date/time and callsign before submitting.</li></ol><button onclick="openSOTA()">Open SOTA log upload</button></div>
<h2>Button reference</h2><ul><li><strong>Set this summit in DVPlogger:</strong> tags subsequently logged QSOs with the summit reference.</li><li><strong>Open summit information:</strong> opens the SOTLAS summit page without changing DVPlogger.</li><li><strong>Find nearby SOTA summits:</strong> lists candidates from the summit file on the SD card.</li><li><strong>Download ADIF for this summit:</strong> exports only QSOs made from the selected summit.</li><li><strong>Open SOTA log upload:</strong> opens the SOTA Database upload page; upload is not automatic.</li></ul><p><a href="/potahelp?lang=en">POTA helper</a></p>
<script>function normSummit(){return document.getElementById('summit').value.trim().toUpperCase();}let nearBusy=false;async function findSota(){const g=document.getElementById('grid').value.trim(),st=document.getElementById('searchStatus'),btn=document.getElementById('nearBtn');if(!g){st.textContent='Enter a grid locator.';return;}if(nearBusy)return;nearBusy=true;btn.disabled=true;st.textContent='Searching...';try{const r=await fetch(`/nearest_summit?grid=${encodeURIComponent(g)}`,{cache:'no-store'});if(!r.ok)throw new Error(r.status===503?'DVPlogger is busy. Please retry shortly.':'Search failed');showSota(await r.json());}catch(e){st.textContent=e.message;}finally{nearBusy=false;btn.disabled=false;}}function showSota(list){const ul=document.getElementById('sotaResults');ul.innerHTML='';document.getElementById('searchStatus').textContent=list.length?`${list.length} candidate(s). Click a summit name to set it.`:'No candidates found.';list.forEach(x=>{const li=document.createElement('li'),a=document.createElement('a');a.href='#';a.textContent=`${x.code}: ${x.name} (${x.distance_km} km, altitude ${x.alt} m, bearing ${x.bearing_deg}°)`;a.onclick=(ev)=>{ev.preventDefault();selectSota(x.code,x.name,document.getElementById('grid').value);};li.appendChild(a);ul.appendChild(li);});}function notifySummit(code,name,grid){return fetch(`/select_summit?code=${encodeURIComponent(code)}&name=${encodeURIComponent(name||'')}&grid=${encodeURIComponent(grid||'')}`).then(r=>{if(!r.ok)throw new Error('Failed to set DVPlogger');return r.text();});}function setCurrentSummit(){const code=normSummit(),st=document.getElementById('setStatus');if(!code){st.textContent='Enter a summit reference.';return;}notifySummit(code,'',document.getElementById('grid').value).then(()=>{document.getElementById('summit').value=code;updateDownloadLinkSOTA();st.textContent=`${code} is now the active summit. It will be recorded in subsequent QSOs.`;}).catch(e=>st.textContent=e.message);}function selectSota(code,name,grid){notifySummit(code,name,grid).then(()=>{document.getElementById('summit').value=code;updateDownloadLinkSOTA();document.getElementById('setStatus').textContent=`${code} ${name} is now the active summit.`;window.open(`https://sotl.as/summits/${encodeURIComponent(code)}`,'_blank');}).catch(e=>document.getElementById('setStatus').textContent=e.message);}function openSummitPage(){const code=normSummit();if(!code){document.getElementById('setStatus').textContent='Enter a summit reference.';return;}window.open(`https://sotl.as/summits/${encodeURIComponent(code)}`,'_blank');}function updateDownloadLinkSOTA(){const summit=normSummit(),link=document.getElementById('dl'),st=document.getElementById('status');if(!summit){link.href='/adif';st.textContent='Enter a summit reference and set it in DVPlogger.';}else{link.href=`/adif?summit=${encodeURIComponent(summit)}`;st.textContent=`Ready to extract QSOs for ${summit}.`;}}function openSOTA(){window.open('https://www.sotadata.org.uk/en/upload','_blank');}</script></body></html>
)rawliteral";

  web_server.on("/sotahelp", HTTP_GET, [sota_page,sota_page_en](AsyncWebServerRequest* request){
    const bool japanese = request->hasParam("lang") && request->getParam("lang")->value().equalsIgnoreCase("ja");
    char summit_attr[96] = {0};
    const char *p1 = strstr(plogw->jcc + 2, "SOTA/");
    if (p1) {
      char tmpbuf1[100];
      strlcpy(tmpbuf1, p1 + 5, sizeof(tmpbuf1));
      char *summit = strtok(tmpbuf1, " ");
      if (summit) snprintf(summit_attr, sizeof(summit_attr), "value=\"%s\"", summit);
    }
    send_progmem_template2_stream(request, japanese ? sota_page : sota_page_en,
                                  "%GRID_LOCATOR%", plogw->grid_locator_set,
                                  "%SUMMIT_ID%", summit_attr);
  });



  web_server.on("/select_summit", HTTP_GET, [](AsyncWebServerRequest *r){
    if(r->hasParam("code")&&r->hasParam("name")&&r->hasParam("grid")){
      selSotaCode=r->getParam("code")->value();
      selSotaName=r->getParam("name")->value();
      selGrid    =r->getParam("grid")->value();

      replace_string(plogw->jcc+2,"SOTA/",selSotaCode.c_str()," ");
      webLog.print("jcc modified:");webLog.println(plogw->jcc+2);
      
      webLog.print("select sota code:"); webLog.print(selSotaCode);
      webLog.print(" grid:"); webLog.println(selGrid);
      r->send(200,"text/plain","OK");
    } else r->send(400,"text/plain","missing");
  });
  
  // Send a GET request to <IP>/get?message=<message>  
  // run handleUpload function when any file is uploaded
  web_server.on("/upload", HTTP_POST, [](AsyncWebServerRequest *request) {
    // The upload callback only writes and closes the file.  Send one response
    // here after the complete multipart body has been received.
    request->redirect("/");
  }, handleUpload);

  
  // /log
  web_server.on("/log", HTTP_GET, [](AsyncWebServerRequest* request) {
    String numstr = request->hasParam("num") ? request->getParam("num")->value() : "";
    String type= request->hasParam("type") ? request->getParam("type")->value() : "0";
    handleQsoLogDump(request, numstr,type.toInt());  // option 0: plain, 1: html  type 0:dump 1:txt 2:adif 3:csv
  });

  // /jarlog
  web_server.on("/jarllog", HTTP_GET, [](AsyncWebServerRequest* request) {
    handle_web_prepared_export_page(request, WEB_EXPORT_JARL);
  });

  // /readqso
  // Primary Web READQSO path: one HTTP stream.  QSO.TXT is read strictly
  // forward by the main-loop producer; the AsyncWebServer callback only
  // drains already-formatted FIFO bytes.
  web_server.on("/api/readqso/stream", HTTP_GET, [](AsyncWebServerRequest* request) {
    handleReadQsoFixedDownload(request);
  });

  web_server.on("/api/readqso/download", HTTP_GET, [](AsyncWebServerRequest* request) {
    handleReadQsoFixedDownload(request);
  });

  // Legacy FIFO/ACK API remains temporarily available for diagnosis, but the
  // /readqso page no longer uses it.
  // Normal Web READQSO is a producer/consumer stream.  The QSO source is
  // opened once and read strictly forward by the main-loop job.  HTTP
  // callbacks only ACK and return already-formatted FIFO chunks.
  web_server.on("/api/readqso/start", HTTP_GET, [](AsyncWebServerRequest* request) {
    String numstr = request->hasParam("num") ? request->getParam("num")->value() : "";
    if (!start_read_qso_web_job(numstr.c_str())) {
      request->send(409, "text/plain", "QSO file operation busy or source log unavailable");
      return;
    }
    request->send(202, "application/json", "{\"started\":true}");
  });

  web_server.on("/api/readqso/status", HTTP_GET, [](AsyncWebServerRequest* request) {
    touch_read_qso_web_job();
    struct qso_web_export_info info;
    get_read_qso_web_export_info(&info);
    char json[288];
    snprintf(json, sizeof(json),
             "{\"active\":%s,\"complete\":%s,\"failed\":%s,\"cancelled\":%s,"
             "\"chunk_ready\":%s,\"done\":%lu,\"total\":%lu,\"elapsed\":%lu,"
             "\"bytes\":%lu,\"q\":%lu,\"d\":%lu,\"other\":%lu,\"next_sequence\":%lu}",
             info.active ? "true" : "false",
             info.complete ? "true" : "false",
             info.failed ? "true" : "false",
             info.cancelled ? "true" : "false",
             info.chunk_ready ? "true" : "false",
             (unsigned long)info.records_done,
             (unsigned long)info.records_total,
             (unsigned long)info.elapsed_ms,
             (unsigned long)info.bytes,
             (unsigned long)info.q_records,
             (unsigned long)info.deleted_records,
             (unsigned long)info.other_records,
             (unsigned long)info.next_sequence);
    request->send(200, "application/json", json);
  });

  web_server.on("/api/readqso/cancel", HTTP_GET, [](AsyncWebServerRequest* request) {
    if (cancel_read_qso_web_job()) request->send(200, "application/json", "{\"cancelled\":true}");
    else request->send(409, "application/json", "{\"cancelled\":false}");
  });

  web_server.on("/api/readqso/next", HTTP_GET, [](AsyncWebServerRequest* request) {
    uint32_t ack = 0;
    if (request->hasParam("ack"))
      ack = (uint32_t)strtoul(request->getParam("ack")->value().c_str(), nullptr, 10);
    if (ack) ack_read_qso_web_chunk(ack);  // idempotent if already ACKed
    touch_read_qso_web_job();

    const uint8_t *data = nullptr;
    size_t len = 0;
    uint32_t sequence = 0;
    bool eof = false;
    if (acquire_read_qso_web_chunk(&data, &len, &sequence, &eof)) {
      std::shared_ptr<ReadQsoChunkLease> lease = std::make_shared<ReadQsoChunkLease>(sequence);
      if (!lease) {
        release_read_qso_web_chunk(sequence);
        request->send(503, "text/plain", "Not enough memory for chunk lease");
        return;
      }
      size_t sent = 0;
      AsyncWebServerResponse *response = request->beginChunkedResponse(
        "text/plain; charset=utf-8",
        [data, len, sent, lease](uint8_t *buffer, size_t maxLen, size_t index) mutable -> size_t {
          (void)index;
          if (sent >= len) return 0;
          size_t n = len - sent;
          if (n > maxLen) n = maxLen;
          memcpy(buffer, data + sent, n);
          sent += n;
          return n;
        });
      struct qso_web_export_info info;
      get_read_qso_web_export_info(&info);
      char h[24];
      snprintf(h, sizeof(h), "%lu", (unsigned long)sequence);
      response->addHeader("X-Export-Seq", h);
      response->addHeader("X-Export-Eof", eof ? "1" : "0");
      snprintf(h, sizeof(h), "%lu", (unsigned long)info.records_done);
      response->addHeader("X-Records-Done", h);
      snprintf(h, sizeof(h), "%lu", (unsigned long)info.records_total);
      response->addHeader("X-Records-Total", h);
      snprintf(h, sizeof(h), "%lu", (unsigned long)info.bytes);
      response->addHeader("X-Bytes-Produced", h);
      response->addHeader("Cache-Control", "no-store");
      request->send(response);
      return;
    }

    struct qso_web_export_info info;
    get_read_qso_web_export_info(&info);
    AsyncWebServerResponse *response = request->beginResponse(204, "text/plain", "");
    char h[24];
    response->addHeader("X-Export-Complete", info.complete ? "1" : "0");
    snprintf(h, sizeof(h), "%lu", (unsigned long)info.records_done);
    response->addHeader("X-Records-Done", h);
    snprintf(h, sizeof(h), "%lu", (unsigned long)info.records_total);
    response->addHeader("X-Records-Total", h);
    snprintf(h, sizeof(h), "%lu", (unsigned long)info.bytes);
    response->addHeader("X-Bytes-Produced", h);
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
  });

  web_server.on("/readqso", HTTP_GET, [](AsyncWebServerRequest* request) {
    handleReadQsoPreparePage(request);
  });

  web_server.on("/api/export/status", HTTP_GET, [](AsyncWebServerRequest* request) {
    handle_web_prepared_export_status(request);
  });
  web_server.on("/api/export/download", HTTP_GET, [](AsyncWebServerRequest* request) {
    handle_web_prepared_export_download(request);
  });

  // /cabrillo
  web_server.on("/cabrillo", HTTP_GET, [](AsyncWebServerRequest* request) {
    handle_web_prepared_export_page(request, WEB_EXPORT_CABRILLO);
  });

  // /dumpqso
  web_server.on("/dumpqso", HTTP_GET, [](AsyncWebServerRequest* request) {
    handle_web_prepared_export_page(request, WEB_EXPORT_DUMP);
  });
  
  // /adif
  web_server.on("/adif", HTTP_GET, [](AsyncWebServerRequest* request) {
    handle_web_prepared_export_page(request, WEB_EXPORT_ADIF);
  });
  
  // /csv hamlogcsv
  web_server.on("/csv", HTTP_GET, [](AsyncWebServerRequest* request) {
    handle_web_prepared_export_page(request, WEB_EXPORT_CSV);
  });

// static変数としてShiftキーの状態を保持
// DVPlogger status page.  Use ?lang=en for English; Japanese is default.
web_server.on("/status", HTTP_GET, [](AsyncWebServerRequest *request) {
  if (!web_lowmem_admit_heavy(request, "/status")) return;
  struct StatusChunkState {
    bool english = false;
    uint8_t stage = 0;
    size_t offset = 0;
    size_t length = 0;
    bool owns_scratch = false;
    uint32_t scratch_lease = 0;
    char *pending = web_shared_scratch;
    ~StatusChunkState(){ if(owns_scratch) web_shared_scratch_release(scratch_lease); }
  };

  uint32_t scratch_lease = 0;
    if (!web_shared_scratch_acquire(request, "/status", &scratch_lease)) return;
  auto state = std::make_shared<StatusChunkState>();
  if (!state) { web_shared_scratch_release(scratch_lease); request->send(503, "text/plain", "Not enough memory"); return; }
  state->owns_scratch = true;
  state->scratch_lease = scratch_lease;
  state->english = request->hasParam("lang") &&
                   request->getParam("lang")->value().equalsIgnoreCase("en");

  AsyncWebServerResponse *response = request->beginChunkedResponse(
    "text/html; charset=utf-8",
    [state](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
      (void)index;

      auto reset_pending = [&]() {
        state->offset = 0;
        state->length = 0;
        state->pending[0] = '\0';
      };
      auto append_n = [&](const char *src, size_t n) {
        if (!src || !n || state->length >= 1536 - 1) return;
        size_t room = 1536 - 1 - state->length;
        if (n > room) n = room;
        memcpy(state->pending + state->length, src, n);
        state->length += n;
        state->pending[state->length] = '\0';
      };
      auto append = [&](const char *src) {
        if (src) append_n(src, strlen(src));
      };
      auto append_flash = [&](const __FlashStringHelper *src) {
        if (!src) return;
        const char *p = reinterpret_cast<const char *>(src);
        while (state->length < 1536 - 1) {
          char c = (char)pgm_read_byte(p++);
          if (!c) break;
          state->pending[state->length++] = c;
        }
        state->pending[state->length] = '\0';
      };
      auto append_escaped = [&](const char *src) {
        if (!src) return;
        while (*src && state->length < 1536 - 1) {
          const char *e = nullptr;
          switch (*src) {
          case '&': e = "&amp;"; break;
          case '<': e = "&lt;"; break;
          case '>': e = "&gt;"; break;
          case '"': e = "&quot;"; break;
          default:
            state->pending[state->length++] = *src++;
            state->pending[state->length] = '\0';
            continue;
          }
          append(e);
          ++src;
        }
      };
      auto append_uint = [&](uint32_t value) {
        char tmp[16];
        snprintf(tmp, sizeof(tmp), "%u", (unsigned)value);
        append(tmp);
      };
      auto input_name = [&](int ptr, char *dst, size_t dst_size) {
        const bool english = state->english;
        if (!dst_size) return;
        if (ptr >= 10 && ptr < 10 + N_CWMSG) {
          snprintf(dst, dst_size, english ? "CW message F%d" : "CWメッセージ F%d", ptr - 9); return;
        }
        if (ptr >= 30 && ptr < 30 + N_CWMSG) {
          snprintf(dst, dst_size, english ? "RTTY message F%d" : "RTTYメッセージ F%d", ptr - 29); return;
        }
        const char *v = nullptr;
        switch (ptr) {
        case 0: v = english ? "Callsign" : "相手局コールサイン"; break;
        case 1: v = english ? "Received exchange" : "受信ナンバー"; break;
        case 2: v = english ? "Sent RST" : "送信RST"; break;
        case 3: v = english ? "Received RST" : "受信RST"; break;
        case 4: v = english ? "My callsign" : "自局コールサイン"; break;
        case 5: v = english ? "Sent exchange" : "送出ナンバー"; break;
        case 6: v = "Remarks"; break;
        case 7: v = english ? "Satellite" : "衛星名"; break;
        case 8: v = english ? "Grid locator" : "グリッドロケータ"; break;
        case 9: v = "JCC/JCG"; break;
        case 20: v = english ? "Rig name" : "リグ名"; break;
        case 21: v = english ? "Cluster name" : "Cluster名"; break;
        case 22: v = english ? "Email address" : "メールアドレス"; break;
        case 23: v = english ? "Cluster command" : "Clusterコマンド"; break;
        case 24: v = english ? "Power code" : "電力コード"; break;
        case 25: v = "Wi-Fi SSID"; break;
        case 26: v = english ? "Wi-Fi password" : "Wi-Fiパスワード"; break;
        case 27: v = english ? "Rig specification" : "リグ仕様"; break;
        case 28: v = "Z-server"; break;
        case 29: v = english ? "Operator name" : "オペレータ名"; break;
        case 40: v = english ? "Contest" : "コンテスト"; break;
        case 41: v = english ? "Cluster2 name" : "Cluster2名"; break;
        case 42: v = english ? "Cluster2 command" : "Cluster2コマンド"; break;
        default: snprintf(dst, dst_size, "#%d", ptr); return;
        }
        strlcpy(dst, v, dst_size);
      };
      auto input_value = [](struct radio *radio) -> const char * {
        const int ptr = radio->ptr_curr;
        if (ptr >= 10 && ptr < 10 + N_CWMSG) return plogw->cw_msg[ptr - 10] + 2;
        if (ptr >= 30 && ptr < 30 + N_CWMSG) return plogw->rtty_msg[ptr - 30] + 2;
        switch (ptr) {
        case 0: return radio->callsign + 2; case 1: return radio->recv_exch + 2;
        case 2: return radio->sent_rst + 2; case 3: return radio->recv_rst + 2;
        case 4: return plogw->my_callsign + 2; case 5: return plogw->sent_exch + 2;
        case 6: return radio->remarks + 2; case 7: return plogw->sat_name + 2;
        case 8: return plogw->grid_locator + 2; case 9: return plogw->jcc + 2;
        case 20: return radio->rig_name + 2; case 21: return plogw->cluster_name + 2;
        case 22: return plogw->email_addr + 2; case 23: return plogw->cluster_cmd + 2;
        case 24: return plogw->power_code + 2; case 25: return plogw->wifi_ssid + 2;
        case 26: return "********"; case 27: return radio->rig_spec_str + 2;
        case 28: return plogw->zserver_name + 2; case 29: return plogw->my_name + 2;
        case 40: return plogw->contest_name + 2; case 41: return plogw->cluster2_name + 2;
        case 42: return plogw->cluster2_cmd + 2; default: return "-";
        }
      };
      auto add_row = [&](const __FlashStringHelper *ja, const __FlashStringHelper *en,
                         const char *value) {
        append("<tr><th>"); append_flash(state->english ? en : ja);
        append("</th><td>"); append_escaped(value); append("</td></tr>");
      };

      while (state->offset >= state->length) {
        reset_pending();
        const bool english = state->english;
        char tmp[96];
        char namebuf[64];

        switch (state->stage++) {
        case 0:
          append("<!doctype html><html lang=\""); append(english ? "en" : "ja");
          append("\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>DVPlogger Status</title><style>body{font-family:sans-serif;margin:20px;max-width:1050px}table{border-collapse:collapse;width:100%;margin-bottom:18px}th,td{border:1px solid #bbb;padding:7px;text-align:left}th{background:#eee}.summary th{width:32%}.radio th,.radio td{white-space:nowrap}.radio td:last-child{white-space:normal}.nav a{margin-right:14px}h2{margin-bottom:6px}</style></head><body><div class=\"nav\"><a href=\"/\">");
          append(english ? "Home" : "ホーム"); append("</a><a href=\"/settings\">");
          append(english ? "Settings" : "設定"); append("</a><a href=\"/status?lang=");
          append(english ? "ja\">日本語" : "en\">English");
          append("</a></div><h1>DVPlogger Status</h1><h2>"); append(english ? "Logger" : "ロガー");
          append("</h2><table class=\"summary\">");
          break;
        case 1: {
          const bool connected = (WiFi.status() == WL_CONNECTED);
          if (connected) snprintf(tmp, sizeof(tmp), "%u.%u.%u.%u", WiFi.localIP()[0], WiFi.localIP()[1], WiFi.localIP()[2], WiFi.localIP()[3]);
          else strlcpy(tmp, "-", sizeof(tmp));
          add_row(F("IPアドレス"), F("IP address"), tmp);
          add_row(F("自局コールサイン"), F("My callsign"), plogw->my_callsign + 2);
          add_row(F("現在のコンテスト"), F("Current contest"), plogw->contest_name + 2);
          add_row(F("コンテスト運用"), F("Contest logging"), plogw->f_off_contest ? (english ? "OFF (OFFCONTEST)" : "OFF（OFFCONTEST）") : (english ? "ON (ONCONTEST)" : "ON（ONCONTEST）"));
          snprintf(tmp, sizeof(tmp), "%d", so2r.focused_radio() + 1); add_row(F("フォーカスRadio"), F("Focused radio"), tmp);
          snprintf(tmp, sizeof(tmp), "%d", so2r.rx() + 1); add_row(F("RX Radio"), F("RX radio"), tmp);
          snprintf(tmp, sizeof(tmp), "%d", so2r.tx() + 1); add_row(F("TX Radio"), F("TX radio"), tmp);
          struct radio *selected = so2r.radio_selected();
          input_name(selected->ptr_curr, namebuf, sizeof(namebuf)); add_row(F("LCD入力欄"), F("LCD input field"), namebuf);
          add_row(F("入力中の内容"), F("Current input"), input_value(selected));
          append("</table><h2>Radio</h2><table class=\"radio\"><tr><th>#</th><th>"); append(english ? "State" : "状態");
          append("</th><th>Rig</th><th>"); append(english ? "Frequency" : "周波数");
          append("</th><th>Mode</th><th>S</th><th>CQ/S&amp;P</th><th>"); append(english ? "LCD input field" : "LCD入力欄"); append("</th></tr>");
          break;
        }
        case 2:
          for (int i = 0; i < N_RADIO; ++i) {
            struct radio *radio = &radio_list[i];
            char statebuf[64];
            strlcpy(statebuf, radio->enabled ? (english ? "Enabled" : "有効") : (english ? "Disabled" : "無効"), sizeof(statebuf));
            if (so2r.focused_radio() == i) strlcat(statebuf, " / Focus", sizeof(statebuf));
            if (so2r.rx() == i) strlcat(statebuf, " / RX", sizeof(statebuf));
            if (so2r.tx() == i) strlcat(statebuf, " / TX", sizeof(statebuf));
            char fbuf[24]; snprintf(fbuf, sizeof(fbuf), "%u.%05u MHz", radio->freq / 100000U, radio->freq % 100000U);
            const char *rig_name = (radio->rig_spec && radio->rig_spec->name) ? radio->rig_spec->name : "-";
            append("<tr><td>"); append_uint(i + 1); append("</td><td>"); append_escaped(statebuf);
            append("</td><td>"); append_escaped(rig_name); append("</td><td>"); append(fbuf);
            append("</td><td>"); append_escaped(radio->opmode); append("</td><td>");
            if (radio->enabled) { snprintf(tmp, sizeof(tmp), "%d", radio->smeter / SMETER_UNIT_DBM); append(tmp); } else append("-");
            append("</td><td>"); append(radio->cq[radio->modetype] ? "CQ" : "S&P"); append("</td><td>");
            input_name(radio->ptr_curr, namebuf, sizeof(namebuf)); append_escaped(namebuf); append("</td></tr>");
          }
          append("</table><h2>Wi-Fi</h2><table class=\"summary\">");
          break;
        case 3: {
          const bool connected = (WiFi.status() == WL_CONNECTED);
          add_row(F("Wi-Fi状態"), F("Wi-Fi status"), connected ? (english ? "Connected" : "接続中") : (english ? "Disconnected" : "未接続"));
          add_row(F("SSID"), F("SSID"), connected ? WiFi.SSID().c_str() : "-");
          if (connected) snprintf(tmp, sizeof(tmp), "%d dBm", WiFi.RSSI()); else strlcpy(tmp, "-", sizeof(tmp)); add_row(F("受信強度"), F("Wi-Fi RSSI"), tmp);
          if (connected) snprintf(tmp, sizeof(tmp), "%u.%u.%u.%u", WiFi.subnetMask()[0], WiFi.subnetMask()[1], WiFi.subnetMask()[2], WiFi.subnetMask()[3]); else strlcpy(tmp, "-", sizeof(tmp)); add_row(F("サブネットマスク"), F("Subnet mask"), tmp);
          if (connected) snprintf(tmp, sizeof(tmp), "%u.%u.%u.%u", WiFi.gatewayIP()[0], WiFi.gatewayIP()[1], WiFi.gatewayIP()[2], WiFi.gatewayIP()[3]); else strlcpy(tmp, "-", sizeof(tmp)); add_row(F("ゲートウェイ"), F("Gateway"), tmp);
          strlcpy(tmp, WiFi.macAddress().c_str(), sizeof(tmp)); add_row(F("MACアドレス"), F("MAC address"), tmp);
          append("</table><h2>"); append(english ? "System" : "システム"); append("</h2><table class=\"summary\">");
          break;
        }
        case 4: {
          snprintf(tmp, sizeof(tmp), "HW%d", JK1DVPLOG_HWVER);
          add_row(F("ハードウェア"), F("Hardware"), tmp);
          add_row(F("ファームウェア"), F("Firmware version"), "v" DVP_RELEASE_VERSION);
          snprintf(tmp, sizeof(tmp), "%s %s", __DATE__, __TIME__);
          add_row(F("ビルド日時"), F("Build date/time"), tmp);
          const uint32_t seconds = millis() / 1000UL;
          snprintf(tmp, sizeof(tmp), "%ud %uh %um %us", (unsigned)(seconds / 86400UL), (unsigned)((seconds / 3600UL) % 24UL), (unsigned)((seconds / 60UL) % 60UL), (unsigned)(seconds % 60UL)); add_row(F("稼働時間"), F("Uptime"), tmp);
          snprintf(tmp, sizeof(tmp), "%u bytes", (unsigned)ESP.getFreeHeap()); add_row(F("空きヒープ"), F("Free heap"), tmp);
          snprintf(tmp, sizeof(tmp), "%u bytes", (unsigned)ESP.getMinFreeHeap()); add_row(F("最小空きヒープ"), F("Minimum free heap"), tmp);
          const size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM), psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM), psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM), psram_min_free = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
          snprintf(tmp, sizeof(tmp), "%u bytes", (unsigned)psram_total); add_row(F("PSRAM総容量"), F("PSRAM total"), tmp);
          add_row(F("メモリ動作モード"), F("Memory mode"), psram_total == 0 ? "LOW (no PSRAM)" : "NORMAL (PSRAM)");
          snprintf(tmp, sizeof(tmp), "%u bytes", (unsigned)psram_free); add_row(F("PSRAM空き"), F("Free PSRAM"), tmp);
          snprintf(tmp, sizeof(tmp), "%u bytes", (unsigned)psram_largest); add_row(F("PSRAM最大連続領域"), F("Largest PSRAM block"), tmp);
          snprintf(tmp, sizeof(tmp), "%u bytes", (unsigned)psram_min_free); add_row(F("PSRAM最小空き"), F("Minimum free PSRAM"), tmp);
          append("</table><p>"); append(english ? "Reload this page to refresh the values." : "表示を更新するにはページを再読み込みしてください。"); append("</p></body></html>");
          break;
        }
        default: return 0;
        }
      }
      const size_t remain = state->length - state->offset;
      const size_t ncopy = std::min(remain, maxLen);
      if (ncopy) { memcpy(buffer, state->pending + state->offset, ncopy); state->offset += ncopy; }
      return ncopy;
    });
  response->addHeader("Cache-Control", "no-store");
  request->send(response);
});

web_server.on("/antenna_status", HTTP_GET, [](AsyncWebServerRequest *request) {
  request->send(200, "application/json", antenna_status_json());
});

web_server.on("/antenna", HTTP_GET, [](AsyncWebServerRequest *request) {
  send_progmem_stream(request, "text/html; charset=utf-8", antenna_page_html, "/antenna");
});

web_server.on("/antenna_config", HTTP_GET, [](AsyncWebServerRequest *request) {
  String out;
  out.reserve(700);
  out += F("{\"enable\":"); out += antenna_control_enable ? F("true") : F("false");
  out += F(",\"host\":\""); out += antenna_host;
  out += F("\",\"port\":"); out += String(antenna_port);
  out += F(",\"pref\":[");
  for (int i=0;i<ANTENNA_PREF_ROWS;i++){if(i)out+=',';out+='\"';out+=antenna_pref[i];out+='\"';}
  out += F("],\"names\":[");
  for (int i=0;i<ANTENNA_MAX_ID;i++){if(i)out+=',';out+='\"';out+=antenna_name[i];out+='\"';}
  out += F("]}");
  request->send(200, "application/json", out);
});

web_server.on("/antenna_config", HTTP_POST, [](AsyncWebServerRequest *request) {
  if (request->hasParam("enable")) antenna_control_enable = request->getParam("enable")->value().toInt() ? 1 : 0;
  if (request->hasParam("host")) strlcpy(antenna_host, request->getParam("host")->value().c_str(), sizeof(antenna_host));
  if (request->hasParam("port")) antenna_port = request->getParam("port")->value().toInt();
  for (int i=0;i<ANTENNA_PREF_ROWS;i++) {
    String key = String("pref") + String(i+1);
    if (request->hasParam(key)) strlcpy(antenna_pref[i], request->getParam(key)->value().c_str(), sizeof(antenna_pref[i]));
  }
  for (int i=0;i<ANTENNA_MAX_ID;i++) {
    String key = String("name") + String(i+1);
    if (request->hasParam(key)) strlcpy(antenna_name[i], request->getParam(key)->value().c_str(), sizeof(antenna_name[i]));
  }
  antenna_settings_changed();
  save_settings("");
  request->send(200, "text/plain", "Saved");
});

web_server.on("/network_services_status", HTTP_GET, [](AsyncWebServerRequest *request) {
  char payload[512];
  snprintf(payload, sizeof(payload),
           "{\"zserver\":{\"auto\":%s,\"connected\":%s,\"state\":\"%s\"},"
           "\"cluster1\":{\"auto\":%s,\"connected\":%s,\"state\":\"%s\"},"
           "\"cluster2\":{\"auto\":%s,\"connected\":%s,\"state\":\"%s\"},"
           "\"ntp\":{\"started\":%s,\"synced\":%s}}",
           get_zserver_auto() ? "true" : "false",
           zserver_is_connected() ? "true" : "false", zserver_connection_state(),
           get_cluster_auto(1) ? "true" : "false",
           cluster_is_connected(1) ? "true" : "false", cluster_connection_state(1),
           get_cluster_auto(2) ? "true" : "false",
           cluster_is_connected(2) ? "true" : "false", cluster_connection_state(2),
           network_ntp_started() ? "true" : "false",
           network_ntp_synced() ? "true" : "false");
  request->send(200, "application/json", payload);
});

web_server.on("/network_service_mode", HTTP_GET, [](AsyncWebServerRequest *request) {
  if (!request->hasParam("service") || !request->hasParam("auto")) {
    request->send(400, "text/plain", "Missing service/auto");
    return;
  }
  const String service = request->getParam("service")->value();
  const int enabled = request->getParam("auto")->value().toInt() ? 1 : 0;
  if (service == "zserver") set_zserver_auto(enabled);
  else if (service == "cluster1") set_cluster_auto(1, enabled);
  else if (service == "cluster2") set_cluster_auto(2, enabled);
  else {
    request->send(400, "text/plain", "Unknown service");
    return;
  }
  save_settings("");
  request->send(200, "text/plain", enabled ? "AUTO" : "OFF");
});

// /op ページ配信
web_server.on("/op", HTTP_GET, [](AsyncWebServerRequest *request) {
  send_progmem_stream(request, "text/html; charset=utf-8", oppage_html, "/op");
});

web_server.on("/op_precheck", HTTP_GET, [](AsyncWebServerRequest *req) {
  if (!req->hasParam("call") || !req->hasParam("radio")) {
    req->send(400, "text/plain", "Missing call/radio"); return;
  }
  const String call = req->getParam("call")->value();
  const String exch = req->hasParam("exch") ? req->getParam("exch")->value() : "";
  const String radio_arg = req->getParam("radio")->value();
  if (radio_arg.length() != 1 || radio_arg[0] < '0' ||
      radio_arg[0] >= '0' + N_RADIO || call.length() < 3 ||
      call.length() > LEN_CALLSIGN || exch.length() > LEN_EXCH) {
    req->send(400, "text/plain", "Invalid precheck"); return;
  }
  for (size_t i = 0; i < call.length(); ++i) {
    char c = call[i];
    if (!(isalnum((unsigned char)c) || c == '/')) {
      req->send(400, "text/plain", "Invalid callsign"); return;
    }
  }
  const int radio = radio_arg[0] - '0';
  OpPrecheck snapshot;
  portENTER_CRITICAL(&s_op_check_mux);
  snapshot = s_op_check;
  portEXIT_CRITICAL(&s_op_check_mux);
  if (snapshot.radio != radio || strcmp(snapshot.call, call.c_str()) ||
      strcmp(snapshot.exch, exch.c_str())) {
    if (snapshot.state == 2) {
      req->send(409, "text/plain", "Busy"); return;
    }
    portENTER_CRITICAL(&s_op_check_mux);
    ++s_op_check.generation;
    strlcpy(s_op_check.call, call.c_str(), sizeof(s_op_check.call));
    strlcpy(s_op_check.exch, exch.c_str(), sizeof(s_op_check.exch));
    s_op_check.radio = radio;
    s_op_check.state = 1;
    s_op_check.queued_at = millis();
    s_op_check.multi = -1;
    portEXIT_CRITICAL(&s_op_check_mux);
    WebUiCommand cmd{};
    cmd.type = WEB_UI_PRECHECK;
    cmd.radio_index = radio;
    if (!enqueue_web_ui(cmd)) {
      portENTER_CRITICAL(&s_op_check_mux);
      s_op_check.state = 4;
      portEXIT_CRITICAL(&s_op_check_mux);
      req->send(503, "text/plain", "Queue full"); return;
    }
    req->send(202, "application/json", "{\"status\":\"checking\"}");
    return;
  }
  char payload[96];
  snprintf(payload, sizeof(payload),
           "{\"status\":\"%s\",\"dupe\":%s,\"multi\":%d}",
           snapshot.state == 3 ? "ready" :
           snapshot.state == 4 ? "unavailable" : "checking",
           snapshot.dupe ? "true" : "false", snapshot.multi);
  req->send(200, "application/json", payload);
});

web_server.on("/rig_key", HTTP_GET, [](AsyncWebServerRequest *req) {
  char response_string[100];
  strcpy(response_string,"");
  if (req->hasParam("keycode")) {
    WebUiCommand cmd{};
    cmd.type=WEB_UI_KEY;
    cmd.value=req->getParam("keycode")->value().toInt();
    cmd.index=req->hasParam("index") ? req->getParam("index")->value().toInt() : -1;
    cmd.radio_index=so2r.focused_radio();
    if (req->hasParam("input0")) normalize_op_cstr(0,cmd.input0,sizeof(cmd.input0),req->getParam("input0")->value());
    if (req->hasParam("input1")) normalize_op_cstr(1,cmd.input1,sizeof(cmd.input1),req->getParam("input1")->value());
    if ((cmd.index==0 || cmd.index==1) && req->hasParam("input0") && req->hasParam("input1")) {
      cmd.type=WEB_UI_ENTER;
      cmd.value=req->hasParam("no_tx") ? req->getParam("no_tx")->value().toInt() : 0;
    }
    if (!enqueue_web_ui(cmd)) { req->send(503,"text/plain","Web UI queue full"); return; }
    req->send(202,"text/plain","Queued");
  } else if (req->hasParam("command")) {

    String command;
    // rig name change
    command = req->getParam("command")->value();
    webLog.print("command:");webLog.println(command);
    if (command == "freq_step") {
      if (!req->hasParam("radio") || !req->hasParam("step")) {
        req->send(400, "text/plain", "Missing radio/step"); return;
      }
      const String radio_arg = req->getParam("radio")->value();
      const String step_arg = req->getParam("step")->value();
      if (radio_arg.length() != 1 || radio_arg[0] < '0' ||
          radio_arg[0] > '0' + N_RADIO - 1 ||
          (step_arg != "-2" && step_arg != "-1" &&
           step_arg != "1" && step_arg != "2")) {
        req->send(400, "text/plain", "Invalid radio/step"); return;
      }
      WebUiCommand cmd{};
      cmd.type = WEB_UI_FREQ_STEP;
      cmd.radio_index = radio_arg[0] - '0';
      cmd.value = step_arg.toInt();
      if (!enqueue_web_ui(cmd)) {
        req->send(503, "text/plain", "Web UI queue full"); return;
      }
      req->send(202, "text/plain", "Frequency step queued");
      return;
    }
    if (command == "cqsp") {
      WebUiCommand cmd{};
      cmd.type = WEB_UI_CQSP_TOGGLE;
      cmd.radio_index = so2r.focused_radio();
      if (req->hasParam("radio")) {
        const int requested_radio = req->getParam("radio")->value().toInt();
        if (requested_radio < 0 || requested_radio >= N_RADIO) {
          req->send(400,"text/plain","Invalid radio");
          return;
        }
        cmd.radio_index = requested_radio;
      }
      if (!enqueue_web_ui(cmd)) { req->send(503,"text/plain","Web UI queue full"); return; }
      req->send(202,"text/plain","CQ/S&P toggle queued");
      return;
    }
    if (command == "cw_send") {
      if (!req->hasParam("value")) { req->send(400,"text/plain","Missing CW / Voice text"); return; }
      WebUiCommand cmd{};
      cmd.type = WEB_UI_CW_SEND;
      cmd.radio_index = so2r.focused_radio();
      if (req->hasParam("radio")) {
        const int requested_radio = req->getParam("radio")->value().toInt();
        if (requested_radio < 0 || requested_radio >= N_RADIO) {
          req->send(400,"text/plain","Invalid radio");
          return;
        }
        cmd.radio_index = requested_radio;
      }
      String value = req->getParam("value")->value();
      value.replace("\r", " ");
      value.replace("\n", " ");
      strlcpy(cmd.input0, value.c_str(), sizeof(cmd.input0));
      if (!enqueue_web_ui(cmd)) { req->send(503,"text/plain","Web UI queue full"); return; }
      req->send(202,"text/plain","CW / Voice queued");
      return;
    }
    if (command == "wpm") {
      if (!req->hasParam("value")) { req->send(400,"text/plain","Missing WPM"); return; }
      WebUiCommand cmd{};
      cmd.type = WEB_UI_WPM_SET;
      cmd.value = req->getParam("value")->value().toInt();
      if (!enqueue_web_ui(cmd)) { req->send(503,"text/plain","Web UI queue full"); return; }
      req->send(202,"text/plain","WPM queued");
      return;
    }
    if (command == "tone_cw") {
      if (!req->hasParam("radio")) { req->send(400,"text/plain","Missing radio"); return; }
      int radio_index = req->getParam("radio")->value().toInt();
      if (radio_index < 0 || radio_index >= N_RADIO) {
        req->send(400,"text/plain","Invalid radio");
        return;
      }
      WebUiCommand cmd{};
      cmd.type = WEB_UI_TONE_CW;
      cmd.radio_index = radio_index;
      if (!enqueue_web_ui(cmd)) { req->send(503,"text/plain","Web UI queue full"); return; }
      req->send(202,"text/plain","Tone CW queued");
      return;
    }
    if (command == "set") {
      if (req->hasParam("index") && req->hasParam("value")) {
	// get index and value
	int idx = req->getParam("index")->value().toInt();
	String value = normalize_op_value(idx, req->getParam("value")->value());
        if ((idx >= 0 && idx <= 5)) {
          WebUiCommand cmd{};
          cmd.type = WEB_UI_SET;
          cmd.index = idx;
          strlcpy(cmd.input0, value.c_str(), sizeof(cmd.input0));
          if (!enqueue_web_ui(cmd)) { req->send(503,"text/plain","Web UI queue full"); return; }
          req->send(202,"text/plain","Queued");
          return;
        }
	switch (idx) {
	case 10: // radio 0 name
	case 11: // radio 1 name
	case 12: // radio 2 name
	  int radio_idx;	  
	  radio_idx=idx-10;
	  if (radio_idx>=0 || radio_idx <= 2) {
	    struct radio *radio ;
	    radio = &radio_list[radio_idx];
	    strncpy(radio->rig_name+2,value.c_str(),LEN_RIG_NAME-1);
	    set_rig_from_name(radio);
	    webLog.print("rig change radio=");webLog.print(radio_idx);
	    webLog.print(" name=");webLog.println(radio->rig_name+2);
	    strcpy(response_string,"OK");
	  }
	  break;
	case 13: // contest name
	  strncpy(plogw->contest_name+2,value.c_str(),LEN_CONTEST_NAME);
          plogw->contest_name[2 + LEN_CONTEST_NAME] = '\0';
          if (is_user_md_contest_name(plogw->contest_name + 2)) {
            start_user_md_contest(plogw->contest_name + 2);
          } else {
	    search_contest_id_from_name();
          }
	  strcpy(response_string,"OK");
	  break;
	}
	value="";
      }
    }
    command="";
    req->send(200, "text/plain",response_string);
  } else {
    req->send(400, "text/plain", "Missing parameter");
  }

});

web_server.on("/control", HTTP_GET, [](AsyncWebServerRequest *request) {
  if (!request->hasParam("type") || !request->hasParam("value")) {
    request->send(400,"text/plain","Missing parameter"); return;
  }
  WebUiCommand cmd{};
  cmd.type=WEB_UI_CONTROL;
  strlcpy(cmd.name,request->getParam("type")->value().c_str(),sizeof(cmd.name));
  String value=request->getParam("value")->value();
  cmd.value=value.toInt();
  strlcpy(cmd.input0,value.c_str(),sizeof(cmd.input0));
  if (!enqueue_web_ui(cmd)) { request->send(503,"text/plain","Web UI queue full"); return; }
  request->send(202,"text/plain","Queued");
});

       
web_server.on("/radio_mode", HTTP_GET, [](AsyncWebServerRequest *req) {
  if (!req->hasParam("mode")) { req->send(400, "text/plain", "Missing mode"); return; }
  const int mode = req->getParam("mode")->value().toInt();
  if (mode != SO2R::RADIO_MODE_SO1R && mode != SO2R::RADIO_MODE_SO2R) {
    req->send(400, "text/plain", "Invalid radio mode"); return;
  }
  if (so2r.sequence_stat() != SO2R::Default) {
    req->send(409, "text/plain", "TX/sequence active"); return;
  }
  for (int i = 0; i < N_RADIO; ++i) {
    if (radio_list[i].ptt_stat != 0) { req->send(409, "text/plain", "PTT active"); return; }
  }
  WebUiCommand cmd{};
  cmd.type = WEB_UI_RADIO_MODE;
  cmd.value = mode;
  if (!enqueue_web_ui(cmd)) { req->send(503, "text/plain", "Web UI queue full"); return; }
  req->send(202, "text/plain", "Queued");
});

web_server.on("/so2r_pair_status", HTTP_GET, [](AsyncWebServerRequest *req) {
  so2r.validate_so2r_pairs();
  char payload[192];
  snprintf(payload, sizeof(payload),
           "{\"enabled\":[%d,%d,%d],\"a\":%d,\"b\":%d}",
           radio_list[0].enabled ? 1 : 0,
           radio_list[1].enabled ? 1 : 0,
           radio_list[2].enabled ? 1 : 0,
           so2r.so2r_pair_a(), so2r.so2r_pair_b());
  req->send(200, "application/json", payload);
});

web_server.on("/so2r_pair", HTTP_GET, [](AsyncWebServerRequest *req) {
  if (!req->hasParam("tx") || !req->hasParam("rx")) {
    req->send(400, "text/plain", "Missing tx or rx");
    return;
  }
  const int tx = req->getParam("tx")->value().toInt();
  const int rx = req->getParam("rx")->value().toInt();
  if (!so2r.set_so2r_pair(tx, rx)) {
    req->send(400, "text/plain", "Invalid or disabled SO2R partner");
    return;
  }
  save_settings("");
  snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
           "SO2R PAIR SET\nR%d <-> R%d\nSaved", tx, rx);
  request_display_update_on_demand();
  request_bandmap_update_on_demand();
  upd_display_info_flash(dp->lcdbuf);
  req->send(200, "text/plain", "Saved");
});

// /op main status: one compact response instead of many /radio_status requests.
web_server.on("/op_status", HTTP_GET, [](AsyncWebServerRequest *req) {
  struct radio *radio = so2r.radio_selected();
  char radio_text[120];
  char web_clock[32];
  format_display_clock(web_clock, sizeof(web_clock), true);
  unsigned int frac = (radio->freq % (1000/FREQ_UNIT))/(10/FREQ_UNIT);
  unsigned int khz = (radio->freq / (1000/FREQ_UNIT)) % 1000;
  snprintf(radio_text, sizeof(radio_text),
           "%-20s Radio:%d %3s Freq:%4d.%03d.%02d Hz Mode:%4s",
           web_clock, radio->rig_idx,
           radio->cq[radio->modetype] == LOG_CQ ? "CQ" : "S&P",
           radio->freq / (1000000/FREQ_UNIT), khz, frac, radio->opmode);
  char payload[512];
  snprintf(payload, sizeof(payload),
           "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%d\t%s\t%d\t1\t%d\t%d\t%d",
           radio->callsign+2, radio->recv_exch+2,
           radio->recv_rst+2, radio->sent_rst+2,
           plogw->sent_exch+2, plogw->my_callsign+2,
           radio_list[0].rig_name+2, radio_list[1].rig_name+2,
           radio_list[2].rig_name+2, plogw->contest_name+2,
           radio_text, plogw->cwbuf_display,
           radio->rig_idx, radio->opmode, radio->bandid, so2r.radio_mode,
           cw_spd, radio->f_tone_keying ? 1 : 0);
  req->send(200, "text/plain", payload);
});

// サーバー側でHTMLの一部（radio状態）を返すエンドポイント
web_server.on("/radio_status", HTTP_GET, [](AsyncWebServerRequest *req) {
  struct radio *radio;  
  radio=so2r.radio_selected();
  char string_buf[100];  
  if (req->hasParam("index")) {
    // indexパラメータに応じて、返す内容を変更
    int index = req->getParam("index")->value().toInt();
    unsigned int tmp1, tmp2;

    switch (index) {
    case 0: // call
      req->send(200, "text/plain", radio->callsign+2);  // 状態をテキストとして返す      
      break;
    case 1: // exch
      req->send(200, "text/plain", radio->recv_exch+2); 
      break;
    case 2: // received rst
      req->send(200, "text/plain", radio->recv_rst+2);  
      break;
    case 3: // sent rst
      req->send(200, "text/plain",radio->sent_rst+2);        
      break;
    case 4: // sent exch
      req->send(200, "text/plain", plogw->sent_exch+2); // this needs to be revised to reflect expanded exchange character
      break;
    case 5: // my_callsign
      req->send(200, "text/plain", plogw->my_callsign+2);              
      break;
    case 6: // rig name (focused radio)
      req->send(200, "text/plain", radio->rig_name+2);
      break;
    case 7: // rig_idx (radio #)
      sprintf(string_buf,"%d",radio->rig_idx);
      req->send(200, "text/plain", string_buf);
      break;
    case 8: // mode
      req->send(200, "text/plain", radio->opmode);
      break;
    case 9: // bandid
      sprintf(string_buf,"%d",radio->bandid);
      req->send(200, "text/plain", string_buf);
      break;
    case 10: // rig_name (radio 0)
      radio=&radio_list[0];
      req->send(200, "text/plain", radio->rig_name+2);
      break;
    case 11: // rig_name (radio 1)
      radio=&radio_list[1];
      req->send(200, "text/plain", radio->rig_name+2);
      break;
    case 12: // rig_name (radio 2)
      radio=&radio_list[2];
      req->send(200, "text/plain", radio->rig_name+2);
      break;
    case 13: // contest_name 
      req->send(200, "text/plain", plogw->contest_name+2);
      break;
    case 98: // cw
      strlcpy(string_buf, plogw->cwbuf_display, sizeof(string_buf));
      req->send(200, "text/plain", string_buf);
      break;
    case 99: // radio
      {
      char web_clock[32];
      format_display_clock(web_clock, sizeof(web_clock), true);
      tmp2= (radio->freq % (1000/FREQ_UNIT))/(10/FREQ_UNIT); // below kHz
      tmp1 = radio->freq / (1000/FREQ_UNIT); 
      tmp1 = tmp1 % 1000 ;  // kHz
      
      sprintf(string_buf,"%-20s Radio:%d %3s Freq:%4d.%03d.%02d Hz Mode:%4s",
	      web_clock,
	      radio->rig_idx,
	      radio->cq[radio->modetype] == LOG_CQ ? "CQ" : "S&P",
	      radio->freq/(1000000/FREQ_UNIT),tmp1,tmp2,
	      radio->opmode);
      req->send(200, "text/plain", string_buf);
      //      req->send(200, "text/plain", "");
      }
      break;
    default:
       req->send(400, "text/plain", "Invalid index parameter");
       break;
    }
  } else {
    req->send(400, "text/plain", "Missing index parameter");
    return;
  }
});

  // 入力受信用API
  web_server.on("/input", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (request->hasParam("call")) {
      String call = request->getParam("call")->value();
      webLog.printf("[AJAX] Received: %s\n", call.c_str());
      request->send(200, "text/plain", "Received: " + call);
    } else {
      request->send(400, "text/plain", "Missing call param");
    }
  });

  // Send a POST request to <IP>/post with a form field message set to <message>
  web_server.on("/post", HTTP_POST, [](AsyncWebServerRequest *request){
    String message;
    if (request->hasParam(PARAM_MESSAGE, true)) {
      message = request->getParam(PARAM_MESSAGE, true)->value();
    } else {
      message = "No message sent";
    }
    request->send(200, "text/plain", "Hello, POST: " + message);
  });


  if (f_low_memory_mode) {
    webLog.println("[WEB] LOWMEM: bandmap snapshots/API disabled");
    web_server.on("/bandmap", HTTP_GET, [](AsyncWebServerRequest *request) {
      request->send(200, "text/html; charset=utf-8",
        "<!doctype html><meta charset='utf-8'><title>DVPlogger low memory</title>"
        "<h2>Bandmap disabled</h2>"
        "<p>This unit has no PSRAM. The Web bandmap is disabled to preserve memory.</p>"
        "<p>LCD bandmap, logging, status and settings remain available.</p>"
        "<p><a href='/'>Home</a> | <a href='/status'>Status</a> | <a href='/settings'>Settings</a></p>");
    });
    web_server.on("/api/bandmap/version", HTTP_GET,
      [](AsyncWebServerRequest *request) {
        request->send(503, "application/json", "{\"ready\":false,\"low_memory\":true}");
      });
  } else {
    setup_web_bandmap_handlers();
  }

  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Headers", "*");

  web_server.onNotFound(notFound);

  // Keep Nearest/Summit available in LOWMEM mode. Measure each handler
  // group separately so its permanent internal-RAM cost is visible.
  web_heap_point("before nearest");
  setupNearestHandler(web_server);
  web_heap_point("after nearest");
  setupNearestSummit(web_server);
  web_heap_point("after summit");
  setupContestPageHandler();
  web_heap_point("after contest handler");
  setupSettingsPageHandler();
  web_heap_point("after settings handler");
  web_heap_point("after web handlers");
  web_server.begin();
  web_heap_point("after web begin");
}

static bool webserver_suspended_for_flash = false;

void suspend_webserver_for_flash() {
  if (webserver_suspended_for_flash) return;
  webserver_suspended_for_flash = true;
  web_server.end();
  // Async callbacks run on another task. Give an in-flight callback a short
  // chance to leave SD before flashersd takes exclusive ownership.
  delay(200);
}

void resume_webserver_after_flash() {
  if (!webserver_suspended_for_flash) return;
  web_server.begin();
  webserver_suspended_for_flash = false;
}
