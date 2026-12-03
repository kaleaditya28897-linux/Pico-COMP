/* URLs and fetching over Gemini, Gopher and HTTP(S) (see fetch.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/fetch.h"
#include "comp/util.h"

/* ---------- URLs ---------- */

static int default_port(const char *scheme)
{
    return !strcmp(scheme, "gemini") ? 1965 : !strcmp(scheme, "gopher") ? 70 : !strcmp(scheme, "https") ? 443 : 80;
}

bool url_parse(const char *s, url_t *u)
{
    memset(u, 0, sizeof *u);
    while (*s == ' ')
        s++;
    const char *p = strstr(s, "://");
    if (p) {
        size_t n = (size_t)(p - s);
        if (!n || n >= sizeof u->scheme)
            return false;
        for (size_t i = 0; i < n; i++)
            u->scheme[i] = (char)tolower((unsigned char)s[i]);
        s = p + 3;
    } else
        str_copy(u->scheme, "gemini", sizeof u->scheme);
    if (strcmp(u->scheme, "gemini") && strcmp(u->scheme, "gopher") && strcmp(u->scheme, "http") && strcmp(u->scheme, "https"))
        return false;
    size_t h = strcspn(s, ":/?#");
    if (!h || h >= sizeof u->host)
        return false;
    for (size_t i = 0; i < h; i++)
        u->host[i] = (char)tolower((unsigned char)s[i]);
    s += h;
    u->port = default_port(u->scheme);
    if (*s == ':') {
        u->port = atoi(s + 1);
        s += 1 + strspn(s + 1, "0123456789");
        if (u->port <= 0 || u->port > 65535)
            return false;
    }
    if (*s == '?')
        snprintf(u->path, sizeof u->path, "/%s", s);
    else
        str_copy(u->path, *s ? s : "/", sizeof u->path);
    char *hash = strchr(u->path, '#');           /* fragments never go to the server */
    if (hash)
        *hash = 0;
    return true;
}

static bool has_scheme(const char *s)
{
    if (!isalpha((unsigned char)*s))
        return false;
    while (isalnum((unsigned char)*s) || *s == '+' || *s == '-' || *s == '.')
        s++;
    return *s == ':';
}

/* removes "." and ".." segments (RFC 3986 5.2.4, for paths that start with '/') */
static void normalize(char *path)
{
    char query[URL_MAX] = "";
    char *q = strchr(path, '?');
    if (q) {
        str_copy(query, q, sizeof query);
        *q = 0;
    }
    char out[URL_MAX];
    size_t o = 0;
    const char *p = path;
    while (*p) {
        const char *e = strchr(p + 1, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);       /* segment including its leading '/' */
        bool last = !e;
        if (n == 2 && !strncmp(p, "/.", 2)) {
            if (last)
                out[o++] = '/';
        } else if (n == 3 && !strncmp(p, "/..", 3)) {
            while (o > 0 && out[o - 1] != '/')             /* drop the previous segment */
                o--;
            if (o > 0)
                o--;
            if (last)
                out[o++] = '/';
        } else if (o + n < sizeof out - 1) {
            memcpy(out + o, p, n);
            o += n;
        }
        p += n;
    }
    if (!o)
        out[o++] = '/';
    out[o] = 0;
    snprintf(path, URL_MAX, "%s%s", out, query);
}

void url_resolve(const char *base, const char *link, char *out, size_t n)
{
    while (*link == ' ')
        link++;
    if (has_scheme(link)) {
        str_copy(out, link, n);
        return;
    }
    url_t b;
    if (!url_parse(base, &b)) {
        str_copy(out, link, n);
        return;
    }
    char root[160];
    if (b.port == default_port(b.scheme))
        snprintf(root, sizeof root, "%s://%s", b.scheme, b.host);
    else
        snprintf(root, sizeof root, "%s://%s:%d", b.scheme, b.host, b.port);
    if (!strncmp(link, "//", 2)) {
        snprintf(out, n, "%s:%s", b.scheme, link);
        return;
    }
    char path[URL_MAX];
    if (*link == '/')
        str_copy(path, link, sizeof path);
    else if (*link == '?') {
        str_copy(path, b.path, sizeof path);
        char *q = strchr(path, '?');
        if (q)
            *q = 0;
        str_cat(path, link, sizeof path);
    } else if (!*link)
        str_copy(path, b.path, sizeof path);
    else {
        str_copy(path, b.path, sizeof path);
        char *q = strchr(path, '?');
        if (q)
            *q = 0;
        char *slash = strrchr(path, '/');
        if (slash)
            slash[1] = 0;
        else
            str_copy(path, "/", sizeof path);
        str_cat(path, link, sizeof path);
    }
    normalize(path);
    snprintf(out, n, "%s%s", root, path);
}

void url_encode(const char *s, char *out, size_t n)
{
    size_t o = 0;
    for (; *s && o + 4 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || strchr("-._~", c))
            out[o++] = (char)c;
        else
            o += (size_t)snprintf(out + o, n - o, "%%%02X", c);
    }
    out[o] = 0;
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else
            *o++ = *s;
    }
    *o = 0;
}

/* ---------- fetching ---------- */

enum { PH_CONNECT, PH_HEADER, PH_BODY };

static void finish(fetch_t *f, fetch_status_t st, const char *meta)
{
    f->st = st;
    if (meta)
        str_copy(f->meta, meta, sizeof f->meta);
    stream_close(f->s);
}

void fetch_start(fetch_t *f, const char *url)
{
    stream_t *s = f->s;
    char *body = f->body;
    size_t cap = f->cap;
    memset(f, 0, sizeof *f);
    f->s = s;
    f->body = body;
    f->cap = cap;
    f->content_len = -1;
    str_copy(f->url, url, sizeof f->url);
    url_t u;
    if (!url_parse(url, &u)) {
        f->st = FETCH_ERROR;
        str_copy(f->meta, "That is not an address this browser can open", sizeof f->meta);
        return;
    }
    tls_mode_t tls = !strcmp(u.scheme, "gemini") ? TLS_TOFU : !strcmp(u.scheme, "https") ? TLS_VERIFY : TLS_NONE;
    f->st = FETCH_BUSY;
    if (!stream_connect(f->s, u.host, u.port, tls))
        finish(f, FETCH_ERROR, stream_error(f->s));
}

void fetch_cancel(fetch_t *f)
{
    if (f->st == FETCH_BUSY)
        finish(f, FETCH_IDLE, NULL);
}

static void append(fetch_t *f, const char *p, size_t n)
{
    if (f->len + n > f->cap) {
        n = f->cap - f->len;
        f->truncated = true;
    }
    memcpy(f->body + f->len, p, n);
    f->len += n;
}

static void send_request(fetch_t *f)
{
    url_t u;
    url_parse(f->url, &u);
    if (!strcmp(u.scheme, "gemini"))
        stream_printf(f->s, "%s\r\n", f->url);
    else if (!strcmp(u.scheme, "gopher")) {
        /* path = "/" type selector ["?" query] */
        char sel[URL_MAX];
        const char *p = u.path[0] == '/' ? u.path + 1 : u.path;
        f->gopher_type = *p ? *p : '1';
        str_copy(sel, *p ? p + 1 : "", sizeof sel);
        char *q = strchr(sel, '?');
        if (q)
            *q = '\t';                          /* type 7 search */
        url_decode(sel);
        stream_printf(f->s, "%s\r\n", sel);
        str_copy(f->mime, f->gopher_type == '1' || f->gopher_type == '7' ? "text/gemini" : "text/plain", sizeof f->mime);
        f->phase = PH_BODY;
        return;
    } else
        stream_printf(f->s,
                      "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Pico-COMP/1.0\r\n"
                      "Accept: text/html, text/plain, application/rss+xml, application/atom+xml, */*;q=0.5\r\n"
                      "Accept-Encoding: identity\r\nConnection: close\r\n\r\n",
                      u.path, u.host);
    f->phase = PH_HEADER;
}

/* one Gopher menu line to gemtext */
static void gopher_line(fetch_t *f, char *line)
{
    if (!strcmp(line, "."))
        return;
    char *fld[4] = {0};
    int n = str_split(line + (*line ? 1 : 0), '\t', fld, 4);
    char type = *line;
    char out[URL_MAX + 160];
    const char *disp = n > 0 ? fld[0] : "";
    if (type == 'i' || type == '3' || n < 4)
        snprintf(out, sizeof out, "%s\n", disp);
    else if (type == 'h' && str_starts(fld[1], "URL:"))
        snprintf(out, sizeof out, "=> %s %s\n", fld[1] + 4, disp);
    else {
        char sel[URL_MAX];
        size_t o = 0;
        for (const char *p = fld[1]; *p && o + 4 < sizeof sel; p++) {
            if (*p == ' ' || *p == '%' || *p == '?' || *p == '#')
                o += (size_t)snprintf(sel + o, sizeof sel - o, "%%%02X", (unsigned char)*p);
            else
                sel[o++] = *p;
        }
        sel[o] = 0;
        int port = atoi(fld[3]);
        if (port == 70)
            snprintf(out, sizeof out, "=> gopher://%s/%c%s %s\n", fld[2], type, sel, disp);
        else
            snprintf(out, sizeof out, "=> gopher://%s:%d/%c%s %s\n", fld[2], port, type, sel, disp);
    }
    append(f, out, strlen(out));
}

static void header_line(fetch_t *f, const char *line)
{
    url_t u;
    url_parse(f->url, &u);
    if (!strcmp(u.scheme, "gemini")) {
        int st = atoi(line);
        const char *meta = line + (strlen(line) > 3 ? 3 : strlen(line));
        if (st >= 10 && st < 20) {
            f->sensitive = st == 11;
            finish(f, FETCH_INPUT, meta);
        } else if (st >= 20 && st < 30) {
            str_copy(f->mime, *meta ? meta : "text/gemini", sizeof f->mime);
            f->phase = PH_BODY;
        } else if (st >= 30 && st < 40) {
            char to[URL_MAX];
            url_resolve(f->url, meta, to, sizeof to);
            finish(f, FETCH_REDIRECT, to);
        } else if (st >= 60) {
            finish(f, FETCH_ERROR, "This page needs a client certificate, which is not supported");
        } else {
            char m[URL_MAX];
            snprintf(m, sizeof m, "%s (%d)", *meta ? meta : st >= 50 ? "Not found" : "Temporary failure", st);
            finish(f, FETCH_ERROR, m);
        }
        return;
    }
    /* HTTP */
    if (!f->http_status) {
        f->http_status = str_starts(line, "HTTP/") ? atoi(strchr(line, ' ') ? strchr(line, ' ') + 1 : "0") : 0;
        if (!f->http_status)
            finish(f, FETCH_ERROR, "Not an HTTP server");
        f->content_len = -1;
        return;
    }
    if (!*line) {                               /* end of headers */
        if (f->http_status >= 300 && f->http_status < 400 && f->meta[0]) {
            char to[URL_MAX];
            url_resolve(f->url, f->meta, to, sizeof to);
            finish(f, FETCH_REDIRECT, to);
        } else if (f->http_status >= 400) {
            char m[64];
            snprintf(m, sizeof m, "The server answered %d", f->http_status);
            finish(f, FETCH_ERROR, m);
        } else
            f->phase = PH_BODY;
        return;
    }
    const char *v = strchr(line, ':');
    if (!v)
        return;
    v++;
    while (*v == ' ')
        v++;
    if (!strncasecmp(line, "content-type:", 13)) {
        str_copy(f->mime, v, sizeof f->mime);
        char *semi = strchr(f->mime, ';');
        if (semi)
            *semi = 0;
        str_trim(f->mime);
    } else if (!strncasecmp(line, "location:", 9))
        str_copy(f->meta, v, sizeof f->meta);
    else if (!strncasecmp(line, "content-length:", 15))
        f->content_len = atol(v);
    else if (!strncasecmp(line, "transfer-encoding:", 18) && str_istr(v, "chunked"))
        f->chunked = true;
}

static void body_done(fetch_t *f)
{
    if (f->gopher_type == '0' && f->len >= 3 && !memcmp(f->body + f->len - 3, ".\r\n", 3))
        f->len -= 3;                            /* the Gopher end marker */
    f->len = utf8_fold(f->body, f->len);
    if (str_istr(f->mime, "html"))
        f->len = html_to_gemtext(f->body, f->len, f->cap, f->url);
    finish(f, FETCH_DONE, NULL);
}

fetch_status_t fetch_poll(fetch_t *f)
{
    if (f->st != FETCH_BUSY)
        return f->st;
    stream_poll(f->s);
    stream_state_t ss = stream_state(f->s);
    if (ss == STREAM_ERROR) {
        finish(f, FETCH_ERROR, stream_error(f->s));
        return f->st;
    }
    if (f->phase == PH_CONNECT) {
        if (ss != STREAM_OPEN)
            return f->st;
        send_request(f);
        stream_poll(f->s);
    }
    for (int guard = 0; guard < 64 && f->st == FETCH_BUSY; guard++) {
        if (f->phase == PH_HEADER) {
            int n = stream_gets(f->s, f->line, sizeof f->line);
            if (n < 0)
                break;
            header_line(f, f->line);
            continue;
        }
        /* body */
        if (f->gopher_type == '1' || f->gopher_type == '7') {
            int n = stream_gets(f->s, f->line, sizeof f->line);
            if (n < 0)
                break;
            gopher_line(f, f->line);
            continue;
        }
        if (f->chunked && f->chunk_left <= 0) {
            int n = stream_gets(f->s, f->line, sizeof f->line);
            if (n < 0)
                break;
            if (!n)
                continue;                       /* the CRLF after a chunk */
            f->chunk_left = strtol(f->line, NULL, 16);
            if (f->chunk_left == 0) {
                body_done(f);
                return f->st;
            }
            continue;
        }
        char buf[1024];
        size_t want = sizeof buf;
        if (f->chunked && (size_t)f->chunk_left < want)
            want = (size_t)f->chunk_left;
        int r = stream_read(f->s, buf, want);
        if (r <= 0)
            break;
        append(f, buf, (size_t)r);
        if (f->chunked)
            f->chunk_left -= r;
        if (f->truncated || (f->content_len >= 0 && !f->chunked && (long)f->len >= f->content_len)) {
            body_done(f);
            return f->st;
        }
    }
    if (f->st == FETCH_BUSY && stream_state(f->s) == STREAM_CLOSED) {
        if (f->phase == PH_HEADER)
            finish(f, FETCH_ERROR, "The server closed the connection without an answer");
        else
            body_done(f);
    }
    return f->st;
}

/* ---------- HTML to gemtext ---------- */

/* The input is moved to the end of the buffer and read from there while the output grows from the
 * start; a write that would reach the unread input is dropped, so nothing is overwritten. */
typedef struct {
    char *b;
    const char *src;
    size_t o, i, len, gap;   /* gap = where the input starts */
} hconv_t;

static bool room(const hconv_t *h, size_t n) { return h->o + n <= h->gap + h->i; }

static void emit(hconv_t *h, const char *s, size_t n)
{
    if (room(h, n)) {
        memmove(h->b + h->o, s, n);
        h->o += n;
    }
}

static void nl(hconv_t *h, int want)
{
    /* the output ends with `want` newlines (1: a new line, 2: a blank line); none at the start */
    while (h->o && h->b[h->o - 1] == ' ')
        h->o--;
    if (!h->o)
        return;
    int have = 0;
    while (have < want && (size_t)have < h->o && h->b[h->o - 1 - (size_t)have] == '\n')
        have++;
    for (; have < want; have++)
        emit(h, "\n", 1);
}

static bool tag_is(const char *t, size_t n, const char *name)
{
    size_t k = strlen(name);
    return n >= k && !strncasecmp(t, name, k) && (n == k || !isalnum((unsigned char)t[k]));
}

size_t html_to_gemtext(char *b, size_t len, size_t cap, const char *base_url)
{
    (void)base_url;                             /* links stay as written; the browser resolves them */
    if (len > cap)
        len = cap;
    hconv_t h = {.b = b, .len = len, .gap = cap - len};
    memmove(b + h.gap, b, len);
    h.src = b + h.gap;
    bool space = true, pre = false, in_link = false;
    int skip = 0;
    char href[URL_MAX];
    size_t link_start = 0;
    while (h.i < len) {
        const char *src = h.src;
        if (src[h.i] == '<') {
            size_t e = h.i + 1;
            while (e < len && src[e] != '>')
                e++;
            const char *t = src + h.i + 1;
            size_t tn = e - h.i - 1;
            bool close = tn && *t == '/';
            const char *name = close ? t + 1 : t;
            size_t nn = close ? tn - 1 : tn;
            /* read what the tag needs before anything is written over it */
            href[0] = 0;
            if (!close && tag_is(name, nn, "a")) {
                const char *hp = NULL;
                for (const char *q = t; q + 5 <= src + e; q++)
                    if (!strncasecmp(q, "href=", 5)) {
                        hp = q + 5;
                        break;
                    }
                if (hp) {
                    char qc = (*hp == '"' || *hp == '\'') ? *hp++ : ' ';
                    size_t k = 0;
                    while (hp < src + e && *hp != qc && k < sizeof href - 1)
                        href[k++] = *hp++;
                    href[k] = 0;
                }
            }
            h.i = e < len ? e + 1 : len;        /* the tag is consumed: its bytes are free now */
            if (tag_is(name, nn, "script") || tag_is(name, nn, "style")) {
                skip += close ? -1 : 1;
                if (skip < 0)
                    skip = 0;
            } else if (skip)
                ;
            else if (tag_is(name, nn, "title")) {
                if (close)
                    nl(&h, 2);
                else {
                    emit(&h, "# ", 2);
                    space = true;
                }
            } else if (tag_is(name, nn, "pre")) {
                pre = !close;
                nl(&h, 1);
                emit(&h, "```\n", 4);
            } else if (nn >= 2 && (name[0] == 'h' || name[0] == 'H') && name[1] >= '1' && name[1] <= '6' &&
                       (nn == 2 || !isalnum((unsigned char)name[2]))) {
                nl(&h, 2);
                if (!close) {
                    int lvl = name[1] - '0' > 3 ? 3 : name[1] - '0';
                    emit(&h, "### ", (size_t)lvl);
                    emit(&h, " ", 1);
                }
                space = true;
            } else if (tag_is(name, nn, "li")) {
                if (!close) {
                    nl(&h, 1);
                    emit(&h, "* ", 2);
                    space = true;
                }
            } else if (tag_is(name, nn, "br")) {
                nl(&h, 1);
                space = true;
            } else if (tag_is(name, nn, "p") || tag_is(name, nn, "div") || tag_is(name, nn, "tr") ||
                       tag_is(name, nn, "ul") || tag_is(name, nn, "ol") || tag_is(name, nn, "table") ||
                       tag_is(name, nn, "blockquote") || tag_is(name, nn, "section") || tag_is(name, nn, "article") ||
                       tag_is(name, nn, "header") || tag_is(name, nn, "footer") || tag_is(name, nn, "nav")) {
                nl(&h, 2);
                space = true;
            } else if (tag_is(name, nn, "a")) {
                if (!close) {
                    in_link = href[0] && href[0] != '#' && strncasecmp(href, "javascript:", 11);
                    if (in_link) {
                        nl(&h, 1);
                        link_start = h.o;
                        /* the link line is written now, its text follows as ordinary text */
                        emit(&h, "=> ", 3);
                        emit(&h, href, strlen(href));
                        emit(&h, " ", 1);
                        space = true;
                    }
                } else if (in_link) {
                    if (h.o > link_start)
                        nl(&h, 1);
                    in_link = false;
                    space = true;
                }
            }
            continue;
        }
        char c = src[h.i++];
        if (skip)
            continue;
        if (c == '&') {                         /* entities */
            size_t e = h.i;
            while (e < len && e - h.i < 10 && src[e] != ';')
                e++;
            if (e < len && src[e] == ';') {
                char ent[12];
                size_t n = e - h.i;
                memcpy(ent, src + h.i, n);
                ent[n] = 0;
                long ch = !strcmp(ent, "amp") ? '&' : !strcmp(ent, "lt") ? '<' : !strcmp(ent, "gt") ? '>'
                        : !strcmp(ent, "quot") ? '"' : !strcmp(ent, "apos") ? '\'' : !strcmp(ent, "nbsp") ? ' '
                        : ent[0] == '#' ? (ent[1] == 'x' || ent[1] == 'X' ? strtol(ent + 2, NULL, 16) : atol(ent + 1)) : -1;
                if (ch >= 0) {
                    c = ch < 128 ? (char)ch : (char)cp437_from_unicode((uint32_t)ch);
                    h.i = e + 1;
                }
            }
        }
        if (!pre && (c == '\n' || c == '\r' || c == '\t'))
            c = ' ';
        if (!pre && c == ' ') {
            if (space)
                continue;
            space = true;
        } else
            space = false;
        if (in_link && c == '\n')
            c = ' ';
        emit(&h, &c, 1);
    }
    return h.o;
}
