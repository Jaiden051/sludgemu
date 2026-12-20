#pragma once

#include <windows.h>
#include "common/types.h"

// Private DLL boundary. Neither a native XUserHandle nor a native XAsyncBlock is a guest handle.
// A session is selected once, before any title code runs, and never swaps accounts in flight.
enum class AccountCall { Token, TokenWide, Picture, ResolvePrivilege, ResolveIssue, ResolveIssueWide };
struct AccountRequest {
    AccountCall call;
    u32 options;
    u32 privilege;
    const void* method;
    const void* url;
    usize header_count;
    const void* headers;
    usize body_size;
    const void* body;
};

struct AccountOperation;
using AccountCompletion = void (*)(void* context, HRESULT status, usize bytes);
struct HostAccount {
    u64 xuid;
    HRESULT (*state)(u32*);
    HRESULT (*age)(u32*);
    HRESULT (*guest)(bool*);
    HRESULT (*gamertag)(u32, usize, char*, usize*);
    HRESULT (*privilege)(u32, u32, bool*, u32*);
    HRESULT (*connectivity)(void*);
    HRESULT (*start)(const AccountRequest&, AccountCompletion, void*, AccountOperation**);
    HRESULT (*result)(AccountOperation*, usize, void*);
    void (*cancel)(AccountOperation*);
    void (*release)(AccountOperation*);
    void (*shutdown)();
};
using AccountChange = void (*)(u32 event);
using AccountSignIn = HRESULT (*)(u32 title_id, HostAccount* account, usize size, AccountChange change);
