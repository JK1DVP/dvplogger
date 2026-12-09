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

#include "Arduino.h"
#include "decl.h"
#include "variables.h"
#include "multi.h"
#include "multi_process.h"
#include "ja0_rules.h"
#include "display.h"
#include "log.h"
#include "so2r.h"
#include "user_contest_md.h"
#include "contest.h"
#include "cty_chk.h"
#include "bandmap.h"

struct multi_list multi_list;

bool split_exchange_fields(const char *src, char separator, struct exchange_fields *out) {
  if (!out) return false;
  memset(out, 0, sizeof(*out));
  if (!src || !*src || separator == '\0') return false;

  const char *field_start = src;
  while (true) {
    if (out->count >= EXCHANGE_MAX_FIELDS) return false;
    const char *sep = strchr(field_start, separator);
    size_t len = sep ? (size_t)(sep - field_start) : strlen(field_start);
    if (len == 0 || len > LEN_EXCH) return false;
    memcpy(out->field[out->count], field_start, len);
    out->field[out->count][len] = '\0';
    out->count++;
    if (!sep) break;
    field_start = sep + 1;
  }
  return out->count > 0;
}

static bool cqwwrtty_valid_qth(const char *qth) {
  if (!qth || !*qth) return false;
  if (strcasecmp(qth, "DX") == 0) return true;

  // Reuse the ARRLDX W/VE table.  Its Canadian spellings NT/PE are legacy;
  // CQ WW RTTY requires NWT/PEI, so translate only for the shared lookup.
  const char *lookup = qth;
  if (strcasecmp(qth, "NWT") == 0) lookup = "NT";
  else if (strcasecmp(qth, "PEI") == 0) lookup = "PE";

  for (int i = 0; i < N_MULTI && multi_arrldx.mul[i][0] != '\0'; ++i) {
    if (strcasecmp(lookup, multi_arrldx.mul[i]) == 0) return true;
  }
  return false;
}

bool normalize_cqwwrtty_exchange(char *s, size_t size) {
  if (!s || size == 0 || !*s) return false;

  struct exchange_fields fields;
  if (!split_exchange_fields(s, '/', &fields)) return false;
  if (fields.count < 1 || fields.count > 2) return false;

  const char *zone_s = fields.field[0];
  for (const char *p = zone_s; *p; ++p)
    if (!isdigit((unsigned char)*p)) return false;
  int zone = atoi(zone_s);
  if (zone < 1 || zone > 40) return false;

  const char *qth = (fields.count == 2) ? fields.field[1] : "DX";
  if (!cqwwrtty_valid_qth(qth)) return false;

  char uqth[LEN_EXCH + 1];
  size_t qlen = strlen(qth);
  if (qlen >= sizeof(uqth)) return false;
  for (size_t i = 0; i < qlen; ++i) uqth[i] = toupper((unsigned char)qth[i]);
  uqth[qlen] = '\0';

  int n = snprintf(s, size, "%02d/%s", zone, uqth);
  return n > 0 && (size_t)n < size;
}


bool validate_cqwwrtty_exchange_for_call(const char *exchange, const char *callsign) {
  printf("CQWWRTTY DIAG begin call=[%s] exch=[%s]\n",
         callsign ? callsign : "(null)", exchange ? exchange : "(null)");
  if (!exchange || !*exchange || !callsign || !*callsign) {
    printf("CQWWRTTY DIAG FAIL reason=empty-input\n");
    return false;
  }

  char normalized[LEN_EXCH + 1];
  strlcpy(normalized, exchange, sizeof(normalized));
  if (!normalize_cqwwrtty_exchange(normalized, sizeof(normalized))) {
    printf("CQWWRTTY DIAG FAIL reason=normalize raw=[%s]\n", exchange);
    return false;
  }
  printf("CQWWRTTY DIAG normalized=[%s]\n", normalized);

  struct exchange_fields fields;
  if (!split_exchange_fields(normalized, '/', &fields) || fields.count != 2) {
    printf("CQWWRTTY DIAG FAIL reason=split normalized=[%s] count=%d\n",
           normalized, fields.count);
    return false;
  }
  printf("CQWWRTTY DIAG split count=%d zone=[%s] qth=[%s]\n",
         fields.count, fields.field[0], fields.field[1]);

  // Use the existing CTY lookup, including its per-prefix CQ-zone overrides.
  char callbuf[LEN_CALLSIGN + 1];
  char entity[10], entity_desc[40], cqzone[4], ituzone[4], continent[4];
  char lat[10], lon[10], tz[10];
  strlcpy(callbuf, callsign, sizeof(callbuf));
  int cty_ret = get_entity_info(callbuf, entity, entity_desc, cqzone, ituzone,
                                continent, lat, lon, tz);
  printf("CQWWRTTY DIAG cty ret=%d callbuf=[%s] entity=[%s] cqzone=[%s] itu=[%s] cont=[%s]\n",
         cty_ret, callbuf, cty_ret ? entity : "", cty_ret ? cqzone : "",
         cty_ret ? ituzone : "", cty_ret ? continent : "");
  if (!cty_ret) {
    printf("CQWWRTTY DIAG FAIL reason=cty-not-found\n");
    return false;
  }

  // Do not require the CTY-derived CQ zone to match the received zone here.
  // CQWW uses the station location; a callsign prefix is not authoritative for
  // portable/remote operation.  Zone validity itself is checked by CQZONE.

  const bool is_continental_wve =
      (strcasecmp(entity, "K") == 0 || strcasecmp(entity, "VE") == 0);
  const bool qth_is_dx = (strcasecmp(fields.field[1], "DX") == 0);
  const bool qth_valid = cqwwrtty_valid_qth(fields.field[1]);
  printf("CQWWRTTY DIAG classify wve=%d qth_is_dx=%d qth_valid=%d entity=[%s]\n",
         is_continental_wve ? 1 : 0, qth_is_dx ? 1 : 0, qth_valid ? 1 : 0, entity);

  // Continental USA/Canada require a valid W/VE QTH.  All other entities,
  // including KL (Alaska) and KH6 (Hawaii), use DX in the Cabrillo QTH field.
  bool result = is_continental_wve ? (!qth_is_dx && qth_valid) : qth_is_dx;
  printf("CQWWRTTY DIAG result=%s call=[%s] exch=[%s]\n",
         result ? "OK" : "NG", callsign, normalized);
  return result;
}

// initialize multi for the given bands with given multi_item
void init_multi(const struct multi_item *multi, int start_band, int stop_band) {
  //	multi_list.multi = &multi_tama;
  //	multi_list.multi = &multi_tokyouhf;
  //	multi_list.multi = &multi_cqzones;
  if (start_band<0) {
    // all band
    start_band=1;
    stop_band=N_BAND-1;
  }
  if (stop_band<0) {
    stop_band=N_BAND-1;
  }
  if (start_band>=N_BAND||stop_band>=N_BAND) {
    start_band=N_BAND-1;
    stop_band=N_BAND-1;
  }
  // each band init
  for (int iband=start_band;iband<=stop_band;iband++) {
    multi_list.multi[iband-1]=multi;     // set multi here
    if (multi==NULL) {
      //  if (multi_list.multi == NULL) {
      multi_list.n_multi[iband-1] = 0;
    } else {
      // count n_multi for each band
      if (!plogw->f_console_emu) {
	plogw->ostream->print("band:");
	plogw->ostream->print(iband);
	plogw->ostream->print(":");
	plogw->ostream->print(band_str[iband-1]);
      }
      for (int i = 0; i < N_MULTI; i++) {
	if (*multi_list.multi[iband-1]->mul[i] == '\0' ||
	    *multi_list.multi[iband-1]->name[i] == '\0' ) {
	  // end of the list
	  multi_list.n_multi[iband-1] = i;
	  break;
	} else {
	  if (!plogw->f_console_emu) {
	    //	    plogw->ostream->print(multi_list.multi[iband-1]->mul[i]);
	    //	    plogw->ostream->print(" ");
	    //	    plogw->ostream->print(multi_list.multi[iband-1]->name[i]);
	    //	    plogw->ostream->println(" ");
	  }
	}
      }
      if (!plogw->f_console_emu) {
	plogw->ostream->print(" N multi=");
	plogw->ostream->println(multi_list.n_multi[iband-1]);
      }
      // clear worked list
      for (int i = 0; i < multi_list.n_multi[iband-1]; i++) {
	//	for (int iband = 0; iband < N_BAND; iband++) {
	multi_worked_set(&multi_list, iband-1, i, false);
      }
    }
  }
}

void clear_multi_worked() {
  // Clear the complete bitmap, including index-only ALL JA0 multipliers.
  memset(multi_list.multi_worked_bits, 0, sizeof(multi_list.multi_worked_bits));
}

// 0..127 regional, 128..474 CTY entities, 475..477 maritime.
static_assert(128 + sizeof(entity_infos)/sizeof(entity_infos[0]) + 3 <= ARRL10M_STRIDE,
              "ARRL10m entity range overflow");
static_assert(2 * ARRL10M_STRIDE <= N_MULTI, "ARRL10m bitmap too small");
static constexpr int arrl10m_mm_base = 128 + sizeof(entity_infos)/sizeof(entity_infos[0]);

int arrl10m_multi(const char *exchange, const char *call, int band, int mode, bool spot) {
  if (!arrl10m_band_mode_ok(band, mode) || !call || !*call) return -1;
  const int offset = mode == LOG_MODETYPE_PH ? ARRL10M_STRIDE : 0;
  const char *s = exchange ? exchange : "";
  size_t len = strlen(call);
  if (len >= 3 && strcasecmp(call + len - 3, "/MM") == 0) {
    if (*s == 'R' || *s == 'r') ++s;
    return s[0] >= '1' && s[0] <= '3' && s[1] == 0
      ? offset + arrl10m_mm_base + s[0] - '1' : -1;
  }
  int entity = cty_entity_index(call);
  if (entity < 0 || entity >= (int)(sizeof(entity_infos)/sizeof(entity_infos[0]))) return -1;
  const char *prefix = entity_infos[entity].entity;
  bool us = !strcmp(prefix,"K") || !strcmp(prefix,"KL") || !strcmp(prefix,"KH6");
  bool ve = !strcmp(prefix,"VE");
  bool xe = !strcmp(prefix,"XE");
  if (us || ve || xe) {
    if (!strcasecmp(s,"NL")) s = "NF";
    if (!strcasecmp(s,"PEI")) s = "PE";
    if (!strcasecmp(s,"NWT")) s = "NT";
    for (int i = 0; i < 128 && multi_arrl10m.mul[i] && *multi_arrl10m.mul[i]; ++i) {
      // Existing table: 51 US/DC, 14 Canada, 32 Mexico.
      if ((us && i < 51) || (ve && i >= 51 && i < 65) || (xe && i >= 65)) {
        if (!strcasecmp(s, multi_arrl10m.mul[i])) return offset + i;
      }
    }
    return -1;
  }
  if (!spot) {
    bool nonzero = false;
    if (!*s) return -1;
    for (; *s; ++s) {
      if (*s < '0' || *s > '9') return -1;
      if (*s != '0') nonzero = true;
    }
    if (!nonzero) return -1;
  }
  return offset + 128 + entity;
}

int multi_check_qso(char *exchange, const char *call, int band, int mode, bool spot) {
  if (plogw->contest_id == ARRL10M_ID) return arrl10m_multi(exchange, call, band, mode, spot);
  return exchange ? multi_check(exchange, band) : -1;
}

const char *arrl10m_multi_name(int index) {
  if (index < 0 || index >= 2 * ARRL10M_STRIDE) return "Unknown";
  index %= ARRL10M_STRIDE;
  if (index < 97) return multi_arrl10m.name[index];
  if (index >= 128 && index < arrl10m_mm_base) return entity_infos[index - 128].entity_desc;
  if (index == arrl10m_mm_base) return "ITU Region 1";
  if (index == arrl10m_mm_base + 1) return "ITU Region 2";
  if (index == arrl10m_mm_base + 2) return "ITU Region 3";
  return "Unknown";
}

int arrl10m_multi_count(int mode) {
  int offset = mode == LOG_MODETYPE_PH ? ARRL10M_STRIDE : 0;
  int n = 0;
  for (int i = 0; i < ARRL10M_STRIDE; ++i)
    if (multi_worked_get(&multi_list, ARRL10M_BAND - 1, offset + i)) ++n;
  return n;
}

int multi_check(char *s,int bandid) {   // s: exch (such as in plogw->recv_exch +2)
  return multi_check_option(s,bandid,0);
}

int check_kennai(char *s,int len) // if *s shows kennai stations in the current contest return 1 else 0
{
    char exch_head[10];char multi_ken[10];
    int ken_number;
    ken_number=(plogw->multi_type & 0xff00)>>8;
    if (ken_number>=100) {
      sprintf(multi_ken,"%03d",ken_number);
    } else {
      sprintf(multi_ken,"%02d",ken_number);
    }
    //    plogw->ostream->print("ken:");
    //    plogw->ostream->println(multi_ken);
    *exch_head='\0';
    strncat(exch_head,s,len);
    //    plogw->ostream->print("exch_ken:");
    //    plogw->ostream->println(exch_head);
    if (strncmp(exch_head,multi_ken,strlen(multi_ken))==0) {
      // contest kennai stations just search for acag entries
      // let the later multi check routine do the job
      return 1;
    } else {
      // contest kengai stations
      // special search for the later ACAG entry (allja entries)
      return 0;

    }
}

// Lists of prefecture numbers used by regional contests.
struct area_ken_definition {
  uint8_t id;
  uint8_t ken[8];
  uint8_t count;
};
static const area_ken_definition area_ken_numbers[] = {
  {AREA_JA9, {28, 29, 30}, 3}, // Toyama, Fukui, Ishikawa
  {AREA_KYUSHU, {40, 41, 42, 43, 44, 45, 46, 47}, 8}
};

static bool area_has_prefecture(const char *s, int area_id) {
  if (!s || !isdigit((unsigned char)s[0]) ||
      !isdigit((unsigned char)s[1])) return false;
  int ken = (s[0] - '0') * 10 + (s[1] - '0');
  for (const auto &area : area_ken_numbers) {
    if (area.id != area_id) continue;
    for (int i = 0; i < area.count; ++i)
      if (area.ken[i] == ken) return true;
    return false;
  }
  return false;
}

int multi_check_option(char *s,int bandid,int option) {   // s: exch (such as in plogw->recv_exch +2)
  // now option is not used
  // check multi for the bandid

  if (bandid<=0|| bandid>N_BAND) return -1;
  //if (bandid<=0|| bandid>N_BAND) return 0;  

  if (plogw->contest_id == TOYAMA_EMERGENCY_ID) return -2;
  if (multi_list.multi[bandid-1] == NULL) return 0;
  char exch_buf[10];
  char compound_multi_buf[10];  // field 0 of a compound exchange (e.g. CQWWRTTY zone)
  int len;
  int tmp;
  len = strlen(s);
  if (verbose & 4) {
    console->print("multi_type=");
    console->println(plogw->multi_type);
  }
  int idx_multi_start=0; // start index to search target multiplier
  int idx_multi_end=multi_list.n_multi[bandid-1]; // start index to search target multiplier
  if (plogw->contest_id == 18) {
    //    plogw->ostream->println("contest_id == 18");
    idx_multi_end=MULTI_ACAG_ALLJA_OFS;
  }
  switch (plogw->multi_type &0xff) {
  case MULTI_TYPE_USER_MD:
    return user_md_multi_check(s, bandid);
  case MULTI_TYPE_CQWWRTTY: {
    char normalized[LEN_EXCH + 1];
    strlcpy(normalized, s, sizeof(normalized));
    if (!normalize_cqwwrtty_exchange(normalized, sizeof(normalized))) return -1;

    // Validate the compound exchange first, then feed only field 0 (CQ Zone)
    // to the existing CQ-zone multiplier lookup.
    struct exchange_fields fields;
    if (!split_exchange_fields(normalized, '/', &fields) || fields.count != 2) return -1;
    // multi_cqzones stores 1..9 without a leading zero.  Keep 03/CA in the
    // log, but use "3" for the existing multiplier-table lookup.
    snprintf(compound_multi_buf, sizeof(compound_multi_buf), "%d", atoi(fields.field[0]));
    s = compound_multi_buf;
    len = strlen(s);
    break;
  }
  case MULTI_TYPE_NORMAL: // multi same as number
  case MULTI_TYPE_CQWW: // multi same as number     
  case MULTI_TYPE_JARL_PWR_NOMULTICHK: // jarl contest power_code but no multi-check performed (like ACAG)
    break;
  case MULTI_TYPE_KENNAI_KJ:
    // check KenJin stations
    if (len>=2) {
      if (strncasecmp(s+len-2,"KJ",2)==0) { // tailing with KJ
	len-=2;
	if (check_kennai(s,len)) {
	  //      plogw->ostream->println("kennai");      
	  idx_multi_end=MULTI_ACAG_ALLJA_OFS;
	  break;
	} else {
	  return -1; // Kengai and KJ NG
	}
      } else {
	// ken number contests
	if (check_kennai(s,len)) {
	  //      plogw->ostream->println("kennai");      
	  idx_multi_end=MULTI_ACAG_ALLJA_OFS;
	} else {
	  //      plogw->ostream->println("kengai");
	  idx_multi_start=MULTI_ACAG_ALLJA_OFS;
	}
	break;
      }
    }
    break;
  case MULTI_TYPE_AREA_INT:
  case MULTI_TYPE_AREA_OUT: {
    const int area_id = (plogw->multi_type >> 8) & 0xff;
    const bool in_area = len >= 4 && area_has_prefecture(s, area_id);
    // A bare area-prefecture code is not a valid JCC/JCG exchange.
    if (len == 2 && area_has_prefecture(s, area_id)) return -1;
    if (in_area) {
      idx_multi_end = MULTI_ACAG_ALLJA_OFS;
    } else if ((plogw->multi_type & 0xff) == MULTI_TYPE_AREA_INT) {
      idx_multi_start = MULTI_ACAG_ALLJA_OFS;
    } else {
      return -1;
    }
    break;
  }
  case MULTI_TYPE_OSAKA_INT:
    // Only Osaka (25...) exchanges may have a trailing Y or X.
    // Keep the suffix in the logged exchange; remove it only for lookup.
    if (len > 1 && (s[len - 1] == 'Y' || s[len - 1] == 'y' ||
                    s[len - 1] == 'X' || s[len - 1] == 'x')) {
      if (!check_kennai(s, len - 1)) return -1;
      --len;
    }
    __attribute__((fallthrough));
  case MULTI_TYPE_KENNAI:
    // ken number contests
    if (check_kennai(s,len)) {
      //      plogw->ostream->println("kennai");      
      idx_multi_end=MULTI_ACAG_ALLJA_OFS;
    } else {
      //      plogw->ostream->println("kengai");
      idx_multi_start=MULTI_ACAG_ALLJA_OFS;
    }
    break;
  case MULTI_TYPE_KENGAI_KJ:
    // check KenJin stations
    if (len>2) {
      if (strncasecmp(s+len-2,"KJ",2)==0) { // tailing with KJ
	len-=2;
      }
    }
    __attribute__((fallthrough)); // validate the remaining exchange as KENGAI
  case MULTI_TYPE_OSAKA_OUT:
    if ((plogw->multi_type & 0xff) == MULTI_TYPE_OSAKA_OUT &&
        len > 1 && (s[len - 1] == 'Y' || s[len - 1] == 'y' ||
                    s[len - 1] == 'X' || s[len - 1] == 'x')) {
      // Only Osaka exchanges may have this suffix.
      if (!check_kennai(s, len - 1)) return -1;
      --len;
    }
    __attribute__((fallthrough));
  case MULTI_TYPE_KENGAI:
    // ken number contests
    if (check_kennai(s,len)) {
      //      plogw->ostream->println("kennai");
      idx_multi_end=MULTI_ACAG_ALLJA_OFS;
    } else {
      return -1;
    }
    break;
  case MULTI_TYPE_AA: // all chrs should be numeric
    tmp=0;
    for (int i=0;i<len;i++) {
      if (!isdigit(s[i])) {
	tmp=1;
	break;
      }
    }
    if (tmp==0) {
      return 0;
    }
    return -1;
    break;
  case MULTI_TYPE_JARL_PWR: // jarl contest: ignore last character (power code)
    if (verbose & 1) printf("JARL contest\n");
    // check power character
    char c;
    c = *(s + len - 1);
    if (c != 'P' && c != 'M' && c != 'L' && c != 'H' && c != 'Q') {
      if (verbose & 1) {
	printf("wrong powercode\n");
      }
      return -1;
    }
    len--;
    break;

  case MULTI_TYPE_KCWA: { // KCJ prefecture/subprefecture + serial (001...)
    // Accept e.g. FI001, KT123, and longer serials after 999.
    // A bare two-letter multiplier must not count as a valid exchange.
    if (len < 5 || !isalpha((unsigned char)s[0]) ||
        !isalpha((unsigned char)s[1])) return -1;
    for (int i = 2; i < len; ++i) {
      if (!isdigit((unsigned char)s[i])) return -1;
    }
    bool has_nonzero_digit = false;
    for (int i = 2; i < len; ++i) {
      if (s[i] != '0') { has_nonzero_digit = true; break; }
    }
    if (!has_nonzero_digit) return -1;
    len = 2;
    break;
  }
  case MULTI_TYPE_NOCHK_LASTCHR: // ignore last character (JA8 contest) no check for the last character
    len--;
    break;
  case MULTI_TYPE_ARRLDX: //  US W/VE stations send a signal report and their state or province. 
    //  DX stations send a signal report and power as a number or abbreviation.
    if (isdigit(s[0])|| (s[0]=='K')) {
      return 0; // allow starting by a number or K (killo)
    }
    break;
  case MULTI_TYPE_ARRL10M:
    return -1; // must use multi_check_qso with callsign and mode

  case MULTI_TYPE_GL_NUMBERS: // HS was  check GL or numbers
    if (len==4) {
      // check
      if (isalpha(s[0]) && isalpha(s[1]) && isdigit(s[2]) && isdigit(s[3])) {
	return 0; // acceptable GL multi 
      }
    }
    break;
  case MULTI_TYPE_UEC:  // UEC contest H/I/L/UEC
    if (strcmp(s + len - 1, "I") == 0) {
      // I
      len--;
      break;
    } else if (strcmp(s + len - 1, "H") == 0) {
      len--;
      break;
    } else if (strcmp(s + len - 1, "L") == 0) {
      len--;
      break;
    } else {
      if (len >= 3) {
	if (strcmp(s + len - 3, "UEC") == 0) {
	  len -= 3;
	  break;
	}
      }
      return -1;
    }
    break;

  }

  if (len < 1) return -1;
  *exch_buf = '\0';
  strncat(exch_buf, s, len);
  //  plogw->ostream->print("idx_multi_start:");  
  //  plogw->ostream->println(idx_multi_start);
  //  plogw->ostream->print("idx_multi_end:");  
  //  plogw->ostream->println(idx_multi_end); 
  for (int i = idx_multi_start; i < idx_multi_end; i++) {
    if (strcmp(multi_list.multi[bandid-1]->mul[i], exch_buf) == 0) {
      // hit
      //      log_d(VERBOSE_UI,"hit %d\n",i);      
      return i;
    }
  }
  //  log_d(VERBOSE_UI,"not hit anything\n");
  return -1;
}


void print_multi_list(Stream *out)
{
  if (!out) out = console;
  if (plogw->contest_id == ARRL10M_ID) {
    out->printf("ARRL10m CW=%d SSB=%d\n", arrl10m_multi_count(LOG_MODETYPE_CW), arrl10m_multi_count(LOG_MODETYPE_PH));
    for (int i = 0; i < ARRL10M_STRIDE; ++i) {
      bool cw = multi_worked_get(&multi_list, ARRL10M_BAND - 1, i);
      bool ph = multi_worked_get(&multi_list, ARRL10M_BAND - 1, i + ARRL10M_STRIDE);
      if (cw || ph) out->printf("%c%c %s\n", cw ? 'C' : '-', ph ? 'P' : '-', arrl10m_multi_name(i));
    }
    return;
  }
  struct radio *radio;
  radio=so2r.radio_selected();
  // show multi list below
  if (radio->bandid >= 1) {
    if ( (multi_list.multi[radio->bandid-1] != NULL) ) {

      sprintf(dp->lcdbuf, "Multi in %s MHz", band_str[radio->bandid - 1]);
      out->println(dp->lcdbuf);
      //      display_printStr(dp->lcdbuf, 13);

      char buf1[10];
      int count;
      int len;
      count = 0;
      int countrow;
      countrow = 0;
      *dp->lcdbuf = '\0';

      for (int i = 0; i < multi_list.n_multi[radio->bandid-1]; i++) {
	if (i >= multi_list.n_multi[radio->bandid-1]) break;
	sprintf(buf1, "%c%s ", multi_worked_get(&multi_list, radio->bandid - 1, i) ? '*' : ' ', multi_list.multi[radio->bandid-1]->mul[i]);
	len = strlen(buf1);
	if (count + len > 80) {  // use next row
	  out->println(dp->lcdbuf);
	  *dp->lcdbuf = '\0';
	  count = 0;
	  // check row
	  //	  if (countrow>2) { // no displayable area available
	  //	    break;
	  //	  }
	  countrow++;
	}
	strcat(dp->lcdbuf, buf1);
	count += len;
      }
      out->println(dp->lcdbuf);

    }

  }
}

int multi_check_old() {
  struct radio *radio;
  radio = so2r.radio_selected();
  if (multi_list.multi[radio->bandid-1] == NULL) return 0;
  char exch_buf[10];
  int len;
  len = strlen(radio->recv_exch + 2);
  switch (plogw->multi_type) {
    case 0:
    case 3:  // jarl contest power_code but no multi-check performed
      break;
    case 1:
      // jarl contest ignore last character
      if (verbose & 1) plogw->ostream->println("JARL contest");
      // check power character
      char c;
      c = *(radio->recv_exch + 2 + len - 1);
      if (c != 'P' && c != 'M' && c != 'L' && c != 'H' && c != 'Q') {
        if (verbose & 1) {
          plogw->ostream->println("wrong powercode");
        }
        return -1;
      }
      len--;
      break;
    case 4:
      // ignore last character (JA8 contest)
      len--;
      break;
    case 2:  // UEC contest H/I/L/UEC
      if (strcmp(radio->recv_exch + 2 + len - 1, "I") == 0) {
        // I
        len--;
        break;
      } else if (strcmp(radio->recv_exch + 2 + len - 1, "H") == 0) {
        len--;
        break;
      } else if (strcmp(radio->recv_exch + 2 + len - 1, "L") == 0) {
        len--;
        break;
      } else {
        if (len >= 3) {
          if (strcmp(radio->recv_exch + 2 + len - 3, "UEC") == 0) {
            len -= 3;
            break;
          }
        }
        return -1;
      }

      break;
  }
  if (verbose & 1) {
    plogw->ostream->print(radio->recv_exch + 2);
    plogw->ostream->print(":len=");
    plogw->ostream->println(len);
  }
  if (len < 1) return -1;
  *exch_buf = '\0';
  strncat(exch_buf, radio->recv_exch + 2, len);
  for (int i = 0; i < multi_list.n_multi[radio->bandid-1]; i++) {
    //	plogw->ostream->print(i);
    //	plogw->ostream->print(":");
    //	plogw->ostream->print(multi_list.multi->mul[i]);
    //	plogw->ostream->print(":");
    //	plogw->ostream->println(plogw->recv_exch+2);
    if (strcmp(multi_list.multi[radio->bandid-1]->mul[i], exch_buf) == 0) {
      // hit
      return i;
    }
  }
  return -1;
}

void entry_multiplier(struct radio *radio) {
  //  struct radio *radio;
  //  radio = so2r.radio_selected();
  if (ja0_contest(plogw->contest_id)) {
    if (!ja0_band_ok(plogw->contest_id, radio->bandid)) return;
    int multi = ja0_multi_index(plogw->my_callsign+2,radio->callsign+2);
    if (multi >= 0 && multi < N_MULTI) {
      if (!multi_worked_get(&multi_list,radio->bandid-1,multi))
        score.nmulti[radio->bandid-1]++;
      multi_worked_set(&multi_list,radio->bandid-1,multi,true);
    }
    return;
  }
  if (multi_list.multi[radio->bandid-1] == NULL) return;
  if (radio->multi < 0) return;
  if (radio->multi >= (plogw->contest_id == ARRL10M_ID ? 2 * ARRL10M_STRIDE : multi_list.n_multi[radio->bandid-1])) {
    if (!plogw->f_console_emu) {
      plogw->ostream->print("errortic multi id:");
      plogw->ostream->println(radio->multi);
    }
    return;
  }
  // new multi check ?
  const bool new_multi = !multi_worked_get(&multi_list, radio->bandid - 1, radio->multi);
  if (new_multi) {
    // new multi found
    // if (verbose & 1) {
    //	  plogw->ostream->print("new multi:");plogw->ostream->println(plogw->multi);
    // }
    score.nmulti[radio->bandid - 1]++;
  }
  if (verbose&4) {
    console->print("entry_multiplier() radio=");console->print((int)radio->rig_idx);
    console->print(" bandid=");console->print((int)radio->bandid);console->print(" multi=");console->println((int)radio->multi);
  }
  multi_worked_set(&multi_list, radio->bandid - 1, radio->multi, true);
  if (new_multi && plogw->contest_id == ARRL10M_ID) bandmap_arrl10m_refresh_multi(radio->multi);
}


// reverse search multi name and
// return with the index of multi if found name, otherwise return -1
void reverse_search_multi() {
  struct radio *radio;
  radio = so2r.radio_selected();
  
  if (multi_list.multi[radio->bandid-1] == NULL) return;
  // input is remarks until space
  // copy to buf
  char buf[128];
  int count;
  count = 0;
  char *p, *p1;
  p = radio->remarks + 2;
  p1 = buf;
  while (*p && count < 128) {
    if (*p == ' ') {
      break;
    }
    if (*p == '_') {
      *p1++ = ' '; // replace _ to space
      p++;
    } else {
      *p1++ = *p++;
    }
    count++;
  }
  *p1 = '\0';
  if (!plogw->f_console_emu) {
    plogw->ostream->print("reverse searching:");
    plogw->ostream->println(buf);
    sprintf(dp->lcdbuf, "reverse searching\n%s\n",p1);    
    upd_display_info_flash(dp->lcdbuf);    
  }
  int len;
  len=strlen(buf);

  for (int i = 0; i < multi_list.n_multi[radio->bandid-1]; i++) {
    if (strncasecmp(multi_list.multi[radio->bandid-1]->name[i], buf,len) == 0) {
      // hit
      //multi_list.multi->mul[i];
      //return i;
      if (!plogw->f_console_emu) {
        plogw->ostream->print("found ");
        plogw->ostream->println(multi_list.multi[radio->bandid-1]->mul[i]);
	sprintf(dp->lcdbuf, "found=%s\n%s\n",
		multi_list.multi[radio->bandid-1]->mul[i],
		multi_list.multi[radio->bandid-1]->name[i]);
	upd_display_info_flash(dp->lcdbuf);    
      }

      // replace recv_exch with searched multi
      strcpy(radio->recv_exch + 2, multi_list.multi[radio->bandid-1]->mul[i]);
      radio->recv_exch[1] = strlen(radio->recv_exch + 2);  // cursor to the end of multi
      radio->ptr_curr = 1;
      upd_display();
      return;
    }
  }
  sprintf(dp->lcdbuf, "not found\n");
  upd_display_info_flash(dp->lcdbuf);    
  // not found
  return;
}
