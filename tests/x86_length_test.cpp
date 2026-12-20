// Unit tests for the x86-64 instruction decoder (core/x86_length.h): hand-checked encodings, then a
// sweep that decodes every function of this executable (and of any image named on the command line)
// from its unwind table and requires the instruction boundaries to land on each function's end.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "core/x86_length.h"
#include "test.h"

int g_failures = 0;

// Expected decoder flags, compared as a whole set against the decoded instruction.
enum : u32 {
    K_MODRM = 1u << 0,
    K_MEM = 1u << 1,
    K_RIP = 1u << 2,
    K_REL = 1u << 3,
    K_CALL = 1u << 4,
    K_RET = 1u << 5,
    K_JUMP = 1u << 6,
    K_COND = 1u << 7,
    K_IND = 1u << 8,
    K_STOPS = 1u << 9,
    K_ODD = 1u << 10,
    K_LOCK = 1u << 11,
    K_VEX = 1u << 12,
    K_O16 = 1u << 13,
    K_A32 = 1u << 14,
    K_SEG = 1u << 15,
    K_MOFFS = 1u << 16,
};

static u32 insn_flags(const X86Insn& d) {
    u32 f = 0;
    f |= d.has_modrm ? K_MODRM : 0;
    f |= d.mem_operand ? K_MEM : 0;
    f |= d.rip_relative ? K_RIP : 0;
    f |= d.rel_branch ? K_REL : 0;
    f |= d.is_call ? K_CALL : 0;
    f |= d.is_ret ? K_RET : 0;
    f |= d.is_jump ? K_JUMP : 0;
    f |= d.is_cond ? K_COND : 0;
    f |= d.indirect ? K_IND : 0;
    f |= d.stops ? K_STOPS : 0;
    f |= d.privileged_or_odd ? K_ODD : 0;
    f |= d.lock ? K_LOCK : 0;
    f |= d.vex ? K_VEX : 0;
    f |= d.opsize16 ? K_O16 : 0;
    f |= d.addr32 ? K_A32 : 0;
    f |= d.segment ? K_SEG : 0;
    f |= d.moffs ? K_MOFFS : 0;
    return f;
}

// One hand-checked encoding. length 0: the decoder must refuse it. disp/imm are sizes. base/index are
// checked for memory operands only (others must be -1/-1); rel is checked for relative branches only.
struct Case {
    const char* hex;
    u8 length;
    u32 flags;
    u8 disp;
    u8 imm;
    s8 base;
    s8 index;
    s32 rel;
};

static const Case k_cases[] = {
    // --- one-byte map: basics, ModRM/SIB addressing -------------------------------------------------
    {"90", 1, 0},
    {"66 90", 2, K_O16},
    {"F3 90", 2, 0},                                                      // pause
    {"89 13", 2, K_MODRM | K_MEM, 0, 0, 3, -1},                          // mov [rbx], edx
    {"F0 FF 49 10", 4, K_MODRM | K_MEM | K_LOCK, 1, 0, 1, -1},           // lock dec dword [rcx+0x10]
    {"41 80 89 9E 00 00 00 01", 8, K_MODRM | K_MEM, 4, 1, 9, -1},        // or byte [r9+0x9e], 1
    {"48 8B 44 24 28", 5, K_MODRM | K_MEM, 1, 0, 4, -1},                 // mov rax, [rsp+0x28]
    {"48 8B 04 24", 4, K_MODRM | K_MEM, 0, 0, 4, -1},                    // mov rax, [rsp]
    {"4C 8B 64 24 08", 5, K_MODRM | K_MEM, 1, 0, 4, -1},                 // mov r12, [rsp+8]
    {"48 8B 45 00", 4, K_MODRM | K_MEM, 1, 0, 5, -1},                    // mov rax, [rbp+0]
    {"49 8B 45 00", 4, K_MODRM | K_MEM, 1, 0, 13, -1},                   // mov rax, [r13+0]
    {"4A 8B 04 20", 4, K_MODRM | K_MEM, 0, 0, 0, 12},                    // mov rax, [rax+r12]
    {"42 8B 04 25 00 00 00 00", 8, K_MODRM | K_MEM, 4, 0, -1, 12},       // mov eax, [r12*1+0]
    {"8B 04 25 78 56 34 12", 7, K_MODRM | K_MEM, 4, 0, -1, -1},          // mov eax, [0x12345678]
    {"8B 84 8E 00 01 00 00", 7, K_MODRM | K_MEM, 4, 0, 6, 1},            // mov eax, [rsi+rcx*4+0x100]
    {"48 8D 05 00 10 00 00", 7, K_MODRM | K_MEM | K_RIP, 4, 0, -1, -1},  // lea rax, [rip+0x1000]
    {"4C 8D 3D F0 FF FF FF", 7, K_MODRM | K_MEM | K_RIP, 4, 0, -1, -1},  // lea r15, [rip-0x10]
    {"67 8B 03", 3, K_MODRM | K_MEM | K_A32, 0, 0, 3, -1},               // mov eax, [ebx]
    {"67 8B 05 00 00 00 00", 7, K_MODRM | K_MEM | K_RIP | K_A32, 4, 0, -1, -1}, // mov eax, [eip+0]
    {"65 48 8B 04 25 30 00 00 00", 9, K_MODRM | K_MEM | K_SEG, 4, 0, -1, -1},   // mov rax, gs:[0x30]
    {"64 8B 04 25 00 00 00 00", 8, K_MODRM | K_MEM | K_SEG, 4, 0, -1, -1},      // mov eax, fs:[0]
    {"26 8B 00", 3, K_MODRM | K_MEM | K_SEG, 0, 0, 0, -1},               // es: (null in 64-bit mode)
    {"87 D9", 2, K_MODRM},                                                // xchg ecx, ebx
    {"F0 87 03", 3, K_MODRM | K_MEM | K_LOCK, 0, 0, 3, -1},
    {"48 63 C1", 3, K_MODRM},                                             // movsxd rax, ecx
    {"84 C0", 2, K_MODRM},
    {"3C 05", 2, 0, 0, 1},
    {"8C D8", 2, K_MODRM},                                                // mov eax, ds
    {"8E D8", 2, K_MODRM | K_ODD},                                        // mov ds, eax
    // --- immediates -------------------------------------------------------------------------------
    {"48 B8 88 77 66 55 44 33 22 11", 10, 0, 0, 8},                      // mov rax, imm64
    {"49 BF 01 02 03 04 05 06 07 08", 10, 0, 0, 8},                      // mov r15, imm64
    {"B8 78 56 34 12", 5, 0, 0, 4},                                       // mov eax, imm32
    {"66 B8 34 12", 4, K_O16, 0, 2},                                      // mov ax, imm16
    {"B1 05", 2, 0, 0, 1},                                                // mov cl, 5
    {"81 C1 00 01 00 00", 6, K_MODRM, 0, 4},                              // add ecx, 0x100
    {"48 81 C4 00 01 00 00", 7, K_MODRM, 0, 4},                           // add rsp, 0x100
    {"66 81 C1 34 12", 5, K_MODRM | K_O16, 0, 2},                         // add cx, 0x1234
    {"66 48 81 C1 78 56 34 12", 8, K_MODRM | K_O16, 0, 4},                // REX.W beats 66
    {"83 C0 01", 3, K_MODRM, 0, 1},
    {"48 83 EC 28", 4, K_MODRM, 0, 1},                                    // sub rsp, 0x28
    {"05 78 56 34 12", 5, 0, 0, 4},
    {"66 05 34 12", 4, K_O16, 0, 2},
    {"04 7F", 2, 0, 0, 1},
    {"A8 01", 2, 0, 0, 1},
    {"A9 00 00 00 80", 5, 0, 0, 4},
    {"F6 C1 01", 3, K_MODRM, 0, 1},                                       // test cl, 1
    {"F6 D1", 2, K_MODRM},                                                // not cl
    {"F7 C1 78 56 34 12", 6, K_MODRM, 0, 4},                              // test ecx, imm32
    {"F7 D8", 2, K_MODRM},                                                // neg eax
    {"48 F7 F1", 3, K_MODRM},                                             // div rcx
    {"66 F7 C1 34 12", 5, K_MODRM | K_O16, 0, 2},                         // test cx, imm16
    {"F6 44 24 08 01", 5, K_MODRM | K_MEM, 1, 1, 4, -1},                  // test byte [rsp+8], 1
    {"F7 4D 08 01 00 00 00", 7, K_MODRM | K_MEM, 1, 4, 5, -1},            // F7 /1: test alias
    {"69 C0 E8 03 00 00", 6, K_MODRM, 0, 4},                              // imul eax, eax, 1000
    {"6B C0 0A", 3, K_MODRM, 0, 1},
    {"68 00 10 00 00", 5, 0, 0, 4},                                       // push imm32
    {"6A 01", 2, 0, 0, 1},
    {"66 68 34 12", 4, K_O16, 0, 2},
    {"C6 05 10 00 00 00 01", 7, K_MODRM | K_MEM | K_RIP, 4, 1, -1, -1},   // mov byte [rip+0x10], 1
    {"C7 05 10 00 00 00 78 56 34 12", 10, K_MODRM | K_MEM | K_RIP, 4, 4, -1, -1},
    {"48 C7 44 24 20 00 00 00 00", 9, K_MODRM | K_MEM, 1, 4, 4, -1},      // mov qword [rsp+0x20], 0
    {"66 C7 00 34 12", 5, K_MODRM | K_MEM | K_O16, 0, 2, 0, -1},          // mov word [rax], 0x1234
    {"C6 F8 05", 3, K_MODRM, 0, 1},                                       // xabort 5
    {"C7 F8 00 00 00 00", 6, K_MODRM | K_ODD, 0, 4},                      // xbegin
    {"C1 E0 04", 3, K_MODRM, 0, 1},
    {"C0 E0 04", 3, K_MODRM, 0, 1},
    {"D1 E0", 2, K_MODRM},
    {"D3 E0", 2, K_MODRM},
    {"C8 20 00 00", 4, 0, 0, 3},                                          // enter 0x20, 0
    {"C9", 1, 0},                                                         // leave
    // --- moffs ------------------------------------------------------------------------------------
    {"48 A1 88 77 66 55 44 33 22 11", 10, K_MOFFS, 8},                   // movabs rax, [moffs64]
    {"A2 88 77 66 55 44 33 22 11", 9, K_MOFFS, 8},                       // movabs [moffs64], al
    {"67 A1 44 33 22 11", 6, K_MOFFS | K_A32, 4},                         // mov eax, [moffs32]
    // --- control flow -----------------------------------------------------------------------------
    {"C3", 1, K_RET | K_STOPS},
    {"F3 C3", 2, K_RET | K_STOPS},                                        // rep ret
    {"C2 08 00", 3, K_RET | K_STOPS, 0, 2},
    {"CC", 1, K_STOPS},
    {"E8 10 00 00 00", 5, K_REL | K_CALL, 0, 4, 0, 0, 0x10},
    {"66 E8 10 00 00 00", 6, K_REL | K_CALL | K_O16, 0, 4, 0, 0, 0x10},   // still rel32 in 64-bit mode
    {"E9 F0 FF FF FF", 5, K_REL | K_JUMP | K_STOPS, 0, 4, 0, 0, -16},
    {"EB FE", 2, K_REL | K_JUMP | K_STOPS, 0, 1, 0, 0, -2},
    {"74 05", 2, K_REL | K_COND, 0, 1, 0, 0, 5},
    {"7F 80", 2, K_REL | K_COND, 0, 1, 0, 0, -128},
    {"2E 74 05", 3, K_REL | K_COND | K_SEG, 0, 1, 0, 0, 5},               // branch hint prefix
    {"0F 85 00 01 00 00", 6, K_REL | K_COND, 0, 4, 0, 0, 0x100},
    {"0F 8C FB FF FF FF", 6, K_REL | K_COND, 0, 4, 0, 0, -5},
    {"E3 10", 2, K_REL | K_COND, 0, 1, 0, 0, 0x10},                       // jrcxz
    {"E2 FC", 2, K_REL | K_COND, 0, 1, 0, 0, -4},                         // loop
    {"E0 02", 2, K_REL | K_COND, 0, 1, 0, 0, 2},                          // loopne
    {"E1 02", 2, K_REL | K_COND, 0, 1, 0, 0, 2},                          // loope
    {"FF 25 10 00 00 00", 6, K_MODRM | K_MEM | K_RIP | K_JUMP | K_IND | K_STOPS, 4, 0, -1, -1}, // jmp [rip+0x10]
    {"FF 15 10 00 00 00", 6, K_MODRM | K_MEM | K_RIP | K_CALL | K_IND, 4, 0, -1, -1},          // call [rip+0x10]
    {"FF D0", 2, K_MODRM | K_CALL | K_IND},                               // call rax
    {"41 FF E3", 3, K_MODRM | K_JUMP | K_IND | K_STOPS},                  // jmp r11
    {"3E FF E0", 3, K_MODRM | K_JUMP | K_IND | K_STOPS | K_SEG},          // notrack jmp rax
    {"FF 24 C5 00 10 00 00", 7, K_MODRM | K_MEM | K_JUMP | K_IND | K_STOPS, 4, 0, -1, 0}, // jmp [rax*8+0x1000]
    {"FF 1D 00 00 00 00", 6, K_MODRM | K_MEM | K_RIP | K_CALL | K_IND | K_ODD, 4, 0, -1, -1}, // call far
    {"FF 2D 00 00 00 00", 6, K_MODRM | K_MEM | K_RIP | K_JUMP | K_IND | K_STOPS | K_ODD, 4, 0, -1, -1},
    {"FF 30", 2, K_MODRM | K_MEM, 0, 0, 0, -1},                           // push [rax]
    {"CF", 1, K_RET | K_STOPS | K_ODD},                                   // iret
    {"48 CF", 2, K_RET | K_STOPS | K_ODD},                                // iretq
    {"CB", 1, K_RET | K_STOPS | K_ODD},                                   // retf
    {"CA 08 00", 3, K_RET | K_STOPS | K_ODD, 0, 2},
    // --- stack, string, misc one-byte --------------------------------------------------------------
    {"50", 1, 0},
    {"41 57", 2, 0},                                                      // push r15
    {"5D", 1, 0},
    {"8F C0", 2, K_MODRM},                                                // pop rax
    {"8F 00", 2, K_MODRM | K_MEM, 0, 0, 0, -1},                           // pop [rax]
    {"F3 A4", 2, 0},                                                      // rep movsb
    {"F3 48 AB", 3, 0},                                                   // rep stosq
    {"A6", 1, 0},
    {"98", 1, 0},
    {"48 98", 2, 0},                                                      // cdqe
    {"48 99", 2, 0},                                                      // cqo
    {"9C", 1, 0},
    {"9D", 1, 0},
    {"9E", 1, 0},
    {"D7", 1, 0},                                                         // xlat
    {"FE C0", 2, K_MODRM},                                                // inc al
    {"FE 08", 2, K_MODRM | K_MEM, 0, 0, 0, -1},                           // dec byte [rax]
    // --- x87 --------------------------------------------------------------------------------------
    {"D9 C9", 2, K_MODRM},                                                // fxch
    {"DD 44 24 08", 4, K_MODRM | K_MEM, 1, 0, 4, -1},                     // fld qword [rsp+8]
    {"DF E0", 2, K_MODRM},                                                // fnstsw ax
    {"9B", 1, 0},                                                         // fwait
    // --- privileged / odd -------------------------------------------------------------------------
    {"CD 29", 2, K_ODD, 0, 1},                                            // int 0x29
    {"F4", 1, K_ODD | K_STOPS},                                           // hlt
    {"FA", 1, K_ODD},
    {"FB", 1, K_ODD},
    {"F1", 1, K_ODD},                                                     // int1
    {"E4 60", 2, K_ODD, 0, 1},                                            // in al, 0x60
    {"EE", 1, K_ODD},                                                     // out dx, al
    {"6C", 1, K_ODD},                                                     // insb
    {"0F 05", 2, K_ODD},                                                  // syscall
    {"0F 34", 2, K_ODD},                                                  // sysenter
    {"0F 06", 2, K_ODD},
    {"0F 30", 2, K_ODD},                                                  // wrmsr
    {"0F 32", 2, K_ODD},                                                  // rdmsr
    {"0F 20 C0", 3, K_MODRM | K_ODD},                                     // mov rax, cr0
    {"0F 01 F8", 3, K_MODRM | K_ODD},                                     // swapgs
    {"0F 01 10", 3, K_MODRM | K_MEM | K_ODD, 0, 0, 0, -1},                // lgdt [rax]
    // --- multi-byte nops and prefix limits ---------------------------------------------------------
    {"0F 1F 00", 3, K_MODRM | K_MEM, 0, 0, 0, -1},
    {"0F 1F 40 00", 4, K_MODRM | K_MEM, 1, 0, 0, -1},
    {"0F 1F 44 00 00", 5, K_MODRM | K_MEM, 1, 0, 0, 0},
    {"66 0F 1F 44 00 00", 6, K_MODRM | K_MEM | K_O16, 1, 0, 0, 0},
    {"0F 1F 80 00 00 00 00", 7, K_MODRM | K_MEM, 4, 0, 0, -1},
    {"0F 1F 84 00 00 00 00 00", 8, K_MODRM | K_MEM, 4, 0, 0, 0},
    {"66 0F 1F 84 00 00 00 00 00", 9, K_MODRM | K_MEM | K_O16, 4, 0, 0, 0},
    {"66 2E 0F 1F 84 00 00 00 00 00", 10, K_MODRM | K_MEM | K_O16 | K_SEG, 4, 0, 0, 0},
    {"66 66 2E 0F 1F 84 00 00 00 00 00", 11, K_MODRM | K_MEM | K_O16 | K_SEG, 4, 0, 0, 0},
    {"66 66 66 66 66 66 2E 0F 1F 84 00 00 00 00 00", 15, K_MODRM | K_MEM | K_O16 | K_SEG, 4, 0, 0, 0},
    {"66 66 66 66 66 66 66 2E 0F 1F 84 00 00 00 00 00", 0},              // 16 bytes
    {"F3 0F 1E FA", 4, K_MODRM},                                          // endbr64
    // --- 0F map -----------------------------------------------------------------------------------
    {"0F 31", 2, 0},                                                      // rdtsc
    {"0F A2", 2, 0},                                                      // cpuid
    {"0F 01 D0", 3, K_MODRM},                                             // xgetbv
    {"0F 01 F9", 3, K_MODRM},                                             // rdtscp
    {"0F 01 D5", 3, K_MODRM},                                             // xend
    {"0F 01 D6", 3, K_MODRM},                                             // xtest
    {"0F 0B", 2, K_STOPS},                                                // ud2
    {"0F 44 C1", 3, K_MODRM},                                             // cmove eax, ecx
    {"48 0F 4F C1", 4, K_MODRM},                                          // cmovg rax, rcx
    {"0F 94 C0", 3, K_MODRM},                                             // sete al
    {"0F B6 C1", 3, K_MODRM},                                             // movzx eax, cl
    {"48 0F BF 41 08", 5, K_MODRM | K_MEM, 1, 0, 1, -1},                  // movsx rax, word [rcx+8]
    {"0F A3 C8", 3, K_MODRM},                                             // bt eax, ecx
    {"0F BA E0 05", 4, K_MODRM, 0, 1},                                    // bt eax, 5
    {"48 0F BA 6C 24 08 03", 7, K_MODRM | K_MEM, 1, 1, 4, -1},            // bts qword [rsp+8], 3
    {"F0 0F AB 01", 4, K_MODRM | K_MEM | K_LOCK, 0, 0, 1, -1},            // lock bts [rcx], eax
    {"0F BC C1", 3, K_MODRM},                                             // bsf
    {"0F BD C1", 3, K_MODRM},                                             // bsr
    {"F3 0F BC C1", 4, K_MODRM},                                          // tzcnt
    {"F3 0F BD C1", 4, K_MODRM},                                          // lzcnt
    {"F3 48 0F B8 C1", 5, K_MODRM},                                       // popcnt rax, rcx
    {"F0 0F C1 01", 4, K_MODRM | K_MEM | K_LOCK, 0, 0, 1, -1},            // lock xadd [rcx], eax
    {"F0 0F B0 11", 4, K_MODRM | K_MEM | K_LOCK, 0, 0, 1, -1},            // lock cmpxchg [rcx], dl
    {"F0 49 0F B1 BF 00 02 00 00", 9, K_MODRM | K_MEM | K_LOCK, 4, 0, 15, -1}, // lock cmpxchg [r15+0x200], rdi
    {"F0 48 0F C7 0E", 5, K_MODRM | K_MEM | K_LOCK, 0, 0, 6, -1},         // lock cmpxchg16b [rsi]
    {"0F C7 F0", 3, K_MODRM},                                             // rdrand eax
    {"0F C8", 2, 0},                                                      // bswap eax
    {"49 0F CF", 3, 0},                                                   // bswap r15
    {"0F 18 08", 3, K_MODRM | K_MEM, 0, 0, 0, -1},                        // prefetcht0 [rax]
    {"0F 0D 08", 3, K_MODRM | K_MEM, 0, 0, 0, -1},                        // prefetchw [rax]
    {"0F C3 01", 3, K_MODRM | K_MEM, 0, 0, 1, -1},                        // movnti [rcx], eax
    {"0F AE E8", 3, K_MODRM},                                             // lfence
    {"0F AE F0", 3, K_MODRM},                                             // mfence
    {"0F AE F8", 3, K_MODRM},                                             // sfence
    {"0F AE 5C 24 08", 5, K_MODRM | K_MEM, 1, 0, 4, -1},                  // stmxcsr [rsp+8]
    {"0F AE 38", 3, K_MODRM | K_MEM, 0, 0, 0, -1},                        // clflush [rax]
    {"0F A4 C1 04", 4, K_MODRM, 0, 1},                                    // shld ecx, eax, 4
    {"0F A5 C1", 3, K_MODRM},
    {"0F AC C1 04", 4, K_MODRM, 0, 1},                                    // shrd
    {"0F AF C1", 3, K_MODRM},                                             // imul
    {"0F A0", 2, 0},                                                      // push fs
    // --- SSE .. SSE4 ------------------------------------------------------------------------------
    {"0F 10 01", 3, K_MODRM | K_MEM, 0, 0, 1, -1},                        // movups xmm0, [rcx]
    {"0F 28 C1", 3, K_MODRM},                                             // movaps
    {"66 0F 6F 04 24", 5, K_MODRM | K_MEM | K_O16, 0, 0, 4, -1},          // movdqa xmm0, [rsp]
    {"F3 0F 10 05 00 00 00 00", 8, K_MODRM | K_MEM | K_RIP, 4, 0, -1, -1}, // movss xmm0, [rip]
    {"F2 0F 59 C1", 4, K_MODRM},                                          // mulsd
    {"66 0F EF C0", 4, K_MODRM | K_O16},                                  // pxor
    {"66 0F 70 C1 1B", 5, K_MODRM | K_O16, 0, 1},                         // pshufd
    {"0F 70 C1 1B", 4, K_MODRM, 0, 1},                                    // pshufw
    {"66 0F 73 D8 04", 5, K_MODRM | K_O16, 0, 1},                         // psrldq xmm0, 4
    {"66 0F 72 E0 05", 5, K_MODRM | K_O16, 0, 1},                         // psrad xmm0, 5
    {"66 0F 71 D0 03", 5, K_MODRM | K_O16, 0, 1},                         // psrlw xmm0, 3
    {"0F C2 C1 01", 4, K_MODRM, 0, 1},                                    // cmpltps
    {"66 0F C4 C0 02", 5, K_MODRM | K_O16, 0, 1},                         // pinsrw
    {"66 0F C5 C0 02", 5, K_MODRM | K_O16, 0, 1},                         // pextrw
    {"0F C6 C1 4E", 4, K_MODRM, 0, 1},                                    // shufps
    {"66 0F D6 07", 4, K_MODRM | K_MEM | K_O16, 0, 0, 7, -1},             // movq [rdi], xmm0
    {"F3 0F 7E 07", 4, K_MODRM | K_MEM, 0, 0, 7, -1},                     // movq xmm0, [rdi]
    {"66 48 0F 6E C0", 5, K_MODRM | K_O16},                               // movq xmm0, rax
    {"0F 77", 2, 0},                                                      // emms
    {"F3 0F 2C C0", 4, K_MODRM},                                          // cvttss2si
    {"66 0F 2E C1", 4, K_MODRM | K_O16},                                  // ucomisd
    {"F2 0F F0 01", 4, K_MODRM | K_MEM, 0, 0, 1, -1},                     // lddqu
    {"F2 0F 7C C1", 4, K_MODRM},                                          // haddps
    {"66 0F 38 00 C1", 5, K_MODRM | K_O16},                               // pshufb
    {"66 0F 38 17 C1", 5, K_MODRM | K_O16},                               // ptest
    {"F2 0F 38 F1 C1", 5, K_MODRM},                                       // crc32 eax, ecx
    {"F2 48 0F 38 F1 C1", 6, K_MODRM},                                    // crc32 rax, rcx
    {"0F 38 F0 01", 4, K_MODRM | K_MEM, 0, 0, 1, -1},                     // movbe eax, [rcx]
    {"66 0F 38 2A 01", 5, K_MODRM | K_MEM | K_O16, 0, 0, 1, -1},          // movntdqa
    {"66 0F 38 DC C1", 5, K_MODRM | K_O16},                               // aesenc
    {"66 0F 3A 0F C1 08", 6, K_MODRM | K_O16, 0, 1},                      // palignr
    {"66 0F 3A 16 C0 01", 6, K_MODRM | K_O16, 0, 1},                      // pextrd
    {"66 48 0F 3A 16 C0 01", 7, K_MODRM | K_O16, 0, 1},                   // pextrq
    {"66 0F 3A 0B C1 04", 6, K_MODRM | K_O16, 0, 1},                      // roundsd
    {"66 0F 3A 63 C1 0C", 6, K_MODRM | K_O16, 0, 1},                      // pcmpistri
    {"66 0F 3A 44 C1 00", 6, K_MODRM | K_O16, 0, 1},                      // pclmulqdq
    {"66 0F 3A 20 44 24 08 01", 8, K_MODRM | K_MEM | K_O16, 1, 1, 4, -1}, // pinsrb xmm0, [rsp+8], 1
    {"66 0F 78 C0 04 08", 6, K_MODRM | K_O16, 0, 2},                      // extrq xmm0, 4, 8 (SSE4a)
    {"F2 0F 79 C1", 4, K_MODRM},                                          // insertq (SSE4a)
    {"0F 78 C8", 3, K_MODRM | K_ODD},                                     // vmread
    // --- VEX --------------------------------------------------------------------------------------
    {"C5 FC 11 04 31", 5, K_MODRM | K_MEM | K_VEX, 0, 0, 1, 6},           // vmovups [rcx+rsi], ymm0
    {"C5 F8 77", 3, K_VEX},                                               // vzeroupper
    {"C5 FC 77", 3, K_VEX},                                               // vzeroall
    {"C4 E1 7C 77", 4, K_VEX},                                            // vzeroall, 3-byte VEX
    {"C5 FC 10 01", 4, K_MODRM | K_MEM | K_VEX, 0, 0, 1, -1},             // vmovups ymm0, [rcx]
    {"C5 F9 6F 05 00 00 00 00", 8, K_MODRM | K_MEM | K_RIP | K_VEX, 4, 0, -1, -1}, // vmovdqa xmm0, [rip]
    {"C4 E2 7D 18 05 00 00 00 00", 9, K_MODRM | K_MEM | K_RIP | K_VEX, 4, 0, -1, -1}, // vbroadcastss ymm0, [rip]
    {"C4 E2 79 18 01", 5, K_MODRM | K_MEM | K_VEX, 0, 0, 1, -1},          // vbroadcastss xmm0, [rcx]
    {"C4 E3 7D 18 C1 01", 6, K_MODRM | K_VEX, 0, 1},                      // vinsertf128
    {"C4 E3 FD 00 C1 4E", 6, K_MODRM | K_VEX, 0, 1},                      // vpermq
    {"C5 F9 70 C1 1B", 5, K_MODRM | K_VEX, 0, 1},                         // vpshufd
    {"C5 F1 73 D8 04", 5, K_MODRM | K_VEX, 0, 1},                         // vpsrldq
    {"C5 F1 72 E0 05", 5, K_MODRM | K_VEX, 0, 1},                         // vpsrad
    {"C5 F8 C2 C1 01", 5, K_MODRM | K_VEX, 0, 1},                         // vcmpltps
    {"C5 F9 C4 C0 01", 5, K_MODRM | K_VEX, 0, 1},                         // vpinsrw
    {"C5 F9 C5 C0 01", 5, K_MODRM | K_VEX, 0, 1},                         // vpextrw
    {"C5 F8 C6 C1 4E", 5, K_MODRM | K_VEX, 0, 1},                         // vshufps
    {"C5 F8 AE 54 24 08", 6, K_MODRM | K_MEM | K_VEX, 1, 0, 4, -1},       // vldmxcsr [rsp+8]
    {"C5 F8 90 C1", 4, K_MODRM | K_VEX},                                  // kmovw k0, k1
    {"C4 E2 F1 A9 C2", 5, K_MODRM | K_VEX},                               // vfmadd213sd
    {"C4 E2 75 B8 C2", 5, K_MODRM | K_VEX},                               // vfmadd231ps ymm
    {"C4 E2 70 F2 C2", 5, K_MODRM | K_VEX},                               // andn eax, ecx, edx
    {"C4 E2 F8 F7 C1", 5, K_MODRM | K_VEX},                               // bextr rax, rcx, rax
    {"C4 E3 FB F0 C1 05", 6, K_MODRM | K_VEX, 0, 1},                      // rorx rax, rcx, 5
    {"C4 E2 F9 F7 C1", 5, K_MODRM | K_VEX},                               // shlx rax, rcx, rax
    {"C4 E2 70 F3 C8", 5, K_MODRM | K_VEX},                               // blsr ecx, eax
    {"C4 E2 7D 92 04 88", 6, K_MODRM | K_MEM | K_VEX, 0, 0, 0, 1},        // vgatherdps ymm0, [rax+ymm1*4], ymm0
    {"C4 E2 7D 92 04 A0", 6, K_MODRM | K_MEM | K_VEX, 0, 0, 0, 4},        // VSIB index ymm4
    {"C4 E3 79 4A C1 20", 6, K_MODRM | K_VEX, 0, 1},                      // vblendvps (is4)
    {"C4 01 7C 10 04 08", 6, K_MODRM | K_MEM | K_VEX, 0, 0, 8, 9},        // vmovups ymm8, [r8+r9]
    {"67 C5 FC 10 01", 5, K_MODRM | K_MEM | K_VEX | K_A32, 0, 0, 1, -1},  // vmovups ymm0, [ecx]
    {"65 C5 FC 10 01", 5, K_MODRM | K_MEM | K_VEX | K_SEG, 0, 0, 1, -1},  // gs: vmovups
    // --- refused encodings ------------------------------------------------------------------------
    {"06", 0}, {"07", 0}, {"0E", 0}, {"16", 0}, {"17", 0}, {"1E", 0}, {"1F", 0}, {"27", 0},
    {"2F", 0}, {"37", 0}, {"3F", 0}, {"60", 0}, {"61", 0}, {"CE", 0}, {"D4 0A", 0}, {"D5 0A", 0},
    {"D6", 0},
    {"62 F1 7C 48 10 01", 0},                                             // EVEX
    {"82 C0 01", 0},
    {"9A 00 00 00 00 00 00", 0},                                          // far call ptr16:32
    {"EA 00 00 00 00 00 00", 0},                                          // far jmp ptr16:32
    {"8F E8 78 C2 C8 05", 0},                                             // XOP
    {"0F 0F C1 9E", 0},                                                   // 3DNow!
    {"0F 0E", 0},                                                         // femms
    {"0F 04", 0},
    {"0F FF C0", 0},                                                      // ud0: ModRM differs by vendor
    {"0F B8 C1", 0},                                                      // jmpe (popcnt needs F3)
    {"0F BA C0 05", 0},                                                   // 0F BA /0
    {"C6 C8 01", 0},                                                      // C6 /1
    {"C7 C8 01 00 00 00", 0},                                             // C7 /1
    {"FE D0", 0},                                                         // FE /2
    {"FF F8", 0},                                                         // FF /7
    {"FF D8", 0},                                                         // far call with a register
    {"C4 E8 78 10 01", 0},                                                // VEX map 8
    {"C4 E0 78 10 01", 0},                                                // VEX map 0
    {"66 C5 F9 6F 01", 0},                                                // 66 before VEX
    {"F0 C5 F8 10 01", 0},                                                // lock before VEX
    {"48 C5 F8 10 01", 0},                                                // REX before VEX
    {"C5 F8 0B", 0},                                                      // undefined VEX opcode
    {"48 66 90", 0},                                                      // REX then prefix
    {"48 48 90", 0},                                                      // two REX
    {"E8 00 00", 0},                                                      // truncated
    {"66", 0},
    {"F0", 0},
};

static u32 parse_hex(const char* s, u8* out, u32 cap) {
    u32 n = 0;
    while (*s) {
        if (*s == ' ') {
            s++;
            continue;
        }
        if (n == cap)
            break;
        out[n++] = (u8)strtoul(s, nullptr, 16);
        s += 2;
    }
    return n;
}

static void test_table() {
    u32 count = 0;
    for (const Case& c : k_cases) {
        count++;
        u8 bytes[32];
        u32 n = parse_hex(c.hex, bytes, 20);
        X86Insn d;
        bool ok = x86_decode(bytes, bytes + n, &d);
        if (c.length == 0) {
            if (ok) {
                printf("FAIL x86 '%s': decoded (length %u), expected a refusal\n", c.hex, d.length);
                g_failures++;
            }
            continue;
        }
        if (!ok) {
            printf("FAIL x86 '%s': refused, expected length %u\n", c.hex, c.length);
            g_failures++;
            continue;
        }
        bool good = d.length == c.length && insn_flags(d) == c.flags && d.disp_size == c.disp &&
                    d.imm_size == c.imm;
        if (c.flags & K_MEM)
            good = good && d.base == c.base && d.index == c.index;
        else
            good = good && d.base == -1 && d.index == -1;
        if (c.flags & K_REL)
            good = good && d.rel_target_delta == c.rel && d.rel_size == c.imm;
        if (!good) {
            printf("FAIL x86 '%s': length %u (want %u) flags 0x%x (want 0x%x) disp %u (want %u) imm %u "
                   "(want %u) base %d index %d rel %lld\n",
                   c.hex, d.length, c.length, insn_flags(d), c.flags, d.disp_size, c.disp, d.imm_size, c.imm,
                   d.base, d.index, (long long)d.rel_target_delta);
            g_failures++;
            continue;
        }
        // Field offsets must lie inside the instruction, in order.
        CHECK(d.opcode_offset < d.length);
        CHECK(!d.has_modrm || (d.modrm_offset > d.opcode_offset && d.modrm_offset < d.length));
        CHECK(!d.disp_size || d.disp_offset + d.disp_size <= d.length);
        CHECK(!d.imm_size || d.imm_offset + d.imm_size == d.length);
        // Every shorter view of the bytes is truncated and must be refused; trailing bytes change nothing.
        for (u32 cut = 0; cut < c.length; cut++) {
            X86Insn t;
            if (x86_decode(bytes, bytes + cut, &t)) {
                printf("FAIL x86 '%s': decoded from only %u bytes\n", c.hex, cut);
                g_failures++;
                break;
            }
        }
        memset(bytes + n, 0xCC, sizeof(bytes) - n);
        X86Insn t;
        CHECK(x86_decode(bytes, bytes + sizeof(bytes), &t) && t.length == c.length);
    }
    CHECK(count >= 120);

    // A few field-level checks the table doesn't cover.
    u8 b[16];
    X86Insn d;
    u32 n = parse_hex("F0 49 0F B1 BF 00 02 00 00", b, 16);
    CHECK(x86_decode(b, b + n, &d) && d.prefix_bytes == 1 && d.rex == 0x49 && d.map == 1 && d.opcode == 0xB1 &&
          d.opcode_offset == 3 && d.modrm_offset == 4 && d.modrm == 0xBF && d.disp_offset == 5);
    n = parse_hex("C4 E3 FD 00 C1 4E", b, 16);
    CHECK(x86_decode(b, b + n, &d) && d.map == 3 && d.opcode == 0x00 && d.opcode_offset == 3 && d.rex == 0x48 &&
          d.vex_l && d.vex_vvvv == 0 && d.imm_offset == 5);
    n = parse_hex("C4 01 7C 10 04 08", b, 16);
    CHECK(x86_decode(b, b + n, &d) && d.rex == 0x47 && d.has_sib && d.sib == 0x08 && d.scale == 1);
    n = parse_hex("C5 F1 73 D8 04", b, 16);
    CHECK(x86_decode(b, b + n, &d) && d.map == 1 && d.vex_vvvv == 1 && !d.vex_l && d.rex == 0x40);
    n = parse_hex("66 0F 38 00 C1", b, 16);
    CHECK(x86_decode(b, b + n, &d) && d.map == 2 && d.opcode == 0x00 && d.opcode_offset == 3);
    n = parse_hex("8B 84 8E 00 01 00 00", b, 16);
    CHECK(x86_decode(b, b + n, &d) && d.scale == 4 && d.disp_offset == 3);
    n = parse_hex("65 48 8B 04 25 30 00 00 00", b, 16);
    CHECK(x86_decode(b, b + n, &d) && d.segment_byte == 0x65 && d.prefix_bytes == 1);
    n = parse_hex("C6 05 10 00 00 00 01", b, 16);
    CHECK(x86_decode(b, b + n, &d) && d.disp_offset == 2 && d.imm_offset == 6); // disp before imm
    CHECK(!x86_decode(b, b, &d));                                                // empty range
    printf("x86 table: %u cases\n", count);
}

// --- sweep over unwind-table functions --------------------------------------------------------------

struct SweepFail {
    u32 begin, at;
    u8 bytes[16];
    u32 nbytes;
};

// Decodes every RUNTIME_FUNCTION range of a mapped image linearly. Returns the percentage of functions
// whose instruction boundaries land exactly on their end, or exactly on the start of a switch table the
// function's own code addresses. MSVC places those tables (32-bit RVAs, byte indices) inside the function
// range after its code and reads them as [image base + index*scale + table RVA]: a disp32 with base and
// index registers that points forward into the function marks where code ends.
static double sweep_image(const u8* image, const char* name) {
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)image;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(image + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const RUNTIME_FUNCTION* funcs = (const RUNTIME_FUNCTION*)(image + dir.VirtualAddress);
    u32 count = dir.Size / sizeof(RUNTIME_FUNCTION);

    u32 good = 0, with_tables = 0, insns = 0, nfail = 0;
    SweepFail fails[10];
    for (u32 i = 0; i < count; i++) {
        const u8* p = image + funcs[i].BeginAddress;
        const u8* end = image + funcs[i].EndAddress;
        const u8* code_end = end; // lowered to the first table the code addresses
        const u8* insn = p;
        bool ok = true;
        while (p < code_end) {
            insn = p;
            X86Insn d;
            if (!x86_decode(p, end, &d)) {
                ok = false;
                break;
            }
            insns++;
            if (d.mem_operand && !d.rip_relative && d.base >= 0 && d.index >= 0 && d.disp_size == 4) {
                u32 rva;
                memcpy(&rva, p + d.disp_offset, 4);
                const u8* table = image + rva;
                if (table > p && table < code_end)
                    code_end = table;
            }
            p += d.length;
        }
        if (ok && p == code_end) {
            good++;
            with_tables += code_end != end;
            continue;
        }
        if (nfail < ARRAY_COUNT(fails)) {
            SweepFail& f = fails[nfail];
            f.begin = funcs[i].BeginAddress;
            f.at = (u32)(insn - image);
            // Bytes of the instruction that failed or ran past the end. Reading on to the end of the page
            // holding the function's last byte is always safe, and shows an overshooting instruction whole.
            const u8* limit = (const u8*)ALIGN_UP((uptr)end, (uptr)4096);
            f.nbytes = 0;
            while (f.nbytes < 16 && insn + f.nbytes < limit) {
                f.bytes[f.nbytes] = insn[f.nbytes];
                f.nbytes++;
            }
        }
        nfail++;
    }
    double pct = count ? 100.0 * good / count : 0.0;
    printf("x86 sweep %s: %u/%u functions (%.3f%%) decode exactly (%u of them up to an embedded switch table), "
           "%u instructions, %u failed\n",
           name, good, count, pct, with_tables, insns, nfail);
    for (u32 i = 0; i < nfail && i < ARRAY_COUNT(fails); i++) {
        const SweepFail& f = fails[i];
        printf("  function rva 0x%x: fails at rva 0x%x:", f.begin, f.at);
        for (u32 j = 0; j < f.nbytes; j++)
            printf(" %02X", f.bytes[j]);
        printf("\n");
    }
    return pct;
}

static void test_sweep_self() {
    double pct = sweep_image((const u8*)GetModuleHandleW(nullptr), "self");
    CHECK(pct >= 99.0);
}

// Images named on the command line are mapped as images (no code runs, no imports resolved) and swept too.
static void test_sweep_file(const char* path) {
    HMODULE m = LoadLibraryExA(path, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!m) {
        printf("FAIL x86 sweep: cannot map %s (%lu)\n", path, GetLastError());
        g_failures++;
        return;
    }
    // Data-file mappings tag the module handle's low bits; the image starts at the aligned address.
    const u8* image = (const u8*)((uptr)m & ~(uptr)0xFFFF);
    double pct = sweep_image(image, path);
    CHECK(pct >= 99.0);
    FreeLibrary(m);
}

int main(int argc, char** argv) {
    test_table();
    test_sweep_self();
    for (int i = 1; i < argc; i++)
        test_sweep_file(argv[i]);
    if (g_failures)
        printf("x86_length: %d failures\n", g_failures);
    else
        printf("x86_length: all passed\n");
    return g_failures ? 1 : 0;
}
