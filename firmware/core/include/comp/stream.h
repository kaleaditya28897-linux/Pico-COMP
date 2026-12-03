/* Byte streams for the network apps: a TCP connection, optionally TLS 1.2, with an outgoing queue
 * and line reading. Non-blocking: call stream_poll() often (an app's poll handler) and read what has
 * arrived. An app allocates its stream slots once (about 9 KB each) and connects them as often as it
 * likes. Close them when done.
 *
 * TLS itself runs below net.h (on the NET MCU; tls.h), which checks the server against the built-in
 * root certificates. For Gemini the first certificate a host shows is trusted and a different one
 * refused later (TOFU, kept in /emmc/.known_hosts): that check is made here. When the clock has never
 * been set, certificate dates cannot be checked and are ignored. */
#ifndef COMP_STREAM_H
#define COMP_STREAM_H

#include <stdbool.h>
#include <stddef.h>

typedef enum { STREAM_CONNECTING, STREAM_OPEN, STREAM_CLOSED, STREAM_ERROR } stream_state_t;
typedef enum { TLS_NONE, TLS_VERIFY, TLS_TOFU } tls_mode_t;   /* the same values as tls.h TLS_MODE_* */

typedef struct stream stream_t;

stream_t *stream_alloc(void);                   /* from the app arena: call in enter() */
void stream_init(stream_t *s);                  /* or place one in static memory (STREAM_SIZE bytes) */
bool stream_connect(stream_t *s, const char *host, int port, tls_mode_t tls);   /* false: failed now */
void stream_poll(stream_t *s);
stream_state_t stream_state(const stream_t *s);
const char *stream_error(const stream_t *s);   /* why it failed, for the user */
int stream_write(stream_t *s, const void *data, size_t n);   /* queued whole, or -1 (queue full) */
int stream_printf(stream_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int stream_read(stream_t *s, void *buf, size_t n);           /* received bytes, 0 none yet, -1 closed */
int stream_gets(stream_t *s, char *line, int max);           /* a line without CR/LF, or -1 if none */
bool stream_idle(const stream_t *s);           /* nothing queued to send */
int stream_socket(const stream_t *s);          /* the net.h socket, -1 if none */
/* STARTTLS: once the server has said go ahead, the open stream turns TLS (CONNECTING until done).
 * Anything still unread is discarded, as the protocol requires. */
bool stream_starttls(stream_t *s, tls_mode_t tls);
void stream_close(stream_t *s);

#define STREAM_INBUF 4096
#define STREAM_OUTBUF 4096
#define STREAM_SIZE (STREAM_INBUF + STREAM_OUTBUF + 320)

void tofu_forget(const char *host, int port);

#endif
