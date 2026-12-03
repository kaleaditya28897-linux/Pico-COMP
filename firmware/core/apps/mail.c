/* Mail: an IMAP inbox kept on the device, and sending through SMTP. Messages are read offline once
 * downloaded; what you write goes to the outbox and leaves at the next chance. Sign-in is a user
 * name and password (an "app password" for Gmail, Outlook and iCloud). Storage, all in /emmc/mail:
 *     inbox.idx              one line per inbox message: uid, flags, date, size, from, subject
 *     inbox/<uid>.eml        downloaded messages
 *     outbox/, sent/, drafts/  messages written here, as .eml files (UTF-8, ready to send)
 * Files opens .eml files here too. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/mime.h"
#include "comp/services.h"
#include "comp/stream.h"
#include "comp/sys.h"
#include "comp/tedit.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define MAXMSG 300
#define FIRST_SYNC 60              /* messages fetched the first time */
#define RAW_MAX (40 * 1024)        /* biggest message kept (the rest is cut) */
#define TEXT_MAX (40 * 1024)
#define LOCAL_MAX 80

enum { F_INBOX, F_OUTBOX, F_SENT, F_DRAFTS, F_COUNT };
static const char *const folder_names[F_COUNT] = {"Inbox", "Outbox", "Sent", "Drafts"};
static const char *const folder_dirs[F_COUNT] = {"inbox", "outbox", "sent", "drafts"};

typedef struct {
    uint32_t uid;                  /* inbox: IMAP UID; local folders: 0 */
    uint32_t date, size;
    char flags[8];                 /* S seen, A answered; pending pushes: s seen, d delete */
    char from[40];
    char subj[80];
    char file[24];                 /* local folders: the file name */
} entry_t;

typedef struct {
    entry_t e[MAXMSG];             /* the inbox, always (the IMAP session works on it) */
    int n;
    entry_t l[LOCAL_MAX];          /* the local folder shown, if not the inbox */
    int nl;
    stream_t *imap, *smtp;
    char big[RAW_MAX + TEXT_MAX];  /* view: raw | text; compose: the editor's text */
    tedit_t te;
    /* compose */
    ui_input_t to, cc, subj;
    char reply_id[200], references[400];
    int reply_uid;
    /* view */
    char vfrom[160], vto[300], vsubj[200], vdate[64], vattach[256], vmsgid[200], vrefs[300], vreply[160], vcc[300];
    size_t text_len;
    int vlines[1600];
    int nvlines;
} mstate_t;

_Static_assert(sizeof(mstate_t) + 2 * STREAM_SIZE + MAXMSG + 1024 < APP_ARENA, "mail does not fit the arena");
static mstate_t *M;
static void open_view_again(void);
static int folder, screen, field;    /* screen: list / view / compose / setup */
enum { SCR_LIST, SCR_VIEW, SCR_COMPOSE };
static ui_list_t list;
static int vtop, viewing = -1;
static char view_path[VFS_PATH_MAX];
static uint32_t uidvalidity, uidnext;
static char sync_note[80];
static bool index_dirty;

/* ---------- paths, account ---------- */

static void mail_path(char *out, size_t n, const char *sub, const char *file)
{
    char d[VFS_PATH_MAX];
    vfs_join(d, sizeof d, vfs_app_dir("mail"), sub);
    if (file)
        vfs_join(out, n, d, file);
    else
        str_copy(out, d, n);
}

static bool account_ready(void) { return *cfg_get("mail_address", "") && *cfg_get("mail_pass", ""); }

static void host_port(const char *key, const char *def, char *host, size_t hn, int *port, int defport)
{
    char v[128];
    str_copy(v, cfg_get(key, def), sizeof v);
    char *c = strrchr(v, ':');
    *port = defport;
    if (c) {
        *c = 0;
        *port = atoi(c + 1);
    }
    str_copy(host, v, hn);
}

/* ---------- the inbox index ---------- */

static int find_uid(uint32_t uid)
{
    int lo = 0, hi = M->n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (M->e[mid].uid == uid)
            return mid;
        if (M->e[mid].uid < uid)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static bool has_flag(const entry_t *e, char f) { return strchr(e->flags, f) != NULL; }

static void add_flag(entry_t *e, char f)
{
    if (!has_flag(e, f) && strlen(e->flags) < sizeof e->flags - 1) {
        size_t l = strlen(e->flags);
        e->flags[l] = f;
        e->flags[l + 1] = 0;
    }
}

static void del_flag(entry_t *e, char f)
{
    char *p = strchr(e->flags, f);
    if (p)
        memmove(p, p + 1, strlen(p));
}

static void cache_file(char *out, size_t n, uint32_t uid)
{
    char f[24];
    snprintf(f, sizeof f, "%lu.eml", (unsigned long)uid);
    mail_path(out, n, "inbox", f);
}

static void index_load(void)
{
    M->n = 0;
    char p[VFS_PATH_MAX], line[256];
    mail_path(p, sizeof p, "inbox.idx", NULL);
    vfile_t *f = vf_open(p, "r");
    if (!f)
        return;
    if (vf_gets(f, line, sizeof line) >= 0 && str_starts(line, "#uidvalidity "))
        uidvalidity = (uint32_t)strtoul(line + 13, NULL, 10);
    while (M->n < MAXMSG && vf_gets(f, line, sizeof line) >= 0) {
        char *fld[6];
        if (str_split(line, '\t', fld, 6) < 6)
            continue;
        entry_t *e = &M->e[M->n++];
        memset(e, 0, sizeof *e);
        e->uid = (uint32_t)strtoul(fld[0], NULL, 10);
        str_copy(e->flags, fld[1], sizeof e->flags);
        e->date = (uint32_t)strtoul(fld[2], NULL, 10);
        e->size = (uint32_t)strtoul(fld[3], NULL, 10);
        str_copy(e->from, fld[4], sizeof e->from);
        str_copy(e->subj, fld[5], sizeof e->subj);
    }
    vf_close(f);
}

static void index_save(void)
{
    if (!index_dirty)
        return;
    char p[VFS_PATH_MAX];
    mail_path(p, sizeof p, "inbox.idx", NULL);
    vfile_t *f = vfs_create(p);
    if (!f)
        return;
    bool ok = vf_printf(f, "#uidvalidity %lu\n", (unsigned long)uidvalidity) >= 0;
    for (int i = 0; ok && i < M->n; i++) {
        entry_t *e = &M->e[i];
        ok = vf_printf(f, "%lu\t%s\t%lu\t%lu\t%s\t%s\n", (unsigned long)e->uid, e->flags, (unsigned long)e->date,
                       (unsigned long)e->size, e->from, e->subj) >= 0;
    }
    vfs_commit(f, p, ok);
    index_dirty = false;
}

static void index_clear(void)
{
    for (int i = 0; i < M->n; i++) {
        char p[VFS_PATH_MAX];
        cache_file(p, sizeof p, M->e[i].uid);
        vfs_remove(p);
    }
    M->n = 0;
    index_dirty = true;
}

/* inserts a new inbox entry in UID order */
static entry_t *index_add(uint32_t uid)
{
    int i = find_uid(uid);
    if (i >= 0)
        return &M->e[i];
    if (M->n == MAXMSG) {                      /* full: the oldest goes */
        char p[VFS_PATH_MAX];
        cache_file(p, sizeof p, M->e[0].uid);
        vfs_remove(p);
        memmove(&M->e[0], &M->e[1], sizeof M->e[0] * (MAXMSG - 1));
        M->n--;
    }
    int at = M->n;
    while (at > 0 && M->e[at - 1].uid > uid)
        at--;
    memmove(&M->e[at + 1], &M->e[at], sizeof M->e[0] * (size_t)(M->n - at));
    M->n++;
    memset(&M->e[at], 0, sizeof M->e[0]);
    M->e[at].uid = uid;
    index_dirty = true;
    return &M->e[at];
}

static void index_remove(int i)
{
    char p[VFS_PATH_MAX];
    cache_file(p, sizeof p, M->e[i].uid);
    vfs_remove(p);
    memmove(&M->e[i], &M->e[i + 1], sizeof M->e[0] * (size_t)(M->n - i - 1));
    M->n--;
    index_dirty = true;
}

/* header fields of a message -> an entry's from/subject/date */
static void entry_from_headers(entry_t *e, const char *h, size_t len)
{
    char v[400];
    if (mime_header(h, len, "From", v, sizeof v))
        mime_from_name(v, e->from, sizeof e->from);
    if (mime_header(h, len, "Subject", v, sizeof v))
        mime_decode_words(v, e->subj, sizeof e->subj);
    if (mime_header(h, len, "Date", v, sizeof v))
        e->date = (uint32_t)mime_parse_date(v);
    for (char *c = e->from; *c; c++)
        if (*c == '\t')
            *c = ' ';
    for (char *c = e->subj; *c; c++)
        if (*c == '\t')
            *c = ' ';
}

/* ---------- local folders ---------- */

static void local_add(const vfs_entry_t *ve, void *ctx)
{
    (void)ctx;
    if (ve->dir || !str_ends(ve->name, ".eml") || M->nl >= LOCAL_MAX)
        return;
    entry_t *e = &M->l[M->nl++];
    memset(e, 0, sizeof *e);
    str_copy(e->file, ve->name, sizeof e->file);
    e->size = (uint32_t)ve->size;
    char p[VFS_PATH_MAX];
    mail_path(p, sizeof p, folder_dirs[folder], ve->name);
    char h[2048];
    long n = vfs_read_all(p, h, sizeof h - 1);
    if (n > 0) {
        h[n] = 0;
        entry_from_headers(e, h, (size_t)n);
        char to[200];
        if (mime_header(h, (size_t)n, "To", to, sizeof to)) {    /* what we wrote: show who it is for */
            char name[48];
            mime_from_name(to, name, sizeof name);
            snprintf(e->from, sizeof e->from, "To %s", name);
        }
    }
    add_flag(e, 'S');
}

static int cmp_date(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    return x->date < y->date ? -1 : x->date > y->date;
}

/* what the list shows */
static entry_t *shown(int *n)
{
    *n = folder == F_INBOX ? M->n : M->nl;
    return folder == F_INBOX ? M->e : M->l;
}

static void load_folder(void)
{
    if (folder != F_INBOX) {
        M->nl = 0;
        char d[VFS_PATH_MAX];
        mail_path(d, sizeof d, folder_dirs[folder], NULL);
        vfs_mkdirs(d);
        vfs_list(d, local_add, NULL);
        qsort(M->l, (size_t)M->nl, sizeof M->l[0], cmp_date);
    }
    int n;
    shown(&n);
    list.count = n;
    list.sel = n ? 0 : -1;
    list.top = 0;
}

static void entry_path(int i, char *out, size_t n)
{
    if (folder == F_INBOX)
        cache_file(out, n, M->e[i].uid);
    else
        mail_path(out, n, folder_dirs[folder], M->l[i].file);
}

/* ---------- IMAP ---------- */

enum { I_OFF, I_CONNECT, I_GREETING, I_LOGIN, I_SELECT, I_READY, I_CMD, I_LOGOUT };
enum { OP_NONE, OP_HEADERS, OP_FLAGS, OP_BODY, OP_STORE_SEEN, OP_STORE_DEL, OP_EXPUNGE };

static int ist = I_OFF, iop = OP_NONE, itag;
static bool want_sync, want_push;
static uint32_t want_body;          /* a UID to download, 0 none */
static uint32_t idle_since;
static char ierr[120];
/* the FETCH being read */
static struct {
    uint32_t uid, size;
    char flags[64];
    char hdr[1500];
    size_t hdr_len;
    bool in_fetch;
} fx;
static size_t lit_left;
static int lit_kind;                /* 1 header, 2 body */
static vfile_t *body_file;
static size_t body_written;
static uint8_t *present;            /* OP_FLAGS: which known UIDs the server still has */

static void imap_send(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void imap_send(const char *fmt, ...)
{
    char t[600];
    int k = snprintf(t, sizeof t, "a%d ", ++itag);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t + k, sizeof t - (size_t)k - 2, fmt, ap);
    va_end(ap);
    str_cat(t, "\r\n", sizeof t);
    stream_write(M->imap, t, strlen(t));
}

/* an IMAP quoted string */
static void quote(const char *s, char *out, size_t n)
{
    size_t o = 0;
    out[o++] = '"';
    for (; *s && o + 3 < n; s++) {
        if (*s == '"' || *s == '\\')
            out[o++] = '\\';
        out[o++] = *s;
    }
    out[o++] = '"';
    out[o] = 0;
}

static void imap_fail(const char *why)
{
    str_copy(ierr, why, sizeof ierr);
    snprintf(sync_note, sizeof sync_note, "Not synced: %s", why);
    stream_close(M->imap);
    if (body_file) {
        vf_close(body_file);
        body_file = NULL;
    }
    ist = I_OFF;
    iop = OP_NONE;
    want_sync = want_push = false;
    want_body = 0;
    app_redraw();
}

static void imap_start(void)
{
    if (ist != I_OFF || !account_ready())
        return;
    char host[96];
    int port;
    host_port("mail_imap", "", host, sizeof host, &port, 993);
    if (!*host) {
        imap_fail("no IMAP server set (F9)");
        return;
    }
    net_need(NET_MAIL, true);
    ierr[0] = 0;
    itag = 0;
    str_copy(sync_note, "Connecting...", sizeof sync_note);
    ist = I_CONNECT;
    if (!stream_connect(M->imap, host, port, port == 143 ? TLS_NONE : TLS_VERIFY))
        imap_fail(stream_error(M->imap));
}

static uint32_t num_after(const char *s, const char *key)
{
    const char *p = str_istr(s, key);
    return p ? (uint32_t)strtoul(p + strlen(key), NULL, 10) : 0;
}

/* reads UID / RFC822.SIZE / FLAGS from a FETCH line into fx */
static void fetch_items(const char *s)
{
    uint32_t u = num_after(s, "UID ");
    if (u)
        fx.uid = u;
    uint32_t z = num_after(s, "RFC822.SIZE ");
    if (z)
        fx.size = z;
    const char *f = str_istr(s, "FLAGS (");
    if (f) {
        f += 7;
        const char *e = strchr(f, ')');
        size_t n = e ? (size_t)(e - f) : strlen(f);
        n = MIN(n, sizeof fx.flags - 1);
        memcpy(fx.flags, f, n);
        fx.flags[n] = 0;
        fx.flags[n] = 0;
        if (!fx.flags[0])
            str_copy(fx.flags, " ", sizeof fx.flags);   /* known: no flags */
    }
}

static void fetch_done(void)
{
    fx.in_fetch = false;
    if (!fx.uid)
        return;
    if (iop == OP_HEADERS && fx.hdr_len) {
        if (M->n && fx.uid <= M->e[M->n - 1].uid && find_uid(fx.uid) < 0)
            return;                             /* "n:*" answers with the last message when none is newer */
        entry_t *e = index_add(fx.uid);
        fx.hdr[fx.hdr_len] = 0;
        entry_from_headers(e, fx.hdr, fx.hdr_len);
        e->size = fx.size;
        if (str_istr(fx.flags, "\\Seen"))
            add_flag(e, 'S');
        if (str_istr(fx.flags, "\\Answered"))
            add_flag(e, 'A');
    } else if (iop == OP_FLAGS) {
        int i = find_uid(fx.uid);
        if (i >= 0) {
            present[i] = 1;
            entry_t *e = &M->e[i];
            if (fx.flags[0]) {
                if (str_istr(fx.flags, "\\Seen"))
                    add_flag(e, 'S');
                else if (!has_flag(e, 's'))
                    del_flag(e, 'S');      /* marked unread elsewhere */
                if (str_istr(fx.flags, "\\Answered"))
                    add_flag(e, 'A');
            }
            index_dirty = true;
        }
    }
}

static void imap_line(char *line)
{
    size_t n = strlen(line);
    /* a literal follows: {n} at the end */
    if (n && line[n - 1] == '}') {
        char *br = strrchr(line, '{');
        if (br) {
            lit_left = strtoul(br + 1, NULL, 10);
            *br = 0;
            if (str_starts(line, "* ") && str_istr(line, " FETCH ")) {
                if (!fx.in_fetch) {
                    memset(&fx, 0, sizeof fx);
                    fx.in_fetch = true;
                }
                fetch_items(line);
            }
            lit_kind = iop == OP_BODY ? 2 : 1;
            if (lit_kind == 2 && !body_file) {
                char p[VFS_PATH_MAX];
                char d[VFS_PATH_MAX];
                mail_path(d, sizeof d, "inbox", NULL);
                vfs_mkdirs(d);
                cache_file(p, sizeof p, want_body);
                body_file = vfs_create(p);
                body_written = 0;
            }
            return;
        }
    }
    if (str_starts(line, "* ")) {
        if (str_istr(line, " FETCH ")) {
            if (!fx.in_fetch) {
                memset(&fx, 0, sizeof fx);
                fx.in_fetch = true;
            }
            fetch_items(line);
            fetch_done();
        } else if (fx.in_fetch) {
            fetch_items(line);
            fetch_done();
        } else if (str_istr(line, "[UIDVALIDITY ")) {
            uint32_t v = num_after(line, "[UIDVALIDITY ");
            if (uidvalidity && v != uidvalidity)
                index_clear();
            uidvalidity = v;
        } else if (str_istr(line, "[UIDNEXT "))
            uidnext = num_after(line, "[UIDNEXT ");
        return;
    }
    if (fx.in_fetch && line[0] != 'a') {       /* the rest of a FETCH after a literal: " UID 5)" */
        fetch_items(line);
        fetch_done();
        return;
    }
    /* a tagged answer to our last command */
    char tag[12];
    snprintf(tag, sizeof tag, "a%d ", itag);
    if (!str_starts(line, tag)) {
        if (ist == I_GREETING && str_starts(line, "* OK"))
            ;
        return;
    }
    bool ok = str_starts(line + strlen(tag), "OK");
    const char *why = line + strlen(tag);
    switch (ist) {
    case I_LOGIN:
        if (!ok) {
            imap_fail(str_istr(why, "AUTH") || str_istr(why, "LOGIN") || str_istr(why, "credential") ||
                              str_istr(why, "password")
                          ? "the server refused the user name or password (F9)"
                          : why);
            return;
        }
        ist = I_SELECT;
        imap_send("SELECT INBOX");
        break;
    case I_SELECT:
        if (!ok) {
            imap_fail(why);
            return;
        }
        ist = I_READY;
        break;
    case I_CMD:
        if (iop == OP_BODY && body_file) {
            bool good = ok && body_written > 0;
            char p[VFS_PATH_MAX];
            cache_file(p, sizeof p, want_body);
            vfs_commit(body_file, p, good);
            body_file = NULL;
            uint32_t uid = want_body;
            want_body = 0;
            int i = find_uid(uid);
            if (screen == SCR_VIEW && folder == F_INBOX && viewing >= 0 && i == viewing)
                open_view_again();
        } else if (iop == OP_BODY) {
            want_body = 0;
            if (screen == SCR_VIEW)
                app_status("The message is no longer on the server");
        } else if (iop == OP_FLAGS) {
            /* gone from the server: gone here */
            for (int i = M->n - 1; i >= 0; i--)
                if (!present[i])
                    index_remove(i);
        } else if (iop == OP_STORE_SEEN && ok) {
            for (int i = 0; i < M->n; i++)
                del_flag(&M->e[i], 's');
            index_dirty = true;
        } else if (iop == OP_STORE_DEL && ok) {
            for (int i = 0; i < M->n; i++)
                if (has_flag(&M->e[i], 'd')) {
                    del_flag(&M->e[i], 'd');
                    add_flag(&M->e[i], 'X');    /* flagged on the server: expunge next */
                }
            index_dirty = true;
        } else if (iop == OP_EXPUNGE && ok) {
            for (int i = M->n - 1; i >= 0; i--)
                if (has_flag(&M->e[i], 'X'))
                    index_remove(i);
        }
        iop = OP_NONE;
        ist = I_READY;
        app_redraw();
        break;
    case I_LOGOUT:
        stream_close(M->imap);
        ist = I_OFF;
        break;
    default:
        break;
    }
}

static void imap_body_bytes(const char *b, size_t n)
{
    if (lit_kind == 1) {
        size_t room = sizeof fx.hdr - 1 - fx.hdr_len;
        size_t k = MIN(n, room);
        memcpy(fx.hdr + fx.hdr_len, b, k);
        fx.hdr_len += k;
    } else if (body_file && body_written < RAW_MAX) {
        size_t k = MIN(n, RAW_MAX - body_written);
        vf_write(body_file, b, k);
        body_written += k;
    }
}

/* the next thing to ask, when the session is ready */
static void imap_next(void)
{
    char uids[480];
    if (want_body) {
        iop = OP_BODY;
        ist = I_CMD;
        imap_send("UID FETCH %lu BODY.PEEK[]<0.%d>", (unsigned long)want_body, RAW_MAX);
        return;
    }
    if (want_sync) {
        /* new messages first, then the flags of the ones we have, then local changes */
        static int stage;
        if (iop == OP_NONE && stage == 0) {
            uint32_t from = M->n ? M->e[M->n - 1].uid + 1 : (uidnext > FIRST_SYNC ? uidnext - FIRST_SYNC : 1);
            stage = 1;
            if (!uidnext || from < uidnext) {
                iop = OP_HEADERS;
                ist = I_CMD;
                imap_send("UID FETCH %lu:* (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER.FIELDS (FROM SUBJECT DATE)])",
                          (unsigned long)from);
                return;
            }
        }
        if (stage == 1) {
            stage = 2;
            if (M->n) {
                memset(present, 0, MAXMSG);
                iop = OP_FLAGS;
                ist = I_CMD;
                imap_send("UID FETCH %lu:%lu (UID FLAGS)", (unsigned long)M->e[0].uid, (unsigned long)M->e[M->n - 1].uid);
                return;
            }
        }
        stage = 0;
        want_sync = false;
        want_push = true;
        char t[8];
        fmt_time(t, sizeof t, local_now());
        snprintf(sync_note, sizeof sync_note, "Synced %s", local_now() > 86400 ? t : "");
        index_save();
        app_redraw();
    }
    if (want_push) {
        for (int pass = 0; pass < 2; pass++) {
            char f = pass ? 'd' : 's';
            size_t o = 0;
            for (int i = 0; i < M->n && o + 12 < sizeof uids; i++)
                if (has_flag(&M->e[i], f))
                    o += (size_t)snprintf(uids + o, sizeof uids - o, "%s%lu", o ? "," : "", (unsigned long)M->e[i].uid);
            if (o) {
                iop = pass ? OP_STORE_DEL : OP_STORE_SEEN;
                ist = I_CMD;
                imap_send("UID STORE %s +FLAGS.SILENT (%s)", uids, pass ? "\\Deleted" : "\\Seen");
                return;
            }
        }
        for (int i = 0; i < M->n; i++)
            if (has_flag(&M->e[i], 'X')) {
                iop = OP_EXPUNGE;
                ist = I_CMD;
                imap_send("EXPUNGE");
                return;
            }
        want_push = false;
        return;
    }
}

static void imap_poll(void)
{
    if (ist == I_OFF)
        return;
    stream_poll(M->imap);
    stream_state_t st = stream_state(M->imap);
    if (st == STREAM_ERROR) {
        imap_fail(stream_error(M->imap));
        return;
    }
    if (st == STREAM_CLOSED) {
        stream_close(M->imap);
        if (ist != I_LOGOUT && ist != I_READY)
            imap_fail("the server closed the connection");
        ist = I_OFF;
        return;
    }
    if (st != STREAM_OPEN)
        return;
    if (ist == I_CONNECT)
        ist = I_GREETING;
    char buf[1200];
    for (int k = 0; k < 64; k++) {
        if (lit_left) {
            int r = stream_read(M->imap, buf, MIN(lit_left, sizeof buf));
            if (r <= 0)
                break;
            imap_body_bytes(buf, (size_t)r);
            lit_left -= (size_t)r;
            continue;
        }
        if (stream_gets(M->imap, buf, sizeof buf) < 0)
            break;
        if (ist == I_GREETING) {
            if (!str_starts(buf, "* OK") && !str_starts(buf, "* PREAUTH")) {
                imap_fail("not an IMAP server");
                return;
            }
            char u[200], pw[200];
            const char *user = cfg_get("mail_user", "");
            quote(*user ? user : cfg_get("mail_address", ""), u, sizeof u);
            quote(cfg_get("mail_pass", ""), pw, sizeof pw);
            ist = I_LOGIN;
            imap_send("LOGIN %s %s", u, pw);
            continue;
        }
        imap_line(buf);
        if (ist == I_OFF)
            return;
    }
    if (ist == I_READY) {
        if (want_body || want_sync || want_push) {
            idle_since = sys_ms();
            imap_next();
        } else if (sys_ms() - idle_since > 120000) {   /* quiet for 2 minutes: sign off */
            ist = I_LOGOUT;
            imap_send("LOGOUT");
        }
    }
}

/* ---------- SMTP: sends the outbox ---------- */

enum { S_OFF, S_CONNECT, S_GREET, S_EHLO, S_STARTTLS, S_TLS, S_AUTH, S_MAIL, S_RCPT, S_DATA, S_BODY, S_DOT, S_QUIT };
static int sst = S_OFF, rcpt_i, nrcpt;
static char rcpts[16][128];
static char out_file[32];
static vfile_t *out_f;
static bool smtp_tls_on, smtp_can_starttls, smtp_sent_any;
static char serr[120];

static void smtp_send(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void smtp_send(const char *fmt, ...)
{
    char t[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t - 2, fmt, ap);
    va_end(ap);
    str_cat(t, "\r\n", sizeof t);
    stream_write(M->smtp, t, strlen(t));
}

static void smtp_stop(const char *why)
{
    if (out_f) {
        vf_close(out_f);
        out_f = NULL;
    }
    stream_close(M->smtp);
    sst = S_OFF;
    if (why) {
        str_copy(serr, why, sizeof serr);
        char m[160];
        snprintf(m, sizeof m, "Not sent (it waits in the outbox): %s", why);
        app_status(m);
    } else if (smtp_sent_any)
        app_status("Sent");
    if (folder == F_OUTBOX || folder == F_SENT)
        load_folder();
    app_redraw();
}

static void first_outbox(const vfs_entry_t *e, void *ctx)
{
    (void)ctx;
    if (!out_file[0] && !e->dir && str_ends(e->name, ".eml"))
        str_copy(out_file, e->name, sizeof out_file);
}

/* the next message in the outbox: its recipients; false if none */
static bool smtp_next_message(void)
{
    out_file[0] = 0;
    char d[VFS_PATH_MAX];
    mail_path(d, sizeof d, "outbox", NULL);
    vfs_list(d, first_outbox, NULL);
    if (!out_file[0])
        return false;
    char p[VFS_PATH_MAX], h[4096];
    mail_path(p, sizeof p, "outbox", out_file);
    long n = vfs_read_all(p, h, sizeof h - 1);
    if (n <= 0)
        return false;
    h[n] = 0;
    nrcpt = 0;
    static const char *const fields[] = {"To", "Cc", "Bcc"};
    for (int k = 0; k < 3; k++) {
        char v[1000];
        if (mime_header(h, (size_t)n, fields[k], v, sizeof v))
            nrcpt += mime_addresses(v, rcpts + nrcpt, 16 - nrcpt);
    }
    return nrcpt > 0;
}

static void smtp_start(void)
{
    if (sst != S_OFF || !account_ready() || !smtp_next_message())
        return;
    char host[96];
    int port;
    host_port("mail_smtp", "", host, sizeof host, &port, 465);
    if (!*host) {
        smtp_stop("no SMTP server set (F9)");
        return;
    }
    net_need(NET_MAIL, true);
    smtp_sent_any = false;
    smtp_tls_on = port == 465;
    sst = S_CONNECT;
    app_status("Sending...");
    if (!stream_connect(M->smtp, host, port, smtp_tls_on ? TLS_VERIFY : TLS_NONE))
        smtp_stop(stream_error(M->smtp));
}

static void smtp_body(void)
{
    /* the message, line by line, dot-stuffed, as the queue has room */
    char line[1004];
    while (out_f) {
        long pos = vf_tell(out_f);
        int n = vf_gets(out_f, line + 1, 999);
        if (n < 0) {
            vf_close(out_f);
            out_f = NULL;
            sst = S_DOT;
            smtp_send(".");
            return;
        }
        char *start = line + 1;
        if (*start == '.') {                    /* dot-stuffing */
            start = line;
            line[0] = '.';
        }
        size_t l = strlen(start);
        start[l] = '\r';
        start[l + 1] = '\n';
        if (stream_write(M->smtp, start, l + 2) < 0) {
            vf_seek(out_f, pos);                /* the queue is full: this line again later */
            return;
        }
    }
}

static void smtp_reply(int code, const char *text)
{
    switch (sst) {
    case S_GREET:
        if (code != 220) {
            smtp_stop(text);
            return;
        }
        sst = S_EHLO;
        smtp_can_starttls = false;
        smtp_send("EHLO pico-comp");
        break;
    case S_EHLO:
        if (code != 250) {
            smtp_stop(text);
            return;
        }
        if (!smtp_tls_on) {
            if (!smtp_can_starttls) {
                smtp_stop("the server offers no secure connection");
                return;
            }
            sst = S_STARTTLS;
            smtp_send("STARTTLS");
            return;
        }
        {
            const char *u = cfg_get("mail_user", "");
            if (!*u)
                u = cfg_get("mail_address", "");
            const char *pw = cfg_get("mail_pass", "");
            char raw[300], enc[420];
            size_t ul = strlen(u), pl = strlen(pw);
            if (ul + pl + 2 > sizeof raw) {
                smtp_stop("the user name or password is too long");
                return;
            }
            raw[0] = 0;
            memcpy(raw + 1, u, ul);
            raw[1 + ul] = 0;
            memcpy(raw + 2 + ul, pw, pl);
            base64_encode(raw, ul + pl + 2, enc, sizeof enc);
            sst = S_AUTH;
            smtp_send("AUTH PLAIN %s", enc);
        }
        break;
    case S_STARTTLS:
        if (code != 220) {
            smtp_stop(text);
            return;
        }
        if (!stream_starttls(M->smtp, TLS_VERIFY)) {
            smtp_stop(stream_error(M->smtp));
            return;
        }
        smtp_tls_on = true;
        sst = S_TLS;
        break;
    case S_AUTH:
        if (code != 235) {
            smtp_stop(code == 535 || code == 534 ? "the server refused the user name or password (F9)" : text);
            return;
        }
        /* fall through: the first message */
    case S_QUIT + 1: {
        sst = S_MAIL;
        smtp_send("MAIL FROM:<%s>", cfg_get("mail_address", ""));
        rcpt_i = 0;
        break;
    }
    case S_MAIL:
        if (code != 250) {
            smtp_stop(text);
            return;
        }
        sst = S_RCPT;
        smtp_send("RCPT TO:<%s>", rcpts[rcpt_i++]);
        break;
    case S_RCPT:
        if (code != 250 && code != 251) {
            char m[200];
            snprintf(m, sizeof m, "%s was refused: %s", rcpts[rcpt_i - 1], text);
            smtp_stop(m);
            return;
        }
        if (rcpt_i < nrcpt)
            smtp_send("RCPT TO:<%s>", rcpts[rcpt_i++]);
        else {
            sst = S_DATA;
            smtp_send("DATA");
        }
        break;
    case S_DATA: {
        if (code != 354) {
            smtp_stop(text);
            return;
        }
        char p[VFS_PATH_MAX];
        mail_path(p, sizeof p, "outbox", out_file);
        out_f = vf_open(p, "r");
        if (!out_f) {
            smtp_stop("the message file could not be read");
            return;
        }
        sst = S_BODY;
        smtp_body();
        break;
    }
    case S_DOT: {
        if (code != 250) {
            smtp_stop(text);
            return;
        }
        /* sent: outbox -> sent */
        char from[VFS_PATH_MAX], to[VFS_PATH_MAX], d[VFS_PATH_MAX];
        mail_path(from, sizeof from, "outbox", out_file);
        mail_path(d, sizeof d, "sent", NULL);
        vfs_mkdirs(d);
        mail_path(to, sizeof to, "sent", out_file);
        vfs_rename(from, to);
        smtp_sent_any = true;
        if (smtp_next_message()) {
            sst = S_MAIL;
            smtp_send("RSET");
            sst = S_QUIT + 1;                  /* RSET's 250 starts the next message */
        } else {
            sst = S_QUIT;
            smtp_send("QUIT");
        }
        break;
    }
    case S_QUIT:
        smtp_stop(NULL);
        break;
    default:
        break;
    }
}

static void smtp_poll(void)
{
    if (sst == S_OFF)
        return;
    stream_poll(M->smtp);
    stream_state_t st = stream_state(M->smtp);
    if (st == STREAM_ERROR) {
        smtp_stop(stream_error(M->smtp));
        return;
    }
    if (st == STREAM_CLOSED) {
        if (sst == S_QUIT)
            smtp_stop(NULL);
        else
            smtp_stop("the server closed the connection");
        return;
    }
    if (st != STREAM_OPEN)
        return;
    if (sst == S_CONNECT)
        sst = S_GREET;
    if (sst == S_TLS) {                         /* the secure connection is up: introduce ourselves again */
        sst = S_EHLO;
        smtp_send("EHLO pico-comp");
        return;
    }
    if (sst == S_BODY) {
        smtp_body();
        return;
    }
    char line[600];
    for (int k = 0; k < 32 && sst != S_OFF; k++) {
        if (stream_gets(M->smtp, line, sizeof line) < 0)
            break;
        if (sst == S_EHLO && (str_istr(line, "STARTTLS")))
            smtp_can_starttls = true;
        if (strlen(line) >= 4 && line[3] == '-')
            continue;                           /* more lines of the same reply */
        smtp_reply(atoi(line), line + (strlen(line) > 4 ? 4 : strlen(line)));
        if (sst == S_TLS || sst == S_BODY)
            break;
    }
}

static void mail_poll(void)
{
    imap_poll();
    smtp_poll();
    if (ist == I_OFF && sst == S_OFF)
        net_need(NET_MAIL, false);
}

static void sync_now(void)
{
    if (!account_ready()) {
        app_status("Set up the account first (F9)");
        return;
    }
    want_sync = true;
    want_push = true;
    if (ist == I_OFF)
        imap_start();
    smtp_start();
}

/* ---------- viewing ---------- */

static void layout_view(void)
{
    M->nvlines = 0;
    int w = TERM_COLS - 2;
    const char *t = M->big + RAW_MAX;
    size_t i = 0, n = M->text_len;
    while (i <= n && M->nvlines < (int)COUNT(M->vlines)) {
        size_t e = i;
        while (e < n && t[e] != '\n')
            e++;
        size_t len = e - i;
        if (!len)
            M->vlines[M->nvlines++] = (int)i;
        while (len && M->nvlines < (int)COUNT(M->vlines)) {
            size_t take = len;
            if (len > (size_t)w) {
                take = (size_t)w;
                while (take && t[i + take] != ' ')
                    take--;
                if (!take)
                    take = (size_t)w;
            }
            M->vlines[M->nvlines++] = (int)i;
            i += take;
            len -= take;
            while (len && t[i] == ' ') {
                i++;
                len--;
            }
        }
        i = e + 1;
    }
}

static void load_view(const char *path)
{
    char *raw = M->big;
    long n = vfs_read_all(path, raw, RAW_MAX);
    if (n < 0)
        n = 0;
    raw[n < RAW_MAX ? n : RAW_MAX - 1] = 0;
    char v[400];
    M->vfrom[0] = M->vto[0] = M->vsubj[0] = M->vdate[0] = M->vcc[0] = 0;
    if (mime_header(raw, (size_t)n, "From", v, sizeof v))
        mime_decode_words(v, M->vfrom, sizeof M->vfrom);
    if (mime_header(raw, (size_t)n, "To", v, sizeof v))
        mime_decode_words(v, M->vto, sizeof M->vto);
    if (mime_header(raw, (size_t)n, "Cc", v, sizeof v))
        mime_decode_words(v, M->vcc, sizeof M->vcc);
    if (mime_header(raw, (size_t)n, "Subject", v, sizeof v))
        mime_decode_words(v, M->vsubj, sizeof M->vsubj);
    mime_header(raw, (size_t)n, "Message-ID", M->vmsgid, sizeof M->vmsgid);
    mime_header(raw, (size_t)n, "References", M->vrefs, sizeof M->vrefs);
    mime_header(raw, (size_t)n, "Reply-To", M->vreply, sizeof M->vreply);
    if (mime_header(raw, (size_t)n, "Date", v, sizeof v)) {
        time_t t = mime_parse_date(v);
        if (t) {
            time_t lt = t + (local_now() - sys_time());
            char d[16], h[8];
            fmt_date(d, sizeof d, lt);
            fmt_time(h, sizeof h, lt);
            snprintf(M->vdate, sizeof M->vdate, "%s %s", d, h);
        } else
            str_copy(M->vdate, v, sizeof M->vdate);
    }
    M->text_len = mime_text(raw, (size_t)n, M->big + RAW_MAX, TEXT_MAX, M->vattach, sizeof M->vattach);
    layout_view();
    vtop = 0;
}

static void open_view_again(void)
{
    if (viewing < 0)
        return;
    entry_path(viewing, view_path, sizeof view_path);
    load_view(view_path);
    app_redraw();
}

static void open_entry(int i)
{
    viewing = i;
    screen = SCR_VIEW;
    entry_path(i, view_path, sizeof view_path);
    vfs_entry_t st;
    if (vfs_stat(view_path, &st) == 0) {
        load_view(view_path);
    } else {
        int cnt;
        entry_t *all = shown(&cnt);
        M->text_len = 0;
        M->nvlines = 0;
        str_copy(M->vsubj, all[i].subj, sizeof M->vsubj);
        str_copy(M->vfrom, all[i].from, sizeof M->vfrom);
        M->vto[0] = M->vdate[0] = M->vattach[0] = M->vcc[0] = 0;
        if (folder == F_INBOX && account_ready()) {
            want_body = M->e[i].uid;
            if (ist == I_OFF)
                imap_start();
        }
    }
    if (folder == F_INBOX && !has_flag(&M->e[i], 'S')) {
        add_flag(&M->e[i], 'S');
        add_flag(&M->e[i], 's');
        want_push = true;
        index_dirty = true;
    }
    app_redraw();
}

/* ---------- composing ---------- */

static void compose(const char *to, const char *cc, const char *subject, const char *body)
{
    screen = SCR_COMPOSE;
    input_set(&M->to, to ? to : "");
    input_set(&M->cc, cc ? cc : "");
    input_set(&M->subj, subject ? subject : "");
    te_init(&M->te, M->big, RAW_MAX);
    if (body)
        te_set_text(&M->te, body, strlen(body));
    M->te.modified = false;
    field = to && *to ? 3 : 0;
    app_redraw();
}

static void reply(bool all, bool forward)
{
    char subj[220], to[400] = "", cc[400] = "";
    const char *pfx = forward ? "Fwd: " : "Re: ";
    snprintf(subj, sizeof subj, "%s%s", str_starts(M->vsubj, pfx) || (!forward && str_starts(M->vsubj, "RE: ")) ? "" : pfx,
             M->vsubj);
    if (!forward) {
        str_copy(to, M->vreply[0] ? M->vreply : M->vfrom, sizeof to);
        if (all) {
            snprintf(cc, sizeof cc, "%s%s%s", M->vto, M->vcc[0] ? ", " : "", M->vcc);
            /* not ourselves */
            char addrs[16][128];
            int n = mime_addresses(cc, addrs, 16);
            cc[0] = 0;
            for (int k = 0; k < n; k++)
                if (!str_iequal(addrs[k], cfg_get("mail_address", ""))) {
                    if (cc[0])
                        str_cat(cc, ", ", sizeof cc);
                    str_cat(cc, addrs[k], sizeof cc);
                }
        }
        str_copy(M->reply_id, M->vmsgid, sizeof M->reply_id);
        snprintf(M->references, sizeof M->references, "%s%s%s", M->vrefs, M->vrefs[0] ? " " : "", M->vmsgid);
        M->reply_uid = folder == F_INBOX && viewing >= 0 ? (int)M->e[viewing].uid : 0;
    } else {
        M->reply_id[0] = M->references[0] = 0;
        M->reply_uid = 0;
    }
    /* the quoted text, built in the editor's half of the buffer from the text half */
    char *q = M->big;
    size_t o = 0, cap = RAW_MAX - 1;
    if (forward)
        o += (size_t)snprintf(q, cap, "\n\n---------- Forwarded message ----------\nFrom: %s\nDate: %s\nSubject: %s\nTo: %s\n\n",
                              M->vfrom, M->vdate, M->vsubj, M->vto);
    else
        o += (size_t)snprintf(q, cap, "\n\nOn %s, %s wrote:\n", M->vdate, M->vfrom);
    const char *t = M->big + RAW_MAX;
    bool bol = true;
    for (size_t i = 0; i < M->text_len && o + 3 < cap; i++) {
        if (bol && !forward) {
            q[o++] = '>';
            if (t[i] != '>' && t[i] != '\n')
                q[o++] = ' ';
        }
        q[o++] = t[i];
        bol = t[i] == '\n';
    }
    q[o] = 0;
    screen = SCR_COMPOSE;
    input_set(&M->to, to);
    input_set(&M->cc, cc);
    input_set(&M->subj, subj);
    te_init(&M->te, M->big, RAW_MAX);
    /* te_init may clear the buffer: set the text from a copy in the text half */
    memmove(M->big + RAW_MAX, q, o + 1);
    te_set_text(&M->te, M->big + RAW_MAX, o);
    M->te.modified = false;
    field = forward ? 0 : 3;
    app_redraw();
}

/* writes the message being composed to dir as a ready-to-send .eml; false on failure */
static bool write_eml(const char *dir)
{
    char d[VFS_PATH_MAX], p[VFS_PATH_MAX], name[32];
    mail_path(d, sizeof d, dir, NULL);
    vfs_mkdirs(d);
    uint32_t r;
    sys_random(&r, sizeof r);
    snprintf(name, sizeof name, "%08lx%04lx.eml", (unsigned long)sys_time(), (unsigned long)(r & 0xFFFF));
    mail_path(p, sizeof p, dir, name);
    vfile_t *f = vfs_create(p);
    if (!f)
        return false;
    char hv[700], date[48], enc[400];
    bool ok = true;
    const char *nm = cfg_get("mail_name", "");
    mime_encode_word(nm, enc, sizeof enc);
    if (*nm)
        ok &= vf_printf(f, "From: %s <%s>\r\n", enc, cfg_get("mail_address", "")) >= 0;
    else
        ok &= vf_printf(f, "From: %s\r\n", cfg_get("mail_address", "")) >= 0;
    cp437_to_utf8(M->to.buf, strlen(M->to.buf), hv, sizeof hv);
    ok &= vf_printf(f, "To: %s\r\n", hv) >= 0;
    if (M->cc.len) {
        cp437_to_utf8(M->cc.buf, strlen(M->cc.buf), hv, sizeof hv);
        ok &= vf_printf(f, "Cc: %s\r\n", hv) >= 0;
    }
    mime_encode_word(M->subj.buf, enc, sizeof enc);
    ok &= vf_printf(f, "Subject: %s\r\n", enc) >= 0;
    time_t now = sys_time();
    mime_format_date(now, (int)((local_now() - now) / 60), date, sizeof date);
    ok &= vf_printf(f, "Date: %s\r\n", date) >= 0;
    const char *addr = cfg_get("mail_address", "");
    const char *at = strchr(addr, '@');
    ok &= vf_printf(f, "Message-ID: <%s.%08lx@%s>\r\n", name, (unsigned long)r, at ? at + 1 : "pico-comp") >= 0;
    if (M->reply_id[0])
        ok &= vf_printf(f, "In-Reply-To: %s\r\nReferences: %s\r\n", M->reply_id, M->references) >= 0;
    ok &= vf_printf(f, "MIME-Version: 1.0\r\nContent-Type: text/plain; charset=UTF-8; format=flowed\r\n"
                       "Content-Transfer-Encoding: 8bit\r\nUser-Agent: Pico-COMP Mail\r\n\r\n") >= 0;
    /* the body: UTF-8, CRLF, long lines wrapped at 72 with a trailing space (format=flowed) */
    const char *t = te_text(&M->te);
    size_t n = strlen(t);
    for (size_t i = 0; ok && i <= n;) {
        size_t e = i;
        while (e < n && t[e] != '\n')
            e++;
        size_t len = e - i;
        do {
            size_t take = len;
            if (len > 72) {
                take = 72;
                while (take > 20 && t[i + take - 1] != ' ')
                    take--;
                if (take <= 20)
                    take = 72;
            }
            char seg[260], u[800];
            size_t sl = MIN(take, sizeof seg - 1);
            memcpy(seg, t + i, sl);
            seg[sl] = 0;
            size_t ul = cp437_to_utf8(seg, sl, u, sizeof u);
            /* space-stuffing (RFC 3676) */
            bool stuff = u[0] == ' ' || str_starts(u, "From ");
            ok &= vf_printf(f, "%s%.*s\r\n", stuff ? " " : "", (int)ul, u) >= 0;
            i += take;
            len -= take;
        } while (len && ok);
        i = e + 1;
    }
    return vfs_commit(f, p, ok) == 0 && ok;
}

static void send_now(void)
{
    char a[16][128];
    if (!M->to.len || mime_addresses(M->to.buf, a, 16) == 0) {
        app_status("Who is it to? (an address like name@example.org)");
        field = 0;
        return;
    }
    if (!account_ready()) {
        app_status("Set up the account first (F9)");
        return;
    }
    if (!write_eml("outbox")) {
        app_status("Could not write the message");
        return;
    }
    if (M->reply_uid) {
        int i = find_uid((uint32_t)M->reply_uid);
        if (i >= 0) {
            add_flag(&M->e[i], 'A');
            index_dirty = true;
        }
    }
    screen = SCR_LIST;
    load_folder();
    smtp_start();
    app_redraw();
}

static void draft_cb(int choice, void *ctx)
{
    (void)ctx;
    if (choice < 0)
        return;
    if (choice == 0) {
        app_status(write_eml("drafts") ? "Saved in Drafts" : "Could not save the draft");
    }
    if (choice <= 1) {
        screen = SCR_LIST;
        load_folder();
        app_redraw();
    }
}

/* ---------- the address book ---------- */

static char picks[24][160];
static int npicks;

static void pick_cb(int i, void *ctx)
{
    (void)ctx;
    if (i < 0)
        return;
    ui_input_t *in = field == 1 ? &M->cc : &M->to;
    /* replace the part after the last comma with the choice */
    char t[256];
    str_copy(t, in->buf, sizeof t);
    char *c = strrchr(t, ',');
    if (c)
        c[1] = 0, str_cat(t, " ", sizeof t);
    else
        t[0] = 0;
    str_cat(t, picks[i], sizeof t);
    str_cat(t, ", ", sizeof t);
    input_set(in, t);
    app_redraw();
}

static void address_book(void)
{
    ui_input_t *in = field == 1 ? &M->cc : &M->to;
    const char *part = strrchr(in->buf, ',');
    char want[64];
    str_copy(want, part ? part + 1 : in->buf, sizeof want);
    str_trim(want);
    npicks = 0;
    vfile_t *f = vf_open(HOME "/contacts.db", "r");
    if (!f) {
        app_status("The address book (Cards, contacts.db) is empty");
        return;
    }
    char line[300], name[80] = "", email[128] = "";
    for (;;) {
        int r = vf_gets(f, line, sizeof line);
        if (r < 0 || !line[0]) {
            if (*email && npicks < (int)COUNT(picks) && (!*want || str_istr(name, want) || str_istr(email, want))) {
                if (*name)
                    snprintf(picks[npicks], sizeof picks[0], "%s <%s>", name, email);
                else
                    str_copy(picks[npicks], email, sizeof picks[0]);
                npicks++;
            }
            name[0] = email[0] = 0;
            if (r < 0)
                break;
            continue;
        }
        if (str_starts(line, "Name:"))
            str_copy(name, str_trim(line + 5), sizeof name);
        else if (str_starts(line, "Email:"))
            str_copy(email, str_trim(line + 6), sizeof email);
    }
    vf_close(f);
    if (!npicks) {
        app_status(*want ? "Nobody by that name in the address book" : "No e-mail addresses in the address book");
        return;
    }
    static const char *items[COUNT(picks)];      /* the dialog keeps the array */
    for (int i = 0; i < npicks; i++)
        items[i] = picks[i];
    ui_choose("Address book", items, npicks, 0, pick_cb, NULL);
}

/* ---------- account set-up ---------- */

static int setup_step;
static void setup_next(void);

static void guess_servers(const char *addr)
{
    static const struct {
        const char *domain, *imap, *smtp;
    } known[] = {
        {"gmail.com", "imap.gmail.com:993", "smtp.gmail.com:465"},
        {"googlemail.com", "imap.gmail.com:993", "smtp.gmail.com:465"},
        {"outlook.com", "outlook.office365.com:993", "smtp-mail.outlook.com:587"},
        {"hotmail.com", "outlook.office365.com:993", "smtp-mail.outlook.com:587"},
        {"live.com", "outlook.office365.com:993", "smtp-mail.outlook.com:587"},
        {"icloud.com", "imap.mail.me.com:993", "smtp.mail.me.com:587"},
        {"me.com", "imap.mail.me.com:993", "smtp.mail.me.com:587"},
        {"fastmail.com", "imap.fastmail.com:993", "smtp.fastmail.com:465"},
        {"yahoo.com", "imap.mail.yahoo.com:993", "smtp.mail.yahoo.com:465"},
        {"proton.me", "127.0.0.1:1143", "127.0.0.1:1025"},
    };
    const char *at = strchr(addr, '@');
    if (!at)
        return;
    at++;
    for (size_t i = 0; i < COUNT(known); i++)
        if (str_iequal(at, known[i].domain)) {
            cfg_set("mail_imap", known[i].imap);
            cfg_set("mail_smtp", known[i].smtp);
            return;
        }
    char v[128];
    snprintf(v, sizeof v, "imap.%s:993", at);
    cfg_set("mail_imap", v);
    snprintf(v, sizeof v, "smtp.%s:465", at);
    cfg_set("mail_smtp", v);
}

static void setup_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text) {
        setup_step = 0;
        return;
    }
    switch (setup_step) {
    case 1:
        if (!strchr(text, '@')) {
            app_status("That is not an e-mail address");
            setup_step = 0;
            return;
        }
        if (strcmp(text, cfg_get("mail_address", ""))) {
            cfg_set("mail_address", text);
            cfg_set("mail_user", "");
            guess_servers(text);
            uidvalidity = 0;
            index_clear();
            index_save();
        }
        break;
    case 2: cfg_set("mail_name", text); break;
    case 3:
        if (*text)
            cfg_set("mail_pass", text);
        break;
    case 4: cfg_set("mail_imap", text); break;
    case 5: cfg_set("mail_smtp", text); break;
    }
    setup_next();
}

static void setup_next(void)
{
    switch (setup_step++) {
    case 0: ui_prompt("Your e-mail address", cfg_get("mail_address", ""), setup_cb, NULL); break;
    case 1: ui_prompt("Your name, as people see it", cfg_get("mail_name", ""), setup_cb, NULL); break;
    case 2:
        ui_password(*cfg_get("mail_pass", "") ? "Password (Enter keeps the current one)"
                                              : "Password (Gmail, Outlook, iCloud: an app password)",
                    setup_cb, NULL);
        break;
    case 3: ui_prompt("Incoming server (IMAP, host:port)", cfg_get("mail_imap", ""), setup_cb, NULL); break;
    case 4: ui_prompt("Outgoing server (SMTP, host:465 or host:587)", cfg_get("mail_smtp", ""), setup_cb, NULL); break;
    default:
        setup_step = 0;
        cfg_save();
        index_save();
        load_folder();
        sync_now();
        app_redraw();
        break;
    }
}

/* ---------- drawing ---------- */

static void list_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    int cnt;
    entry_t *all = shown(&cnt);
    entry_t *e = &all[cnt - 1 - i];            /* newest first */
    char d[16] = "";
    if (e->date) {
        time_t lt = (time_t)e->date + (local_now() - sys_time());
        time_t now = local_now();
        if (now - lt < 20 * 3600 && now >= lt)
            fmt_time(d, sizeof d, lt);
        else {
            int y, mo, dd;
            date_split(lt, &y, &mo, &dd, NULL, NULL, NULL, NULL);
            snprintf(d, sizeof d, "%2d %.3s", dd, month_name(mo));
        }
    }
    bool unread = !has_flag(e, 'S');
    bool gone = has_flag(e, 'd') || has_flag(e, 'X');
    char mark = gone ? 'x' : unread ? 0x07 : has_flag(e, 'A') ? 0x1B : ' ';
    int w = MIN(n - 1, TERM_COLS) - 34;      /* mark, from, subject, date fill the row */
    snprintf(out, (size_t)n, "%c %-22.22s  %-*.*s %7s ", mark, e->from, w, w, e->subj, d);
    if (unread && *attr == A_NORMAL)
        *attr = A_BRIGHT;
    if (gone && *attr == A_NORMAL)
        *attr = A_DIM;
}

static void draw_list(void)
{
    int top = term_app_top();
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    int x = 1;
    for (int f = 0; f < F_COUNT; f++) {
        char t[24];
        snprintf(t, sizeof t, " %s ", folder_names[f]);
        x += term_puts(x, top, f == folder ? A_SELECT : A_INVERSE, t) + 1;
    }
    char right[100];
    int unread = 0;
    if (folder == F_INBOX)
        for (int i = 0; i < M->n; i++)
            unread += !has_flag(&M->e[i], 'S');
    const char *busy = sst != S_OFF ? "Sending... " : ist != I_OFF && ist != I_READY ? "Checking... " : "";
    int cnt;
    shown(&cnt);
    list.count = cnt;
    list_fix(&list);
    if (folder == F_INBOX)
        snprintf(right, sizeof right, "%s%d new  %s ", busy, unread, sync_note);
    else
        snprintf(right, sizeof right, "%s%d ", busy, cnt);
    term_puts(TERM_COLS - (int)strlen(right), top, A_INVERSE, right);
    if (!account_ready()) {
        ui_center(top + 6, A_BRIGHT, "M A I L");
        ui_center(top + 9, A_NORMAL, "Press F9 to set up your e-mail account.");
        ui_center(top + 11, A_DIM, "Gmail, Outlook and iCloud need an app password (from the account's security page).");
    } else if (!cnt)
        ui_center(top + 6, A_DIM, folder == F_INBOX ? "No messages yet: F5 checks for new mail." : "Nothing here.");
    else
        list_draw(&list, 0, top + 1, TERM_COLS, term_app_rows() - 1, list_item, NULL);
    app_footer(folder == F_INBOX ? "F1 Help|Enter Read|N New|F5 Check|Del Delete|Tab Folder|F9 Account|Esc Back"
                                 : "F1 Help|Enter Open|N New|Del Delete|Tab Folder|F5 Send now|Esc Back");
}

static void draw_view(void)
{
    int y = term_app_top();
    term_printf(0, y++, A_DIM, "From:    %.*s", TERM_COLS - 9, M->vfrom);
    if (M->vto[0])
        term_printf(0, y++, A_DIM, "To:      %.*s", TERM_COLS - 9, M->vto);
    if (M->vcc[0])
        term_printf(0, y++, A_DIM, "Cc:      %.*s", TERM_COLS - 9, M->vcc);
    if (M->vdate[0])
        term_printf(0, y++, A_DIM, "Date:    %s", M->vdate);
    term_printf(0, y++, A_BRIGHT, "Subject: %.*s", TERM_COLS - 9, M->vsubj);
    if (M->vattach[0])
        term_printf(0, y++, A_DIM, "Attached (not shown): %.*s", TERM_COLS - 22, M->vattach);
    term_hline(0, y++, TERM_COLS, A_DIM);
    int rows = term_app_bottom() - y + 1;
    if (!M->nvlines) {
        ui_center(y + 2, A_DIM, want_body ? "Downloading the message..." : ierr[0] ? ierr : "(no text)");
    }
    const char *t = M->big + RAW_MAX;
    for (int r = 0; r < rows && vtop + r < M->nvlines; r++) {
        int s = M->vlines[vtop + r];
        int e = vtop + r + 1 < M->nvlines ? M->vlines[vtop + r + 1] : (int)M->text_len;
        while (e > s && (t[e - 1] == '\n' || t[e - 1] == ' '))
            e--;
        char buf[TERM_COLS + 1];
        int n = MIN(e - s, TERM_COLS - 1);
        if (n < 0)
            n = 0;
        memcpy(buf, t + s, (size_t)n);
        buf[n] = 0;
        term_puts(1, y + r, buf[0] == '>' ? A_DIM : A_NORMAL, buf);
    }
    app_footer(folder == F_DRAFTS ? "F1 Help|E Edit|Del Delete|Ctrl+P Print|Esc List"
                                  : "F1 Help|R Reply|A Reply all|F Forward|Del Delete|Ctrl+P Print|Esc List");
}

static void draw_compose(void)
{
    int y = term_app_top();
    static const char *const labels[] = {"To:", "Cc:", "Subject:"};
    ui_input_t *ins[] = {&M->to, &M->cc, &M->subj};
    for (int i = 0; i < 3; i++, y++) {
        term_puts(0, y, field == i ? A_BRIGHT : A_DIM, labels[i]);
        input_draw(ins[i], 9, y, TERM_COLS - 10, A_NORMAL, field == i && !ui_dialog_active());
    }
    term_hline(0, y++, TERM_COLS, A_DIM);
    te_draw(&M->te, 0, y, TERM_COLS, term_app_bottom() - y + 1, field == 3 && !ui_dialog_active());
    app_footer("F1 Help|Tab Next field|F3 Address book|F10 Send|Ctrl+S Draft|Esc Close");
}

static void mail_draw(void)
{
    term_clear_app(A_NORMAL);
    term_cursor(-1, -1);
    if (screen == SCR_VIEW)
        draw_view();
    else if (screen == SCR_COMPOSE)
        draw_compose();
    else
        draw_list();
}

/* ---------- keys ---------- */

static const char help[] =
    "MAIL\n\n"
    "Inbox: Enter reads, N writes, F5 checks for new mail and sends the outbox, Del deletes,\n"
    "Tab changes folder (Inbox, Outbox, Sent, Drafts), F9 sets up the account.\n"
    "Reading: R reply, A reply to all, F forward, Del delete, Ctrl+P print, Esc back.\n"
    "Writing: Tab moves between To, Cc, Subject and the text; F3 picks from the address book\n"
    "(Cards, contacts.db); F10 sends (it waits in the outbox when offline); Ctrl+S keeps a draft.\n\n"
    "Gmail, Outlook and iCloud need an app password, made on the account's security page.";

static void delete_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes)
        return;
    int cnt;
    shown(&cnt);
    int i = screen == SCR_VIEW ? viewing : cnt - 1 - list.sel;
    if (i < 0 || i >= cnt)
        return;
    if (folder == F_INBOX) {
        add_flag(&M->e[i], 'd');
        want_push = true;
        index_dirty = true;
        if (account_ready() && ist == I_OFF)
            imap_start();
    } else {
        char p[VFS_PATH_MAX];
        mail_path(p, sizeof p, folder_dirs[folder], M->l[i].file);
        vfs_remove(p);
        load_folder();
    }
    screen = SCR_LIST;
    list_fix(&list);
    app_redraw();
}

static void view_key(int key)
{
    int rows = term_app_rows() - 6;
    switch (key) {
    case KEY_ESC: screen = SCR_LIST; break;
    case KEY_F1: ui_message(help); return;
    case KEY_UP: vtop = MAX(0, vtop - 1); break;
    case KEY_DOWN: vtop = MIN(MAX(0, M->nvlines - rows), vtop + 1); break;
    case KEY_PGUP: vtop = MAX(0, vtop - rows); break;
    case KEY_PGDN:
    case ' ': vtop = MIN(MAX(0, M->nvlines - rows), vtop + rows); break;
    case KEY_HOME: vtop = 0; break;
    case KEY_END: vtop = MAX(0, M->nvlines - rows); break;
    case 'r': case 'R': reply(false, false); return;
    case 'a': case 'A': reply(true, false); return;
    case 'f': case 'F': reply(false, true); return;
    case 'e': case 'E':
        if (folder == F_DRAFTS) {               /* a draft back into the editor */
            char to[300], cc[300], sub[200];
            str_copy(to, M->vto, sizeof to);
            str_copy(cc, M->vcc, sizeof cc);
            str_copy(sub, M->vsubj, sizeof sub);
            char p[VFS_PATH_MAX];
            str_copy(p, view_path, sizeof p);
            M->reply_id[0] = 0;
            M->reply_uid = 0;
            compose(to, cc, sub, M->big + RAW_MAX);   /* the text half: no overlap with the editor */
            vfs_remove(p);
            return;
        }
        return;
    case KEY_DELETE:
    case 'd': case 'D': ui_confirm("Delete this message?", delete_cb, NULL); return;
    case KEY_CTRL_('p'): {
        char *t = M->big + RAW_MAX;
        int pages = print_text(M->vsubj, t, M->text_len);
        app_status(pages < 0 ? "Printing failed" : "Printed");
        return;
    }
    default: return;
    }
    app_redraw();
}

static void compose_key(int key)
{
    ui_input_t *ins[] = {&M->to, &M->cc, &M->subj};
    switch (key) {
    case KEY_F1: ui_message(help); return;
    case KEY_ESC: {
        static const char *const ch[] = {"Keep it in Drafts", "Throw it away", "Keep writing"};
        if (!M->te.modified && !M->to.len && !M->subj.len) {
            screen = SCR_LIST;
            break;
        }
        ui_choose("Close this message?", ch, 3, 0, draft_cb, NULL);
        return;
    }
    case KEY_TAB: field = (field + 1) % 4; break;
    case KEY_SHIFT | KEY_TAB: field = (field + 3) % 4; break;
    case KEY_F10:
    case KEY_CTRL | KEY_ENTER: send_now(); return;
    case KEY_CTRL_('s'): draft_cb(0, NULL); return;
    case KEY_F3:
        if (field > 1)
            field = 0;
        address_book();
        return;
    default:
        if (field < 3) {
            if (key == KEY_ENTER || key == KEY_DOWN) {
                field++;
                break;
            }
            if (key == KEY_UP) {
                field = MAX(0, field - 1);
                break;
            }
            if (!input_key(ins[field], key))
                return;
        } else {
            if (key == KEY_UP && M->te.cur == 0) {
                field = 2;
                break;
            }
            if (!te_key(&M->te, key))
                return;
        }
    }
    app_redraw();
}

static void list_key_(int key)
{
    switch (key) {
    case KEY_ESC: app_back(); return;
    case KEY_F1: ui_message(help); return;
    case KEY_F9: setup_step = 0; setup_next(); return;
    case KEY_TAB:
    case KEY_SHIFT | KEY_TAB:
        folder = (folder + (key == KEY_TAB ? 1 : F_COUNT - 1)) % F_COUNT;
        load_folder();
        break;
    case KEY_F5:
    case KEY_CTRL_('r'): sync_now(); break;
    case 'n': case 'N': case KEY_CTRL_('n'):
        M->reply_id[0] = 0;
        M->reply_uid = 0;
        compose("", "", "", NULL);
        return;
    case KEY_ENTER: {
        int cnt;
        shown(&cnt);
        if (list.sel >= 0 && list.sel < cnt)
            open_entry(cnt - 1 - list.sel);
        return;
    }
    case KEY_DELETE:
    case 'd': case 'D':
        if (list.sel >= 0 && list.sel < list.count)
            ui_confirm("Delete this message?", delete_cb, NULL);
        return;
    default:
        if (!list_key(&list, key))
            return;
    }
    app_redraw();
}

static void mail_key(int key)
{
    if (screen == SCR_VIEW)
        view_key(key);
    else if (screen == SCR_COMPOSE)
        compose_key(key);
    else
        list_key_(key);
}

static void mail_enter(const char *arg)
{
    M = app_mem(sizeof *M);
    M->imap = stream_alloc();
    M->smtp = stream_alloc();
    present = app_mem(MAXMSG);
    ist = I_OFF;
    sst = S_OFF;
    iop = OP_NONE;
    want_sync = want_push = false;
    want_body = 0;
    lit_left = 0;
    body_file = out_f = NULL;
    sync_note[0] = 0;
    screen = SCR_LIST;
    folder = F_INBOX;
    viewing = -1;
    index_dirty = false;
    index_load();
    load_folder();
    if (arg && *arg) {                          /* an .eml from Files */
        str_copy(view_path, arg, sizeof view_path);
        load_view(view_path);
        screen = SCR_VIEW;
        viewing = -1;
        return;
    }
    if (account_ready())
        sync_now();
}

static void mail_save(void)
{
    if (M)
        index_save();
}

static void mail_leave(void)
{
    if (screen == SCR_COMPOSE && (M->te.modified || M->to.len))
        write_eml("drafts");                    /* never lose what was written */
    index_save();
    if (body_file) {
        vf_close(body_file);
        body_file = NULL;
    }
    if (out_f) {
        vf_close(out_f);
        out_f = NULL;
    }
    stream_close(M->imap);
    stream_close(M->smtp);
    ist = I_OFF;
    sst = S_OFF;
    net_need(NET_MAIL, false);
    term_cursor(-1, -1);
}

const app_t app_mail = {
    .id = "mail", .title = "Mail", .blurb = "E-mail: read the inbox, write and send",
    .enter = mail_enter, .leave = mail_leave, .key = mail_key, .draw = mail_draw, .save = mail_save,
    .poll = mail_poll,
};
