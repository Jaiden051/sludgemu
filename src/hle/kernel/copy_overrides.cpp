// The C runtime's copies and fills, as titles import them: a copy into write-watched memory goes around
// the watch (see "stores sent around a watch" in core/memory_tracking.cpp) where a store of the runtime's
// own would fault page after page. Copies into memory nobody watches go straight to the runtime.

#include <string.h>

#include "core/memory.h"
#include "hle/kernel/overrides.h"

static void* __cdecl hk_memcpy(void* dst, const void* src, size_t size) {
    if (size && mem_write_watched_hint(dst, size))
        mem_copy_around_watches(dst, src, size);
    else
        memcpy(dst, src, size);
    return dst;
}

static void* __cdecl hk_memmove(void* dst, const void* src, size_t size) {
    if (size && mem_write_watched_hint(dst, size))
        mem_copy_around_watches(dst, src, size);
    else
        memmove(dst, src, size);
    return dst;
}

static void* __cdecl hk_memset(void* dst, int value, size_t size) {
    if (size && mem_write_watched_hint(dst, size))
        mem_fill_around_watches(dst, (u8)value, size);
    else
        memset(dst, value, size);
    return dst;
}

const HleExport g_copy_overrides[] = {
    HLE_EXPORT_AS(hk_memcpy, "memcpy"),
    HLE_EXPORT_AS(hk_memmove, "memmove"),
    HLE_EXPORT_AS(hk_memset, "memset"),
};
const u32 g_copy_override_count = ARRAY_COUNT(g_copy_overrides);
