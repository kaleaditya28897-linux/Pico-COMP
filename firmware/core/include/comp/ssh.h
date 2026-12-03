/* SSH-2 client (RFC 4251-4254) over a stream: one interactive session with a pty.
 *
 * Algorithms, kept to one modern set so the code stays small and auditable:
 *   key exchange  curve25519-sha256 (RFC 8731), with OpenSSH's strict-kex (Terrapin countermeasure)
 *   host key      ssh-ed25519
 *   cipher        chacha20-poly1305@openssh.com
 *   sign-in       publickey (ssh-ed25519), password, keyboard-interactive
 * Every OpenSSH since 6.5 (2014) and current Dropbear speak this. Crypto is Monocypher plus sha256.c.
 *
 * Non-blocking: ssh_poll() from the app's poll handler. When it needs the user (an unknown or
 * changed host key, a password or another prompt) the state says so and it waits for
 * ssh_hostkey_decision() or ssh_answer(). Session output arrives through on_data. */
#ifndef COMP_SSH_H
#define COMP_SSH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "comp/sha256.h"
#include "comp/stream.h"

#define SSH_RX_MAX 35000            /* the largest packet RFC 4253 requires us to take */
#define SSH_OQ 12288                /* encrypted packets waiting for the stream */
#define SSH_KNOWN_HOSTS "/emmc/.ssh_known_hosts"
#define SSH_KEY_FILE "/emmc/.ssh/id_ed25519"          /* seed + public key, 64 bytes */
#define SSH_PUB_FILE "/emmc/remote/id_ed25519.pub"     /* one line, for authorized_keys */

typedef enum {
    SSH_OFF,
    SSH_CONNECTING,                 /* TCP, version, key exchange */
    SSH_ASK_HOSTKEY,                /* host_fp is new (host_changed false) or different: decide */
    SSH_SIGNING_IN,
    SSH_ASK,                        /* prompt / prompt_echo: answer with ssh_answer() */
    SSH_OPEN,                       /* the shell is running */
    SSH_CLOSED,                     /* ended normally (exit_status) */
    SSH_FAILED,                     /* error says why */
} ssh_state_t;

typedef struct {
    ssh_state_t state;
    char error[160];
    int exit_status;                /* -1 if the server did not say */
    /* host key check */
    char host_fp[60];               /* "SHA256:..." as OpenSSH shows it */
    bool host_changed;
    /* a question for the user */
    char prompt[200];
    bool prompt_echo, prompt_password;
    /* output */
    void (*on_data)(void *ctx, const char *b, size_t n);
    void *ctx;

    /* ---- private ---- */
    stream_t *s;
    char host[80], user[64];
    int port, cols, rows;
    uint8_t key[64];                /* client Ed25519 secret key (seed + public), if have_key */
    bool have_key;
    int tst;                        /* transport state */
    char v_s[256];
    uint8_t i_c[400];
    size_t i_c_len;
    sha256_t h;                     /* exchange hash being built */
    uint8_t x_priv[32], q_c[32], k_mp[40], hash[32], session_id[32];
    size_t k_mp_len;
    bool have_sid, strict, kexing, first_kex_done, skip_guess, sent_newkeys, got_newkeys, pending_hk;
    uint8_t new_cs[64], new_sc[64], k_cs[64], k_sc[64];
    bool enc_out, enc_in;
    uint32_t seq_out, seq_in;
    uint8_t rbuf[SSH_RX_MAX + 64];
    size_t rlen, rneed;
    uint8_t pb[4200];               /* payload being built */
    size_t pbl;
    uint8_t oq[SSH_OQ];
    size_t oql;
    /* sign-in */
    int ast;
    char methods[120];
    bool pk_tried;
    int pw_tries, kbd_tries;
    int kbd_left, kbd_total;
    uint8_t answers[600];
    size_t answers_len;
    uint8_t kbd_req[1200];          /* the INFO_REQUEST being answered */
    size_t kbd_req_len, kbd_pos;
    /* the channel */
    uint32_t rch, rwin, rmax, lwin_used;
    int replies;                    /* channel request replies expected (pty, shell) */
    bool chan_open, chan_closed;
} ssh_t;

void ssh_start(ssh_t *c, stream_t *s, const char *host, int port, const char *user, int cols, int rows);
void ssh_poll(ssh_t *c);
void ssh_hostkey_decision(ssh_t *c, bool trust);    /* trust: remember it and go on */
void ssh_answer(ssh_t *c, const char *text);         /* UTF-8; NULL cancels the sign-in */
int ssh_send(ssh_t *c, const void *data, size_t n);  /* keystrokes: bytes taken (0 while busy) */
void ssh_close(ssh_t *c);

/* the device's own key: loads it, or makes one (and the .pub file) if there is none */
bool ssh_client_key(uint8_t key[64], bool create);
/* "ssh-ed25519 AAAA... pico-comp" for a public key */
void ssh_pub_line(const uint8_t pub[32], char *out, size_t n);
void ssh_forget_host(const char *host, int port);

#endif
