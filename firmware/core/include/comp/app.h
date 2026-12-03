/* Apps and the main loop.
 *
 * Every program (editor, todo, calendar, mail...) is an app_t. Exactly one app is in front. Apps are
 * event driven and never block: key() for each key, tick() a few times a second while in front (and
 * for background apps that set background = true, e.g. the chat client or a running timer), draw() when
 * the whole screen must be repainted. leave() is called before another app comes to the front and must
 * save anything unsaved: the system can also call save() at any time (low battery, power off), so an
 * app never holds unsaved work across a key press longer than necessary.
 */
#ifndef COMP_APP_H
#define COMP_APP_H

#include <stdbool.h>
#include <stdint.h>

typedef struct app {
    const char *id;            /* short lower-case name: file folder, launcher */
    const char *title;         /* shown in the status bar and the launcher */
    const char *blurb;         /* one line for the launcher */
    void (*enter)(const char *arg);   /* came to the front; arg = file to open or NULL */
    void (*leave)(void);       /* going to the back: save */
    void (*key)(int key);
    void (*tick)(void);        /* ~10 Hz while in front, or always if background */
    void (*draw)(void);        /* repaint everything between the bars and set the hotkey bar */
    void (*save)(void);        /* write unsaved work now (low battery, power off) */
    void (*poll)(void);        /* optional: every turn of the main loop while in front (network I/O) */
    bool background;
} app_t;

/* registry (apps.c) */
extern const app_t *const app_list[];
extern const int app_count;
const app_t *app_find(const char *id);

/* system (sysmain.c) */
void comp_init(void);          /* after the platform is up: settings, status bar, launcher */
void comp_step(void);          /* one turn of the main loop: keys, ticks, redraw */
void app_open(const char *id, const char *arg);   /* bring an app to the front */
void app_back(void);           /* return to the previous app (or the launcher) */
const app_t *app_front(void);
void app_redraw(void);         /* ask for a full repaint before the next key */
void app_footer(const char *keys);  /* hotkey bar: "F1 Help|F2 Save|Esc Menu" */
void app_status(const char *msg);   /* transient message in the status bar (a few seconds) */
void app_wake(void);           /* leave standby (alarms): screen on, idle timer restarted */
void app_save_all(void);       /* every app's save() (power off, low battery) */
bool app_quit_requested(void); /* host simulator: leave the main loop */
void app_request_quit(void);

#endif
