// d3d11_x.dll: the Direct3D 11 runtime of the first Xbox One system.

#include "hle/d3d11/d3d11_objects.h"

#include "common/log.h"
#include "hle/d3d12/device.h"
#include "hle/hle.h"
#include "hle/xmem/xmem.h"
#include "hle/xmem/xmem_defs.h"

D3d11Device* g_d3d11_device = nullptr;

struct D3d11CreateDeviceParams {
    u32 version;
    u32 flags;
    u64 offchip_tessellation_buffer;
    u64 tessellation_factors_buffer;
    u32 graphics_affinity;
    u32 ring_bytes[4];
};
static_assert(sizeof(D3d11CreateDeviceParams) == 0x30, "device parameters layout");

static const GUID k_iid_device_x = {
    0x177700f9, 0x876a, 0x4436, {0xb3, 0x68, 0x36, 0xa6, 0x04, 0xf8, 0x2c, 0xef}};
// The console's fast path: the same object.
static const GUID k_iid_performance_device_x = {
    0x88671610, 0x712e, 0x4f1e, {0x84, 0xab, 0x01, 0xb5, 0x94, 0x8b, 0xd3, 0x73}};
static const GUID* const k_device_iids[] = {&__uuidof(ID3D11Device), &__uuidof(ID3D11Device1),
                                            &__uuidof(ID3D11Device2), &k_iid_device_x,
                                            &k_iid_performance_device_x};
static const D3d11Class k_device_class = {"ID3D11Device", k_device_iids, ARRAY_COUNT(k_device_iids), nullptr};

// The device answers for its DXGI device too.
static HRESULT WINAPI device_query_interface(D3d11Device* self, REFIID iid, void** out) {
    if (iid == __uuidof(IDXGIDevice) || iid == __uuidof(IDXGIDevice1) || iid == __uuidof(IDXGIDevice2))
        return d3d11_query(g_d3d11_dxgi_device, iid, out);
    if (SUCCEEDED(d3d11_query_private(nullptr, iid, out)))
        return S_OK;
    return d3d11_query(self, iid, out);
}

// Hints tune the console driver's own work.
static HRESULT WINAPI device_set_driver_hint(D3d11Device*, UINT, UINT) {
    return S_OK;
}

static HRESULT WINAPI device_check_multisample_quality_levels(D3d11Device* self, DXGI_FORMAT format,
                                                              UINT samples, UINT* levels) {
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q = {format, samples};
    HRESULT hr =
        self->d3d12->desktop->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q));
    *levels = SUCCEEDED(hr) ? q.NumQualityLevels : 0;
    return hr;
}

static BOOL WINAPI device_is_fence_pending(D3d11Device*, UINT64 fence) {
    return !d3d11_submission_done(fence);
}

static void WINAPI device_get_immediate_context(D3d11Device*, D3d11Context** out) {
    d3d11_add_ref(g_d3d11_context);
    *out = g_d3d11_context;
}

// The GPU's clock and the processor's at one time.
static void WINAPI device_get_timestamps(D3d11Device*, u64* gpu, u64* cpu) {
    u64 counter;
    *gpu = 0;
    g_d3d11_context->queue->desktop->GetClockCalibration(gpu, &counter);
    *cpu = __rdtsc();
}

// The desktop resets a GPU that hangs by itself.
static void WINAPI device_set_hang_callbacks(D3d11Device*, void*, void*, void*) {}

static const ConsoleEntry k_device_impl[] = {
    CONSOLE_ENTRY(0, device_query_interface),
    CONSOLE_ENTRY(3, d3d11_create_buffer),
    CONSOLE_ENTRY(5, d3d11_create_texture_2d),
    CONSOLE_ENTRY(6, d3d11_create_texture_3d),
    CONSOLE_ENTRY(7, d3d11_create_shader_resource_view),
    CONSOLE_ENTRY(8, d3d11_create_unordered_access_view),
    CONSOLE_ENTRY(9, d3d11_create_render_target_view),
    CONSOLE_ENTRY(10, d3d11_create_depth_stencil_view),
    CONSOLE_ENTRY(11, d3d11_create_input_layout),
    CONSOLE_ENTRY(12, d3d11_create_shader), // vertex
    CONSOLE_ENTRY(13, d3d11_create_shader), // geometry
    CONSOLE_ENTRY(15, d3d11_create_shader), // pixel
    CONSOLE_ENTRY(16, d3d11_create_shader), // hull
    CONSOLE_ENTRY(17, d3d11_create_shader), // domain
    CONSOLE_ENTRY(18, d3d11_create_shader), // compute
    CONSOLE_ENTRY(20, d3d11_create_blend_state),
    CONSOLE_ENTRY(21, d3d11_create_depth_stencil_state),
    CONSOLE_ENTRY(22, d3d11_create_rasterizer_state),
    CONSOLE_ENTRY(23, d3d11_create_sampler_state),
    CONSOLE_ENTRY(24, d3d11_create_query),
    CONSOLE_ENTRY(25, d3d11_create_query), // predicates
    CONSOLE_ENTRY(27, d3d11_create_deferred_context),
    CONSOLE_ENTRY(30, device_check_multisample_quality_levels),
    CONSOLE_ENTRY(41, device_get_immediate_context),
    CONSOLE_ENTRY(44, device_get_immediate_context),
    CONSOLE_ENTRY(45, d3d11_create_deferred_context),
    CONSOLE_ENTRY(46, d3d11_create_blend_state1),
    CONSOLE_ENTRY(51, device_get_immediate_context),
    CONSOLE_ENTRY(52, d3d11_create_deferred_context),
    CONSOLE_ENTRY(55, device_get_immediate_context),
    CONSOLE_ENTRY(58, device_set_driver_hint),
    CONSOLE_ENTRY(59, d3d11_create_dma_context),
    CONSOLE_ENTRY(60, device_is_fence_pending),
    CONSOLE_ENTRY(62, d3d11_create_placement_buffer),
    CONSOLE_ENTRY(63, d3d11_create_placement_texture_1d),
    CONSOLE_ENTRY(64, d3d11_create_placement_texture_2d),
    CONSOLE_ENTRY(65, d3d11_create_placement_texture_3d),
    CONSOLE_ENTRY(66, device_get_timestamps),
    CONSOLE_ENTRY(67, d3d11_create_sampler_state_x),
    CONSOLE_ENTRY(68, d3d11_create_deferred_context),
    CONSOLE_ENTRY(69, d3d11_garbage_collect),
    CONSOLE_ENTRY(70, d3d11_create_depth_stencil_state_x),
    CONSOLE_ENTRY(71, d3d11_create_placement_renderable_texture_2d),
    CONSOLE_ENTRY(74, d3d11_compose_view), // shader resource
    CONSOLE_ENTRY(75, d3d11_compose_view), // unordered access
    CONSOLE_ENTRY(76, d3d11_compose_view), // constant buffer
    CONSOLE_ENTRY(82, device_set_hang_callbacks),
};

static HRESULT create_device(u32 version, u32 flags, D3d11Device** device, D3d11Context** context) {
    LOG_I("d3d11", "device for version 0x%x, flags 0x%x", version, flags);
    if (!g_d3d11_device) {
        d3d11_set_version(version);
        ConsoleDeviceParams p = {};
        p.version = version;
        ConsoleDevice* d3d12;
        HRESULT hr = console_create_device(nullptr, &p, __uuidof(ID3D12Device), (void**)&d3d12);
        if (FAILED(hr))
            return hr;
        void* const* table =
            d3d11_build_table("ID3D11Device", k_d3d11_device_entries, ARRAY_COUNT(k_d3d11_device_entries),
                              k_device_impl, ARRAY_COUNT(k_device_impl));
        g_d3d11_device = (D3d11Device*)d3d11_alloc(sizeof(D3d11Device), &k_device_class, table);
        g_d3d11_device->creation_flags = flags;
        g_d3d11_device->d3d12 = d3d12;
        d3d11_resource_init();
        d3d11_state_init();
        d3d11_dxgi_init();
        hr = d3d11_context_init(g_d3d11_device);
        if (FAILED(hr))
            return hr;
    }
    // Our own references keep both for the lifetime of the process.
    if (device) {
        d3d11_add_ref(g_d3d11_device);
        *device = g_d3d11_device;
    }
    if (context) {
        d3d11_add_ref(g_d3d11_context);
        *context = g_d3d11_context;
    }
    return S_OK;
}

static HRESULT WINAPI D3D11XCreateDeviceX(const D3d11CreateDeviceParams* params, D3d11Device** device,
                                          D3d11Context** context) {
    return params ? create_device(params->version, params->flags, device, context) : E_INVALIDARG;
}

static HRESULT WINAPI create_device_desktop(void*, D3D_DRIVER_TYPE, HMODULE, UINT flags,
                                            const D3D_FEATURE_LEVEL*, UINT, UINT version,
                                            D3d11Device** device, D3D_FEATURE_LEVEL* level,
                                            D3d11Context** context) {
    if (level)
        *level = D3D_FEATURE_LEVEL_11_0;
    return create_device(version, flags, device, context);
}

#define MAP_ESRAM_64K_PAGES 0x1
#define MAP_ESRAM_4M_PAGES  0x2
#define MAP_ESRAM_2M_PAGES  0x3

// shortcut: address space gets memory of its own instead of the ESRAM's pages, so two ranges mapping the same
// ones don't see each other's contents. To do once a title counts on that.
static HRESULT WINAPI D3DMapEsramMemory(UINT flags, void* address, UINT page_count, const UINT* pages) {
    u64 page_size = flags == MAP_ESRAM_64K_PAGES  ? KiB(64)
                    : flags == MAP_ESRAM_4M_PAGES ? MiB(4)
                    : flags == MAP_ESRAM_2M_PAGES ? MiB(2)
                                                  : 0;
    if (!page_size || !address)
        return E_INVALIDARG;
    if (!pages) // unmapping: the memory stays for the next mapping, whose contents are undefined
        return S_OK;
    return xmem_virtual_alloc(address, page_count * page_size, XMEM_TYPE_64K_PAGES | MEM_COMMIT,
                              XMEMF_CPU | XMEMF_GPU, PAGE_READWRITE | PAGE_GRAPHICS_READWRITE)
               ? S_OK
               : E_OUTOFMEMORY;
}

static const HleExport k_exports[] = {
    HLE_EXPORT_AS(create_device_desktop, "D3D11CreateDevice"),
    HLE_EXPORT(D3D11XCreateDeviceX),
    HLE_EXPORT(D3DMapEsramMemory),
    HLE_EXPORT(DXGIXPresentArray),
    HLE_EXPORT(DXGIXGetFrameStatistics),
    HLE_EXPORT(DXGIXSetVLineNotification),
};

extern const HleModule g_hle_module_d3d11_x = {"d3d11_x.dll", k_exports, ARRAY_COUNT(k_exports)};
