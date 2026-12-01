#if defined(SCALANATIVE_COMPILE_ALWAYS) ||                                     \
    defined(__SCALANATIVE_MEMORY_SAFEZONE)
#include <stdio.h>
#include <stdlib.h>
#include <memory.h>
#include "MemoryPool.h"
#include "shared/ScalaNativeGC.h"
#include "shared/MemoryMap.h"

MemoryPool *MemoryPool_open() {
    MemoryPool *pool = malloc(sizeof(MemoryPool));
    pool->chunkPageCount = MEMORYPOOL_MIN_CHUNK_COUNT;
    pool->chunk = NULL;
    pool->page = NULL;
    mutex_init(&pool->lock);
    return pool;
}

void MemoryPool_alloc_chunk(MemoryPool *pool) {
    MemoryChunk *chunk = malloc(sizeof(MemoryChunk));
    chunk->size = pool->chunkPageCount * MEMORYPOOL_PAGE_SIZE;
    chunk->offset = 0;
    chunk->start = memoryMapOrExitOnError(chunk->size);
    // Free pages are kept zeroed, so scanning the whole chunk retains nothing.
    scalanative_GC_add_roots(chunk->start, chunk->start + chunk->size);
    chunk->next = pool->chunk;
    pool->chunk = chunk;
    if (pool->chunkPageCount < MEMORYPOOL_MAX_CHUNK_COUNT) {
        pool->chunkPageCount *= 2;
    }
}

void MemoryPool_alloc_page(MemoryPool *pool) {
    if (pool->chunk == NULL || pool->chunk->offset >= pool->chunk->size) {
        MemoryPool_alloc_chunk(pool);
    }
    MemoryPage *page = malloc(sizeof(MemoryPage));
    page->start = pool->chunk->start + pool->chunk->offset;
    page->offset = 0;
    page->size = MEMORYPOOL_PAGE_SIZE;
    page->next = pool->page;
    pool->chunk->offset += page->size;
    pool->page = page;
}

MemoryPage *MemoryPool_claim(MemoryPool *pool) {
    mutex_lock(&pool->lock);
    if (pool->page == NULL) {
        MemoryPool_alloc_page(pool);
    }
    MemoryPage *result = pool->page;
    pool->page = result->next;
    mutex_unlock(&pool->lock);
    result->next = NULL;
    result->offset = 0;
    return result;
}

void MemoryPool_reclaim(MemoryPool *pool, MemoryPage *head) {
    MemoryPage *page = head, *tail = NULL;
    while (page != NULL) {
        memset(page->start, 0, page->offset);
        page->offset = 0;
        tail = page;
        page = page->next;
    }
    // Append the reclaimed pages to the pool.
    if (tail != NULL) {
        mutex_lock(&pool->lock);
        tail->next = pool->page;
        pool->page = head;
        mutex_unlock(&pool->lock);
    }
}

void MemoryPool_close(MemoryPool *pool) {
    // Free chunks.
    MemoryChunk *chunk = pool->chunk, *preChunk = NULL;
    while (chunk != NULL) {
        preChunk = chunk;
        chunk = chunk->next;
        scalanative_GC_remove_roots(preChunk->start,
                                    preChunk->start + preChunk->size);
        memoryUnmapOrExitOnError(preChunk->start, preChunk->size);
        free(preChunk);
    }
    // Free pages.
    MemoryPage *page = pool->page, *prePage = NULL;
    while (page != NULL) {
        prePage = page;
        page = page->next;
        free(prePage);
    }
    // Free the pool.
    free(pool);
}
#endif