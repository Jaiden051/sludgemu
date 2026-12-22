// Console ID3D12CommandAllocator.

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "gpu/gpu.h"
#include "gpu/page_tables.h"
#include "gpu/upload_attempt.h"
#include "hle/d3d12/allocator_scratch.h"
#include "hle/d3d12/d3d12_objects.h"
#include "hle/d3d12/d3d12_tables.h"
#include "hle/xmem/xmem.h"

static const GUID* const k_allocator_iids[] = {&__uuidof(ID3D12Object), &__uuidof(ID3D12DeviceChild),
                                               &__uuidof(ID3D12Pageable), &__uuidof(ID3D12CommandAllocator)};

static void allocator_destroy(void* object);

static const ConsoleClass k_allocator_class = {"ID3D12CommandAllocator", k_allocator_iids,
                                               ARRAY_COUNT(k_allocator_iids), allocator_destroy};

static void* const* g_allocator_table = nullptr;
static volatile long g_allocator_live = 0;
static volatile long g_allocator_desktop_live = 0;
static SRWLOCK g_allocator_desktop_lock = SRWLOCK_INIT;
static volatile LONG64 g_allocator_scratch_bytes = 0;
static volatile LONG64 g_allocator_upload_bytes = 0;

void console_command_allocator_usage(u32* count, u32* desktop_count, u64* scratch_bytes, u64* upload_bytes) {
    long c = *(const volatile long*)&g_allocator_live;
    long d = *(const volatile long*)&g_allocator_desktop_live;
    LONG64 s = *(const volatile LONG64*)&g_allocator_scratch_bytes;
    LONG64 u = *(const volatile LONG64*)&g_allocator_upload_bytes;
    *count = c > 0 ? (u32)c : 0;
    *desktop_count = d > 0 ? (u32)d : 0;
    *scratch_bytes = s > 0 ? (u64)s : 0;
    *upload_bytes = u > 0 ? (u64)u : 0;
}

ID3D12CommandAllocator* console_allocator_desktop(ConsoleCommandAllocator* self) {
    if (!self)
        return nullptr;
    ID3D12CommandAllocator* desktop = *(ID3D12CommandAllocator* volatile*)&self->desktop;
    if (desktop)
        return desktop;
    AcquireSRWLockExclusive(&g_allocator_desktop_lock);
    desktop = self->desktop;
    if (!desktop) {
        HRESULT hr = gpu_device()->CreateCommandAllocator(self->type, IID_PPV_ARGS(&desktop));
        if (FAILED(hr)) {
            if (!gpu_device_lost(hr))
                LOG_E("d3d12", "CreateCommandAllocator(type %d) failed (0x%08lx)", self->type,
                      (unsigned long)hr);
            desktop = nullptr;
        } else {
            // The console object owns it (released with the object) and forwards names and private data.
            console_private(self)->desktop = desktop;
            InterlockedExchangePointer((void* volatile*)&self->desktop, desktop);
            InterlockedIncrement(&g_allocator_desktop_live);
        }
    }
    ReleaseSRWLockExclusive(&g_allocator_desktop_lock);
    return desktop;
}

// --- pooled spill desktop command allocators ----------------------------------------------------------
//
// Segments beyond ALLOCATOR_PRIMARY_MAX_SEGMENTS route to tiered LIFO spill allocators that are reset
// and returned to this bounded pool on allocator_reset(). Keeping burst recordings off primary
// allocators prevents FIFO-rotated allocators from each retaining multi-MiB driver chunks forever.

#define SPILL_POOL_MAX          128u
#define SPILL_POOL_IDLE_MS      30000u
#define SPILL_POOL_TRIM_STEP_MS 5000u

struct PooledSpill {
    ID3D12CommandAllocator* allocator;
    D3D12_COMMAND_LIST_TYPE type;
    u8 tier;
    u64 parked_ms;
};

static SRWLOCK g_spill_pool_lock = SRWLOCK_INIT;
static PooledSpill g_spill_pool[SPILL_POOL_MAX];
static u32 g_spill_pool_count = 0;
static volatile long g_spill_pool_count_approx = 0;
static volatile LONG64 g_spill_pool_trim_ms = 0;

static u32 spill_pool_collect_idle_locked(u64 now, IUnknown** retire_out, u32 retire_cap) {
    u32 retire_n = 0;
    u32 kept = 0;
    for (u32 i = 0; i < g_spill_pool_count; i++) {
        const PooledSpill& e = g_spill_pool[i];
        if (retire_n < retire_cap && now >= e.parked_ms && now - e.parked_ms >= SPILL_POOL_IDLE_MS) {
            InterlockedDecrement(&g_allocator_desktop_live);
            retire_out[retire_n++] = e.allocator;
        } else {
            g_spill_pool[kept++] = e;
        }
    }
    g_spill_pool_count = kept;
    InterlockedExchange(&g_spill_pool_count_approx, (long)kept);
    return retire_n;
}

static ID3D12CommandAllocator* spill_pool_take(D3D12_COMMAND_LIST_TYPE type, u32 tier, HRESULT* out_hr) {
    *out_hr = S_OK;
    ID3D12CommandAllocator* picked = nullptr;
    if (g_spill_pool_count_approx > 0) {
        u64 now = GetTickCount64();
        IUnknown* to_retire[SPILL_POOL_MAX];
        u32 retire_n = 0;
        AcquireSRWLockExclusive(&g_spill_pool_lock);
        for (u32 i = g_spill_pool_count; i > 0; i--) {
            u32 idx = i - 1;
            if (g_spill_pool[idx].type == type && g_spill_pool[idx].tier == (u8)tier) {
                picked = g_spill_pool[idx].allocator;
                u32 tail = g_spill_pool_count - 1 - idx;
                if (tail)
                    memmove(&g_spill_pool[idx], &g_spill_pool[idx + 1], tail * sizeof(PooledSpill));
                g_spill_pool_count--;
                InterlockedExchange(&g_spill_pool_count_approx, (long)g_spill_pool_count);
                break;
            }
        }
        retire_n = spill_pool_collect_idle_locked(now, to_retire, ARRAY_COUNT(to_retire));
        ReleaseSRWLockExclusive(&g_spill_pool_lock);
        if (retire_n)
            gpu_retire_batch(to_retire, retire_n);
        if (picked)
            return picked;
    }
    HRESULT hr = gpu_device()->CreateCommandAllocator(type, IID_PPV_ARGS(&picked));
    if (FAILED(hr)) {
        *out_hr = hr;
        // OOM is logged once, as the degradation warning in console_allocator_next_segment.
        if (!gpu_device_lost(hr) && !allocator_spill_may_degrade(hr))
            LOG_E("d3d12", "CreateCommandAllocator(spill type %d tier %u) failed (0x%08lx)", type, tier,
                  (unsigned long)hr);
        return nullptr;
    }
    InterlockedIncrement(&g_allocator_desktop_live);
    return picked;
}

// Parks an already-reset spill allocator in the bounded pool (allocator_reset Resets first and only
// parks when every Reset succeeded); overflow and idle entries are retired outside the lock.
static void spill_pool_park(D3D12_COMMAND_LIST_TYPE type, u32 tier, ID3D12CommandAllocator* alloc) {
    u64 now = GetTickCount64();
    IUnknown* to_retire[SPILL_POOL_MAX];
    u32 retire_n = 0;
    bool overflow = false;
    AcquireSRWLockExclusive(&g_spill_pool_lock);
    retire_n = spill_pool_collect_idle_locked(now, to_retire, ARRAY_COUNT(to_retire));
    if (g_spill_pool_count < SPILL_POOL_MAX) {
        g_spill_pool[g_spill_pool_count++] = {alloc, type, (u8)tier, now};
        InterlockedExchange(&g_spill_pool_count_approx, (long)g_spill_pool_count);
    } else {
        InterlockedDecrement(&g_allocator_desktop_live);
        overflow = true;
    }
    ReleaseSRWLockExclusive(&g_spill_pool_lock);
    if (retire_n)
        gpu_retire_batch(to_retire, retire_n);
    if (overflow)
        gpu_retire(alloc);
}

static void spill_pool_trim_if_due() {
    if (g_spill_pool_count_approx <= 0)
        return;
    u64 now = GetTickCount64();
    LONG64 last = g_spill_pool_trim_ms;
    if (now - (u64)last < SPILL_POOL_TRIM_STEP_MS ||
        InterlockedCompareExchange64(&g_spill_pool_trim_ms, (LONG64)now, last) != last)
        return;
    IUnknown* to_retire[SPILL_POOL_MAX];
    AcquireSRWLockExclusive(&g_spill_pool_lock);
    u32 retire_n = spill_pool_collect_idle_locked(now, to_retire, ARRAY_COUNT(to_retire));
    ReleaseSRWLockExclusive(&g_spill_pool_lock);
    if (retire_n)
        gpu_retire_batch(to_retire, retire_n);
}

ID3D12CommandAllocator* console_allocator_next_segment(ConsoleCommandAllocator* self) {
    if (!self)
        return nullptr;
    s32 tier = allocator_segment_tier(self->segments_recorded, self->spill_failed);
    if (tier < 0)
        return console_allocator_desktop(self); // primary range, or degraded (sticky until Reset)
    if (!self->spills[tier]) {
        HRESULT hr = S_OK;
        self->spills[tier] = spill_pool_take(self->type, (u32)tier, &hr);
        if (!self->spills[tier] && allocator_spill_may_degrade(hr)) {
            // Optional spill unavailable for plain OOM: carry this allocator's remaining segments
            // on its primary (logged degradation) and stick to that until the next successful
            // Reset, so the failing creation is not retried per segment. Other failures stay
            // explicit (nullptr) below.
            self->spill_failed = true;
            LOG_W("d3d12",
                  "spill command allocator tier %u unavailable (0x%08lx); recording segments of this "
                  "allocator on its primary until its next reset",
                  (u32)tier, (unsigned long)hr);
            return console_allocator_desktop(self);
        }
    }
    return self->spills[tier];
}

void console_allocator_segment_recorded(ConsoleCommandAllocator* self) {
    self->segments_recorded++;
}

// --- memory for AllocateFromCommandAllocatorX ------------------------------------------------------
//
// Titles write constants and small buffers there with the CPU for the GPU to read, as into command
// memory: write-combined GPU memory, chunks of CHUNK_BYTES (or one allocation's size, if larger).

#define CHUNK_BYTES     MiB(1)
#define CHUNK_ALIGNMENT KiB(64)

static u64 chunk_attributes(u32 size) {
    return xmem_d3d_attributes(XMEM_D3D_OBJECT_RESOURCE, XMEM_TYPE_GRAPHICS_WRITECOMBINE, size,
                               CHUNK_ALIGNMENT, false);
}

static void allocator_destroy(void* object) {
    ConsoleCommandAllocator* self = (ConsoleCommandAllocator*)object;
    // Titles release allocators once the GPU is done with their recordings, as with the command memory.
    for (u32 i = 0; i < self->chunk_count; i++)
        xmem_free(self->chunks[i].memory, chunk_attributes(self->chunks[i].size));
    free(self->chunks);
    for (u32 i = 0; i < self->scratch_count; i++) {
        InterlockedAdd64(&g_allocator_scratch_bytes, -(LONG64)self->scratch[i].size);
        gpu_retire(self->scratch[i].buffer);
    }
    free(self->scratch);
    for (u32 i = 0; i < self->upload_count; i++) {
        InterlockedAdd64(&g_allocator_upload_bytes, -(LONG64)self->upload[i].size);
        gpu_retire(self->upload[i].buffer); // unmapped with the release
    }
    free(self->upload);
    console_allocator_release_relocations(self);
    free(self->relocation_runs);
    console_allocator_release_pt_pins(self);
    free(self->pt_pins);
    self->pt_pins = nullptr;
    self->pt_pin_capacity = 0;
    for (u32 t = 0; t < ALLOCATOR_SPILL_TIERS; t++) {
        if (self->spills[t]) {
            InterlockedDecrement(&g_allocator_desktop_live);
            gpu_retire(self->spills[t]);
            self->spills[t] = nullptr;
        }
    }
    if (self->desktop) { // retired with the console object
        InterlockedDecrement(&g_allocator_desktop_live);
        self->desktop = nullptr;
    }
    InterlockedDecrement(&g_allocator_live);
}

void* console_allocator_allocate(ConsoleCommandAllocator* self, u32 size, u32 alignment) {
    if (!alignment)
        alignment = 1;
    if ((alignment & (alignment - 1)) || alignment > CHUNK_ALIGNMENT || size > UINT32_MAX - CHUNK_ALIGNMENT) {
        LOG_W("d3d12", "AllocateFromCommandAllocatorX(%u bytes, alignment %u): invalid request", size,
              alignment);
        return nullptr;
    }
    // The current chunk, then the next ones (kept from earlier recordings), then a new one.
    for (;;) {
        if (self->current_chunk < self->chunk_count) {
            AllocatorChunk& c = self->chunks[self->current_chunk];
            u32 at = (u32)ALIGN_UP((u64)self->chunk_used, alignment);
            if ((u64)at + size <= c.size) {
                self->chunk_used = at + size;
                return c.memory + at;
            }
            self->current_chunk++;
            self->chunk_used = 0;
            continue;
        }
        u32 chunk_size = size > CHUNK_BYTES ? (u32)ALIGN_UP((u64)size, CHUNK_ALIGNMENT) : CHUNK_BYTES;
        AllocatorChunk* grown =
            (AllocatorChunk*)realloc(self->chunks, (self->chunk_count + 1) * sizeof(AllocatorChunk));
        if (!grown)
            return nullptr;
        self->chunks = grown;
        u8* memory = (u8*)xmem_alloc(chunk_size, chunk_attributes(chunk_size));
        if (!memory) {
            LOG_E("d3d12", "AllocateFromCommandAllocatorX: no memory for a chunk of %u KiB",
                  chunk_size >> 10);
            return nullptr;
        }
        self->chunks[self->chunk_count++] = {memory, chunk_size};
        // current_chunk == the new chunk's index: the loop allocates from it
    }
}

// --- scratch memory for our own work -------------------------------------------------------------------
//
// Small chunks (64 KiB) stay resident on each allocator for per-draw indirect checks. Larger chunks
// (used by batched BVH builds and world rehydration) are detached on allocator_reset() and recycled
// through a bounded global pool (hle/d3d12/allocator_scratch.h) so hundreds of idle allocators don't
// pin peak BVH scratch VRAM across the session.

struct PooledScratch {
    ID3D12Resource* buffer;
    u32 size;
    u64 parked_ms;
};

static SRWLOCK g_scratch_pool_lock = SRWLOCK_INIT;
static PooledScratch g_scratch_pool[ALLOCATOR_SCRATCH_POOL_MAX_BUFS];
static u32 g_scratch_pool_count = 0;
static volatile long g_scratch_pool_count_approx = 0;
static u64 g_scratch_pool_bytes = 0;
static volatile LONG64 g_scratch_pool_trim_ms = 0;

static u32 scratch_pool_collect_idle_locked(u64 now, IUnknown** retire_out, u32 retire_cap) {
    u32 retire_n = 0;
    u32 kept = 0;
    for (u32 i = 0; i < g_scratch_pool_count; i++) {
        PooledScratch& e = g_scratch_pool[i];
        if (retire_n < retire_cap && now >= e.parked_ms &&
            now - e.parked_ms >= ALLOCATOR_SCRATCH_POOL_IDLE_MS) {
            g_scratch_pool_bytes -= e.size;
            InterlockedAdd64(&g_allocator_scratch_bytes, -(LONG64)e.size);
            retire_out[retire_n++] = e.buffer;
        } else {
            g_scratch_pool[kept++] = e;
        }
    }
    g_scratch_pool_count = kept;
    InterlockedExchange(&g_scratch_pool_count_approx, (long)kept);
    return retire_n;
}

static ID3D12Resource* scratch_pool_take(u32 need, u32* actual_size) {
    if (*(const volatile long*)&g_scratch_pool_count_approx <= 0)
        return nullptr;
    u64 max_size = allocator_scratch_pool_max_match(need);
    u64 now = GetTickCount64();
    IUnknown* to_retire[ALLOCATOR_SCRATCH_POOL_MAX_BUFS];
    u32 retire_n = 0;
    ID3D12Resource* picked = nullptr;
    u32 picked_size = 0;

    AcquireSRWLockExclusive(&g_scratch_pool_lock);
    u32 best = ALLOCATOR_SCRATCH_POOL_MAX_BUFS;
    for (u32 i = 0; i < g_scratch_pool_count; i++) {
        const PooledScratch& e = g_scratch_pool[i];
        if (e.size >= need && e.size <= max_size &&
            (best == ALLOCATOR_SCRATCH_POOL_MAX_BUFS || e.size < g_scratch_pool[best].size))
            best = i;
    }
    if (best < g_scratch_pool_count) {
        picked = g_scratch_pool[best].buffer;
        picked_size = g_scratch_pool[best].size;
        g_scratch_pool_bytes -= picked_size;
        g_scratch_pool[best] = g_scratch_pool[--g_scratch_pool_count];
        InterlockedExchange(&g_scratch_pool_count_approx, (long)g_scratch_pool_count);
    }
    retire_n = scratch_pool_collect_idle_locked(now, to_retire, ARRAY_COUNT(to_retire));
    ReleaseSRWLockExclusive(&g_scratch_pool_lock);

    if (retire_n)
        gpu_retire_batch(to_retire, retire_n);
    if (picked)
        *actual_size = picked_size;
    return picked;
}

static void scratch_pool_return(const AllocatorScratch* chunks, u32 count) {
    u64 now = GetTickCount64();
    u32 idx = 0;
    while (idx < count) {
        IUnknown* to_retire[96];
        u32 retire_n = 0;
        AcquireSRWLockExclusive(&g_scratch_pool_lock);
        if (idx == 0)
            retire_n = scratch_pool_collect_idle_locked(now, to_retire, ARRAY_COUNT(to_retire));
        while (idx < count && retire_n + ALLOCATOR_SCRATCH_POOL_MAX_BUFS + 1 <= ARRAY_COUNT(to_retire)) {
            const AllocatorScratch& c = chunks[idx++];
            u32 sizes[ALLOCATOR_SCRATCH_POOL_MAX_BUFS];
            u64 parked[ALLOCATOR_SCRATCH_POOL_MAX_BUFS];
            for (u32 i = 0; i < g_scratch_pool_count; i++) {
                sizes[i] = g_scratch_pool[i].size;
                parked[i] = g_scratch_pool[i].parked_ms;
            }
            if (allocator_scratch_pool_can_admit(sizes, parked, g_scratch_pool_count, g_scratch_pool_bytes,
                                                 c.size, now)) {
                while (g_scratch_pool_count >= ALLOCATOR_SCRATCH_POOL_MAX_BUFS ||
                       g_scratch_pool_bytes + c.size > ALLOCATOR_SCRATCH_POOL_MAX_BYTES) {
                    s32 vic = allocator_scratch_pool_pick_victim(sizes, parked, g_scratch_pool_count, now);
                    if (vic < 0)
                        break;
                    g_scratch_pool_bytes -= g_scratch_pool[vic].size;
                    InterlockedAdd64(&g_allocator_scratch_bytes, -(LONG64)g_scratch_pool[vic].size);
                    to_retire[retire_n++] = g_scratch_pool[vic].buffer;
                    u32 last = --g_scratch_pool_count;
                    g_scratch_pool[vic] = g_scratch_pool[last];
                    sizes[vic] = sizes[last];
                    parked[vic] = parked[last];
                }
                g_scratch_pool[g_scratch_pool_count++] = {c.buffer, c.size, now};
                g_scratch_pool_bytes += c.size;
            } else {
                InterlockedAdd64(&g_allocator_scratch_bytes, -(LONG64)c.size);
                to_retire[retire_n++] = c.buffer;
            }
        }
        InterlockedExchange(&g_scratch_pool_count_approx, (long)g_scratch_pool_count);
        ReleaseSRWLockExclusive(&g_scratch_pool_lock);
        if (retire_n)
            gpu_retire_batch(to_retire, retire_n);
    }
}

static void scratch_pool_trim_if_due() {
    if (*(const volatile long*)&g_scratch_pool_count_approx <= 0)
        return;
    u64 now = GetTickCount64();
    LONG64 last = *(const volatile LONG64*)&g_scratch_pool_trim_ms;
    if (now - (u64)last < 1000 ||
        InterlockedCompareExchange64(&g_scratch_pool_trim_ms, (LONG64)now, last) != last)
        return;
    IUnknown* to_retire[ALLOCATOR_SCRATCH_POOL_MAX_BUFS];
    AcquireSRWLockExclusive(&g_scratch_pool_lock);
    u32 retire_n = scratch_pool_collect_idle_locked(now, to_retire, ARRAY_COUNT(to_retire));
    ReleaseSRWLockExclusive(&g_scratch_pool_lock);
    if (retire_n)
        gpu_retire_batch(to_retire, retire_n);
}

static ID3D12Resource* scratch_buffer(u64 size) {
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC1 desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* buffer = nullptr;
    HRESULT hr = gpu_device()->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                        nullptr, IID_PPV_ARGS(&buffer));
    if (FAILED(hr)) {
        if (!gpu_device_lost(hr))
            LOG_E("d3d12", "cannot create %llu KiB of command allocator scratch memory (0x%08lx)", size >> 10,
                  (unsigned long)hr);
        return nullptr;
    }
    gpu_set_name(buffer, "command allocator scratch (%llu KiB)", size >> 10);
    return buffer;
}

bool console_allocator_scratch(ConsoleCommandAllocator* self, u64 size, ID3D12Resource** buffer,
                               u64* offset) {
    if (size > UINT32_MAX - ALLOCATOR_SCRATCH_CHUNK_BYTES)
        return false;
    // Best-fit across existing chunks on this allocator so a large BVH request does not permanently
    // abandon megabytes of free tail space in earlier chunks for subsequent smaller allocations.
    u32 best = self->scratch_count;
    u64 best_at = 0;
    u32 best_rem = UINT32_MAX;
    for (u32 i = 0; i < self->scratch_count; i++) {
        const AllocatorScratch& c = self->scratch[i];
        u64 at = ALIGN_UP((u64)c.used, ALLOCATOR_SCRATCH_ALIGNMENT);
        if (at + size <= c.size) {
            u32 rem = (u32)(c.size - (at + size));
            if (best == self->scratch_count || rem < best_rem) {
                best = i;
                best_at = at;
                best_rem = rem;
            }
        }
    }
    if (best < self->scratch_count) {
        self->scratch[best].used = (u32)(best_at + size);
        *buffer = self->scratch[best].buffer;
        *offset = best_at;
        return true;
    }
    // Only requests past a chunk get large buckets: an allocator that merely fills its first chunk
    // with small requests takes another 64 KiB chunk (from the pool if one is idle).
    bool pooled = size > ALLOCATOR_SCRATCH_CHUNK_BYTES || self->scratch_count > 0;
    u32 chunk_size = allocator_scratch_bucket_size(size);
    AllocatorScratch* grown =
        (AllocatorScratch*)realloc(self->scratch, (self->scratch_count + 1) * sizeof(AllocatorScratch));
    if (!grown)
        return false;
    self->scratch = grown;
    u32 actual_size = chunk_size;
    ID3D12Resource* b = pooled ? scratch_pool_take(chunk_size, &actual_size) : nullptr;
    if (!b) {
        b = scratch_buffer(chunk_size);
        if (!b)
            return false;
        actual_size = chunk_size;
        InterlockedAdd64(&g_allocator_scratch_bytes, (LONG64)actual_size);
    }
    self->scratch[self->scratch_count++] = {b, actual_size, (u32)size};
    *buffer = b;
    *offset = 0;
    return true;
}

// --- upload memory for our own work --------------------------------------------------------------------
//
// Small too: 64 bytes per batched indirect record check, made only once a recording needs it.

#define UPLOAD_BYTES KiB(64)

static ID3D12Resource* upload_buffer(u32 size, u8** cpu) {
    D3D12_RESOURCE_DESC1 desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    // Shared attempt policy (gpu/upload_attempt.h): GPU_UPLOAD when supported, then upload heap.
    UploadHeapAttemptSpec specs[3];
    u32 spec_count = upload_heap_attempt_specs(true, false, gpu_upload_heap(), false, specs);
    UploadHeapDeviceCtx ctx = {gpu_device(), &desc, &mapped, true};
    UploadHeapOps ops = {upload_heap_device_create, upload_heap_device_map, upload_heap_device_release,
                         gpu_device_lost, &ctx};
    void* resource = nullptr;
    HRESULT hr = run_upload_heap_attempts(specs, spec_count, ops, &resource, nullptr);
    ID3D12Resource* buffer = (ID3D12Resource*)resource;
    if (FAILED(hr)) {
        if (!gpu_device_lost(hr))
            LOG_E_ONCE("d3d12", "cannot create %u KiB of command allocator upload memory (0x%08lx)",
                       size >> 10, (unsigned long)hr); // retried per ExecuteIndirect: logged once
        return nullptr;
    }
    gpu_set_name(buffer, "command allocator upload (%u KiB)", size >> 10);
    *cpu = (u8*)mapped;
    return buffer;
}

bool console_allocator_upload(ConsoleCommandAllocator* self, u32 size, u32 alignment, u8** cpu,
                              ID3D12Resource** buffer, u64* offset) {
    if (!alignment || (alignment & (alignment - 1)) || alignment > UPLOAD_BYTES ||
        size > UINT32_MAX - UPLOAD_BYTES)
        return false;
    for (;;) {
        if (self->upload_current < self->upload_count) {
            AllocatorUpload& c = self->upload[self->upload_current];
            u64 at = ALIGN_UP((u64)self->upload_used, alignment);
            if (at + size <= c.size) {
                self->upload_used = (u32)(at + size);
                *cpu = c.cpu + at;
                *buffer = c.buffer;
                *offset = at;
                return true;
            }
            self->upload_current++;
            self->upload_used = 0;
            continue;
        }
        u32 chunk_size = size > UPLOAD_BYTES ? (u32)ALIGN_UP((u64)size, UPLOAD_BYTES) : UPLOAD_BYTES;
        AllocatorUpload* grown =
            (AllocatorUpload*)realloc(self->upload, (self->upload_count + 1) * sizeof(AllocatorUpload));
        if (!grown)
            return false;
        self->upload = grown;
        u8* mapped = nullptr;
        ID3D12Resource* b = upload_buffer(chunk_size, &mapped);
        if (!b)
            return false;
        self->upload[self->upload_count++] = {b, mapped, chunk_size};
        InterlockedAdd64(&g_allocator_upload_bytes, (LONG64)chunk_size);
        // upload_current == the new chunk's index: the loop allocates from it
    }
}

u32 console_allocator_upload_room(const ConsoleCommandAllocator* self) {
    if (self->upload_current >= self->upload_count)
        return 0;
    return self->upload[self->upload_current].size - self->upload_used;
}

bool console_allocator_has_pt_pin(const ConsoleCommandAllocator* allocator, u64 address, u64 size) {
    if (!allocator || !allocator->pt_pin_count)
        return false;
    return pt_pin_cache_contains(allocator->pt_pins, allocator->pt_pin_count, allocator->pt_pin_hash, address,
                                 size);
}

void console_allocator_add_pt_pin(ConsoleCommandAllocator* allocator, u64 page_base, u64 page_bytes) {
    if (!allocator || !page_bytes)
        return;
    if (pt_pin_cache_contains(allocator->pt_pins, allocator->pt_pin_count, allocator->pt_pin_hash, page_base,
                              page_bytes)) {
        gpu_page_tables_view_unpin(page_base, page_bytes);
        return;
    }
    if (allocator->pt_pin_count == allocator->pt_pin_capacity) {
        u32 capacity = allocator->pt_pin_capacity ? allocator->pt_pin_capacity * 2 : 32;
        PtPinSpan* grown = (PtPinSpan*)realloc(allocator->pt_pins, capacity * sizeof(PtPinSpan));
        if (!grown)
            FATAL("out of memory tracking allocator page-table pins");
        allocator->pt_pins = grown;
        allocator->pt_pin_capacity = capacity;
    }
    allocator->pt_pins[allocator->pt_pin_count++] = {page_base, page_bytes};
    pt_pin_cache_insert(allocator->pt_pin_hash, page_base, allocator->pt_pin_count);
}

void console_allocator_release_pt_pins(ConsoleCommandAllocator* allocator) {
    if (!allocator || !allocator->pt_pin_count)
        return;
    for (u32 i = 0; i < allocator->pt_pin_count; i++)
        gpu_page_tables_view_unpin(allocator->pt_pins[i].base, allocator->pt_pins[i].bytes);
    allocator->pt_pin_count = 0;
    memset(allocator->pt_pin_hash, 0, sizeof(allocator->pt_pin_hash));
}

// --- entries -----------------------------------------------------------------------------------------

static HRESULT WINAPI allocator_reset(ConsoleCommandAllocator* self) {
    // Title contract (ID3D12CommandAllocator::Reset): reset only with no recording in progress on
    // this allocator and the GPU (and any parent bundle execution) finished with its recordings --
    // after the fence of its last submission. Nothing internal resets a title allocator: queue
    // backlog and bundle paths record on pool lists or retire per-instance, never Reset this
    // allocator, and their work is covered by that same fence. Driver success is not treated as
    // completion proof beyond this contract.
    //
    // Reset order: normally spill tiers descending (the highest tier present holds the last-used
    // segments, where an active recording shows), then primary (the only one when no spill was
    // used). While spill degradation is sticky the recording ran on the primary, so it resets
    // first instead. Any failure returns its HRESULT with all state held for a retry; only when
    // every Reset succeeds is anything cleared or parked.
    auto reset_spills = [&]() -> HRESULT {
        for (s32 t = (s32)ALLOCATOR_SPILL_TIERS - 1; t >= 0; t--) {
            if (!self->spills[t])
                continue;
            HRESULT shr = self->spills[t]->Reset();
            if (FAILED(shr)) {
                if (!gpu_device_lost(shr))
                    LOG_W_ONCE("d3d12",
                               "spill command allocator tier %u reset failed (0x%08lx); allocator reset aborted",
                               (u32)t, (unsigned long)shr);
                return shr;
            }
        }
        return S_OK;
    };
    HRESULT hr = S_OK;
    if (self->spill_failed)
        hr = self->desktop ? self->desktop->Reset() : S_OK;
    if (SUCCEEDED(hr))
        hr = reset_spills();
    if (!self->spill_failed && SUCCEEDED(hr))
        hr = self->desktop ? self->desktop->Reset() : S_OK;
    if (FAILED(hr))
        return hr;

    // Every Reset succeeded: now clear the allocator memory state and park the (reset) spills.
    self->current_chunk = 0;
    self->chunk_used = 0;
    if (self->scratch_count > 1 ||
        (self->scratch_count == 1 && self->scratch[0].size > ALLOCATOR_SCRATCH_CHUNK_BYTES)) {
        u32 kept = 0;
        AllocatorScratch keep = {};
        u32 drop_n = 0;
        for (u32 i = 0; i < self->scratch_count; i++) {
            if (!kept && self->scratch[i].size <= ALLOCATOR_SCRATCH_CHUNK_BYTES) {
                keep = self->scratch[i];
                keep.used = 0;
                kept = 1;
            } else {
                self->scratch[drop_n++] = self->scratch[i];
            }
        }
        if (drop_n)
            scratch_pool_return(self->scratch, drop_n);
        if (kept)
            self->scratch[0] = keep;
        self->scratch_count = kept;
    } else {
        if (self->scratch_count == 1)
            self->scratch[0].used = 0;
        scratch_pool_trim_if_due();
    }
    self->upload_current = 0;
    self->upload_used = 0;
    console_allocator_release_relocations(self); // the GPU is done with the tables placed there too
    console_allocator_release_pt_pins(self);
    self->segments_recorded = 0;
    self->spill_failed = false;
    bool parked = false;
    for (u32 t = 0; t < ALLOCATOR_SPILL_TIERS; t++) {
        if (self->spills[t]) {
            ID3D12CommandAllocator* spill = self->spills[t];
            self->spills[t] = nullptr;
            spill_pool_park(self->type, t, spill);
            parked = true;
        }
    }
    if (!parked)
        spill_pool_trim_if_due();
    return hr;
}

static void WINAPI allocator_set_callback_x(ConsoleCommandAllocator* self, ConsoleAllocatorCallback callback,
                                            UINT64 context) {
    self->callback = callback;
    self->callback_context = context;
}

static const ConsoleEntry k_allocator_impl[] = {
    CONSOLE_ENTRY(8, allocator_reset),
    CONSOLE_ENTRY(9, allocator_set_callback_x),
};

void console_command_allocator_init() {
    g_allocator_table = console_build_table("ID3D12CommandAllocator", k_command_allocator_entries,
                                            ARRAY_COUNT(k_command_allocator_entries), k_allocator_impl,
                                            ARRAY_COUNT(k_allocator_impl));
}

HRESULT console_create_command_allocator(ConsoleDevice* device, D3D12_COMMAND_LIST_TYPE type, REFIID iid,
                                         void** out) {
    (void)device;
    ConsoleCommandAllocator* allocator = (ConsoleCommandAllocator*)console_alloc(
        sizeof(ConsoleCommandAllocator), &k_allocator_class, g_allocator_table, nullptr);
    allocator->type = console_desktop_list_type(type);
    allocator->desktop = nullptr;
    for (u32 t = 0; t < ALLOCATOR_SPILL_TIERS; t++)
        allocator->spills[t] = nullptr;
    allocator->spill_failed = false;
    allocator->segments_recorded = 0;
    InterlockedIncrement(&g_allocator_live);
    return console_return(allocator, iid, out);
}
