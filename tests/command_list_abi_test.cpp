// The console graphics command list's two 2.4 table layouts (hle/d3d12/command_list_abi.h).
//
// A title reporting version 0x20004 addresses the list's copies two slots earlier than the current
// headers do, because that revision has no InsertGpuMarker or InsertTimingMarker: it calls
// CopyMemoryToMemoryX at index 60, CopyTextureRegionX at 83 and CopyResourceX at 84, where the current
// table has InsertTimingMarker, DrawIndexedX and NopX. Serving it the current table put its texture
// copies on a marker, a draw and a no-op, so the copies never ran and every uploaded texture stayed
// zero. The legacy table must carry the current table's copy entries where the title calls them.

#include <string.h>

#include "hle/d3d12/command_list_abi.h"
#include "hle/d3d12/d3d12_tables.h"
#include "test.h"

// What a title sees at `index` of the legacy table.
static const char* legacy_name(u32 index) {
    return k_command_list_entries[list_legacy_source_index(index)];
}

static void test_list_table_names() {
    // The current layout, which the markers' presence defines.
    CHECK(strcmp(k_command_list_entries[58], "EndEvent") == 0);
    CHECK(strcmp(k_command_list_entries[k_list_entry_insert_gpu_marker], "InsertGpuMarker") == 0);
    CHECK(strcmp(k_command_list_entries[k_list_entry_insert_timing_marker], "InsertTimingMarker") == 0);
    CHECK(strcmp(k_command_list_entries[k_list_entry_execute_indirect], "ExecuteIndirect") == 0);
    CHECK(strcmp(k_command_list_entries[k_list_entry_copy_memory_to_memory_x], "CopyMemoryToMemoryX") == 0);
    CHECK(strcmp(k_command_list_entries[k_list_entry_draw_indexed_x], "DrawIndexedX") == 0);
    CHECK(strcmp(k_command_list_entries[k_list_entry_nop_x], "NopX") == 0);
    CHECK(strcmp(k_command_list_entries[k_list_entry_copy_texture_region_x], "CopyTextureRegionX") == 0);
    CHECK(strcmp(k_command_list_entries[k_list_entry_copy_resource_x], "CopyResourceX") == 0);

    // The same calls at the slots a title that reports 0x20004 addresses. These are the three that
    // matter: its texture DMA, its texture copy and its whole-resource copy.
    CHECK(strcmp(legacy_name(58), "EndEvent") == 0);
    CHECK(strcmp(legacy_name(59), "ExecuteIndirect") == 0);
    CHECK(strcmp(legacy_name(60), "CopyMemoryToMemoryX") == 0);
    CHECK(strcmp(legacy_name(61), "FillMemoryWith32BitValueX") == 0);
    CHECK(strcmp(legacy_name(83), "CopyTextureRegionX") == 0);
    CHECK(strcmp(legacy_name(84), "CopyResourceX") == 0);
    CHECK(strcmp(legacy_name(85), "Deprecated_SetPredicationBufferX") == 0);
    CHECK(k_list_legacy_entry_count == 148);

    // Everything before the markers keeps its place, and the two dropped rows are the markers: no other
    // entry of the legacy table names a marker either.
    for (u32 i = 0; i < k_list_legacy_first_dropped; i++)
        CHECK(legacy_name(i) == k_command_list_entries[i]);
    for (u32 i = 0; i < k_list_legacy_entry_count; i++) {
        CHECK(strcmp(legacy_name(i), "InsertGpuMarker") != 0);
        CHECK(strcmp(legacy_name(i), "InsertTimingMarker") != 0);
    }
}

static void test_list_table_mapping() {
    // Distinct values standing for entries: the legacy table must hold the current table's entry for each
    // of its slots, so the title's copies land on the functions those entries are.
    void* modern[k_list_entry_count];
    for (u32 i = 0; i < k_list_entry_count; i++)
        modern[i] = (void*)(uptr)(i + 1);
    void* legacy[k_list_legacy_entry_count] = {};
    list_build_legacy_table(modern, legacy);
    for (u32 i = 0; i < k_list_legacy_entry_count; i++)
        CHECK(legacy[i] == modern[list_legacy_source_index(i)]);
    CHECK(legacy[58] == modern[58]); // EndEvent
    CHECK(legacy[60] == modern[k_list_entry_copy_memory_to_memory_x]);
    CHECK(legacy[83] == modern[k_list_entry_copy_texture_region_x]);
    CHECK(legacy[84] == modern[k_list_entry_copy_resource_x]);
    CHECK(legacy[147] == modern[149]); // the last entry
}

static void test_list_table_selection() {
    CHECK(list_uses_legacy_table(0x20004));
    CHECK(!list_uses_legacy_table(0x20005));
    CHECK(!list_uses_legacy_table(0x1000A)); // the older hardware's version
    CHECK(!list_uses_legacy_table(0));
}

void test_command_list_abi() {
    test_list_table_names();
    test_list_table_mapping();
    test_list_table_selection();
}
