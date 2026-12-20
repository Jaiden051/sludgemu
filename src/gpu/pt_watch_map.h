#pragma once

#include <stdlib.h>

#include "common/types.h"

// Zero-tombstone open-addressed hash table mapping armed write-watch page addresses (64 KiB aligned,
// non-zero) to page-table unit keys. Uses Knuth Algorithm R backward-shift deletion so sustained
// watch-end / re-arm churn keeps the table compact without tombstone-driven capacity doubling.
struct PtWatchMap {
    u64* vas;
    u64* keys;
    u32 capacity; // a power of two, or 0
    u32 used;     // live entries only
};

inline u32 pt_watch_map_slot(u64 va, u32 capacity) {
    return (u32)(((va >> 16) * 0x9E3779B97F4A7C15ull) >> 32) & (capacity - 1);
}

inline bool pt_watch_map_put(PtWatchMap* m, u64 va, u64 key);

inline bool pt_watch_map_grow(PtWatchMap* m) {
    PtWatchMap old = *m;
    u32 capacity = old.capacity ? old.capacity * 2 : 4096u;
    u64* vas = (u64*)calloc(capacity, sizeof(u64));
    u64* keys = (u64*)malloc((usize)capacity * sizeof(u64));
    if (!vas || !keys) {
        free(vas);
        free(keys);
        return false;
    }
    m->vas = vas;
    m->keys = keys;
    m->capacity = capacity;
    m->used = 0;
    for (u32 i = 0; i < old.capacity; i++) {
        if (old.vas[i] != 0)
            pt_watch_map_put(m, old.vas[i], old.keys[i]);
    }
    free(old.vas);
    free(old.keys);
    return true;
}

inline bool pt_watch_map_put(PtWatchMap* m, u64 va, u64 key) {
    if (!va)
        return false;
    if ((m->used + 1) * 2 > m->capacity) {
        if (!pt_watch_map_grow(m))
            return false;
    }
    u32 mask = m->capacity - 1;
    for (u32 i = pt_watch_map_slot(va, m->capacity);; i = (i + 1) & mask) {
        if (m->vas[i] == va) {
            m->keys[i] = key;
            return true;
        }
        if (m->vas[i] == 0) {
            m->vas[i] = va;
            m->keys[i] = key;
            m->used++;
            return true;
        }
    }
}

// The key noted at `va`, kept in the table; 0 if none.
inline u64 pt_watch_map_get(const PtWatchMap* m, u64 va) {
    if (!m->capacity || !m->used || !va)
        return 0;
    u32 mask = m->capacity - 1;
    for (u32 i = pt_watch_map_slot(va, m->capacity); m->vas[i] != 0; i = (i + 1) & mask) {
        if (m->vas[i] == va)
            return m->keys[i];
    }
    return 0;
}

inline u64 pt_watch_map_take(PtWatchMap* m, u64 va) {
    if (!m->capacity || !m->used || !va)
        return 0;
    u32 mask = m->capacity - 1;
    for (u32 i = pt_watch_map_slot(va, m->capacity); m->vas[i] != 0; i = (i + 1) & mask) {
        if (m->vas[i] == va) {
            u64 key = m->keys[i];
            m->used--;
            u32 hole = i;
            u32 cur = (hole + 1) & mask;
            while (m->vas[cur] != 0) {
                u32 ideal = pt_watch_map_slot(m->vas[cur], m->capacity);
                if (((cur - ideal) & mask) >= ((cur - hole) & mask)) {
                    m->vas[hole] = m->vas[cur];
                    m->keys[hole] = m->keys[cur];
                    hole = cur;
                }
                cur = (cur + 1) & mask;
            }
            m->vas[hole] = 0;
            return key;
        }
    }
    return 0;
}

inline void pt_watch_map_free(PtWatchMap* m) {
    free(m->vas);
    free(m->keys);
    m->vas = nullptr;
    m->keys = nullptr;
    m->capacity = 0;
    m->used = 0;
}
