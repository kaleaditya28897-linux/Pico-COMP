/* XMODEM (see xmodem.h). */
#include <string.h>

#include "comp/sys.h"
#include "comp/util.h"
#include "comp/xmodem.h"

#define SOH 0x01
#define STX 0x02
#define EOT 0x04
#define ACK 0x06
#define NAK 0x15
#define CAN 0x18
#define SUB 0x1A

uint16_t xm_crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0;
    while (n--) {
        crc ^= (uint16_t)(*p++ << 8);
        for (int i = 0; i < 8; i++)
            crc = crc & 0x8000 ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

static void put(xmodem_t *x, uint8_t c) { x->write(&c, 1); }

static void fail(xmodem_t *x, const char *why)
{
    str_copy(x->error, why, sizeof x->error);
    x->status = XM_FAILED;
    if (x->f) {
        vf_close(x->f);
        x->f = NULL;
        if (!x->sending)
            vfs_remove(x->path);              /* no half files */
    }
}

static void finish(xmodem_t *x)
{
    x->status = XM_DONE;
    if (x->f) {
        if (vf_close(x->f) != 0 && !x->sending) {
            x->f = NULL;
            fail(x, "Could not finish writing the file");
            return;
        }
        x->f = NULL;
    }
}

bool xm_receive(xmodem_t *x, const char *path, int (*write)(const void *, size_t))
{
    memset(x, 0, sizeof *x);
    x->write = write;
    str_copy(x->path, path, sizeof x->path);
    x->f = vf_open(path, "w");
    if (!x->f)
        return false;
    x->status = XM_RUNNING;
    x->seq = 1;
    x->crc = true;
    x->waiting_start = true;
    x->started_ms = x->last_ms = sys_ms();
    put(x, 'C');                              /* ask for CRC mode */
    return true;
}

static void make_packet(xmodem_t *x)
{
    uint8_t *p = x->out;
    p[0] = SOH;
    p[1] = x->seq;
    p[2] = (uint8_t)~x->seq;
    int n = vf_read(x->f, p + 3, 128);
    if (n <= 0) {
        x->out_len = 0;                       /* end of file */
        return;
    }
    memset(p + 3 + n, SUB, (size_t)(128 - n));
    x->bytes += n;
    if (x->crc) {
        uint16_t c = xm_crc16(p + 3, 128);
        p[131] = (uint8_t)(c >> 8);
        p[132] = (uint8_t)c;
        x->out_len = 133;
    } else {
        uint8_t s = 0;
        for (int i = 0; i < 128; i++)
            s = (uint8_t)(s + p[3 + i]);
        p[131] = s;
        x->out_len = 132;
    }
}

bool xm_send(xmodem_t *x, const char *path, int (*write)(const void *, size_t))
{
    memset(x, 0, sizeof *x);
    x->write = write;
    x->sending = true;
    str_copy(x->path, path, sizeof x->path);
    x->f = vf_open(path, "r");
    if (!x->f)
        return false;
    x->status = XM_RUNNING;
    x->seq = 1;
    x->waiting_start = true;
    x->started_ms = x->last_ms = sys_ms();
    return true;
}

static void send_next(xmodem_t *x)
{
    make_packet(x);
    if (x->out_len)
        x->write(x->out, (size_t)x->out_len);
    else {
        put(x, EOT);
        x->eot_sent = true;
    }
    x->retries = 0;
    x->last_ms = sys_ms();
}

static void receive_byte(xmodem_t *x, uint8_t c)
{
    if (x->blen == 0) {
        if (c == SOH || c == STX) {
            x->blk[x->blen++] = c;
            return;
        }
        if (c == EOT) {
            put(x, ACK);
            /* strip the SUB padding of the last block: rewrite the file without trailing 0x1A */
            finish(x);
            if (x->status == XM_DONE) {
                long size = 0;
                vfile_t *f = vf_open(x->path, "r+");
                if (f) {
                    size = vf_size(f);
                    long end = size;
                    uint8_t b[128];
                    long from = size > 128 ? size - 128 : 0;
                    vf_seek(f, from);
                    int n = vf_read(f, b, (size_t)(size - from));
                    while (n > 0 && b[n - 1] == SUB) {
                        n--;
                        end--;
                    }
                    vf_close(f);
                    if (end < size)
                        vfs_truncate(x->path, end);
                    x->bytes = end;
                }
            }
            return;
        }
        if (c == CAN) {
            fail(x, "Cancelled by the other side");
            return;
        }
        return;                               /* noise between packets */
    }
    x->blk[x->blen++] = c;
    int size = x->blk[0] == STX ? 1024 : 128;
    int need = 3 + size + (x->crc ? 2 : 1);
    if (x->blen < need)
        return;
    x->blen = 0;
    x->last_ms = sys_ms();
    uint8_t seq = x->blk[1];
    bool ok = (uint8_t)~x->blk[2] == seq;
    if (ok) {
        if (x->crc) {
            uint16_t crc = xm_crc16(x->blk + 3, (size_t)size);
            ok = x->blk[3 + size] == (uint8_t)(crc >> 8) && x->blk[4 + size] == (uint8_t)crc;
        } else {
            uint8_t s = 0;
            for (int i = 0; i < size; i++)
                s = (uint8_t)(s + x->blk[3 + i]);
            ok = x->blk[3 + size] == s;
        }
    }
    if (!ok) {
        if (++x->retries > 10) {
            put(x, CAN);
            put(x, CAN);
            fail(x, "Too many errors");
            return;
        }
        put(x, NAK);
        return;
    }
    x->waiting_start = false;
    if (seq == (uint8_t)(x->seq - 1)) {       /* a repeat of the last block: our ACK was lost */
        put(x, ACK);
        return;
    }
    if (seq != x->seq) {
        put(x, CAN);
        put(x, CAN);
        fail(x, "Blocks out of order");
        return;
    }
    if (vf_write(x->f, x->blk + 3, (size_t)size) != size) {
        put(x, CAN);
        put(x, CAN);
        fail(x, "Could not write the file (card full?)");
        return;
    }
    x->bytes += size;
    x->seq++;
    x->retries = 0;
    put(x, ACK);
}

void xm_feed(xmodem_t *x, const uint8_t *data, size_t n)
{
    for (size_t i = 0; i < n && x->status == XM_RUNNING; i++) {
        uint8_t c = data[i];
        if (!x->sending) {
            receive_byte(x, c);
            continue;
        }
        if (x->waiting_start) {
            if (c == 'C' || c == NAK) {
                x->crc = c == 'C';
                x->waiting_start = false;
                send_next(x);
            } else if (c == CAN)
                fail(x, "Cancelled by the other side");
            continue;
        }
        if (c == ACK) {
            if (x->eot_sent) {
                finish(x);
                return;
            }
            x->seq++;
            send_next(x);
        } else if (c == NAK) {
            if (++x->retries > 10) {
                fail(x, "Too many errors");
                return;
            }
            if (x->eot_sent)
                put(x, EOT);
            else
                x->write(x->out, (size_t)x->out_len);
            x->last_ms = sys_ms();
        } else if (c == CAN)
            fail(x, "Cancelled by the other side");
    }
}

void xm_poll(xmodem_t *x)
{
    if (x->status != XM_RUNNING)
        return;
    uint32_t now = sys_ms();
    if (x->sending) {
        if (x->waiting_start) {
            if (now - x->started_ms > 60000)
                fail(x, "The other side never started");
            return;
        }
        if (now - x->last_ms > 10000) {       /* no answer: send again */
            if (++x->retries > 10) {
                fail(x, "No answer");
                return;
            }
            if (x->eot_sent)
                put(x, EOT);
            else
                x->write(x->out, (size_t)x->out_len);
            x->last_ms = now;
        }
        return;
    }
    if (now - x->last_ms > 3000) {
        x->last_ms = now;
        if (x->waiting_start) {
            /* after a few tries in CRC mode, fall back to checksums */
            if (++x->retries == 4)
                x->crc = false;
            if (x->retries > 20) {
                fail(x, "The other side never started");
                return;
            }
            put(x, x->crc ? 'C' : NAK);
        } else {
            x->blen = 0;
            if (++x->retries > 10) {
                fail(x, "Timed out");
                return;
            }
            put(x, NAK);
        }
    }
}

void xm_cancel(xmodem_t *x)
{
    if (x->status != XM_RUNNING)
        return;
    for (int i = 0; i < 3; i++)
        put(x, CAN);
    fail(x, "Cancelled");
}
