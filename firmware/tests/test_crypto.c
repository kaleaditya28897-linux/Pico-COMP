/* SHA-256 and the vendored Monocypher primitives SSH uses, against published test vectors
 * (FIPS 180-2, RFC 7748, RFC 8032, RFC 8439 / the original ChaCha20 vectors). */
#include <stdlib.h>

#include "comp/sha256.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"
#include "test.h"

static void unhex(const char *h, uint8_t *out)
{
    for (size_t i = 0; h[2 * i]; i++) {
        char b[3] = {h[2 * i], h[2 * i + 1], 0};
        out[i] = (uint8_t)strtoul(b, NULL, 16);
    }
}

static bool same(const uint8_t *a, const char *hex)
{
    uint8_t b[128];
    unhex(hex, b);
    return !memcmp(a, b, strlen(hex) / 2);
}

TEST(crypto_vectors)
{
    uint8_t h[64];
    sha256("abc", 3, h);
    CHECK(same(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const char *m2 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(m2, strlen(m2), h);
    CHECK(same(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    sha256_t s;
    sha256_init(&s);
    char a[1000];
    memset(a, 'a', sizeof a);
    for (int i = 0; i < 1000; i++)
        sha256_update(&s, a, sizeof a);
    sha256_final(&s, h);
    CHECK(same(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));

    uint8_t ap[32], bp[32], apub[32], bpub[32], k1[32], k2[32];
    unhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", ap);
    unhex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", bp);
    crypto_x25519_public_key(apub, ap);
    crypto_x25519_public_key(bpub, bp);
    CHECK(same(apub, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"));
    CHECK(same(bpub, "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"));
    crypto_x25519(k1, ap, bpub);
    crypto_x25519(k2, bp, apub);
    CHECK(same(k1, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742") && !memcmp(k1, k2, 32));

    uint8_t seed[32], sk[64], pk[32], sig[64];
    unhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", seed);
    crypto_ed25519_key_pair(sk, pk, seed);
    CHECK(same(pk, "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"));
    crypto_ed25519_sign(sig, sk, NULL, 0);
    CHECK(same(sig, "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"));
    CHECK(crypto_ed25519_check(sig, pk, NULL, 0) == 0);
    uint8_t pk2[32], sig2[64], msg = 0x72;
    unhex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", pk2);
    unhex("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00", sig2);
    CHECK(crypto_ed25519_check(sig2, pk2, &msg, 1) == 0);
    msg = 0x73;
    CHECK(crypto_ed25519_check(sig2, pk2, &msg, 1) != 0);

    uint8_t key[32] = {0}, nonce[8] = {0}, zero[64] = {0}, ks[64];
    crypto_chacha20_djb(ks, zero, 64, key, nonce, 0);
    CHECK(same(ks, "76b8e0ada0f13d90405d6ae55386bd28bdd219b8a08ded1aa836efcc8b770dc7da41597c5157488d7724e03fb8d84a376a43b8f41518a11cc387b669b2ee6586"));
    uint8_t pkey[32], tag[16];
    unhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b", pkey);
    const char *pm = "Cryptographic Forum Research Group";
    crypto_poly1305(tag, (const uint8_t *)pm, strlen(pm), pkey);
    CHECK(same(tag, "a8061dc1305136c6c22b8baf0c0127a9"));
}
