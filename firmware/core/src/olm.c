/* Olm, Megolm, key backup and secret storage primitives; see olm.h. */
#include "comp/olm.h"

#include <string.h>

#include "comp/aes.h"
#include "comp/sha256.h"
#include "comp/util.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"

#define VERSION 3
#define MAC_LEN 8

/* ---------- message encoding (protobuf-like: tag, varint or length-prefixed) ---------- */

static size_t put_varint(uint8_t *o, uint32_t v)
{
    size_t n = 0;
    while (v >= 0x80) {
        o[n++] = (uint8_t)(v | 0x80);
        v >>= 7;
    }
    o[n++] = (uint8_t)v;
    return n;
}

static bool get_varint(const uint8_t **p, const uint8_t *end, uint32_t *v)
{
    uint32_t r = 0;
    for (int shift = 0; *p < end && shift < 35; shift += 7) {
        uint8_t b = *(*p)++;
        r |= (uint32_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) {
            *v = r;
            return true;
        }
    }
    return false;
}

typedef struct {
    const uint8_t *bytes[8];       /* length-prefixed fields by number */
    uint32_t len[8];
    uint32_t num[8];               /* varint fields */
    bool has[8];
} fields_t;

static bool parse_fields(const uint8_t *p, const uint8_t *end, fields_t *f)
{
    memset(f, 0, sizeof *f);
    while (p < end) {
        uint32_t tag, v;
        if (!get_varint(&p, end, &tag))
            return false;
        uint32_t field = tag >> 3, wire = tag & 7;
        if (wire == 0) {
            if (!get_varint(&p, end, &v))
                return false;
            if (field < 8) {
                f->num[field] = v;
                f->has[field] = true;
            }
        } else if (wire == 2) {
            if (!get_varint(&p, end, &v) || v > (uint32_t)(end - p))
                return false;
            if (field < 8) {
                f->bytes[field] = p;
                f->len[field] = v;
                f->has[field] = true;
            }
            p += v;
        } else
            return false;
    }
    return true;
}

/* ---------- keys and the AES-SHA2 cipher ---------- */

static void dh(uint8_t out[32], const uint8_t sk[32], const uint8_t pk[32]) { crypto_x25519(out, sk, pk); }

/* HKDF(message key) -> AES key, MAC key, IV */
static void cipher_keys(const uint8_t *ikm, size_t n, const char *info, uint8_t k[80])
{
    hkdf256(NULL, 0, ikm, n, info, strlen(info), k, 80);
}

static void mac8(const uint8_t key[32], const uint8_t *data, size_t n, uint8_t out[MAC_LEN])
{
    uint8_t full[32];
    hmac256(key, 32, data, n, full);
    memcpy(out, full, MAC_LEN);
    crypto_wipe(full, sizeof full);
}

static bool same(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++)
        d |= a[i] ^ b[i];
    return d == 0;
}

/* ---------- Olm ---------- */

static void root_kdf(const uint8_t *salt, size_t slen, const uint8_t *secret, size_t n, const char *info,
                     uint8_t root[32], uint8_t chain[32])
{
    uint8_t k[64];
    hkdf256(salt, slen, secret, n, info, strlen(info), k, 64);
    memcpy(root, k, 32);
    memcpy(chain, k + 32, 32);
    crypto_wipe(k, sizeof k);
}

static void chain_step(uint8_t chain[32])
{
    static const uint8_t two = 2;
    hmac256(chain, 32, &two, 1, chain);
}

static void message_key(const uint8_t chain[32], uint8_t key[32])
{
    static const uint8_t one = 1;
    hmac256(chain, 32, &one, 1, key);
}

void olm_outbound(olm_session_t *s, const uint8_t our_id_sk[32], const uint8_t their_id_pk[32],
                  const uint8_t their_otk_pk[32], const uint8_t random[64])
{
    memset(s, 0, sizeof *s);
    uint8_t base_sk[32], secret[96];
    memcpy(base_sk, random, 32);
    crypto_x25519_public_key(s->alice_base, base_sk);
    crypto_x25519_public_key(s->alice_identity, our_id_sk);
    memcpy(s->bob_otk, their_otk_pk, 32);
    dh(secret, our_id_sk, their_otk_pk);
    dh(secret + 32, base_sk, their_id_pk);
    dh(secret + 64, base_sk, their_otk_pk);
    root_kdf(NULL, 0, secret, 96, "OLM_ROOT", s->root, s->send_chain);
    memcpy(s->send_sk, random + 32, 32);
    crypto_x25519_public_key(s->send_pk, s->send_sk);
    s->has_sender = true;
    s->outbound = true;
    crypto_wipe(base_sk, sizeof base_sk);
    crypto_wipe(secret, sizeof secret);
}

bool olm_prekey_parse(uint8_t *msg, size_t n, olm_prekey_t *p)
{
    fields_t f;
    if (n < 1 || msg[0] != VERSION || !parse_fields(msg + 1, msg + n, &f))
        return false;
    if (!f.has[1] || !f.has[2] || !f.has[3] || !f.has[4] || f.len[1] != 32 || f.len[2] != 32 || f.len[3] != 32)
        return false;
    p->otk = f.bytes[1];
    p->base = f.bytes[2];
    p->identity = f.bytes[3];
    p->inner = (uint8_t *)f.bytes[4];
    p->inner_len = f.len[4];
    return true;
}

bool olm_matches(const olm_session_t *s, const olm_prekey_t *p)
{
    return same(s->alice_identity, p->identity, 32) && same(s->alice_base, p->base, 32) && same(s->bob_otk, p->otk, 32);
}

/* the ratchet key of a normal message, without decrypting it */
static bool ratchet_of(const uint8_t *msg, size_t n, const uint8_t **ratchet)
{
    fields_t f;
    if (n < 1 + MAC_LEN || msg[0] != VERSION || !parse_fields(msg + 1, msg + n - MAC_LEN, &f) || !f.has[1] ||
        f.len[1] != 32)
        return false;
    *ratchet = f.bytes[1];
    return true;
}

void olm_inbound(olm_session_t *s, const uint8_t our_id_sk[32], const uint8_t our_otk_sk[32], const olm_prekey_t *p)
{
    memset(s, 0, sizeof *s);
    uint8_t secret[96];
    dh(secret, our_otk_sk, p->identity);
    dh(secret + 32, our_id_sk, p->base);
    dh(secret + 64, our_otk_sk, p->base);
    memcpy(s->alice_identity, p->identity, 32);
    memcpy(s->alice_base, p->base, 32);
    memcpy(s->bob_otk, p->otk, 32);
    const uint8_t *ratchet = NULL;
    if (ratchet_of(p->inner, p->inner_len, &ratchet)) {
        root_kdf(NULL, 0, secret, 96, "OLM_ROOT", s->root, s->recv[0].chain);
        memcpy(s->recv[0].ratchet, ratchet, 32);
        s->nrecv = 1;
    }
    s->received = true;
    crypto_wipe(secret, sizeof secret);
}

size_t olm_encrypt(olm_session_t *s, const uint8_t our_id_pk[32], const uint8_t *plain, size_t n,
                   const uint8_t random[32], uint8_t *out, size_t cap, int *type)
{
    if (!s->has_sender) {                       /* our turn: a new ratchet key */
        if (!s->nrecv)
            return 0;
        uint8_t secret[32];
        memcpy(s->send_sk, random, 32);
        crypto_x25519_public_key(s->send_pk, s->send_sk);
        dh(secret, s->send_sk, s->recv[0].ratchet);
        root_kdf(s->root, 32, secret, 32, "OLM_RATCHET", s->root, s->send_chain);
        s->send_index = 0;
        s->has_sender = true;
        crypto_wipe(secret, sizeof secret);
    }
    bool pre = !s->received;
    size_t head = pre ? 1 + 3 * 34 + 1 + 3 : 0;  /* room for the pre-key wrapper */
    size_t padded = (n / 16 + 1) * 16;
    size_t mlen = 1 + 34 + 1 + 5 + 1 + 3 + padded + MAC_LEN;
    if (head + mlen > cap)
        return 0;
    uint8_t mk[32], k[80];
    message_key(s->send_chain, mk);
    cipher_keys(mk, 32, "OLM_KEYS", k);
    uint8_t *m = out + head;
    size_t o = 0;
    m[o++] = VERSION;
    m[o++] = 0x0A;
    m[o++] = 32;
    memcpy(m + o, s->send_pk, 32);
    o += 32;
    m[o++] = 0x10;
    o += put_varint(m + o, s->send_index);
    m[o++] = 0x22;
    o += put_varint(m + o, (uint32_t)padded);
    memmove(m + o, plain, n);                   /* plain may lie inside out */
    aes256_cbc_encrypt(k, k + 64, m + o, n, padded);
    o += padded;
    mac8(k + 32, m, o, m + o);
    o += MAC_LEN;
    chain_step(s->send_chain);
    s->send_index++;
    crypto_wipe(mk, sizeof mk);
    crypto_wipe(k, sizeof k);
    *type = pre ? 0 : 1;
    if (!pre) {
        memmove(out, m, o);
        return o;
    }
    uint8_t hdr[120];
    size_t h = 0;
    hdr[h++] = VERSION;
    hdr[h++] = 0x0A;
    hdr[h++] = 32;
    memcpy(hdr + h, s->bob_otk, 32);
    h += 32;
    hdr[h++] = 0x12;
    hdr[h++] = 32;
    memcpy(hdr + h, s->alice_base, 32);
    h += 32;
    hdr[h++] = 0x1A;
    hdr[h++] = 32;
    memcpy(hdr + h, our_id_pk, 32);
    h += 32;
    hdr[h++] = 0x22;
    h += put_varint(hdr + h, (uint32_t)o);
    memmove(out + h, m, o);
    memcpy(out, hdr, h);
    return h + o;
}

static void keep_skipped(olm_session_t *s, const uint8_t ratchet[32], const uint8_t chain[32], uint32_t index)
{
    if (s->nskipped == OLM_SKIPPED) {           /* the oldest goes */
        memmove(&s->skipped[0], &s->skipped[1], sizeof s->skipped[0] * (OLM_SKIPPED - 1));
        s->nskipped--;
    }
    olm_skipped_t *k = &s->skipped[s->nskipped++];
    memcpy(k->ratchet, ratchet, 32);
    message_key(chain, k->key);
    k->index = index;
}

long olm_decrypt(olm_session_t *s, uint8_t *msg, size_t n, uint8_t **plain)
{
    fields_t f;
    if (n < 1 + MAC_LEN || msg[0] != VERSION || !parse_fields(msg + 1, msg + n - MAC_LEN, &f))
        return -1;
    if (!f.has[1] || f.len[1] != 32 || !f.has[2] || !f.has[4] || !f.len[4] || f.len[4] % 16)
        return -1;
    const uint8_t *ratchet = f.bytes[1];
    uint32_t index = f.num[2];
    olm_session_t t = *s;                       /* changes are kept only if the message is genuine */
    uint8_t mk[32];
    bool found = false;
    int c = -1;
    for (int i = 0; i < t.nrecv; i++)
        if (same(t.recv[i].ratchet, ratchet, 32))
            c = i;
    if (c >= 0 && index < t.recv[c].index) {    /* an older message: its key was kept */
        for (int i = 0; i < t.nskipped; i++)
            if (t.skipped[i].index == index && same(t.skipped[i].ratchet, ratchet, 32)) {
                memcpy(mk, t.skipped[i].key, 32);
                memmove(&t.skipped[i], &t.skipped[i + 1], sizeof t.skipped[0] * (size_t)(t.nskipped - i - 1));
                t.nskipped--;
                found = true;
                break;
            }
        if (!found)
            goto fail;
    } else {
        if (c < 0) {                            /* they turned their ratchet: a new receiving chain */
            if (!t.has_sender)
                goto fail;
            uint8_t secret[32];
            olm_chain_t nc;
            dh(secret, t.send_sk, ratchet);
            memcpy(nc.ratchet, ratchet, 32);
            nc.index = 0;
            root_kdf(t.root, 32, secret, 32, "OLM_RATCHET", t.root, nc.chain);
            crypto_wipe(secret, sizeof secret);
            if (t.nrecv == OLM_RECV_CHAINS)
                t.nrecv--;
            memmove(&t.recv[1], &t.recv[0], sizeof t.recv[0] * t.nrecv);
            t.recv[0] = nc;
            t.nrecv++;
            t.has_sender = false;               /* we make a new ratchet key when we next send */
            crypto_wipe(t.send_sk, sizeof t.send_sk);
            c = 0;
        }
        olm_chain_t *ch = &t.recv[c];
        if (index - ch->index > OLM_MAX_GAP)
            goto fail;
        while (ch->index < index) {
            keep_skipped(&t, ch->ratchet, ch->chain, ch->index);
            chain_step(ch->chain);
            ch->index++;
        }
        message_key(ch->chain, mk);
        chain_step(ch->chain);
        ch->index++;
    }
    uint8_t k[80], mac[MAC_LEN];
    cipher_keys(mk, 32, "OLM_KEYS", k);
    mac8(k + 32, msg, n - MAC_LEN, mac);
    long len = -1;
    if (same(mac, msg + n - MAC_LEN, MAC_LEN)) {
        uint8_t *ct = (uint8_t *)f.bytes[4];
        len = aes256_cbc_decrypt(k, k + 64, ct, f.len[4]);
        if (len >= 0) {
            *plain = ct;
            t.received = true;
            *s = t;
        }
    }
    crypto_wipe(k, sizeof k);
    crypto_wipe(mk, sizeof mk);
    crypto_wipe(&t, sizeof t);
    return len;
fail:
    crypto_wipe(&t, sizeof t);
    return -1;
}

/* ---------- Megolm ---------- */

static void rehash(megolm_t *m, int from, int to)
{
    uint8_t seed = (uint8_t)to;
    hmac256(m->r[from], 32, &seed, 1, m->r[to]);
}

void megolm_advance(megolm_t *m)
{
    uint32_t mask = 0x00FFFFFF;
    int h = 0;
    m->counter++;
    while (h < 4) {                             /* how much of the ratchet turns */
        if (!(m->counter & mask))
            break;
        h++;
        mask >>= 8;
    }
    for (int i = 3; i >= h; i--)
        rehash(m, h, i);
}

void megolm_advance_to(megolm_t *m, uint32_t to)
{
    for (int j = 0; j < 4; j++) {
        int shift = (3 - j) * 8;
        uint32_t mask = ~(uint32_t)0 << shift;
        uint32_t steps = ((to >> shift) - (m->counter >> shift)) & 0xff;
        if (!steps)
            continue;
        while (steps > 1) {
            rehash(m, j, j);
            steps--;
        }
        for (int k = 3; k >= j; k--)
            rehash(m, j, k);
        m->counter = to & mask;
    }
}

void megolm_out_init(megolm_out_t *o, const uint8_t random[160])
{
    uint8_t seed[32];
    memcpy(o->m.r, random, 128);
    o->m.counter = 0;
    memcpy(seed, random + 128, 32);
    crypto_ed25519_key_pair(o->sign_sk, o->sign_pk, seed);   /* wipes seed */
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

size_t megolm_session_key(const megolm_out_t *o, uint8_t out[229])
{
    out[0] = 2;
    put_be32(out + 1, o->m.counter);
    memcpy(out + 5, o->m.r, 128);
    memcpy(out + 133, o->sign_pk, 32);
    crypto_ed25519_sign(out + 165, o->sign_sk, out, 165);
    return 229;
}

size_t megolm_encrypt(megolm_out_t *o, const uint8_t *plain, size_t n, uint8_t *out, size_t cap)
{
    size_t padded = (n / 16 + 1) * 16;
    if (1 + 6 + 1 + 3 + padded + MAC_LEN + 64 > cap)
        return 0;
    uint8_t k[80];
    cipher_keys(&o->m.r[0][0], 128, "MEGOLM_KEYS", k);
    size_t p = 0;
    out[p++] = VERSION;
    out[p++] = 0x08;
    p += put_varint(out + p, o->m.counter);
    out[p++] = 0x12;
    p += put_varint(out + p, (uint32_t)padded);
    memmove(out + p, plain, n);                 /* plain may lie inside out, after the header */
    aes256_cbc_encrypt(k, k + 64, out + p, n, padded);
    p += padded;
    mac8(k + 32, out, p, out + p);
    p += MAC_LEN;
    crypto_ed25519_sign(out + p, o->sign_sk, out, p);
    p += 64;
    crypto_wipe(k, sizeof k);
    megolm_advance(&o->m);
    return p;
}

size_t megolm_export(const megolm_t *m, const uint8_t sign_pk[32], uint8_t out[165])
{
    out[0] = 1;
    put_be32(out + 1, m->counter);
    memcpy(out + 5, m->r, 128);
    memcpy(out + 133, sign_pk, 32);
    return 165;
}

bool megolm_import(const uint8_t *raw, size_t n, megolm_t *m, uint8_t sign_pk[32])
{
    if (n == 229 && raw[0] == 2) {
        if (crypto_ed25519_check(raw + 165, raw + 133, raw, 165) != 0)
            return false;
    } else if (!(n == 165 && raw[0] == 1))
        return false;
    m->counter = (uint32_t)raw[1] << 24 | (uint32_t)raw[2] << 16 | (uint32_t)raw[3] << 8 | raw[4];
    memcpy(m->r, raw + 5, 128);
    memcpy(sign_pk, raw + 133, 32);
    return true;
}

long megolm_decrypt(const megolm_t *first, const uint8_t sign_pk[32], uint8_t *msg, size_t n, uint32_t *index,
                    uint8_t **plain)
{
    fields_t f;
    if (n < 1 + MAC_LEN + 64 || msg[0] != VERSION || !parse_fields(msg + 1, msg + n - MAC_LEN - 64, &f))
        return -1;
    if (!f.has[1] || !f.has[2] || !f.len[2] || f.len[2] % 16)
        return -1;
    if (crypto_ed25519_check(msg + n - 64, sign_pk, msg, n - 64) != 0)
        return -1;
    *index = f.num[1];
    if (*index < first->counter)
        return -1;                              /* before what we were given */
    megolm_t m = *first;
    megolm_advance_to(&m, *index);
    uint8_t k[80], mac[MAC_LEN];
    cipher_keys(&m.r[0][0], 128, "MEGOLM_KEYS", k);
    mac8(k + 32, msg, n - MAC_LEN - 64, mac);
    long len = -1;
    if (same(mac, msg + n - MAC_LEN - 64, MAC_LEN)) {
        uint8_t *ct = (uint8_t *)f.bytes[2];
        len = aes256_cbc_decrypt(k, k + 64, ct, f.len[2]);
        if (len >= 0)
            *plain = ct;
    }
    crypto_wipe(&m, sizeof m);
    crypto_wipe(k, sizeof k);
    return len;
}

/* ---------- backup, recovery key, secret storage ---------- */

long pk_decrypt(const uint8_t sk[32], const uint8_t ephemeral[32], const uint8_t mac[8], uint8_t *ct, size_t n)
{
    uint8_t secret[32], k[80], m[MAC_LEN];
    dh(secret, sk, ephemeral);
    cipher_keys(secret, 32, "", k);
    mac8(k + 32, (const uint8_t *)"", 0, m);    /* libolm's MAC covers nothing; kept for compatibility */
    long len = -1;
    if (same(m, mac, MAC_LEN))
        len = aes256_cbc_decrypt(k, k + 64, ct, n);
    crypto_wipe(secret, sizeof secret);
    crypto_wipe(k, sizeof k);
    return len;
}

size_t pk_encrypt(const uint8_t pk[32], const uint8_t random[32], uint8_t *buf, size_t n, size_t cap,
                  uint8_t ephemeral[32], uint8_t mac[8])
{
    uint8_t sk[32], secret[32], k[80];
    memcpy(sk, random, 32);
    crypto_x25519_public_key(ephemeral, sk);
    dh(secret, sk, pk);
    cipher_keys(secret, 32, "", k);
    size_t len = aes256_cbc_encrypt(k, k + 64, buf, n, cap);
    mac8(k + 32, (const uint8_t *)"", 0, mac);
    crypto_wipe(sk, sizeof sk);
    crypto_wipe(secret, sizeof secret);
    crypto_wipe(k, sizeof k);
    return len;
}

bool recovery_key_decode(const char *text, uint8_t key[32])
{
    static const char alphabet[] = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
    uint8_t b[40] = {0};                        /* big-endian base-256 number */
    int digits = 0;
    for (const char *p = text; *p; p++) {
        if (*p == ' ' || *p == '-' || *p == '\t')
            continue;
        const char *a = strchr(alphabet, *p);
        if (!a || !*p)
            return false;
        uint32_t carry = (uint32_t)(a - alphabet);
        for (int i = (int)sizeof b - 1; i >= 0; i--) {
            carry += 58u * b[i];
            b[i] = (uint8_t)carry;
            carry >>= 8;
        }
        if (carry)
            return false;
        digits++;
    }
    /* 35 bytes: 0x8B 0x01, the key, a parity byte (the XOR of all before it) */
    for (size_t i = 0; i < sizeof b - 35; i++)
        if (b[i])
            return false;
    const uint8_t *r = b + sizeof b - 35;
    uint8_t parity = 0;
    for (int i = 0; i < 34; i++)
        parity ^= r[i];
    bool ok = digits >= 40 && r[0] == 0x8B && r[1] == 0x01 && parity == r[34];
    if (ok)
        memcpy(key, r + 2, 32);
    crypto_wipe(b, sizeof b);
    return ok;
}

static void ssss_keys(const uint8_t key[32], const char *name, uint8_t k[64])
{
    static const uint8_t zero[32];
    hkdf256(zero, 32, key, 32, name, strlen(name), k, 64);
}

bool ssss_check_key(const uint8_t key[32], const uint8_t iv[16], const uint8_t mac[32])
{
    uint8_t k[64], z[32] = {0}, m[32];
    ssss_keys(key, "", k);
    aes256_ctr(k, iv, z, 32);
    hmac256(k + 32, 32, z, 32, m);
    bool ok = same(m, mac, 32);
    crypto_wipe(k, sizeof k);
    return ok;
}

long ssss_decrypt(const uint8_t key[32], const char *name, const uint8_t iv[16], uint8_t *ct, size_t n,
                  const uint8_t mac[32])
{
    uint8_t k[64], m[32];
    ssss_keys(key, name, k);
    hmac256(k + 32, 32, ct, n, m);
    long r = -1;
    if (same(m, mac, 32)) {
        aes256_ctr(k, iv, ct, n);
        r = (long)n;
    }
    crypto_wipe(k, sizeof k);
    return r;
}

size_t b64u_encode(const void *in, size_t n, char *out, size_t cap)
{
    size_t l = base64_encode(in, n, out, cap);
    while (l && out[l - 1] == '=')
        out[--l] = 0;
    return l;
}
