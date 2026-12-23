// xg_xs.dll and xg_x.dll (Xbox One): the console's texture layout library, on gpu/console_layout.
//
// Titles ask it which swizzle or tile mode a texture gets and where every mip and texel lives, to place
// textures in their memory and stream data into them.

#include <windows.h>
#include <d3d12.h>
#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "gpu/console_layout.h"
#include "gpu/formats.h"
#include "gpu/tile_mode_layout.h"
#include "hle/d3d11/d3d11_objects.h"
#include "hle/hle.h"

// The texture computer is a C++ object: a virtual function table and the computed layout. Its
// methods take the object first, like the console library's.
struct TextureComputer {
    const void* const* vtable;
    volatile long refs;
    ConsoleTextureDesc desc;
    ConsoleTextureLayout layout;
};

static ConsoleTextureDesc desc_from_d3d12(const D3D12_RESOURCE_DESC& d) {
    ConsoleTextureDesc t = {};
    t.dimension = d.Dimension;
    t.width = d.Width;
    t.height = d.Height;
    t.depth_or_array_size = d.DepthOrArraySize;
    t.mip_levels = d.MipLevels;
    t.format = d.Format;
    t.sample_count = d.SampleDesc.Count ? d.SampleDesc.Count : 1;
    t.layout = d.Layout;
    t.flags = d.Flags;
    return t;
}

// --- computer methods ------------------------------------------------------------------------------

static ULONG computer_add_ref(TextureComputer* self) {
    return (ULONG)InterlockedIncrement(&self->refs);
}

static ULONG computer_release(TextureComputer* self) {
    long refs = InterlockedDecrement(&self->refs);
    if (refs == 0)
        free(self);
    return (ULONG)refs;
}

static HRESULT computer_get_resource_layout(TextureComputer* self, ConsoleTextureLayout* out) {
    if (!out)
        return E_INVALIDARG;
    *out = self->layout;
    return S_OK;
}

static UINT64 computer_get_resource_size_bytes(TextureComputer* self) {
    return self->layout.size;
}

static UINT64 computer_get_resource_base_alignment_bytes(TextureComputer* self) {
    return self->layout.base_alignment;
}

static UINT64 computer_get_mip_level_offset_bytes(TextureComputer* self, UINT32 plane, UINT32 mip) {
    if (plane >= self->layout.plane_count || mip >= self->layout.mip_levels)
        return 0;
    return self->layout.planes[plane].base_offset + self->layout.planes[plane].mips[mip].offset;
}

static UINT64 computer_get_texel_element_offset_bytes(TextureComputer* self, UINT32 plane, UINT32 mip,
                                                      UINT64 x, UINT32 y, UINT32 z_or_slice, UINT32 sample,
                                                      UINT32* bit_position) {
    return console_texel_offset(self->desc, self->layout, plane, mip, (u32)x, y, z_or_slice, sample,
                                bit_position);
}

// Subresource indices count mips first, then array slices; a volume has one per mip.
static bool split_subresource(const TextureComputer* self, UINT32 subresource, u32* mip, u32* slice) {
    u32 mips = self->layout.mip_levels;
    *mip = subresource % mips;
    *slice = subresource / mips;
    u32 slices =
        self->desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : self->desc.depth_or_array_size;
    return *slice < slices;
}

static HRESULT computer_copy_into_subresource(TextureComputer* self, void* texture, UINT32 plane,
                                              UINT32 subresource, const void* linear, UINT32 row_pitch,
                                              UINT32 slice_pitch) {
    u32 mip, slice;
    if (!texture || !linear || !split_subresource(self, subresource, &mip, &slice))
        return E_INVALIDARG;
    return console_copy_subresource(self->desc, self->layout, plane, mip, slice, texture, (void*)linear,
                                    row_pitch, slice_pitch, true)
               ? S_OK
               : E_INVALIDARG;
}

static HRESULT computer_copy_from_subresource(TextureComputer* self, void* linear, UINT32 plane,
                                              UINT32 subresource, UINT32 sample, const void* texture,
                                              UINT32 row_pitch, UINT32 slice_pitch) {
    u32 mip, slice;
    if (!texture || !linear || !split_subresource(self, subresource, &mip, &slice))
        return E_INVALIDARG;
    if (sample != 0) {
        LOG_W("xg", "CopyFromSubresource: sample %u of an MSAA texture is not supported", sample);
        return E_NOTIMPL;
    }
    return console_copy_subresource(self->desc, self->layout, plane, mip, slice, (void*)texture, linear,
                                    row_pitch, slice_pitch, false)
               ? S_OK
               : E_INVALIDARG;
}

static HRESULT computer_get_texel_coordinate(TextureComputer*, UINT64, UINT32*, UINT32*, UINT64*, UINT32*,
                                             UINT32*, UINT32*) {
    LOG_W("xg", "XGTextureAddressComputer::GetTexelCoordinate is not implemented");
    return E_NOTIMPL;
}

// Tiled resources: titles stream textures in 64 KiB tiles, mapping page i of a texture's memory for
// tile i, so tiles follow the layout in memory: a standard mip's tiles start where the mip does, and
// the mips in the mip tail share the tail's tile(s) ("packed" mips).
struct PackedMips {
    u8 standard_mips;
    u8 packed_mips;
    u32 packed_tiles; // per array slice
    u32 first_packed_tile;
};

struct TileShape {
    u32 width, height, depth; // in texels
};

struct SubresourceTiling {
    u32 width_in_tiles;
    u16 height_in_tiles;
    u16 depth_in_tiles;
    u32 first_tile; // PACKED_TILE for mips in the tail
};

#define TILE_SIZE   0x10000u
#define PACKED_TILE 0xFFFFFFFFu

static HRESULT computer_get_resource_tiling(TextureComputer* self, UINT32* tile_count, PackedMips* packed,
                                            TileShape* shape, UINT32* tiling_count, UINT32 first_tiling,
                                            SubresourceTiling* tilings) {
    const ConsolePlaneLayout& p = self->layout.planes[0];
    u32 mips = self->layout.mip_levels;
    u32 slices =
        self->desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : self->desc.depth_or_array_size;
    // The tile shape is the swizzle block of the standard mips, which must be 64 KiB.
    ConsoleSubresourceAddressing a = {};
    bool tiled = p.standard_mip_count > 0 &&
                 console_subresource_addressing(self->desc, self->layout, 0, 0, 0, &a, false) && !a.linear &&
                 a.block_bytes_shift == 16;
    if (!tiled && p.standard_mip_count > 0) {
        LOG_W("xg", "GetResourceTiling of a texture without 64 KiB tiles (format %d, swizzle mode %u)",
              self->desc.format, p.mips[0].swizzle_mode);
        return E_INVALIDARG;
    }
    if (tile_count)
        *tile_count = (UINT32)((self->layout.size + TILE_SIZE - 1) / TILE_SIZE);
    u32 tail_tiles = 0;
    u64 tail_offset = 0;
    if (p.tail_mip_count) {
        const ConsoleMipLayout& first_tail = p.mips[p.standard_mip_count];
        tail_offset = p.base_offset + first_tail.offset;
        // Tile modes pack the small mips of all slices together.
        u64 tail_size = p.slice_size ? first_tail.size : p.size - first_tail.offset;
        tail_tiles = (u32)((tail_size + TILE_SIZE - 1) / TILE_SIZE);
        tail_tiles = tail_tiles ? tail_tiles : 1;
    }
    if (packed) {
        packed->standard_mips = (u8)p.standard_mip_count;
        packed->packed_mips = (u8)p.tail_mip_count;
        packed->packed_tiles = tail_tiles;
        packed->first_packed_tile =
            p.tail_mip_count ? (u32)(ALIGN_DOWN(tail_offset, (u64)TILE_SIZE) / TILE_SIZE) : 0;
    }
    FormatInfo f = format_info(self->desc.format);
    u32 block_w = f.block_width ? f.block_width : 1, block_h = f.block_height ? f.block_height : 1;
    if (shape) {
        if (tiled) {
            shape->width = (1u << a.block_shift[0]) * block_w;
            shape->height = (1u << a.block_shift[1]) * block_h;
            shape->depth = 1u << a.block_shift[2];
        } else {
            *shape = {0, 0, 0}; // everything is packed
        }
    }
    if (tiling_count) {
        u32 total = mips * slices;
        u32 count = first_tiling < total ? total - first_tiling : 0;
        count = count < *tiling_count ? count : *tiling_count;
        for (u32 i = 0; i < count && tilings; i++) {
            u32 sub = first_tiling + i, mip = sub % mips, slice = sub / mips;
            const ConsoleMipLayout& m = p.mips[mip];
            SubresourceTiling& t = tilings[i];
            if (mip >= p.standard_mip_count) {
                t = {0, 0, 0, PACKED_TILE};
                continue;
            }
            u32 tw = 1u << a.block_shift[0], th = 1u << a.block_shift[1], td = 1u << a.block_shift[2];
            u32 depth =
                self->desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? m.depth_or_array_size : 1;
            t.width_in_tiles = (m.width + tw - 1) / tw;
            t.height_in_tiles = (u16)((m.height + th - 1) / th);
            t.depth_in_tiles = (u16)((depth + td - 1) / td);
            t.first_tile = (u32)(console_subresource_start(p, mip, slice) / TILE_SIZE);
        }
        *tiling_count = count;
    }
    return S_OK;
}

static HRESULT computer_get_texture_view_descriptor(TextureComputer*, UINT32, void*) {
    LOG_W("xg", "XGTextureAddressComputer::GetTextureViewDescriptor is not implemented");
    return E_NOTIMPL;
}

// Tiled (reserved) resources use the _T swizzle modes.
static bool computer_is_tiled_resource(TextureComputer* self) {
    u32 mode = self->layout.planes[0].mips[0].swizzle_mode;
    return mode >= 16 && mode <= 19;
}

static HRESULT computer_get_swizzle_pattern_info(TextureComputer*, UINT32, void*) {
    LOG_W("xg", "XGTextureAddressComputer::GetSwizzlePatternInfo is not implemented");
    return E_NOTIMPL;
}

static const void* const k_computer_vtable[] = {
    (void*)&computer_add_ref,
    (void*)&computer_release,
    (void*)&computer_get_resource_layout,
    (void*)&computer_get_resource_size_bytes,
    (void*)&computer_get_resource_base_alignment_bytes,
    (void*)&computer_get_mip_level_offset_bytes,
    (void*)&computer_get_texel_element_offset_bytes,
    (void*)&computer_get_texel_coordinate,
    (void*)&computer_copy_into_subresource,
    (void*)&computer_copy_from_subresource,
    (void*)&computer_get_resource_tiling,
    (void*)&computer_get_texture_view_descriptor,
    (void*)&computer_is_tiled_resource,
    (void*)&computer_get_swizzle_pattern_info,
};

// --- exports ---------------------------------------------------------------------------------------

static HRESULT __cdecl XGSuggestSwizzleMode(const D3D12_RESOURCE_DESC* desc, UINT32 flags, UINT32* layout) {
    if (!desc || !layout)
        return E_INVALIDARG;
    u32 suggested = console_suggest_layout(desc_from_d3d12(*desc));
    if (!suggested) {
        LOG_W("xg", "XGSuggestSwizzleMode: no swizzle mode for format %d", desc->Format);
        return E_INVALIDARG;
    }
    *layout = suggested;
    return S_OK;
}

static HRESULT create_computer(const ConsoleTextureDesc& d, const void* const* vtable,
                               TextureComputer** out) {
    *out = nullptr;
    TextureComputer* c = (TextureComputer*)calloc(1, sizeof(TextureComputer));
    if (!c)
        return E_OUTOFMEMORY;
    c->vtable = vtable;
    c->refs = 1;
    c->desc = d;
    if (!console_texture_layout(c->desc, &c->layout)) {
        LOG_W("xg",
              "XGCreateTextureComputer: no layout for dim %u, %llux%ux%u, mips %u, format %d, layout 0x%x",
              d.dimension, d.width, d.height, d.depth_or_array_size, d.mip_levels, d.format, d.layout);
        free(c);
        return E_INVALIDARG;
    }
    *out = c;
    return S_OK;
}

static HRESULT __cdecl XGCreateTextureComputer(const D3D12_RESOURCE_DESC* desc, TextureComputer** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    return create_computer(desc_from_d3d12(*desc), k_computer_vtable, out);
}

static const HleExport k_exports[] = {
    HLE_EXPORT(XGSuggestSwizzleMode),
    HLE_EXPORT(XGCreateTextureComputer),
};

// --- Xbox One ----------------------------------------------------------------------------------------
//
// The same library an earlier generation back: other layout structs, tile modes named on their own, and
// texture descriptions of Direct3D 11's kind next to Direct3D 12's.

struct XboxOneMipLayout {
    u64 size;   // of all slices
    u64 offset; // from the start of the texture; 0 for metadata
    u64 slice_2d_size;
    u32 pitch_pixels;
    u32 pitch_bytes;
    u32 alignment;
    u32 padded_width;
    u32 padded_height;
    u32 padded_depth_or_array_size;
    u32 width;
    u32 height;
    u32 depth_or_array_size;
    u32 sample_count;
    u32 tile_mode;
    u64 bank_rotation_address_mask;
    u64 bank_rotation_bytes_per_slice;
    u32 slice_depth;
};
static_assert(sizeof(XboxOneMipLayout) == 96, "Xbox One mip layout");

struct XboxOnePlaneLayout {
    u32 usage;
    u64 size;
    u64 base_offset;
    u64 base_alignment;
    u32 bytes_per_element;
    XboxOneMipLayout mips[CONSOLE_MAX_MIPS];
};
static_assert(sizeof(XboxOnePlaneLayout) == 1480, "Xbox One plane layout");

struct XboxOneTextureLayout {
    u64 size;
    u64 base_alignment;
    u32 mip_levels;
    u32 plane_count;
    XboxOnePlaneLayout planes[CONSOLE_MAX_PLANES];
    u32 dimension;
};
static_assert(sizeof(XboxOneTextureLayout) == 5952, "Xbox One texture layout");

static HRESULT xbox_one_get_resource_layout(TextureComputer* self, XboxOneTextureLayout* out) {
    if (!out)
        return E_INVALIDARG;
    const ConsoleTextureLayout& l = self->layout;
    *out = {};
    out->size = l.size;
    out->base_alignment = l.base_alignment;
    out->mip_levels = l.mip_levels;
    out->plane_count = l.plane_count;
    out->dimension = l.dimension;
    for (u32 i = 0; i < l.plane_count; i++) {
        const ConsolePlaneLayout& p = l.planes[i];
        XboxOnePlaneLayout& o = out->planes[i];
        o.usage = p.usage;
        o.size = p.size;
        o.base_offset = p.base_offset;
        o.base_alignment = p.base_alignment;
        o.bytes_per_element = p.bytes_per_element;
        for (u32 m = 0; m < l.mip_levels; m++) {
            const ConsoleMipLayout& ml = p.mips[m];
            bool image = ml.padded_width != 0;
            o.mips[m] = {image ? ml.slice_2d_size * ml.padded_depth_or_array_size : ml.size,
                         image ? p.base_offset + ml.offset : 0,
                         ml.slice_2d_size,
                         ml.pitch_pixels,
                         ml.pitch_bytes,
                         ml.alignment,
                         ml.padded_width,
                         ml.padded_height,
                         ml.padded_depth_or_array_size,
                         ml.width,
                         ml.height,
                         ml.depth_or_array_size,
                         ml.sample_count,
                         ml.swizzle_mode,
                         ml.bank_rotation_address_mask,
                         ml.bank_rotation_bytes_per_slice,
                         ml.slice_depth};
        }
    }
    return S_OK;
}

// The library's mip offsets hold the plane's already, and it adds that again.
static UINT64 xbox_one_get_mip_level_offset_bytes(TextureComputer* self, UINT32 plane, UINT32 mip) {
    u64 offset = computer_get_mip_level_offset_bytes(self, plane, mip);
    return plane < self->layout.plane_count ? offset + self->layout.planes[plane].base_offset : offset;
}

static UINT64 xbox_one_get_texel_element_offset_bytes(TextureComputer* self, UINT32 plane, UINT32 mip,
                                                      UINT64 x, UINT32 y, UINT32 z_or_slice, UINT32 sample) {
    return console_texel_offset(self->desc, self->layout, plane, mip, (u32)x, y, z_or_slice, sample, nullptr);
}

static HRESULT xbox_one_copy_from_subresource(TextureComputer* self, void* linear, UINT32 plane,
                                              UINT32 subresource, const void* texture, UINT32 row_pitch,
                                              UINT32 slice_pitch) {
    return computer_copy_from_subresource(self, linear, plane, subresource, 0, texture, row_pitch,
                                          slice_pitch);
}

static bool xbox_one_is_tiled_resource(TextureComputer* self) {
    return tile_mode_reserved(console_swizzle_mode(self->desc));
}

static const void* const k_xbox_one_computer_vtable[] = {
    (void*)&computer_add_ref,
    (void*)&computer_release,
    (void*)&xbox_one_get_resource_layout,
    (void*)&computer_get_resource_size_bytes,
    (void*)&computer_get_resource_base_alignment_bytes,
    (void*)&xbox_one_get_mip_level_offset_bytes,
    (void*)&xbox_one_get_texel_element_offset_bytes,
    (void*)&computer_get_texel_coordinate,
    (void*)&computer_copy_into_subresource,
    (void*)&xbox_one_copy_from_subresource,
    (void*)&computer_get_resource_tiling,
    (void*)&computer_get_texture_view_descriptor,
    (void*)&xbox_one_is_tiled_resource,
};

struct XboxOneTexture2DDesc {
    u32 width;
    u32 height;
    u32 mip_levels;
    u32 array_size;
    DXGI_FORMAT format;
    DXGI_SAMPLE_DESC sample;
    u32 usage;
    u32 bind_flags;
    u32 cpu_access_flags;
    u32 misc_flags;
    u32 esram_offset;
    u32 esram_usage;
    u32 tile_mode;
    u32 pitch;
};
static_assert(sizeof(XboxOneTexture2DDesc) == 60, "Xbox One 2D texture description");

#define BIND_RENDER_TARGET    0x20u
#define BIND_DEPTH_STENCIL    0x40u
#define BIND_UNORDERED_ACCESS 0x80u

#define MISC_FORCE_TEXTURE_COMPATIBILITY 0x8000u
#define MISC_NO_COLOR_COMPRESSION        0x80000u
#define MISC_NO_DEPTH_COMPRESSION        0x100000u
#define MISC_ENABLE_DCC                  0x400000u
#define MISC_TILED                       0x8000000u

u32 xg_resource_flags(u32 bind, u32 misc) {
    static const struct {
        u32 from, to;
    } binds[] = {{BIND_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET},
                 {BIND_DEPTH_STENCIL, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL},
                 {BIND_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS}},
      miscs[] = {{MISC_FORCE_TEXTURE_COMPATIBILITY, CONSOLE_RESOURCE_FLAG_FORCE_TEXTURE_COMPATIBILITY},
                 {MISC_NO_COLOR_COMPRESSION, CONSOLE_RESOURCE_FLAG_DENY_COLOR_COMPRESSION_DATA},
                 {MISC_NO_DEPTH_COMPRESSION, CONSOLE_RESOURCE_FLAG_DENY_DEPTH_STENCIL_HTILE},
                 {MISC_ENABLE_DCC, CONSOLE_RESOURCE_FLAG_ALLOW_DCC}};
    u32 flags = 0;
    for (const auto& f : binds)
        flags |= bind & f.from ? f.to : 0;
    for (const auto& f : miscs)
        flags |= misc & f.from ? f.to : 0;
    return flags;
}

static HRESULT __cdecl xbox_one_create_texture_computer(const D3D12_RESOURCE_DESC* desc,
                                                        TextureComputer** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    return create_computer(desc_from_d3d12(*desc), k_xbox_one_computer_vtable, out);
}

static bool desc_from_2d(const XboxOneTexture2DDesc* desc, ConsoleTextureDesc* out) {
    if (!desc || desc->tile_mode >= TILE_MODE_COUNT)
        return false;
    if (desc->pitch)
        LOG_W_ONCE("xg", "2D textures with a pitch of the title's own (%u) aren't supported", desc->pitch);
    *out = {};
    out->dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    out->width = desc->width;
    out->height = desc->height;
    out->depth_or_array_size = desc->array_size;
    out->mip_levels = desc->mip_levels;
    out->format = desc->format;
    out->sample_count = desc->sample.Count ? desc->sample.Count : 1;
    out->layout = CONSOLE_LAYOUT_SWIZZLE | desc->tile_mode;
    out->flags = xg_resource_flags(desc->bind_flags, desc->misc_flags);
    return true;
}

static HRESULT __cdecl XGCreateTexture2DComputer(const XboxOneTexture2DDesc* desc, TextureComputer** out) {
    ConsoleTextureDesc d;
    if (!out || !desc_from_2d(desc, &d))
        return E_INVALIDARG;
    return create_computer(d, k_xbox_one_computer_vtable, out);
}

static UINT32 __cdecl XGComputeOptimalTileMode(UINT32 dimension, DXGI_FORMAT, UINT32, UINT32, UINT32,
                                               UINT32 sample_count, UINT32 bind_flags, UINT32 misc_flags) {
    ConsoleTextureDesc d = {};
    d.dimension = dimension;
    d.sample_count = sample_count;
    d.layout =
        misc_flags & MISC_TILED ? D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.flags = xg_resource_flags(bind_flags, 0);
    return tile_mode_suggest(d);
}

static void __cdecl XGComputeOptimalDepthStencilTileModes(DXGI_FORMAT format, UINT32, UINT32, UINT32,
                                                          UINT32 sample_count, BOOL /*compressed*/,
                                                          BOOL tiled, BOOL texture_compatible,
                                                          UINT32* depth_mode, UINT32* stencil_mode) {
    ConsoleTextureDesc d = {};
    d.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.sample_count = sample_count;
    d.layout = tiled ? D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
              (texture_compatible ? CONSOLE_RESOURCE_FLAG_FORCE_TEXTURE_COMPATIBILITY : 0);
    // Formats with stencil have neither kind.
    bool none = (tiled || texture_compatible) && format_info(format).kind == FORMAT_KIND_DEPTH_STENCIL;
    u32 mode = none ? ~0u : tile_mode_suggest(d);
    if (depth_mode)
        *depth_mode = mode;
    if (stencil_mode)
        *stencil_mode = mode;
}

static const HleExport k_xbox_one_exports[] = {
    HLE_EXPORT_AS(xbox_one_create_texture_computer, "XGCreateTextureComputer"),
    HLE_EXPORT(XGCreateTexture2DComputer),
    HLE_EXPORT(XGComputeOptimalTileMode),
    HLE_EXPORT(XGComputeOptimalDepthStencilTileModes),
};

// --- Xbox One, first system layer --------------------------------------------------------------------
//
// The library as its first titles (those of kernelx.dll) know it: smaller layout structs, fewer computer
// methods and parameters, and functions that lay a texture out without a computer. Titles of the second
// Direct3D 11 interface have those functions with the later structs and parameters.

static bool later_structs() {
    return d3d11_version() >> 16 == 2;
}

struct KernelxMipLayout {
    u64 size;
    u64 offset;
    u64 slice_2d_size;
    u32 pitch_pixels;
    u32 pitch_bytes;
    u32 alignment;
    u32 padded_width;
    u32 padded_height;
    u32 padded_depth_or_array_size;
    u32 width;
    u32 height;
    u32 depth_or_array_size;
    u32 sample_count;
    u32 tile_mode;
};
static_assert(sizeof(KernelxMipLayout) == 0x48, "first Xbox One mip layout");
static_assert(offsetof(XboxOneMipLayout, tile_mode) == offsetof(KernelxMipLayout, tile_mode),
              "mip layouts start the same");

struct KernelxPlaneLayout {
    u32 usage;
    u64 size;
    u64 base_offset;
    u64 base_alignment;
    u32 bytes_per_element;
    KernelxMipLayout mips[CONSOLE_MAX_MIPS];
};
static_assert(sizeof(KernelxPlaneLayout) == 0x460, "first Xbox One plane layout");

struct KernelxResourceLayout {
    u64 size;
    u64 base_alignment;
    u32 mip_levels;
    u32 plane_count;
    KernelxPlaneLayout planes[3];
    u32 dimension;
};
static_assert(sizeof(KernelxResourceLayout) == 0xD40, "first Xbox One resource layout");

static HRESULT kernelx_get_resource_layout(TextureComputer* self, KernelxResourceLayout* out) {
    XboxOneTextureLayout l;
    if (!out)
        return E_INVALIDARG;
    xbox_one_get_resource_layout(self, &l);
    *out = {};
    out->size = l.size;
    out->base_alignment = l.base_alignment;
    out->mip_levels = l.mip_levels;
    out->plane_count = l.plane_count < ARRAY_COUNT(out->planes) ? l.plane_count : ARRAY_COUNT(out->planes);
    out->dimension = l.dimension;
    for (u32 i = 0; i < out->plane_count; i++) {
        const XboxOnePlaneLayout& p = l.planes[i];
        KernelxPlaneLayout& o = out->planes[i];
        o.usage = p.usage;
        o.size = p.size;
        o.base_offset = p.base_offset;
        o.base_alignment = p.base_alignment;
        o.bytes_per_element = p.bytes_per_element;
        for (u32 m = 0; m < l.mip_levels; m++)
            memcpy(&o.mips[m], &p.mips[m], sizeof(o.mips[m]));
    }
    return S_OK;
}

static const void* const k_kernelx_computer_vtable[] = {
    (void*)&computer_add_ref,
    (void*)&computer_release,
    (void*)&kernelx_get_resource_layout,
    (void*)&xbox_one_get_mip_level_offset_bytes,
    (void*)&xbox_one_get_texel_element_offset_bytes,
    (void*)&computer_copy_into_subresource,
    (void*)&xbox_one_copy_from_subresource,
    (void*)&computer_get_resource_tiling,
};

struct KernelxTexture3DDesc {
    u32 width;
    u32 height;
    u32 depth;
    u32 mip_levels;
    DXGI_FORMAT format;
    u32 usage;
    u32 bind_flags;
    u32 cpu_access_flags;
    u32 misc_flags;
    u32 esram_offset;
    u32 esram_usage;
    u32 tile_mode;
    u32 pitch;
};
static_assert(sizeof(KernelxTexture3DDesc) == 0x34, "first Xbox One 3D texture description");

static bool desc_from_3d(const KernelxTexture3DDesc* desc, ConsoleTextureDesc* out) {
    if (!desc || desc->tile_mode >= TILE_MODE_COUNT)
        return false;
    if (desc->pitch)
        LOG_W_ONCE("xg", "3D textures with a pitch of the title's own (%u) aren't supported", desc->pitch);
    *out = {};
    out->dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    out->width = desc->width;
    out->height = desc->height;
    out->depth_or_array_size = desc->depth;
    out->mip_levels = desc->mip_levels;
    out->format = desc->format;
    out->sample_count = 1;
    out->layout = CONSOLE_LAYOUT_SWIZZLE | desc->tile_mode;
    out->flags = xg_resource_flags(desc->bind_flags, desc->misc_flags);
    return true;
}

static HRESULT __cdecl kernelx_create_texture_2d_computer(const XboxOneTexture2DDesc* desc,
                                                          TextureComputer** out) {
    ConsoleTextureDesc d;
    if (!out || !desc_from_2d(desc, &d))
        return E_INVALIDARG;
    return create_computer(d, later_structs() ? k_xbox_one_computer_vtable : k_kernelx_computer_vtable, out);
}

static HRESULT __cdecl kernelx_create_texture_3d_computer(const KernelxTexture3DDesc* desc,
                                                          TextureComputer** out) {
    ConsoleTextureDesc d;
    if (!out || !desc_from_3d(desc, &d))
        return E_INVALIDARG;
    return create_computer(d, later_structs() ? k_xbox_one_computer_vtable : k_kernelx_computer_vtable, out);
}

static HRESULT compute_layout(const ConsoleTextureDesc& d, void* out) {
    TextureComputer c = {};
    c.desc = d;
    if (!console_texture_layout(d, &c.layout))
        return E_INVALIDARG;
    return later_structs() ? xbox_one_get_resource_layout(&c, (XboxOneTextureLayout*)out)
                           : kernelx_get_resource_layout(&c, (KernelxResourceLayout*)out);
}

static HRESULT __cdecl XGComputeTexture2DLayout(const XboxOneTexture2DDesc* desc, void* out) {
    ConsoleTextureDesc d;
    return desc_from_2d(desc, &d) ? compute_layout(d, out) : E_INVALIDARG;
}

static HRESULT __cdecl XGComputeTexture3DLayout(const KernelxTexture3DDesc* desc, void* out) {
    ConsoleTextureDesc d;
    return desc_from_3d(desc, &d) ? compute_layout(d, out) : E_INVALIDARG;
}

#define BUFFER_ALIGNMENT 256 // what the strictest use, as a constant buffer, needs

template <typename Layout> static void buffer_layout(u32 byte_width, Layout* out) {
    *out = {};
    out->size = ALIGN_UP((u64)byte_width, (u64)BUFFER_ALIGNMENT);
    out->base_alignment = BUFFER_ALIGNMENT;
    out->mip_levels = 1;
    out->plane_count = 1;
    out->planes[0].size = out->size;
    out->planes[0].base_alignment = BUFFER_ALIGNMENT;
    out->dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
}

static HRESULT __cdecl XGComputeBufferLayout(const u32* byte_width, void* out) {
    if (!byte_width || !out) // the description's first member
        return E_INVALIDARG;
    if (later_structs())
        buffer_layout(*byte_width, (XboxOneTextureLayout*)out);
    else
        buffer_layout(*byte_width, (KernelxResourceLayout*)out);
    return S_OK;
}

// The later form has two flags ahead of the results, which the first one has in their place.
static void __cdecl kernelx_optimal_depth_stencil_tile_modes(DXGI_FORMAT format, UINT32 width, UINT32 height,
                                                             UINT32 array_size, UINT32 sample_count,
                                                             BOOL compressed, UINT32* tiled_or_depth_mode,
                                                             UINT32* compatible_or_stencil_mode,
                                                             UINT32* depth_mode, UINT32* stencil_mode) {
    bool later = later_structs();
    XGComputeOptimalDepthStencilTileModes(
        format, width, height, array_size, sample_count, compressed,
        later && (UINT32)(uptr)tiled_or_depth_mode, later && (UINT32)(uptr)compatible_or_stencil_mode,
        later ? depth_mode : tiled_or_depth_mode, later ? stencil_mode : compatible_or_stencil_mode);
}

static const HleExport k_kernelx_exports[] = {
    HLE_EXPORT_AS(kernelx_create_texture_2d_computer, "XGCreateTexture2DComputer"),
    HLE_EXPORT_AS(kernelx_create_texture_3d_computer, "XGCreateTexture3DComputer"),
    HLE_EXPORT(XGComputeBufferLayout),
    HLE_EXPORT(XGComputeTexture2DLayout),
    HLE_EXPORT(XGComputeTexture3DLayout),
    HLE_EXPORT(XGComputeOptimalTileMode),
    HLE_EXPORT_AS(kernelx_optimal_depth_stencil_tile_modes, "XGComputeOptimalDepthStencilTileModes"),
};

extern const HleModule g_hle_module_xg_x_kernelx = {"xg_x.dll", k_kernelx_exports,
                                                    ARRAY_COUNT(k_kernelx_exports)};
extern const HleModule g_hle_module_xg_x = {"xg_x.dll", k_xbox_one_exports, ARRAY_COUNT(k_xbox_one_exports)};
extern const HleModule g_hle_module_xg_xs = {"xg_xs.dll", k_exports, ARRAY_COUNT(k_exports)};
