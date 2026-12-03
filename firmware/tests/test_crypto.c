/* SHA-256 and the vendored Monocypher primitives SSH uses, against published test vectors
 * (FIPS 180-2, RFC 7748, RFC 8032, RFC 8439 / the original ChaCha20 vectors). */
#include <stdlib.h>

#include "comp/aes.h"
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

TEST(crypto_aes256)
{
    uint8_t key[32], b[64], iv[16];
    aes256_t a;
    /* FIPS 197 appendix C.3 */
    unhex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", key);
    unhex("00112233445566778899aabbccddeeff", b);
    aes256_init(&a, key);
    aes256_encrypt_block(&a, b, b);
    CHECK(same(b, "8ea2b7ca516745bfeafc49904b496089"));
    aes256_decrypt_block(&a, b, b);
    CHECK(same(b, "00112233445566778899aabbccddeeff"));
    /* SP 800-38A F.2.5 (CBC-AES256), two blocks, then our PKCS#7 block */
    unhex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4", key);
    unhex("000102030405060708090a0b0c0d0e0f", iv);
    unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51", b);
    CHECK(aes256_cbc_encrypt(key, iv, b, 32, sizeof b) == 48);
    CHECK(same(b, "f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d"));
    CHECK(aes256_cbc_decrypt(key, iv, b, 48) == 32);
    CHECK(same(b, "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"));
    memcpy(b, "hello", 5);
    CHECK(aes256_cbc_encrypt(key, iv, b, 5, 15) == 0);           /* no room for the padding */
    CHECK(aes256_cbc_encrypt(key, iv, b, 5, 16) == 16);
    b[3] ^= 1;
    long r = aes256_cbc_decrypt(key, iv, b, 16);                  /* corrupt: padding check catches most */
    CHECK(r == -1 || r == 5);
    /* SP 800-38A F.5.5 (CTR-AES256) */
    unhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff", iv);
    unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51", b);
    aes256_ctr(key, iv, b, 32);
    CHECK(same(b, "601ec313775789a5b7a7f504bbf3d228f443e3ca4d62b59aca84e990cacaf5c5"));
    aes256_ctr(key, iv, b, 21);                                   /* a partial block decrypts too */
    CHECK(same(b, "6bc1bee22e409f96e93d7e117393172aae2d8a571e"));
}

TEST(crypto_hmac_hkdf)
{
    uint8_t out[64], ikm[22], salt[13], info[10];
    /* RFC 4231 case 2 */
    hmac256("Jefe", 4, "what do ya want for nothing?", 28, out);
    CHECK(same(out, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
    /* RFC 4231 case 6: a key longer than the block */
    uint8_t k[131];
    memset(k, 0xaa, sizeof k);
    hmac256(k, sizeof k, "Test Using Larger Than Block-Size Key - Hash Key First", 54, out);
    CHECK(same(out, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
    /* RFC 5869 case 1 */
    memset(ikm, 0x0b, sizeof ikm);
    unhex("000102030405060708090a0b0c", salt);
    unhex("f0f1f2f3f4f5f6f7f8f9", info);
    hkdf256(salt, sizeof salt, ikm, sizeof ikm, info, sizeof info, out, 42);
    CHECK(same(out, "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"));
    /* RFC 5869 case 3: no salt, no info */
    hkdf256(NULL, 0, ikm, sizeof ikm, "", 0, out, 42);
    CHECK(same(out, "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8"));
}
