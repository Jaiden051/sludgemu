#include "core/store_patch.h"

#include <windows.h>
#include <intrin.h>
#include <stddef.h>
#include <string.h>

#include "common/log.h"
#include "core/memory_internal.h"
#include "core/x86_length.h"

// See store_patch.h. A patched site looks like this (S: a register the store doesn't use):
//
//   site:  jmp thunk ; int3 ...          the store and as many whole instructions after it as 5 bytes take
//
//   thunk: push S ; lea S, [the store's memory operand]
//          push rax ; lahf ; seto al     flags and rax are the title's: kept across the gate
//          push size ; call gate         S: where the store goes; the pushed slot: 1 if it was redirected
//          restore flags, rax
//          the store, through [S]
//          save flags, rax ; if redirected: call end gate ; restore ; pop everything
//          the instructions moved with the store
//          jmp back
//
// The gate for a protected page looks first at what the thread remembers of it (ServeThread), which takes
// a dozen instructions more; only where that doesn't answer is tracking called, with every register saved.
//
// The gate tests one bit (is the page protected by write tracking?) and returns at once if it isn't: that
// path is the cost every execution of a patched store pays, a dozen instructions. The bit may be stale
// either way: a store sent to its own address on a protected page faults as an unpatched one does, and a
// store sent to tracking for an unprotected page is told to go to its own address.

#define ARENA_SIZE     MiB(4)
#define MAX_SITES      16384u // power of two; sites patched or refused, never forgotten
#define NOTE_THRESHOLD 4u     // faults before a site is worth a thunk
#define QUEUE_SIZE     1024u
#define PATCH_BATCH    64u
#define PATCH_BYTES    5u     // jmp rel32
#define MAX_GAP        MiB(1) // between two functions with unwind data: more than that isn't code
#define MAX_MOVED      24u // bytes of instructions a patch may move (the store and up to 4 bytes' worth more)

enum : u8 { SITE_EMPTY = 0, SITE_COUNTING, SITE_QUEUED, SITE_PATCHED, SITE_REFUSED };

enum Refusal : u32 {
    REFUSE_NOT_A_STORE, // not an integer store through a base register
    REFUSE_NO_REGISTER,
    REFUSE_UNMOVABLE, // an instruction after it can't be moved (a call, an indirect jump, undecoded)
    REFUSE_ENTERED,   // something branches into the instructions moved with it
    REFUSE_UNREAD,    // its function has a jump table or code that can't be read
    REFUSE_NO_FUNCTION,
    REFUSE_NO_ROOM,
    REFUSE_COUNT,
};

struct Site {
    volatile LONG64 rip;
    volatile LONG hits;
    volatile LONG state;
};

static struct {
    bool enabled;
    Site* sites;
    u8* arena; // executable, within reach of a rel32 from the title's image
    u32 arena_used;
    u8* begin_gate[16]; // by register S
    u8* end_gate;
    volatile LONG64 queue[QUEUE_SIZE];
    volatile LONG queue_head, queue_tail;
    volatile LONG queued_faults;
    HANDLE wake;
    // ntdll's walk over a process's threads: hands out the thread after `thread` (the first for none).
    LONG(NTAPI* next_thread)(HANDLE process, HANDLE thread, ACCESS_MASK access, ULONG attributes, ULONG flags,
                             HANDLE* next);
    volatile LONG patched, refused;
    StorePatchImageOf image_of;
    // The image whose branch targets are known (one bit per byte of it: something branches there).
    StorePatchImage image;
    volatile LONG64* targets;
    volatile LONG64* replaced; // and its bytes a patch replaced (or is about to)
    u32 unread_functions;      // of it, functions whose code couldn't be read to their end
    volatile LONG refused_why[REFUSE_COUNT];
    SRWLOCK lock; // arena and patching: the worker, and tests
} g_sp = {};

// --- emitting ----------------------------------------------------------------------------------------

struct Emit {
    u8* p;
    u32 n, cap;
    bool ok;
};

static void e1(Emit* e, u8 v) {
    if (e->n < e->cap)
        e->p[e->n++] = v;
    else
        e->ok = false;
}

static void en(Emit* e, const u8* bytes, u32 count) {
    for (u32 i = 0; i < count; i++)
        e1(e, bytes[i]);
}

static void e4(Emit* e, u32 v) {
    en(e, (const u8*)&v, 4);
}

static void e8(Emit* e, u64 v) {
    en(e, (const u8*)&v, 8);
}

#define EB(e, ...)                                                                                           \
    do {                                                                                                     \
        const u8 bytes_[] = {__VA_ARGS__};                                                                   \
        en(e, bytes_, sizeof(bytes_));                                                                       \
    } while (0)

static void e_push(Emit* e, u32 r) {
    if (r >= 8)
        e1(e, 0x41);
    e1(e, (u8)(0x50 + (r & 7)));
}

static void e_pop(Emit* e, u32 r) {
    if (r >= 8)
        e1(e, 0x41);
    e1(e, (u8)(0x58 + (r & 7)));
}

// mov dst, src (64-bit registers)
static void e_mov(Emit* e, u32 dst, u32 src) {
    e1(e, (u8)(0x48 | (src >= 8 ? 4 : 0) | (dst >= 8 ? 1 : 0)));
    e1(e, 0x89);
    e1(e, (u8)(0xC0 | ((src & 7) << 3) | (dst & 7)));
}

// A rel32 call or jump (`op` E8 / E9) to `target` from the address the bytes will run at.
static void e_rel32(Emit* e, u8 op, const u8* at_base, const u8* target) {
    e1(e, op);
    const u8* next = at_base + e->n + 4;
    s64 delta = (s64)(target - next);
    if (delta != (s64)(s32)delta)
        e->ok = false;
    e4(e, (u32)(s32)delta);
}

// vmovdqu between ymm`reg` and [rsp + disp]
static void e_ymm(Emit* e, u32 reg, u32 disp, bool load) {
    e1(e, 0xC5);
    e1(e, (u8)((reg < 8 ? 0x80 : 0) | 0x7E));
    e1(e, load ? 0x6F : 0x7F);
    e1(e, (u8)(0x84 | ((reg & 7) << 3)));
    e1(e, 0x24);
    e4(e, disp);
}

#define YMM_AREA (16u * 32u)

// A call into our own code: the volatile registers are saved around it (rcx and rdx are on the stack
// already), and all vector registers, whose upper halves no calling convention keeps. Leaves rbp as the
// frame: [rbp+8] r11, +16 r10, +24 r9, +32 r8, +40 rax, +48 rdx, +56 rcx, +64 return address.
static void e_save_registers(Emit* e) {
    e_push(e, 0);
    e_push(e, 8);
    e_push(e, 9);
    e_push(e, 10);
    e_push(e, 11);
    EB(e, 0x55);                   // push rbp
    EB(e, 0x48, 0x89, 0xE5);       // mov rbp, rsp
    EB(e, 0x48, 0x83, 0xE4, 0xE0); // and rsp, -32
    EB(e, 0x48, 0x81, 0xEC);       // sub rsp, ymm area + shadow space
    e4(e, YMM_AREA + 32);
    for (u32 r = 0; r < 16; r++)
        e_ymm(e, r, 32 + r * 32, false);
}

static void e_call(Emit* e, const void* function) {
    EB(e, 0x48, 0xB8); // mov rax, function
    e8(e, (u64)function);
    EB(e, 0xFF, 0xD0); // call rax
    for (u32 r = 0; r < 16; r++)
        e_ymm(e, r, 32 + r * 32, true);
    EB(e, 0x48, 0x89, 0xEC); // mov rsp, rbp
    EB(e, 0x5D);             // pop rbp
}

static void e_restore_volatile(Emit* e) {
    e_pop(e, 11);
    e_pop(e, 10);
    e_pop(e, 9);
    e_pop(e, 8);
    e_pop(e, 0);
}

// Forward jumps to one place, not emitted yet.
struct Jumps {
    u32 from[8];
    u32 count;
};

#define CC_E  0x4u
#define CC_NE 0x5u
#define CC_A  0x7u

static void e_jcc(Emit* e, u32 cc, Jumps* to) {
    EB(e, 0x0F, (u8)(0x80 | cc));
    e4(e, 0);
    if (to->count < ARRAY_COUNT(to->from))
        to->from[to->count++] = e->n;
    else
        e->ok = false;
}

static void e_here(Emit* e, const Jumps& jumps) {
    for (u32 i = 0; e->ok && i < jumps.count; i++) {
        u32 distance = e->n - jumps.from[i];
        memcpy(e->p + jumps.from[i] - 4, &distance, 4);
    }
}

// A field of the thread's ServeThread, in rdx: `op` is the instruction up to its ModRM byte's register.
#define THREAD_FIELD(e, field, reg, ...)                                                                     \
    do {                                                                                                     \
        EB(e, __VA_ARGS__, (u8)(0x82 | ((reg) << 3)));                                                       \
        e4(e, (u32)offsetof(ServeThread, field));                                                            \
    } while (0)
// The same of the ServeCacheEntry in rcx.
#define ENTRY_FIELD(e, field, reg, ...)                                                                      \
    EB(e, __VA_ARGS__, (u8)(0x41 | ((reg) << 3)), (u8)offsetof(ServeCacheEntry, field))
#define RAX 0u
#define RCX 1u

// mov rdx, the thread's ServeThread (null if it has none), from where Windows keeps the first thread slots
static void e_thread(Emit* e, u32 thread_slot) {
    EB(e, 0x65, 0x48, 0x8B, 0x14, 0x25); // mov rdx, gs:[...]
    e4(e, 0x1480u + thread_slot * 8);
}

// mov rax, [address]
static void e_load(Emit* e, const volatile void* address) {
    EB(e, 0x48, 0xB8);
    e8(e, (u64)address);
    EB(e, 0x48, 0x8B, 0x00);
}

// --- the gates ---------------------------------------------------------------------------------------

// The title's last error stands: these run in the middle of its code, and reading a thread slot resets it.
static u64 patched_store_begin(u64 address, u32 size) {
    DWORD error = GetLastError();
    u64 to = (u64)tracking_patched_store_begin(address, size);
    SetLastError(error);
    return to;
}

static void patched_store_end() {
    DWORD error = GetLastError();
    tracking_patched_store_end();
    SetLastError(error);
}

static u8* arena_take(u32 size) {
    size = ALIGN_UP(size, 16);
    if (g_sp.arena_used + size > ARENA_SIZE)
        return nullptr;
    u8* p = g_sp.arena + g_sp.arena_used;
    g_sp.arena_used += size;
    return p;
}

// The gate for stores whose address is in register `s`. On entry [rsp+8] is the size; the flags may be
// lost (the thunk saved them in rax, which is kept like every other register). On return `s` is where
// the store goes and [rsp+8] says whether tracking redirected it.
static u8* make_begin_gate(u32 s) {
    u8 code[1024];
    Emit e = {code, 0, sizeof(code), true};
    EB(&e, 0x51, 0x52); // push rcx ; push rdx
    e_mov(&e, 1, s);
    EB(&e, 0x48, 0xC1, 0xE9, 0x1E); // shr rcx, 30
    EB(&e, 0x48, 0x81, 0xF9);       // cmp rcx, tables
    e4(&e, TRACKING_PROTECTED_TABLES);
    EB(&e, 0x73, 0); // jae native
    u32 jae_at = e.n - 1;
    EB(&e, 0x48, 0xBA); // mov rdx, the table of bitmaps
    e8(&e, (u64)tracking_protected_tables());
    EB(&e, 0x48, 0x8B, 0x14, 0xCA); // mov rdx, [rdx + rcx*8]
    EB(&e, 0x48, 0x85, 0xD2);       // test rdx, rdx
    EB(&e, 0x74, 0);                // jz native
    u32 jz_at = e.n - 1;
    e_mov(&e, 1, s);
    EB(&e, 0x48, 0xC1, 0xE9, 0x0C); // shr rcx, 12
    EB(&e, 0x81, 0xE1);             // and ecx, pages of a table - 1
    e4(&e, TRACKING_PROTECTED_TABLE_PAGES - 1);
    EB(&e, 0x48, 0x0F, 0xA3, 0x0A); // bt [rdx], rcx
    EB(&e, 0x72, 0);                // jc slow
    u32 jc_at = e.n - 1;
    u32 native = e.n;
    EB(&e, 0x5A, 0x59);                                           // pop rdx ; pop rcx
    EB(&e, 0x48, 0xC7, 0x44, 0x24, 0x08, 0x00, 0x00, 0x00, 0x00); // mov qword [rsp+8], 0
    EB(&e, 0xC3);
    u32 slow = e.n;
    code[jae_at] = (u8)(native - (jae_at + 1));
    code[jz_at] = (u8)(native - (jz_at + 1));
    code[jc_at] = (u8)(slow - (jc_at + 1));
    // What tracking_patched_store_begin does for a page the thread remembers.
    ServeGateInfo info = tracking_serve_gate_info();
    if (info.thread_slot < TLS_MINIMUM_AVAILABLE) {
        Jumps full = {}, stale = {};
        EB(&e, 0x50); // push rax. Stack: rax, rdx, rcx, return address, the size
        e_thread(&e, info.thread_slot);
        EB(&e, 0x48, 0x85, 0xD2); // test rdx, rdx
        e_jcc(&e, CC_E, &full);
        THREAD_FIELD(&e, active, 7, 0x80); // cmp byte [active], 0
        e1(&e, 0);
        e_jcc(&e, CC_NE, &full);
        e_mov(&e, RAX, s);
        EB(&e, 0x25, 0xFF, 0x0F, 0x00, 0x00); // and eax, 0xFFF
        EB(&e, 0x03, 0x44, 0x24, 0x20);       // add eax, [rsp+32]
        EB(&e, 0x3D, 0x00, 0x10, 0x00, 0x00); // cmp eax, 0x1000
        e_jcc(&e, CC_A, &full);
        // rcx: the page's entry
        static_assert(sizeof(ServeCacheEntry) == 64 && !(SERVE_CACHE & (SERVE_CACHE - 1)) &&
                      SERVE_CACHE <= 128);
        e_mov(&e, RCX, s);
        EB(&e, 0x48, 0xC1, 0xE9, 0x0C);            // shr rcx, 12
        EB(&e, 0x83, 0xE1, (u8)(SERVE_CACHE - 1)); // and ecx, SERVE_CACHE - 1
        EB(&e, 0xC1, 0xE1, 0x06);                  // shl ecx, 6
        EB(&e, 0x48, 0x8D, 0x8C, 0x0A);            // lea rcx, [rdx + rcx + cache]
        e4(&e, (u32)offsetof(ServeThread, cache));
        e_mov(&e, RAX, s);
        EB(&e, 0x48, 0x25, 0x00, 0xF0, 0xFF, 0xFF); // and rax, -0x1000
        ENTRY_FIELD(&e, page, RAX, 0x48, 0x3B);     // cmp rax, [page]
        e_jcc(&e, CC_NE, &full);
        ENTRY_FIELD(&e, token, RAX, 0x48, 0x8B);   // mov rax, [token]
        THREAD_FIELD(&e, flight, RAX, 0x48, 0x89); // mov [flight], rax: see wait_served_stores for its order
        e_load(&e, info.generation);
        ENTRY_FIELD(&e, generation, RAX, 0x48, 0x3B); // cmp rax, [generation]
        e_jcc(&e, CC_NE, &stale);
        THREAD_FIELD(&e, current, RCX, 0x48, 0x89); // mov [current], rcx
        THREAD_FIELD(&e, active, 0, 0xC6);          // mov byte [active], 1
        e1(&e, 1);
        ENTRY_FIELD(&e, to_view, s & 7, (u8)(0x48 | (s >= 8 ? 4 : 0)), 0x03); // add S, [to_view]
        EB(&e, 0x58, 0x5A, 0x59);                                             // pop rax ; pop rdx ; pop rcx
        EB(&e, 0x48, 0xC7, 0x44, 0x24, 0x08, 0x01, 0x00, 0x00, 0x00, 0xC3);   // mov qword [rsp+8], 1 ; ret
        e_here(&e, stale);
        THREAD_FIELD(&e, flight, 0, 0x48, 0xC7); // mov qword [flight], 0
        e4(&e, 0);
        e_here(&e, full);
        EB(&e, 0x58); // pop rax
    }
    e_save_registers(&e);
    e_mov(&e, 1, s);          // rcx: the address
    EB(&e, 0x8B, 0x55, 0x48); // mov edx, [rbp+72]: the size
    e_call(&e, (const void*)&patched_store_begin);
    // rax: where the store goes. Stack: r11, r10, r9, r8, rax, rdx, rcx, return address, the size slot.
    bool is_volatile = s >= 8 && s <= 11;
    u8 saved = (u8)((11 - s) * 8); // where a volatile S was saved
    if (is_volatile)
        EB(&e, 0x48, 0x3B, 0x44, 0x24, saved); // cmp rax, [rsp + saved]
    else
        EB(&e, 0x48, 0x39, (u8)(0xC0 | (s << 3))); // cmp rax, S
    EB(&e, 0x0F, 0x95, 0xC1);                      // setne cl
    EB(&e, 0x0F, 0xB6, 0xC9);                      // movzx ecx, cl
    EB(&e, 0x48, 0x89, 0x4C, 0x24, 0x40);          // mov [rsp+64], rcx: redirected or not
    if (is_volatile)
        EB(&e, 0x48, 0x89, 0x44, 0x24, saved); // mov [rsp + saved], rax
    else
        e_mov(&e, s, 0);
    e_restore_volatile(&e);
    EB(&e, 0x5A, 0x59, 0xC3); // pop rdx ; pop rcx ; ret
    u8* at = e.ok ? arena_take(e.n) : nullptr;
    if (at)
        memcpy(at, code, e.n);
    return at;
}

static u8* make_end_gate() {
    u8 code[1024];
    Emit e = {code, 0, sizeof(code), true};
    EB(&e, 0x51, 0x52); // push rcx ; push rdx
    // What tracking_patched_store_end does for a page reported already (the store was redirected: the thread
    // has its ServeThread).
    ServeGateInfo info = tracking_serve_gate_info();
    if (info.thread_slot < TLS_MINIMUM_AVAILABLE) {
        Jumps full = {};
        EB(&e, 0x50); // push rax
        e_thread(&e, info.thread_slot);
        THREAD_FIELD(&e, current, RCX, 0x48, 0x8B); // mov rcx, [current]
        EB(&e, 0x48, 0x85, 0xC9);                   // test rcx, rcx
        e_jcc(&e, CC_E, &full);
        e_load(&e, info.epoch);
        ENTRY_FIELD(&e, reported, RAX, 0x48, 0x3B); // cmp rax, [reported]
        e_jcc(&e, CC_NE, &full);
        THREAD_FIELD(&e, active, 0, 0xC6); // mov byte [active], 0
        e1(&e, 0);
        THREAD_FIELD(&e, served, 0, 0x48, 0xFF); // inc qword [served]
        THREAD_FIELD(&e, flight, 0, 0x48, 0xC7); // mov qword [flight], 0
        e4(&e, 0);
        EB(&e, 0x58, 0x5A, 0x59, 0xC3); // pop rax ; pop rdx ; pop rcx ; ret
        e_here(&e, full);
        EB(&e, 0x58); // pop rax
    }
    e_save_registers(&e);
    e_call(&e, (const void*)&patched_store_end);
    e_restore_volatile(&e);
    EB(&e, 0x5A, 0x59, 0xC3);
    u8* at = e.ok ? arena_take(e.n) : nullptr;
    if (at)
        memcpy(at, code, e.n);
    return at;
}

// --- one site ----------------------------------------------------------------------------------------

// The bytes a vector or non-temporal store writes, 0 if `i` isn't one we take: the moves of SSE and AVX
// to memory. `code`: the instruction.
static u32 vector_store_size(const X86Insn& i, const u8* code) {
    if (i.map != 1 || i.lock)
        return 0;
    // The mandatory prefix: none, 66, F3, F2.
    u32 pp;
    if (i.vex) {
        const u8* v = code + i.prefix_bytes;
        pp = (v[0] == 0xC5 ? v[1] : v[2]) & 3;
    } else {
        if ((u32)i.opsize16 + i.rep + i.repne > 1)
            return 0;
        pp = i.opsize16 ? 1 : i.rep ? 2 : i.repne ? 3 : 0;
    }
    u32 whole = i.vex_l ? 32 : 16;
    switch (i.opcode) {
    case 0x11: // movups, movupd, movss, movsd
        return pp == 2 ? 4 : pp == 3 ? 8 : whole;
    case 0x29: // movaps, movapd
    case 0x2B: // movntps, movntpd
        return pp < 2 ? whole : 0;
    case 0x7F: // movdqa, movdqu
        return pp == 1 || pp == 2 ? whole : 0;
    case 0xE7: // movntdq
        return pp == 1 ? whole : 0;
    case 0xD6: // movq
        return pp == 1 ? 8 : 0;
    case 0x13: // movlps, movlpd
    case 0x17: // movhps, movhpd
        return pp < 2 ? 8 : 0;
    case 0x7E: // movd, movq from a vector register
        return pp == 1 ? ((i.rex & 8) ? 8 : 4) : 0;
    case 0xC3: // movnti
        return !i.vex && pp == 0 ? ((i.rex & 8) ? 8 : 4) : 0;
    }
    return 0;
}

// Whether `i` is a store we redirect: one store through a memory operand with a base register, of an
// integer instruction or a vector move. `size`: the bytes it writes; `sets_flags`: whether what follows
// it may depend on flags it sets.
static bool store_taken(const X86Insn& i, const u8* code, u32* size, bool* sets_flags) {
    *sets_flags = false;
    if (i.segment || i.addr32 || !i.has_modrm || !i.mem_operand || i.rip_relative)
        return false;
    if (i.base < 0 || i.base == 4)
        return false; // no base, or the stack: never watched, and the thunk moves the stack pointer
    if (u32 vector = vector_store_size(i, code)) {
        *size = vector;
        return true;
    }
    if (i.vex)
        return false;
    u32 digit = (i.modrm >> 3) & 7;
    u8 op = i.opcode;
    bool byte = false;
    if (i.map == 0) {
        if (op == 0x88 || op == 0x89 || op == 0x86 || op == 0x87) {
            byte = !(op & 1); // mov, xchg
        } else if (op < 0x38 && (op & 7) < 2) {
            byte = !(op & 1); // add/or/adc/sbb/and/sub/xor to memory
            *sets_flags = true;
        } else if (op == 0xC6 || op == 0xC7) {
            if (digit != 0)
                return false;
            byte = op == 0xC6;
        } else if (op == 0x80 || op == 0x81 || op == 0x83) {
            if (digit == 7)
                return false; // cmp stores nothing
            byte = op == 0x80;
            *sets_flags = true;
        } else if (op == 0xFE || op == 0xFF) {
            if (digit > 1)
                return false; // inc and dec only: the rest are calls, jumps and pushes
            byte = op == 0xFE;
            *sets_flags = true;
        } else if (op == 0xF6 || op == 0xF7) {
            if (digit != 2 && digit != 3)
                return false; // not and neg
            byte = op == 0xF6;
            *sets_flags = digit == 3;
        } else {
            return false;
        }
    } else if (i.map == 1) {
        if (op != 0xB0 && op != 0xB1 && op != 0xC0 && op != 0xC1)
            return false; // cmpxchg, xadd
        byte = !(op & 1);
        *sets_flags = true;
    } else {
        return false;
    }
    if (byte && !i.rex && digit >= 4 &&
        !(i.map == 0 && (op == 0xC6 || op == 0x80 || op == 0xFE || op == 0xF6)))
        return false; // ah, ch, dh or bh as the source: no REX prefix may be added to such an instruction
    // The stack pointer as the value stored (code that saves a context): the thunk runs the store with
    // its own things pushed.
    bool has_register = i.map == 1 || !(op == 0xC6 || op == 0xC7 || op == 0x80 || op == 0x81 || op == 0x83 ||
                                        op == 0xFE || op == 0xFF || op == 0xF6 || op == 0xF7);
    if (has_register && digit == 4 && !(i.rex & 4) && (!byte || i.rex))
        return false;
    *size = byte ? 1 : (i.rex & 8) ? 8 : i.opsize16 ? 2 : 4;
    return true;
}

// A register the store doesn't use, to hold its address. Not rax (the flags are saved through it), rcx
// or rdx (the gate's own), rsp or rbp, r12 or r13 (their encodings as a base need more bytes).
static bool pick_register(const X86Insn& i, bool vector, u32* out) {
    static const u8 candidates[] = {11, 10, 9, 8, 3, 6, 7};
    u32 reg = ((i.modrm >> 3) & 7) | ((i.rex & 4) ? 8 : 0);
    for (u32 k = 0; k < ARRAY_COUNT(candidates); k++) {
        u32 r = candidates[k];
        if ((s32)r == i.base || (s32)r == i.index || (r == reg && !vector))
            continue;
        *out = r;
        return true;
    }
    return false;
}

struct Moved {
    u32 bytes;      // of the site the patch replaces (instructions moved, and int3 padding after a stop)
    u32 insn_bytes; // of them, the instructions
    u32 count;
    X86Insn insns[6];
    u32 offsets[6];
};

// The instructions the patch moves: the store, then whole instructions until 5 bytes are covered. False
// if one of them can't be moved.
static bool plan_moved(const u8* site, const u8* end, Moved* m) {
    m->bytes = m->insn_bytes = m->count = 0;
    bool stopped = false;
    while (m->bytes < PATCH_BYTES) {
        if (stopped) {
            // Past a return or jump only padding may be replaced: anything else is other code.
            if (site + m->bytes >= end || site[m->bytes] != 0xCC)
                return false;
            m->bytes++;
            continue;
        }
        if (m->count == ARRAY_COUNT(m->insns))
            return false;
        X86Insn& i = m->insns[m->count];
        if (!x86_decode(site + m->bytes, end, &i))
            return false;
        if (m->count) {
            // Calls would leave a return address inside the thunk, where nothing can unwind; branches
            // within the moved bytes would need their own targets moved.
            if (i.is_call || i.indirect || i.privileged_or_odd || i.segment || i.addr32)
                return false;
            if (i.rel_branch) {
                if (i.opcode == 0xE3 || (i.map == 0 && i.opcode >= 0xE0 && i.opcode <= 0xE2))
                    return false; // loop, jrcxz: no rel32 forms
            }
        }
        m->offsets[m->count++] = m->bytes;
        m->bytes += i.length;
        m->insn_bytes = m->bytes;
        stopped = i.stops;
        if (m->bytes > MAX_MOVED)
            return false;
    }
    // A moved branch into the moved bytes would need its target moved too.
    for (u32 k = 1; k < m->count; k++) {
        const X86Insn& i = m->insns[k];
        const u8* target = site + m->offsets[k] + i.length + i.rel_target_delta;
        if (i.rel_branch && target > site && target < site + m->bytes)
            return false;
    }
    return true;
}

enum ReadResult {
    READ_WHOLE,    // every instruction, with no indirect jump among them
    READ_INDIRECT, // every instruction, but one jumps through a register or a table: some branch targets
                   // aren't in the code
    READ_FAILED,   // not to its end, or `site` isn't one of its instructions
};

// Reads the code of [function, function + size): every relative branch's target is noted in `targets`
// (bits by offset from `base`, if given). `site`, if given, must be one of its instructions.
static ReadResult read_function(const u8* function, u32 size, const u8* base, u64 image_size,
                                volatile LONG64* targets, const u8* site) {
    const u8* end = function + size;
    bool site_seen = site == nullptr, indirect = false;
    for (const u8* p = function; p < end;) {
        X86Insn i;
        if (!x86_decode(p, end, &i))
            return READ_FAILED;
        site_seen = site_seen || p == site;
        indirect = indirect || (i.indirect && i.is_jump && !i.rip_relative);
        if (i.rel_branch && targets) {
            u64 target = (u64)(p + i.length + i.rel_target_delta - base);
            if (target < image_size)
                InterlockedOr64(&targets[target >> 6], (LONG64)(1ull << (target & 63)));
        }
        p += i.length;
    }
    return !site_seen ? READ_FAILED : indirect ? READ_INDIRECT : READ_WHOLE;
}

// Notes every branch target of the image of `rip`, once: a store is moved with the instructions after
// it only where nothing branches to those. The exception data names the functions that need unwinding;
// the code between two of them is leaf functions and padding, read as one piece. Code that can't be
// read keeps its own stores unmoved (its branches go to its own code).
static bool know_image(u64 rip) {
    if (g_sp.targets && rip - (u64)g_sp.image.base < g_sp.image.size)
        return true;
    if (g_sp.targets || !g_sp.image_of)
        return false; // one image's targets are kept: the title's
    StorePatchImage image;
    if (!g_sp.image_of(rip, &image))
        return false;
    volatile LONG64* targets =
        (volatile LONG64*)VirtualAlloc(nullptr, image.size / 8 + 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!targets)
        return false;
    u32 unread = 0;
    for (u32 f = 0; f < image.function_count; f++) {
        const RUNTIME_FUNCTION& fn = image.functions[f];
        if (fn.EndAddress <= fn.BeginAddress || fn.EndAddress > image.size)
            continue;
        unread += read_function(image.base + fn.BeginAddress, fn.EndAddress - fn.BeginAddress, image.base,
                                image.size, targets, nullptr) == READ_FAILED;
        if (f + 1 < image.function_count) {
            u32 gap_end = image.functions[f + 1].BeginAddress;
            if (gap_end > fn.EndAddress && gap_end - fn.EndAddress <= MAX_GAP)
                read_function(image.base + fn.EndAddress, gap_end - fn.EndAddress, image.base, image.size,
                              targets, nullptr);
        }
    }
    g_sp.replaced =
        (volatile LONG64*)VirtualAlloc(nullptr, image.size / 8 + 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_sp.replaced)
        return false;
    g_sp.image = image;
    g_sp.unread_functions = unread;
    g_sp.targets = targets;
    LOG_I("memory",
          "store patches: %u functions of the title read for branch targets, %u of them not to their end",
          image.function_count, unread);
    return true;
}

static bool function_of(u64 rip, const u8** start, u32* size) {
    u32 rva = (u32)(rip - (u64)g_sp.image.base);
    u32 lo = 0, hi = g_sp.image.function_count;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        const RUNTIME_FUNCTION& fn = g_sp.image.functions[mid];
        if (rva < fn.BeginAddress) {
            hi = mid;
        } else if (rva >= fn.EndAddress) {
            lo = mid + 1;
        } else {
            *start = g_sp.image.base + fn.BeginAddress;
            *size = fn.EndAddress - fn.BeginAddress;
            return true;
        }
    }
    // Between two functions: leaf functions, which need no unwind data, and padding.
    if (lo == 0 || lo >= g_sp.image.function_count)
        return false;
    u32 gap = g_sp.image.functions[lo - 1].EndAddress, gap_end = g_sp.image.functions[lo].BeginAddress;
    if (rva < gap || rva >= gap_end || gap_end - gap > MAX_GAP)
        return false;
    *start = g_sp.image.base + gap;
    *size = gap_end - gap;
    return true;
}

// Whether something branches into (site, site + moved).
static bool entered(const u8* site, u32 moved) {
    for (u32 k = 1; k < moved; k++) {
        u64 bit = (u64)(site + k - g_sp.image.base);
        if (g_sp.targets[bit >> 6] >> (bit & 63) & 1)
            return true;
    }
    return false;
}

// Whether a patch already replaced one of the bytes [site, site + bytes): two stores close together
// fault as two sites, and the second one's bytes are the first one's jump by then (or would overwrite it).
static bool replaced(const u8* site, u32 bytes) {
    for (u32 k = 0; k < bytes; k++) {
        u64 bit = (u64)(site + k - g_sp.image.base);
        if (g_sp.replaced[bit >> 6] >> (bit & 63) & 1)
            return true;
    }
    return false;
}

static void mark_replaced(const u8* site, u32 bytes, bool set) {
    for (u32 k = 0; k < bytes; k++) {
        u64 bit = (u64)(site + k - g_sp.image.base);
        if (set)
            InterlockedOr64(&g_sp.replaced[bit >> 6], (LONG64)(1ull << (bit & 63)));
        else
            InterlockedAnd64(&g_sp.replaced[bit >> 6], (LONG64) ~(1ull << (bit & 63)));
    }
}

// Emits instruction `i` (at `src`) so that it runs at `at_base + e->n` with the same meaning.
static void e_moved(Emit* e, const X86Insn& i, const u8* src, const u8* at_base) {
    const u8* next = src + i.length;
    if (i.rel_branch) {
        const u8* target = next + i.rel_target_delta;
        if (i.is_jump) {
            e_rel32(e, 0xE9, at_base, target);
        } else {
            u8 cc = (u8)(i.opcode & 0x0F); // of 7x and of 0F 8x alike
            e1(e, 0x0F);
            e1(e, (u8)(0x80 | cc));
            const u8* here = at_base + e->n + 4;
            s64 delta = (s64)(target - here);
            if (delta != (s64)(s32)delta)
                e->ok = false;
            e4(e, (u32)(s32)delta);
        }
        return;
    }
    if (i.rip_relative) {
        // The same bytes, with the displacement counted from where the copy ends.
        u32 start = e->n;
        en(e, src, i.length);
        const u8* target = next + *(const s32 UNALIGNED*)(src + i.disp_offset);
        s64 delta = (s64)(target - (at_base + start + i.length));
        if (delta != (s64)(s32)delta)
            e->ok = false;
        s32 d = (s32)delta;
        if (e->ok)
            memcpy(e->p + start + i.disp_offset, &d, 4);
        return;
    }
    en(e, src, i.length);
}

static void e_save_flags(Emit* e) {
    EB(e, 0x9F);             // lahf
    EB(e, 0x0F, 0x90, 0xC0); // seto al
}

static void e_restore_flags(Emit* e) {
    EB(e, 0x04, 0x7F); // add al, 0x7F: overflows if it was set
    EB(e, 0x9E);       // sahf
}

static void emit_store(Emit& e, const u8* at, const u8* site, const X86Insn& st, u32 s, u32 size) {
    u32 s7 = s & 7;
    e_push(&e, s);
    // lea S, [operand]: the store's ModRM, SIB and displacement with S as the register.
    u32 operand_end =
        st.disp_size ? st.disp_offset + st.disp_size : st.modrm_offset + 1 + (st.has_sib ? 1 : 0);
    e1(&e, (u8)(0x48 | (s >= 8 ? 4 : 0) | (st.rex & 3)));
    e1(&e, 0x8D);
    e1(&e, (u8)((st.modrm & 0xC7) | (s7 << 3)));
    en(&e, site + st.modrm_offset + 1, operand_end - (st.modrm_offset + 1));
    EB(&e, 0x50); // push rax
    e_save_flags(&e);
    EB(&e, 0x68); // push the store size
    e4(&e, size);
    e_rel32(&e, 0xE8, at, g_sp.begin_gate[s]);
    e_restore_flags(&e);
    EB(&e, 0x48, 0x8B, 0x44, 0x24, 0x08); // mov rax, [rsp+8]
    // The store through [S]: its prefixes, a REX naming S as the base, its opcode, and what follows the
    // operand (an immediate).
    if (st.vex) {
        // As a three-byte VEX whatever it was: only that form can name every base register.
        const u8* v = site + st.prefix_bytes;
        e1(&e, 0xC4);
        e1(&e, (u8)(((st.rex & 4) ? 0 : 0x80) | 0x40 | (s >= 8 ? 0 : 0x20) | st.map));
        e1(&e, v[0] == 0xC5 ? (u8)(v[1] & 0x7F) : v[2]);
        e1(&e, st.opcode);
    } else {
        u32 opcode_at = st.prefix_bytes + (st.rex ? 1 : 0);
        en(&e, site, st.prefix_bytes);
        u8 rex = (u8)(0x40 | (st.rex & 0x0C) | (s >= 8 ? 1 : 0));
        if (st.rex || rex != 0x40)
            e1(&e, rex);
        en(&e, site + opcode_at, st.modrm_offset - opcode_at);
    }
    e1(&e, (u8)((st.modrm & 0x38) | s7));
    en(&e, site + operand_end, st.length - operand_end);
    EB(&e, 0x48, 0x89, 0x44, 0x24, 0x08); // mov [rsp+8], rax: the store may have changed it
    e_save_flags(&e);
    EB(&e, 0x83, 0x3C, 0x24, 0x00); // cmp dword [rsp], 0
    EB(&e, 0x74, 0x05);             // je over the call
    e_rel32(&e, 0xE8, at, g_sp.end_gate);
    e_restore_flags(&e);
    EB(&e, 0x48, 0x8D, 0x64, 0x24, 0x08); // lea rsp, [rsp+8]
    EB(&e, 0x58);                         // pop rax
    e_pop(&e, s);
}

static u32 build_thunk(u8* out, u32 cap, const u8* at, const u8* site, const Moved& m, u32 s, u32 size) {
    Emit e = {out, 0, cap, true};
    emit_store(e, at, site, m.insns[0], s, size);
    // Consecutive stores displaced by the jump can't be patched separately. Give each its own
    // admission and report: the next address may be on another page or use a changed register.
    u32 k = 1;
    for (; k < m.count; k++) {
        const X86Insn& i = m.insns[k];
        const u8* src = site + m.offsets[k];
        bool sets_flags;
        if (i.rel_branch || i.stops || !store_taken(i, src, &size, &sets_flags) ||
            !pick_register(i, i.map == 1 && !sets_flags, &s))
            break;
        emit_store(e, at, src, i, s, size);
    }
    for (; k < m.count; k++)
        e_moved(&e, m.insns[k], site + m.offsets[k], at);
    if (!m.insns[m.count - 1].stops)
        e_rel32(&e, 0xE9, at, site + m.insn_bytes);
    return e.ok ? e.n : 0;
}

static Site* find_site(u64 rip, bool add) {
    u32 at = (u32)((rip * 0x9E3779B97F4A7C15ull) >> 40) & (MAX_SITES - 1);
    for (u32 probe = 0; probe < 32; probe++, at = (at + 1) & (MAX_SITES - 1)) {
        Site* s = &g_sp.sites[at];
        LONG64 k = s->rip;
        if (k == (LONG64)rip)
            return s;
        if (k)
            continue;
        if (!add)
            return nullptr;
        if (InterlockedCompareExchange64(&s->rip, (LONG64)rip, 0) == 0 || s->rip == (LONG64)rip)
            return s;
    }
    return nullptr;
}

#define NO_MORE_THREADS ((LONG)0x8000001A) // the walk's end

struct Pending {
    Site* entry;
    u8* site;
    const u8* thunk;
    u32 bytes;
    bool busy; // a stopped thread is inside the bytes, or goes on there
    bool written;
};

// Whether execution can't go on at `rip` once the site's jump is written: past its start, where the
// instructions moved with the store were.
static bool inside(const Pending& p, u64 rip) {
    return rip > (u64)p.site && rip < (u64)p.site + p.bytes;
}

// Marks the sites a stopped thread goes on in once it returns from an exception. A store that faults and is
// stepped over leaves its thread in the handler, whose own address says nothing, with the next instruction's
// address in the context record on its stack. Any value on the stack that names one counts (`rsp`: its top):
// nothing else keeps such an address, as no call is ever moved with a store.
static void mark_resumed(Pending* pending, u32 count, u64 rsp) {
    u64 low = ~0ull, high = 0;
    for (u32 i = 0; i < count; i++) {
        u64 site = (u64)pending[i].site;
        low = site < low ? site : low;
        high = site + pending[i].bytes > high ? site + pending[i].bytes : high;
    }
    // The stack from there to its base is one committed region.
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((const void*)rsp, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & 0xFF) != PAGE_READWRITE || (mbi.Protect & PAGE_GUARD))
        return;
    const u64* end = (const u64*)((u64)mbi.BaseAddress + mbi.RegionSize);
    for (const u64* at = (const u64*)ALIGN_UP(rsp, 8); at < end; at++) {
        if (*at <= low || *at >= high)
            continue;
        for (u32 i = 0; i < count; i++)
            pending[i].busy |= inside(pending[i], *at);
    }
}

// Writes the jumps over the sites of `pending` with every other thread stopped, each only if no thread is
// inside the bytes it replaces or returns there from an exception (such a site stays unwritten: the caller
// tries it again later). `alone`: no other thread runs this code (tests).
static void write_jumps(Pending* pending, u32 count, bool alone) {
    static HANDLE threads[1024];
    u32 thread_count = 0;
    for (u32 i = 0; i < count; i++)
        pending[i].busy = pending[i].written = false;
    if (!alone) {
        // Listed before anything is suspended: nothing below may take a lock a stopped thread can hold.
        // The process's own thread list, walked by handle: a snapshot lists every thread of the system,
        // which costs tens of milliseconds a stop.
        const ACCESS_MASK access = THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION;
        DWORD self = GetCurrentThreadId();
        bool all = true;
        HANDLE at = nullptr; // the thread the walk stands on
        bool at_listed = true;
        for (;;) {
            HANDLE next = nullptr;
            LONG status = g_sp.next_thread(GetCurrentProcess(), at, access, 0, 0, &next);
            if (at && !at_listed)
                CloseHandle(at);
            if (status < 0) {
                all = status == NO_MORE_THREADS; // a thread we can't open may be anywhere
                break;
            }
            at = next;
            at_listed = GetThreadId(next) != self;
            if (!at_listed)
                continue;
            if (thread_count == ARRAY_COUNT(threads)) {
                CloseHandle(next);
                all = false;
                break;
            }
            threads[thread_count++] = next;
        }
        if (!all) {
            for (u32 i = 0; i < thread_count; i++)
                CloseHandle(threads[i]);
            return;
        }
        for (u32 i = 0; i < thread_count; i++) {
            if (SuspendThread(threads[i]) == (DWORD)-1)
                continue; // gone
            CONTEXT c;
            c.ContextFlags = CONTEXT_CONTROL;
            // A thread whose context can't be read counts as inside everything.
            bool known = GetThreadContext(threads[i], &c);
            for (u32 k = 0; k < count; k++)
                pending[k].busy |= !known || inside(pending[k], c.Rip);
            // Handlers run outside the title's image.
            if (known && c.Rip - (u64)g_sp.image.base >= g_sp.image.size)
                mark_resumed(pending, count, c.Rsp);
        }
    }
    for (u32 i = 0; i < count; i++) {
        Pending& p = pending[i];
        if (p.busy)
            continue;
        u8 patch[MAX_MOVED];
        Emit e = {patch, 0, sizeof(patch), true};
        e_rel32(&e, 0xE9, p.site, p.thunk);
        while (e.n < p.bytes)
            e1(&e, 0xCC);
        DWORD old;
        if (!e.ok || !VirtualProtect(p.site, p.bytes, PAGE_EXECUTE_READWRITE, &old))
            continue;
        memcpy(p.site, patch, p.bytes);
        VirtualProtect(p.site, p.bytes, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p.site, p.bytes);
        p.written = true;
    }
    for (u32 i = 0; i < thread_count; i++) {
        ResumeThread(threads[i]);
        CloseHandle(threads[i]);
    }
}

// Builds the thunk of the store at `site`. True: `out` is ready for write_jumps; false: `why` says why not.
static bool prepare_site(Site* site_entry, u8* site, const u8* function, u32 function_size,
                         bool known_targets, Pending* out, Refusal* why) {
    const u8* end = function + function_size;
    Moved m;
    u32 size = 0, s = 0;
    bool sets_flags = false;
    if (known_targets && replaced(site, 1)) {
        *why = REFUSE_ENTERED; // inside another patch: its bytes aren't the store any more
        return false;
    }
    if (!plan_moved(site, end, &m)) {
        *why = REFUSE_UNMOVABLE;
        return false;
    }
    if (!store_taken(m.insns[0], site, &size, &sets_flags) || m.insns[0].rel_branch || m.insns[0].stops) {
        *why = REFUSE_NOT_A_STORE;
        return false;
    }
    if (!pick_register(m.insns[0], m.insns[0].map == 1 && !sets_flags, &s)) {
        *why = REFUSE_NO_REGISTER;
        return false;
    }
    if (m.bytes > m.insns[0].length) {
        // More than the store moves: its function must be read to its end with the site among its
        // instructions, and nothing anywhere may branch into the moved bytes. Where the function jumps
        // through a table, whose targets the code doesn't name, the one thing moved with the store must
        // be a conditional branch on the flags the store sets: no table sends execution to a branch
        // whose flags the instruction before it makes.
        ReadResult read = read_function(function, function_size, nullptr, 0, nullptr, site);
        const X86Insn& second = m.insns[1];
        bool flags_pair = sets_flags && m.count == 2 && m.bytes == m.insn_bytes && second.rel_branch &&
                          second.is_cond &&
                          ((second.map == 0 && (second.opcode & 0xF0) == 0x70) ||
                           (second.map == 1 && (second.opcode & 0xF0) == 0x80));
        if (read == READ_FAILED || (read == READ_INDIRECT && !flags_pair)) {
            *why = REFUSE_UNREAD;
            return false;
        }
        if (known_targets && entered(site, m.bytes)) {
            *why = REFUSE_ENTERED;
            return false;
        }
    }
    if (known_targets && replaced(site, m.bytes)) {
        *why = REFUSE_ENTERED;
        return false;
    }
    u8 code[512];
    u8* at = g_sp.arena + ALIGN_UP(g_sp.arena_used, 16);
    u32 n = build_thunk(code, sizeof(code), at, site, m, s, size);
    if (!n || arena_take(n) != at) {
        *why = REFUSE_NO_ROOM;
        return false;
    }
    memcpy(at, code, n);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    if (known_targets)
        mark_replaced(site, m.bytes, true);
    *out = {site_entry, site, at, m.bytes, false, false};
    return true;
}

static void refuse(Site* entry, Refusal why) {
    InterlockedExchange(&entry->state, SITE_REFUSED);
    InterlockedIncrement(&g_sp.refused);
    InterlockedIncrement(&g_sp.refused_why[why]);
}

static DWORD WINAPI worker(void*) {
    static Pending pending[PATCH_BATCH];
    u64 reported_at = GetTickCount64();
    LONG reported = 0;
    for (;;) {
        WaitForSingleObject(g_sp.wake, INFINITE);
        InterlockedExchange(&g_sp.queued_faults, 0);
        if (GetTickCount64() - reported_at >= 10000 && g_sp.patched + g_sp.refused != reported) {
            reported_at = GetTickCount64();
            reported = g_sp.patched + g_sp.refused;
            LOG_I("memory",
                  "store patches: %ld sites patched, %llu stores sent around their watches; %ld sites "
                  "refused (%ld not a store taken, %ld no register, %ld unmovable, %ld entered, %ld "
                  "unread, %ld outside functions, %ld no room)",
                  g_sp.patched, mem_stores_served(), g_sp.refused, g_sp.refused_why[REFUSE_NOT_A_STORE],
                  g_sp.refused_why[REFUSE_NO_REGISTER], g_sp.refused_why[REFUSE_UNMOVABLE],
                  g_sp.refused_why[REFUSE_ENTERED], g_sp.refused_why[REFUSE_UNREAD],
                  g_sp.refused_why[REFUSE_NO_FUNCTION], g_sp.refused_why[REFUSE_NO_ROOM]);
        }
        for (bool more = true; more;) {
            u32 count = 0;
            AcquireSRWLockExclusive(&g_sp.lock);
            while (count < ARRAY_COUNT(pending)) {
                LONG head = g_sp.queue_head;
                if (head == g_sp.queue_tail) {
                    more = false;
                    break;
                }
                u64 rip = (u64)InterlockedExchange64(&g_sp.queue[head % QUEUE_SIZE], 0);
                if (!rip) {
                    more = false; // its producer hasn't published it yet; leave it for the next batch
                    break;
                }
                g_sp.queue_head = head + 1;
                Site* entry = find_site(rip, false);
                if (!entry || entry->state != SITE_QUEUED)
                    continue;
                const u8* function = nullptr;
                u32 function_size = 0;
                Refusal why = REFUSE_NO_FUNCTION;
                if (!know_image(rip) || !function_of(rip, &function, &function_size) ||
                    !prepare_site(entry, (u8*)rip, function, function_size, true, &pending[count], &why))
                    refuse(entry, why);
                else
                    count++;
            }
            if (count)
                write_jumps(pending, count, false);
            ReleaseSRWLockExclusive(&g_sp.lock);
            for (u32 i = 0; i < count; i++) {
                if (pending[i].written) {
                    InterlockedExchange(&pending[i].entry->state, SITE_PATCHED);
                    InterlockedIncrement(&g_sp.patched);
                } else {
                    mark_replaced(pending[i].site, pending[i].bytes, false);
                    // A thread was inside the bytes: the site's next faults ask again (with another thunk).
                    InterlockedExchange(&pending[i].entry->hits, 0);
                    InterlockedExchange(&pending[i].entry->state, SITE_COUNTING);
                }
            }
        }
    }
}

// Takes the arena from free address space within reach of a rel32 from `near_address`: above it first
// (titles map at fixed addresses with room after them), then below.
static bool make_arena(const u8* near_address) {
    const u64 reach = 0x70000000ull, step = 0x10000;
    u64 origin = (u64)near_address;
    for (u32 pass = 0; pass < 2; pass++) {
        u64 at = pass == 0 ? ALIGN_UP(origin, step) : (origin > reach ? origin - reach : step);
        u64 stop = pass == 0 ? origin + reach : origin;
        while (at + ARENA_SIZE <= stop) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery((const void*)at, &mbi, sizeof(mbi)))
                break;
            u64 region_end = (u64)mbi.BaseAddress + mbi.RegionSize;
            if (mbi.State == MEM_FREE && at + ARENA_SIZE <= region_end) {
                u8* p = (u8*)VirtualAlloc((void*)at, ARENA_SIZE, MEM_RESERVE | MEM_COMMIT,
                                          PAGE_EXECUTE_READWRITE);
                if (p) {
                    g_sp.arena = p;
                    return true;
                }
            }
            at = ALIGN_UP(region_end > at ? region_end : at + step, step);
        }
    }
    return false;
}

static bool make_gates() {
    static const u8 registers[] = {11, 10, 9, 8, 3, 6, 7};
    for (u32 k = 0; k < ARRAY_COUNT(registers); k++)
        if (!(g_sp.begin_gate[registers[k]] = make_begin_gate(registers[k])))
            return false;
    g_sp.end_gate = make_end_gate();
    return g_sp.end_gate != nullptr;
}

static bool host_has_avx() {
    int r[4];
    __cpuid(r, 1);
    if ((r[2] & ((1 << 27) | (1 << 28))) != ((1 << 27) | (1 << 28)))
        return false;
    return (_xgetbv(0) & 6ull) == 6ull;
}

static bool start(const u8* near_address) {
    if (g_sp.sites)
        return true;
    if (!host_has_avx())
        return false; // the gates save vector registers with AVX moves
    g_sp.sites =
        (Site*)VirtualAlloc(nullptr, sizeof(Site) * MAX_SITES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    g_sp.next_thread = (decltype(g_sp.next_thread))(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                                        "NtGetNextThread");
    if (!g_sp.sites || !make_arena(near_address) || !make_gates())
        return false;
    FlushInstructionCache(GetCurrentProcess(), g_sp.arena, g_sp.arena_used);
    return true;
}

void store_patch_init(const u8* code_end, StorePatchImageOf image_of) {
    g_sp.image_of = image_of;
    if (!code_end || !image_of || !start(code_end)) {
        LOG_W("memory", "store patches are off: no room for their code near the title's");
        return;
    }
    g_sp.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_sp.next_thread) {
        LOG_W("memory", "store patches are off: this system has no walk over a process's threads");
        return;
    }
    HANDLE thread = g_sp.wake ? CreateThread(nullptr, 0, worker, nullptr, 0, nullptr) : nullptr;
    if (!thread) {
        LOG_W("memory", "store patches are off: cannot start their thread (%lu)", GetLastError());
        return;
    }
    CloseHandle(thread);
    g_sp.enabled = true;
}

// Stopping every thread for a handful of sites can cost more than the faults they save, especially
// when a thread is paging in. Amortize a stop over a batch's worth of faults, not elapsed time.
// Repeated faults on already queued sites count too: a single hot store can trigger a partial batch.
// Cold sites can wait indefinitely; until patched they follow the ordinary write-watch path.
static void note_queued_faults(LONG faults) {
    constexpr LONG threshold = PATCH_BATCH * NOTE_THRESHOLD;
    LONG total = InterlockedAdd(&g_sp.queued_faults, faults);
    if (total >= threshold && total - faults < threshold)
        SetEvent(g_sp.wake);
}

void store_patch_note(u64 rip) {
    if (!g_sp.enabled || rip - (u64)g_sp.arena < ARENA_SIZE)
        return; // (a patched store sent to its own address faults in its thunk)
    Site* s = find_site(rip, true);
    if (!s)
        return;
    LONG state = s->state;
    if (state == SITE_EMPTY)
        state = InterlockedCompareExchange(&s->state, SITE_COUNTING, SITE_EMPTY) == SITE_EMPTY ? SITE_COUNTING
                                                                                               : s->state;
    if (state == SITE_QUEUED) {
        note_queued_faults(1);
        return;
    }
    if (state != SITE_COUNTING || (u32)InterlockedIncrement(&s->hits) < NOTE_THRESHOLD)
        return;
    if (InterlockedCompareExchange(&s->state, SITE_QUEUED, SITE_COUNTING) != SITE_COUNTING)
        return;
    if ((u32)(g_sp.queue_tail - g_sp.queue_head) >= QUEUE_SIZE / 2) {
        // Nearly full (the worker is behind): the site asks again at its next faults.
        InterlockedExchange(&s->hits, 0);
        InterlockedExchange(&s->state, SITE_COUNTING);
        return;
    }
    LONG tail = InterlockedIncrement(&g_sp.queue_tail) - 1;
    InterlockedExchange64(&g_sp.queue[tail % QUEUE_SIZE], (LONG64)rip);
    note_queued_faults(NOTE_THRESHOLD);
}

void store_patch_counts(u32* patched, u32* refused) {
    *patched = (u32)g_sp.patched;
    *refused = (u32)g_sp.refused;
}

bool store_patch_test_site(u8* code, u8* function, u32 function_size, bool others_run) {
    AcquireSRWLockExclusive(&g_sp.lock);
    bool ok = start(function);
    Site* entry = ok ? find_site((u64)code, true) : nullptr;
    Pending pending = {};
    Refusal why;
    ok = entry && prepare_site(entry, code, function, function_size, false, &pending, &why);
    if (ok) {
        write_jumps(&pending, 1, !others_run);
        ok = pending.written;
    }
    ReleaseSRWLockExclusive(&g_sp.lock);
    return ok;
}
