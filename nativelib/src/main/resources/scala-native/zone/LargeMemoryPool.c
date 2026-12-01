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

// Lock held. Finds and removes the first page large enough for the request.
static MemoryPage *LargeMemoryPool_take_shared(LargeMemoryPool *largePool,
                                               size_t size) {
    MemoryPage *page = largePool->page, *previous = NULL;
    while (page != NULL && page->size < size) {
        previous = page;
        page = page->next;
    }
    if (page == NULL) {
        LargeMemoryPool_alloc_page(largePool, size);
        page = largePool->page;
    } else if (previous != NULL) {
        previous->next = page->next;
    }
    if (page == largePool->page) {
        largePool->page = page->next;
    }
    return page;
}

static void LargeMemoryPool_give_shared(LargeMemoryPool *largePool,
                                        MemoryPage *head, MemoryPage *tail) {
    mutex_lock(&largePool->lock);
    tail->next = largePool->page;
    largePool->page = head;
    mutex_unlock(&largePool->lock);
}

#ifdef SCALANATIVE_MULTITHREADING_ENABLED
typedef struct {
    LargeMemoryPool *pool;
    MemoryPage *head;
    size_t count;
} LargePageCache;

static SN_ThreadLocal LargePageCache *largeThreadCache = NULL;

static void LargeMemoryPool_release_cache(void *data) {
    LargePageCache *cache = (LargePageCache *)data;
    if (cache == NULL) {
        return;
    }
    if (cache->head != NULL) {
        MemoryPage *tail = cache->head;
        while (tail->next != NULL) {
            tail = tail->next;
        }
        LargeMemoryPool_give_shared(cache->pool, cache->head, tail);
    }
    largeThreadCache = NULL;
    free(cache);
}

#ifdef _WIN32
static INIT_ONCE largeCacheKeyOnce = INIT_ONCE_STATIC_INIT;
static DWORD largeCacheKey = FLS_OUT_OF_INDEXES;

static VOID WINAPI LargeMemoryPool_release_cache_fls(PVOID data) {
    LargeMemoryPool_release_cache(data);
}

static BOOL CALLBACK LargeMemoryPool_create_cache_key(PINIT_ONCE once,
                                                      PVOID param,
                                                      PVOID *context) {
    largeCacheKey = FlsAlloc(LargeMemoryPool_release_cache_fls);
    return largeCacheKey != FLS_OUT_OF_INDEXES;
}

static bool LargeMemoryPool_register_cache(LargePageCache *cache) {
    return InitOnceExecuteOnce(&largeCacheKeyOnce,
                               LargeMemoryPool_create_cache_key, NULL, NULL) &&
           FlsSetValue(largeCacheKey, cache);
}
#else
static pthread_once_t largeCacheKeyOnce = PTHREAD_ONCE_INIT;
static pthread_key_t largeCacheKey;
static bool largeCacheKeyCreated = false;

static void LargeMemoryPool_create_cache_key(void) {
    largeCacheKeyCreated =
        pthread_key_create(&largeCacheKey, LargeMemoryPool_release_cache) == 0;
}

static bool LargeMemoryPool_register_cache(LargePageCache *cache) {
    pthread_once(&largeCacheKeyOnce, LargeMemoryPool_create_cache_key);
    return largeCacheKeyCreated &&
           pthread_setspecific(largeCacheKey, cache) == 0;
}
#endif

static LargePageCache *
LargeMemoryPool_thread_cache(LargeMemoryPool *largePool) {
    LargePageCache *cache = largeThreadCache;
    if (cache == NULL) {
        cache = malloc(sizeof(LargePageCache));
        if (cache == NULL) {
            return NULL;
        }
        cache->pool = largePool;
        cache->head = NULL;
        cache->count = 0;
        if (!LargeMemoryPool_register_cache(cache)) {
            free(cache);
            return NULL;
        }
        largeThreadCache = cache;
    }
    return cache->pool == largePool ? cache : NULL;
}

static MemoryPage *LargeMemoryPool_take_cached(LargePageCache *cache,
                                               size_t size) {
    MemoryPage *page = cache->head, *previous = NULL;
    while (page != NULL && page->size < size) {
        previous = page;
        page = page->next;
    }
    if (page != NULL) {
        if (previous == NULL) {
            cache->head = page->next;
        } else {
            previous->next = page->next;
        }
        cache->count--;
    }
    return page;
}

static void LargeMemoryPool_spill(LargeMemoryPool *largePool,
                                  LargePageCache *cache) {
    MemoryPage *keepTail = cache->head;
    for (size_t i = 1; i < LARGEMEMORYPOOL_CACHE_BATCH; i++) {
        keepTail = keepTail->next;
    }
    MemoryPage *rest = keepTail->next;
    keepTail->next = NULL;
    MemoryPage *restTail = rest;
    while (restTail->next != NULL) {
        restTail = restTail->next;
    }
    cache->count = LARGEMEMORYPOOL_CACHE_BATCH;
    LargeMemoryPool_give_shared(largePool, rest, restTail);
}
#endif // SCALANATIVE_MULTITHREADING_ENABLED

MemoryPage *LargeMemoryPool_claim(LargeMemoryPool *largePool, size_t size) {
    MemoryPage *result = NULL;
#ifdef SCALANATIVE_MULTITHREADING_ENABLED
    LargePageCache *cache = LargeMemoryPool_thread_cache(largePool);
    if (cache != NULL) {
        result = LargeMemoryPool_take_cached(cache, size);
    }
#endif
    if (result == NULL) {
        mutex_lock(&largePool->lock);
        result = LargeMemoryPool_take_shared(largePool, size);
        mutex_unlock(&largePool->lock);
    }
    result->next = NULL;
    result->offset = 0;
    return result;
}

void LargeMemoryPool_reclaim(LargeMemoryPool *largePool, MemoryPage *head) {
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
    LargePageCache *cache = LargeMemoryPool_thread_cache(largePool);
    if (cache != NULL) {
        tail->next = cache->head;
        cache->head = head;
        cache->count += count;
        if (cache->count > 2 * LARGEMEMORYPOOL_CACHE_BATCH) {
            LargeMemoryPool_spill(largePool, cache);
        }
        return;
    }
#endif
    LargeMemoryPool_give_shared(largePool, head, tail);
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