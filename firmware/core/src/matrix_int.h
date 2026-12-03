/* Between matrix.c (HTTP, /sync, the action queue) and matrix_e2e.c (end-to-end encryption). Not a
 * public interface: apps use comp/matrix.h. */
#ifndef COMP_MATRIX_INT_H
#define COMP_MATRIX_INT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "comp/json.h"
#include "comp/matrix.h"

/* ---------- matrix.c, for matrix_e2e.c ---------- */

void mxi_info(const char *room, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
bool mxi_first_done(void);              /* the first sync of this connection is in */
/* a request on the action connection, with the access token: method and path (the parts added with
 * mxi_add / mxi_add_enc, which URL-encodes), then mxi_send(body or NULL). Its answer goes to
 * e2e_value / e2e_open / e2e_close, then e2e_done. */
void mxi_start(const char *method);
void mxi_add(const char *s);
void mxi_add_enc(const char *s);
void mxi_send(const char *body);
/* the parser for decrypted plaintext (small JSON documents), set up with these callbacks; a use must
 * finish within one call (it is shared) */
json_t *mxi_inner(void (*on_value)(json_t *, json_type_t, const char *, size_t), void (*on_close)(json_t *, bool));
/* an event decrypted later (its key arrived after it): show it like a new timeline event, with
 * note (or NULL) after its text */
void mxi_show_late(const char *room, const char *sender, const char *event_id, int64_t ts, const uint8_t *plain,
                   size_t n, const char *note);

/* ---------- matrix_e2e.c, for matrix.c ---------- */

enum { E2E_READY, E2E_WAIT, E2E_FAIL };         /* e2e_prepare */
enum { E2E_OK, E2E_NO_KEY, E2E_BAD };           /* e2e_decrypt */

/* signed in as user on device (device "" = not known yet: asked with whoami); loads this device's
 * keys or makes new ones */
void e2e_start(const char *user, const char *device);
void e2e_stop(void);                    /* disconnected: nothing more is sent */
void e2e_forget(void);                  /* signed out: the device's keys are deleted */
bool e2e_verified(void);

/* the action connection: local work (one slice per call), then whether a request is due */
void e2e_step(void);
bool e2e_wants(void);
void e2e_request(void);                 /* builds and sends it (mxi_start ... mxi_send) */
void e2e_value(json_t *j, json_type_t t, const char *v, size_t n);
void e2e_open(json_t *j, bool array);
void e2e_close(json_t *j, bool array);
void e2e_done(int status);              /* 0: no answer (the connection failed); -1: send it again */

/* sending: is the room's session shared with every device that should have it? Then the event body
 * for PUT /rooms/{room}/send/m.room.encrypted/{txn} (NULL: too long; said why) */
int e2e_prepare(const char *room);
const char *e2e_encrypt(const char *room, const char *type, const char *content_json);

/* /sync: the top-level to_device, device_lists, device_one_time_keys_count and
 * device_unused_fallback_key_types parts */
void e2e_sync_open(json_t *j, bool array);
void e2e_sync_value(json_t *j, json_type_t t, const char *v, size_t n);
void e2e_sync_close(json_t *j, bool array);
void e2e_sync_done(void);
/* rooms */
void e2e_room_encrypted(const char *room);
bool e2e_is_encrypted(const char *room);
void e2e_room_changed(const char *room);   /* members joined or left, or a gap in the timeline */
/* an m.room.encrypted event: its content.ciphertext (base64, as it is read), then the decryption.
 * why: E2E_OK: NULL or a note to show with the message; otherwise the text to show instead */
void e2e_ciphertext(const char *b64, size_t n, bool cut);
int e2e_decrypt(const char *room, const char *sender, const char *event_id, int64_t ts, const char *algorithm,
                const char *session_id, uint8_t **plain, size_t *len, const char **why);

void e2e_recovery_key(const char *text);

#endif
