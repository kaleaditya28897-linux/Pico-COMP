/* Olm, Megolm, key backup, the recovery key and secret storage against an independent
 * implementation: tests/olm_peer.py with vodozemac (Matrix.org's Rust library) and Python's
 * 'cryptography'. Skipped when vodozemac is missing (VODOZEMAC_PYTHON names a Python that has it). */
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "comp/olm.h"
#include "comp/util.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"
#include "test.h"

static FILE *to_peer, *from_peer;
static pid_t peer;
static char ans[8192];

static bool peer_start(void)
{
    int in[2], out[2];
    if (pipe(in) || pipe(out))
        return false;
    fflush(stdout);
    peer = fork();
    if (peer == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[1]);
        close(out[0]);
        const char *py = getenv("VODOZEMAC_PYTHON");
        execlp(py ? py : "python3", py ? py : "python3", "-I", COMP_TESTS_DIR "/olm_peer.py", (char *)NULL);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    to_peer = fdopen(in[1], "w");
    from_peer = fdopen(out[0], "r");
    if (!fgets(ans, sizeof ans, from_peer) || !strstr(ans, "ready")) {
        printf("    (vodozemac missing: skipped; set VODOZEMAC_PYTHON) %s", ans);
        fclose(to_peer);
        fclose(from_peer);
        waitpid(peer, NULL, 0);
        return false;
    }
    return true;
}

static void peer_stop(void)
{
    fclose(to_peer);
    fclose(from_peer);
    waitpid(peer, NULL, 0);
}

static const char *ask(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static const char *ask(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(to_peer, fmt, ap);
    va_end(ap);
    fputc('\n', to_peer);
    fflush(to_peer);
    if (!fgets(ans, sizeof ans, from_peer))
        ans[0] = 0;
    if (strstr(ans, "\"error\""))
        printf("    peer: %s", ans);
    return ans;
}

/* a string field of the last answer (no escapes in what the tests use) */
static const char *get(const char *key)
{
    static char v[4][4096];
    static int k;
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\": ", key);
    const char *p = strstr(ans, pat);
    char *o = v[k++ % 4];
    o[0] = 0;
    if (!p)
        return o;
    p += strlen(pat);
    if (*p == '"') {
        p++;
        size_t n = strcspn(p, "\"");
        memcpy(o, p, n);
        o[n] = 0;
    } else {
        size_t n = strcspn(p, ",}");
        memcpy(o, p, n);
        o[n] = 0;
    }
    return o;
}

static size_t unb64(const char *s, uint8_t *out, size_t cap)
{
    long n = base64_decode(s, strlen(s), out, cap);
    return n < 0 ? 0 : (size_t)n;
}

static void rnd(uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)rand();
}

static uint8_t buf[4096];
static char text[6000];

TEST(olm_interop)
{
    if (!peer_start())
        return;
    srand(7);
    uint8_t id_sk[32], id_pk[32], their_id[32], their_otk[32], r[64];
    rnd(id_sk, 32);
    crypto_x25519_public_key(id_pk, id_sk);
    char me[48];
    b64u_encode(id_pk, 32, me, sizeof me);
    ask("{\"op\":\"account\"}");
    CHECK(unb64(get("curve"), their_id, 32) == 32 && unb64(get("otk"), their_otk, 32) == 32);

    /* we start: a pre-key message, then normal messages both ways */
    static olm_session_t s;
    rnd(r, 64);
    olm_outbound(&s, id_sk, their_id, their_otk, r);
    int type = -1;
    rnd(r, 32);
    size_t n = olm_encrypt(&s, id_pk, (const uint8_t *)"hello from pico", 15, r, buf, sizeof buf, &type);
    CHECK(n > 0 && type == 0);
    b64u_encode(buf, n, text, sizeof text);
    ask("{\"op\":\"inbound\",\"curve\":\"%s\",\"body\":\"%s\"}", me, text);
    CHECK(!strcmp(get("plain"), "hello from pico"));
    rnd(r, 32);
    n = olm_encrypt(&s, id_pk, (const uint8_t *)"second, still pre-key", 21, r, buf, sizeof buf, &type);
    CHECK(type == 0);
    b64u_encode(buf, n, text, sizeof text);
    ask("{\"op\":\"decrypt\",\"type\":0,\"body\":\"%s\"}", text);
    CHECK(!strcmp(get("plain"), "second, still pre-key"));
    for (int round = 0; round < 4; round++) {
        char want[40];
        snprintf(want, sizeof want, "reply %d", round);
        ask("{\"op\":\"encrypt\",\"plain\":\"%s\"}", want);
        CHECK(!strcmp(get("type"), "1"));
        n = unb64(get("body"), buf, sizeof buf);
        uint8_t *plain;
        long l = olm_decrypt(&s, buf, n, &plain);
        CHECK(l == (long)strlen(want) && !memcmp(plain, want, (size_t)l));
        snprintf(want, sizeof want, "answer %d", round);
        rnd(r, 32);
        n = olm_encrypt(&s, id_pk, (const uint8_t *)want, strlen(want), r, buf, sizeof buf, &type);
        CHECK(type == 1);
        b64u_encode(buf, n, text, sizeof text);
        ask("{\"op\":\"decrypt\",\"type\":1,\"body\":\"%s\"}", text);
        CHECK(!strcmp(get("plain"), want));
    }
    /* out of order, a replay, and a tampered message (which changes nothing) */
    static char m1[600], m2[600], m3[600];
    ask("{\"op\":\"encrypt\",\"plain\":\"one\"}");
    strcpy(m1, get("body"));
    ask("{\"op\":\"encrypt\",\"plain\":\"two\"}");
    strcpy(m2, get("body"));
    ask("{\"op\":\"encrypt\",\"plain\":\"three\"}");
    strcpy(m3, get("body"));
    uint8_t *plain;
    n = unb64(m3, buf, sizeof buf);
    buf[n / 2] ^= 1;
    CHECK(olm_decrypt(&s, buf, n, &plain) == -1);
    n = unb64(m3, buf, sizeof buf);
    CHECK(olm_decrypt(&s, buf, n, &plain) == 5 && !memcmp(plain, "three", 5));
    n = unb64(m1, buf, sizeof buf);
    CHECK(olm_decrypt(&s, buf, n, &plain) == 3 && !memcmp(plain, "one", 3));
    n = unb64(m1, buf, sizeof buf);
    CHECK(olm_decrypt(&s, buf, n, &plain) == -1);
    n = unb64(m2, buf, sizeof buf);
    CHECK(olm_decrypt(&s, buf, n, &plain) == 3 && !memcmp(plain, "two", 3));

    /* they start, to our one-time key */
    uint8_t otk_sk[32], otk_pk[32];
    rnd(otk_sk, 32);
    crypto_x25519_public_key(otk_pk, otk_sk);
    char otk[48];
    b64u_encode(otk_pk, 32, otk, sizeof otk);
    ask("{\"op\":\"outbound\",\"curve\":\"%s\",\"otk\":\"%s\",\"plain\":\"{\\\"type\\\":\\\"m.room_key\\\"}\"}", me, otk);
    CHECK(!strcmp(get("type"), "0"));
    n = unb64(get("body"), buf, sizeof buf);
    olm_prekey_t p;
    CHECK(olm_prekey_parse(buf, n, &p));
    CHECK(!memcmp(p.otk, otk_pk, 32) && !memcmp(p.identity, their_id, 32));
    static olm_session_t b;
    olm_inbound(&b, id_sk, otk_sk, &p);
    CHECK(olm_matches(&b, &p));
    long l = olm_decrypt(&b, p.inner, p.inner_len, &plain);
    CHECK(l == 21 && !memcmp(plain, "{\"type\":\"m.room_key\"}", 21));
    rnd(r, 32);
    n = olm_encrypt(&b, id_pk, (const uint8_t *)"got it", 6, r, buf, sizeof buf, &type);
    CHECK(type == 1);
    b64u_encode(buf, n, text, sizeof text);
    ask("{\"op\":\"decrypt\",\"type\":1,\"body\":\"%s\"}", text);
    CHECK(!strcmp(get("plain"), "got it"));
    peer_stop();
}

TEST(megolm_interop)
{
    if (!peer_start())
        return;
    srand(11);
    /* their session: we decrypt, in any order; a forged signature fails */
    ask("{\"op\":\"group_new\"}");
    uint8_t raw[300], spk[32];
    static megolm_t m;
    size_t n = unb64(get("session_key"), raw, sizeof raw);
    CHECK(n == 229 && megolm_import(raw, n, &m, spk));
    char sid[48];
    b64u_encode(spk, 32, sid, sizeof sid);
    CHECK(!strcmp(sid, get("session_id")));
    static char msgs[5][800];
    for (int i = 0; i < 5; i++) {
        ask("{\"op\":\"group_encrypt\",\"plain\":\"group message %d\"}", i);
        strcpy(msgs[i], get("msg"));
    }
    int order[5] = {3, 0, 4, 1, 2};
    for (int k = 0; k < 5; k++) {
        int i = order[k];
        n = unb64(msgs[i], buf, sizeof buf);
        uint32_t idx = 99;
        uint8_t *plain;
        long l = megolm_decrypt(&m, spk, buf, n, &idx, &plain);
        char want[40];
        snprintf(want, sizeof want, "group message %d", i);
        CHECK(l == (long)strlen(want) && !memcmp(plain, want, (size_t)l) && idx == (uint32_t)i);
    }
    n = unb64(msgs[2], buf, sizeof buf);
    buf[n - 3] ^= 0x10;
    uint32_t idx;
    uint8_t *plain;
    CHECK(megolm_decrypt(&m, spk, buf, n, &idx, &plain) == -1);
    /* an exported key (as in backups) from index 3: earlier messages cannot be read */
    {
        char sk[400];
        b64u_encode(raw, 229, sk, sizeof sk);
        ask("{\"op\":\"group_inbound\",\"session_key\":\"%s\"}", sk);
        CHECK(!strcmp(get("first"), "0"));
        ask("{\"op\":\"group_export\",\"index\":3}");
        static megolm_t e;
        uint8_t epk[32];
        n = unb64(get("key"), raw, sizeof raw);
        CHECK(n == 165 && megolm_import(raw, n, &e, epk) && e.counter == 3 && !memcmp(epk, spk, 32));
        n = unb64(msgs[4], buf, sizeof buf);
        CHECK(megolm_decrypt(&e, epk, buf, n, &idx, &plain) == 15 && idx == 4);
        n = unb64(msgs[1], buf, sizeof buf);
        CHECK(megolm_decrypt(&e, epk, buf, n, &idx, &plain) == -1);
    }
    /* our session: they decrypt, also after many ratchet steps */
    static megolm_out_t o;
    uint8_t r[160];
    rnd(r, sizeof r);
    megolm_out_init(&o, r);
    uint8_t key[229];
    megolm_session_key(&o, key);
    char sk[400];
    b64u_encode(key, 229, sk, sizeof sk);
    ask("{\"op\":\"group_inbound\",\"session_key\":\"%s\"}", sk);
    b64u_encode(o.sign_pk, 32, sid, sizeof sid);
    CHECK(!strcmp(get("session_id"), sid));
    for (int i = 0; i < 3; i++) {
        char t[40];
        snprintf(t, sizeof t, "from pico %d", i);
        n = megolm_encrypt(&o, (const uint8_t *)t, strlen(t), buf, sizeof buf);
        b64u_encode(buf, n, text, sizeof text);
        ask("{\"op\":\"group_decrypt\",\"msg\":\"%s\"}", text);
        CHECK(!strcmp(get("plain"), t) && atoi(get("index")) == i);
    }
    /* our session exported at index 1 (as for key backup): they read from there on */
    {
        static megolm_t first;
        uint8_t ex[165];
        rnd(r, sizeof r);
        static megolm_out_t o2;
        megolm_out_init(&o2, r);
        megolm_advance(&o2.m);
        first = o2.m;
        megolm_export(&first, o2.sign_pk, ex);
        char ek[300];
        b64u_encode(ex, sizeof ex, ek, sizeof ek);
        ask("{\"op\":\"group_import\",\"key\":\"%s\"}", ek);
        CHECK(!strcmp(get("first"), "1"));
        /* plain inside out (as matrix_e2e.c does it) */
        memcpy(buf + 16, "exported", 8);
        n = megolm_encrypt(&o2, buf + 16, 8, buf, sizeof buf);
        b64u_encode(buf, n, text, sizeof text);
        ask("{\"op\":\"group_decrypt\",\"msg\":\"%s\"}", text);
        CHECK(!strcmp(get("plain"), "exported") && atoi(get("index")) == 1);
        ask("{\"op\":\"group_inbound\",\"session_key\":\"%s\"}", sk);   /* back to the first session */
    }
    for (int i = 0; i < 300; i++)
        megolm_advance(&o.m);
    n = megolm_encrypt(&o, (const uint8_t *)"later", 5, buf, sizeof buf);
    b64u_encode(buf, n, text, sizeof text);
    ask("{\"op\":\"group_decrypt\",\"msg\":\"%s\"}", text);
    CHECK(!strcmp(get("plain"), "later") && atoi(get("index")) == 303);
    peer_stop();
}

TEST(megolm_ratchet_jumps)
{
    /* advance_to must equal stepping one at a time, across the 2^8 and 2^16 boundaries */
    static megolm_t a, b;
    srand(3);
    rnd(&a.r[0][0], 128);
    a.counter = 0xFFF0;
    b = a;
    uint32_t targets[] = {0xFFF1, 0xFFFF, 0x10000, 0x10001, 0x100FF, 0x10100, 0x10302};
    for (size_t t = 0; t < sizeof targets / sizeof targets[0]; t++) {
        while (a.counter < targets[t])
            megolm_advance(&a);
        megolm_t c = b;
        megolm_advance_to(&c, targets[t]);
        CHECK(c.counter == a.counter && !memcmp(c.r, a.r, 128));
    }
}

TEST(backup_and_secrets)
{
    if (!peer_start())
        return;
    srand(5);
    /* key backup: their PkEncryption, our decryption */
    uint8_t sk[32], pk[32];
    rnd(sk, 32);
    crypto_x25519_public_key(pk, sk);
    char pub[48];
    b64u_encode(pk, 32, pub, sizeof pub);
    ask("{\"op\":\"pk_encrypt\",\"pub\":\"%s\",\"plain\":\"{\\\"session_key\\\":\\\"abc\\\"}\"}", pub);
    uint8_t eph[32], mac[8];
    CHECK(unb64(get("eph"), eph, 32) == 32 && unb64(get("mac"), mac, 8) == 8);
    size_t n = unb64(get("ct"), buf, sizeof buf);
    CHECK(pk_decrypt(sk, eph, mac, buf, n) == 21 && !memcmp(buf, "{\"session_key\":\"abc\"}", 21));
    mac[0] ^= 1;
    n = unb64(get("ct"), buf, sizeof buf);
    CHECK(pk_decrypt(sk, eph, mac, buf, n) == -1);
    /* and the other way: our backup upload, their decryption */
    {
        uint8_t r[32];
        rnd(r, 32);
        memcpy(buf, "{\"session_key\":\"xyz\"}", 21);
        size_t l = pk_encrypt(pk, r, buf, 21, sizeof buf, eph, mac);
        CHECK(l == 32);
        char ct[100], m8[20], e[48], skb[48];
        b64u_encode(buf, l, ct, sizeof ct);
        b64u_encode(mac, 8, m8, sizeof m8);
        b64u_encode(eph, 32, e, sizeof e);
        b64u_encode(sk, 32, skb, sizeof skb);
        ask("{\"op\":\"pk_decrypt\",\"sk\":\"%s\",\"ct\":\"%s\",\"mac\":\"%s\",\"eph\":\"%s\"}", skb, ct, m8, e);
        CHECK(strstr(ans, "\"plain\": \"{\\\"session_key\\\": \\\"xyz\\\"}\"") != NULL ||
              strstr(ans, "\"plain\": \"{\\\"session_key\\\":\\\"xyz\\\"}\"") != NULL);
    }
    /* the recovery key */
    uint8_t key[32], got[32];
    rnd(key, 32);
    char kb[48];
    b64u_encode(key, 32, kb, sizeof kb);
    ask("{\"op\":\"recovery_key\",\"key\":\"%s\"}", kb);
    char rk[80];
    str_copy(rk, get("text"), sizeof rk);
    CHECK(strlen(rk) == 59);                    /* 48 characters in groups of four */
    CHECK(recovery_key_decode(rk, got) && !memcmp(got, key, 32));
    rk[10] = rk[10] == 'a' ? 'b' : 'a';         /* one wrong character: the parity catches it */
    CHECK(!recovery_key_decode(rk, got));
    CHECK(!recovery_key_decode("EsT0 not base58", got));
    /* secret storage: the key check and a secret */
    ask("{\"op\":\"ssss_encrypt\",\"key\":\"%s\",\"name\":\"\",\"plain\":\"%s\"}", kb,
        "\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000"
        "\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000\\u0000");
    uint8_t iv[16], m32[32];
    CHECK(unb64(get("iv"), iv, 16) == 16 && unb64(get("mac"), m32, 32) == 32);
    CHECK(ssss_check_key(key, iv, m32));
    key[0] ^= 1;
    CHECK(!ssss_check_key(key, iv, m32));
    key[0] ^= 1;
    ask("{\"op\":\"ssss_encrypt\",\"key\":\"%s\",\"name\":\"m.cross_signing.self_signing\",\"plain\":\"c2VjcmV0IHNlZWQ\"}", kb);
    CHECK(unb64(get("iv"), iv, 16) == 16 && unb64(get("mac"), m32, 32) == 32);
    n = unb64(get("ct"), buf, sizeof buf);
    CHECK(ssss_decrypt(key, "m.cross_signing.self_signing", iv, buf, n, m32) == 15 && !memcmp(buf, "c2VjcmV0IHNlZWQ", 15));
    n = unb64(get("ct"), buf, sizeof buf);
    CHECK(ssss_decrypt(key, "m.megolm_backup.v1", iv, buf, n, m32) == -1);   /* the name is bound in */
    /* our Ed25519 signatures check out for them */
    uint8_t seed[32], esk[64], epk[32], sig[64];
    rnd(seed, 32);
    crypto_ed25519_key_pair(esk, epk, seed);
    const char *canon = "{\"algorithms\":[\"m.olm.v1.curve25519-aes-sha2\"],\"device_id\":\"PICO\"}";
    crypto_ed25519_sign(sig, esk, (const uint8_t *)canon, strlen(canon));
    char ps[48], ss[100];
    b64u_encode(epk, 32, ps, sizeof ps);
    b64u_encode(sig, 64, ss, sizeof ss);
    ask("{\"op\":\"verify\",\"pub\":\"%s\",\"msg\":\"{\\\"algorithms\\\":[\\\"m.olm.v1.curve25519-aes-sha2\\\"],\\\"device_id\\\":\\\"PICO\\\"}\",\"sig\":\"%s\"}",
        ps, ss);
    CHECK(strstr(ans, "\"ok\": true") != NULL);
    peer_stop();
}
