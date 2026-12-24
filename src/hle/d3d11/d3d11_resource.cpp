// Direct3D 11 buffers, textures and views. Placement resources are the title's own memory; buffers need
// nothing but their address, textures are console D3D12 ones.

#include "hle/d3d11/d3d11_objects.h"

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "gpu/console_layout.h"
#include "gpu/formats.h"
#include "gpu/gpu.h"
#include "gpu/image_formats.h"
#include "gpu/tile_mode_layout.h"
#include "gpu/x360_texture.h"
#include "hle/d3d12/descriptor_shadow.h"
#include "hle/d3d12/texture_sync.h"
#include "hle/d3d12/views.h"
#include "hle/xg/xg_xs.h"
#include "hle/xmem/xmem.h"

static void* const* g_resource_table;
static void* const* g_view_table;
static void* const* g_shader_resource_view_table;

// Number formats of buffer descriptors.
#define HARDWARE_FORMAT_UINT  4
#define HARDWARE_FORMAT_FLOAT 7

// --- memory of dynamic buffers -----------------------------------------------------------------------

#define BLOCK_CHUNK   KiB(64) // smaller blocks are carved out of chunks and reused; larger ones aren't kept
#define BLOCK_MIN     256u    // constants bind without a copy at multiples of it
#define BLOCK_CLASSES 8       // sizes from BLOCK_MIN to BLOCK_CHUNK / 2

static SRWLOCK g_block_lock = SRWLOCK_INIT;
static D3d11Block* g_free_blocks[BLOCK_CLASSES];
static_assert(BLOCK_MIN << BLOCK_CLASSES == BLOCK_CHUNK, "block sizes");

static u64 buffer_attributes(u32 size, u32 cpu_access) {
    u32 memory_type =
        cpu_access & D3D11_CPU_ACCESS_READ ? XMEM_TYPE_GRAPHICS_CACHEABLE : XMEM_TYPE_GRAPHICS_WRITECOMBINE;
    return xmem_d3d_attributes(XMEM_D3D_OBJECT_RESOURCE, memory_type, size, BLOCK_MIN, false);
}

static D3d11Block* take_block(u32 bytes) {
    u32 size = bytes, count = 1, index = 0;
    if (bytes < BLOCK_CHUNK) {
        while (index < BLOCK_CLASSES && BLOCK_MIN << index < bytes)
            index++;
        size = BLOCK_MIN << index;
        count = BLOCK_CHUNK / size;
        if (index < BLOCK_CLASSES) {
            AcquireSRWLockExclusive(&g_block_lock);
            D3d11Block* b = g_free_blocks[index];
            if (b)
                g_free_blocks[index] = b->next;
            ReleaseSRWLockExclusive(&g_block_lock);
            if (b)
                return b;
        }
    }
    u8* memory = (u8*)xmem_alloc((usize)size * count, buffer_attributes(size * count, 0));
    if (!memory)
        return nullptr;
    D3d11Block* blocks = (D3d11Block*)calloc(count, sizeof(D3d11Block)); // a chunk's live forever
    if (!blocks)
        FATAL("out of memory for a dynamic buffer");
    for (u32 i = 0; i < count; i++)
        blocks[i] = {i + 1 < count ? &blocks[i + 1] : nullptr, memory + (usize)i * size, size,
                     count > 1 ? 0 : buffer_attributes(size, 0)};
    if (count > 1) {
        AcquireSRWLockExclusive(&g_block_lock);
        blocks[count - 1].next = g_free_blocks[index];
        g_free_blocks[index] = &blocks[1];
        ReleaseSRWLockExclusive(&g_block_lock);
    }
    return blocks;
}

void d3d11_give_blocks(D3d11Block* first) {
    while (D3d11Block* b = first) {
        first = b->next;
        if (b->attributes) {
            xmem_free(b->memory, b->attributes);
            free(b);
            continue;
        }
        unsigned long index;
        _BitScanForward(&index, b->size / BLOCK_MIN);
        AcquireSRWLockExclusive(&g_block_lock);
        b->next = g_free_blocks[index];
        g_free_blocks[index] = b;
        ReleaseSRWLockExclusive(&g_block_lock);
    }
}

u64 d3d11_buffer_address(const D3d11Context* c, const D3d11Resource* r) {
    const D3d11Rename* renames = c->deferred ? r->renames : nullptr;
    if (renames && renames[c->index].list == c->list_number)
        return (u64)renames[c->index].memory;
    return (u64)r->memory;
}

// New memory for a dynamic resource: the GPU may still be to read what it has.
static void* discard(D3d11Context* c, D3d11Resource* r) {
    D3d11Block* b = take_block(r->block->size);
    if (!b)
        return nullptr;
    if (!c->deferred) {
        d3d11_retire_block(r->block);
        r->block = b;
        r->memory = b->memory;
        r->descriptor[0] = (r->descriptor[0] & ~D3D11_DESCRIPTOR_ADDRESS_MASK) | (u64)b->memory;
        return b->memory;
    }
    if (!r->renames) {
        void* renames = calloc(D3D11_CONTEXTS, sizeof(D3d11Rename));
        if (!renames)
            FATAL("out of memory for a dynamic buffer");
        if (InterlockedCompareExchangePointer((void* volatile*)&r->renames, renames, nullptr))
            free(renames);
    }
    r->renames[c->index] = {c->list_number, b->memory};
    D3d11Block** blocks = d3d11_batch_blocks(c);
    b->next = *blocks;
    *blocks = b;
    return b->memory;
}

HRESULT WINAPI d3d11_map(D3d11Context* self, D3d11Resource* r, UINT, D3D11_MAP type, UINT flags,
                         D3D11_MAPPED_SUBRESOURCE* out) {
    if (!r || !out)
        return E_INVALIDARG;
    *out = {};
    if (r->dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
        if (!r->block || self->deferred) {
            LOG_W_ONCE("d3d11", "mapping textures that aren't dynamic isn't supported");
            return E_NOTIMPL;
        }
        // Unmapping copies it to the texture, so the GPU never reads this memory.
        D3d11MappedLayout l = d3d11_mapped_layout(r->texture2d.desktop);
        *out = {r->memory, l.row_pitch, l.size};
        return S_OK;
    }
    if (r->buffer.desktop.Usage == D3D11_USAGE_STAGING && !self->deferred) {
        // shortcut: a list that is recorded before this and executed after it isn't waited for by later maps,
        // until lists keep the staging buffers they use
        if (r->submission == D3D11_SUBMISSION_UNKNOWN)
            r->submission = self->submitted;
        if (r->submission > self->submitted)
            d3d11_submit(self);
        if (!d3d11_submission_done(r->submission)) {
            if (flags & D3D11_MAP_FLAG_DO_NOT_WAIT)
                return DXGI_ERROR_WAS_STILL_DRAWING;
            d3d11_submission_wait(r->submission);
        }
    }
    void* memory = (void*)d3d11_buffer_address(self, r);
    if (type == D3D11_MAP_WRITE_DISCARD && r->block) {
        u64 from = (u64)memory;
        memory = discard(self, r);
        if (!memory)
            return E_OUTOFMEMORY;
        if (!self->fast_semantics)
            d3d11_buffer_moved(self, r, from);
    }
    *out = {memory, r->buffer.desktop.ByteWidth, r->buffer.desktop.ByteWidth};
    return S_OK;
}

// The GPU sees buffers' memory itself.
void WINAPI d3d11_unmap(D3d11Context* self, D3d11Resource* r, UINT) {
    if (!r || r->dimension == D3D11_RESOURCE_DIMENSION_BUFFER || !r->block)
        return;
    const D3D11_TEXTURE2D_DESC& d = r->texture2d.desktop;
    if (r->d3d12)
        d3d11_update_texture(self, r, 0, r->memory, d3d11_mapped_layout(d).row_pitch, 0);
}

// --- resources ---------------------------------------------------------------------------------------

static void give_texture_views(D3d11Resource* texture);
static void release_x360(X360Source* source);
static void release_float_10(D3d11Resource* r);

static void resource_destroy(void* object) {
    D3d11Resource* r = (D3d11Resource*)object;
    give_texture_views(r);
    if (r->x360)
        release_x360(r->x360);
    release_float_10(r);
    if (r->block)
        d3d11_retire_block(r->block);
    free(r->renames);
    if (r->d3d12)
        d3d11_retire(r->d3d12);
    if (r->owned_attributes) {
        D3d11Block* b = (D3d11Block*)calloc(1, sizeof(D3d11Block));
        if (!b)
            FATAL("out of memory releasing a buffer");
        *b = {nullptr, (u8*)r->memory, r->buffer.desktop.ByteWidth, r->owned_attributes};
        d3d11_retire_block(b); // the GPU may still be to read it
    }
}

static const GUID* const k_buffer_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11Resource),
                                            &__uuidof(ID3D11Buffer)};
static const GUID* const k_texture_1d_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11Resource),
                                                &__uuidof(ID3D11Texture1D)};
static const GUID* const k_texture_2d_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11Resource),
                                                &__uuidof(ID3D11Texture2D)};
static const GUID* const k_texture_3d_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11Resource),
                                                &__uuidof(ID3D11Texture3D)};
static const D3d11Class k_buffer_class = {"ID3D11Buffer", k_buffer_iids, ARRAY_COUNT(k_buffer_iids),
                                          resource_destroy};
static const D3d11Class k_texture_1d_class = {"ID3D11Texture1D", k_texture_1d_iids,
                                              ARRAY_COUNT(k_texture_1d_iids), resource_destroy};
static const D3d11Class k_texture_2d_class = {"ID3D11Texture2D", k_texture_2d_iids,
                                              ARRAY_COUNT(k_texture_2d_iids), resource_destroy};
static const D3d11Class k_texture_3d_class = {"ID3D11Texture3D", k_texture_3d_iids,
                                              ARRAY_COUNT(k_texture_3d_iids), resource_destroy};

static void WINAPI resource_get_type(D3d11Resource* self, D3D11_RESOURCE_DIMENSION* out) {
    *out = self->dimension;
}

static void WINAPI resource_get_descriptor(D3d11Resource* self, D3d11ResourceDescriptor* out) {
    *out = {};
    out->resource = self;
}

static void WINAPI resource_get_desc(D3d11Resource* self, void* out) {
    switch (self->dimension) {
    case D3D11_RESOURCE_DIMENSION_BUFFER:
        memcpy(out, &self->buffer, sizeof(self->buffer));
        break;
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
        memcpy(out, &self->texture1d, sizeof(self->texture1d));
        break;
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
        memcpy(out, &self->texture3d, sizeof(self->texture3d));
        break;
    default:
        memcpy(out, &self->texture2d, sizeof(self->texture2d));
        break;
    }
}

static const ConsoleEntry k_resource_impl[] = {
    CONSOLE_ENTRY(8, resource_get_type),
    CONSOLE_ENTRY(11, resource_get_descriptor),
    CONSOLE_ENTRY(12, resource_get_desc),
};

#define GPU_WRITES 64
static u64 g_gpu_write_count; // see d3d11_note_gpu_write

static D3d11Resource* new_resource(const D3d11Class* klass, D3D11_RESOURCE_DIMENSION dimension,
                                   void* memory) {
    D3d11Resource* r = (D3d11Resource*)d3d11_alloc_child(sizeof(D3d11Resource), klass, g_resource_table);
    r->writes_seen = g_gpu_write_count > GPU_WRITES ? g_gpu_write_count - GPU_WRITES : 0;
    r->dimension = dimension;
    r->memory = memory;
    return r;
}

HRESULT WINAPI d3d11_create_placement_buffer(D3d11Device*, const D3d11BufferDesc* desc, void* memory,
                                             D3d11Resource** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Resource* r = new_resource(&k_buffer_class, D3D11_RESOURCE_DIMENSION_BUFFER, memory);
    r->buffer = *desc;
    // Channels x, y, z, w of four 32-bit floats: formats come from the shader or the view.
    const u32 k_float4 = 4 | 5 << 3 | 6 << 6 | 7 << 9 | HARDWARE_FORMAT_FLOAT << 12 | 14 << 15;
    u32 stride = desc->desktop.StructureByteStride;
    u32 records = stride ? desc->desktop.ByteWidth / stride : desc->desktop.ByteWidth;
    r->descriptor[0] = (u64)memory | (u64)stride << 48;
    r->descriptor[1] = records | (u64)k_float4 << 32;
    *out = r;
    return S_OK;
}

HRESULT WINAPI d3d11_create_buffer(D3d11Device* self, const D3d11BufferDesc* desc,
                                   const D3D11_SUBRESOURCE_DATA* data, D3d11Resource** out) {
    if (!desc || !out || !desc->desktop.ByteWidth)
        return E_INVALIDARG;
    u32 size = desc->desktop.ByteWidth;
    bool dynamic = desc->desktop.Usage == D3D11_USAGE_DYNAMIC;
    D3d11Block* block = dynamic ? take_block(size) : nullptr;
    u64 attributes = dynamic ? 0 : buffer_attributes(size, desc->desktop.CPUAccessFlags);
    void* memory = !dynamic ? xmem_alloc(size, attributes) : block ? block->memory : nullptr;
    if (!memory)
        return E_OUTOFMEMORY;
    if (data && data->pSysMem)
        memcpy(memory, data->pSysMem, size);
    HRESULT hr = d3d11_create_placement_buffer(self, desc, memory, out);
    (*out)->owned_attributes = attributes;
    (*out)->block = block;
    (*out)->first_memory = (u64)memory;
    return hr;
}

static u32 full_mip_count(u32 width, u32 height, u32 depth) {
    u32 mips = 1;
    while ((width | height | depth) >> mips)
        mips++;
    return mips;
}

static D3D12_RESOURCE_DESC1 desc_2d(D3D11_TEXTURE2D_DESC* d) {
    if (!d->MipLevels)
        d->MipLevels = full_mip_count(d->Width, d->Height, 1);
    D3D12_RESOURCE_DESC1 o = {};
    o.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    o.Width = d->Width;
    o.Height = d->Height;
    o.DepthOrArraySize = (u16)d->ArraySize;
    o.MipLevels = (u16)d->MipLevels;
    o.Format = d->Format;
    o.SampleDesc.Count = d->SampleDesc.Count; // the quality is of coverage samples, which the desktop lacks
    o.Flags = (D3D12_RESOURCE_FLAGS)xg_resource_flags(d->BindFlags, d->MiscFlags);
    return o;
}

static D3D12_RESOURCE_DESC1 desc_3d(D3D11_TEXTURE3D_DESC* t) {
    if (!t->MipLevels)
        t->MipLevels = full_mip_count(t->Width, t->Height, t->Depth);
    D3D12_RESOURCE_DESC1 d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    d.Width = t->Width;
    d.Height = t->Height;
    d.DepthOrArraySize = (u16)t->Depth;
    d.MipLevels = (u16)t->MipLevels;
    d.Format = t->Format;
    d.SampleDesc.Count = 1;
    d.Flags = (D3D12_RESOURCE_FLAGS)xg_resource_flags(t->BindFlags, t->MiscFlags);
    return d;
}

// A texture in memory of its own, with `data` for each of its subresources, if there is any.
static HRESULT create_committed(D3d11Device* self, const D3D12_RESOURCE_DESC1* d, u32 subresources,
                                const D3D11_SUBRESOURCE_DATA* data, ConsoleResource** out) {
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = console_create_committed_resource(self->d3d12, &heap, D3D12_HEAP_FLAG_NONE, d,
                                                   D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                                   __uuidof(ID3D12Resource), (void**)out);
    if (FAILED(hr))
        return hr;
    for (u32 i = 0; data && i < subresources && SUCCEEDED(hr); i++)
        hr = console_resource_write_to_subresource(*out, i, nullptr, data[i].pSysMem, data[i].SysMemPitch,
                                                   data[i].SysMemSlicePitch);
    if (FAILED(hr))
        console_release(*out);
    return hr;
}

#define MAPPED_PITCH_ALIGNMENT 256

D3d11MappedLayout d3d11_mapped_layout(const D3D11_TEXTURE2D_DESC& d) {
    FormatInfo f = format_info(d.Format);
    u32 columns = (d.Width + f.block_width - 1) / f.block_width;
    u32 rows = (d.Height + f.block_height - 1) / f.block_height;
    u32 pitch = ALIGN_UP(columns * f.bytes_per_element, MAPPED_PITCH_ALIGNMENT);
    return {pitch, pitch * (f.kind == FORMAT_KIND_VIDEO ? rows + (rows + 1) / 2 : rows)};
}

HRESULT WINAPI d3d11_create_texture_2d(D3d11Device* self, const D3d11Texture2dDesc* desc,
                                       const D3D11_SUBRESOURCE_DATA* data, D3d11Resource** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Texture2dDesc full = *desc;
    D3D12_RESOURCE_DESC1 d = desc_2d(&full.desktop);
    u32 subresources = full.desktop.MipLevels * full.desktop.ArraySize;
    bool dynamic = full.desktop.Usage == D3D11_USAGE_DYNAMIC && subresources == 1;
    // Only color converters read video the CPU writes (d3d11_media.cpp), from its memory.
    bool video = dynamic && format_info(full.desktop.Format).kind == FORMAT_KIND_VIDEO;
    ConsoleResource* d3d12 = nullptr;
    HRESULT hr = video ? S_OK : create_committed(self, &d, subresources, data, &d3d12);
    if (FAILED(hr))
        return hr;
    D3d11Resource* r = new_resource(&k_texture_2d_class, D3D11_RESOURCE_DIMENSION_TEXTURE2D,
                                    d3d12 ? (void*)d3d12->gpu_address : nullptr);
    r->texture2d = full;
    r->d3d12 = d3d12;
    if (dynamic) {
        r->block = take_block(d3d11_mapped_layout(full.desktop).size);
        if (!r->block)
            FATAL("out of memory for a dynamic texture");
        r->memory = r->block->memory;
    }
    *out = r;
    return S_OK;
}

HRESULT WINAPI d3d11_create_texture_3d(D3d11Device* self, const D3d11Texture3dDesc* desc,
                                       const D3D11_SUBRESOURCE_DATA* data, D3d11Resource** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Texture3dDesc full = *desc;
    D3D12_RESOURCE_DESC1 d = desc_3d(&full.desktop);
    ConsoleResource* d3d12;
    HRESULT hr = create_committed(self, &d, full.desktop.MipLevels, data, &d3d12);
    if (FAILED(hr))
        return hr;
    D3d11Resource* r =
        new_resource(&k_texture_3d_class, D3D11_RESOURCE_DIMENSION_TEXTURE3D, (void*)d3d12->gpu_address);
    r->texture3d = full;
    r->d3d12 = d3d12;
    *out = r;
    return S_OK;
}

static HRESULT create_placed(D3d11Device* self, D3D12_RESOURCE_DESC1* d, u32 tile_mode, u32 pitch,
                             void* memory, ConsoleResource** out) {
    d->Layout = (D3D12_TEXTURE_LAYOUT)(CONSOLE_LAYOUT_SWIZZLE | tile_mode);
    if (pitch)
        LOG_W_ONCE("d3d11", "placement textures with a pitch of the title's own (%u) aren't supported",
                   pitch);
    return console_create_placed_resource(self->d3d12, (u64)memory, d, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                          __uuidof(ID3D12Resource), (void**)out);
}

HRESULT WINAPI d3d11_create_placement_texture_1d(D3d11Device* self, const D3d11Texture1dDesc* desc,
                                                 u32 tile_mode, u32 pitch, void* memory,
                                                 D3d11Resource** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Texture1dDesc full = *desc;
    if (!full.desktop.MipLevels)
        full.desktop.MipLevels = full_mip_count(full.desktop.Width, 1, 1);
    D3D12_RESOURCE_DESC1 d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    d.Width = full.desktop.Width;
    d.Height = 1;
    d.DepthOrArraySize = (u16)full.desktop.ArraySize;
    d.MipLevels = (u16)full.desktop.MipLevels;
    d.Format = full.desktop.Format;
    d.SampleDesc.Count = 1;
    d.Flags = (D3D12_RESOURCE_FLAGS)xg_resource_flags(full.desktop.BindFlags, full.desktop.MiscFlags);
    // Titles make some without memory only to compose descriptors of.
    ConsoleResource* d3d12 = nullptr;
    HRESULT hr = memory ? create_placed(self, &d, tile_mode, pitch, memory, &d3d12) : S_OK;
    if (FAILED(hr))
        return hr;
    D3d11Resource* r = new_resource(&k_texture_1d_class, D3D11_RESOURCE_DIMENSION_TEXTURE1D, memory);
    r->texture1d = full;
    r->d3d12 = d3d12;
    *out = r;
    return S_OK;
}

HRESULT WINAPI d3d11_create_placement_texture_2d(D3d11Device* self, const D3d11Texture2dDesc* desc,
                                                 u32 tile_mode, u32 pitch, void* memory,
                                                 D3d11Resource** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Texture2dDesc full = *desc;
    D3D12_RESOURCE_DESC1 d = desc_2d(&full.desktop);
    ConsoleResource* d3d12;
    HRESULT hr = create_placed(self, &d, tile_mode, pitch, memory, &d3d12);
    if (FAILED(hr))
        return hr;
    D3d11Resource* r = new_resource(&k_texture_2d_class, D3D11_RESOURCE_DIMENSION_TEXTURE2D, memory);
    r->texture2d = full;
    r->d3d12 = d3d12;
    *out = r;
    return S_OK;
}

HRESULT WINAPI d3d11_create_placement_renderable_texture_2d(D3d11Device* self, const D3d11Texture2dDesc* desc,
                                                            u32 tile_mode, u32 pitch, void* const planes[4],
                                                            D3d11Resource** out) {
    if (!desc || !planes || !out)
        return E_INVALIDARG;
    // Titles lay the planes out like whole textures; the desktop has the metadata elsewhere.
    D3d11Texture2dDesc full = *desc;
    D3D12_RESOURCE_DESC1 d = desc_2d(&full.desktop);
    ConsoleTextureDesc t = {};
    t.dimension = d.Dimension;
    t.width = d.Width;
    t.height = d.Height;
    t.depth_or_array_size = d.DepthOrArraySize;
    t.mip_levels = d.MipLevels;
    t.format = d.Format;
    t.sample_count = d.SampleDesc.Count;
    t.layout = CONSOLE_LAYOUT_SWIZZLE | tile_mode;
    t.flags = d.Flags;
    ConsoleTextureLayout layout;
    if (!console_texture_layout(t, &layout))
        return E_INVALIDARG;
    u32 samples = 0;
    while (samples + 1 < layout.plane_count && layout.planes[samples].usage != CONSOLE_PLANE_DEFAULT &&
           layout.planes[samples].usage != CONSOLE_PLANE_DEPTH)
        samples++;
    return d3d11_create_placement_texture_2d(self, desc, tile_mode, pitch,
                                             (u8*)planes[0] - layout.planes[samples].base_offset, out);
}

HRESULT WINAPI d3d11_create_placement_texture_3d(D3d11Device* self, const D3d11Texture3dDesc* desc,
                                                 u32 tile_mode, u32 pitch, void* memory,
                                                 D3d11Resource** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Texture3dDesc full = *desc;
    D3D12_RESOURCE_DESC1 d = desc_3d(&full.desktop);
    ConsoleResource* d3d12;
    HRESULT hr = create_placed(self, &d, tile_mode, pitch, memory, &d3d12);
    if (FAILED(hr))
        return hr;
    D3d11Resource* r = new_resource(&k_texture_3d_class, D3D11_RESOURCE_DIMENSION_TEXTURE3D, memory);
    r->texture3d = full;
    r->d3d12 = d3d12;
    *out = r;
    return S_OK;
}

// --- textures over memory shaders write ----------------------------------------------------------------

// Desktop textures are apart from the memory the console's are in. What the CPU puts there reaches them with
// submissions (hle/d3d12/texture_sync.h); what shaders write is copied between the work that writes it and
// the work that reads it.
struct GpuWrite {
    u64 start, end;
};
static GpuWrite g_gpu_writes[GPU_WRITES]; // the last ones, by their numbers

// shortcut: deferred contexts' writes aren't followed, as their order is only known when their lists run; to
// do then once a title reads textures they wrote.
void d3d11_note_gpu_write(const D3d11Context* c, u64 address, u64 bytes) {
    if (!c->deferred && address && bytes)
        g_gpu_writes[g_gpu_write_count++ % GPU_WRITES] = {address, address + bytes};
}

static bool gpu_wrote(const D3d11Resource* texture, u64 start, u64 end) {
    if (g_gpu_write_count - texture->writes_seen > GPU_WRITES)
        return true; // not known any more
    for (u64 i = texture->writes_seen; i < g_gpu_write_count; i++) {
        const GpuWrite& w = g_gpu_writes[i % GPU_WRITES];
        if (w.start < end && start < w.end)
            return true;
    }
    return false;
}

static void copy_from_memory(D3d11Context* c, const ConsoleResource* r) {
    ConsoleTextureDesc t = {};
    t.dimension = r->desc.Dimension;
    t.width = r->desc.Width;
    t.height = r->desc.Height;
    t.depth_or_array_size = r->desc.DepthOrArraySize;
    t.mip_levels = r->desc.MipLevels;
    t.format = r->desc.Format;
    t.sample_count = 1;
    t.layout = r->desc.Layout;
    t.flags = r->desc.Flags;
    ConsoleTextureLayout layout;
    u64 unused;
    GpuAddress memory;
    ID3D12Resource* desktop = console_resource_desktop((ConsoleResource*)r, &unused, GPU_WRITE);
    if (!desktop || !console_texture_layout(t, &layout) ||
        !list_translate_gpu(c->list, r->gpu_address, r->console_bytes, GPU_READ, &memory, true))
        return;
    FormatInfo f = format_info(r->desc.Format);
    d3d11_full_barrier(c);
    u32 slices = r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : r->desc.DepthOrArraySize;
    for (u32 i = 0; i < slices * r->desc.MipLevels; i++) {
        u32 mip = i % r->desc.MipLevels;
        ConsoleSubresourceAddressing a;
        bool described = console_subresource_addressing(t, layout, 0, mip, i / r->desc.MipLevels, &a, false);
        // shortcut: tiled textures need gpu_untile and memory for what it makes, once shaders write one.
        if (!described || !a.linear || (memory.offset + a.base) % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ||
            a.pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) {
            LOG_W_ONCE("d3d11", "a texture shaders wrote isn't read as they wrote it: %ux%u, layout 0x%x",
                       (u32)r->desc.Width, r->desc.Height, (u32)r->desc.Layout);
            break;
        }
        D3D12_TEXTURE_COPY_LOCATION to = {desktop, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.SubresourceIndex = i;
        D3D12_TEXTURE_COPY_LOCATION from = {memory.buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint.Offset = memory.offset + a.base;
        from.PlacedFootprint.Footprint = {format_desktop_resource(r->desc.Format), a.width * f.block_width,
                                          a.height * f.block_height, a.depth, a.pitch};
        c->list->desktop->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    d3d11_full_barrier(c);
    if (!memory.permanent && memory.buffer)
        memory.buffer->Release();
}

// What a texture over memory in an Xbox 360 layout shows. The desktop texture's own memory is unused.
struct X360Source {
    X360Texture texture;
    u64 start[2], end[2]; // of mip 0 and of the others
    bool filled;
    u64 cpu_writes_seen;
};
#define X360_WATCH_CLIENT 0x58333630u     // "X360" (see mem_watch_writes)
static volatile LONG64 g_x360_cpu_writes; // the watches that ended: a look at them is due

static void on_x360_written(u64, u64, MemWriteKind) {
    InterlockedIncrement64(&g_x360_cpu_writes);
}

static void release_x360(X360Source* s) {
    for (u32 i = 0; i < 2; i++)
        if (s->end[i] > s->start[i])
            mem_unwatch_writes((void*)s->start[i], s->end[i] - s->start[i], X360_WATCH_CLIENT);
    free(s);
}

static bool x360_stale(const D3d11Resource* r) {
    X360Source* s = r->x360;
    u64 cpu_writes = (u64)g_x360_cpu_writes;
    bool look = s->cpu_writes_seen != cpu_writes, stale = !s->filled;
    for (u32 i = 0; i < 2; i++) {
        u64 bytes = s->end[i] - s->start[i];
        stale |= bytes && r->writes_seen != g_gpu_write_count && gpu_wrote(r, s->start[i], s->end[i]);
        stale |= bytes && look && !mem_write_watch_armed((void*)s->start[i], bytes, X360_WATCH_CLIENT);
    }
    s->cpu_writes_seen = cpu_writes;
    return stale;
}

static bool fill_x360_mip(D3d11Context* c, D3d11Resource* r, u32 mip) {
    const X360Texture& t = r->x360->texture;
    const X360Mip m = x360_mip(t, mip);
    DXGI_FORMAT format = format_desktop_resource(r->d3d12->desc.Format);
    u32 row_pitch = ALIGN_UP(m.width << t.element_shift, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    u64 bytes = ALIGN_UP((u64)row_pitch * m.height, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    GpuAddress memory;
    ID3D12Resource* scratch;
    u64 offset;
    if (!console_allocator_scratch(c->list->allocator,
                                   bytes * t.slices + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &scratch,
                                   &offset) ||
        !list_translate_gpu(c->list, m.address, (u64)m.slice_bytes * t.slices, GPU_READ, &memory, true))
        return false;
    offset = ALIGN_UP(offset, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    bool recorded = true;
    for (u32 i = 0; i < t.slices && recorded; i++)
        recorded = gpu_untile_x360(
            c->list->desktop, memory.buffer->GetGPUVirtualAddress() + memory.offset + (u64)m.slice_bytes * i,
            t, m, scratch->GetGPUVirtualAddress() + offset + bytes * i, row_pitch);
    d3d11_full_barrier(c);
    u64 unused;
    ID3D12Resource* desktop = console_resource_desktop(r->d3d12, &unused, GPU_WRITE);
    for (u32 i = 0; i < t.slices && recorded && desktop; i++) {
        D3D12_TEXTURE_COPY_LOCATION to = {desktop, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.SubresourceIndex = i * t.mips + mip;
        D3D12_TEXTURE_COPY_LOCATION from = {scratch, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint = {offset + bytes * i,
                                {format, m.width * t.block, m.height * t.block, 1, row_pitch}};
        c->list->desktop->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    if (!memory.permanent && memory.buffer)
        memory.buffer->Release();
    return recorded && desktop;
}

static void fill_x360(D3d11Context* c, D3d11Resource* r) {
    X360Source* s = r->x360;
    // Watched first: what the CPU writes from here on fills it again.
    for (u32 i = 0; i < 2; i++)
        if (s->end[i] > s->start[i])
            mem_watch_writes((void*)s->start[i], s->end[i] - s->start[i], X360_WATCH_CLIENT);
    texture_sync_host_written(r->d3d12);
    d3d11_full_barrier(c);
    s->filled = true;
    for (u32 i = 0; i < s->texture.mips; i++)
        s->filled &= fill_x360_mip(c, r, i);
    d3d11_full_barrier(c);
    d3d11_draw_state_unbound(c);
    if (!s->filled)
        LOG_W_ONCE("d3d11", "a texture in an Xbox 360 layout can't be read: %ux%u at 0x%llx",
                   s->texture.width, s->texture.height, s->texture.memory);
}

void d3d11_follow_gpu_writes(D3d11Context* c, D3d11Resource* texture) {
    if (c->deferred)
        return;
    const ConsoleResource* r = texture->d3d12;
    if (texture->x360) {
        if (x360_stale(texture))
            fill_x360(c, texture);
    } else if (texture->writes_seen == g_gpu_write_count || !r->sync_tracks) {
        return;
    } else if (gpu_wrote(texture, r->gpu_address, r->gpu_address + r->console_bytes)) {
        copy_from_memory(c, r);
    }
    texture->writes_seen = g_gpu_write_count;
}

// --- views -------------------------------------------------------------------------------------------

#define TARGET_HEAP_VIEWS 256 // views per descriptor heap; another is made when they run out

// Console descriptors for render target or depth views.
struct TargetViews {
    SRWLOCK lock;
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    ConsoleDescriptorHeap* heap; // the newest, whose first `used` descriptors were handed out
    u32 used;
    u64* free; // handed back, from any heap
    u32 free_count;
    u32 free_capacity;
};
static TargetViews g_render_targets = {SRWLOCK_INIT, D3D12_DESCRIPTOR_HEAP_TYPE_RTV};
static TargetViews g_depth_targets = {SRWLOCK_INIT, D3D12_DESCRIPTOR_HEAP_TYPE_DSV};

static HRESULT take_target(TargetViews* views, D3D12_CPU_DESCRIPTOR_HANDLE* out) {
    HRESULT hr = S_OK;
    AcquireSRWLockExclusive(&views->lock);
    if (views->free_count) {
        out->ptr = views->free[--views->free_count];
    } else {
        if (!views->heap || views->used == TARGET_HEAP_VIEWS) {
            D3D12_DESCRIPTOR_HEAP_DESC d = {views->type, TARGET_HEAP_VIEWS};
            ConsoleDescriptorHeap* heap;
            hr = console_create_descriptor_heap(g_d3d11_device->d3d12, &d, __uuidof(ID3D12DescriptorHeap),
                                                (void**)&heap);
            if (SUCCEEDED(hr)) {
                views->heap = heap; // a full one lives on: its descriptors come back to `free`
                views->used = 0;
            }
        }
        if (SUCCEEDED(hr))
            out->ptr = (usize)(views->heap->memory + (usize)views->used++ * views->heap->stride);
    }
    ReleaseSRWLockExclusive(&views->lock);
    return hr;
}

static void give_target(TargetViews* views, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    AcquireSRWLockExclusive(&views->lock);
    if (views->free_count == views->free_capacity) {
        u32 capacity = views->free_capacity ? views->free_capacity * 2 : 64;
        u64* grown = (u64*)realloc(views->free, capacity * sizeof(u64));
        if (!grown)
            FATAL("out of memory freeing a view");
        views->free = grown;
        views->free_capacity = capacity;
    }
    views->free[views->free_count++] = handle.ptr;
    ReleaseSRWLockExclusive(&views->lock);
}

D3D12_CPU_DESCRIPTOR_HANDLE d3d11_null_target() {
    static SRWLOCK s_lock = SRWLOCK_INIT;
    static D3D12_CPU_DESCRIPTOR_HANDLE s_target;
    AcquireSRWLockExclusive(&s_lock);
    if (!s_target.ptr && SUCCEEDED(take_target(&g_render_targets, &s_target))) {
        D3D12_RENDER_TARGET_VIEW_DESC d = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
        device_create_render_target_view(g_d3d11_device->d3d12, nullptr, &d, s_target);
    }
    ReleaseSRWLockExclusive(&s_lock);
    return s_target;
}

// Desktop descriptors of texture views, and what they view. A number a title still has of a view it released
// finds nothing: numbers hold how often their slot was given back.
#define TEXTURE_VIEW_BLOCK  1024
#define TEXTURE_VIEW_BLOCKS 256
struct TextureViewSlot {
    D3d11TextureView view; // `resource` is null while free
    union {                // of the whole texture without a dimension
        D3D12_SHADER_RESOURCE_VIEW_DESC desc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC written;
    };
    bool unordered;
    bool held;   // by a view; the others are of descriptors titles may still have
    u16 select;  // shader resource views: the hardware's channel of each component, 3 bits each
    f32 min_lod; // shader resource views
    // What d3d11_translated_view gives, once it is made:
    bool translated;
    u32 kind;
    u32 hardware[8];
    u32 generation;
    u32 next; // plus one: of the texture's, or of the free ones
};
static SRWLOCK g_texture_view_lock = SRWLOCK_INIT;
static TextureViewSlot* g_texture_views[TEXTURE_VIEW_BLOCKS];
static u32 g_texture_view_count;
static u32 g_texture_view_free; // plus one

static TextureViewSlot* texture_view_slot(u32 index) {
    return &g_texture_views[index / TEXTURE_VIEW_BLOCK][index % TEXTURE_VIEW_BLOCK];
}

static bool new_texture_view_block(u32 block) {
    D3D12_DESCRIPTOR_HEAP_DESC d = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3 * TEXTURE_VIEW_BLOCK};
    ID3D12DescriptorHeap* heap; // lives as long as the process
    if (block == TEXTURE_VIEW_BLOCKS || FAILED(gpu_device()->CreateDescriptorHeap(&d, IID_PPV_ARGS(&heap))))
        return false;
    TextureViewSlot* slots = (TextureViewSlot*)calloc(TEXTURE_VIEW_BLOCK, sizeof(TextureViewSlot));
    if (!slots)
        FATAL("out of memory creating a view");
    u32 stride = gpu_device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    usize first = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    for (u32 i = 0; i < TEXTURE_VIEW_BLOCK; i++)
        slots[i].view.desktop.ptr = first + (usize)i * 3 * stride; // then those of translated programs
    g_texture_views[block] = slots;
    return true;
}

static void write_view(TextureViewSlot* slot, f32 min_lod) {
    slot->translated = false;
    slot->min_lod = min_lod;
    write_texture_srv(g_d3d11_device->d3d12, slot->view.resource->d3d12,
                      slot->desc.ViewDimension ? &slot->desc : nullptr, min_lod, slot->view.desktop);
}

// The slot of a view of `texture` as `desc` describes it, or `written` for an unordered access view. It is
// one no view holds, unless `shared`. Its number is 0 without one.
static u32 take_texture_view(D3d11Resource* texture, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                             const D3D12_UNORDERED_ACCESS_VIEW_DESC* written, bool shared) {
    TextureViewSlot* slot = nullptr;
    AcquireSRWLockExclusive(&g_texture_view_lock);
    for (u32 i = texture->views; i; i = slot->next) {
        slot = texture_view_slot(i - 1);
        if ((shared || !slot->held) && slot->unordered == (written != nullptr) &&
            (written ? memcmp(&slot->written, written, sizeof(*written))
                     : memcmp(&slot->desc, desc, sizeof(*desc))) == 0) {
            slot->held |= !shared;
            ReleaseSRWLockExclusive(&g_texture_view_lock);
            return i;
        }
    }
    slot = nullptr;
    u32 index = g_texture_view_free;
    if (index) {
        slot = texture_view_slot(index - 1);
        g_texture_view_free = slot->next;
    } else if (g_texture_view_count % TEXTURE_VIEW_BLOCK ||
               new_texture_view_block(g_texture_view_count / TEXTURE_VIEW_BLOCK)) {
        index = ++g_texture_view_count;
        slot = texture_view_slot(index - 1);
    }
    if (slot) {
        slot->unordered = written != nullptr;
        slot->held = !shared;
        slot->translated = false;
        slot->select = 0;
        slot->view.resource = texture;
        if (written) {
            slot->written = *written;
            slot->view.written =
                write_texture_uav(g_d3d11_device->d3d12, texture->d3d12,
                                  written->ViewDimension ? written : nullptr, slot->view.desktop);
        } else {
            slot->desc = *desc;
            ImageFormat f = format_image(desc->Format ? desc->Format : texture->d3d12->desc.Format);
            u32 mapping = desc->ViewDimension ? desc->Shader4ComponentMapping
                                              : (u32)D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            for (u32 i = 0; i < 4; i++) {
                u32 from = D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(i, mapping);
                u32 channel = from < 4                                               ? f.select[from]
                              : from == D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 ? IMAGE_SELECT_ONE
                                                                                     : IMAGE_SELECT_ZERO;
                slot->select |= (u16)(channel << 3 * i);
            }
            write_view(slot, 0);
        }
        slot->next = texture->views;
        texture->views = index;
    }
    ReleaseSRWLockExclusive(&g_texture_view_lock);
    return slot ? index : 0;
}

static void texture_descriptor(u32 index, u64 out[4]) {
    const TextureViewSlot* slot = texture_view_slot(index - 1);
    out[0] = 0;
    out[1] = (u64)slot->select << 32;
    out[2] = D3D11_TEXTURE_DESCRIPTOR;
    out[3] = (index - 1) | (u64)slot->generation << 32;
}

static void give_texture_views(D3d11Resource* texture) {
    if (!texture->views)
        return;
    AcquireSRWLockExclusive(&g_texture_view_lock);
    for (u32 index = texture->views, next; index; index = next) {
        TextureViewSlot* slot = texture_view_slot(index - 1);
        next = slot->next;
        slot->view.resource = nullptr;
        slot->view.written = nullptr;
        slot->generation++;
        slot->next = g_texture_view_free;
        g_texture_view_free = index;
    }
    ReleaseSRWLockExclusive(&g_texture_view_lock);
}

// Has the components of a view read from the channels `select`.
static void map_channels(D3D12_SHADER_RESOURCE_VIEW_DESC* d, u32 select) {
    ImageFormat f = format_image(d->Format);
    u32 mapping[4];
    for (u32 i = 0; i < 4; i++) {
        u32 channel = select >> 3 * i & 7;
        mapping[i] = channel == IMAGE_SELECT_ONE ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1
                                                 : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
        for (u32 from = 0; channel >= IMAGE_SELECT_X && from < 4; from++)
            if (f.select[from] == channel)
                mapping[i] = from;
    }
    d->Shader4ComponentMapping =
        D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(mapping[0], mapping[1], mapping[2], mapping[3]);
}

// What a shader resource view shows, whole textures and their own formats spelled out.
static D3D12_SHADER_RESOURCE_VIEW_DESC viewed(const TextureViewSlot* slot) {
    const ConsoleResource* texture = slot->view.resource->d3d12;
    D3D12_SHADER_RESOURCE_VIEW_DESC d =
        slot->desc.ViewDimension ? slot->desc : whole_texture_srv(texture->desc);
    d.Format = d.Format ? d.Format : texture->desc.Format;
    return d;
}

// The slot of the same view as `slot` whose components are read from the channels `select`.
static TextureViewSlot* select_channels(TextureViewSlot* slot, u32 select) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d = viewed(slot);
    map_channels(&d, select);
    u32 index = take_texture_view(slot->view.resource, &d, nullptr, true);
    return index ? texture_view_slot(index - 1) : slot;
}

// Textures title code composed descriptors of, by the parts of those that say what they are.
struct MemoryTexture {
    u64 key[4];
    D3d11Resource* texture; // null if it can't be made
    D3d11View* view;
    u64 used;
};
// shortcut: textures stay until others take their place, so they read what a title puts in their memory, but
// freed memory keeps them. To do by the memory's lifetime once that is too much of it.
#define MEMORY_TEXTURES 4096
#define MEMORY_PLACES   8 // a texture has, of which it takes that unused for longest
static SRWLOCK g_memory_texture_lock = SRWLOCK_INIT;
static MemoryTexture g_memory_textures[MEMORY_TEXTURES];
static u64 g_memory_texture_uses;

// The bits of image descriptors.
#define IMAGE_BITS(h, dword, first, count)                                                                   \
    ((u32)((h)[(dword) / 2] >> ((dword) % 2 * 32 + (first))) & ((1u << (count)) - 1))
#define IMAGE_SELECTS (0xFFFull << 32) // of the second half

template <typename T> static T min(T a, T b) {
    return a < b ? a : b;
}
template <typename T> static T max(T a, T b) {
    return a > b ? a : b;
}

// Where the mips past the first of a texture in an Xbox 360 layout are, 0 without any: in pages, from bit 21
// of dword 6 on.
static u64 x360_mip_memory(const u64 h[4]) {
    return (h[3] >> 21 & 0xFFFFFFF) << 12;
}

// A 1D texture in memory of its own.
static HRESULT create_texture_1d(const D3d11Texture1dDesc* desc, D3d11Resource** out) {
    D3D12_RESOURCE_DESC1 d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    d.Width = desc->desktop.Width;
    d.Height = 1;
    d.DepthOrArraySize = (u16)desc->desktop.ArraySize;
    d.MipLevels = (u16)desc->desktop.MipLevels;
    d.Format = desc->desktop.Format;
    d.SampleDesc.Count = 1;
    ConsoleResource* d3d12;
    HRESULT hr = create_committed(g_d3d11_device, &d, 0, nullptr, &d3d12);
    if (FAILED(hr))
        return hr;
    *out = new_resource(&k_texture_1d_class, D3D11_RESOURCE_DIMENSION_TEXTURE1D, (void*)d3d12->gpu_address);
    (*out)->texture1d = *desc;
    (*out)->d3d12 = d3d12;
    return S_OK;
}

// Has `texture`, made for the description in descriptor `h`, show the memory in the Xbox 360 layout there.
static HRESULT show_x360(const u64 h[4], u32 slices, u32 mips, D3d11Resource* texture) {
    static bool s_listens = (mem_add_write_listener(on_x360_written, X360_WATCH_CLIENT), true);
    (void)s_listens;
    FormatInfo f = format_info(texture->d3d12->desc.Format);
    X360Source* s = (X360Source*)calloc(1, sizeof(X360Source));
    if (!s)
        return E_OUTOFMEMORY;
    u32 layout = IMAGE_BITS(h, 7, 17, 3), type = IMAGE_BITS(h, 3, 28, 4);
    X360Texture& t = s->texture;
    t.memory = (h[0] & IMAGE_ADDRESS_MASK) << 8;
    t.mip_memory = x360_mip_memory(h);
    t.width = IMAGE_BITS(h, 2, 0, 14) + 1;
    t.height = type == IMAGE_TYPE_1D || type == IMAGE_TYPE_1D_ARRAY ? 1 : IMAGE_BITS(h, 2, 14, 14) + 1;
    t.pitch = IMAGE_BITS(h, 4, 13, 14) + 1;
    t.slices = slices;
    t.mips = mips;
    t.block = f.block_width;
    for (u32 bytes = f.bytes_per_element; bytes > 1; bytes >>= 1)
        t.element_shift++;
    t.swap = IMAGE_BITS(h, 7, 21, 2);
    t.tiled = layout == X360_LAYOUT_2D_TILED;
    t.packed_mips = IMAGE_BITS(h, 7, 20, 1);
    for (u32 i = 0; i < mips; i++) {
        X360Mip m = x360_mip(t, i);
        u32 part = i ? 1 : 0;
        s->start[part] = part ? t.mip_memory : t.memory;
        s->end[part] = max(s->end[part], m.address + (u64)m.slice_bytes * slices);
    }
    texture->x360 = s;
    return S_OK;
}

static void make_memory_texture(const u64 h[4], MemoryTexture* m) {
    DXGI_FORMAT format = d3d11_hardware_format(IMAGE_BITS(h, 1, 20, 6), IMAGE_BITS(h, 1, 26, 4));
    u32 width = IMAGE_BITS(h, 2, 0, 14) + 1, height = IMAGE_BITS(h, 2, 14, 14) + 1,
        depth = IMAGE_BITS(h, 4, 0, 13) + 1, pitch = IMAGE_BITS(h, 4, 13, 14) + 1,
        first_slice = IMAGE_BITS(h, 5, 0, 13), slices = IMAGE_BITS(h, 5, 13, 13) + 1,
        first_mip = IMAGE_BITS(h, 3, 12, 4), mips = IMAGE_BITS(h, 3, 16, 4) + 1,
        tile_mode = IMAGE_BITS(h, 3, 20, 5), type = IMAGE_BITS(h, 3, 28, 4);
    void* memory = (void*)((h[0] & IMAGE_ADDRESS_MASK) << 8);
    D3D11_SHADER_RESOURCE_VIEW_DESC v = {};
    v.Format = format;
    HRESULT hr = E_NOTIMPL;
    u32 x360 = IMAGE_BITS(h, 7, 17, 3);
    if (x360) { // these have as many mips as there are
        mips = x360_mip_memory(h) ? min(mips, 32 - (u32)__lzcnt(max(width, height))) : 1;
        first_mip = min(first_mip, mips - 1);
    }
    if (!format || mips <= first_mip || slices <= first_slice)
        type = 0;
    // shortcut: volumes in Xbox 360 layouts aren't read; to do with their tiling once a title has one.
    if (x360 > X360_LAYOUT_2D_TILED || x360 == X360_LAYOUT_3D_LINEAR)
        type = 0;
    switch (type) {
    case IMAGE_TYPE_1D:
    case IMAGE_TYPE_1D_ARRAY: {
        D3d11Texture1dDesc d = {};
        d.desktop = {width, mips, slices, format, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE};
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
        v.Texture1DArray = {first_mip, mips - first_mip, first_slice, slices - first_slice};
        if (type == IMAGE_TYPE_1D)
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D; // which starts with the same members
        hr = x360 ? create_texture_1d(&d, &m->texture)
                  : d3d11_create_placement_texture_1d(g_d3d11_device, &d, tile_mode, 0, memory, &m->texture);
        break;
    }
    case IMAGE_TYPE_2D:
    case IMAGE_TYPE_2D_ARRAY:
    case IMAGE_TYPE_CUBE: {
        D3d11Texture2dDesc d = {};
        d.desktop = {
            width, height, mips, slices, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE};
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray = {first_mip, mips - first_mip, first_slice, slices - first_slice};
        if (type == IMAGE_TYPE_2D) {
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        } else if (type == IMAGE_TYPE_CUBE) {
            d.desktop.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
            v.TextureCubeArray = {first_mip, mips - first_mip, first_slice, (slices - first_slice) / 6};
        }
        hr = x360 ? d3d11_create_texture_2d(g_d3d11_device, &d, nullptr, &m->texture)
                  : d3d11_create_placement_texture_2d(g_d3d11_device, &d, tile_mode, 0, memory, &m->texture);
        break;
    }
    case IMAGE_TYPE_3D: {
        D3d11Texture3dDesc d = {};
        d.desktop = {width, height, depth, mips, format, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE};
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
        v.Texture3D = {first_mip, mips - first_mip};
        hr = d3d11_create_placement_texture_3d(g_d3d11_device, &d, tile_mode, 0, memory, &m->texture);
        break;
    }
    }
    if (SUCCEEDED(hr) && x360) {
        hr = show_x360(h, slices, mips, m->texture);
        if (SUCCEEDED(hr))
            hr = d3d11_create_shader_resource_view(g_d3d11_device, m->texture, &v, &m->view);
    } else if (SUCCEEDED(hr)) {
        const D3D12_RESOURCE_DESC1& d = m->texture->d3d12->desc;
        u32 made[8];
        shadow_texture_srv(d, (u64)memory, whole_texture_srv(d), 0, made);
        if (height > 1 && (made[4] >> 13 & 0x3FFF) + 1 != pitch)
            LOG_W_ONCE("d3d11", "textures in memory with a pitch of the title's own (%u) aren't supported",
                       pitch);
        hr = d3d11_create_shader_resource_view(g_d3d11_device, m->texture, &v, &m->view);
    }
    if (FAILED(hr))
        LOG_W("d3d11", "no texture for a descriptor title code composed: %016llx %016llx %016llx %016llx",
              h[0], h[1], h[2], h[3]);
}

// The descriptor of a view of the texture title code composed descriptor `h` of.
static bool memory_texture_view(const u64 h[4], u64 view[4]) {
    if (!(h[0] & IMAGE_ADDRESS_MASK))
        return false;
    u64 key[4] = {h[0], h[1] & ~IMAGE_SELECTS, h[2], h[3]};
    u64 hash = (key[0] ^ key[1] >> 7) * 0x9E3779B97F4A7C15ull >> 32;
    D3d11Resource* old_texture = nullptr;
    D3d11View* old_view = nullptr;
    AcquireSRWLockExclusive(&g_memory_texture_lock);
    MemoryTexture* m = nullptr;
    for (u32 i = 0; i < MEMORY_PLACES; i++) {
        MemoryTexture* at = &g_memory_textures[(hash + i) % MEMORY_TEXTURES];
        if (memcmp(at->key, key, sizeof(key)) == 0) {
            m = at;
            break;
        }
        m = m && m->used <= at->used ? m : at;
    }
    if (memcmp(m->key, key, sizeof(key)) != 0) {
        old_texture = m->texture;
        old_view = m->view;
        *m = {};
        memcpy(m->key, key, sizeof(key));
        make_memory_texture(h, m);
    }
    m->used = ++g_memory_texture_uses;
    bool found = m->view != nullptr;
    if (found) {
        memcpy(view, m->view->descriptor, sizeof(m->view->descriptor));
        view[1] = h[1] & IMAGE_SELECTS;
    }
    ReleaseSRWLockExclusive(&g_memory_texture_lock);
    if (old_view)
        d3d11_release(old_view);
    if (old_texture)
        d3d11_release(old_texture);
    return found;
}

// The slot of the view a descriptor is of, nullptr for none.
static TextureViewSlot* find_view(const u64 descriptor[4]) {
    u32 index = (u32)descriptor[3];
    if (descriptor[2] != D3D11_TEXTURE_DESCRIPTOR || index >= g_texture_view_count) {
        u64 whole[4];
        return descriptor[1] >> 63 && memory_texture_view(descriptor, whole) // the types of images
                   ? find_view(whole)
                   : nullptr;
    }
    TextureViewSlot* slot = texture_view_slot(index);
    if (slot->generation != (u32)(descriptor[3] >> 32) || !slot->view.resource)
        return nullptr;
    if (descriptor[0])
        LOG_W_ONCE("d3d11", "a title changes a texture view's format to 0x%x",
                   IMAGE_BITS(descriptor, 1, 20, 6) | IMAGE_BITS(descriptor, 1, 26, 4) << 8);
    u32 select = (u32)(descriptor[1] >> 32) & 0xFFF;
    return select != slot->select && !slot->unordered ? select_channels(slot, select) : slot;
}

bool d3d11_texture_view(const u64 descriptor[4], D3d11TextureView* out) {
    const TextureViewSlot* slot = find_view(descriptor);
    if (slot)
        *out = slot->view;
    return slot != nullptr;
}

// Programs change image descriptors' number format to read the bytes of sRGB textures.
static DXGI_FORMAT unsigned_normalized(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: // these share theirs with the formats of the other channel order
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_UNORM;
    default:
        return d3d11_hardware_format(format_image_xbox_one(format_image(format).format) & 0x3F, 0);
    }
}

bool d3d11_translated_view(const u64 descriptor[4], D3d11TranslatedView* out) {
    TextureViewSlot* slot = find_view(descriptor);
    if (!slot)
        return false;
    ConsoleResource* texture = slot->view.resource->d3d12;
    u32 stride = gpu_device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (u32 i = 0; i < 2; i++)
        out->desktop[i].ptr = slot->view.desktop.ptr + (i + 1) * (usize)stride;
    AcquireSRWLockExclusive(&g_texture_view_lock);
    if (!slot->translated && slot->unordered) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d =
            slot->written.ViewDimension ? slot->written : whole_texture_uav(texture->desc);
        d.Format = d.Format ? d.Format : texture->desc.Format;
        shadow_texture_uav(texture->desc, texture->gpu_address, d, slot->hardware);
        slot->kind = SHADOW_VIEW_UAV | desktop_view_element(format_desktop(d.Format))
                                           << SHADER_SHADOW_ELEMENT_SHIFT;
        for (u32 i = 0; i < 2; i++)
            write_texture_uav(g_d3d11_device->d3d12, texture, &d, out->desktop[i]);
    } else if (!slot->translated) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d = viewed(slot);
        shadow_texture_srv(texture->desc, texture->gpu_address, d, 0, slot->hardware);
        slot->kind = SHADOW_VIEW_SRV | desktop_view_element(format_desktop(d.Format))
                                           << SHADER_SHADOW_ELEMENT_SHIFT;
        write_texture_srv(g_d3d11_device->d3d12, texture, &d, slot->min_lod, out->desktop[0], true);
        DXGI_FORMAT format = unsigned_normalized(d.Format);
        if (format && (texture->cast_views ||
                       format_viewable_uncast(texture->desc.Format, texture->desc.Flags, format))) {
            d.Format = format;
            map_channels(&d, slot->select);
        }
        write_texture_srv(g_d3d11_device->d3d12, texture, &d, slot->min_lod, out->desktop[1], true);
    }
    slot->translated = true;
    ReleaseSRWLockExclusive(&g_texture_view_lock);
    out->descriptor = slot->hardware;
    out->kind = slot->kind;
    return true;
}

void d3d11_set_view_min_lod(D3d11View* view, f32 min_lod) {
    if (view->slot)
        write_view(texture_view_slot(view->slot - 1), min_lod);
}

#define APPEND_COUNTERS 63                   // views with an append counter there can be at once
static volatile long long g_append_counters; // those taken

static void view_destroy(void* object) {
    D3d11View* v = (D3d11View*)object;
    if (v->target.ptr)
        give_target(v->depth ? &g_depth_targets : &g_render_targets, v->target);
    if (v->read_only_target.ptr)
        give_target(&g_depth_targets, v->read_only_target);
    if (v->slot)
        texture_view_slot(v->slot - 1)->held = false;
    else if (u32 counter = (u32)(v->descriptor[3] >> D3D11_DESCRIPTOR_COUNTER_SHIFT))
        InterlockedAnd64(&g_append_counters, ~(1ll << (counter - 1)));
    if (v->resource->twin_of)
        d3d11_release(v->resource->twin_of->texture);
    d3d11_release(v->resource);
}

static const GUID* const k_rtv_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11View),
                                         &__uuidof(ID3D11RenderTargetView)};
static const GUID* const k_dsv_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11View),
                                         &__uuidof(ID3D11DepthStencilView)};
static const GUID* const k_srv_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11View),
                                         &__uuidof(ID3D11ShaderResourceView)};
static const GUID* const k_uav_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11View),
                                         &__uuidof(ID3D11UnorderedAccessView)};
static const D3d11Class k_rtv_class = {"ID3D11RenderTargetView", k_rtv_iids, ARRAY_COUNT(k_rtv_iids),
                                       view_destroy};
static const D3d11Class k_dsv_class = {"ID3D11DepthStencilView", k_dsv_iids, ARRAY_COUNT(k_dsv_iids),
                                       view_destroy};
static const D3d11Class k_srv_class = {"ID3D11ShaderResourceView", k_srv_iids, ARRAY_COUNT(k_srv_iids),
                                       view_destroy};
static const D3d11Class k_uav_class = {"ID3D11UnorderedAccessView", k_uav_iids, ARRAY_COUNT(k_uav_iids),
                                       view_destroy};

static void WINAPI view_get_resource(D3d11View* self, D3d11Resource** out) {
    *out = self->resource->twin_of ? self->resource->twin_of->texture : self->resource;
    d3d11_add_ref(*out);
}

static const ConsoleEntry k_view_impl[] = {
    CONSOLE_ENTRY(8, view_get_resource),
};

static D3d11View* new_view(const D3d11Class* klass, void* const* table, D3d11Resource* resource) {
    D3d11View* v = (D3d11View*)d3d11_alloc_child(sizeof(D3d11View), klass, table);
    d3d11_add_ref(resource);
    if (resource->twin_of)
        d3d11_add_ref(resource->twin_of->texture);
    v->resource = resource;
    return v;
}

// --- views in 10-bit floats --------------------------------------------------------------------------

static void release_float_10(D3d11Resource* r) {
    d3d11_release(r->float_10);
    if (!r->twin_of)
        return;
    give_target(&g_render_targets, r->twin_of->target);
    give_target(&g_render_targets, r->twin_of->packed);
    free(r->twin_of);
}

static bool is_float_10_view(const D3d11Resource* resource, DXGI_FORMAT format) {
    return format == CONSOLE_FORMAT_R10G10B10_7E3_A2_FLOAT && resource->d3d12->desc.Format != format;
}

// The twin of `r` such views are of (see D3d11Float10).
static HRESULT float_10_twin(D3d11Resource* r, D3d11Resource** out) {
    static SRWLOCK s_lock = SRWLOCK_INIT;
    D3d11Texture2dDesc desc = r->texture2d;
    D3D11_TEXTURE2D_DESC& t = desc.desktop;
    if (r->dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D || t.MipLevels != 1 || t.ArraySize != 1) {
        LOG_W("d3d11", "views in 10-bit floats are only made of 2D textures without mips");
        return E_NOTIMPL;
    }
    HRESULT hr = S_OK;
    AcquireSRWLockExclusive(&s_lock);
    if (!r->float_10) {
        D3d11Resource* twin = nullptr;
        D3d11Float10* f = (D3d11Float10*)calloc(1, sizeof(*f));
        if (!f)
            FATAL("out of memory creating a texture");
        t.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        f->texture = r;
        hr = take_target(&g_render_targets, &f->target);
        if (SUCCEEDED(hr))
            hr = take_target(&g_render_targets, &f->packed);
        if (SUCCEEDED(hr))
            hr = d3d11_create_texture_2d(g_d3d11_device, &desc, nullptr, &twin);
        if (SUCCEEDED(hr)) {
            D3D12_RENDER_TARGET_VIEW_DESC packed = {DXGI_FORMAT_R10G10B10A2_UINT,
                                                    t.SampleDesc.Count > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS
                                                                           : D3D12_RTV_DIMENSION_TEXTURE2D};
            device_create_render_target_view(g_d3d11_device->d3d12, twin->d3d12, nullptr, f->target);
            device_create_render_target_view(g_d3d11_device->d3d12, r->d3d12, &packed, f->packed);
            twin->twin_of = f;
            r->float_10 = twin;
        } else {
            if (f->target.ptr)
                give_target(&g_render_targets, f->target);
            if (f->packed.ptr)
                give_target(&g_render_targets, f->packed);
            free(f);
        }
    }
    ReleaseSRWLockExclusive(&s_lock);
    *out = r->float_10;
    return hr;
}

HRESULT WINAPI d3d11_create_render_target_view(D3d11Device* self, D3d11Resource* resource,
                                               const D3D11_RENDER_TARGET_VIEW_DESC* desc, D3d11View** out) {
    if (!resource || !resource->d3d12 || !out)
        return E_INVALIDARG;
    D3D12_RENDER_TARGET_VIEW_DESC d = {};
    if (desc) {
        d.Format = desc->Format ? desc->Format : resource->d3d12->desc.Format;
        d.ViewDimension = (D3D12_RTV_DIMENSION)desc->ViewDimension;
        switch (desc->ViewDimension) {
        case D3D11_RTV_DIMENSION_TEXTURE2D:
            d.Texture2D.MipSlice = desc->Texture2D.MipSlice;
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
            d.Texture2DArray = {desc->Texture2DArray.MipSlice, desc->Texture2DArray.FirstArraySlice,
                                desc->Texture2DArray.ArraySize};
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
            d.Texture2DMSArray = {desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize};
            break;
        case D3D11_RTV_DIMENSION_TEXTURE3D:
            d.Texture3D = {desc->Texture3D.MipSlice, desc->Texture3D.FirstWSlice, desc->Texture3D.WSize};
            break;
        default:
            LOG_W("d3d11", "render target views of dimension %d aren't supported", desc->ViewDimension);
            return E_NOTIMPL;
        }
    }
    HRESULT hr = S_OK;
    if (is_float_10_view(resource, d.Format)) {
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        hr = float_10_twin(resource, &resource);
        if (FAILED(hr))
            return hr;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE target;
    hr = take_target(&g_render_targets, &target);
    if (FAILED(hr))
        return hr;
    device_create_render_target_view(self->d3d12, resource->d3d12, desc ? &d : nullptr, target);
    D3d11View* v = new_view(&k_rtv_class, g_view_table, resource);
    v->target = target;
    *out = v;
    return S_OK;
}

HRESULT WINAPI d3d11_create_depth_stencil_view(D3d11Device* self, D3d11Resource* resource,
                                               const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, D3d11View** out) {
    if (!resource || !resource->d3d12 || !out)
        return E_INVALIDARG;
    D3D12_DEPTH_STENCIL_VIEW_DESC d = {};
    if (desc) {
        d.Format = desc->Format ? desc->Format : resource->d3d12->desc.Format;
        d.ViewDimension = (D3D12_DSV_DIMENSION)desc->ViewDimension;
        d.Flags = (D3D12_DSV_FLAGS)desc->Flags;
        switch (desc->ViewDimension) {
        case D3D11_DSV_DIMENSION_TEXTURE2D:
            d.Texture2D.MipSlice = desc->Texture2D.MipSlice;
            break;
        case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
            d.Texture2DArray = {desc->Texture2DArray.MipSlice, desc->Texture2DArray.FirstArraySlice,
                                desc->Texture2DArray.ArraySize};
            break;
        case D3D11_DSV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
            d.Texture2DMSArray = {desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize};
            break;
        default:
            LOG_W("d3d11", "depth views of dimension %d aren't supported", desc->ViewDimension);
            return E_NOTIMPL;
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE target, read_only;
    HRESULT hr = take_target(&g_depth_targets, &target);
    if (FAILED(hr))
        return hr;
    hr = take_target(&g_depth_targets, &read_only);
    if (FAILED(hr)) {
        give_target(&g_depth_targets, target);
        return hr;
    }
    if (!desc) {
        bool samples = resource->texture2d.desktop.SampleDesc.Count > 1;
        d.Format = resource->d3d12->desc.Format;
        d.ViewDimension = samples ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
    }
    D3d11View* v = new_view(&k_dsv_class, g_view_table, resource);
    v->target = target;
    v->read_only_target = read_only;
    v->depth = true;
    device_create_depth_stencil_view(self->d3d12, resource->d3d12, &d, target);
    D3D12_DSV_FLAGS all = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
    if (format_info(d.Format).kind == FORMAT_KIND_DEPTH_STENCIL)
        all |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
    v->read_only = (d.Flags & all) == all;
    d.Flags = all;
    device_create_depth_stencil_view(self->d3d12, resource->d3d12, &d, read_only);
    *out = v;
    return S_OK;
}

static u32 take_counter() {
    for (;;) {
        long long taken = g_append_counters;
        unsigned long bit;
        if (!_BitScanForward64(&bit, ~(u64)taken) || bit >= APPEND_COUNTERS) {
            LOG_W_ONCE("d3d11", "more than %u append buffers at once; the rest don't count", APPEND_COUNTERS);
            return 0;
        }
        if (InterlockedCompareExchange64(&g_append_counters, taken | 1ll << bit, taken) == taken)
            return bit + 1;
    }
}

// The descriptor of a view of `count` elements of a buffer from `first` on: of `format`, or the buffer's own
// structures without one.
static void view_buffer(D3d11View* v, DXGI_FORMAT format, u64 first, u32 count, bool raw) {
    const D3d11Resource* r = v->resource;
    u32 stride = raw      ? 4
                 : format ? format_info(format).bytes_per_element
                          : r->buffer.desktop.StructureByteStride;
    v->descriptor[0] = (r->block ? r->first_memory : (u64)r->memory) + first * stride;
    if (raw || !stride) {
        v->descriptor[1] = (u64)count * stride;
    } else {
        v->descriptor[0] |= (u64)stride << 48;
        v->descriptor[1] = count;
        v->descriptor[3] = format;
    }
}

static u32 whole_buffer_count(const D3d11Resource* r) {
    u32 stride = r->buffer.desktop.StructureByteStride;
    return r->buffer.desktop.ByteWidth / (stride ? stride : 1);
}

HRESULT WINAPI d3d11_create_shader_resource_view(D3d11Device*, D3d11Resource* resource,
                                                 const D3D11_SHADER_RESOURCE_VIEW_DESC* desc,
                                                 D3d11View** out) {
    if (!resource || !out)
        return E_INVALIDARG;
    if (resource->dimension != D3D11_RESOURCE_DIMENSION_BUFFER && !resource->d3d12)
        return E_NOTIMPL; // video in memory
    bool float_10 = desc && resource->d3d12 && is_float_10_view(resource, desc->Format);
    if (float_10) {
        HRESULT hr = float_10_twin(resource, &resource);
        if (FAILED(hr))
            return hr;
    }
    D3d11View* v = new_view(&k_srv_class, g_shader_resource_view_table, resource);
    *out = v;
    if (resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
        if (!desc)
            view_buffer(v, DXGI_FORMAT_UNKNOWN, 0, whole_buffer_count(resource), false);
        else // both kinds of buffer view start with the same members
            view_buffer(v, desc->Format, desc->BufferEx.FirstElement, desc->BufferEx.NumElements,
                        desc->ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX &&
                            desc->BufferEx.Flags & D3D11_BUFFEREX_SRV_FLAG_RAW);
        return S_OK;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    if (desc) {
        DXGI_FORMAT format = resource->d3d12->desc.Format;
        d.Format = desc->Format && !float_10 ? desc->Format : format;
        // Views with other texels than the texture's are of which fragment each sample has. Nothing bound
        // reads as zero, the first fragment, and the desktop resolves its own coverage.
        if (format_info(d.Format).bytes_per_element < format_info(format).bytes_per_element &&
            format_info(format).kind == FORMAT_KIND_COLOR) {
            if (resource->texture2d.desktop.SampleDesc.Count > 1)
                LOG_W_ONCE("d3d11", "the fragments of multisampled targets read as the first one");
            return S_OK;
        }
        d.ViewDimension = (D3D12_SRV_DIMENSION)desc->ViewDimension; // the same numbers
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        // Views of the stencil read the texture's second plane.
        u32 plane =
            d.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || d.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        switch (desc->ViewDimension) {
        case D3D11_SRV_DIMENSION_TEXTURE1D:
            d.Texture1D = {desc->Texture1D.MostDetailedMip, desc->Texture1D.MipLevels};
            break;
        case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
            d.Texture1DArray = {desc->Texture1DArray.MostDetailedMip, desc->Texture1DArray.MipLevels,
                                desc->Texture1DArray.FirstArraySlice, desc->Texture1DArray.ArraySize};
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2D:
            d.Texture2D = {desc->Texture2D.MostDetailedMip, desc->Texture2D.MipLevels, plane};
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
            d.Texture2DArray = {desc->Texture2DArray.MostDetailedMip, desc->Texture2DArray.MipLevels,
                                desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize, plane};
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DMS:
            break;
        case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
            d.Texture2DMSArray = {desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize};
            break;
        case D3D11_SRV_DIMENSION_TEXTURE3D:
            d.Texture3D = {desc->Texture3D.MostDetailedMip, desc->Texture3D.MipLevels};
            break;
        case D3D11_SRV_DIMENSION_TEXTURECUBE:
            d.TextureCube = {desc->TextureCube.MostDetailedMip, desc->TextureCube.MipLevels};
            break;
        case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
            d.TextureCubeArray = {desc->TextureCubeArray.MostDetailedMip, desc->TextureCubeArray.MipLevels,
                                  desc->TextureCubeArray.First2DArrayFace, desc->TextureCubeArray.NumCubes};
            break;
        default:
            LOG_W("d3d11", "shader resource views of dimension %d aren't supported", desc->ViewDimension);
            return S_OK; // reads as nothing bound
        }
    }
    v->slot = take_texture_view(resource, &d, nullptr, false);
    if (!v->slot) {
        d3d11_release(v);
        return E_OUTOFMEMORY;
    }
    v->format = desc ? d.Format : resource->d3d12->desc.Format;
    texture_descriptor(v->slot, v->descriptor);
    return S_OK;
}

HRESULT WINAPI d3d11_create_unordered_access_view(D3d11Device*, D3d11Resource* resource,
                                                  const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc,
                                                  D3d11View** out) {
    if (!resource || !out)
        return E_INVALIDARG;
    if (resource->dimension != D3D11_RESOURCE_DIMENSION_BUFFER && !resource->d3d12)
        return E_NOTIMPL; // video in memory
    D3d11View* v = new_view(&k_uav_class, g_view_table, resource);
    *out = v;
    if (resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
        if (!desc) {
            view_buffer(v, DXGI_FORMAT_UNKNOWN, 0, whole_buffer_count(resource), false);
            return S_OK;
        }
        u32 flags = desc->Buffer.Flags;
        view_buffer(v, desc->Format, desc->Buffer.FirstElement, desc->Buffer.NumElements,
                    flags & D3D11_BUFFER_UAV_FLAG_RAW);
        if (flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER))
            v->descriptor[3] |= (u64)take_counter() << D3D11_DESCRIPTOR_COUNTER_SHIFT;
        return S_OK;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
    if (desc) {
        d.Format = desc->Format ? desc->Format : resource->d3d12->desc.Format;
        d.ViewDimension = (D3D12_UAV_DIMENSION)desc->ViewDimension; // the same numbers
        switch (desc->ViewDimension) {
        case D3D11_UAV_DIMENSION_TEXTURE2D:
            d.Texture2D.MipSlice = desc->Texture2D.MipSlice;
            break;
        case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
            d.Texture2DArray = {desc->Texture2DArray.MipSlice, desc->Texture2DArray.FirstArraySlice,
                                desc->Texture2DArray.ArraySize};
            break;
        case D3D11_UAV_DIMENSION_TEXTURE3D:
            d.Texture3D = {desc->Texture3D.MipSlice, desc->Texture3D.FirstWSlice, desc->Texture3D.WSize};
            break;
        default:
            LOG_W("d3d11", "unordered access views of dimension %d aren't supported", desc->ViewDimension);
            return S_OK; // reads as nothing bound
        }
    }
    v->slot = take_texture_view(resource, nullptr, &d, false);
    if (!v->slot) {
        d3d11_release(v);
        return E_OUTOFMEMORY;
    }
    texture_descriptor(v->slot, v->descriptor);
    return S_OK;
}

void WINAPI d3d11_compose_view(D3d11Device*, const D3d11ResourceDescriptor* descriptor,
                               const D3d11HardwareViewDesc* desc, u64 out[4]) {
    D3d11Resource* r = descriptor->resource;
    if (!desc && r->dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
        memcpy(out, r->descriptor, sizeof(r->descriptor));
        return;
    }
    if (!desc && r->d3d12) {
        D3D12_SHADER_RESOURCE_VIEW_DESC whole = {};
        if (u32 slot = take_texture_view(r, &whole, nullptr, true))
            texture_descriptor(slot, out);
        return;
    }
    u32 dimension = desc ? desc->dimension : 0;
    bool texture = dimension == HARDWARE_VIEW_DIMENSION_TEXTURE1D;
    if (r->dimension != (texture ? D3D11_RESOURCE_DIMENSION_TEXTURE1D : D3D11_RESOURCE_DIMENSION_BUFFER) ||
        (!texture && dimension != HARDWARE_VIEW_DIMENSION_BUFFER)) {
        LOG_W_ONCE("d3d11", "composed views of dimension %u aren't supported", dimension);
        return;
    }
    u64 address = desc->flags & HARDWARE_VIEW_SET_ADDRESS ? desc->address : (u64)r->memory + desc->address;
    u64 select = desc->swizzle[0] | desc->swizzle[1] << 3 | desc->swizzle[2] << 6 | desc->swizzle[3] << 9;
    if (texture) {
        out[0] = address >> 8 | (u64)desc->data_format << 52 | (u64)desc->number_format << 58;
        out[1] = (r->texture1d.desktop.Width - 1) | (select | TILE_MODE_LINEAR << 20) << 32 |
                 ((u64)IMAGE_TYPE_1D << 60);
        out[2] = out[3] = 0;
        return;
    }
    u32 stride = r->buffer.desktop.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED
                     ? r->buffer.desktop.StructureByteStride
                     : 0;
    address += (u64)desc->buffer.first_element * (stride ? stride : 4);
    u32 number_format = desc->number_format & 0xFF;
    if (number_format > 0xF) // typeless: raw data is read as integers
        number_format = HARDWARE_FORMAT_UINT;
    out[0] = address | (u64)stride << 48;
    out[1] = desc->buffer.element_count | (select | number_format << 12 | desc->data_format << 15) << 32;
}

static u8 g_hardware_formats[1 << 10]; // by data format, then number format

DXGI_FORMAT d3d11_hardware_format(u32 data_format, u32 number_format) {
    return (DXGI_FORMAT)g_hardware_formats[(data_format & 0x3F) | (number_format & 0xF) << 6];
}

void d3d11_resource_init() {
    for (u32 f = DXGI_FORMAT_B4G4R4A4_UNORM; f; f--) { // the first of those in one hardware format
        u32 hardware = format_image_xbox_one(format_image((DXGI_FORMAT)f).format);
        FormatKind kind = format_info((DXGI_FORMAT)f).kind;
        if (hardware && (kind == FORMAT_KIND_COLOR || kind == FORMAT_KIND_BLOCK_COMPRESSED))
            g_hardware_formats[hardware] = (u8)f;
    }
    g_resource_table =
        d3d11_build_table("ID3D11Resource", k_d3d11_resource_entries, ARRAY_COUNT(k_d3d11_resource_entries),
                          k_resource_impl, ARRAY_COUNT(k_resource_impl));
    g_view_table = d3d11_build_table("ID3D11View", k_d3d11_view_entries, ARRAY_COUNT(k_d3d11_view_entries),
                                     k_view_impl, ARRAY_COUNT(k_view_impl));
    g_shader_resource_view_table = d3d11_build_table(
        "ID3D11ShaderResourceView", k_d3d11_shader_resource_view_entries,
        ARRAY_COUNT(k_d3d11_shader_resource_view_entries), k_view_impl, ARRAY_COUNT(k_view_impl));
}
