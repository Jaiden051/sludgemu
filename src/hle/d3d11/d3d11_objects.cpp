#include "hle/d3d11/d3d11_objects.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "loader/stubs.h"

// Our bookkeeping, right before the object the title sees.
struct D3d11Private {
    const D3d11Class* klass;
    u64 reserved; // keeps the object 16-byte aligned
};

static const D3d11Class* class_of(void* object) {
    return ((D3d11Private*)object - 1)->klass;
}

void d3d11_add_ref(void* object) {
    InterlockedIncrement(&((D3d11Object*)object)->ref_count);
}

static ULONG WINAPI object_add_ref(D3d11Object* self) {
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG WINAPI object_release(D3d11Object* self) {
    long refs = InterlockedDecrement(&self->ref_count);
    if (refs == 0) {
        if (class_of(self)->destroy)
            class_of(self)->destroy(self);
        free((D3d11Private*)self - 1);
    }
    return (ULONG)refs;
}

void d3d11_release(void* object) {
    if (object)
        object_release((D3d11Object*)object);
}

HRESULT d3d11_query(void* object, REFIID iid, void** out) {
    const D3d11Class* klass = class_of(object);
    bool known = iid == __uuidof(IUnknown);
    for (u32 i = 0; !known && i < klass->iid_count; i++)
        known = iid == *klass->iids[i];
    if (!known) {
        *out = nullptr;
        LOG_W("d3d11", "%s::QueryInterface: unknown interface {%08lx-...}", klass->name, iid.Data1);
        return E_NOINTERFACE;
    }
    d3d11_add_ref(object);
    *out = object;
    return S_OK;
}

static HRESULT WINAPI object_query_interface(D3d11Object* self, REFIID iid, void** out) {
    return d3d11_query(self, iid, out);
}

static void WINAPI child_get_device(D3d11DeviceChild* self, D3d11Device** out) {
    d3d11_add_ref(self->device);
    *out = self->device;
}

static u32 g_version;

void d3d11_set_version(u32 version) {
    g_version = version;
}

u32 d3d11_version() {
    return g_version;
}

u32 d3d11_table_place(const char* const* entry_names, u32 count, u32 index) {
    u16 order[D3D11_TABLE_MAX_ENTRIES];
    u32 place = 0;
    while (d3d11_table_layout(entry_names, count, g_version, order) > place && order[place] != index)
        place++;
    return place;
}

void* const* d3d11_build_table(const char* interface_name, const char* const* entry_names, u32 count,
                               const ConsoleEntry* impl, u32 impl_count) {
    u16 order[D3D11_TABLE_MAX_ENTRIES];
    u32 used = d3d11_table_layout(entry_names, count, g_version, order);
    void* entries[D3D11_TABLE_MAX_ENTRIES] = {};
    void** table = (void**)calloc(count, sizeof(void*));
    if (!table)
        FATAL("out of memory building the %s function table", interface_name);
    entries[0] = (void*)&object_query_interface;
    entries[1] = (void*)&object_add_ref;
    entries[2] = (void*)&object_release;
    if (strcmp(entry_names[3], "GetDevice") == 0)
        entries[3] = (void*)&child_get_device;
    for (u32 i = 0; i < impl_count; i++) {
        SLUDGE_ASSERT(impl[i].index < count);
        entries[impl[i].index] = impl[i].fn;
    }
    for (u32 i = 0; i < used; i++) {
        table[i] = entries[order[i]];
        if (table[i])
            continue;
        char name[128];
        snprintf(name, sizeof(name), "%s::%s", interface_name, entry_names[order[i]]);
        table[i] = stub_create_ex("d3d11_x.dll", name, 0, (u64)(u32)E_NOTIMPL);
    }
    return table;
}

void* d3d11_alloc(usize size, const D3d11Class* klass, void* const* table) {
    D3d11Private* priv = (D3d11Private*)calloc(1, sizeof(D3d11Private) + size);
    if (!priv)
        FATAL("out of memory allocating a %s", klass->name);
    priv->klass = klass;
    D3d11Object* object = (D3d11Object*)(priv + 1);
    object->function_table = table;
    object->ref_count = 1;
    return object;
}

void* d3d11_alloc_child(usize size, const D3d11Class* klass, void* const* table) {
    D3d11DeviceChild* child = (D3d11DeviceChild*)d3d11_alloc(size, klass, table);
    child->device = g_d3d11_device; // lives as long as the process
    return child;
}
