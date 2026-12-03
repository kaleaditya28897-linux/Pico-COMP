/* platform/vfs_fatfs.c and FatFs on two RAM disks: formatting, files, directories, atomic saves,
 * truncation, card removal. The same vfs calls the apps make on the device. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blockdev.h"
#include "comp/vfs.h"
#include "host.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#define EMMC_SECTORS (16u * 2048u)                   /* 16 MB */
#define SD_SECTORS (8u * 2048u)
static uint8_t *emmc, *sd;
static bool sd_in = true;
static int writes;

static bool yes(void) { return true; }
static bool card(void) { return sd_in; }
static int ok(void) { return 0; }
static uint32_t emmc_n(void) { return EMMC_SECTORS; }
static uint32_t sd_n(void) { return SD_SECTORS; }
static int emmc_rd(uint8_t *b, uint32_t lba, uint32_t n) { if (lba + n > EMMC_SECTORS) return -1; memcpy(b, emmc + lba * 512u, n * 512u); return 0; }
static int emmc_wr(const uint8_t *b, uint32_t lba, uint32_t n) { if (lba + n > EMMC_SECTORS) return -1; memcpy(emmc + lba * 512u, b, n * 512u); writes++; return 0; }
static int sd_rd(uint8_t *b, uint32_t lba, uint32_t n) { if (!sd_in || lba + n > SD_SECTORS) return -1; memcpy(b, sd + lba * 512u, n * 512u); return 0; }
static int sd_wr(const uint8_t *b, uint32_t lba, uint32_t n) { if (!sd_in || lba + n > SD_SECTORS) return -1; memcpy(sd + lba * 512u, b, n * 512u); return 0; }

static const blockdev_t emmc_dev = {"eMMC", yes, ok, emmc_rd, emmc_wr, ok, emmc_n};
static const blockdev_t sd_dev = {"SD", card, ok, sd_rd, sd_wr, ok, sd_n};

static int count;
static bool saw_dir;
static void each(const vfs_entry_t *e, void *ctx) { (void)ctx; count++; if (e->dir && !strcmp(e->name, "notes")) saw_dir = true; }

int main(void)
{
    host_set_fake_clock(true);
    emmc = calloc(EMMC_SECTORS, 512);
    sd = calloc(SD_SECTORS, 512);
    vfs_fatfs_attach(VOL_EMMC, &emmc_dev);
    vfs_fatfs_attach(VOL_SD, &sd_dev);

    /* a blank eMMC is formatted on first start; a blank card is not */
    CHECK(vfs_fatfs_mount(VOL_EMMC, true) == 0);
    CHECK(vfs_mounted("/emmc"));
    CHECK(vfs_fatfs_mount(VOL_SD, false) != 0);
    CHECK(!vfs_mounted("/sd"));
    CHECK(vfs_format("/sd") == 0 && vfs_mounted("/sd"));
    long long fr = vfs_free("/emmc");
    CHECK(fr > 15LL * 1000 * 1000 && fr <= 16LL * 1024 * 1024);

    /* files and directories, long and mixed-case names */
    CHECK(vfs_mkdirs("/emmc/notes/journal") == 0);
    CHECK(vfs_write_all("/emmc/notes/A long note name.txt", "hello\nworld\n", 12) == 0);
    char buf[256] = {0};
    CHECK(vfs_read_all("/emmc/notes/a long note name.txt", buf, sizeof buf) == 12);   /* case-insensitive */
    CHECK(!strcmp(buf, "hello\nworld\n"));
    vfs_entry_t e;
    CHECK(vfs_stat("/emmc/notes/A long note name.txt", &e) == 0 && e.size == 12 && !e.dir);
    CHECK(e.mtime > 0);
    CHECK(vfs_stat("/emmc/notes", &e) == 0 && e.dir);
    CHECK(vfs_stat("/emmc", &e) == 0 && e.dir);
    CHECK(vfs_stat("/emmc/missing", &e) != 0);
    count = 0;
    CHECK(vfs_list("/emmc", each, NULL) == 1 && saw_dir);
    CHECK(vfs_file_contains("/emmc/notes/A long note name.txt", "WORLD"));

    /* append, seek, line reading */
    vfile_t *f = vf_open("/emmc/log.csv", "a");
    CHECK(f && vf_printf(f, "a,1\n") > 0 && vf_close(f) == 0);
    f = vf_open("/emmc/log.csv", "a");
    CHECK(f && vf_printf(f, "b,2\n") > 0 && vf_close(f) == 0);
    f = vf_open("/emmc/log.csv", "r");
    char line[32];
    CHECK(f && vf_size(f) == 8);
    CHECK(vf_gets(f, line, sizeof line) >= 0 && !strcmp(line, "a,1"));
    CHECK(vf_gets(f, line, sizeof line) >= 0 && !strcmp(line, "b,2"));
    CHECK(vf_gets(f, line, sizeof line) < 0);
    CHECK(vf_seek(f, 4) == 0 && vf_read(f, line, 3) == 3 && !memcmp(line, "b,2", 3));
    vf_close(f);
    CHECK(vfs_truncate("/emmc/log.csv", 4) == 0);
    CHECK(vfs_stat("/emmc/log.csv", &e) == 0 && e.size == 4);

    /* streamed atomic save over an existing file */
    f = vfs_create("/emmc/notes/A long note name.txt");
    CHECK(f != NULL);
    vf_printf(f, "replaced");
    CHECK(vfs_commit(f, "/emmc/notes/A long note name.txt", true) == 0);
    memset(buf, 0, sizeof buf);
    CHECK(vfs_read_all("/emmc/notes/A long note name.txt", buf, sizeof buf) == 8 && !strcmp(buf, "replaced"));
    CHECK(vfs_stat("/emmc/notes/A long note name.txt.new", &e) != 0);
    f = vfs_create("/emmc/notes/A long note name.txt");
    vf_printf(f, "abandoned");
    vfs_commit(f, "/emmc/notes/A long note name.txt", false);
    CHECK(vfs_stat("/emmc/notes/A long note name.txt.new", &e) != 0);   /* discarded */
    memset(buf, 0, sizeof buf);
    CHECK(vfs_read_all("/emmc/notes/A long note name.txt", buf, sizeof buf) == 8);

    /* a big file (several clusters), across volumes by copying, rename, remove */
    static char big[200000];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (char)('a' + i % 26);
    CHECK(vfs_write_all("/sd/big.txt", big, sizeof big) == 0);
    static char back[200000];
    CHECK(vfs_read_all("/sd/big.txt", back, sizeof back) == (long)sizeof big && !memcmp(big, back, sizeof big));
    CHECK(vfs_rename("/sd/big.txt", "/emmc/big.txt") != 0);           /* not across volumes */
    CHECK(vfs_rename("/sd/big.txt", "/sd/Renamed.TXT") == 0);
    CHECK(vfs_stat("/sd/renamed.txt", &e) == 0 && e.size == sizeof big);
    CHECK(vfs_remove("/sd/renamed.txt") == 0 && vfs_stat("/sd/renamed.txt", &e) != 0);
    CHECK(vfs_remove("/emmc/notes") != 0);                           /* not empty */

    /* paths that must not work */
    CHECK(vf_open("/emmc/../x", "w") == NULL);
    CHECK(vf_open("/usb/x", "w") == NULL);
    CHECK(vf_open("/emmcx/y", "w") == NULL);

    /* the card comes out, then goes back in */
    sd_in = false;
    vfs_fatfs_unmount(VOL_SD);
    CHECK(!vfs_mounted("/sd") && vf_open("/sd/x", "w") == NULL);
    sd_in = true;
    CHECK(vfs_fatfs_mount(VOL_SD, false) == 0);

    /* remount the eMMC: everything is still there */
    vfs_fatfs_unmount(VOL_EMMC);
    CHECK(vfs_fatfs_mount(VOL_EMMC, false) == 0);
    memset(buf, 0, sizeof buf);
    CHECK(vfs_read_all("/emmc/notes/A long note name.txt", buf, sizeof buf) == 8 && !strcmp(buf, "replaced"));

    /* eight files open at once, the ninth is refused */
    vfile_t *fs[9];
    for (int i = 0; i < 9; i++) {
        char p[32];
        snprintf(p, sizeof p, "/emmc/f%d", i);
        fs[i] = vf_open(p, "w");
    }
    CHECK(fs[7] != NULL && fs[8] == NULL);
    for (int i = 0; i < 8; i++)
        vf_close(fs[i]);

    printf("%s (%d failures)\n", failures ? "FAIL fatfs" : "ok fatfs", failures);
    free(emmc);
    free(sd);
    return failures != 0;
}
