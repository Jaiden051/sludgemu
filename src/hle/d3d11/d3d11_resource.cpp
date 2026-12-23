// Direct3D 11 buffers, textures and views. Placement resources are the title's own memory; buffers need
// nothing but their address, textures are console D3D12 ones.

#include "hle/d3d11/d3d11_objects.h"

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "gpu/console_layout.h"
#include "hle/d3d12/views.h"
#include "hle/xg/xg_xs.h"
#include "hle/xmem/xmem.h"

static void* const* g_resource_table;
static void* const* g_view_table;
static void* const* g_shader_resource_view_table;

// Number formats of buffer descriptors.
#define HARDWARE_FORMAT_UINT  4
#define HARDWARE_FORMAT_FLOAT 7

// --- resources ---------------------------------------------------------------------------------------

static void resource_destroy(void* object) {
    D3d11Resource* r = (D3d11Resource*)object;
    if (r->d3d12)
        d3d11_retire(r->d3d12);
    if (r->owned_attributes)
        xmem_free(r->memory, r->owned_attributes);
}

static const GUID* const k_buffer_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11Resource),
                                            &__uuidof(ID3D11Buffer)};
static const GUID* const k_texture_2d_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11Resource),
                                                &__uuidof(ID3D11Texture2D)};
static const GUID* const k_texture_3d_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11Resource),
                                                &__uuidof(ID3D11Texture3D)};
static const D3d11Class k_buffer_class = {"ID3D11Buffer", k_buffer_iids, ARRAY_COUNT(k_buffer_iids),
                                          resource_destroy};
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
    u32 memory_type = desc->desktop.CPUAccessFlags & D3D11_CPU_ACCESS_READ ? XMEM_TYPE_GRAPHICS_CACHEABLE
                                                                           : XMEM_TYPE_GRAPHICS_WRITECOMBINE;
    u64 attributes = xmem_d3d_attributes(XMEM_D3D_OBJECT_RESOURCE, memory_type, size, KiB(64), false);
    void* memory = xmem_alloc(size, attributes);
    if (!memory)
        return E_OUTOFMEMORY;
    if (data && data->pSysMem)
        memcpy(memory, data->pSysMem, size);
    HRESULT hr = d3d11_create_placement_buffer(self, desc, memory, out);
    (*out)->owned_attributes = attributes;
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
    o.SampleDesc = d->SampleDesc;
    o.Flags = (D3D12_RESOURCE_FLAGS)xg_resource_flags(d->BindFlags, d->MiscFlags);
    return o;
}

HRESULT WINAPI d3d11_create_texture_2d(D3d11Device* self, const D3d11Texture2dDesc* desc,
                                       const D3D11_SUBRESOURCE_DATA* data, D3d11Resource** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Texture2dDesc full = *desc;
    D3D12_RESOURCE_DESC1 d = desc_2d(&full.desktop);
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ConsoleResource* d3d12;
    HRESULT hr = console_create_committed_resource(self->d3d12, &heap, D3D12_HEAP_FLAG_NONE, &d,
                                                   D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                                   __uuidof(ID3D12Resource), (void**)&d3d12);
    if (FAILED(hr))
        return hr;
    u32 subresources = data ? full.desktop.MipLevels * full.desktop.ArraySize : 0;
    for (u32 i = 0; i < subresources && SUCCEEDED(hr); i++)
        hr = console_resource_write_to_subresource(d3d12, i, nullptr, data[i].pSysMem, data[i].SysMemPitch,
                                                   data[i].SysMemSlicePitch);
    if (FAILED(hr)) {
        console_release(d3d12);
        return hr;
    }
    D3d11Resource* r =
        new_resource(&k_texture_2d_class, D3D11_RESOURCE_DIMENSION_TEXTURE2D, (void*)d3d12->gpu_address);
    r->texture2d = full;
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

HRESULT WINAPI d3d11_create_placement_texture_3d(D3d11Device* self, const D3d11Texture3dDesc* desc,
                                                 u32 tile_mode, u32 pitch, void* memory,
                                                 D3d11Resource** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Texture3dDesc full = *desc;
    D3D11_TEXTURE3D_DESC& t = full.desktop;
    if (!t.MipLevels)
        t.MipLevels = full_mip_count(t.Width, t.Height, t.Depth);
    D3D12_RESOURCE_DESC1 d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    d.Width = t.Width;
    d.Height = t.Height;
    d.DepthOrArraySize = (u16)t.Depth;
    d.MipLevels = (u16)t.MipLevels;
    d.Format = t.Format;
    d.SampleDesc.Count = 1;
    d.Flags = (D3D12_RESOURCE_FLAGS)xg_resource_flags(t.BindFlags, t.MiscFlags);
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

static void view_destroy(void* object) {
    D3d11View* v = (D3d11View*)object;
    if (v->target.ptr)
        give_target(v->depth ? &g_depth_targets : &g_render_targets, v->target);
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
    D3D12_CPU_DESCRIPTOR_HANDLE target;
    HRESULT hr = take_target(&g_depth_targets, &target);
    if (FAILED(hr))
        return hr;
    device_create_depth_stencil_view(self->d3d12, resource->d3d12, desc ? &d : nullptr, target);
    D3d11View* v = new_view(&k_dsv_class, g_view_table, resource);
    v->target = target;
    v->depth = true;
    *out = v;
    return S_OK;
}

HRESULT WINAPI d3d11_create_shader_resource_view(D3d11Device*, D3d11Resource* resource, const void*,
                                                 D3d11View** out) {
    if (!resource || !out)
        return E_INVALIDARG;
    *out = new_view(&k_srv_class, g_shader_resource_view_table, resource);
    return S_OK;
}

HRESULT WINAPI d3d11_create_unordered_access_view(D3d11Device*, D3d11Resource* resource, const void*,
                                                  D3d11View** out) {
    if (!resource || !out)
        return E_INVALIDARG;
    *out = new_view(&k_uav_class, g_view_table, resource);
    return S_OK;
}

void WINAPI d3d11_compose_view(D3d11Device*, const D3d11ResourceDescriptor* descriptor,
                               const D3d11HardwareViewDesc* desc, u64 out[4]) {
    const D3d11Resource* r = descriptor->resource;
    if (desc->dimension != HARDWARE_VIEW_DIMENSION_BUFFER ||
        r->dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
        LOG_W_ONCE("d3d11", "composed views of dimension %u aren't supported", desc->dimension);
        return;
    }
    u64 address = desc->flags & HARDWARE_VIEW_SET_ADDRESS ? desc->address : (u64)r->memory + desc->address;
    u32 stride = r->buffer.desktop.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED
                     ? r->buffer.desktop.StructureByteStride
                     : 0;
    address += (u64)desc->buffer.first_element * (stride ? stride : 4);
    u32 number_format = desc->number_format & 0xFF;
    if (number_format > 0xF) // typeless: raw data is read as integers
        number_format = HARDWARE_FORMAT_UINT;
    out[0] = address | (u64)stride << 48;
    out[1] = desc->buffer.element_count |
             (u64)(desc->swizzle[0] | desc->swizzle[1] << 3 | desc->swizzle[2] << 6 | desc->swizzle[3] << 9 |
                   number_format << 12 | desc->data_format << 15)
                 << 32;
}

void d3d11_resource_init() {
    g_resource_table =
        d3d11_build_table("ID3D11Resource", k_d3d11_resource_entries, ARRAY_COUNT(k_d3d11_resource_entries),
                          k_resource_impl, ARRAY_COUNT(k_resource_impl));
    g_view_table = d3d11_build_table("ID3D11View", k_d3d11_view_entries, ARRAY_COUNT(k_d3d11_view_entries),
                                     k_view_impl, ARRAY_COUNT(k_view_impl));
    g_shader_resource_view_table = d3d11_build_table(
        "ID3D11ShaderResourceView", k_d3d11_shader_resource_view_entries,
        ARRAY_COUNT(k_d3d11_shader_resource_view_entries), k_view_impl, ARRAY_COUNT(k_view_impl));
}
