// The console command queue's two 2.4 table layouts (hle/d3d12/queue_abi.h).
//
// A title reporting version 0x20004 addresses Signal at slot 0x70 (index 14) and GetTimestampFrequency
// at slot 0x80 (index 16), where the current table has InsertGpuMarker and InsertTimingMarker and Signal.
// Serving it the current table put its GetTimestampFrequency call on Signal, which took the frequency
// pointer for a fence and read the desktop fence out of it: the startup crash. So the legacy table must
// carry the current table's GetTimestampFrequency where the title calls it, and the current table must
// keep it where current titles call it.

#include <string.h>

#include "hle/d3d12/d3d12_tables.h"
#include "hle/d3d12/queue_abi.h"
#include "hle/d3d12/command_abi.h"
#include "test.h"

// What a title sees at `index` of the legacy table.
static const char* legacy_name(u32 index) {
    return k_command_queue_entries[queue_legacy_source_index(index)];
}

static void test_queue_table_names() {
    // The current layout, which the markers' presence defines.
    CHECK(strcmp(k_command_queue_entries[13], "EndEvent") == 0);
    CHECK(strcmp(k_command_queue_entries[k_queue_entry_insert_gpu_marker], "InsertGpuMarker") == 0);
    CHECK(strcmp(k_command_queue_entries[k_queue_entry_insert_timing_marker], "InsertTimingMarker") == 0);
    CHECK(strcmp(k_command_queue_entries[k_queue_entry_signal], "Signal") == 0);
    CHECK(strcmp(k_command_queue_entries[k_queue_entry_wait], "Wait") == 0);
    CHECK(strcmp(k_command_queue_entries[k_queue_entry_get_timestamp_frequency], "GetTimestampFrequency") == 0);
    CHECK(strcmp(k_command_queue_entries[k_queue_entry_get_clock_calibration], "GetClockCalibration") == 0);
    CHECK(strcmp(k_command_queue_entries[37], "WaitX") == 0);

    // The same calls at the slots a title that reports 0x20004 addresses: Signal at 0x70 and
    // GetTimestampFrequency at 0x80, the call the title made at the crash.
    CHECK(strcmp(legacy_name(13), "EndEvent") == 0);
    CHECK(strcmp(legacy_name(14), "Signal") == 0);                 // 0x70
    CHECK(strcmp(legacy_name(15), "Wait") == 0);                   // 0x78
    CHECK(strcmp(legacy_name(16), "GetTimestampFrequency") == 0); // 0x80
    CHECK(strcmp(legacy_name(17), "GetClockCalibration") == 0);   // 0x88
    CHECK(strcmp(legacy_name(k_queue_legacy_entry_count - 1), "WaitX") == 0);
    CHECK(k_queue_legacy_entry_count == 36);

    // Everything before the markers keeps its place, and the two dropped rows are the markers: no other
    // entry of the legacy table names a marker either.
    for (u32 i = 0; i < k_queue_legacy_first_dropped; i++)
        CHECK(legacy_name(i) == k_command_queue_entries[i]);
    for (u32 i = 0; i < k_queue_legacy_entry_count; i++) {
        CHECK(strcmp(legacy_name(i), "InsertGpuMarker") != 0);
        CHECK(strcmp(legacy_name(i), "InsertTimingMarker") != 0);
    }
}

static void test_queue_table_mapping() {
    // Distinct values standing for entries: the legacy table must hold the current table's entry for each
    // of its slots, so the title's Signal and GetTimestampFrequency land on the functions those entries
    // are. 0x70 and 0x80 are the slots the title calls them at.
    void* modern[k_queue_entry_count];
    for (u32 i = 0; i < k_queue_entry_count; i++)
        modern[i] = (void*)(uptr)(i + 1);
    void* legacy[k_queue_legacy_entry_count] = {};
    queue_build_legacy_table(modern, legacy);
    for (u32 i = 0; i < k_queue_legacy_entry_count; i++)
        CHECK(legacy[i] == modern[queue_legacy_source_index(i)]);
    CHECK(legacy[13] == modern[13]); // EndEvent
    CHECK(legacy[0x70 / 8] == modern[k_queue_entry_signal]);
    CHECK(legacy[0x78 / 8] == modern[k_queue_entry_wait]);
    CHECK(legacy[0x80 / 8] == modern[k_queue_entry_get_timestamp_frequency]);
    CHECK(legacy[0x88 / 8] == modern[k_queue_entry_get_clock_calibration]);
    CHECK(legacy[35] == modern[37]); // WaitX, the last entry
}

static void test_queue_table_selection() {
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
    CHECK(!markerless_commands(0x1000A, old));
    CHECK(!markerless_commands(0, old));
}

void test_queue_abi() {
    test_queue_table_names();
    test_queue_table_mapping();
    test_queue_table_selection();
}
