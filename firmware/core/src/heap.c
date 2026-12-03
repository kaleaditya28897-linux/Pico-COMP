/* First-fit heap with an address-ordered free list (see heap.h). */
#include <stdint.h>
#include <string.h>

#include "comp/heap.h"

typedef struct blk {
    size_t size;                 /* bytes including this header; low bit set = in use */
    struct blk *next;            /* free list (only while free) */
} blk_t;

struct heap {
    blk_t *free;
    size_t used, peak;
    uint8_t *start, *end;
};

#define ALIGN 8
#define HDR ((sizeof(blk_t) + ALIGN - 1) & ~(size_t)(ALIGN - 1))
#define MIN_SPLIT (HDR + 16)

heap_t *heap_init(void *block, size_t size)
{
    uintptr_t a = ((uintptr_t)block + ALIGN - 1) & ~(uintptr_t)(ALIGN - 1);
    size -= a - (uintptr_t)block;
    heap_t *h = (heap_t *)a;
    uintptr_t first = (a + sizeof *h + ALIGN - 1) & ~(uintptr_t)(ALIGN - 1);
    size_t avail = (size - (first - a)) & ~(size_t)(ALIGN - 1);
    h->free = (blk_t *)first;
    h->free->size = avail;
    h->free->next = NULL;
    h->used = h->peak = 0;
    h->start = (uint8_t *)first;
    h->end = (uint8_t *)first + avail;
    return h;
}

void *heap_alloc(heap_t *h, size_t n)
{
    if (!h || !n)
        return NULL;
    size_t need = (n + HDR + ALIGN - 1) & ~(size_t)(ALIGN - 1);
    for (blk_t **pp = &h->free; *pp; pp = &(*pp)->next) {
        blk_t *b = *pp;
        if (b->size < need)
            continue;
        if (b->size - need >= MIN_SPLIT) {     /* split: the tail stays free */
            blk_t *rest = (blk_t *)((uint8_t *)b + need);
            rest->size = b->size - need;
            rest->next = b->next;
            *pp = rest;
            b->size = need;
        } else
            *pp = b->next;
        h->used += b->size;
        if (h->used > h->peak)
            h->peak = h->used;
        b->size |= 1;
        return (uint8_t *)b + HDR;
    }
    return NULL;
}

void *heap_calloc(heap_t *h, size_t n, size_t size)
{
    if (size && n > SIZE_MAX / size)
        return NULL;
    void *p = heap_alloc(h, n * size);
    if (p)
        memset(p, 0, n * size);
    return p;
}

void heap_free(heap_t *h, void *p)
{
    if (!h || !p)
        return;
    blk_t *b = (blk_t *)((uint8_t *)p - HDR);
    if ((uint8_t *)b < h->start || (uint8_t *)b >= h->end || !(b->size & 1))
        return;                                /* not ours, or freed twice */
    b->size &= ~(size_t)1;
    h->used -= b->size;
    /* insert in address order, then merge with the neighbours */
    blk_t *prev = NULL, *cur = h->free;
    while (cur && cur < b) {
        prev = cur;
        cur = cur->next;
    }
    b->next = cur;
    if (prev)
        prev->next = b;
    else
        h->free = b;
    if (cur && (uint8_t *)b + b->size == (uint8_t *)cur) {
        b->size += cur->size;
        b->next = cur->next;
    }
    if (prev && (uint8_t *)prev + prev->size == (uint8_t *)b) {
        prev->size += b->size;
        prev->next = b->next;
    }
}

size_t heap_used(const heap_t *h) { return h->used; }
size_t heap_peak(const heap_t *h) { return h->peak; }
