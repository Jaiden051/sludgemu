#pragma once

#include "common/types.h"

#include <intrin.h>

// Where command allocators' scratch memory comes from: blocks of GPU memory divided into slots, which
// allocators take runs of while recording and give back when they are reset (command_allocator.cpp).
// Making a buffer costs the recording thread up to milliseconds, so blocks stay as long as they are used.

#define ALLOCATOR_SCRATCH_SLOT_BYTES  KiB(64)
#define ALLOCATOR_SCRATCH_BLOCK_SLOTS 128u
#define ALLOCATOR_SCRATCH_BLOCK_BYTES (ALLOCATOR_SCRATCH_BLOCK_SLOTS * ALLOCATOR_SCRATCH_SLOT_BYTES)
#define ALLOCATOR_SCRATCH_ALIGNMENT   16u
#define ALLOCATOR_SCRATCH_IDLE_MS     4000u // how long blocks nothing uses are kept

// Which slots of a block are taken.
struct ScratchSlots {
    u64 taken[ALLOCATOR_SCRATCH_BLOCK_SLOTS / 64];
};

inline bool scratch_slot_taken(const ScratchSlots& s, u32 slot) {
    return s.taken[slot / 64] >> (slot % 64) & 1;
}

inline bool scratch_slots_empty(const ScratchSlots& s) {
    return !(s.taken[0] | s.taken[1]);
}

// The first of `count` free slots in a row (at least 1), or ALLOCATOR_SCRATCH_BLOCK_SLOTS if there are none.
inline u32 scratch_slots_find(const ScratchSlots& s, u32 count) {
    u32 first = 0;
    while (first + count <= ALLOCATOR_SCRATCH_BLOCK_SLOTS) {
        unsigned long free_bit;
        if (!_BitScanForward64(&free_bit, ~s.taken[first / 64] >> (first % 64))) {
            first = (first / 64 + 1) * 64;
            continue;
        }
        first += free_bit;
        u32 n = 1;
        while (n < count && first + n < ALLOCATOR_SCRATCH_BLOCK_SLOTS && !scratch_slot_taken(s, first + n))
            n++;
        if (n == count)
            return first;
        first += n;
    }
    return ALLOCATOR_SCRATCH_BLOCK_SLOTS;
}

// Marks `count` slots from `first` taken or free.
inline void scratch_slots_set(ScratchSlots* s, u32 first, u32 count, bool taken) {
    for (u32 i = first; i < first + count; i++) {
        u64 bit = 1ull << (i % 64);
        s->taken[i / 64] = taken ? s->taken[i / 64] | bit : s->taken[i / 64] & ~bit;
    }
}
