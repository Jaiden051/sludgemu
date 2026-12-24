#pragma once

#include <windows.h>
#include <d3d12.h>

#include "common/types.h"

// Description classes of textures over shared tiles (gpu/shared_tiles.h), and a map keyed by (key, class).
//
// Textures of one description over the same memory hold the same texels, as on console. Textures of
// different descriptions don't: desktop drivers lay out (and compress) each description's texels in their
// own way, so classes share tiles only where neither needs what the other left (see
// hle/d3d12/target_tiles.h).

// The class of a desktop texture description with `mips` mips over title memory from `start`: equal for
// textures that lay out and compress their texels alike (format, size, mips, samples, layout and the flags
// that matter) from the same place, so that each tile holds the same texels in both. Never 0. The same
// description from another place puts other texels in a shared tile: another class, which must be
// kept apart too (most textures inheriting tiles from another holder were found at another tile position).
u64 target_texture_class(const D3D12_RESOURCE_DESC1& desc, u32 mips, u64 start);

// Open addressing over (key, class) pairs, each with a value. Keys 0 and 1 aren't keys (0 names no title
// memory, see SHARED_TILE_PRIVATE; 1 marks removed entries); class 0 is a key's own entry. Not thread safe:
// the owner locks.
struct TileClassEntry {
    u64 key; // 0: empty, 1: removed
    u64 klass;
    u64 value;
};

struct TileClassMap {
    TileClassEntry* entries;
    u32 capacity; // a power of two, or 0
    u32 used;     // entries not empty (removed ones included)
    u32 live;
};

// The value of (key, klass), or nullptr.
u64* tile_class_find(const TileClassMap* m, u64 key, u64 klass);
// The value of (key, klass), made (0) if new; nullptr if out of memory.
u64* tile_class_get(TileClassMap* m, u64 key, u64 klass);
void tile_class_erase(TileClassMap* m, u64 key, u64 klass);
void tile_class_map_free(TileClassMap* m);
