#pragma once

// Length and shape decoder for one x86-64 instruction of 64-bit user-mode compiler output (general
// purpose, x87, SSE..SSE4.2, AVX/AVX2/FMA/BMI in VEX form). It exists to relocate instructions: code
// that copies a few instructions somewhere else must know exactly where each one ends, which bytes are a
// RIP-relative displacement or a relative branch target to re-aim, and which instructions it must refuse
// to move. It never guesses: an encoding it doesn't know for certain (EVEX, XOP, 3DNow!, opcodes that
// are invalid in 64-bit mode, bytes that run past the end) is a failed decode, not a best-effort length.

#include "common/types.h"

struct X86Insn {
    u8 length;       // whole instruction, 1..15
    u8 prefix_bytes; // legacy prefixes before REX/VEX (66, 67, F0, F2, F3, segment overrides)
    // REX byte, or 0. VEX instructions get one synthesized from their inverted R/X/B bits and W, so that
    // operand register numbers come from the same bits for both encodings.
    u8 rex;
    bool vex; // VEX2 (C5) or VEX3 (C4) encoded
    u8 vex_vvvv;      // VEX extra source register (already un-inverted), 0 otherwise
    bool vex_l;       // VEX.L: 256-bit operation
    bool lock;        // F0
    bool opsize16;    // 66
    bool addr32;      // 67
    bool rep;         // F3 present
    bool repne;       // F2 present
    bool segment;     // a segment override is present (FS/GS, or a null CS/DS/ES/SS one)
    u8 segment_byte;  // the last segment override byte (0x64 FS, 0x65 GS, ...), 0 if none
    u8 map;           // 0 = one-byte, 1 = 0F, 2 = 0F38, 3 = 0F3A
    u8 opcode;        // opcode byte within the map
    u8 opcode_offset; // offset of that opcode byte from the instruction start

    bool has_modrm;
    u8 modrm;
    u8 modrm_offset;
    bool has_sib;
    u8 sib;
    // Memory displacement. 1 or 4 bytes after ModRM/SIB; for the moffs forms of MOV (A0-A3, `moffs` set)
    // the absolute address is kept here too: 8 bytes, or 4 with a 67 prefix.
    u8 disp_offset, disp_size;
    // Immediate bytes (1, 2, 3 for ENTER, 4 or 8). For relative branches this is the branch displacement.
    u8 imm_offset, imm_size;
    bool rip_relative; // ModRM mod=00 rm=101: disp32 is relative to the next instruction
    bool mem_operand;  // ModRM names memory (mod != 3)
    bool moffs;        // MOV with an absolute address in place of ModRM (A0-A3)
    // Register numbers 0..15 of the memory operand, -1 if none (base is -1 for RIP-relative and for an
    // absolute disp32). For VSIB (AVX2 gathers) index names a vector register.
    s8 base, index;
    u8 scale; // 1, 2, 4 or 8 when there is an index, else 0

    // Control flow.
    bool rel_branch; // jmp/jcc/call/loop/jrcxz with a relative target
    bool is_call;    // any call (relative or indirect)
    bool is_ret;     // ret/retf/iret
    bool is_jump;    // unconditional jmp (relative or indirect)
    bool is_cond;    // conditional relative branch (jcc, loop*, jrcxz)
    bool indirect;   // indirect jmp/call (FF /2../5)
    u8 rel_size;     // 1 or 4 for rel_branch
    s64 rel_target_delta; // target minus the address of the NEXT instruction (the signed displacement)
    bool stops;           // execution does not continue to the next instruction: jmp, ret, int3, ud2, hlt
    // System and odd instructions callers must not relocate: syscall/sysenter, int n, in/out, hlt, cli/sti,
    // far transfers, descriptor-table and control-register access, xbegin (a hidden relative target), ...
    bool privileged_or_odd;
};

// Decodes one instruction at p; never reads at or past end. Returns false when the bytes can't be
// decoded with certainty (unknown or invalid opcode, EVEX/XOP/3DNow!, truncated, longer than 15 bytes).
bool x86_decode(const u8* p, const u8* end, X86Insn* out);
