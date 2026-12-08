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

#ifndef FILE_MULTI_H
#define FILE_MULTI_H
#include "decl.h"
#include "variables.h"

#define MULTI_TYPE_NORMAL 0
#define MULTI_TYPE_JARL_PWR 1
#define MULTI_TYPE_JARL 1
#define MULTI_TYPE_UEC 2  
#define MULTI_TYPE_JARL_PWR_NOMULTICHK 3
#define MULTI_TYPE_NOCHK_LASTCHR 4
#define MULTI_TYPE_GL_NUMBERS 5  // HSWAS
#define MULTI_TYPE_ARRLDX 6 //
#define MULTI_TYPE_ARRL10M 7 //
#define MULTI_TYPE_CQWW 8 // CQWW contest same as MULTI_TYPE_NORMAL but indicates this is DX contest to show entity information
#define MULTI_TYPE_KCWA 9 // check only head two letters 
#define MULTI_TYPE_AA 10 // check only head two letters 
#define MULTI_TYPE_KENGAI 11 // JARL Ken type contest  multi_type & 0xff00 >> 8 will give ken number
#define MULTI_TYPE_KENNAI 12 // JARL Ken type contest  multi_type & 0xff00 >> 8 will give ken number
#define MULTI_TYPE_KENGAI_KJ 13 // JARL Ken type contest  multi_type & 0xff00 >> 8 will give ken number and allow KenJin stations
#define MULTI_TYPE_KENNAI_KJ 14 // JARL Ken type contest  multi_type & 0xff00 >> 8 will give ken number and allow KenJin stations 
#define MULTI_TYPE_USER_MD 15 // CTESTWIN .MD user-defined multiplier
#define MULTI_TYPE_CQWWRTTY 16 // CQ WW RTTY: CQ zone plus W/VE QTH (or DX)
#define MULTI_TYPE_OSAKA_INT 17 // Osaka in-prefecture: optional Y/X, then KENNAI
#define MULTI_TYPE_OSAKA_OUT 18 // Osaka out-of-prefecture: optional Y/X, then KENGAI
// AREA types use an area ID in the high bits of multi_type.
#define MULTI_TYPE_AREA_INT 19
#define MULTI_TYPE_AREA_OUT 20
#define AREA_JA9 1
#define AREA_KYUSHU 2
#define MULTI_ACAG_ALLJA_OFS 1345  //  allja multi beyond the index 


struct multi_item {
  const char *mul[N_MULTI];
  const char *name[N_MULTI];
};

struct multi_list {
  const struct multi_item *multi[N_BAND]; // multi item definition for each band
  // index is iband-1 (iband=1... N_BAND)
  int n_multi[N_BAND]; // number of multi defined for each band
  // One bit per multiplier instead of one byte per multiplier.
  uint8_t multi_worked_bits[N_BAND][(N_MULTI + 7) / 8];
};
static inline bool multi_worked_get(const struct multi_list *list, int band, int multi) {
  if (!list || band < 0 || band >= N_BAND || multi < 0 || multi >= N_MULTI) return false;
  return (list->multi_worked_bits[band][multi >> 3] & (uint8_t)(1U << (multi & 7))) != 0;
}

static inline void multi_worked_set(struct multi_list *list, int band, int multi, bool worked) {
  if (!list || band < 0 || band >= N_BAND || multi < 0 || multi >= N_MULTI) return;
  uint8_t *cell = &list->multi_worked_bits[band][multi >> 3];
  const uint8_t mask = (uint8_t)(1U << (multi & 7));
  if (worked) *cell |= mask;
  else *cell &= (uint8_t)~mask;
}

static inline void multi_worked_clear_band(struct multi_list *list, int band) {
  if (!list || band < 0 || band >= N_BAND) return;
  memset(list->multi_worked_bits[band], 0, sizeof(list->multi_worked_bits[band]));
}
//extern void init_multi();
//extern int multi_check(char *s);
//extern int multi_check_old();
//extern void set_arrl_multi();

//extern struct multi_item multi_arrl;
extern struct multi_item multi_test_line ;
extern const struct multi_item multi_aatest ;
extern const struct multi_item multi_musashino_line;
extern const struct multi_item multi_hswas ;
extern const struct multi_item multi_kcj;
extern const struct multi_item multi_saitama_int ;
extern const struct multi_item multi_tokyouhf ;
extern const struct multi_item multi_cqzones ;
extern const struct multi_item multi_tama;
extern const struct multi_item multi_tmtest;
extern const struct multi_item multi_kantou;
extern const struct multi_item multi_allja;
extern const struct multi_item multi_knint;
extern const struct multi_item multi_yk;
extern const struct multi_item multi_ja8out;
extern const struct multi_item multi_yntest;
extern const struct multi_item multi_acag;
extern const struct multi_item multi_arrldx;
extern const struct multi_item multi_arrl10m;
extern const struct multi_item multi_tki;
extern const struct multi_item multi_okhotskint;
extern const struct multi_item multi_okhotskout;
extern const struct multi_item multi_ja5int;
extern const struct multi_item multi_ja5out;
extern const struct multi_item multi_aomori_int;
extern const struct multi_item multi_aomori_out;
extern const struct multi_item multi_iburihidakaout;
extern const struct multi_item multi_iburihidakaint;
extern const struct multi_item multi_giga0area;


#endif
