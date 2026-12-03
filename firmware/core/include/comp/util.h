/* Small helpers: strings, settings, dates. */
#ifndef COMP_UTIL_H
#define COMP_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))

size_t str_copy(char *dst, const char *src, size_t n);  /* always NUL-terminates; returns strlen(src) */
size_t str_cat(char *dst, const char *src, size_t n);
char *str_trim(char *s);                                /* in place, returns s */
bool str_starts(const char *s, const char *prefix);
bool str_ends(const char *s, const char *suffix);
bool str_iequal(const char *a, const char *b);
const char *str_istr(const char *hay, const char *needle);   /* case-insensitive strstr */
int str_split(char *s, char sep, char **fields, int max);    /* in place */
uint8_t cp437_from_unicode(uint32_t cp);                /* the screen's character set; '?' if none */
extern const uint16_t cp437_unicode[128];               /* CP437 128..255 as Unicode */
size_t cp437_to_utf8(const char *in, size_t n, char *out, size_t cap);   /* NUL-terminated; stops when full */
size_t utf8_fold(char *buf, size_t len);
size_t base64_encode(const void *in, size_t n, char *out, size_t cap);   /* NUL-terminated; 0 if it does not fit */
long base64_decode(const char *in, size_t n, void *out, size_t cap);     /* skips spaces/newlines; -1 bad or too long */                /* UTF-8 text to CP437 in place; returns the new length */

/* settings: key = value lines in /emmc/settings.cfg */
const char *cfg_get(const char *key, const char *def);
int cfg_get_int(const char *key, int def);
void cfg_set(const char *key, const char *value);
void cfg_set_int(const char *key, int value);
void cfg_load(void);
void cfg_save(void);

/* dates (local time = UTC + cfg "tz_minutes") */
time_t local_now(void);                                 /* sys_time() shifted to local time */
void date_split(time_t t, int *y, int *mon, int *d, int *h, int *min, int *s, int *wday);
time_t date_make(int y, int mon, int d, int h, int min, int s);   /* local fields -> local time_t */
int days_in_month(int y, int mon);
const char *month_name(int mon);                        /* 1..12 */
const char *day_name(int wday);                         /* 0 = Sunday */
void fmt_date(char *out, size_t n, time_t t);           /* 2026-12-03 */
void fmt_time(char *out, size_t n, time_t t);           /* 14:05 */
bool parse_date(const char *s, int *y, int *mon, int *d);   /* YYYY-MM-DD */
bool parse_time(const char *s, int *h, int *min);           /* HH:MM */

#endif
