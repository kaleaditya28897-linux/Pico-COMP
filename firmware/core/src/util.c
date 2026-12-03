/* Strings, settings and dates (see util.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/tz.h"
#include "comp/util.h"
#include "comp/vfs.h"

size_t str_copy(char *dst, const char *src, size_t n)
{
    size_t len = strlen(src);
    if (n) {
        size_t k = len < n - 1 ? len : n - 1;
        memcpy(dst, src, k);
        dst[k] = 0;
    }
    return len;
}

size_t str_cat(char *dst, const char *src, size_t n)
{
    size_t d = 0;
    while (d < n && dst[d])
        d++;
    if (d >= n)
        return d + strlen(src);
    return d + str_copy(dst + d, src, n - d);
}

char *str_trim(char *s)
{
    char *p = s;
    while (*p && isspace((unsigned char)*p))
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        s[--n] = 0;
    return s;
}

bool str_starts(const char *s, const char *prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }

bool str_ends(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && str_iequal(s + a - b, suffix);
}

bool str_iequal(const char *a, const char *b)
{
    while (*a && *b)
        if (tolower((unsigned char)*a++) != tolower((unsigned char)*b++))
            return false;
    return *a == *b;
}

const char *str_istr(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!n)
        return hay;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == n)
            return hay;
    }
    return NULL;
}

int str_split(char *s, char sep, char **fields, int max)
{
    int n = 0;
    if (max <= 0)
        return 0;
    fields[n++] = s;
    for (; *s; s++)
        if (*s == sep) {
            *s = 0;
            if (n == max)
                break;
            fields[n++] = s + 1;
        }
    return n;
}

/* ---- key names ---- */

const char *key_name(int key)
{
    static char buf[32];
    static const char *const special[] = {"Up", "Down", "Left", "Right", "Home", "End", "PgUp", "PgDn",
                                          "Ins", "Del", "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8",
                                          "F9", "F10", "F11", "F12", "Power"};
    buf[0] = 0;
    if (key & KEY_FN)
        str_cat(buf, "Fn+", sizeof buf);
    if (key & KEY_CTRL)
        str_cat(buf, "Ctrl+", sizeof buf);
    if (key & KEY_ALT)
        str_cat(buf, "Alt+", sizeof buf);
    if (key & KEY_SHIFT)
        str_cat(buf, "Shift+", sizeof buf);
    int b = KEY_BASE(key);
    char one[2] = {0, 0};
    const char *n = "?";
    if (b >= KEY_UP && b < KEY_SPECIAL_END)
        n = special[b - KEY_UP];
    else if (b == KEY_ENTER)
        n = "Enter";
    else if (b == KEY_ESC)
        n = "Esc";
    else if (b == KEY_TAB)
        n = "Tab";
    else if (b == KEY_BACKSPACE)
        n = "Bksp";
    else if (b == ' ')
        n = "Space";
    else if (b > 32 && b < 127) {
        one[0] = (char)((key & KEY_CTRL) ? toupper(b) : b);
        n = one;
    }
    str_cat(buf, n, sizeof buf);
    return buf;
}

/* ---- settings ---- */

#define CFG_MAX 64
static struct {
    char key[24];
    char val[96];
} cfg[CFG_MAX];
static int ncfg;
static bool cfg_dirty;
#define CFG_FILE HOME "/settings.cfg"

const char *cfg_get(const char *key, const char *def)
{
    for (int i = 0; i < ncfg; i++)
        if (!strcmp(cfg[i].key, key))
            return cfg[i].val;
    return def;
}

int cfg_get_int(const char *key, int def)
{
    const char *v = cfg_get(key, NULL);
    return v && *v ? atoi(v) : def;
}

void cfg_set(const char *key, const char *value)
{
    for (int i = 0; i < ncfg; i++)
        if (!strcmp(cfg[i].key, key)) {
            if (strcmp(cfg[i].val, value)) {
                str_copy(cfg[i].val, value, sizeof cfg[i].val);
                cfg_dirty = true;
            }
            return;
        }
    if (ncfg < CFG_MAX) {
        str_copy(cfg[ncfg].key, key, sizeof cfg[ncfg].key);
        str_copy(cfg[ncfg].val, value, sizeof cfg[ncfg].val);
        ncfg++;
        cfg_dirty = true;
    }
}

void cfg_set_int(const char *key, int value)
{
    char b[16];
    snprintf(b, sizeof b, "%d", value);
    cfg_set(key, b);
}

void cfg_load(void)
{
    vfile_t *f = vf_open(CFG_FILE, "r");
    ncfg = 0;
    if (!f)
        return;
    char line[160];
    while (vf_gets(f, line, sizeof line) >= 0) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#')
            continue;
        *eq = 0;
        char *k = str_trim(line), *v = str_trim(eq + 1);
        if (*k)
            cfg_set(k, v);
    }
    vf_close(f);
    cfg_dirty = false;
}

void cfg_save(void)
{
    if (!cfg_dirty)
        return;
    char buf[CFG_MAX * 128];
    size_t n = 0;
    for (int i = 0; i < ncfg && n < sizeof buf - 128; i++)
        n += (size_t)snprintf(buf + n, sizeof buf - n, "%s = %s\n", cfg[i].key, cfg[i].val);
    if (vfs_write_all(CFG_FILE, buf, n) == 0)
        cfg_dirty = false;
}

/* ---- dates (proleptic Gregorian, no libc timezone state) ---- */

static long days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}

time_t local_now(void)
{
    time_t t = sys_time();
    return t + (time_t)tz_local_offset(t) * 60;
}

void date_split(time_t t, int *y, int *mon, int *d, int *h, int *min, int *s, int *wday)
{
    long long days = (long long)(t >= 0 ? t / 86400 : (t - 86399) / 86400);
    long long rem = (long long)t - days * 86400;
    if (h)
        *h = (int)(rem / 3600);
    if (min)
        *min = (int)(rem / 60 % 60);
    if (s)
        *s = (int)(rem % 60);
    if (wday)
        *wday = (int)(((days + 4) % 7 + 7) % 7);
    long z = (long)days + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int yy = (int)(yoe + era * 400);
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    int dd = (int)(doy - (153 * mp + 2) / 5 + 1);
    int mm = (int)(mp < 10 ? mp + 3 : mp - 9);
    if (y)
        *y = yy + (mm <= 2);
    if (mon)
        *mon = mm;
    if (d)
        *d = dd;
}

time_t date_make(int y, int mon, int d, int h, int min, int s)
{
    return (time_t)days_from_civil(y, mon, d) * 86400 + h * 3600 + min * 60 + s;
}

int days_in_month(int y, int mon)
{
    static const int dm[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (mon == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
        return 29;
    return dm[(mon - 1) % 12];
}

const char *month_name(int mon)
{
    static const char *const m[] = {"January", "February", "March", "April", "May", "June", "July",
                                    "August", "September", "October", "November", "December"};
    return m[(mon - 1 + 1200) % 12];
}

const char *day_name(int wday)
{
    static const char *const d[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    return d[(wday % 7 + 7) % 7];
}

void fmt_date(char *out, size_t n, time_t t)
{
    int y, m, d;
    date_split(t, &y, &m, &d, NULL, NULL, NULL, NULL);
    snprintf(out, n, "%04d-%02d-%02d", y, m, d);
}

void fmt_time(char *out, size_t n, time_t t)
{
    int h, mi;
    date_split(t, NULL, NULL, NULL, &h, &mi, NULL, NULL);
    snprintf(out, n, "%02d:%02d", h, mi);
}

bool parse_date(const char *s, int *y, int *mon, int *d)
{
    int a, b, c;
    if (sscanf(s, "%d-%d-%d", &a, &b, &c) != 3 || b < 1 || b > 12 || c < 1 || c > days_in_month(a, b))
        return false;
    *y = a;
    *mon = b;
    *d = c;
    return true;
}

bool parse_time(const char *s, int *h, int *min)
{
    int a, b;
    if (sscanf(s, "%d:%d", &a, &b) != 2 || a < 0 || a > 23 || b < 0 || b > 59)
        return false;
    *h = a;
    *min = b;
    return true;
}

/* ---------- base64 ---------- */

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t base64_encode(const void *in, size_t n, char *out, size_t cap)
{
    const uint8_t *p = in;
    size_t need = (n + 2) / 3 * 4;
    if (need + 1 > cap)
        return 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? b64[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

long base64_decode(const char *in, size_t n, void *out, size_t cap)
{
    uint8_t *o = out;
    size_t len = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        char c = in[i];
        int v;
        if (c >= 'A' && c <= 'Z')
            v = c - 'A';
        else if (c >= 'a' && c <= 'z')
            v = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            v = c - '0' + 52;
        else if (c == '+' || c == '-')
            v = 62;
        else if (c == '/' || c == '_')
            v = 63;
        else if (c == '=')
            break;
        else if (c == ' ' || c == '\r' || c == '\n' || c == '\t')
            continue;
        else
            return -1;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (len >= cap)
                return -1;
            o[len++] = (uint8_t)(acc >> bits);
        }
    }
    return (long)len;
}

size_t cp437_to_utf8(const char *in, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)in[i];
        uint32_t u = c < 128 ? c : cp437_unicode[c - 128];
        char t[3];
        size_t k;
        if (u < 0x80) {
            t[0] = (char)u;
            k = 1;
        } else if (u < 0x800) {
            t[0] = (char)(0xC0 | u >> 6);
            t[1] = (char)(0x80 | (u & 0x3F));
            k = 2;
        } else {
            t[0] = (char)(0xE0 | u >> 12);
            t[1] = (char)(0x80 | (u >> 6 & 0x3F));
            t[2] = (char)(0x80 | (u & 0x3F));
            k = 3;
        }
        if (o + k + 1 > cap)
            break;
        memcpy(out + o, t, k);
        o += k;
    }
    if (cap)
        out[o] = 0;
    return o;
}
