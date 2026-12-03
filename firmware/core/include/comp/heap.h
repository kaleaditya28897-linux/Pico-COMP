/* A small first-fit heap on a caller's block (from app_mem), for libraries that want malloc/free:
 * mbedTLS during a TLS session. Blocks coalesce on free. Not thread-safe (there are no threads). */
#ifndef COMP_HEAP_H
#define COMP_HEAP_H

#include <stddef.h>

typedef struct heap heap_t;

heap_t *heap_init(void *block, size_t size);
void *heap_alloc(heap_t *h, size_t n);
void *heap_calloc(heap_t *h, size_t n, size_t size);
void heap_free(heap_t *h, void *p);
size_t heap_used(const heap_t *h);
size_t heap_peak(const heap_t *h);

#endif
