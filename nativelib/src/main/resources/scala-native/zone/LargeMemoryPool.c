#if defined(SCALANATIVE_COMPILE_ALWAYS) ||                                     \
    defined(__SCALANATIVE_MEMORY_SAFEZONE)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "LargeMemoryPool.h"
#include "shared/ScalaNativeGC.h"
#include "shared/MemoryMap.h"
#include "Util.h"

LargeMemoryPool *LargeMemoryPool_open() {
    LargeMemoryPool *largePool = malloc(sizeof(LargeMemoryPool));
    largePool->page = NULL;
    mutex_init(&largePool->lock);
    return largePool;
}

void LargeMemoryPool_alloc_page(LargeMemoryPool *largePool, size_t size) {
    MemoryPage *page = malloc(sizeof(MemoryPage));
    page->start = memoryMapOrExitOnError(size);
    scalanative_GC_add_roots(page->start, page->start + size);
    page->offset = 0;
    page->size = size;
    page->next = largePool->page;
    largePool->page = page;
}

MemoryPage *LargeMemoryPool_claim(LargeMemoryPool *largePool, size_t size) {
    MemoryPage *result = NULL;
    mutex_lock(&largePool->lock);
    if (largePool->page == NULL) {
        LargeMemoryPool_alloc_page(largePool, size);
        result = largePool->page;
    } else if (largePool->page->size < size) {
        // Find the first page that is large enough.
        MemoryPage *page = largePool->page, *prePage = NULL;
        while (page != NULL) {
            if (page->size >= size) {
                result = page;
                break;
            }
            prePage = page;
            page = page->next;
        }
        if (result != NULL) {
            // Move the large enough page to head.
            prePage->next = result->next;
            result->next = largePool->page;
        } else {
            // Allocate a new large enough page.
            LargeMemoryPool_alloc_page(largePool, size);
            result = largePool->page;
        }
    } else {
        // Use the first page.
        result = largePool->page;
    }
    largePool->page = result->next;
    mutex_unlock(&largePool->lock);
    result->next = NULL;
    result->offset = 0;
    return result;
}

void LargeMemoryPool_reclaim(LargeMemoryPool *largePool, MemoryPage *head) {
    MemoryPage *page = head, *tail = NULL;
    while (page != NULL) {
        memset(page->start, 0, page->offset);
        page->offset = 0;
        tail = page;
        page = page->next;
    }
    // Append the reclaimed pages to the pool.
    if (tail != NULL) {
        mutex_lock(&largePool->lock);
        tail->next = largePool->page;
        largePool->page = head;
        mutex_unlock(&largePool->lock);
    }
}

void LargeMemoryPool_close(LargeMemoryPool *largePool) {
    // Free pages.
    MemoryPage *page = largePool->page, *prePage = NULL;
    while (page != NULL) {
        prePage = page;
        page = page->next;
        scalanative_GC_remove_roots(prePage->start,
                                    prePage->start + prePage->size);
        memoryUnmapOrExitOnError(prePage->start, prePage->size);
        free(prePage);
    }
    // Free the pool.
    free(largePool);
}
#endif