/* Matrix end-to-end encryption, as Element and the other clients do it (Olm for keys between devices,
 * Megolm for rooms, cross-signing, secret storage and key backup); see matrix_int.h and olm.h.
 *
 * The device's keys and sessions are files under /emmc/.matrix (hidden from Sync and the file
 * dialogs):
 *   account        this device's identity keys, fallback key, verification and key backup state
 *   otk            one-time keys that are on the server and not used yet
 *   olm/<peer>_N   Olm sessions with another device (by its Curve25519 key): _0 newest, _1 before it
 *   in/<id>        Megolm sessions to read a room (by room and session ID), with the message indices
 *                  already seen (so the server cannot replay a message as a new one)
 *   out/<room>     our Megolm session for writing in a room; out/<room>.to the devices that have it
 *   dev/<user>     a user's devices as last queried, with their checked signatures and the user's
 *                  pinned master key
 *   pending        events that could not be decrypted yet: shown once their key arrives
 *   upload         sessions to add to the key backup
 *
 * Sending in an encrypted room first makes sure every device that should read it has the room's
 * session: the room's members, their devices (signatures checked: a device must be signed by its
 * owner's self-signing key, unless the owner has no cross-signing at all), one-time keys claimed for
 * devices without an Olm session, then the session key sent to each device. The session is replaced
 * after 100 messages, a week, or when a device that had it should no longer have it.
 *
 * Response handlers only record what they read; signature checks and new Olm sessions (the slow
 * X25519 / Ed25519 work) happen in e2e_step(), one piece per call, so the keyboard stays responsive. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/olm.h"
#include "comp/sha256.h"
#include "comp/sys.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "matrix_int.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"

#define DIR "/emmc/.matrix"
#define ACCOUNT DIR "/account"
#define OTKS DIR "/otk"
#define PENDING DIR "/pending"
#define UPLOADS DIR "/upload"
#define MEMBERS DIR "/members"
#define SHARE DIR "/share"
#define QUERY DIR "/query"
#define CLAIMED DIR "/claimed"

#define ALG_OLM "m.olm.v1.curve25519-aes-sha2"
#define ALG_MEGOLM "m.megolm.v1.aes-sha2"
#define ALG_BACKUP "m.megolm_backup.v1.curve25519-aes-sha2"
#define ALG_SSSS "m.secret_storage.v1.aes-hmac-sha2"

#define OTK_KEEP 20                    /* one-time keys kept on the server */
#define OTK_BATCH 5
#define OTK_FILE_MAX 50
#define ROTATE_MSGS 100
#define ROTATE_SECS (7L * 24 * 3600)
#define MAX_MEMBERS 100
#define MAX_TARGETS 100                /* devices a room's key goes to */
#define QUERY_USERS 6
#define CLAIM_BATCH 8
#define PENDING_MAX (48 * 1024)
#define UPLOADS_MAX 4000
#define BIN_MAX 3072
#define ABUF_SIZE 4352
#define CANON_BUF 2048                 /* a key object being collected: its entries (abuf's lower part) */
#define CANON_LEVELS 8                 /* the deepest nesting in a key object */
#define PLAIN_MAX 1500
#define RETRY_MS 30000
#define PREPARE_MS 120000              /* the longest a message waits for its room key to be shared */
#define DEV_ID_MAX 48

static const char *const STR_NOKEY = "[can't read this yet: waiting for its key]";
static const char *const STR_UNVERIFIED = "[sender not verified: key from backup]";

/* ---------- small helpers ---------- */

static uint32_t fnv(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static uint32_t fnv2(const char *a, const char *b)
{
    uint32_t h = fnv(a);
    h = (h ^ '\n') * 16777619u;
    for (; *b; b++)
        h = (h ^ (uint8_t)*b) * 16777619u;
    return h;
}

/* DIR/sub/<first 12 bytes of SHA-256(a "\n" b), in hex><suffix> */
static void path_of(char *out, size_t n, const char *sub, const void *a, size_t alen, const char *b, const char *suffix)
{
    sha256_t s;
    uint8_t h[32];
    sha256_init(&s);
    sha256_update(&s, a, alen);
    if (b) {
        sha256_update(&s, "\n", 1);
        sha256_update(&s, b, strlen(b));
    }
    sha256_final(&s, h);
    char hex[25];
    for (int i = 0; i < 12; i++)
        snprintf(hex + 2 * i, 3, "%02x", h[i]);
    snprintf(out, n, DIR "/%s/%s%s", sub, hex, suffix ? suffix : "");
}

static bool unb64(const char *s, uint8_t *out, size_t want)
{
    return *s && base64_decode(s, strlen(s), out, want) == (long)want;
}

static void wipe(void *p, size_t n) { crypto_wipe(p, n); }

static bool exists(const char *path)
{
    vfs_entry_t e;
    return vfs_stat(path, &e) == 0;
}

static long file_size(const char *path)
{
    vfs_entry_t e;
    return vfs_stat(path, &e) == 0 ? (long)e.size : -1;
}

/* the buffer for the action side: canonical JSON while an answer is read, request bodies, pending
 * events being retried. Never used across a sync event (that has bin). */
static _Alignas(8) uint8_t abuf[ABUF_SIZE];
/* the /sync side: the ciphertext of the event being read, decrypted in place */
static _Alignas(8) uint8_t bin[BIN_MAX];
static size_t bin_len;
static bool bin_cut;

/* appending to a fixed buffer */
typedef struct {
    char *p;
    size_t cap, len;
    bool over;
} out_t;

static void o_init(out_t *o, void *p, size_t cap)
{
    o->p = p;
    o->cap = cap;
    o->len = 0;
    o->over = cap == 0;
    if (cap)
        o->p[0] = 0;
}

static void o_add(out_t *o, const char *s, size_t n)
{
    if (o->over || o->len + n + 1 > o->cap) {
        o->over = true;
        return;
    }
    memcpy(o->p + o->len, s, n);
    o->len += n;
    o->p[o->len] = 0;
}

static void o_str(out_t *o, const char *s) { o_add(o, s, strlen(s)); }

static void o_fmt(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void o_fmt(out_t *o, const char *fmt, ...)
{
    if (o->over)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(o->p + o->len, o->cap - o->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= o->cap - o->len) {
        o->over = true;
        o->p[o->len] = 0;
    } else
        o->len += (size_t)n;
}

static void o_quote(out_t *o, const char *s)
{
    if (o->over)
        return;
    if (!json_quote(s, o->p + o->len, o->cap - o->len)) {
        o->over = true;
        o->p[o->len] = 0;
        return;
    }
    o->len += strlen(o->p + o->len);
}

static void o_b64(out_t *o, const void *data, size_t n)
{
    if (o->over)
        return;
    size_t l = b64u_encode(data, n, o->p + o->len, o->cap - o->len);
    if (!l && n)
        o->over = true;
    else
        o->len += l;
}

/* ---------- canonical JSON (for signatures): an object collected as it is parsed ---------- */

/* Entries: [u16 path length][path][u8 type][u16 value length][value]. The path joins the keys from
 * the object down with \x1f; array items are \x1e and three digits. Types: s n t f z (null) for
 * values, O and A for containers (so empty ones are kept). */
#define SEP '\x1f'
#define IDX '\x1e'

typedef struct {
    uint8_t *buf;
    size_t cap, len;
    int base;                      /* the object's depth: its members are at depth base */
    bool bad;
} canon_t;

static void c_begin(canon_t *c, uint8_t *buf, size_t cap, int base)
{
    c->buf = buf;
    c->cap = cap;
    c->len = 0;
    c->base = base;
    c->bad = false;
}

/* the path of frames base-1 .. upto-1 */
static size_t c_path(const json_t *j, int base, int upto, char *out, size_t cap)
{
    size_t o = 0;
    for (int i = base - 1; i < upto; i++) {
        char seg[JSON_KEY_MAX + 2];
        if (i >= JSON_DEPTH)
            return (size_t)-1;
        if (j->frame[i].array)
            snprintf(seg, sizeof seg, "%c%03d", IDX, j->frame[i].index % 1000);
        else {
            if (strchr(j->frame[i].key, SEP) || strchr(j->frame[i].key, IDX))
                return (size_t)-1;
            str_copy(seg, j->frame[i].key, sizeof seg);
        }
        size_t l = strlen(seg);
        if (o + l + 2 > cap)
            return (size_t)-1;
        if (i > base - 1)
            out[o++] = SEP;
        memcpy(out + o, seg, l);
        o += l;
    }
    out[o] = 0;
    return o;
}

static void c_add(canon_t *c, const char *path, size_t pl, char type, const char *v, size_t vl)
{
    if (c->bad || pl == (size_t)-1 || pl > 0xFFFF || vl > 0xFFFF || c->len + 5 + pl + vl > c->cap) {
        c->bad = true;
        return;
    }
    uint8_t *p = c->buf + c->len;
    p[0] = (uint8_t)pl;
    p[1] = (uint8_t)(pl >> 8);
    memcpy(p + 2, path, pl);
    p[2 + pl] = (uint8_t)type;
    p[3 + pl] = (uint8_t)vl;
    p[4 + pl] = (uint8_t)(vl >> 8);
    memcpy(p + 5 + pl, v, vl);
    c->len += 5 + pl + vl;
}

static void c_value(canon_t *c, const json_t *j, json_type_t t, const char *v, size_t n)
{
    char path[400];
    if (j->depth - c->base > CANON_LEVELS)
        c->bad = true;                 /* deeper than any key object: not one */
    static const char types[] = {[JSON_STRING] = 's', [JSON_NUMBER] = 'n', [JSON_TRUE] = 't', [JSON_FALSE] = 'f',
                                 [JSON_NULL] = 'z'};
    if (j->val_cut)
        c->bad = true;
    c_add(c, path, c_path(j, c->base, j->depth, path, sizeof path), types[t], v, n);
}

static void c_open(canon_t *c, const json_t *j, bool array)
{
    if (j->depth <= c->base)
        return;                    /* the object itself */
    char path[400];
    c_add(c, path, c_path(j, c->base, j->depth - 1, path, sizeof path), array ? 'A' : 'O', "", 0);
}

typedef struct {
    const char *path, *val;
    size_t pl, vl;
    char type;
} centry_t;

static bool c_entry(const canon_t *c, size_t *off, centry_t *e)
{
    if (*off >= c->len)
        return false;
    const uint8_t *p = c->buf + *off;
    e->pl = (size_t)(p[0] | p[1] << 8);
    e->path = (const char *)p + 2;
    e->type = (char)p[2 + e->pl];
    e->vl = (size_t)(p[3 + e->pl] | p[4 + e->pl] << 8);
    e->val = (const char *)p + 5 + e->pl;
    *off += 5 + e->pl + e->vl;
    return true;
}

/* the child segment of e under prefix (pl bytes), or false */
static bool c_child(const centry_t *e, const char *prefix, size_t pl, const char **seg, size_t *sl)
{
    size_t start;
    if (pl == 0)
        start = 0;
    else {
        if (e->pl <= pl || memcmp(e->path, prefix, pl) || e->path[pl] != SEP)
            return false;
        start = pl + 1;
    }
    if (start >= e->pl)
        return false;
    const char *s = e->path + start, *end = memchr(s, SEP, e->pl - start);
    *seg = s;
    *sl = end ? (size_t)(end - s) : e->pl - start;
    return true;
}

static int seg_cmp(const char *a, size_t al, const char *b, size_t bl)
{
    int r = memcmp(a, b, al < bl ? al : bl);
    return r ? r : (al > bl) - (al < bl);
}

/* recursive, one level per nesting of the object: the stack is bounded by CANON_LEVELS (its frames
 * keep only the path; scalars and keys go through static buffers, used before recursing) */

static bool c_emit(const canon_t *c, const char *prefix, size_t pl, bool root, out_t *o, int level)
{
    if (level > CANON_LEVELS)
        return false;
    centry_t e;
    char type = root ? 'O' : 0;
    for (size_t off = 0; !root && c_entry(c, &off, &e);)
        if (e.pl == pl && !memcmp(e.path, prefix, pl)) {
            type = e.type;
            break;
        }
    if (type && type != 'O' && type != 'A') {
        if (type == 's') {
            static char v[256];        /* keys and signatures are far shorter */
            if (e.vl >= sizeof v)
                return false;
            memcpy(v, e.val, e.vl);
            v[e.vl] = 0;
            o_quote(o, v);
        } else
            o_add(o, type == 'n' ? e.val : type == 't' ? "true" : type == 'f' ? "false" : "null",
                  type == 'n' ? e.vl : type == 't' ? 4 : type == 'f' ? 5 : 4);
        return !o->over;
    }
    const char *last = NULL;
    size_t lastl = 0;
    bool first = true, array = type == 'A';
    o_str(o, array ? "[" : "{");
    for (;;) {
        const char *best = NULL, *seg;
        size_t bestl = 0, sl;
        for (size_t off = 0; c_entry(c, &off, &e);) {
            if (!c_child(&e, prefix, pl, &seg, &sl))
                continue;
            if (root && (!seg_cmp(seg, sl, "signatures", 10) || !seg_cmp(seg, sl, "unsigned", 8)))
                continue;
            if (last && seg_cmp(seg, sl, last, lastl) <= 0)
                continue;
            if (!best || seg_cmp(seg, sl, best, bestl) < 0) {
                best = seg;
                bestl = sl;
            }
        }
        if (!best)
            break;
        if (!type)
            array = *best == IDX;
        if (first && !type)
            o->p[o->len - 1] = array ? '[' : '{';
        if (!first)
            o_str(o, ",");
        first = false;
        if (!array) {
            static char k[JSON_KEY_MAX + 1];
            if (bestl >= sizeof k)
                return false;
            memcpy(k, best, bestl);
            k[bestl] = 0;
            o_quote(o, k);
            o_str(o, ":");
        }
        char child[400];
        size_t cl = pl ? pl + 1 + bestl : bestl;
        if (cl >= sizeof child)
            return false;
        if (pl) {
            memcpy(child, prefix, pl);
            child[pl] = SEP;
            memcpy(child + pl + 1, best, bestl);
        } else
            memcpy(child, best, bestl);
        child[cl] = 0;
        if (!c_emit(c, child, cl, false, o, level + 1))
            return false;
        last = best;
        lastl = bestl;
    }
    o_str(o, array ? "]" : "}");
    return !o->over;
}

/* canonical JSON of the collected object (without signatures and unsigned) into out; its length or 0 */
static size_t c_canonical(const canon_t *c, char *out, size_t cap)
{
    out_t o;
    o_init(&o, out, cap);
    if (c->bad || !c_emit(c, "", 0, true, &o, 0) || o.over)
        return 0;
    return o.len;
}

/* a value by its path (segments separated by SEP), NUL-terminated into v */
static bool c_get(const canon_t *c, const char *path, char *v, size_t n)
{
    centry_t e;
    size_t pl = strlen(path);
    for (size_t off = 0; c_entry(c, &off, &e);)
        if (e.pl == pl && !memcmp(e.path, path, pl) && e.type == 's') {
            if (e.vl >= n)
                return false;
            memcpy(v, e.val, e.vl);
            v[e.vl] = 0;
            return true;
        }
    return false;
}

/* the signatures by user's keys: key IDs ("ed25519:X") and signatures */
typedef struct {
    char keyid[DEV_ID_MAX + 10];
    uint8_t sig[64];
} sig_t;

static int c_sigs(const canon_t *c, const char *user, sig_t *out, int max)
{
    char pre[MX_ID_MAX + 16];
    snprintf(pre, sizeof pre, "signatures%c%s%c", SEP, user, SEP);
    size_t pl = strlen(pre);
    centry_t e;
    int n = 0;
    for (size_t off = 0; n < max && c_entry(c, &off, &e);) {
        if (e.type != 's' || e.pl <= pl || memcmp(e.path, pre, pl) || e.pl - pl >= sizeof out[n].keyid || e.vl > 100)
            continue;
        memcpy(out[n].keyid, e.path + pl, e.pl - pl);
        out[n].keyid[e.pl - pl] = 0;
        char v[104];
        memcpy(v, e.val, e.vl);
        v[e.vl] = 0;
        if (unb64(v, out[n].sig, 64))
            n++;
    }
    return n;
}

/* the first value under keys.* (master and self-signing keys hold one) */
static bool c_first_key(const canon_t *c, uint8_t pk[32])
{
    char pre[8];
    snprintf(pre, sizeof pre, "keys%c", SEP);
    centry_t e;
    for (size_t off = 0; c_entry(c, &off, &e);)
        if (e.type == 's' && e.pl > 5 && !memcmp(e.path, pre, 5) && e.vl < 60) {
            char v[64];
            memcpy(v, e.val, e.vl);
            v[e.vl] = 0;
            return unb64(v, pk, 32);
        }
    return false;
}

static bool c_has_usage(const canon_t *c, const char *usage)
{
    centry_t e;
    for (size_t off = 0; c_entry(c, &off, &e);)
        if (e.type == 's' && e.pl == 10 && !memcmp(e.path, "usage", 5) && e.path[5] == SEP && e.path[6] == IDX &&
            e.vl == strlen(usage) &&
            !memcmp(e.val, usage, e.vl))
            return true;
    return false;
}

/* ---------- the account ---------- */

#define ACCOUNT_MAGIC 0x31454D50u      /* file versions: change when a struct changes */
#define OLM_MAGIC 0x314C4F50u
#define IN_MAGIC 0x314E4950u
#define OUT_MAGIC 0x31554F50u
#define DEV_MAGIC 0x31564450u
#define PEND_MAGIC 0x31445050u

typedef struct {
    uint32_t magic;
    char user[MX_ID_MAX], device[DEV_ID_MAX];
    uint8_t id_sk[32], id_pk[32];      /* Curve25519 identity */
    uint8_t ed_sk[64], ed_pk[32];      /* Ed25519 */
    uint8_t fb_sk[32], fb_pk[32], old_fb_sk[32], old_fb_pk[32];
    uint32_t key_id, fb_id;
    bool uploaded, fb_pending, has_old_fb, verified, has_backup;
    uint8_t backup_sk[32];
    uint8_t master_pk[32];             /* ours, pinned when the recovery key was given */
} account_t;

static account_t A;
static bool have_account, running, need_device, uploading_fb;
static bool keys_refused;              /* the server would not take this device's keys */
static char id_b64[48], ed_b64[48];
static uint32_t gen;                   /* device lists queried in an earlier connection are stale */
static int otk_count = -1;
static bool fb_needed;
static uint32_t bg_wait_until;
static char backup_version[40];
static bool backup_checked;

static bool save_account(void) { return vfs_write_all(ACCOUNT, &A, sizeof A) == 0; }

static void key_strings(void)
{
    b64u_encode(A.id_pk, 32, id_b64, sizeof id_b64);
    b64u_encode(A.ed_pk, 32, ed_b64, sizeof ed_b64);
}

typedef struct {
    char name[16][64];
    bool dir[16];
    int n;
} listing_t;

static void list_cb(const vfs_entry_t *e, void *ctx)
{
    listing_t *l = ctx;
    if (l->n < 16) {
        str_copy(l->name[l->n], e->name, sizeof l->name[0]);
        l->dir[l->n++] = e->dir;
    }
}

/* everything inside dir (two levels: the store has one level of folders) */
static void rm_inside(const char *dir, int level)
{
    for (int pass = 0; pass < 4000; pass++) {
        listing_t l = {0};
        vfs_list(dir, list_cb, &l);
        int removed = 0;
        for (int i = 0; i < l.n; i++) {
            char p[VFS_PATH_MAX];
            vfs_join(p, sizeof p, dir, l.name[i]);
            if (l.dir[i] && level < 2)
                rm_inside(p, level + 1);
            if (vfs_remove(p) == 0)
                removed++;
        }
        if (!removed)
            break;
    }
}

static void wipe_store(void) { rm_inside(DIR, 0); }

static void new_account(const char *user, const char *device)
{
    wipe_store();
    vfs_mkdirs(DIR "/olm");
    vfs_mkdirs(DIR "/in");
    vfs_mkdirs(DIR "/out");
    vfs_mkdirs(DIR "/dev");
    memset(&A, 0, sizeof A);
    A.magic = ACCOUNT_MAGIC;
    str_copy(A.user, user, sizeof A.user);
    str_copy(A.device, device, sizeof A.device);
    sys_random(A.id_sk, 32);
    crypto_x25519_public_key(A.id_pk, A.id_sk);
    uint8_t seed[32];
    sys_random(seed, 32);
    crypto_ed25519_key_pair(A.ed_sk, A.ed_pk, seed);
    A.key_id = 1;
    have_account = save_account();
    key_strings();
    if (!have_account)
        mxi_info(NULL, "-- encryption: could not save this device's keys (is the eMMC full?)");
}

/* ---------- one-time keys ---------- */

typedef struct {
    uint32_t id;
    uint8_t sk[32], pk[32];
} otk_t;

static bool otk_find(const uint8_t pk[32], uint8_t sk[32])
{
    vfile_t *f = vf_open(OTKS, "r");
    otk_t k;
    bool found = false;
    while (f && !found && vf_read(f, &k, sizeof k) == (int)sizeof k)
        if (!memcmp(k.pk, pk, 32)) {
            memcpy(sk, k.sk, 32);
            found = true;
        }
    if (f)
        vf_close(f);
    wipe(&k, sizeof k);
    return found;
}

/* the file without pk's key (pk NULL: without the oldest `drop` keys) */
static void otk_remove(const uint8_t *pk, int drop)
{
    vfile_t *in = vf_open(OTKS, "r"), *out = in ? vfs_create(OTKS) : NULL;
    otk_t k;
    bool ok = out != NULL;
    for (int i = 0; ok && vf_read(in, &k, sizeof k) == (int)sizeof k; i++)
        if (pk ? memcmp(k.pk, pk, 32) != 0 : i >= drop)
            ok = vf_write(out, &k, sizeof k) == (int)sizeof k;
    if (in)
        vf_close(in);
    if (out)
        vfs_commit(out, OTKS, ok);
    wipe(&k, sizeof k);
}

static bool otk_add(const otk_t *k)
{
    vfile_t *f = vf_open(OTKS, "a");
    bool ok = f && vf_write(f, k, sizeof *k) == (int)sizeof *k;
    if (f && vf_close(f) != 0)
        ok = false;
    long n = file_size(OTKS) / (long)sizeof *k;
    if (n > OTK_FILE_MAX)
        otk_remove(NULL, (int)(n - OTK_FILE_MAX));
    return ok;
}

/* ---------- Olm sessions, by the other device's Curve25519 key ---------- */

typedef struct {
    uint32_t magic;
    olm_session_t s;
} olm_file_t;

static olm_file_t os;                  /* the session being used (loaded, used and saved in one call) */

static void olm_path(char *out, size_t n, const uint8_t curve[32], int slot)
{
    path_of(out, n, "olm", curve, 32, NULL, slot ? "_1" : "_0");
}

static bool olm_load(const uint8_t curve[32], int slot)
{
    char p[VFS_PATH_MAX];
    olm_path(p, sizeof p, curve, slot);
    return vfs_read_all(p, &os, sizeof os) == (long)sizeof os && os.magic == OLM_MAGIC;
}

static bool olm_save(const uint8_t curve[32], int slot)
{
    char p[VFS_PATH_MAX];
    olm_path(p, sizeof p, curve, slot);
    os.magic = OLM_MAGIC;
    return vfs_write_all(p, &os, sizeof os) == 0;
}

/* os is a new session: it becomes _0, the old _0 becomes _1 */
static bool olm_save_new(const uint8_t curve[32])
{
    char p0[VFS_PATH_MAX], p1[VFS_PATH_MAX];
    olm_path(p0, sizeof p0, curve, 0);
    olm_path(p1, sizeof p1, curve, 1);
    if (exists(p0)) {
        vfs_remove(p1);
        vfs_rename(p0, p1);
    }
    return olm_save(curve, 0);
}

static bool olm_have(const uint8_t curve[32])
{
    char p[VFS_PATH_MAX];
    olm_path(p, sizeof p, curve, 0);
    return exists(p);
}

/* ---------- Megolm sessions for reading ---------- */

#define SEEN 32

typedef struct {
    uint32_t magic;
    char room[MX_ID_MAX], sid[48];
    char sender[MX_ID_MAX];            /* who shared it ("" from the key backup: not known) */
    uint8_t sender_key[32], claimed_ed[32];
    megolm_t first;                    /* the ratchet at the first index we can read */
    uint8_t sign_pk[32];
    bool from_backup;
    uint8_t nseen;
    struct {
        uint32_t index, event;         /* message index, hash of its event ID */
    } seen[SEEN];
} inbound_t;

static inbound_t inb;

static void in_path(char *out, size_t n, const char *room, const char *sid)
{
    path_of(out, n, "in", room, strlen(room), sid, NULL);
}

static bool in_load(const char *room, const char *sid)
{
    char p[VFS_PATH_MAX];
    in_path(p, sizeof p, room, sid);
    return vfs_read_all(p, &inb, sizeof inb) == (long)sizeof inb && inb.magic == IN_MAGIC &&
           !strcmp(inb.room, room) && !strcmp(inb.sid, sid);
}

static bool in_save(void)
{
    char p[VFS_PATH_MAX];
    in_path(p, sizeof p, inb.room, inb.sid);
    inb.magic = IN_MAGIC;
    return vfs_write_all(p, &inb, sizeof inb) == 0;
}

static bool pending_dirty;             /* a key arrived: try the pending events again */
static bool fetch_known;               /* the cached answer of fetch_candidate() is good */
static void upload_queue(const char *room, const char *sid);

/* a session we were given (or made): kept unless we already have it from an earlier index */
static bool in_store(const char *room, const char *sid, const char *sender, const uint8_t sender_key[32],
                     const uint8_t claimed[32], const megolm_t *m, const uint8_t sign_pk[32], bool backup)
{
    bool had = in_load(room, sid);
    if (had && memcmp(inb.sign_pk, sign_pk, 32))
        return false;                  /* the same ID with another key: not ours to replace */
    if (had && inb.first.counter <= m->counter && !(inb.from_backup && !backup && inb.first.counter == m->counter))
        return true;
    if (!had) {
        memset(&inb, 0, sizeof inb);
        str_copy(inb.room, room, sizeof inb.room);
        str_copy(inb.sid, sid, sizeof inb.sid);
    }
    str_copy(inb.sender, sender, sizeof inb.sender);
    memcpy(inb.sender_key, sender_key, 32);
    memcpy(inb.claimed_ed, claimed, 32);
    inb.first = *m;
    memcpy(inb.sign_pk, sign_pk, 32);
    inb.from_backup = backup;
    bool ok = in_save();
    wipe(&inb, sizeof inb);
    if (ok) {
        pending_dirty = true;
        fetch_known = false;
        if (!backup)
            upload_queue(room, sid);
    }
    return ok;
}

/* the message index of an event: SEEN_NEW (now noted), SEEN_SAME (this event was decrypted before)
 * or SEEN_OTHER (another event had it: the server replaying a message as new) */
enum { SEEN_NEW, SEEN_SAME, SEEN_OTHER };

static int in_seen(uint32_t index, const char *event_id)
{
    uint32_t h = fnv(event_id);
    for (int i = 0; i < inb.nseen; i++)
        if (inb.seen[i].index == index)
            return inb.seen[i].event == h ? SEEN_SAME : SEEN_OTHER;
    if (inb.nseen == SEEN) {
        memmove(&inb.seen[0], &inb.seen[1], sizeof inb.seen[0] * (SEEN - 1));
        inb.nseen--;
    }
    inb.seen[inb.nseen].index = index;
    inb.seen[inb.nseen++].event = h;
    in_save();
    return SEEN_NEW;
}

/* ---------- events we could not decrypt yet ---------- */

typedef struct {
    uint32_t magic;
    char room[MX_ID_MAX], sid[48], sender[MX_ID_MAX], event_id[80];
    int64_t ts;
    uint16_t len;
    uint8_t done;
} prec_t;

static long pend_off;                  /* where the retry pass is */
static bool pend_compact;

static void pending_add(const char *room, const char *sid, const char *sender, const char *event_id, int64_t ts)
{
    prec_t r;
    vfile_t *f = vf_open(PENDING, "r");
    while (f && vf_read(f, &r, sizeof r) == (int)sizeof r && r.magic == PEND_MAGIC) {
        if (!strcmp(r.event_id, event_id) && !strcmp(r.room, room)) {
            vf_close(f);
            return;                    /* already waiting (a sync seen again after reconnecting) */
        }
        vf_seek(f, vf_tell(f) + r.len);
    }
    if (f)
        vf_close(f);
    memset(&r, 0, sizeof r);
    r.magic = PEND_MAGIC;
    str_copy(r.room, room, sizeof r.room);
    str_copy(r.sid, sid, sizeof r.sid);
    str_copy(r.sender, sender, sizeof r.sender);
    str_copy(r.event_id, event_id, sizeof r.event_id);
    r.ts = ts;
    r.len = (uint16_t)bin_len;
    f = vf_open(PENDING, "a");
    if (f) {
        vf_write(f, &r, sizeof r);
        vf_write(f, bin, bin_len);
        vf_close(f);
    }
    if (file_size(PENDING) > PENDING_MAX)
        pend_compact = true;
    fetch_known = false;
}

/* keep the records not done; if they are still too many, the oldest go */
static void pending_compact(void)
{
    pend_compact = false;
    long keep = 0, total = 0;
    prec_t r;
    vfile_t *in = vf_open(PENDING, "r");
    while (in && vf_read(in, &r, sizeof r) == (int)sizeof r && r.magic == PEND_MAGIC) {
        if (!r.done)
            total += (long)sizeof r + r.len;
        vf_seek(in, vf_tell(in) + r.len);
    }
    if (!in)
        return;
    vf_seek(in, 0);
    vfile_t *out = vfs_create(PENDING);
    bool ok = out != NULL;
    while (ok && vf_read(in, &r, sizeof r) == (int)sizeof r && r.magic == PEND_MAGIC) {
        long size = (long)sizeof r + r.len;
        bool take = !r.done && total - keep <= PENDING_MAX * 3 / 4;
        if (!r.done && !take)
            total -= size;             /* dropped: among the oldest */
        if (take && r.len <= sizeof abuf && vf_read(in, abuf, r.len) == (int)r.len) {
            ok = vf_write(out, &r, sizeof r) == (int)sizeof r && vf_write(out, abuf, r.len) == (int)r.len;
            keep += size;
        } else
            vf_seek(in, vf_tell(in) + r.len);
    }
    vf_close(in);
    if (out)
        vfs_commit(out, PENDING, ok);
    pend_off = 0;
    fetch_known = false;
}

static const char *backup_sender(const char *sender);

/* show a decrypted event: checks the session's sender and replays (inb is loaded) */
static bool late_show(const prec_t *r, uint8_t *ct, size_t n)
{
    uint32_t index = UINT32_MAX;
    uint8_t *plain;
    long l = megolm_decrypt(&inb.first, inb.sign_pk, ct, n, &index, &plain);
    if (l < 0)
        return index != UINT32_MAX && index < inb.first.counter ? false : true;   /* false: keep it */
    if ((*inb.sender && strcmp(inb.sender, r->sender)) || in_seen(index, r->event_id) != SEEN_NEW)
        return true;                   /* not genuine, or already shown */
    mxi_show_late(r->room, r->sender, r->event_id, r->ts, plain, (size_t)l, backup_sender(r->sender));
    return true;
}

/* one slice of the retry pass: up to three events whose key is here now */
static void pending_retry(void)
{
    vfile_t *f = vf_open(PENDING, "r+");
    if (!f) {
        pending_dirty = false;
        pend_off = 0;
        return;
    }
    vf_seek(f, pend_off);
    int done = 0;
    prec_t r;
    for (;;) {
        long at = vf_tell(f);
        if (vf_read(f, &r, sizeof r) != (int)sizeof r || r.magic != PEND_MAGIC) {
            pending_dirty = false;     /* the end: the pass is over */
            pend_off = 0;
            break;
        }
        if (r.done || r.len > sizeof abuf || !in_load(r.room, r.sid)) {
            vf_seek(f, vf_tell(f) + r.len);
            continue;
        }
        if (done == 3) {
            pend_off = at;             /* the rest next time */
            break;
        }
        if (vf_read(f, abuf, r.len) != (int)r.len)
            break;
        done++;
        if (late_show(&r, abuf, r.len)) {
            r.done = 1;
            long next = vf_tell(f);
            vf_seek(f, at);
            vf_write(f, &r, sizeof r);
            vf_seek(f, next);
        }
    }
    vf_close(f);
    wipe(&inb, sizeof inb);
}

/* a session whose events wait and that the key backup has not been asked for: room, sid */
static uint32_t tried[32];
static int ntried;

static bool pending_fetch_candidate(char *room, char *sid)
{
    vfile_t *f = vf_open(PENDING, "r");
    prec_t r;
    bool found = false;
    while (!found && f && vf_read(f, &r, sizeof r) == (int)sizeof r && r.magic == PEND_MAGIC) {
        vf_seek(f, vf_tell(f) + r.len);
        if (r.done)
            continue;
        uint32_t h = fnv2(r.room, r.sid);
        bool asked = false;
        for (int i = 0; i < ntried; i++)
            asked |= tried[i] == h;
        char p[VFS_PATH_MAX];
        in_path(p, sizeof p, r.room, r.sid);
        if (!asked && !exists(p)) {
            str_copy(room, r.room, MX_ID_MAX);
            str_copy(sid, r.sid, 48);
            found = true;
        }
    }
    if (f)
        vf_close(f);
    return found;
}

static void mark_tried(const char *room, const char *sid)
{
    if (ntried == 32) {
        memmove(tried, tried + 1, sizeof tried[0] * 31);
        ntried--;
    }
    tried[ntried++] = fnv2(room, sid);
    fetch_known = false;
}

/* ---------- to-device messages (Olm), with room keys ---------- */

static struct {
    char type[40], sender[MX_ID_MAX], algorithm[48], sender_key[48];
    int ctype;
    bool body;
} td;

static struct {
    char type[40], sender[MX_ID_MAX], recipient[MX_ID_MAX], rk_ed[48], k_ed[48];
    char alg[48], room[MX_ID_MAX], sid[48];
    uint8_t skey[229];
    long sklen;
} rk;

static void rk_value(json_t *j, json_type_t t, const char *v, size_t n)
{
    (void)t;
    (void)n;
    const char *k0 = json_key(j, 0), *k1 = json_key(j, 1);
    if (j->depth == 1) {
        if (!strcmp(k0, "type"))
            str_copy(rk.type, v, sizeof rk.type);
        else if (!strcmp(k0, "sender"))
            str_copy(rk.sender, v, sizeof rk.sender);
        else if (!strcmp(k0, "recipient"))
            str_copy(rk.recipient, v, sizeof rk.recipient);
    } else if (j->depth == 2) {
        if (!strcmp(k0, "recipient_keys") && !strcmp(k1, "ed25519"))
            str_copy(rk.rk_ed, v, sizeof rk.rk_ed);
        else if (!strcmp(k0, "keys") && !strcmp(k1, "ed25519"))
            str_copy(rk.k_ed, v, sizeof rk.k_ed);
        else if (!strcmp(k0, "content")) {
            if (!strcmp(k1, "algorithm"))
                str_copy(rk.alg, v, sizeof rk.alg);
            else if (!strcmp(k1, "room_id"))
                str_copy(rk.room, v, sizeof rk.room);
            else if (!strcmp(k1, "session_id"))
                str_copy(rk.sid, v, sizeof rk.sid);
            else if (!strcmp(k1, "session_key"))
                rk.sklen = j->val_cut ? -1 : base64_decode(v, strlen(v), rk.skey, sizeof rk.skey);
        }
    }
}

/* a decrypted to-device message from the device with Curve25519 key `their` */
static void olm_plain(const uint8_t their[32], const uint8_t *plain, size_t n)
{
    memset(&rk, 0, sizeof rk);
    json_t *j = mxi_inner(rk_value, NULL);
    json_feed(j, (const char *)plain, n);
    if (!json_done(j) || strcmp(rk.sender, td.sender) || strcmp(rk.recipient, A.user) || strcmp(rk.rk_ed, ed_b64)) {
        sys_log("matrix: a to-device message from %s was not for this device", td.sender);
        return;
    }
    if (strcmp(rk.type, "m.room_key") || strcmp(rk.alg, ALG_MEGOLM) || !*rk.room || !*rk.sid)
        return;                        /* m.dummy and the like */
    megolm_t m;
    uint8_t spk[32], claimed[32] = {0};
    char sid[48];
    if (rk.sklen <= 0 || !megolm_import(rk.skey, (size_t)rk.sklen, &m, spk)) {
        sys_log("matrix: a room key from %s was not valid", td.sender);
        return;
    }
    b64u_encode(spk, 32, sid, sizeof sid);
    unb64(rk.k_ed, claimed, 32);
    if (!strcmp(sid, rk.sid))
        in_store(rk.room, rk.sid, td.sender, their, claimed, &m, spk, false);
    wipe(&m, sizeof m);
    wipe(&rk, sizeof rk);
}

static void to_device_done(void)
{
    if (!have_account || strcmp(td.type, "m.room.encrypted") || strcmp(td.algorithm, ALG_OLM) || !td.body ||
        bin_cut || !bin_len)
        return;
    uint8_t their[32];
    if (!unb64(td.sender_key, their, 32))
        return;
    uint8_t *plain = NULL;
    long n = -1;
    if (td.ctype == 0) {
        olm_prekey_t p;
        if (!olm_prekey_parse(bin, bin_len, &p) || memcmp(p.identity, their, 32))
            return;
        for (int slot = 0; slot < 2 && n < 0; slot++)
            if (olm_load(their, slot) && olm_matches(&os.s, &p) && (n = olm_decrypt(&os.s, p.inner, p.inner_len, &plain)) >= 0)
                olm_save(their, slot);
        if (n < 0) {                   /* a new session, to one of our one-time keys or the fallback key */
            uint8_t sk[32];
            bool otk = otk_find(p.otk, sk);
            if (!otk && A.fb_id && !memcmp(p.otk, A.fb_pk, 32))
                memcpy(sk, A.fb_sk, 32);
            else if (!otk && A.has_old_fb && !memcmp(p.otk, A.old_fb_pk, 32))
                memcpy(sk, A.old_fb_sk, 32);
            else if (!otk) {
                sys_log("matrix: an Olm session from %s was for a key we no longer have", td.sender);
                return;
            }
            olm_inbound(&os.s, A.id_sk, sk, &p);
            wipe(sk, sizeof sk);
            if ((n = olm_decrypt(&os.s, p.inner, p.inner_len, &plain)) >= 0) {
                olm_save_new(their);
                if (otk)
                    otk_remove(p.otk, 0);
            }
        }
    } else if (td.ctype == 1) {
        for (int slot = 0; slot < 2 && n < 0; slot++)
            if (olm_load(their, slot) && (n = olm_decrypt(&os.s, bin, bin_len, &plain)) >= 0)
                olm_save(their, slot);
    }
    wipe(&os, sizeof os);
    if (n < 0)
        sys_log("matrix: an Olm message from %s did not decrypt", td.sender);
    else
        olm_plain(their, plain, (size_t)n);
    wipe(bin, sizeof bin);
}

/* ---------- /sync ---------- */

static uint32_t stale[32];             /* users whose devices changed */
static int nstale;
static bool all_stale;
static uint32_t checked[16];           /* rooms whose session is known to be with the right devices */
static int nchecked;
static uint32_t enc_rooms[64];
static int nenc;
static bool fb_listed, fb_seen;
static int otk_seen;

static bool in_set(const uint32_t *set, int n, uint32_t h)
{
    for (int i = 0; i < n; i++)
        if (set[i] == h)
            return true;
    return false;
}

static void set_drop(uint32_t *set, int *n, uint32_t h)
{
    for (int i = 0; i < *n; i++)
        if (set[i] == h) {
            set[i--] = set[--*n];
        }
}

static void user_changed(const char *user)
{
    uint32_t h = fnv(user);
    nchecked = 0;                      /* every room's devices are checked again before sending */
    if (in_set(stale, nstale, h))
        return;
    if (nstale == 32)
        all_stale = true;
    else
        stale[nstale++] = h;
}

void e2e_ciphertext(const char *b64, size_t n, bool cut)
{
    bin_len = 0;
    bin_cut = cut;
    if (!b64 || cut)
        return;
    long l = base64_decode(b64, n, bin, sizeof bin);
    if (l < 0)
        bin_cut = true;
    else
        bin_len = (size_t)l;
}

void e2e_sync_open(json_t *j, bool array)
{
    (void)array;
    const char *k0 = json_key(j, 0);
    if (j->depth == 4 && !strcmp(k0, "to_device") && !strcmp(json_key(j, 1), "events")) {
        memset(&td, 0, sizeof td);
        td.ctype = -1;
        e2e_ciphertext(NULL, 0, false);
    } else if (j->depth == 2 && !strcmp(k0, "device_unused_fallback_key_types")) {
        fb_listed = true;
        fb_seen = false;
    } else if (j->depth == 2 && !strcmp(k0, "device_one_time_keys_count"))
        otk_seen = 0;
}

void e2e_sync_value(json_t *j, json_type_t t, const char *v, size_t n)
{
    const char *k0 = json_key(j, 0);
    if (!strcmp(k0, "to_device")) {
        if (j->depth < 4 || strcmp(json_key(j, 1), "events"))
            return;
        const char *k3 = json_key(j, 3);
        if (j->depth == 4) {
            if (!strcmp(k3, "type"))
                str_copy(td.type, v, sizeof td.type);
            else if (!strcmp(k3, "sender"))
                str_copy(td.sender, v, sizeof td.sender);
        } else if (j->depth == 5 && !strcmp(k3, "content")) {
            if (!strcmp(json_key(j, 4), "algorithm"))
                str_copy(td.algorithm, v, sizeof td.algorithm);
            else if (!strcmp(json_key(j, 4), "sender_key"))
                str_copy(td.sender_key, v, sizeof td.sender_key);
        } else if (j->depth == 7 && !strcmp(k3, "content") && !strcmp(json_key(j, 4), "ciphertext") &&
                   !strcmp(json_key(j, 5), id_b64)) {
            if (!strcmp(json_key(j, 6), "type"))
                td.ctype = atoi(v);
            else if (!strcmp(json_key(j, 6), "body")) {
                td.body = true;
                e2e_ciphertext(v, n, j->val_cut);
            }
        }
    } else if (!strcmp(k0, "device_lists") && j->depth == 3 &&
               (!strcmp(json_key(j, 1), "changed") || !strcmp(json_key(j, 1), "left")) && t == JSON_STRING) {
        user_changed(v);
    } else if (!strcmp(k0, "device_one_time_keys_count") && j->depth == 2 && !strcmp(json_key(j, 1), "signed_curve25519")) {
        otk_seen = atoi(v);
    } else if (!strcmp(k0, "device_unused_fallback_key_types") && j->depth == 2 && !strcmp(v, "signed_curve25519"))
        fb_seen = true;
}

void e2e_sync_close(json_t *j, bool array)
{
    (void)array;
    const char *k0 = json_key(j, 0);
    if (j->depth == 4 && !strcmp(k0, "to_device") && !strcmp(json_key(j, 1), "events"))
        to_device_done();
    else if (j->depth == 2 && !strcmp(k0, "device_unused_fallback_key_types")) {
        if (A.uploaded && !A.fb_pending && !fb_seen)
            fb_needed = true;
        fb_listed = false;
    } else if (j->depth == 2 && !strcmp(k0, "device_one_time_keys_count"))
        otk_count = otk_seen;
}

void e2e_sync_done(void)
{
    if (otk_count < 0 && A.uploaded)
        otk_count = 0;                 /* the server says nothing when it has none */
}

void e2e_room_encrypted(const char *room)
{
    uint32_t h = fnv(room);
    if (!in_set(enc_rooms, nenc, h) && nenc < 64)
        enc_rooms[nenc++] = h;
}

bool e2e_is_encrypted(const char *room) { return in_set(enc_rooms, nenc, fnv(room)); }

void e2e_room_changed(const char *room) { set_drop(checked, &nchecked, fnv(room)); }

int e2e_decrypt(const char *room, const char *sender, const char *event_id, int64_t ts, const char *algorithm,
                const char *session_id, uint8_t **plain, size_t *len, const char **why)
{
    *why = "[could not decrypt this message]";
    if (strcmp(algorithm, ALG_MEGOLM)) {
        *why = "[encrypted in a way this device does not know]";
        return E2E_BAD;
    }
    if (bin_cut) {
        *why = "[encrypted message too long for this device]";
        return E2E_BAD;
    }
    if (!bin_len || !*session_id || strlen(session_id) >= 48)
        return E2E_BAD;
    if (!in_load(room, session_id)) {
        *why = STR_NOKEY;
        pending_add(room, session_id, sender, event_id, ts);
        return E2E_NO_KEY;
    }
    uint32_t index = UINT32_MAX;
    long l = megolm_decrypt(&inb.first, inb.sign_pk, bin, bin_len, &index, plain);
    int r = E2E_OK;
    if (l < 0) {
        if (index != UINT32_MAX && index < inb.first.counter) {
            *why = "[can't read this: this device got the key after it was sent]";
            pending_add(room, session_id, sender, event_id, ts);   /* the key backup may know more */
            r = E2E_NO_KEY;
        } else
            r = E2E_BAD;
    } else if (*inb.sender && strcmp(inb.sender, sender)) {
        *why = "[not shown: the sender does not match the room key]";
        r = E2E_BAD;
    } else if (in_seen(index, event_id) == SEEN_OTHER) {
        *why = "[not shown: a repeat of an earlier message]";
        r = E2E_BAD;
    } else {
        *len = (size_t)l;
        *why = backup_sender(sender);  /* NULL, or a note to show with the message */
    }
    wipe(&inb, sizeof inb);
    return r;
}

/* ---------- our Megolm session for writing in a room ---------- */

typedef struct {
    uint32_t magic;
    char room[MX_ID_MAX], sid[48];
    megolm_out_t o;
    int64_t created;
    uint32_t sent;
} outs_t;

static outs_t ob;                      /* the room's session (ob.room says which room) */
static bool out_loaded;

static void out_path(char *p, size_t n, const char *room, const char *suffix)
{
    path_of(p, n, "out", room, strlen(room), NULL, suffix);
}

static bool out_load(const char *room)
{
    if (out_loaded && !strcmp(ob.room, room))
        return true;
    char p[VFS_PATH_MAX];
    out_path(p, sizeof p, room, NULL);
    out_loaded = vfs_read_all(p, &ob, sizeof ob) == (long)sizeof ob && ob.magic == OUT_MAGIC && !strcmp(ob.room, room);
    if (!out_loaded)
        wipe(&ob, sizeof ob);
    return out_loaded;
}

static bool out_save(void)
{
    char p[VFS_PATH_MAX];
    out_path(p, sizeof p, ob.room, NULL);
    ob.magic = OUT_MAGIC;
    return vfs_write_all(p, &ob, sizeof ob) == 0;
}

static bool out_expired(void)
{
    time_t now = sys_time();
    return ob.sent >= ROTATE_MSGS || (ob.created > 0 && now > 0 && (int64_t)now - ob.created > ROTATE_SECS);
}

/* a new session for the room: nobody has it yet */
static bool out_new(const char *room)
{
    uint8_t r[160];
    sys_random(r, sizeof r);
    wipe(&ob, sizeof ob);
    str_copy(ob.room, room, sizeof ob.room);
    megolm_out_init(&ob.o, r);
    wipe(r, sizeof r);
    b64u_encode(ob.o.sign_pk, 32, ob.sid, sizeof ob.sid);
    ob.created = sys_time();
    char p[VFS_PATH_MAX];
    out_path(p, sizeof p, room, ".to");
    vfs_remove(p);
    out_loaded = out_save();
    if (!out_loaded)
        return false;
    /* our own copy, to read what we send when it comes back (after a restart, or from the backup) */
    in_store(room, ob.sid, A.user, A.id_pk, A.ed_pk, &ob.o.m, ob.o.sign_pk, false);
    return true;
}

static bool out_shared(const uint8_t curve[32])
{
    char p[VFS_PATH_MAX];
    out_path(p, sizeof p, ob.room, ".to");
    vfile_t *f = vf_open(p, "r");
    uint8_t k[32];
    bool found = false;
    while (!found && f && vf_read(f, k, 32) == 32)
        found = !memcmp(k, curve, 32);
    if (f)
        vf_close(f);
    return found;
}

static void out_mark_shared(const uint8_t curve[32])
{
    char p[VFS_PATH_MAX];
    out_path(p, sizeof p, ob.room, ".to");
    vfile_t *f = vf_open(p, "a");
    if (f) {
        vf_write(f, curve, 32);
        vf_close(f);
    }
}

/* ---------- users' devices ---------- */

typedef struct {
    uint32_t magic;
    char user[MX_ID_MAX];
    uint32_t gen;
    bool has_master, ssk_ok;
    uint8_t master[32], ssk[32];
} devhdr_t;

typedef struct {
    char dev[DEV_ID_MAX];
    uint8_t curve[32], ed[32];
    bool cross;                        /* signed by its owner's self-signing key */
} devent_t;

static void dev_path(char *p, size_t n, const char *user) { path_of(p, n, "dev", user, strlen(user), NULL, NULL); }

static vfile_t *dev_open(const char *user, devhdr_t *h)
{
    char p[VFS_PATH_MAX];
    dev_path(p, sizeof p, user);
    vfile_t *f = vf_open(p, "r");
    if (f && (vf_read(f, h, sizeof *h) != (int)sizeof *h || h->magic != DEV_MAGIC || strcmp(h->user, user))) {
        vf_close(f);
        f = NULL;
    }
    return f;
}

/* a session from the key backup does not say who sent it (anyone who knows the backup's public key
 * can add to it): it is bound to the first sender who has a known device with the session's
 * Curve25519 key. Until then its messages carry a note, which this returns (inb is loaded). */
static const char *backup_sender(const char *sender)
{
    if (*inb.sender)
        return NULL;
    devhdr_t h;
    devent_t d;
    vfile_t *f = dev_open(sender, &h);
    bool found = false;
    while (f && !found && vf_read(f, &d, sizeof d) == (int)sizeof d)
        found = !memcmp(d.curve, inb.sender_key, 32);
    if (f)
        vf_close(f);
    if (!found)
        return STR_UNVERIFIED;
    str_copy(inb.sender, sender, sizeof inb.sender);
    in_save();
    return NULL;
}

static bool user_stale(const char *user)
{
    if (in_set(stale, nstale, fnv(user)))
        return true;
    devhdr_t h;
    vfile_t *f = dev_open(user, &h);
    if (!f)
        return true;
    vf_close(f);
    return h.gen != gen;
}

/* a /keys/query answer is kept in QUERY as records (with the canonical JSON of what was signed), and
 * checked afterwards, one device per step */
typedef struct {
    char kind;                         /* D device, M master key, S self-signing key */
    char user[MX_ID_MAX], dev[DEV_ID_MAX];
    uint8_t key[32], curve[32];        /* D: Ed25519 and Curve25519 keys; M, S: the key */
    uint8_t nsig;
    sig_t sig[3];
    uint16_t clen;
} qrec_t;

static qrec_t qr;
static char qusers[QUERY_USERS][MX_ID_MAX];
static int nqusers;

static struct {
    bool active;
    char owner;                        /* 'S' sending (sp), 'R' the recovery key (rc) */
    int ui, phase;
    long off;
    vfile_t *out;
    devhdr_t h;
    bool ok;
} fin;

/* the next record (its canonical JSON into abuf if want_canon, else skipped) */
static bool qrec_read(vfile_t *f, bool (*want_canon)(void))
{
    if (vf_read(f, &qr, sizeof qr) != (int)sizeof qr || qr.clen > ABUF_SIZE)
        return false;
    if (want_canon && want_canon())
        return vf_read(f, abuf, qr.clen) == (int)qr.clen;
    return vf_seek(f, vf_tell(f) + qr.clen) == 0;
}

static bool qrec_signed(const char *keyid, const uint8_t pk[32])
{
    for (int i = 0; i < qr.nsig; i++)
        if (!strcmp(qr.sig[i].keyid, keyid))
            return crypto_ed25519_check(qr.sig[i].sig, pk, abuf, qr.clen) == 0;
    return false;
}

static const char *fin_user(void) { return qusers[fin.ui]; }
static bool want_ssk(void) { return qr.kind == 'S' && !strcmp(qr.user, fin_user()); }
static bool want_dev(void) { return qr.kind == 'D' && !strcmp(qr.user, fin_user()); }

static void fin_start(char owner)
{
    memset(&fin, 0, sizeof fin);
    fin.active = true;
    fin.owner = owner;
}

/* check one user's keys (phase 0) or one device (phase 1) */
static void fin_step(void)
{
    if (fin.ui >= nqusers) {
        fin.active = false;
        vfs_remove(QUERY);
        return;
    }
    const char *user = fin_user();
    vfile_t *f = vf_open(QUERY, "r");
    if (fin.phase == 0) {
        devhdr_t old;
        vfile_t *of = dev_open(user, &old);
        bool had = of != NULL;
        if (of)
            vf_close(of);
        memset(&fin.h, 0, sizeof fin.h);
        fin.h.magic = DEV_MAGIC;
        str_copy(fin.h.user, user, sizeof fin.h.user);
        fin.h.gen = gen;
        while (f && qrec_read(f, NULL))
            if (qr.kind == 'M' && !strcmp(qr.user, user)) {
                fin.h.has_master = true;
                memcpy(fin.h.master, qr.key, 32);
            }
        if (f && fin.h.has_master) {
            vf_seek(f, 0);
            while (qrec_read(f, want_ssk))
                if (want_ssk()) {
                    char kid[64] = "ed25519:";
                    b64u_encode(fin.h.master, 32, kid + 8, sizeof kid - 8);
                    fin.h.ssk_ok = qrec_signed(kid, fin.h.master);
                    memcpy(fin.h.ssk, qr.key, 32);
                    break;
                }
        }
        if (fin.h.has_master && had && old.has_master && memcmp(old.master, fin.h.master, 32) &&
            strcmp(user, A.user))
            mxi_info(NULL, "-- %s's encryption identity changed: their new devices are trusted from now on", user);
        if (!strcmp(user, A.user) && A.verified && fin.h.has_master && memcmp(A.master_pk, fin.h.master, 32)) {
            A.verified = false;
            save_account();
            mxi_info(NULL, "-- your account's cross-signing keys changed: give the recovery key again (F9) to verify "
                           "this device");
        }
        char p[VFS_PATH_MAX];
        dev_path(p, sizeof p, user);
        fin.out = vfs_create(p);
        fin.ok = fin.out && vf_write(fin.out, &fin.h, sizeof fin.h) == (int)sizeof fin.h;
        fin.phase = 1;
        fin.off = 0;
    } else {
        if (f)
            vf_seek(f, fin.off);
        bool more = false;
        while (f && qrec_read(f, want_dev)) {
            if (!want_dev())
                continue;
            fin.off = vf_tell(f);
            more = true;
            char kid[64];
            snprintf(kid, sizeof kid, "ed25519:%s", qr.dev);
            if (!qrec_signed(kid, qr.key))
                break;                 /* not signed by itself: left out */
            devent_t d;
            memset(&d, 0, sizeof d);
            str_copy(d.dev, qr.dev, sizeof d.dev);
            memcpy(d.curve, qr.curve, 32);
            memcpy(d.ed, qr.key, 32);
            if (fin.h.ssk_ok) {
                str_copy(kid, "ed25519:", sizeof kid);
                b64u_encode(fin.h.ssk, 32, kid + 8, sizeof kid - 8);
                d.cross = qrec_signed(kid, fin.h.ssk);
            }
            if (fin.ok)
                fin.ok = vf_write(fin.out, &d, sizeof d) == (int)sizeof d;
            break;
        }
        if (!more) {                   /* this user is done */
            char p[VFS_PATH_MAX];
            dev_path(p, sizeof p, user);
            if (fin.out)
                vfs_commit(fin.out, p, fin.ok);
            fin.out = NULL;
            set_drop(stale, &nstale, fnv(user));
            fin.ui++;
            fin.phase = 0;
        }
    }
    if (f)
        vf_close(f);
}

/* ---------- getting a room's session to the right devices ---------- */

/* requests: SP_MEMBERS, SP_QUERY_REQ, SP_CLAIM_REQ, SP_SHARE_REQ; the rest is local work in e2e_step() */
enum { SP_IDLE, SP_MEMBERS, SP_QUERY, SP_QUERY_REQ, SP_FINAL, SP_TARGETS, SP_CLAIM, SP_CLAIM_REQ, SP_SESSIONS,
       SP_SHARE, SP_SHARE_REQ, SP_READY, SP_FAIL };

typedef struct {
    char user[MX_ID_MAX], dev[DEV_ID_MAX];
    uint8_t curve[32], ed[32];
} srec_t;

static struct {
    char room[MX_ID_MAX];
    int ph;
    int members, rounds, unreachable;
    bool too_many;
    vfile_t *mf;                       /* MEMBERS, while the answer is read */
    long claim_off, claim_end, share_off, sess_off;
    srec_t cur;                        /* the device being sent the key */
} sp;

static void sp_fail(const char *why)
{
    if (sp.mf) {
        vf_close(sp.mf);
        sp.mf = NULL;
    }
    mxi_info(sp.room, "-- not sent: %s", why);
    sp.ph = SP_FAIL;
}

static void mark_checked(const char *room)
{
    uint32_t h = fnv(room);
    if (in_set(checked, nchecked, h))
        return;
    if (nchecked == 16) {
        memmove(checked, checked + 1, sizeof checked[0] * 15);
        nchecked--;
    }
    checked[nchecked++] = h;
}

/* members whose devices must be (re)queried: up to QUERY_USERS into qusers */
static int stale_members(void)
{
    vfile_t *f = vf_open(MEMBERS, "r");
    char u[MX_ID_MAX + 2];
    nqusers = 0;
    while (f && nqusers < QUERY_USERS && vf_gets(f, u, sizeof u) >= 0)
        if (*u && user_stale(u))
            str_copy(qusers[nqusers++], u, sizeof qusers[0]);
    if (f)
        vf_close(f);
    return nqusers;
}

/* which devices should have the session; the ones that do not yet go to SHARE. A device that has it
 * and should not (a member left, a device was removed or is no longer signed): a new session. */
static void sp_targets(void)
{
    if (!out_load(sp.room) || out_expired()) {
        if (!out_new(sp.room)) {
            sp_fail("could not save the room's key");
            return;
        }
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        vfile_t *mf = vf_open(MEMBERS, "r"), *sf = vfs_create(SHARE);
        if (!mf || !sf) {
            if (mf)
                vf_close(mf);
            if (sf)
                vfs_commit(sf, SHARE, false);
            sp_fail("could not write to the eMMC");
            return;
        }
        int targets = 0, present = 0, nshare = 0;
        bool ok = true;
        char user[MX_ID_MAX + 2];
        while (vf_gets(mf, user, sizeof user) >= 0) {
            devhdr_t h;
            vfile_t *df = *user ? dev_open(user, &h) : NULL;
            devent_t d;
            while (df && vf_read(df, &d, sizeof d) == (int)sizeof d) {
                if (!strcmp(user, A.user) && !strcmp(d.dev, A.device))
                    continue;          /* this device */
                if (!d.cross && h.has_master)
                    continue;          /* its owner has not signed it */
                targets++;
                if (out_shared(d.curve))
                    present++;
                else {
                    srec_t r;
                    memset(&r, 0, sizeof r);
                    str_copy(r.user, user, sizeof r.user);
                    str_copy(r.dev, d.dev, sizeof r.dev);
                    memcpy(r.curve, d.curve, 32);
                    memcpy(r.ed, d.ed, 32);
                    ok = ok && vf_write(sf, &r, sizeof r) == (int)sizeof r;
                    nshare++;
                }
            }
            if (df)
                vf_close(df);
        }
        vf_close(mf);
        vfs_commit(sf, SHARE, ok);
        if (!ok) {
            sp_fail("could not write to the eMMC");
            return;
        }
        if (targets > MAX_TARGETS) {
            sp_fail("this room has too many devices for encryption on Pico-COMP");
            return;
        }
        char p[VFS_PATH_MAX];
        out_path(p, sizeof p, sp.room, ".to");
        long had = file_size(p) > 0 ? file_size(p) / 32 : 0;
        if (had > present && attempt == 0) {
            if (!out_new(sp.room)) {   /* someone who had it should not: a new session */
                sp_fail("could not save the room's key");
                return;
            }
            continue;
        }
        sp.claim_off = sp.share_off = 0;
        sp.unreachable = 0;
        sp.ph = nshare ? SP_CLAIM : SP_READY;
        if (!nshare)
            mark_checked(sp.room);
        return;
    }
}

/* the next devices without an Olm session: from claim_off, up to CLAIM_BATCH (claim_end: where they end) */
static int claim_batch(out_t *o)
{
    vfile_t *f = vf_open(SHARE, "r");
    srec_t r;
    int n = 0;
    char user[MX_ID_MAX] = "";
    if (f)
        vf_seek(f, sp.claim_off);
    while (f && n < CLAIM_BATCH && vf_read(f, &r, sizeof r) == (int)sizeof r) {
        sp.claim_end = vf_tell(f);
        if (olm_have(r.curve))
            continue;
        if (o) {
            if (strcmp(user, r.user)) {
                o_str(o, *user ? "}," : "{\"one_time_keys\":{");
                o_quote(o, r.user);
                o_str(o, ":{");
                str_copy(user, r.user, sizeof user);
            } else
                o_str(o, ",");
            o_quote(o, r.dev);
            o_str(o, ":\"signed_curve25519\"");
        }
        n++;
    }
    if (f && !n)
        sp.claim_end = vf_tell(f);
    if (f)
        vf_close(f);
    if (o && n)
        o_str(o, "}},\"timeout\":10000}");
    return n;
}

/* claimed keys: [user, dev, key, sig, clen] + canonical JSON */
typedef struct {
    char user[MX_ID_MAX], dev[DEV_ID_MAX];
    uint8_t key[32], sig[64];
    bool has_sig;
    uint16_t clen;
} crec_t;

static bool share_find(const char *user, const char *dev, srec_t *out_rec)
{
    vfile_t *f = vf_open(SHARE, "r");
    bool found = false;
    while (!found && f && vf_read(f, out_rec, sizeof *out_rec) == (int)sizeof *out_rec)
        found = !strcmp(out_rec->user, user) && !strcmp(out_rec->dev, dev);
    if (f)
        vf_close(f);
    return found;
}

/* one claimed key: its signature checked, then a new Olm session */
static void sp_session_step(void)
{
    vfile_t *f = vf_open(CLAIMED, "r");
    crec_t c;
    if (!f || vf_seek(f, sp.sess_off) != 0 || vf_read(f, &c, sizeof c) != (int)sizeof c || c.clen > ABUF_SIZE ||
        vf_read(f, abuf, c.clen) != (int)c.clen) {
        if (f)
            vf_close(f);
        vfs_remove(CLAIMED);
        sp.claim_off = sp.claim_end;
        sp.ph = SP_CLAIM;
        return;
    }
    sp.sess_off = vf_tell(f);
    vf_close(f);
    srec_t r;
    if (!c.has_sig || !share_find(c.user, c.dev, &r) || crypto_ed25519_check(c.sig, r.ed, abuf, c.clen) != 0) {
        sys_log("matrix: the one-time key claimed for %s %s was not signed by it", c.user, c.dev);
        return;
    }
    uint8_t rnd[64];
    sys_random(rnd, sizeof rnd);
    olm_outbound(&os.s, A.id_sk, r.curve, c.key, rnd);
    wipe(rnd, sizeof rnd);
    olm_save_new(r.curve);
    wipe(&os, sizeof os);
}

/* the next device to send the key to (one with an Olm session), into sp.cur */
static void sp_share_next(void)
{
    vfile_t *f = vf_open(SHARE, "r");
    if (f)
        vf_seek(f, sp.share_off);
    while (f && vf_read(f, &sp.cur, sizeof sp.cur) == (int)sizeof sp.cur) {
        sp.share_off = vf_tell(f);
        if (olm_have(sp.cur.curve)) {
            vf_close(f);
            sp.ph = SP_SHARE_REQ;
            return;
        }
        sp.unreachable++;
    }
    if (f)
        vf_close(f);
    vfs_remove(SHARE);
    if (sp.unreachable)
        mxi_info(sp.room, "-- %d device%s could not be given the key to read this (no keys on the server)",
                 sp.unreachable, sp.unreachable == 1 ? "" : "s");
    mark_checked(sp.room);
    sp.ph = SP_READY;
}

static int prepare(const char *room);

/* a message waits while its room's key is shared, but not for ever */
int e2e_prepare(const char *room)
{
    static bool waiting;
    static uint32_t since;
    int r = prepare(room);
    if (r != E2E_WAIT) {
        waiting = false;
        return r;
    }
    if (!waiting) {
        waiting = true;
        since = sys_ms();
    } else if (sys_ms() - since > PREPARE_MS) {
        waiting = false;
        mxi_info(room, "-- not sent: the room's key could not be shared with its members' devices in time");
        if (sp.mf)
            vf_close(sp.mf);
        sp.mf = NULL;
        sp.ph = SP_IDLE;               /* what was shared stays shared: sending again carries on */
        return E2E_FAIL;
    }
    return E2E_WAIT;
}

static int prepare(const char *room)
{
    if (!running)
        return E2E_FAIL;
    if (!have_account || keys_refused) {
        mxi_info(room, "-- not sent: encryption is not available (%s)",
                 keys_refused ? "the server refused this device's keys" : "this device's keys could not be saved");
        return E2E_FAIL;
    }
    if (need_device || !A.uploaded)
        return E2E_WAIT;               /* this device's keys are still being set up */
    if (sp.ph != SP_IDLE && strcmp(sp.room, room)) {
        if (sp.mf)
            vf_close(sp.mf);
        sp.mf = NULL;
        sp.ph = SP_IDLE;
    }
    switch (sp.ph) {
    case SP_IDLE:
        str_copy(sp.room, room, sizeof sp.room);
        if (in_set(checked, nchecked, fnv(room)) && out_load(room) && !out_expired())
            return E2E_READY;
        sp.ph = SP_MEMBERS;
        sp.rounds = 0;
        return E2E_WAIT;
    case SP_READY:
        sp.ph = SP_IDLE;
        return E2E_READY;
    case SP_FAIL:
        sp.ph = SP_IDLE;
        return E2E_FAIL;
    default:
        return E2E_WAIT;
    }
}

const char *e2e_encrypt(const char *room, const char *type, const char *content_json)
{
    if (!out_load(room))
        return NULL;
    out_t o;
    o_init(&o, (char *)abuf + 16, PLAIN_MAX);
    o_str(&o, "{\"type\":");
    o_quote(&o, type);
    o_str(&o, ",\"content\":");
    o_str(&o, content_json);
    o_str(&o, ",\"room_id\":");
    o_quote(&o, room);
    o_str(&o, "}");
    if (o.over) {
        mxi_info(room, "-- not sent: too long to encrypt");
        return NULL;
    }
    size_t ctl = megolm_encrypt(&ob.o, abuf + 16, o.len, abuf, 1700);
    ob.sent++;
    if (!ctl || !out_save()) {
        out_loaded = false;            /* reload: the saved state is the truth */
        mxi_info(room, "-- not sent: could not save the room's key");
        return NULL;
    }
    out_t b;
    o_init(&b, (char *)abuf + 1700, sizeof abuf - 1700);
    o_str(&b, "{\"algorithm\":\"" ALG_MEGOLM "\",\"sender_key\":");
    o_quote(&b, id_b64);
    o_str(&b, ",\"ciphertext\":\"");
    o_b64(&b, abuf, ctl);
    o_str(&b, "\",\"session_id\":");
    o_quote(&b, ob.sid);
    o_str(&b, ",\"device_id\":");
    o_quote(&b, A.device);
    o_str(&b, "}");
    if (b.over) {
        mxi_info(room, "-- not sent: too long to encrypt");
        return NULL;
    }
    return b.p;
}

/* ---------- recovery key: cross-signing this device, the key backup ---------- */

/* requests, except RC_FINAL (our keys being checked, then rc_final) */
enum { RC_IDLE, RC_DEFAULT, RC_KEYINFO, RC_SSK, RC_BACKUPKEY, RC_QUERY, RC_FINAL, RC_SIGN, RC_VERSION };

static struct {
    int step;
    uint8_t key[32];
    char key_id[80];
    uint8_t ssk_sk[64], ssk_pk[32];
    uint8_t bk_sk[32];
    bool has_bk;
    char f_key[80], f_alg[64], f_iv[48], f_mac[64], f_ct[200];
} rc;

static void rc_end(void) { wipe(&rc, sizeof rc); }

static void rc_fail(const char *why)
{
    mxi_info(NULL, "-- recovery key: %s", why);
    rc_end();
}

/* a secret from the account data just read (f_iv, f_ct, f_mac), decrypted: its 32-byte key */
static bool rc_secret(const char *name, uint8_t out32[32])
{
    uint8_t iv[16], mac[32], ct[160];
    long n = base64_decode(rc.f_ct, strlen(rc.f_ct), ct, sizeof ct - 1);
    bool ok = unb64(rc.f_iv, iv, 16) && unb64(rc.f_mac, mac, 32) && n > 0 &&
              ssss_decrypt(rc.key, name, iv, ct, (size_t)n, mac) >= 0;
    if (ok) {
        ct[n] = 0;
        ok = unb64((char *)ct, out32, 32);
    }
    wipe(ct, sizeof ct);
    return ok;
}

/* the query of our own keys is checked: the self-signing key from secret storage must be the one the
 * server has, signed by our master key */
static void rc_final(void)
{
    devhdr_t h;
    vfile_t *f = dev_open(A.user, &h);
    if (f)
        vf_close(f);
    if (!f || !h.has_master || !h.ssk_ok || memcmp(h.ssk, rc.ssk_pk, 32)) {
        rc_fail("the cross-signing keys on the server do not match it");
        return;
    }
    memcpy(A.master_pk, h.master, 32);
    rc.step = RC_SIGN;
}

/* ---------- this device's keys on the server ---------- */

static size_t sign_b64(const char *msg, size_t n, const uint8_t sk[64], char *out, size_t cap)
{
    uint8_t sig[64];
    crypto_ed25519_sign(sig, sk, (const uint8_t *)msg, n);
    return b64u_encode(sig, 64, out, cap);
}

static void o_keyid(out_t *o, const char *alg, const char *id)
{
    char k[DEV_ID_MAX + 20];
    snprintf(k, sizeof k, "%s:%s", alg, id);
    o_quote(o, k);
}

/* the device keys; sigs: the "signatures" object's content for our user, or NULL (canonical, to sign) */
static void device_keys(out_t *o, const char *sigs)
{
    o_str(o, "{\"algorithms\":[\"" ALG_OLM "\",\"" ALG_MEGOLM "\"],\"device_id\":");
    o_quote(o, A.device);
    o_str(o, ",\"keys\":{");
    o_keyid(o, "curve25519", A.device);
    o_str(o, ":");
    o_quote(o, id_b64);
    o_str(o, ",");
    o_keyid(o, "ed25519", A.device);
    o_str(o, ":");
    o_quote(o, ed_b64);
    o_str(o, "}");
    if (sigs) {
        o_str(o, ",\"signatures\":{");
        o_quote(o, A.user);
        o_str(o, ":{");
        o_str(o, sigs);
        o_str(o, "}}");
    }
    o_str(o, ",\"user_id\":");
    o_quote(o, A.user);
    o_str(o, "}");
}

/* "ed25519:DEVICE":"signature" for the canonical device keys */
static void device_self_sig(char *out, size_t cap)
{
    char canon[700], sig[100];
    out_t c;
    o_init(&c, canon, sizeof canon);
    device_keys(&c, NULL);
    sign_b64(canon, c.len, A.ed_sk, sig, sizeof sig);
    out_t s;
    o_init(&s, out, cap);
    o_keyid(&s, "ed25519", A.device);
    o_str(&s, ":");
    o_quote(&s, sig);
}

/* "signed_curve25519:ID":{"fallback":true,"key":"...","signatures":{...}} */
static void signed_key(out_t *o, uint32_t id, const uint8_t pk[32], bool fallback)
{
    uint8_t idb[4] = {(uint8_t)(id >> 24), (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id};
    char kid[16], key[48], canon[120], sig[100];
    b64u_encode(idb, 4, kid, sizeof kid);
    b64u_encode(pk, 32, key, sizeof key);
    snprintf(canon, sizeof canon, "{%s\"key\":\"%s\"}", fallback ? "\"fallback\":true," : "", key);
    sign_b64(canon, strlen(canon), A.ed_sk, sig, sizeof sig);
    o_keyid(o, "signed_curve25519", kid);
    o_fmt(o, ":{%s\"key\":\"%s\",\"signatures\":{", fallback ? "\"fallback\":true," : "", key);
    o_quote(o, A.user);
    o_str(o, ":{");
    o_keyid(o, "ed25519", A.device);
    o_fmt(o, ":\"%s\"}}}", sig);
}

static void new_fallback(void)
{
    if (A.fb_id) {
        memcpy(A.old_fb_sk, A.fb_sk, 32);
        memcpy(A.old_fb_pk, A.fb_pk, 32);
        A.has_old_fb = true;
    }
    sys_random(A.fb_sk, 32);
    crypto_x25519_public_key(A.fb_pk, A.fb_sk);
    A.fb_id = A.key_id++;
    A.fb_pending = true;
    fb_needed = false;
    save_account();
}

static bool upload_otks;               /* the upload in flight has one-time keys */

static void build_keys_upload(out_t *o)
{
    if (!A.fb_id || (fb_needed && !A.fb_pending))
        new_fallback();
    o_str(o, "{");
    if (!A.uploaded) {
        char sig[200];
        device_self_sig(sig, sizeof sig);
        o_str(o, "\"device_keys\":");
        device_keys(o, sig);
        upload_otks = false;
    } else {
        o_str(o, "\"one_time_keys\":{");
        for (int i = 0; i < OTK_BATCH; i++) {
            otk_t k;
            k.id = A.key_id++;
            sys_random(k.sk, 32);
            crypto_x25519_public_key(k.pk, k.sk);
            otk_add(&k);
            if (i)
                o_str(o, ",");
            signed_key(o, k.id, k.pk, false);
            wipe(&k, sizeof k);
        }
        o_str(o, "}");
        save_account();
        upload_otks = true;
    }
    uploading_fb = A.fb_pending;
    if (A.fb_pending) {
        o_str(o, ",\"fallback_keys\":{");
        signed_key(o, A.fb_id, A.fb_pk, true);
        o_str(o, "}");
    }
    o_str(o, "}");
}

/* ---------- the key backup ---------- */

static bool fetch_have;                /* is there a pending session to ask the backup for? */
static char fetch_room[MX_ID_MAX], fetch_sid[48];
static struct {
    uint8_t eph[32], mac[8];
    long ctlen;
    char version[40], alg[64], pub[48];
} bk;

static int uploads_have = -1;          /* is UPLOADS non-empty? (cached; -1 unknown) */

static bool backup_ready(void) { return have_account && A.has_backup && backup_checked && *backup_version; }

static void upload_queue(const char *room, const char *sid)
{
    if (!backup_ready())
        return;
    char line[MX_ID_MAX + 60];
    snprintf(line, sizeof line, "%s\t%s\n", room, sid);
    if (file_size(UPLOADS) + (long)strlen(line) > UPLOADS_MAX)
        return;
    vfile_t *f = vf_open(UPLOADS, "a");
    if (f) {
        vf_printf(f, "%s", line);
        vf_close(f);
    }
    uploads_have = -1;
}

static bool uploads_waiting(void)
{
    if (uploads_have < 0)
        uploads_have = file_size(UPLOADS) > 0;
    return uploads_have > 0;
}

static bool upload_next(char *room, char *sid)
{
    vfile_t *f = vf_open(UPLOADS, "r");
    char line[MX_ID_MAX + 60];
    bool ok = f && vf_gets(f, line, sizeof line) >= 0;
    if (f)
        vf_close(f);
    char *tab = ok ? strchr(line, '\t') : NULL;
    if (!tab)
        return false;
    *tab = 0;
    str_copy(room, line, MX_ID_MAX);
    str_copy(sid, tab + 1, 48);
    return true;
}

static void upload_pop(void)
{
    long n = vfs_read_all(UPLOADS, abuf, sizeof abuf - 1);
    char *nl = n > 0 ? memchr(abuf, '\n', (size_t)n) : NULL;
    if (!nl || nl + 1 >= (char *)abuf + n)
        vfs_remove(UPLOADS);
    else
        vfs_write_all(UPLOADS, nl + 1, (size_t)((char *)abuf + n - (nl + 1)));
    uploads_have = -1;
}

static bool fetch_candidate(void)
{
    if (!fetch_known) {
        fetch_have = pending_fetch_candidate(fetch_room, fetch_sid);
        fetch_known = true;
    }
    return fetch_have;
}

/* ---------- requests ---------- */

enum { J_NONE, J_WHOAMI, J_KEYS, J_MEMBERS, J_QUERY, J_CLAIM, J_SHARE, J_RECOVERY, J_BVERSION, J_BFETCH, J_BUPLOAD };

static int inflight;                   /* the job whose request is out */
static bool bg_waiting(void) { return bg_wait_until && (int32_t)(sys_ms() - bg_wait_until) < 0; }

static int next_job(void)
{
    if (!running || fin.active)
        return J_NONE;
    if (need_device)
        return J_WHOAMI;
    if (!have_account)
        return J_NONE;
    if (!A.uploaded)
        return bg_waiting() ? J_NONE : J_KEYS;
    switch (sp.ph) {                   /* a message is waiting for these */
    case SP_MEMBERS: return J_MEMBERS;
    case SP_QUERY_REQ: return J_QUERY;
    case SP_CLAIM_REQ: return J_CLAIM;
    case SP_SHARE_REQ: return J_SHARE;
    default: break;
    }
    if (rc.step && rc.step != RC_FINAL)
        return J_RECOVERY;
    if (bg_waiting())
        return J_NONE;
    if ((otk_count >= 0 && otk_count < OTK_KEEP) || fb_needed || A.fb_pending)
        return J_KEYS;
    if (A.has_backup && !backup_checked)
        return J_BVERSION;
    if (backup_ready() && fetch_candidate())
        return J_BFETCH;
    if (backup_ready() && uploads_waiting())
        return J_BUPLOAD;
    return J_NONE;
}

static void put_account_data_path(const char *type)
{
    mxi_start("GET");
    mxi_add("/_matrix/client/v3/user/");
    mxi_add_enc(A.user);
    mxi_add("/account_data/");
    mxi_add_enc(type);
}

static void txn_id(char *out, size_t n)
{
    uint8_t r[8];
    sys_random(r, sizeof r);
    snprintf(out, n, "pce%02x%02x%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
}

/* the m.room_key for sp.cur, Olm-encrypted, as a /sendToDevice body (in abuf); NULL if it failed */
static const char *build_share(void)
{
    srec_t *r = &sp.cur;
    if (!out_load(sp.room) || !olm_load(r->curve, 0))
        return NULL;
    uint8_t skey[229];
    megolm_session_key(&ob.o, skey);
    out_t p;
    o_init(&p, (char *)abuf, 1000);
    o_str(&p, "{\"type\":\"m.room_key\",\"content\":{\"algorithm\":\"" ALG_MEGOLM "\",\"room_id\":");
    o_quote(&p, sp.room);
    o_str(&p, ",\"session_id\":");
    o_quote(&p, ob.sid);
    o_str(&p, ",\"session_key\":\"");
    o_b64(&p, skey, sizeof skey);
    o_str(&p, "\"},\"sender\":");
    o_quote(&p, A.user);
    o_str(&p, ",\"sender_device\":");
    o_quote(&p, A.device);
    o_str(&p, ",\"keys\":{\"ed25519\":");
    o_quote(&p, ed_b64);
    o_str(&p, "},\"recipient\":");
    o_quote(&p, r->user);
    o_str(&p, ",\"recipient_keys\":{\"ed25519\":\"");
    o_b64(&p, r->ed, 32);
    o_str(&p, "\"}}");
    wipe(skey, sizeof skey);
    uint8_t rnd[32];
    sys_random(rnd, sizeof rnd);
    int type = 0;
    size_t n = p.over ? 0 : olm_encrypt(&os.s, A.id_pk, abuf, p.len, rnd, abuf + 1000, 1250, &type);
    wipe(abuf, 1000);
    wipe(rnd, sizeof rnd);
    if (!n || !olm_save(r->curve, 0)) {
        wipe(&os, sizeof os);
        return NULL;
    }
    wipe(&os, sizeof os);
    out_t b;
    o_init(&b, (char *)abuf + 2250, sizeof abuf - 2250);
    o_str(&b, "{\"messages\":{");
    o_quote(&b, r->user);
    o_str(&b, ":{");
    o_quote(&b, r->dev);
    o_str(&b, ":{\"algorithm\":\"" ALG_OLM "\",\"sender_key\":");
    o_quote(&b, id_b64);
    o_str(&b, ",\"ciphertext\":{\"");
    o_b64(&b, r->curve, 32);
    o_fmt(&b, "\":{\"type\":%d,\"body\":\"", type);
    o_b64(&b, abuf + 1000, n);
    o_str(&b, "\"}}}}}}");
    return b.over ? NULL : b.p;
}

/* the backup upload of the first session in UPLOADS (in abuf); NULL if it cannot be (then it is dropped) */
static const char *build_backup_put(const char *room, const char *sid)
{
    if (!in_load(room, sid))
        return NULL;
    uint8_t ex[165];
    megolm_export(&inb.first, inb.sign_pk, ex);
    out_t p;
    o_init(&p, (char *)abuf, 800);
    o_str(&p, "{\"algorithm\":\"" ALG_MEGOLM "\",\"sender_key\":\"");
    o_b64(&p, inb.sender_key, 32);
    o_str(&p, "\",\"session_key\":\"");
    o_b64(&p, ex, sizeof ex);
    o_str(&p, "\",\"sender_claimed_keys\":{\"ed25519\":\"");
    o_b64(&p, inb.claimed_ed, 32);
    o_str(&p, "\"},\"forwarding_curve25519_key_chain\":[]}");
    wipe(ex, sizeof ex);
    uint8_t pub[32], rnd[32], eph[32], mac[8];
    crypto_x25519_public_key(pub, A.backup_sk);
    sys_random(rnd, sizeof rnd);
    size_t n = p.over ? 0 : pk_encrypt(pub, rnd, abuf, p.len, 900, eph, mac);
    wipe(rnd, sizeof rnd);
    bool mine = !strcmp(inb.sender, A.user);
    uint32_t first = inb.first.counter;
    wipe(&inb, sizeof inb);
    if (!n)
        return NULL;
    out_t b;
    o_init(&b, (char *)abuf + 1000, sizeof abuf - 1000);
    o_fmt(&b, "{\"first_message_index\":%lu,\"forwarded_count\":0,\"is_verified\":%s,\"session_data\":{\"ephemeral\":\"",
          (unsigned long)first, mine ? "true" : "false");
    o_b64(&b, eph, 32);
    o_str(&b, "\",\"ciphertext\":\"");
    o_b64(&b, abuf, n);
    o_str(&b, "\",\"mac\":\"");
    o_b64(&b, mac, 8);
    o_str(&b, "\"}}");
    return b.over ? NULL : b.p;
}

static canon_t cc;                     /* the object being collected from an answer */
static vfile_t *qf;                    /* QUERY or CLAIMED, while an answer is read */
static char cc_kind;                   /* D M S (query), K (claimed key), 0 none */
static char whoami_device[DEV_ID_MAX];
static bool failures;                  /* the answer listed failures */

static void begin_answer(void)
{
    memset(&bk, 0, sizeof bk);
    cc_kind = 0;
    failures = false;
    whoami_device[0] = 0;
    rc.f_key[0] = rc.f_alg[0] = rc.f_iv[0] = rc.f_mac[0] = rc.f_ct[0] = 0;
}

void e2e_request(void)
{
    int job = next_job();
    inflight = job;
    begin_answer();
    char t[60];
    out_t o;
    switch (job) {
    case J_WHOAMI:
        mxi_start("GET");
        mxi_add("/_matrix/client/v3/account/whoami");
        mxi_send(NULL);
        return;
    case J_KEYS:
        o_init(&o, (char *)abuf, sizeof abuf);
        build_keys_upload(&o);
        mxi_start("POST");
        mxi_add("/_matrix/client/v3/keys/upload");
        mxi_send(o.over ? "" : o.p);
        return;
    case J_MEMBERS:
        sp.members = 0;
        sp.too_many = false;
        sp.mf = vf_open(MEMBERS, "w");
        mxi_start("GET");
        mxi_add("/_matrix/client/v3/rooms/");
        mxi_add_enc(sp.room);
        mxi_add("/members?not_membership=leave");
        mxi_send(NULL);
        return;
    case J_QUERY:
    case J_RECOVERY:
        if (job == J_RECOVERY && rc.step != RC_QUERY)
            break;
        if (job == J_RECOVERY) {
            str_copy(qusers[0], A.user, sizeof qusers[0]);
            nqusers = 1;
        }
        o_init(&o, (char *)abuf + 3000, sizeof abuf - 3000);
        o_str(&o, "{\"device_keys\":{");
        for (int i = 0; i < nqusers; i++) {
            if (i)
                o_str(&o, ",");
            o_quote(&o, qusers[i]);
            o_str(&o, ":[]");
        }
        o_str(&o, "}}");
        qf = vf_open(QUERY, "w");
        mxi_start("POST");
        mxi_add("/_matrix/client/v3/keys/query");
        mxi_send(o.over ? "" : o.p);
        return;
    case J_CLAIM:
        o_init(&o, (char *)abuf + 2400, sizeof abuf - 2400);
        claim_batch(&o);
        qf = vf_open(CLAIMED, "w");
        mxi_start("POST");
        mxi_add("/_matrix/client/v3/keys/claim");
        mxi_send(o.over ? "" : o.p);
        return;
    case J_SHARE: {
        const char *body = build_share();
        if (!body) {
            inflight = J_NONE;
            sp_fail("could not encrypt the room's key for a device");
            return;
        }
        txn_id(t, sizeof t);
        mxi_start("PUT");
        mxi_add("/_matrix/client/v3/sendToDevice/m.room.encrypted/");
        mxi_add(t);
        mxi_send(body);
        return;
    }
    case J_BVERSION:
        mxi_start("GET");
        mxi_add("/_matrix/client/v3/room_keys/version");
        mxi_send(NULL);
        return;
    case J_BFETCH:
        mxi_start("GET");
        mxi_add("/_matrix/client/v3/room_keys/keys/");
        mxi_add_enc(fetch_room);
        mxi_add("/");
        mxi_add_enc(fetch_sid);
        mxi_add("?version=");
        mxi_add_enc(backup_version);
        mxi_send(NULL);
        return;
    case J_BUPLOAD: {
        char room[MX_ID_MAX], sid[48];
        const char *body = upload_next(room, sid) ? build_backup_put(room, sid) : NULL;
        if (!body) {
            inflight = J_NONE;
            upload_pop();
            return;
        }
        mxi_start("PUT");
        mxi_add("/_matrix/client/v3/room_keys/keys/");
        mxi_add_enc(room);
        mxi_add("/");
        mxi_add_enc(sid);
        mxi_add("?version=");
        mxi_add_enc(backup_version);
        mxi_send(body);
        return;
    }
    default:
        inflight = J_NONE;
        return;
    }
    /* the recovery steps */
    switch (rc.step) {
    case RC_DEFAULT: put_account_data_path("m.secret_storage.default_key"); break;
    case RC_KEYINFO: {
        char type[120];
        snprintf(type, sizeof type, "m.secret_storage.key.%s", rc.key_id);
        put_account_data_path(type);
        break;
    }
    case RC_SSK: put_account_data_path("m.cross_signing.self_signing"); break;
    case RC_BACKUPKEY: put_account_data_path("m.megolm_backup.v1"); break;
    case RC_SIGN: {
        char sigs[400], sig[100], canon[700];
        out_t c;
        o_init(&c, canon, sizeof canon);
        device_keys(&c, NULL);
        sign_b64(canon, c.len, rc.ssk_sk, sig, sizeof sig);
        device_self_sig(sigs, sizeof sigs);
        out_t sg;
        o_init(&sg, sigs + strlen(sigs), sizeof sigs - strlen(sigs));
        o_str(&sg, ",");
        char kid[64];
        b64u_encode(rc.ssk_pk, 32, kid, sizeof kid);
        o_keyid(&sg, "ed25519", kid);
        o_str(&sg, ":");
        o_quote(&sg, sig);
        o_init(&o, (char *)abuf, sizeof abuf);
        o_str(&o, "{");
        o_quote(&o, A.user);
        o_str(&o, ":{");
        o_quote(&o, A.device);
        o_str(&o, ":");
        device_keys(&o, sigs);
        o_str(&o, "}}");
        mxi_start("POST");
        mxi_add("/_matrix/client/v3/keys/signatures/upload");
        mxi_send(o.over ? "" : o.p);
        return;
    }
    case RC_VERSION:
        mxi_start("GET");
        mxi_add("/_matrix/client/v3/room_keys/version");
        break;
    default:
        inflight = J_NONE;
        return;
    }
    mxi_send(NULL);
}

/* ---------- answers ---------- */

static void record_collected(json_t *j)
{
    char *canon = (char *)abuf + CANON_BUF;    /* abuf: the entries below, the canonical JSON above */
    if (!qf || cc.bad)
        return;
    size_t clen = c_canonical(&cc, canon, ABUF_SIZE - CANON_BUF);
    if (!clen)
        return;
    if (cc_kind == 'K') {              /* a claimed one-time key */
        crec_t c;
        memset(&c, 0, sizeof c);
        str_copy(c.user, json_key(j, 1), sizeof c.user);
        str_copy(c.dev, json_key(j, 2), sizeof c.dev);
        char v[64], kid[DEV_ID_MAX + 10];
        if (!c_get(&cc, "key", v, sizeof v) || !unb64(v, c.key, 32))
            return;
        sig_t sg[3];
        int n = c_sigs(&cc, c.user, sg, 3);
        snprintf(kid, sizeof kid, "ed25519:%s", c.dev);
        for (int i = 0; i < n; i++)
            if (!strcmp(sg[i].keyid, kid)) {
                memcpy(c.sig, sg[i].sig, 64);
                c.has_sig = true;
            }
        c.clen = (uint16_t)clen;
        vf_write(qf, &c, sizeof c);
        vf_write(qf, canon, clen);
        return;
    }
    memset(&qr, 0, sizeof qr);
    qr.kind = cc_kind;
    str_copy(qr.user, json_key(j, 1), sizeof qr.user);
    char v[100], path[DEV_ID_MAX + 40];
    if (!c_get(&cc, "user_id", v, sizeof v) || strcmp(v, qr.user))
        return;
    if (cc_kind == 'D') {
        str_copy(qr.dev, json_key(j, 2), sizeof qr.dev);
        if (!c_get(&cc, "device_id", v, sizeof v) || strcmp(v, qr.dev))
            return;
        snprintf(path, sizeof path, "keys%ced25519:%s", SEP, qr.dev);
        if (!c_get(&cc, path, v, sizeof v) || !unb64(v, qr.key, 32))
            return;
        snprintf(path, sizeof path, "keys%ccurve25519:%s", SEP, qr.dev);
        if (!c_get(&cc, path, v, sizeof v) || !unb64(v, qr.curve, 32))
            return;
    } else if (!c_has_usage(&cc, cc_kind == 'M' ? "master" : "self_signing") || !c_first_key(&cc, qr.key))
        return;
    qr.nsig = (uint8_t)c_sigs(&cc, qr.user, qr.sig, 3);
    qr.clen = (uint16_t)clen;
    vf_write(qf, &qr, sizeof qr);
    vf_write(qf, canon, clen);
}

void e2e_open(json_t *j, bool array)
{
    const char *k0 = json_key(j, 0);
    if ((inflight == J_QUERY || (inflight == J_RECOVERY && rc.step == RC_QUERY)) && !array) {
        if (j->depth == 4 && !strcmp(k0, "device_keys")) {
            c_begin(&cc, abuf, CANON_BUF, 4);
            cc_kind = 'D';
            return;
        }
        if (j->depth == 3 && (!strcmp(k0, "master_keys") || !strcmp(k0, "self_signing_keys"))) {
            c_begin(&cc, abuf, CANON_BUF, 3);
            cc_kind = *k0 == 'm' ? 'M' : 'S';
            return;
        }
    }
    if (inflight == J_CLAIM && !array && j->depth == 5 && !strcmp(k0, "one_time_keys")) {
        c_begin(&cc, abuf, CANON_BUF, 5);
        cc_kind = 'K';
        return;
    }
    if (cc_kind && j->depth > cc.base)
        c_open(&cc, j, array);
}

void e2e_close(json_t *j, bool array)
{
    (void)array;
    if (cc_kind && j->depth == cc.base) {
        record_collected(j);
        cc_kind = 0;
        return;
    }
    if (inflight == J_MEMBERS && j->depth == 3 && !strcmp(json_key(j, 0), "chunk")) {
        /* one m.room.member event read: its fields were kept in rc.f_* (not otherwise in use) */
        if (!strcmp(rc.f_alg, "m.room.member") && (!strcmp(rc.f_iv, "join") || !strcmp(rc.f_iv, "invite")) &&
            *rc.f_key && sp.mf) {
            if (++sp.members > MAX_MEMBERS)
                sp.too_many = true;
            else
                vf_printf(sp.mf, "%s\n", rc.f_key);
        }
        rc.f_alg[0] = rc.f_iv[0] = rc.f_key[0] = 0;
    }
}

void e2e_value(json_t *j, json_type_t t, const char *v, size_t n)
{
    (void)n;
    if (cc_kind) {
        c_value(&cc, j, t, v, n);
        return;
    }
    const char *k0 = json_key(j, 0), *k1 = json_key(j, 1), *k2 = json_key(j, 2);
    switch (inflight) {
    case J_WHOAMI:
        if (j->depth == 1 && !strcmp(k0, "device_id"))
            str_copy(whoami_device, v, sizeof whoami_device);
        break;
    case J_KEYS:
        if (j->depth == 2 && !strcmp(k0, "one_time_key_counts") && !strcmp(k1, "signed_curve25519"))
            otk_count = atoi(v);
        break;
    case J_MEMBERS:
        if (j->depth == 3 && !strcmp(k0, "chunk")) {
            if (!strcmp(k2, "type"))
                str_copy(rc.f_alg, v, sizeof rc.f_alg);
            else if (!strcmp(k2, "state_key"))
                str_copy(rc.f_key, v, sizeof rc.f_key);
        } else if (j->depth == 4 && !strcmp(k0, "chunk") && !strcmp(k2, "content") && !strcmp(json_key(j, 3), "membership"))
            str_copy(rc.f_iv, v, sizeof rc.f_iv);
        break;
    case J_RECOVERY:
        if (rc.step == RC_SIGN) {
            if (j->depth >= 2 && !strcmp(k0, "failures"))
                failures = true;
        } else if (rc.step == RC_DEFAULT) {
            if (j->depth == 1 && !strcmp(k0, "key"))
                str_copy(rc.f_key, v, sizeof rc.f_key);
        } else if (rc.step == RC_KEYINFO) {
            if (j->depth == 1 && !strcmp(k0, "algorithm"))
                str_copy(rc.f_alg, v, sizeof rc.f_alg);
            else if (j->depth == 1 && !strcmp(k0, "iv"))
                str_copy(rc.f_iv, v, sizeof rc.f_iv);
            else if (j->depth == 1 && !strcmp(k0, "mac"))
                str_copy(rc.f_mac, v, sizeof rc.f_mac);
        } else if (rc.step == RC_SSK || rc.step == RC_BACKUPKEY) {
            if (j->depth == 3 && !strcmp(k0, "encrypted") && !strcmp(k1, rc.key_id)) {
                if (!strcmp(k2, "iv"))
                    str_copy(rc.f_iv, v, sizeof rc.f_iv);
                else if (!strcmp(k2, "mac"))
                    str_copy(rc.f_mac, v, sizeof rc.f_mac);
                else if (!strcmp(k2, "ciphertext"))
                    str_copy(rc.f_ct, v, sizeof rc.f_ct);
            }
        } else if (rc.step == RC_VERSION)
            goto version;
        break;
    case J_BVERSION:
    version:
        if (j->depth == 1 && !strcmp(k0, "version"))
            str_copy(bk.version, v, sizeof bk.version);
        else if (j->depth == 1 && !strcmp(k0, "algorithm"))
            str_copy(bk.alg, v, sizeof bk.alg);
        else if (j->depth == 2 && !strcmp(k0, "auth_data") && !strcmp(k1, "public_key"))
            str_copy(bk.pub, v, sizeof bk.pub);
        break;
    case J_BFETCH:
        if (j->depth == 2 && !strcmp(k0, "session_data")) {
            if (!strcmp(k1, "ephemeral"))
                unb64(v, bk.eph, 32);
            else if (!strcmp(k1, "mac"))
                unb64(v, bk.mac, 8);
            else if (!strcmp(k1, "ciphertext"))
                bk.ctlen = j->val_cut ? -1 : base64_decode(v, strlen(v), abuf, sizeof abuf);
        }
        break;
    default:
        break;
    }
}

/* the backup's session data, decrypted (in abuf): import it */
static struct {
    char alg[48], sender_key[48], claimed[48];
    uint8_t key[170];
    long klen;
} bs;

static void bs_value(json_t *j, json_type_t t, const char *v, size_t n)
{
    (void)t;
    (void)n;
    const char *k0 = json_key(j, 0);
    if (j->depth == 1 && !strcmp(k0, "algorithm"))
        str_copy(bs.alg, v, sizeof bs.alg);
    else if (j->depth == 1 && !strcmp(k0, "sender_key"))
        str_copy(bs.sender_key, v, sizeof bs.sender_key);
    else if (j->depth == 1 && !strcmp(k0, "session_key"))
        bs.klen = base64_decode(v, strlen(v), bs.key, sizeof bs.key);
    else if (j->depth == 2 && !strcmp(k0, "sender_claimed_keys") && !strcmp(json_key(j, 1), "ed25519"))
        str_copy(bs.claimed, v, sizeof bs.claimed);
}

static void backup_import(void)
{
    long n = bk.ctlen > 0 ? pk_decrypt(A.backup_sk, bk.eph, bk.mac, abuf, (size_t)bk.ctlen) : -1;
    memset(&bs, 0, sizeof bs);
    if (n > 0) {
        json_t *j = mxi_inner(bs_value, NULL);
        json_feed(j, (const char *)abuf, (size_t)n);
        megolm_t m;
        uint8_t spk[32], sk[32] = {0}, claimed[32] = {0};
        char sid[48];
        if (json_done(j) && !strcmp(bs.alg, ALG_MEGOLM) && bs.klen > 0 && megolm_import(bs.key, (size_t)bs.klen, &m, spk)) {
            b64u_encode(spk, 32, sid, sizeof sid);
            unb64(bs.sender_key, sk, 32);
            unb64(bs.claimed, claimed, 32);
            if (!strcmp(sid, fetch_sid))
                in_store(fetch_room, fetch_sid, "", sk, claimed, &m, spk, true);
        }
        wipe(&m, sizeof m);
    }
    wipe(abuf, sizeof abuf);
    wipe(&bs, sizeof bs);
    mark_tried(fetch_room, fetch_sid);
}

static void recovery_done(int status)
{
    switch (rc.step) {
    case RC_DEFAULT:
        if (status == 404 || !*rc.f_key) {
            rc_fail("this account has no secret storage: set up recovery in Element first");
            return;
        }
        str_copy(rc.key_id, rc.f_key, sizeof rc.key_id);
        rc.step = RC_KEYINFO;
        return;
    case RC_KEYINFO: {
        if (status != 200) {
            rc_fail("the server does not have that key's description");
            return;
        }
        if (strcmp(rc.f_alg, ALG_SSSS)) {
            rc_fail("the account's secret storage uses a method this device does not know");
            return;
        }
        uint8_t iv[16], mac[32];
        if (*rc.f_iv && *rc.f_mac &&
            (!unb64(rc.f_iv, iv, 16) || !unb64(rc.f_mac, mac, 32) || !ssss_check_key(rc.key, iv, mac))) {
            rc_fail("that is not this account's recovery key");
            return;
        }
        rc.step = RC_SSK;
        return;
    }
    case RC_SSK: {
        uint8_t seed[32];
        if (status != 200 || !rc_secret("m.cross_signing.self_signing", seed)) {
            rc_fail(status == 404 ? "cross-signing is not set up on this account: set it up in Element first"
                                  : "the self-signing key could not be read with it");
            return;
        }
        crypto_ed25519_key_pair(rc.ssk_sk, rc.ssk_pk, seed);
        rc.step = RC_BACKUPKEY;
        return;
    }
    case RC_BACKUPKEY:
        rc.has_bk = status == 200 && rc_secret("m.megolm_backup.v1", rc.bk_sk);
        rc.step = RC_QUERY;
        return;
    case RC_QUERY:
        if (qf) {
            vf_close(qf);
            qf = NULL;
        }
        if (status != 200) {
            rc_fail("the server did not list this account's keys");
            return;
        }
        rc.step = RC_FINAL;
        fin_start('R');
        return;
    case RC_SIGN:
        if (status != 200 || failures) {
            rc_fail("the server did not accept this device's signature");
            return;
        }
        rc.step = RC_VERSION;
        return;
    case RC_VERSION: {
        uint8_t pub[32], got[32];
        A.has_backup = false;
        if (rc.has_bk && status == 200 && !strcmp(bk.alg, ALG_BACKUP) && unb64(bk.pub, got, 32)) {
            crypto_x25519_public_key(pub, rc.bk_sk);
            if (!memcmp(pub, got, 32)) {
                memcpy(A.backup_sk, rc.bk_sk, 32);
                A.has_backup = true;
                str_copy(backup_version, bk.version, sizeof backup_version);
                backup_checked = true;
                fetch_known = false;
            }
        }
        A.verified = true;
        save_account();
        mxi_info(NULL, "-- this device is verified: other devices now share room keys with it");
        if (A.has_backup)
            mxi_info(NULL, "-- older messages are read from the key backup as needed");
        else
            mxi_info(NULL, "-- this account has no key backup that fits: older messages stay unreadable");
        pending_dirty = true;
        rc_end();
        return;
    }
    }
}

void e2e_done(int status)
{
    int job = inflight;
    inflight = J_NONE;
    if (qf && (job != J_RECOVERY || status < 0)) {
        vf_close(qf);
        qf = NULL;
    }
    cc_kind = 0;
    if (status < 0) {                  /* not answered; it goes again (nothing has changed) */
        if (sp.mf) {
            vf_close(sp.mf);
            sp.mf = NULL;
        }
        return;
    }
    bool ok = status == 200;
    switch (job) {
    case J_WHOAMI:
        if (ok && *whoami_device) {
            need_device = false;
            new_account(A.user[0] ? A.user : "", whoami_device);
        } else
            bg_wait_until = sys_ms() + RETRY_MS;
        break;
    case J_KEYS:
        if (ok) {
            A.uploaded = true;
            if (uploading_fb)
                A.fb_pending = false;
            save_account();
        } else if (status >= 400 && status < 500 && !upload_otks && !A.uploaded) {
            mxi_info(NULL, "-- encryption: the server refused this device's keys (%d)", status);
            keys_refused = true;
            bg_wait_until = sys_ms() + 10 * RETRY_MS;
        } else
            bg_wait_until = sys_ms() + RETRY_MS;
        break;
    case J_MEMBERS:
        if (sp.mf) {
            vf_close(sp.mf);
            sp.mf = NULL;
        }
        if (sp.ph != SP_MEMBERS)
            break;                     /* the message gave up waiting meanwhile */
        if (!ok)
            sp_fail("could not list the room's members");
        else if (sp.too_many)
            sp_fail("this room has too many members for encryption on Pico-COMP");
        else {
            sp.ph = SP_QUERY;
            sp.rounds = 0;
        }
        break;
    case J_QUERY:
        if (sp.ph != SP_QUERY_REQ)
            break;
        if (!ok)
            sp_fail("could not get the members' device keys");
        else if (++sp.rounds > MAX_MEMBERS / QUERY_USERS + 3)
            sp_fail("the members' devices could not be checked");
        else {
            sp.ph = SP_FINAL;
            fin_start('S');
        }
        break;
    case J_CLAIM:
        if (sp.ph != SP_CLAIM_REQ)
            break;
        if (!ok)
            sp_fail("could not get keys for the members' devices");
        else {
            sp.sess_off = 0;
            sp.ph = SP_SESSIONS;
        }
        break;
    case J_SHARE:
        if (ok && out_load(sp.room))
            out_mark_shared(sp.cur.curve);     /* it has the key, whatever happens to the message */
        if (sp.ph != SP_SHARE_REQ)
            break;
        if (!ok)
            sp_fail("could not send the room's key to a device");
        else
            sp.ph = SP_SHARE;
        break;
    case J_RECOVERY:
        if (!status) {
            rc_fail("the server did not answer");
            if (qf) {
                vf_close(qf);
                qf = NULL;
            }
        } else
            recovery_done(status);
        break;
    case J_BVERSION:
        if (status == 200 || status == 404) {
            uint8_t pub[32], got[32];
            crypto_x25519_public_key(pub, A.backup_sk);
            backup_checked = true;
            if (status == 200 && !strcmp(bk.alg, ALG_BACKUP) && unb64(bk.pub, got, 32) && !memcmp(pub, got, 32))
                str_copy(backup_version, bk.version, sizeof backup_version);
            else {
                A.has_backup = false;
                save_account();
                mxi_info(NULL, "-- the key backup was replaced: give the recovery key again (F9) to use it");
            }
        } else
            bg_wait_until = sys_ms() + RETRY_MS;
        break;
    case J_BFETCH:
        if (ok)
            backup_import();
        else if (status == 404)
            mark_tried(fetch_room, fetch_sid);
        else
            bg_wait_until = sys_ms() + RETRY_MS;
        break;
    case J_BUPLOAD:
        if (ok || (status >= 400 && status < 500 && status != 429))
            upload_pop();
        else
            bg_wait_until = sys_ms() + RETRY_MS;
        break;
    default:
        break;
    }
}

/* ---------- the rest of the interface ---------- */

bool e2e_wants(void) { return !inflight && next_job() != J_NONE; }

void e2e_step(void)
{
    if (!running || inflight)
        return;
    if (fin.active) {
        fin_step();
        if (!fin.active) {
            if (fin.owner == 'S' && sp.ph == SP_FINAL)
                sp.ph = SP_QUERY;
            else if (fin.owner == 'R' && rc.step == RC_FINAL)
                rc_final();
        }
        return;
    }
    switch (sp.ph) {
    case SP_QUERY: sp.ph = stale_members() ? SP_QUERY_REQ : SP_TARGETS; return;
    case SP_TARGETS: sp_targets(); return;
    case SP_CLAIM: sp.ph = claim_batch(NULL) ? SP_CLAIM_REQ : SP_SHARE; return;
    case SP_SESSIONS: sp_session_step(); return;
    case SP_SHARE: sp_share_next(); return;
    default: break;
    }
    if (pend_compact)
        pending_compact();
    else if (pending_dirty)
        pending_retry();
}

void e2e_start(const char *user, const char *device)
{
    e2e_stop();
    running = true;
    sys_random(&gen, sizeof gen);
    have_account = vfs_read_all(ACCOUNT, &A, sizeof A) == (long)sizeof A && A.magic == ACCOUNT_MAGIC &&
                   !strcmp(A.user, user) && *A.device && (!*device || !strcmp(A.device, device));
    if (have_account) {
        vfs_mkdirs(DIR "/olm");
        vfs_mkdirs(DIR "/in");
        vfs_mkdirs(DIR "/out");
        vfs_mkdirs(DIR "/dev");
        key_strings();
    } else if (*device)
        new_account(user, device);
    else {
        memset(&A, 0, sizeof A);
        str_copy(A.user, user, sizeof A.user);
        need_device = true;            /* signed in before this firmware had encryption: whoami tells */
    }
    pending_dirty = exists(PENDING);
    if (have_account && !A.verified)
        mxi_info(NULL, "-- encryption: this device is not verified yet. Give your recovery key (F9) so others share "
                       "room keys with it and older messages can be read");
}

void e2e_stop(void)
{
    running = need_device = false;
    if (sp.mf)
        vf_close(sp.mf);
    if (qf)
        vf_close(qf);
    if (fin.out)
        vfs_commit(fin.out, "", false);
    sp.mf = qf = NULL;
    memset(&sp, 0, sizeof sp);
    memset(&fin, 0, sizeof fin);
    rc_end();
    inflight = J_NONE;
    nchecked = nstale = nenc = ntried = 0;
    otk_count = -1;
    fb_needed = backup_checked = fetch_known = pend_compact = keys_refused = false;
    backup_version[0] = 0;
    bg_wait_until = 0;
    pend_off = 0;
    out_loaded = false;
    wipe(&ob, sizeof ob);
    wipe(&A, sizeof A);
    have_account = false;
    id_b64[0] = ed_b64[0] = 0;
}

void e2e_forget(void)
{
    e2e_stop();
    wipe_store();
}

bool e2e_verified(void) { return have_account && A.verified; }

void e2e_recovery_key(const char *text)
{
    if (!running || !have_account) {
        mxi_info(NULL, "-- recovery key: sign in to Matrix first");
        return;
    }
    rc_end();
    if (!recovery_key_decode(text, rc.key)) {
        mxi_info(NULL, "-- that is not a recovery key: it is 48 letters and digits, like \"EsTc 1jTN 9zyB ...\"");
        rc_end();
        return;
    }
    rc.step = RC_DEFAULT;
    mxi_info(NULL, "-- checking the recovery key");
}
