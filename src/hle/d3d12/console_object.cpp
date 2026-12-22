#include "hle/d3d12/console_object.h"

#include <stdio.h>
#include <stdlib.h>

#include "common/log.h"
#include "gpu/gpu.h"
#include "hle/d3d12/d3d12_tables.h"
#include "loader/stubs.h"

static void* g_device = nullptr;

void console_set_device(void* device) {
    g_device = device;
}

// --- private data --------------------------------------------------------------------------------
//
// Kept here rather than on the desktop object: buffers and other objects without one take private data
// too.

struct ConsolePrivateData {
    ConsolePrivateData* next;
    GUID guid;
    IUnknown* object; // SetPrivateDataInterface: an owned reference, also what the bytes hold
    u32 size;
    u8 bytes[];
};

static SRWLOCK g_private_data_lock = SRWLOCK_INIT;

static ConsolePrivateData** find_private_data(void* self, REFGUID guid) {
    ConsolePrivateData** at = &console_private(self)->private_data;
    while (*at && (*at)->guid != guid)
        at = &(*at)->next;
    return at;
}

static void free_private_data(ConsolePrivateData* item) {
    if (item && item->object)
        item->object->Release();
    free(item);
}

// Replaces the item stored under `guid`; no data removes it.
static HRESULT store_private_data(void* self, REFGUID guid, UINT size, const void* data, IUnknown* object) {
    ConsolePrivateData* item = nullptr;
    if (data) {
        item = (ConsolePrivateData*)malloc(sizeof(ConsolePrivateData) + size);
        if (!item)
            return E_OUTOFMEMORY;
        item->next = nullptr;
        item->guid = guid;
        item->object = object;
        item->size = size;
        memcpy(item->bytes, data, size);
        if (object)
            object->AddRef();
    }
    AcquireSRWLockExclusive(&g_private_data_lock);
    ConsolePrivateData** at = find_private_data(self, guid);
    ConsolePrivateData* old = *at;
    if (old)
        *at = old->next;
    if (item) {
        item->next = *at;
        *at = item;
    }
    ReleaseSRWLockExclusive(&g_private_data_lock);
    free_private_data(old); // outside the lock: releasing an interface can come back here
    return S_OK;
}

// --- common entries: IUnknown, ID3D12Object, ID3D12DeviceChild ---------------------------------

static HRESULT WINAPI object_query_interface(void* self, REFIID iid, void** out) {
    const ConsoleClass* klass = console_private(self)->klass;
    bool known = iid == __uuidof(IUnknown);
    for (u32 i = 0; !known && i < klass->iid_count; i++)
        known = iid == *klass->iids[i];
    if (!known) {
        *out = nullptr;
        LOG_W("d3d12", "%s::QueryInterface: unknown interface {%08lx-...}", klass->name, iid.Data1);
        return E_NOINTERFACE;
    }
    InterlockedIncrement((volatile long*)&((ConsoleObjectHeader*)self)->ref_count);
    *out = self;
    return S_OK;
}

static ULONG WINAPI object_add_ref(void* self) {
    return (ULONG)InterlockedIncrement((volatile long*)&((ConsoleObjectHeader*)self)->ref_count);
}

static ULONG WINAPI object_release(void* self) {
    long refs = InterlockedDecrement((volatile long*)&((ConsoleObjectHeader*)self)->ref_count);
    if (refs == 0) {
        ConsolePrivate* priv = console_private(self);
        if (priv->klass->destroy)
            priv->klass->destroy(self);
        gpu_retire(priv->desktop); // the GPU may still be running work that uses it
        while (ConsolePrivateData* item = priv->private_data) {
            priv->private_data = item->next;
            free_private_data(item);
        }
        free(priv);
    }
    return (ULONG)refs;
}

static HRESULT WINAPI object_get_private_data(void* self, REFGUID guid, UINT* size, void* data) {
    if (!size)
        return E_INVALIDARG;
    AcquireSRWLockShared(&g_private_data_lock);
    const ConsolePrivateData* item = *find_private_data(self, guid);
    HRESULT hr = S_OK;
    if (!item)
        hr = DXGI_ERROR_NOT_FOUND;
    else if (data && *size < item->size)
        hr = DXGI_ERROR_MORE_DATA;
    else if (data) {
        memcpy(data, item->bytes, item->size);
        if (item->object)
            item->object->AddRef();
    }
    *size = item ? item->size : 0;
    ReleaseSRWLockShared(&g_private_data_lock);
    return hr;
}

static HRESULT WINAPI object_set_private_data(void* self, REFGUID guid, UINT size, const void* data) {
    return store_private_data(self, guid, size, data, nullptr);
}

// The interface may be a console object: its IUnknown entries line up with a COM vtable on x64.
static HRESULT WINAPI object_set_private_data_interface(void* self, REFGUID guid, const IUnknown* data) {
    return store_private_data(self, guid, sizeof(data), data ? &data : nullptr, (IUnknown*)data);
}

static HRESULT WINAPI object_set_name(void* self, LPCWSTR name) {
    ID3D12Object* desktop = console_private(self)->desktop;
    return desktop ? desktop->SetName(name) : S_OK;
}

static HRESULT WINAPI object_get_device(void* self, REFIID iid, void** out) {
    if (!g_device) {
        *out = nullptr;
        return E_FAIL;
    }
    return object_query_interface(g_device, iid, out);
}

static const ConsoleEntry k_common_entries[] = {
    CONSOLE_ENTRY(0, object_query_interface),  CONSOLE_ENTRY(1, object_add_ref),
    CONSOLE_ENTRY(2, object_release),          CONSOLE_ENTRY(3, object_get_private_data),
    CONSOLE_ENTRY(4, object_set_private_data), CONSOLE_ENTRY(5, object_set_private_data_interface),
    CONSOLE_ENTRY(6, object_set_name),         CONSOLE_ENTRY(7, object_get_device),
};

// --- tables and allocation -----------------------------------------------------------------------

static bool g_xbox_one, g_markerless;

void console_set_table_revision(bool xbox_one, bool markerless) {
    g_xbox_one = xbox_one;
    g_markerless = markerless;
}

static bool is_common_entry(const char* const* entry_names, u32 index) {
    static const char* const k_names[] = {"QueryInterface", "AddRef",         "Release",
                                          "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface",
                                          "SetName",        "GetDevice"};
    return index < ARRAY_COUNT(k_names) && strcmp(entry_names[index], k_names[index]) == 0;
}

void* const* console_build_table(const char* interface_name, const char* const* entry_names, u32 count,
                                 const ConsoleEntry* impl, u32 impl_count) {
    void* current[CONSOLE_TABLE_MAX_ENTRIES] = {};
    ConsoleTableSlot slots[CONSOLE_TABLE_MAX_ENTRIES];
    SLUDGE_ASSERT(count <= ARRAY_COUNT(current));
    u32 slot_count = console_table_layout(entry_names, count, g_xbox_one, g_markerless, slots);
    void** table = (void**)calloc(slot_count, sizeof(void*));
    if (!table)
        FATAL("out of memory building the %s function table", interface_name);
    for (u32 i = 0; i < ARRAY_COUNT(k_common_entries); i++) {
        if (k_common_entries[i].index < count && is_common_entry(entry_names, k_common_entries[i].index))
            current[k_common_entries[i].index] = k_common_entries[i].fn;
    }
    for (u32 i = 0; i < impl_count; i++) {
        if (impl[i].index >= count)
            FATAL("%s: entry %u out of range (%u entries)", interface_name, impl[i].index, count);
        current[impl[i].index] = impl[i].fn;
    }
    for (u32 i = 0; i < slot_count; i++) {
        table[i] = slots[i].source >= 0 ? current[slots[i].source] : nullptr;
        if (table[i])
            continue;
        char name[128];
        snprintf(name, sizeof(name), "%s::%s", interface_name, slots[i].name);
        table[i] = stub_create_ex("d3d12_xs.dll", name, 0, (u64)(u32)E_NOTIMPL);
    }
    return table;
}

void* console_alloc(usize size, const ConsoleClass* klass, void* const* table, ID3D12Object* desktop) {
    ConsolePrivate* priv = (ConsolePrivate*)calloc(1, sizeof(ConsolePrivate) + size);
    if (!priv)
        FATAL("out of memory allocating a %s", klass->name);
    priv->klass = klass;
    priv->desktop = desktop;
    ConsoleObjectHeader* object = (ConsoleObjectHeader*)(priv + 1);
    object->function_table = table;
    object->ref_count = 1;
    return object;
}

bool console_try_add_ref(void* object) {
    volatile long* refs = (volatile long*)&((ConsoleObjectHeader*)object)->ref_count;
    long seen = *refs;
    while (seen > 0) {
        long previous = InterlockedCompareExchange(refs, seen + 1, seen);
        if (previous == seen)
            return true;
        seen = previous;
    }
    return false;
}

void console_release(void* object) {
    object_release(object);
}

HRESULT console_query(void* object, REFIID iid, void** out) {
    return object_query_interface(object, iid, out);
}

HRESULT console_return(void* object, REFIID iid, void** out) {
    HRESULT hr = out ? object_query_interface(object, iid, out) : S_FALSE;
    object_release(object);
    return hr;
}
