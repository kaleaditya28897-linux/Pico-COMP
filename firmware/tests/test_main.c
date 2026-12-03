/* Test runner and system helpers (see test.h). */
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

#define MAX_TESTS 512
static struct {
    const char *name;
    test_fn fn;
} tests[MAX_TESTS];
static int ntests;
int test_failures;

void test_register(const char *name, test_fn fn)
{
    if (ntests < MAX_TESTS) {
        tests[ntests].name = name;
        tests[ntests].fn = fn;
        ntests++;
    }
}

static char root[256];

void sys_reset(void)
{
    char cmd[400];
    snprintf(cmd, sizeof cmd, "rm -rf '%s' && mkdir -p '%s'", root, root);
    if (system(cmd))
        printf("cannot reset %s\n", root);
    host_init(root);
    host_set_fake_clock(true);
    host_set_battery(80, false);
    host_clear_printed();
    term_init(30);
    while (sys_key())
        ;
    comp_init();
    app_open("menu", NULL);
    run(3);
}

void run(int steps)
{
    for (int i = 0; i < steps; i++) {
        comp_step();
        host_advance_ms(20);
    }
}

void keys(const char *s)
{
    host_push_text(s);
    while (host_keys_pending())
        run(1);
    run(2);
}

void key(int k)
{
    host_push_key(k);
    run(3);
}

const char *row(int y)
{
    static char buf[TERM_COLS + 1];
    term_row_text(y, buf, sizeof buf);
    return buf;
}

int screen_find(const char *text)
{
    for (int y = 0; y < term_rows(); y++)
        if (strstr(row(y), text))
            return y;
    return -1;
}

bool screen_has(const char *text) { return screen_find(text) >= 0; }

/* moves the selection (Down, then Up) until the row showing text is highlighted */
bool select_item(const char *text)
{
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < 60; i++) {
            int y = screen_find(text);
            if (y >= 0) {
                const char *r = row(y);
                int x = (int)(strstr(r, text) - r);
                if (term_cell(x, y).attr == A_SELECT)
                    return true;
            }
            key(pass ? KEY_UP : KEY_DOWN);
        }
    return false;
}

void dump_screen(void)
{
    for (int y = 0; y < term_rows(); y++)
        printf("    |%s\n", row(y));
}

const char *data_path(const char *rel)
{
    static char p[512];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    return p;
}

int main(int argc, char **argv)
{
    snprintf(root, sizeof root, "/tmp/comp-tests-%d", (int)getpid());   /* the children share it in turn */
    int run_n = 0;
    for (int i = 0; i < ntests; i++) {
        if (argc > 1 && !strstr(tests[i].name, argv[1]))
            continue;
        /* each test in its own process: apps keep their state in statics */
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            test_failures = 0;
            sys_reset();
            tests[i].fn();
            if (test_failures && getenv("DUMP"))
                dump_screen();
            fflush(stdout);
            _exit(test_failures ? 1 : 0);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (!ok)
            test_failures++;
        run_n++;
        if (WIFSIGNALED(st))
            printf("FAIL %s (crashed: signal %d)\n", tests[i].name, WTERMSIG(st));
        else
            printf("%s %s\n", ok ? "ok  " : "FAIL", tests[i].name);
    }
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    if (system(cmd))
        printf("cleanup failed\n");
    printf("%d tests, %d failures\n", run_n, test_failures);
    return test_failures ? 1 : 0;
}
