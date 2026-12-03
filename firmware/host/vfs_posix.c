/* vfs.h on POSIX: "/emmc/x" -> <root>/emmc/x. Case-insensitive like FAT: names are matched without
 * regard to case when the exact name is missing. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "comp/util.h"
#include "comp/vfs.h"
#include "host.h"

struct vfile {
    FILE *f;
};

static bool map(const char *path, char *out, size_t n)
{
    if (!path || path[0] != '/')
        return false;
    if (!str_starts(path, "/emmc") && !str_starts(path, "/sd"))
        return false;
    if (strstr(path, "/../") || str_ends(path, "/.."))
        return false;
    snprintf(out, n, "%s%s", host_root(), path);
    return true;
}

vfile_t *vf_open(const char *path, const char *mode)
{
    char p[1024];
    if (!map(path, p, sizeof p))
        return NULL;
    const char *m = !strcmp(mode, "r") ? "rb" : !strcmp(mode, "w") ? "wb" : !strcmp(mode, "a") ? "ab" : "r+b";
    FILE *f = fopen(p, m);
    if (!f)
        return NULL;
    vfile_t *v = malloc(sizeof *v);
    v->f = f;
    return v;
}

int vf_read(vfile_t *f, void *buf, size_t n)
{
    size_t r = fread(buf, 1, n, f->f);
    return r == 0 && ferror(f->f) ? -1 : (int)r;
}

int vf_write(vfile_t *f, const void *buf, size_t n)
{
    size_t w = fwrite(buf, 1, n, f->f);
    return w == n ? (int)w : -1;
}

int vf_seek(vfile_t *f, long off) { return fseek(f->f, off, SEEK_SET); }
long vf_tell(vfile_t *f) { return ftell(f->f); }

long vf_size(vfile_t *f)
{
    long cur = ftell(f->f);
    fseek(f->f, 0, SEEK_END);
    long n = ftell(f->f);
    fseek(f->f, cur, SEEK_SET);
    return n;
}

int vf_close(vfile_t *f)
{
    if (!f)
        return -1;
    int r = fclose(f->f);
    free(f);
    return r == 0 ? 0 : -1;
}

int vfs_list(const char *dir, void (*fn)(const vfs_entry_t *e, void *ctx), void *ctx)
{
    char p[1024];
    if (!map(dir, p, sizeof p))
        return -1;
    DIR *d = opendir(p);
    if (!d)
        return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        char full[1300];
        snprintf(full, sizeof full, "%s/%s", p, de->d_name);
        struct stat st;
        if (stat(full, &st))
            continue;
        vfs_entry_t e;
        str_copy(e.name, de->d_name, sizeof e.name);
        e.size = (uint32_t)st.st_size;
        e.mtime = st.st_mtime;
        e.dir = S_ISDIR(st.st_mode);
        fn(&e, ctx);
        n++;
    }
    closedir(d);
    return n;
}

int vfs_stat(const char *path, vfs_entry_t *out)
{
    char p[1024];
    struct stat st;
    if (!map(path, p, sizeof p) || stat(p, &st))
        return -1;
    if (out) {
        str_copy(out->name, vfs_basename(path), sizeof out->name);
        out->size = (uint32_t)st.st_size;
        out->mtime = st.st_mtime;
        out->dir = S_ISDIR(st.st_mode);
    }
    return 0;
}

int vfs_mkdir(const char *path)
{
    char p[1024];
    if (!map(path, p, sizeof p))
        return -1;
    return mkdir(p, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

int vfs_remove(const char *path)
{
    char p[1024];
    if (!map(path, p, sizeof p))
        return -1;
    return remove(p) == 0 ? 0 : -1;
}

int vfs_rename(const char *from, const char *to)
{
    char a[1024], b[1024];
    if (!map(from, a, sizeof a) || !map(to, b, sizeof b))
        return -1;
    return rename(a, b) == 0 ? 0 : -1;
}

bool vfs_mounted(const char *volume)
{
    char p[1024];
    struct stat st;
    return map(volume, p, sizeof p) && stat(p, &st) == 0;
}

long long vfs_free(const char *volume)
{
    char p[1024];
    struct statvfs s;
    if (!map(volume, p, sizeof p) || statvfs(p, &s))
        return -1;
    return (long long)s.f_bavail * (long long)s.f_frsize;
}

int vfs_truncate(const char *path, long size)
{
    char p[1024];
    if (!map(path, p, sizeof p))
        return -1;
    return truncate(p, size);
}
