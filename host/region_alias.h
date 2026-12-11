#pragma once
#include <stdint.h>
#include <stdlib.h>

// Two CPU views of the same Metal allocation have different addresses. Match only complete, identical ranges
// of the same shared object. Partial overlaps and samples without a full object ID stay in the raw total.
struct pinguin_shared_range { uint64_t object, offset, size, dirty; };

static inline int pinguin_compare_ranges(const void *a, const void *b) {
    const struct pinguin_shared_range *x = a, *y = b;
    if (x->object != y->object) return x->object < y->object ? -1 : 1;
    if (x->offset != y->offset) return x->offset < y->offset ? -1 : 1;
    if (x->size != y->size) return x->size < y->size ? -1 : 1;
    return 0;
}

static inline uint64_t pinguin_repeated_bytes(struct pinguin_shared_range *ranges, size_t count) {
    if (count < 2) return 0;
    qsort(ranges, count, sizeof(*ranges), pinguin_compare_ranges);
    uint64_t repeated = 0, largest = 0;
    for (size_t i = 0; i < count; i++) {
        if (!ranges[i].object) continue;
        if (!i || pinguin_compare_ranges(&ranges[i - 1], &ranges[i])) largest = 0;
        // A page can change between observations. Keep the largest dirty count for this object range.
        uint64_t dirty = ranges[i].dirty;
        repeated += dirty < largest ? dirty : largest;
        if (dirty > largest) largest = dirty;
    }
    return repeated;
}
