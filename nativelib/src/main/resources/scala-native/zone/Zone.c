#if defined(SCALANATIVE_COMPILE_ALWAYS) ||                                     \
    defined(__SCALANATIVE_MEMORY_SAFEZONE)
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <memory.h>
#include "Zone.h"
#include "Util.h"
#include "MemoryPool.h"
#include "shared/ThreadUtil.h"

MemoryPool *scalanative_zone_default_pool = NULL;
LargeMemoryPool *scalanative_zone_default_largepool = NULL;

// Bounds nesting depth served from cache; entries leak on thread exit.
#define ZONE_CACHE_CAPACITY 8
static SN_ThreadLocal Zone *zoneCache[ZONE_CACHE_CAPACITY];
static SN_ThreadLocal int zoneCacheSize = 0;

void *scalanative_zone_open() {
    if (scalanative_zone_default_pool == NULL) {
        scalanative_zone_default_pool = MemoryPool_open();
    }
    if (scalanative_zone_default_largepool == NULL) {
        scalanative_zone_default_largepool = LargeMemoryPool_open();
    }
    Zone *zone =
        (zoneCacheSize > 0) ? zoneCache[--zoneCacheSize] : malloc(sizeof(Zone));
    zone->pool = scalanative_zone_default_pool;
    zone->page = NULL;
    zone->largePool = scalanative_zone_default_largepool;
    zone->largePage = NULL;
    return (void *)zone;
}

void scalanative_zone_close(void *_zone) {
    Zone *zone = (Zone *)_zone;
    // Reclaim borrowed pages to the memory pool.
    MemoryPool_reclaim(zone->pool, zone->page);
    LargeMemoryPool_reclaim(zone->largePool, zone->largePage);
    if (zoneCacheSize < ZONE_CACHE_CAPACITY) {
        zoneCache[zoneCacheSize++] = zone;
    } else {
        free(zone);
    }
}

MemoryPage *scalanative_zone_claim(Zone *zone, size_t size) {
    return (size <= MEMORYPOOL_PAGE_SIZE)
               ? MemoryPool_claim(zone->pool)
               : LargeMemoryPool_claim(zone->largePool, Util_pad(size, 8));
}

void *scalanative_zone_alloc(void *_zone, void *info, size_t size) {
    Zone *zone = (Zone *)_zone;
    size_t paddedSize = Util_pad(size, 8);
    bool isSmall = size <= MEMORYPOOL_PAGE_SIZE;
    MemoryPage *page = isSmall ? zone->page : zone->largePage;
    if (page == NULL || page->offset + paddedSize > page->size) {
        MemoryPage *newPage = scalanative_zone_claim(zone, size);
        newPage->next = page;
        page = newPage;
        if (isSmall) {
            zone->page = page;
        } else {
            zone->largePage = page;
        }
    }
    // Claimed pages are already zeroed, see MemoryPool_reclaim.
    void **alloc = (void **)((char *)page->start + page->offset);
    page->offset += paddedSize;
    *alloc = info;
    return (void *)alloc;
}
#endif