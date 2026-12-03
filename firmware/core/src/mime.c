/* Mail message format (see mime.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/fetch.h"
#include "comp/mime.h"
#include "comp/util.h"

/* ---------- headers ---------- */

static size_t header_end(const char *msg, size_t len)
{
    for (size_t i = 0; i + 1 < len; i++) {
        if (msg[i] == '\n' && msg[i + 1] == '\n')
            return i + 1;
        if (i + 3 < len && !memcmp(msg + i, "\r\n\r\n", 4))
            return i + 2;
    }
    return len;
}

static size_t body_start(const char *msg, size_t len)
{
    size_t e = header_end(msg, len);
    if (e < len && msg[e] == '\r')
        e++;
    if (e < len && msg[e] == '\n')
        e++;
    return e;
}

bool mime_header(const char *msg, size_t len, const char *name, char *out, size_t n)
{
    size_t end = header_end(msg, len), nl = strlen(name);
    for (size_t i = 0; i < end;) {
        size_t e = i;
        while (e < end && msg[e] != '\n')
            e++;
        if (e - i > nl && !strncasecmp(msg + i, name, nl) && msg[i + nl] == ':') {
            size_t o = 0;
            size_t p = i + nl + 1;
            for (;;) {
                while (p < e && (msg[p] == ' ' || msg[p] == '\t') && (o == 0 || out[o - 1] == ' '))
                    p++;
                for (; p < e && o + 1 < n; p++)
                    if (msg[p] != '\r')
                        out[o++] = msg[p] == '\t' ? ' ' : msg[p];
                /* folded continuation lines */
                if (e + 1 < end && (msg[e + 1] == ' ' || msg[e + 1] == '\t')) {
                    p = e + 1;
                    e = p;
                    while (e < end && msg[e] != '\n')
                        e++;
                    if (o + 1 < n && o && out[o - 1] != ' ')
                        out[o++] = ' ';
                    continue;
                }
                break;
            }
            while (o && out[o - 1] == ' ')
                o--;
            out[o] = 0;
            return true;
        }
        i = e + 1;
    }
    if (n)
        out[0] = 0;
    return false;
}

/* a parameter of a header value: name="value" */
static bool param(const char *v, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    for (const char *p = v; (p = str_istr(p, name)); p += nl) {
        if (p != v && p[-1] != ';' && p[-1] != ' ' && p[-1] != '\t')
            continue;
        const char *q = p + nl;
        while (*q == ' ')
            q++;
        if (*q != '=')
            continue;
        q++;
        while (*q == ' ')
            q++;
        size_t o = 0;
        if (*q == '"') {
            q++;
            while (*q && *q != '"' && o + 1 < n)
                out[o++] = *q++;
        } else
            while (*q && *q != ';' && *q != ' ' && o + 1 < n)
                out[o++] = *q++;
        out[o] = 0;
        return true;
    }
    return false;
}

/* ---------- charsets ---------- */

/* bytes in a charset -> CP437, in place; returns the new length */
static size_t to_cp437(char *s, size_t n, const char *charset)
{
    if (!*charset || str_istr(charset, "utf-8") || str_istr(charset, "utf8") || str_istr(charset, "ascii"))
        return utf8_fold(s, n);
    /* Latin-1 / Windows-1252 / ISO-8859-15: code points equal bytes, near enough */
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c >= 0x80) {
            uint32_t u = c;
            if (c >= 0x80 && c < 0xA0 && str_istr(charset, "1252")) {
                static const uint16_t w[32] = {0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6,
                                               0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0, 0, 0x2018, 0x2019,
                                               0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161,
                                               0x203A, 0x0153, 0, 0x017E, 0x0178};
                u = w[c - 0x80];
            }
            s[i] = (char)(u ? cp437_from_unicode(u) : '?');
        }
    }
    return n;
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* quoted-printable, in place */
static size_t qp_decode(char *s, size_t n, bool header)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '=' && i + 2 < n + 0 && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
            s[o++] = (char)(hexval(s[i + 1]) * 16 + hexval(s[i + 2]));
            i += 2;
        } else if (s[i] == '=' && (i + 1 == n || s[i + 1] == '\r' || s[i + 1] == '\n')) {
            if (i + 1 < n && s[i + 1] == '\r')
                i++;
            if (i + 1 < n && s[i + 1] == '\n')
                i++;                            /* soft line break */
        } else if (header && s[i] == '_')
            s[o++] = ' ';
        else
            s[o++] = s[i];
    }
    return o;
}

void mime_decode_words(const char *raw, char *out, size_t n)
{
    /* raw UTF-8 in headers happens too: fold it first (encoded words are plain ASCII) */
    char folded[512];
    size_t fl = str_copy(folded, raw, sizeof folded);
    fl = utf8_fold(folded, MIN(fl, sizeof folded - 1));
    folded[fl] = 0;
    const char *in = folded;
    size_t o = 0;
    bool last_word = false;
    while (*in && o + 1 < n) {
        if (in[0] == '=' && in[1] == '?') {
            const char *cs = in + 2, *q1 = strchr(cs, '?');
            const char *q2 = q1 ? strchr(q1 + 1, '?') : NULL;
            const char *end = q2 ? strstr(q2 + 1, "?=") : NULL;
            if (q1 && q2 && end && q2 == q1 + 2) {
                char charset[32];
                size_t cl = MIN((size_t)(q1 - cs), sizeof charset - 1);
                memcpy(charset, cs, cl);
                charset[cl] = 0;
                char t[256];
                size_t tl = MIN((size_t)(end - q2 - 1), sizeof t - 1);
                memcpy(t, q2 + 1, tl);
                long dl;
                if (q1[1] == 'B' || q1[1] == 'b') {
                    char d[256];
                    dl = base64_decode(t, tl, d, sizeof d);
                    if (dl < 0)
                        dl = 0;
                    memcpy(t, d, (size_t)dl);
                } else
                    dl = (long)qp_decode(t, tl, true);
                dl = (long)to_cp437(t, (size_t)dl, charset);
                /* white space between two encoded words is dropped */
                if (last_word)
                    while (o && out[o - 1] == ' ')
                        o--;
                for (long k = 0; k < dl && o + 1 < n; k++)
                    out[o++] = t[k];
                in = end + 2;
                last_word = true;
                continue;
            }
        }
        if (*in != ' ' && *in != '\t')
            last_word = false;
        out[o++] = *in == '\t' ? ' ' : *in;
        in++;
    }
    out[o] = 0;
}

/* ---------- bodies ---------- */

typedef struct {
    char *out;
    size_t cap, len;
    char *attach;
    size_t acap;
    bool have_text, html;                       /* html: what we have came from HTML */
} collect_t;

static void add_attach(collect_t *c, const char *name)
{
    if (!c->attach || !*name)
        return;
    char dec[128];
    mime_decode_words(name, dec, sizeof dec);
    if (*c->attach)
        str_cat(c->attach, ", ", c->acap);
    str_cat(c->attach, dec, c->acap);
}

static void part(collect_t *c, const char *msg, size_t len, int depth)
{
    char ct[256], cte[64], disp[256], name[128] = "";
    if (!mime_header(msg, len, "Content-Type", ct, sizeof ct))
        str_copy(ct, "text/plain", sizeof ct);
    mime_header(msg, len, "Content-Transfer-Encoding", cte, sizeof cte);
    mime_header(msg, len, "Content-Disposition", disp, sizeof disp);
    if (!param(disp, "filename", name, sizeof name))
        param(ct, "name", name, sizeof name);
    size_t b = body_start(msg, len);
    const char *body = msg + b;
    size_t bl = len - b;
    if (str_starts(ct, "multipart/") || str_istr(ct, "multipart/")) {
        char bound[128], delim[132];
        if (depth > 4 || !param(ct, "boundary", bound, sizeof bound))
            return;
        snprintf(delim, sizeof delim, "--%s", bound);
        size_t dl = strlen(delim);
        const char *p = body, *end = body + bl;
        /* parts lie between delimiter lines */
        const char *start = NULL;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            const char *le = nl ? nl : end;
            if ((size_t)(le - p) >= dl && !memcmp(p, delim, dl)) {
                if (start) {
                    const char *pe = p;
                    if (pe > start && pe[-1] == '\n')
                        pe--;
                    if (pe > start && pe[-1] == '\r')
                        pe--;
                    part(c, start, (size_t)(pe - start), depth + 1);
                }
                if ((size_t)(le - p) >= dl + 2 && p[dl] == '-' && p[dl + 1] == '-')
                    return;                     /* the closing delimiter */
                start = nl ? nl + 1 : end;
            }
            p = nl ? nl + 1 : end;
        }
        return;
    }
    bool attachment = str_istr(disp, "attachment") || (*name && !str_istr(ct, "text/"));
    bool plain = str_istr(ct, "text/plain") != NULL, html = str_istr(ct, "text/html") != NULL;
    if (attachment || (!plain && !html)) {
        add_attach(c, *name ? name : ct);
        return;
    }
    if (c->have_text && !(c->html && plain))
        return;                                 /* already have the text (alternative parts) */
    /* decode into the output buffer */
    size_t room = c->cap - 1;
    char *o = c->out;
    size_t n;
    if (str_istr(cte, "base64")) {
        long d = base64_decode(body, bl, o, room);
        if (d < 0) {                            /* too long: decode what fits */
            size_t take = room / 3 * 4;
            d = base64_decode(body, MIN(bl, take), o, room);
        }
        n = d < 0 ? 0 : (size_t)d;
    } else {
        n = MIN(bl, room);
        memmove(o, body, n);
        if (str_istr(cte, "quoted-printable"))
            n = qp_decode(o, n, false);
    }
    char charset[32] = "";
    param(ct, "charset", charset, sizeof charset);
    n = to_cp437(o, n, charset);
    if (html)
        n = html_to_gemtext(o, n, c->cap - 1, "");
    /* CRLF -> LF */
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (o[i] != '\r')
            o[k++] = o[i];
    c->len = k;
    o[k] = 0;
    c->have_text = true;
    c->html = html;
}

size_t mime_text(const char *msg, size_t len, char *out, size_t cap, char *attach, size_t acap)
{
    if (attach && acap)
        attach[0] = 0;
    collect_t c = {out, cap, 0, attach, acap, false, false};
    if (cap)
        out[0] = 0;
    part(&c, msg, len, 0);
    return c.len;
}

/* ---------- dates ---------- */

static long long days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

time_t mime_parse_date(const char *s)
{
    static const char mons[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *comma = strchr(s, ',');
    if (comma)
        s = comma + 1;
    int d = 0, y = 0, h = 0, mi = 0, se = 0;
    char mon[8] = "", zone[8] = "";
    int n = sscanf(s, " %d %3s %d %d:%d:%d %7s", &d, mon, &y, &h, &mi, &se, zone);
    if (n < 5) {
        se = 0;
        n = sscanf(s, " %d %3s %d %d:%d %7s", &d, mon, &y, &h, &mi, zone);
        if (n < 5)
            return 0;
    }
    const char *mp = strstr(mons, mon);
    if (!mp || !mon[0])
        return 0;
    int m = (int)(mp - mons) / 3 + 1;
    if (y < 100)
        y += y < 50 ? 2000 : 1900;
    long long t = days_from_civil(y, m, d) * 86400 + h * 3600 + mi * 60 + se;
    if ((zone[0] == '+' || zone[0] == '-') && strlen(zone) >= 5) {
        int z = atoi(zone + 1);
        int off = (z / 100) * 60 + z % 100;
        t -= (zone[0] == '+' ? 1 : -1) * off * 60;
    }
    return (time_t)t;
}

void mime_format_date(time_t utc, int offset_min, char *out, size_t n)
{
    static const char *const wdays[] = {"Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"};
    static const char *const mons[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    long long t = (long long)utc + offset_min * 60LL;
    long long days = t / 86400, rem = t % 86400;
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    long long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    int off = offset_min < 0 ? -offset_min : offset_min;
    snprintf(out, n, "%s, %u %s %lld %02d:%02d:%02d %c%02d%02d", wdays[((days % 7) + 7) % 7], d, mons[m - 1], y,
             (int)(rem / 3600), (int)(rem / 60 % 60), (int)(rem % 60), offset_min < 0 ? '-' : '+', off / 60, off % 60);
}

/* ---------- outgoing ---------- */

void mime_encode_word(const char *s, char *out, size_t n)
{
    bool ascii = true;
    for (const char *p = s; *p; p++)
        if ((unsigned char)*p >= 128)
            ascii = false;
    if (ascii) {
        str_copy(out, s, n);
        return;
    }
    char u[512], b[700];
    size_t ul = cp437_to_utf8(s, strlen(s), u, sizeof u);
    base64_encode(u, ul, b, sizeof b);
    snprintf(out, n, "=?UTF-8?B?%s?=", b);
}

int mime_addresses(const char *field, char out[][128], int max)
{
    int n = 0;
    const char *p = field;
    while (*p && n < max) {
        /* one comma-separated item, commas inside quotes kept */
        const char *e = p;
        bool q = false;
        while (*e && (q || *e != ',')) {
            if (*e == '"')
                q = !q;
            e++;
        }
        char item[256];
        size_t il = MIN((size_t)(e - p), sizeof item - 1);
        memcpy(item, p, il);
        item[il] = 0;
        char *lt = strrchr(item, '<'), *addr = item;
        if (lt) {
            addr = lt + 1;
            char *gt = strchr(addr, '>');
            if (gt)
                *gt = 0;
        }
        str_trim(addr);
        if (strchr(addr, '@') && !strchr(addr, ' '))
            str_copy(out[n++], addr, 128);
        p = *e ? e + 1 : e;
    }
    return n;
}

void mime_from_name(const char *field, char *out, size_t n)
{
    char dec[256];
    mime_decode_words(field, dec, sizeof dec);
    char *lt = strchr(dec, '<');
    if (lt && lt != dec) {
        *lt = 0;
        str_trim(dec);
        char *s = dec;
        size_t l = strlen(s);
        if (l >= 2 && s[0] == '"' && s[l - 1] == '"') {
            s[l - 1] = 0;
            s++;
        }
        if (*s) {
            str_copy(out, s, n);
            return;
        }
    }
    if (lt) {
        char *gt = strchr(lt + 1, '>');
        if (gt)
            *gt = 0;
        str_copy(out, lt + 1, n);
        return;
    }
    str_copy(out, str_trim(dec), n);
}
