/* Clipboard and printing (see services.h). */
#include <stdio.h>
#include <string.h>

#include "comp/net.h"
#include "comp/services.h"
#include "comp/sys.h"
#include "comp/util.h"
#include "comp/vfs.h"

/* ---- clipboard ---- */

#define CLIP_MAX (16 * 1024)
static char clip[CLIP_MAX];
static size_t clip_len;

void clip_set(const char *text, size_t len)
{
    if (len > CLIP_MAX)
        len = CLIP_MAX;
    memcpy(clip, text, len);
    clip_len = len;
}

const char *clip_get(size_t *len)
{
    *len = clip_len;
    return clip;
}

/* ---- printing ---- */

const char *print_destination(void) { return cfg_get("printer", "serial"); }

typedef struct {
    prn_port_t port;
    vfile_t *file;
    int ok;
} prn_t;

static void out(prn_t *p, const char *s, size_t n)
{
    if (!p->ok)
        return;
    if (p->file) {
        if (vf_write(p->file, s, n) != (int)n)
            p->ok = 0;
        return;
    }
    size_t done = 0;
    uint32_t start = sys_ms();
    while (done < n) {                         /* the printer can hold us off with CTS / USB NAK */
        int w = sys_print(p->port, s + done, n - done);
        if (w < 0 || sys_ms() - start > 15000) {
            p->ok = 0;
            return;
        }
        done += (size_t)w;
    }
}

static void outs(prn_t *p, const char *s) { out(p, s, strlen(s)); }

static bool prn_open(prn_t *p, const char *title)
{
    p->ok = 1;
    p->file = NULL;
    const char *dest = print_destination();
    if (!strcmp(dest, "file")) {
        char path[VFS_PATH_MAX], name[48];
        str_copy(name, title && *title ? vfs_basename(title) : "print", sizeof name);
        snprintf(path, sizeof path, "%s/%s.prn", vfs_app_dir("print"), name);
        p->file = vf_open(path, "w");
        return p->file != NULL;
    }
    p->port = !strcmp(dest, "usb") ? PRN_USB : PRN_SERIAL;
    return true;
}

int print_raw(const char *title, const char *text, size_t len)
{
    prn_t p;
    if (!prn_open(&p, title))
        return -1;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++)
        if (i == len || text[i] == '\n') {
            out(&p, text + start, i - start);
            if (i < len)
                outs(&p, "\r\n");
            start = i + 1;
        }
    if (p.file && vf_close(p.file))
        p.ok = 0;
    return p.ok ? 1 : -1;
}

int print_text(const char *title, const char *text, size_t len)
{
    int cols = CLAMP(cfg_get_int("print_cols", 80), 20, 200);
    int lines = CLAMP(cfg_get_int("print_lines", 66), 10, 200);     /* 11 in at 6 lpi */
    int margin = CLAMP(cfg_get_int("print_margin", 3), 0, 20);
    int body = lines - 2 * margin - 2;                               /* footer and a gap */
    if (body < 4)
        body = 4;
    prn_t p;
    if (!prn_open(&p, title))
        return -1;

    int page = 0, row = 0;
    char line[256];
    size_t i = 0;
    bool started = false;
    while (i < len || !started) {
        started = true;
        if (row == 0) {
            page++;
            for (int m = 0; m < margin; m++)
                outs(&p, "\r\n");
        }
        /* next output line: up to cols characters, wrapped at a space, tabs to 4 */
        int n = 0, cut = -1;
        size_t j = i, cut_j = i;
        while (j < len && text[j] != '\n' && n < cols) {
            if (text[j] == '\t') {
                do
                    line[n++] = ' ';
                while (n % 4 && n < cols);
            } else
                line[n++] = text[j] == '\r' ? ' ' : text[j];
            if (text[j] == ' ') {
                cut = n;
                cut_j = j + 1;
            }
            j++;
        }
        if (j < len && text[j] != '\n' && cut > 0) {   /* word wrap */
            n = cut;
            j = cut_j;
        } else if (j < len && text[j] == '\n')
            j++;
        i = j;
        while (n > 0 && line[n - 1] == ' ')
            n--;
        out(&p, line, (size_t)n);
        outs(&p, "\r\n");
        row++;
        if (row >= body || i >= len) {
            /* footer at the bottom of the page */
            for (; row < body + 1; row++)
                outs(&p, "\r\n");
            char foot[128];
            snprintf(foot, sizeof foot, "%s - page %d", title && *title ? vfs_basename(title) : "", page);
            int pad = (cols - (int)strlen(foot)) / 2;
            for (int s = 0; s < pad; s++)
                outs(&p, " ");
            outs(&p, foot);
            outs(&p, "\r\n\f");
            row = 0;
        }
    }
    if (p.file && vf_close(p.file))
        p.ok = 0;
    return p.ok ? page : -1;
}

/* ---------- the radio ---------- */

static unsigned net_mask;
static uint32_t net_released;

void net_need(unsigned who, bool on)
{
    unsigned before = net_mask;
    net_mask = on ? net_mask | who : net_mask & ~who;
    if (net_mask && wifi_state() == WIFI_OFF && *cfg_get("wifi_ssid", ""))
        wifi_enable(true);
    if (before && !net_mask)
        net_released = sys_ms();
}

unsigned net_users(void) { return net_mask; }

void net_idle_tick(void)
{
    if (!net_mask && net_released && sys_ms() - net_released > 60000) {
        net_released = 0;
        wifi_enable(false);
    }
}
