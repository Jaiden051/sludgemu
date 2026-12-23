#include "hle/d3d12/submit_group.h"

#include "common/log.h"

// How long after the last call a group left open runs. Calls made in a row follow each other within a few
// hundred microseconds.
#define SUBMIT_GROUP_IDLE_US 1000

static struct {
    SubmitGroupRun run_calls;
    SRWLOCK run;  // held while a group runs, taken before `lock`: groups run in the order they were filled
    SRWLOCK lock; // the fields below
    QueueCall calls[2][SUBMIT_GROUP_CALLS]; // one is filled while the other runs
    u32 filling;
    u32 count;
    volatile long last_call;  // counts calls: what the timer sees move while the title goes on
    volatile long open;       // calls are held: the timer watches over them
    volatile long unfinished; // calls are held or running
} g_group = {nullptr, SRWLOCK_INIT, SRWLOCK_INIT};

static void run_group() {
    AcquireSRWLockExclusive(&g_group.run);
    AcquireSRWLockExclusive(&g_group.lock);
    QueueCall* calls = g_group.calls[g_group.filling];
    u32 count = g_group.count;
    g_group.filling ^= 1; // (the other one is empty: only the holder of `run` empties them)
    g_group.count = 0;
    g_group.open = 0;
    ReleaseSRWLockExclusive(&g_group.lock);
    if (count)
        g_group.run_calls(calls, count);
    AcquireSRWLockExclusive(&g_group.lock);
    g_group.unfinished = g_group.count != 0;
    ReleaseSRWLockExclusive(&g_group.lock);
    ReleaseSRWLockExclusive(&g_group.run);
}

// Runs groups the title left open.
static DWORD WINAPI idle_main(void* timer) {
    LARGE_INTEGER idle;
    idle.QuadPart = -(LONGLONG)SUBMIT_GROUP_IDLE_US * 10;
    for (;;) {
        long closed = 0;
        while (!g_group.open)
            WaitOnAddress(&g_group.open, &closed, sizeof(closed), INFINITE);
        long last = g_group.last_call;
        if (!SetWaitableTimerEx((HANDLE)timer, &idle, 0, nullptr, nullptr, nullptr, 0) ||
            WaitForSingleObject((HANDLE)timer, INFINITE) != WAIT_OBJECT_0)
            Sleep(1);
        if (g_group.open && g_group.last_call == last)
            run_group();
    }
}

void submit_group_init(SubmitGroupRun run) {
    if (g_group.run_calls)
        return;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_MODIFY_STATE | SYNCHRONIZE);
    HANDLE thread = timer ? CreateThread(nullptr, 0, idle_main, timer, 0, nullptr) : nullptr;
    if (!thread)
        FATAL("cannot start the thread that runs held queue calls (%lu)", GetLastError());
    SetThreadDescription(thread, L"sludgemu held submissions");
    SetThreadPriority(thread, THREAD_PRIORITY_HIGHEST); // the title may be waiting for the work
    CloseHandle(thread);
    g_group.run_calls = run;
}

void submit_group_hold(const QueueCall& call) {
    AcquireSRWLockExclusive(&g_group.lock);
    while (g_group.count == SUBMIT_GROUP_CALLS) {
        ReleaseSRWLockExclusive(&g_group.lock);
        run_group();
        AcquireSRWLockExclusive(&g_group.lock);
    }
    g_group.calls[g_group.filling][g_group.count++] = call;
    InterlockedIncrement(&g_group.last_call);
    g_group.unfinished = 1;
    bool opened = !g_group.open;
    g_group.open = 1;
    ReleaseSRWLockExclusive(&g_group.lock);
    if (opened)
        WakeByAddressSingle((void*)&g_group.open);
}

void submit_group_finish() {
    // Calls out of the group already may still be running: run_group() waits for them.
    if (InterlockedCompareExchange(&g_group.unfinished, 0, 0))
        run_group();
}
