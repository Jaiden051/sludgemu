#pragma once

#include <windows.h>

#include "common/types.h"

struct ConsoleCommandQueue;
struct ConsoleFence;
struct ListRecording;

// Queue calls held to be prepared together.
//
// A console queue call costs its caller next to nothing, so titles make many in a row: a frame's work in a
// dozen or more submissions, each followed by a signal. Ours look for descriptors, textures and pages the CPU
// wrote before every one. The calls of a group are held as they are made, and once the title goes on to
// something else, what all of them need is brought up to date once and they run in the order they were made,
// across all queues. The GPU reads memory when the work runs, on console too, so work run a little later
// sees nothing it couldn't have seen there.
//
// A group runs when it is full, when something has to come after it (submit_group_finish), or when no call
// followed the last one for a moment: the title may be waiting for the work, or for a signal in it.

enum QueueCallKind : u8 {
    QUEUE_CALL_EXECUTE,
    QUEUE_CALL_SIGNAL,
    QUEUE_CALL_WAIT,
};

#define QUEUE_CALL_LISTS 32u // lists per call held (one with more takes several, in order)

struct QueueCall {
    QueueCallKind kind;
    u32 count;                  // EXECUTE: lists
    int priority;               // EXECUTE: the calling thread's
    ConsoleCommandQueue* queue; // referenced
    ConsoleFence* fence;        // SIGNAL / WAIT: referenced
    u64 value;
    ListRecording* lists[QUEUE_CALL_LISTS]; // EXECUTE: referenced
};

#define SUBMIT_GROUP_CALLS 64u

typedef void (*SubmitGroupRun)(QueueCall* calls, u32 count);

// `run` gets the calls of each group, in order and one group at a time, on the thread that ended the group.
void submit_group_init(SubmitGroupRun run);

// Holds a call. Takes over its references.
void submit_group_hold(const QueueCall& call);

// Returns once every call held before has run.
void submit_group_finish();
