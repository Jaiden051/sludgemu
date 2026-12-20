#pragma once

#include <windows.h>
#include "common/types.h"

// Private DLL boundary. Neither a native XUserHandle nor a native XAsyncBlock is a guest handle.
// Only a title-authorized provider can supply this table. Selection never retargets a live handle.
struct AccountUser;
enum class AccountCall { Token, TokenWide, Picture, ResolvePrivilege, ResolveIssue, ResolveIssueWide,
                         Add, AddById, SignOut, Security, SecurityWide };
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
    AccountUser* user;
    u64 xuid;
};

struct NetworkHint {
    u32 level, cost, interface_type;
    bool initialized, approaching_limit, over_limit, roaming;
};
using NetworkChanged = void CALLBACK(void*, const NetworkHint*);

// Process-local networking is available without user handles, credentials or a title ID.
using PortChanged = void CALLBACK(void*, u16);
struct LocalNetwork {
    HRESULT (*port)(u16*);
    HRESULT (*watch)(void*, PortChanged*, u64*);
    void (*unwatch)(u64);
    HRESULT (*query)(u32, u64*);
    HRESULT (*set)(u32, u64);
    HRESULT (*statistics)(u32, void*);
    HRESULT (*connectivity)(NetworkHint*);
    HRESULT (*watch_network)(void*, NetworkChanged*, u64*);
    void (*unwatch_network)(u64);
};
using NetworkInit = HRESULT (*)(LocalNetwork*, usize);

struct AccountOperation;
using AccountCompletion = void (*)(void* context, HRESULT status, usize bytes);
enum class SignInStage { Guest, Provider, Initialize, HostTitle, TitleMismatch, User, UserMismatch, Events };
struct HostAccount {
    u64 xuid;
    HRESULT (*state)(AccountUser*, u32*);
    HRESULT (*age)(AccountUser*, u32*);
    HRESULT (*guest)(AccountUser*, bool*);
    HRESULT (*gamertag)(AccountUser*, u32, usize, char*, usize*);
    HRESULT (*privilege)(AccountUser*, u32, u32, bool*, u32*);
    HRESULT (*start)(const AccountRequest&, AccountCompletion, void*, AccountOperation**);
    HRESULT (*result)(AccountOperation*, usize, void*, void**);
    void (*cancel)(AccountOperation*);
    void (*release)(AccountOperation*);
    void (*shutdown)();
    bool (*valid)(AccountUser*);
    HRESULT (*duplicate)(AccountUser*, AccountUser**);
    void (*close)(AccountUser*);
    s32 (*compare)(AccountUser*, AccountUser*);
    HRESULT (*max_users)(u32*);
    HRESULT (*find)(u64, bool by_local_id, AccountUser**);
    HRESULT (*id)(AccountUser*, bool local, u64*);
    bool (*store)(AccountUser*);
    bool (*sign_out_present)();
    u64 initial_local_id;
    HRESULT (*deferral)(void**);
    void (*close_deferral)(void*);
    HRESULT (*verify_certificate)(void*, const void*);
    SignInStage stage; // failure context only; the HRESULT alone does not identify the failing API
    HRESULT (*sandbox)(usize, char*, usize*);
};
using AccountChange = void (*)(u64 local_id, u32 event);
using AccountSignIn = HRESULT (*)(u32 title_id, HostAccount* account, usize size, AccountChange change, u64 selected);
