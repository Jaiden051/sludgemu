#pragma once

#include "common/types.h"

// The console command queue's function table in both layouts a 2.4 title can address (see
// command_queue.cpp for how a queue picks one).
//
// The current SDK headers have InsertGpuMarker and InsertTimingMarker at indices 14 and 15. The revision
// a title reporting version 0x20004 was built against has neither, so its Signal, Wait,
// GetTimestampFrequency and GetClockCalibration are two indices earlier: it calls Signal at 14 and
// GetTimestampFrequency at 16, where the current table has InsertGpuMarker and Signal. A queue created by
// such a title gets the current table with those two entries dropped.

constexpr u32 k_queue_entry_count = 38; // k_command_queue_entries, and the current table

// The entries the two layouts disagree about, and the two the legacy one lacks. The implementation
// table (command_queue.cpp) places its functions at these indices, and the test pins the names there.
constexpr u32 k_queue_entry_insert_gpu_marker = 14;
constexpr u32 k_queue_entry_insert_timing_marker = 15;
constexpr u32 k_queue_entry_signal = 16;
constexpr u32 k_queue_entry_wait = 17;
constexpr u32 k_queue_entry_get_timestamp_frequency = 18;
constexpr u32 k_queue_entry_get_clock_calibration = 19;

constexpr u32 k_queue_legacy_sdk_version = 0x20004;
constexpr u32 k_queue_legacy_first_dropped = k_queue_entry_insert_gpu_marker;
constexpr u32 k_queue_legacy_dropped = 2; // InsertGpuMarker, InsertTimingMarker
constexpr u32 k_queue_legacy_entry_count = k_queue_entry_count - k_queue_legacy_dropped;

// Whether a title that reported `sdk_version` at device creation addresses the queue table the older
// headers describe.
constexpr bool queue_uses_legacy_table(u32 sdk_version) {
    return sdk_version == k_queue_legacy_sdk_version;
}

// The current table's index of the entry the legacy table has at `index`.
constexpr u32 queue_legacy_source_index(u32 index) {
    return index < k_queue_legacy_first_dropped ? index : index + k_queue_legacy_dropped;
}

// Fills `legacy` (k_queue_legacy_entry_count entries) from `modern` (k_queue_entry_count entries).
inline void queue_build_legacy_table(void* const* modern, void** legacy) {
    for (u32 i = 0; i < k_queue_legacy_entry_count; i++)
        legacy[i] = modern[queue_legacy_source_index(i)];
}
