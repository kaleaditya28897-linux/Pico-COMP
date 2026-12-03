/* App arena and scratch buffer (see mem.h). */
#include <stdlib.h>
#include <string.h>

#include "comp/mem.h"
#include "comp/sys.h"

static _Alignas(8) unsigned char arena[APP_ARENA];
static size_t used;
static _Alignas(8) unsigned char scratch_buf[SCRATCH_SIZE];

void *app_mem(size_t n)
{
    n = (n + 7) & ~(size_t)7;
    if (n > APP_ARENA - used) {
        sys_log("app_mem: %u bytes wanted, %u free", (unsigned)n, (unsigned)(APP_ARENA - used));
        sys_reboot(false);
        abort();                     /* sys_reboot does not return on the device */
    }
    void *p = arena + used;
    used += n;
    memset(p, 0, n);
    return p;
}

size_t app_mem_free(void) { return APP_ARENA - used; }
void app_mem_reset(void) { used = 0; }

void *scratch(size_t *size)
{
    if (size)
        *size = sizeof scratch_buf;
    return scratch_buf;
}
