/* Block devices under FatFs: the eMMC (volume 0, "/emmc") and the microSD card (volume 1, "/sd").
 * 512-byte sectors. Each driver fills one of these and hands it to vfs_fatfs_attach(). */
#ifndef COMP_BLOCKDEV_H
#define COMP_BLOCKDEV_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char *name;
    bool (*present)(void);                                   /* card in the slot (always true for eMMC) */
    int (*init)(void);                                       /* 0 ok */
    int (*read)(uint8_t *buf, uint32_t lba, uint32_t count); /* 0 ok */
    int (*write)(const uint8_t *buf, uint32_t lba, uint32_t count);
    int (*sync)(void);
    uint32_t (*sectors)(void);
} blockdev_t;

enum { VOL_EMMC = 0, VOL_SD = 1 };

void vfs_fatfs_attach(int vol, const blockdev_t *dev);
/* mounts a volume; format_if_blank creates an exFAT/FAT32 file system on a blank device (eMMC
 * only: an SD card is never formatted without asking). Returns 0 or a FatFs error code. */
int vfs_fatfs_mount(int vol, bool format_if_blank);
void vfs_fatfs_unmount(int vol);
int vfs_format(const char *volume);                          /* erases everything on it */

#endif
