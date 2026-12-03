/* Matrix end-to-end encryption primitives, as pure functions (no files, no network):
 *  - Olm (m.olm.v1.curve25519-aes-sha2): 3DH session set-up and the double ratchet, for to-device
 *    messages that carry room keys;
 *  - Megolm (m.megolm.v1.aes-sha2): the room ratchet, message encryption and decryption, session keys;
 *  - key backup decryption (m.megolm_backup.v1.curve25519-aes-sha2, libolm's "PkDecryption");
 *  - the recovery key and secret storage (m.secret_storage.v1.aes-hmac-sha2).
 * Byte formats follow libolm / vodozemac, which the tests check against. Callers supply random bytes. */
#ifndef COMP_OLM_H
#define COMP_OLM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---------- Olm ---------- */

#define OLM_RECV_CHAINS 3
#define OLM_SKIPPED 8
#define OLM_MAX_GAP 2000

typedef struct {
    uint8_t ratchet[32];           /* their ratchet public key */
    uint8_t chain[32];
    uint32_t index;
} olm_chain_t;

typedef struct {
    uint8_t ratchet[32];
    uint8_t key[32];               /* message key */
    uint32_t index;
} olm_skipped_t;

typedef struct {
    uint8_t alice_identity[32], alice_base[32], bob_otk[32];   /* who set it up, with what */
    bool outbound;                 /* we are Alice */
    bool received;                 /* a message came back: stop sending pre-key messages */
    uint8_t root[32];
    bool has_sender;
    uint8_t send_sk[32], send_pk[32], send_chain[32];
    uint32_t send_index;
    uint8_t nrecv, nskipped;
    olm_chain_t recv[OLM_RECV_CHAINS];          /* [0] the newest */
    olm_skipped_t skipped[OLM_SKIPPED];
} olm_session_t;

typedef struct {
    const uint8_t *otk, *base, *identity;       /* 32 bytes each */
    uint8_t *inner;                             /* the normal message inside */
    size_t inner_len;
} olm_prekey_t;

/* Alice: random[64] = base key secret, ratchet key secret */
void olm_outbound(olm_session_t *s, const uint8_t our_id_sk[32], const uint8_t their_id_pk[32],
                  const uint8_t their_otk_pk[32], const uint8_t random[64]);
bool olm_prekey_parse(uint8_t *msg, size_t n, olm_prekey_t *p);
/* Bob, from a pre-key message to our one-time (or fallback) key; then olm_decrypt(p->inner) */
void olm_inbound(olm_session_t *s, const uint8_t our_id_sk[32], const uint8_t our_otk_sk[32], const olm_prekey_t *p);
/* does this pre-key message belong to session s? */
bool olm_matches(const olm_session_t *s, const olm_prekey_t *p);
/* out: message bytes; type 0 (pre-key) or 1; random[32] makes a new ratchet key when one is due.
 * Returns the length, 0 if cap is too small. our_id_pk is needed for pre-key messages. plain must not
 * overlap out. */
size_t olm_encrypt(olm_session_t *s, const uint8_t our_id_pk[32], const uint8_t *plain, size_t n,
                   const uint8_t random[32], uint8_t *out, size_t cap, int *type);
/* a normal message, decrypted in place: returns the plaintext length and sets *plain, or -1 (the
 * session is unchanged then) */
long olm_decrypt(olm_session_t *s, uint8_t *msg, size_t n, uint8_t **plain);

/* ---------- Megolm ---------- */

typedef struct {
    uint8_t r[4][32];
    uint32_t counter;
} megolm_t;

typedef struct {
    megolm_t m;
    uint8_t sign_sk[64], sign_pk[32];          /* Ed25519: the session ID is the public key */
} megolm_out_t;

void megolm_advance(megolm_t *m);
void megolm_advance_to(megolm_t *m, uint32_t index);
/* random[160]: ratchet (128) + signing seed (32) */
void megolm_out_init(megolm_out_t *o, const uint8_t random[160]);
/* the m.room_key session key (version 2, signed), raw bytes (229) */
size_t megolm_session_key(const megolm_out_t *o, uint8_t out[229]);
/* returns the message length (encrypts at the current index, then advances), 0 if cap is too small.
 * plain may lie inside out at an offset of 16 or more (it is moved, then encrypted in place). */
size_t megolm_encrypt(megolm_out_t *o, const uint8_t *plain, size_t n, uint8_t *out, size_t cap);
/* the exported form (version 1, no signature) at the ratchet's index, for key backup */
size_t megolm_export(const megolm_t *m, const uint8_t sign_pk[32], uint8_t out[165]);
/* a session key (version 2, signature checked) or an exported one (version 1, from backups):
 * the ratchet at its first known index and the session's signing key */
bool megolm_import(const uint8_t *raw, size_t n, megolm_t *m, uint8_t sign_pk[32]);
/* decrypts in place from the ratchet at its first known index; -1 if the index is earlier, the
 * MAC or signature is wrong, or the padding is bad */
long megolm_decrypt(const megolm_t *first, const uint8_t sign_pk[32], uint8_t *msg, size_t n, uint32_t *index,
                    uint8_t **plain);

/* ---------- key backup, recovery key, secret storage ---------- */

/* m.megolm_backup.v1.curve25519-aes-sha2 session data for the backup's public key, encrypted in place
 * (cap: n rounded up to 16, plus 16); random[32] is the ephemeral key. Returns the length, 0 if cap is short */
size_t pk_encrypt(const uint8_t pk[32], const uint8_t random[32], uint8_t *buf, size_t n, size_t cap,
                  uint8_t ephemeral[32], uint8_t mac[8]);
/* the same, decrypted in place; -1 on a bad MAC */
long pk_decrypt(const uint8_t sk[32], const uint8_t ephemeral[32], const uint8_t mac[8], uint8_t *ct, size_t n);
/* "EsTc 1jTN ..." (spaces optional) -> the 32-byte key; false if it is not a valid recovery key */
bool recovery_key_decode(const char *text, uint8_t key[32]);
/* the key's check value: encrypting 32 zero bytes under name "" must give this MAC */
bool ssss_check_key(const uint8_t key[32], const uint8_t iv[16], const uint8_t mac[32]);
/* a secret, decrypted in place after its MAC is checked; -1 if the MAC is wrong */
long ssss_decrypt(const uint8_t key[32], const char *name, const uint8_t iv[16], uint8_t *ct, size_t n,
                  const uint8_t mac[32]);

/* unpadded base64 (Matrix's keys and signatures) */
size_t b64u_encode(const void *in, size_t n, char *out, size_t cap);

#endif
