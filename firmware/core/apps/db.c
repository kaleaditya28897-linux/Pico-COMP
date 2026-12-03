/* Cards: a simple card-file database; the address book is one of its files.
 *
 * A database is a text file (.db) anyone can read:
 *     #fields Name|Phone|Email|Address|Birthday|Notes
 *     Name: Ada Lovelace
 *     Phone: +44 20 7946 0000
 *                                     <- a blank line ends a record
 * Type to search every field; Enter opens a card; N adds one. The address book is /emmc/contacts.db
 * and can import and export vCards (.vcf), so contacts move to and from a phone or computer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define MAXREC 1500
#define MAXF 12
#define POOL (120 * 1024)
#define CONTACTS HOME "/contacts.db"
#define SEP '\x1f'                 /* separates field values inside a record */

typedef struct {
    uint32_t off;                  /* "value\x1fvalue\x1f..." in the pool */
} rec_t;

typedef struct {
    rec_t recs[MAXREC];
    char pool[POOL];
    int shown[MAXREC];
} dmem_t;
static dmem_t *D;
_Static_assert(sizeof(dmem_t) <= APP_ARENA, "must fit the app arena");

static int nrec, nshown;
static uint32_t pused;
static char fields[MAXF][24];
static int nfields;
static char path[VFS_PATH_MAX];
static char search[48];
static ui_list_t list;
static bool card;                  /* card view of the selected record */
static ui_list_t flist;            /* field cursor in the card view */
static bool modified;
static int sort_field;
static char vals[MAXF][256];      /* field values of the record being built (one user at a time) */

static const char *const contact_fields[] = {"Name", "Phone", "Email", "Address", "Birthday", "Notes"};

/* ---------- records ---------- */

/* value of field f in record r (into out) */
static void get_field(int r, int f, char *out, size_t n)
{
    const char *s = D->pool + D->recs[r].off;
    for (int i = 0; i < f && s; i++) {
        s = strchr(s, SEP);
        if (s)
            s++;
    }
    out[0] = 0;
    if (!s)
        return;
    size_t k = 0;
    while (*s && *s != SEP && k + 1 < n)
        out[k++] = *s++;
    out[k] = 0;
}

static void compact(void)
{
    uint32_t used = 0;
    for (int done = 0; done < nrec; done++) {
        int best = -1;
        for (int i = 0; i < nrec; i++)
            if (D->recs[i].off >= used && (best < 0 || D->recs[i].off < D->recs[best].off))
                best = i;
        if (best < 0)
            break;
        size_t n = strlen(D->pool + D->recs[best].off) + 1;
        memmove(D->pool + used, D->pool + D->recs[best].off, n);
        D->recs[best].off = used;
        used += (uint32_t)n;
    }
    pused = used;
}

/* stores a record from its field values; r < 0 appends. Returns the index or -1 when full. */
static int put_rec(int r, char v[][256])
{
    char buf[MAXF * 256 + MAXF];
    size_t k = 0;
    for (int f = 0; f < nfields; f++) {
        for (const char *s = v[f]; *s && k < sizeof buf - 2; s++)
            buf[k++] = *s == SEP || *s == '\n' ? ' ' : *s;
        if (f < nfields - 1)
            buf[k++] = SEP;
    }
    buf[k++] = 0;
    if (pused + k > POOL)
        compact();
    if (pused + k > POOL || (r < 0 && nrec == MAXREC)) {
        ui_message("This database is full.");
        return -1;
    }
    if (r < 0)
        r = nrec++;
    memcpy(D->pool + pused, buf, k);
    D->recs[r].off = pused;
    pused += (uint32_t)k;
    modified = true;
    return r;
}

static void del_rec(int r)
{
    memmove(&D->recs[r], &D->recs[r + 1], sizeof D->recs[0] * (size_t)(nrec - r - 1));
    nrec--;
    modified = true;
}

static int cmp_rec(const void *a, const void *b)
{
    char x[64], y[64];
    get_field(*(const int *)a, sort_field, x, sizeof x);
    get_field(*(const int *)b, sort_field, y, sizeof y);
    if (!x[0] != !y[0])
        return !x[0] ? 1 : -1;               /* empty values last */
    int c = strcasecmp(x, y);
    return c ? c : *(const int *)a - *(const int *)b;
}

static bool rec_matches(int r)
{
    if (!search[0])
        return true;
    char v[256];
    for (int f = 0; f < nfields; f++) {
        get_field(r, f, v, sizeof v);
        if (str_istr(v, search))
            return true;
    }
    return false;
}

static void rebuild(void)
{
    nshown = 0;
    for (int i = 0; i < nrec; i++)
        if (rec_matches(i))
            D->shown[nshown++] = i;
    qsort(D->shown, (size_t)nshown, sizeof D->shown[0], cmp_rec);
    list.count = nshown;
    list_fix(&list);
    app_redraw();
}

static int cur(void) { return list.sel >= 0 && list.sel < nshown ? D->shown[list.sel] : -1; }

/* ---------- files ---------- */

static void set_fields(const char *spec)
{
    char b[300];
    str_copy(b, spec, sizeof b);
    char *f[MAXF];
    nfields = str_split(b, '|', f, MAXF);
    for (int i = 0; i < nfields; i++)
        str_copy(fields[i], str_trim(f[i]), sizeof fields[0]);
}

static int field_index(const char *name)
{
    for (int i = 0; i < nfields; i++)
        if (str_iequal(fields[i], name))
            return i;
    return -1;
}

static bool load(const char *p)
{
    nrec = 0;
    pused = 0;
    nfields = 0;
    modified = false;
    str_copy(path, p, sizeof path);
    vfile_t *f = vf_open(p, "r");
    if (!f) {
        if (!strcmp(p, CONTACTS)) {
            for (int i = 0; i < COUNT(contact_fields); i++)
                str_copy(fields[i], contact_fields[i], sizeof fields[0]);
            nfields = COUNT(contact_fields);
        }
        return false;
    }
    bool any = false;
    memset(vals, 0, sizeof vals);
    char line[300];
    for (;;) {
        int n = vf_gets(f, line, sizeof line);
        if (n >= 0 && str_starts(line, "#fields ")) {
            set_fields(line + 8);
            continue;
        }
        if (n < 0 || !*str_trim(line)) {
            if (any && put_rec(-1, vals) < 0)
                break;
            any = false;
            memset(vals, 0, sizeof vals);
            if (n < 0)
                break;
            continue;
        }
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = 0;
        char *name = str_trim(line), *val = str_trim(colon + 1);
        int fi = field_index(name);
        if (fi < 0 && nfields < MAXF) {          /* a field we had not heard of: add it */
            str_copy(fields[nfields], name, sizeof fields[0]);
            fi = nfields++;
        }
        if (fi >= 0) {
            str_copy(vals[fi], val, sizeof vals[0]);
            any = true;
        }
    }
    vf_close(f);
    modified = false;
    return true;
}

static bool save(void)
{
    if (!modified || !path[0])
        return true;
    vfile_t *f = vfs_create(path);
    bool ok = f != NULL;
    if (ok) {
        ok = vf_printf(f, "#fields ") >= 0;
        for (int i = 0; ok && i < nfields; i++)
            ok = vf_printf(f, "%s%s", i ? "|" : "", fields[i]) >= 0;
        ok = ok && vf_printf(f, "\n\n") >= 0;
    }
    for (int r = 0; ok && r < nrec; r++) {
        char v[256];
        for (int i = 0; ok && i < nfields; i++) {
            get_field(r, i, v, sizeof v);
            if (v[0])
                ok = vf_printf(f, "%s: %s\n", fields[i], v) >= 0;
        }
        ok = ok && vf_printf(f, "\n") >= 0;
    }
    if (!f || vfs_commit(f, path, ok) != 0) {
        ui_message("Could not save the database.");
        return false;
    }
    modified = false;
    return true;
}

/* ---------- vCard ---------- */

static bool is_contacts(void) { return field_index("Name") >= 0 && field_index("Phone") >= 0; }

/* vCard text escaping: \, \; \n */
static void vcard_unescape(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            *o++ = *s == 'n' || *s == 'N' ? ' ' : *s;
        } else
            *o++ = *s;
    }
    *o = 0;
}

static int import_vcf(const char *p)
{
    vfile_t *f = vf_open(p, "r");
    if (!f)
        return -1;
    int n = 0, fn = field_index("Name"), ph = field_index("Phone"), em = field_index("Email"),
        ad = field_index("Address"), bd = field_index("Birthday"), no = field_index("Notes");
    char line[300];
    while (vf_gets(f, line, sizeof line) >= 0) {
        str_trim(line);
        if (str_iequal(line, "BEGIN:VCARD")) {
            memset(vals, 0, sizeof vals);
            continue;
        }
        if (str_iequal(line, "END:VCARD")) {
            if (vals[fn][0] && put_rec(-1, vals) >= 0)
                n++;
            continue;
        }
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = 0;
        char *val = colon + 1;
        vcard_unescape(val);
        char *semi = strchr(line, ';');          /* TEL;TYPE=CELL -> TEL */
        if (semi)
            *semi = 0;
        int target = -1;
        if (str_iequal(line, "FN"))
            target = fn;
        else if (str_iequal(line, "TEL"))
            target = ph;
        else if (str_iequal(line, "EMAIL"))
            target = em;
        else if (str_iequal(line, "BDAY"))
            target = bd;
        else if (str_iequal(line, "NOTE"))
            target = no;
        else if (str_iequal(line, "ADR")) {
            /* ;;street;city;region;code;country -> street, city, ... */
            char out[256] = "";
            char *parts[8];
            int np = str_split(val, ';', parts, 8);
            for (int i = 0; i < np; i++)
                if (*str_trim(parts[i])) {
                    if (out[0])
                        str_cat(out, ", ", sizeof out);
                    str_cat(out, parts[i], sizeof out);
                }
            if (ad >= 0)
                str_copy(vals[ad], out, sizeof vals[0]);
            continue;
        }
        if (target < 0)
            continue;
        if (vals[target][0] && target != fn) {   /* a second phone or email: keep both */
            str_cat(vals[target], ", ", sizeof vals[0]);
            str_cat(vals[target], val, sizeof vals[0]);
        } else
            str_copy(vals[target], val, sizeof vals[0]);
    }
    vf_close(f);
    return n;
}

static void vcard_put(vfile_t *f, bool *ok, const char *key, const char *v)
{
    if (!*v || !*ok)
        return;
    char e[300];
    size_t k = 0;
    for (; *v && k < sizeof e - 3; v++) {
        if (*v == ',' || *v == ';' || *v == '\\')
            e[k++] = '\\';
        e[k++] = *v;
    }
    e[k] = 0;
    *ok = vf_printf(f, "%s:%s\r\n", key, e) >= 0;
}

static int export_vcf(const char *p)
{
    vfile_t *f = vfs_create(p);
    if (!f)
        return -1;
    bool ok = true;
    int fn = field_index("Name"), ph = field_index("Phone"), em = field_index("Email"),
        ad = field_index("Address"), bd = field_index("Birthday"), no = field_index("Notes");
    for (int r = 0; ok && r < nrec; r++) {
        char v[256];
        ok = vf_printf(f, "BEGIN:VCARD\r\nVERSION:3.0\r\n") >= 0;
        get_field(r, fn, v, sizeof v);
        vcard_put(f, &ok, "FN", v);
        /* N: family;given -- a best guess from "Given Family" */
        char *sp = strrchr(v, ' ');
        if (ok) {
            if (sp)
                ok = vf_printf(f, "N:%s;%.*s;;;\r\n", sp + 1, (int)(sp - v), v) >= 0;
            else
                ok = vf_printf(f, "N:%s;;;;\r\n", v) >= 0;
        }
        if (ph >= 0) {
            get_field(r, ph, v, sizeof v);
            char *parts[4];
            int np = str_split(v, ',', parts, 4);
            for (int i = 0; i < np; i++)
                vcard_put(f, &ok, "TEL", str_trim(parts[i]));
        }
        if (em >= 0) {
            get_field(r, em, v, sizeof v);
            char *parts[4];
            int np = str_split(v, ',', parts, 4);
            for (int i = 0; i < np; i++)
                vcard_put(f, &ok, "EMAIL", str_trim(parts[i]));
        }
        if (ad >= 0) {
            get_field(r, ad, v, sizeof v);
            if (v[0] && ok)
                ok = vf_printf(f, "ADR:;;%s;;;;\r\n", v) >= 0;
        }
        if (bd >= 0) {
            get_field(r, bd, v, sizeof v);
            vcard_put(f, &ok, "BDAY", v);
        }
        if (no >= 0) {
            get_field(r, no, v, sizeof v);
            vcard_put(f, &ok, "NOTE", v);
        }
        ok = ok && vf_printf(f, "END:VCARD\r\n") >= 0;
    }
    return vfs_commit(f, p, ok) == 0 ? nrec : -1;
}

/* ---------- drawing ---------- */

static void item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)attr;
    (void)ctx;
    int r = D->shown[i];
    /* first three fields in columns */
    int k = 0;
    static const int w[] = {26, 22, 30};
    for (int f = 0; f < nfields && f < 3 && k < n - 1; f++) {
        char v[64];
        get_field(r, f, v, sizeof v);
        k += snprintf(out + k, (size_t)(n - k), "%-*.*s ", w[f], w[f], v);
    }
}

static void field_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)attr;
    (void)ctx;
    char v[256];
    get_field(cur(), i, v, sizeof v);
    snprintf(out, (size_t)n, "%12.12s: %s", fields[i], v);
}

static void db_draw(void)
{
    int top = term_app_top();
    const char *name = vfs_basename(path);
    if (card && cur() >= 0) {
        char v[256];
        get_field(cur(), 0, v, sizeof v);
        term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
        term_printf(0, top, A_INVERSE, " %s", v);
        flist.count = nfields;
        list_draw(&flist, 2, top + 2, TERM_COLS - 4, term_app_rows() - 2, field_item, NULL);
        app_footer("Enter Edit field|Up/Dn Field|PgUp/PgDn Card|Del Delete card|^P Print|Esc List");
        return;
    }
    term_printf(1, top, A_BRIGHT, "%s: %d of %d cards%s%s", name, nshown, nrec, search[0] ? "   search: " : "",
                search);
    char head[TERM_COLS + 1] = "";
    int k = 0;
    static const int w[] = {26, 22, 30};
    for (int f = 0; f < nfields && f < 3; f++)
        k += snprintf(head + k, sizeof head - (size_t)k, "%-*.*s ", w[f], w[f], fields[f]);
    term_puts(1, top + 1, A_DIM, head);
    list_draw(&list, 0, top + 2, TERM_COLS, term_app_rows() - 2, item, NULL);
    if (!nrec)
        term_puts(4, top + 4, A_DIM, "No cards yet. Press Ins to add one.");
    app_footer(is_contacts() ? "Type Search|Enter Open|Ins New|F3 Sort|F4 Files|F7 Import vCard|F8 Export|^P Print"
                             : "Type Search|Enter Open|Ins New|F3 Sort|F4 Files|F6 Fields|^P Print|Esc Back");
}

/* ---------- actions ---------- */

static int edit_field;

static void edit_cb(const char *s, void *ctx)
{
    (void)ctx;
    int r = cur();
    if (!s || r < 0)
        return;
    for (int f = 0; f < nfields; f++)
        get_field(r, f, vals[f], sizeof vals[0]);
    str_copy(vals[edit_field], s, sizeof vals[0]);
    put_rec(r, vals);
    save();
    app_redraw();
}

static void new_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || !*s)
        return;
    memset(vals, 0, sizeof vals);
    str_copy(vals[0], s, sizeof vals[0]);
    int r = put_rec(-1, vals);
    if (r < 0)
        return;
    save();
    search[0] = 0;
    rebuild();
    for (int i = 0; i < nshown; i++)
        if (D->shown[i] == r)
            list.sel = i;
    list_fix(&list);
    card = true;                             /* straight on to the other fields */
    flist.sel = nfields > 1 ? 1 : 0;
    app_redraw();
}

static void delete_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes || cur() < 0)
        return;
    del_rec(cur());
    save();
    card = false;
    rebuild();
}

static void sort_cb(int k, void *ctx)
{
    (void)ctx;
    if (k >= 0) {
        sort_field = k;
        rebuild();
    }
}

static void open_db(const char *p)
{
    save();
    load(p);
    search[0] = 0;
    card = false;
    list.sel = 0;
    sort_field = 0;
    cfg_set("db_last", p);
    rebuild();
}

static void pick_cb(const char *p, void *ctx)
{
    (void)ctx;
    if (!p)
        return;
    if (str_ends(p, ".vcf")) {               /* opening a vCard file imports it into contacts */
        open_db(CONTACTS);
        int n = import_vcf(p);
        save();
        rebuild();
        char m[64];
        snprintf(m, sizeof m, "Imported %d contacts", n < 0 ? 0 : n);
        app_status(m);
        return;
    }
    open_db(p);
}

static void fields_cb(const char *s, void *ctx)
{
    (void)ctx;
    if (!s || !*s)
        return;
    if (nrec) {
        ui_message("Fields can only be set while the database is empty.");
        return;
    }
    set_fields(s);
    modified = true;
    save();
    rebuild();
}

static void import_cb(const char *p, void *ctx)
{
    (void)ctx;
    if (!p)
        return;
    int n = import_vcf(p);
    save();
    rebuild();
    char m[64];
    snprintf(m, sizeof m, n < 0 ? "Could not read the file" : "Imported %d contacts", n);
    app_status(m);
}

static void export_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name)
        return;
    char p[VFS_PATH_MAX];
    if (name[0] == '/')
        str_copy(p, name, sizeof p);
    else
        vfs_join(p, sizeof p, HOME, name);
    int n = export_vcf(p);
    char m[64];
    snprintf(m, sizeof m, n < 0 ? "Could not write the file" : "Exported %d contacts", n);
    app_status(m);
}

static void print_db(void)
{
    size_t cap, n = 0;
    char *buf = scratch(&cap);
    int from = card ? list.sel : 0, to = card ? list.sel + 1 : nshown;
    for (int i = from; i < to && i >= 0; i++) {
        int r = D->shown[i];
        for (int f = 0; f < nfields; f++) {
            char v[256];
            get_field(r, f, v, sizeof v);
            if (v[0] && n + 300 < cap)
                n += (size_t)snprintf(buf + n, cap - n, "%s: %s\n", fields[f], v);
        }
        if (n + 2 < cap)
            n += (size_t)snprintf(buf + n, cap - n, "\n");
    }
    app_status(print_text(vfs_basename(path), buf, n) >= 0 ? "Printed" : "Printer not ready");
}

/* address labels: the name, then the address lines, each label exactly label_lines tall */
static void print_labels(void)
{
    int ll = CLAMP(cfg_get_int("label_lines", 6), 3, 40), lc = CLAMP(cfg_get_int("label_cols", 34), 10, 200);
    size_t cap, n = 0;
    char *buf = scratch(&cap);
    static const char *const parts[] = {"company", "organi", "addr", "street", "city", "town", "state", "zip", "post", "country"};
    int from = card ? list.sel : 0, to = card ? list.sel + 1 : nshown, count = 0;
    int name_f = field_index("Name");
    for (int i = from; i < to && i >= 0 && n + (size_t)(ll * (lc + 1)) + 4 < cap; i++) {
        int r = D->shown[i];
        char lines[12][80];                     /* (a label has room for a few lines only) */
        int nl = 0, maxl = MIN(ll, 12);
        char v[256];
        if (name_f >= 0) {
            get_field(r, name_f, v, sizeof v);
            if (v[0])
                str_copy(lines[nl++], v, sizeof lines[0]);
        }
        for (int f = 0; f < nfields && nl < maxl; f++) {
            bool want = false;
            char low[24];
            str_copy(low, fields[f], sizeof low);
            for (char *c = low; *c; c++)
                *c = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
            for (size_t k = 0; k < COUNT(parts); k++)
                if (strstr(low, parts[k]))
                    want = true;
            if (!want || f == name_f)
                continue;
            get_field(r, f, v, sizeof v);
            /* "12 High St, Springfield, 12345": a line per part when it is too wide */
            for (char *p = v; *p && nl < maxl;) {
                char *comma = strstr(p, ", ");
                if (strlen(p) <= (size_t)lc || !comma) {
                    str_copy(lines[nl++], p, sizeof lines[0]);
                    break;
                }
                *comma = 0;
                str_copy(lines[nl++], p, sizeof lines[0]);
                p = comma + 2;
            }
        }
        if (nl < 2)
            continue;                           /* no address: no label */
        for (int k = 0; k < ll; k++) {
            if (k < nl && k < ll - 1)            /* the last line stays blank: the gap */
                n += (size_t)snprintf(buf + n, cap - n, "%.*s", lc, lines[k]);
            buf[n++] = '\n';
        }
        count++;
    }
    if (!count) {
        app_status("No cards with an address to print");
        return;
    }
    char m[64];
    snprintf(m, sizeof m, print_raw("labels", buf, n) >= 0 ? "Printed %d labels" : "Printer not ready", count);
    app_status(m);
}

static void print_cb(int i, void *ctx)
{
    (void)ctx;
    if (i == 0)
        print_db();
    else if (i == 1)
        print_labels();
}

static void print_menu(void)
{
    static const char *items[2];
    items[0] = card ? "Print this card" : "Print the list (the cards shown)";
    items[1] = card ? "Print an address label for it" : "Print address labels (the cards shown)";
    ui_choose("Print", items, 2, 0, print_cb, NULL);
}

static void db_key(int key)
{
    if (card) {
        if (list_key(&flist, key)) {
            app_redraw();
            return;
        }
        switch (key) {
        case KEY_ESC: card = false; rebuild(); return;
        case KEY_ENTER:
            if (cur() >= 0 && flist.sel >= 0) {
                char v[256];
                get_field(cur(), flist.sel, v, sizeof v);
                edit_field = flist.sel;
                ui_prompt(fields[flist.sel], v, edit_cb, NULL);
            }
            return;
        case KEY_PGUP: if (list.sel > 0) list.sel--; break;
        case KEY_PGDN: if (list.sel < nshown - 1) list.sel++; break;
        case KEY_DELETE: ui_confirm("Delete this card?", delete_cb, NULL); return;
        case KEY_CTRL_('p'): print_menu(); return;
        default: return;
        }
        app_redraw();
        return;
    }
    if (list_key(&list, key)) {
        app_redraw();
        return;
    }
    switch (key) {
    case KEY_ESC:
        if (search[0]) {
            search[0] = 0;
            rebuild();
        } else
            app_back();
        return;
    case KEY_ENTER:
        if (cur() >= 0) {
            card = true;
            flist.sel = 0;
            flist.top = 0;
        }
        break;
    case KEY_INSERT: case KEY_CTRL_('n'):
        ui_prompt(nfields ? fields[0] : "Name", "", new_cb, NULL);
        return;
    case KEY_DELETE:
        if (cur() >= 0)
            ui_confirm("Delete this card?", delete_cb, NULL);
        return;
    case KEY_BACKSPACE: {
        size_t l = strlen(search);
        if (l) {
            search[l - 1] = 0;
            rebuild();
        }
        return;
    }
    case KEY_F3: {
        static const char *names[MAXF];
        for (int i = 0; i < nfields; i++)
            names[i] = fields[i];
        ui_choose("Sort by", names, nfields, sort_field, sort_cb, NULL);
        return;
    }
    case KEY_F4: ui_pick_file("Open database", HOME, ".db", true, pick_cb, NULL); return;
    case KEY_F6: {
        char spec[300] = "";
        for (int i = 0; i < nfields; i++) {
            if (i)
                str_cat(spec, "|", sizeof spec);
            str_cat(spec, fields[i], sizeof spec);
        }
        ui_prompt("Fields, separated by |", spec, fields_cb, NULL);
        return;
    }
    case KEY_F7:
        if (is_contacts())
            ui_pick_file("Import vCard file", HOME, ".vcf", false, import_cb, NULL);
        return;
    case KEY_F8:
        if (is_contacts())
            ui_prompt("Export all contacts to", "contacts.vcf", export_cb, NULL);
        return;
    case KEY_CTRL_('p'): print_menu(); return;
    default:
        if (KEY_IS_CHAR(key) && strlen(search) < sizeof search - 1) {
            size_t l = strlen(search);
            search[l] = (char)key;
            search[l + 1] = 0;
            rebuild();
        }
        return;
    }
    app_redraw();
}

static void db_enter(const char *arg)
{
    D = app_mem(sizeof *D);
    const char *p = arg && *arg ? arg : path[0] ? path : cfg_get("db_last", CONTACTS);
    int sel = list.sel;
    bool was_card = card;
    bool same = !strcmp(p, path);
    if (str_ends(p, ".vcf")) {
        pick_cb(p, NULL);
        return;
    }
    load(p);
    rebuild();
    if (same) {
        list.sel = sel;
        list_fix(&list);
        card = was_card;
    } else {
        card = false;
        search[0] = 0;
    }
}

static void db_leave(void) { save(); }

const app_t app_db = {
    .id = "db", .title = "Cards", .blurb = "Address book and card-file databases",
    .enter = db_enter, .leave = db_leave, .key = db_key, .draw = db_draw, .save = db_leave,
};

/* For Mail: the e-mail address of the contact whose name or address starts with / contains `q`.
 * Reads the file directly so it works from any app. Returns false if nothing matches. */
bool contacts_find_email(const char *q, char *name, size_t nn, char *email, size_t ne)
{
    vfile_t *f = vf_open(CONTACTS, "r");
    if (!f || !*q) {
        if (f)
            vf_close(f);
        return false;
    }
    char line[300], cur_name[128] = "", cur_mail[128] = "";
    bool found = false;
    for (;;) {
        int n = vf_gets(f, line, sizeof line);
        if (n < 0 || !*str_trim(line)) {
            if (cur_mail[0] && (str_istr(cur_name, q) || str_istr(cur_mail, q))) {
                str_copy(name, cur_name, nn);
                char *comma = strchr(cur_mail, ',');
                if (comma)
                    *comma = 0;
                str_copy(email, cur_mail, ne);
                found = true;
                break;
            }
            cur_name[0] = cur_mail[0] = 0;
            if (n < 0)
                break;
            continue;
        }
        if (str_starts(line, "Name:"))
            str_copy(cur_name, str_trim(line + 5), sizeof cur_name);
        else if (str_starts(line, "Email:"))
            str_copy(cur_mail, str_trim(line + 6), sizeof cur_mail);
    }
    vf_close(f);
    return found;
}
