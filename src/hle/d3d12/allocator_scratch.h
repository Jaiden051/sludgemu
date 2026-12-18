#pragma once

#include "common/types.h"

// Bucket sizing and pool admission/eviction policies for transient command-allocator scratch buffers.
//
// Small chunks (64 KiB) stay resident on each allocator for per-draw indirect checks. Larger chunks
// (used by batched BVH builds and world rehydration) are discretized into a compact sub-power-of-two
// ladder so pooled buffers reuse cleanly without 2x-64x quantization waste, bounded in total bytes
// and idle lifetime.

#define ALLOCATOR_SCRATCH_CHUNK_BYTES    KiB(64)
#define ALLOCATOR_SCRATCH_ALIGNMENT      16u
#define ALLOCATOR_SCRATCH_POOL_MAX_BUFS  32u
#define ALLOCATOR_SCRATCH_POOL_MAX_BYTES MiB(96)
#define ALLOCATOR_SCRATCH_POOL_EVICT_MAX MiB(32)
#define ALLOCATOR_SCRATCH_POOL_IDLE_MS   4000u

// Rounds a scratch allocation request to a discrete bucket size: 64 KiB for small requests,
// 512 KiB / 1 MiB / 2 MiB below 2 MiB, half-step powers of two (3, 4, 6, 8, ..., 192, 256 MiB)
// up to 256 MiB, and 64 KiB-aligned exact size beyond 256 MiB.
inline u32 allocator_scratch_bucket_size(u64 size) {
    if (size <= ALLOCATOR_SCRATCH_CHUNK_BYTES)
        return ALLOCATOR_SCRATCH_CHUNK_BYTES;
    if (size <= KiB(512))
        return KiB(512);
    if (size <= MiB(1))
        return MiB(1);
    if (size <= MiB(2))
        return MiB(2);
    u64 base = MiB(2);
    while (base < MiB(256)) {
        u64 mid = base + (base >> 1);
        if (size <= mid)
            return (u32)mid;
        base <<= 1;
        if (size <= base)
            return (u32)base;
    }
    return (u32)ALIGN_UP(size, ALLOCATOR_SCRATCH_CHUNK_BYTES);
}

// Maximum pooled buffer size acceptable for a request of `need` bytes: keeps small 64 KiB overflow
// chunks from consuming multi-MiB BVH buffers while preserving 2x reuse across BVH buckets.
inline u64 allocator_scratch_pool_max_match(u32 need) {
    return need <= ALLOCATOR_SCRATCH_CHUNK_BYTES ? KiB(256) : (u64)need * 2;
}

// Whether returning `incoming_size` at `now` can fit in the bounded scratch pool, either directly or
// by evicting strictly older entries (`now > parked_ms[i]`). Oversized burst buffers above
// ALLOCATOR_SCRATCH_POOL_EVICT_MAX never displace active entries, and eviction never runs unless the
// incoming chunk is guaranteed to fit afterward.
inline bool allocator_scratch_pool_can_admit(const u32* sizes, const u64* parked_ms, u32 count,
                                             u64 total_bytes, u32 incoming_size, u64 now) {
    if (incoming_size > ALLOCATOR_SCRATCH_POOL_MAX_BYTES)
        return false;
    if (count < ALLOCATOR_SCRATCH_POOL_MAX_BUFS &&
        total_bytes + incoming_size <= ALLOCATOR_SCRATCH_POOL_MAX_BYTES)
        return true;
    if (incoming_size > ALLOCATOR_SCRATCH_POOL_EVICT_MAX)
        return false;
    u32 evictable_count = 0;
    u64 evictable_bytes = 0;
    for (u32 i = 0; i < count; i++) {
        if (now > parked_ms[i]) {
            evictable_count++;
            evictable_bytes += sizes[i];
        }
    }
    if (!evictable_count)
        return false;
    u64 remaining_bytes = evictable_bytes < total_bytes ? total_bytes - evictable_bytes : 0;
    return (count - evictable_count) < ALLOCATOR_SCRATCH_POOL_MAX_BUFS &&
           remaining_bytes + incoming_size <= ALLOCATOR_SCRATCH_POOL_MAX_BYTES;
}

// Picks the next eviction victim among entries strictly older than `now`: oldest `parked_ms` first,
// breaking ties by largest `sizes[i]`, or -1 when no strictly older entry exists.
inline s32 allocator_scratch_pool_pick_victim(const u32* sizes, const u64* parked_ms, u32 count, u64 now) {
    s32 best = -1;
    for (u32 i = 0; i < count; i++) {
        if (now <= parked_ms[i])
            continue;
        if (best < 0 || parked_ms[i] < parked_ms[best] ||
            (parked_ms[i] == parked_ms[best] && sizes[i] > sizes[best]))
            best = (s32)i;
    }
    return best;
}
