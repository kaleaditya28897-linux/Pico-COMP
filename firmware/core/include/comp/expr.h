/* Expression engine shared by Calc/BASIC, Sheet and the database.
 *
 * Values are numbers (double) or short strings. Syntax is BASIC-like: + - * / ^ MOD, = <> < > <= >=,
 * AND OR NOT, string concatenation with +, "string literals", functions (ABS INT SQR SIN COS TAN ATN LOG
 * EXP RND ROUND MIN MAX PI LEN LEFT$ RIGHT$ MID$ STR$ VAL CHR$ ASC UPPER$ LOWER$ IF SUM AVERAGE COUNT
 * plus whatever the host adds). Names are resolved by the caller: variables for BASIC, cells and ranges
 * (A1, B2:C9) for Sheet.
 */
#ifndef COMP_EXPR_H
#define COMP_EXPR_H

#include <stdbool.h>

#define EXPR_STR 128      /* worst case nesting (16 levels) uses ~30 KB of stack: the UI build gets 64 KB */

typedef struct {
    bool is_str;
    double num;
    char str[EXPR_STR];
} value_t;

typedef struct expr_ctx expr_ctx_t;
struct expr_ctx {
    /* look up a variable / cell; return false if unknown (name upper-cased, may end with $) */
    bool (*get)(expr_ctx_t *c, const char *name, value_t *out);
    /* array element NAME(i, j); NULL = no arrays */
    bool (*get_index)(expr_ctx_t *c, const char *name, const int *idx, int n, value_t *out);
    /* range aggregate for SUM/AVERAGE/MIN/MAX/COUNT over "A1:B9"; NULL = no ranges */
    bool (*range)(expr_ctx_t *c, const char *from, const char *to, double *sum, double *min, double *max, int *count);
    /* extra functions (INKEY$ for BASIC); return false if unknown */
    bool (*func)(expr_ctx_t *c, const char *name, value_t *args, int nargs, value_t *out);
    void *user;
    const char *error;     /* set on failure */
    int depth;
};

/* evaluates the expression at *p and advances *p past it; false + ctx->error on error */
bool expr_eval(expr_ctx_t *c, const char **p, value_t *out);
/* evaluates a whole string */
bool expr_eval_str(expr_ctx_t *c, const char *s, value_t *out);
void expr_format(const value_t *v, char *out, int n);    /* numbers like 12, 0.5, 1.25E+20 */
void value_num(value_t *v, double d);
void value_str(value_t *v, const char *s);
void expr_skip(const char **p);                          /* skip spaces */
bool expr_name(const char **p, char *out, int n);        /* identifier (letters, digits, $), upper-cased */

#endif
