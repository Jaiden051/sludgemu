// DXGI on the first Xbox One system: the device's adapter and factory, swap chains, and presents, which are
// functions of d3d11_x.dll.

#include "hle/d3d11/d3d11_objects.h"

#include <string.h>

#include "common/log.h"
#include "gpu/presenter.h"

// The display a swap chain is placed on, in whose pixels presents give positions and scales: one of 4K for
// chains larger than 1080p.
static f32 display_width(const DXGI_SWAP_CHAIN_DESC1& d) {
    return d.Width > 1920 || d.Height > 1080 ? 3840.0f : 1920.0f;
}

static f32 display_height(const DXGI_SWAP_CHAIN_DESC1& d) {
    return display_width(d) * 9 / 16;
}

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

static HRESULT WINAPI output_get_gamma_control_capabilities(void*, DXGI_GAMMA_CONTROL_CAPABILITIES* out) {
    *out = {};
    out->MaxConvertedValue = 1.0f;
    out->NumGammaControlPoints = ARRAY_COUNT(out->ControlPointPositions);
    for (u32 i = 0; i < out->NumGammaControlPoints; i++)
        out->ControlPointPositions[i] = (f32)i / (f32)(out->NumGammaControlPoints - 1);
    return S_OK;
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
    presenter_set_single_buffer();
    LOG_I("d3d11", "swap chain: %ux%u, format %d", desc->Width, desc->Height, desc->Format);
    *out = s;
    return S_OK;
}

static HRESULT WINAPI swap_chain_get_buffer(D3d11SwapChain* self, UINT, REFIID iid, void** out) {
    return d3d11_query(self->buffer, iid, out);
}

static HRESULT WINAPI swap_chain_get_desc(D3d11SwapChain* self, DXGI_SWAP_CHAIN_DESC* out) {
    *out = {};
    out->BufferDesc.Width = self->desc.Width;
    out->BufferDesc.Height = self->desc.Height;
    out->BufferDesc.Format = self->desc.Format;
    out->SampleDesc = self->desc.SampleDesc;
    out->BufferUsage = self->desc.BufferUsage;
    out->BufferCount = self->desc.BufferCount;
    out->SwapEffect = self->desc.SwapEffect;
    out->Flags = self->desc.Flags;
    return S_OK;
}

static HRESULT WINAPI swap_chain_get_desc1(D3d11SwapChain* self, DXGI_SWAP_CHAIN_DESC1* out) {
    *out = self->desc;
    return S_OK;
}

static HRESULT WINAPI swap_chain_present(D3d11SwapChain* self, UINT interval, UINT) {
    D3d11PresentParameters p = {};
    p.source = {0, 0, (LONG)self->desc.Width, (LONG)self->desc.Height};
    p.scale_horizontal = display_width(self->desc) / (f32)self->desc.Width;
    p.scale_vertical = display_height(self->desc) / (f32)self->desc.Height;
    return DXGIXPresentArray(interval, 0, 0, 1, &self, &p);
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
static const ConsoleEntry k_output_impl[] = {
    CONSOLE_ENTRY(14, output_get_gamma_control_capabilities),
};
static const ConsoleEntry k_swap_chain_impl[] = {
    CONSOLE_ENTRY(9, swap_chain_present),
    CONSOLE_ENTRY(10, swap_chain_get_buffer),
    CONSOLE_ENTRY(13, swap_chain_get_desc),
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
                              ARRAY_COUNT(k_d3d11_dxgi_output_entries), k_output_impl,
                              ARRAY_COUNT(k_output_impl));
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
        f32 width = display_width(swap_chains[i]->desc), height = display_height(swap_chains[i]->desc);
        f32* d = destinations[shown];
        d[0] = (f32)p.destination.x / width;
        d[1] = (f32)p.destination.y / height;
        d[2] = d[0] + (f32)(p.source.right - p.source.left) * p.scale_horizontal / width;
        d[3] = d[1] + (f32)(p.source.bottom - p.source.top) * p.scale_vertical / height;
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
    u64 version_2[3];
};
static_assert(offsetof(D3d11FrameStatistics, version_2) == 0x60, "frame statistics layout");

// No statistics are kept: titles read zero times, as before their first present.
HRESULT WINAPI DXGIXGetFrameStatistics(UINT count, void* statistics) {
    bool longer = d3d11_version() >> 16 == 2;
    memset(statistics, 0,
           count * (longer ? sizeof(D3d11FrameStatistics) : offsetof(D3d11FrameStatistics, version_2)));
    return S_OK;
}

// --- vertical line notifications -----------------------------------------------------------------------

#define LINE_COUNTERS 2
#define DISPLAY_LINES 1125 // of 1080p, with those between frames

// The events to set each time the display gets to a line. shortcut: the lines are of a display of their own,
// not of the one presents are paced for, until a title counts on when they come after its presents.
struct LineCounter {
    HANDLE event; // null: off
    u64 due;      // in microseconds, as display_time has it
};
static LineCounter g_lines[LINE_COUNTERS];
static SRWLOCK g_line_lock = SRWLOCK_INIT;
static HANDLE g_line_change; // auto-reset

static u64 display_time() {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return (u64)now.QuadPart / frequency.QuadPart * 1000000 +
           (u64)now.QuadPart % frequency.QuadPart * 1000000 / frequency.QuadPart;
}

static DWORD WINAPI line_thread(void* timer) {
    HANDLE handles[] = {g_line_change, timer};
    for (;;) {
        u64 now = display_time(), next = ~0ull;
        AcquireSRWLockExclusive(&g_line_lock);
        for (LineCounter& c : g_lines) {
            if (!c.event)
                continue;
            if (now >= c.due) {
                SetEvent(c.event);
                c.due += ((now - c.due) / VBLANK_US + 1) * VBLANK_US;
            }
            next = c.due < next ? c.due : next;
        }
        ReleaseSRWLockExclusive(&g_line_lock);
        if (next != ~0ull) {
            LARGE_INTEGER wait;
            wait.QuadPart = -(s64)((next - now) * 10); // relative, 100 ns
            SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE);
        }
        WaitForMultipleObjects(next != ~0ull ? 2 : 1, handles, FALSE, INFINITE);
    }
}

HRESULT WINAPI DXGIXSetVLineNotification(UINT counter, UINT line, HANDLE event) {
    if (counter >= LINE_COUNTERS || line >= DISPLAY_LINES)
        return E_INVALIDARG;
    static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &s_once,
        [](PINIT_ONCE, void*, void**) -> BOOL {
            g_line_change = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                  TIMER_ALL_ACCESS);
            HANDLE thread = CreateThread(nullptr, 0, line_thread, timer, 0, nullptr);
            if (!g_line_change || !timer || !thread)
                FATAL("cannot create the display line thread (%lu)", GetLastError());
            SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
            SetThreadDescription(thread, L"sludgemu display lines");
            CloseHandle(thread);
            return TRUE;
        },
        nullptr, nullptr);
    u64 now = display_time();
    AcquireSRWLockExclusive(&g_line_lock);
    g_lines[counter] = {event, now - now % VBLANK_US + (u64)line * VBLANK_US / DISPLAY_LINES};
    if (g_lines[counter].due <= now)
        g_lines[counter].due += VBLANK_US;
    ReleaseSRWLockExclusive(&g_line_lock);
    SetEvent(g_line_change);
    return S_OK;
}
