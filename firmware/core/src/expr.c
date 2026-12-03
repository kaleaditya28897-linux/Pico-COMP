/* Expression engine (see expr.h): a recursive-descent evaluator, no allocation.
 * Precedence: OR < AND < NOT < comparison < + - < * / MOD < unary - < ^ */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/expr.h"
#include "comp/util.h"

#define MAX_DEPTH 16
#define MAX_ARGS 6

void value_num(value_t *v, double d)
{
    v->is_str = false;
    v->num = d;
    v->str[0] = 0;
}

void value_str(value_t *v, const char *s)
{
    v->is_str = true;
    v->num = 0;
    str_copy(v->str, s, sizeof v->str);
}

void expr_skip(const char **p)
{
    while (**p == ' ' || **p == '\t')
        (*p)++;
}

bool expr_name(const char **p, char *out, int n)
{
    expr_skip(p);
    const char *s = *p;
    if (!isalpha((unsigned char)*s))
        return false;
    int k = 0;
    while (isalnum((unsigned char)*s) || *s == '_') {
        if (k < n - 2)
            out[k++] = (char)toupper((unsigned char)*s);
        s++;
    }
    if (*s == '$') {
        out[k++] = '$';
        s++;
    }
    out[k] = 0;
    *p = s;
    return true;
}

void expr_format(const value_t *v, char *out, int n)
{
    if (v->is_str) {
        str_copy(out, v->str, (size_t)n);
        return;
    }
    double d = v->num;
    if (d == 0) {
        str_copy(out, "0", (size_t)n);
        return;
    }
    if (fabs(d) < 1e15 && d == floor(d))
        snprintf(out, (size_t)n, "%.0f", d);
    else {
        snprintf(out, (size_t)n, "%.10g", d);
        /* E notation like the Model 100: 1.25E+20 */
        for (char *s = out; *s; s++)
            if (*s == 'e')
                *s = 'E';
    }
}

static bool fail(expr_ctx_t *c, const char *msg)
{
    if (!c->error)
        c->error = msg;
    return false;
}

static bool expect(expr_ctx_t *c, const char **p, char ch)
{
    expr_skip(p);
    if (**p != ch) {
        static char msg[24];
        snprintf(msg, sizeof msg, "Expected %c", ch);
        return fail(c, msg);
    }
    (*p)++;
    return true;
}

static bool word(const char **p, const char *w)
{
    expr_skip(p);
    size_t n = strlen(w);
    for (size_t i = 0; i < n; i++)
        if (toupper((unsigned char)(*p)[i]) != w[i])
            return false;
    if (isalnum((unsigned char)(*p)[n]))
        return false;
    *p += n;
    return true;
}

static bool e_or(expr_ctx_t *c, const char **p, value_t *v);

static bool need_num(expr_ctx_t *c, const value_t *v)
{
    return v->is_str ? fail(c, "Type mismatch") : true;
}

/* cell reference like A1 or AB12 (for ranges) */
static bool cell_ref(const char *s, int *len)
{
    int i = 0;
    while (isalpha((unsigned char)s[i]))
        i++;
    if (i == 0 || i > 2 || !isdigit((unsigned char)s[i]))
        return false;
    while (isdigit((unsigned char)s[i]))
        i++;
    *len = i;
    return true;
}

static bool call(expr_ctx_t *c, const char *name, const char **p, value_t *out)
{
    /* range functions take A1:B9 */
    bool agg = !strcmp(name, "SUM") || !strcmp(name, "AVERAGE") || !strcmp(name, "AVG") || !strcmp(name, "COUNT") ||
               !strcmp(name, "MIN") || !strcmp(name, "MAX");
    value_t args[MAX_ARGS];
    int n = 0;
    double sum = 0, mn = INFINITY, mx = -INFINITY;
    int count = 0;
    expr_skip(p);
    if (**p != ')') {
        for (;;) {
            expr_skip(p);
            int l1, l2;
            if (agg && c->range && cell_ref(*p, &l1) && (*p)[l1] == ':' && cell_ref(*p + l1 + 1, &l2)) {
                char from[8] = {0}, to[8] = {0};
                memcpy(from, *p, (size_t)MIN(l1, 7));
                memcpy(to, *p + l1 + 1, (size_t)MIN(l2, 7));
                for (int i = 0; from[i]; i++)
                    from[i] = (char)toupper((unsigned char)from[i]);
                for (int i = 0; to[i]; i++)
                    to[i] = (char)toupper((unsigned char)to[i]);
                double s = 0, a = INFINITY, b = -INFINITY;
                int k = 0;
                if (!c->range(c, from, to, &s, &a, &b, &k))
                    return fail(c, "Bad range");
                sum += s;
                count += k;
                if (k) {
                    mn = MIN(mn, a);
                    mx = MAX(mx, b);
                }
                *p += l1 + 1 + l2;
            } else {
                if (n == MAX_ARGS)
                    return fail(c, "Too many arguments");
                if (!e_or(c, p, &args[n]))
                    return false;
                if (agg && !args[n].is_str) {
                    sum += args[n].num;
                    count++;
                    mn = MIN(mn, args[n].num);
                    mx = MAX(mx, args[n].num);
                }
                n++;
            }
            expr_skip(p);
            if (**p == ',') {
                (*p)++;
                continue;
            }
            break;
        }
    }
    if (!expect(c, p, ')'))
        return false;

    if (agg) {
        if (!strcmp(name, "SUM")) value_num(out, sum);
        else if (!strcmp(name, "COUNT")) value_num(out, count);
        else if (!count) value_num(out, 0);
        else if (!strcmp(name, "MIN")) value_num(out, mn);
        else if (!strcmp(name, "MAX")) value_num(out, mx);
        else value_num(out, sum / count);
        return true;
    }
#define ARGN(k) (n > (k) && !args[k].is_str)
#define NUM1 if (n != 1 || !need_num(c, &args[0])) return fail(c, "Bad argument"); double x = args[0].num
    if (!strcmp(name, "ABS")) { NUM1; value_num(out, fabs(x)); return true; }
    if (!strcmp(name, "INT")) { NUM1; value_num(out, floor(x)); return true; }
    if (!strcmp(name, "FIX")) { NUM1; value_num(out, trunc(x)); return true; }
    if (!strcmp(name, "SGN")) { NUM1; value_num(out, (x > 0) - (x < 0)); return true; }
    if (!strcmp(name, "SQR") || !strcmp(name, "SQRT")) {
        NUM1;
        if (x < 0)
            return fail(c, "Illegal function call");
        value_num(out, sqrt(x));
        return true;
    }
    if (!strcmp(name, "SIN")) { NUM1; value_num(out, sin(x)); return true; }
    if (!strcmp(name, "COS")) { NUM1; value_num(out, cos(x)); return true; }
    if (!strcmp(name, "TAN")) { NUM1; value_num(out, tan(x)); return true; }
    if (!strcmp(name, "ATN")) { NUM1; value_num(out, atan(x)); return true; }
    if (!strcmp(name, "EXP")) { NUM1; value_num(out, exp(x)); return true; }
    if (!strcmp(name, "LOG") || !strcmp(name, "LN")) {
        NUM1;
        if (x <= 0)
            return fail(c, "Illegal function call");
        value_num(out, log(x));
        return true;
    }
    if (!strcmp(name, "LOG10")) { NUM1; value_num(out, x > 0 ? log10(x) : 0); return true; }
    if (!strcmp(name, "RND")) { value_num(out, (double)rand() / ((double)RAND_MAX + 1)); return true; }
    if (!strcmp(name, "ROUND")) {
        if (!ARGN(0))
            return fail(c, "Bad argument");
        double f = n > 1 && ARGN(1) ? pow(10, args[1].num) : 1;
        value_num(out, round(args[0].num * f) / f);
        return true;
    }
    if (!strcmp(name, "PI")) { value_num(out, M_PI); return true; }
    if (!strcmp(name, "IF")) {
        if (n != 3 || !need_num(c, &args[0]))
            return fail(c, "IF(test, then, else)");
        *out = args[0].num != 0 ? args[1] : args[2];
        return true;
    }
    if (!strcmp(name, "LEN")) {
        if (n != 1 || !args[0].is_str)
            return fail(c, "Type mismatch");
        value_num(out, (double)strlen(args[0].str));
        return true;
    }
    if (!strcmp(name, "LEFT$") || !strcmp(name, "RIGHT$") || !strcmp(name, "MID$")) {
        if (n < 2 || !args[0].is_str || !ARGN(1))
            return fail(c, "Type mismatch");
        const char *s = args[0].str;
        int len = (int)strlen(s), a, k;
        if (!strcmp(name, "LEFT$")) { a = 0; k = (int)args[1].num; }
        else if (!strcmp(name, "RIGHT$")) { k = (int)args[1].num; a = len - k; }
        else { a = (int)args[1].num - 1; k = n > 2 && ARGN(2) ? (int)args[2].num : len; }
        if (a < 0) { k += a; a = 0; }
        if (a > len) a = len;
        if (k > len - a) k = len - a;
        if (k < 0) k = 0;
        char tmp[EXPR_STR];
        memcpy(tmp, s + a, (size_t)k);
        tmp[k] = 0;
        value_str(out, tmp);
        return true;
    }
    if (!strcmp(name, "STR$")) {
        if (n != 1 || !need_num(c, &args[0]))
            return false;
        char b[40];
        expr_format(&args[0], b, sizeof b);
        char sp[42];
        snprintf(sp, sizeof sp, "%s%s", args[0].num >= 0 ? " " : "", b);
        value_str(out, sp);
        return true;
    }
    if (!strcmp(name, "VAL")) {
        if (n != 1 || !args[0].is_str)
            return fail(c, "Type mismatch");
        value_num(out, atof(args[0].str));
        return true;
    }
    if (!strcmp(name, "CHR$")) {
        if (n != 1 || !need_num(c, &args[0]))
            return false;
        char b[2] = {(char)(int)args[0].num, 0};
        value_str(out, b);
        return true;
    }
    if (!strcmp(name, "ASC")) {
        if (n != 1 || !args[0].is_str)
            return fail(c, "Type mismatch");
        value_num(out, (unsigned char)args[0].str[0]);
        return true;
    }
    if (!strcmp(name, "UPPER$") || !strcmp(name, "LOWER$")) {
        if (n != 1 || !args[0].is_str)
            return fail(c, "Type mismatch");
        value_str(out, args[0].str);
        for (char *s = out->str; *s; s++)
            *s = (char)(name[0] == 'U' ? toupper((unsigned char)*s) : tolower((unsigned char)*s));
        return true;
    }
    if (c->func && c->func(c, name, args, n, out))
        return true;
    if (c->get_index) {
        int idx[MAX_ARGS];
        for (int i = 0; i < n; i++) {
            if (args[i].is_str)
                return fail(c, "Type mismatch");
            idx[i] = (int)args[i].num;
        }
        if (c->get_index(c, name, idx, n, out))
            return true;
    }
    return fail(c, "Unknown function");
}

static bool e_atom(expr_ctx_t *c, const char **p, value_t *v)
{
    expr_skip(p);
    const char *s = *p;
    if (*s == '(') {
        (*p)++;
        if (!e_or(c, p, v))
            return false;
        return expect(c, p, ')');
    }
    if (*s == '"') {
        s++;
        char tmp[EXPR_STR];
        int k = 0;
        while (*s && *s != '"') {
            if (k < EXPR_STR - 1)
                tmp[k++] = *s;
            s++;
        }
        tmp[k] = 0;
        if (*s == '"')
            s++;
        *p = s;
        value_str(v, tmp);
        return true;
    }
    if (isdigit((unsigned char)*s) || (*s == '.' && isdigit((unsigned char)s[1]))) {
        char *end;
        double d = strtod(s, &end);
        *p = end;
        if (**p == '%') {                      /* 50% = 0.5 (Sheet) */
            d /= 100;
            (*p)++;
        }
        value_num(v, d);
        return true;
    }
    if (*s == '&' && (s[1] == 'H' || s[1] == 'h')) {   /* &HFF */
        char *end;
        long d = strtol(s + 2, &end, 16);
        *p = end;
        value_num(v, (double)d);
        return true;
    }
    char name[32];
    if (expr_name(p, name, sizeof name)) {
        expr_skip(p);
        if (**p == '(') {
            (*p)++;
            if (++c->depth > MAX_DEPTH)
                return fail(c, "Too complex");
            bool ok = call(c, name, p, v);
            c->depth--;
            return ok;
        }
        if (!strcmp(name, "PI")) {
            value_num(v, M_PI);
            return true;
        }
        if (!strcmp(name, "RND")) {
            value_num(v, (double)rand() / ((double)RAND_MAX + 1));
            return true;
        }
        if (c->get && c->get(c, name, v))
            return true;
        if (c->func && c->func(c, name, NULL, 0, v))
            return true;
        return fail(c, "Unknown name");
    }
    return fail(c, *s ? "Syntax error" : "Missing value");
}

static bool e_pow(expr_ctx_t *c, const char **p, value_t *v)
{
    if (!e_atom(c, p, v))
        return false;
    expr_skip(p);
    if (**p == '^') {
        (*p)++;
        value_t r;
        if (!e_pow(c, p, &r) || !need_num(c, v) || !need_num(c, &r))   /* right-associative */
            return false;
        value_num(v, pow(v->num, r.num));
    }
    return true;
}

static bool e_unary(expr_ctx_t *c, const char **p, value_t *v)
{
    expr_skip(p);
    if (**p == '-' || **p == '+') {
        bool neg = **p == '-';
        (*p)++;
        if (!e_unary(c, p, v) || !need_num(c, v))
            return false;
        if (neg)
            v->num = -v->num;
        return true;
    }
    return e_pow(c, p, v);
}

static bool e_mul(expr_ctx_t *c, const char **p, value_t *v)
{
    if (!e_unary(c, p, v))
        return false;
    for (;;) {
        expr_skip(p);
        char op = **p;
        bool mod = false;
        if (op == '*' || op == '/' || op == '\\')
            (*p)++;
        else if (word(p, "MOD"))
            mod = true;
        else
            return true;
        value_t r;
        if (!e_unary(c, p, &r) || !need_num(c, v) || !need_num(c, &r))
            return false;
        if ((op == '/' || op == '\\' || mod) && r.num == 0)
            return fail(c, "Division by zero");
        if (mod)
            v->num = fmod(trunc(v->num), trunc(r.num));
        else if (op == '*')
            v->num *= r.num;
        else if (op == '/')
            v->num /= r.num;
        else
            v->num = trunc(v->num / r.num);
    }
}

static bool e_add(expr_ctx_t *c, const char **p, value_t *v)
{
    if (!e_mul(c, p, v))
        return false;
    for (;;) {
        expr_skip(p);
        char op = **p;
        if (op != '+' && op != '-')
            return true;
        (*p)++;
        value_t r;
        if (!e_mul(c, p, &r))
            return false;
        if (op == '+' && v->is_str && r.is_str) {
            char tmp[EXPR_STR];
            snprintf(tmp, sizeof tmp, "%s%s", v->str, r.str);
            value_str(v, tmp);
        } else if (v->is_str || r.is_str)
            return fail(c, "Type mismatch");
        else
            v->num = op == '+' ? v->num + r.num : v->num - r.num;
    }
}

static bool e_cmp(expr_ctx_t *c, const char **p, value_t *v)
{
    if (!e_add(c, p, v))
        return false;
    expr_skip(p);
    const char *s = *p;
    int op = 0;                              /* 1 = 2 <> 3 < 4 > 5 <= 6 >= */
    if (s[0] == '<' && s[1] == '>') op = 2;
    else if (s[0] == '<' && s[1] == '=') op = 5;
    else if (s[0] == '>' && s[1] == '=') op = 6;
    else if (s[0] == '=') op = 1;
    else if (s[0] == '<') op = 3;
    else if (s[0] == '>') op = 4;
    if (!op)
        return true;
    *p += op >= 5 || op == 2 ? 2 : 1;
    value_t r;
    if (!e_add(c, p, &r))
        return false;
    if (v->is_str != r.is_str)
        return fail(c, "Type mismatch");
    int k = v->is_str ? strcmp(v->str, r.str) : (v->num < r.num ? -1 : v->num > r.num);
    bool res = op == 1 ? k == 0 : op == 2 ? k != 0 : op == 3 ? k < 0 : op == 4 ? k > 0 : op == 5 ? k <= 0 : k >= 0;
    value_num(v, res ? -1 : 0);              /* BASIC truth: -1 */
    return true;
}

static bool e_not(expr_ctx_t *c, const char **p, value_t *v)
{
    if (word(p, "NOT")) {
        if (!e_not(c, p, v) || !need_num(c, v))
            return false;
        value_num(v, (double)~(long)v->num);
        return true;
    }
    return e_cmp(c, p, v);
}

static bool e_and(expr_ctx_t *c, const char **p, value_t *v)
{
    if (!e_not(c, p, v))
        return false;
    while (word(p, "AND")) {
        value_t r;
        if (!e_not(c, p, &r) || !need_num(c, v) || !need_num(c, &r))
            return false;
        value_num(v, (double)((long)v->num & (long)r.num));
    }
    return true;
}

static bool e_or(expr_ctx_t *c, const char **p, value_t *v)
{
    if (++c->depth > MAX_DEPTH)
        return fail(c, "Too complex");
    bool ok = e_and(c, p, v);
    while (ok && word(p, "OR")) {
        value_t r;
        ok = e_and(c, p, &r) && need_num(c, v) && need_num(c, &r);
        if (ok)
            value_num(v, (double)((long)v->num | (long)r.num));
    }
    c->depth--;
    return ok;
}

bool expr_eval(expr_ctx_t *c, const char **p, value_t *out)
{
    c->error = NULL;
    c->depth = 0;
    return e_or(c, p, out);
}

bool expr_eval_str(expr_ctx_t *c, const char *s, value_t *out)
{
    const char *p = s;
    if (!expr_eval(c, &p, out))
        return false;
    expr_skip(&p);
    if (*p)
        return fail(c, "Syntax error");
    return true;
}
