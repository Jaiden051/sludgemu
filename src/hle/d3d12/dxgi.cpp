// Console DXGI objects behind the device: titles ask the device for its IDXGIDevice, and walk from there
// to the adapter, its factory and the display output they pass to SetFrameIntervalX. The console has one
// of each.

#include <dxgi1_2.h>

#include "gpu/presenter.h"
#include "hle/d3d12/d3d12_objects.h"
#include "hle/d3d12/d3d12_tables.h"
#include "platform/window.h"

struct ConsoleDxgiObject {
    ConsoleObjectHeader header;
    void* private_data;
};
static_assert(sizeof(ConsoleDxgiObject) == 24, "console DXGI object layout");

struct ConsoleDxgiDevice {
    ConsoleDxgiObject object;
    ConsoleDevice* device;
};

struct ConsoleModeDesc {
    DXGI_MODE_DESC mode;
    u32 flags; // variable refresh rate (bit 0)
};
static_assert(sizeof(ConsoleModeDesc) == 32, "console mode description layout");

static const GUID* const k_dxgi_device_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIDevice),
                                                 &__uuidof(IDXGIDevice1), &__uuidof(IDXGIDevice2)};
static const GUID* const k_dxgi_adapter_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIAdapter),
                                                  &__uuidof(IDXGIAdapter1), &__uuidof(IDXGIAdapter2)};
static const GUID* const k_dxgi_factory_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIFactory),
                                                  &__uuidof(IDXGIFactory1), &__uuidof(IDXGIFactory2)};
static const GUID* const k_dxgi_output_iids[] = {&__uuidof(IDXGIObject), &__uuidof(IDXGIOutput)};

static const ConsoleClass k_dxgi_device_class = {"IDXGIDevice", k_dxgi_device_iids,
                                                 ARRAY_COUNT(k_dxgi_device_iids), nullptr};
static const ConsoleClass k_dxgi_adapter_class = {"IDXGIAdapter", k_dxgi_adapter_iids,
                                                  ARRAY_COUNT(k_dxgi_adapter_iids), nullptr};
static const ConsoleClass k_dxgi_factory_class = {"IDXGIFactory", k_dxgi_factory_iids,
                                                  ARRAY_COUNT(k_dxgi_factory_iids), nullptr};
static const ConsoleClass k_dxgi_output_class = {"IDXGIOutput", k_dxgi_output_iids,
                                                 ARRAY_COUNT(k_dxgi_output_iids), nullptr};

// Created once with the device; our own references keep them alive for the lifetime of the process.
static ConsoleDxgiDevice* g_dxgi_device = nullptr;
static ConsoleDxgiObject* g_dxgi_adapter = nullptr;
static ConsoleDxgiObject* g_dxgi_factory = nullptr;
static ConsoleDxgiObject* g_dxgi_output = nullptr;

HRESULT console_device_query(ConsoleDevice* device, REFIID iid, void** out) {
    for (const GUID* dxgi_iid : k_dxgi_device_iids) {
        if (iid == *dxgi_iid)
            return console_query(g_dxgi_device, iid, out);
    }
    return console_query(device, iid, out);
}

// The DXGI device is another face of the D3D12 device: each answers for the other's interfaces.
static HRESULT WINAPI dxgi_device_query_interface(ConsoleDxgiDevice* self, REFIID iid, void** out) {
    return console_device_query(self->device, iid, out);
}

static HRESULT WINAPI dxgi_device_get_adapter(ConsoleDxgiDevice*, void** out) {
    return console_query(g_dxgi_adapter, __uuidof(IDXGIAdapter), out);
}

static HRESULT WINAPI dxgi_device_get_parent(ConsoleDxgiDevice*, REFIID iid, void** out) {
    return console_query(g_dxgi_adapter, iid, out);
}

static HRESULT WINAPI dxgi_adapter_get_parent(ConsoleDxgiObject*, REFIID iid, void** out) {
    return console_query(g_dxgi_factory, iid, out);
}

// As the console's driver: a name and memory sizes, with no vendor or device ids.
static HRESULT WINAPI dxgi_adapter_get_desc(ConsoleDxgiObject*, DXGI_ADAPTER_DESC* desc) {
    *desc = {};
    wcscpy_s(desc->Description, L"Xbox One");
    desc->DedicatedVideoMemory = GiB(5);
    desc->DedicatedSystemMemory = GiB(5);
    return S_OK;
}

// Serves EnumAdapters and EnumAdapters1: the one adapter answers for both.
static HRESULT WINAPI dxgi_factory_enum_adapters(ConsoleDxgiObject*, UINT index, void** out) {
    if (index > 0) {
        *out = nullptr;
        return DXGI_ERROR_NOT_FOUND;
    }
    return console_query(g_dxgi_adapter, __uuidof(IDXGIAdapter), out);
}

static HRESULT WINAPI dxgi_adapter_enum_outputs(ConsoleDxgiObject*, UINT index, void** out) {
    if (index > 0) {
        *out = nullptr;
        return DXGI_ERROR_NOT_FOUND;
    }
    return console_query(g_dxgi_output, __uuidof(IDXGIOutput), out);
}

// Titles look for 120 and 40 Hz here before they set such a frame interval; both take a 120 Hz display.
// The presenter scales to the window, so the display is a 4K one whatever the monitor's resolution.
// Variable refresh is offered while the display does it.
static HRESULT WINAPI dxgi_output_get_display_mode_list_x(ConsoleDxgiObject*, DXGI_FORMAT format, UINT,
                                                          UINT* count, ConsoleModeDesc* modes) {
    static const u32 k_rates[] = {60, 120, 40};
    if (!count)
        return E_INVALIDARG;
    // 119.88 Hz modes report 119.
    u32 available = window_refresh_rate() >= 119 ? ARRAY_COUNT(k_rates) : 1;
    // As DXGI: a list too short for every mode gets what fits, and says there is more.
    HRESULT result = S_OK;
    if (modes && available > *count) {
        available = *count;
        result = DXGI_ERROR_MORE_DATA;
    }
    for (u32 i = 0; modes && i < available; i++) {
        modes[i] = {};
        modes[i].mode.Width = 3840;
        modes[i].mode.Height = 2160;
        modes[i].mode.RefreshRate = {k_rates[i], 1};
        modes[i].mode.Format = format;
        modes[i].mode.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
        modes[i].flags = presenter_display_vrr() ? 1 : 0;
    }
    *count = available;
    return result;
}

static HRESULT WINAPI dxgi_output_get_display_mode_list(ConsoleDxgiObject*, DXGI_FORMAT format, UINT,
                                                        UINT* count, DXGI_MODE_DESC* modes) {
    if (!count)
        return E_INVALIDARG;
    if (modes && !*count)
        return DXGI_ERROR_MORE_DATA;
    if (modes)
        *modes = {3840,   2160,
                  {60, 1}, format,
                  DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE, DXGI_MODE_SCALING_UNSPECIFIED};
    *count = 1;
    return S_OK;
}

static const ConsoleEntry k_dxgi_device_impl[] = {
    CONSOLE_ENTRY(0, dxgi_device_query_interface),
    CONSOLE_ENTRY(6, dxgi_device_get_parent),
    CONSOLE_ENTRY(7, dxgi_device_get_adapter),
};

static const ConsoleEntry k_dxgi_adapter_impl[] = {
    CONSOLE_ENTRY(6, dxgi_adapter_get_parent),
    CONSOLE_ENTRY(7, dxgi_adapter_enum_outputs),
    CONSOLE_ENTRY(8, dxgi_adapter_get_desc),
};

static const ConsoleEntry k_dxgi_factory_impl[] = {
    CONSOLE_ENTRY(7, dxgi_factory_enum_adapters),
    CONSOLE_ENTRY(12, dxgi_factory_enum_adapters),
};

static const ConsoleEntry k_dxgi_output_impl[] = {
    CONSOLE_ENTRY(8, dxgi_output_get_display_mode_list),
    CONSOLE_ENTRY(21, dxgi_output_get_display_mode_list_x),
};

void console_dxgi_init(ConsoleDevice* device) {
    void* const* table =
        console_build_table("IDXGIDevice", k_dxgi_device_entries, ARRAY_COUNT(k_dxgi_device_entries),
                            k_dxgi_device_impl, ARRAY_COUNT(k_dxgi_device_impl));
    g_dxgi_device =
        (ConsoleDxgiDevice*)console_alloc(sizeof(ConsoleDxgiDevice), &k_dxgi_device_class, table, nullptr);
    g_dxgi_device->device = device;
    table = console_build_table("IDXGIAdapter", k_dxgi_adapter_entries, ARRAY_COUNT(k_dxgi_adapter_entries),
                                k_dxgi_adapter_impl, ARRAY_COUNT(k_dxgi_adapter_impl));
    g_dxgi_adapter =
        (ConsoleDxgiObject*)console_alloc(sizeof(ConsoleDxgiObject), &k_dxgi_adapter_class, table, nullptr);
    table = console_build_table("IDXGIFactory", k_dxgi_factory_entries, ARRAY_COUNT(k_dxgi_factory_entries),
                                k_dxgi_factory_impl, ARRAY_COUNT(k_dxgi_factory_impl));
    g_dxgi_factory =
        (ConsoleDxgiObject*)console_alloc(sizeof(ConsoleDxgiObject), &k_dxgi_factory_class, table, nullptr);
    table = console_build_table("IDXGIOutput", k_dxgi_output_entries, ARRAY_COUNT(k_dxgi_output_entries),
                                k_dxgi_output_impl, ARRAY_COUNT(k_dxgi_output_impl));
    g_dxgi_output =
        (ConsoleDxgiObject*)console_alloc(sizeof(ConsoleDxgiObject), &k_dxgi_output_class, table, nullptr);
}
