#include "gpu/driver_cache_pages.h"

#include <windows.h>
#include <psapi.h>
#include <string.h>

#include "common/log.h"
#include "common/types.h"

#define FIRST_LOOK_MS     3000
#define LOOK_INTERVAL_MS  10000
#define SMALLEST_FILE     MiB(64)  // smaller mappings aren't worth a look
#define WORTH_GIVING_BACK MiB(256) // resident: lookups alone keep less than that
#define SAMPLE_STEP       MiB(1)   // one page in each is asked about
#define GIVE_BACK_STEP    MiB(64)  // page faults of other threads get their turn in between
#define WORTH_A_WALK      GiB(1)   // of growth since the last one

static bool is_driver_cache(void* base) {
    static const wchar_t k_suffix[] = L".nvph";
    wchar_t name[MAX_PATH];
    u32 length = K32GetMappedFileNameW(GetCurrentProcess(), base, name, MAX_PATH);
    u32 suffix = ARRAY_COUNT(k_suffix) - 1;
    return length > suffix && length < MAX_PATH && _wcsicmp(name + length - suffix, k_suffix) == 0;
}

// About how much of a range is in the working set.
static u64 resident_bytes(u8* base, u64 size) {
    PSAPI_WORKING_SET_EX_INFORMATION pages[256];
    u64 found = 0;
    for (u64 at = 0; at < size;) {
        u32 count = 0;
        for (; count < ARRAY_COUNT(pages) && at < size; count++, at += SAMPLE_STEP)
            pages[count].VirtualAddress = base + at;
        if (!K32QueryWorkingSetEx(GetCurrentProcess(), pages, count * sizeof(pages[0])))
            return 0;
        for (u32 i = 0; i < count; i++)
            found += pages[i].VirtualAttributes.Valid;
    }
    return found * SAMPLE_STEP;
}

static void CALLBACK look(PTP_CALLBACK_INSTANCE, void*, PTP_TIMER) {
    // Walking the address space takes a while in a title's process (tens of thousands of regions): only once
    // the working set grew as it does when the driver reads a file.
    static u64 s_last = 0;
    PROCESS_MEMORY_COUNTERS counters = {sizeof(counters)};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return;
    if (counters.WorkingSetSize < s_last)
        s_last = counters.WorkingSetSize;
    if (counters.WorkingSetSize - s_last < WORTH_A_WALK)
        return;
    MEMORY_BASIC_INFORMATION m;
    for (u8* p = nullptr; VirtualQuery(p, &m, sizeof(m)); p = (u8*)m.BaseAddress + m.RegionSize) {
        if (m.State != MEM_COMMIT || m.Type != MEM_MAPPED || m.RegionSize < SMALLEST_FILE ||
            !is_driver_cache(m.BaseAddress))
            continue;
        u8* base = (u8*)m.BaseAddress;
        u64 resident = resident_bytes(base, m.RegionSize);
        if (resident < WORTH_GIVING_BACK)
            continue;
        // Unlocking pages that aren't locked takes them out of the working set (and fails, saying so).
        for (u64 at = 0; at < m.RegionSize; at += GIVE_BACK_STEP) {
            u64 left = m.RegionSize - at;
            VirtualUnlock(base + at, left < GIVE_BACK_STEP ? left : GIVE_BACK_STEP);
        }
        LOG_I("gpu", "gave back %llu MiB of the driver's shader cache (a file of %llu MiB)",
              (unsigned long long)(resident >> 20), (unsigned long long)(m.RegionSize >> 20));
    }
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        s_last = counters.WorkingSetSize;
}

void driver_cache_pages_start() {
    static PTP_TIMER s_timer = nullptr;
    if (s_timer)
        return;
    s_timer = CreateThreadpoolTimer(look, nullptr, nullptr);
    if (!s_timer) {
        LOG_W("gpu", "cannot watch the driver's shader cache (%lu); its pages stay", GetLastError());
        return;
    }
    LARGE_INTEGER due;
    due.QuadPart = -(s64)FIRST_LOOK_MS * 10000;
    FILETIME first = {due.LowPart, (DWORD)due.HighPart};
    SetThreadpoolTimer(s_timer, &first, LOOK_INTERVAL_MS, 1000);
}
