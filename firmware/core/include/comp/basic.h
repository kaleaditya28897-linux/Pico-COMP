/* BASIC interpreter for Calc: line-numbered programs, immediate mode (a calculator), cooperative
 * execution (basic_run_slice runs a bounded number of statements, so the device never freezes). */
#ifndef COMP_BASIC_H
#define COMP_BASIC_H

#include <stdbool.h>

typedef struct {
    void (*out)(const char *s);          /* text to the console (may contain \n) */
    void (*cls)(void);
    int (*inkey)(void);                  /* a pending key or 0 (INKEY$) */
} basic_io_t;

void basic_init(const basic_io_t *io);   /* takes ~110 KB of the app arena: call it in enter() */
/* one line typed by the user: a numbered line is stored, anything else runs at once */
void basic_enter(const char *line);
bool basic_running(void);
bool basic_waiting_input(void);          /* INPUT is waiting: the next basic_enter() is its answer */
void basic_run_slice(int max_statements);
void basic_break(void);                  /* Esc: stop the program ("Break in 120") */
bool basic_load(const char *path);
bool basic_save(const char *path);
void basic_new(void);
int basic_line_count(void);
const char *basic_prompt(void);          /* "? " while INPUT waits, "" otherwise */

#endif
