/* Memory: the UI RP2350 has 520 KB of SRAM and no PSRAM, so apps don't keep big static buffers.
 *
 * app_mem(): the app in front allocates its working state (document, lists, BASIC program) from one
 * shared arena. The arena is emptied whenever another app comes to the front, after the old app's
 * leave() has saved its work, so an app allocates in enter() and must not touch those pointers after
 * leave(). Background work (alarms) keeps only small statics.
 *
 * scratch(): one transient buffer for a single operation (building a print job, copying a file). It is
 * not kept across calls, and callers must not nest uses. */
#ifndef COMP_MEM_H
#define COMP_MEM_H

#include <stddef.h>

#define APP_ARENA (200 * 1024)
#define SCRATCH_SIZE (32 * 1024)

void *app_mem(size_t n);         /* zeroed; out of arena space is a programming error: reboots with a log */
size_t app_mem_free(void);
void app_mem_reset(void);        /* called by the app switcher */
void *scratch(size_t *size);     /* returns the buffer and its size */

#endif
