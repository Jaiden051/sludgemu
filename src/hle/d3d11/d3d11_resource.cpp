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

static void resource_destroy(void* object) {
    D3d11Resource* r = (D3d11Resource*)object;
    give_texture_views(r);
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

static D3d11Resource* new_resource(const D3d11Class* klass, D3D11_RESOURCE_DIMENSION dimension,
                                   void* memory) {
    D3d11Resource* r = (D3d11Resource*)d3d11_alloc_child(sizeof(D3d11Resource), klass, g_resource_table);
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
    bool held;  // by a view; the others are of descriptors titles may still have
    u16 select; // shader resource views: the hardware's channel of each component, 3 bits each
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
    D3D12_DESCRIPTOR_HEAP_DESC d = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, TEXTURE_VIEW_BLOCK};
    ID3D12DescriptorHeap* heap; // lives as long as the process
    if (block == TEXTURE_VIEW_BLOCKS || FAILED(gpu_device()->CreateDescriptorHeap(&d, IID_PPV_ARGS(&heap))))
        return false;
    TextureViewSlot* slots = (TextureViewSlot*)calloc(TEXTURE_VIEW_BLOCK, sizeof(TextureViewSlot));
    if (!slots)
        FATAL("out of memory creating a view");
    u32 stride = gpu_device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    usize first = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    for (u32 i = 0; i < TEXTURE_VIEW_BLOCK; i++)
        slots[i].view.desktop.ptr = first + (usize)i * stride;
    g_texture_views[block] = slots;
    return true;
}

static void write_view(const TextureViewSlot* slot, f32 min_lod) {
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

// The slot of the same view as `slot` whose components are read from the channels `select`.
static const TextureViewSlot* select_channels(const TextureViewSlot* slot, u32 select) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d = slot->desc;
    const ConsoleResource* texture = slot->view.resource->d3d12;
    if (!d.ViewDimension)
        d = whole_texture_srv(texture->desc);
    ImageFormat f = format_image(d.Format ? d.Format : texture->desc.Format);
    u32 mapping[4];
    for (u32 i = 0; i < 4; i++) {
        u32 channel = select >> 3 * i & 7;
        mapping[i] = channel == IMAGE_SELECT_ONE ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1
                                                 : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
        for (u32 from = 0; channel >= IMAGE_SELECT_X && from < 4; from++)
            if (f.select[from] == channel)
                mapping[i] = from;
    }
    d.Shader4ComponentMapping =
        D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(mapping[0], mapping[1], mapping[2], mapping[3]);
    u32 index = take_texture_view(slot->view.resource, &d, nullptr, true);
    return index ? texture_view_slot(index - 1) : slot;
}

// 1D textures title code composed descriptors of, by the parts of those that say what they are.
struct MemoryTexture {
    u64 key[2];
    u64 descriptor[4]; // of a view of it
};
#define MEMORY_TEXTURES 1024
static SRWLOCK g_memory_texture_lock = SRWLOCK_INIT;
static MemoryTexture g_memory_textures[MEMORY_TEXTURES];

// The bits of image descriptors.
#define IMAGE_ADDRESS_MASK     0xFFFFFFFFFFull // in units of 256 bytes
#define IMAGE_DATA_FORMAT(h)   ((u32)((h)[0] >> 52) & 0x3F)
#define IMAGE_NUMBER_FORMAT(h) ((u32)((h)[0] >> 58) & 0xF)
#define IMAGE_WIDTH(h)         (((u32)(h)[1] & 0x3FFF) + 1)
#define IMAGE_TYPE_1D_BITS     (8ull << 60)

// shortcut: textures stay for good, so they read what a title puts in their memory, but freed memory keeps
// them. To do by the memory's lifetime once a title has many.
static bool memory_texture_view(const u64 h[4], D3d11TextureView* out) {
    u64 key[2] = {h[0], h[1]};
    if (!(h[0] & IMAGE_ADDRESS_MASK))
        return false;
    MemoryTexture* m = nullptr;
    AcquireSRWLockExclusive(&g_memory_texture_lock);
    u64 hash = (key[0] ^ key[1] >> 7) * 0x9E3779B97F4A7C15ull >> 32;
    for (u32 i = 0; i < MEMORY_TEXTURES && !m; i++) {
        MemoryTexture* at = &g_memory_textures[(hash + i) % MEMORY_TEXTURES];
        if (!at->key[0] || memcmp(at->key, key, sizeof(key)) == 0)
            m = at;
    }
    if (m && !m->key[0]) {
        D3d11Texture1dDesc d = {};
        d.desktop.Width = IMAGE_WIDTH(h);
        d.desktop.MipLevels = d.desktop.ArraySize = 1;
        d.desktop.Format = d3d11_hardware_format(IMAGE_DATA_FORMAT(h), IMAGE_NUMBER_FORMAT(h));
        d.desktop.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3d11Resource* texture;
        D3d11View* view;
        void* memory = (void*)((h[0] & IMAGE_ADDRESS_MASK) << 8);
        if (SUCCEEDED(d3d11_create_placement_texture_1d(g_d3d11_device, &d, TILE_MODE_LINEAR, 0, memory,
                                                        &texture)) &&
            SUCCEEDED(d3d11_create_shader_resource_view(g_d3d11_device, texture, nullptr, &view))) {
            memcpy(m->descriptor, view->descriptor, sizeof(m->descriptor));
            m->descriptor[1] = h[1] & 0xFFFull << 32;
        }
        memcpy(m->key, key, sizeof(key));
    }
    u64 descriptor[4] = {};
    if (m)
        memcpy(descriptor, m->descriptor, sizeof(descriptor));
    else
        LOG_W_ONCE("d3d11", "more than %u 1D textures in memory", MEMORY_TEXTURES);
    ReleaseSRWLockExclusive(&g_memory_texture_lock);
    return d3d11_texture_view(descriptor, out);
}

bool d3d11_texture_view(const u64 descriptor[4], D3d11TextureView* out) {
    u32 index = (u32)descriptor[3];
    if (descriptor[2] != D3D11_TEXTURE_DESCRIPTOR || index >= g_texture_view_count)
        return descriptor[1] >> 60 == IMAGE_TYPE_1D_BITS >> 60 && memory_texture_view(descriptor, out);
    const TextureViewSlot* slot = texture_view_slot(index);
    if (slot->generation != (u32)(descriptor[3] >> 32) || !slot->view.resource)
        return false;
    if (descriptor[0])
        LOG_W_ONCE("d3d11", "a title changes a texture view's format to 0x%x",
                   IMAGE_DATA_FORMAT(descriptor) | IMAGE_NUMBER_FORMAT(descriptor) << 8);
    u32 select = (u32)(descriptor[1] >> 32) & 0xFFF;
    if (select != slot->select && !slot->unordered)
        slot = select_channels(slot, select);
    *out = slot->view;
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
    d3d11_add_ref(self->resource);
    *out = self->resource;
}

static const ConsoleEntry k_view_impl[] = {
    CONSOLE_ENTRY(8, view_get_resource),
};

static D3d11View* new_view(const D3d11Class* klass, void* const* table, D3d11Resource* resource) {
    D3d11View* v = (D3d11View*)d3d11_alloc_child(sizeof(D3d11View), klass, table);
    d3d11_add_ref(resource);
    v->resource = resource;
    return v;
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
    D3D12_CPU_DESCRIPTOR_HANDLE target;
    HRESULT hr = take_target(&g_render_targets, &target);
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
        d.Format = desc->Format ? desc->Format : format;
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
        out[1] =
            (r->texture1d.desktop.Width - 1) | (select | TILE_MODE_LINEAR << 20) << 32 | IMAGE_TYPE_1D_BITS;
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
