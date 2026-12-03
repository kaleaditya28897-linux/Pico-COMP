/* Feeds: an RSS and Atom reader. F5 fetches every feed; new items are marked; Enter reads an item's
 * summary and Enter again opens the whole article in the Browser. Feeds are listed in
 * /emmc/feeds/feeds.txt (one address per line, "#" for comments) and their items are kept in
 * /emmc/feeds/<n>.txt, so reading works offline. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/fetch.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/mime.h"
#include "comp/services.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define MAXFEEDS 40
#define MAXITEMS 50                /* kept per feed */
#define FETCH_CAP (80 * 1024)      /* a feed is cut here (the items before still count) */
#define SUMMARY_MAX 1000

typedef struct {
    char url[256];
    char title[64];
    int unread, total;
} feed_t;

typedef struct {
    bool read;
    uint32_t date;
    char link[256];
    char title[120];
    char summary[SUMMARY_MAX];
} item_t;

typedef struct {
    feed_t feeds[MAXFEEDS];
    int nfeeds;
    item_t items[MAXITEMS];        /* of the feed open, newest first */
    int nitems;
    item_t fresh;                  /* the item being parsed */
    int nfresh, added;
    fetch_t f;
    char body[FETCH_CAP + 1];
    char text[SUMMARY_MAX * 2];
    int tlines[200];
    int ntl;
} fstate_t;

_Static_assert(sizeof(fstate_t) + STREAM_SIZE + 1024 < APP_ARENA, "feeds do not fit the arena");
static fstate_t *F;
static void consider(const item_t *n);
static int screen;                 /* 0 feeds, 1 items, 2 item */
enum { SCR_FEEDS, SCR_ITEMS, SCR_ITEM };
static ui_list_t flist, ilist;
static int cur_feed, cur_item, ttop;
static int updating = -1;          /* the feed being fetched, -1 none */
static int redirects;
static char note[80];

static const char *dir(void) { return vfs_app_dir("feeds"); }

static void feeds_file(char *out, size_t n) { vfs_join(out, n, dir(), "feeds.txt"); }

static void cache_file(int i, char *out, size_t n)
{
    char name[16];
    snprintf(name, sizeof name, "%d.txt", i);
    vfs_join(out, n, dir(), name);
}

/* ---------- XML ---------- */

/* the text of the first element named tag inside [s, e): entities decoded, CDATA unwrapped, tags
 * kept for HTML fields (html = true) or dropped */
static size_t element(const char *s, const char *e, const char *tag, char *out, size_t n, bool html)
{
    size_t tl = strlen(tag);
    for (const char *p = s; p + tl + 2 < e; p++) {
        if (*p != '<' || strncasecmp(p + 1, tag, tl) || (p[1 + tl] != '>' && p[1 + tl] != ' ' && p[1 + tl] != '/'))
            continue;
        const char *gt = memchr(p, '>', (size_t)(e - p));
        if (!gt)
            return 0;
        if (gt[-1] == '/') {                    /* <link rel="alternate" href="..."/> */
            char attrs[400];
            size_t al = MIN((size_t)(gt - p), sizeof attrs - 1);
            memcpy(attrs, p, al);
            attrs[al] = 0;
            const char *rel = str_istr(attrs, "rel=");
            const char *h = str_istr(attrs, "href=");
            if (h && (!rel || !strncasecmp(rel + 5, "alternate", 9))) {
                h += 5;
                char q = *h == '"' || *h == '\'' ? *h++ : 0;
                size_t o = 0;
                while (*h && (q ? *h != q : *h != ' ' && *h != '/') && o + 1 < n)
                    out[o++] = *h++;
                out[o] = 0;
                return o;
            }
            continue;                           /* another kind of link: the next one */
        }
        const char *v = gt + 1;
        char close[40];
        snprintf(close, sizeof close, "</%s", tag);
        const char *ve = v;
        while (ve + tl + 2 <= e && strncasecmp(ve, close, tl + 2))
            ve++;
        if (ve + tl + 2 > e)
            ve = e;
        size_t o = 0;
        for (const char *q = v; q < ve && o + 1 < n;) {
            if (!strncmp(q, "<![CDATA[", 9)) {
                const char *ce = strstr(q + 9, "]]>");
                if (!ce || ce > ve)
                    ce = ve;
                for (q += 9; q < ce && o + 1 < n; q++)
                    out[o++] = *q;
                q = ce + 3;
                continue;
            }
            if (*q == '<' && !html) {           /* markup inside a plain field */
                const char *te = memchr(q, '>', (size_t)(ve - q));
                q = te ? te + 1 : ve;
                continue;
            }
            if (*q == '&') {
                static const struct {
                    const char *e;
                    char c;
                } ents[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&#39;", '\''}};
                bool done = false;
                for (size_t k = 0; k < COUNT(ents) && !done; k++)
                    if (!strncmp(q, ents[k].e, strlen(ents[k].e))) {
                        out[o++] = ents[k].c;
                        q += strlen(ents[k].e);
                        done = true;
                    }
                if (!done && q[1] == '#') {
                    char *end;
                    long cp = q[2] == 'x' ? strtol(q + 3, &end, 16) : strtol(q + 2, &end, 10);
                    if (*end == ';') {
                        out[o++] = (char)cp437_from_unicode((uint32_t)cp);   /* the body is CP437 already */
                        q = end + 1;
                        done = true;
                    }
                }
                if (done)
                    continue;
            }
            out[o++] = *q == '\n' || *q == '\r' || *q == '\t' ? ' ' : *q;
            q++;
        }
        out[o] = 0;
        return o;
    }
    if (n)
        out[0] = 0;
    return 0;
}

/* ISO 8601 (Atom) or RFC 822 (RSS) */
static uint32_t parse_when(const char *s)
{
    int y, mo, d, h = 0, mi = 0, se = 0;
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se) >= 3 ||
        sscanf(s, "%4d-%2d-%2d", &y, &mo, &d) == 3) {
        time_t t = date_make(y, mo, d, h, mi, se);      /* treated as UTC: local offset removed below */
        const char *z = s + 19;
        while (*z == '.' || isdigit((unsigned char)*z))
            z++;
        if ((*z == '+' || *z == '-') && strlen(z) >= 6) {
            int oh = atoi(z + 1), om = atoi(z + 4);
            t -= (*z == '+' ? 1 : -1) * (oh * 3600 + om * 60);
        }
        return (uint32_t)t;
    }
    return (uint32_t)mime_parse_date(s);
}

static void parse_feed(const char *b, size_t len, char *title, size_t tn)
{
    F->nfresh = 0;
    const char *end = b + len;
    /* the channel's own title: the first <title> before any item */
    const char *first = NULL;
    for (const char *p = b; p < end - 6; p++)
        if (*p == '<' && (!strncasecmp(p, "<item", 5) || !strncasecmp(p, "<entry", 6))) {
            first = p;
            break;
        }
    if (title) {
        char t[200];
        element(b, first ? first : end, "title", t, sizeof t, false);
        str_copy(title, str_trim(t), tn);
    }
    for (const char *p = first; p && p < end && F->nfresh < MAXITEMS * 2;) {
        bool atom = !strncasecmp(p, "<entry", 6);
        const char *close = atom ? "</entry>" : "</item>";
        const char *q = p + 5, *ie = NULL;
        for (; q + 8 <= end; q++)
            if (*q == '<' && !strncasecmp(q, close, strlen(close))) {
                ie = q;
                break;
            }
        if (!ie)
            break;                              /* cut off by the download limit */
        item_t *it = &F->fresh;
        memset(it, 0, sizeof *it);
        element(p, ie, "title", it->title, sizeof it->title, false);
        if (atom) {
            /* the alternate link, or the first */
            element(p, ie, "link", it->link, sizeof it->link, false);
        } else {
            element(p, ie, "link", it->link, sizeof it->link, false);
            if (!it->link[0])
                element(p, ie, "guid", it->link, sizeof it->link, false);
        }
        char when[64];
        if (element(p, ie, "pubDate", when, sizeof when, false) || element(p, ie, "updated", when, sizeof when, false) ||
            element(p, ie, "published", when, sizeof when, false) || element(p, ie, "dc:date", when, sizeof when, false))
            it->date = parse_when(when);
        char *sum = F->text;                     /* HTML, then text */
        size_t sl = element(p, ie, "description", sum, sizeof F->text, true);
        if (!sl)
            sl = element(p, ie, "summary", sum, sizeof F->text, true);
        if (!sl)
            sl = element(p, ie, "content", sum, sizeof F->text, true);
        /* links inside the text keep their words (the article opens with Enter) */
        size_t w = 0;
        for (size_t r = 0; r < sl;) {
            if (sum[r] == '<' && (!strncasecmp(sum + r, "<a ", 3) || !strncasecmp(sum + r, "<a>", 3) ||
                                  !strncasecmp(sum + r, "</a>", 4))) {
                while (r < sl && sum[r] != '>')
                    r++;
                r++;
                continue;
            }
            sum[w++] = sum[r++];
        }
        sl = html_to_gemtext(sum, w, sizeof F->text - 1, "");
        sum[sl] = 0;
        /* drop link lines: the article opens with Enter */
        size_t o = 0;
        for (size_t i = 0; i < sl && o < SUMMARY_MAX - 1;) {
            size_t e = i;
            while (e < sl && sum[e] != '\n')
                e++;
            if (!(e - i >= 2 && sum[i] == '=' && sum[i + 1] == '>'))
                for (size_t k = i; k <= e && k < sl && o < SUMMARY_MAX - 1; k++)
                    it->summary[o++] = sum[k] == '\t' ? ' ' : sum[k];
            i = e + 1;
        }
        it->summary[o] = 0;
        str_trim(it->summary);
        str_trim(it->title);
        for (char *c = it->title; *c; c++)
            if (*c == '\t')
                *c = ' ';
        str_trim(it->link);
        if (it->title[0] || it->link[0]) {
            F->nfresh++;
            consider(it);
        }
        p = ie + strlen(close);
        while (p < end && !(*p == '<' && (!strncasecmp(p, "<item", 5) || !strncasecmp(p, "<entry", 6))))
            p++;
    }
}

/* ---------- storage ---------- */

static void load_feeds(void)
{
    F->nfeeds = 0;
    char p[VFS_PATH_MAX], line[300];
    feeds_file(p, sizeof p);
    vfile_t *f = vf_open(p, "r");
    if (!f) {
        /* a first list to start from */
        static const char start[] =
            "# One feed address per line. Lines starting with # are ignored.\n"
            "https://text.npr.org/feed\n"
            "https://hnrss.org/frontpage\n"
            "https://www.raspberrypi.com/news/feed/\n";
        vfs_write_all(p, start, sizeof start - 1);
        f = vf_open(p, "r");
        if (!f)
            return;
    }
    while (F->nfeeds < MAXFEEDS && vf_gets(f, line, sizeof line) >= 0) {
        str_trim(line);
        if (!line[0] || line[0] == '#')
            continue;
        feed_t *fd = &F->feeds[F->nfeeds++];
        memset(fd, 0, sizeof *fd);
        char *sp = strchr(line, ' ');
        if (sp) {                               /* "url title" */
            *sp = 0;
            str_copy(fd->title, str_trim(sp + 1), sizeof fd->title);
        }
        str_copy(fd->url, line, sizeof fd->url);
    }
    vf_close(f);
    /* counts and titles from the caches */
    for (int i = 0; i < F->nfeeds; i++) {
        char cp[VFS_PATH_MAX];
        cache_file(i, cp, sizeof cp);
        vfile_t *c = vf_open(cp, "r");
        if (!c)
            continue;
        if (vf_gets(c, line, sizeof line) >= 0 && str_starts(line, "#title ") && !F->feeds[i].title[0])
            str_copy(F->feeds[i].title, line + 7, sizeof F->feeds[i].title);
        while (vf_gets(c, line, sizeof line) >= 0) {
            F->feeds[i].total++;
            if (line[0] == 'N')
                F->feeds[i].unread++;
        }
        vf_close(c);
    }
    flist.count = F->nfeeds;
    list_fix(&flist);
}

static void load_items(int fi)
{
    F->nitems = 0;
    char p[VFS_PATH_MAX];
    cache_file(fi, p, sizeof p);
    vfile_t *f = vf_open(p, "r");
    if (!f)
        return;
    static char line[SUMMARY_MAX + 600];
    while (F->nitems < MAXITEMS && vf_gets(f, line, sizeof line) >= 0) {
        if (line[0] == '#')
            continue;
        char *fld[5];
        if (str_split(line, '\t', fld, 5) < 5)
            continue;
        item_t *it = &F->items[F->nitems++];
        it->read = fld[0][0] == 'R';
        it->date = (uint32_t)strtoul(fld[1], NULL, 10);
        str_copy(it->link, fld[2], sizeof it->link);
        str_copy(it->title, fld[3], sizeof it->title);
        str_copy(it->summary, fld[4], sizeof it->summary);
        for (char *c = it->summary; *c; c++)
            if (*c == '\x1e')
                *c = '\n';
    }
    vf_close(f);
}

static void save_items(int fi, const char *title)
{
    char p[VFS_PATH_MAX];
    cache_file(fi, p, sizeof p);
    vfile_t *f = vfs_create(p);
    if (!f)
        return;
    bool ok = vf_printf(f, "#title %s\n", title) >= 0;
    for (int i = 0; ok && i < F->nitems; i++) {
        item_t *it = &F->items[i];
        char sum[SUMMARY_MAX];
        str_copy(sum, it->summary, sizeof sum);
        for (char *c = sum; *c; c++)
            if (*c == '\n')
                *c = '\x1e';
        /* vf_printf has a small buffer: the parts go one by one */
        ok = vf_printf(f, "%c\t%lu\t%s\t%s\t", it->read ? 'R' : 'N', (unsigned long)it->date, it->link, it->title) >= 0 &&
             vf_write(f, sum, strlen(sum)) >= 0 && vf_write(f, "\n", 1) == 1;
    }
    vfs_commit(f, p, ok);
}

static int cmp_items(const void *a, const void *b)
{
    const item_t *x = a, *y = b;
    return x->date > y->date ? -1 : x->date < y->date;
}

/* a downloaded item into the items loaded (the feed's cache): known ones keep their read state */
static void consider(const item_t *n)
{
    for (int i = 0; i < F->nitems; i++)
        if (!strcmp(F->items[i].link, n->link) && !strcmp(F->items[i].title, n->title))
            return;
    if (F->nitems == MAXITEMS) {               /* full: the oldest goes, unless this is older still */
        qsort(F->items, (size_t)F->nitems, sizeof F->items[0], cmp_items);
        if (n->date && n->date < F->items[F->nitems - 1].date)
            return;
        F->nitems--;
    }
    item_t *it = &F->items[F->nitems++];
    *it = *n;
    it->read = false;
    if (!it->date)
        it->date = (uint32_t)sys_time();
    F->added++;
}

/* ---------- updating ---------- */

static int new_total;

static void start_feed(int i)
{
    updating = i;
    redirects = 0;
    if (i >= F->nfeeds) {
        updating = -1;
        snprintf(note, sizeof note, new_total ? "%d new" : "Nothing new", new_total);
        net_need(NET_FEEDS, false);
        load_feeds();
        app_redraw();
        return;
    }
    snprintf(note, sizeof note, "Fetching %d of %d...", i + 1, F->nfeeds);
    F->f.body = F->body;
    F->f.cap = FETCH_CAP;
    fetch_start(&F->f, F->feeds[i].url);
    app_redraw();
}

static void update_all(void)
{
    if (updating >= 0 || !F->nfeeds)
        return;
    net_need(NET_FEEDS, true);
    new_total = 0;
    start_feed(0);
}

static void feeds_poll(void)
{
    if (updating < 0)
        return;
    fetch_status_t st = fetch_poll(&F->f);
    if (st == FETCH_BUSY)
        return;
    int i = updating;
    if (st == FETCH_REDIRECT && ++redirects <= 5) {
        char to[URL_MAX];
        str_copy(to, F->f.meta, sizeof to);
        fetch_start(&F->f, to);
        return;
    }
    if (st == FETCH_DONE) {
        F->body[F->f.len] = 0;
        char title[64];
        load_items(i);
        F->added = 0;
        parse_feed(F->body, F->f.len, title, sizeof title);
        if (F->nfresh) {
            if (!F->feeds[i].title[0])
                str_copy(F->feeds[i].title, title, sizeof F->feeds[i].title);
            qsort(F->items, (size_t)F->nitems, sizeof F->items[0], cmp_items);
            save_items(i, F->feeds[i].title);
            new_total += F->added;
        } else
            sys_log("feeds: %s: no items", F->feeds[i].url);
    } else
        sys_log("feeds: %s: %s", F->feeds[i].url, F->f.meta);
    start_feed(i + 1);
}

/* ---------- drawing ---------- */

static void feed_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    feed_t *fd = &F->feeds[i];
    char c[16] = "";
    if (fd->unread)
        snprintf(c, sizeof c, "%d new", fd->unread);
    snprintf(out, (size_t)n, " %-*.*s %8s ", TERM_COLS - 12, TERM_COLS - 12, fd->title[0] ? fd->title : fd->url, c);
    if (fd->unread && *attr == A_NORMAL)
        *attr = A_BRIGHT;
}

static void item_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    item_t *it = &F->items[i];
    char d[16] = "";
    if (it->date) {
        int y, mo, dd;
        date_split((time_t)it->date + (local_now() - sys_time()), &y, &mo, &dd, NULL, NULL, NULL, NULL);
        snprintf(d, sizeof d, "%2d %.3s", dd, month_name(mo));
    }
    snprintf(out, (size_t)n, "%c %-*.*s %6s ", it->read ? ' ' : 0x07, TERM_COLS - 11, TERM_COLS - 11, it->title, d);
    if (!it->read && *attr == A_NORMAL)
        *attr = A_BRIGHT;
}

static void wrap_text(void)
{
    item_t *it = &F->items[cur_item];
    str_copy(F->text, it->summary, sizeof F->text);
    F->ntl = 0;
    int w = TERM_COLS - 4;
    size_t n = strlen(F->text);
    for (size_t i = 0; i <= n && F->ntl < (int)COUNT(F->tlines);) {
        size_t e = i;
        while (e < n && F->text[e] != '\n')
            e++;
        size_t len = e - i;
        if (!len)
            F->tlines[F->ntl++] = (int)i;
        while (len && F->ntl < (int)COUNT(F->tlines)) {
            size_t take = len;
            if (len > (size_t)w) {
                take = (size_t)w;
                while (take && F->text[i + take] != ' ')
                    take--;
                if (!take)
                    take = (size_t)w;
            }
            F->tlines[F->ntl++] = (int)i;
            i += take;
            len -= take;
            while (len && F->text[i] == ' ') {
                i++;
                len--;
            }
        }
        i = e + 1;
    }
}

static void feeds_draw(void)
{
    term_clear_app(A_NORMAL);
    term_cursor(-1, -1);
    int top = term_app_top();
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    if (screen == SCR_FEEDS) {
        term_puts(1, top, A_INVERSE, "Feeds");
        term_puts(TERM_COLS - (int)strlen(note) - 1, top, A_INVERSE, note);
        if (!F->nfeeds)
            ui_center(top + 6, A_DIM, "No feeds: A adds one by its address.");
        list_draw(&flist, 0, top + 1, TERM_COLS, term_app_rows() - 1, feed_item, NULL);
        app_footer("F1 Help|Enter Open|F5 Update all|A Add|Del Remove|Esc Back");
    } else if (screen == SCR_ITEMS) {
        feed_t *fd = &F->feeds[cur_feed];
        term_printf(1, top, A_INVERSE, "%.*s", TERM_COLS - 30, fd->title[0] ? fd->title : fd->url);
        term_puts(TERM_COLS - (int)strlen(note) - 1, top, A_INVERSE, note);
        if (!F->nitems)
            ui_center(top + 6, A_DIM, "Nothing yet: F5 updates.");
        list_draw(&ilist, 0, top + 1, TERM_COLS, term_app_rows() - 1, item_item, NULL);
        app_footer("F1 Help|Enter Read|M Mark all read|F5 Update|Esc Feeds");
    } else {
        item_t *it = &F->items[cur_item];
        int y = top + 1;
        term_fill(0, top, TERM_COLS, 1, ' ', A_NORMAL);
        ui_wrap(1, top, TERM_COLS - 2, 2, A_BRIGHT, it->title);
        y = top + ui_wrap_lines(it->title, TERM_COLS - 2);
        if (y > top + 2)
            y = top + 2;
        term_printf(1, y++, A_DIM, "%.*s", TERM_COLS - 2, it->link);
        term_hline(0, y++, TERM_COLS, A_DIM);
        int rows = term_app_bottom() - y + 1;
        for (int r = 0; r < rows && ttop + r < F->ntl; r++) {
            int s = F->tlines[ttop + r];
            int e = ttop + r + 1 < F->ntl ? F->tlines[ttop + r + 1] : (int)strlen(F->text);
            while (e > s && (F->text[e - 1] == '\n' || F->text[e - 1] == ' '))
                e--;
            char b[TERM_COLS + 1];
            int k = MIN(MAX(0, e - s), TERM_COLS - 3);
            memcpy(b, F->text + s, (size_t)k);
            b[k] = 0;
            term_puts(2, y + r, b[0] == '#' ? A_BRIGHT : A_NORMAL, b);
        }
        app_footer("F1 Help|Enter Open the article|Up/Down Read|N Next|Ctrl+P Print|Esc Items");
    }
}

/* ---------- keys ---------- */

static const char help[] =
    "FEEDS\n\n"
    "Follows news sites and blogs (RSS and Atom). F5 fetches every feed; new items are bright.\n"
    "Enter opens a feed, then an item's summary; Enter again opens the article in the Browser.\n"
    "A adds a feed by its address, Del removes one. The list is /emmc/feeds/feeds.txt.";

static void add_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text || !*text)
        return;
    char p[VFS_PATH_MAX];
    feeds_file(p, sizeof p);
    vfile_t *f = vf_open(p, "a");
    if (!f)
        return;
    vf_printf(f, "%s%s\n", strstr(text, "://") ? "" : "https://", text);
    vf_close(f);
    load_feeds();
    flist.sel = F->nfeeds - 1;
    update_all();
}

static void remove_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes || flist.sel < 0)
        return;
    /* rewrite the list without it, and renumber the caches after it */
    char p[VFS_PATH_MAX];
    feeds_file(p, sizeof p);
    vfile_t *f = vfs_create(p);
    if (!f)
        return;
    bool ok = true;
    for (int i = 0; i < F->nfeeds; i++)
        if (i != flist.sel)
            ok &= vf_printf(f, "%s%s%s\n", F->feeds[i].url, F->feeds[i].title[0] ? " " : "", F->feeds[i].title) >= 0;
    vfs_commit(f, p, ok);
    for (int i = flist.sel; i < F->nfeeds; i++) {
        char a[VFS_PATH_MAX], b[VFS_PATH_MAX];
        cache_file(i, a, sizeof a);
        vfs_remove(a);
        if (i + 1 < F->nfeeds) {
            cache_file(i + 1, b, sizeof b);
            vfs_rename(b, a);
        }
    }
    load_feeds();
    app_redraw();
}

static void open_item(int i)
{
    cur_item = i;
    screen = SCR_ITEM;
    ttop = 0;
    wrap_text();
    if (!F->items[i].read) {
        F->items[i].read = true;
        save_items(cur_feed, F->feeds[cur_feed].title);
        if (F->feeds[cur_feed].unread)
            F->feeds[cur_feed].unread--;
    }
}

static void feeds_key(int key)
{
    if (key == KEY_F1) {
        ui_message(help);
        return;
    }
    if (key == KEY_F5) {
        update_all();
        return;
    }
    if (screen == SCR_FEEDS) {
        switch (key) {
        case KEY_ESC:
            if (updating >= 0) {
                fetch_cancel(&F->f);
                updating = -1;
                str_copy(note, "Stopped", sizeof note);
                net_need(NET_FEEDS, false);
                break;
            }
            app_back();
            return;
        case KEY_ENTER:
            if (flist.sel >= 0 && flist.sel < F->nfeeds) {
                cur_feed = flist.sel;
                load_items(cur_feed);
                ilist.count = F->nitems;
                ilist.sel = F->nitems ? 0 : -1;
                ilist.top = 0;
                screen = SCR_ITEMS;
            }
            break;
        case 'a': case 'A': ui_prompt("Feed address (https://...)", "", add_cb, NULL); return;
        case KEY_DELETE:
            if (flist.sel >= 0)
                ui_confirm("Remove this feed?", remove_cb, NULL);
            return;
        default:
            if (!list_key(&flist, key))
                return;
        }
    } else if (screen == SCR_ITEMS) {
        switch (key) {
        case KEY_ESC: screen = SCR_FEEDS; load_feeds(); break;
        case KEY_ENTER:
            if (ilist.sel >= 0 && ilist.sel < F->nitems)
                open_item(ilist.sel);
            break;
        case 'm': case 'M':
            for (int i = 0; i < F->nitems; i++)
                F->items[i].read = true;
            save_items(cur_feed, F->feeds[cur_feed].title);
            break;
        default:
            if (!list_key(&ilist, key))
                return;
        }
    } else {
        int rows = term_app_rows() - 4;
        switch (key) {
        case KEY_ESC: screen = SCR_ITEMS; break;
        case KEY_UP: ttop = MAX(0, ttop - 1); break;
        case KEY_DOWN: ttop = MIN(MAX(0, F->ntl - rows), ttop + 1); break;
        case KEY_PGUP: ttop = MAX(0, ttop - rows); break;
        case KEY_PGDN: case ' ': ttop = MIN(MAX(0, F->ntl - rows), ttop + rows); break;
        case 'n': case 'N':
            if (cur_item + 1 < F->nitems) {
                ilist.sel = cur_item + 1;
                open_item(cur_item + 1);
            }
            break;
        case KEY_CTRL_('p'): {
            item_t *it = &F->items[cur_item];
            int pages = print_text(it->title, F->text, strlen(F->text));
            app_status(pages < 0 ? "Printing failed" : "Printed");
            return;
        }
        case KEY_ENTER: {
            item_t *it = &F->items[cur_item];
            if (it->link[0])
                app_open("web", it->link);
            return;
        }
        default: return;
        }
    }
    app_redraw();
}

static void feeds_enter(const char *arg)
{
    (void)arg;
    F = app_mem(sizeof *F);
    F->f.s = stream_alloc();
    screen = SCR_FEEDS;
    updating = -1;
    note[0] = 0;
    memset(&flist, 0, sizeof flist);
    load_feeds();
    flist.sel = F->nfeeds ? 0 : -1;
}

static void feeds_leave(void)
{
    if (updating >= 0)
        fetch_cancel(&F->f);
    updating = -1;
    stream_close(F->f.s);
    net_need(NET_FEEDS, false);
}

const app_t app_feeds = {
    .id = "feeds", .title = "Feeds", .blurb = "News and blogs (RSS, Atom)",
    .enter = feeds_enter, .leave = feeds_leave, .key = feeds_key, .draw = feeds_draw, .poll = feeds_poll,
};
