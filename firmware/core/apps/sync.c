/* Sync: a small web server for moving files to and from a computer or phone on the same Wi-Fi. The
 * screen shows the address and a PIN; the browser signs in with the PIN, then lists folders,
 * downloads, uploads (several files at once), makes folders and deletes. Text files (.txt, .md,
 * .gmi, .bas, .csv, .db, .log) are turned from the device's CP437 into UTF-8 on the way out and back
 * on the way in, so they open properly on the computer. The settings file (it holds passwords) and
 * the dot files are never served. Every reply closes its connection (HTTP/1.1 with
 * "Connection: close"). The server stops after 15 minutes without a request. */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/fetch.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/net.h"
#include "comp/services.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define NCONN 3
#define INCAP 4096
#define OUTCAP 8192
#define MAXENT 200
#define IDLE_STOP_MS (15u * 60000u)
#define LOGN 12

enum { C_FREE, C_HEAD, C_FORM, C_UPLOAD, C_SEND };
enum { U_PREAMBLE, U_PARTHDR, U_DATA, U_AFTER, U_DONE };
enum { G_NONE, G_FILE, G_LIST };          /* what refills the output as it drains */

typedef struct {
    int sock, st;
    uint32_t last;
    char in[INCAP];
    size_t inl;
    char out[OUTCAP];
    size_t outl, outpos;
    long body_left;                        /* request body bytes not read yet */
    /* the request */
    char method[8], target[400], ctype[200];
    bool authed;
    /* downloads and listings */
    int gen;
    vfile_t *f;
    bool text;
    vfs_entry_t ent[MAXENT];
    int nent, ient;
    char dir[VFS_PATH_MAX];
    /* uploads */
    int ust;
    char boundary[90];
    vfile_t *uf;
    char upath[VFS_PATH_MAX];
    bool utext, uerr;
    char hold[4];
    size_t nhold;
    long ubytes;
    int nfiles;
} conn_t;

typedef struct {
    conn_t c[NCONN];
} sstate_t;

_Static_assert(sizeof(sstate_t) + 1024 < APP_ARENA, "sync does not fit the arena");

static sstate_t *S;
static int listener = -1;
static bool running;
static uint32_t last_request, locked_until;
static int bad_pins;
static char pin[8], token[33];
static char logl[LOGN][80];
static int nlog;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    if (nlog == LOGN) {
        memmove(logl[0], logl[1], sizeof logl[0] * (LOGN - 1));
        nlog--;
    }
    char t[8];
    fmt_time(t, sizeof t, local_now());
    int k = snprintf(logl[nlog], sizeof logl[0], "%s  ", t);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logl[nlog] + k, sizeof logl[0] - (size_t)k, fmt, ap);
    va_end(ap);
    nlog++;
    app_redraw();
}

static void new_secrets(void)
{
    uint8_t r[20];
    sys_random(r, sizeof r);
    uint32_t p = ((uint32_t)r[0] << 16 | (uint32_t)r[1] << 8 | r[2]) % 900000u + 100000u;
    snprintf(pin, sizeof pin, "%06lu", (unsigned long)p);
    for (int i = 0; i < 16; i++)
        snprintf(token + 2 * i, 3, "%02x", r[4 + i]);
    bad_pins = 0;
}

/* ---------- small helpers ---------- */

static bool is_text(const char *name)
{
    static const char *const ext[] = {".txt", ".md", ".gmi", ".bas", ".csv", ".db", ".log"};
    for (size_t i = 0; i < COUNT(ext); i++)
        if (str_ends(name, ext[i]))
            return true;
    return false;
}

static int hexv(int c) { return isdigit(c) ? c - '0' : isxdigit(c) ? (tolower(c) - 'a' + 10) : -1; }

static void pct_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+')
            *o++ = ' ';
        else if (*s == '%' && hexv((unsigned char)s[1]) >= 0 && hexv((unsigned char)s[2]) >= 0) {
            *o++ = (char)(hexv((unsigned char)s[1]) * 16 + hexv((unsigned char)s[2]));
            s += 2;
        } else
            *o++ = *s;
    }
    *o = 0;
}

/* the value of name in "a=1&b=2" (decoded); false if missing */
static bool form_value(const char *q, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    for (const char *p = q; p && *p;) {
        if (!strncmp(p, name, nl) && p[nl] == '=') {
            const char *v = p + nl + 1, *e = strchr(v, '&');
            size_t l = e ? (size_t)(e - v) : strlen(v);
            l = MIN(l, n - 1);
            memcpy(out, v, l);
            out[l] = 0;
            pct_decode(out);
            return true;
        }
        p = strchr(p, '&');
        if (p)
            p++;
    }
    out[0] = 0;
    return false;
}

static bool hidden_name(const char *name) { return name[0] == '.' || str_iequal(name, "settings.cfg"); }

/* a path from the browser: inside /emmc or /sd, no "..", no hidden parts; "" is the top */
static bool safe_path(const char *in, char *out, size_t n)
{
    if (!*in || !strcmp(in, "/")) {
        out[0] = 0;
        return true;
    }
    if (strlen(in) >= n || strstr(in, "//") || strchr(in, '\\'))
        return false;
    if (!(str_starts(in, "/emmc") && (in[5] == 0 || in[5] == '/')) && !(str_starts(in, "/sd") && (in[3] == 0 || in[3] == '/')))
        return false;
    char t[VFS_PATH_MAX];
    str_copy(t, in, sizeof t);
    for (char *p = strtok(t + 1, "/"); p; p = strtok(NULL, "/"))
        if (hidden_name(p) || !strcmp(p, ".."))
            return false;
    str_copy(out, in, n);
    size_t l = strlen(out);
    if (l > 1 && out[l - 1] == '/')
        out[l - 1] = 0;
    return true;
}

/* an uploaded file name (UTF-8) made safe for FAT (CP437 names): no folders, no odd characters */
static void clean_name(const char *in, char *out, size_t n)
{
    const char *b = in;
    for (const char *p = in; *p; p++)
        if (*p == '/' || *p == '\\')
            b = p + 1;
    char f[200];
    str_copy(f, b, sizeof f);
    f[utf8_fold(f, strlen(f))] = 0;
    size_t o = 0;
    for (const char *q = f; *q && o + 1 < n && o < 60; q++) {
        unsigned char c = (unsigned char)*q;
        if (c < 32 || c == 0x7F || strchr("\"*:<>|", c))
            continue;
        out[o++] = c == '?' ? '_' : (char)c;
    }
    while (o && (out[o - 1] == ' ' || out[o - 1] == '.'))
        o--;
    out[o] = 0;
    while (out[0] == '.' || out[0] == ' ')
        memmove(out, out + 1, strlen(out));
}

static char *mem_find(char *h, size_t hl, const char *n, size_t nl)
{
    for (size_t i = 0; i + nl <= hl; i++)
        if (h[i] == n[0] && !memcmp(h + i, n, nl))
            return h + i;
    return NULL;
}

/* ---------- output ---------- */

static void outf(conn_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void outf(conn_t *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(c->out + c->outl, OUTCAP - c->outl, fmt, ap);
    va_end(ap);
    if (k > 0)
        c->outl = MIN(OUTCAP - 1, c->outl + (size_t)k);
}

/* CP437 text as HTML (UTF-8, escaped) */
static void out_html(conn_t *c, const char *s)
{
    char u[600];
    cp437_to_utf8(s, strlen(s), u, sizeof u);
    for (const char *p = u; *p && c->outl + 8 < OUTCAP; p++) {
        switch (*p) {
        case '&': outf(c, "&amp;"); break;
        case '<': outf(c, "&lt;"); break;
        case '>': outf(c, "&gt;"); break;
        case '"': outf(c, "&quot;"); break;
        default: c->out[c->outl++] = *p;
        }
    }
}

static void out_url(conn_t *c, const char *s)
{
    char e[VFS_PATH_MAX * 3 + 4];
    url_encode(s, e, sizeof e);
    outf(c, "%s", e);
}

static const char *reason(int code)
{
    switch (code) {
    case 200: return "OK";
    case 303: return "See Other";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 507: return "Insufficient Storage";
    default: return "Error";
    }
}

static void head(conn_t *c, int code, const char *ctype, const char *extra)
{
    c->outl = c->outpos = 0;
    outf(c, "HTTP/1.1 %d %s\r\nConnection: close\r\nCache-Control: no-store\r\n", code, reason(code));
    if (ctype)
        outf(c, "Content-Type: %s\r\n", ctype);
    if (extra)
        outf(c, "%s", extra);
    outf(c, "\r\n");
    c->st = C_SEND;
    c->gen = G_NONE;
}

static void page_top(conn_t *c, const char *title)
{
    head(c, 200, "text/html; charset=utf-8", NULL);
    outf(c, "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content=\"width=device-width\">"
            "<title>Pico-COMP: %s</title><style>"
            "body{font:15px/1.4 monospace;background:#161208;color:#ffb000;max-width:62em;margin:1em auto;padding:0 1em}"
            "a{color:#ffd060}h1{font-size:1.3em}table{border-collapse:collapse;width:100%%}"
            "td{padding:.25em .5em;border-bottom:1px solid #3a2e10}td.r{text-align:right;white-space:nowrap}"
            "button,input{font:inherit;background:#2a2210;color:#ffb000;border:1px solid #6a5420;padding:.2em .5em}"
            "form{display:inline}.bar{margin:1em 0}.msg{color:#fff}</style></head><body>",
         title);
}

static void page_msg(conn_t *c, int code, const char *msg, const char *back)
{
    head(c, code, "text/html; charset=utf-8", NULL);
    outf(c, "<!doctype html><html><head><meta charset=utf-8><title>Pico-COMP</title></head>"
            "<body style=\"font:15px monospace;background:#161208;color:#ffb000\"><p>");
    out_html(c, msg);
    outf(c, "</p><p><a style=\"color:#ffd060\" href=\"/?d=");
    out_url(c, back ? back : "");
    outf(c, "\">Back</a></p></body></html>");
}

static void redirect(conn_t *c, const char *dir, const char *cookie)
{
    char extra[200] = "";
    if (cookie)
        snprintf(extra, sizeof extra, "Set-Cookie: pcsync=%s; Path=/; HttpOnly; SameSite=Strict\r\n", cookie);
    head(c, 303, NULL, extra);
    c->outl -= 2;                               /* Location before the blank line */
    outf(c, "Location: /?d=");
    out_url(c, dir);
    outf(c, "\r\nContent-Length: 0\r\n\r\n");
}

static void login_page(conn_t *c, bool wrong)
{
    page_top(c, "sign in");
    outf(c, "<h1>Pico-COMP</h1><p>Type the PIN shown on the Pico-COMP's screen.</p>%s"
            "<form method=post action=/login><input name=pin size=8 autofocus inputmode=numeric autocomplete=off> "
            "<button>Sign in</button></form></body></html>",
         wrong ? "<p class=msg>That PIN is not right.</p>" : "");
}

/* ---------- listing ---------- */

static void add_ent(const vfs_entry_t *e, void *ctx)
{
    conn_t *c = ctx;
    if (c->nent < MAXENT && !hidden_name(e->name))
        c->ent[c->nent++] = *e;
}

static int cmp_ent(const void *a, const void *b)
{
    const vfs_entry_t *x = a, *y = b;
    if (x->dir != y->dir)
        return x->dir ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

static void fmt_size(char *o, size_t n, uint32_t b)
{
    if (b < 10000)
        snprintf(o, n, "%lu B", (unsigned long)b);
    else if (b < 10000000)
        snprintf(o, n, "%lu KB", (unsigned long)((b + 512) / 1024));
    else
        snprintf(o, n, "%lu MB", (unsigned long)((b + 524288) / 1048576));
}

static void list_page(conn_t *c, const char *dir)
{
    str_copy(c->dir, dir, sizeof c->dir);
    c->nent = c->ient = 0;
    if (!*dir) {                                /* the top: the volumes */
        static const char *const vols[] = {"/emmc", "/sd"};
        for (int i = 0; i < 2; i++)
            if (vfs_mounted(vols[i])) {
                vfs_entry_t *e = &c->ent[c->nent++];
                memset(e, 0, sizeof *e);
                str_copy(e->name, vols[i] + 1, sizeof e->name);
                e->dir = true;
            }
    } else {
        vfs_entry_t st;
        if (vfs_stat(dir, &st) || !st.dir) {
            page_msg(c, 404, "That folder is not there.", "");
            return;
        }
        vfs_list(dir, add_ent, c);
        qsort(c->ent, (size_t)c->nent, sizeof c->ent[0], cmp_ent);
    }
    page_top(c, *dir ? dir : "files");
    outf(c, "<h1><a href=\"/?d=\">Pico-COMP</a>");
    /* the path, each part a link */
    char part[VFS_PATH_MAX] = "";
    char t[VFS_PATH_MAX];
    str_copy(t, dir, sizeof t);
    for (char *p = strtok(t, "/"); p; p = strtok(NULL, "/")) {
        str_cat(part, "/", sizeof part);
        str_cat(part, p, sizeof part);
        outf(c, " / <a href=\"/?d=");
        out_url(c, part);
        outf(c, "\">");
        out_html(c, p);
        outf(c, "</a>");
    }
    outf(c, "</h1>");
    if (*dir) {
        const char *vol = str_starts(dir, "/sd") ? "/sd" : "/emmc";
        long long fr = vfs_free(vol);
        if (fr >= 0)
            outf(c, "<p>%lld MB free</p>", fr / 1048576);
        outf(c, "<div class=bar><form method=post enctype=multipart/form-data action=\"/put?d=");
        out_url(c, dir);
        outf(c, "\"><input type=file name=f multiple required> <button>Upload</button></form> &nbsp; "
                "<form method=post action=/mkdir><input type=hidden name=d value=\"");
        out_html(c, dir);
        outf(c, "\"><input name=name placeholder=\"New folder\" size=14 required> <button>Make</button></form></div>");
        char up[VFS_PATH_MAX];
        str_copy(up, dir, sizeof up);
        char *sl = strrchr(up, '/');
        if (sl)
            *sl = 0;
        if (!strcmp(up, ""))
            up[0] = 0;
        outf(c, "<table><tr><td><a href=\"/?d=");
        out_url(c, up);
        outf(c, "\">..</a></td><td></td><td></td><td></td></tr>");
    } else
        outf(c, "<table>");
    c->gen = G_LIST;
}

/* the next rows of a listing, while there is room */
static void list_more(conn_t *c)
{
    while (c->ient < c->nent && OUTCAP - c->outl > 2400) {
        vfs_entry_t *e = &c->ent[c->ient++];
        char p[VFS_PATH_MAX];
        if (*c->dir)
            vfs_join(p, sizeof p, c->dir, e->name);
        else
            snprintf(p, sizeof p, "/%s", e->name);
        outf(c, "<tr><td>");
        if (e->dir) {
            outf(c, "<a href=\"/?d=");
            out_url(c, p);
            outf(c, "\">");
            out_html(c, e->name);
            outf(c, "/</a></td><td></td>");
        } else {
            char sz[16];
            fmt_size(sz, sizeof sz, e->size);
            outf(c, "<a href=\"/get?p=");
            out_url(c, p);
            outf(c, "\">");
            out_html(c, e->name);
            outf(c, "</a></td><td class=r>%s</td>", sz);
        }
        char d[16] = "";
        if (e->mtime > 0)
            fmt_date(d, sizeof d, e->mtime);
        outf(c, "<td class=r>%s</td><td class=r>", d);
        if (*c->dir) {
            outf(c, "<form method=post action=/rm onsubmit=\"return confirm('Delete this?')\"><input type=hidden name=p value=\"");
            out_html(c, p);
            outf(c, "\"><button>Delete</button></form>");
        }
        outf(c, "</td></tr>");
    }
    if (c->ient >= c->nent && OUTCAP - c->outl > 200) {
        outf(c, "</table>%s</body></html>", c->nent == MAXENT ? "<p>(only the first 200 are shown)</p>" : "");
        c->gen = G_NONE;
    }
}

/* ---------- downloads ---------- */

static void file_more(conn_t *c)
{
    if (c->text) {
        char raw[OUTCAP / 3 - 4];
        size_t room = OUTCAP - c->outl;
        size_t want = MIN(sizeof raw, (room - 1) / 3);
        if (want < 64)
            return;
        int r = vf_read(c->f, raw, want);
        if (r > 0)
            c->outl += cp437_to_utf8(raw, (size_t)r, c->out + c->outl, room);
        if (r <= 0) {
            vf_close(c->f);
            c->f = NULL;
            c->gen = G_NONE;
        }
    } else {
        size_t room = OUTCAP - c->outl;
        if (room < 512)
            return;
        int r = vf_read(c->f, c->out + c->outl, room);
        if (r > 0)
            c->outl += (size_t)r;
        else {
            vf_close(c->f);
            c->f = NULL;
            c->gen = G_NONE;
        }
    }
}

static void download(conn_t *c, const char *path)
{
    vfs_entry_t st;
    if (!*path || vfs_stat(path, &st) || st.dir) {
        page_msg(c, 404, "That file is not there.", "");
        return;
    }
    c->f = vf_open(path, "r");
    if (!c->f) {
        page_msg(c, 500, "The file could not be read.", "");
        return;
    }
    c->text = is_text(path);
    char extra[300], u[200];
    const char *name = vfs_basename(path);
    cp437_to_utf8(name, strlen(name), u, sizeof u);
    for (char *q = u; *q; q++)
        if (*q == '"')
            *q = '_';
    if (c->text)
        snprintf(extra, sizeof extra, "Content-Disposition: attachment; filename=\"%s\"\r\n", u);
    else
        snprintf(extra, sizeof extra, "Content-Disposition: attachment; filename=\"%s\"\r\nContent-Length: %lu\r\n", u,
                 (unsigned long)st.size);
    head(c, 200, c->text ? "text/plain; charset=utf-8" : "application/octet-stream", extra);
    c->gen = G_FILE;
    logf_("Sent %.60s", path);
}

/* ---------- uploads ---------- */

static void up_write(conn_t *c, const char *b, size_t n)
{
    if (!c->uf || c->uerr)
        return;
    c->ubytes += (long)n;
    if (!c->utext) {
        if (vf_write(c->uf, b, n) != (int)n)
            c->uerr = true;
        return;
    }
    /* UTF-8 -> CP437, CR LF -> LF, keeping a character cut by the chunk for the next one */
    char t[1100];
    while (n) {
        size_t k = MIN(n, sizeof t - 8 - c->nhold);
        size_t tl = 0;
        memcpy(t, c->hold, c->nhold);
        tl = c->nhold;
        c->nhold = 0;
        for (size_t i = 0; i < k; i++)
            if (b[i] != '\r')
                t[tl++] = b[i];
        b += k;
        n -= k;
        /* an incomplete sequence at the end waits */
        size_t cut = tl;
        for (size_t back = 1; back <= 3 && back <= tl; back++) {
            unsigned char ch = (unsigned char)t[tl - back];
            if ((ch & 0xC0) == 0x80)
                continue;
            if (ch >= 0xC0) {
                size_t need = ch >= 0xF0 ? 4 : ch >= 0xE0 ? 3 : 2;
                if (back < need)
                    cut = tl - back;
            }
            break;
        }
        c->nhold = tl - cut;
        memcpy(c->hold, t + cut, c->nhold);
        size_t fl = utf8_fold(t, cut);
        if (fl && vf_write(c->uf, t, fl) != (int)fl)
            c->uerr = true;
    }
}

static void up_finish(conn_t *c)
{
    if (!c->uf)
        return;
    if (c->nhold && c->utext) {
        size_t fl = utf8_fold(c->hold, c->nhold);
        vf_write(c->uf, c->hold, fl);
    }
    c->nhold = 0;
    bool ok = !c->uerr;
    if (vfs_commit(c->uf, c->upath, ok) != 0)
        ok = false;
    c->uf = NULL;
    if (ok) {
        c->nfiles++;
        logf_("Got %.60s", c->upath);
    } else
        c->uerr = true;
}

/* the multipart body in c->in; true when it is finished */
static bool up_parse(conn_t *c)
{
    char delim[100];
    snprintf(delim, sizeof delim, "\r\n--%s", c->boundary);
    size_t dl = strlen(delim);
    for (;;) {
        if (c->ust == U_PREAMBLE) {
            /* the first boundary has no CR LF before it */
            char *p = mem_find(c->in, c->inl, delim + 2, dl - 2);
            if (!p) {
                if (c->inl > dl) {
                    memmove(c->in, c->in + c->inl - dl, dl);
                    c->inl = dl;
                }
                return false;
            }
            size_t used = (size_t)(p - c->in) + dl - 2;
            memmove(c->in, c->in + used, c->inl - used);
            c->inl -= used;
            c->ust = U_AFTER;
        }
        if (c->ust == U_AFTER) {
            if (c->inl < 2)
                return false;
            if (!memcmp(c->in, "--", 2)) {
                c->ust = U_DONE;
                return true;
            }
            memmove(c->in, c->in + 2, c->inl - 2);   /* CR LF */
            c->inl -= 2;
            c->ust = U_PARTHDR;
        }
        if (c->ust == U_PARTHDR) {
            char *e = mem_find(c->in, c->inl, "\r\n\r\n", 4);
            if (!e) {
                if (c->inl == INCAP)
                    return c->uerr = true;
                return false;
            }
            *e = 0;
            char fname[200] = "";
            char *fn = (char *)str_istr(c->in, "filename=\"");
            if (fn) {
                fn += 10;
                char *q = strchr(fn, '"');
                if (q)
                    *q = 0;
                clean_name(fn, fname, sizeof fname);
            }
            size_t used = (size_t)(e - c->in) + 4;
            memmove(c->in, c->in + used, c->inl - used);
            c->inl -= used;
            c->uf = NULL;
            if (fname[0]) {
                vfs_join(c->upath, sizeof c->upath, c->dir, fname);
                c->utext = is_text(fname);
                c->nhold = 0;
                c->uf = vfs_create(c->upath);
                if (!c->uf)
                    c->uerr = true;
            }
            c->ust = U_DATA;
        }
        if (c->ust == U_DATA) {
            char *p = mem_find(c->in, c->inl, delim, dl);
            if (p) {
                up_write(c, c->in, (size_t)(p - c->in));
                up_finish(c);
                size_t used = (size_t)(p - c->in) + dl;
                memmove(c->in, c->in + used, c->inl - used);
                c->inl -= used;
                c->ust = U_AFTER;
                continue;
            }
            if (c->inl > dl) {                  /* all but what could be the start of the boundary */
                size_t k = c->inl - dl;
                up_write(c, c->in, k);
                memmove(c->in, c->in + k, c->inl - k);
                c->inl -= k;
            }
            return false;
        }
        if (c->ust == U_DONE)
            return true;
    }
}

/* after new upload bytes: parse, and answer once it is complete or broken */
static void up_step(conn_t *c)
{
    bool done = up_parse(c);
    if (!done && !c->uerr && c->body_left > 0)
        return;
    if (c->uf)
        up_finish(c);
    if (c->uerr || !done)
        page_msg(c, 500, "The upload did not finish (is the storage full?).", c->dir);
    else {
        if (c->nfiles)
            app_status(c->nfiles == 1 ? "A file came in" : "Files came in");
        redirect(c, c->dir, NULL);
    }
}

/* ---------- requests ---------- */

static void handle(conn_t *c, char *hdrs)
{
    last_request = sys_ms();
    /* the request line */
    char *sp = strchr(hdrs, ' ');
    char *sp2 = sp ? strchr(sp + 1, ' ') : NULL;
    if (!sp || !sp2) {
        page_msg(c, 400, "Bad request", "");
        return;
    }
    *sp = *sp2 = 0;
    str_copy(c->method, hdrs, sizeof c->method);
    str_copy(c->target, sp + 1, sizeof c->target);
    /* headers */
    c->body_left = 0;
    c->ctype[0] = 0;
    c->authed = false;
    for (char *l = strstr(sp2 + 1, "\r\n"); l; l = strstr(l, "\r\n")) {
        l += 2;
        if (!strncasecmp(l, "Content-Length:", 15))
            c->body_left = atol(l + 15);
        else if (!strncasecmp(l, "Content-Type:", 13)) {
            const char *v = l + 13;
            while (*v == ' ')
                v++;
            size_t n = strcspn(v, "\r");
            n = MIN(n, sizeof c->ctype - 1);
            memcpy(c->ctype, v, n);
            c->ctype[n] = 0;
        } else if (!strncasecmp(l, "Cookie:", 7)) {
            const char *k = strstr(l, "pcsync=");
            if (k && !strncmp(k + 7, token, 32) && (k[39] == ';' || k[39] == '\r' || k[39] == ' '))
                c->authed = true;
        }
    }
    char *q = strchr(c->target, '?');
    const char *query = "";
    if (q) {
        *q = 0;
        query = q + 1;
    }
    bool post = !strcmp(c->method, "POST");
    if (!post && strcmp(c->method, "GET")) {
        page_msg(c, 400, "Only GET and POST here", "");
        return;
    }
    if (!strcmp(c->target, "/favicon.ico")) {
        head(c, 404, "text/plain", "Content-Length: 0\r\n");
        return;
    }
    /* forms (login, delete, new folder): the small body is read first */
    if (post && strcmp(c->target, "/put")) {
        if (c->body_left > INCAP - 1 || c->body_left < 0) {
            page_msg(c, 413, "Too much", "");
            return;
        }
        c->st = C_FORM;
        return;                                 /* form_ready() goes on */
    }
    if (!c->authed) {
        if (post) {
            head(c, 403, "text/plain", NULL);
            outf(c, "Sign in first");
            return;
        }
        login_page(c, false);
        return;
    }
    char path[VFS_PATH_MAX], v[VFS_PATH_MAX + 8];
    if (!strcmp(c->target, "/")) {
        form_value(query, "d", v, sizeof v);
        if (!safe_path(v, path, sizeof path)) {
            page_msg(c, 403, "That folder is not shared.", "");
            return;
        }
        list_page(c, path);
    } else if (!strcmp(c->target, "/get")) {
        form_value(query, "p", v, sizeof v);
        if (!safe_path(v, path, sizeof path) || !*path) {
            page_msg(c, 403, "That file is not shared.", "");
            return;
        }
        download(c, path);
    } else if (!strcmp(c->target, "/put")) {
        form_value(query, "d", v, sizeof v);
        const char *b = str_istr(c->ctype, "boundary=");
        if (!safe_path(v, path, sizeof path) || !*path || !b || !str_istr(c->ctype, "multipart/form-data")) {
            page_msg(c, 400, "Bad upload", "");
            return;
        }
        b += 9;
        if (*b == '"')
            b++;
        str_copy(c->boundary, b, sizeof c->boundary);
        c->boundary[strcspn(c->boundary, "\";")] = 0;
        str_copy(c->dir, path, sizeof c->dir);
        long long fr = vfs_free(str_starts(path, "/sd") ? "/sd" : "/emmc");
        if (fr >= 0 && c->body_left > fr - 65536) {
            page_msg(c, 507, "There is not enough room for that.", path);
            return;
        }
        c->ust = U_PREAMBLE;
        c->uf = NULL;
        c->uerr = false;
        c->nfiles = 0;
        c->ubytes = 0;
        c->st = C_UPLOAD;
    } else
        page_msg(c, 404, "Nothing here", "");
}

static void form_ready(conn_t *c)
{
    c->in[c->inl] = 0;
    char v[VFS_PATH_MAX + 8], path[VFS_PATH_MAX];
    if (!strcmp(c->target, "/login")) {
        if (sys_ms() < locked_until) {
            page_msg(c, 403, "Too many wrong PINs: wait a minute.", "");
            return;
        }
        form_value(c->in, "pin", v, sizeof v);
        str_trim(v);
        if (strcmp(v, pin)) {
            if (++bad_pins >= 5) {
                bad_pins = 0;
                locked_until = sys_ms() + 60000;
                logf_("Five wrong PINs: sign-in paused for a minute");
            }
            login_page(c, true);
            return;
        }
        bad_pins = 0;
        logf_("A browser signed in");
        redirect(c, "", token);
        return;
    }
    if (!c->authed) {
        head(c, 403, "text/plain", NULL);
        outf(c, "Sign in first");
        return;
    }
    if (!strcmp(c->target, "/rm")) {
        form_value(c->in, "p", v, sizeof v);
        if (!safe_path(v, path, sizeof path) || !*path || !strchr(path + 1, '/')) {
            page_msg(c, 403, "That cannot be deleted.", "");
            return;
        }
        char parent[VFS_PATH_MAX];
        str_copy(parent, path, sizeof parent);
        *strrchr(parent, '/') = 0;
        if (vfs_remove(path)) {
            page_msg(c, 500, "It could not be deleted (a folder must be empty first).", parent);
            return;
        }
        logf_("Deleted %.60s", path);
        redirect(c, parent, NULL);
    } else if (!strcmp(c->target, "/mkdir")) {
        char name[80];
        form_value(c->in, "d", v, sizeof v);
        form_value(c->in, "name", path, sizeof path);
        clean_name(path, name, sizeof name);
        if (!safe_path(v, path, sizeof path) || !*path || !name[0]) {
            page_msg(c, 400, "Not a usable folder name.", v);
            return;
        }
        char nd[VFS_PATH_MAX];
        vfs_join(nd, sizeof nd, path, name);
        if (vfs_mkdir(nd)) {
            page_msg(c, 500, "The folder could not be made.", path);
            return;
        }
        logf_("New folder %.56s", nd);
        redirect(c, path, NULL);
    } else
        page_msg(c, 404, "Nothing here", "");
}

/* ---------- the connection loop ---------- */

static void conn_close(conn_t *c)
{
    if (c->f)
        vf_close(c->f);
    if (c->uf)
        vfs_commit(c->uf, c->upath, false);
    c->f = c->uf = NULL;
    if (c->sock >= 0)
        net_close(c->sock);
    c->sock = -1;
    c->st = C_FREE;
}

static void conn_poll(conn_t *c)
{
    sock_state_t ss = net_state(c->sock);
    if (ss == SOCK_ERROR || (ss == SOCK_CLOSED && c->st != C_SEND)) {
        conn_close(c);
        return;
    }
    uint32_t now = sys_ms();
    /* reading */
    if (c->st == C_HEAD || c->st == C_FORM || c->st == C_UPLOAD) {
        for (int k = 0; k < 8; k++) {
            size_t room = INCAP - 1 - c->inl;
            if (c->st != C_HEAD)
                room = (size_t)MIN((long)room, c->body_left);
            if (!room)
                break;
            int r = net_recv(c->sock, c->in + c->inl, room);
            if (r < 0) {
                conn_close(c);
                return;
            }
            if (r == 0)
                break;
            c->last = now;
            c->inl += (size_t)r;
            if (c->st != C_HEAD)
                c->body_left -= r;
            if (c->st == C_UPLOAD) {
                up_step(c);
                if (c->st != C_UPLOAD)
                    break;
            }
        }
        if (c->st == C_HEAD) {
            c->in[c->inl] = 0;
            char *e = strstr(c->in, "\r\n\r\n");
            if (e) {
                size_t used = (size_t)(e - c->in) + 4;
                char hdrs[INCAP];
                memcpy(hdrs, c->in, used - 2);
                hdrs[used - 2] = 0;
                memmove(c->in, c->in + used, c->inl - used);
                c->inl -= used;
                handle(c, hdrs);
                if (c->st == C_FORM || c->st == C_UPLOAD) {
                    long have = (long)c->inl;   /* body bytes that came with the headers */
                    c->body_left -= MIN(have, c->body_left);
                    if (c->st == C_UPLOAD)
                        up_step(c);
                }
            } else if (c->inl >= INCAP - 1) {
                page_msg(c, 431, "Request too large", "");
            }
        }
        if (c->st == C_FORM && c->body_left <= 0)
            form_ready(c);
    }
    /* writing */
    if (c->st == C_SEND) {
        for (int k = 0; k < 8; k++) {
            if (c->outpos == c->outl) {
                c->outpos = c->outl = 0;
                if (c->gen == G_FILE)
                    file_more(c);
                else if (c->gen == G_LIST)
                    list_more(c);
                if (!c->outl) {
                    conn_close(c);              /* all sent */
                    return;
                }
            } else if (c->gen == G_LIST && c->outpos > OUTCAP / 2) {
                memmove(c->out, c->out + c->outpos, c->outl - c->outpos);
                c->outl -= c->outpos;
                c->outpos = 0;
                list_more(c);
            }
            int w = net_send(c->sock, c->out + c->outpos, c->outl - c->outpos);
            if (w < 0) {
                conn_close(c);
                return;
            }
            if (w == 0)
                break;
            c->outpos += (size_t)w;
            c->last = now;
        }
    }
    if (c->st != C_FREE && now - c->last > 30000)
        conn_close(c);                          /* a browser that went away */
}

/* ---------- the app ---------- */

static void start(void)
{
    running = true;
    last_request = sys_ms();
    net_need(NET_SYNC, true);
    new_secrets();
}

static void stop(void)
{
    for (int i = 0; i < NCONN; i++)
        if (S->c[i].st != C_FREE)
            conn_close(&S->c[i]);
    if (listener >= 0)
        net_close(listener);
    listener = -1;
    running = false;
    net_need(NET_SYNC, false);
}

static void sync_poll(void)
{
    if (!running)
        return;
    if (wifi_state() != WIFI_CONNECTED) {
        if (listener >= 0) {
            net_close(listener);
            listener = -1;
        }
        return;
    }
    if (listener < 0) {
        listener = net_listen(cfg_get_int("sync_port", 80));
        if (listener >= 0)
            app_redraw();
        return;
    }
    for (int i = 0; i < NCONN; i++) {
        if (S->c[i].st != C_FREE)
            continue;
        int s = net_accept(listener);
        if (s < 0)
            break;
        conn_t *c = &S->c[i];
        c->sock = s;
        c->st = C_HEAD;
        c->inl = c->outl = c->outpos = 0;
        c->gen = G_NONE;
        c->f = c->uf = NULL;
        c->last = sys_ms();
    }
    for (int i = 0; i < NCONN; i++)
        if (S->c[i].st != C_FREE)
            conn_poll(&S->c[i]);
}

static void sync_tick(void)
{
    if (!running)
        return;
    app_wake();                                 /* no standby while serving */
    if (sys_ms() - last_request > IDLE_STOP_MS) {
        stop();
        logf_("Stopped after 15 minutes without use");
        app_redraw();
    }
}

static void sync_draw(void)
{
    term_clear_app(A_NORMAL);
    term_cursor(-1, -1);
    int y = term_app_top() + 2;
    ui_center(y, A_BRIGHT, "S Y N C");
    y += 3;
    if (!running) {
        ui_center(y, A_NORMAL, "The file server is off. Enter starts it.");
    } else if (wifi_state() != WIFI_CONNECTED) {
        ui_center(y, A_NORMAL, *cfg_get("wifi_ssid", "") ? "Connecting to Wi-Fi..." : "Wi-Fi is not set up: see Settings.");
    } else if (listener < 0) {
        ui_center(y, A_NORMAL, "Starting...");
    } else {
        char a[80];
        int port = cfg_get_int("sync_port", 80);
        if (port == 80)
            snprintf(a, sizeof a, "http://%s/", wifi_ip());
        else
            snprintf(a, sizeof a, "http://%s:%d/", wifi_ip(), port);
        ui_center(y, A_NORMAL, "On a computer or phone on the same Wi-Fi, open");
        ui_center(y + 2, A_BRIGHT, a);
        char p[40];
        snprintf(p, sizeof p, "PIN  %s", pin);
        ui_center(y + 4, A_BRIGHT, p);
        ui_center(y + 6, A_DIM, "Anyone on this network who has the PIN can reach your files while this is open.");
    }
    int ly = y + 9;
    for (int i = 0; i < nlog && ly + i <= term_app_bottom(); i++)
        term_puts(4, ly + i, A_DIM, logl[i]);
    app_footer(running ? "F1 Help|N New PIN|Esc Stop and leave" : "F1 Help|Enter Start|Esc Back");
}

static const char help[] =
    "SYNC\n\n"
    "Shares the internal storage and the microSD card with a web browser on the same Wi-Fi.\n"
    "Open the address on the screen and type the PIN. You can download, upload (several files at\n"
    "once), make folders and delete. Text files are converted to UTF-8 and back, so they open\n"
    "properly on the computer. The settings file and dot files are never shared.\n\n"
    "N makes a new PIN (signing out every browser). The server stops after 15 minutes unused.";

static void sync_key(int key)
{
    switch (key) {
    case KEY_F1: ui_message(help); return;
    case KEY_ESC: app_back(); return;
    case KEY_ENTER:
        if (!running)
            start();
        break;
    case 'n': case 'N':
        if (running) {
            new_secrets();
            logf_("New PIN: browsers must sign in again");
        }
        break;
    default: return;
    }
    app_redraw();
}

static void sync_enter(const char *arg)
{
    (void)arg;
    S = app_mem(sizeof *S);
    for (int i = 0; i < NCONN; i++) {
        S->c[i].sock = -1;
        S->c[i].st = C_FREE;
    }
    listener = -1;
    nlog = 0;
    locked_until = 0;
    start();
}

static void sync_leave(void)
{
    if (running)
        stop();
}

const app_t app_sync = {
    .id = "sync", .title = "Sync", .blurb = "Files to and from a computer, over Wi-Fi",
    .enter = sync_enter, .leave = sync_leave, .key = sync_key, .tick = sync_tick, .draw = sync_draw, .poll = sync_poll,
};
