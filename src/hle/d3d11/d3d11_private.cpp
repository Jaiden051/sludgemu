// The interfaces the console's Direct3D 11 keeps to its own software, which runs earlier consoles' titles
// with them: small objects beside the device and its contexts, which they answer for. Only the methods that
// software calls are known here.

#include "hle/d3d11/d3d11_objects.h"

#include "common/log.h"
#include "core/console_profile.h"

static const GUID k_iid_private_device = {
    0xb06224b6, 0x940a, 0x4a12, {0x99, 0x3b, 0xa5, 0xf1, 0xc7, 0x5e, 0x99, 0x68}};
static const GUID k_iid_private_state = {
    0x77dd9fb0, 0xbdcc, 0x4885, {0xa4, 0xda, 0xe6, 0x99, 0xac, 0xeb, 0x69, 0xdf}};
static const GUID k_iid_private_compression = {
    0xc9225b7a, 0x4d50, 0x4ee0, {0x8e, 0x02, 0x28, 0x4d, 0x18, 0xf8, 0x39, 0x5d}};

struct PrivateObject {
    D3d11Object object;
    D3d11Context* context; // null: the device's
};

// D3D11X_HARDWARE_VERSION
#define HARDWARE_VERSION_ONE   0
#define HARDWARE_VERSION_ONE_X 2

static UINT WINAPI device_get_hardware_version(PrivateObject*) {
    return console_profile().model == CONSOLE_ONE_X ? HARDWARE_VERSION_ONE_X : HARDWARE_VERSION_ONE;
}

// `swap`: how the hardware reorders the bytes of indices of the other byte order as it fetches them.
static void WINAPI state_set_index_buffer(PrivateObject* self, UINT format, UINT swap, D3d11Resource*,
                                          u64 address) {
    d3d11_set_index_buffer(self->context, format, swap, address);
}

static void WINAPI state_set_register(PrivateObject* self, UINT number, UINT value) {
    d3d11_set_register(self->context, number, value);
}

static void WINAPI state_set_rasterizer(PrivateObject* self, D3d11State* state, INT depth_bias, FLOAT slope,
                                        BOOL window_offset) {
    d3d11_use_window_offset(self->context, window_offset);
    d3d11_set_rasterizer(self->context, d3d11_rasterizer_with_bias(state, depth_bias, slope));
}

// Whether the texture's metadata says it is compressed and where that is, for others in the same memory to be
// told: the desktop keeps both to itself.
static HRESULT WINAPI compression_get(PrivateObject*, D3d11Resource*, UINT* color, UINT* fragments,
                                      UINT* depth, UINT* stencil, u64* color_at, u64* depth_at,
                                      u64* stencil_at, u64* depth_metadata_at) {
    UINT* states[] = {color, fragments, depth, stencil};
    u64* places[] = {color_at, depth_at, stencil_at, depth_metadata_at};
    for (UINT* out : states)
        if (out)
            *out = 0;
    for (u64* out : places)
        if (out)
            *out = 0;
    return S_OK;
}

static HRESULT WINAPI compression_set(PrivateObject*, D3d11Resource*, UINT, UINT, UINT, UINT, u64, u64, u64,
                                      u64) {
    return S_OK;
}

static const char* const k_device_entries[] = {
    "QueryInterface", "AddRef", "Release", "Unknown3", "Unknown4", "Unknown5", "GetHardwareVersion",
};
static const char* const k_state_entries[] = {
    "QueryInterface",      "AddRef",     "Release", "SetIndexBuffer", "SetIndexBufferAddress",
    "SetHardwareRegister", "RSSetState",
};
static const char* const k_compression_entries[] = {
    "QueryInterface",
    "AddRef",
    "Release",
    "Unknown3",
    "Unknown4",
    "Unknown5",
    "GetResourceLayout",
    "Unknown7",
    "Unknown8",
    "GetCompressionState",
    "SetCompressionState",
};

static const ConsoleEntry k_device_impl[] = {
    CONSOLE_ENTRY(6, device_get_hardware_version),
};
static const ConsoleEntry k_state_impl[] = {
    CONSOLE_ENTRY(4, state_set_index_buffer),
    CONSOLE_ENTRY(5, state_set_register),
    CONSOLE_ENTRY(6, state_set_rasterizer),
};
static const ConsoleEntry k_compression_impl[] = {
    CONSOLE_ENTRY(9, compression_get),
    CONSOLE_ENTRY(10, compression_set),
};

static void private_destroy(void* object) {
    d3d11_release(((PrivateObject*)object)->context);
}

static const D3d11Class k_private_class = {"private interface", nullptr, 0, private_destroy};

static HRESULT private_object(void* const* table, D3d11Context* context, void** out) {
    PrivateObject* p = (PrivateObject*)d3d11_alloc(sizeof(PrivateObject), &k_private_class, table);
    if (context)
        d3d11_add_ref(context);
    p->context = context;
    *out = p;
    return S_OK;
}

#define PRIVATE_TABLE(name, entries, impl)                                                                   \
    d3d11_build_table(name, entries, ARRAY_COUNT(entries), impl, ARRAY_COUNT(impl))

HRESULT d3d11_query_private(D3d11Context* context, REFIID iid, void** out) {
    if (!context && iid == k_iid_private_device) {
        static void* const* s_table = PRIVATE_TABLE("private device", k_device_entries, k_device_impl);
        return private_object(s_table, nullptr, out);
    }
    if (context && iid == k_iid_private_state) {
        static void* const* s_table = PRIVATE_TABLE("private state", k_state_entries, k_state_impl);
        return private_object(s_table, context, out);
    }
    if (context && iid == k_iid_private_compression) {
        static void* const* s_table =
            PRIVATE_TABLE("private compression", k_compression_entries, k_compression_impl);
        return private_object(s_table, context, out);
    }
    return E_NOINTERFACE;
}
