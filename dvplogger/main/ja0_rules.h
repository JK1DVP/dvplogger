#ifndef DVPLOG_JA0_RULES_H
#define DVPLOG_JA0_RULES_H
// ALL JA0 1.8/3.5/7 MHz. Zero-area applies to home 0 calls and /0 operations.
// Caller must supply an actual callsign (not received serial exchange).
#include <ctype.h>
#include <stddef.h>
#include <string.h>
static inline bool ja0_contest(int id) { return id==51 || id==52 || id==53; }
static inline bool ja0_band_ok(int id, int band) {
  // DVPlogger band indexes: inspect the corresponding bandid_str if changed.
  return (id == 51 && band == 2) || (id == 52 && band == 3) ||
         (id == 53 && band == 1);
}
static inline bool ja0_parse(const char *raw, char *prefix, size_t sz,
                             char *second, char *last, bool *zero_area) {
  if (!raw || !prefix || sz < 5) return false;
  char base[24]; size_t n=0;
  while (*raw && *raw != '/' && n < sizeof(base)-1) {
    unsigned char c=(unsigned char)*raw++;
    if (!isalnum(c)) return false;
    base[n++]=(char)toupper(c);
  }
  base[n]=0;
  int digit=-1;
  for (size_t i=1;i<n;i++) if (isdigit((unsigned char)base[i])) { digit=(int)i; break; }
  if (digit<2 || digit>3 || digit+1 >= (int)n || (size_t)(digit+2)>sz) return false;
  for (int j=digit+1;j<(int)n;j++) if (!isalpha((unsigned char)base[j])) return false;
  memcpy(prefix,base,digit+1); prefix[digit+1]=0;
  *second=base[1]; *last=base[n-1];
  bool portable_zero=false;
  if (*raw=='/' && raw[1]=='0' && (raw[2]==0 || raw[2]=='/')) portable_zero=true;
  *zero_area=(base[digit]=='0' || portable_zero);
  return true;
}
static inline bool ja0_in_area(const char *call) {
 char p[8] = {0}; char s = '\0', l = '\0'; bool z=false;
 return ja0_parse(call,p,sizeof(p),&s,&l,&z) && z;
}
static inline int ja0_points(const char *call) { return ja0_in_area(call) ? 3 : 1; }
static inline int ja0_multi_index(const char *mycall, const char *hiscall) {
 char p[8] = {0}; char s = '\0', l = '\0'; bool z=false;
 if (!ja0_parse(hiscall,p,sizeof(p),&s,&l,&z)) return -1;
 if (ja0_in_area(mycall)) {
   // First-character groups J, 7, 8; second letter A-Z; area digit 0-9.
   int group=(p[0]=='J')?0:((p[0]=='7')?1:((p[0]=='8')?2:-1));
   int d=p[strlen(p)-1]-'0';
   return (group<0 || s<'A'||s>'Z'||d<0||d>9) ? -1 : (group*260+(s-'A')*10+d);
 }
 if (!z || s<'A'||s>'Z'||l<'A'||l>'Z') return -1;
 return (s-'A')*26 + (l-'A');
}
#endif
