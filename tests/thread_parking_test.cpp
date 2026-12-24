// Parked threads (core/thread_parking.h): they stand still until they get another priority, whoever parked
// them and however closely the two follow each other.

#include "core/thread_parking.h"

#include "test.h"

static volatile LONG64 g_work;
static volatile LONG g_stop, g_self_parks, g_self_parked, g_delay;

static LONG set_priority(HANDLE thread, LONG) {
    return SetThreadPriority(thread, THREAD_PRIORITY_NORMAL) ? 0 : -1;
}

static DWORD WINAPI worker(void*) {
    while (!g_stop) {
        if (g_delay) {
            ParkingDelay delay;
            InterlockedIncrement64(&g_work);
        } else {
            InterlockedIncrement64(&g_work);
        }
        LONG status;
        if (g_self_parks > 0 && InterlockedDecrement(&g_self_parks) >= 0) {
            thread_set_priority(GetCurrentThread(), PARKED_PRIORITY, &status);
            InterlockedIncrement(&g_self_parked);
        }
    }
    return 0;
}

static bool works() {
    LONG64 before = g_work;
    for (u32 i = 0; i < 2000 && g_work == before; i++)
        Sleep(1);
    return g_work != before;
}

static bool stands_still() {
    Sleep(20); // what it had begun
    LONG64 before = g_work;
    Sleep(50);
    return g_work == before;
}

static void wait_us(u32 us) {
    LARGE_INTEGER frequency, start, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    do
        QueryPerformanceCounter(&now);
    while ((now.QuadPart - start.QuadPart) * 1000000 < (LONGLONG)us * frequency.QuadPart);
}

// For a thread that was parked just now. It may have been off its processor, and still have to get to where
// it stops: one that isn't parked never stands still.
static bool stops() {
    for (u32 i = 0; i < 2000; i++) {
        LONG64 before = g_work;
        wait_us(20);
        if (g_work == before)
            return true;
    }
    return false;
}

static volatile LONG g_wakes;

static DWORD WINAPI waker(void* thread) {
    LONG status;
    while (!g_stop) {
        if (g_wakes > 0) {
            thread_set_priority((HANDLE)thread, 6, &status);
            InterlockedDecrement(&g_wakes);
        }
    }
    return 0;
}

// A priority is set at once for the title, as by a system call: whatever happens to the threads meanwhile.
static void test_interrupted(HANDLE thread) {
    LONG status, priority;
    HANDLE other = CreateThread(nullptr, 0, waker, thread, 0, nullptr);
    u32 lost = 0, ran = 0, kept = 0;
    for (u32 i = 0; i < 3000 && lost + ran + kept < 50; i++) {
        // One that is parked while it wakes another has woken it, or not begun to.
        g_delay = 0;
        thread_set_priority(thread, PARKED_PRIORITY, &status);
        g_wakes = 1;
        for (u32 k = 0; k < i % 64; k++)
            YieldProcessor();
        thread_set_priority(other, PARKED_PRIORITY, &status);
        wait_us(20);
        LONG64 before = g_work;
        if (!thread_parked_priority(thread, &priority)) {
            for (u32 k = 0; k < 20000 && g_work == before; k++)
                wait_us(100);
            lost += g_work == before;
        }
        thread_set_priority(other, 6, &status);
        while (g_wakes > 0)
            YieldProcessor();
        thread_set_priority(thread, 6, &status);

        // One that is parked at the end of its delay stands still.
        g_delay = 1;
        wait_us(5);
        thread_set_priority(thread, PARKED_PRIORITY, &status);
        wait_us(60);
        ran += !stops();
        thread_set_priority(thread, 6, &status);

        // One that parks itself has the priority it gave itself, or not begun to.
        LONG self_parked = g_self_parked;
        g_self_parks = 1;
        for (u32 k = 0; k < i % 64; k++)
            YieldProcessor();
        SuspendThread(thread);
        CONTEXT context = {};
        context.ContextFlags = CONTEXT_CONTROL;
        GetThreadContext(thread, &context); // once it stopped
        if (!thread_parked_priority(thread, &priority))
            priority = 6;
        thread_set_priority(thread, 8, &status);
        thread_set_priority(thread, priority, &status);
        ResumeThread(thread);
        while (g_self_parks > 0)
            YieldProcessor();
        wait_us(60);
        kept += !stops();
        while (g_self_parked == self_parked) // it may only park itself after the priority it gets here
            thread_set_priority(thread, 6, &status);
    }
    if (lost || ran || kept)
        printf("thread parking: %u wakes lost, %u threads ran on, %u kept their priority\n", lost, ran, kept);
    CHECK(!lost && !ran && !kept);
    g_stop = 1;
    CHECK(WaitForSingleObject(other, 5000) == WAIT_OBJECT_0);
    CloseHandle(other);
}

void test_thread_parking() {
    LONG status = -1;
    HANDLE thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
    CHECK(!thread_set_priority(thread, PARKED_PRIORITY, &status)); // off
    thread_parking_enable(set_priority);
    for (LONG delay = 0; delay < 2; delay++) {
        g_delay = delay;
        CHECK(works());
        for (u32 i = 0; i < 2; i++) // the second changes nothing
            CHECK(thread_set_priority(thread, PARKED_PRIORITY, &status) && !status);
        CHECK(stands_still());
        LONG parked = 0;
        CHECK(thread_parked_priority(thread, &parked) && parked == PARKED_PRIORITY);
        thread_set_priority(thread, 6, &status);
        CHECK(works() && !thread_parked_priority(thread, &parked));
        for (u32 i = 0; i < 20000; i++) {
            thread_set_priority(thread, PARKED_PRIORITY, &status);
            thread_set_priority(thread, 6, &status);
        }
        CHECK(works());
    }
    g_self_parks = 1;
    CHECK(stands_still());
    thread_set_priority(thread, 6, &status);
    CHECK(works());
    g_self_parks = 20000;
    while (g_self_parks > 0)
        thread_set_priority(thread, 6, &status);
    for (u32 i = 0; i < 20; i++, Sleep(1)) // the last may follow the priority above
        thread_set_priority(thread, 6, &status);
    CHECK(works());
    test_interrupted(thread);
    CHECK(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
    CloseHandle(thread);
}
