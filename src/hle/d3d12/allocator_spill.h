#pragma once

#include <windef.h>
#include <winerror.h>

#include "common/types.h"

// Spill tiering and tail-trimming policies for desktop D3D12 command allocators and split lists.
//
// Desktop drivers retain command-allocator memory chunks across ID3D12CommandAllocator::Reset() until
// the allocator is released. Titles that rotate hundreds of command allocators FIFO across both small
// (1-8 segment) recordings and occasional heavy (16-92 segment) bursts otherwise poison every primary
// desktop allocator to the burst high-water mark. Routing segments past ALLOCATOR_PRIMARY_MAX_SEGMENTS
// onto shared, tiered LIFO spill allocators keeps all primary allocators small without steady-state
// destroy/recreate churn.

#define ALLOCATOR_SPILL_TIERS          2u
#define ALLOCATOR_PRIMARY_MAX_SEGMENTS 8u
#define ALLOCATOR_SPILL0_MAX_SEGMENTS  24u

// Returns -1 for the primary desktop allocator (seg_index 0..7), 0 for spill tier 0 (8..23),
// and 1 for spill tier 1 (24+).
inline s32 allocator_spill_tier(u32 seg_index) {
    if (seg_index < ALLOCATOR_PRIMARY_MAX_SEGMENTS)
        return -1;
    if (seg_index < ALLOCATOR_SPILL0_MAX_SEGMENTS)
        return 0;
    return 1;
}

// Whether a failed spill creation may degrade to the recording allocator's primary: plain OOM only.
// Device removal (and any other failure) stays explicit -- the primary cannot help there either --
// while OOM on an optional spill must not drop the split recording the primary can still carry.
inline bool allocator_spill_may_degrade(HRESULT hr) {
    return hr == E_OUTOFMEMORY;
}

// The tier the next segment records on: the spill tier of its ordinal among successful segments, or
// -1 (the primary) in the primary range and while spill degradation is sticky. Degradation sticks
// until the next successful allocator Reset clears the flag (and the segment count with it).
inline s32 allocator_segment_tier(u32 segments_recorded, bool spill_failed) {
    return spill_failed ? -1 : allocator_spill_tier(segments_recorded);
}

// Over each window of LIST_TAIL_TRIM_WINDOW resets, track the peak segment count actually used by a
// command list; at the end of the window, retire tail desktop lists beyond max(window_peak, 1).
#define LIST_TAIL_TRIM_WINDOW 256u

struct ListTailTrimState {
    u32 window_peak;
    u32 resets;
};

// Call on command-list Reset() with the previous recording's segment_count. Returns 0 when the window
// is not complete yet, or the number of leading segments to keep (>= 1) when tail slots may be trimmed.
inline u32 list_tail_trim_on_reset(ListTailTrimState* s, u32 prev_segments) {
    if (prev_segments > s->window_peak)
        s->window_peak = prev_segments;
    if (++s->resets < LIST_TAIL_TRIM_WINDOW)
        return 0;
    u32 keep = s->window_peak > 1u ? s->window_peak : 1u;
    s->window_peak = 0;
    s->resets = 0;
    return keep;
}

// Bounded LIFO ready pool for tail desktop command lists (segments[1..]) detached on command-list
// Reset(). Detaching tail lists into a small shared per-type pool prevents hundreds of rotating
// ConsoleCommandList objects from each pinning high-water-mark split segments (~78 KiB NT heap each)
// while keeping split recordings hot without CreateCommandList churn.
#define READY_TAIL_POOL_MAX          32u
#define READY_TAIL_POOL_IDLE_MS      15000ull
#define READY_TAIL_POOL_TRIM_STEP_MS 5000ull

struct ReadyTailPoolEntry {
    void* list;
    u64 parked_ms;
};

struct ReadyTailPoolState {
    ReadyTailPoolEntry entries[READY_TAIL_POOL_MAX];
    u32 count;
    u64 last_trim_ms;
};

// Drops entries idle for at least READY_TAIL_POOL_IDLE_MS, throttled to at most once per
// READY_TAIL_POOL_TRIM_STEP_MS. Preserves LIFO recency order among kept entries.
inline u32 ready_tail_pool_trim(ReadyTailPoolState* p, u64 now_ms, void** retire_out, u32 retire_cap) {
    if (!p->count)
        return 0;
    if (p->last_trim_ms && now_ms >= p->last_trim_ms &&
        now_ms - p->last_trim_ms < READY_TAIL_POOL_TRIM_STEP_MS)
        return 0;
    p->last_trim_ms = now_ms;
    u32 retire_n = 0;
    u32 kept = 0;
    for (u32 i = 0; i < p->count; i++) {
        const ReadyTailPoolEntry& e = p->entries[i];
        if (retire_n < retire_cap && now_ms >= e.parked_ms &&
            now_ms - e.parked_ms >= READY_TAIL_POOL_IDLE_MS) {
            retire_out[retire_n++] = e.list;
        } else {
            p->entries[kept++] = e;
        }
    }
    p->count = kept;
    return retire_n;
}

// Pops the most recently returned desktop list (LIFO), running a throttled idle trim on any remaining
// entries. Returns nullptr when empty.
inline void* ready_tail_pool_pop(ReadyTailPoolState* p, u64 now_ms, void** retire_out, u32 retire_cap,
                                 u32* retire_count) {
    void* picked = p->count ? p->entries[--p->count].list : nullptr;
    *retire_count = ready_tail_pool_trim(p, now_ms, retire_out, retire_cap);
    return picked;
}

// Pushes closed, executed tail desktop lists into the bounded LIFO pool after a throttled idle trim.
// Any overflow entries (plus trimmed idle entries) are written to `retire_out` for lock-free retirement.
inline u32 ready_tail_pool_push(ReadyTailPoolState* p, void* const* lists, u32 count, u64 now_ms,
                                void** retire_out, u32 retire_cap) {
    u32 retire_n = ready_tail_pool_trim(p, now_ms, retire_out, retire_cap);
    for (u32 i = 0; i < count; i++) {
        if (!lists[i])
            continue;
        if (p->count < READY_TAIL_POOL_MAX) {
            p->entries[p->count++] = {lists[i], now_ms};
        } else if (retire_n < retire_cap) {
            retire_out[retire_n++] = lists[i];
        }
    }
    return retire_n;
}
