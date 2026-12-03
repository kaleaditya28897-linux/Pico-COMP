/* Files. Paths are absolute and start with a volume: "/emmc/..." (internal 64 GB eMMC) or "/sd/..."
 * (microSD card). FatFs on the device, a sandbox directory on the host. Names are case-insensitive on
 * the device (FAT), so apps always write lower-case names. */
#ifndef COMP_VFS_H
#define COMP_VFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define VFS_PATH_MAX 128
#define HOME "/emmc"                    /* where apps keep their files */

typedef struct vfile vfile_t;

typedef struct {
    char name[64];
    uint32_t size;
    time_t mtime;
    bool dir;
} vfs_entry_t;

vfile_t *vf_open(const char *path, const char *mode);   /* "r", "w", "a", "r+" (binary always) */
int vf_read(vfile_t *f, void *buf, size_t n);           /* bytes read, 0 at EOF, -1 error */
int vf_write(vfile_t *f, const void *buf, size_t n);    /* bytes written or -1 */
int vf_seek(vfile_t *f, long off);                      /* from the start */
long vf_tell(vfile_t *f);
long vf_size(vfile_t *f);
int vfs_truncate(const char *path, long size);           /* 0 on success */
int vf_close(vfile_t *f);                               /* 0 ok, -1 error (data may be lost) */

/* directory listing: calls fn for each entry (not "." / ".."); returns entries seen or -1 */
int vfs_list(const char *dir, void (*fn)(const vfs_entry_t *e, void *ctx), void *ctx);
int vfs_stat(const char *path, vfs_entry_t *out);       /* 0 ok, -1 missing */
int vfs_mkdir(const char *path);                        /* 0 ok or already there */
int vfs_remove(const char *path);
int vfs_rename(const char *from, const char *to);
bool vfs_mounted(const char *volume);                   /* "/emmc", "/sd" */
long long vfs_free(const char *volume);                 /* bytes, -1 unknown */

/* helpers (vfs_util.c, portable) */
long vfs_read_all(const char *path, void *buf, size_t max);    /* bytes read or -1; no NUL added */
int vfs_write_all(const char *path, const void *buf, size_t n); /* atomic: temp file + rename */
int vfs_mkdirs(const char *path);                       /* mkdir -p */
int vf_gets(vfile_t *f, char *line, int max);           /* reads a line without the newline; -1 at EOF */
int vf_printf(vfile_t *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
const char *vfs_basename(const char *path);
void vfs_join(char *out, size_t n, const char *dir, const char *name);
const char *vfs_app_dir(const char *app);               /* HOME "/<app>", created on first use */

bool vfs_file_contains(const char *path, const char *needle);   /* case-insensitive, streamed */

/* streamed atomic save: f = vfs_create(path); vf_printf(f, ...); vfs_commit(f, path, ok) renames path.new
 * over path (ok == false discards it). Returns 0 on success. */
vfile_t *vfs_create(const char *path);
int vfs_commit(vfile_t *f, const char *path, bool ok);

#endif
