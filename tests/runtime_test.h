#pragma once

#include "hle/xgameruntime/runtime_api.h"
#include "hle/xgameruntime/task_queue.h"

extern const RuntimeApi g_runtime_api_XTaskQueue;

// Exercise the guest-facing ABI, including slots which aren't contiguous in the method table.
template <typename Fn> static Fn runtime_method(const RuntimeApi& api, u16 slot) {
    for (u32 i = 0; i < api.method_count; ++i) {
        if (api.methods[i].slot == slot)
            return (Fn)api.methods[i].fn;
    }
    return nullptr;
}

template <typename Fn> static Fn xtask_queue(u16 slot) {
    return runtime_method<Fn>(g_runtime_api_XTaskQueue, slot);
}

typedef HRESULT(WINAPI* FnQueueCreate)(RuntimeSelf, u32, u32, TaskQueue**);
typedef bool(WINAPI* FnQueueDispatch)(RuntimeSelf, TaskQueue*, u32, u32);
typedef void(WINAPI* FnQueueClose)(RuntimeSelf, TaskQueue*);
