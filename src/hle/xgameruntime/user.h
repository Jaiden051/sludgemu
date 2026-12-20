#pragma once

#include "hle/xgameruntime/host_account.h"

extern HostAccount g_host_account;
HRESULT xuser_sign_in(const wchar_t* exe_dir, const char* title_id);
void xuser_notify_change(u32 event);

// Stable ID for the offline profile only. Native sign-in uses the account's own XUID.
// The value is the one other compatibility layers use: titles keep saves per user ID (and may store it
// in them), so saves move between layers unchanged.
#define LOCAL_USER_XUID 0x0009000000000001ull

inline u64 xuser_session_id() {
    return g_host_account.xuid ? g_host_account.xuid : LOCAL_USER_XUID;
}

bool xuser_is_local(const void* user);
