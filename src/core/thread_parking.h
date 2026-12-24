#pragma once

#include <windows.h>

#include "common/types.h"

// Titles that share processors among threads by priority alone: on the console a thread with less priority
// than another that is ready on its processor never runs, once the title has turned off the system's relief
// for starved threads. Windows can't: it runs such a thread every few seconds, and may run one that starved
// for long ahead of the thread that raises its priority. A title that has each processor always busy counts
// on threads of the lowest priority not running at all, so those are stopped until they get another.

typedef LONG (*SetPriorityFn)(HANDLE thread, LONG priority); // returns a status
#define PARKED_PRIORITY 2                                    // and below

// The title turned the relief off: from now on thread_set_priority parks threads.
void thread_parking_enable(SetPriorityFn set);

// Sets a thread's priority; false when it's for the caller to do (parking is off, or no thread of ours).
// Any thread may set any other's, or its own: a thread that parks itself returns once it got another
// priority.
bool thread_set_priority(HANDLE thread, LONG priority, LONG* status);

// The priority a parked thread was given, which Windows doesn't know of; false for any other thread.
bool thread_parked_priority(HANDLE thread, LONG* priority);

// While a thread has one it isn't stopped but parks at its end: for our own work in the middle of title code
// (access faults, setting priorities), whose locks the threads that go on need.
class ParkingDelay {
  public:
    ParkingDelay();
    ~ParkingDelay();
    ParkingDelay(const ParkingDelay&) = delete;
    ParkingDelay& operator=(const ParkingDelay&) = delete;

  private:
    struct ParkedThread* m_thread;
};
