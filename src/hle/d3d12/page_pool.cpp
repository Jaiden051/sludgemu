// Page pools: title memory registered as the source of GPU page mapping copies
// (ID3D12CommandQueue::CopyPageMappingsX), which titles use to stream resources in and out without
// touching CPU mappings.

#include <stdlib.h>

#include "common/log.h"
#include "core/memory.h"
#include "hle/d3d12/d3d12_objects.h"
#include "hle/d3d12/texture_sync.h"

#define MAX_PAGE_POOLS 64

struct PagePool {
    u64 base; // 0 = free slot
    u32 page_count;
    u32 flags;
};

static struct {
    PagePool pools[MAX_PAGE_POOLS];
    SRWLOCK lock;
} g_page_pools = {{}, SRWLOCK_INIT};

#define REGISTER_PAGE_POOL_FLAG_2MB_PAGES 0x1

HRESULT console_register_page_pool(u64 address, u32 page_count, u32 flags, HANDLE* handle) {
    if (!handle || page_count == 0 || (address & (MEM_PAGE_SIZE - 1)))
        return E_INVALIDARG;
    MemRange range;
    if (!mem_query_range((const void*)address, &range) ||
        (u64)page_count * MEM_PAGE_SIZE > (u64)(range.base + range.size) - address) {
        LOG_E("d3d12", "page pool 0x%llx (%u pages) is not inside one range of title memory", address,
              page_count);
        return E_INVALIDARG;
    }
    AcquireSRWLockExclusive(&g_page_pools.lock);
    u32 slot = 0;
    while (slot < MAX_PAGE_POOLS && g_page_pools.pools[slot].base)
        slot++;
    if (slot < MAX_PAGE_POOLS)
        g_page_pools.pools[slot] = {address, page_count, flags};
    ReleaseSRWLockExclusive(&g_page_pools.lock);
    if (slot == MAX_PAGE_POOLS)
        return E_OUTOFMEMORY;
    *handle = (HANDLE)(uptr)(slot + 1);
    LOG_I("d3d12", "page pool %u: 0x%llx, %u pages (%llu MiB)%s", slot, address, page_count,
          ((u64)page_count * MEM_PAGE_SIZE) >> 20,
          (flags & REGISTER_PAGE_POOL_FLAG_2MB_PAGES) ? ", 2 MiB pages" : "");
    return S_OK;
}

HRESULT console_unregister_page_pool(HANDLE handle) {
    uptr slot = (uptr)handle - 1;
    if (slot >= MAX_PAGE_POOLS)
        return E_INVALIDARG;
    AcquireSRWLockExclusive(&g_page_pools.lock);
    bool registered = g_page_pools.pools[slot].base != 0;
    g_page_pools.pools[slot] = {};
    ReleaseSRWLockExclusive(&g_page_pools.lock);
    return registered ? S_OK : E_INVALIDARG;
}

// The frames a range puts at consecutive pages (`unit` of ours to one of the call's), written to `frames`:
// MEM_INVALID_PFN where it unmaps.
static bool range_frames(const ConsolePageRange& r, u64 pool, u32 pool_pages, u64 unit, u64* frames) {
    u64 pages = (u64)r.page_count * unit;
    if (r.type == PAGE_RANGE_NULL) {
        for (u64 k = 0; k < pages; k++)
            frames[k] = MEM_INVALID_PFN;
        return true;
    }
    if (r.type != PAGE_RANGE_INCREMENTING && r.type != PAGE_RANGE_CONSTANT)
        return false;
    u64 needed = r.type == PAGE_RANGE_CONSTANT ? 1 : r.page_count;
    if ((u64)r.first_page + needed > pool_pages)
        return false;
    const void* source = (const void*)(pool + (((u64)r.first_page * unit) << MEM_PAGE_SHIFT));
    if (!mem_frames_at(source, needed * unit, frames))
        return false;
    for (u64 k = needed * unit; k < pages; k++)
        frames[k] = frames[k % unit]; // the one page, again and again
    return true;
}

// Lists the pages of all batches in the order the call names them, with the frame each gets: a page named
// twice ends up with the last. False if a range is invalid.
static bool list_pages(u32 batch_count, const ConsolePageBatch* batches, u64 pool, u32 pool_pages, u64 unit,
                       void** pages, u64* frames, u64* page_count) {
    u64 n = 0;
    for (u32 b = 0; b < batch_count; b++) {
        u64 dest = batches[b].destination;
        for (u32 i = 0; i < batches[b].range_count; i++) {
            const ConsolePageRange& r = batches[b].ranges[i];
            u64 count = (u64)r.page_count * unit;
            if (r.type != PAGE_RANGE_SKIP && count) {
                if (!range_frames(r, pool, pool_pages, unit, frames + n))
                    return false;
                for (u64 k = 0; k < count; k++)
                    pages[n++] = (void*)(dest + (k << MEM_PAGE_SHIFT));
            }
            dest += count << MEM_PAGE_SHIFT;
        }
    }
    *page_count = n;
    return true;
}

// Changes the mappings right away: titles change mappings of memory the GPU is done with (they wait on
// fences first), so doing it on the CPU timeline keeps the order that matters. Ranges are often a page
// each, all over the pool's address space: they all go in one call, whose locks and listeners cost
// more than its pages.
HRESULT console_copy_page_mappings(u32 batch_count, const ConsolePageBatch* batches, u64 pool, u32 pool_pages,
                                   u32 flags) {
    const u64 unit = (flags & PAGE_MAPPING_FLAG_2MB_PAGES) ? MiB(2) / MEM_PAGE_SIZE : 1; // our pages per page
    u64 total = 0;
    for (u32 b = 0; b < batch_count; b++) {
        const ConsolePageBatch& batch = batches[b];
        if (!batch.ranges && batch.range_count)
            return E_INVALIDARG;
        u64 span = 0;
        for (u32 i = 0; i < batch.range_count; i++)
            span += (u64)batch.ranges[i].page_count * unit;
        total += span;
        if (texture_sync_trace_overlaps(batch.destination, span << MEM_PAGE_SHIFT)) {
            LOG_I("d3d12",
                  "texture trace: page mapping copy to 0x%llx from pool 0x%llx (%u pages), flags 0x%x, %u "
                  "ranges:",
                  batch.destination, pool, pool_pages, flags, batch.range_count);
            for (u32 i = 0; i < batch.range_count && i < 32; i++)
                LOG_I("d3d12", "texture trace:   type %u, pool page %u, %u pages", batch.ranges[i].type,
                      batch.ranges[i].first_page, batch.ranges[i].page_count);
        }
    }
    if (!total)
        return S_OK;

    // Per page: its address and the frame it gets.
    u64 few[2 * 256];
    u64* memory = total <= 256 ? few : (u64*)malloc(total * 2 * sizeof(u64));
    if (!memory)
        return E_OUTOFMEMORY;
    void** pages = (void**)memory;
    u64* frames = memory + total;
    u64 count = 0;
    bool ok = list_pages(batch_count, batches, pool, pool_pages, unit, pages, frames, &count) &&
              mem_map_physical_scatter(pages, count, frames);
    if (memory != few)
        free(memory);
    if (!ok)
        LOG_W("d3d12", "a page mapping copy (%u batches, pool 0x%llx, %u pages) failed", batch_count, pool,
              pool_pages);
    return ok ? S_OK : E_INVALIDARG;
}
