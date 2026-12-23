// Mirroring of closed command lists' relocated descriptor tables, ahead of their submission.
//
// Every submission mirrors its lists' tables; what was mirrored before and hasn't changed costs it little,
// so lists have their relocated tables mirrored once when they are closed. Titles close lists on the threads
// that record them, which the frame waits for: workers do it instead, while those record the next list. A
// submission takes over the lists no worker has started and waits for the ones being done
// (console_mirror_ahead_finish), so no worker writes a descriptor the GPU may read.
//
// The queue holds a list's recording as a submission does: the list may be reset or destroyed meanwhile. The
// allocator recorded into owns the ring slots written and holds the tables' heaps, and waits before giving
// them back (console_mirror_ahead_wait_allocator).

#include <windows.h>

#include "common/log.h"
#include "hle/d3d12/d3d12_objects.h"

#define MIRROR_AHEAD_WORKERS  3u
#define MIRROR_AHEAD_CAPACITY 256u // lists waiting; when full, the closing thread mirrors its list itself

enum MirrorAheadState : long {
    MIRROR_AHEAD_NONE, // not queued, done, or taken over by a submission
    MIRROR_AHEAD_QUEUED,
    MIRROR_AHEAD_RUNNING,
};

struct MirrorAhead {
    ListRecording* work;                // referenced
    ConsoleCommandAllocator* allocator; // its mirrors_ahead counts this
};

static struct {
    SRWLOCK lock;
    CONDITION_VARIABLE more;
    MirrorAhead lists[MIRROR_AHEAD_CAPACITY]; // a ring
    u32 first;
    u32 count;
    u32 workers;
} g_ahead = {SRWLOCK_INIT, CONDITION_VARIABLE_INIT};

static DWORD WINAPI mirror_ahead_main(void*) {
    for (;;) {
        AcquireSRWLockExclusive(&g_ahead.lock);
        while (!g_ahead.count)
            SleepConditionVariableSRW(&g_ahead.more, &g_ahead.lock, INFINITE, 0);
        MirrorAhead next = g_ahead.lists[g_ahead.first];
        g_ahead.first = (g_ahead.first + 1) % MIRROR_AHEAD_CAPACITY;
        g_ahead.count--;
        ReleaseSRWLockExclusive(&g_ahead.lock);
        ListRecording* work = next.work;
        if (InterlockedCompareExchange(&work->mirror_ahead, MIRROR_AHEAD_RUNNING, MIRROR_AHEAD_QUEUED) ==
            MIRROR_AHEAD_QUEUED) {
            console_descriptor_mirror_relocated_tables(work->tables, work->table_count);
            InterlockedExchange(&work->mirror_ahead, MIRROR_AHEAD_NONE);
            WakeByAddressAll((void*)&work->mirror_ahead);
        }
        list_recording_release(work);
        InterlockedDecrement(&next.allocator->mirrors_ahead); // it may be gone from here on
        WakeByAddressAll((void*)&next.allocator->mirrors_ahead);
    }
}

void console_mirror_ahead_init() {
    for (u32 i = 0; i < MIRROR_AHEAD_WORKERS; i++) {
        HANDLE thread = CreateThread(nullptr, 0, mirror_ahead_main, nullptr, 0, nullptr);
        if (!thread) {
            LOG_W("d3d12", "cannot start a descriptor mirroring worker (%lu)", GetLastError());
            break;
        }
        SetThreadDescription(thread, L"sludgemu mirror ahead");
        CloseHandle(thread);
        g_ahead.workers++;
    }
}

void console_mirror_ahead(ConsoleCommandList* list) {
    ListRecording* work = list->work;
    // Slots a bundle's tables were relocated to belong to the bundle's allocator, which waits for nothing.
    if (g_ahead.workers && list->allocator && !list->has_bundle_tables &&
        list->type != D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        AcquireSRWLockExclusive(&g_ahead.lock);
        bool queued = g_ahead.count < MIRROR_AHEAD_CAPACITY;
        if (queued) {
            work->mirror_ahead = MIRROR_AHEAD_QUEUED;
            InterlockedIncrement(&work->refs);
            InterlockedIncrement(&list->allocator->mirrors_ahead);
            g_ahead.lists[(g_ahead.first + g_ahead.count) % MIRROR_AHEAD_CAPACITY] = {work, list->allocator};
            g_ahead.count++;
        }
        ReleaseSRWLockExclusive(&g_ahead.lock);
        if (queued) {
            WakeConditionVariable(&g_ahead.more);
            return;
        }
    }
    console_descriptor_mirror_relocated_tables(work->tables, work->table_count);
}

void console_mirror_ahead_finish(ListRecording* work) {
    long seen = InterlockedCompareExchange(&work->mirror_ahead, MIRROR_AHEAD_NONE, MIRROR_AHEAD_QUEUED);
    if (seen != MIRROR_AHEAD_RUNNING)
        return; // the submission mirrors all the list's tables itself
    while (work->mirror_ahead == MIRROR_AHEAD_RUNNING)
        WaitOnAddress((void*)&work->mirror_ahead, &seen, sizeof(seen), INFINITE);
}

void console_mirror_ahead_wait_allocator(ConsoleCommandAllocator* allocator) {
    long seen;
    while ((seen = allocator->mirrors_ahead) != 0)
        WaitOnAddress((void*)&allocator->mirrors_ahead, &seen, sizeof(seen), INFINITE);
}
