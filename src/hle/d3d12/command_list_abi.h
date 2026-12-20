#pragma once

#include "common/types.h"

// The console graphics command list's function table in both layouts a 2.4 title can address (see
// command_list.cpp for how a list picks one).
//
// The current SDK headers have InsertGpuMarker and InsertTimingMarker at indices 59 and 60. The revision
// a title reporting version 0x20004 was built against has neither, so everything from ExecuteIndirect on
// is two indices earlier: it calls CopyMemoryToMemoryX at 60, where the current table has
// InsertTimingMarker, CopyTextureRegionX at 83 and CopyResourceX at 84, where the current table has
// DrawIndexedX and NopX. A list created by such a title gets the current table with those two entries
// dropped, exactly as its queue does (queue_abi.h).

constexpr u32 k_list_entry_count = 150; // k_command_list_entries, and the current table

// The entries the two layouts disagree about. The implementation table (command_list*.cpp) places its
// functions at these indices, and the test pins the names there.
constexpr u32 k_list_entry_insert_gpu_marker = 59;
constexpr u32 k_list_entry_insert_timing_marker = 60;
constexpr u32 k_list_entry_execute_indirect = 61;
constexpr u32 k_list_entry_copy_memory_to_memory_x = 62;
constexpr u32 k_list_entry_draw_indexed_x = 83;
constexpr u32 k_list_entry_nop_x = 84;
constexpr u32 k_list_entry_copy_texture_region_x = 85;
constexpr u32 k_list_entry_copy_resource_x = 86;

constexpr u32 k_list_legacy_sdk_version = 0x20004;
constexpr u32 k_list_legacy_first_dropped = k_list_entry_insert_gpu_marker;
constexpr u32 k_list_legacy_dropped = 2; // InsertGpuMarker, InsertTimingMarker
constexpr u32 k_list_legacy_entry_count = k_list_entry_count - k_list_legacy_dropped;

// Whether a title that reported `sdk_version` at device creation addresses the list table the older
// headers describe.
constexpr bool list_uses_legacy_table(u32 sdk_version) {
    return sdk_version == k_list_legacy_sdk_version;
}

// The current table's index of the entry the legacy table has at `index`.
constexpr u32 list_legacy_source_index(u32 index) {
    return index < k_list_legacy_first_dropped ? index : index + k_list_legacy_dropped;
}

// Fills `legacy` (k_list_legacy_entry_count entries) from `modern` (k_list_entry_count entries).
inline void list_build_legacy_table(void* const* modern, void** legacy) {
    for (u32 i = 0; i < k_list_legacy_entry_count; i++)
        legacy[i] = modern[list_legacy_source_index(i)];
}
