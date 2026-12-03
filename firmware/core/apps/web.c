/* Browser: Gemini, Gopher and the web (HTTP/HTTPS, converted to text). Pages are shown as gemtext:
 * headings, links (one per line, Tab moves between them), lists, quotes and preformatted blocks.
 * Local .gmi and .txt files open here from Files. Bookmarks live in /emmc/web/bookmarks.gmi. */
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/fetch.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define BODY_CAP (40 * 1024)
#define MAX_LINES 2000
#define MAX_LINKS 600
#define HIST 8
#define HOME_URL "about:home"

enum { K_TEXT, K_H1, K_H2, K_H3, K_LINK, K_LIST, K_QUOTE, K_PRE };

typedef struct {
    uint32_t off;
    uint16_t len;
    uint8_t kind;
    uint8_t cont;           /* a wrapped continuation */
    int16_t link;
} dline_t;

typedef struct {
    uint32_t off;
    uint16_t len;
    int16_t line;           /* first display line */
} link_t;

typedef struct {
    fetch_t f;
    char body[BODY_CAP + 1];
    size_t len;
    dline_t lines[MAX_LINES];
    int nlines;
    link_t links[MAX_LINKS];
    int nlinks;
    char url[URL_MAX];      /* the page shown */
    char title[80];
    struct {
        char url[URL_MAX];
        int top;
    } hist[HIST];
    int nhist;
    char input_url[URL_MAX];
    char find[64];
} web_t;

static web_t *W;
static int top, sel = -1, restore_top = -1;
static bool loading, pushed;
static int redirects;

static int view_rows(void) { return term_app_rows() - 1; }
static int wrap_w(void) { return TERM_COLS - 2; }

/* ---------- layout ---------- */

static void add_line(size_t off, size_t len, int kind, bool cont, int link)
{
    if (W->nlines >= MAX_LINES)
        return;
    W->lines[W->nlines++] = (dline_t){(uint32_t)off, (uint16_t)len, (uint8_t)kind, cont, (int16_t)link};
}

static void add_wrapped(size_t off, size_t n, int kind, int link)
{
    int w = wrap_w() - (kind == K_LINK || kind == K_LIST || kind == K_QUOTE ? 2 : 0);
    bool cont = false;
    if (!n) {
        add_line(off, 0, kind, false, link);
        return;
    }
    while (n) {
        size_t take = n;
        if (n > (size_t)w) {
            take = (size_t)w;
            while (take > 0 && W->body[off + take] != ' ')
                take--;
            if (!take)
                take = (size_t)w;
        }
        add_line(off, take, kind, cont, link);
        cont = true;
        off += take;
        n -= take;
        while (n && W->body[off] == ' ') {
            off++;
            n--;
        }
    }
}

static bool is_gemtext(const char *mime) { return str_istr(mime, "gemini") || str_istr(mime, "html"); }

static void layout(const char *mime)
{
    W->nlines = W->nlinks = 0;
    W->title[0] = 0;
    bool gem = is_gemtext(mime), pre = false;
    char *b = W->body;
    b[W->len] = 0;
    size_t i = 0;
    while (i < W->len) {
        size_t e = i;
        while (e < W->len && b[e] != '\n')
            e++;
        size_t n = e - i;
        if (n && b[i + n - 1] == '\r')
            n--;
        for (size_t k = i; k < i + n; k++)
            if (b[k] == '\t')
                b[k] = ' ';
        const char *l = b + i;
        if (!gem)
            add_wrapped(i, n, K_TEXT, -1);
        else if (n >= 3 && !strncmp(l, "```", 3))
            pre = !pre;
        else if (pre)
            add_line(i, MIN(n, (size_t)wrap_w()), K_PRE, false, -1);
        else if (n >= 2 && !strncmp(l, "=>", 2)) {
            size_t p = 2;
            while (p < n && l[p] == ' ')
                p++;
            size_t us = p;
            while (p < n && l[p] != ' ')
                p++;
            size_t ue = p;
            while (p < n && l[p] == ' ')
                p++;
            if (ue > us && W->nlinks < MAX_LINKS) {
                int k = W->nlinks++;
                W->links[k] = (link_t){(uint32_t)(i + us), (uint16_t)(ue - us), (int16_t)W->nlines};
                if (p < n)
                    add_wrapped(i + p, n - p, K_LINK, k);
                else
                    add_wrapped(i + us, ue - us, K_LINK, k);
            }
        } else if (n && l[0] == '#') {
            int lvl = 0;
            while (lvl < (int)n && l[lvl] == '#')
                lvl++;
            size_t p = (size_t)lvl;
            while (p < n && l[p] == ' ')
                p++;
            if (!W->title[0]) {
                size_t tl = MIN(n - p, sizeof W->title - 1);
                memcpy(W->title, l + p, tl);
                W->title[tl] = 0;
            }
            add_wrapped(i + p, n - p, lvl == 1 ? K_H1 : lvl == 2 ? K_H2 : K_H3, -1);
        } else if (n >= 2 && l[0] == '*' && l[1] == ' ')
            add_wrapped(i + 2, n - 2, K_LIST, -1);
        else if (n && l[0] == '>') {
            size_t p = 1;
            while (p < n && l[p] == ' ')
                p++;
            add_wrapped(i + p, n - p, K_QUOTE, -1);
        } else
            add_wrapped(i, n, K_TEXT, -1);
        i = e + 1;
    }
    if (!W->title[0])
        str_copy(W->title, W->url, sizeof W->title);
}

static void link_url(int k, char *out, size_t n)
{
    char raw[URL_MAX];
    size_t l = MIN((size_t)W->links[k].len, sizeof raw - 1);
    memcpy(raw, W->body + W->links[k].off, l);
    raw[l] = 0;
    if (W->url[0] == '/' && !strstr(raw, "://") && !str_starts(raw, "about:")) {
        /* a local file: relative to its folder */
        if (raw[0] == '/')
            str_copy(out, raw, n);
        else {
            char dir[VFS_PATH_MAX];
            str_copy(dir, W->url, sizeof dir);
            char *s = strrchr(dir, '/');
            if (s)
                *s = 0;
            vfs_join(out, n, dir, raw);
        }
        return;
    }
    if (str_starts(raw, "about:"))
        str_copy(out, raw, n);
    else
        url_resolve(W->url, raw, out, n);
}

/* ---------- pages made here ---------- */

static void page_text(const char *url, const char *mime, const char *text)
{
    str_copy(W->url, url, sizeof W->url);
    W->len = str_copy(W->body, text, sizeof W->body);
    if (W->len > BODY_CAP)
        W->len = BODY_CAP;
    layout(mime);
    top = 0;
    sel = W->nlinks ? 0 : -1;
}

static const char *bookmarks_path(void)
{
    static char p[VFS_PATH_MAX];
    vfs_join(p, sizeof p, vfs_app_dir("web"), "bookmarks.gmi");
    return p;
}

static void show_home(void)
{
    char *b = W->body;
    size_t n = (size_t)snprintf(b, BODY_CAP, "# Browser\n\nF2 opens an address: gemini://, gopher://, https:// or http://.\n\n");
    const char *last = cfg_get("web_last", "");
    if (*last && n < BODY_CAP)
        n += (size_t)snprintf(b + n, BODY_CAP - n, "=> %s Continue where you left off\n\n", last);
    if (n < BODY_CAP)
        n += (size_t)snprintf(b + n, BODY_CAP - n, "## Bookmarks\n\n");
    long bl = vfs_read_all(bookmarks_path(), b + n, BODY_CAP / 2);
    if (bl > 0)
        n += (size_t)bl;
    else if (n < BODY_CAP)
        n += (size_t)snprintf(b + n, BODY_CAP - n, "None yet: Ctrl+D adds the page you are on.\n");
    if (n < BODY_CAP)
        n += (size_t)snprintf(b + n, BODY_CAP - n,
                              "\n## Places to start\n\n"
                              "=> gemini://geminiprotocol.net/ Project Gemini\n"
                              "=> gemini://tlgs.one/ TLGS, a Gemini search engine\n"
                              "=> gopher://gopher.floodgap.com/ Floodgap, the Gopher hub\n"
                              "=> https://text.npr.org/ NPR news in plain text\n"
                              "=> https://lite.cnn.com/ CNN lite\n"
                              "=> https://lite.duckduckgo.com/lite/ DuckDuckGo lite search\n");
    W->len = MIN(n, (size_t)BODY_CAP);
    str_copy(W->url, HOME_URL, sizeof W->url);
    layout("text/gemini");
    top = 0;
    sel = W->nlinks ? 0 : -1;
}

static void show_error(const char *url, const char *why)
{
    char t[URL_MAX * 2 + 256];
    snprintf(t, sizeof t, "# The page did not open\n\n%s\n\n=> %s Try again\n=> about:home Home\n", why, url);
    page_text(url, "text/gemini", t);
}

/* ---------- navigation ---------- */

static void push_history(void)
{
    if (!W->url[0])
        return;
    if (W->nhist == HIST) {
        memmove(&W->hist[0], &W->hist[1], sizeof W->hist[0] * (HIST - 1));
        W->nhist--;
    }
    str_copy(W->hist[W->nhist].url, W->url, URL_MAX);
    W->hist[W->nhist].top = top;
    W->nhist++;
}

static void loaded(void)
{
    loading = false;
    pushed = false;
    if (restore_top >= 0) {
        top = MIN(restore_top, MAX(0, W->nlines - 1));
        restore_top = -1;
    }
    sel = -1;
    for (int k = 0; k < W->nlinks; k++)
        if (W->links[k].line >= top) {
            sel = k;
            break;
        }
    if (str_starts(W->url, "gemini://") || str_starts(W->url, "gopher://") || str_starts(W->url, "http"))
        cfg_set("web_last", W->url);
    app_redraw();
}

static void open_local(const char *path)
{
    long n = vfs_read_all(path, W->body, BODY_CAP);
    if (n < 0) {
        show_error(path, "The file could not be read.");
        return;
    }
    W->len = (size_t)n;
    str_copy(W->url, path, sizeof W->url);
    layout(str_ends(path, ".gmi") || str_ends(path, ".gemini") ? "text/gemini" : "text/plain");
    top = 0;
}

static void start(const char *url)
{
    if (loading)
        fetch_cancel(&W->f);
    loading = false;
    if (!strcmp(url, HOME_URL)) {
        show_home();
        loaded();
        return;
    }
    if (url[0] == '/') {
        open_local(url);
        loaded();
        return;
    }
    W->f.body = W->body;
    W->f.cap = BODY_CAP;
    net_need(NET_WEB, true);
    fetch_start(&W->f, url);
    loading = true;
    app_redraw();
}

static void go(const char *url, bool push)
{
    if (push && !loading) {
        push_history();
        pushed = true;
    }
    redirects = 0;
    restore_top = push ? 0 : restore_top;
    start(url);
}

static void back(void)
{
    if (loading) {
        fetch_cancel(&W->f);
        loading = false;
    }
    if (!W->nhist) {
        app_status("This is the first page");
        return;
    }
    W->nhist--;
    restore_top = W->hist[W->nhist].top;
    redirects = 0;
    char url[URL_MAX];
    str_copy(url, W->hist[W->nhist].url, sizeof url);
    start(url);
}

/* the load did not produce a page: keep the old one if it is intact */
static void abandon(const char *why)
{
    loading = false;
    if (pushed && W->nhist) {
        W->nhist--;
        pushed = false;
    }
    if (W->f.len || !W->nlines)
        show_error(W->f.url, why);
    else
        ui_message(why);
    app_redraw();
}

static void input_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text) {
        abandon("Cancelled");
        return;
    }
    char enc[URL_MAX], url[URL_MAX];
    url_encode(text, enc, sizeof enc);
    str_copy(url, W->input_url, sizeof url);
    char *q = strchr(url, '?');
    if (q)
        *q = 0;
    snprintf(W->input_url, sizeof W->input_url, "%s?%s", url, enc);
    start(W->input_url);
}

static void save_download(void)
{
    const char *name = vfs_basename(W->f.url);
    char clean[64];
    str_copy(clean, *name ? name : "download", sizeof clean);
    for (char *c = clean; *c; c++)
        if (*c == '?' || *c == '*' || *c == ':' || *c == '"' || *c == '<' || *c == '>' || *c == '|')
            *c = '_';
    char path[VFS_PATH_MAX], dir[VFS_PATH_MAX];
    vfs_join(dir, sizeof dir, vfs_app_dir("web"), "downloads");
    vfs_mkdirs(dir);
    vfs_join(path, sizeof path, dir, clean);
    bool ok = vfs_write_all(path, W->body, W->f.len) == 0;
    char t[VFS_PATH_MAX * 2 + 200];
    snprintf(t, sizeof t, "# %s\n\nThis is not a text page (%s), so it was %s:\n\n=> %s %s\n%s",
             ok ? "Downloaded" : "Download failed", W->f.mime, ok ? "saved" : "not saved", path, path,
             W->f.truncated ? "\nOnly the first 40 KB arrived: the file is incomplete.\n" : "");
    page_text(W->f.url, "text/gemini", t);
}

static void web_poll(void)
{
    if (!loading)
        return;
    fetch_status_t st = fetch_poll(&W->f);
    if (st == FETCH_BUSY) {
        static uint32_t last;
        if (sys_ms() - last > 250) {            /* the progress figure */
            last = sys_ms();
            app_redraw();
        }
        return;
    }
    switch (st) {
    case FETCH_DONE:
        str_copy(W->url, W->f.url, sizeof W->url);
        W->len = W->f.len;
        if (!str_starts(W->f.mime, "text/") && W->f.mime[0]) {
            save_download();
        } else {
            layout(W->f.mime);
            top = 0;
            if (W->f.truncated)
                app_status("The page is long: only the first 40 KB is shown");
        }
        loaded();
        break;
    case FETCH_REDIRECT: {
        if (++redirects > 5) {
            abandon("Too many redirects");
            break;
        }
        char to[URL_MAX];
        str_copy(to, W->f.meta, sizeof to);
        start(to);
        break;
    }
    case FETCH_INPUT:
        loading = false;
        str_copy(W->input_url, W->f.url, sizeof W->input_url);
        if (W->f.sensitive)
            ui_password(W->f.meta, input_cb, NULL);
        else
            ui_prompt(W->f.meta[0] ? W->f.meta : "Input", "", input_cb, NULL);
        app_redraw();
        break;
    case FETCH_ERROR:
        abandon(W->f.meta);
        break;
    default:
        loading = false;
        break;
    }
}

/* ---------- drawing ---------- */

static uint8_t kind_attr(int kind)
{
    switch (kind) {
    case K_H1: return A_BRIGHT;
    case K_H2: return A_BRIGHT;
    case K_H3: return A_NORMAL;
    case K_LINK: return A_BRIGHT;
    case K_QUOTE: return A_DIM;
    default: return A_NORMAL;
    }
}

static void web_draw(void)
{
    term_clear_app(A_NORMAL);
    int y0 = term_app_top(), rows = view_rows();
    bool hide = loading && W->f.len;          /* the old page is being overwritten */
    if (!hide)
        for (int r = 0; r < rows && top + r < W->nlines; r++) {
            dline_t *d = &W->lines[top + r];
            int y = y0 + r, x = 1;
            uint8_t a = kind_attr(d->kind);
            if (d->kind == K_LINK && d->link == sel)
                a = A_SELECT;
            if (d->kind == K_LINK || d->kind == K_LIST || d->kind == K_QUOTE) {
                if (!d->cont)
                    term_put(x, y, d->kind == K_LINK ? 0x1A : d->kind == K_LIST ? 0x07 : 0xB3, d->kind == K_LINK ? a : A_DIM);
                else if (d->kind == K_QUOTE)
                    term_put(x, y, 0xB3, A_DIM);
                x += 2;
            }
            char buf[TERM_COLS + 1];
            size_t n = MIN((size_t)d->len, sizeof buf - 1);
            memcpy(buf, W->body + d->off, n);
            buf[n] = 0;
            term_putsn(x, y, a, buf, TERM_COLS - x);
            if (d->kind == K_H1 && !d->cont && top + r + 1 < W->nlines && W->lines[top + r + 1].kind != K_H1)
                ;                               /* nothing: headings stand on their own */
        }
    /* the address bar */
    int by = term_app_bottom();
    term_fill(0, by, TERM_COLS, 1, ' ', A_INVERSE);
    char bar[URL_MAX + 64];
    if (loading) {
        if (W->f.len)
            snprintf(bar, sizeof bar, " Loading %s  %u KB", W->f.url, (unsigned)(W->f.len / 1024));
        else
            snprintf(bar, sizeof bar, " Opening %s ...", W->f.url);
    } else if (sel >= 0 && sel < W->nlinks) {
        char u[URL_MAX];
        link_url(sel, u, sizeof u);
        snprintf(bar, sizeof bar, " %c %s", 0x1A, u);
    } else
        snprintf(bar, sizeof bar, " %s", W->url);
    char pos[16] = "";
    if (W->nlines > rows)
        snprintf(pos, sizeof pos, " %3d%% ", MIN(100, (top + rows) * 100 / W->nlines));
    int pl = (int)strlen(pos);
    term_putsn(0, by, A_INVERSE, bar, TERM_COLS - pl - 1);
    term_puts(TERM_COLS - pl, by, A_INVERSE, pos);
    term_cursor(-1, -1);
    app_footer(loading ? "Esc Stop|Bksp Back" : "F1 Help|F2 Address|F3 Home|Tab Link|Enter Open|Bksp Back|Ctrl+D Bookmark");
}

/* ---------- keys ---------- */

static void show_link(int k)
{
    sel = k;
    int l = W->links[k].line, rows = view_rows();
    if (l < top)
        top = l;
    else if (l >= top + rows)
        top = l - rows / 2;
    top = MAX(0, top);
}

static void next_link(int dir)
{
    if (!W->nlinks)
        return;
    int rows = view_rows();
    bool visible = sel >= 0 && W->links[sel].line >= top && W->links[sel].line < top + rows;
    if (!visible) {                             /* start from what is on screen */
        for (int k = dir > 0 ? 0 : W->nlinks - 1; k >= 0 && k < W->nlinks; k += dir)
            if (dir > 0 ? W->links[k].line >= top : W->links[k].line < top + rows) {
                show_link(k);
                return;
            }
        return;
    }
    int k = sel + dir;
    if (k >= 0 && k < W->nlinks)
        show_link(k);
}

static void scroll_to(int t)
{
    int rows = view_rows();
    top = MAX(0, MIN(t, W->nlines - rows));
    if (sel >= 0 && (W->links[sel].line < top || W->links[sel].line >= top + rows)) {
        sel = -1;
        for (int k = 0; k < W->nlinks; k++)
            if (W->links[k].line >= top && W->links[k].line < top + rows) {
                sel = k;
                break;
            }
    }
}

static void address_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text || !*text)
        return;
    char url[URL_MAX];
    str_copy(url, text, sizeof url);
    str_trim(url);
    if (url[0] != '/' && !strstr(url, "://") && !str_starts(url, "about:")) {
        /* a bare name: Gemini, like the address bar of a Gemini browser */
        char t[URL_MAX];
        snprintf(t, sizeof t, "gemini://%s", url);
        str_copy(url, t, sizeof url);
    }
    go(url, true);
}

static void save_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name)
        return;
    char path[VFS_PATH_MAX];
    if (name[0] == '/')
        str_copy(path, name, sizeof path);
    else
        vfs_join(path, sizeof path, vfs_app_dir("web"), name);
    app_status(vfs_write_all(path, W->body, W->len) == 0 ? "Saved" : "Could not save");
}

static void find_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text || !*text)
        return;
    str_copy(W->find, text, sizeof W->find);
    for (int pass = 0; pass < 2; pass++)
        for (int i = pass ? 0 : top + 1; i < (pass ? top + 1 : W->nlines); i++) {
            char buf[TERM_COLS + 1];
            size_t n = MIN((size_t)W->lines[i].len, sizeof buf - 1);
            memcpy(buf, W->body + W->lines[i].off, n);
            buf[n] = 0;
            if (str_istr(buf, W->find)) {
                scroll_to(i);
                if (pass)
                    app_status("Found again from the top");
                app_redraw();
                return;
            }
        }
    app_status("Not found");
}

static const char help[] =
    "BROWSER\n\n"
    "Opens Gemini (gemini://), Gopher (gopher://) and web pages (https://, http://; shown as text).\n\n"
    "F2 / Ctrl+L  type an address        Tab / Shift+Tab  next / previous link\n"
    "Enter        open the link           Backspace  back\n"
    "Arrows, PgUp, PgDn, Home, End  read  F3  home page and bookmarks\n"
    "Ctrl+D  bookmark this page           Ctrl+F  find on the page\n"
    "Ctrl+R  reload                       Ctrl+S  save the page  Ctrl+P  print it\n\n"
    "Gemini servers are trusted on first visit; a changed certificate is refused.";

static void web_key(int key)
{
    int rows = view_rows();
    if (loading && (key == KEY_ESC || key == KEY_BACKSPACE)) {
        fetch_cancel(&W->f);
        abandon("Stopped");
        if (key == KEY_BACKSPACE)
            back();
        return;
    }
    switch (key) {
    case KEY_ESC: app_back(); return;
    case KEY_F1: ui_message(help); return;
    case KEY_UP: scroll_to(top - 1); break;
    case KEY_DOWN: scroll_to(top + 1); break;
    case KEY_PGUP: scroll_to(top - (rows - 1)); break;
    case KEY_PGDN:
    case ' ': scroll_to(top + (rows - 1)); break;
    case KEY_HOME: scroll_to(0); break;
    case KEY_END: scroll_to(W->nlines); break;
    case KEY_TAB: next_link(1); break;
    case KEY_SHIFT | KEY_TAB: next_link(-1); break;
    case KEY_ENTER:
    case KEY_RIGHT:
        if (sel >= 0 && sel < W->nlinks) {
            char u[URL_MAX];
            link_url(sel, u, sizeof u);
            go(u, true);
        }
        return;
    case KEY_BACKSPACE:
    case KEY_LEFT: back(); return;
    case KEY_F2:
    case KEY_CTRL_('l'): ui_prompt("Address", str_starts(W->url, "about:") ? "" : W->url, address_cb, NULL); return;
    case KEY_F3: go(HOME_URL, true); return;
    case KEY_F5:
    case KEY_CTRL_('r'): restore_top = top; start(W->url); return;
    case KEY_CTRL_('d'): {
        if (str_starts(W->url, "about:"))
            return;
        vfile_t *f = vf_open(bookmarks_path(), "a");
        if (f) {
            vf_printf(f, "=> %s %s\n", W->url, W->title);
            vf_close(f);
            app_status("Bookmarked");
        } else
            app_status("Could not save the bookmark");
        return;
    }
    case KEY_CTRL_('f'): ui_prompt("Find", W->find, find_cb, NULL); return;
    case KEY_CTRL_('s'): {
        char name[64];
        const char *b = vfs_basename(W->url);
        snprintf(name, sizeof name, "%s%s", *b && !strchr(b, '?') ? b : "page",
                 str_ends(b, ".gmi") || str_ends(b, ".txt") ? "" : ".gmi");
        ui_prompt("Save the page as", name, save_cb, NULL);
        return;
    }
    case KEY_CTRL_('p'): {
        int pages = print_text(W->title, W->body, W->len);
        app_status(pages < 0 ? "Printing failed" : "Printed");
        return;
    }
    default: return;
    }
    app_redraw();
}

static void web_enter(const char *arg)
{
    W = app_mem(sizeof *W);
    W->f.s = stream_alloc(true);
    top = 0;
    sel = -1;
    loading = pushed = false;
    restore_top = -1;
    if (arg && *arg)
        go(arg, false);
    else
        go(HOME_URL, false);
}

static void web_leave(void)
{
    if (loading)
        fetch_cancel(&W->f);
    loading = false;
    stream_close(W->f.s);
    net_need(NET_WEB, false);
    cfg_save();
}

const app_t app_web = {
    .id = "web", .title = "Browser", .blurb = "Gemini, Gopher and the web as text",
    .enter = web_enter, .leave = web_leave, .key = web_key, .draw = web_draw, .poll = web_poll,
};
