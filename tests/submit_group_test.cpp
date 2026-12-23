// Queue calls held in groups (hle/d3d12/submit_group.h): they run in the order they were made, one group at a
// time, whoever ends the group; a group nobody ends runs by itself.

#include <windows.h>

#include "hle/d3d12/submit_group.h"
#include "test.h"

static volatile long g_running = 0;
static volatile LONG64 g_ran = 0; // calls so far: each names its place in `value`
static u32 g_largest = 0;
static u32 g_slow_ms = 0;

static void run_calls(QueueCall* calls, u32 count) {
    CHECK(InterlockedIncrement(&g_running) == 1);
    for (u32 i = 0; i < count; i++) {
        CHECK(calls[i].value == (u64)g_ran);
        g_ran = g_ran + 1;
    }
    if (g_slow_ms)
        Sleep(g_slow_ms);
    g_largest = count > g_largest ? count : g_largest;
    InterlockedDecrement(&g_running);
}

static u64 g_made = 0;

static void hold(u32 count) {
    for (u32 i = 0; i < count; i++) {
        QueueCall call = {};
        call.kind = QUEUE_CALL_SIGNAL;
        call.value = g_made++;
        submit_group_hold(call);
    }
}

static volatile long g_stop = 0;

static DWORD WINAPI finisher_main(void*) {
    while (!g_stop) {
        submit_group_finish();
        YieldProcessor();
    }
    return 0;
}

void test_submit_group() {
    submit_group_init(run_calls);

    // Calls made in a row run together, once something has to come after them.
    hold(10);
    submit_group_finish();
    CHECK(g_ran == 10);

    // A group nobody ends runs by itself.
    hold(3);
    for (u32 i = 0; i < 2000 && g_ran != 13; i++)
        Sleep(1);
    CHECK(g_ran == 13);

    // More calls than a group takes.
    hold(SUBMIT_GROUP_CALLS * 3 + 5);
    submit_group_finish();
    CHECK(g_ran == (LONG64)g_made);
    CHECK(g_largest <= SUBMIT_GROUP_CALLS);

    // What comes after calls waits for them even when another thread is running them already.
    g_slow_ms = 30;
    for (u32 round = 0; round < 10; round++) {
        hold(2);
        Sleep(5); // long enough for the group to run by itself
        submit_group_finish();
        CHECK(g_ran == (LONG64)g_made);
        CHECK(!g_running);
    }
    g_slow_ms = 0;

    // Ended by several threads and by itself while calls keep coming.
    HANDLE threads[3];
    for (u32 i = 0; i < ARRAY_COUNT(threads); i++)
        threads[i] = CreateThread(nullptr, 0, finisher_main, nullptr, 0, nullptr);
    for (u32 i = 0; i < 20000; i++) {
        hold(1 + i % 7);
        if (i % 500 == 0)
            Sleep(2);
        if (i % 11 == 0) {
            submit_group_finish();
            CHECK(g_ran == (LONG64)g_made);
        }
    }
    submit_group_finish();
    CHECK(g_ran == (LONG64)g_made);
    g_stop = 1;
    WaitForMultipleObjects(ARRAY_COUNT(threads), threads, TRUE, INFINITE);
    for (u32 i = 0; i < ARRAY_COUNT(threads); i++)
        CloseHandle(threads[i]);
}
