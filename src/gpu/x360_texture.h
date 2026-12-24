#pragma once

#include "gpu/gpu.h"

// Textures in the layouts of the Xbox 360. The Xbox One's GPU samples them where they are, by a few more
// fields of its image descriptors, for programs that run the earlier console's software; desktop textures
// get what they hold by a compute pass (shaders/untile_x360.hlsl).

// How memory is laid out (image descriptors' dword 7, bits 17-19).
enum X360Layout : u32 {
    X360_LAYOUT_NONE = 0, // one of the console's own
    X360_LAYOUT_1D = 1,
    X360_LAYOUT_2D_LINEAR = 2,
    X360_LAYOUT_3D_LINEAR = 3,
    X360_LAYOUT_2D_TILED = 4,
    X360_LAYOUT_3D_TILED = 5,
};

struct X360Texture {
    u64 memory, mip_memory; // of mip 0, and of the others
    u32 width, height;      // in texels
    u32 pitch;              // mip 0's, in texels
    u32 slices, mips;
    u32 block;         // texels to an element's side
    u32 element_shift; // log2 of its bytes
    u32 swap;          // the bytes that change places in each dword: 0 none, 1 in halves, 2 all, 3 the halves
    bool tiled;        // else linear
    bool packed_mips;  // those of 16 texels and fewer share a tile
};

// Where a mip is.
struct X360Mip {
    u64 address;       // slice 0's
    u32 slice_bytes;   // from a slice to the next
    u32 width, height; // in elements, like the rest
    u32 pitch;
    u32 x, y; // its place among those that share its tile
};
X360Mip x360_mip(const X360Texture& texture, u32 mip);

// Where a tiled surface has an element, in bytes. The shader has the same.
inline u32 x360_tiled_offset(u32 x, u32 y, u32 pitch, u32 element_shift) {
    u32 macro = ((x >> 5) + (y >> 5) * (pitch >> 5)) << (element_shift + 7);
    u32 micro = ((x & 7) + ((y & 14) << 2)) << element_shift;
    u32 at = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 1) << 4);
    return ((at & ~0x1FFu) << 3) + ((y & 16) << 7) + ((at & 0x1C0) << 2) +
           (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (at & 0x3F);
}

// Records putting a slice of a mip in the desktop's order: rows of `row_pitch` bytes at `destination`, from
// the slice's memory at the desktop GPU address `source`. As gpu_untile, it sets the compute state and leaves
// the barriers to its callers.
bool gpu_untile_x360(ID3D12GraphicsCommandList* list, u64 source, const X360Texture& texture,
                     const X360Mip& mip, u64 destination, u32 row_pitch);
