/* Expression engine, BASIC interpreter and the Calc app. */
#include "comp/basic.h"
#include "comp/expr.h"
#include "comp/mem.h"
#include "comp/vfs.h"
#include "test.h"

static char outbuf[8192];
static void cap_out(const char *s) { strncat(outbuf, s, sizeof outbuf - strlen(outbuf) - 1); }
static void cap_cls(void) { outbuf[0] = 0; }
static int no_key(void) { return 0; }
static const basic_io_t cap = {cap_out, cap_cls, no_key};

static const char *run_prog(const char *const *lines)
{
    outbuf[0] = 0;
    app_mem_reset();                         /* as the app switcher does */
    basic_init(&cap);
    for (int i = 0; lines[i]; i++)
        basic_enter(lines[i]);
    for (int i = 0; i < 1000 && basic_running() && !basic_waiting_input(); i++)
        basic_run_slice(1000);
    return outbuf;
}

static double num(const char *s)
{
    expr_ctx_t c = {0};
    value_t v;
    if (!expr_eval_str(&c, s, &v) || v.is_str)
        return -99999;
    return v.num;
}

TEST(expr_arithmetic)
{
    CHECK(num("1+2*3") == 7);
    CHECK(num("(1+2)*3") == 9);
    CHECK(num("2^3^2") == 512);
    CHECK(num("-2^2") == -4);
    CHECK(num("7 MOD 3") == 1);
    CHECK(num("10/4") == 2.5);
    CHECK(num("3>2 AND 1<2") == -1);
    CHECK(num("NOT 0") == -1);
    CHECK(num("sqr(16)+abs(-3)") == 7);
    CHECK(num("50%*80") == 40);
    CHECK(num("len(\"hello\")") == 5);
    CHECK(num("IF(1>2, 10, 20)") == 20);
    CHECK(num("max(3, 9, 4)") == 9);
    CHECK(num("round(3.14159, 2)") == 3.14);
    CHECK(num("&HFF") == 255);
    expr_ctx_t c = {0};
    value_t v;
    CHECK(!expr_eval_str(&c, "1/0", &v));
    CHECK_EQ_STR(c.error, "Division by zero");
    CHECK(!expr_eval_str(&c, "1+", &v));
    CHECK(expr_eval_str(&c, "mid$(\"abcdef\", 2, 3) + right$(\"xyz\", 1)", &v) && v.is_str);
    CHECK_EQ_STR(v.str, "bcdz");
    char b[32];
    value_num(&v, 1.25e20);
    expr_format(&v, b, sizeof b);
    CHECK_EQ_STR(b, "1.25E+20");
    value_num(&v, 0.1 + 0.2);
    expr_format(&v, b, sizeof b);
    CHECK_EQ_STR(b, "0.3");
}

TEST(basic_programs)
{
    const char *p1[] = {"10 FOR I = 1 TO 3", "20 PRINT I;", "30 NEXT I", "40 PRINT \"done\"", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p1), " 1  2  3 done\n");
    const char *p2[] = {"10 GOSUB 100: PRINT \"back\": END", "100 PRINT \"sub\"", "110 RETURN", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p2), "sub\nback\n");
    const char *p3[] = {"10 X = 5", "20 IF X > 3 THEN PRINT \"big\" ELSE PRINT \"small\"",
                        "30 IF X > 9 THEN PRINT \"huge\" ELSE PRINT \"not huge\"", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p3), "big\nnot huge\n");
    const char *p4[] = {"10 DIM A(5)", "20 FOR I = 0 TO 5: A(I) = I * I: NEXT", "30 S = 0",
                        "40 FOR I = 0 TO 5: S = S + A(I): NEXT", "50 PRINT S", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p4), " 55 \n");
    const char *p5[] = {"10 READ N$, V", "20 IF N$ = \"end\" THEN END", "30 PRINT N$; V", "40 GOTO 10",
                        "50 DATA apple, 3, \"pear, ripe\", 5, end, 0", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p5), "apple 3 \npear, ripe 5 \n");
    const char *p6[] = {"10 I = 0", "20 WHILE I < 3", "30 I = I + 1", "40 WEND", "50 PRINT I", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p6), " 3 \n");
    const char *p7[] = {"10 FOR I = 5 TO 1", "20 PRINT \"no\"", "30 NEXT", "40 PRINT \"skip\"", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p7), "skip\n");
    const char *p8[] = {"10 PRINT 1/0", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p8), "?Division by zero in 10\n");
    const char *p9[] = {"10 GOTO 99", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p9), "?Undefined line number in 10\n");
    const char *p10[] = {"10 ON 2 GOSUB 100, 200", "20 END", "100 PRINT \"a\": RETURN", "200 PRINT \"b\": RETURN",
                         "RUN", NULL};
    CHECK_EQ_STR(run_prog(p10), "b\n");
    const char *p11[] = {"10 FOR I = 1 TO 2: FOR J = 1 TO 2: PRINT I*10+J;: NEXT J, I", "RUN", NULL};
    CHECK_EQ_STR(run_prog(p11), " 11  12  21  22 ");
}

TEST(basic_immediate_and_input)
{
    const char *p[] = {"2+3", "? \"a\" + \"b\"", "ans * 2", "x = 4: print x * x", NULL};
    CHECK_EQ_STR(run_prog(p), "5\nab\n10\n 16 \n");
    const char *q[] = {"10 INPUT \"Name\"; N$", "20 PRINT \"Hi \"; N$", "RUN", NULL};
    run_prog(q);
    CHECK(basic_waiting_input());
    basic_enter("Ada");
    while (basic_running())
        basic_run_slice(100);
    CHECK_EQ_STR(outbuf, "Name? Ada\nHi Ada\n");
}

TEST(basic_break_and_save_load)
{
    const char *p[] = {"10 I = I + 1", "20 GOTO 10", "RUN", NULL};
    outbuf[0] = 0;
    app_mem_reset();                         /* as the app switcher does */
    basic_init(&cap);
    for (int i = 0; p[i]; i++)
        basic_enter(p[i]);
    basic_run_slice(5000);
    CHECK(basic_running());
    basic_break();
    CHECK(!basic_running());
    CHECK(strstr(outbuf, "Break in ") != NULL);
    basic_enter("SAVE \"loop\"");
    CHECK(strstr(outbuf, "Saved") != NULL);
    char buf[64] = {0};
    vfs_read_all("/emmc/basic/loop.bas", buf, sizeof buf - 1);
    CHECK_EQ_STR(buf, "10 I = I + 1\n20 GOTO 10\n");
    basic_enter("NEW");
    CHECK(basic_line_count() == 0);
    basic_enter("LOAD \"loop\"");
    CHECK(basic_line_count() == 2);
}

TEST(calc_app_console)
{
    key(KEY_FN | KEY_F8);
    CHECK(screen_has("Pico COMP BASIC"));
    keys("12*3.5\n");
    CHECK(screen_has("42"));
    keys("10 PRINT \"HELLO\"\n");
    keys("RUN\n");
    CHECK(screen_has("HELLO"));
    keys("20 GOTO 20\nRUN\n");
    run(5);
    CHECK(screen_has("Esc Break"));
    key(KEY_ESC);
    CHECK(screen_has("Break in 20"));
    key(KEY_UP);
    key(KEY_UP);
    CHECK(screen_has("> 20 GOTO 20"));        /* history recall shows in the input line */
}
