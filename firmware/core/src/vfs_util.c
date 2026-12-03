/* Portable file helpers on top of the platform's vf_* / vfs_* primitives (see vfs.h). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "comp/util.h"
#include "comp/vfs.h"

long vfs_read_all(const char *path, void *buf, size_t max)
{
    vfile_t *f = vf_open(path, "r");
    if (!f)
        return -1;
    size_t got = 0;
    while (got < max) {
        int n = vf_read(f, (char *)buf + got, max - got);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    vf_close(f);
    return (long)got;
}

int vfs_write_all(const char *path, const void *buf, size_t n)
{
    char tmp[VFS_PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    vfile_t *f = vf_open(tmp, "w");
    if (!f) {
        char dir[VFS_PATH_MAX];
        str_copy(dir, path, sizeof dir);
        char *slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = 0;
            vfs_mkdirs(dir);
            f = vf_open(tmp, "w");
        }
        if (!f)
            return -1;
    }
    int ok = n == 0 || vf_write(f, buf, n) == (int)n;
    if (vf_close(f) != 0)
        ok = 0;
    if (!ok) {
        vfs_remove(tmp);
        return -1;
    }
    vfs_remove(path);
    return vfs_rename(tmp, path);
}

int vfs_mkdirs(const char *path)
{
    char p[VFS_PATH_MAX];
    str_copy(p, path, sizeof p);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            if (strchr(p + 1, '/'))          /* skip the volume itself ("/emmc") */
                vfs_mkdir(p);
            *s = '/';
        }
    return vfs_mkdir(p);
}

int vf_gets(vfile_t *f, char *line, int max)
{
    int n = 0;
    char c;
    int got = 0;
    while (vf_read(f, &c, 1) == 1) {
        got = 1;
        if (c == '\n')
            break;
        if (c == '\r')
            continue;
        if (n < max - 1)
            line[n++] = c;
    }
    line[n] = 0;
    return got ? n : -1;
}

int vf_printf(vfile_t *f, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0)
        return -1;
    if (n >= (int)sizeof buf)
        n = sizeof buf - 1;
    return vf_write(f, buf, (size_t)n);
}

const char *vfs_basename(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

void vfs_join(char *out, size_t n, const char *dir, const char *name)
{
    size_t d = strlen(dir);
    snprintf(out, n, "%s%s%s", dir, (d && dir[d - 1] == '/') ? "" : "/", name);
}

const char *vfs_app_dir(const char *app)
{
    static char path[VFS_PATH_MAX];
    snprintf(path, sizeof path, HOME "/%s", app);
    vfs_mkdirs(path);
    return path;
}
