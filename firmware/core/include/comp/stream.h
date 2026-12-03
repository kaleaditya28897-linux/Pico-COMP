/* Byte streams for the network apps: a TCP connection, optionally TLS 1.2, with an outgoing queue
 * and line reading. Non-blocking: call stream_poll() often (an app's poll handler) and read what has
 * arrived. An app allocates its stream slots once in enter() (from the app arena) and connects them
 * as often as it likes; each connection starts with a fresh TLS heap. Close them in leave().
 *
 * TLS checks the server against the built-in root certificates (tools/gen_cabundle.py), or, for
 * Gemini, trusts the first certificate a host shows and refuses a different one later (TOFU, kept in
 * /emmc/.known_hosts). When the clock has never been set, certificate dates cannot be checked and
 * are ignored. */
#ifndef COMP_STREAM_H
#define COMP_STREAM_H

#include <stdbool.h>
#include <stddef.h>

typedef enum { STREAM_CONNECTING, STREAM_OPEN, STREAM_CLOSED, STREAM_ERROR } stream_state_t;
typedef enum { TLS_NONE, TLS_VERIFY, TLS_TOFU } tls_mode_t;

typedef struct stream stream_t;

#define STREAM_TLS_HEAP (72 * 1024)            /* arena bytes a TLS-capable slot needs for mbedTLS */

stream_t *stream_alloc(bool tls_capable);       /* in enter(): about 9 KB, + STREAM_TLS_HEAP with TLS */
bool stream_connect(stream_t *s, const char *host, int port, tls_mode_t tls);   /* false: no Wi-Fi */
void stream_poll(stream_t *s);
stream_state_t stream_state(const stream_t *s);
const char *stream_error(const stream_t *s);   /* why it failed, for the user */
int stream_write(stream_t *s, const void *data, size_t n);   /* queued whole, or -1 (queue full) */
int stream_printf(stream_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int stream_read(stream_t *s, void *buf, size_t n);           /* received bytes, 0 none yet, -1 closed */
int stream_gets(stream_t *s, char *line, int max);           /* a line without CR/LF, or -1 if none */
bool stream_idle(const stream_t *s);           /* nothing queued to send */
void stream_close(stream_t *s);

/* trust on first use */
void tofu_forget(const char *host, int port);
void stream_trust_der(const unsigned char *der, size_t len);  /* tests: one extra root */

#endif
