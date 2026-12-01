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

// Lock held.
static MemoryPage *MemoryPool_take_shared(MemoryPool *pool) {
    if (pool->page == NULL) {
        MemoryPool_alloc_page(pool);
    }
    MemoryPage *result = pool->page;
    pool->page = result->next;
    return result;
}

static void MemoryPool_give_shared(MemoryPool *pool, MemoryPage *head,
                                   MemoryPage *tail) {
    mutex_lock(&pool->lock);
    tail->next = pool->page;
    pool->page = head;
    mutex_unlock(&pool->lock);
}

#ifdef SCALANATIVE_MULTITHREADING_ENABLED
/* Free pages owned by one OS thread. Pages are interchangeable, so a zone may
 * be closed on a different carrier thread than the one it was opened on. */
typedef struct {
    MemoryPool *pool;
    MemoryPage *head;
    size_t count;
} PageCache;

static SN_ThreadLocal PageCache *threadCache = NULL;

// Runs on the exiting thread and returns its cached pages to the pool.
static void MemoryPool_release_cache(void *data) {
    PageCache *cache = (PageCache *)data;
    if (cache == NULL) {
        return;
    }
    if (cache->head != NULL) {
        MemoryPage *tail = cache->head;
        while (tail->next != NULL) {
            tail = tail->next;
        }
        MemoryPool_give_shared(cache->pool, cache->head, tail);
    }
    threadCache = NULL;
    free(cache);
}

#ifdef _WIN32
static INIT_ONCE cacheKeyOnce = INIT_ONCE_STATIC_INIT;
static DWORD cacheKey = FLS_OUT_OF_INDEXES;

static VOID WINAPI MemoryPool_release_cache_fls(PVOID data) {
    MemoryPool_release_cache(data);
}

static BOOL CALLBACK MemoryPool_create_cache_key(PINIT_ONCE once, PVOID param,
                                                 PVOID *context) {
    cacheKey = FlsAlloc(MemoryPool_release_cache_fls);
    return cacheKey != FLS_OUT_OF_INDEXES;
}

static bool MemoryPool_register_cache(PageCache *cache) {
    return InitOnceExecuteOnce(&cacheKeyOnce, MemoryPool_create_cache_key, NULL,
                               NULL) &&
           FlsSetValue(cacheKey, cache);
}
#else
static pthread_once_t cacheKeyOnce = PTHREAD_ONCE_INIT;
static pthread_key_t cacheKey;
static bool cacheKeyCreated = false;

static void MemoryPool_create_cache_key(void) {
    cacheKeyCreated =
        pthread_key_create(&cacheKey, MemoryPool_release_cache) == 0;
}

static bool MemoryPool_register_cache(PageCache *cache) {
    pthread_once(&cacheKeyOnce, MemoryPool_create_cache_key);
    return cacheKeyCreated && pthread_setspecific(cacheKey, cache) == 0;
}
#endif

/* Returns NULL when the thread has no cache for this pool; the caller then
 * uses the shared list directly. */
static PageCache *MemoryPool_thread_cache(MemoryPool *pool) {
    PageCache *cache = threadCache;
    if (cache == NULL) {
        cache = malloc(sizeof(PageCache));
        if (cache == NULL) {
            return NULL;
        }
        cache->pool = pool;
        cache->head = NULL;
        cache->count = 0;
        // Without an exit hook the cached pages would leak with the thread.
        if (!MemoryPool_register_cache(cache)) {
            free(cache);
            return NULL;
        }
        threadCache = cache;
    }
    return cache->pool == pool ? cache : NULL;
}

static void MemoryPool_refill(MemoryPool *pool, PageCache *cache) {
    mutex_lock(&pool->lock);
    while (cache->count < MEMORYPOOL_CACHE_BATCH) {
        MemoryPage *page = MemoryPool_take_shared(pool);
        page->next = cache->head;
        cache->head = page;
        cache->count++;
    }
    mutex_unlock(&pool->lock);
}

// Keeps MEMORYPOOL_CACHE_BATCH pages and returns the rest to the pool.
static void MemoryPool_spill(MemoryPool *pool, PageCache *cache) {
    MemoryPage *keepTail = cache->head;
    for (size_t i = 1; i < MEMORYPOOL_CACHE_BATCH; i++) {
        keepTail = keepTail->next;
    }
    MemoryPage *rest = keepTail->next;
    keepTail->next = NULL;
    MemoryPage *restTail = rest;
    while (restTail->next != NULL) {
        restTail = restTail->next;
    }
    cache->count = MEMORYPOOL_CACHE_BATCH;
    MemoryPool_give_shared(pool, rest, restTail);
}
#endif // SCALANATIVE_MULTITHREADING_ENABLED

MemoryPage *MemoryPool_claim(MemoryPool *pool) {
    MemoryPage *result;
#ifdef SCALANATIVE_MULTITHREADING_ENABLED
    PageCache *cache = MemoryPool_thread_cache(pool);
    if (cache != NULL) {
        if (cache->head == NULL) {
            MemoryPool_refill(pool, cache);
        }
        result = cache->head;
        cache->head = result->next;
        cache->count--;
    } else
#endif
    {
        mutex_lock(&pool->lock);
        result = MemoryPool_take_shared(pool);
        mutex_unlock(&pool->lock);
    }
    result->next = NULL;
    result->offset = 0;
    return result;
}

void MemoryPool_reclaim(MemoryPool *pool, MemoryPage *head) {
    MemoryPage *page = head, *tail = NULL;
    size_t count = 0;
    while (page != NULL) {
        memset(page->start, 0, page->offset);
        page->offset = 0;
        tail = page;
        page = page->next;
        count++;
    }
    if (tail == NULL) {
        return;
    }
#ifdef SCALANATIVE_MULTITHREADING_ENABLED
    PageCache *cache = MemoryPool_thread_cache(pool);
    if (cache != NULL) {
        tail->next = cache->head;
        cache->head = head;
        cache->count += count;
        if (cache->count > 2 * MEMORYPOOL_CACHE_BATCH) {
            MemoryPool_spill(pool, cache);
        }
        return;
    }
#endif
    MemoryPool_give_shared(pool, head, tail);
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