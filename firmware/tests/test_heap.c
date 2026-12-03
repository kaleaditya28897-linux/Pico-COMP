/* heap.c: allocation, alignment, coalescing, exhaustion. */
#include <stdint.h>
#include <stdlib.h>

#include "comp/heap.h"
#include "test.h"

TEST(heap_allocator)
{
    static uint8_t block[65536 + 3];
    heap_t *h = heap_init(block + 3, 65536);
    void *p[200];
    for (int i = 0; i < 200; i++) {
        p[i] = heap_alloc(h, (size_t)(1 + i * 7 % 300));
        CHECK(p[i] && ((uintptr_t)p[i] & 7) == 0);
        memset(p[i], 0xAB, (size_t)(1 + i * 7 % 300));
    }
    for (int i = 0; i < 200; i += 2)
        heap_free(h, p[i]);
    for (int i = 1; i < 200; i += 2)
        heap_free(h, p[i]);
    CHECK(heap_used(h) == 0);
    /* everything coalesced back: one big allocation fits again */
    void *big = heap_alloc(h, 60000);
    CHECK(big != NULL);
    CHECK(heap_alloc(h, 8000) == NULL);
    heap_free(h, big);
    heap_free(h, big);                          /* a double free is ignored */
    CHECK(heap_used(h) == 0);
    int *z = heap_calloc(h, 100, sizeof(int));
    CHECK(z && z[0] == 0 && z[99] == 0);
    CHECK(heap_calloc(h, SIZE_MAX / 2, 4) == NULL);
    /* random churn keeps the accounting right */
    srand(1);
    void *q[64] = {0};
    for (int k = 0; k < 5000; k++) {
        int i = rand() % 64;
        if (q[i]) {
            heap_free(h, q[i]);
            q[i] = NULL;
        } else
            q[i] = heap_alloc(h, (size_t)(rand() % 2000 + 1));
    }
    for (int i = 0; i < 64; i++)
        heap_free(h, q[i]);
    heap_free(h, z);
    CHECK(heap_used(h) == 0 && heap_alloc(h, 60000) != NULL);
}
