// Frame pacing (hle/d3d12/frame_pacing.h): the display timeline across changes of the frame interval, and
// late frames, and presents shown when their frames flip.

#include "gpu/presenter.h"
#include "hle/d3d12/frame_pacing.h"
#include "test.h"

u64 presenter_completed() { // the GPU is done with every frame
    return UINT64_MAX;
}

static u64 g_shown[2], g_shown_at[2]; // the last two frames shown, and when
static HANDLE g_both_shown;

void presenter_flip(u64 value) {
    g_shown[0] = g_shown[1];
    g_shown_at[0] = g_shown_at[1];
    g_shown[1] = value;
    g_shown_at[1] = GetTickCount64();
    if (value == 2)
        SetEvent(g_both_shown);
}

void presenter_signal_completed(u64, HANDLE event) {
    SetEvent(event);
}

// Runs `frames` frames and returns the milliseconds they took.
static u64 run_frames(u32 frames) {
    u64 start = GetTickCount64();
    for (u32 i = 0; i < frames; i++) {
        FrameToken token = 0;
        CHECK(frame_wait_event(FRAME_EVENT_ORIGIN, 2000, nullptr, 0, &token) == S_OK);
        frame_on_present(token, 0);
    }
    return GetTickCount64() - start;
}

// Presents a frame 130 ms after its start, with 100 ms between vblanks, and returns the milliseconds until
// it flips.
static u64 late_flip() {
    run_frames(2); // in step with the timeline
    FrameToken token = 0;
    CHECK(frame_wait_event(FRAME_EVENT_ORIGIN, 2000, nullptr, 0, &token) == S_OK);
    Sleep(130);
    u64 start = GetTickCount64();
    frame_on_present(token, 0);
    CHECK(frame_wait_event(FRAME_EVENT_FLIP, 2000, nullptr, 0, &token) == S_OK);
    return GetTickCount64() - start;
}

void test_frame_pacing() {
    CHECK(frame_set_interval(2000, 1, 0) == S_OK);
    CHECK(frame_schedule_event(FRAME_EVENT_ORIGIN, 0, nullptr, 0) == S_OK);
    run_frames(100);
    // The frames before a change keep their times: a longer interval doesn't put the next frame off by what
    // they would have taken (1.4 s here), and a shorter one doesn't hurry frames to make up for it.
    CHECK(frame_set_interval(16000, 1, 0) == S_OK);
    CHECK(run_frames(20) < 1000);
    CHECK(frame_set_interval(8000, 1, 0) == S_OK);
    CHECK(run_frames(20) >= 100);

    CHECK(frame_set_interval(100000, 1, 0) == S_OK);
    CHECK(late_flip() < 35); // at once, not at the next vblank

    // Frames presented together show one vblank apart, in order.
    CHECK(frame_set_interval(100000, 3, 0) == S_OK);
    FrameToken tokens[2] = {};
    for (FrameToken& token : tokens)
        CHECK(frame_wait_event(FRAME_EVENT_ORIGIN, 2000, nullptr, 0, &token) == S_OK);
    g_both_shown = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(g_both_shown != nullptr);
    if (!g_both_shown)
        return;
    frame_on_present(tokens[0], 1);
    frame_on_present(tokens[1], 2);
    CHECK(frame_wait_event(FRAME_EVENT_FLIP, 2000, nullptr, 0, &tokens[1]) == S_OK);
    // The flip notification precedes presenter_flip on the scheduler thread.
    DWORD shown = WaitForSingleObject(g_both_shown, 2000);
    CHECK(shown == WAIT_OBJECT_0);
    if (shown != WAIT_OBJECT_0)
        return;
    CloseHandle(g_both_shown);
    CHECK(g_shown[0] == 1 && g_shown[1] == 2);
    CHECK(g_shown_at[1] - g_shown_at[0] > 65);
}
