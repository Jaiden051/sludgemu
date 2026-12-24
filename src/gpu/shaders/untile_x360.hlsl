// Puts a surface in one of the Xbox 360's layouts (gpu/x360_texture.h) in the desktop's order: rows of
// row_pitch bytes, for a copy into a desktop texture. A thread writes a dword: one of an element's, or
// several small elements.

#define ROOT_SIGNATURE "RootConstants(num32BitConstants=9, b0), SRV(t0), UAV(u0)"

struct Params {
    uint row_pitch;
    uint units; // dwords a row has
    uint height;
    uint element_shift; // log2 of an element's bytes
    uint pitch;         // in elements
    uint x, y;          // where the surface starts, in elements
    uint swap;          // see swapped
    uint tiled;
};
ConstantBuffer<Params> p : register(b0);
ByteAddressBuffer src : register(t0);
RWByteAddressBuffer dst : register(u0);

// As x360_tiled_offset.
uint tiled_offset(uint x, uint y) {
    uint macro = ((x >> 5) + (y >> 5) * (p.pitch >> 5)) << (p.element_shift + 7);
    uint micro = ((x & 7) + ((y & 14) << 2)) << p.element_shift;
    uint at = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 1) << 4);
    return ((at & ~0x1FFu) << 3) + ((y & 16) << 7) + ((at & 0x1C0) << 2) +
           (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (at & 0x3F);
}

uint swapped(uint v) {
    if (p.swap == 1 || p.swap == 2)
        v = (v & 0x00FF00FF) << 8 | (v >> 8 & 0x00FF00FF);
    if (p.swap >= 2)
        v = v << 16 | v >> 16;
    return v;
}

uint element_offset(uint x, uint y) {
    x += p.x;
    y += p.y;
    return p.tiled ? tiled_offset(x, y) : (y * p.pitch + x) << p.element_shift;
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(8, 8, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= p.units || id.y >= p.height)
        return;
    uint value = 0;
    if (p.element_shift >= 2) {
        uint dwords = p.element_shift - 2;
        value = swapped(src.Load(element_offset(id.x >> dwords, id.y) + (id.x & (1u << dwords) - 1) * 4));
    } else {
        uint bytes = 1u << p.element_shift;
        for (uint i = 0; i < 4; i += bytes) {
            uint at = element_offset((id.x * 4 + i) >> p.element_shift, id.y);
            uint element = swapped(src.Load(at & ~3u)) >> (at & 3) * 8;
            value |= (element & (1u << bytes * 8) - 1) << i * 8;
        }
    }
    dst.Store(id.y * p.row_pitch + id.x * 4, value);
}
