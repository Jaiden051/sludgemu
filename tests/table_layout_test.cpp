// The function tables titles address (console_table_layout): the current order, the one before the PIX
// context markers, and Xbox One's. A wrong slot runs another method with the title's arguments. Then the
// entries every object shares.

#include <string.h>

#include "hle/d3d11/d3d11_tables.h"
#include "hle/d3d12/command_abi.h"
#include "hle/d3d12/console_object.h"
#include "hle/d3d12/d3d12_tables.h"
#include "test.h"

struct Layout {
    ConsoleTableSlot slots[CONSOLE_TABLE_MAX_ENTRIES];
    u32 count;
};

template <u32 N> static Layout layout(const char* const (&names)[N], bool xbox_one, bool markerless) {
    Layout l = {};
    l.count = console_table_layout(names, N, xbox_one, markerless, l.slots);
    for (u32 i = 0; i < l.count; i++)
        CHECK(l.slots[i].source < 0 || !strcmp(l.slots[i].name, names[l.slots[i].source]));
    return l;
}

static bool at(const Layout& l, u32 index, const char* name) {
    return index < l.count && !strcmp(l.slots[index].name, name);
}

static void test_current_layouts() {
    Layout list = layout(k_command_list_entries, false, false);
    CHECK(list.count == 150);
    CHECK(at(list, 59, "InsertGpuMarker") && at(list, 60, "InsertTimingMarker"));
    CHECK(at(list, 61, "ExecuteIndirect") && at(list, 85, "CopyTextureRegionX"));

    list = layout(k_command_list_entries, false, true);
    CHECK(list.count == 148);
    CHECK(at(list, 58, "EndEvent") && at(list, 59, "ExecuteIndirect") && at(list, 60, "CopyMemoryToMemoryX"));
    CHECK(at(list, 83, "CopyTextureRegionX") && at(list, 84, "CopyResourceX"));

    Layout queue = layout(k_command_queue_entries, false, false);
    CHECK(queue.count == 38 && at(queue, 14, "InsertGpuMarker") && at(queue, 16, "Signal"));
    queue = layout(k_command_queue_entries, false, true);
    CHECK(queue.count == 36);
    CHECK(at(queue, 14, "Signal") && at(queue, 15, "Wait") && at(queue, 16, "GetTimestampFrequency"));
    CHECK(at(queue, 30, "PresentX") && at(queue, 35, "WaitX"));

    CHECK(layout(k_device_entries, false, true).count == 139);
}

static void test_xbox_one_layouts() {
    Layout list = layout(k_command_list_entries, true, false);
    CHECK(list.count == 119);
    CHECK(at(list, 86, "CopyResourceX") && at(list, 100, "PrefetchMemoryX"));
    CHECK(at(list, 105, "TranscodeTextureRegionX") && list.slots[105].source < 0);
    CHECK(at(list, 107, "DispatchMeshX") && at(list, 108, "SetDeferredPrimitiveBatchBinningX"));
    CHECK(at(list, 109, "DriverHintX") && at(list, 110, "AtomicCopyBufferUINT"));
    CHECK(at(list, 116, "WriteBufferImmediate") && at(list, 117, "ResetX"));
    CHECK(at(list, 118, "SetProtectedResourceSession"));
    list = layout(k_command_list_entries, true, true);
    CHECK(list.count == 117 && at(list, 59, "ExecuteIndirect") && at(list, 115, "ResetX"));

    Layout device = layout(k_device_entries, true, true);
    CHECK(device.count == 95);
    CHECK(at(device, 82, "CreateCounterSetX") && at(device, 83, "CreateCommittedOpaqueResourceX"));
    CHECK(at(device, 87, "CreatePipelineLibrary") && at(device, 90, "CreatePipelineState"));
    CHECK(at(device, 93, "RegisterPagePool2X") && at(device, 94, "EnqueueMakeResident"));

    Layout queue = layout(k_command_queue_entries, true, true);
    CHECK(queue.count == 34 && at(queue, 14, "Signal") && at(queue, 30, "PresentX"));
    CHECK(at(queue, 32, "ExecuteCommandLists2X") && at(queue, 33, "Signal2X"));

    Layout resource = layout(k_resource_entries, true, true);
    CHECK(resource.count == 19 && at(resource, 16, "GetOpaqueResourceTypeX"));
    CHECK(at(resource, 17, "GetProtectedResourceSession"));
    CHECK(at(layout(k_pipeline_state_entries, true, true), 9, "PatchShadersX"));
}

static void test_revision_selection() {
    constexpr char early[] = "_xbld_edition_sdktype=GRDK,260405\0_xbld_edition_sdktype=GXDK,220300";
    constexpr char current[] = "_xbld_edition_sdktype=GXDK,250402\0_xbld_edition_sdktype=GXDK,260405";
    u32 old = gxdk_edition(early, sizeof(early));
    u32 recent = gxdk_edition(current, sizeof(current));
    CHECK(old == 220300 && recent == 260405);
    CHECK(gxdk_edition(early, sizeof(early) - 2) == 0);
    CHECK(gxdk_edition("_xbld_edition_sdktype=GXDK,22x300", 33) == 0);
    CHECK(markerless_commands(0x20004, old));
    CHECK(!markerless_commands(0x20004, recent));
    CHECK(!markerless_commands(0x20004, 0));
    CHECK(!markerless_commands(0x20005, old));
    CHECK(markerless_commands(0x1000A, old));
    CHECK(!markerless_commands(0x1000A, recent));
    CHECK(!markerless_commands(0, old));
}

// Objects take private data whether or not a desktop object backs them.
static void test_private_data() {
    static const ConsoleClass klass = {"test object", nullptr, 0, nullptr};
    static const GUID key = {1}, other = {2};
    static const char* const names[] = {"QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData",
                                        "SetPrivateDataInterface"};
    void* const* table = console_build_table("ITest", names, ARRAY_COUNT(names), nullptr, 0);
    auto get = (HRESULT(WINAPI*)(void*, REFGUID, UINT*, void*))table[3];
    auto set = (HRESULT(WINAPI*)(void*, REFGUID, UINT, const void*))table[4];
    auto set_interface = (HRESULT(WINAPI*)(void*, REFGUID, const IUnknown*))table[5];
    void* object = console_alloc(sizeof(ConsoleObjectHeader), &klass, table, nullptr);
    void* held = console_alloc(sizeof(ConsoleObjectHeader), &klass, table, nullptr);

    u32 value = 48, out = 0;
    UINT size = sizeof(out);
    CHECK(get(object, key, &size, &out) == DXGI_ERROR_NOT_FOUND && size == 0);
    CHECK(set(object, key, sizeof(value), &value) == S_OK);
    value = 64;
    CHECK(set(object, key, sizeof(value), &value) == S_OK); // replaces it
    CHECK(get(object, key, &size, nullptr) == S_OK && size == sizeof(value));
    CHECK(get(object, key, &size, &out) == S_OK && out == 64);
    size = 2;
    CHECK(get(object, key, &size, &out) == DXGI_ERROR_MORE_DATA && size == sizeof(value));
    CHECK(get(object, other, &size, &out) == DXGI_ERROR_NOT_FOUND);
    CHECK(set(object, key, 0, nullptr) == S_OK && get(object, key, &size, &out) == DXGI_ERROR_NOT_FOUND);

    volatile u32& refs = ((ConsoleObjectHeader*)held)->ref_count;
    void* got = nullptr;
    size = sizeof(got);
    CHECK(set_interface(object, key, (const IUnknown*)held) == S_OK && refs == 2);
    CHECK(get(object, key, &size, &got) == S_OK && got == held && refs == 3);
    console_release(held);
    console_release(object); // lets go of what it holds
    CHECK(refs == 1);
    console_release(held);
}

// Version 2 of the Direct3D 11 runtime has entries of its own among those of version 1.
static void test_d3d11_layouts() {
    u16 order[ARRAY_COUNT(k_d3d11_context_entries)];
    auto at = [&](u32 version, u32 place, const char* name) {
        u32 n = d3d11_table_layout(k_d3d11_context_entries, ARRAY_COUNT(order), version, order);
        return place < n && !strcmp(k_d3d11_context_entries[order[place]], name);
    };
    CHECK(at(0x10000, 14, "Draw") && at(0x10000, 256, "WriteQuery"));
    CHECK(at(0x20000, 15, "Draw") && at(0x20000, 259, "WriteQuery"));
    bool once[ARRAY_COUNT(order)] = {};
    CHECK(d3d11_table_layout(k_d3d11_context_entries, ARRAY_COUNT(order), 0x20000, order) ==
          ARRAY_COUNT(order));
    for (u16 i : order) {
        CHECK(!once[i]);
        once[i] = true;
    }
}

void test_table_layout() {
    test_d3d11_layouts();
    test_private_data();
    test_current_layouts();
    test_xbox_one_layouts();
    test_revision_selection();
}
