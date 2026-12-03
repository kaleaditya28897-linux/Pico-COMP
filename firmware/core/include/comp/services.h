/* System services shared by apps: clipboard and printing. */
#ifndef COMP_SERVICES_H
#define COMP_SERVICES_H

#include <stdbool.h>
#include <stddef.h>

/* clipboard (one, shared by every app) */
void clip_set(const char *text, size_t len);
const char *clip_get(size_t *len);

/* printing: the text is paginated (settings print_cols, print_lines, print_margin), lines are
 * word-wrapped, each page ends with a form feed and a footer "title - page n". Destination: setting
 * "printer" = serial | usb | file (file: /emmc/print/<title>.txt). Returns pages printed or -1. */
int print_text(const char *title, const char *text, size_t len);
const char *print_destination(void);
/* the text as it is (LF -> CR LF, no pages or footers): labels and other pre-formatted output */
int print_raw(const char *title, const char *text, size_t len);

/* the radio: on while any user needs it, off a minute after the last one lets go (battery) */
enum { NET_WEB = 1, NET_CHAT = 2, NET_MAIL = 4, NET_FEEDS = 8, NET_SYNC = 16, NET_MATRIX = 32 };
void net_need(unsigned who, bool on);
unsigned net_users(void);
void net_idle_tick(void);               /* main loop, every tick */

#endif
