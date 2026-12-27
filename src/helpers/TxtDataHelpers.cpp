#include "TxtDataHelpers.h"

// DL9SAU 2026-07-17: UTF-8-safe. Namen (Contact/Node/Region) enthalten oft
// Emojis/Umlaute; ein Byte-Cut bei buf_sz-1 zerhackte die letzte Multibyte-
// Sequenz -> halbes Zeichen dauerhaft im Flash gespeichert (in App UND Firmware
// sichtbar). Nach dem Kopieren eine unvollstaendige Trailing-Sequenz verwerfen.
// (Upstream-Datei -- bei Merge beachten.)
static size_t utf8_backoff_incomplete(const char* buf, size_t n, const char* src) {
  // src[n] = erstes NICHT kopiertes Byte. Ist es eine Continuation (10xxxxxx),
  // stehen wir mitten in einer Sequenz -> deren Lead+bisherige Continuations
  // aus dem Ziel entfernen.
  if (src[n] && ((unsigned char)src[n] & 0xC0) == 0x80) {
    while (n > 0 && ((unsigned char)buf[n - 1] & 0xC0) == 0x80) n--;  // Continuations zurueck
    if (n > 0) n--;                                                    // den Lead-Byte auch weg
  }
  return n;
}

void StrHelper::strncpy(char* dest, const char* src, size_t buf_sz) {
  if (buf_sz == 0) return;
  size_t n = 0;
  while (n < buf_sz - 1 && src[n]) { dest[n] = src[n]; n++; }
  n = utf8_backoff_incomplete(dest, n, src);
  dest[n] = 0;  // truncates if needed (UTF-8-safe)
}

void StrHelper::strzcpy(char* dest, const char* src, size_t buf_sz) {
  while (buf_sz > 1 && *src) {
    *dest++ = *src++;
    buf_sz--;
  }
  while (buf_sz > 0) {  // pad remaining with nulls
    *dest++ = 0;
    buf_sz--;
  }
}

bool StrHelper::isBlank(const char* str) {
  while (*str) {
    if (*str++ != ' ') return false;
  }
  return true;
}

#include <Arduino.h>
#include <stdio.h>
#if __has_include(<api/itoa.h>)
// https://github.com/stm32duino/Arduino_Core_STM32/issues/3084
#include <api/itoa.h>
#endif

union int32_Float_t
{
  int32_t Long;
  float Float;
};

#ifndef FLT_MIN_EXP
#define FLT_MIN_EXP (-999)
#endif
 
#ifndef FLT_MAX_EXP
#define FLT_MAX_EXP (999)
#endif
 
#define _FTOA_TOO_LARGE -2  // |input| > 2147483520 
#define _FTOA_TOO_SMALL -1  // |input| < 0.0000001 
 
//precision 0-9
#define PRECISION 7
 
//_ftoa function 
static void _ftoa(float f, char *p, int *status) 
{
  int32_t mantissa, int_part, frac_part;
  int16_t exp2;
  int32_Float_t x;
 
  *status = 0;
  if (f == 0.0) 
  {
    *p++ = '0';
    *p++ = '.';
    *p++ = '0';
    *p = 0;
    return;
  }
 
  x.Float = f;
  exp2 = (unsigned char)(x.Long>>23) - 127;
  mantissa = (x.Long&0xFFFFFF) | 0x800000;
  frac_part = 0;
  int_part = 0;
 
  if (exp2 >= 31) 
  {
    *status = _FTOA_TOO_LARGE;
    return;
  } 
  else if (exp2 < -23) 
  {
    *status = _FTOA_TOO_SMALL;
    return;
  } 
  else if (exp2 >= 23)
  { 
    int_part = mantissa<<(exp2 - 23);
  }
  else if (exp2 >= 0) 
  {
    int_part = mantissa>>(23 - exp2);
    frac_part = (mantissa<<(exp2 + 1))&0xFFFFFF;
  } 
  else 
  {
    //if (exp2 < 0)
    frac_part = (mantissa&0xFFFFFF)>>-(exp2 + 1);
  }
 
  if (x.Long < 0)
      *p++ = '-';
  if (int_part == 0)
    *p++ = '0';
  else
  {
    ltoa(int_part, p, 10);
    while (*p)
      p++;
  }
  *p++ = '.';
  if (frac_part == 0)
    *p++ = '0';
  else 
  {
    char m;
 
    for (m=0; m<PRECISION; m++) 
    {
      //frac_part *= 10;
      frac_part = (frac_part<<3) + (frac_part<<1); 
      *p++ = (frac_part>>24) + '0';
      frac_part &= 0xFFFFFF;
    }
 
    //delete ending zeroes
    for (--p; p[0] == '0' && p[-1] != '.'; --p)
      ;
    ++p;
  }
  *p = 0;
}

const char* StrHelper::ftoa(float f) {
  // Integer formatting (no %f, no ltoa, no float bit-manip): the old _ftoa()
  // used signed int32 shifts + ltoa() and could hang (WDT) on nRF52 for some
  // values (observed: "get freq" via app CMD_RUN_CLI_COMMAND). 6 decimals,
  // trailing zeros trimmed. Safe on targets without printf-float.
  static char s[24];
  double v = (double)f;
  bool neg = v < 0.0;
  if (neg) v = -v;
  // NaN/Inf guard (no <math.h> dependency): out-of-range -> "0"
  if (!(v >= 0.0) || v > 2147483647.0) { s[0] = '0'; s[1] = 0; return s; }
  unsigned long whole = (unsigned long)v;
  unsigned long frac = (unsigned long)((v - (double)whole) * 1000000.0 + 0.5);
  if (frac >= 1000000UL) { whole++; frac -= 1000000UL; }
  char tmp[24];
  snprintf(tmp, sizeof(tmp), "%lu.%06lu", whole, frac);
  int L = (int)strlen(tmp);
  while (L > 2 && tmp[L - 1] == '0') tmp[--L] = 0;
  if (L > 1 && tmp[L - 1] == '.') tmp[--L] = 0;
  if (neg) {
    s[0] = '-';
    strncpy(s + 1, tmp, sizeof(s) - 2);
    s[sizeof(s) - 1] = 0;
  } else {
    strncpy(s, tmp, sizeof(s) - 1);
    s[sizeof(s) - 1] = 0;
  }
  return s;
}

const char* StrHelper::ftoa3(float f) {
  static char s[16];
  int v = (int)(f * 1000.0f + (f >= 0 ? 0.5f : -0.5f)); // rounded ×1000
  int w = v / 1000;                                     // whole
  int d = abs(v % 1000);                                // decimals
  snprintf(s, sizeof(s), "%d.%03d", w, d);
  for (int i = strlen(s) - 1; i > 0 && s[i] == '0'; i--)
      s[i] = 0;
  int L = strlen(s);
  if (s[L - 1] == '.') s[L - 1] = 0;
  return s;
}

uint32_t StrHelper::fromHex(const char* src) {
  uint32_t n = 0;
  while (*src) {
    if (*src >= '0' && *src <= '9') {
      n <<= 4;
      n |= (*src - '0');
    } else if (*src >= 'A' && *src <= 'F') {
      n <<= 4;
      n |= (*src - 'A' + 10);
    } else if (*src >= 'a' && *src <= 'f') {
      n <<= 4;
      n |= (*src - 'a' + 10);
    } else {
      break;  // non-hex char encountered, stop parsing
    }
    src++;
  }
  return n;
}
