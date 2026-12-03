/* Minimal test framework: TEST(name) { ... CHECK(cond); } registered automatically.
 * Screen helpers drive the whole system through the host key queue and read the cells back. */
#ifndef COMP_TEST_H
#define COMP_TEST_H

#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/term.h"
#include "host.h"

typedef void (*test_fn)(void);
void test_register(const char *name, test_fn fn);
extern int test_failures;

#define TEST(name)                                                                     \
    static void name(void);                                                            \
    __attribute__((constructor)) static void reg_##name(void) { test_register(#name, name); } \
    static void name(void)

#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                    \
            test_failures++;                                                           \
        }                                                                              \
    } while (0)

#define CHECK_EQ_STR(a, b)                                                             \
    do {                                                                               \
        const char *a_ = (a), *b_ = (b);                                               \
        if (strcmp(a_, b_)) {                                                          \
            printf("    FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, a_, b_);   \
            test_failures++;                                                           \
        }                                                                              \
    } while (0)

/* system helpers */
void sys_reset(void);                  /* fresh data folder, fake clock, launcher in front */
void run(int steps);                   /* main loop steps (each advances the fake clock 20 ms) */
void keys(const char *s);              /* type text (\n = Enter) and run until consumed */
void key(int k);                       /* one key and run */
bool screen_has(const char *text);     /* anywhere on screen */
int screen_find(const char *text);     /* row containing text or -1 */
bool select_item(const char *text);    /* arrows until the row showing text is selected */
const char *row(int y);                /* row text */
void dump_screen(void);
const char *data_path(const char *rel);   /* host path of a /emmc file, e.g. "emmc/todo.txt" */

#endif
