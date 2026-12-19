#pragma once

// Small functions of machine code with their stores patched (core/store_patch), for tests of stores sent
// around a write watch: compiled code can't be patched reliably, since what the compiler emits for a store
// isn't ours to choose.

#include <windows.h>
#include <string.h>

#include "common/types.h"
#include "core/store_patch.h"

struct PatchedStores {
    void (*store32)(void* at, u32 value); // mov [rcx], edx ; ret
    u8 (*dec_is_zero)(void* at);          // lock dec dword [rcx] ; setz al ; ret (the flags are the store's)
    u8 (*dec_branch)(void* at);           // lock dec dword [rcx] ; jz ... : 1 if it reached zero
    void (*or8)(void* at);                // or byte [rcx], 1 ; ret
    void (*store_pair)(void* at, u64 value);  // mov [rcx], rdx ; mov [rcx+8], rdx ; ret
    u32 (*exchange_add)(void* at, u32 value); // lock xadd [rcx], edx ; mov eax, edx ; ret
    void (*copy32)(void* at,
                   const void* from); // vmovups ymm0, [rdx] ; vmovdqu [rcx], ymm0 ; vzeroupper ; ret
    void (*copy16)(void* at, const void* from); // movups xmm0, [rdx] ; movups [rcx], xmm0 ; ret
    bool ok;
};

static inline PatchedStores patched_stores_make() {
    static const u8 code[] = {
        /* 0x00 */ 0x89,
        0x11,
        0xC3,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        /* 0x08 */ 0xF0,
        0xFF,
        0x09,
        0x0F,
        0x94,
        0xC0,
        0xC3,
        0xCC,
        /* 0x10 */ 0xF0,
        0xFF,
        0x09,
        0x74,
        0x03,
        0xB0,
        0x00,
        0xC3,
        0xB0,
        0x01,
        0xC3,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        /* 0x20 */ 0x80,
        0x09,
        0x01,
        0xC3,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        /* 0x28 */ 0x48,
        0x89,
        0x11,
        0x48,
        0x89,
        0x51,
        0x08,
        0xC3,
        /* 0x30 */ 0xF0,
        0x0F,
        0xC1,
        0x11,
        0x89,
        0xD0,
        0xC3,
        0xCC,
        /* 0x38 */ 0xC5,
        0xFC,
        0x10,
        0x02,
        0xC5,
        0xFE,
        0x7F,
        0x01,
        0xC5,
        0xF8,
        0x77,
        0xC3,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        /* 0x48 */ 0x0F,
        0x10,
        0x02,
        0x0F,
        0x11,
        0x01,
        0xC3,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
        0xCC,
    };
    PatchedStores p = {};
    u8* m = (u8*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!m)
        return p;
    memcpy(m, code, sizeof(code));
    p.ok = store_patch_test_site(m + 0x00, m + 0x00, 8) && store_patch_test_site(m + 0x08, m + 0x08, 8) &&
           store_patch_test_site(m + 0x10, m + 0x10, 16) && store_patch_test_site(m + 0x20, m + 0x20, 8) &&
           store_patch_test_site(m + 0x28, m + 0x28, 8) && store_patch_test_site(m + 0x30, m + 0x30, 8) &&
           store_patch_test_site(m + 0x3C, m + 0x38, 16) && store_patch_test_site(m + 0x4B, m + 0x48, 16);
    p.store32 = (void (*)(void*, u32))(void*)(m + 0x00);
    p.dec_is_zero = (u8 (*)(void*))(void*)(m + 0x08);
    p.dec_branch = (u8 (*)(void*))(void*)(m + 0x10);
    p.or8 = (void (*)(void*))(void*)(m + 0x20);
    p.store_pair = (void (*)(void*, u64))(void*)(m + 0x28);
    p.exchange_add = (u32 (*)(void*, u32))(void*)(m + 0x30);
    p.copy32 = (void (*)(void*, const void*))(void*)(m + 0x38);
    p.copy16 = (void (*)(void*, const void*))(void*)(m + 0x48);
    return p;
}
