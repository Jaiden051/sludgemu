#pragma once

#include "core/memory.h"

// Which pages of title memory can't belong to one buffer: root descriptors carry no size, so what a shader
// reaches past one is a guess (gpu_translate_reach). Titles streaming into a large address range map every
// allocation by a call of its own, and a guess running on into the neighbours keeps copies of their memory,
// mostly textures', in video memory. A page mapped by another call than the buffer's, that a texture alive
// was made in since, isn't the buffer's.

// The title mapped (or unmapped) these pages in one call: the textures made there before don't count.
void page_origins_mapped(const MemChange* changes, u32 count);

// A texture was made over [address, address + size): returns the time page_origins_remove_texture takes.
u32 page_origins_add_texture(u64 address, u64 size);
// It is gone. True if a buffer's reach ended at a page no texture is in now: reaches kept from before the
// call may be too short.
bool page_origins_remove_texture(u64 address, u64 size, u32 time);

// Where a buffer starting at `address` ends at the latest: `end`, or the first page before it that isn't the
// buffer's.
u64 page_origins_reach_end(u64 address, u64 end);
