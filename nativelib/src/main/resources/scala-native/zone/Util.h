#ifndef ZONE_UTIL_H
#define ZONE_UTIL_H

#include <stdlib.h>
#include "MemoryPage.h"

// `alignment` must be a power of two.
static inline size_t Util_pad(size_t addr, size_t alignment) {
    return (addr + alignment - 1) & ~(alignment - 1);
}

#endif // ZONE_UTIL_H