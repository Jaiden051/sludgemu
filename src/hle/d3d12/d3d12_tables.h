#pragma once

#include "common/types.h"

// Entry names of the console graphics function tables, indexed like the tables themselves.

extern const char* const k_command_list_entries[150];
extern const char* const k_device_entries[139];
extern const char* const k_command_queue_entries[38];
extern const char* const k_resource_entries[20];
extern const char* const k_pipeline_state_entries[14];
extern const char* const k_descriptor_heap_entries[12];
extern const char* const k_fence_entries[13];
extern const char* const k_command_allocator_entries[10];
extern const char* const k_root_signature_entries[9];
extern const char* const k_heap_entries[11];
extern const char* const k_query_heap_entries[8];
extern const char* const k_command_signature_entries[8];
extern const char* const k_dma_command_list_entries[34];
extern const char* const k_dxgi_device_entries[17];
extern const char* const k_dxgi_adapter_entries[12];
extern const char* const k_dxgi_factory_entries[25];
extern const char* const k_dxgi_output_entries[22];

// Titles address the tables of the console family and SDK revision they were built for:
// - Xbox One tables order some entries differently and have a few of their own.
// - SDKs before the April 2025 PIX context markers have no InsertGpuMarker and InsertTimingMarker, so every
//   later entry of a list or queue is two indices earlier.
struct ConsoleTableSlot {
    const char* name;
    s32 source; // index in the table named by `names` above, or -1 for entries only Xbox One has
};
#define CONSOLE_TABLE_MAX_ENTRIES 160

// Fills `out` (CONSOLE_TABLE_MAX_ENTRIES) with the title's table for the current one `names` describes, and
// returns its entry count.
u32 console_table_layout(const char* const* names, u32 count, bool xbox_one, bool markerless,
                         ConsoleTableSlot* out);
