// Console CPU instructions on hosts without them: CLZERO, MONITORX, MWAITX and SSE4a's EXTRQ and
// INSERTQ (all AMD only), and CLWB (also missing on older Intel CPUs).
//
// EXTRQ and INSERTQ extract or insert a bit field in the low 64 bits of an XMM register. Compilers
// emit them for packing (half floats, for one). Immediate forms (6-7 bytes) are patched in place on
// first use with a call to a near-RIP native stub; shorter register forms fall back to emulating the
// instruction in the exception context.
//
// MONITORX/MWAITX wait for a store to a watched address, but may also return early for any reason,
// so callers always re-check what they wait for. A MONITORX becomes a no-op and an MWAITX a PAUSE:
// an early return every time, which turns the wait into a polite spin. Those are patched in place
// on first use, as the replacement is exact.
//
// CLWB writes a cache line back to memory without evicting it. Titles write buffers back line by line
// before the GPU reads them, since the console's GPU doesn't snoop every CPU cache. Here the GPU sees
// title memory coherently or through uploads that read it, so there is nothing to write back. A CLWB is
// patched in place on first use, as the loops around it would trap once per line: its opcode byte
// becomes 1F, which makes it NOP Ev with the same prefixes and operand. The length stays the same, and
// a single byte can't be seen half written by another thread running the same code.
//
// CLZERO:
//
// CLZERO (AMD only) zeroes the 64-byte cache line rAX points into. Titles clear large structures
// with loops around it, one line per iteration, e.g.:
//
//     L: clzero                        L: mov rax, rP
//        add rax, 64                      add rP, 64
//        cmp rax, rEnd                    clzero
//        jb  L                            cmp rP, rEnd
//                                         jb  L
//
// Trapping once per line would cost an exception per 64 bytes. Canonical 12-byte Pattern-1 loops
// (`clzero; add rax, 64; cmp rax, rEnd; jb -12`) are patched in place on first use with a call to a
// near-RIP native loop stub (exact register/flag/fault semantics, zero subsequent #UD traps). Other
// CLZERO forms and loops fall back to the handler, which runs the loop to its exit in page-ordered
// memset slices inside one SEH frame and chains consecutive loops within one #UD exception.

#include "core/cpu_compat.h"

#include <windows.h>
#include <intrin.h>
#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "common/thread_slot.h"
#include "core/clzero_emu.h"
#include "core/cpu_patch.h"
#include "loader/loader.h"

static volatile long g_reported = 0;
static volatile long g_reported_sse4a = 0;
static volatile LONG64 g_sse4a_traps = 0;
static volatile long g_sse4a_patched = 0;
static volatile long g_clzero_patched = 0;
static bool g_emulate_clzero = false;
static bool g_emulate_sse4a = false;
static bool g_patch_monitorx = false;
static bool g_patch_clwb = false;
static volatile long g_reported_clwb = 0;
static SRWLOCK g_patch_lock = SRWLOCK_INIT;
static CpuPatchState g_patch_state = {};

// Host CPUID: CLZERO is extended leaf 0x80000008 EBX bit 0, MONITORX/MWAITX leaf 0x80000001 ECX bit 29.
static bool host_has_clzero() {
    int r[4];
    __cpuid(r, 0x80000000);
    if ((u32)r[0] < 0x80000008u)
        return false;
    __cpuid(r, 0x80000008);
    return (r[1] & 1) != 0;
}

// SSE4a: extended leaf 0x80000001 ECX bit 6.
static bool host_has_sse4a() {
    int r[4];
    __cpuid(r, 0x80000000);
    if ((u32)r[0] < 0x80000001u)
        return false;
    __cpuid(r, 0x80000001);
    return (r[2] & (1 << 6)) != 0;
}

static bool host_has_monitorx() {
    int r[4];
    __cpuid(r, 0x80000000);
    if ((u32)r[0] < 0x80000001u)
        return false;
    __cpuid(r, 0x80000001);
    return (r[2] & (1 << 29)) != 0;
}

// CLWB: leaf 7 subleaf 0 EBX bit 24.
static bool host_has_clwb() {
    int r[4];
    __cpuid(r, 0);
    if ((u32)r[0] < 7)
        return false;
    __cpuidex(r, 7, 0);
    return (r[1] & (1 << 24)) != 0;
}

// Emulates from the faulting CLZERO until the loop (and any immediately chained CLZERO loops) exits.
static LONG run_clzero_loop(EXCEPTION_POINTERS* ep, const PeImage* image) {
    u64 fault_addr = 0;
    if (cpu_emulate_clzero(ep->ContextRecord, image->base, image->size, &fault_addr))
        return EXCEPTION_CONTINUE_EXECUTION;
    // Report what the console would: a write fault at the instruction.
    EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    rec->ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
    rec->ExceptionAddress = (void*)ep->ContextRecord->Rip;
    rec->NumberParameters = 2;
    rec->ExceptionInformation[0] = 1;
    rec->ExceptionInformation[1] = (ULONG_PTR)fault_addr;
    return EXCEPTION_CONTINUE_SEARCH;
}

// --- SSE4a ---------------------------------------------------------------------------------------------

// Bits [len-1:0]; a length of 0 means all 64.
static u64 field_mask(u32 len) {
    return len == 0 || len >= 64 ? ~0ull : (1ull << len) - 1;
}

// EXTRQ   66 [REX] 0F 78 /0 ib ib    dst = dst >> idx, masked to len bits
//         66 [REX] 0F 79 /r          the same with len and idx in bits 5:0 and 13:8 of src
// INSERTQ F2 [REX] 0F 78 /r ib ib    the low len bits of src replace bits idx.. of dst
//         F2 [REX] 0F 79 /r          the same with len and idx in bits 69:64 and 77:72 of src
// Register operands only (mod = 3). Both leave the upper half of dst undefined; it is kept. Returns
// the instruction's length, or 0 if `ip` holds neither.
static u32 emulate_sse4a(const u8* ip, const u8* end, CONTEXT* ctx) {
    if (ip + 4 > end)
        return 0;
    u8 prefix = ip[0];
    if (prefix != 0x66 && prefix != 0xf2)
        return 0;
    u32 at = 1;
    u8 rex = 0;
    if ((ip[at] & 0xf0) == 0x40)
        rex = ip[at++];
    if (ip + at + 3 > end || ip[at] != 0x0f || (ip[at + 1] != 0x78 && ip[at + 1] != 0x79))
        return 0;
    bool immediate = ip[at + 1] == 0x78;
    u8 modrm = ip[at + 2];
    at += 3;
    if ((modrm >> 6) != 3)
        return 0;
    u32 reg = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0);
    u32 rm = (modrm & 7) | ((rex & 1) ? 8 : 0);
    u32 len = 0, idx = 0; // from the immediate here, or from the source register below
    if (immediate) {
        if (ip + at + 2 > end)
            return 0;
        len = ip[at] & 63;
        idx = ip[at + 1] & 63;
        at += 2;
    }
    M128A* xmm = &ctx->Xmm0;
    if (prefix == 0x66) { // EXTRQ: the destination is the r/m register (and the source, for the reg form)
        if (immediate && ((modrm >> 3) & 7) != 0)
            return 0;
        M128A& dst = xmm[immediate ? rm : reg];
        if (!immediate) {
            len = xmm[rm].Low & 63;
            idx = (xmm[rm].Low >> 8) & 63;
        }
        dst.Low = (dst.Low >> idx) & field_mask(len);
    } else { // INSERTQ: destination reg, source rm
        M128A& dst = xmm[reg];
        const M128A& src = xmm[rm];
        if (!immediate) {
            len = (u32)src.High & 63;
            idx = (u32)(src.High >> 8) & 63;
        }
        u64 mask = field_mask(len) << idx;
        dst.Low = (dst.Low & ~mask) | ((src.Low << idx) & mask);
    }
    return at;
}

// Patches an immediate-form SSE4a EXTRQ/INSERTQ at `ip` in place with a call to a near-RIP native
// stub (or detects another thread already patched it). Returns true if execution should resume at `ip`.
static bool patch_sse4a_imm(u8* ip, const PeImage* image) {
    AcquireSRWLockExclusive(&g_patch_lock);
    if (cpu_patch_site_known(&g_patch_state, ip) && ip[0] == 0xe8) {
        ReleaseSRWLockExclusive(&g_patch_lock);
        return true;
    }
    CpuPatchSse4aImm op = {};
    bool ok = false;
    if (cpu_patch_decode_sse4a_imm(ip, image->base + image->size, &op) &&
        g_patch_state.site_count < CPU_PATCH_SITES_LIMIT) {
        u8 stub[128];
        u32 stub_len = cpu_patch_emit_sse4a_stub(op, g_patch_state.use_avx, stub, sizeof(stub));
        const u8* target = stub_len ? cpu_patch_alloc_near(&g_patch_state, ip, stub, stub_len) : nullptr;
        if (target && cpu_patch_write_call(ip, op.insn_len, target)) {
            cpu_patch_site_record(&g_patch_state, ip);
            InterlockedIncrement(&g_sse4a_patched);
            if (!InterlockedExchange(&g_reported_sse4a, 1))
                LOG_I("cpu", "host CPU lacks SSE4a: patching it in place (%s), first at %s+0x%x",
                      g_patch_state.use_avx ? "AVX" : "SSE2", image->name, image->rva_of(ip));
            ok = true;
        }
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
    return ok;
}

// Patches a canonical 12-byte Pattern-1 CLZERO loop at `ip` in place with a call to a near-RIP native
// loop stub (or detects another thread already patched it). Returns true if execution should resume at `ip`.
static bool patch_clzero_pat1(u8* ip, const PeImage* image) {
    AcquireSRWLockExclusive(&g_patch_lock);
    if (cpu_patch_site_known(&g_patch_state, ip) && ip[0] == 0xe8) {
        ReleaseSRWLockExclusive(&g_patch_lock);
        return true;
    }
    CpuPatchClzeroPat1 op = {};
    bool ok = false;
    if (cpu_patch_decode_clzero_pat1(ip, image->base + image->size, &op) &&
        g_patch_state.site_count < CPU_PATCH_SITES_LIMIT) {
        u8 stub[128];
        u32 stub_len = cpu_patch_emit_clzero_pat1_stub(op, g_patch_state.use_avx, stub, sizeof(stub));
        const u8* target = stub_len ? cpu_patch_alloc_near(&g_patch_state, ip, stub, stub_len) : nullptr;
        if (target && cpu_patch_write_call(ip, op.insn_len, target)) {
            cpu_patch_site_record(&g_patch_state, ip);
            InterlockedIncrement(&g_clzero_patched);
            if (!InterlockedExchange(&g_reported, 1))
                LOG_I("cpu", "host CPU lacks CLZERO: patching loops in place (%s), first at %s+0x%x",
                      g_patch_state.use_avx ? "AVX" : "GPR", image->name, image->rva_of(ip));
            ok = true;
        }
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
    return ok;
}

// MONITORX (0F 01 FA) becomes a 3-byte NOP, MWAITX (0F 01 FB) a PAUSE and a NOP.
static const u8 k_monitorx_patch[3] = {0x0f, 0x1f, 0x00};
static const u8 k_mwaitx_patch[3] = {0xf3, 0x90, 0x90};

// Rewrites the instruction at `ip` (or finds another thread already did) and resumes there.
static LONG patch_wait_instruction(u8* ip) {
    AcquireSRWLockExclusive(&g_patch_lock);
    bool ok = true;
    if (ip[0] == 0x0f && ip[1] == 0x01 && (ip[2] == 0xfa || ip[2] == 0xfb)) {
        const u8* patch = ip[2] == 0xfa ? k_monitorx_patch : k_mwaitx_patch;
        DWORD old;
        ok = VirtualProtect(ip, 3, PAGE_EXECUTE_READWRITE, &old) != 0;
        if (ok) {
            memcpy(ip, patch, 3);
            VirtualProtect(ip, 3, old, &old);
            FlushInstructionCache(GetCurrentProcess(), ip, 3);
        }
    } else {
        ok = memcmp(ip, k_monitorx_patch, 3) == 0 || memcmp(ip, k_mwaitx_patch, 3) == 0;
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
    return ok ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH; // resumes on the replacement
}

// The opcode byte of the CLWB at `ip`, or nullptr if there is none before `end`: AE, or 1F once patched.
static u8* clwb_opcode(u8* ip, const u8* end) {
    // Legacy prefixes (segment and address size overrides may come with it), then REX, then 0F AE.
    bool operand_size = false;
    u8* p = ip;
    for (; p < end && p - ip < 14; p++) {
        if (*p == 0x66)
            operand_size = true;
        else if (*p != 0x67 && *p != 0x26 && *p != 0x2e && *p != 0x36 && *p != 0x3e && *p != 0x64 &&
                 *p != 0x65)
            break;
    }
    if (p < end && (*p & 0xf0) == 0x40)
        p++;
    if (!operand_size || end - p < 3 || p[0] != 0x0f || (p[1] != 0xae && p[1] != 0x1f))
        return nullptr;
    u8 modrm = p[2];
    if (modrm >> 6 == 3 || (modrm >> 3 & 7) != 6)
        return nullptr; // other members of the group (CLFLUSHOPT is /7, TPAUSE a register form)
    return p + 1;
}

// Turns the CLWB at `ip` into a NOP (or finds another thread already did); whether it's one now.
static bool patch_clwb(u8* ip, const PeImage* image) {
    AcquireSRWLockExclusive(&g_patch_lock);
    u8* opcode = clwb_opcode(ip, image->base + image->size);
    bool ok = opcode != nullptr;
    if (opcode && *opcode == 0xae) {
        DWORD old;
        ok = VirtualProtect(opcode, 1, PAGE_EXECUTE_READWRITE, &old) != 0;
        if (ok) {
            *(volatile u8*)opcode = 0x1f;
            VirtualProtect(opcode, 1, old, &old);
            FlushInstructionCache(GetCurrentProcess(), opcode, 1);
            if (!InterlockedExchange(&g_reported_clwb, 1))
                LOG_I("cpu", "host CPU lacks CLWB: patching it to NOP, first at %s+0x%x", image->name,
                      image->rva_of(ip));
        }
    }
    ReleaseSRWLockExclusive(&g_patch_lock);
    return ok;
}

// A #UD at a site another thread patched meanwhile: this thread read the old instruction, which then
// changed to 0x06 or the call under it, so nothing below recognized it. The patching thread holds the lock
// from its 0x06 until it records the site: once the lock is free, the call is there to run.
static bool patched_meanwhile(const u8* ip) {
    AcquireSRWLockShared(&g_patch_lock);
    bool known = cpu_patch_site_known(&g_patch_state, ip);
    ReleaseSRWLockShared(&g_patch_lock);
    return known;
}

static LONG CALLBACK compat_handler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    // Only title code: its bytes are mapped and readable, and nothing else is built for the console.
    u8* ip = (u8*)ep->ContextRecord->Rip;
    const PeImage* image = g_loader.find_containing(ip);
    if (!image || ip + 3 > image->base + image->size)
        return EXCEPTION_CONTINUE_SEARCH;
    // Another thread may be mid-patch (0x06) or have just published call rel32 (0xE8) while we trapped.
    if (ip[0] == 0x06 || ip[0] == 0xe8) {
        AcquireSRWLockExclusive(&g_patch_lock);
        bool patched = cpu_patch_site_known(&g_patch_state, ip) && ip[0] == 0xe8;
        ReleaseSRWLockExclusive(&g_patch_lock);
        if (patched)
            return EXCEPTION_CONTINUE_EXECUTION; // resumes on the patched call rel32
    }
    if (g_emulate_sse4a) {
        if ((ip[0] == 0x66 || ip[0] == 0xf2) && patch_sse4a_imm(ip, image))
            return EXCEPTION_CONTINUE_EXECUTION; // resumes on the patched call rel32
        if (u32 length = emulate_sse4a(ip, image->base + image->size, ep->ContextRecord)) {
            LONG64 traps = InterlockedIncrement64(&g_sse4a_traps);
            if (!InterlockedExchange(&g_reported_sse4a, 1))
                LOG_I("cpu", "host CPU lacks SSE4a: emulating it, first at %s+0x%x", image->name,
                      image->rva_of(ip));
            if ((traps & (traps - 1)) == 0 && traps >= 4096) // how hot it is, at powers of two
                LOG_I("cpu", "%lld SSE4a instructions emulated so far", traps);
            ep->ContextRecord->Rip += length;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (g_emulate_clzero && clzero_is_op(ip)) {
        if (patch_clzero_pat1(ip, image))
            return EXCEPTION_CONTINUE_EXECUTION; // resumes on the patched call rel32
        if (!InterlockedExchange(&g_reported, 1))
            LOG_I("cpu", "host CPU lacks CLZERO: emulating it, first at %s+0x%x", image->name,
                  image->rva_of(ip));
        return run_clzero_loop(ep, image);
    }
    if (g_patch_clwb && patch_clwb(ip, image))
        return EXCEPTION_CONTINUE_EXECUTION; // resumes on the NOP
    if (g_patch_monitorx && patch_wait_instruction(ip) == EXCEPTION_CONTINUE_EXECUTION)
        return EXCEPTION_CONTINUE_EXECUTION;
    return patched_meanwhile(ip) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

void cpu_compat_init() {
    g_emulate_clzero = !host_has_clzero();
    g_patch_monitorx = !host_has_monitorx();
    g_emulate_sse4a = !host_has_sse4a();
    g_patch_clwb = !host_has_clwb();
    // The SSE2/GPR stub shapes: they match the legacy-SSE instructions they replace (a VEX.256 reload
    // would dirty the upper YMM state around title SSE code) and have unwind data (cpu_patch_stub_unwind).
    g_patch_state.use_avx = false;
    if (!g_emulate_clzero && !g_patch_monitorx && !g_emulate_sse4a && !g_patch_clwb)
        return;
    LOG_I("cpu", "host CPU lacks%s%s%s%s; handling them for console code", g_emulate_clzero ? " CLZERO" : "",
          g_patch_monitorx ? " MONITORX/MWAITX" : "", g_emulate_sse4a ? " SSE4a" : "",
          g_patch_clwb ? " CLWB" : "");
    if (!AddVectoredExceptionHandler(1, compat_handler))
        LOG_E("cpu", "could not install the CPU compatibility handler");
}

// --- hybrid CPU selective P-core steering -------------------------------------------------------------

#define MAX_PCORE_SETS 64u

static ULONG g_pcore_ids[MAX_PCORE_SETS];
static u32 g_pcore_count = 0;
static ThreadSlot g_pcore_steered; // set once a thread was considered
static volatile long g_pcore_budget = 0;

void cpu_hybrid_init() {
    ULONG len = 0;
    GetSystemCpuSetInformation(nullptr, 0, &len, GetCurrentProcess(), 0);
    if (!len)
        return;
    u8* buf = (u8*)malloc(len);
    if (!buf)
        return;
    if (!GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf, len, &len, GetCurrentProcess(), 0)) {
        free(buf);
        return;
    }
    u8 min_eff = 255, max_eff = 0;
    u32 total = 0;
    for (ULONG off = 0; off + sizeof(ULONG) <= len;) {
        const SYSTEM_CPU_SET_INFORMATION* e = (const SYSTEM_CPU_SET_INFORMATION*)(buf + off);
        if (!e->Size || off + e->Size > len)
            break;
        if (e->Type == CpuSetInformation) {
            u8 eff = e->CpuSet.EfficiencyClass;
            if (eff < min_eff)
                min_eff = eff;
            if (eff > max_eff)
                max_eff = eff;
            total++;
        }
        off += e->Size;
    }
    if (total == 0 || min_eff == max_eff) {
        free(buf);
        return;
    }
    u32 count = 0;
    for (ULONG off = 0; off + sizeof(ULONG) <= len;) {
        const SYSTEM_CPU_SET_INFORMATION* e = (const SYSTEM_CPU_SET_INFORMATION*)(buf + off);
        if (!e->Size || off + e->Size > len)
            break;
        if (e->Type == CpuSetInformation && e->CpuSet.EfficiencyClass == max_eff && count < MAX_PCORE_SETS)
            g_pcore_ids[count++] = e->CpuSet.Id;
        off += e->Size;
    }
    free(buf);
    if (count < 4)
        return;
    g_pcore_steered.init();
    g_pcore_budget = (long)(count > 2 ? count - 2 : count);
    g_pcore_count = count;
    LOG_I("cpu",
          "hybrid CPU detected: %u P-core logical processors of %u total (steering up to %ld render threads)",
          g_pcore_count, total, g_pcore_budget);
}

void cpu_steer_render_thread() {
    if (!g_pcore_count || g_pcore_steered.get())
        return;
    g_pcore_steered.set(1);
    long rem = InterlockedDecrement(&g_pcore_budget);
    if (rem < 0)
        return;
    if (SetThreadSelectedCpuSets(GetCurrentThread(), g_pcore_ids, g_pcore_count)) {
        LOG_I("cpu", "steered render thread %lu onto %u P-core sets (%ld budget left)",
              (unsigned long)GetCurrentThreadId(), g_pcore_count, rem);
    }
}

int cpu_begin_work_for(int priority) {
    HANDLE self = GetCurrentThread();
    int own = GetThreadPriority(self);
    if (own == THREAD_PRIORITY_ERROR_RETURN)
        own = THREAD_PRIORITY_NORMAL;
    if (priority > own && !SetThreadPriority(self, priority))
        LOG_W_ONCE("cpu", "cannot raise the priority of a thread others wait for (%lu)", GetLastError());
    if (g_pcore_count)
        SetThreadSelectedCpuSets(self, g_pcore_ids, g_pcore_count);
    return own;
}

void cpu_end_work_for(int own_priority) {
    HANDLE self = GetCurrentThread();
    if (g_pcore_count)
        SetThreadSelectedCpuSets(self, nullptr, 0);
    if (!SetThreadPriority(self, own_priority))
        LOG_W_ONCE("cpu", "cannot restore the priority of a thread others waited for (%lu)", GetLastError());
}
