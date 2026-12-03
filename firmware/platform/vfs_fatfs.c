/* vfs.h on FatFs (exFAT/FAT32): "/emmc/..." is volume 0, "/sd/..." volume 1. */
#include <stdio.h>
#include <string.h>

#include "blockdev.h"
#include "comp/mem.h"
#include "comp/sys.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "ff.h"
#include "diskio.h"

#define NFILES 8

struct vfile {
    FIL fil;
    bool used;
};

static vfile_t files[NFILES];
static FATFS fs[2];
static bool mounted[2];
static const blockdev_t *devs[2];

/* ---------- FatFs disk interface ---------- */

DSTATUS disk_status(BYTE pdrv)
{
    if (pdrv > 1 || !devs[pdrv])
        return STA_NOINIT;
    return devs[pdrv]->present() ? 0 : STA_NODISK | STA_NOINIT;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    if (pdrv > 1 || !devs[pdrv])
        return STA_NOINIT;
    if (!devs[pdrv]->present())
        return STA_NODISK | STA_NOINIT;
    return devs[pdrv]->init() == 0 ? 0 : STA_NOINIT;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv > 1 || !devs[pdrv])
        return RES_PARERR;
    return devs[pdrv]->read(buff, (uint32_t)sector, count) == 0 ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv > 1 || !devs[pdrv])
        return RES_PARERR;
    return devs[pdrv]->write(buff, (uint32_t)sector, count) == 0 ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    if (pdrv > 1 || !devs[pdrv])
        return RES_PARERR;
    switch (cmd) {
    case CTRL_SYNC: return devs[pdrv]->sync && devs[pdrv]->sync() ? RES_ERROR : RES_OK;
    case GET_SECTOR_COUNT: *(LBA_t *)buff = devs[pdrv]->sectors(); return RES_OK;
    case GET_SECTOR_SIZE: *(WORD *)buff = 512; return RES_OK;
    case GET_BLOCK_SIZE: *(DWORD *)buff = 1024; return RES_OK;   /* 512 KB erase blocks: aligns clusters */
    default: return RES_PARERR;
    }
}

DWORD get_fattime(void)
{
    time_t t = local_now();
    int y, m, d, h, mi, s;
    if (t < 86400)
        return (DWORD)(46 << 25 | 1 << 21 | 1 << 16);         /* 2026-01-01 when the clock is unset */
    date_split(t, &y, &m, &d, &h, &mi, &s, NULL);
    return (DWORD)((y - 1980) << 25 | m << 21 | d << 16 | h << 11 | mi << 5 | s / 2);
}

/* ---------- mounting ---------- */

void vfs_fatfs_attach(int vol, const blockdev_t *dev) { devs[vol] = dev; }

int vfs_fatfs_mount(int vol, bool format_if_blank)
{
    char drv[4];
    snprintf(drv, sizeof drv, "%d:", vol);
    FRESULT r = f_mount(&fs[vol], drv, 1);
    if (r == FR_NO_FILESYSTEM && format_if_blank) {
        sys_log("vfs: no file system on %s, formatting", devs[vol]->name);
        size_t cap;
        void *work = scratch(&cap);
        MKFS_PARM opt = {FM_ANY, 0, 0, 0, 0};                 /* exFAT on big devices, FAT32 otherwise */
        r = f_mkfs(drv, &opt, work, (UINT)cap);
        if (r == FR_OK) {
            f_setlabel(vol == VOL_EMMC ? "0:PICO COMP" : "1:PICO COMP");
            r = f_mount(&fs[vol], drv, 1);
        }
    }
    mounted[vol] = r == FR_OK;
    if (r != FR_OK)
        sys_log("vfs: mounting %s failed (%d)", devs[vol] ? devs[vol]->name : "?", (int)r);
    return (int)r;
}

void vfs_fatfs_unmount(int vol)
{
    char drv[4];
    snprintf(drv, sizeof drv, "%d:", vol);
    for (int i = 0; i < NFILES; i++)
        if (files[i].used && files[i].fil.obj.fs == &fs[vol]) {
            f_close(&files[i].fil);
            files[i].used = false;
        }
    f_unmount(drv);
    mounted[vol] = false;
}

int vfs_format(const char *volume)
{
    int vol = str_iequal(volume, "/sd") ? VOL_SD : VOL_EMMC;
    vfs_fatfs_unmount(vol);
    char drv[4];
    snprintf(drv, sizeof drv, "%d:", vol);
    if (disk_initialize((BYTE)vol) & STA_NOINIT)
        return -1;
    size_t cap;
    void *work = scratch(&cap);
    MKFS_PARM opt = {FM_ANY, 0, 0, 0, 0};
    if (f_mkfs(drv, &opt, work, (UINT)cap) != FR_OK)
        return -1;
    f_setlabel(vol == VOL_EMMC ? "0:PICO COMP" : "1:PICO COMP");
    return vfs_fatfs_mount(vol, false) == 0 ? 0 : -1;
}

/* "/emmc/docs/a.txt" -> "0:/docs/a.txt" */
static bool map(const char *path, char *out, size_t n, int *vol)
{
    const char *rest;
    int v;
    if (str_starts(path, "/emmc") && (path[5] == '/' || !path[5])) {
        v = VOL_EMMC;
        rest = path + 5;
    } else if (str_starts(path, "/sd") && (path[3] == '/' || !path[3])) {
        v = VOL_SD;
        rest = path + 3;
    } else
        return false;
    if (strstr(path, "/../") || str_ends(path, "/.."))
        return false;
    if (!mounted[v])
        return false;
    snprintf(out, n, "%d:%s", v, *rest ? rest : "/");
    if (vol)
        *vol = v;
    return true;
}

/* ---------- files ---------- */

vfile_t *vf_open(const char *path, const char *mode)
{
    char p[VFS_PATH_MAX + 4];
    if (!map(path, p, sizeof p, NULL))
        return NULL;
    BYTE m = !strcmp(mode, "r") ? FA_READ
           : !strcmp(mode, "w") ? FA_WRITE | FA_CREATE_ALWAYS
           : !strcmp(mode, "a") ? FA_WRITE | FA_OPEN_APPEND
                                : FA_READ | FA_WRITE;
    for (int i = 0; i < NFILES; i++)
        if (!files[i].used) {
            if (f_open(&files[i].fil, p, m) != FR_OK)
                return NULL;
            files[i].used = true;
            return &files[i];
        }
    sys_log("vfs: too many open files");
    return NULL;
}

int vf_read(vfile_t *f, void *buf, size_t n)
{
    UINT got;
    return f_read(&f->fil, buf, (UINT)n, &got) == FR_OK ? (int)got : -1;
}

int vf_write(vfile_t *f, const void *buf, size_t n)
{
    UINT put;
    if (f_write(&f->fil, buf, (UINT)n, &put) != FR_OK)
        return -1;
    return (int)put;                     /* short = volume full */
}

int vf_seek(vfile_t *f, long off) { return f_lseek(&f->fil, (FSIZE_t)off) == FR_OK ? 0 : -1; }
long vf_tell(vfile_t *f) { return (long)f_tell(&f->fil); }
long vf_size(vfile_t *f) { return (long)f_size(&f->fil); }

int vf_close(vfile_t *f)
{
    FRESULT r = f_close(&f->fil);
    f->used = false;
    return r == FR_OK ? 0 : -1;
}

int vfs_truncate(const char *path, long size)
{
    char p[VFS_PATH_MAX + 4];
    FIL fil;
    if (!map(path, p, sizeof p, NULL) || f_open(&fil, p, FA_WRITE) != FR_OK)
        return -1;
    FRESULT r = f_lseek(&fil, (FSIZE_t)size);
    if (r == FR_OK)
        r = f_truncate(&fil);
    return f_close(&fil) == FR_OK && r == FR_OK ? 0 : -1;
}

/* ---------- directories ---------- */

static time_t fat_time(WORD date, WORD time)
{
    if (!date)
        return 0;
    return date_make(1980 + (date >> 9), (date >> 5) & 15, date & 31, time >> 11, (time >> 5) & 63, (time & 31) * 2);
}

int vfs_list(const char *dir, void (*fn)(const vfs_entry_t *e, void *ctx), void *ctx)
{
    char p[VFS_PATH_MAX + 4];
    DIR d;
    if (!map(dir, p, sizeof p, NULL) || f_opendir(&d, p) != FR_OK)
        return -1;
    int n = 0;
    FILINFO fi;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        if (fi.fattrib & (AM_HID | AM_SYS))
            continue;                    /* "System Volume Information" and friends */
        vfs_entry_t e;
        str_copy(e.name, fi.fname, sizeof e.name);
        e.size = (uint32_t)fi.fsize;
        e.mtime = fat_time(fi.fdate, fi.ftime);
        e.dir = (fi.fattrib & AM_DIR) != 0;
        fn(&e, ctx);
        n++;
    }
    f_closedir(&d);
    return n;
}

int vfs_stat(const char *path, vfs_entry_t *out)
{
    char p[VFS_PATH_MAX + 4];
    if (!map(path, p, sizeof p, NULL))
        return -1;
    if (!strcmp(p + 2, "/")) {           /* the root of a volume */
        memset(out, 0, sizeof *out);
        out->dir = true;
        return 0;
    }
    FILINFO fi;
    if (f_stat(p, &fi) != FR_OK)
        return -1;
    str_copy(out->name, fi.fname, sizeof out->name);
    out->size = (uint32_t)fi.fsize;
    out->mtime = fat_time(fi.fdate, fi.ftime);
    out->dir = (fi.fattrib & AM_DIR) != 0;
    return 0;
}

int vfs_mkdir(const char *path)
{
    char p[VFS_PATH_MAX + 4];
    if (!map(path, p, sizeof p, NULL))
        return -1;
    FRESULT r = f_mkdir(p);
    return r == FR_OK || r == FR_EXIST ? 0 : -1;
}

int vfs_remove(const char *path)
{
    char p[VFS_PATH_MAX + 4];
    if (!map(path, p, sizeof p, NULL))
        return -1;
    return f_unlink(p) == FR_OK ? 0 : -1;
}

int vfs_rename(const char *from, const char *to)
{
    char a[VFS_PATH_MAX + 4], b[VFS_PATH_MAX + 4];
    int va, vb;
    if (!map(from, a, sizeof a, &va) || !map(to, b, sizeof b, &vb) || va != vb)
        return -1;                       /* FatFs renames within a volume: Files copies across */
    /* f_rename wants the new name without the drive */
    return f_rename(a, b + 2) == FR_OK ? 0 : -1;
}

bool vfs_mounted(const char *volume)
{
    if (str_iequal(volume, "/emmc"))
        return mounted[VOL_EMMC];
    if (str_iequal(volume, "/sd"))
        return mounted[VOL_SD];
    return false;
}

long long vfs_free(const char *volume)
{
    int v = str_iequal(volume, "/sd") ? VOL_SD : VOL_EMMC;
    if (!mounted[v])
        return -1;
    char drv[4];
    snprintf(drv, sizeof drv, "%d:", v);
    DWORD clusters;
    FATFS *f;
    if (f_getfree(drv, &clusters, &f) != FR_OK)
        return -1;
    return (long long)clusters * f->csize * 512;
}
