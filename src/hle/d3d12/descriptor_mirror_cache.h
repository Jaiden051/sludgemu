// Pure-data caches for descriptor mirroring (raw UAV tag cache and page-table pin batch).
// Plain data, no device: unit tested.

#pragma once

#include <string.h>

#include "common/types.h"
#include "gpu/page_entries.h"

// Worker-private 4-way set-associative tag table backing a pre-nulled CPU-only raw UAV descriptor heap
// (permanent page-table segment buffers only). Each entry tracks `batch_epoch` so an active
// DescriptorCopyBatch can never have a pending source slot overwritten before flush_copy_batch().
#define NATIVE_UAV_CACHE_SETS  1024u
#define NATIVE_UAV_CACHE_WAYS  4u
#define NATIVE_UAV_CACHE_SLOTS (NATIVE_UAV_CACHE_SETS * NATIVE_UAV_CACHE_WAYS)
static_assert((NATIVE_UAV_CACHE_SETS & (NATIVE_UAV_CACHE_SETS - 1)) == 0,
              "native UAV cache set count must be a power of two");

struct NativeUavTagEntry {
    u64 seg;
    u64 first_el;
    u32 num_el;
    u32 lru_tick;
    u64 batch_epoch;
};

struct NativeUavTagCache {
    NativeUavTagEntry* entries;
    u64 batch_epoch;
    u32 lru_clock;
};

enum NativeUavLookupKind : u8 {
    NATIVE_UAV_HIT,
    NATIVE_UAV_MISS,
    NATIVE_UAV_NEED_FLUSH,
};

inline u32 native_uav_cache_set(u64 seg, u64 first_el, u32 num_el) {
    u64 h = seg ^ (first_el * 0x9E3779B97F4A7C15ull) ^ ((u64)num_el * 0xBF58476D1CE4E5B9ull);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    return (u32)(h >> 32) & (NATIVE_UAV_CACHE_SETS - 1);
}

inline NativeUavLookupKind native_uav_tag_lookup(NativeUavTagCache* c, u64 seg, u64 first_el, u32 num_el,
                                                 u32* slot_out) {
    u32 base = native_uav_cache_set(seg, first_el, num_el) * NATIVE_UAV_CACHE_WAYS;
    u32 now = ++c->lru_clock;
    u64 epoch = c->batch_epoch;
    for (u32 w = 0; w < NATIVE_UAV_CACHE_WAYS; w++) {
        NativeUavTagEntry& e = c->entries[base + w];
        if (e.seg == seg && e.first_el == first_el && e.num_el == num_el) {
            e.batch_epoch = epoch;
            e.lru_tick = now;
            *slot_out = base + w;
            return NATIVE_UAV_HIT;
        }
    }
    // Only misses need a victim. Prefer the first empty way, then the oldest unpinned one.
    u32 victim = ~0u;
    u32 best_age = 0;
    for (u32 w = 0; w < NATIVE_UAV_CACHE_WAYS; w++) {
        const NativeUavTagEntry& e = c->entries[base + w];
        if (e.batch_epoch == epoch)
            continue;
        if (!e.seg) {
            victim = base + w;
            break;
        }
        u32 age = now - e.lru_tick;
        if (victim == ~0u || age > best_age) {
            victim = base + w;
            best_age = age;
        }
    }
    if (victim == ~0u)
        return NATIVE_UAV_NEED_FLUSH;
    c->entries[victim] = {seg, first_el, num_el, now, epoch};
    *slot_out = victim;
    return NATIVE_UAV_MISS;
}

// Per-pass 256-slot page-table pin batch for descriptor mirroring: coalesces displaced view_refs unpins,
// transfers credits to matching acquires with zero atomics, and pre-acquires bulk credits on repeat hits
// for both single-page (16 credits) and small multi-page spans up to 16 pages / 1 MiB (8 credits).
#define DESC_PT_PIN_SLOTS          256u
#define DESC_PT_PIN_HASH           512u
#define DESC_PT_PIN_BULK_1P        16u
#define DESC_PT_PIN_BULK_MP        8u
#define DESC_PT_PIN_BULK_MAX_PAGES 16u
#define DESC_PT_PIN_CREDIT_MAX     4096u
static_assert(DESC_PT_PIN_SLOTS < 65535u && (DESC_PT_PIN_HASH & (DESC_PT_PIN_HASH - 1)) == 0 &&
                  DESC_PT_PIN_HASH >= DESC_PT_PIN_SLOTS * 2,
              "DescPtPinBatch hash table must be power-of-two with <= 50% load factor");

struct DescPtPinEntry {
    u64 base;
    u64 bytes;
    u32 credits;
};

struct DescPtPinBatch {
    DescPtPinEntry entries[DESC_PT_PIN_SLOTS];
    u16 hash[DESC_PT_PIN_HASH]; // 1-based entry index (0: empty), cleared lazily on first insert
    u32 count;
    u32 evict;
    bool hash_ready;
};

inline void desc_pt_pin_init(DescPtPinBatch* b) {
    b->count = 0;
    b->evict = 0;
    b->hash_ready = false;
}

inline u32 desc_pt_pin_hash_idx(u64 pbase, u64 pbytes) {
    u64 h = ((pbase >> PT_PAGE_SHIFT) ^ ((pbytes >> PT_PAGE_SHIFT) * 0x517cc1b727220a95ull)) *
            0x9E3779B97F4A7C15ull;
    return (u32)(h >> 55) & (DESC_PT_PIN_HASH - 1);
}

inline void desc_pt_pin_hash_insert(DescPtPinBatch* b, u64 pbase, u64 pbytes, u32 slot) {
    if (!b->hash_ready) {
        memset(b->hash, 0, sizeof(b->hash));
        b->hash_ready = true;
    }
    u32 h = desc_pt_pin_hash_idx(pbase, pbytes);
    while (b->hash[h] != 0)
        h = (h + 1) & (DESC_PT_PIN_HASH - 1);
    b->hash[h] = (u16)(slot + 1);
}

inline void desc_pt_pin_hash_erase(DescPtPinBatch* b, u64 pbase, u64 pbytes, u32 slot) {
    if (!b->hash_ready)
        return;
    u16 target = (u16)(slot + 1);
    u32 h = desc_pt_pin_hash_idx(pbase, pbytes);
    while (b->hash[h] != target) {
        if (b->hash[h] == 0)
            return;
        h = (h + 1) & (DESC_PT_PIN_HASH - 1);
    }
    u32 hole = h;
    u32 cur = (hole + 1) & (DESC_PT_PIN_HASH - 1);
    while (b->hash[cur] != 0) {
        u32 idx = (u32)b->hash[cur] - 1;
        u32 ideal = desc_pt_pin_hash_idx(b->entries[idx].base, b->entries[idx].bytes);
        if (((cur - ideal) & (DESC_PT_PIN_HASH - 1)) >= ((cur - hole) & (DESC_PT_PIN_HASH - 1))) {
            b->hash[hole] = b->hash[cur];
            hole = cur;
        }
        cur = (cur + 1) & (DESC_PT_PIN_HASH - 1);
    }
    b->hash[hole] = 0;
}

inline u32 desc_pt_pin_find(const DescPtPinBatch* b, u64 pbase, u64 pbytes) {
    if (!b->count || !b->hash_ready)
        return DESC_PT_PIN_SLOTS;
    u32 h = desc_pt_pin_hash_idx(pbase, pbytes);
    while (b->hash[h] != 0) {
        u32 idx = (u32)b->hash[h] - 1;
        if (b->entries[idx].base == pbase && b->entries[idx].bytes == pbytes)
            return idx;
        h = (h + 1) & (DESC_PT_PIN_HASH - 1);
    }
    return DESC_PT_PIN_SLOTS;
}

inline bool desc_pt_pin_take_credit(DescPtPinBatch* b, u32 idx) {
    if (idx >= b->count || b->entries[idx].credits == 0)
        return false;
    b->entries[idx].credits--;
    return true;
}

inline u32 desc_pt_pin_bulk_count(u64 pbytes) {
    if (pbytes == PT_PAGE_SIZE)
        return DESC_PT_PIN_BULK_1P;
    if (pbytes > PT_PAGE_SIZE && pbytes <= (u64)DESC_PT_PIN_BULK_MAX_PAGES * PT_PAGE_SIZE)
        return DESC_PT_PIN_BULK_MP;
    return 0;
}

template <typename UnpinFn> inline void desc_pt_pin_flush(DescPtPinBatch* b, UnpinFn&& unpin) {
    for (u32 i = 0; i < b->count; i++) {
        if (b->entries[i].credits)
            unpin(b->entries[i].base, b->entries[i].bytes, b->entries[i].credits);
    }
    b->count = 0;
    b->evict = 0;
    b->hash_ready = false;
}

template <typename UnpinFn>
inline void desc_pt_pin_release(DescPtPinBatch* b, u64 pbase, u64 pbytes, UnpinFn&& unpin) {
    u32 idx = desc_pt_pin_find(b, pbase, pbytes);
    if (idx < DESC_PT_PIN_SLOTS) {
        DescPtPinEntry& e = b->entries[idx];
        if (e.credits < DESC_PT_PIN_CREDIT_MAX) {
            e.credits++;
        } else {
            u32 n = e.credits + 1;
            e.credits = 0;
            unpin(pbase, pbytes, n);
        }
        return;
    }
    u32 slot = DESC_PT_PIN_SLOTS;
    if (b->count < DESC_PT_PIN_SLOTS) {
        slot = b->count++;
    } else {
        for (u32 p = 0; p < 4u; p++) {
            u32 cand = (b->evict + p) & (DESC_PT_PIN_SLOTS - 1);
            if (b->entries[cand].credits == 0) {
                slot = cand;
                b->evict = cand + 1;
                break;
            }
        }
        if (slot == DESC_PT_PIN_SLOTS) {
            slot = b->evict++ & (DESC_PT_PIN_SLOTS - 1);
            if (b->entries[slot].credits)
                unpin(b->entries[slot].base, b->entries[slot].bytes, b->entries[slot].credits);
        }
        desc_pt_pin_hash_erase(b, b->entries[slot].base, b->entries[slot].bytes, slot);
    }
    b->entries[slot] = {pbase, pbytes, 1};
    desc_pt_pin_hash_insert(b, pbase, pbytes, slot);
}

template <typename UnpinFn>
inline void desc_pt_pin_note_acquired(DescPtPinBatch* b, u64 pbase, u64 pbytes, u32 extra_credits,
                                      UnpinFn&& unpin) {
    u32 idx = desc_pt_pin_find(b, pbase, pbytes);
    if (idx < DESC_PT_PIN_SLOTS) {
        DescPtPinEntry& e = b->entries[idx];
        if (extra_credits) {
            u64 total = (u64)e.credits + extra_credits;
            if (total <= DESC_PT_PIN_CREDIT_MAX) {
                e.credits = (u32)total;
            } else {
                u32 flush_n = (u32)(total - DESC_PT_PIN_CREDIT_MAX);
                e.credits = DESC_PT_PIN_CREDIT_MAX;
                unpin(pbase, pbytes, flush_n);
            }
        }
        return;
    }
    if (!extra_credits && desc_pt_pin_bulk_count(pbytes) == 0)
        return;
    u32 slot = DESC_PT_PIN_SLOTS;
    if (b->count < DESC_PT_PIN_SLOTS) {
        slot = b->count++;
    } else {
        for (u32 p = 0; p < 4u; p++) {
            u32 cand = (b->evict + p) & (DESC_PT_PIN_SLOTS - 1);
            if (b->entries[cand].credits == 0) {
                slot = cand;
                b->evict = cand + 1;
                break;
            }
        }
        if (slot == DESC_PT_PIN_SLOTS) {
            if (!extra_credits)
                return;
            slot = b->evict++ & (DESC_PT_PIN_SLOTS - 1);
            if (b->entries[slot].credits)
                unpin(b->entries[slot].base, b->entries[slot].bytes, b->entries[slot].credits);
        }
        desc_pt_pin_hash_erase(b, b->entries[slot].base, b->entries[slot].bytes, slot);
    }
    if (extra_credits > DESC_PT_PIN_CREDIT_MAX) {
        unpin(pbase, pbytes, extra_credits - DESC_PT_PIN_CREDIT_MAX);
        extra_credits = DESC_PT_PIN_CREDIT_MAX;
    }
    b->entries[slot] = {pbase, pbytes, extra_credits};
    desc_pt_pin_hash_insert(b, pbase, pbytes, slot);
}
