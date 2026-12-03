/* AES-256 (FIPS 197) with CBC (PKCS#7 padding) and CTR, for Matrix end-to-end encryption on the UI
 * MCU. Byte-oriented and small; the tables live in flash. */
#ifndef COMP_AES_H
#define COMP_AES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t rk[240];               /* 15 round keys */
} aes256_t;

void aes256_init(aes256_t *a, const uint8_t key[32]);
void aes256_encrypt_block(const aes256_t *a, const uint8_t in[16], uint8_t out[16]);
void aes256_decrypt_block(const aes256_t *a, const uint8_t in[16], uint8_t out[16]);

/* CBC with PKCS#7: encrypt n bytes of buf in place (buf needs room for n rounded up to the next 16,
 * always at least one padding byte); returns the new length, 0 if cap is too small */
size_t aes256_cbc_encrypt(const uint8_t key[32], const uint8_t iv[16], uint8_t *buf, size_t n, size_t cap);
/* in place; returns the plaintext length, or -1 if n is not a multiple of 16 or the padding is bad */
long aes256_cbc_decrypt(const uint8_t key[32], const uint8_t iv[16], uint8_t *buf, size_t n);
/* CTR with a 128-bit big-endian counter starting at iv; encrypts or decrypts in place */
void aes256_ctr(const uint8_t key[32], const uint8_t iv[16], uint8_t *buf, size_t n);

#endif
