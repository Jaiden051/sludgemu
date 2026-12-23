// DXGI on the first Xbox One system: the device's adapter and factory, swap chains, and presents, which are
// functions of d3d11_x.dll.

#include "hle/d3d11/d3d11_objects.h"

#include <string.h>

#include "common/log.h"

struct D3d11DxgiObject {
    D3d11Object object;
    void* private_data;
    void* parent; // devices and factories: title code doesn't read it
};

struct D3d11SwapChain {
    D3d11Object object;
    void* private_data;

    DXGI_SWAP_CHAIN_DESC1 desc;
    // One buffer stands for all: presents copy it in queue order, before the GPU runs anything later.
    D3d11Resource* buffer;
};
static_assert(offsetof(D3d11SwapChain, desc) == 0x18, "swap chain layout");

void* g_d3d11_dxgi_device = nullptr;
static void* g_adapter;
static void* g_factory;
static void* g_output;
static void* const* g_swap_chain_table;

static void swap_chain_destroy(void* object) {
    d3d11_release(((D3d11SwapChain*)object)->buffer);
}

static const GUID* const k_device_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIDevice),
                                            &__uuidof(IDXGIDevice1), &__uuidof(IDXGIDevice2)};
static const GUID* const k_adapter_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIAdapter),
                                             &__uuidof(IDXGIAdapter1), &__uuidof(IDXGIAdapter2)};
static const GUID* const k_factory_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIFactory),
                                             &__uuidof(IDXGIFactory1), &__uuidof(IDXGIFactory2)};
static const GUID* const k_swap_chain_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIDeviceSubObject),
                                                &__uuidof(IDXGISwapChain), &__uuidof(IDXGISwapChain1)};
static const GUID* const k_output_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIOutput),
                                            &__uuidof(IDXGIOutput1)};
static const D3d11Class k_device_class = {"IDXGIDevice", k_device_iids, ARRAY_COUNT(k_device_iids), nullptr};
static const D3d11Class k_adapter_class = {"IDXGIAdapter", k_adapter_iids, ARRAY_COUNT(k_adapter_iids),
                                           nullptr};
static const D3d11Class k_factory_class = {"IDXGIFactory", k_factory_iids, ARRAY_COUNT(k_factory_iids),
                                           nullptr};
static const D3d11Class k_output_class = {"IDXGIOutput", k_output_iids, ARRAY_COUNT(k_output_iids), nullptr};
static const D3d11Class k_swap_chain_class = {"IDXGISwapChain", k_swap_chain_iids,
                                              ARRAY_COUNT(k_swap_chain_iids), swap_chain_destroy};

static HRESULT WINAPI device_get_parent(void*, REFIID iid, void** out) {
    return d3d11_query(g_adapter, iid, out);
}

static HRESULT WINAPI device_get_adapter(void*, void** out) {
    return d3d11_query(g_adapter, __uuidof(IDXGIAdapter), out);
}

static HRESULT WINAPI adapter_get_parent(void*, REFIID iid, void** out) {
    return d3d11_query(g_factory, iid, out);
}

static HRESULT WINAPI adapter_enum_outputs(void*, UINT index, void** out) {
    *out = nullptr;
    return index ? DXGI_ERROR_NOT_FOUND : d3d11_query(g_output, __uuidof(IDXGIOutput), out);
}

static HRESULT WINAPI factory_create_swap_chain_for_core_window(void*, void*, void*,
                                                                const DXGI_SWAP_CHAIN_DESC1* desc, void*,
                                                                D3d11SwapChain** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Texture2dDesc d = {};
    d.desktop.Width = desc->Width;
    d.desktop.Height = desc->Height;
    d.desktop.MipLevels = 1;
    d.desktop.ArraySize = 1;
    d.desktop.Format = desc->Format;
    d.desktop.SampleDesc.Count = 1;
    d.desktop.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3d11Resource* buffer;
    HRESULT hr = d3d11_create_texture_2d(g_d3d11_device, &d, nullptr, &buffer);
    if (FAILED(hr))
        return hr;
    D3d11SwapChain* s =
        (D3d11SwapChain*)d3d11_alloc(sizeof(D3d11SwapChain), &k_swap_chain_class, g_swap_chain_table);
    s->desc = *desc;
    s->buffer = buffer;
    LOG_I("d3d11", "swap chain: %ux%u, format %d", desc->Width, desc->Height, desc->Format);
    *out = s;
    return S_OK;
}

static HRESULT WINAPI swap_chain_get_buffer(D3d11SwapChain* self, UINT, REFIID iid, void** out) {
    return d3d11_query(self->buffer, iid, out);
}

static HRESULT WINAPI swap_chain_get_desc1(D3d11SwapChain* self, DXGI_SWAP_CHAIN_DESC1* out) {
    *out = self->desc;
    return S_OK;
}

static const ConsoleEntry k_device_impl[] = {
    CONSOLE_ENTRY(7, device_get_parent),
    CONSOLE_ENTRY(8, device_get_adapter),
};
static const ConsoleEntry k_adapter_impl[] = {
    CONSOLE_ENTRY(7, adapter_get_parent),
    CONSOLE_ENTRY(8, adapter_enum_outputs),
};
static const ConsoleEntry k_factory_impl[] = {
    CONSOLE_ENTRY(17, factory_create_swap_chain_for_core_window),
};
static const ConsoleEntry k_swap_chain_impl[] = {
    CONSOLE_ENTRY(10, swap_chain_get_buffer),
    CONSOLE_ENTRY(19, swap_chain_get_desc1),
};

void d3d11_dxgi_init() {
    void* const* table = d3d11_build_table("IDXGIDevice", k_d3d11_dxgi_device_entries,
                                           ARRAY_COUNT(k_d3d11_dxgi_device_entries), k_device_impl,
                                           ARRAY_COUNT(k_device_impl));
    g_d3d11_dxgi_device = d3d11_alloc(sizeof(D3d11DxgiObject), &k_device_class, table);
    table = d3d11_build_table("IDXGIAdapter", k_d3d11_dxgi_adapter_entries,
                              ARRAY_COUNT(k_d3d11_dxgi_adapter_entries), k_adapter_impl,
                              ARRAY_COUNT(k_adapter_impl));
    g_adapter = d3d11_alloc(sizeof(D3d11DxgiObject), &k_adapter_class, table);
    table = d3d11_build_table("IDXGIOutput", k_d3d11_dxgi_output_entries,
                              ARRAY_COUNT(k_d3d11_dxgi_output_entries), nullptr, 0);
    g_output = d3d11_alloc(sizeof(D3d11DxgiObject), &k_output_class, table);
    table = d3d11_build_table("IDXGIFactory", k_d3d11_dxgi_factory_entries,
                              ARRAY_COUNT(k_d3d11_dxgi_factory_entries), k_factory_impl,
                              ARRAY_COUNT(k_factory_impl));
    g_factory = d3d11_alloc(sizeof(D3d11DxgiObject), &k_factory_class, table);
    g_swap_chain_table = d3d11_build_table("IDXGISwapChain", k_d3d11_swap_chain_entries,
                                           ARRAY_COUNT(k_d3d11_swap_chain_entries), k_swap_chain_impl,
                                           ARRAY_COUNT(k_swap_chain_impl));
}

// --- presents ----------------------------------------------------------------------------------------

#define VBLANK_US          16667
#define FRAMES_IN_FLIGHT   2 // one on its way to the display while the next is made
#define DISPLAY_WIDTH      1920.0f
#define DISPLAY_HEIGHT     1080.0f
#define PRESENT_MAX_CHAINS 2 // planes the presenter takes

// The frame being made, and the vblanks each frame is shown for.
static FrameToken g_frame;
static u32 g_interval;

// Presents return when the next frame may start: titles have no other wait for the display. An interval of 0,
// which doesn't wait for vblanks, is paced like 1.
HRESULT WINAPI DXGIXPresentArray(UINT interval, UINT, UINT, UINT count, D3d11SwapChain* const* swap_chains,
                                 const D3d11PresentParameters* parameters) {
    if (!count || count > PRESENT_MAX_CHAINS || !swap_chains || !parameters)
        return E_INVALIDARG;
    if (!interval)
        interval = 1;
    if (interval != g_interval) {
        g_interval = interval;
        frame_set_interval(interval * VBLANK_US, FRAMES_IN_FLIGHT, 0);
        frame_schedule_event(FRAME_EVENT_ORIGIN, 0, nullptr, 0);
    }
    if (!g_frame)
        frame_wait_event(FRAME_EVENT_ORIGIN, INFINITE, nullptr, 0, &g_frame);

    D3d11Context* context = g_d3d11_context;
    ConsolePresentPlane planes[PRESENT_MAX_CHAINS] = {};
    D3D12_RECT sources[PRESENT_MAX_CHAINS];
    f32 destinations[PRESENT_MAX_CHAINS][4];
    u32 shown = 0;
    for (UINT i = 0; i < count; i++) {
        const D3d11PresentParameters& p = parameters[i];
        if (p.disable || !swap_chains[i])
            continue;
        d3d11_use(context, swap_chains[i]->buffer, D3D12_RESOURCE_STATE_PRESENT);
        sources[shown] = p.source;
        f32* d = destinations[shown];
        d[0] = (f32)p.destination.x / DISPLAY_WIDTH;
        d[1] = (f32)p.destination.y / DISPLAY_HEIGHT;
        d[2] = d[0] + (f32)(p.source.right - p.source.left) * p.scale_horizontal / DISPLAY_WIDTH;
        d[3] = d[1] + (f32)(p.source.bottom - p.source.top) * p.scale_vertical / DISPLAY_HEIGHT;
        ConsolePresentPlane& plane = planes[shown];
        plane.token = g_frame;
        plane.resource_count = 1;
        plane.resources = &swap_chains[i]->buffer->d3d12;
        plane.source_rects = &sources[shown];
        plane.dest_rects = &destinations[shown];
        plane.color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        shown++;
    }
    d3d11_submit(context);
    HRESULT hr = queue_present_x(context->queue, shown, planes, nullptr);
    if (!shown)
        frame_on_present(g_frame, 0); // its turn passes all the same
    frame_wait_event(FRAME_EVENT_ORIGIN, INFINITE, nullptr, 0, &g_frame);
    return hr;
}

struct D3d11FrameStatistics {
    u64 values[12]; // times of a present from its call to its flip, then its cookies
};
static_assert(sizeof(D3d11FrameStatistics) == 0x60, "frame statistics layout");

// No statistics are kept: titles read zero times, as before their first present.
HRESULT WINAPI DXGIXGetFrameStatistics(UINT count, void* statistics) {
    memset(statistics, 0, count * sizeof(D3d11FrameStatistics));
    return S_OK;
}
