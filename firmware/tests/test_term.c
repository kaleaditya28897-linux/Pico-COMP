/* VT100 emulator, XMODEM and the Terminal app. */
#include "../host/host.h"
#include "comp/mem.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "comp/vt.h"
#include "comp/xmodem.h"
#include "test.h"

static vt_t vt;

static char *line(int y)
{
    static char b[VT_COLS + 1];
    for (int x = 0; x < VT_COLS; x++)
        b[x] = (char)vt.screen[y][x].ch;
    b[VT_COLS] = 0;
    for (int x = VT_COLS - 1; x >= 0 && b[x] == ' '; x--)
        b[x] = 0;
    return b;
}

static void feed(const char *s) { vt_feed(&vt, s, strlen(s)); }

TEST(vt100_basics)
{
    vt_init(&vt, 24);
    feed("hello\r\nworld");
    CHECK_EQ_STR(line(0), "hello");
    CHECK_EQ_STR(line(1), "world");
    feed("\x1b[1;3HX");                          /* cursor to row 1, column 3 */
    CHECK_EQ_STR(line(0), "heXlo");
    feed("\x1b[2K");                             /* erase line */
    CHECK_EQ_STR(line(0), "");
    feed("\x1b[2J\x1b[H\x1b[7mInv\x1b[0m");
    CHECK(vt.screen[0][0].attr == A_INVERSE && vt.screen[0][3].attr == A_NORMAL);
    feed("\x1b[6n");                             /* cursor position report */
    CHECK(vt.reply_len > 0 && !strncmp(vt.reply, "\x1b[1;4R", 6));
    vt.reply_len = 0;
    feed("\x1b[H\xc3\xa9t\xc3\xa9");             /* UTF-8 e-acute folds to CP437 130 */
    CHECK(vt.screen[0][0].ch == 130 && vt.screen[0][1].ch == 't');
    /* scrolling region: lines 2-4 scroll, the rest stay */
    feed("\x1b[2J\x1b[1;1Htop\x1b[5;1Hbottom\x1b[2;4r\x1b[4;1Ha\r\nb\r\nc");
    CHECK_EQ_STR(line(0), "top");
    CHECK_EQ_STR(line(4), "bottom");
    CHECK_EQ_STR(line(1), "a");
    CHECK_EQ_STR(line(2), "b");
    CHECK_EQ_STR(line(3), "c");
    /* full-screen scrolling fills the scrollback */
    vt_init(&vt, 3);
    feed("1\r\n2\r\n3\r\n4\r\n5");
    CHECK(vt.back_n == 2);
    CHECK_EQ_STR(line(0), "3");
    char keyb[8];
    CHECK(vt_key(&vt, KEY_UP, keyb, sizeof keyb) == 3 && !memcmp(keyb, "\x1b[A", 3));
    CHECK(vt_key(&vt, KEY_CTRL_('c'), keyb, sizeof keyb) == 1 && keyb[0] == 3);
}

/* two XMODEM ends joined by buffers */
static unsigned char a2b[4096], b2a[4096];
static size_t a2b_n, b2a_n;
static int corrupt_next;
static int wa(const void *p, size_t n)
{
    memcpy(a2b + a2b_n, p, n);
    if (corrupt_next && n > 100) {               /* damage one data block once */
        a2b[a2b_n + 50] ^= 0xFF;
        corrupt_next = 0;
    }
    a2b_n += n;
    return (int)n;
}
static int wb(const void *p, size_t n)
{
    memcpy(b2a + b2a_n, p, n);
    b2a_n += n;
    return (int)n;
}

TEST(xmodem_round_trip)
{
    char data[1000];
    for (int i = 0; i < (int)sizeof data; i++)
        data[i] = (char)('A' + i % 26);
    vfs_write_all("/emmc/x.bin", data, sizeof data);
    static xmodem_t snd, rcv;
    CHECK(xm_send(&snd, "/emmc/x.bin", wa));
    CHECK(xm_receive(&rcv, "/emmc/y.bin", wb));  /* sends 'C' */
    corrupt_next = 1;
    for (int i = 0; i < 200 && (snd.status == XM_RUNNING || rcv.status == XM_RUNNING); i++) {
        size_t n = b2a_n;
        b2a_n = 0;
        xm_feed(&snd, b2a, n);
        n = a2b_n;
        a2b_n = 0;
        xm_feed(&rcv, a2b, n);
    }
    CHECK(snd.status == XM_DONE);
    CHECK(rcv.status == XM_DONE);
    char back[1100];
    long n = vfs_read_all("/emmc/y.bin", back, sizeof back);
    CHECK(n == (long)sizeof data);               /* the padding of the last block is gone */
    CHECK(!memcmp(back, data, sizeof data));
}

static int to_device(const void *p, size_t n)
{
    host_serial_inject(p, n);
    return (int)n;
}

TEST(terminal_app_talks_and_receives)
{
    app_open("terminal", NULL);
    run(2);
    CHECK(screen_has("Serial 9600 8N1"));
    host_serial_inject("login: ", 7);
    run(10);
    CHECK(screen_has("login:"));
    keys("ada\n");
    char out[32] = {0};
    host_serial_take(out, sizeof out - 1);
    CHECK_EQ_STR(out, "ada\r");
    /* receive a file sent by a simulated remote XMODEM sender */
    const char *msg = "Hello from the other computer.\n";
    vfs_write_all("/emmc/remote.txt", msg, strlen(msg));
    key(KEY_F9);
    CHECK(select_item("Receive a file"));
    key(KEY_ENTER);
    keys("got.txt\n");
    static xmodem_t remote;
    xm_send(&remote, "/emmc/remote.txt", to_device);
    for (int i = 0; i < 100 && remote.status == XM_RUNNING; i++) {
        unsigned char b[512];
        size_t n = host_serial_take(b, sizeof b);
        xm_feed(&remote, b, n);
        run(1);
        run(5);
    }
    CHECK(screen_has("Received got.txt: 31 bytes."));
    char got[64] = {0};
    vfs_read_all("/emmc/received/got.txt", got, sizeof got - 1);
    CHECK_EQ_STR(got, msg);
}
