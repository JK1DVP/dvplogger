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

#ifndef FILE_MULTI_PROCESS_H
#define FILE_MULTI_PROCESS_H
#include "multi.h"
#include "contest.h"

void init_multi(const struct multi_item *multi, int start_band, int stop_band) ;
//void init_multi() ;
void clear_multi_worked() ;
int multi_check_option(char *s,int bandid,int option);   // s: exch (such as in plogw->recv_exch +2)
int multi_check(char *s,int bandid);
// ARRL10m uses disjoint CW/phone ranges within the existing 10m bitmap.
constexpr int ARRL10M_ID = 20;
constexpr int ARRL10M_BAND = 6;
constexpr int ARRL10M_STRIDE = 512;
int arrl10m_multi(const char *exchange, const char *call, int band, int mode, bool spot = false);
int multi_check_qso(char *exchange, const char *call, int band, int mode, bool spot = false);
const char *arrl10m_multi_name(int index);
int arrl10m_multi_count(int mode);
static inline bool arrl10m_band_mode_ok(int band, int mode) {
  return band == ARRL10M_BAND && (mode == LOG_MODETYPE_CW || mode == LOG_MODETYPE_PH);
}
#define EXCHANGE_MAX_FIELDS 3
struct exchange_fields {
  int count;
  char field[EXCHANGE_MAX_FIELDS][LEN_EXCH + 1];
};

// Generic compound-exchange parser. Contest-specific code decides the separator
// and validates/normalizes the meaning of each field.
bool split_exchange_fields(const char *src, char separator, struct exchange_fields *out);
bool normalize_cqwwrtty_exchange(char *s, size_t size);   // CQWWRTTY: ZONE[/QTH]
bool validate_cqwwrtty_exchange_for_call(const char *exchange, const char *callsign);
//int multi_check(char *s);
void print_multi_list(Stream *out = nullptr);
int multi_check_old() ;
extern struct multi_list multi_list;
void entry_multiplier(struct radio *radio);
void reverse_search_multi() ;

#endif
