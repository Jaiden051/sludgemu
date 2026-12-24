// VirtualAlloc / VirtualFree as seen by the title. On console these accept graphics page
// protections and console allocation types, and must interoperate with XMem ranges.

#include <windows.h>

#include "common/log.h"
#include "core/memory.h"
#include "core/title.h"
#include "hle/kernel/overrides.h"
#include "hle/xmem/xmem.h"
#include "hle/xmem/xmem_defs.h"

static bool is_console_specific(DWORD type, DWORD protect) {
    return (type & (XMEM_TYPE_2MB_PAGES | XMEM_TYPE_PHYSICAL)) || (protect & XMEM_PROT_GRAPHICS_MASK);
}

static LPVOID WINAPI hk_VirtualAlloc(LPVOID base, SIZE_T size, DWORD type, DWORD protect) {
    if (is_console_specific(type, protect) || (base && mem_is_tracked(base)))
        return xmem_virtual_alloc(base, size, type, XMEMF_CPU, protect);
    return VirtualAlloc(base, size, type, protect);
}

static BOOL WINAPI hk_VirtualFree(LPVOID base, SIZE_T size, DWORD type) {
    if (base && mem_is_tracked(base)) {
        MemRange r;
        bool placeholder = mem_query_range(base, &r) && (r.flags & MEM_RANGE_PLACEHOLDER);
        if ((type & MEM_PRESERVE_PLACEHOLDER) && placeholder) {
            // Splitting a placeholder: our placeholder ranges split per page when mapped.
            return TRUE;
        }
        if (type & MEM_RELEASE) {
            bool ok = mem_release(base);
            LOG_D("kernel", "VirtualFree(%p, MEM_RELEASE) on tracked range -> %d", base, ok);
            return ok;
        }
        if (placeholder) {
            LOG_W("kernel", "VirtualFree(%p, 0x%llx, 0x%lx) on a physical-mapping range ignored", base,
                  (u64)size, type);
            return TRUE;
        }
        if ((type & MEM_DECOMMIT) && (r.flags & MEM_RANGE_SECTION)) {
            // Section memory can't be decommitted; the title won't touch it again until it commits it.
            LOG_W_ONCE("kernel", "decommitting GPU memory keeps it committed (first at %p, 0x%llx bytes)",
                       base, (u64)size);
            return TRUE;
        }
        if ((type & MEM_DECOMMIT) && !placeholder)
            return mem_decommit_virtual(base, size) ? TRUE : FALSE;
    }
    return VirtualFree(base, size, type);
}

// Whether [addr, addr + size) is all page frames mapped with `protect` already. They show through many views,
// some still to be made, which no single Win32 call covers. What ranges were mapped with is all this knows,
// so it is only asked for titles that set the protection of whole ranges and don't change it for a while.
static bool frames_have_protection(const u8* addr, u64 size, DWORD protect) {
    MemRange r;
    for (const u8* p = addr; p < addr + size; p = r.base + r.size)
        if (!mem_query_range(p, &r) || !(r.flags & (MEM_RANGE_PLACEHOLDER | MEM_RANGE_SHIFTED)) ||
            r.protect != protect)
            return false;
    return true;
}

static BOOL WINAPI hk_VirtualProtect(LPVOID addr, SIZE_T size, DWORD new_protect, PDWORD old_protect) {
    if (g_title.xbox_one && size && old_protect &&
        frames_have_protection((const u8*)addr, size, new_protect)) {
        *old_protect = new_protect;
        return TRUE;
    }
    if (addr && mem_is_tracked(addr))
        mem_note_custom_protect(addr);
    return VirtualProtect(addr, size, new_protect, old_protect);
}

// The 32-bit address space a fission app runs an earlier console's title in: private memory below, and above
// it three windows on the same physical memory. The last one starts a page (4 KiB) into it, like that
// console's.
#define GUEST_BASE     GiB(4)
#define GUEST_PHYSICAL MiB(512)
#define GUEST_WINDOW_A (GUEST_BASE + 0xA0000000ull)
#define GUEST_WINDOW_C (GUEST_BASE + 0xC0000000ull)
#define GUEST_WINDOW_E (GUEST_BASE + 0xE0000000ull)
#define GUEST_FRAMES   (GUEST_PHYSICAL / MEM_PAGE_SIZE)

static u64 g_guest_frames[GUEST_FRAMES];

bool reserve_32bit_space() {
    MemAddressLimits windows = {GUEST_WINDOW_A, GUEST_WINDOW_E - 1, 0};
    return VirtualAlloc((void*)GUEST_BASE, GUEST_WINDOW_A - GUEST_BASE, MEM_RESERVE, PAGE_NOACCESS) &&
           mem_physical_alloc(GUEST_FRAMES, g_guest_frames) &&
           mem_reserve_placeholder(2 * GUEST_PHYSICAL, windows, MEM_RANGE_CPU_ACCESS, PAGE_READWRITE, 0) &&
           mem_map_physical((void*)GUEST_WINDOW_A, GUEST_FRAMES, g_guest_frames) &&
           mem_map_physical((void*)GUEST_WINDOW_C, GUEST_FRAMES, g_guest_frames) &&
           mem_map_shifted((void*)GUEST_WINDOW_E, (void*)(GUEST_WINDOW_A + KiB(4)), GUEST_PHYSICAL - KiB(4));
}

// `high` is the upper half of the space's address. Gives the frames of the physical memory.
static LONG WINAPI NtEnable32BitProcess(HANDLE process, ULONG high, u64* frames) {
    if ((u64)high << 32 != GUEST_BASE || !g_guest_frames[0]) {
        LOG_E("kernel", "NtEnable32BitProcess(0x%lx): no such address space is reserved", high);
        return (LONG)0xC0000018; // STATUS_CONFLICTING_ADDRESSES
    }
    memcpy(frames, g_guest_frames, sizeof(g_guest_frames));
    return 0;
}

const HleExport g_memory_overrides[] = {
    HLE_EXPORT(NtEnable32BitProcess),
    HLE_EXPORT_AS(hk_VirtualAlloc, "VirtualAlloc"),
    HLE_EXPORT_AS(hk_VirtualFree, "VirtualFree"),
    HLE_EXPORT_AS(hk_VirtualProtect, "VirtualProtect"),
};
const u32 g_memory_override_count = ARRAY_COUNT(g_memory_overrides);
