/* BASIC interpreter (see basic.h). Fixed memory: program text pool, variable table, array pools. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/basic.h"
#include "comp/expr.h"
#include "comp/mem.h"
#include "comp/sys.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define PROG_POOL (32 * 1024)
#define MAX_LINES 1000
#define MAX_VARS 128
#define MAX_ARRS 32
#define NPOOL 2048           /* numeric array elements */
#define SPOOL 128            /* string array elements */
#define SLEN 64
#define STACK 24

typedef struct {
    int num;
    int off;
} line_t;

typedef struct {
    char name[12];
    bool str;
    int d1, d2;      /* sizes (DIM A(10) -> 11) */
    int off;
} arr_t;

typedef struct {     /* in the app arena (basic_init) */
    char pool[PROG_POOL];
    line_t lines[MAX_LINES];
    struct {
        char name[12];
        value_t v;
    } vars[MAX_VARS];
    arr_t arrs[MAX_ARRS];
    double npool[NPOOL];
    char spool[SPOOL][SLEN];
} bmem_t;
static bmem_t *M;
_Static_assert(sizeof(bmem_t) <= APP_ARENA, "must fit the app arena");
#define pool (M->pool)
#define lines (M->lines)
#define vars (M->vars)
#define arrs (M->arrs)
#define npool (M->npool)
#define spool (M->spool)

static int pool_used;
static int nlines;
static int nvars;
static int narrs;
static int nused;
static int sused;

typedef struct {
    int line;        /* -1 = immediate line */
    int off;         /* offset into the line text */
} pos_t;

static struct {
    char var[12];
    double limit, step;
    pos_t at;
} fors[STACK];
static int nfors;
static pos_t gosubs[STACK];
static int ngosubs;
static pos_t whiles[STACK];
static int nwhiles;

static basic_io_t io;
static char imm[256];        /* the immediate-mode line being run */
static int cur_line;         /* index into lines[], or -1 for imm */
static const char *pc;       /* position in the current line */
static bool running, stopped_ok;
static pos_t cont_at;
static bool can_cont;
static bool waiting;         /* INPUT */
static char input_vars[8][12];
static int ninput_vars;
static uint32_t pause_until;
static int col;              /* console column, for , and TAB */
static pos_t data_at;        /* READ position: line + offset after DATA */
static bool data_valid;
static char errmsg[80];
static bool jumped;          /* set by any transfer of control */

/* ---------------- output ---------------- */

static void out(const char *s)
{
    for (const char *p = s; *p; p++)
        col = *p == '\n' ? 0 : col + 1;
    if (io.out)
        io.out(s);
}

static const char *line_text(int i) { return pool + lines[i].off; }

static int find_line(int num, bool exact)
{
    int lo = 0, hi = nlines;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (lines[mid].num < num)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (exact && (lo >= nlines || lines[lo].num != num))
        return -1;
    return lo;
}

static void error(const char *msg)
{
    char b[120];
    if (cur_line >= 0 && running)
        snprintf(b, sizeof b, "?%s in %d\n", msg, lines[cur_line].num);
    else
        snprintf(b, sizeof b, "?%s\n", msg);
    if (col)
        out("\n");
    out(b);
    str_copy(errmsg, msg, sizeof errmsg);
    running = false;
    waiting = false;
    can_cont = false;
}

/* ---------------- program store ---------------- */

/* squeezes out deleted text in place: lines are moved down in order of their offsets */
static void compact(void)
{
    int used = 0;
    int done = 0;
    while (done < nlines) {
        int best = -1;
        for (int i = 0; i < nlines; i++)
            if (lines[i].off >= used && (best < 0 || lines[i].off < lines[best].off))
                best = i;
        if (best < 0)
            break;
        size_t n = strlen(pool + lines[best].off) + 1;
        memmove(pool + used, pool + lines[best].off, n);
        lines[best].off = used;
        used += (int)n;
        done++;
    }
    pool_used = used;
}

static void delete_line(int num)
{
    int i = find_line(num, true);
    if (i < 0)
        return;
    memmove(&lines[i], &lines[i + 1], sizeof lines[0] * (size_t)(nlines - i - 1));
    nlines--;
}

static bool store_line(int num, const char *text)
{
    delete_line(num);
    if (!*text)
        return true;
    size_t n = strlen(text) + 1;
    if (pool_used + (int)n > PROG_POOL)
        compact();
    if (pool_used + (int)n > PROG_POOL || nlines == MAX_LINES) {
        error("Out of memory");
        return false;
    }
    memcpy(pool + pool_used, text, n);
    int i = find_line(num, false);
    memmove(&lines[i + 1], &lines[i], sizeof lines[0] * (size_t)(nlines - i));
    lines[i].num = num;
    lines[i].off = pool_used;
    nlines++;
    pool_used += (int)n;
    can_cont = false;
    data_valid = false;
    return true;
}

static void clear_vars(void)
{
    nvars = narrs = nused = sused = 0;
    nfors = ngosubs = nwhiles = 0;
    data_valid = false;
}

void basic_new(void)
{
    nlines = 0;
    pool_used = 0;
    clear_vars();
    running = waiting = can_cont = false;
}

int basic_line_count(void) { return nlines; }

/* ---------------- variables ---------------- */

static value_t *var_ref(const char *name, bool create)
{
    for (int i = 0; i < nvars; i++)
        if (!strcmp(vars[i].name, name))
            return &vars[i].v;
    if (!create)
        return NULL;
    if (nvars == MAX_VARS) {
        error("Too many variables");
        return NULL;
    }
    str_copy(vars[nvars].name, name, sizeof vars[0].name);
    bool s = name[strlen(name) - 1] == '$';
    if (s)
        value_str(&vars[nvars].v, "");
    else
        value_num(&vars[nvars].v, 0);
    return &vars[nvars++].v;
}

static int arr_find(const char *name)
{
    for (int i = 0; i < narrs; i++)
        if (!strcmp(arrs[i].name, name))
            return i;
    return -1;
}

static bool dim(const char *name, int a, int b)
{
    if (arr_find(name) >= 0) {
        error("Redimensioned array");
        return false;
    }
    bool s = name[strlen(name) - 1] == '$';
    int size = (a + 1) * (b + 1);
    if (narrs == MAX_ARRS || (s ? sused + size > SPOOL : nused + size > NPOOL) || a < 0 || b < 0) {
        error("Out of memory");
        return false;
    }
    str_copy(arrs[narrs].name, name, sizeof arrs[0].name);
    arrs[narrs].str = s;
    arrs[narrs].d1 = a + 1;
    arrs[narrs].d2 = b + 1;
    arrs[narrs].off = s ? sused : nused;
    if (s) {
        for (int i = 0; i < size; i++)
            spool[sused + i][0] = 0;
        sused += size;
    } else {
        for (int i = 0; i < size; i++)
            npool[nused + i] = 0;
        nused += size;
    }
    narrs++;
    return true;
}

/* element slot; arrays used without DIM get 0..10 like classic BASIC */
static bool elem(const char *name, const int *idx, int n, int *arr, int *slot)
{
    int a = arr_find(name);
    if (a < 0) {
        if (!dim(name, 10, n > 1 ? 10 : 0))
            return false;
        a = narrs - 1;
    }
    int i = idx[0], j = n > 1 ? idx[1] : 0;
    if (n > 2 || i < 0 || j < 0 || i >= arrs[a].d1 || j >= arrs[a].d2) {
        error("Subscript out of range");
        return false;
    }
    *arr = a;
    *slot = arrs[a].off + i * arrs[a].d2 + j;
    return true;
}

static bool ctx_get(expr_ctx_t *c, const char *name, value_t *outv)
{
    (void)c;
    value_t *v = var_ref(name, false);
    if (v) {
        *outv = *v;
        return true;
    }
    if (name[strlen(name) - 1] == '$')
        value_str(outv, "");
    else
        value_num(outv, 0);
    return true;                             /* unset variables are 0 / "" */
}

static bool ctx_index(expr_ctx_t *c, const char *name, const int *idx, int n, value_t *outv)
{
    (void)c;
    int a, s;
    if (!elem(name, idx, n, &a, &s))
        return false;
    if (arrs[a].str)
        value_str(outv, spool[s]);
    else
        value_num(outv, npool[s]);
    return true;
}

static bool ctx_func(expr_ctx_t *c, const char *name, value_t *args, int n, value_t *outv)
{
    (void)c;
    (void)args;
    (void)n;
    if (!strcmp(name, "INKEY$")) {
        int k = io.inkey ? io.inkey() : 0;
        char b[2] = {(char)(k > 0 && k < 256 ? k : 0), 0};
        value_str(outv, b);
        return true;
    }
    if (!strcmp(name, "TIMER")) {
        value_num(outv, sys_ms() / 1000.0);
        return true;
    }
    return false;
}

static expr_ctx_t ectx = {.get = ctx_get, .get_index = ctx_index, .func = ctx_func};

static bool eval(value_t *v)
{
    if (!expr_eval(&ectx, &pc, v)) {
        if (running || !errmsg[0])
            error(ectx.error ? ectx.error : "Syntax error");
        return false;
    }
    return true;
}

static bool eval_num(double *d)
{
    value_t v;
    if (!eval(&v))
        return false;
    if (v.is_str) {
        error("Type mismatch");
        return false;
    }
    *d = v.num;
    return true;
}

/* assignment target: NAME or NAME(i[,j]) */
static bool assign(const char *name, const value_t *v)
{
    bool s = name[strlen(name) - 1] == '$';
    if (s != v->is_str) {
        error("Type mismatch");
        return false;
    }
    expr_skip(&pc);
    if (*pc == '(') {
        pc++;
        int idx[2], n = 0;
        for (;;) {
            double d;
            if (!eval_num(&d))
                return false;
            if (n < 2)
                idx[n++] = (int)d;
            expr_skip(&pc);
            if (*pc == ',') {
                pc++;
                continue;
            }
            break;
        }
        if (*pc != ')') {
            error("Syntax error");
            return false;
        }
        pc++;
        int a, slot;
        if (!elem(name, idx, n, &a, &slot))
            return false;
        if (s)
            str_copy(spool[slot], v->str, SLEN);
        else
            npool[slot] = v->num;
        return true;
    }
    value_t *r = var_ref(name, true);
    if (!r)
        return false;
    *r = *v;
    return true;
}

/* target parsing for LET / INPUT / READ: reads the name, the index (if any) is parsed by assign() */
static bool keyword(const char *w)
{
    expr_skip(&pc);
    size_t n = strlen(w);
    for (size_t i = 0; i < n; i++)
        if (toupper((unsigned char)pc[i]) != w[i])
            return false;
    if (isalnum((unsigned char)pc[n]) && isalpha((unsigned char)w[n - 1]))
        return false;
    pc += n;
    return true;
}

static bool peek_keyword(const char *w)
{
    const char *save = pc;
    bool r = keyword(w);
    pc = save;
    return r;
}

/* ---------------- control flow ---------------- */

static pos_t here(void)
{
    const char *base = cur_line >= 0 ? line_text(cur_line) : imm;
    return (pos_t){cur_line, (int)(pc - base)};
}

static void jump_pos(pos_t p)
{
    jumped = true;
    cur_line = p.line;
    pc = (p.line >= 0 ? line_text(p.line) : imm) + p.off;
}

static bool goto_line(int num)
{
    int i = find_line(num, true);
    if (i < 0) {
        error("Undefined line number");
        return false;
    }
    if (!running) {                          /* GOTO from immediate mode starts the program there */
        running = true;
    }
    cur_line = i;
    pc = line_text(i);
    jumped = true;
    return true;
}

static void skip_to_end(void) { pc += strlen(pc); }

/* end of the current statement (a ':' outside strings), for ELSE handling */
static const char *find_else(const char *s)
{
    bool q = false;
    for (; *s; s++) {
        if (*s == '"')
            q = !q;
        if (!q && toupper((unsigned char)s[0]) == 'E' && !strncasecmp(s, "ELSE", 4) &&
            (s[4] == 0 || !isalnum((unsigned char)s[4])))
            return s;
    }
    return NULL;
}

static bool read_int(int *n)
{
    expr_skip(&pc);
    if (!isdigit((unsigned char)*pc))
        return false;
    *n = (int)strtol(pc, (char **)&pc, 10);
    return true;
}

/* ---------------- DATA / READ ---------------- */

static bool next_data(value_t *v, bool want_str)
{
    for (;;) {
        if (!data_valid) {
            data_at.line = 0;
            data_at.off = -1;
            data_valid = true;
        }
        if (data_at.off >= 0) {
            const char *s = line_text(data_at.line) + data_at.off;
            while (*s == ' ')
                s++;
            if (*s && *s != ':') {
                char item[SLEN];
                int k = 0;
                if (*s == '"') {
                    s++;
                    while (*s && *s != '"' && k < SLEN - 1)
                        item[k++] = *s++;
                    if (*s == '"')
                        s++;
                } else
                    while (*s && *s != ',' && *s != ':' && k < SLEN - 1)
                        item[k++] = *s++;
                item[k] = 0;
                while (k && item[k - 1] == ' ')
                    item[--k] = 0;
                while (*s == ' ')
                    s++;
                if (*s == ',')
                    s++;
                data_at.off = (int)(s - line_text(data_at.line));
                if (want_str)
                    value_str(v, item);
                else
                    value_num(v, atof(item));
                return true;
            }
            data_at.line++;
            data_at.off = -1;
        }
        /* find the next DATA statement */
        for (; data_at.line < nlines; data_at.line++) {
            const char *t = line_text(data_at.line);
            const char *d = NULL;
            bool q = false;
            for (const char *s = t; *s; s++) {
                if (*s == '"')
                    q = !q;
                if (!q && !strncasecmp(s, "DATA", 4) && (s == t || s[-1] == ' ' || s[-1] == ':')) {
                    d = s + 4;
                    break;
                }
            }
            if (d) {
                data_at.off = (int)(d - t);
                break;
            }
        }
        if (data_at.line >= nlines) {
            error("Out of DATA");
            return false;
        }
    }
}

/* ---------------- statements ---------------- */

static bool stmt(void);

static bool do_print(void)
{
    bool newline = true;
    for (;;) {
        expr_skip(&pc);
        if (!*pc || *pc == ':' || peek_keyword("ELSE")) {
            break;
        }
        if (*pc == ';') {
            pc++;
            newline = false;
            continue;
        }
        if (*pc == ',') {
            pc++;
            int target = (col / 14 + 1) * 14;
            char sp[80];
            int n = 0;
            while (col + n < target && n < 79)
                sp[n++] = ' ';
            sp[n] = 0;
            out(sp);
            newline = false;
            continue;
        }
        if (!strncasecmp(pc, "TAB(", 4)) {
            pc += 4;
            double d;
            if (!eval_num(&d))
                return false;
            expr_skip(&pc);
            if (*pc == ')')
                pc++;
            char sp[100];
            int n = 0;
            while (col + n < (int)d && n < 99)
                sp[n++] = ' ';
            sp[n] = 0;
            out(sp);
            newline = true;
            continue;
        }
        value_t v;
        if (!eval(&v))
            return false;
        char b[160];
        if (v.is_str)
            str_copy(b, v.str, sizeof b);
        else {
            char num[48];
            expr_format(&v, num, sizeof num);
            snprintf(b, sizeof b, "%s%s ", v.num >= 0 ? " " : "", num);
        }
        out(b);
        newline = true;
    }
    if (newline)
        out("\n");
    return true;
}

static bool do_input(void)
{
    expr_skip(&pc);
    if (*pc == '"') {
        value_t v;
        if (!eval(&v))
            return false;
        out(v.str);
        expr_skip(&pc);
        if (*pc == ';' || *pc == ',')
            pc++;
    }
    ninput_vars = 0;
    for (;;) {
        char name[12];
        if (!expr_name(&pc, name, sizeof name)) {
            error("Syntax error");
            return false;
        }
        if (ninput_vars < 8)
            str_copy(input_vars[ninput_vars++], name, sizeof input_vars[0]);
        expr_skip(&pc);
        if (*pc == ',') {
            pc++;
            continue;
        }
        break;
    }
    out("? ");
    waiting = true;
    return true;
}

static void input_answer(const char *line)
{
    out(line);
    out("\n");
    char buf[256];
    str_copy(buf, line, sizeof buf);
    char *fields[8];
    int n = str_split(buf, ',', fields, 8);
    for (int i = 0; i < ninput_vars; i++) {
        value_t v;
        const char *f = i < n ? str_trim(fields[i]) : "";
        if (input_vars[i][strlen(input_vars[i]) - 1] == '$')
            value_str(&v, f);
        else {
            char *end;
            double d = strtod(f, &end);
            if (*f && *end) {
                out("?Redo from start\n? ");
                return;                       /* still waiting */
            }
            value_num(&v, d);
        }
        value_t *r = var_ref(input_vars[i], true);
        if (r)
            *r = v;
    }
    waiting = false;
}

static bool do_for(void)
{
    char name[12];
    if (!expr_name(&pc, name, sizeof name)) {
        error("Syntax error");
        return false;
    }
    expr_skip(&pc);
    if (*pc != '=') {
        error("Syntax error");
        return false;
    }
    pc++;
    double start, limit, step = 1;
    if (!eval_num(&start))
        return false;
    if (!keyword("TO")) {
        error("Syntax error");
        return false;
    }
    if (!eval_num(&limit))
        return false;
    if (keyword("STEP") && !eval_num(&step))
        return false;
    value_t v;
    value_num(&v, start);
    value_t *r = var_ref(name, true);
    if (!r)
        return false;
    *r = v;
    /* a FOR on the same variable replaces the old frame */
    for (int i = nfors - 1; i >= 0; i--)
        if (!strcmp(fors[i].var, name)) {
            nfors = i;
            break;
        }
    if (nfors == STACK) {
        error("Out of memory");
        return false;
    }
    str_copy(fors[nfors].var, name, sizeof fors[0].var);
    fors[nfors].limit = limit;
    fors[nfors].step = step;
    fors[nfors].at = here();
    nfors++;
    if ((step >= 0 && start > limit) || (step < 0 && start < limit)) {
        /* skip the body: find the matching NEXT */
        nfors--;
        int depth = 0;
        for (;;) {
            while (*pc) {
                if (!strncasecmp(pc, "FOR", 3) && !isalnum((unsigned char)pc[3]))
                    depth++;
                if (!strncasecmp(pc, "NEXT", 4) && !isalnum((unsigned char)pc[4])) {
                    if (depth-- == 0) {
                        pc += 4;
                        while (*pc && *pc != ':')
                            pc++;
                        return true;
                    }
                }
                pc++;
            }
            if (cur_line < 0 || cur_line + 1 >= nlines) {
                error("FOR without NEXT");
                return false;
            }
            cur_line++;
            pc = line_text(cur_line);
        }
    }
    return true;
}

static bool do_next(void)
{
    char name[12] = "";
    const char *save = pc;
    if (!expr_name(&pc, name, sizeof name))
        pc = save;
    int i = nfors - 1;
    if (name[0])
        while (i >= 0 && strcmp(fors[i].var, name))
            i--;
    if (i < 0) {
        error("NEXT without FOR");
        return false;
    }
    nfors = i + 1;
    value_t *v = var_ref(fors[i].var, true);
    v->num += fors[i].step;
    if ((fors[i].step >= 0 && v->num <= fors[i].limit) || (fors[i].step < 0 && v->num >= fors[i].limit))
        jump_pos(fors[i].at);
    else {
        nfors = i;
        expr_skip(&pc);
        if (*pc == ',') {                    /* NEXT J, I */
            pc++;
            return do_next();
        }
    }
    return true;
}

static bool do_while(void)
{
    pos_t at = here();
    at.off -= 5;                             /* back to "WHILE" */
    double d;
    if (!eval_num(&d))
        return false;
    if (d != 0) {
        if (nwhiles == STACK) {
            error("Out of memory");
            return false;
        }
        whiles[nwhiles++] = at;
        return true;
    }
    int depth = 0;                           /* skip to the matching WEND */
    for (;;) {
        while (*pc) {
            if (!strncasecmp(pc, "WHILE", 5) && !isalnum((unsigned char)pc[5]))
                depth++;
            if (!strncasecmp(pc, "WEND", 4) && !isalnum((unsigned char)pc[4]) && depth-- == 0) {
                pc += 4;
                return true;
            }
            pc++;
        }
        if (cur_line < 0 || cur_line + 1 >= nlines) {
            error("WHILE without WEND");
            return false;
        }
        cur_line++;
        pc = line_text(cur_line);
    }
}

static bool do_list(void)
{
    int a = 0, b = 999999;
    if (read_int(&a))
        b = a;
    expr_skip(&pc);
    if (*pc == '-') {
        pc++;
        if (!read_int(&b))
            b = 999999;
    }
    for (int i = 0; i < nlines; i++)
        if (lines[i].num >= a && lines[i].num <= b) {
            char l[300];
            snprintf(l, sizeof l, "%d %s\n", lines[i].num, line_text(i));
            out(l);
        }
    return true;
}

static void file_name(const char *arg, char *outp, size_t n)
{
    char name[64];
    str_copy(name, arg, sizeof name);
    for (char *s = name; *s; s++)
        *s = (char)tolower((unsigned char)*s);
    if (!strchr(name, '.'))
        str_cat(name, ".bas", sizeof name);
    if (name[0] == '/')
        str_copy(outp, name, n);
    else
        vfs_join(outp, n, vfs_app_dir("basic"), name);
}

static void list_file(const vfs_entry_t *e, void *ctx)
{
    (void)ctx;
    if (str_ends(e->name, ".bas")) {
        char b[80];
        snprintf(b, sizeof b, "%-20s", e->name);
        out(b);
        if (col > 60)
            out("\n");
    }
}

static bool stmt(void)
{
    expr_skip(&pc);
    if (!*pc || *pc == ':')
        return true;
    if (*pc == '?') {
        pc++;
        return do_print();
    }
    if (*pc == '\'') {
        skip_to_end();
        return true;
    }
    const char *start = pc;
    char kw[16];
    if (!expr_name(&pc, kw, sizeof kw)) {
        pc = start;
        goto expression;                     /* "2+3", "(1+2)*3", "-4" */
    }
    if (!strcmp(kw, "REM")) { skip_to_end(); return true; }
    if (!strcmp(kw, "PRINT")) return do_print();
    if (!strcmp(kw, "INPUT")) return do_input();
    if (!strcmp(kw, "IF")) {
        double d;
        if (!eval_num(&d))
            return false;
        if (!keyword("THEN") && !keyword("GOTO")) {
            error("Syntax error");
            return false;
        }
        const char *els = find_else(pc);
        if (d != 0) {
            int n;
            expr_skip(&pc);
            if (isdigit((unsigned char)*pc) && read_int(&n))
                return goto_line(n);
            return stmt();                   /* the THEN statement; the caller skips any ELSE */
        }
        if (!els) {
            skip_to_end();
            return true;
        }
        pc = els + 4;
        int n;
        expr_skip(&pc);
        if (isdigit((unsigned char)*pc) && read_int(&n))
            return goto_line(n);
        return stmt();
    }
    if (!strcmp(kw, "ELSE")) { skip_to_end(); return true; }   /* reached after a true THEN */
    if (!strcmp(kw, "GOTO")) {
        int n;
        if (!read_int(&n)) {
            error("Syntax error");
            return false;
        }
        return goto_line(n);
    }
    if (!strcmp(kw, "GOSUB")) {
        int n;
        if (!read_int(&n)) {
            error("Syntax error");
            return false;
        }
        if (ngosubs == STACK) {
            error("Out of memory");
            return false;
        }
        gosubs[ngosubs++] = here();
        return goto_line(n);
    }
    if (!strcmp(kw, "RETURN")) {
        if (!ngosubs) {
            error("RETURN without GOSUB");
            return false;
        }
        jump_pos(gosubs[--ngosubs]);
        return true;
    }
    if (!strcmp(kw, "ON")) {
        double d;
        if (!eval_num(&d))
            return false;
        bool sub = keyword("GOSUB");
        if (!sub && !keyword("GOTO")) {
            error("Syntax error");
            return false;
        }
        int k = (int)d, n = 0, target = -1;
        for (int i = 1;; i++) {
            if (!read_int(&n))
                break;
            if (i == k)
                target = n;
            expr_skip(&pc);
            if (*pc != ',')
                break;
            pc++;
        }
        if (target < 0)
            return true;
        if (sub) {
            gosubs[ngosubs++] = here();
        }
        return goto_line(target);
    }
    if (!strcmp(kw, "FOR")) return do_for();
    if (!strcmp(kw, "NEXT")) return do_next();
    if (!strcmp(kw, "WHILE")) return do_while();
    if (!strcmp(kw, "WEND")) {
        if (!nwhiles) {
            error("WEND without WHILE");
            return false;
        }
        jump_pos(whiles[--nwhiles]);
        return true;
    }
    if (!strcmp(kw, "DIM")) {
        for (;;) {
            char name[12];
            if (!expr_name(&pc, name, sizeof name) || *pc != '(') {
                error("Syntax error");
                return false;
            }
            pc++;
            double a, b = 0;
            if (!eval_num(&a))
                return false;
            expr_skip(&pc);
            if (*pc == ',') {
                pc++;
                if (!eval_num(&b))
                    return false;
            }
            expr_skip(&pc);
            if (*pc != ')') {
                error("Syntax error");
                return false;
            }
            pc++;
            if (!dim(name, (int)a, (int)b))
                return false;
            expr_skip(&pc);
            if (*pc != ',')
                break;
            pc++;
        }
        return true;
    }
    if (!strcmp(kw, "DATA")) {
        while (*pc && *pc != ':')
            pc++;
        return true;
    }
    if (!strcmp(kw, "READ")) {
        for (;;) {
            char name[12];
            if (!expr_name(&pc, name, sizeof name)) {
                error("Syntax error");
                return false;
            }
            value_t v;
            if (!next_data(&v, name[strlen(name) - 1] == '$') || !assign(name, &v))
                return false;
            expr_skip(&pc);
            if (*pc != ',')
                break;
            pc++;
        }
        return true;
    }
    if (!strcmp(kw, "RESTORE")) {
        data_valid = false;
        int n;
        if (read_int(&n)) {
            data_valid = true;
            data_at.line = find_line(n, false);
            data_at.off = -1;
        }
        return true;
    }
    if (!strcmp(kw, "END")) {
        running = false;
        stopped_ok = true;
        return true;
    }
    if (!strcmp(kw, "STOP")) {
        char b[48];
        snprintf(b, sizeof b, "Break in %d\n", cur_line >= 0 ? lines[cur_line].num : 0);
        out(b);
        cont_at = here();
        can_cont = true;
        running = false;
        return true;
    }
    if (!strcmp(kw, "CLS")) {
        if (io.cls)
            io.cls();
        col = 0;
        return true;
    }
    if (!strcmp(kw, "BEEP")) {
        double f = 1000, ms = 150;
        expr_skip(&pc);
        if (*pc && *pc != ':') {
            if (!eval_num(&f))
                return false;
            expr_skip(&pc);
            if (*pc == ',') {
                pc++;
                if (!eval_num(&ms))
                    return false;
            }
        }
        sys_beep((int)f, (int)ms);
        return true;
    }
    if (!strcmp(kw, "PAUSE") || !strcmp(kw, "SLEEP")) {
        double ms;
        if (!eval_num(&ms))
            return false;
        pause_until = sys_ms() + (uint32_t)(ms < 0 ? 0 : ms);
        return true;
    }
    if (!strcmp(kw, "RANDOMIZE")) {
        double d = sys_ms();
        expr_skip(&pc);
        if (*pc && *pc != ':' && !eval_num(&d))
            return false;
        srand((unsigned)d);
        return true;
    }
    if (!strcmp(kw, "SWAP")) {
        char a[12], b[12];
        if (!expr_name(&pc, a, sizeof a) || (expr_skip(&pc), *pc != ',')) {
            error("Syntax error");
            return false;
        }
        pc++;
        if (!expr_name(&pc, b, sizeof b)) {
            error("Syntax error");
            return false;
        }
        value_t *x = var_ref(a, true), *y = var_ref(b, true);
        if (!x || !y)
            return false;
        value_t t = *x;
        *x = *y;
        *y = t;
        return true;
    }
    /* immediate-mode commands */
    if (!strcmp(kw, "LIST")) return do_list();
    if (!strcmp(kw, "NEW")) { basic_new(); return true; }
    if (!strcmp(kw, "CLEAR")) { clear_vars(); return true; }
    if (!strcmp(kw, "RUN")) {
        int n = -1;
        clear_vars();
        if (read_int(&n))
            return goto_line(n);
        if (!nlines)
            return true;
        running = true;
        stopped_ok = false;
        cur_line = 0;
        pc = line_text(0);
        return true;
    }
    if (!strcmp(kw, "CONT")) {
        if (!can_cont) {
            error("Can't continue");
            return false;
        }
        running = true;
        jump_pos(cont_at);
        return true;
    }
    if (!strcmp(kw, "SAVE") || !strcmp(kw, "LOAD") || !strcmp(kw, "KILL")) {
        value_t v;
        if (!eval(&v) || !v.is_str) {
            error("File name?");
            return false;
        }
        char path[VFS_PATH_MAX];
        file_name(v.str, path, sizeof path);
        bool ok = kw[0] == 'S' ? basic_save(path) : kw[0] == 'L' ? basic_load(path) : vfs_remove(path) == 0;
        if (!ok)
            error(kw[0] == 'S' ? "Disk full" : "File not found");
        else
            out(kw[0] == 'S' ? "Saved\n" : kw[0] == 'L' ? "Loaded\n" : "Deleted\n");
        return ok;
    }
    if (!strcmp(kw, "FILES")) {
        vfs_list(vfs_app_dir("basic"), list_file, NULL);
        if (col)
            out("\n");
        return true;
    }
    if (!strcmp(kw, "DELETE")) {
        int a, b;
        if (!read_int(&a)) {
            error("Syntax error");
            return false;
        }
        b = a;
        expr_skip(&pc);
        if (*pc == '-') {
            pc++;
            if (!read_int(&b))
                b = 999999;
        }
        for (int i = nlines - 1; i >= 0; i--)
            if (lines[i].num >= a && lines[i].num <= b)
                delete_line(lines[i].num);
        return true;
    }
    /* assignment: [LET] name = expr */
    if (!strcmp(kw, "LET") && !expr_name(&pc, kw, sizeof kw)) {
        error("Syntax error");
        return false;
    }
    const char *after = pc;
    expr_skip(&pc);
    if (*pc == '=' || *pc == '(') {
        const char *target_pc = pc;
        /* evaluate the right-hand side, then assign (assign() re-reads any index) */
        if (*pc == '(') {
            int depth = 0;
            while (*pc) {
                if (*pc == '(') depth++;
                if (*pc == ')' && --depth == 0) { pc++; break; }
                pc++;
            }
            expr_skip(&pc);
            if (*pc != '=') {
                pc = start;
                goto expression;
            }
        }
        pc++;
        value_t v;
        if (!eval(&v))
            return false;
        const char *end = pc;
        pc = target_pc;
        if (!assign(kw, &v))
            return false;
        pc = end;
        return true;
    }
    (void)after;
    pc = start;
expression:
    if (cur_line < 0 && !running) {
        /* immediate mode: a bare expression is the calculator */
        value_t v;
        if (!eval(&v))
            return false;
        expr_skip(&pc);
        if (*pc && *pc != ':') {
            error("Syntax error");
            return false;
        }
        if (!v.is_str) {                     /* the last answer, for the next calculation */
            value_t *ans = var_ref("ANS", true);
            if (ans)
                *ans = v;
        }
        char b[160], num[48];
        if (v.is_str)
            snprintf(b, sizeof b, "%s\n", v.str);
        else {
            expr_format(&v, num, sizeof num);
            snprintf(b, sizeof b, "%s\n", num);
        }
        out(b);
        return true;
    }
    error("Syntax error");
    return false;
}

/* runs statements from pc until the line ends; returns false on error/stop */
static bool exec_rest_of_line(void)
{
    for (;;) {
        bool was_running = running;
        jumped = false;
        if (!stmt())
            return false;
        if (waiting || pause_until)
            return true;
        if (was_running && !running)
            return true;                     /* END / STOP */
        if (jumped)
            return true;
        expr_skip(&pc);
        if (*pc == ':') {
            pc++;
            continue;
        }
        if (*pc == 0)
            return true;
        if (keyword("ELSE")) {               /* the THEN branch ran: skip the ELSE branch */
            skip_to_end();
            return true;
        }
        error("Syntax error");
        return false;
    }
}

void basic_init(const basic_io_t *iop)
{
    io = *iop;
    M = app_mem(sizeof *M);
    basic_new();
}

bool basic_running(void) { return running || waiting; }
bool basic_waiting_input(void) { return waiting; }
const char *basic_prompt(void) { return waiting ? "? " : ""; }

void basic_break(void)
{
    if (!running && !waiting)
        return;
    char b[48];
    if (col)
        out("\n");
    snprintf(b, sizeof b, "Break in %d\n", cur_line >= 0 && cur_line < nlines ? lines[cur_line].num : 0);
    out(b);
    cont_at = here();
    can_cont = cur_line >= 0;
    running = false;
    waiting = false;
    pause_until = 0;
}

void basic_run_slice(int max)
{
    if (waiting)
        return;
    if (pause_until) {
        if ((int32_t)(sys_ms() - pause_until) < 0)
            return;
        pause_until = 0;
    }
    for (int i = 0; i < max && running && !waiting && !pause_until; i++) {
        if (cur_line < 0) {                  /* GOTO from an immediate line */
            running = false;
            break;
        }
        expr_skip(&pc);
        if (*pc == 0) {
            if (cur_line + 1 >= nlines) {
                running = false;
                break;
            }
            cur_line++;
            pc = line_text(cur_line);
        }
        if (!exec_rest_of_line())
            break;
        if (running && !waiting && !pause_until && *pc == 0) {
            /* fall through to the next line on the next iteration */
        }
    }
}

void basic_enter(const char *line)
{
    errmsg[0] = 0;
    if (waiting) {
        input_answer(line);
        return;
    }
    const char *s = line;
    while (*s == ' ')
        s++;
    if (isdigit((unsigned char)*s)) {
        /* "10 PRINT X" is a program line, "10" deletes one; "12*3" is a calculation */
        char *end;
        int num = (int)strtol(s, &end, 10);
        while (*end == ' ')
            end++;
        if (!*end || isalpha((unsigned char)*end) || *end == '?' || *end == '\'') {
            store_line(num, end);
            return;
        }
    }
    str_copy(imm, s, sizeof imm);
    cur_line = -1;
    pc = imm;
    running = false;
    for (;;) {
        bool r = running;
        if (!stmt())
            return;
        if (running && !r)
            return;                          /* RUN / GOTO / CONT: the slices take over */
        if (waiting)
            return;
        expr_skip(&pc);
        if (*pc == ':') {
            pc++;
            continue;
        }
        if (*pc && !keyword("ELSE"))
            error("Syntax error");
        return;
    }
}

bool basic_save(const char *path)
{
    vfile_t *f = vfs_create(path);
    if (!f)
        return false;
    bool ok = true;
    for (int i = 0; ok && i < nlines; i++)
        ok = vf_printf(f, "%d %s\n", lines[i].num, line_text(i)) >= 0;
    return vfs_commit(f, path, ok) == 0;
}

bool basic_load(const char *path)
{
    vfile_t *f = vf_open(path, "r");
    if (!f)
        return false;
    basic_new();
    char line[300];
    while (vf_gets(f, line, sizeof line) >= 0) {
        char *s = line;
        while (*s == ' ')
            s++;
        if (!isdigit((unsigned char)*s))
            continue;
        char *end;
        int num = (int)strtol(s, &end, 10);
        while (*end == ' ')
            end++;
        store_line(num, end);
    }
    vf_close(f);
    return true;
}
