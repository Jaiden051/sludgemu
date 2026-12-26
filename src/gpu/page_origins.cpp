#include "gpu/page_origins.h"

#include <stdlib.h>
#include <windows.h>

#include "gpu/page_entries.h"

#define GRANULE_PAGES (1u << (PT_SEGMENT_SHIFT - MEM_PAGE_SHIFT))

struct PageOrigin {
    u32 call;           // the mapping call the page came with (0: before any)
    u32 textures : 31;  // alive, made there since
    u32 ends_reach : 1; // a reach ended here because of them
};

static struct {
    SRWLOCK lock;
    u32 calls;
    PageOrigin* granules[PT_MAX_SEGMENTS]; // by address >> PT_SEGMENT_SHIFT, made on first use
} g_origins = {SRWLOCK_INIT};

// The page's entry; nullptr outside graphics addresses, or where nothing was noted yet and `make` is false.
static PageOrigin* origin_at(u64 address, bool make) {
    u64 granule = address >> PT_SEGMENT_SHIFT;
    if (granule >= PT_MAX_SEGMENTS)
        return nullptr;
    PageOrigin*& pages = g_origins.granules[granule];
    if (!pages && make)
        pages = (PageOrigin*)calloc(GRANULE_PAGES, sizeof(PageOrigin));
    return pages ? &pages[(address >> MEM_PAGE_SHIFT) % GRANULE_PAGES] : nullptr;
}

void page_origins_mapped(const MemChange* changes, u32 count) {
    AcquireSRWLockExclusive(&g_origins.lock);
    u32 call = ++g_origins.calls;
    for (u32 i = 0; i < count; i++) {
        u64 end = (u64)changes[i].base + changes[i].size;
        for (u64 va = ALIGN_DOWN((u64)changes[i].base, MEM_PAGE_SIZE); va < end; va += MEM_PAGE_SIZE) {
            PageOrigin* p = origin_at(va, true);
            if (!p)
                break;
            *p = {call, 0, 0};
        }
    }
    ReleaseSRWLockExclusive(&g_origins.lock);
}

u32 page_origins_add_texture(u64 address, u64 size) {
    AcquireSRWLockExclusive(&g_origins.lock);
    for (u64 va = ALIGN_DOWN(address, MEM_PAGE_SIZE); va < address + size; va += MEM_PAGE_SIZE) {
        PageOrigin* p = origin_at(va, true);
        if (!p)
            break;
        p->textures++;
    }
    u32 time = g_origins.calls;
    ReleaseSRWLockExclusive(&g_origins.lock);
    return time;
}

bool page_origins_remove_texture(u64 address, u64 size, u32 time) {
    bool ended = false;
    AcquireSRWLockExclusive(&g_origins.lock);
    for (u64 va = ALIGN_DOWN(address, MEM_PAGE_SIZE); va < address + size; va += MEM_PAGE_SIZE) {
        PageOrigin* p = origin_at(va, false);
        if (!p)
            break;
        // Mapped again since, the page counts it no more.
        if (p->call > time || !p->textures || --p->textures)
            continue;
        ended = ended || p->ends_reach;
        p->ends_reach = 0;
    }
    ReleaseSRWLockExclusive(&g_origins.lock);
    return ended;
}

u64 page_origins_reach_end(u64 address, u64 end) {
    AcquireSRWLockExclusive(&g_origins.lock);
    const PageOrigin* first = origin_at(address, false);
    u32 call = first ? first->call : 0;
    for (u64 va = ALIGN_DOWN(address, MEM_PAGE_SIZE) + MEM_PAGE_SIZE; va < end; va += MEM_PAGE_SIZE) {
        PageOrigin* p = origin_at(va, false);
        if (p && p->textures && p->call != call) {
            p->ends_reach = 1;
            end = va;
        }
    }
    ReleaseSRWLockExclusive(&g_origins.lock);
    return end;
}
