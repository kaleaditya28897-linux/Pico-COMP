/* A Matrix client (client-server API v3) for Chat: sign-in (password or access token, server found
 * through .well-known), a long-polling /sync parsed as it streams in, and a queue of actions (send,
 * join, leave, start a direct chat, set the display name) on a second connection. Its memory is
 * static (about 40 KB): Chat keeps running behind other programs.
 *
 * Encrypted rooms are read and written with Olm and Megolm (matrix_e2e.c), like Element: this
 * device's keys are uploaded at sign-in, and giving the account's recovery key verifies the device
 * (cross-signing) and reads older messages from the key backup. Text is UTF-8 both ways. */
#ifndef COMP_MATRIX_H
#define COMP_MATRIX_H

#include <stdbool.h>
#include <stdint.h>

typedef enum { MX_OFF, MX_SIGNING_IN, MX_CONNECTING, MX_ONLINE, MX_RETRY } mx_state_t;
typedef enum { MX_TEXT, MX_EMOTE, MX_NOTICE, MX_MEDIA, MX_ENCRYPTED } mx_kind_t;

#define MX_ID_MAX 96
#define MX_TEXT_MAX 800

typedef struct {
    /* a message; sender is the short name (the user ID's local part); backlog: from the first sync;
     * late: decrypted after newer messages were shown (its key came later). MX_ENCRYPTED: it could
     * not be decrypted, and body says why. */
    void (*message)(const char *room, const char *sender, const char *body, mx_kind_t kind, bool mine,
                    bool backlog, int64_t ts_ms, bool late);
    /* a room we are in, after each sync that mentions it. name "" = unchanged; members -1 = unknown */
    void (*room)(const char *room, const char *name, int members, bool encrypted);
    void (*left)(const char *room);
    void (*invited)(const char *room, const char *name, const char *by);
    void (*opened)(const char *room, const char *name);   /* joined or created on request: show it */
    void (*info)(const char *room, const char *text);     /* room NULL: the Matrix window */
    void (*signed_in)(const char *user, const char *token, const char *base_url);
    void (*signed_out)(const char *why);
} mx_events_t;

void mx_init(const mx_events_t *ev);
/* homeserver "" = find it from the user ID's server (https://server/.well-known/matrix/client) */
void mx_login(const char *user, const char *password, const char *homeserver);
void mx_login_token(const char *token, const char *homeserver_or_user);
void mx_connect(const char *user, const char *token, const char *base_url);
void mx_disconnect(void);
void mx_logout(void);
void mx_poll(void);
mx_state_t mx_state(void);
const char *mx_user(void);              /* "@name:server" once signed in */
const char *mx_status(void);            /* why it is offline, for the window bar */

/* queued; false if the queue is full or not signed in. text is UTF-8 */
bool mx_send(const char *room, const char *text, bool emote);
bool mx_join(const char *room_or_alias);
bool mx_leave(const char *room);
bool mx_dm(const char *user, const char *text);
bool mx_set_name(const char *name);

/* the account's recovery key ("EsTc 1jTN ..."): verifies this device by cross-signing it and opens the
 * key backup; progress and the outcome are reported through info() */
void mx_recovery_key(const char *text);
bool mx_verified(void);                 /* this device is cross-signed */

#endif
