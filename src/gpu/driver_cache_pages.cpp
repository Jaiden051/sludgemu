#include "gpu/driver_cache_pages.h"

#include <windows.h>
#include <psapi.h>
#include <string.h>

#include "common/log.h"
#include "common/types.h"

#define START_MS          30000 // the driver opens its files when a device and its first pipelines are made
#define START_INTERVAL_MS 20    // between looks until then, to keep up with its reading
#define LOOK_INTERVAL_MS  10000
#define SMALLEST_FILE     MiB(64)  // smaller mappings aren't worth a look
#define WORTH_GIVING_BACK MiB(256) // resident: lookups alone keep less than that
#define SAMPLE_STEP       MiB(1)   // one page in each is asked about
#define GIVE_BACK_STEP    MiB(64)  // page faults of other threads get their turn in between
#define WORTH_A_WALK      GiB(1)   // of growth since the last one
#define START_WALK        MiB(256) // the same until START_MS

static struct {
    SRWLOCK lock; // held by a look and by starts
    PTP_TIMER timer;
    u64 start_tick;  // of the last start, 0 once START_MS are over
    u64 start_given; // bytes given back since
} g_watch = {SRWLOCK_INIT};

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

static void give_back_locked() {
    // Walking the address space takes a while in a title's process (tens of thousands of regions): only once
    // the working set grew as it does when the driver reads a file.
    static u64 s_last = 0;
    PROCESS_MEMORY_COUNTERS counters = {sizeof(counters)};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return;
    if (counters.WorkingSetSize < s_last)
        s_last = counters.WorkingSetSize;
    if (counters.WorkingSetSize - s_last < (g_watch.start_tick ? START_WALK : WORTH_A_WALK))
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
        if (g_watch.start_tick)
            g_watch.start_given += resident;
        else
            LOG_I("gpu", "gave back %llu MiB of the driver's shader cache (a file of %llu MiB)",
                  (unsigned long long)(resident >> 20), (unsigned long long)(m.RegionSize >> 20));
    }
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        s_last = counters.WorkingSetSize;
}

static void look_in(u32 ms) {
    LARGE_INTEGER due;
    due.QuadPart = -(s64)ms * 10000;
    FILETIME time = {due.LowPart, (DWORD)due.HighPart};
    SetThreadpoolTimer(g_watch.timer, &time, 0, ms / 10);
}

// Each look sets the next: how long one takes doesn't matter.
static void CALLBACK look(PTP_CALLBACK_INSTANCE, void*, PTP_TIMER) {
    AcquireSRWLockExclusive(&g_watch.lock);
    give_back_locked();
    if (g_watch.start_tick && GetTickCount64() - g_watch.start_tick >= START_MS) {
        g_watch.start_tick = 0;
        LOG_I("gpu", "gave back %llu MiB of the driver's shader cache while starting",
              (unsigned long long)(g_watch.start_given >> 20));
    }
    look_in(g_watch.start_tick ? START_INTERVAL_MS : LOOK_INTERVAL_MS);
    ReleaseSRWLockExclusive(&g_watch.lock);
}

void driver_cache_pages_start() {
    AcquireSRWLockExclusive(&g_watch.lock);
    if (!g_watch.timer)
        g_watch.timer = CreateThreadpoolTimer(look, nullptr, nullptr);
    if (g_watch.timer) {
        g_watch.start_tick = GetTickCount64();
        g_watch.start_given = 0;
        look_in(START_INTERVAL_MS);
    } else {
        LOG_W("gpu", "cannot watch the driver's shader cache (%lu); its pages stay", GetLastError());
    }
    ReleaseSRWLockExclusive(&g_watch.lock);
}
