/* SHA-256 (FIPS 180-4) with HMAC and HKDF, for SSH and Matrix encryption on the UI MCU (mbedTLS
 * lives on the NET MCU). */
#ifndef COMP_SHA256_H
#define COMP_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    size_t n;
} sha256_t;

void sha256_init(sha256_t *s);
void sha256_update(sha256_t *s, const void *data, size_t n);
void sha256_final(sha256_t *s, uint8_t out[32]);
void sha256(const void *data, size_t n, uint8_t out[32]);

/* HMAC-SHA256 (RFC 2104) and HKDF-SHA256 (RFC 5869) */
typedef struct {
    sha256_t inner, outer;
} hmac256_t;

void hmac256_init(hmac256_t *h, const void *key, size_t klen);
void hmac256_update(hmac256_t *h, const void *data, size_t n);
void hmac256_final(hmac256_t *h, uint8_t out[32]);
void hmac256(const void *key, size_t klen, const void *data, size_t n, uint8_t out[32]);
/* salt NULL = HashLen zero bytes */
void hkdf256(const void *salt, size_t slen, const void *ikm, size_t ilen, const void *info, size_t nlen,
             uint8_t *out, size_t olen);

#endif
