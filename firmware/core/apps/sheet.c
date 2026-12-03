/* Sheet: a spreadsheet. Columns A-Z, rows 1-999. A cell holds a number, text, or a formula starting
 * with "=" (=A1*2, =SUM(B2:B9), =IF(C3>0,"yes","no")). $A$1 keeps a reference fixed when copying.
 * Recalculation is iterative (row-major passes until nothing changes), so long chains cost passes
 * rather than stack; a loop that never settles shows #CIRC.
 *
 * Files: .sht keeps formulas, formats and column widths (one "A1|fmt|text" line per cell, "#width"
 * lines); .csv is read and written as plain comma-separated text (formulas are kept as =text). */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/expr.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define NCOLS 26
#define NROWS 999
#define MAXCELLS 2500
#define TPOOL (48 * 1024)
#define DEFW 10
#define MAXPASS 60

enum { F_GENERAL, F_FIXED2, F_INT, F_PERCENT, F_MONEY, F_COUNT };
static const char *const fmt_names[] = {"general", "0.00", "integer", "percent", "money"};

enum { E_NONE, E_ERR, E_CIRC };

typedef struct {
    uint16_t row;      /* 0-based */
    uint8_t col;
    uint8_t fmt;
    uint8_t err;
    bool is_str;       /* the value is text (a label, or a formula giving text) */
    bool formula;
    uint32_t text;     /* offset into tpool */
    double val;
} scell_t;

typedef struct {
    scell_t cells[MAXCELLS];
    char tpool[TPOOL];
    char sval[MAXCELLS][20];   /* text results of formulas (shortened) */
} smem_t;
static smem_t *S;
_Static_assert(sizeof(smem_t) <= APP_ARENA, "Sheet state must fit the app arena");
_Static_assert(MAXCELLS * 3 + 2048 <= SCRATCH_SIZE, "recalc's order and state must fit the scratch buffer");
#define cells (S->cells)
#define tpool (S->tpool)

static int ncells;
static uint32_t tused;
static int cx, cy, ox, oy;     /* cursor and scroll origin */
static uint8_t width[NCOLS];
static char path[VFS_PATH_MAX];
static bool modified;
static bool editing;
static ui_input_t in;
static char clip_text[256];
static int clip_r, clip_c;
static bool clip_full;
static bool circ;

/* ---------- cells ---------- */

static bool sorted = true;     /* cells are in row-major order (after recalc) */

static int find(int r, int c)
{
    if (sorted) {
        int key = r * NCOLS + c, lo = 0, hi = ncells - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2, k = cells[mid].row * NCOLS + cells[mid].col;
            if (k == key)
                return mid;
            if (k < key)
                lo = mid + 1;
            else
                hi = mid - 1;
        }
        return -1;
    }
    for (int i = 0; i < ncells; i++)
        if (cells[i].row == r && cells[i].col == c)
            return i;
    return -1;
}

static const char *ctext(const scell_t *e) { return tpool + e->text; }

static void compact_pool(void)
{
    /* rewrite all texts in cell order into the start of the pool */
    uint32_t used = 0;
    for (int pass = 0; pass < ncells; pass++) {
        int best = -1;
        for (int i = 0; i < ncells; i++)
            if (cells[i].text >= used && (best < 0 || cells[i].text < cells[best].text))
                best = i;
        if (best < 0)
            break;
        size_t n = strlen(tpool + cells[best].text) + 1;
        memmove(tpool + used, tpool + cells[best].text, n);
        cells[best].text = used;
        used += (uint32_t)n;
    }
    tused = used;
}

static bool set_text(int r, int c, const char *t)
{
    int i = find(r, c);
    if (!*t) {
        if (i >= 0) {
            memmove(&cells[i], &cells[i + 1], sizeof cells[0] * (size_t)(ncells - i - 1));
            memmove(&S->sval[i], &S->sval[i + 1], sizeof S->sval[0] * (size_t)(ncells - i - 1));
            ncells--;
        }
        modified = true;
        return true;
    }
    size_t n = strlen(t) + 1;
    if (tused + n > TPOOL)
        compact_pool();
    if (tused + n > TPOOL || (i < 0 && ncells == MAXCELLS)) {
        ui_message("The sheet is full.");
        return false;
    }
    if (i < 0) {
        i = ncells++;
        sorted = false;
        memset(&cells[i], 0, sizeof cells[i]);
        cells[i].row = (uint16_t)r;
        cells[i].col = (uint8_t)c;
    }
    memcpy(tpool + tused, t, n);
    cells[i].text = tused;
    tused += (uint32_t)n;
    cells[i].formula = t[0] == '=';
    if (!cells[i].formula) {
        char *end;
        double d = strtod(t, &end);
        while (*end == ' ')
            end++;
        bool pct = *end == '%';
        if (pct)
            end++;
        if (end != t && !*end && (isdigit((unsigned char)t[0]) || t[0] == '-' || t[0] == '.' || t[0] == '+')) {
            cells[i].is_str = false;
            cells[i].val = pct ? d / 100 : d;
            if (pct && cells[i].fmt == F_GENERAL)
                cells[i].fmt = F_PERCENT;
        } else {
            cells[i].is_str = true;
            cells[i].val = 0;
        }
    }
    modified = true;
    return true;
}

/* ---------- references ---------- */

static bool parse_ref(const char *s, int *r, int *c)
{
    while (*s == '$')
        s++;
    if (!isalpha((unsigned char)*s))
        return false;
    int col = toupper((unsigned char)*s++) - 'A';
    while (*s == '$')
        s++;
    if (!isdigit((unsigned char)*s))
        return false;
    int row = atoi(s) - 1;
    while (isdigit((unsigned char)*s))
        s++;
    if (*s || col < 0 || col >= NCOLS || row < 0 || row >= NROWS)
        return false;
    *r = row;
    *c = col;
    return true;
}

static void ref_name(int r, int c, char out[8]) { snprintf(out, 8, "%c%d", 'A' + c, r + 1); }

/* rewrites every cell reference in a formula: fn(&row, &col, row_abs, col_abs) may change them and
 * returns false to make the reference #REF (deleted). Strings and function names are left alone. */
typedef bool (*ref_fn)(int *r, int *c, bool ra, bool ca, void *ctx);

static void rewrite(const char *in_, char *out, size_t n, ref_fn fn, void *ctx, bool keep_dollar)
{
    size_t k = 0;
    const char *s = in_;
    while (*s && k < n - 12) {
        if (*s == '"') {
            do
                out[k++] = *s++;
            while (*s && *s != '"' && k < n - 12);
            if (*s == '"')
                out[k++] = *s++;
            continue;
        }
        bool boundary = s == in_ || !(isalnum((unsigned char)s[-1]) || s[-1] == '$' || s[-1] == '.');
        if (boundary && (isalpha((unsigned char)*s) || *s == '$')) {
            const char *p = s;
            bool ca = *p == '$';
            if (ca)
                p++;
            const char *letters = p;
            while (isalpha((unsigned char)*p))
                p++;
            int nl = (int)(p - letters);
            bool ra = *p == '$';
            const char *digits = ra ? p + 1 : p;
            const char *q = digits;
            while (isdigit((unsigned char)*q))
                q++;
            if (nl == 1 && q > digits && !isalnum((unsigned char)*q) && *q != '(' && *q != '$') {
                int c = toupper((unsigned char)*letters) - 'A', r = atoi(digits) - 1;
                if (fn(&r, &c, ra, ca, ctx) && r >= 0 && r < NROWS && c >= 0 && c < NCOLS)
                    k += (size_t)snprintf(out + k, n - k, "%s%c%s%d", ca && keep_dollar ? "$" : "", 'A' + c,
                                          ra && keep_dollar ? "$" : "", r + 1);
                else
                    k += (size_t)snprintf(out + k, n - k, "#REF");
                s = q;
                continue;
            }
            /* a word (function name, LEFT$...): copy it whole */
            if (ca)
                out[k++] = *s++;
            while ((isalnum((unsigned char)*s) || *s == '$') && k < n - 12)
                out[k++] = *s++;
            continue;
        }
        out[k++] = *s++;
    }
    out[k] = 0;
}

static bool strip_fn(int *r, int *c, bool ra, bool ca, void *ctx)
{
    (void)r, (void)c, (void)ra, (void)ca, (void)ctx;
    return true;
}

typedef struct {
    int dr, dc;
} move_t;

static bool move_fn(int *r, int *c, bool ra, bool ca, void *ctx)
{
    move_t *m = ctx;
    if (!ra)
        *r += m->dr;
    if (!ca)
        *c += m->dc;
    return true;
}

typedef struct {
    int at, delta;     /* rows >= at move by delta; delta < 0 deletes row at */
} rows_t;

static bool rows_fn(int *r, int *c, bool ra, bool ca, void *ctx)
{
    (void)c, (void)ra, (void)ca;
    rows_t *m = ctx;
    if (m->delta < 0 && *r == m->at)
        return false;
    if (*r >= m->at + (m->delta < 0 ? 1 : 0))
        *r += m->delta;
    return true;
}

/* ---------- evaluation ---------- */

static bool get_cell(expr_ctx_t *c, const char *name, value_t *out)
{
    (void)c;
    int r, col;
    if (!parse_ref(name, &r, &col))
        return false;
    int i = find(r, col);
    if (i < 0)
        value_num(out, 0);
    else if (cells[i].err) {
        c->error = cells[i].err == E_CIRC ? "#CIRC" : "#ERR";   /* the error spreads to dependents */
        return false;
    } else if (cells[i].is_str)
        value_str(out, cells[i].formula ? S->sval[i] : ctext(&cells[i]));
    else
        value_num(out, cells[i].val);
    return true;
}

static bool get_range(expr_ctx_t *c, const char *from, const char *to, double *sum, double *mn, double *mx, int *count)
{
    (void)c;
    int r1, c1, r2, c2;
    if (!parse_ref(from, &r1, &c1) || !parse_ref(to, &r2, &c2))
        return false;
    if (r1 > r2) { int t = r1; r1 = r2; r2 = t; }
    if (c1 > c2) { int t = c1; c1 = c2; c2 = t; }
    *sum = 0;
    *count = 0;
    for (int i = 0; i < ncells; i++) {
        scell_t *e = &cells[i];
        if (e->row < r1 || e->row > r2 || e->col < c1 || e->col > c2 || e->is_str || e->err)
            continue;
        if (e->formula && e->err)
            continue;
        *sum += e->val;
        *mn = *count ? MIN(*mn, e->val) : e->val;
        *mx = *count ? MAX(*mx, e->val) : e->val;
        (*count)++;
    }
    return true;
}

static int by_pos(const void *a, const void *b)
{
    const scell_t *x = a, *y = b;
    return x->row != y->row ? x->row - y->row : x->col - y->col;
}

/* the next reference in a formula from *pos: a cell (r1 == r2, c1 == c2) or a range A1:B9 */
static bool next_ref(const char *t, int *pos, int *r1, int *c1, int *r2, int *c2)
{
    const char *s = t + *pos;
    while (*s) {
        if (*s == '"') {
            s = strchr(s + 1, '"');
            if (!s)
                break;
            s++;
            continue;
        }
        bool boundary = s == t || !(isalnum((unsigned char)s[-1]) || s[-1] == '$' || s[-1] == '.');
        if (!boundary || !(isalpha((unsigned char)*s) || *s == '$')) {
            s++;
            continue;
        }
        const char *p = s;
        if (*p == '$')
            p++;
        const char *letters = p;
        while (isalpha((unsigned char)*p))
            p++;
        bool one = p - letters == 1;
        if (*p == '$')
            p++;
        const char *digits = p;
        while (isdigit((unsigned char)*p))
            p++;
        if (!one || p == digits || isalnum((unsigned char)*p) || *p == '(' || *p == '$') {
            while (isalnum((unsigned char)*s) || *s == '$')       /* skip the whole word */
                s++;
            continue;
        }
        *c1 = toupper((unsigned char)*letters) - 'A';
        *r1 = atoi(digits) - 1;
        *r2 = *r1;
        *c2 = *c1;
        if (*p == ':') {
            const char *q = p + 1;
            if (*q == '$')
                q++;
            if (isalpha((unsigned char)*q)) {
                int cc = toupper((unsigned char)*q) - 'A';
                q++;
                if (*q == '$')
                    q++;
                if (isdigit((unsigned char)*q)) {
                    *c2 = cc;
                    *r2 = atoi(q) - 1;
                    while (isdigit((unsigned char)*q))
                        q++;
                    p = q;
                }
            }
        }
        if (*r1 > *r2) { int x = *r1; *r1 = *r2; *r2 = x; }
        if (*c1 > *c2) { int x = *c1; *c1 = *c2; *c2 = x; }
        *pos = (int)(p - t);
        return true;
    }
    *pos = (int)strlen(t);
    return false;
}

/* evaluation order: an iterative depth-first search over formula cells (no recursion, so a long
 * chain cannot overflow the stack). A reference back into the current path is a loop: #CIRC.
 * Returns false if the scratch stack ran out (then recalc falls back to repeated passes). */
static bool topo_order(int16_t *order, int *norder, uint8_t *state, int16_t *stack, int stack_max)
{
    enum { WHITE, GREY, BLACK };
    memset(state, WHITE, (size_t)ncells);
    *norder = 0;
    for (int root = 0; root < ncells; root++) {
        if (!cells[root].formula || state[root] != WHITE)
            continue;
        int sp = 0;
        stack[sp++] = (int16_t)root;
        while (sp) {
            int e = stack[--sp];
            bool done = e < 0;
            int n = done ? -e - 1 : e;
            if (done) {
                state[n] = BLACK;
                order[(*norder)++] = (int16_t)n;
                continue;
            }
            if (state[n] != WHITE)
                continue;
            state[n] = GREY;
            if (sp + 1 > stack_max)
                return false;
            stack[sp++] = (int16_t)(-n - 1);                     /* finish n after its inputs */
            const char *t = ctext(&cells[n]) + 1;
            int pos = 0, r1, c1, r2, c2;
            while (next_ref(t, &pos, &r1, &c1, &r2, &c2)) {
                for (int r = r1; r <= r2 && r < NROWS; r++)
                    for (int c = c1; c <= c2 && c < NCOLS; c++) {
                        int m = find(r, c);
                        if (m < 0 || !cells[m].formula)
                            continue;
                        if (state[m] == GREY) {                  /* back on our own path */
                            cells[m].err = E_CIRC;
                            cells[n].err = E_CIRC;
                        } else if (state[m] == WHITE) {
                            if (sp + 1 > stack_max)
                                return false;
                            stack[sp++] = (int16_t)m;
                        }
                    }
            }
        }
    }
    return true;
}

static void eval_cell(int i, expr_ctx_t *ctx)
{
    scell_t *e = &cells[i];
    char g[300];
    rewrite(ctext(e) + 1, g, sizeof g, strip_fn, NULL, false);   /* $A$1 -> A1 */
    value_t v;
    if (strstr(g, "#REF") || !expr_eval_str(ctx, g, &v)) {
        e->err = ctx->error && !strcmp(ctx->error, "#CIRC") ? E_CIRC : E_ERR;
        e->val = 0;
        e->is_str = false;
        return;
    }
    e->err = E_NONE;
    e->is_str = v.is_str;
    e->val = v.is_str ? 0 : v.num;
    if (v.is_str)
        str_copy(S->sval[i], v.str, sizeof S->sval[0]);
}

static void recalc(void)
{
    qsort(cells, (size_t)ncells, sizeof cells[0], by_pos);
    sorted = true;
    for (int i = 0; i < ncells; i++)
        if (cells[i].formula) {
            cells[i].err = E_NONE;
            cells[i].val = 0;
            cells[i].is_str = false;
            S->sval[i][0] = 0;
        }
    expr_ctx_t ctx = {.get = get_cell, .range = get_range};
    size_t cap;
    char *mem = scratch(&cap);
    int16_t *order = (int16_t *)mem;
    uint8_t *state = (uint8_t *)(order + MAXCELLS);
    int16_t *stack = (int16_t *)(mem + ((MAXCELLS * 3 + 1) & ~1));
    int stack_max = (int)((cap - (size_t)((MAXCELLS * 3 + 1) & ~1)) / sizeof *stack);
    int norder;
    circ = false;
    if (topo_order(order, &norder, state, stack, stack_max)) {
        for (int k = 0; k < norder; k++) {
            int i = order[k];
            if (cells[i].err == E_CIRC) {
                circ = true;
                continue;
            }
            eval_cell(i, &ctx);
        }
        return;
    }
    /* fallback for huge dependency fans: passes until nothing changes */
    for (int pass = 0; pass < MAXPASS; pass++) {
        bool changed = false;
        for (int i = 0; i < ncells; i++) {
            if (!cells[i].formula)
                continue;
            scell_t before = cells[i];
            char sv[sizeof S->sval[0]];
            memcpy(sv, S->sval[i], sizeof sv);
            eval_cell(i, &ctx);
            if (before.err != cells[i].err || before.val != cells[i].val || before.is_str != cells[i].is_str ||
                memcmp(sv, S->sval[i], sizeof sv))
                changed = true;
        }
        if (!changed)
            return;
    }
    circ = true;
    for (int i = 0; i < ncells; i++)
        if (cells[i].formula)
            cells[i].err = E_CIRC;
}

/* ---------- display ---------- */

static void fmt_value(const scell_t *e, int idx, char *out, int w)
{
    if (e->err) {
        str_copy(out, e->err == E_CIRC ? "#CIRC" : "#ERR", (size_t)w + 1);
        return;
    }
    if (e->is_str) {
        str_copy(out, e->formula ? S->sval[idx] : ctext(e), (size_t)w + 1);
        return;
    }
    char b[40];
    double d = e->val;
    switch (e->fmt) {
    case F_FIXED2: snprintf(b, sizeof b, "%.2f", d); break;
    case F_INT: snprintf(b, sizeof b, "%.0f", d); break;
    case F_PERCENT: snprintf(b, sizeof b, "%.1f%%", d * 100); break;
    case F_MONEY: {
        /* 1,234.50 */
        char t[40];
        snprintf(t, sizeof t, "%.2f", fabs(d));
        int intlen = (int)(strchr(t, '.') - t);
        int k = 0;
        if (d < 0)
            b[k++] = '-';
        for (int i = 0; t[i]; i++) {
            if (i < intlen && i > 0 && (intlen - i) % 3 == 0)
                b[k++] = ',';
            b[k++] = t[i];
        }
        b[k] = 0;
        break;
    }
    default: {
        value_t v;
        value_num(&v, d);
        expr_format(&v, b, sizeof b);
        if ((int)strlen(b) > w)
            snprintf(b, sizeof b, "%.*G", MAX(1, w - 5), d);
    }
    }
    if ((int)strlen(b) > w) {
        memset(out, '#', (size_t)w);
        out[w] = 0;
    } else
        snprintf(out, (size_t)w + 1, "%*s", w, b);
}

static int visible_cols(int from)
{
    int x = 4, n = 0;
    for (int c = from; c < NCOLS && x + width[c] <= TERM_COLS; c++) {
        x += width[c];
        n++;
    }
    return n;
}

static void fix_scroll(void)
{
    int rows = term_app_rows() - 3;
    if (cy < oy)
        oy = cy;
    if (cy >= oy + rows)
        oy = cy - rows + 1;
    if (cx < ox)
        ox = cx;
    while (cx >= ox + visible_cols(ox))
        ox++;
}

static void sheet_draw(void)
{
    int top = term_app_top();
    fix_scroll();
    /* line 1: cell name and contents / editor */
    char nm[8];
    ref_name(cy, cx, nm);
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    term_printf(0, top, A_INVERSE, " %-5s", nm);
    if (editing)
        input_draw(&in, 7, top, TERM_COLS - 8, A_INVERSE, true);
    else {
        int i = find(cy, cx);
        if (i >= 0) {
            char info[16];
            snprintf(info, sizeof info, " [%s]", fmt_names[cells[i].fmt]);
            term_putsn(7, top, A_INVERSE, ctext(&cells[i]), TERM_COLS - 8 - (int)strlen(info));
            if (!cells[i].is_str || cells[i].formula)
                term_puts(TERM_COLS - (int)strlen(info), top, A_INVERSE, info);
        }
    }
    /* column headers */
    int y0 = top + 1;
    int ncols = visible_cols(ox);
    term_puts(0, y0, A_DIM, "    ");
    for (int c = ox, x = 4; c < ox + ncols; x += width[c], c++) {
        char h[32];
        snprintf(h, sizeof h, "%*c%*s", (width[c] + 1) / 2, 'A' + c, width[c] / 2, "");
        term_puts(x, y0, c == cx ? A_BRIGHT : A_DIM, h);
    }
    int rows = term_app_rows() - 3;
    for (int r = oy; r < oy + rows && r < NROWS; r++) {
        int y = y0 + 1 + r - oy;
        term_printf(0, y, r == cy ? A_BRIGHT : A_DIM, "%3d ", r + 1);
        /* text spills into empty cells to its right, like most spreadsheets */
        int spill_until = -1;
        for (int c = ox, x = 4; c < ox + ncols; x += width[c], c++) {
            int i = find(r, c);
            bool sel = r == cy && c == cx;
            uint8_t a = sel ? A_SELECT : A_NORMAL;
            if (i < 0) {
                if (x < spill_until) {
                    if (sel)
                        for (int k = 0; k < width[c]; k++)
                            term_put(x + k, y, term_cell(x + k, y).ch, A_SELECT);
                    continue;
                }
                term_fill(x, y, width[c], 1, ' ', a);
                continue;
            }
            char b[96];
            if (cells[i].is_str && !cells[i].err) {
                const char *t = cells[i].formula ? S->sval[i] : ctext(&cells[i]);
                int room = width[c];
                for (int k = c + 1; k < ox + ncols && find(r, k) < 0; k++)
                    room += width[k];
                if (room > TERM_COLS - x)
                    room = TERM_COLS - x;
                term_fill(x, y, width[c], 1, ' ', a);
                term_putsn(x, y, A_NORMAL, t, room);
                term_putsn(x, y, a, t, width[c]);
                spill_until = x + MIN((int)strlen(t), room);
            } else {
                fmt_value(&cells[i], i, b, width[c]);
                term_puts(x, y, a, b);
                spill_until = -1;
            }
        }
    }
    if (editing)
        app_footer("Enter OK|Esc Cancel|Tab OK + right");
    else
        app_footer("Type Enter data|F2 Edit|F5 Go to|F6 Format|</> Width|^C/^V Copy/Paste|^D Fill|F1 Help");
}

/* ---------- editing ---------- */

static void commit(void)
{
    set_text(cy, cx, str_trim(in.buf));
    editing = false;
    recalc();
}

static void paste_at(int r, int c)
{
    if (!clip_full)
        return;
    char out[300];
    if (clip_text[0] == '=') {
        move_t m = {r - clip_r, c - clip_c};
        out[0] = '=';
        rewrite(clip_text + 1, out + 1, sizeof out - 1, move_fn, &m, true);
    } else
        str_copy(out, clip_text, sizeof out);
    set_text(r, c, out);
}

static void shift_rows(int at, int delta)
{
    rows_t m = {at, delta};
    for (int i = ncells - 1; i >= 0; i--) {
        scell_t *e = &cells[i];
        if (delta < 0 && e->row == at) {
            set_text(e->row, e->col, "");
            continue;
        }
        if (e->row >= at + (delta < 0 ? 1 : 0))
            e->row = (uint16_t)(e->row + delta);
    }
    for (int i = 0; i < ncells; i++)
        if (cells[i].formula) {
            char out[300];
            out[0] = '=';
            rewrite(ctext(&cells[i]) + 1, out + 1, sizeof out - 1, rows_fn, &m, true);
            if (strcmp(out, ctext(&cells[i])))
                set_text(cells[i].row, cells[i].col, out);
        }
    modified = true;
    recalc();
}

/* sort rows from the cursor row down to the last used row by the cursor column */
static int sort_col;
static int cmp_rows(const void *a, const void *b)
{
    int ra = *(const int *)a, rb = *(const int *)b;
    int ia = find(ra, sort_col), ib = find(rb, sort_col);
    if (ia < 0 || ib < 0)
        return (ia < 0) - (ib < 0);
    scell_t *x = &cells[ia], *y = &cells[ib];
    if (x->is_str != y->is_str)
        return x->is_str ? 1 : -1;
    if (x->is_str)
        return strcasecmp(x->formula ? S->sval[ia] : ctext(x), y->formula ? S->sval[ib] : ctext(y));
    return x->val < y->val ? -1 : x->val > y->val;
}

static void sort_rows(void)
{
    int last = cy;
    for (int i = 0; i < ncells; i++)
        last = MAX(last, cells[i].row);
    int n = last - cy + 1;
    if (n < 2)
        return;
    int *order = scratch(NULL), *newrow = order + NROWS;
    for (int i = 0; i < n; i++)
        order[i] = cy + i;
    sort_col = cx;
    qsort(order, (size_t)n, sizeof order[0], cmp_rows);
    /* new row for each old row */
    for (int i = 0; i < n; i++)
        newrow[order[i] - cy] = cy + i;
    sorted = false;
    for (int i = 0; i < ncells; i++)
        if (cells[i].row >= cy && cells[i].row <= last) {
            int to = newrow[cells[i].row - cy];
            if (cells[i].formula && to != cells[i].row) {
                /* a moved formula keeps pointing at its own row, as when copied */
                move_t m = {to - cells[i].row, 0};
                char out[300];
                out[0] = '=';
                rewrite(ctext(&cells[i]) + 1, out + 1, sizeof out - 1, move_fn, &m, true);
                size_t len = strlen(out) + 1;
                if (tused + len > TPOOL)
                    compact_pool();
                if (tused + len <= TPOOL) {
                    memcpy(tpool + tused, out, len);
                    cells[i].text = tused;
                    tused += (uint32_t)len;
                }
            }
            cells[i].row = (uint16_t)to;
        }
    modified = true;
    recalc();
}

/* ---------- files ---------- */

static void clear_sheet(void)
{
    ncells = 0;
    sorted = true;
    tused = 0;
    cx = cy = ox = oy = 0;
    for (int c = 0; c < NCOLS; c++)
        width[c] = DEFW;
    modified = false;
}

static void csv_split(char *line, void (*cell)(int c, const char *t, void *ctx), void *ctx)
{
    int c = 0;
    char *s = line;
    while (*s && c < NCOLS) {
        char val[256];
        int k = 0;
        if (*s == '"') {
            s++;
            while (*s) {
                if (*s == '"' && s[1] == '"') {
                    if (k < 255) val[k++] = '"';
                    s += 2;
                } else if (*s == '"') {
                    s++;
                    break;
                } else {
                    if (k < 255) val[k++] = *s;
                    s++;
                }
            }
            while (*s && *s != ',')
                s++;
        } else
            while (*s && *s != ',') {
                if (k < 255) val[k++] = *s;
                s++;
            }
        val[k] = 0;
        cell(c, val, ctx);
        c++;
        if (*s == ',')
            s++;
        else
            break;
    }
}

static void csv_cell(int c, const char *t, void *ctx)
{
    int r = *(int *)ctx;
    char v[256];
    str_copy(v, t, sizeof v);
    if (*str_trim(v))
        set_text(r, c, v);
}

static bool load(const char *p)
{
    clear_sheet();
    str_copy(path, p, sizeof path);
    vfile_t *f = vf_open(p, "r");
    if (!f)
        return false;                        /* new file */
    char line[320];
    bool csv = str_ends(p, ".csv");
    int r = 0;
    while (vf_gets(f, line, sizeof line) >= 0) {
        if (csv) {
            if (r < NROWS)
                csv_split(line, csv_cell, &r);
            r++;
            continue;
        }
        if (str_starts(line, "#width ")) {
            int c = toupper((unsigned char)line[7]) - 'A', w = atoi(line + 9);
            if (c >= 0 && c < NCOLS && w >= 3 && w <= 40)
                width[c] = (uint8_t)w;
            continue;
        }
        char *fl[3];
        int rr, cc;
        /* A1|fmt|text: the text may itself contain '|' */
        char *bar1 = strchr(line, '|');
        if (!bar1)
            continue;
        char *bar2 = strchr(bar1 + 1, '|');
        if (!bar2)
            continue;
        *bar1 = *bar2 = 0;
        fl[0] = line;
        fl[1] = bar1 + 1;
        fl[2] = bar2 + 1;
        if (!parse_ref(fl[0], &rr, &cc))
            continue;
        set_text(rr, cc, fl[2]);
        int i = find(rr, cc);
        if (i >= 0)
            for (int k = 0; k < F_COUNT; k++)
                if (!strcmp(fl[1], fmt_names[k]))
                    cells[i].fmt = (uint8_t)k;
    }
    vf_close(f);
    modified = false;
    recalc();
    cfg_set("sheet_last", path);
    return true;
}

static bool save_to(const char *p)
{
    vfile_t *f = vfs_create(p);
    if (!f) {
        ui_message("Could not save the sheet.");
        return false;
    }
    bool ok = true;
    recalc();                                /* sorted row-major */
    if (str_ends(p, ".csv")) {
        int last = -1, i = 0;
        for (int k = 0; k < ncells; k++)
            last = MAX(last, cells[k].row);
        for (int r = 0; r <= last && ok; r++) {
            int lastc = -1;
            for (int k = 0; k < ncells; k++)
                if (cells[k].row == r)
                    lastc = MAX(lastc, cells[k].col);
            for (int c = 0; c <= lastc && ok; c++) {
                i = find(r, c);
                const char *t = i >= 0 ? ctext(&cells[i]) : "";
                bool quote = strpbrk(t, ",\"") != NULL;
                if (c)
                    ok = vf_printf(f, ",") >= 0;
                if (quote) {
                    ok = ok && vf_printf(f, "\"") >= 0;
                    for (const char *s = t; *s && ok; s++)
                        ok = vf_printf(f, *s == '"' ? "\"\"" : "%c", *s) >= 0;
                    ok = ok && vf_printf(f, "\"") >= 0;
                } else
                    ok = ok && vf_printf(f, "%s", t) >= 0;
            }
            ok = ok && vf_printf(f, "\n") >= 0;
        }
    } else {
        for (int c = 0; c < NCOLS && ok; c++)
            if (width[c] != DEFW)
                ok = vf_printf(f, "#width %c %d\n", 'A' + c, width[c]) >= 0;
        for (int i = 0; i < ncells && ok; i++) {
            char nm[8];
            ref_name(cells[i].row, cells[i].col, nm);
            ok = vf_printf(f, "%s|%s|%s\n", nm, fmt_names[cells[i].fmt], ctext(&cells[i])) >= 0;
        }
    }
    if (vfs_commit(f, p, ok) != 0) {
        ui_message("Could not save the sheet.");
        return false;
    }
    str_copy(path, p, sizeof path);
    modified = false;
    cfg_set("sheet_last", path);
    return true;
}

static void autosave(void)
{
    if (!modified)
        return;
    if (!path[0]) {
        char name[64], d[16];
        fmt_date(d, sizeof d, local_now());
        snprintf(name, sizeof name, "sheet-%s.sht", d);
        char p[VFS_PATH_MAX];
        vfs_join(p, sizeof p, vfs_app_dir("sheets"), name);
        save_to(p);
    } else
        save_to(path);
}

static void saveas_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name)
        return;
    char n[64], p[VFS_PATH_MAX];
    str_copy(n, name, sizeof n - 5);
    if (!strchr(n, '.'))
        str_cat(n, ".sht", sizeof n);
    if (name[0] == '/')
        str_copy(p, name, sizeof p);
    else
        vfs_join(p, sizeof p, vfs_app_dir("sheets"), n);
    if (save_to(p))
        app_status("Saved");
}

static void open_cb(const char *p, void *ctx)
{
    (void)ctx;
    if (!p)
        return;
    autosave();
    load(p);
    app_redraw();
}

static void goto_cb(const char *s, void *ctx)
{
    (void)ctx;
    int r, c;
    char b[16];
    if (s && *s) {
        str_copy(b, s, sizeof b);
        for (char *q = b; *q; q++)
            *q = (char)toupper((unsigned char)*q);
        if (parse_ref(str_trim(b), &r, &c)) {
            cy = r;
            cx = c;
        } else
            app_status("Not a cell (try B12)");
    }
    app_redraw();
}

static void format_cb(int k, void *ctx)
{
    (void)ctx;
    if (k < 0)
        return;
    int i = find(cy, cx);
    if (i < 0)
        return;
    cells[i].fmt = (uint8_t)k;
    modified = true;
    app_redraw();
}

static void print_sheet(void)
{
    size_t cap, n = 0;
    char *buf = scratch(&cap);
    int last = -1, lastc = -1;
    for (int i = 0; i < ncells; i++) {
        last = MAX(last, cells[i].row);
        lastc = MAX(lastc, cells[i].col);
    }
    for (int r = 0; r <= last; r++) {
        char line[256];
        int k = 0;
        for (int c = 0; c <= lastc && k < 200; c++) {
            int i = find(r, c);
            char v[48] = "";
            if (i >= 0) {
                if (cells[i].is_str && !cells[i].err)
                    snprintf(v, sizeof v, "%-*.*s", width[c], width[c],
                             cells[i].formula ? S->sval[i] : ctext(&cells[i]));
                else
                    fmt_value(&cells[i], i, v, width[c]);
            } else
                snprintf(v, sizeof v, "%*s", width[c], "");
            k += snprintf(line + k, sizeof line - (size_t)k, "%s ", v);
        }
        while (k && line[k - 1] == ' ')
            k--;
        line[k] = 0;
        if (n + (size_t)k + 2 >= cap)
            break;
        n += (size_t)snprintf(buf + n, cap - n, "%s\n", line);
    }
    app_status(print_text(path[0] ? vfs_basename(path) : "sheet", buf, n) >= 0 ? "Printed" : "Printer not ready");
}

static const char *const help =
    "Type a number, text, or =formula. Enter moves down, Tab right.\n"
    "Functions: SUM AVERAGE MIN MAX COUNT over ranges (B2:B9), ROUND ABS INT SQR\n"
    "IF(test,a,b) LEN LEFT$ MID$ ... $A$1 stays fixed when copied.\n"
    "F2 Edit  Del Clear  ^C Copy  ^V Paste  ^D Fill down (copies the cell above)\n"
    "F5 Go to  F6 Format  < > Column width  F7 Insert row  F8 Delete row\n"
    "F9 Sort rows below by this column  ^S Save  F3 Save as  ^O Open  ^N New  ^P Print";

static void sheet_key(int key)
{
    if (editing) {
        if (key == KEY_ENTER || key == KEY_TAB || key == KEY_UP || key == KEY_DOWN) {
            commit();
            if (key == KEY_ENTER || key == KEY_DOWN)
                cy = MIN(cy + 1, NROWS - 1);
            else if (key == KEY_UP)
                cy = MAX(cy - 1, 0);
            else
                cx = MIN(cx + 1, NCOLS - 1);
        } else if (key == KEY_ESC)
            editing = false;
        else
            input_key(&in, key);
        app_redraw();
        return;
    }
    int i = find(cy, cx);
    switch (key) {
    case KEY_ESC: app_back(); return;
    case KEY_UP: cy = MAX(cy - 1, 0); break;
    case KEY_DOWN: case KEY_ENTER: cy = MIN(cy + 1, NROWS - 1); break;
    case KEY_LEFT: case KEY_TAB | KEY_SHIFT: cx = MAX(cx - 1, 0); break;
    case KEY_RIGHT: case KEY_TAB: cx = MIN(cx + 1, NCOLS - 1); break;
    case KEY_PGUP: cy = MAX(cy - (term_app_rows() - 3), 0); break;
    case KEY_PGDN: cy = MIN(cy + term_app_rows() - 3, NROWS - 1); break;
    case KEY_HOME: cx = 0; break;
    case KEY_CTRL | KEY_HOME: cx = cy = 0; break;
    case KEY_F2:
        input_set(&in, i >= 0 ? ctext(&cells[i]) : "");
        editing = true;
        break;
    case KEY_DELETE: case KEY_BACKSPACE:
        set_text(cy, cx, "");
        recalc();
        break;
    case KEY_CTRL_('c'):
        if (i >= 0) {
            str_copy(clip_text, ctext(&cells[i]), sizeof clip_text);
            clip_r = cy;
            clip_c = cx;
            clip_full = true;
            clip_set(clip_text, strlen(clip_text));
            app_status("Copied");
        }
        break;
    case KEY_CTRL_('v'):
        paste_at(cy, cx);
        recalc();
        break;
    case KEY_CTRL_('d'):                     /* fill down from the cell above */
        if (cy > 0) {
            int a = find(cy - 1, cx);
            if (a >= 0) {
                str_copy(clip_text, ctext(&cells[a]), sizeof clip_text);
                clip_r = cy - 1;
                clip_c = cx;
                clip_full = true;
                paste_at(cy, cx);
                if (find(cy, cx) >= 0)
                    cells[find(cy, cx)].fmt = cells[find(cy - 1, cx)].fmt;
                recalc();
                cy = MIN(cy + 1, NROWS - 1);
            }
        }
        break;
    case KEY_F5: ui_prompt("Go to cell", "", goto_cb, NULL); return;
    case KEY_F6:
        if (i >= 0)
            ui_choose("Number format", fmt_names, F_COUNT, cells[i].fmt, format_cb, NULL);
        return;
    case '<': width[cx] = (uint8_t)MAX(3, width[cx] - 1); modified = true; break;
    case '>': width[cx] = (uint8_t)MIN(40, width[cx] + 1); modified = true; break;
    case KEY_F7: shift_rows(cy, 1); break;
    case KEY_F8: shift_rows(cy, -1); break;
    case KEY_F9: sort_rows(); break;
    case KEY_CTRL_('s'):
        if (!path[0])
            ui_prompt("Save as", "", saveas_cb, NULL);
        else if (save_to(path))
            app_status("Saved");
        return;
    case KEY_F3: ui_prompt("Save as (.sht keeps formats, .csv for other programs)",
                           path[0] ? vfs_basename(path) : "", saveas_cb, NULL); return;
    case KEY_CTRL_('o'): ui_pick_file("Open sheet", vfs_app_dir("sheets"), NULL, false, open_cb, NULL); return;
    case KEY_CTRL_('n'):
        autosave();
        clear_sheet();
        path[0] = 0;
        break;
    case KEY_CTRL_('p'): print_sheet(); return;
    case KEY_F1: ui_message(help); return;
    default:
        if (KEY_IS_CHAR(key) && key != '<' && key != '>') {
            char b[2] = {(char)key, 0};
            input_set(&in, b);
            editing = true;
        } else
            return;
    }
    app_redraw();
}

static void sheet_enter(const char *arg)
{
    S = app_mem(sizeof *S);
    int kx = cx, ky = cy, kox = ox, koy = oy;
    editing = false;
    const char *p = arg && *arg ? arg : path[0] ? path : cfg_get("sheet_last", "");
    vfs_entry_t e;
    if (*p && vfs_stat(p, &e) == 0) {
        bool same = !strcmp(p, path);
        load(p);
        if (same) {                          /* back where we were */
            cx = kx; cy = ky; ox = kox; oy = koy;
        }
    } else {
        clear_sheet();
        path[0] = 0;
        if (arg && *arg)
            str_copy(path, arg, sizeof path);
    }
}

static void sheet_leave(void)
{
    if (editing)
        commit();
    autosave();
}

const app_t app_sheet = {
    .id = "sheet", .title = "Sheet", .blurb = "Spreadsheet with formulas (.sht and .csv)",
    .enter = sheet_enter, .leave = sheet_leave, .key = sheet_key, .draw = sheet_draw, .save = sheet_leave,
};
