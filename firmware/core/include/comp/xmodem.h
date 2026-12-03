/* XMODEM file transfer (128-byte blocks, CRC-16 with checksum fallback; receives 1K blocks too).
 * Non-blocking: feed it the bytes that arrive, call xm_poll() regularly, and send what it writes. */
#ifndef COMP_XMODEM_H
#define COMP_XMODEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "comp/vfs.h"

typedef enum { XM_IDLE, XM_RUNNING, XM_DONE, XM_FAILED } xm_status_t;

typedef struct {
    bool sending, crc;
    xm_status_t status;
    vfile_t *f;
    char path[VFS_PATH_MAX];
    int (*write)(const void *buf, size_t n);   /* the transport */
    uint8_t blk[1030];
    int blen;                 /* bytes of the packet received so far */
    uint8_t seq;              /* next block number expected / being sent */
    uint32_t last_ms, started_ms;
    int retries;
    long bytes;
    bool eot_sent, waiting_start;
    uint8_t out[133];         /* the packet being sent */
    int out_len;
    char error[48];
} xmodem_t;

bool xm_receive(xmodem_t *x, const char *path, int (*write)(const void *, size_t));
bool xm_send(xmodem_t *x, const char *path, int (*write)(const void *, size_t));
void xm_feed(xmodem_t *x, const uint8_t *data, size_t n);
void xm_poll(xmodem_t *x);       /* timeouts and retries; call every 100 ms or so */
void xm_cancel(xmodem_t *x);
uint16_t xm_crc16(const uint8_t *p, size_t n);

#endif
