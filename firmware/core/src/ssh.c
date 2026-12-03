/* SSH-2 client: see ssh.h. Message numbers and layouts from RFC 4253 (transport), 4252 (auth),
 * 4254 (connection), 8731 (curve25519-sha256), OpenSSH PROTOCOL.chacha20poly1305 and the
 * strict-kex extension (PROTOCOL, "kex-strict-*-v00@openssh.com"). */
#include "comp/ssh.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "comp/sys.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"

enum {
    MSG_DISCONNECT = 1, MSG_IGNORE = 2, MSG_UNIMPLEMENTED = 3, MSG_DEBUG = 4, MSG_SERVICE_REQUEST = 5,
    MSG_SERVICE_ACCEPT = 6, MSG_EXT_INFO = 7, MSG_KEXINIT = 20, MSG_NEWKEYS = 21, MSG_KEX_ECDH_INIT = 30,
    MSG_KEX_ECDH_REPLY = 31, MSG_USERAUTH_REQUEST = 50, MSG_USERAUTH_FAILURE = 51, MSG_USERAUTH_SUCCESS = 52,
    MSG_USERAUTH_BANNER = 53, MSG_USERAUTH_60 = 60, MSG_USERAUTH_INFO_RESPONSE = 61, MSG_GLOBAL_REQUEST = 80,
    MSG_REQUEST_FAILURE = 82, MSG_CHANNEL_OPEN = 90, MSG_CHANNEL_OPEN_CONFIRMATION = 91,
    MSG_CHANNEL_OPEN_FAILURE = 92, MSG_CHANNEL_WINDOW_ADJUST = 93, MSG_CHANNEL_DATA = 94,
    MSG_CHANNEL_EXTENDED_DATA = 95, MSG_CHANNEL_EOF = 96, MSG_CHANNEL_CLOSE = 97, MSG_CHANNEL_REQUEST = 98,
    MSG_CHANNEL_SUCCESS = 99, MSG_CHANNEL_FAILURE = 100,
};

enum { T_CONNECT, T_VERSION, T_KEX, T_AUTH, T_SESSION, T_DONE };
enum { A_SERVICE, A_NONE, A_PUBKEY, A_PASSWORD, A_KBD, A_ASK_PASSWORD, A_ASK_KBD, A_OK };

#define VERSION "SSH-2.0-PicoCOMP_1.0"
#define LWIN (1u << 20)                 /* our channel window: output is drawn as it comes */
#define LMAX 16384                      /* largest channel data packet we accept */

static void fail(ssh_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(ssh_t *c, const char *fmt, ...)
{
    if (c->state == SSH_FAILED)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->error, sizeof c->error, fmt, ap);
    va_end(ap);
    c->state = SSH_FAILED;
    c->tst = T_DONE;
    stream_close(c->s);
    crypto_wipe(c->key, sizeof c->key);
    crypto_wipe(c->k_cs, sizeof c->k_cs);
    crypto_wipe(c->k_sc, sizeof c->k_sc);
    crypto_wipe(c->x_priv, sizeof c->x_priv);
    crypto_wipe(c->answers, sizeof c->answers);
}

/* ---------- building payloads ---------- */

static void p_begin(ssh_t *c, uint8_t type)
{
    c->pbl = 0;
    c->pb[c->pbl++] = type;
}

static void p_bytes(ssh_t *c, const void *d, size_t n)
{
    if (c->pbl + n > sizeof c->pb) {
        c->pbl = sizeof c->pb + 1;          /* marks an overflow: p_send refuses */
        return;
    }
    memcpy(c->pb + c->pbl, d, n);
    c->pbl += n;
}

static void p_u8(ssh_t *c, uint8_t v) { p_bytes(c, &v, 1); }

static void p_u32(ssh_t *c, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    p_bytes(c, b, 4);
}

static void p_str(ssh_t *c, const void *d, size_t n)
{
    p_u32(c, (uint32_t)n);
    p_bytes(c, d, n);
}

static void p_cstr(ssh_t *c, const char *s) { p_str(c, s, strlen(s)); }

static void be64(uint8_t *o, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        o[i] = (uint8_t)(v >> (56 - 8 * i));
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* frames, pads, encrypts and queues the payload; false if the queue is full */
static bool p_send(ssh_t *c)
{
    if (c->pbl > sizeof c->pb) {
        fail(c, "internal: message too large");
        return false;
    }
    size_t pl = c->pbl;
    /* with chacha20-poly1305 the length is not part of the 8-byte alignment */
    size_t aligned = c->enc_out ? 1 + pl : 4 + 1 + pl;
    size_t pad = 8 - aligned % 8;
    if (pad < 4)
        pad += 8;
    size_t plen = 1 + pl + pad, total = 4 + plen + (c->enc_out ? 16 : 0);
    if (c->oql + total > SSH_OQ)
        return false;
    uint8_t *o = c->oq + c->oql;
    o[0] = (uint8_t)(plen >> 24);
    o[1] = (uint8_t)(plen >> 16);
    o[2] = (uint8_t)(plen >> 8);
    o[3] = (uint8_t)plen;
    o[4] = (uint8_t)pad;
    memcpy(o + 5, c->pb, pl);
    sys_random(o + 5 + pl, pad);
    if (c->enc_out) {
        uint8_t nonce[8], zero[32] = {0}, pk[32];
        be64(nonce, c->seq_out);
        crypto_chacha20_djb(o, o, 4, c->k_cs + 32, nonce, 0);
        crypto_chacha20_djb(pk, zero, 32, c->k_cs, nonce, 0);
        crypto_chacha20_djb(o + 4, o + 4, plen, c->k_cs, nonce, 1);
        crypto_poly1305(o + 4 + plen, o, 4 + plen, pk);
        crypto_wipe(pk, sizeof pk);
    }
    c->oql += total;
    c->seq_out++;
    return true;
}

static void flush(ssh_t *c)
{
    size_t done = 0;
    while (done < c->oql) {
        size_t k = MIN(c->oql - done, 1024);
        if (stream_write(c->s, c->oq + done, k) < 0)
            break;
        done += k;
    }
    if (done) {
        memmove(c->oq, c->oq + done, c->oql - done);
        c->oql -= done;
    }
}

/* ---------- reading payloads ---------- */

typedef struct {
    const uint8_t *p;
    size_t n;
    bool bad;
} rd_t;

static uint8_t g_u8(rd_t *r)
{
    if (r->n < 1) {
        r->bad = true;
        return 0;
    }
    r->n--;
    return *r->p++;
}

static uint32_t g_u32(rd_t *r)
{
    if (r->n < 4) {
        r->bad = true;
        return 0;
    }
    uint32_t v = rd32(r->p);
    r->p += 4;
    r->n -= 4;
    return v;
}

static const uint8_t *g_str(rd_t *r, size_t *len)
{
    uint32_t l = g_u32(r);
    if (r->bad || l > r->n) {
        r->bad = true;
        *len = 0;
        return (const uint8_t *)"";
    }
    const uint8_t *s = r->p;
    r->p += l;
    r->n -= l;
    *len = l;
    return s;
}

/* a string as C text (cut to fit) */
static void g_cstr(rd_t *r, char *out, size_t n)
{
    size_t l;
    const uint8_t *s = g_str(r, &l);
    l = MIN(l, n - 1);
    memcpy(out, s, l);
    out[l] = 0;
}

/* is name in the comma-separated list? */
static bool in_list(const uint8_t *list, size_t n, const char *name)
{
    size_t nl = strlen(name);
    for (size_t i = 0; i < n;) {
        size_t e = i;
        while (e < n && list[e] != ',')
            e++;
        if (e - i == nl && !memcmp(list + i, name, nl))
            return true;
        i = e + 1;
    }
    return false;
}

/* ---------- key exchange ---------- */

static void h_str(sha256_t *h, const void *d, size_t n)
{
    uint8_t l[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    sha256_update(h, l, 4);
    sha256_update(h, d, n);
}

static void send_kexinit(ssh_t *c)
{
    p_begin(c, MSG_KEXINIT);
    uint8_t cookie[16];
    sys_random(cookie, sizeof cookie);
    p_bytes(c, cookie, 16);
    p_cstr(c, c->first_kex_done ? "curve25519-sha256,curve25519-sha256@libssh.org"
                                : "curve25519-sha256,curve25519-sha256@libssh.org,ext-info-c,kex-strict-c-v00@openssh.com");
    p_cstr(c, "ssh-ed25519");
    p_cstr(c, "chacha20-poly1305@openssh.com");
    p_cstr(c, "chacha20-poly1305@openssh.com");
    p_cstr(c, "hmac-sha2-256");             /* not used with an AEAD cipher, but some servers negotiate it */
    p_cstr(c, "hmac-sha2-256");
    p_cstr(c, "none");
    p_cstr(c, "none");
    p_cstr(c, "");
    p_cstr(c, "");
    p_u8(c, 0);
    p_u32(c, 0);
    c->i_c_len = MIN(c->pbl, sizeof c->i_c);
    memcpy(c->i_c, c->pb, c->i_c_len);
    p_send(c);
    c->kexing = true;
    c->sent_newkeys = c->got_newkeys = false;
}

static void on_kexinit(ssh_t *c, const uint8_t *pay, size_t n)
{
    if (!c->kexing || c->sent_newkeys)
        send_kexinit(c);                    /* the server starts a new exchange (rekey) */
    rd_t r = {pay + 17, n - 17, false};
    size_t l[10];
    const uint8_t *f[10];
    for (int i = 0; i < 10; i++)
        f[i] = g_str(&r, &l[i]);
    bool follows = g_u8(&r);
    if (r.bad) {
        fail(c, "the server sent a broken key exchange message");
        return;
    }
    const char *kex = in_list(f[0], l[0], "curve25519-sha256") ? "curve25519-sha256"
                      : in_list(f[0], l[0], "curve25519-sha256@libssh.org") ? "curve25519-sha256@libssh.org"
                                                                             : NULL;
    if (!kex || !in_list(f[1], l[1], "ssh-ed25519") || !in_list(f[2], l[2], "chacha20-poly1305@openssh.com") ||
        !in_list(f[3], l[3], "chacha20-poly1305@openssh.com") || !in_list(f[6], l[6], "none") ||
        !in_list(f[7], l[7], "none")) {
        fail(c, "the server does not offer %s",
             !kex ? "curve25519 key exchange"
             : !in_list(f[1], l[1], "ssh-ed25519") ? "an Ed25519 host key"
             : !in_list(f[2], l[2], "chacha20-poly1305@openssh.com") ? "the ChaCha20-Poly1305 cipher"
                                                                     : "uncompressed transfer");
        return;
    }
    if (!c->first_kex_done)
        c->strict = in_list(f[0], l[0], "kex-strict-s-v00@openssh.com");
    /* a guessed packet follows: dropped unless the guess (its first kex method) was right */
    size_t fl = 0;
    while (fl < l[0] && f[0][fl] != ',')
        fl++;
    c->skip_guess = follows && !(fl == strlen(kex) && !memcmp(f[0], kex, fl));
    /* the exchange hash so far: V_C, V_S, I_C, I_S */
    sha256_init(&c->h);
    h_str(&c->h, VERSION, strlen(VERSION));
    h_str(&c->h, c->v_s, strlen(c->v_s));
    h_str(&c->h, c->i_c, c->i_c_len);
    h_str(&c->h, pay, n);
    /* our half of the Diffie-Hellman */
    sys_random(c->x_priv, 32);
    crypto_x25519_public_key(c->q_c, c->x_priv);
    p_begin(c, MSG_KEX_ECDH_INIT);
    p_str(c, c->q_c, 32);
    p_send(c);
}

static void derive(ssh_t *c, char letter, uint8_t out[64])
{
    sha256_t h;
    sha256_init(&h);
    sha256_update(&h, c->k_mp, c->k_mp_len);
    sha256_update(&h, c->hash, 32);
    sha256_update(&h, &letter, 1);
    sha256_update(&h, c->session_id, 32);
    sha256_final(&h, out);
    sha256_init(&h);
    sha256_update(&h, c->k_mp, c->k_mp_len);
    sha256_update(&h, c->hash, 32);
    sha256_update(&h, out, 32);
    sha256_final(&h, out + 32);
}

static void finish_kex(ssh_t *c)
{
    derive(c, 'C', c->new_cs);
    derive(c, 'D', c->new_sc);
    crypto_wipe(c->k_mp, sizeof c->k_mp);
    p_begin(c, MSG_NEWKEYS);
    p_send(c);
    memcpy(c->k_cs, c->new_cs, 64);
    crypto_wipe(c->new_cs, 64);
    c->enc_out = true;
    if (c->strict)
        c->seq_out = 0;
    c->sent_newkeys = true;
}

/* a host key line: "host port SHA256:..." */
static int known_host(const char *host, int port, const char *fp)
{
    vfile_t *f = vf_open(SSH_KNOWN_HOSTS, "r");
    if (!f)
        return 0;
    char line[200], want[100];
    snprintf(want, sizeof want, "%s %d ", host, port);
    int r = 0;
    while (vf_gets(f, line, sizeof line) >= 0)
        if (str_starts(line, want)) {
            r = !strcmp(line + strlen(want), fp) ? 1 : -1;
            break;
        }
    vf_close(f);
    return r;
}

void ssh_forget_host(const char *host, int port)
{
    vfile_t *in = vf_open(SSH_KNOWN_HOSTS, "r");
    if (!in)
        return;
    vfile_t *out = vfs_create(SSH_KNOWN_HOSTS);
    if (!out) {
        vf_close(in);
        return;
    }
    char want[100], line[200];
    snprintf(want, sizeof want, "%s %d ", host, port);
    bool ok = true;
    while (ok && vf_gets(in, line, sizeof line) >= 0)
        if (line[0] && !str_starts(line, want))
            ok = vf_printf(out, "%s\n", line) >= 0;
    vf_close(in);
    vfs_commit(out, SSH_KNOWN_HOSTS, ok);
}

static void remember_host(ssh_t *c)
{
    ssh_forget_host(c->host, c->port);
    vfile_t *f = vf_open(SSH_KNOWN_HOSTS, "a");
    if (f) {
        vf_printf(f, "%s %d %s\n", c->host, c->port, c->host_fp);
        vf_close(f);
    }
}

static void on_ecdh_reply(ssh_t *c, const uint8_t *pay, size_t n)
{
    rd_t r = {pay + 1, n - 1, false};
    size_t ksl, qsl, sigl;
    const uint8_t *ks = g_str(&r, &ksl), *qs = g_str(&r, &qsl), *sig = g_str(&r, &sigl);
    if (r.bad || qsl != 32) {
        fail(c, "the server sent a broken key exchange reply");
        return;
    }
    /* K_S: string "ssh-ed25519", string key[32] */
    rd_t k = {ks, ksl, false};
    size_t tl, pkl;
    const uint8_t *t = g_str(&k, &tl), *pk = g_str(&k, &pkl);
    rd_t s = {sig, sigl, false};
    size_t stl, sl;
    const uint8_t *st = g_str(&s, &stl), *sg = g_str(&s, &sl);
    if (k.bad || s.bad || tl != 11 || memcmp(t, "ssh-ed25519", 11) || pkl != 32 || stl != 11 ||
        memcmp(st, "ssh-ed25519", 11) || sl != 64) {
        fail(c, "the server's host key is not an Ed25519 key");
        return;
    }
    uint8_t shared[32];
    crypto_x25519(shared, c->x_priv, qs);
    crypto_wipe(c->x_priv, 32);
    uint8_t zero[32] = {0};
    if (crypto_verify32(shared, zero) == 0) {
        fail(c, "the key exchange failed (a bad server key)");
        return;
    }
    /* K as an mpint: the 32 bytes big-endian, leading zeros dropped, a zero byte if the top bit is set */
    size_t lead = 0;
    while (lead < 31 && !shared[lead])
        lead++;
    size_t kl = 32 - lead + (shared[lead] & 0x80 ? 1 : 0);
    c->k_mp[0] = (uint8_t)(kl >> 24);
    c->k_mp[1] = (uint8_t)(kl >> 16);
    c->k_mp[2] = (uint8_t)(kl >> 8);
    c->k_mp[3] = (uint8_t)kl;
    size_t o = 4;
    if (shared[lead] & 0x80)
        c->k_mp[o++] = 0;
    memcpy(c->k_mp + o, shared + lead, 32 - lead);
    c->k_mp_len = o + 32 - lead;
    crypto_wipe(shared, 32);
    h_str(&c->h, ks, ksl);
    h_str(&c->h, c->q_c, 32);
    h_str(&c->h, qs, 32);
    sha256_update(&c->h, c->k_mp, c->k_mp_len);
    sha256_final(&c->h, c->hash);
    if (crypto_ed25519_check(sg, pk, c->hash, 32) != 0) {
        fail(c, "the server's signature is wrong: someone may be in the middle");
        return;
    }
    if (!c->have_sid) {
        memcpy(c->session_id, c->hash, 32);
        c->have_sid = true;
    }
    /* the fingerprint, as OpenSSH prints it */
    uint8_t d[32];
    sha256(ks, ksl, d);
    char b64[64];
    base64_encode(d, 32, b64, sizeof b64);
    char *eq = strchr(b64, '=');
    if (eq)
        *eq = 0;
    snprintf(c->host_fp, sizeof c->host_fp, "SHA256:%s", b64);
    if (!c->first_kex_done) {
        int k2 = known_host(c->host, c->port, c->host_fp);
        if (k2 != 1) {
            c->host_changed = k2 < 0;
            c->pending_hk = true;
            c->state = SSH_ASK_HOSTKEY;
            return;                         /* ssh_hostkey_decision() finishes */
        }
    } else if (known_host(c->host, c->port, c->host_fp) < 0) {
        fail(c, "the server's key changed during the session");
        return;
    }
    finish_kex(c);
}

void ssh_hostkey_decision(ssh_t *c, bool trust)
{
    if (c->state != SSH_ASK_HOSTKEY)
        return;
    c->pending_hk = false;
    if (!trust) {
        fail(c, "Not connected: the host key was not accepted");
        return;
    }
    remember_host(c);
    c->state = SSH_CONNECTING;
    finish_kex(c);
    flush(c);
}

/* ---------- sign-in ---------- */

static bool method_ok(ssh_t *c, const char *m)
{
    return !c->methods[0] || in_list((const uint8_t *)c->methods, strlen(c->methods), m);
}

static void auth_head(ssh_t *c, const char *method)
{
    p_begin(c, MSG_USERAUTH_REQUEST);
    p_cstr(c, c->user);
    p_cstr(c, "ssh-connection");
    p_cstr(c, method);
}

static void send_pubkey(ssh_t *c)
{
    uint8_t blob[51];                       /* string "ssh-ed25519", string pub[32] */
    memcpy(blob, "\0\0\0\x0bssh-ed25519\0\0\0\x20", 19);
    memcpy(blob + 19, c->key + 32, 32);
    /* what is signed: session id, then the request itself */
    p_begin(c, 0);
    c->pbl = 0;
    p_str(c, c->session_id, 32);
    p_u8(c, MSG_USERAUTH_REQUEST);
    p_cstr(c, c->user);
    p_cstr(c, "ssh-connection");
    p_cstr(c, "publickey");
    p_u8(c, 1);
    p_cstr(c, "ssh-ed25519");
    p_str(c, blob, sizeof blob);
    uint8_t sig[64];
    crypto_ed25519_sign(sig, c->key, c->pb, c->pbl);
    uint8_t sblob[83];
    memcpy(sblob, "\0\0\0\x0bssh-ed25519\0\0\0\x40", 19);
    memcpy(sblob + 19, sig, 64);
    auth_head(c, "publickey");
    p_u8(c, 1);
    p_cstr(c, "ssh-ed25519");
    p_str(c, blob, sizeof blob);
    p_str(c, sblob, sizeof sblob);
    p_send(c);
    c->pk_tried = true;
    c->ast = A_PUBKEY;
}

static void ask(ssh_t *c, int ast, const char *prompt, bool echo, bool password)
{
    c->ast = ast;
    str_copy(c->prompt, prompt, sizeof c->prompt);
    c->prompt_echo = echo;
    c->prompt_password = password;
    c->state = SSH_ASK;
}

static void next_method(ssh_t *c)
{
    if (c->have_key && !c->pk_tried && method_ok(c, "publickey")) {
        send_pubkey(c);
        return;
    }
    if (method_ok(c, "password") && c->pw_tries < 3) {
        char p[160];
        snprintf(p, sizeof p, "%sPassword for %s@%s", c->pw_tries ? "Wrong password. " : "", c->user, c->host);
        ask(c, A_ASK_PASSWORD, p, false, true);
        return;
    }
    if (method_ok(c, "keyboard-interactive") && c->kbd_tries < 3) {
        c->kbd_tries++;
        auth_head(c, "keyboard-interactive");
        p_cstr(c, "");
        p_cstr(c, "");
        p_send(c);
        c->ast = A_KBD;
        return;
    }
    if (c->pk_tried && !method_ok(c, "password") && !method_ok(c, "keyboard-interactive"))
        fail(c, "The server did not accept this device's key. Add it to ~/.ssh/authorized_keys there (F8 shows it).");
    else if (!c->have_key && method_ok(c, "publickey") && !method_ok(c, "password") &&
             !method_ok(c, "keyboard-interactive"))
        fail(c, "The server only takes keys: F8 makes and shows this device's key for ~/.ssh/authorized_keys.");
    else
        fail(c, "The server refused the sign-in");
}

/* the next keyboard-interactive prompt, or the response when all are answered */
static void kbd_next(ssh_t *c)
{
    rd_t r = {c->kbd_req + c->kbd_pos, c->kbd_req_len - c->kbd_pos, false};
    if (c->kbd_left > 0) {
        char p[200];
        g_cstr(&r, p, sizeof p);
        bool echo = g_u8(&r);
        c->kbd_pos = c->kbd_req_len - r.n;
        c->kbd_left--;
        bool pw = str_istr(p, "password") != NULL;
        ask(c, A_ASK_KBD, p[0] ? p : "Answer", echo, pw);
        return;
    }
    p_begin(c, MSG_USERAUTH_INFO_RESPONSE);
    p_u32(c, (uint32_t)c->kbd_total);
    p_bytes(c, c->answers, c->answers_len);
    p_send(c);
    crypto_wipe(c->answers, sizeof c->answers);
    crypto_wipe(c->pb, sizeof c->pb);
    c->answers_len = 0;
    c->ast = A_KBD;
    c->state = SSH_SIGNING_IN;
}

void ssh_answer(ssh_t *c, const char *text)
{
    if (c->state != SSH_ASK)
        return;
    if (!text) {
        fail(c, "Sign-in cancelled");
        return;
    }
    c->state = SSH_SIGNING_IN;
    if (c->ast == A_ASK_PASSWORD) {
        c->pw_tries++;
        auth_head(c, "password");
        p_u8(c, 0);
        p_cstr(c, text);
        p_send(c);
        crypto_wipe(c->pb, sizeof c->pb);
        c->ast = A_PASSWORD;
    } else if (c->ast == A_ASK_KBD) {
        size_t l = strlen(text);
        if (c->answers_len + 4 + l > sizeof c->answers) {
            fail(c, "That answer is too long");
            return;
        }
        uint8_t b[4] = {(uint8_t)(l >> 24), (uint8_t)(l >> 16), (uint8_t)(l >> 8), (uint8_t)l};
        memcpy(c->answers + c->answers_len, b, 4);
        memcpy(c->answers + c->answers_len + 4, text, l);
        c->answers_len += 4 + l;
        kbd_next(c);
    }
    flush(c);
}

static void open_channel(ssh_t *c)
{
    p_begin(c, MSG_CHANNEL_OPEN);
    p_cstr(c, "session");
    p_u32(c, 0);
    p_u32(c, LWIN);
    p_u32(c, LMAX);
    p_send(c);
    c->tst = T_SESSION;
}

/* ---------- the session ---------- */

static void deliver(ssh_t *c, const uint8_t *d, size_t n)
{
    if (c->on_data && n)
        c->on_data(c->ctx, (const char *)d, n);
}

/* the banner and other text from the server, with bare LF turned into CR LF for the terminal */
static void deliver_text(ssh_t *c, const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (d[i] == '\n' && (i == 0 || d[i - 1] != '\r'))
            deliver(c, (const uint8_t *)"\r", 1);
        deliver(c, d + i, 1);
    }
}

static void on_channel(ssh_t *c, uint8_t type, rd_t *r)
{
    uint32_t ch = g_u32(r);
    (void)ch;                               /* we only ever open channel 0 */
    switch (type) {
    case MSG_CHANNEL_OPEN_CONFIRMATION:
        c->rch = g_u32(r);
        c->rwin = g_u32(r);
        c->rmax = g_u32(r);
        c->chan_open = true;
        p_begin(c, MSG_CHANNEL_REQUEST);
        p_u32(c, c->rch);
        p_cstr(c, "pty-req");
        p_u8(c, 1);
        p_cstr(c, "xterm");
        p_u32(c, (uint32_t)c->cols);
        p_u32(c, (uint32_t)c->rows);
        p_u32(c, 0);
        p_u32(c, 0);
        p_str(c, "\0", 1);                  /* no terminal modes */
        p_send(c);
        p_begin(c, MSG_CHANNEL_REQUEST);
        p_u32(c, c->rch);
        p_cstr(c, "shell");
        p_u8(c, 1);
        p_send(c);
        c->replies = 2;
        break;
    case MSG_CHANNEL_OPEN_FAILURE: {
        g_u32(r);
        char why[100];
        g_cstr(r, why, sizeof why);
        fail(c, "The server refused a session: %s", why);
        break;
    }
    case MSG_CHANNEL_SUCCESS:
    case MSG_CHANNEL_FAILURE:
        if (c->replies == 1 && type == MSG_CHANNEL_FAILURE) {
            fail(c, "The server refused to start a shell");
            return;
        }
        if (c->replies > 0 && --c->replies == 0)
            c->state = SSH_OPEN;
        break;
    case MSG_CHANNEL_WINDOW_ADJUST:
        c->rwin += g_u32(r);
        break;
    case MSG_CHANNEL_DATA:
    case MSG_CHANNEL_EXTENDED_DATA: {
        if (type == MSG_CHANNEL_EXTENDED_DATA)
            g_u32(r);
        size_t n;
        const uint8_t *d = g_str(r, &n);
        if (r->bad)
            break;
        deliver(c, d, n);
        c->lwin_used += (uint32_t)n;
        if (c->lwin_used >= LWIN / 2) {
            p_begin(c, MSG_CHANNEL_WINDOW_ADJUST);
            p_u32(c, c->rch);
            p_u32(c, c->lwin_used);
            if (p_send(c))
                c->lwin_used = 0;
        }
        break;
    }
    case MSG_CHANNEL_EOF:
        break;
    case MSG_CHANNEL_CLOSE:
        if (!c->chan_closed) {
            p_begin(c, MSG_CHANNEL_CLOSE);
            p_u32(c, c->rch);
            p_send(c);
            c->chan_closed = true;
        }
        flush(c);
        c->state = SSH_CLOSED;
        c->tst = T_DONE;
        stream_close(c->s);
        break;
    case MSG_CHANNEL_REQUEST: {
        char what[64];
        g_cstr(r, what, sizeof what);
        bool reply = g_u8(r);
        if (!strcmp(what, "exit-status"))
            c->exit_status = (int)g_u32(r);
        if (reply) {
            p_begin(c, MSG_CHANNEL_FAILURE);
            p_u32(c, c->rch);
            p_send(c);
        }
        break;
    }
    }
}

/* ---------- dispatch ---------- */

static void on_packet(ssh_t *c, const uint8_t *pay, size_t n)
{
    if (!n) {
        fail(c, "the server sent an empty message");
        return;
    }
    uint8_t type = pay[0];
    rd_t r = {pay + 1, n - 1, false};
    if (c->skip_guess && type >= 30 && type <= 49) {
        c->skip_guess = false;
        return;
    }
    /* strict-kex: nothing but the key exchange before the first NEWKEYS */
    if (c->strict && !c->first_kex_done && type != MSG_KEXINIT && type != MSG_KEX_ECDH_REPLY && type != MSG_NEWKEYS &&
        type != MSG_DISCONNECT) {
        fail(c, "the server broke the key exchange (message %u)", type);
        return;
    }
    if (!c->first_kex_done && !c->kexing && type != MSG_KEXINIT && c->strict) {
        fail(c, "the server did not start with a key exchange");
        return;
    }
    switch (type) {
    case MSG_DISCONNECT: {
        g_u32(&r);
        char why[120];
        g_cstr(&r, why, sizeof why);
        fail(c, "The server disconnected: %s", why[0] ? why : "no reason given");
        return;
    }
    case MSG_IGNORE:
    case MSG_DEBUG:
    case MSG_UNIMPLEMENTED:
    case MSG_EXT_INFO:
        return;
    case MSG_KEXINIT:
        on_kexinit(c, pay, n);
        return;
    case MSG_KEX_ECDH_REPLY:
        if (!c->kexing) {
            fail(c, "an unexpected key exchange reply");
            return;
        }
        on_ecdh_reply(c, pay, n);
        return;
    case MSG_NEWKEYS:
        if (!c->sent_newkeys) {
            fail(c, "the server switched keys too early");
            return;
        }
        memcpy(c->k_sc, c->new_sc, 64);
        crypto_wipe(c->new_sc, 64);
        c->enc_in = true;
        c->got_newkeys = true;
        c->kexing = false;
        if (!c->first_kex_done) {
            c->first_kex_done = true;
            c->tst = T_AUTH;
            c->state = SSH_SIGNING_IN;
            p_begin(c, MSG_SERVICE_REQUEST);
            p_cstr(c, "ssh-userauth");
            p_send(c);
            c->ast = A_SERVICE;
        }
        return;
    case MSG_GLOBAL_REQUEST: {
        char what[64];
        g_cstr(&r, what, sizeof what);
        if (g_u8(&r)) {
            p_begin(c, MSG_REQUEST_FAILURE);
            p_send(c);
        }
        return;
    }
    }
    if (c->tst == T_AUTH) {
        switch (type) {
        case MSG_SERVICE_ACCEPT:
            if (c->have_key)
                send_pubkey(c);
            else {
                auth_head(c, "none");        /* to learn which methods the server takes */
                p_send(c);
                c->ast = A_NONE;
            }
            return;
        case MSG_USERAUTH_BANNER: {
            size_t bl;
            const uint8_t *b = g_str(&r, &bl);
            deliver_text(c, b, bl);
            return;
        }
        case MSG_USERAUTH_FAILURE:
            g_cstr(&r, c->methods, sizeof c->methods);
            next_method(c);
            return;
        case MSG_USERAUTH_SUCCESS:
            c->ast = A_OK;
            open_channel(c);
            return;
        case MSG_USERAUTH_60:
            if (c->ast == A_KBD) {           /* INFO_REQUEST: name, instruction, language, prompts */
                char name[100], inst[300];
                g_cstr(&r, name, sizeof name);
                g_cstr(&r, inst, sizeof inst);
                size_t ll;
                g_str(&r, &ll);
                uint32_t np = g_u32(&r);
                if (r.bad || np > 10 || r.n > sizeof c->kbd_req) {
                    fail(c, "the server's sign-in questions could not be read");
                    return;
                }
                if (inst[0]) {
                    deliver_text(c, (const uint8_t *)inst, strlen(inst));
                    deliver_text(c, (const uint8_t *)"\n", 1);
                }
                memcpy(c->kbd_req, r.p, r.n);
                c->kbd_req_len = r.n;
                c->kbd_pos = 0;
                c->kbd_left = c->kbd_total = (int)np;
                c->answers_len = 0;
                kbd_next(c);
            } else if (c->ast == A_PASSWORD)
                fail(c, "The password has expired: change it from another computer");
            return;
        }
    } else if (c->tst == T_SESSION && type >= MSG_CHANNEL_OPEN_CONFIRMATION && type <= MSG_CHANNEL_FAILURE) {
        on_channel(c, type, &r);
        return;
    }
    /* anything else: unimplemented, with its sequence number */
    p_begin(c, MSG_UNIMPLEMENTED);
    p_u32(c, c->seq_in - 1);
    p_send(c);
}

/* the next whole packet from the stream; false if not here yet */
static bool read_packet(ssh_t *c)
{
    size_t head = 4;
    if (!c->rneed)
        c->rneed = head;
    while (c->rlen < c->rneed) {
        int r = stream_read(c->s, c->rbuf + c->rlen, c->rneed - c->rlen);
        if (r <= 0)
            return false;
        c->rlen += (size_t)r;
        if (c->rlen == head && c->rneed == head) {
            uint8_t lb[4];
            memcpy(lb, c->rbuf, 4);
            if (c->enc_in) {
                uint8_t nonce[8];
                be64(nonce, c->seq_in);
                crypto_chacha20_djb(lb, lb, 4, c->k_sc + 32, nonce, 0);
            }
            uint32_t len = rd32(lb);
            if (len < 5 || len > SSH_RX_MAX - 4 - 16 || (c->enc_in && len % 8)) {
                fail(c, "the connection is corrupt (packet length %lu)", (unsigned long)len);
                return false;
            }
            c->rneed = 4 + len + (c->enc_in ? 16 : 0);
        }
    }
    size_t len = c->rneed - 4 - (c->enc_in ? 16 : 0);
    if (c->enc_in) {
        uint8_t nonce[8], zero[32] = {0}, pk[32], tag[16];
        be64(nonce, c->seq_in);
        crypto_chacha20_djb(pk, zero, 32, c->k_sc, nonce, 0);
        crypto_poly1305(tag, c->rbuf, 4 + len, pk);
        crypto_wipe(pk, sizeof pk);
        if (crypto_verify16(tag, c->rbuf + 4 + len) != 0) {
            fail(c, "the connection was tampered with (a bad message code)");
            return false;
        }
        crypto_chacha20_djb(c->rbuf + 4, c->rbuf + 4, len, c->k_sc, nonce, 1);
    }
    c->seq_in++;
    uint8_t pad = c->rbuf[4];
    c->rlen = c->rneed = 0;
    if ((size_t)pad + 1 > len || pad < 4) {
        fail(c, "the connection is corrupt (padding)");
        return false;
    }
    uint8_t type = c->rbuf[5];
    on_packet(c, c->rbuf + 5, len - 1 - pad);
    if (type == MSG_NEWKEYS && c->strict && c->state != SSH_FAILED)
        c->seq_in = 0;                      /* strict-kex: counting starts again after NEWKEYS */
    return c->state != SSH_FAILED;
}

/* ---------- the public side ---------- */

void ssh_start(ssh_t *c, stream_t *s, const char *host, int port, const char *user, int cols, int rows)
{
    void (*cb)(void *, const char *, size_t) = c->on_data;
    void *ctx = c->ctx;
    memset(c, 0, sizeof *c);
    c->on_data = cb;
    c->ctx = ctx;
    c->s = s;
    str_copy(c->host, host, sizeof c->host);
    str_copy(c->user, user, sizeof c->user);
    c->port = port;
    c->cols = cols;
    c->rows = rows;
    c->exit_status = -1;
    c->have_key = ssh_client_key(c->key, false);
    c->state = SSH_CONNECTING;
    c->tst = T_CONNECT;
    if (!stream_connect(s, host, port, TLS_NONE))
        fail(c, "%s", stream_error(s));
}

void ssh_poll(ssh_t *c)
{
    if (c->state == SSH_OFF || c->tst == T_DONE)
        return;
    stream_poll(c->s);
    stream_state_t st = stream_state(c->s);
    if (st == STREAM_ERROR) {
        fail(c, "%s", stream_error(c->s));
        return;
    }
    if (st == STREAM_CLOSED) {
        if (c->tst == T_SESSION && c->chan_open)
            c->state = SSH_CLOSED, c->tst = T_DONE;
        else
            fail(c, "The server closed the connection");
        stream_close(c->s);
        return;
    }
    if (st != STREAM_OPEN)
        return;
    if (c->tst == T_CONNECT) {
        stream_write(c->s, VERSION "\r\n", strlen(VERSION) + 2);
        c->tst = T_VERSION;
    }
    if (c->tst == T_VERSION) {
        char line[256];
        while (stream_gets(c->s, line, sizeof line) >= 0) {
            if (str_starts(line, "SSH-")) {
                if (!str_starts(line, "SSH-2.0-") && !str_starts(line, "SSH-1.99-")) {
                    fail(c, "The server only speaks the old SSH-1");
                    return;
                }
                str_copy(c->v_s, line, sizeof c->v_s);
                c->tst = T_KEX;
                send_kexinit(c);
                break;
            }
        }
    }
    if (c->state != SSH_ASK_HOSTKEY && c->tst >= T_KEX) {
        for (int k = 0; k < 16 && c->tst != T_DONE; k++) {
            if (!read_packet(c))
                break;
            if (c->state == SSH_ASK_HOSTKEY)
                break;
        }
    }
    flush(c);
}

int ssh_send(ssh_t *c, const void *data, size_t n)
{
    if (c->state != SSH_OPEN || c->kexing || !c->chan_open || c->chan_closed)
        return 0;
    size_t k = MIN(n, MIN((size_t)c->rwin, MIN((size_t)c->rmax, 2048)));
    if (!k)
        return 0;
    p_begin(c, MSG_CHANNEL_DATA);
    p_u32(c, c->rch);
    p_str(c, data, k);
    if (!p_send(c))
        return 0;
    c->rwin -= (uint32_t)k;
    flush(c);
    return (int)k;
}

void ssh_close(ssh_t *c)
{
    if (c->tst != T_DONE && c->state != SSH_OFF) {
        if (c->chan_open && !c->chan_closed && !c->kexing) {
            p_begin(c, MSG_CHANNEL_CLOSE);
            p_u32(c, c->rch);
            p_send(c);
        }
        p_begin(c, MSG_DISCONNECT);
        p_u32(c, 11);                       /* by application */
        p_cstr(c, "bye");
        p_cstr(c, "");
        p_send(c);
        flush(c);
    }
    stream_close(c->s);
    crypto_wipe(c->key, sizeof c->key);
    crypto_wipe(c->k_cs, sizeof c->k_cs);
    crypto_wipe(c->k_sc, sizeof c->k_sc);
    c->state = SSH_OFF;
    c->tst = T_DONE;
}

void ssh_pub_line(const uint8_t pub[32], char *out, size_t n)
{
    uint8_t blob[51];
    memcpy(blob, "\0\0\0\x0bssh-ed25519\0\0\0\x20", 19);
    memcpy(blob + 19, pub, 32);
    char b64[80];
    base64_encode(blob, sizeof blob, b64, sizeof b64);
    snprintf(out, n, "ssh-ed25519 %s pico-comp", b64);
}

bool ssh_client_key(uint8_t key[64], bool create)
{
    if (vfs_read_all(SSH_KEY_FILE, key, 64) == 64)
        return true;
    if (!create)
        return false;
    uint8_t seed[32], pub[32];
    sys_random(seed, sizeof seed);
    crypto_ed25519_key_pair(key, pub, seed);       /* wipes the seed */
    vfs_mkdirs("/emmc/.ssh");
    if (vfs_write_all(SSH_KEY_FILE, key, 64) != 0)
        return false;
    char line[140];
    ssh_pub_line(pub, line, sizeof line);
    str_cat(line, "\n", sizeof line);
    vfs_mkdirs("/emmc/remote");
    vfs_write_all(SSH_PUB_FILE, line, strlen(line));
    return true;
}
