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
#include <limits.h>
#include "decl.h"
#include "variables.h"
#include "dupechk.h"
#include "contest.h"
#include "ja0_rules.h"
#include "user_contest_md.h"
#include "callhist.h"
#include "qso.h"
#include "satellite.h"
#include "display.h"
#include "multi_process.h"
#include "multi.h"
#include "log.h"
#include "cw_keying.h"
#include "tcp_server.h"
#include "timekeep.h"

#include "FS.h"
#include "SD.h"
//#include "SdFat.h"
#include "sd_files.h"
#include "SPI.h"
//#include "DS3231.h"
#include "zserver.h"
#include "misc.h"
#include "esp_task_wdt.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "so2r.h"
#include "web_server.h"
#include "bandmap.h"


File qsologf;

// Last successfully appended local QSO, independently for each radio.
// No heap allocation, SD lookup, or change to serial counters on retransmit.
struct LastQsoRecall {
  char call[LEN_CALL_STACK_WINDOW + 1];
  char exch[LEN_EXCH + 1];
  int band;
  int mode;
  bool off_contest;
};
static LastQsoRecall last_qso_recall[N_RADIO] = {};

void clear_last_qso_recall() {
  memset(last_qso_recall, 0, sizeof(last_qso_recall));
}

static LastQsoRecall *recall_slot(struct radio *radio) {
  for (int i = 0; i < N_RADIO; ++i)
    if (radio == &radio_list[i]) return &last_qso_recall[i];
  return nullptr;
}

static LastQsoRecall *message_recall_slot(struct radio *radio) {
  LastQsoRecall *last = recall_slot(radio);
  if (!last || radio->callsign[2] || radio->recv_exch[2] ||
      radio->qsodata_loaded || !last->call[0] ||
      last->band != radio->bandid || last->mode != radio->modetype ||
      last->off_contest != (plogw->f_off_contest != 0)) return nullptr;
  return last;
}

char *message_callsign(struct radio *radio) {
  LastQsoRecall *last = message_recall_slot(radio);
  return last ? last->call : radio->callsign + 2;
}

void expand_message_sent_exch(char *out, size_t out_size, struct radio *radio) {
  LastQsoRecall *last = message_recall_slot(radio);
  if (last) strlcpy(out, last->exch, out_size);
  else expand_sent_exch(out, out_size, radio);
}

static void remember_logged_qso(struct radio *radio, const union qso_union_tag &record) {
  LastQsoRecall *last = recall_slot(radio);
  if (!last) return;
  if (radio->qsodata_loaded) {
    memset(last, 0, sizeof(*last));
    return;
  }
  strlcpy(last->call, radio->callsign + 2, sizeof(last->call));
  // QSO.TXT is space padded, not NUL terminated. Copy only the exchange field.
  memcpy(last->exch, record.entry.sentexch, LEN_EXCH);
  size_t n = LEN_EXCH;
  while (n && last->exch[n-1] == ' ') --n;
  last->exch[n] = '\0';
  last->band = radio->bandid;
  last->mode = radio->modetype;
  last->off_contest = plogw->f_off_contest != 0;
}

// QSOID allocator: persistent monotonic sequence per TX number.
// NVS stores a reserved high-water mark, not merely the last used value.
// IDs are reserved in blocks so a sudden power loss can create gaps but can
// never cause a previously issued QSOID to be reused.
static const uint32_t QSOID_SEQ_MAX = 9999;
static const uint32_t QSOID_RESERVE_BLOCK = 64;
static bool qsoid_state_loaded[10] = {false};
static uint32_t qsoid_next_seq[10] = {0};
static uint32_t qsoid_reserved_highwater[10] = {0};
static bool qsoid_log_scan_done[10] = {false};

static bool qsoid_nvs_get(uint8_t tx, uint32_t *value)
{
  if (tx > 9 || !value) return false;
  nvs_handle_t h;
  if (nvs_open("qsoid", NVS_READWRITE, &h) != ESP_OK) return false;
  char key[8];
  snprintf(key, sizeof(key), "tx%u", (unsigned)tx);
  uint32_t v = 0;
  esp_err_t e = nvs_get_u32(h, key, &v);
  nvs_close(h);
  if (e == ESP_ERR_NVS_NOT_FOUND) { *value = 0; return true; }
  if (e != ESP_OK) return false;
  *value = v;
  return true;
}

static bool qsoid_nvs_set(uint8_t tx, uint32_t value)
{
  if (tx > 9) return false;
  nvs_handle_t h;
  if (nvs_open("qsoid", NVS_READWRITE, &h) != ESP_OK) return false;
  char key[8];
  snprintf(key, sizeof(key), "tx%u", (unsigned)tx);
  esp_err_t e = nvs_set_u32(h, key, value);
  if (e == ESP_OK) e = nvs_commit(h);
  nvs_close(h);
  return e == ESP_OK;
}

static bool qsoid_ensure_loaded(uint8_t tx)
{
  if (tx > 9) return false;
  if (qsoid_state_loaded[tx]) return true;
  uint32_t stored = 0;
  if (!qsoid_nvs_get(tx, &stored)) return false;
  if (stored > QSOID_SEQ_MAX) stored = QSOID_SEQ_MAX;
  qsoid_reserved_highwater[tx] = stored;
  qsoid_next_seq[tx] = stored + 1;
  qsoid_state_loaded[tx] = true;
  return true;
}

void qsoid_reconcile_observed(uint8_t tx, uint32_t observed_ss)
{
  if (tx > 9 || observed_ss > QSOID_SEQ_MAX) return;
  if (!qsoid_ensure_loaded(tx)) return;
  qsoid_log_scan_done[tx] = true;
  if (observed_ss <= qsoid_reserved_highwater[tx]) return;

  uint32_t reserve_to = observed_ss + QSOID_RESERVE_BLOCK;
  if (reserve_to > QSOID_SEQ_MAX) reserve_to = QSOID_SEQ_MAX;
  if (!qsoid_nvs_set(tx, reserve_to)) {
    console->printf("QSOID allocator: NVS recovery save failed tx=%u observed=%lu\n",
                    (unsigned)tx, (unsigned long)observed_ss);
    return;
  }
  qsoid_reserved_highwater[tx] = reserve_to;
  if (qsoid_next_seq[tx] <= observed_ss) qsoid_next_seq[tx] = observed_ss + 1;
  console->printf("QSOID allocator recovery: tx=%u log_max=%lu reserved=%lu next=%lu\n",
                  (unsigned)tx, (unsigned long)observed_ss,
                  (unsigned long)reserve_to, (unsigned long)qsoid_next_seq[tx]);
}

uint32_t qsoid_allocate_local()
{
  uint8_t tx = plogw ? (uint8_t)plogw->txnum : 0;
  if (tx > 9 || !qsoid_ensure_loaded(tx)) return 0;
  // On first installation NVS has no reservation yet.  Do not risk reusing
  // an ID from an existing QSO.TXT before the startup MAKEDUPE scan has
  // established its high-water mark.
  if (qsoid_reserved_highwater[tx] == 0 && !qsoid_log_scan_done[tx]) {
    console->printf("QSOID allocator: waiting for MAKEDUPE QSOID scan (tx=%u)\n",
                    (unsigned)tx);
    return 0;
  }
  if (qsoid_next_seq[tx] > QSOID_SEQ_MAX) {
    console->printf("QSOID allocator exhausted for tx=%u (max ss=%lu)\n",
                    (unsigned)tx, (unsigned long)QSOID_SEQ_MAX);
    return 0;
  }
  if (qsoid_next_seq[tx] > qsoid_reserved_highwater[tx]) {
    uint32_t reserve_to = qsoid_next_seq[tx] + QSOID_RESERVE_BLOCK - 1;
    if (reserve_to > QSOID_SEQ_MAX) reserve_to = QSOID_SEQ_MAX;
    // Persist reservation before issuing any ID from it.
    if (!qsoid_nvs_set(tx, reserve_to)) {
      console->printf("QSOID allocator: cannot reserve NVS block tx=%u\n", (unsigned)tx);
      return 0;
    }
    qsoid_reserved_highwater[tx] = reserve_to;
    console->printf("QSOID allocator reserve: tx=%u next=%lu highwater=%lu\n",
                    (unsigned)tx, (unsigned long)qsoid_next_seq[tx],
                    (unsigned long)reserve_to);
  }
  const uint32_t ss = qsoid_next_seq[tx]++;
  return (uint32_t)(tx * 100000000UL + ss * 10000UL + (uint32_t)random(100) * 100UL);
}

static uint32_t makedupe_main_overflow_count = 0;

// MAKEDUPE diagnostics.  These counters describe the MAIN-side QSO.TXT scan
// before anything is sent to SUBCPU, so they can distinguish input-selection
// changes from SUBCPU duplicate-check behavior.
static uint32_t makedupe_diag_run = 0;
static uint32_t makedupe_diag_records = 0;
static uint32_t makedupe_diag_qrecords = 0;
static uint32_t makedupe_diag_nonq = 0;
static uint32_t makedupe_diag_offcontest = 0;
static uint32_t makedupe_diag_no_contest_tag = 0;
static uint32_t makedupe_diag_contest_mismatch = 0;
static uint32_t makedupe_diag_selected = 0;
static uint32_t makedupe_diag_hash = 2166136261UL;  // FNV-1a 32 bit
static int makedupe_diag_start_contest_id = 0;
static unsigned char makedupe_diag_start_mask = 0;
static char makedupe_diag_start_contest[32] = "";

static inline void makedupe_diag_hash_byte(uint8_t v)
{
  makedupe_diag_hash ^= v;
  makedupe_diag_hash *= 16777619UL;
}

static void makedupe_diag_hash_text(const char *p)
{
  if (p == NULL) {
    makedupe_diag_hash_byte(0xff);
    return;
  }
  while (*p) makedupe_diag_hash_byte((uint8_t)*p++);
  makedupe_diag_hash_byte(0);
}

static void makedupe_diag_hash_selected(const union qso_union_tag *record,
                                        unsigned char bandmode)
{
  // Hash exactly the information that forms the MAIN->SUBCPU dupeb payload.
  // Order matters, so equal hashes strongly indicate the same selected input
  // stream was sent in the same order.
  makedupe_diag_hash_text(record->entry.hiscall);
  makedupe_diag_hash_text(record->entry.rcvexch);
  makedupe_diag_hash_byte(bandmode);
  makedupe_diag_hash_byte(0xfe);  // record separator
}

static void makedupe_diag_begin()
{
  makedupe_diag_run++;
  makedupe_diag_records = 0;
  makedupe_diag_qrecords = 0;
  makedupe_diag_nonq = 0;
  makedupe_diag_offcontest = 0;
  makedupe_diag_no_contest_tag = 0;
  makedupe_diag_contest_mismatch = 0;
  makedupe_diag_selected = 0;
  makedupe_diag_hash = 2166136261UL;

  makedupe_diag_start_contest_id = plogw ? plogw->contest_id : -1;
  makedupe_diag_start_mask = plogw ? plogw->mask : 0;
  if (plogw) {
    strncpy(makedupe_diag_start_contest, plogw->contest_name + 2,
            sizeof(makedupe_diag_start_contest) - 1);
    makedupe_diag_start_contest[sizeof(makedupe_diag_start_contest) - 1] = '\0';
  } else {
    strcpy(makedupe_diag_start_contest, "<null>");
  }

  console->printf(
    "MAKEDUPE BEGIN run=%lu contest_id=%d contest=<%s> mask=0x%02X "
    "subcpu_online=%u dupe_at=%d\n",
    (unsigned long)makedupe_diag_run,
    makedupe_diag_start_contest_id,
    makedupe_diag_start_contest,
    (unsigned int)makedupe_diag_start_mask,
    subcpu_online ? 1U : 0U,
    dupechk ? dupechk->dupechk_at : -1);
}

static void makedupe_diag_finish()
{
  const int end_contest_id = plogw ? plogw->contest_id : -1;
  const unsigned int end_mask = plogw ? (unsigned int)plogw->mask : 0U;
  const char *end_contest = plogw ? plogw->contest_name + 2 : "<null>";

  console->printf(
    "MAKEDUPE INPUT run=%lu records=%lu q=%lu nonq=%lu "
    "Cminus=%lu C:none=%lu mismatch=%lu selected=%lu hash=%08lX\n",
    (unsigned long)makedupe_diag_run,
    (unsigned long)makedupe_diag_records,
    (unsigned long)makedupe_diag_qrecords,
    (unsigned long)makedupe_diag_nonq,
    (unsigned long)makedupe_diag_offcontest,
    (unsigned long)makedupe_diag_no_contest_tag,
    (unsigned long)makedupe_diag_contest_mismatch,
    (unsigned long)makedupe_diag_selected,
    (unsigned long)makedupe_diag_hash);

  console->printf(
    "MAKEDUPE STATE run=%lu start[id=%d name=<%s> mask=0x%02X] "
    "end[id=%d name=<%s> mask=0x%02X]\n",
    (unsigned long)makedupe_diag_run,
    makedupe_diag_start_contest_id,
    makedupe_diag_start_contest,
    (unsigned int)makedupe_diag_start_mask,
    end_contest_id, end_contest, end_mask);
}

// QSO.TXT has one persistent writer: qsologf.  Normal logging and Z-server
// merge downloads must both use qso_log_append_record() so two File objects
// can never append to the same file concurrently.
//
// A synchronous SD flush can take long enough to block the keyboard path.
// Normal QSOs therefore keep the existing short deferred flush.  Merge
// downloads are flushed in small batches for throughput, and explicitly at
// merge completion/failure.
static bool qso_log_flush_pending = false;
static uint32_t qso_log_flush_due_ms = 0;
static uint8_t qso_log_merge_unflushed = 0;
static const uint32_t QSO_LOG_FLUSH_DELAY_MS = 250;            // qso logf
static const uint8_t QSO_LOG_MERGE_FLUSH_RECORDS = 16;

bool qso_log_is_open()
{
  return (bool)qsologf;
}

bool open_qso_log_readonly(File *f)
{
  if (f == NULL) return false;
  if (*f) f->close();
  *f = SD.open(qsologfn, FILE_READ);
  return (bool)(*f);
}

void close_qso_log_readonly(File *f)
{
  if (f != NULL && *f) f->close();
}

int read_qso_log_record(File *f, union qso_union_tag *record)
{
  if (f == NULL || record == NULL || !(*f)) return -1;
  return f->read(record->all, sizeof(record->all));
}

size_t qso_log_append_record(const union qso_union_tag *record,
                             qso_log_append_mode mode)
{
  if (record == NULL) return 0;

  // create_new_qso_log() closes/renames QSO.TXT and opens a new persistent
  // append handle.  Recover that same owner handle if it is unexpectedly
  // closed, but never create a second append File object for verification.
  if (!qsologf) {
    qsologf = SD.open(qsologfn, "a+");
    if (!qsologf) {
      if (!plogw->f_console_emu)
        plogw->ostream->println("QSO append: failed to reopen QSO.TXT");
      return 0;
    }
    if (!plogw->f_console_emu)
      plogw->ostream->println("QSO append: reopened QSO.TXT");
  }

  const size_t record_size = sizeof(record->all);
  const size_t written = qsologf.write(record->all, record_size);

  // Never retry a short/failed write: the SD layer may already have committed
  // part or all of the record, and retrying could duplicate a QSO.
  if (written != record_size) {
    if (!plogw->f_console_emu)
      plogw->ostream->printf("QSO append: short write %u/%u\n",
                             (unsigned)written, (unsigned)record_size);
    return written;
  }

  if (mode == QSO_LOG_APPEND_MERGE) {
    if (++qso_log_merge_unflushed >= QSO_LOG_MERGE_FLUSH_RECORDS) {
      qsologf.flush();
      qso_log_merge_unflushed = 0;
    }
  } else {
    qso_log_flush_pending = true;
    qso_log_flush_due_ms = millis() + QSO_LOG_FLUSH_DELAY_MS;
  }

  return written;
}

void qso_log_flush()
{
  if (qsologf) qsologf.flush();
  qso_log_flush_pending = false;
  qso_log_merge_unflushed = 0;
}


struct qso_repair_meta {
  uint32_t hash;
  uint32_t qsoid;
  uint32_t leader;
  uint32_t group_count;
  uint32_t server_count;
  uint8_t qsoid_valid;
  uint8_t server_match;
  uint8_t keep;
  uint8_t reserved;
};

static void qso_repair_fixed_to_cstr(char *dst, size_t dst_size,
                                     const char *src, size_t src_size)
{
  size_t n = src_size;
  while (n > 0 && (src[n - 1] == ' ' || src[n - 1] == '\r' ||
                   src[n - 1] == '\n' || src[n - 1] == '\0')) n--;
  if (n >= dst_size) n = dst_size - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

static bool qso_repair_qsoid_from_remarks(const char *remarks, uint32_t *id)
{
  if (remarks == NULL || id == NULL) return false;
  const char *p = strstr(remarks, "ZQID:");
  if (p == NULL) p = strstr(remarks, "LQID:");
  if (p == NULL) return false;
  p += 5;
  if (*p < '0' || *p > '9') return false;

  char *endp = NULL;
  unsigned long v = strtoul(p, &endp, 10);
  if (endp == p || v == 0 || v > 0xffffffffUL) return false;
  *id = (uint32_t)v;
  return true;
}

static bool qso_repair_get_qsoid(const union qso_union_tag *rec, uint32_t *id)
{
  char seqbuf[sizeof(rec->entry.seqnr) + 1];
  char remarks[sizeof(rec->entry.remarks) + 1];
  char run[3] = {0};
  unsigned int tx = 0, rnd = 0;

  qso_repair_fixed_to_cstr(seqbuf, sizeof(seqbuf), rec->entry.seqnr,
                           sizeof(rec->entry.seqnr));
  qso_repair_fixed_to_cstr(remarks, sizeof(remarks), rec->entry.remarks,
                           sizeof(rec->entry.remarks));

  // Records downloaded from Z-Server may carry the authoritative server
  // QSOID as human-readable Remarks metadata. Prefer it over reconstruction
  // from local seqnr semantics.
  if (qso_repair_qsoid_from_remarks(remarks, id)) return true;

  unsigned long seq = strtoul(seqbuf, NULL, 10);
  if (seq == 0) return false;
  if (sscanf(remarks, "%2s %1u%2u", run, &tx, &rnd) != 3) return false;
  if ((strcmp(run, "CQ") != 0 && strcmp(run, "SP") != 0) || tx > 9 || rnd > 99)
    return false;
  *id = (uint32_t)(tx * 100000000UL + seq * 10000UL + rnd * 100UL);
  return true;
}

bool qsoid_extract_from_record(const union qso_union_tag *rec, uint32_t *id)
{
  if (!rec || !id) return false;
  return qso_repair_get_qsoid(rec, id);
}

static bool qso_repair_server_has(const uint32_t *ids, size_t count, uint32_t id)
{
  size_t lo = 0, hi = count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (ids[mid] == id) return true;
    if (ids[mid] < id) lo = mid + 1; else hi = mid;
  }
  return false;
}

static void qso_repair_normalize(union qso_union_tag *dst,
                                 const union qso_union_tag *src)
{
  memcpy(dst->all, src->all, sizeof(dst->all));
  memset(dst->entry.seqnr, 0, sizeof(dst->entry.seqnr));

  char remarks[sizeof(src->entry.remarks) + 1];
  qso_repair_fixed_to_cstr(remarks, sizeof(remarks), src->entry.remarks,
                           sizeof(src->entry.remarks));
  const char *body = remarks;
  char run[3] = {0};
  unsigned int tx = 0, rnd = 0;
  int used = 0;
  if (sscanf(remarks, "%2s %1u%2u %n", run, &tx, &rnd, &used) >= 3 &&
      (strcmp(run, "CQ") == 0 || strcmp(run, "SP") == 0) &&
      tx <= 9 && rnd <= 99) {
    body = remarks + used;
  }

  // ZQID:<id> is identity metadata, not operator memo content. Ignore it
  // when grouping otherwise-identical QSO records. This also lets repair
  // group old malformed/truncated ZQID records with corrected ones.
  if (!strncmp(body, "ZQID:", 5) || !strncmp(body, "LQID:", 5)) {
    const char *space = strchr(body, ' ');
    body = space ? space + 1 : body + strlen(body);
  }

  memset(dst->entry.remarks, 0, sizeof(dst->entry.remarks));
  strlcpy(dst->entry.remarks, body, sizeof(dst->entry.remarks));
}

static uint32_t qso_repair_hash(const union qso_union_tag *rec)
{
  union qso_union_tag normalized;
  qso_repair_normalize(&normalized, rec);
  uint32_t h = 2166136261UL;
  for (size_t i = 0; i < sizeof(normalized.all); i++) {
    h ^= normalized.all[i];
    h *= 16777619UL;
  }
  return h;
}

static bool qso_repair_same(const union qso_union_tag *a,
                            const union qso_union_tag *b)
{
  union qso_union_tag na, nb;
  qso_repair_normalize(&na, a);
  qso_repair_normalize(&nb, b);
  return memcmp(na.all, nb.all, sizeof(na.all)) == 0;
}

bool repair_qso_log(const uint32_t *server_ids, size_t server_count,
                    struct qso_repair_stats *stats)
{
  if (stats) memset(stats, 0, sizeof(*stats));
  if (!server_ids && server_count != 0) return false;

  File src = SD.open(qsologfn, FILE_READ);
  if (!src) return false;
  const size_t record_size = QSO_RECORD_SIZE;
  const size_t count = src.size() / record_size;
  if (stats) stats->total_records = count;

  struct qso_repair_meta *meta = NULL;
  if (count != 0) {
    meta = (struct qso_repair_meta *)heap_caps_calloc(
        count, sizeof(*meta), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!meta) meta = (struct qso_repair_meta *)calloc(count, sizeof(*meta));
    if (!meta) { src.close(); return false; }
  }

  union qso_union_tag rec, prev;
  bool ok = true;
  for (size_t i = 0; i < count && ok; i++) {
    if (!src.seek(i * record_size) || src.read(rec.all, record_size) != (int)record_size) {
      ok = false;
      break;
    }
    meta[i].hash = qso_repair_hash(&rec);
    meta[i].leader = i;
    meta[i].group_count = 1;
    meta[i].keep = 1;
    meta[i].qsoid_valid = qso_repair_get_qsoid(&rec, &meta[i].qsoid);
    meta[i].server_match = meta[i].qsoid_valid &&
        qso_repair_server_has(server_ids, server_count, meta[i].qsoid);
    meta[i].server_count = meta[i].server_match ? 1 : 0;

    if (rec.entry.type[0] == 'Q') {
      for (size_t j = 0; j < i; j++) {
        if (meta[j].leader != j || meta[j].hash != meta[i].hash) continue;
        if (!src.seek(j * record_size) ||
            src.read(prev.all, record_size) != (int)record_size) {
          ok = false;
          break;
        }
        if (qso_repair_same(&rec, &prev)) {
          meta[i].leader = j;
          meta[j].group_count++;
          if (meta[i].server_match) meta[j].server_count++;
          break;
        }
      }
    }
    if ((i & 15U) == 15U) delay(1);
  }

  if (ok) {
    for (size_t i = 0; i < count; i++) {
      if (meta[i].leader != i || meta[i].group_count <= 1) continue;
      if (stats) stats->duplicate_groups++;
      // If two or more IDs from the same content group already exist on the
      // server, local repair cannot know which server object is authoritative.
      // Keep the complete group and report it; otherwise a following merge
      // would simply download the discarded server duplicate again.
      if (meta[i].server_count >= 2) {
        if (stats) stats->ambiguous_server_groups++;
        for (size_t j = i; j < count; j++) {
          if (meta[j].leader == i || j == i) meta[j].keep = 1;
        }
        continue;
      }

      bool kept_server = false;
      for (size_t j = i; j < count; j++) {
        if (meta[j].leader != i && j != i) continue;
        if (meta[i].server_count == 1) {
          meta[j].keep = meta[j].server_match && !kept_server;
          if (meta[j].keep) kept_server = true;
        } else {
          // No reconstructed ID matches the server. Remove the local copies;
          // a following merge may restore an authoritative server record.
          meta[j].keep = 0;
        }
      }
      if (meta[i].server_count == 0 && stats) stats->groups_restored_by_zmerge++;
    }
  }

  // FAT short-name compatible repair files (8.3 format).
  const char *tmpname = "/QSOTMP.TXT";
  const char *bakname = "/QSOBAK.TXT";
  SD.remove(tmpname);
  File dst;
  if (ok) {
    dst = SD.open(tmpname, FILE_WRITE);
    if (!dst) ok = false;
  }
  if (ok) {
    for (size_t i = 0; i < count; i++) {
      if (!src.seek(i * record_size) ||
          src.read(rec.all, record_size) != (int)record_size) { ok = false; break; }
      if (meta[i].keep) {
        if (dst.write(rec.all, record_size) != record_size) { ok = false; break; }
        if (stats) stats->kept_records++;
      } else if (stats) {
        stats->removed_records++;
      }
      if ((i & 15U) == 15U) delay(1);
    }
  }
  if (dst) { dst.flush(); dst.close(); }
  src.close();
  if (meta) free(meta);
  if (!ok) { SD.remove(tmpname); return false; }

  close_qsolog();
  SD.remove(bakname);
  if (!SD.rename(qsologfn, bakname)) {
    SD.remove(tmpname);
    open_qsolog();
    return false;
  }
  if (!SD.rename(tmpname, qsologfn)) {
    SD.rename(bakname, qsologfn);
    open_qsolog();
    return false;
  }
  open_qsolog();
  return (bool)qsologf;
}

void init_qsofiles() {
  strcpy(qsologfn, "/qso.txt");
  strcpy(callhistfn, "/CALLHIST.TXT");
}

void init_qso() {
  init_qsofiles();
  init_score();
  //  init_dupechk(NMAXQSO,0);
  init_dupechk_maincpu();
  init_callhist();
}


void process_makedupe_multiplier_maincpu(const char *recv_exch, unsigned char bandmode) {
  if (recv_exch == NULL || *recv_exch == '\0') return;

  int bandid = bandmode / 4;
  if (bandid < 1 || bandid >= N_BAND) return;
  if (multi_list.multi[bandid - 1] == NULL) return;

  int len = strlen(recv_exch);
  if ((plogw->multi_type == 1) || (plogw->multi_type == 3) ||
      (plogw->multi_type == 4)) {
    // JARL contest, ACAG, JA8: remove the final class/power character.
    len--;
  }
  if (len < 1) return;

  char multi_exch[10];
  size_t copy_len = min((size_t)len, sizeof(multi_exch) - 1);
  memcpy(multi_exch, recv_exch, copy_len);
  multi_exch[copy_len] = '\0';

  if (verbose & 1) {
    plogw->ostream->print("len=");
    plogw->ostream->print((int)copy_len);
    plogw->ostream->print(" rcvexch:");
    plogw->ostream->println(multi_exch);
  }

  for (int multi = 0; multi < multi_list.n_multi[bandid - 1]; multi++) {
    if (strcmp(multi_list.multi[bandid - 1]->mul[multi], multi_exch) != 0)
      continue;

    if (!multi_worked_get(&multi_list, bandid - 1, multi)) {
      score.nmulti[bandid - 1]++;
      if (verbose & 1) {
        plogw->ostream->print("new multi:");
        plogw->ostream->print(recv_exch);
        plogw->ostream->print(" nmulti=");
        plogw->ostream->println(score.nmulti[bandid - 1]);
      }
    }
    multi_worked_set(&multi_list, bandid - 1, multi, true);
    break;
  }
}

// Match a single serial macro with literal prefix/suffix against the logged
// exchange. Do not interpret a fixed exchange (e.g. a JCC or zone) as a serial.
// Complex templates with other macros are deliberately left to the count fallback.
static int logged_serial_value(const char *pattern, const char *sent) {
  const char *macro = strchr(pattern, '$');
  if (!macro || (macro[1] != 'S' && macro[1] != 'Q') || strchr(macro + 2, '$'))
    return 0;
  const size_t prefix = macro - pattern;
  const size_t suffix = strlen(macro + 2);
  const size_t n = strlen(sent);
  if (n <= prefix + suffix || strncmp(pattern, sent, prefix) != 0 ||
      strcmp(macro + 2, sent + n - suffix) != 0) return 0;
  int value = 0;
  for (size_t i = prefix; i < n - suffix; ++i) {
    const unsigned char c = sent[i];
    if (c < '0' || c > '9') return 0;
    const int digit = c - '0';
    if (value > (INT_MAX - 2 - digit) / 10) return 0;
    value = value * 10 + digit;
  }
  return value;
}

static void restore_contest_serial(const union qso_union_tag *record, int bandid) {
  // Copy fixed fields before parsing; the file format remains unchanged.
  char sent[sizeof(record->entry.sentexch) + 1];
  qso_repair_fixed_to_cstr(sent, sizeof(sent), record->entry.sentexch,
                           sizeof(record->entry.sentexch));
  char raw[LEN_SENT_EXCH_WINDOW + 1];
  strlcpy(raw, plogw->sent_exch + 2, sizeof(raw));
  char pattern[LEN_SENT_EXCH_WINDOW + 1] = {};
  copy_token(pattern, raw, (bandid >= 11 && bandid <= 13) ? 1 : 0, "/,;");
  const int logged = logged_serial_value(pattern, sent);
  // Edited entries may coexist with their original record. They still supply
  // a transmitted high-water mark, but must not consume another serial.
  // If the old exchange cannot be parsed, count it conservatively instead.
  const bool edited = strncmp(record->entry.remarks, "*E ", 3) == 0;
  if (!edited || logged == 0) ++plogw->serial_rebuild_count;
  const int fallback = plogw->serial_rebuild_count + 1;
  if (plogw->serial_next < fallback) plogw->serial_next = fallback;
  if (strstr(pattern, "$S") && plogw->serial_next <= logged)
    plogw->serial_next = logged + 1;
  if (bandid < 1 || bandid > N_BAND) return;
  const int idx = bandid - 1;
  if (!edited || logged == 0) ++plogw->serial_rebuild_band_count[idx];
  const int band_fallback = plogw->serial_rebuild_band_count[idx];
  if (plogw->seqnr_band[idx] < band_fallback) plogw->seqnr_band[idx] = band_fallback;
  if (strstr(pattern, "$Q") && plogw->seqnr_band[idx] < logged)
    plogw->seqnr_band[idx] = logged;
}

void makedupe_qso_entry(const union qso_union_tag *record) {
  // update dupe list from current qso
  // char *call, byte bandid, byte mask)

  // check
  //plogw->ostream->println("makedupe_qso_entry()");

  if (record->entry.type[0] != 'Q') return;

  // Internal log numbering is independent of the transmitted contest serial.
  char seqbuf[sizeof(record->entry.seqnr) + 1];
  qso_repair_fixed_to_cstr(seqbuf, sizeof(seqbuf), record->entry.seqnr,
                           sizeof(record->entry.seqnr));
  if (isdigit((unsigned char)seqbuf[0])) {
    const int number = atoi(seqbuf);
    if (number >= plogw->seqnr && number <= 9999) plogw->seqnr = number + 1;
  }

  // check if we makedupe this entry or not
  // if Remarks contains C:- entry, not do makedupe
  //      ..             C:name and name is not the same as current contest_name, not do makedupe
  char *p;
  char parsed_value[100];
  char tmpbuf[200];
  // QSO.TXT is a fixed-record binary file.  Do not assume an old/corrupt
  // fixed-width remarks field is NUL-terminated; unbounded strcpy() can read
  // beyond the record and make C: selection depend on stack contents.
  size_t remarks_len = sizeof(record->entry.remarks);
  if (remarks_len >= sizeof(tmpbuf)) remarks_len = sizeof(tmpbuf) - 1;
  memcpy(tmpbuf, record->entry.remarks, remarks_len);
  tmpbuf[remarks_len] = '\0';
  uint8_t record_contest_id = current_contest_dupe_id();
  uint8_t record_dupe_mask = plogw->mask;
  const uint8_t active_dupe_id = record_contest_id;
  if (parse_strings(tmpbuf, "C:", parsed_value, sizeof(parsed_value))) {
    p = parsed_value;
    if (strcmp(p,"-")==0) {
      // OFFCONTEST QSOs are never included in MAKEDUPE.
      makedupe_diag_offcontest++;
      if (verbose&4) {
	console->println("off the contest");
      }
      return ;
    } else {
      int tagged_builtin_id = -1;
      for (int ci = 0; ci < contest_definition_count(); ++ci) {
        if (strcasecmp(p, contest_definition_name(ci)) == 0) {
          tagged_builtin_id = contest_definition_id(ci); break;
        }
      }
      record_contest_id = contest_dupe_id_for_name(p, tagged_builtin_id);
      record_dupe_mask = (uint8_t)contest_dupe_mask_for_name(
          p, tagged_builtin_id, plogw->mask);
    }
    // Keep every named contest in the shared DUPE pool.  The contest ID and
    // that contest's own CW/Phone mask travel with the entry; only score and
    // multiplier reconstruction below are limited to the active contest.
    // Filtering here used to empty the other contest whenever MAKEDUPE ran.
  } else {
    // Legacy QSO record without a C: tag.  Current behavior intentionally
    // remains unchanged: it is treated as belonging to the active contest.
    // Count it so the operator can see why an apparently unrelated contest
    // may acquire QSOs after MAKEDUPE.
    makedupe_diag_no_contest_tag++;
  }
  
  // set bandid and modetype according to what is written in the log (needed in dupe checking)
  int bandid, modetype;
  int bandmode;
  bandid = freq2bandid((unsigned long)(atoll(record->entry.freq)/FREQ_UNIT));
  modetype = 0;
  for (int i = 0; i < 4; i++) {
    if (strncmp(record->entry.mode, modetype_str[i], 2) == 0) {
      modetype = i;
      break;
    }
  }
  bandmode = bandmode_param(bandid,modetype);

  // This QSO passed all contest-selection filters and is about to be used for
  // DUPE reconstruction.  Hash the same call/exchange/bandmode tuple sent to
  // SUBCPU (or inserted into MAIN fallback).
  makedupe_diag_selected++;
  makedupe_diag_hash_selected(record, (unsigned char)bandmode);

  // Serial numbers count logged QSOs independently of DUPE acceptance.
  // Keep the active-contest filter and never index outside the band array.
  if (record_contest_id == active_dupe_id) {
    restore_contest_serial(record, bandid);
  } else {
    makedupe_diag_contest_mismatch++;
  }
  
  //  bandmode = bandid * 4 + modetype;
  //plogw->ostream->print("makedupe3");

  // const char *modetype_str[4] = {"*", "CW", "PH", "DG"};
  // plogw->ostream->println("makedupe_qso_entry()");
  bool accepted_qso = false;
  if (dupechk->dupechk_at == 1) {
    // MAKEDUPE bulk mode: the SUBCPU rejects duplicates.  For each accepted
    // QSO it sends bandmode/exchange back, so multiplier accounting uses the
    // same acceptance decision as the QSO count.
    entry_makedupe_subcpu_data_for(record->entry.hiscall,
        record->entry.rcvexch, bandmode, record_contest_id, record_dupe_mask);
  } else {
    const uint8_t saved_contest_id = get_dupechk_contest_id();
    set_dupechk_contest_id(record_contest_id);
    const bool already = dupe_check_nocallhist(record->entry.hiscall,
                                                bandmode, record_dupe_mask);
    set_dupechk_contest_id(saved_contest_id);
    if (!already) {
    if (dupechk->ncallsign < dupechk->nmaxqso) {
      entry_dupechk_data_for(record->entry.hiscall, record->entry.rcvexch,
                             bandmode, record_contest_id);
      contest_stats_record_rebuild(record_contest_id,
                                   (unsigned char)bandmode,
                                   record->entry.rcvexch, record->entry.hiscall);
      accepted_qso = (record_contest_id == active_dupe_id);
    } else {
      makedupe_main_overflow_count++;
    }
    } else if (verbose & 1) {
      plogw->ostream->print(record->entry.hiscall);
      plogw->ostream->println(" already in dupechk");
    }
  }

  // For MAIN-side dupe checking, account the multiplier immediately.
  // In SUBCPU bulk mode this is performed only after a dupebulka response.
  (void)accepted_qso;
  //upd_display_info_contest_settings();
}

void reformat_qso_entry(union qso_union_tag *qso) {
  // reformatting the entry
  // time
  string_trim_right(qso->entry.tm, ' ');
  //    plogw->ostream->print(" T:");
  qso->entry.tm[8] = ' ';  // put a space between date and time


  string_trim_right(qso->entry.seqnr, ' ');
  //plogw->ostream->print("seqnr:");plogw->ostream->print(qso.entry.seqnr);plogw->ostream->println(":");

  string_trim_right(qso->entry.hiscall, ' ');
  string_trim_right(qso->entry.mycall, ' ');
  //plogw->ostream->print(" Callsign:");

  string_trim_right(qso->entry.freq, ' ');
  string_trim_right(qso->entry.opmode, ' ');
  string_trim_right(qso->entry.sentrst, ' ');
  // sent rst
  if (strncmp(qso->entry.mode, "PH", 2) == 0) {
    if (strcmp(qso->entry.sentrst, "599") == 0) {
      // phone but RST
      qso->entry.sentrst[2] = '\0';
    }
  }
  string_trim_right(qso->entry.sentexch, ' ');

  string_trim_right(qso->entry.rcvrst, ' ');
  if (strncmp(qso->entry.mode, "PH", 2) == 0) {
    if (strcmp(qso->entry.rcvrst, "599") == 0) {
      // phone but RST --> remove T
      qso->entry.rcvrst[2] = '\0';
    }
  }

  string_trim_right(qso->entry.rcvexch, ' ');
  string_trim_right(qso->entry.remarks, '\n');
}


// read the previous qso and print
void read_qso_log(int option, Stream *out) {
  if (!out) out = console;
  // seek to the first byte and dump

  int pos, memo_pos;
  int len;
  int ret;
  union qso_union_tag qso_read;
  len = sizeof(qso_read.all);

  pos = qsologf.position();
  memo_pos = pos;

  // pos = pos - len;  // start from the end record
  pos = 0;  // start from the beginning


  int count;
  count = 0;
  int print_count = 0;

  if (option & READQSO_PRINT) {
    if (out) out->printf("[READQSO-MEM] begin free=%u largest=%u min=%u\r\n",
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
  }

  if ((option & READQSO_MAKEDUPE) && dupechk->dupechk_at == 1)
    begin_makedupe_subcpu(plogw->mask);

  while (1) {
    if (!qsologf.seek(pos)) {
      if (!plogw->f_console_emu) out->println("file seek failed");
      goto end;
    }
    //    Serial.print("-");    
    ret = qsologf.read(qso_read.all, len);
    delay(1);
    //    Serial.print("*");
    if (ret != len) {
      //
      if (!plogw->f_console_emu) {
        out->print("qso not read bytes=");
        out->println(ret);
      }
      goto end;
    } else {
      //      out->print("read ");
      //      out->print(ret);
      //      out->println("bytes");
      if (option & READQSO_MAKEDUPE) makedupe_diag_records++;
    } 
    if (option & READQSO_PRINT) {
      sprintf(dp->lcdbuf, "Reading QSO\nRead %d bytes", pos);
      upd_display_info_flash(dp->lcdbuf);
    }
    //    Serial.print("a");
    // check type
    if (qso_read.entry.type[0] != 'Q') {
      if (option & READQSO_MAKEDUPE) makedupe_diag_nonq++;
      // not vaild qso
      if (!plogw->f_console_emu) {
	out->print("type:");		
	out->print(qso_read.entry.type[0]);
	out->print(" all:");			
	out->print((char *)(qso_read.all));	
	out->println(":not valid qso encountered");
      }
      //      goto end; // before finish
      //      skip
      pos = pos + len;
      continue;
    }
    // print content
    //    out->print("Pos:");out->println(pos);
    //    out->println("");

    if (option & READQSO_MAKEDUPE) makedupe_diag_qrecords++;
    reformat_qso_entry(&qso_read);
    //    Serial.print("b");

    // operations

    if (option & READQSO_PRINT) {
      print_qso_entry(&qso_read, out);
      ++print_count;

      // HW1 has no PSRAM and normally reaches READQSO with only a few KB of
      // contiguous heap left.  AsyncTCPBufferedStream copies output chunks
      // with malloc() before sending them.  Do not let READQSO outrun the
      // network sender and fill that queue: periodically flush and yield.
      if (!psramFound() && (print_count & 1) == 0) {
        out->flush();

        const size_t free8 =
            heap_caps_get_free_size(MALLOC_CAP_8BIT);
        const size_t largest8 =
            heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);

        // Under fragmentation pressure give AsyncTCP/Telnet more time to
        // release queued chunks and pbufs.  READQSO is an operator command,
        // so reliability is more important than bulk-print speed.
        if (free8 < 10000 || largest8 < 4096)
          delay(20);
        else
          delay(8);
      }

      if (print_count == 1 || print_count == 10 ||
          print_count == 25 || (print_count % 50) == 0) {
        out->printf("[READQSO-MEM] qso=%d free=%u largest=%u min=%u\r\n",
                    print_count,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                    (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
      }
    }
    if (option & READQSO_MAKEDUPE) {
      makedupe_qso_entry(&qso_read);
      ++count;
      if ((count % 50) == 0) {
        snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
                 "MAKEDUPE\nProcessing...\nQSO %d", count);
        if (dupechk->dupechk_at == 1 && f_mux_transport)
          mux_transport.recv_pkt();
        upd_display_info_flash(dp->lcdbuf);
        if (dupechk->dupechk_at == 1 && f_mux_transport)
          mux_transport.recv_pkt();
      }
      // Drain accepted-QSO notifications while the log is being scanned.
      // Waiting until the end can overflow the MAIN UART/MUX receive buffers.
      if (dupechk->dupechk_at == 1 && f_mux_transport)
        mux_transport.recv_pkt();
    }
    esp_task_wdt_reset();  // WDTをリセット

    //    Serial.print("c");
    pos = pos + len;
  }

end:
  if ((option & READQSO_MAKEDUPE) && dupechk->dupechk_at == 1)
    finish_makedupe_subcpu();

  if (option & READQSO_MAKEDUPE)
    makedupe_diag_finish();

  if (option & READQSO_MAKEDUPE)
    snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
             "MAKEDUPE\nFinished\nQSO %d", count);
  else
    snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
             "Reading QSO\nFinished\nPos=%d", pos);

  upd_display_info_flash(dp->lcdbuf);
  if (option & READQSO_PRINT) {
    out->flush();
    if (!psramFound()) delay(20);
    out->printf("[READQSO-MEM] end qso=%d free=%u largest=%u min=%u\r\n",
                print_count,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
  }
  if (!plogw->f_console_emu) out->println("end of read_qso_log");
  out->print("Pos:");out->println(pos);    
  if (!qsologf.seek(memo_pos)) {
    if (!plogw->f_console_emu) out->println("file seek to end failed");
  }
  delay(300);
  upd_display_info_contest_settings(so2r.radio_selected());
  return;
}

int read_qso_log_to_file() {
  // seek to the first byte and dump

  int pos, memo_pos;
  int len;
  int ret;
  len = sizeof(qso.all);

  pos = qsologf.position();
  memo_pos = pos;


  f = SD.open("/qsomail.txt", FILE_WRITE);

  if (!f) {
    if (!plogw->f_console_emu) plogw->ostream->println("Failed to open file qsomail.txt for writing");
    return 0;
  }

  // pos = pos - len;  // start from the end record
  pos = 0;  // start from the beginning

  int count;
  count = 0;
  plogw->ostream->println("read qso log to file started");
  while (1) {
    if (!plogw->f_console_emu) plogw->ostream->println(pos);
    if (!qsologf.seek(pos)) {
      if (!plogw->f_console_emu) plogw->ostream->println("file seek failed");
      goto end;
    }
    ret = qsologf.read(qso.all, len);
    if (ret != len) {
      //
      if (!plogw->f_console_emu) plogw->ostream->print("qso not read bytes=");
      plogw->ostream->println(ret);
      goto end;
    }

    sprintf(dp->lcdbuf, "Mail QSO Log\nRead %d bytes", pos);
    upd_display_info_flash(dp->lcdbuf);

    // check type
    if (qso.entry.type[0] != 'Q') {
      // not vaild qso
      if (!plogw->f_console_emu) plogw->ostream->println("not valid qso encountered");

      //goto end;
    } else {
      // print content
      //plogw->ostream->print("Pos:");plogw->ostream->print(pos);
      //plogw->ostream->print(" ");

      reformat_qso_entry(&qso);


      // operations

      print_qso_entry_file(&f);
    }
    pos = pos + len;
  }

end:
  f.close();
  if (!plogw->f_console_emu) plogw->ostream->println("end of read_qso_log_to_file");
  if (!qsologf.seek(memo_pos)) {
    if (!plogw->f_console_emu) plogw->ostream->println("file seek to end failed");
    return 0;
  }
  return 1;
}

// qso entry -> radio qso edit buffers fill
void set_qsodata_from_qso_entry() {
  struct radio *radio;
  radio = so2r.radio_selected();
  if (!plogw->f_console_emu) plogw->ostream->println("set_qsodata_from_qso_entry");
  //  strcpy(radio->tm_loaded,"20");
  strcpy(radio->tm_loaded, qso.entry.tm);
  radio->tm_loaded[8] = '-';  // restore '-' between date and time
  long long tmp;
  sscanf(qso.entry.freq, "%lld", &tmp);
  radio->freq_loaded=tmp/FREQ_UNIT;
  sscanf(qso.entry.seqnr, "%d", &radio->seqnr_loaded);
  strcpy(radio->opmode_loaded, qso.entry.opmode);
  //  strcpy(plogw->my_callsign + 2,qso.entry.mycall); // do not load my_callsign
  strcpy(radio->sent_rst + 2, qso.entry.sentrst);
  radio->sent_rst[1] = strlen(radio->sent_rst + 2);
  // Keep the transmitted exchange per radio, without changing the live preset.
  qso_repair_fixed_to_cstr(radio->sent_exch_loaded, sizeof(radio->sent_exch_loaded),
                           qso.entry.sentexch, sizeof(qso.entry.sentexch));
  set_callsign_and_request_dupe(radio, qso.entry.hiscall, true);
  strcpy(radio->recv_rst + 2, qso.entry.rcvrst);
  radio->recv_rst[1] = strlen(radio->recv_rst + 2);

  strcpy(radio->recv_exch + 2, qso.entry.rcvexch);
  radio->recv_exch[1] = strlen(radio->recv_exch + 2);
  strcpy(radio->remarks + 2, qso.entry.remarks);
  radio->remarks[1] = 0;

  // Preserve the original QSOID for edit operations.  New allocation is
  // intentionally skipped while qsodata_loaded is true.
  uint32_t loaded_qsoid = 0;
  if (qsoid_extract_from_record(&qso, &loaded_qsoid))
    plogw->qsoid = loaded_qsoid;
}

void print_qso_entry_file(File *f) {
  // print entry
  f->print("20");
  f->write((uint8_t *)qso.entry.tm, strlen(qso.entry.tm));
  f->print(" ");

  // callsign
  f->write((uint8_t *)qso.entry.hiscall, strlen(qso.entry.hiscall));
  f->print(" ");

  // freq
  unsigned long freq;
  freq = atoll(qso.entry.freq)/FREQ_UNIT; // freq in FREQ_UNIT Hz
  char buf[10];
  dtostrf((float)freq / (1000000/FREQ_UNIT), 5, 1, buf);
  f->print(buf);
  f->print(" ");

  // opmode
  f->write((uint8_t *)qso.entry.opmode, strlen(qso.entry.opmode));
  f->print(" ");

  // check rst in phone

  f->write((uint8_t *)qso.entry.sentrst, strlen(qso.entry.sentrst));
  //plogw->ostream->print(" ");

  // sentexch
  f->write((uint8_t *)qso.entry.sentexch, strlen(qso.entry.sentexch));
  f->print(" ");

  // rcv rst
  f->write((uint8_t *)qso.entry.rcvrst, strlen(qso.entry.rcvrst));
  //plogw->ostream->print(" ");

  // rcvexch
  f->write((uint8_t *)qso.entry.rcvexch, strlen(qso.entry.rcvexch));
  f->print(" ");

  // remarks
  f->write((uint8_t *)qso.entry.remarks, strlen(qso.entry.remarks));
  f->println("");
}


void open_qsolog() {
  // open qsolog
  // appendFile(fs::FS &fs, const char * path, const char * message){
  if (!plogw->f_console_emu) plogw->ostream->printf("Appending to file: %s\n", qsologfn);

  qsologf = SD.open(qsologfn, "a+");

  if (!qsologf) {
    if (!plogw->f_console_emu) plogw->ostream->println("Failed to open file for appending");
    return;
  }
  //    if(qsologf.print("test item")){
  //        plogw->ostream->println("Message appended");
  //    } else {
  //        plogw->ostream->println("Append failed");
  //    }


  //dump_qso_log();

  //    file.close();
}


void close_qsolog() {
  if (qsologf) {
    if (qso_log_flush_pending) {
      qsologf.flush();
      qso_log_flush_pending = false;
    }
    qsologf.close();
    if (verbose&4) 	    console->println("closed qsolog.");
  }
}



enum qso_file_op_state_t {
  QSO_FILE_OP_IDLE = 0,
  QSO_FILE_OP_DIR_OPEN,
  QSO_FILE_OP_DIR_NEXT,
  QSO_FILE_OP_LIST_PREPARE,
  QSO_FILE_OP_LIST_OPEN,
  QSO_FILE_OP_LIST_SCAN_FIRST,
  QSO_FILE_OP_LIST_SCAN_LAST,
  QSO_FILE_OP_SWITCH_VALIDATE,
  QSO_FILE_OP_SWITCH_CLOSE_CURRENT,
  QSO_FILE_OP_SWITCH_RENAME_CURRENT,
  QSO_FILE_OP_SWITCH_OPEN_COPY,
  QSO_FILE_OP_SWITCH_COPY,
  QSO_FILE_OP_SWITCH_PREPARE_REBUILD,
  QSO_FILE_OP_SWITCH_REBUILD,
  QSO_FILE_OP_SWITCH_FINISH,
  QSO_FILE_OP_READ_OPEN,
  QSO_FILE_OP_READ_NEXT,
  QSO_FILE_OP_DUMP_OPEN,
  QSO_FILE_OP_DUMP_NEXT,
  QSO_FILE_OP_ERROR
};

struct qso_file_op_context_t {
  qso_file_op_state_t state;
  int requested_number;
  int scan_number;
  int latest_number;
  int backup_numbers[6];
  int backup_count;
  int backup_index;
  bool directory_for_switch;
  unsigned int directory_entries_seen;
  uint32_t last_progress_ms;
  int saved_number;
  int shown;
  char result_buf[360];
  size_t result_used;
  size_t record_index;
  size_t record_count;
  bool have_first;
  bool have_last;
  bool current_log_saved;
  bool bulk_started;
  char source_name[20];
  char saved_name[20];
  char candidate_name[20];
  char first_tm[18];
  char last_tm[18];
  File file;
  File root;
  File src;
  File dst;
  Stream *out;
  uint32_t started_ms;
  uint32_t next_step_ms;
  size_t bytes_done;
  size_t bytes_total;
  bool dump_backup;
  bool web_export;
  bool web_count_only;
  bool web_make_file;
  char web_contest_filter[40];
};

static qso_file_op_context_t qso_file_op = { QSO_FILE_OP_IDLE };
static struct qso_web_export_info qso_web_export = {};

// READQSO contest filter used only by Web file generation.  No filter means
// every recorded QSO (type=Q) is exported, including C:-.  With a filter,
// explicit C:- and other contest tags are excluded while legacy records
// without C: remain included for compatibility with older logs.
static bool web_readqso_contest_match(const union qso_union_tag *qso,
                                      const char *wanted)
{
  if (!wanted || !*wanted) return true;
  if (!qso) return false;
  const char *p = strstr(qso->entry.remarks, "C:");
  if (!p) return true;  // legacy record without C:
  p += 2;
  char tagged[40];
  size_t n = 0;
  while (*p && *p != ' ' && *p != '\r' && *p != '\n') {
    if (n + 1 < sizeof(tagged)) tagged[n++] = *p;
    ++p;
  }
  tagged[n] = '\0';
  if (n == 0) return true;
  if (strcmp(tagged, "-") == 0) return false;
  return strcasecmp(tagged, wanted) == 0;
}

// Web READQSO uses a two-slot sequential FIFO.  The producer is the normal
// main-loop QSO reader; Web callbacks only ACK and read complete immutable
// slots.  A slot is not reused until the browser ACKs its sequence number, so
// a failed HTTP request can safely retry the same chunk without losing data.
static const size_t QSO_WEB_FIFO_TARGET_BYTES = 4096;
static const size_t QSO_WEB_FIFO_MIN_BYTES = 2048;
static const size_t QSO_WEB_LINE_ROOM = 512;
static const uint32_t QSO_WEB_IDLE_TIMEOUT_MS = 60000UL;

struct qso_web_fifo_slot_t {
  uint8_t *data;
  size_t len;
  size_t read_off;
  uint32_t sequence;
  bool ready;
  bool acked;
  uint16_t inflight;
  bool eof;
};

struct qso_web_fifo_t {
  uint8_t *storage;
  size_t slot_capacity;
  qso_web_fifo_slot_t slot[2];
  int write_slot;
  uint32_t sequence_next;
  uint32_t last_access_ms;
  bool source_eof;
  bool final_ack_received;
  bool retire_pending;
};

static qso_web_fifo_t qso_web_fifo = {};
static portMUX_TYPE qso_web_fifo_mux = portMUX_INITIALIZER_UNLOCKED;

static bool qso_web_fifo_try_free()
{
  if (!qso_web_fifo.storage) {
    memset(&qso_web_fifo, 0, sizeof(qso_web_fifo));
    qso_web_fifo.write_slot = -1;
    return true;
  }
  bool busy = false;
  portENTER_CRITICAL(&qso_web_fifo_mux);
  for (int i = 0; i < 2; ++i)
    if (qso_web_fifo.slot[i].inflight != 0) busy = true;
  if (busy) qso_web_fifo.retire_pending = true;
  portEXIT_CRITICAL(&qso_web_fifo_mux);
  if (busy) return false;
  free(qso_web_fifo.storage);
  memset(&qso_web_fifo, 0, sizeof(qso_web_fifo));
  qso_web_fifo.write_slot = -1;
  return true;
}

static bool qso_web_fifo_alloc()
{
  if (!qso_web_fifo_try_free()) return false;
  size_t total = QSO_WEB_FIFO_TARGET_BYTES;
  uint8_t *mem = (uint8_t *)heap_caps_malloc(total,
                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!mem) mem = (uint8_t *)heap_caps_malloc(total, MALLOC_CAP_8BIT);
  if (!mem) {
    total = QSO_WEB_FIFO_MIN_BYTES;
    mem = (uint8_t *)heap_caps_malloc(total, MALLOC_CAP_8BIT);
  }
  if (!mem) return false;
  qso_web_fifo.storage = mem;
  qso_web_fifo.slot_capacity = total / 2;
  for (int i = 0; i < 2; ++i) {
    qso_web_fifo.slot[i].data = mem + i * qso_web_fifo.slot_capacity;
    qso_web_fifo.slot[i].len = 0;
    qso_web_fifo.slot[i].read_off = 0;
    qso_web_fifo.slot[i].sequence = 0;
    qso_web_fifo.slot[i].ready = false;
    qso_web_fifo.slot[i].acked = false;
    qso_web_fifo.slot[i].inflight = 0;
    qso_web_fifo.slot[i].eof = false;
  }
  qso_web_fifo.write_slot = 0;
  qso_web_fifo.sequence_next = 1;
  qso_web_fifo.last_access_ms = millis();
  return true;
}

static int qso_web_fifo_find_free_slot()
{
  for (int i = 0; i < 2; ++i)
    if (!qso_web_fifo.slot[i].ready && qso_web_fifo.slot[i].len == 0) return i;
  return -1;
}

static bool qso_web_fifo_publish_slot(int idx, bool eof)
{
  if (idx < 0 || idx > 1) return false;
  qso_web_fifo_slot_t &slot = qso_web_fifo.slot[idx];
  if (slot.ready || slot.len == 0) return false;
  portENTER_CRITICAL(&qso_web_fifo_mux);
  slot.sequence = qso_web_fifo.sequence_next++;
  slot.read_off = 0;
  slot.eof = eof;
  slot.acked = false;
  slot.inflight = 0;
  slot.ready = true;
  portEXIT_CRITICAL(&qso_web_fifo_mux);
  qso_web_fifo.write_slot = qso_web_fifo_find_free_slot();
  return true;
}

static void close_qso_file_op_files() {
  if (qso_file_op.file) qso_file_op.file.close();
  if (qso_file_op.root) qso_file_op.root.close();
  if (qso_file_op.src) qso_file_op.src.close();
  if (qso_file_op.dst) qso_file_op.dst.close();
}

static void reset_qso_file_op_context() {
  close_qso_file_op_files();
  qso_file_op.state = QSO_FILE_OP_IDLE;
  qso_file_op.requested_number = 0;
  qso_file_op.scan_number = 0;
  qso_file_op.latest_number = -1;
  qso_file_op.saved_number = -1;
  for (int i = 0; i < 6; ++i) qso_file_op.backup_numbers[i] = -1;
  qso_file_op.backup_count = 0;
  qso_file_op.backup_index = 0;
  qso_file_op.directory_for_switch = false;
  qso_file_op.directory_entries_seen = 0;
  qso_file_op.last_progress_ms = 0;
  qso_file_op.shown = 0;
  qso_file_op.result_buf[0] = '\0';
  qso_file_op.result_used = 0;
  qso_file_op.record_index = 0;
  qso_file_op.record_count = 0;
  qso_file_op.have_first = false;
  qso_file_op.have_last = false;
  qso_file_op.current_log_saved = false;
  qso_file_op.bulk_started = false;
  qso_file_op.source_name[0] = '\0';
  qso_file_op.saved_name[0] = '\0';
  qso_file_op.candidate_name[0] = '\0';
  qso_file_op.first_tm[0] = '\0';
  qso_file_op.last_tm[0] = '\0';
  qso_file_op.out = nullptr;
  qso_file_op.started_ms = 0;
  qso_file_op.next_step_ms = 0;
  qso_file_op.bytes_done = 0;
  qso_file_op.bytes_total = 0;
  qso_file_op.dump_backup = false;
  qso_file_op.web_export = false;
  qso_file_op.web_count_only = false;
  qso_file_op.web_make_file = false;
}


static void finish_qso_file_op() {
  reset_qso_file_op_context();
}

static void fail_qso_file_op(const char *message) {
  close_qso_file_op_files();
  if (qso_file_op.bulk_started) {
    finish_makedupe_subcpu();
    qso_file_op.bulk_started = false;
  }

  if (qso_file_op.current_log_saved) {
    SD.remove(qsologfn);
    SD.rename(qso_file_op.saved_name, qsologfn);
    qso_file_op.current_log_saved = false;
  }
  open_qsolog();
  char display_buf[96];
  snprintf(display_buf, sizeof(display_buf), "QSO file error\n%.40s", message);
  upd_display_info_flash(display_buf);
  reset_qso_file_op_context();
}


static int qsobak_number_from_name(const char *name) {
  if (name == NULL) return -1;
  const char *base = strrchr(name, '/');
  base = base ? base + 1 : name;
  if (strncasecmp(base, "qsobak.", 7) != 0) return -1;
  if (!isdigit((unsigned char)base[7]) ||
      !isdigit((unsigned char)base[8]) ||
      !isdigit((unsigned char)base[9]) || base[10] != '\0') return -1;
  return (base[7] - '0') * 100 + (base[8] - '0') * 10 + (base[9] - '0');
}

static void remember_qsobak_number(int number) {
  if (number < 0 || number > 999) return;
  int pos = 0;
  while (pos < qso_file_op.backup_count &&
         qso_file_op.backup_numbers[pos] > number) pos++;
  if (pos < qso_file_op.backup_count &&
      qso_file_op.backup_numbers[pos] == number) return;
  int limit = qso_file_op.backup_count < 6 ? qso_file_op.backup_count : 5;
  for (int i = limit; i > pos; --i)
    qso_file_op.backup_numbers[i] = qso_file_op.backup_numbers[i - 1];
  if (pos < 6) {
    qso_file_op.backup_numbers[pos] = number;
    if (qso_file_op.backup_count < 6) qso_file_op.backup_count++;
  }
}

static void show_qso_file_op_progress(bool force) {
  uint32_t now = millis();
  if (!force && (uint32_t)(now - qso_file_op.last_progress_ms) < 500) return;
  qso_file_op.last_progress_ms = now;

  char progress[96];
  switch (qso_file_op.state) {
    case QSO_FILE_OP_DIR_OPEN:
      snprintf(progress, sizeof(progress),
               "%s\nOpening SD directory",
               qso_file_op.directory_for_switch ? "SWITCHLOG" : "LISTQSOFILE");
      break;
    case QSO_FILE_OP_DIR_NEXT:
      snprintf(progress, sizeof(progress),
               "%s\nDirectory scan: %u\nQSOBAK found: %d",
               qso_file_op.directory_for_switch ? "SWITCHLOG" : "LISTQSOFILE",
               qso_file_op.directory_entries_seen,
               qso_file_op.directory_for_switch ?
                 (qso_file_op.latest_number >= 0 ? 1 : 0) : qso_file_op.backup_count);
      break;
    case QSO_FILE_OP_LIST_PREPARE:
    case QSO_FILE_OP_LIST_OPEN:
      snprintf(progress, sizeof(progress),
               "LISTQSOFILE\nOpening %03d\n%d/6 displayed",
               qso_file_op.scan_number, qso_file_op.shown);
      break;
    case QSO_FILE_OP_LIST_SCAN_FIRST:
      snprintf(progress, sizeof(progress),
               "LISTQSOFILE %03d\nFirst QSO %u/%u\n%d/6 displayed",
               qso_file_op.scan_number,
               (unsigned int)qso_file_op.record_index,
               (unsigned int)qso_file_op.record_count,
               qso_file_op.shown);
      break;
    case QSO_FILE_OP_LIST_SCAN_LAST:
      snprintf(progress, sizeof(progress),
               "LISTQSOFILE %03d\nLast QSO %u/%u\n%d/6 displayed",
               qso_file_op.scan_number,
               (unsigned int)qso_file_op.record_index,
               (unsigned int)qso_file_op.record_count,
               qso_file_op.shown);
      break;
    case QSO_FILE_OP_SWITCH_VALIDATE:
      snprintf(progress, sizeof(progress), "SWITCHLOG%03d\nChecking source",
               qso_file_op.requested_number);
      break;
    case QSO_FILE_OP_SWITCH_CLOSE_CURRENT:
    case QSO_FILE_OP_SWITCH_RENAME_CURRENT:
      snprintf(progress, sizeof(progress), "SWITCHLOG%03d\nSaving current log",
               qso_file_op.requested_number);
      break;
    case QSO_FILE_OP_SWITCH_OPEN_COPY:
    case QSO_FILE_OP_SWITCH_COPY:
      snprintf(progress, sizeof(progress), "SWITCHLOG%03d\nCopying QSO log",
               qso_file_op.requested_number);
      break;
    case QSO_FILE_OP_SWITCH_PREPARE_REBUILD:
    case QSO_FILE_OP_SWITCH_REBUILD:
      snprintf(progress, sizeof(progress),
               "SWITCHLOG%03d\nRebuild %u/%u",
               qso_file_op.requested_number,
               (unsigned int)qso_file_op.record_index,
               (unsigned int)qso_file_op.record_count);
      break;
    case QSO_FILE_OP_SWITCH_FINISH:
      snprintf(progress, sizeof(progress), "SWITCHLOG%03d\nFinishing",
               qso_file_op.requested_number);
      break;
    case QSO_FILE_OP_READ_OPEN:
      snprintf(progress, sizeof(progress), "READQSO\nOpening QSO log");
      break;
    case QSO_FILE_OP_READ_NEXT:
      snprintf(progress, sizeof(progress),
               "READQSO\nQSO %u/%u\nq: cancel",
               (unsigned int)qso_file_op.record_index,
               (unsigned int)qso_file_op.record_count);
      break;
    case QSO_FILE_OP_DUMP_OPEN:
      snprintf(progress, sizeof(progress), "DUMPQSO\nOpening QSO log");
      break;
    case QSO_FILE_OP_DUMP_NEXT:
      snprintf(progress, sizeof(progress),
               "DUMPQSO%s\n%u/%u bytes\nq: cancel",
               qso_file_op.dump_backup ? " BAK" : "",
               (unsigned int)qso_file_op.bytes_done,
               (unsigned int)qso_file_op.bytes_total);
      break;
    default:
      return;
  }
  upd_display_info_flash(progress);
}

static void append_qso_backup_line(int number) {
  char line[32];
  char first_date[9];
  char first_hour[3];
  char last_day[3];
  char last_hour[3];

  memcpy(first_date, qso_file_op.first_tm, 8);
  first_date[8] = '\0';
  memcpy(first_hour, qso_file_op.first_tm + 9, 2);
  first_hour[2] = '\0';
  memcpy(last_day, qso_file_op.last_tm + 6, 2);
  last_day[2] = '\0';
  memcpy(last_hour, qso_file_op.last_tm + 9, 2);
  last_hour[2] = '\0';

  snprintf(line, sizeof(line), "%03d %s %s-%s %s",
           number, first_date, first_hour, last_day, last_hour);
  int nw = snprintf(qso_file_op.result_buf + qso_file_op.result_used,
                    sizeof(qso_file_op.result_buf) - qso_file_op.result_used,
                    "%s%s", qso_file_op.shown ? "\n" : "", line);
  if (nw > 0 &&
      (size_t)nw < sizeof(qso_file_op.result_buf) - qso_file_op.result_used) {
    qso_file_op.result_used += (size_t)nw;
    qso_file_op.shown++;
  }
}


static volatile bool pending_makedupe_rebuild = false;
static uint8_t active_makedupe_contest_id = 0;
static uint32_t makedupe_open_retry_ms = 0;

struct makedupe_rebuild_context {
  bool active;
  bool waiting_subcpu_finish;
  int pos;
  int count;
  int len;
  uint32_t started_ms;
  uint32_t next_record_ms;
  uint32_t qsoid_observed_max_ss;
};

static struct makedupe_rebuild_context makedupe_rebuild = {};
static File makedupe_rebuild_file;

void request_makedupe_rebuild()
{
  if (verbose & 16384) {
    console->printf("[DUPE-TRACE] REBUILD-REQ pending=%u active=%u current_cid=%u active_cid=%u ms=%lu\n",
                    pending_makedupe_rebuild ? 1U : 0U,
                    makedupe_rebuild.active ? 1U : 0U,
                    (unsigned)current_contest_dupe_id(),
                    (unsigned)active_makedupe_contest_id,
                    (unsigned long)millis());
  }
  // Startup and contest restoration can request the same rebuild through
  // several paths.  A request made while a complete rebuild is already in
  // progress must not schedule a second reset immediately afterward.  Keep a
  // genuinely different contest request, however, so an operator contest
  // switch during a rebuild is not lost.
  if (pending_makedupe_rebuild) return;
  if (makedupe_rebuild.active) {
    if (current_contest_dupe_id() != active_makedupe_contest_id)
      pending_makedupe_rebuild = true;
    return;
  }
  pending_makedupe_rebuild = true;
}

bool qso_file_operation_busy()
{
  return qso_file_op.state != QSO_FILE_OP_IDLE;
}

bool qso_stream_job_busy()
{
  return qso_file_op.state == QSO_FILE_OP_READ_OPEN ||
         qso_file_op.state == QSO_FILE_OP_READ_NEXT ||
         qso_file_op.state == QSO_FILE_OP_DUMP_OPEN ||
         qso_file_op.state == QSO_FILE_OP_DUMP_NEXT;
}

static bool start_qso_stream_job(qso_file_op_state_t state, Stream *out)
{
  if (qso_file_op.state != QSO_FILE_OP_IDLE) {
    if (!out) out = console;
    out->println("QSO file operation already in progress");
    upd_display_info_flash("QSO file operation\nin progress");
    return false;
  }
  reset_qso_file_op_context();
  qso_file_op.state = state;
  qso_file_op.out = out ? out : console;
  qso_file_op.started_ms = millis();
  qso_file_op.next_step_ms = qso_file_op.started_ms;
  show_qso_file_op_progress(true);
  return true;
}

bool start_read_qso_job(Stream *out)
{
  return start_qso_stream_job(QSO_FILE_OP_READ_OPEN, out);
}

void get_read_qso_web_export_info(struct qso_web_export_info *info)
{
  if (!info) return;
  *info = qso_web_export;
  if (info->active) info->elapsed_ms = millis() - qso_file_op.started_ms;
  bool any_ready = false;
  uint32_t next_seq = 0;
  portENTER_CRITICAL(&qso_web_fifo_mux);
  for (int i = 0; i < 2; ++i) {
    if (qso_web_fifo.slot[i].ready) {
      any_ready = true;
      if (next_seq == 0 || qso_web_fifo.slot[i].sequence < next_seq)
        next_seq = qso_web_fifo.slot[i].sequence;
    }
  }
  portEXIT_CRITICAL(&qso_web_fifo_mux);
  info->chunk_ready = any_ready;
  info->next_sequence = next_seq;
}

void touch_read_qso_web_job()
{
  qso_web_fifo.last_access_ms = millis();
}

bool ack_read_qso_web_chunk(uint32_t sequence)
{
  if (!sequence) return true;
  bool matched = false;
  bool was_eof = false;
  bool final_now = false;
  portENTER_CRITICAL(&qso_web_fifo_mux);
  for (int i = 0; i < 2; ++i) {
    qso_web_fifo_slot_t &slot = qso_web_fifo.slot[i];
    if ((slot.ready || slot.acked) && slot.sequence == sequence) {
      was_eof = slot.eof;
      slot.ready = false;       // never serve this sequence again after ACK
      slot.acked = true;
      if (slot.inflight == 0) {
        final_now = was_eof;
        slot.acked = false;
        slot.eof = false;
        slot.sequence = 0;
        slot.len = 0;
        slot.read_off = 0;
      }
      matched = true;
      break;
    }
  }
  portEXIT_CRITICAL(&qso_web_fifo_mux);
  if (matched) {
    qso_web_fifo.last_access_ms = millis();
    if (qso_web_fifo.write_slot < 0)
      qso_web_fifo.write_slot = qso_web_fifo_find_free_slot();
    if (final_now) qso_web_fifo.final_ack_received = true;
  }
  return matched;
}

bool acquire_read_qso_web_chunk(const uint8_t **data, size_t *len,
                                uint32_t *sequence, bool *eof)
{
  if (!data || !len || !sequence || !eof) return false;
  int best = -1;
  uint32_t best_seq = 0;
  portENTER_CRITICAL(&qso_web_fifo_mux);
  for (int i = 0; i < 2; ++i) {
    if (!qso_web_fifo.slot[i].ready || qso_web_fifo.slot[i].acked) continue;
    if (best < 0 || qso_web_fifo.slot[i].sequence < best_seq) {
      best = i;
      best_seq = qso_web_fifo.slot[i].sequence;
    }
  }
  if (best >= 0) {
    qso_web_fifo.slot[best].inflight++;
    *data = qso_web_fifo.slot[best].data;
    *len = qso_web_fifo.slot[best].len;
    *sequence = qso_web_fifo.slot[best].sequence;
    *eof = qso_web_fifo.slot[best].eof;
  }
  portEXIT_CRITICAL(&qso_web_fifo_mux);
  if (best >= 0) {
    qso_web_fifo.last_access_ms = millis();
    return true;
  }
  return false;
}

void release_read_qso_web_chunk(uint32_t sequence)
{
  if (!sequence) return;
  bool final_now = false;
  portENTER_CRITICAL(&qso_web_fifo_mux);
  for (int i = 0; i < 2; ++i) {
    qso_web_fifo_slot_t &slot = qso_web_fifo.slot[i];
    if (slot.sequence != sequence) continue;
    if (slot.inflight > 0) slot.inflight--;
    if (slot.acked && slot.inflight == 0) {
      final_now = slot.eof;
      slot.acked = false;
      slot.eof = false;
      slot.sequence = 0;
      slot.len = 0;
      slot.read_off = 0;
    }
    break;
  }
  portEXIT_CRITICAL(&qso_web_fifo_mux);
  if (final_now) qso_web_fifo.final_ack_received = true;
  if (qso_web_fifo.write_slot < 0)
    qso_web_fifo.write_slot = qso_web_fifo_find_free_slot();
  if (qso_web_fifo.retire_pending) qso_web_fifo_try_free();
}

// Consumer for a single long HTTP response.  The main-loop producer owns
// QSO.TXT and fills immutable ready slots sequentially.  This function never
// reads/seeks the source file; it only drains the oldest ready FIFO slot.
// A temporary empty FIFO is NOT EOF: callers should return RESPONSE_TRY_AGAIN.
size_t pull_read_qso_web_stream(uint8_t *dst, size_t max_len, bool *eof)
{
  if (eof) *eof = false;
  if (!dst || max_len == 0) return 0;

  int best = -1;
  uint32_t best_seq = 0;
  const uint8_t *src = nullptr;
  size_t off = 0;
  size_t n = 0;

  // Ready slots are immutable while published.  Mark one inflight while the
  // bytes are copied so legacy /next ACK handling cannot recycle it under us.
  portENTER_CRITICAL(&qso_web_fifo_mux);
  for (int i = 0; i < 2; ++i) {
    qso_web_fifo_slot_t &slot = qso_web_fifo.slot[i];
    if (!slot.ready || slot.acked || slot.read_off >= slot.len) continue;
    if (best < 0 || slot.sequence < best_seq) {
      best = i;
      best_seq = slot.sequence;
    }
  }
  if (best >= 0) {
    qso_web_fifo_slot_t &slot = qso_web_fifo.slot[best];
    off = slot.read_off;
    n = slot.len - off;
    if (n > max_len) n = max_len;
    src = slot.data + off;
    slot.inflight++;
  }
  portEXIT_CRITICAL(&qso_web_fifo_mux);

  if (best < 0) {
    // No published bytes right now.  This is true EOF only after the producer
    // has reached source EOF and every published slot has been drained.
    bool any_ready = false;
    bool source_eof = false;
    portENTER_CRITICAL(&qso_web_fifo_mux);
    source_eof = qso_web_fifo.source_eof;
    for (int i = 0; i < 2; ++i)
      if (qso_web_fifo.slot[i].ready &&
          qso_web_fifo.slot[i].read_off < qso_web_fifo.slot[i].len)
        any_ready = true;
    portEXIT_CRITICAL(&qso_web_fifo_mux);
    if (eof) *eof = source_eof && !any_ready;
    qso_web_fifo.last_access_ms = millis();
    return 0;
  }

  memcpy(dst, src, n);

  bool final_now = false;
  portENTER_CRITICAL(&qso_web_fifo_mux);
  qso_web_fifo_slot_t &slot = qso_web_fifo.slot[best];
  // The inflight marker guarantees this sequence cannot have been recycled.
  if (slot.sequence == best_seq) {
    slot.read_off += n;
    if (slot.inflight > 0) slot.inflight--;
    if (slot.read_off >= slot.len) {
      final_now = slot.eof;
      slot.ready = false;
      slot.acked = false;
      slot.eof = false;
      slot.sequence = 0;
      slot.len = 0;
      slot.read_off = 0;
    }
  }
  portEXIT_CRITICAL(&qso_web_fifo_mux);

  if (final_now) qso_web_fifo.final_ack_received = true;
  if (qso_web_fifo.write_slot < 0)
    qso_web_fifo.write_slot = qso_web_fifo_find_free_slot();
  qso_web_fifo.last_access_ms = millis();
  if (eof && final_now) *eof = true;
  return n;
}

bool start_read_qso_web_job(const char *numstr)
{
  if (qso_file_op.state != QSO_FILE_OP_IDLE) return false;

  reset_qso_file_op_context();
  qso_web_fifo_try_free();
  memset(&qso_web_export, 0, sizeof(qso_web_export));
  if (!qso_web_fifo_alloc()) {
    qso_web_export.failed = true;
    console->println("WEB READQSO: cannot allocate sequential FIFO");
    return false;
  }

  if (numstr && *numstr) {
    char *endp = nullptr;
    long n = strtol(numstr, &endp, 10);
    if (endp == numstr || *endp != '\0' || n < 0 || n > 999) {
      qso_web_fifo_try_free();
      qso_web_export.failed = true;
      return false;
    }
    snprintf(qso_file_op.source_name, sizeof(qso_file_op.source_name),
             "/qsobak.%03ld", n);
    if (!SD.exists(qso_file_op.source_name)) {
      qso_web_fifo_try_free();
      qso_web_export.failed = true;
      return false;
    }
  }

  qso_file_op.web_export = true;
  qso_file_op.out = nullptr;
  qso_file_op.started_ms = millis();
  qso_file_op.next_step_ms = qso_file_op.started_ms;
  qso_file_op.state = QSO_FILE_OP_READ_OPEN;
  qso_web_export.active = true;
  qso_web_export.complete = false;
  qso_web_export.failed = false;
  qso_web_export.cancelled = false;
  qso_web_fifo.last_access_ms = millis();
  show_qso_file_op_progress(true);
  console->printf("WEB READQSO sequential job started fifo=%u x 2 bytes\n",
                  (unsigned)qso_web_fifo.slot_capacity);
  return true;
}

bool start_read_qso_web_file_job(const char *numstr, const char *conteststr)
{
  if (qso_file_op.state != QSO_FILE_OP_IDLE) return false;

  reset_qso_file_op_context();
  memset(&qso_web_export, 0, sizeof(qso_web_export));

  if (conteststr && *conteststr)
    strlcpy(qso_file_op.web_contest_filter, conteststr,
            sizeof(qso_file_op.web_contest_filter));

  if (numstr && *numstr) {
    char *endp = nullptr;
    long n = strtol(numstr, &endp, 10);
    if (endp == numstr || *endp != '\0' || n < 0 || n > 999) {
      qso_web_export.failed = true;
      return false;
    }
    snprintf(qso_file_op.source_name, sizeof(qso_file_op.source_name),
             "/qsobak.%03ld", n);
    if (!SD.exists(qso_file_op.source_name)) {
      qso_web_export.failed = true;
      return false;
    }
  }

  if (SD.exists("/READQSO.TMP")) SD.remove("/READQSO.TMP");
  qso_file_op.dst = SD.open("/READQSO.TMP", FILE_WRITE);
  if (!qso_file_op.dst) {
    qso_web_export.failed = true;
    console->println("WEB READQSO: cannot create /READQSO.TMP");
    return false;
  }

  qso_file_op.web_export = true;
  qso_file_op.web_make_file = true;
  qso_file_op.out = nullptr;
  qso_file_op.started_ms = millis();
  qso_file_op.next_step_ms = qso_file_op.started_ms;
  qso_file_op.state = QSO_FILE_OP_READ_OPEN;
  qso_web_export.active = true;
  qso_web_export.complete = false;
  qso_web_export.failed = false;
  qso_web_export.cancelled = false;
  show_qso_file_op_progress(true);
  if (qso_file_op.web_contest_filter[0])
    console->printf("WEB READQSO file generation job started contest=%s\n",
                    qso_file_op.web_contest_filter);
  else
    console->println("WEB READQSO file generation job started (all QSOs)");
  return true;
}

bool cancel_read_qso_web_job()
{
  if (!qso_file_op.web_export || !qso_stream_job_busy()) return false;
  close_qso_file_op_files();
  qso_web_export.active = false;
  qso_web_export.complete = false;
  qso_web_export.failed = false;
  qso_web_export.cancelled = true;
  qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
  if (qso_file_op.web_make_file) {
    if (SD.exists("/READQSO.TMP")) SD.remove("/READQSO.TMP");
  } else {
    qso_web_fifo_try_free();
  }
  console->println(qso_file_op.web_make_file
                     ? "WEB READQSO file generation cancelled"
                     : "WEB READQSO sequential job cancelled");
  upd_display_info_flash("WEB READQSO\nCancelled");
  reset_qso_file_op_context();
  return true;
}

bool start_dump_qso_job(Stream *out)
{
  qso_file_op.dump_backup = false;
  return start_qso_stream_job(QSO_FILE_OP_DUMP_OPEN, out);
}

bool start_dump_qso_backup_job(const char *numstr, Stream *out)
{
  if (qso_file_op.state != QSO_FILE_OP_IDLE) {
    if (!out) out = console;
    out->println("QSO file operation already in progress");
    return false;
  }
  if (!numstr || !*numstr) return false;
  char *endp = nullptr;
  long n = strtol(numstr, &endp, 10);
  if (endp == numstr || *endp != '\0' || n < 0 || n > 999) {
    if (!out) out = console;
    out->println("Usage: DUMPQSO[n]");
    return false;
  }
  reset_qso_file_op_context();
  snprintf(qso_file_op.source_name, sizeof(qso_file_op.source_name),
           "/qsobak.%03ld", n);
  qso_file_op.dump_backup = true;
  qso_file_op.out = out ? out : console;
  qso_file_op.started_ms = millis();
  qso_file_op.next_step_ms = qso_file_op.started_ms;
  qso_file_op.state = QSO_FILE_OP_DUMP_OPEN;
  show_qso_file_op_progress(true);
  return true;
}

bool cancel_qso_stream_job()
{
  if (!qso_stream_job_busy()) return false;
  if (qso_file_op.web_export) return cancel_read_qso_web_job();
  Stream *out = qso_file_op.out ? qso_file_op.out : console;
  close_qso_file_op_files();
  out->println("QSO output job cancelled");
  out->flush();
  upd_display_info_flash("QSO output\nCancelled");
  reset_qso_file_op_context();
  return true;
}

static void finish_incremental_makedupe_rebuild()
{
  close_qso_log_readonly(&makedupe_rebuild_file);
  makedupe_diag_finish();
  if (makedupe_main_overflow_count != 0) {
    console->printf(
      "MAKEDUPE MAIN fallback: database full; %lu additional unique QSOs "
      "not stored (capacity=%d)\n",
      (unsigned long)makedupe_main_overflow_count,
      get_dupechk_nmaxqso());
  }

  snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
           "MAKEDUPE\nFinished\nQSO %d", makedupe_rebuild.count);
  upd_display_info_flash(dp->lcdbuf);
  if (plogw) {
    qsoid_reconcile_observed((uint8_t)plogw->txnum,
                             makedupe_rebuild.qsoid_observed_max_ss);
    console->printf("QSOID scan: tx=%d log_max_ss=%lu\n",
                    plogw->txnum,
                    (unsigned long)makedupe_rebuild.qsoid_observed_max_ss);
  }
  console->printf("MAKEDUPE incremental finished QSO=%d elapsed=%lu ms\n",
                  makedupe_rebuild.count,
                  (unsigned long)(millis() - makedupe_rebuild.started_ms));
  makedupe_rebuild.active = false;
  finish_contest_runtime_presets();
  makedupe_rebuild.waiting_subcpu_finish = false;
  bandmap_dupe_rebuild_end();
  if (dupechk->dupechk_at != 1) contest_stats_finish_rebuild(true);
}

static bool start_incremental_makedupe_rebuild()
{
  // Never clear the existing DUPE database until the source log is open.
  // At startup the live append handle may transiently prevent a second open;
  // the old order reset the database first and then abandoned the rebuild.
  close_qso_log_readonly(&makedupe_rebuild_file);
  if (!open_qso_log_readonly(&makedupe_rebuild_file)) {
    makedupe_open_retry_ms = millis() + 1000U;
    console->println(
        "MAKEDUPE: QSO log open failed; keeping database and retrying");
    return false;
  }

  pending_makedupe_rebuild = false;
  makedupe_open_retry_ms = 0;

  // The DUPE context is about to be rebuilt.  Existing Bandmap WORKED state
  // belongs to the previous context, so invalidate it before resetting DB.
  bandmap_dupe_rebuild_begin();

  // Read the current CONTEST.TXT exactly once for this rebuild.  Every QSO
  // below resolves contest IDs, sent exchanges and CW/Phone masks from the
  // in-memory snapshot; never reopen the file inside the record loop.
  reload_contest_runtime_presets();

  contest_stats_begin_rebuild();
  init_score();
  plogw->seqnr = 1;
  clear_multi_worked();
  makedupe_main_overflow_count = 0;

  const bool want_dupe_subcpu = dupechk_setting_wants_subcpu();
  if (want_dupe_subcpu && subcpu_online) {
    init_dupechk_maincpu();
    if (!reset_dupechk_subcpu()) {
      console->println(
        "MAKEDUPE: SUBCPU reset failed; falling back to MAIN DUPE (200)");
      subcpu_online = false;
      callhist_at = 0;
      plogw->enable_callhist = 0;
      init_dupechk(f_spiram ? dupechk_max : 200, 0);

      snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
               "SUBCPU OFFLINE\nMAIN DUPE: 200");
      upd_display_info_flash(dp->lcdbuf);
    }
  } else {
    // MAIN placement is intentional when AUTO resolves to MAIN (HW3) or
    // setting=MAIN.  Do not treat an online SUBCPU as a DUPE backend.
    init_dupechk(f_spiram ? dupechk_max : 200, 0);
  }

  makedupe_diag_begin();
  makedupe_rebuild.active = true;
  active_makedupe_contest_id = current_contest_dupe_id();
  makedupe_rebuild.waiting_subcpu_finish = false;
  makedupe_rebuild.pos = 0;
  makedupe_rebuild.count = 0;
  makedupe_rebuild.len = QSO_RECORD_SIZE;
  makedupe_rebuild.started_ms = millis();
  makedupe_rebuild.next_record_ms = makedupe_rebuild.started_ms;
  makedupe_rebuild.qsoid_observed_max_ss = 0;

  if (dupechk->dupechk_at == 1) begin_makedupe_subcpu(plogw->mask);
  if (verbose & 16384) {
    console->printf("[DUPE-TRACE] REBUILD-START cid=%u contest=<%s> mask=0x%02X ms=%lu\n",
                    (unsigned)active_makedupe_contest_id,
                    plogw->contest_name + 2, (unsigned)plogw->mask,
                    (unsigned long)millis());
  }
  console->printf("MAKEDUPE incremental started record_size=%d union_size=%u\n",
                  makedupe_rebuild.len,
                  (unsigned int)sizeof(union qso_union_tag));
  return true;
}

void process_pending_makedupe_rebuild()
{
  if (!makedupe_rebuild.active) {
    if (!pending_makedupe_rebuild) return;
    // A User contest loads its multiplier table incrementally.  Starting a
    // rebuild before that table is active produces a valid QSO count but zero
    // multipliers, then USER_MD_DONE requests a second redundant rebuild.
    // Leave the request pending and start it once the final table (and, for a
    // restored dual-User pair, the final MAIN contest) is ready.
    if (user_md_contest_loading()) return;
    if (makedupe_open_retry_ms != 0 &&
        (int32_t)(millis() - makedupe_open_retry_ms) < 0) return;
    if (!start_incremental_makedupe_rebuild()) return;
  }

  if (makedupe_rebuild.waiting_subcpu_finish) {
    if (!poll_finish_makedupe_subcpu()) return;
    finish_incremental_makedupe_rebuild();
    return;
  }

  // Process at most one QSO-file record per loop pass.  The previous v4
  // processed as many records as fit in a 4 ms slice.  In SUBCPU mode that
  // can burst several dupeb packets back-to-back and overrun the receiver,
  // producing reproducibly low QSO/multiplier totals.
  //
  // Keep a small inter-record pacing interval without delay(): loop() remains
  // responsive to keyboard/USB/CAT while the rebuild proceeds in background.
  const uint32_t now = millis();
  if ((int32_t)(now - makedupe_rebuild.next_record_ms) < 0) {
    if (dupechk->dupechk_at == 1 && f_mux_transport)
      mux_transport.recv_pkt();
    return;
  }

  // Drain one pending SUBCPU response before transmitting the next record.
  if (dupechk->dupechk_at == 1 && f_mux_transport)
    mux_transport.recv_pkt();

  union qso_union_tag qso_read;

  // QSO.TXT is a stream of fixed 256-byte records.  Do not use
  // sizeof(union qso_union_tag) here: the union also contains all1[257]
  // as a NUL-padding view, so sizeof(union qso_union_tag) is 257 bytes.
  // Reading/advancing by 257 shifts the record boundary by one byte per
  // record and makes almost every valid QSO look like a non-Q record.
  //
  // Use a separate read-only File handle as well.  The rebuild runs in
  // loop() now, so seeking the live qsologf cursor would interfere with a
  // QSO appended while the rebuild is still in progress.
  int ret = read_qso_log_record(&makedupe_rebuild_file, &qso_read);
  if (ret != makedupe_rebuild.len) {
    close_qso_log_readonly(&makedupe_rebuild_file);
    if (dupechk->dupechk_at == 1) {
      start_finish_makedupe_subcpu();
      makedupe_rebuild.waiting_subcpu_finish = true;
    } else {
      finish_incremental_makedupe_rebuild();
    }
    return;
  }

  makedupe_diag_records++;
  makedupe_rebuild.pos += makedupe_rebuild.len;
  // 4 ms is deliberately conservative: a typical dupeb frame is several
  // dozen bytes at 115200 bps.  Unlike delay(4), this does not block loop().
  makedupe_rebuild.next_record_ms = millis() + 4;

  if (qso_read.entry.type[0] != 'Q') {
    makedupe_diag_nonq++;
    return;
  }

  makedupe_diag_qrecords++;

  // Recover the local QSOID allocator high-water mark while MAKEDUPE is
  // already scanning QSO.TXT. Only IDs belonging to this logger TX number
  // are relevant; server-downloaded IDs from other TX numbers must not move
  // our allocator.
  if (plogw) {
    uint32_t qid = 0;
    if (qsoid_extract_from_record(&qso_read, &qid)) {
      const uint8_t tx = (uint8_t)((qid / 100000000UL) % 10UL);
      const uint32_t ss = (qid % 100000000UL) / 10000UL;
      if (tx == (uint8_t)plogw->txnum && ss > makedupe_rebuild.qsoid_observed_max_ss)
        makedupe_rebuild.qsoid_observed_max_ss = ss;
    }
  }

  reformat_qso_entry(&qso_read);
  makedupe_qso_entry(&qso_read);
  makedupe_rebuild.count++;

  if ((makedupe_rebuild.count % 50) == 0) {
    snprintf(dp->lcdbuf, sizeof(dp->lcdbuf),
             "MAKEDUPE\nProcessing...\nQSO %d",
             makedupe_rebuild.count);
    upd_display_info_flash(dp->lcdbuf);
  }

  // Drain an accepted-QSO notification promptly.
  if (dupechk->dupechk_at == 1 && f_mux_transport)
    mux_transport.recv_pkt();
}

void list_qso_backup_files() {
  if (qso_file_op.state != QSO_FILE_OP_IDLE) {
    char display_buf[64];
    snprintf(display_buf, sizeof(display_buf), "QSO file operation\nin progress");
    upd_display_info_flash(display_buf);
    return;
  }

  reset_qso_file_op_context();
  qso_file_op.state = QSO_FILE_OP_DIR_OPEN;
  qso_file_op.directory_for_switch = false;
  qso_file_op.result_buf[0] = '\0';
  qso_file_op.result_used = 0;
  show_qso_file_op_progress(true);
}

bool switch_qso_log(int backup_number) {
  if (qso_file_op.state != QSO_FILE_OP_IDLE) {
    char display_buf[64];
    snprintf(display_buf, sizeof(display_buf), "QSO file operation\nin progress");
    upd_display_info_flash(display_buf);
    return false;
  }
  if (backup_number < 0 || backup_number > 999) return false;

  reset_qso_file_op_context();
  qso_file_op.requested_number = backup_number;
  snprintf(qso_file_op.source_name, sizeof(qso_file_op.source_name),
           "/qsobak.%03d", backup_number);
  qso_file_op.state = QSO_FILE_OP_SWITCH_VALIDATE;
  char display_buf[64];
  snprintf(display_buf, sizeof(display_buf), "SWITCHLOG%03d\nChecking file", backup_number);
  upd_display_info_flash(display_buf);
  show_qso_file_op_progress(true);
  return true;
}

void process_qso_file_operation() {
  union qso_union_tag rec;

  if (qso_log_flush_pending &&
      (int32_t)(millis() - qso_log_flush_due_ms) >= 0) {
    if (qsologf) qsologf.flush();
    qso_log_flush_pending = false;
  }

  if (qso_file_op.state != QSO_FILE_OP_IDLE) show_qso_file_op_progress(false);

  switch (qso_file_op.state) {
    case QSO_FILE_OP_IDLE:
      return;

    case QSO_FILE_OP_DIR_OPEN:
      qso_file_op.root = SD.open("/");
      if (!qso_file_op.root || !qso_file_op.root.isDirectory()) {
        fail_qso_file_op("Cannot open SD root");
        return;
      }
      qso_file_op.state = QSO_FILE_OP_DIR_NEXT;
      return;

    case QSO_FILE_OP_DIR_NEXT: {
      File entry = qso_file_op.root.openNextFile();
      if (!entry) {
        qso_file_op.root.close();
        if (qso_file_op.directory_for_switch) {
          qso_file_op.saved_number = qso_file_op.latest_number + 1;
          if (qso_file_op.saved_number > 999) {
            fail_qso_file_op("QSOBAK number full");
            return;
          }
          snprintf(qso_file_op.saved_name, sizeof(qso_file_op.saved_name),
                   "/qsobak.%03d", qso_file_op.saved_number);
          qso_file_op.state = QSO_FILE_OP_SWITCH_CLOSE_CURRENT;
        } else {
          qso_file_op.backup_index = 0;
          qso_file_op.state = QSO_FILE_OP_LIST_PREPARE;
        }
        return;
      }
      qso_file_op.directory_entries_seen++;
      if (!entry.isDirectory() && entry.size() >= QSO_RECORD_SIZE) {
        int number = qsobak_number_from_name(entry.name());
        if (number >= 0) {
          if (number > qso_file_op.latest_number)
            qso_file_op.latest_number = number;
          if (!qso_file_op.directory_for_switch)
            remember_qsobak_number(number);
        }
      }
      entry.close();
      return;
    }

    case QSO_FILE_OP_LIST_PREPARE:
      if (qso_file_op.backup_index >= qso_file_op.backup_count) {
        if (qso_file_op.shown == 0)
          snprintf(qso_file_op.result_buf, sizeof(qso_file_op.result_buf),
                   "No QSO backup files");
        upd_display_info_flash(qso_file_op.result_buf);
        finish_qso_file_op();
        return;
      }
      qso_file_op.scan_number =
          qso_file_op.backup_numbers[qso_file_op.backup_index++];
      snprintf(qso_file_op.candidate_name, sizeof(qso_file_op.candidate_name),
               "/qsobak.%03d", qso_file_op.scan_number);
      qso_file_op.state = QSO_FILE_OP_LIST_OPEN;
      return;

    case QSO_FILE_OP_LIST_OPEN:
      qso_file_op.file = SD.open(qso_file_op.candidate_name, FILE_READ);
      if (!qso_file_op.file || qso_file_op.file.size() < QSO_RECORD_SIZE) {
        if (qso_file_op.file) qso_file_op.file.close();
        qso_file_op.state = QSO_FILE_OP_LIST_PREPARE;
        return;
      }
      qso_file_op.record_count = qso_file_op.file.size() / QSO_RECORD_SIZE;
      qso_file_op.record_index = 0;
      qso_file_op.have_first = false;
      qso_file_op.have_last = false;
      qso_file_op.state = QSO_FILE_OP_LIST_SCAN_FIRST;
      return;

    case QSO_FILE_OP_LIST_SCAN_FIRST:
      if (qso_file_op.record_index >= qso_file_op.record_count) {
        qso_file_op.file.close();
        qso_file_op.state = QSO_FILE_OP_LIST_PREPARE;
        return;
      }
      if (!qso_file_op.file.seek(qso_file_op.record_index * QSO_RECORD_SIZE) ||
          qso_file_op.file.read(rec.all, QSO_RECORD_SIZE) != QSO_RECORD_SIZE) {
        qso_file_op.file.close();
        qso_file_op.state = QSO_FILE_OP_LIST_PREPARE;
        return;
      }
      qso_file_op.record_index++;
      if (rec.entry.type[0] == 'Q') {
        snprintf(qso_file_op.first_tm, sizeof(qso_file_op.first_tm), "%.17s", rec.entry.tm);
        qso_file_op.have_first = true;
        qso_file_op.record_index = qso_file_op.record_count;
        qso_file_op.state = QSO_FILE_OP_LIST_SCAN_LAST;
      }
      return;

    case QSO_FILE_OP_LIST_SCAN_LAST:
      if (qso_file_op.record_index == 0) {
        qso_file_op.file.close();
        qso_file_op.state = QSO_FILE_OP_LIST_PREPARE;
        return;
      }
      qso_file_op.record_index--;
      if (!qso_file_op.file.seek(qso_file_op.record_index * QSO_RECORD_SIZE) ||
          qso_file_op.file.read(rec.all, QSO_RECORD_SIZE) != QSO_RECORD_SIZE) return;
      if (rec.entry.type[0] == 'Q') {
        snprintf(qso_file_op.last_tm, sizeof(qso_file_op.last_tm), "%.17s", rec.entry.tm);
        qso_file_op.have_last = true;
        qso_file_op.file.close();
        if (qso_file_op.have_first) append_qso_backup_line(qso_file_op.scan_number);
        qso_file_op.state = QSO_FILE_OP_LIST_PREPARE;
      }
      return;

    case QSO_FILE_OP_SWITCH_VALIDATE:
      qso_file_op.src = SD.open(qso_file_op.source_name, FILE_READ);
      if (!qso_file_op.src || qso_file_op.src.size() == 0) {
        if (qso_file_op.src) qso_file_op.src.close();
        char display_buf[64];
        snprintf(display_buf, sizeof(display_buf),
                 "SWITCHLOG%03d\nFile not found/empty",
                 qso_file_op.requested_number);
        upd_display_info_flash(display_buf);
        finish_qso_file_op();
        return;
      }
      qso_file_op.src.close();
      qso_file_op.latest_number = -1;
      qso_file_op.directory_for_switch = true;
      qso_file_op.state = QSO_FILE_OP_DIR_OPEN;
      return;

    case QSO_FILE_OP_SWITCH_CLOSE_CURRENT:
      close_qsolog();
      qso_file_op.state = QSO_FILE_OP_SWITCH_RENAME_CURRENT;
      return;

    case QSO_FILE_OP_SWITCH_RENAME_CURRENT:
      if (SD.exists(qsologfn)) {
        if (!SD.rename(qsologfn, qso_file_op.saved_name)) {
          fail_qso_file_op("Cannot save QSO.TXT");
          return;
        }
        qso_file_op.current_log_saved = true;
      }
      qso_file_op.state = QSO_FILE_OP_SWITCH_OPEN_COPY;
      return;

    case QSO_FILE_OP_SWITCH_OPEN_COPY:
      qso_file_op.src = SD.open(qso_file_op.source_name, FILE_READ);
      if (!qso_file_op.src) {
        fail_qso_file_op("Cannot open source");
        return;
      }
      SD.remove(qsologfn);
      qso_file_op.dst = SD.open(qsologfn, FILE_WRITE);
      if (!qso_file_op.dst) {
        fail_qso_file_op("Cannot create QSO.TXT");
        return;
      }
      qso_file_op.state = QSO_FILE_OP_SWITCH_COPY;
      return;

    case QSO_FILE_OP_SWITCH_COPY: {
      uint8_t buf[256];
      if (!qso_file_op.src.available()) {
        qso_file_op.dst.flush();
        qso_file_op.dst.close();
        qso_file_op.src.close();
        qso_file_op.state = QSO_FILE_OP_SWITCH_PREPARE_REBUILD;
        return;
      }
      size_t nr = qso_file_op.src.read(buf, sizeof(buf));
      if (nr == 0 || qso_file_op.dst.write(buf, nr) != nr) {
        fail_qso_file_op("Copy error");
      }
      return;
    }

    case QSO_FILE_OP_SWITCH_PREPARE_REBUILD:
      clear_last_qso_recall();
      contest_stats_begin_rebuild();
      if (dupechk_setting_wants_subcpu() && subcpu_online) {
        init_dupechk_maincpu();
        if (!reset_dupechk_subcpu()) {
          console->println("SUBCPU DUPE reset failed; fallback to MAIN");
          subcpu_online = false;
          callhist_at = 0;
          plogw->enable_callhist = 0;
          init_dupechk(f_spiram ? dupechk_max : 200, 0);
        }
      } else {
        init_dupechk(f_spiram ? dupechk_max : 200, 0);
      }
      init_score();
      clear_multi_worked();
      plogw->seqnr = 1;
      memset(plogw->seqnr_band, 0, sizeof(plogw->seqnr_band));
      if (dupechk->dupechk_at == 1) {
        begin_makedupe_subcpu(plogw->mask);
        qso_file_op.bulk_started = true;
      }
      qso_file_op.file = SD.open(qsologfn, FILE_READ);
      if (!qso_file_op.file) {
        fail_qso_file_op("Cannot rebuild log");
        return;
      }
      qso_file_op.record_count = qso_file_op.file.size() / QSO_RECORD_SIZE;
      qso_file_op.record_index = 0;
      qso_file_op.state = QSO_FILE_OP_SWITCH_REBUILD;
      return;

    case QSO_FILE_OP_SWITCH_REBUILD:
      if (qso_file_op.record_index >= qso_file_op.record_count) {
        qso_file_op.file.close();
        if (qso_file_op.bulk_started) {
          finish_makedupe_subcpu();
          qso_file_op.bulk_started = false;
        }
        qso_file_op.state = QSO_FILE_OP_SWITCH_FINISH;
        return;
      }
      union qso_union_tag qso_read;
      if (!qso_file_op.file.seek(qso_file_op.record_index * QSO_RECORD_SIZE) ||
          qso_file_op.file.read(qso_read.all, QSO_RECORD_SIZE) != QSO_RECORD_SIZE) {
        fail_qso_file_op("Read error rebuilding");
        return;
      }
      qso_file_op.record_index++;
      if (qso_read.entry.type[0] == 'Q') {
        reformat_qso_entry(&qso_read);
        makedupe_qso_entry(&qso_read);
      }
      return;

    case QSO_FILE_OP_SWITCH_FINISH:
      open_qsolog();
      qso_file_op.current_log_saved = false;
      char display_buf[96];
      snprintf(display_buf, sizeof(display_buf),
               "SWITCHLOG%03d\nCurrent -> %03d\nQSO.TXT opened",
               qso_file_op.requested_number, qso_file_op.saved_number);
      upd_display_info_flash(display_buf);
      finish_qso_file_op();
      return;

    case QSO_FILE_OP_READ_OPEN: {
      Stream *out = qso_file_op.out ? qso_file_op.out : console;
      bool opened = false;
      if (qso_file_op.web_export && qso_file_op.source_name[0]) {
        qso_file_op.file = SD.open(qso_file_op.source_name, FILE_READ);
        opened = (bool)qso_file_op.file;
      } else {
        opened = open_qso_log_readonly(&qso_file_op.file);
      }
      if (!opened) {
        if (qso_file_op.web_export) {
          console->println("WEB READQSO: cannot open QSO log");
          close_qso_file_op_files();
          qso_web_export.active = false;
          qso_web_export.failed = true;
          qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
          qso_web_fifo_try_free();
          reset_qso_file_op_context();
        } else {
          out->println("READQSO: cannot open QSO log");
          finish_qso_file_op();
        }
        return;
      }
      qso_file_op.record_count = qso_file_op.file.size() / QSO_RECORD_SIZE;
      qso_file_op.record_index = 0;
      if (qso_file_op.web_export) {
        qso_web_export.records_total = (uint32_t)qso_file_op.record_count;
        qso_web_export.records_done = 0;
        qso_web_export.bytes = 0;
        qso_web_export.q_records = 0;
        qso_web_export.deleted_records = 0;
        qso_web_export.other_records = 0;
        console->printf(qso_file_op.web_count_only
                          ? "WEB READQSO pass1 started: %u records (sequential source)\n"
                          : "WEB READQSO started: %u records (sequential source)\n",
                        (unsigned int)qso_file_op.record_count);
      } else {
        out->printf("READQSO started: %u records; enter q to cancel\r\n",
                    (unsigned int)qso_file_op.record_count);
      }
      qso_file_op.state = QSO_FILE_OP_READ_NEXT;
      return;
    }

    case QSO_FILE_OP_READ_NEXT: {
      Stream *out = qso_file_op.out ? qso_file_op.out : console;

      if (qso_file_op.web_export && !qso_file_op.web_count_only && !qso_file_op.web_make_file) {
        // Legacy FIFO Web export only.  The fixed-length READQSO path uses a
        // count-only first pass and therefore has no browser idle dependency.
        if ((uint32_t)(millis() - qso_web_fifo.last_access_ms) >
            QSO_WEB_IDLE_TIMEOUT_MS) {
          console->println("WEB READQSO: idle timeout; cancelling sequential job");
          cancel_read_qso_web_job();
          return;
        }

        if (qso_web_fifo.source_eof) {
          if (qso_web_fifo.final_ack_received) {
            qso_web_export.records_done = (uint32_t)qso_file_op.record_index;
            qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
            close_qso_file_op_files();
            qso_web_export.active = false;
            qso_web_export.complete = true;
            console->printf("WEB READQSO complete: %u records, %lu bytes, %lu ms\n",
                            (unsigned int)qso_web_export.records_done,
                            (unsigned long)qso_web_export.bytes,
                            (unsigned long)qso_web_export.elapsed_ms);
            upd_display_info_flash("WEB READQSO\nFinished");
            qso_web_fifo_try_free();
            reset_qso_file_op_context();
          }
          return;
        }

        if (qso_web_fifo.write_slot < 0)
          qso_web_fifo.write_slot = qso_web_fifo_find_free_slot();
        if (qso_web_fifo.write_slot < 0) return;
      }

      if (qso_file_op.record_index >= qso_file_op.record_count) {
        if (qso_file_op.web_export) {
          if (qso_file_op.web_make_file) {
            if (qso_file_op.dst) {
              qso_file_op.dst.flush();
              qso_file_op.dst.close();
            }
            if (qso_file_op.file) qso_file_op.file.close();

            if (SD.exists("/READQSO.TXT")) SD.remove("/READQSO.TXT");
            if (!SD.rename("/READQSO.TMP", "/READQSO.TXT")) {
              console->println("WEB READQSO: rename /READQSO.TMP -> /READQSO.TXT failed");
              if (SD.exists("/READQSO.TMP")) SD.remove("/READQSO.TMP");
              qso_web_export.active = false;
              qso_web_export.complete = false;
              qso_web_export.failed = true;
              qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
              reset_qso_file_op_context();
              return;
            }

            File ready = SD.open("/READQSO.TXT", FILE_READ);
            if (!ready) {
              console->println("WEB READQSO: cannot reopen /READQSO.TXT");
              qso_web_export.active = false;
              qso_web_export.complete = false;
              qso_web_export.failed = true;
              qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
              reset_qso_file_op_context();
              return;
            }
            qso_web_export.bytes = (uint32_t)ready.size();
            ready.close();
            qso_web_export.records_done = (uint32_t)qso_file_op.record_index;
            qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
            qso_web_export.active = false;
            qso_web_export.complete = true;
            console->printf("WEB READQSO file ready: source=%lu Q=%lu D=%lu other=%lu bytes=%lu ms=%lu\n",
                            (unsigned long)qso_web_export.records_done,
                            (unsigned long)qso_web_export.q_records,
                            (unsigned long)qso_web_export.deleted_records,
                            (unsigned long)qso_web_export.other_records,
                            (unsigned long)qso_web_export.bytes,
                            (unsigned long)qso_web_export.elapsed_ms);
            upd_display_info_flash("WEB READQSO\nFile ready");
            reset_qso_file_op_context();
            return;
          }
          close_qso_file_op_files();
          qso_web_fifo.source_eof = true;
          int idx = qso_web_fifo.write_slot;
          if (idx >= 0 && qso_web_fifo.slot[idx].len > 0) {
            qso_web_fifo_publish_slot(idx, true);
          } else {
            // Exact slot boundary: tag the newest queued chunk as EOF.  If
            // there is no queued data at all, completion needs no data chunk.
            int newest = -1;
            uint32_t newest_seq = 0;
            portENTER_CRITICAL(&qso_web_fifo_mux);
            for (int i = 0; i < 2; ++i) {
              if (qso_web_fifo.slot[i].ready &&
                  (newest < 0 || qso_web_fifo.slot[i].sequence > newest_seq)) {
                newest = i;
                newest_seq = qso_web_fifo.slot[i].sequence;
              }
            }
            if (newest >= 0) qso_web_fifo.slot[newest].eof = true;
            portEXIT_CRITICAL(&qso_web_fifo_mux);
            if (newest < 0) qso_web_fifo.final_ack_received = true;
          }
          return;
        }

        close_qso_file_op_files();
        out->printf("READQSO complete: %u records, %lu ms\r\n",
                    (unsigned int)qso_file_op.record_index,
                    (unsigned long)(millis() - qso_file_op.started_ms));
        out->flush();
        upd_display_info_flash("READQSO\nFinished");
        reset_qso_file_op_context();
        return;
      }

      // Process a modest batch per main-loop pass.  For Web export the source
      // is still strictly sequential; output is copied into the current FIFO
      // slot and the producer pauses when both slots await browser ACKs.
      static const unsigned int READQSO_BATCH_RECORDS = 16;
      for (unsigned int batch = 0;
           batch < READQSO_BATCH_RECORDS &&
           qso_file_op.record_index < qso_file_op.record_count;
           ++batch) {
        if (qso_file_op.web_export && !qso_file_op.web_count_only && !qso_file_op.web_make_file) {
          if (qso_web_fifo.write_slot < 0)
            qso_web_fifo.write_slot = qso_web_fifo_find_free_slot();
          if (qso_web_fifo.write_slot < 0) return;
          qso_web_fifo_slot_t &slot = qso_web_fifo.slot[qso_web_fifo.write_slot];
          // Publish before reading the next source record if there is not
          // enough room for any possible formatted QSO line.  This avoids
          // read-back/seek and preserves the forward-only source contract.
          if (slot.len > 0 &&
              qso_web_fifo.slot_capacity - slot.len < QSO_WEB_LINE_ROOM) {
            qso_web_fifo_publish_slot(qso_web_fifo.write_slot, false);
            if (qso_web_fifo.write_slot < 0) return;
          }
        }

        union qso_union_tag qso_read;
        if (qso_file_op.file.read(qso_read.all, QSO_RECORD_SIZE) != QSO_RECORD_SIZE) {
          if (qso_file_op.web_export) {
            console->println("WEB READQSO: read error");
            close_qso_file_op_files();
            qso_web_export.active = false;
            qso_web_export.complete = false;
            qso_web_export.failed = true;
            qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
            if (!qso_file_op.web_count_only && !qso_file_op.web_make_file) qso_web_fifo_try_free();
            reset_qso_file_op_context();
          } else {
            out->println("READQSO: read error");
            close_qso_file_op_files();
            reset_qso_file_op_context();
          }
          return;
        }
        qso_file_op.record_index++;
        const char record_type = qso_read.entry.type[0];
        if (record_type == 'Q') {
          reformat_qso_entry(&qso_read);
          if (qso_file_op.web_export && qso_file_op.web_make_file &&
              !web_readqso_contest_match(&qso_read, qso_file_op.web_contest_filter)) {
            qso_web_export.records_done = (uint32_t)qso_file_op.record_index;
            continue;
          }
          if (qso_file_op.web_export) {
            char line[512];
            sprint_qso_entry(line, &qso_read);
            size_t n = strnlen(line, sizeof(line));
            if (n >= sizeof(line) - 1) {
              console->printf("WEB READQSO: formatted line too large (%u bytes)\n",
                              (unsigned)n);
              close_qso_file_op_files();
              qso_web_export.active = false;
              qso_web_export.failed = true;
              qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
              if (!qso_file_op.web_count_only && !qso_file_op.web_make_file) qso_web_fifo_try_free();
              reset_qso_file_op_context();
              return;
            }
            qso_web_export.q_records++;
            qso_web_export.bytes += (uint32_t)n;
            if (qso_file_op.web_make_file) {
              size_t nw = qso_file_op.dst.write((const uint8_t *)line, n);
              if (nw != n) {
                console->printf("WEB READQSO: /READQSO.TMP write failed (%u/%u bytes)\n",
                                (unsigned)nw, (unsigned)n);
                close_qso_file_op_files();
                if (SD.exists("/READQSO.TMP")) SD.remove("/READQSO.TMP");
                qso_web_export.active = false;
                qso_web_export.failed = true;
                qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
                reset_qso_file_op_context();
                return;
              }
            } else if (!qso_file_op.web_count_only) {
              int idx = qso_web_fifo.write_slot;
              if (idx < 0 || n >= qso_web_fifo.slot_capacity ||
                  qso_web_fifo.slot[idx].len + n > qso_web_fifo.slot_capacity) {
                console->printf("WEB READQSO: FIFO line too large (%u bytes)\n",
                                (unsigned)n);
                close_qso_file_op_files();
                qso_web_export.active = false;
                qso_web_export.failed = true;
                qso_web_export.elapsed_ms = millis() - qso_file_op.started_ms;
                qso_web_fifo_try_free();
                reset_qso_file_op_context();
                return;
              }
              memcpy(qso_web_fifo.slot[idx].data + qso_web_fifo.slot[idx].len,
                     line, n);
              qso_web_fifo.slot[idx].len += n;
            }
          } else {
            print_qso_entry(&qso_read, out);
          }
        } else if (qso_file_op.web_export && record_type == 'D') {
          qso_web_export.deleted_records++;
        } else if (qso_file_op.web_export) {
          qso_web_export.other_records++;
        }
        if (qso_file_op.web_export) {
          qso_web_export.records_done = (uint32_t)qso_file_op.record_index;
        } else if ((qso_file_op.record_index % 100) == 0) {
          out->printf("[READQSO] %u/%u\r\n",
                      (unsigned int)qso_file_op.record_index,
                      (unsigned int)qso_file_op.record_count);
          out->flush();
        }
      }

      if (qso_file_op.web_export && !qso_file_op.web_count_only && !qso_file_op.web_make_file &&
          qso_web_fifo.write_slot >= 0) {
        qso_web_fifo_slot_t &slot = qso_web_fifo.slot[qso_web_fifo.write_slot];
        if (slot.len > 0 &&
            qso_web_fifo.slot_capacity - slot.len < QSO_WEB_LINE_ROOM)
          qso_web_fifo_publish_slot(qso_web_fifo.write_slot, false);
      }
      return;
    }

    case QSO_FILE_OP_DUMP_OPEN: {
      Stream *out = qso_file_op.out ? qso_file_op.out : console;
      if (qso_file_op.dump_backup)
        qso_file_op.file = SD.open(qso_file_op.source_name, FILE_READ);
      else if (!open_qso_log_readonly(&qso_file_op.file))
        qso_file_op.file = File();
      if (!qso_file_op.file) {
        out->println("DUMPQSO: cannot open QSO log");
        finish_qso_file_op();
        return;
      }
      qso_file_op.bytes_total = qso_file_op.file.size();
      qso_file_op.bytes_done = 0;
      out->printf("DUMPQSO started: %u bytes; enter q to cancel\r\n",
                  (unsigned int)qso_file_op.bytes_total);
      qso_file_op.state = QSO_FILE_OP_DUMP_NEXT;
      return;
    }

    case QSO_FILE_OP_DUMP_NEXT: {
      Stream *out = qso_file_op.out ? qso_file_op.out : console;
      if (!qso_file_op.file.available()) {
        close_qso_file_op_files();
        out->printf("\r\nDUMPQSO complete: %u bytes, %lu ms\r\n",
                    (unsigned int)qso_file_op.bytes_done,
                    (unsigned long)(millis() - qso_file_op.started_ms));
        out->flush();
        upd_display_info_flash("DUMPQSO\nFinished");
        reset_qso_file_op_context();
        return;
      }

      // Dump up to 16 QSO-record-sized chunks per main-loop pass (~4 KiB),
      // but reuse one 256-byte buffer so HW1 does not pay a 4 KiB stack cost.
      static const unsigned int DUMPQSO_BATCH_RECORDS = 16;
      uint8_t chunk[QSO_RECORD_SIZE];
      for (unsigned int batch = 0;
           batch < DUMPQSO_BATCH_RECORDS && qso_file_op.file.available();
           ++batch) {
        size_t nr = qso_file_op.file.read(chunk, sizeof(chunk));
        if (nr == 0) break;
        size_t nw = out->write(chunk, nr);
        qso_file_op.bytes_done += nw;
        if (nw != nr) {
          out->println("\r\nDUMPQSO: short output write");
          close_qso_file_op_files();
          reset_qso_file_op_context();
          return;
        }
      }
      out->flush();
      return;
    }

    case QSO_FILE_OP_ERROR:
    default:
      fail_qso_file_op("Invalid state");
      return;
  }
}

void create_new_qso_log() {
  clear_last_qso_recall();
  if (!plogw->f_console_emu) plogw->ostream->println("Creating new QSO logfile");

  // create backup of current QSO log
  qsologf.close();

  char fname[30];
  int n;
  n = 0;
  while (1) {
    sprintf(fname, "/qsobak.%03d", n);
    if (SD.exists(fname)) {
      n++;
      continue;
    }
    if (SD.rename(qsologfn, fname) == 0) {
      if (!plogw->f_console_emu) plogw->ostream->println("Rename QSO logfile failed");
    }
    if (!plogw->f_console_emu) {
      plogw->ostream->print(qsologfn);
      plogw->ostream->print(" -> ");
      plogw->ostream->println(fname);
    }
    break;
  }

  open_qsolog();

  // reset  dupe check
  //  init_dupechk(NMAXQSO,0);
  if (dupechk_setting_wants_subcpu() && subcpu_online) {
    init_dupechk_maincpu();
    if (!reset_dupechk_subcpu()) {
      console->println("SUBCPU DUPE reset failed; fallback to MAIN");
      subcpu_online = false;
      callhist_at = 0;
      plogw->enable_callhist = 0;
      init_dupechk(f_spiram ? dupechk_max : 200, 0);
    }
  } else {
    init_dupechk(f_spiram ? dupechk_max : 200, 0);
  }
  init_score();
  //

  plogw->seqnr = 0;
  new_log_entry();
}



void sprint_qso_entry(char *buf,union qso_union_tag *qso) {
  // print entry
  if (plogw->f_console_emu) return;

  //  Serial.print("d");
  *buf='\0';
  
  strcat(buf,"20");
  strcat(buf,qso->entry.tm);
  strcat(buf," ");

  // callsign
  strcat(buf,qso->entry.hiscall);
  strcat(buf," ");

  // freq
  unsigned long freq;
  freq = atoll(qso->entry.freq)/FREQ_UNIT;
  char bufa[10];
  dtostrf((double)freq / (1000000/FREQ_UNIT), 5, 1, bufa);
  strcat(buf,bufa);
  strcat(buf," ");

  // opmode
  // DVPlogger keeps the internal D-STAR name as "DSTAR" (matching ADIF
  // SUBMODE).  CTESTWIN text import expects "D-STAR", so translate only
  // this human-readable/CTESTWIN-oriented text export.  Keep the stored
  // QSO record and ADIF export unchanged.
  if (strcmp(qso->entry.opmode, "DSTAR") == 0 ||
      strcmp(qso->entry.opmode, "DV") == 0) {
    strcat(buf, "D-STAR");
  } else {
    strcat(buf, qso->entry.opmode);
  }
  strcat(buf," ");

  // check rst in phone

  strcat(buf,qso->entry.sentrst);
  //plogw->ostream->print(" ");

  // sentexch
  strcat(buf,qso->entry.sentexch);
  strcat(buf," ");

  // rcv rst
  strcat(buf,qso->entry.rcvrst);
  //plogw->ostream->print(" ");

  // rcvexch
  strcat(buf,qso->entry.rcvexch);
  strcat(buf," ");

  // remarks
  strcat(buf,qso->entry.remarks);
  strcat(buf,"\r\n");
  //  Serial.print("e");
  //  plogw->ostream->println(buf);
  
}
void print_qso_entry(union qso_union_tag *qso, Stream *out) {
  if (!out) out = console;
  sprint_qso_entry(buf,qso);
  //  Serial.print("f");
  out->write(buf,strlen(buf));
  //  Serial.print("g");
}


// qso->entry.tm の形式をstruct tm に変換
//"%02d/%02d/%02d-%02d:%02d:%02d",
struct tm parse_datetime(const char *datetime_str) {
    struct tm tm_result = {0};
    int year, month, day, hour, min, sec;
    /*    console->print("datetime_str:");console->print(datetime_str);*/
    if (sscanf(datetime_str, "%2d/%2d/%2d %2d:%2d:%2d",
               &year, &month, &day, &hour, &min, &sec) == 6) {
        // 年は2000年以降と仮定（25 -> 2025）
        tm_result.tm_year = year + 100;
        tm_result.tm_mon  = month - 1;   // 0〜11
        tm_result.tm_mday = day;
        tm_result.tm_hour = hour;
        tm_result.tm_min  = min;
        tm_result.tm_sec  = sec;

	/*	console->print(" yr:");console->print(year);
	console->print(" mn:");console->print(month);
	console->print(" day:");console->print(day);
	console->print(" hr:");console->print(hour);
	console->print(" min:");console->print(min);
	console->print(" sec:");console->println(sec);*/
    } else {
      //      console->print("parse_datetime: 文字列の解析に失敗しました\n");
    }

    return tm_result;
}

int strcpy_to_chr(char *dest, char *src,char c) {
    const char *colon = strchr(src, c);
    size_t len = 0;

    if (colon != NULL) {
        len = colon - src;  // ':'までの長さ
    } else {
        len = strlen(src);  // ':'がなければ全文字列
    }

    strncpy(dest, src, len);
    dest[len] = '\0';  // null終端
    return len;
}

bool parse_strings(const char *remarks, const char *parse_str,
                   char *out, size_t out_size) {
  if (remarks == NULL || parse_str == NULL || out == NULL || out_size == 0)
    return false;

  out[0] = '\0';
  const char *p = strstr(remarks, parse_str);
  if (p == NULL) return false;
  p += strlen(parse_str);

  size_t n = 0;
  while (p[n] != '\0' && p[n] != ' ' && p[n] != '\r' && p[n] != '\n')
    n++;
  if (n == 0) return false;
  if (n >= out_size) n = out_size - 1;

  memcpy(out, p, n);
  out[n] = '\0';
  return true;
}


static bool extract_remark_value(const char *remarks, const char *tag,
                                 char *dest, size_t dest_size) {
  if (dest == NULL || dest_size == 0) return false;
  dest[0] = '\0';
  if (remarks == NULL || tag == NULL) return false;

  const char *p = strstr(remarks, tag);
  if (p == NULL) return false;
  p += strlen(tag);

  size_t len = 0;
  while (*p != '\0' && *p != ' ' && *p != '\r' && *p != '\n') {
    if (len + 1 < dest_size) dest[len++] = *p;
    p++;
  }
  dest[len] = '\0';
  return len > 0;
}

// Append one RFC 4180 style CSV field.  Quotes in a field are doubled and
// CR/LF are replaced by spaces so that one QSO always occupies one CSV line.
static void append_hamlog_csv_field(char *buf, const char *value) {
  if (value == NULL) value = "";

  bool quote = false;
  for (const char *p = value; *p != '\0'; p++) {
    if (*p == ',' || *p == '"' || *p == '\r' || *p == '\n') {
      quote = true;
      break;
    }
  }

  if (quote) strcat(buf, "\"");
  for (const char *p = value; *p != '\0'; p++) {
    if (*p == '"') {
      strcat(buf, "\"\"");
    } else if (*p == '\r' || *p == '\n') {
      size_t n = strlen(buf);
      buf[n] = ' ';
      buf[n + 1] = '\0';
    } else {
      size_t n = strlen(buf);
      buf[n] = *p;
      buf[n + 1] = '\0';
    }
  }
  if (quote) strcat(buf, "\"");
  strcat(buf, ",");
}

void sprint_qso_entry_hamlogcsv(char *buf,union qso_union_tag *qso) {
  char tmpbuf[400];
  char jcc[100];
  char contest_name[100];
  char remarks1[400];
  char remarks2[500];
  char value[100];

  buf[0] = '\0';

  // 4. 相手局コールサイン
  append_hamlog_csv_field(buf, qso->entry.hiscall);

  struct tm jst_tm = parse_datetime(qso->entry.tm);
  time_t jst_time = mktime(&jst_tm);
  struct tm utc_tm = *localtime(&jst_time);

  // 2. 交信日
  snprintf(tmpbuf, sizeof(tmpbuf), "%04d/%02d/%02d",
           utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday);
  append_hamlog_csv_field(buf, tmpbuf);

  // 3. 交信時刻
  snprintf(tmpbuf, sizeof(tmpbuf), "%02d:%02dJ", utc_tm.tm_hour, utc_tm.tm_min);
  append_hamlog_csv_field(buf, tmpbuf);

  // 5-6. RST
  append_hamlog_csv_field(buf, qso->entry.sentrst);
  append_hamlog_csv_field(buf, qso->entry.rcvrst);

  // 7. 周波数（MHz）
  // Satellite QSOs are stored with the uplink (our TX) in entry.freq and
  // the downlink (our RX) as RX:<Hz> in Remarks.  Turbo HAMLOG understands
  // the TX/RX split notation (e.g. 145.950/435.650), which also makes its
  // transmit/receive-band variables available to hQSL.
  double freq = 0.0;
  sscanf(qso->entry.freq, "%lf", &freq);
  char sat_rx_hz[24];
  if (extract_remark_value(qso->entry.remarks, "SAT:", value, sizeof(value)) &&
      extract_remark_value(qso->entry.remarks, "RX:", sat_rx_hz, sizeof(sat_rx_hz))) {
    long long rx_hz = atoll(sat_rx_hz);
    snprintf(tmpbuf, sizeof(tmpbuf), "%.6f/%.6f",
             freq / 1000000.0, (double)rx_hz / 1000000.0);
  } else {
    snprintf(tmpbuf, sizeof(tmpbuf), "%.5f", freq / 1000000.0);
  }
  append_hamlog_csv_field(buf, tmpbuf);

  // 8. モード
  append_hamlog_csv_field(buf, qso->entry.opmode);

  // Code, GL
  append_hamlog_csv_field(buf, "");
  append_hamlog_csv_field(buf, "");

  // 11. QSL送受
  if (strstr(qso->entry.remarks, "JARL") != NULL) {
    append_hamlog_csv_field(buf, "J");
  } else if (strstr(qso->entry.remarks, "hQSL") != NULL) {
    append_hamlog_csv_field(buf, "H");
  } else {
    append_hamlog_csv_field(buf, "");
  }

  // HisName
  append_hamlog_csv_field(buf, "");

  // QTH: Remarks の J: 値をHAMLOGのQTH欄へ入れる。
  // J: が無い場合は空欄。
  if (!extract_remark_value(qso->entry.remarks, "J:", jcc, sizeof(jcc))) {
    jcc[0] = '\0';
  }
  append_hamlog_csv_field(buf, jcc);

  // Remarks1: received exchange % location/POTA/SOTA/mycall %
  remarks1[0] = '\0';
  strncat(remarks1, qso->entry.rcvexch, sizeof(remarks1) - strlen(remarks1) - 1);
  strncat(remarks1, " %", sizeof(remarks1) - strlen(remarks1) - 1);

  // Keep the existing JCC/JCG notation in Remarks1 for compatibility.
  if (jcc[0] != '\0') {
    strncat(remarks1, "JCC/JCG:", sizeof(remarks1) - strlen(remarks1) - 1);
    strncat(remarks1, jcc, sizeof(remarks1) - strlen(remarks1) - 1);
    strncat(remarks1, " ", sizeof(remarks1) - strlen(remarks1) - 1);
  }

  if (extract_remark_value(qso->entry.remarks, "POTA_MY:", value, sizeof(value))) {
    strncat(remarks1, "POTA_MY:", sizeof(remarks1) - strlen(remarks1) - 1);
    strncat(remarks1, value, sizeof(remarks1) - strlen(remarks1) - 1);
    strncat(remarks1, " ", sizeof(remarks1) - strlen(remarks1) - 1);
  }
  if (extract_remark_value(qso->entry.remarks, "SOTA_MY:", value, sizeof(value))) {
    strncat(remarks1, "SOTA_MY:", sizeof(remarks1) - strlen(remarks1) - 1);
    strncat(remarks1, value, sizeof(remarks1) - strlen(remarks1) - 1);
    strncat(remarks1, " ", sizeof(remarks1) - strlen(remarks1) - 1);
  }
  strncat(remarks1, qso->entry.mycall, sizeof(remarks1) - strlen(remarks1) - 1);
  strncat(remarks1, "%", sizeof(remarks1) - strlen(remarks1) - 1);
  append_hamlog_csv_field(buf, remarks1);

  // Remarks2: use the contest name stored in this QSO's C: tag.
  // C:- means OFFCONTEST.  For old records without C:, retain the old fallback.
  bool has_contest_tag = extract_remark_value(qso->entry.remarks, "C:",
                                               contest_name, sizeof(contest_name));
  if (!has_contest_tag) {
    strncpy(contest_name, plogw->contest_name + 2, sizeof(contest_name) - 1);
    contest_name[sizeof(contest_name) - 1] = '\0';
  } else if (strcmp(contest_name, "-") == 0) {
    contest_name[0] = '\0';
  }

  remarks2[0] = '\0';
  if (contest_name[0] != '\0') {
    strncat(remarks2, "%", sizeof(remarks2) - strlen(remarks2) - 1);
    strncat(remarks2, contest_name, sizeof(remarks2) - strlen(remarks2) - 1);
    strncat(remarks2, "% ", sizeof(remarks2) - strlen(remarks2) - 1);
  }
  strncat(remarks2, qso->entry.sentexch, sizeof(remarks2) - strlen(remarks2) - 1);
  strncat(remarks2, " ", sizeof(remarks2) - strlen(remarks2) - 1);
  strncat(remarks2, qso->entry.remarks, sizeof(remarks2) - strlen(remarks2) - 1);
  append_hamlog_csv_field(buf, remarks2);

  strcat(buf, "\n");
}

bool qso_contest_name(const union qso_union_tag *qso, char *out, size_t out_size) {
  if (!out || out_size == 0) return false;
  out[0] = '\0';
  if (!qso) return false;
  if (!extract_remark_value(qso->entry.remarks, "C:", out, out_size)) return false;
  if (strcmp(out, "-") == 0) { out[0] = '\0'; return false; }
  return out[0] != '\0';
}

void sprint_qso_entry_cabrillo(char *buf, union qso_union_tag *qso) {
  if (!buf || !qso) return;
  buf[0] = '\0';

  unsigned long long hz = strtoull(qso->entry.freq, NULL, 10);
  unsigned long khz = (unsigned long)((hz + 500ULL) / 1000ULL);
  char freq[12];
  if      (hz >=  50000000ULL && hz <   54000000ULL) strlcpy(freq, "50", sizeof(freq));
  else if (hz >= 144000000ULL && hz <  148000000ULL) strlcpy(freq, "144", sizeof(freq));
  else if (hz >= 222000000ULL && hz <  225000000ULL) strlcpy(freq, "222", sizeof(freq));
  else if (hz >= 420000000ULL && hz <  450000000ULL) strlcpy(freq, "432", sizeof(freq));
  else if (hz >= 902000000ULL && hz <  928000000ULL) strlcpy(freq, "902", sizeof(freq));
  else if (hz >= 1240000000ULL && hz < 1300000000ULL) strlcpy(freq, "1.2G", sizeof(freq));
  else if (hz >= 2300000000ULL && hz < 2450000000ULL) strlcpy(freq, "2.3G", sizeof(freq));
  else if (hz >= 3300000000ULL && hz < 3500000000ULL) strlcpy(freq, "3.4G", sizeof(freq));
  else if (hz >= 5650000000ULL && hz < 5925000000ULL) strlcpy(freq, "5.7G", sizeof(freq));
  else if (hz >= 10000000000ULL && hz < 10500000000ULL) strlcpy(freq, "10G", sizeof(freq));
  else snprintf(freq, sizeof(freq), "%lu", khz);

  char mode[4] = "DG";
  if (strncmp(qso->entry.mode, "CW", 2) == 0 || strncmp(qso->entry.opmode, "CW", 2) == 0)
    strlcpy(mode, "CW", sizeof(mode));
  else if (strncmp(qso->entry.mode, "PH", 2) == 0 ||
           strcmp(qso->entry.opmode, "USB") == 0 || strcmp(qso->entry.opmode, "LSB") == 0 ||
           strcmp(qso->entry.opmode, "SSB") == 0 || strcmp(qso->entry.opmode, "AM") == 0)
    strlcpy(mode, "PH", sizeof(mode));
  else if (strcmp(qso->entry.opmode, "FM") == 0)
    strlcpy(mode, "FM", sizeof(mode));
  else if (strstr(qso->entry.opmode, "RTTY") || strstr(qso->entry.opmode, "FSK"))
    strlcpy(mode, "RY", sizeof(mode));

  // QSO records are stored in JST. Cabrillo QSO date/time is UTC, as in ADIF export.
  struct tm jst_tm = parse_datetime(qso->entry.tm);
  time_t utc_time = mktime(&jst_tm) - 9 * 3600;
  struct tm utc_tm = *localtime(&utc_time);

  // CQ WW RTTY keeps Zone/QTH as "25/DX" or "03/CA" internally so '/'
  // does not conflict with normal keyboard use.  Cabrillo requires them as
  // separate whitespace-delimited fields.
  char contest_name[LEN_CONTEST_NAME + 1];
  if (qso_contest_name(qso, contest_name, sizeof(contest_name)) &&
      strcasecmp(contest_name, "CQWWRTTY") == 0) {
    struct exchange_fields sent_fields, recv_fields;
    bool sent_ok = split_exchange_fields(qso->entry.sentexch, '/', &sent_fields) &&
                   sent_fields.count == 2;
    bool recv_ok = split_exchange_fields(qso->entry.rcvexch, '/', &recv_fields) &&
                   recv_fields.count == 2;
    if (sent_ok && recv_ok) {
      snprintf(buf, 1024,
               "QSO: %5s %-2s %04d-%02d-%02d %02d%02d %-13s %-3s %2s %-3s %-13s %-3s %2s %-3s\r\n",
               freq, mode,
               utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
               utc_tm.tm_hour, utc_tm.tm_min,
               qso->entry.mycall, qso->entry.sentrst, sent_fields.field[0], sent_fields.field[1],
               qso->entry.hiscall, qso->entry.rcvrst, recv_fields.field[0], recv_fields.field[1]);
      return;
    }
  }

  // Cabrillo fields use the standard minimum widths, but do not truncate a
  // longer callsign or exchange. Keeping all logged information is safer than
  // forcing a long field into the nominal presentation width.
  snprintf(buf, 1024,
           "QSO: %5s %-2s %04d-%02d-%02d %02d%02d %-13s %-3s %-6s %-13s %-3s %-6s\r\n",
           freq, mode,
           utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
           utc_tm.tm_hour, utc_tm.tm_min,
           qso->entry.mycall, qso->entry.sentrst, qso->entry.sentexch,
           qso->entry.hiscall, qso->entry.rcvrst, qso->entry.rcvexch);
}

void sprint_qso_entry_adif(char *buf,union qso_union_tag *qso) {
  *buf='\0';
  char tmpbuf[300],tmpbuf1[100];
  size_t len;

  // sprint qso entry in adif format
  //<EOH>
  //  strcat(buf,"<EOH>");
  //<STATION_CALLSIGN:6>JP7VAI

  //<CALL:6>JA7YAB    
  len=strlen(qso->entry.hiscall);
  sprintf(tmpbuf,"<CALL:%d>%s",len,qso->entry.hiscall);
  strcat(buf,tmpbuf);
  //
  sprintf(tmpbuf,"<STATION_CALLSIGN:%d>%s",strlen(qso->entry.mycall),qso->entry.mycall);
  strcat(buf,tmpbuf);
  //<QSO_DATE:8>20230611
  struct tm jst_tm;  
  jst_tm=parse_datetime(qso->entry.tm);
  // convert to gmt
  time_t jst_time = mktime(&jst_tm);
  time_t utc_time = jst_time - 9 * 3600;
  //  console->println(jst_time);
  //  console->println(utc_time);
  struct tm utc_tm = *localtime(&utc_time);  // UTCに変換
  sprintf(tmpbuf,"<QSO_DATE:8>%04d%02d%02d",
	  utc_tm.tm_year+1900, utc_tm.tm_mon + 1, utc_tm.tm_mday);
  strcat(buf,tmpbuf);
  //<TIME_ON:4>0016  
  sprintf(tmpbuf,"<TIME_ON:4>%02d%02d",utc_tm.tm_hour, utc_tm.tm_min);
  strcat(buf,tmpbuf);
  
  //<MODE:2>FM
  len=strlen(qso->entry.opmode);
  if ((strcmp(qso->entry.opmode,"USB")==0)||(strcmp(qso->entry.opmode,"LSB")==0)) {
    strcat(buf,"<MODE:3>SSB");
    sprintf(tmpbuf,"<SUBMODE:%d>%s",strlen(qso->entry.opmode),qso->entry.opmode);
    strcat(buf,tmpbuf);    
  } else if ((strcmp(qso->entry.opmode,"CW")==0)||(strcmp(qso->entry.opmode,"CW-R")==0)) {
    strcat(buf,"<MODE:2>CW");
  } else if (strcmp(qso->entry.opmode,"DSTAR")==0 || strcmp(qso->entry.opmode,"DV")==0) {
    // ADIF 3.1.3+: D-STAR is a DIGITALVOICE submode.  Accept legacy
    // internal "DV" records as DSTAR on export as well.
    strcat(buf,"<MODE:12>DIGITALVOICE<SUBMODE:5>DSTAR");
  } else if (strcmp(qso->entry.opmode,"C4FM")==0) {
    strcat(buf,"<MODE:12>DIGITALVOICE<SUBMODE:4>C4FM");
  } else {
    sprintf(tmpbuf,"<MODE:%d>%s",strlen(qso->entry.opmode),qso->entry.opmode);
    strcat(buf,tmpbuf);        
  }
  
  //<BAND:2>2m
  int tmp,ret;
  tmp=1;
  ret=sscanf(qso->entry.band,"%d",&tmp);
  sprintf(tmpbuf,"<BAND:%d>%s",strlen(band_str_adif[tmp-1]),band_str_adif[tmp-1]);
  strcat(buf,tmpbuf);

  // ADIF FREQ is always our transmit frequency.  For satellite records
  // make_qsolog_entry() stores the uplink in entry.freq.
  long long tx_hz = atoll(qso->entry.freq);
  // Format the MHz value first so the ADIF length is exact.
  char freq_value[32];
  snprintf(freq_value, sizeof(freq_value), "%.6f", (double)tx_hz / 1000000.0);
  snprintf(tmpbuf, sizeof(tmpbuf), "<FREQ:%d>%s", (int)strlen(freq_value), freq_value);
  strcat(buf,tmpbuf);

  char sat_name[32];
  char sat_rx_hz[24];
  if (extract_remark_value(qso->entry.remarks, "SAT:", sat_name, sizeof(sat_name)) &&
      extract_remark_value(qso->entry.remarks, "RX:", sat_rx_hz, sizeof(sat_rx_hz))) {
    long long rx_hz = atoll(sat_rx_hz);
    strcat(buf, "<PROP_MODE:3>SAT");
    snprintf(tmpbuf, sizeof(tmpbuf), "<SAT_NAME:%d>%s", (int)strlen(sat_name), sat_name);
    strcat(buf,tmpbuf);
    snprintf(freq_value, sizeof(freq_value), "%.6f", (double)rx_hz / 1000000.0);
    snprintf(tmpbuf, sizeof(tmpbuf), "<FREQ_RX:%d>%s", (int)strlen(freq_value), freq_value);
    strcat(buf,tmpbuf);
    int rx_band = freq2bandid((unsigned long)(rx_hz / FREQ_UNIT));
    if (rx_band >= 1 && rx_band <= N_BAND) {
      snprintf(tmpbuf, sizeof(tmpbuf), "<BAND_RX:%d>%s",
               (int)strlen(band_str_adif[rx_band-1]), band_str_adif[rx_band-1]);
      strcat(buf,tmpbuf);
    }
    char my_grid[16];
    if (extract_remark_value(qso->entry.remarks, "MYGL:", my_grid, sizeof(my_grid))) {
      snprintf(tmpbuf, sizeof(tmpbuf), "<MY_GRIDSQUARE:%d>%s",
               (int)strlen(my_grid), my_grid);
      strcat(buf,tmpbuf);
    }
    char his_grid[16];
    if (extract_remark_value(qso->entry.remarks, "GL:", his_grid, sizeof(his_grid))) {
      snprintf(tmpbuf, sizeof(tmpbuf), "<GRIDSQUARE:%d>%s",
               (int)strlen(his_grid), his_grid);
      strcat(buf,tmpbuf);
    }
  }

  //<RST_RCVD:2>59
  sprintf(tmpbuf,"<RST_RCVD:%d>%s",strlen(qso->entry.rcvrst),qso->entry.rcvrst);
  strcat(buf,tmpbuf);

  // SRX_STRING
  if (strlen(qso->entry.rcvexch)>0) {
    sprintf(tmpbuf,"<SRX_STRING:%d>%s",strlen(qso->entry.rcvexch),qso->entry.rcvexch);
    strcat(buf,tmpbuf);    
  }
  
  //<RST_SENT:2>59
  sprintf(tmpbuf,"<RST_SENT:%d>%s",strlen(qso->entry.sentrst),qso->entry.sentrst);
  strcat(buf,tmpbuf);
  // STX_STRING
  if (strlen(qso->entry.sentexch)>0) {
    sprintf(tmpbuf,"<STX_STRING:%d>%s",strlen(qso->entry.sentexch),qso->entry.sentexch);
    strcat(buf,tmpbuf);    
  }
  
  //<MY_SIG:4>POTA
  //<MY_SIG_INFO:7>JA-0110
  //<SIG_INFO>

  char *p;
  char parsed_value[100];
  if (parse_strings(qso->entry.remarks, "POTA_MY:",
                    parsed_value, sizeof(parsed_value))) {
    p = parsed_value;
    strcat(buf,"<MY_SIG:4>POTA");
    sprintf(tmpbuf,"<MY_SIG_INFO:%d>%s",strlen(p),p);
    strcat(buf,tmpbuf);
  }
  if (parse_strings(qso->entry.remarks, "POTA:",
                    parsed_value, sizeof(parsed_value))) {
    p = parsed_value;
    strcat(buf,"<SIG:4>POTA");
    sprintf(tmpbuf,"<SIG_INFO:%d>%s",strlen(p),p);
    strcat(buf,tmpbuf);
  }
  if (parse_strings(qso->entry.remarks, "SOTA_MY:",
                    parsed_value, sizeof(parsed_value))) {
    p = parsed_value;
    strcat(buf,"<MY_SIG:4>SOTA");
    sprintf(tmpbuf,"<MY_SIG_INFO:%d>%s",strlen(p),p);
    strcat(buf,tmpbuf);
  }
  if (parse_strings(qso->entry.remarks, "SOTA:",
                    parsed_value, sizeof(parsed_value))) {
    p = parsed_value;
    strcat(buf,"<SIG:4>SOTA");
    sprintf(tmpbuf,"<SIG_INFO:%d>%s",strlen(p),p);
    strcat(buf,tmpbuf);
  }
  /*
  char *p;
  if ((p=strstr(qso->entry.remarks,"POTA_MY:"))!=NULL) { // my park information in POTA activation
    // pota information in remarks
    strcpy(tmpbuf1,p+8);
    p=strtok(tmpbuf1," ");
    if (p!=NULL) {
      // got POTA token
      strcat(buf,"<MY_SIG:4>POTA");
      sprintf(tmpbuf,"<MY_SIG_INFO:%d>%s",strlen(p),p);
      strcat(buf,tmpbuf);
    }
    // SOTA in similar way
  }
  if ((p=strstr(qso->entry.remarks,"POTA:"))!=NULL) { // hunting park information 
    // pota information in remarks
    strcpy(tmpbuf1,p+5);
    p=strtok(tmpbuf1," ");
    if (p!=NULL) {
      // got POTA token
      strcat(buf,"<SIG:4>POTA");
      sprintf(tmpbuf,"<SIG_INFO:%d>%s",strlen(p),p);
      strcat(buf,tmpbuf);
    }
  }
  */
  //<OPERATOR:6>JP7VAI
  len=strcpy_to_chr(tmpbuf1,qso->entry.mycall,'/');
  sprintf(tmpbuf,"<OPERATOR:%d>%s",len,tmpbuf1);
  strcat(buf,tmpbuf);
  //<COMMENT>
  if (strlen(qso->entry.remarks)>0) {
    sprintf(tmpbuf,"<COMMENT:%d>%s",strlen(qso->entry.remarks),qso->entry.remarks);
    strcat(buf,tmpbuf);
  }
  //<EOR>
  strcat(buf,"<EOR>\n");
  
}
  

void string_trim_right(char *s, char c) {
  // replace first encountered c with '\0'

  while (*s) {
    if (*s == c) {
      *s = '\0';
      return;
    }
    s++;
  }
}
void print_qso_logfile() {
  // check qsologf is open
  if (verbose&4) 	{
    if (!plogw->f_console_emu) plogw->ostream->println("print_qso_logfile ()");
  }

  if (!qsologf) {
    if (!plogw->f_console_emu) plogw->ostream->println("qso logfile is not open.");
    return;
  }
  if (verbose&4) 	{
    if (!plogw->f_console_emu) plogw->ostream->println("print_qso_logfile():1");
  }

  make_qsolog_entry();
  if (verbose&4) 	{
    if (!plogw->f_console_emu) plogw->ostream->println("print_qso_logfile():2");
  }
  int len = sizeof(qso.all);
  int ret;
  ret = (int)qso_log_append_record(&qso, QSO_LOG_APPEND_NORMAL);
  if (ret == len) remember_logged_qso(so2r.radio_qso_process(), qso);
  else clear_last_qso_recall();
  if (verbose&4) 	{
    if (!plogw->f_console_emu) plogw->ostream->println("print_qso_logfile():3");
  }

  if (verbose & 1) {
    plogw->ostream->print("written QSO ,");
    plogw->ostream->print(ret);
    plogw->ostream->println("bytes");
  }
  // qso_log_append_record() schedules the normal deferred flush.
  if (verbose&4) 	{
    if (!plogw->f_console_emu) plogw->ostream->println("print_qso_logfile():4 flush deferred");
  }

  if (!plogw->f_console_emu) plogw->ostream->write(qso.all, len);
  if (!plogw->f_console_emu) {  
    write_allTCPclients((char *)qso.all,len);
    print_allTCPclients("\n");
  }
			
  /*  
  if (!plogw->f_console_emu) {
    for (int i = 0; i < MAX_SRV_CLIENTS; i++) {
      if (serverClients[i] && serverClients[i].connected()) {
        plogw->ostream = &serverClients[i];
        plogw->ostream->write(qso.all, len);
        plogw->ostream->println("");
      }
    }
    plogw->ostream = console;
  }
  */

}

static void expand_dual_sent_exch(const char *preset_exch, int bandid,
                                  char *out, size_t out_size,
                                  char *token_buf, size_t token_buf_size)
{
  if (!out || out_size == 0) return;
  out[0] = '\0';
  if (!preset_exch || !*preset_exch || !token_buf || token_buf_size == 0)
    return;

  char raw[LEN_SENT_EXCH_WINDOW + 1];
  strlcpy(raw, preset_exch, sizeof(raw));
  token_buf[0] = '\0';
  if ((bandid >= 11) && (bandid <= 13))
    copy_token(token_buf, raw, 1, "/,;");
  else
    copy_token(token_buf, raw, 0, "/,;");
  token_buf[token_buf_size - 1] = '\0';
  expand_macro_string(out, out_size, token_buf);
}

static bool qso_replace_contest_tag(char *remarks, size_t remarks_size,
                                    const char *contest_name, bool multi_ok)
{
  if (!remarks || remarks_size == 0) return false;

  const size_t one = LEN_REMARKS + 1;
  char *work = (char *)heap_caps_malloc(one * 2,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (work == NULL)
    work = (char *)heap_caps_malloc(one * 2, MALLOC_CAP_8BIT);
  if (work == NULL) return false;

  char *src = work;
  char *out = work + one;
  strlcpy(src, remarks, one);
  out[0] = '\0';

  // Normalize temporary control characters so the contest tag always remains
  // on the same printable Remarks line.
  for (char *p = src; *p; ++p) {
    if (*p == '\r' || *p == '\n' || *p == '\t') *p = ' ';
  }

  char *save = NULL;
  for (char *tok = strtok_r(src, " ", &save); tok;
       tok = strtok_r(NULL, " ", &save)) {
    if (!strncmp(tok, "C:", 2) || !strcmp(tok, "M2:NG")) continue;
    if (out[0]) strlcat(out, " ", one);
    strlcat(out, tok, one);
  }

  if (out[0]) strlcat(out, " ", one);
  strlcat(out, "C:", one);
  strlcat(out, (contest_name && *contest_name) ? contest_name : "NOMULTI", one);
  if (!multi_ok) strlcat(out, " M2:NG", one);

  // QSO.TXT is fixed-width; do not put CR/LF inside Remarks. The record
  // terminator is maintained separately at QSO_RECORD_SIZE-1.
  strlcpy(remarks, out, remarks_size);

  free(work);
  return true;
}

bool append_secondary_contest_qso(const char *recv_exch,
                                  const char *contest_name,
                                  bool multi_ok)
{
  if (!recv_exch || !*recv_exch || !contest_name || !*contest_name || !qsologf)
    return false;

  // This path runs in the Arduino main task, whose normal stack headroom is
  // small.  Keep the 256-byte QSO copy and Remarks scratch buffers on
  // PSRAM/heap rather than on the task stack.
  struct dual_qso_work_t {
    union qso_union_tag second;
    char remarks[LEN_REMARKS + 1];
    char rebuilt[LEN_REMARKS + 1];
    char sent_preset[LEN_SENT_EXCH_WINDOW + 1];
    char sent_token[LEN_SENT_EXCH_WINDOW + 1];
    char sent_expanded[LEN_SENT_EXCH_WINDOW + 1];
  };

  struct dual_qso_work_t *w =
      (struct dual_qso_work_t *)heap_caps_malloc(
          sizeof(*w), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (w == NULL)
    w = (struct dual_qso_work_t *)heap_caps_malloc(
        sizeof(*w), MALLOC_CAP_8BIT);
  if (w == NULL) {
    if (plogw->ostream)
      plogw->ostream->println("DUAL QSO: cannot allocate secondary workspace");
    return false;
  }

  w->second = qso;  // primary record was just built/written
  memset(w->second.entry.rcvexch, ' ', sizeof(w->second.entry.rcvexch));
  strncpy(w->second.entry.rcvexch, recv_exch,
          sizeof(w->second.entry.rcvexch) - 1);

  // The secondary record belongs to the previous contest, so use that
  // contest's configured Sent EXCH rather than cloning the primary contest's
  // expanded Sent EXCH.  Expansion uses the current QSO band exactly like the
  // normal primary record path.
  w->sent_preset[0] = '\0';
  w->sent_expanded[0] = '\0';
  if (previous_contest_sent_exch(w->sent_preset, sizeof(w->sent_preset))) {
    int bandid = atoi(w->second.entry.band);
    expand_dual_sent_exch(w->sent_preset, bandid,
                          w->sent_expanded, sizeof(w->sent_expanded),
                          w->sent_token, sizeof(w->sent_token));
    memset(w->second.entry.sentexch, ' ', sizeof(w->second.entry.sentexch));
    strncpy(w->second.entry.sentexch, w->sent_expanded,
            sizeof(w->second.entry.sentexch) - 1);
  } else if (plogw->ostream) {
    plogw->ostream->printf(
        "DUAL QSO: no Sent EXCH preset for previous contest <%s>; "
        "keeping primary Sent EXCH\n", contest_name);
  }

  // The second logical contest record is a separate QSO object and therefore
  // consumes its own persistent QSOID sequence number.  Do not rely on the
  // random suffix to distinguish two records with the same display seqnr.
  const uint32_t second_qsoid = qsoid_allocate_local();
  if (second_qsoid == 0) {
    if (plogw->ostream) plogw->ostream->println("DUAL QSO: QSOID allocation failed");
    free(w);
    return false;
  }

  memcpy(w->remarks, w->second.entry.remarks, LEN_REMARKS);
  w->remarks[LEN_REMARKS] = '\0';
  char run[3] = "SP";
  unsigned int tx = 0, rnd = 0;
  if (sscanf(w->remarks, "%2s %1u%2u", run, &tx, &rnd) == 3) {
    char *body = w->remarks + 6;
    while (*body == ' ') ++body;
    snprintf(w->rebuilt, sizeof(w->rebuilt), "%s %1lu%02lu %s", run,
             (unsigned long)((second_qsoid / 100000000UL) % 10UL),
             (unsigned long)((second_qsoid / 100UL) % 100UL), body);
    strlcpy(w->remarks, w->rebuilt, sizeof(w->remarks));
  }
  // Replace the primary local-ID metadata with the independently allocated
  // QSOID for the secondary contest record.
  char *lq = strstr(w->remarks, "LQID:");
  if (lq) {
    char *end = strchr(lq, ' ');
    if (end) {
      char tail[LEN_REMARKS + 1];
      strlcpy(tail, end + 1, sizeof(tail));
      snprintf(lq, sizeof(w->remarks) - (size_t)(lq - w->remarks),
               "LQID:%lu %s", (unsigned long)second_qsoid, tail);
    }
  }

  if (!qso_replace_contest_tag(w->remarks, sizeof(w->remarks),
                               contest_name, multi_ok)) {
    if (plogw->ostream)
      plogw->ostream->println("DUAL QSO: cannot allocate Remarks workspace");
    free(w);
    return false;
  }

  memset(w->second.entry.remarks, ' ', sizeof(w->second.entry.remarks));
  strncpy(w->second.entry.remarks, w->remarks,
          sizeof(w->second.entry.remarks) - 1);
  w->second.all[QSO_RECORD_SIZE - 1] = 0x0d;

  const size_t written = qso_log_append_record(&w->second,
                                               QSO_LOG_APPEND_NORMAL);
  if (written != sizeof(w->second.all)) {
    free(w);
    return false;
  }

  if (!plogw->f_console_emu) {
    plogw->ostream->printf(
        "DUAL CONTEST QSO: C:%s SENT=%s RCV=%s%s QSOID=%lu\n",
        contest_name,
        w->sent_expanded[0] ? w->sent_expanded : w->second.entry.sentexch,
        recv_exch, multi_ok ? "" : " M2:NG",
        (unsigned long)second_qsoid);
    plogw->ostream->write(w->second.all, sizeof(w->second.all));
    write_allTCPclients((char *)w->second.all, sizeof(w->second.all));
    print_allTCPclients("\n");
  }

  // Keep the workspace alive through Z-Server serialization; that function
  // receives a pointer to the record.
  zserver_send_qso_record(&w->second, second_qsoid);
  free(w);
  return true;
}

void print_qso_log() {
  // print content of logw
  if (!plogw->f_console_emu) plogw->ostream->println("print_qso_log()");
  struct radio *radio;
  //  radio = so2r.radio_selected();
  radio=so2r.radio_qso_process();

  if (verbose & 1) {
    plogw->ostream->print("QSO:");
    plogw->ostream->print(plogw->tm);
    plogw->ostream->print(",Freq,");
    plogw->ostream->print(radio->freq);
    plogw->ostream->print(",Mode,");
    plogw->ostream->print(radio->opmode);
    plogw->ostream->print(",call,");
    plogw->ostream->print(radio->callsign + 2);
    plogw->ostream->print(",rcvd rst,");
    plogw->ostream->print(radio->recv_rst + 2);
    plogw->ostream->print(",rcvd exch,");
    plogw->ostream->print(radio->recv_exch + 2);
    plogw->ostream->print(",my call,");
    plogw->ostream->print(plogw->my_callsign + 2);
    plogw->ostream->print(",sent rst,");
    plogw->ostream->print(radio->sent_rst + 2);
    plogw->ostream->print(",sent exch,");
    plogw->ostream->print(plogw->sent_exch + 2);
    plogw->ostream->println("");
  }
  print_qso_logfile();
  make_zlogqsodata(buf);
}

void expand_sent_exch(char *out, size_t out_size, struct radio *radio)
{
    if (!radio) radio = so2r.radio_qso_process();
    if (radio->qsodata_loaded) {
      strlcpy(out, radio->sent_exch_loaded, out_size);
      return;
    }
    char tmpbuf[40];

    if ((radio->bandid >= 11) && (radio->bandid <= 13)) {
        copy_token(tmpbuf, plogw->sent_exch + 2, 1, "/,;");
    } else {
        copy_token(tmpbuf, plogw->sent_exch + 2, 0, "/,;");
    }
    expand_macro_string(out,out_size,tmpbuf, false, radio);
}

// Copy a callsign into the historical 13-byte fixed-width QSO field.
// Longer interactive/CALLHIST callsigns are intentionally truncated to 12
// characters here so existing QSO.TXT field offsets remain compatible.
static void copy_qso_callsign(char *dst, const char *src) {
  if (dst == NULL) return;
  if (src == NULL) src = "";
  strncpy(dst, src, LEN_QSO_CALLSIGN);
  dst[LEN_QSO_CALLSIGN] = '\0';
}

// Return true for a 4/6/8-character Maidenhead locator token.
static bool is_maidenhead_locator(const char *s) {
  if (s == NULL) return false;
  size_t n = strlen(s);
  if (n != 4 && n != 6 && n != 8) return false;
  if (toupper((unsigned char)s[0]) < 'A' || toupper((unsigned char)s[0]) > 'R' ||
      toupper((unsigned char)s[1]) < 'A' || toupper((unsigned char)s[1]) > 'R' ||
      !isdigit((unsigned char)s[2]) || !isdigit((unsigned char)s[3])) return false;
  if (n >= 6 &&
      (toupper((unsigned char)s[4]) < 'A' || toupper((unsigned char)s[4]) > 'X' ||
       toupper((unsigned char)s[5]) < 'A' || toupper((unsigned char)s[5]) > 'X')) return false;
  if (n == 8 && (!isdigit((unsigned char)s[6]) || !isdigit((unsigned char)s[7]))) return false;
  return true;
}

static bool find_maidenhead_locator(const char *text, char *out, size_t out_size) {
  if (text == NULL || out == NULL || out_size == 0) return false;
  char work[80];
  strlcpy(work, text, sizeof(work));
  const char *delim = " ,;/\\|\t";
  char *save = NULL;
  for (char *tok = strtok_r(work, delim, &save); tok != NULL;
       tok = strtok_r(NULL, delim, &save)) {
    if (!is_maidenhead_locator(tok)) continue;
    strlcpy(out, tok, out_size);
    for (char *p = out; *p; ++p) *p = toupper((unsigned char)*p);
    return true;
  }
  return false;
}

// Format the legacy four-digit internal QSO number, not the contest serial.
static void format_qso_record_seqnr(char (&dst)[5], int n) {
  const unsigned value = n < 0 ? 0u : n > 9999 ? 9999u : static_cast<unsigned>(n);
  snprintf(dst, sizeof(dst), "%u", value);
}

// create a single QSO log file entry (fixed length string)
void make_qsolog_entry() {
  struct radio *radio;
  char stmp[20];
  char tmp_buf[100];
  char *p1;
  //  radio = so2r.radio_selected();
  radio= so2r.radio_qso_process();

  // SAT is a global operating state, but a QSO is a satellite QSO only when
  // the radio that owns this QSO participates in the CURRENT SAT VFO layout.
  // Recompute the mask here so an Alt-R/Web/automatic VFO-layout change takes
  // effect immediately and cannot leave a stale SAT-radio assignment behind.
  const uint32_t sat_radio_mask = sat_current_radio_mask();
  int qso_radio_idx = -1;
  for (int ri = 0; ri < N_RADIO; ++ri) {
    if (radio == &radio_list[ri]) {
      qso_radio_idx = ri;
      break;
    }
  }
  const bool qso_is_sat =
      plogw->sat && qso_radio_idx >= 0 && qso_radio_idx < 32 &&
      ((sat_radio_mask & (1UL << qso_radio_idx)) != 0);
  if ((verbose & 8) && plogw->sat)
    plogw->ostream->printf("SAT QSO classify radio=%d mask=0x%08lx vfo=%d => %s\n",
                          qso_radio_idx, (unsigned long)sat_radio_mask,
                          plogw->sat_vfo_mode, qso_is_sat ? "SAT" : "NORMAL");
  // clear all
  memset(qso.all, ' ', sizeof(qso.all));
  strcpy(qso.entry.type, "Q");
  if (radio->qsodata_loaded) {
    // freq_loaded and tm_loaded are wrongly encoded 22/7/12
    // because frequency is not loaded correctly (shifted) at   set_qsodata_from_qso_entry()

    //    sprintf(qso.entry.freq, "%-10lld", radio->freq_loaded*((long long)FREQ_UNIT));
    sprintf(stmp, "%-11lld", radio->freq_loaded*((long long)FREQ_UNIT));
    strncpy(qso.entry.freq,stmp,11);
    strcpy(qso.entry.tm, radio->tm_loaded);
    format_qso_record_seqnr(qso.entry.seqnr, radio->seqnr_loaded);
    sprintf(qso.entry.band, "%-d", freq2bandid(radio->freq_loaded));
    strcpy(qso.entry.opmode, radio->opmode_loaded);
    strcpy(qso.entry.mode, modetype_str[modetype_string(radio->opmode_loaded)]);
  } else {
    // For satellite QSOs the primary QSO frequency is always our uplink/TX,
    // independent of which VFO happens to be selected on the radio.
    long long qso_freq_hz = qso_is_sat && plogw->up_f > 0
                                ? (long long)plogw->up_f
                                : radio->freq*((long long)FREQ_UNIT);
    sprintf(stmp, "%-11lld", qso_freq_hz);
    strncpy(qso.entry.freq,stmp,11);
    strcpy(qso.entry.tm, plogw->tm);
    // Retain the historical four-digit field without overwriting the time field.
    format_qso_record_seqnr(qso.entry.seqnr, plogw->seqnr);
    sprintf(qso.entry.band, "%-d",
            freq2bandid((unsigned long)(qso_freq_hz / FREQ_UNIT)));
    const char *qso_opmode = radio->opmode;
    if (qso_is_sat && plogw->sat_idx_selected >= 0 &&
        sat_info[plogw->sat_idx_selected].up_mode[0] != '\0')
      qso_opmode = sat_info[plogw->sat_idx_selected].up_mode;
    strcpy(qso.entry.opmode, qso_opmode);
    strcpy(qso.entry.mode, modetype_str[modetype_string(qso_opmode)]);
  }
  copy_qso_callsign(qso.entry.mycall, plogw->my_callsign + 2);
  strcpy(qso.entry.sentrst, radio->sent_rst + 2);
  
  char sentexch_buf[100];
  expand_sent_exch(sentexch_buf, sizeof(sentexch_buf));
  if ((plogw->multi_type & 0xff) == MULTI_TYPE_CQWWRTTY)
    normalize_cqwwrtty_exchange(sentexch_buf, sizeof(sentexch_buf));
  strlcpy(qso.entry.sentexch, sentexch_buf, sizeof(qso.entry.sentexch));
//  strcpy(qso.entry.sentexch, expand_sent_exch());
  copy_qso_callsign(qso.entry.hiscall, radio->callsign + 2);
  strcpy(qso.entry.rcvrst, radio->recv_rst + 2);
  if ((plogw->multi_type & 0xff) == MULTI_TYPE_CQWWRTTY) {
    char recvexch_buf[LEN_EXCH + 1];
    strlcpy(recvexch_buf, radio->recv_exch + 2, sizeof(recvexch_buf));
    if (normalize_cqwwrtty_exchange(recvexch_buf, sizeof(recvexch_buf)))
      strlcpy(qso.entry.rcvexch, recvexch_buf, sizeof(qso.entry.rcvexch));
    else
      strlcpy(qso.entry.rcvexch, radio->recv_exch + 2, sizeof(qso.entry.rcvexch));
  } else {
    strlcpy(qso.entry.rcvexch, radio->recv_exch + 2, sizeof(qso.entry.rcvexch));
  }
  qso.entry.remarks[0] = '\0';

  if (!radio->qsodata_loaded) {
    // add CQ/SP and TXnumber(7)/Random digits(2bytes) for determining QSOID for zLog (zserver)
    char tmpbuf[10];
    sprintf(tmpbuf,"%s %1d%02d ",
	    (radio->cq[radio->modetype]==LOG_CQ) ? "CQ":"SP",
	    (plogw->qsoid/100000000)%10,
	    (plogw->qsoid/100)%100);
    strcat(qso.entry.remarks,tmpbuf);
    // Store the exact locally-issued QSOID.  This separates QSO identity from
    // the display/log seqnr and lets zmerge distinguish safe local IDs from
    // legacy records whose origin is uncertain.
    char lqidbuf[24];
    snprintf(lqidbuf, sizeof(lqidbuf), "LQID:%lu ",
             (unsigned long)plogw->qsoid);
    strncat(qso.entry.remarks, lqidbuf,
            sizeof(qso.entry.remarks) - strlen(qso.entry.remarks) - 1);

    if ((radio->modetype==LOG_MODETYPE_PH) && (radio->f_tone_keying)) {
      // F2A
      strcat(qso.entry.remarks,"F2A ");
    }
    if (qso_is_sat) {
      // Keep satellite metadata machine-readable inside the existing 256-byte
      // QSO record.  entry.freq is UP/TX; RX: carries DN/RX in Hz.
      // MYGL: preserves our grid; GL: is added when rcvexch contains a valid Maidenhead locator.
      char satmeta[72];
      int sat_ofs = 0;
      if (plogw->sat_idx_selected >= 0)
        sat_ofs = sat_info[plogw->sat_idx_selected].offset_freq;
      snprintf(satmeta, sizeof(satmeta), "SAT:%s RX:%d MYGL:%s O:%d ",
               plogw->sat_name_set, plogw->dn_f, plogw->grid_locator_set, sat_ofs);
      strncat(qso.entry.remarks, satmeta,
              sizeof(qso.entry.remarks) - strlen(qso.entry.remarks) - 1);
      char his_grid[12];
      if (find_maidenhead_locator(qso.entry.rcvexch, his_grid, sizeof(his_grid))) {
        char glmeta[20];
        snprintf(glmeta, sizeof(glmeta), "GL:%s ", his_grid);
        strncat(qso.entry.remarks, glmeta,
                sizeof(qso.entry.remarks) - strlen(qso.entry.remarks) - 1);
      }
    }
    if (strlen(plogw->jcc + 2) > 0) {
      // check POTA and SOTA number designators P: S: (after JCC/JCG numbers )
      if ((p1=strstr(plogw->jcc+2,"POTA/"))!=NULL) { // my park information in POTA activation
	char tmpbuf1[100];
	strcpy(tmpbuf1,p1+5);
	p1=strtok(tmpbuf1," ");
	if (p1!=NULL) {
	  strcat(qso.entry.remarks, "POTA_MY:");
	  strcat(qso.entry.remarks,p1);
	  strcat(qso.entry.remarks," ");
	}
      }
      if ((p1=strstr(plogw->jcc+2,"SOTA/"))!=NULL) { // my park information in POTA activation
	char tmpbuf1[100];
	strcpy(tmpbuf1,p1+5);
	p1=strtok(tmpbuf1," ");
	if (p1!=NULL) {
	  strcat(qso.entry.remarks, "SOTA_MY:");
	  strcat(qso.entry.remarks,p1);
	  strcat(qso.entry.remarks," ");
	}
      }
      if ((plogw->jcc[2]!='P') && (plogw->jcc[2]!='S')) { // jcc/jcg at the beginning
	char tmpbuf1[100];
	strcpy(tmpbuf1,plogw->jcc+2);
	p1=strtok(tmpbuf1," ");
	if (p1!=NULL) {
	  strcat(qso.entry.remarks, "J:");
	  strcat(qso.entry.remarks,p1);
	  strcat(qso.entry.remarks, " ");
	}
      }
    }
    if (radio->smeter_stat >= 1) {
      // record peak s-meter value
      if (radio->smeter_peak > SMETER_MINIMUM_DBM) {
        strcat(qso.entry.remarks, "S:");
        char buf[10];
		 dtostrf(radio->smeter_peak/(SMETER_UNIT_DBM*1.0),-1,1,buf);
        //sprintf(buf, "%d", radio->smeter_peak);
        strcat(qso.entry.remarks, buf);
        if (plogw->relay[0] != 0) {
          sprintf(buf, " A:%1d", plogw->relay[0] + plogw->relay[1] * 2);
          strcat(qso.entry.remarks, buf);
        }
        strcat(qso.entry.remarks, " ");
      }
      radio->smeter_stat = 0;  // end reading s-meter
    }
    if (plogw->f_off_contest) {
      // write contest name with C: prefix, if not NOMULTI
      // if f_off_contest, C:- is written
      strcat(qso.entry.remarks,"C:- ");
    } else {
      if (strlen(plogw->contest_name+2)>0) {
        sprintf(buf,"C:%s ",plogw->contest_name+2);
        strcat(qso.entry.remarks,buf);
      }
    }
    switch(radio->f_qsl) {
    case 1: // JARL
      strcat(qso.entry.remarks,"JARL ");
      break;
    case 2: // hQSL
      strcat(qso.entry.remarks,"hQSL ");
      break;
    }
  } else {
    strcpy(qso.entry.remarks, "*E ");
  }
  strcat(qso.entry.remarks, radio->remarks + 2);
  strcat(qso.entry.remarks, "\n");

  // replace 0x00 with 0x20 (spc)
  uint8_t *p;
  int i;
  for (i = 0, p = qso.all; i < sizeof(qso.all); i++) {
    if (*p == 0x00) {
      *p = ' ';
    }
    p++;
  }
  *(p - 1) = 0x0d;  // last character is CR
}

void make_zlogqsodata(char *buf)
{
  struct radio *radio;
  //  radio = so2r.radio_selected();
  radio = so2r.radio_qso_process();  
  
  char buf1[50];
  long st; double stfloat;
  //  DateTime reftime;
  //  reftime=DateTime(2024,4,2);
  
  //  st=rtctime.unixtime();
  //  console->print("secondstime:");
  //  console->println(st);
  //  console->print("reftime 2024/4/2 00:00:00");
  //  console->println(reftime.unixtime()); // 1712016000/86400 = 19815 2024/4/2 00:00:00 day 45384 in zLog
  // unixtime()/86400 + (45384-19815) = zLog day
  // unixtime()%86400/86400.0 = zLog time
  *buf='\0';
  strcat(buf,"#ZLOG# PUTQSO ZLOGQSODATA:~"); // 1 identification
  // DateTime
  //  st=rtctime.unixtime();
  st=my_rtc.unixtime();
  if (verbose&4) 	{  
    console->print("tm:");
    console->println(plogw->tm);
    console->print("sec of day:");
    console->println(st%86400);
  }
  stfloat=(st%86400)/86400.0L;
  stfloat+=((st/86400)+(45384-19815));
  
  sprintf(buf1,"%.8lf~",stfloat);
  strcat(buf,buf1); // 2 datetime
  strcat(buf,radio->callsign+2);strcat(buf,"~"); // 3 callsign
  //  strcat(buf,plogw->sent_exch+2);strcat(buf,"~"); // 4 sent exch
  
  char sentexch_buf[100];
  expand_sent_exch(sentexch_buf, sizeof(sentexch_buf));
  
  strcat(buf,sentexch_buf);strcat(buf,"~"); // 4 sent exch
  strcat(buf,radio->recv_exch+2);strcat(buf,"~"); // 5 recv exch 
  strcat(buf,radio->sent_rst+2);strcat(buf,"~");  // 6 sent rst
  strcat(buf,radio->recv_rst+2);strcat(buf,"~"); // 7 recv rst
  sprintf(buf1,"%d",radio->qsodata_loaded ? radio->seqnr_loaded : plogw->seqnr);
  strcat(buf,buf1);strcat(buf,"~"); // 8 internal log sequence
  sprintf(buf1,"%d",opmode2zLogmode(radio->opmode));strcat(buf,buf1);strcat(buf,"~"); // 9 mode
  sprintf(buf1,"%d",zserver_bandid_freqcodes_map[radio->bandid]);strcat(buf,buf1);strcat(buf,"~"); // 10 band 
  char *s;int tmp,pwr,txnum;
  s=power_code(radio->bandid);
  if (strcmp(s,"P")==0) {
    tmp=2;pwr=5;
  } else if (strcmp(s,"L")==0) {
    tmp=3;pwr=10;
  } else if (strcmp(s,"M")==0) {
    tmp=6;pwr=50;
  } else if (strcmp(s,"H")==0) {
    tmp=10;pwr=1000;
  } else {
    tmp=6;pwr=50;
  }
  sprintf(buf1,"%d",tmp);strcat(buf,buf1);strcat(buf,"~");  // 11 power code
  strcat(buf,"~"); // 12 multi1 ?
  strcat(buf,"~"); // 13 multi2 ?
  sprintf(buf1,"%d",0);strcat(buf,buf1);strcat(buf,"~"); // 14 new multi flag1 ?  
  sprintf(buf1,"%d",0);strcat(buf,buf1);strcat(buf,"~"); // 15 new multi flag2 ?
  tmp= ja0_contest(plogw->contest_id) ? ja0_points(radio->callsign+2)
       : ((radio->modetype == LOG_MODETYPE_CW) ? plogw->cw_pts : (plogw->contest_id == ARRL10M_ID ? 2 : 1));
  {
    const int pts = january_qso_points(plogw->contest_id, plogw->contest_name+2, radio->modetype, radio->bandid, radio->recv_exch+2);
    if (pts >= 0) tmp = pts;
  }
  sprintf(buf1,"%d",tmp);strcat(buf,buf1);strcat(buf,"~"); // 16 points
  strcat(buf,plogw->my_name+2); strcat(buf,"~"); // 17 op name
  strcat(buf,radio->remarks+2); strcat(buf,"~"); // 18 memo
  tmp= radio->cq[radio->modetype]==LOG_CQ ? 1:0;
  sprintf(buf1,"%d",tmp);strcat(buf,buf1);strcat(buf,"~"); // 19 CQ flag
  tmp= radio->dupe;
  sprintf(buf1,"%d",tmp);strcat(buf,buf1);strcat(buf,"~"); // 20 Dupe flag
  tmp=0;
  sprintf(buf1,"%d",tmp);strcat(buf,buf1); strcat(buf,"~");  // 21 reserve  in zlog 10 in here
  //  txnum = 7; // txnum =7+ hostname last letter digit (<3) so that txnum <=9
  txnum = plogw->txnum; // txnum =7+ hostname last letter digit (<3) so that txnum <=9  
  sprintf(buf1,"%d",txnum);strcat(buf,buf1);strcat(buf,"~"); // 22 tx number
  sprintf(buf1,"%d",pwr);strcat(buf,buf1);strcat(buf,"~"); // 23 power code 2 ARRL DX
  sprintf(buf1,"%d",0);strcat(buf,buf1);strcat(buf,"~"); // 24 reserve 2
  // qsoid
  //  tmp= (txnum)* 100000000 + plogw->seqnr *10000 + random(100)*100;
  tmp=plogw->qsoid;
  sprintf(buf1,"%d",tmp);strcat(buf,buf1);strcat(buf,"~"); // 25 qsoid
  if (verbose&4) 	{
    console->print("Freq:");console->println(radio->freq*FREQ_UNIT);
  }
  sprintf(buf1,"%lld",radio->freq*((long long)FREQ_UNIT));strcat(buf,buf1);strcat(buf,"~"); // 26 Freq
  tmp=0; 
  sprintf(buf1,"%d",tmp);strcat(buf,buf1);strcat(buf,"~"); // 27 QSY ihan 0 no ihan 1 ihan
  strcat(buf,plogw->hostname+2);strcat(buf,"~"); // 28 pc name
  tmp=0;
  sprintf(buf1,"%d",tmp);strcat(buf,buf1);strcat(buf,"~"); // 29 Force flag
  sprintf(buf1,"%d",tmp);strcat(buf,buf1);strcat(buf,"~"); // 30 QSL 0 not set 1 PSEQSL 2 NOQSL
  tmp=0;
  sprintf(buf1,"%d",tmp);strcat(buf,buf1); // 31 validity 0 valid 1 invalid
  // example from zLog
  //#ZLOG# PUTQSO ZLOGQSODATA:~45472.5651934954~JA1ZLO~11H~10H~599~599~1~0~12~3~10~~1~0~1~   ~~0~0~10~0~500~0~30252000  ~         ~0~thinkpad~0~0~0
  //#ZLOG# PUTQSO ZLOGQSODATA:~45472.56640625  ~JA1ZLO~11M~10H~599~599~1~0~11~6~  ~~0~0~1~Ron~~1~0~ ~10~ 50~0~1000010089~430054600~0~jk1dvplog~0~0~0
  // from this prog  
  // print	  
  if (verbose&4) 	{
    console->print("QSOzlog:");
    console->println(buf);
  }
  zserver_send(buf);
}


void dump_qso_current(Stream *out) {
  if (!out) out = console;
  // dump current qso
  int pos, memo_pos;
  int len;
  int ret;
  len = sizeof(qso.all);
  pos = qsologf.position();
  memo_pos = pos;
  // pos = pos - len;  // start from the end record
  //pos = 0; // start from the beginning
  pos = info_disp.pos;
  out->print("pos= ");
  out->print(info_disp.pos);
  out->print(" # ");
  out->println(info_disp.pos/sizeof(qso.all));    
  
  if (!qsologf.seek(pos)) {
    if (!plogw->f_console_emu) out->println("file seek failed");
    goto end;
  }
  ret = qsologf.read(qso.all, len);
  if (ret != len) {
    //
    if (!plogw->f_console_emu) {
      out->print("qso not read bytes=");
      out->println(ret);
    }
    goto end;
  }
  // check type
  if (qso.entry.type[0] != 'Q') {
    // not vaild qso
    if (!plogw->f_console_emu) out->println("not valid qso encountered");
    //     goto end;
  }
  // print content
  out->write(qso.all,len); // flush
end:
  if (!qsologf.seek(memo_pos)) {
    if (!plogw->f_console_emu) out->println("file seek to end failed");
  }
}

void dump_qso_log(Stream *out) {
  if (!out) out = console;
  // seek to the first byte and dump
  if (!qsologf.seek(0)) {
    if (!plogw->f_console_emu) out->println("file seek failed");
  }
  if (!plogw->f_console_emu) {
    out->print("printing contents of ");
    out->println(qsologfn);
  }
  int count;
  count = 0;
  int count_buf;char *pbuf;
  count_buf=0;pbuf=buf;
  while (qsologf.available()) {
    char c;
    c = qsologf.read();
    if (count_buf>=512) {
      out->write(buf,count_buf); // flush
      out->flush();
      delay(1); // task switch
      count_buf=0;
      pbuf=buf;
    }
    *pbuf++=c; // store
    count_buf++;
    
  }
  // flush remaining
  out->write(buf,count_buf); // flush
  
  
  if (!plogw->f_console_emu) {
    out->println("\nend printing.");
    out->print("position in file:");
    out->println(qsologf.position());
  }
}

void dump_qso_bak(char *numstr, Stream *out) {
  if (!out) out = console;
  char fname[30];
  sprintf(fname, "/qsobak.%s", numstr);
  if (SD.exists(fname)) {

    out->println(fname);
    out->println("-- begin --");
    File file = SD.open(fname, "r");

    int count_buf;char *pbuf;
    count_buf=0;pbuf=buf;
    
    while (file.available()) {
      char c;
      c = file.read();


      if (count_buf>=512) {
	out->write(buf,count_buf); // flush
	out->flush();
	count_buf=0;
	pbuf=buf;
      }
      *pbuf++=c; // store
      count_buf++;
      
      //      out->print(c);
    }
    // flush remaining
    out->write(buf,count_buf); // flush
    
    out->println("\n-- end --");
    file.close();
  } else {
    out->print(fname);
    out->println("not exist");
  }
}
