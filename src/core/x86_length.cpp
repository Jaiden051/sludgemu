// x86-64 instruction length/shape decoder (see x86_length.h). One table entry per opcode byte for the
// one-byte and 0F maps says whether ModRM follows and what kind of immediate; the handful of opcodes whose
// shape depends on the ModRM reg field or on a mandatory prefix are marked GRP and finished in code.

#include "core/x86_length.h"

#include <string.h>

// Table entry bits. 0 = invalid in 64-bit mode (or a prefix/escape byte, consumed before the lookup).
static constexpr u16 OK = 0x0001;  // valid
static constexpr u16 MR = 0x0002;  // ModRM follows
static constexpr u16 ODD = 0x0004; // privileged or odd: callers must not relocate it
static constexpr u16 GRP = 0x0008; // shape depends on ModRM.reg or a prefix: finished in x86_decode
static constexpr u16 IMM_SHIFT = 4;
static constexpr u16 IMM_MASK = 0xF << IMM_SHIFT;

// Immediate kinds (bits 4..7 of an entry).
static constexpr u16 IMM_NONE = 0;
static constexpr u16 IMM_B = 1;     // 1 byte
static constexpr u16 IMM_W = 2;     // 2 bytes
static constexpr u16 IMM_Z = 3;     // 4 bytes, 2 with a 66 prefix unless REX.W
static constexpr u16 IMM_V = 4;     // MOV r, imm: 8 bytes with REX.W, else like IMM_Z
static constexpr u16 IMM_WB = 5;    // ENTER: 2 + 1 bytes
static constexpr u16 IMM_MOFFS = 6; // absolute address: 8 bytes, 4 with a 67 prefix (kept as the displacement)
static constexpr u16 IMM_REL8 = 7;
static constexpr u16 IMM_REL32 = 8; // always 4 in 64-bit mode, a 66 prefix doesn't shorten it

// Shorthands for the tables. X = invalid; P = prefix or escape byte, handled before the table lookup.
static constexpr u16 X = 0;
static constexpr u16 P = 0;
static constexpr u16 V = OK;
static constexpr u16 M = OK | MR;
static constexpr u16 IB = OK | (IMM_B << IMM_SHIFT);
static constexpr u16 IW = OK | (IMM_W << IMM_SHIFT);
static constexpr u16 IZ = OK | (IMM_Z << IMM_SHIFT);
static constexpr u16 IV = OK | (IMM_V << IMM_SHIFT);
static constexpr u16 IWB = OK | (IMM_WB << IMM_SHIFT);
static constexpr u16 MIB = M | IB;
static constexpr u16 MIZ = M | IZ;
static constexpr u16 MO = OK | (IMM_MOFFS << IMM_SHIFT);
static constexpr u16 J8 = OK | (IMM_REL8 << IMM_SHIFT);
static constexpr u16 J32 = OK | (IMM_REL32 << IMM_SHIFT);
static constexpr u16 VO = OK | ODD;
static constexpr u16 MOD = M | ODD;
static constexpr u16 MG = M | GRP;
static constexpr u16 MOG = MOD | GRP;
static constexpr u16 MIBG = MIB | GRP;
static constexpr u16 IBO = IB | ODD;
static constexpr u16 IWO = IW | ODD;

// clang-format off
// One-byte opcode map in 64-bit mode.
static const u16 k_one_byte[256] = {
    /* 00 */ M,    M,    M,    M,    IB,   IZ,   X,    X,    M,    M,    M,    M,    IB,   IZ,   X,    P,
    /* 10 */ M,    M,    M,    M,    IB,   IZ,   X,    X,    M,    M,    M,    M,    IB,   IZ,   X,    X,
    /* 20 */ M,    M,    M,    M,    IB,   IZ,   P,    X,    M,    M,    M,    M,    IB,   IZ,   P,    X,
    /* 30 */ M,    M,    M,    M,    IB,   IZ,   P,    X,    M,    M,    M,    M,    IB,   IZ,   P,    X,
    /* 40 */ P,    P,    P,    P,    P,    P,    P,    P,    P,    P,    P,    P,    P,    P,    P,    P,
    /* 50 */ V,    V,    V,    V,    V,    V,    V,    V,    V,    V,    V,    V,    V,    V,    V,    V,
    /* 60 */ X,    X,    X,    M,    P,    P,    P,    P,    IZ,   MIZ,  IB,   MIB,  VO,   VO,   VO,   VO,
    /* 70 */ J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,   J8,
    /* 80 */ MIB,  MIZ,  X,    MIB,  M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    MOD,  MG,
    /* 90 */ V,    V,    V,    V,    V,    V,    V,    V,    V,    V,    X,    V,    V,    V,    V,    V,
    /* A0 */ MO,   MO,   MO,   MO,   V,    V,    V,    V,    IB,   IZ,   V,    V,    V,    V,    V,    V,
    /* B0 */ IB,   IB,   IB,   IB,   IB,   IB,   IB,   IB,   IV,   IV,   IV,   IV,   IV,   IV,   IV,   IV,
    /* C0 */ MIB,  MIB,  IW,   V,    P,    P,    MG,   MG,   IWB,  V,    IWO,  VO,   V,    IBO,  X,    VO,
    /* D0 */ M,    M,    M,    M,    X,    X,    X,    V,    M,    M,    M,    M,    M,    M,    M,    M,
    /* E0 */ J8,   J8,   J8,   J8,   IBO,  IBO,  IBO,  IBO,  J32,  J32,  X,    J8,   VO,   VO,   VO,   VO,
    /* F0 */ P,    VO,   P,    P,    VO,   V,    MG,   MG,   V,    V,    VO,   VO,   V,    V,    MG,   MG,
};

// Two-byte (0F) opcode map, legacy encoding. 0F 38 and 0F 3A are escapes into the three-byte maps.
static const u16 k_two_byte[256] = {
    /* 00 */ MOG,  MG,   MOD,  MOD,  X,    VO,   VO,   VO,   VO,   VO,   X,    V,    X,    M,    X,    X,
    /* 10 */ M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,
    /* 20 */ MOD,  MOD,  MOD,  MOD,  X,    X,    X,    X,    M,    M,    M,    M,    M,    M,    M,    M,
    /* 30 */ VO,   V,    VO,   VO,   VO,   VO,   X,    VO,   P,    X,    P,    X,    X,    X,    X,    X,
    /* 40 */ M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,
    /* 50 */ M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,
    /* 60 */ M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,
    /* 70 */ MIB,  MIB,  MIB,  MIB,  M,    M,    M,    V,    MG,   MG,   X,    X,    M,    M,    M,    M,
    /* 80 */ J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,  J32,
    /* 90 */ M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,
    /* A0 */ V,    V,    V,    M,    MIB,  M,    X,    X,    V,    V,    VO,   M,    MIB,  M,    M,    M,
    /* B0 */ M,    M,    M,    M,    M,    M,    M,    M,    MG,   M,    MIBG, M,    M,    M,    M,    M,
    /* C0 */ M,    M,    MIB,  M,    MIB,  MIB,  MIB,  M,    V,    V,    V,    V,    V,    V,    V,    V,
    /* D0 */ M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,
    /* E0 */ M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,
    /* F0 */ M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    M,    X,
};
// clang-format on

// VEX map 1 (0F): every defined opcode has ModRM except 77 (vzeroupper/vzeroall). The imm8 forms are the
// shuffles, shifts by immediate, compares and inserts/extracts of the legacy map. Undefined opcodes fail
// so that a desynchronized walk is caught instead of producing a plausible length.
static u16 vex_map1_entry(u8 op) {
    if (op == 0x77)
        return V;
    if ((op >= 0x70 && op <= 0x73) || op == 0xC2 || (op >= 0xC4 && op <= 0xC6))
        return MIB;
    if ((op >= 0x10 && op <= 0x17) || (op >= 0x28 && op <= 0x2F) || (op >= 0x50 && op <= 0x7F) ||
        (op >= 0xD0 && op <= 0xFE) || op == 0xAE)
        return (op >= 0x78 && op <= 0x7B) ? X : M;
    // Opmask register instructions (kand/kor/kmov/kortest/...) are VEX-encoded too.
    if (op == 0x41 || op == 0x42 || (op >= 0x44 && op <= 0x47) || op == 0x4A || op == 0x4B ||
        (op >= 0x90 && op <= 0x93) || op == 0x98 || op == 0x99)
        return M;
    return X;
}

static bool is_legacy_prefix(u8 b) {
    switch (b) {
    case 0x26: case 0x2E: case 0x36: case 0x3E: case 0x64: case 0x65:
    case 0x66: case 0x67: case 0xF0: case 0xF2: case 0xF3:
        return true;
    default:
        return false;
    }
}

static s64 read_signed(const u8* p, u8 size) {
    if (size == 1)
        return (s8)p[0];
    s32 v;
    memcpy(&v, p, 4);
    return v;
}

bool x86_decode(const u8* p, const u8* end, X86Insn* out) {
    memset(out, 0, sizeof(*out));
    out->base = -1;
    out->index = -1;
    // An instruction is at most 15 bytes: nothing past that is ever read.
    usize avail = end > p ? (usize)(end - p) : 0;
    if (avail > 15)
        avail = 15;
    u32 at = 0;

    // Legacy prefixes, any order. Of F2/F3 the last one is the one a mandatory-prefix opcode sees.
    u8 last_rep = 0;
    for (;;) {
        if (at >= avail)
            return false;
        u8 b = p[at];
        if (!is_legacy_prefix(b))
            break;
        switch (b) {
        case 0xF0: out->lock = true; break;
        case 0xF2: out->repne = true; last_rep = b; break;
        case 0xF3: out->rep = true; last_rep = b; break;
        case 0x66: out->opsize16 = true; break;
        case 0x67: out->addr32 = true; break;
        default: out->segment = true; out->segment_byte = b; break;
        }
        at++;
    }
    out->prefix_bytes = (u8)at;

    // REX must come right before the opcode. A REX followed by another prefix or REX is ignored by the
    // CPU; compilers never emit that, so it is refused rather than modelled.
    if ((p[at] & 0xF0) == 0x40) {
        out->rex = p[at++];
        if (at >= avail)
            return false;
        if (is_legacy_prefix(p[at]) || (p[at] & 0xF0) == 0x40)
            return false;
    }

    u8 b = p[at];
    u16 entry;
    if (b == 0xC4 || b == 0xC5) {
        // In 64-bit mode C4/C5 are always VEX (LES/LDS don't exist). 66/F2/F3/F0/REX before VEX #UD.
        if (out->lock || out->opsize16 || out->rep || out->repne || out->rex)
            return false;
        u32 vex_len = b == 0xC5 ? 2u : 3u;
        if (at + vex_len >= avail) // the VEX bytes and the opcode
            return false;
        u8 v1 = p[at + 1];
        u8 w = 0, inv_rxb, last;
        if (b == 0xC5) {
            inv_rxb = (u8)((v1 & 0x80) | 0x60);
            last = v1;
            out->map = 1;
        } else {
            inv_rxb = v1 & 0xE0;
            u8 mmmmm = v1 & 0x1F;
            if (mmmmm < 1 || mmmmm > 3) // other maps are reserved
                return false;
            out->map = mmmmm;
            last = p[at + 2];
            w = last >> 7;
        }
        u8 rxb = (u8)(~inv_rxb >> 5) & 7;
        out->rex = (u8)(0x40 | (w << 3) | rxb);
        out->vex = true;
        out->vex_vvvv = (u8)(~last >> 3) & 0xF;
        out->vex_l = (last & 0x04) != 0;
        at += vex_len;
        out->opcode = p[at];
        out->opcode_offset = (u8)at;
        at++;
        if (out->map == 1)
            entry = vex_map1_entry(out->opcode);
        else if (out->map == 2)
            entry = M;
        else
            entry = MIB;
    } else if (b == 0x0F) {
        if (at + 1 >= avail)
            return false;
        u8 b2 = p[at + 1];
        if (b2 == 0x38 || b2 == 0x3A) {
            if (at + 2 >= avail)
                return false;
            // Every 0F38 instruction has ModRM and no immediate; every 0F3A one has ModRM and imm8.
            out->map = b2 == 0x38 ? 2 : 3;
            out->opcode = p[at + 2];
            out->opcode_offset = (u8)(at + 2);
            at += 3;
            entry = b2 == 0x38 ? M : MIB;
        } else {
            out->map = 1;
            out->opcode = b2;
            out->opcode_offset = (u8)(at + 1);
            at += 2;
            entry = k_two_byte[b2]; // 0F 0F (3DNow!) is X
        }
    } else {
        out->map = 0;
        out->opcode = b;
        out->opcode_offset = (u8)at;
        at++;
        entry = k_one_byte[b]; // 62 (EVEX) and the 32-bit-only opcodes are X
    }
    if (!(entry & OK))
        return false;

    bool rex_w = (out->rex & 0x08) != 0;
    u8 op = out->opcode;
    u8 map = out->map;
    bool legacy = !out->vex;

    // ModRM, SIB, displacement.
    u8 reg = 0, mod = 0;
    if (entry & MR) {
        if (at >= avail)
            return false;
        u8 modrm = p[at];
        out->has_modrm = true;
        out->modrm = modrm;
        out->modrm_offset = (u8)at;
        at++;
        mod = modrm >> 6;
        reg = (modrm >> 3) & 7;
        u8 rm = modrm & 7;
        if (mod != 3) {
            out->mem_operand = true;
            u8 disp = mod == 1 ? 1 : mod == 2 ? 4 : 0;
            if (rm == 4) {
                if (at >= avail)
                    return false;
                u8 sib = p[at++];
                out->has_sib = true;
                out->sib = sib;
                u8 idx = (u8)(((sib >> 3) & 7) | ((out->rex & 0x02) << 2));
                u8 sbase = sib & 7;
                // VSIB (AVX2 gathers): the index is always a vector register, idx 4 included.
                bool vsib = out->vex && map == 2 && op >= 0x90 && op <= 0x93;
                if (idx != 4 || vsib) {
                    out->index = (s8)idx;
                    out->scale = (u8)(1u << (sib >> 6));
                }
                if (sbase == 5 && mod == 0)
                    disp = 4; // no base, disp32
                else
                    out->base = (s8)(sbase | ((out->rex & 0x01) << 3));
            } else if (rm == 5 && mod == 0) {
                out->rip_relative = true;
                disp = 4;
            } else {
                out->base = (s8)(rm | ((out->rex & 0x01) << 3));
            }
            if (disp) {
                out->disp_offset = (u8)at;
                out->disp_size = disp;
                at += disp;
            }
        }
    }

    u16 imm = (u16)((entry & IMM_MASK) >> IMM_SHIFT);

    // Opcodes whose shape depends on ModRM.reg or on a mandatory prefix.
    if (entry & GRP) {
        if (map == 0) {
            switch (op) {
            case 0x8F: // pop r/m is /0; any other reg value is the XOP escape
                if (reg != 0)
                    return false;
                break;
            case 0xC6: // mov r/m8, imm8 (/0); xabort imm8 (C6 F8)
            case 0xC7: // mov r/m, imm32 (/0); xbegin rel (C7 F8)
                if (reg == 0) {
                    imm = op == 0xC6 ? IMM_B : IMM_Z;
                } else if (out->modrm == 0xF8) {
                    imm = op == 0xC6 ? IMM_B : IMM_Z;
                    if (op == 0xC7)
                        out->privileged_or_odd = true; // xbegin's fallback address is a hidden relative target
                } else {
                    return false;
                }
                break;
            case 0xF6: // test r/m, imm (/0, /1) carries an immediate; not/neg/mul/imul/div/idiv don't
            case 0xF7:
                if (reg <= 1)
                    imm = op == 0xF6 ? IMM_B : IMM_Z;
                break;
            case 0xFE: // inc/dec r/m8 only
                if (reg > 1)
                    return false;
                break;
            case 0xFF:
                if (reg == 7)
                    return false;
                if ((reg == 3 || reg == 5) && mod == 3) // far call/jmp need a memory operand
                    return false;
                break;
            }
        } else if (map == 1 && legacy) {
            switch (op) {
            case 0x00: // sldt/str/lldt/ltr/verr/verw
                if (reg >= 6)
                    return false;
                break;
            case 0x01: {
                // Mostly system instructions; the user-mode ones are a few register forms.
                u8 m = out->modrm;
                bool user = m == 0xD0 || m == 0xD5 || m == 0xD6 || m == 0xE8 || m == 0xEE || m == 0xEF ||
                            m == 0xF9;
                if (!user)
                    out->privileged_or_odd = true;
                break;
            }
            case 0x78: // 66/F2: SSE4a extrq/insertq with two imm8; otherwise vmread
                if (out->opsize16 || last_rep == 0xF2)
                    imm = IMM_W;
                else
                    out->privileged_or_odd = true;
                break;
            case 0x79: // 66/F2: SSE4a extrq/insertq register forms; otherwise vmwrite
                if (!(out->opsize16 || last_rep == 0xF2))
                    out->privileged_or_odd = true;
                break;
            case 0xB8: // popcnt needs F3; without it this is jmpe (IA-64 only)
                if (last_rep != 0xF3)
                    return false;
                break;
            case 0xBA: // bt/bts/btr/btc r/m, imm8 are /4../7
                if (reg < 4)
                    return false;
                break;
            }
        }
    }

    u8 imm_size = 0;
    switch (imm) {
    case IMM_NONE: break;
    case IMM_B: imm_size = 1; break;
    case IMM_W: imm_size = 2; break;
    case IMM_Z: imm_size = (out->opsize16 && !rex_w) ? 2 : 4; break;
    case IMM_V: imm_size = rex_w ? 8 : out->opsize16 ? 2 : 4; break;
    case IMM_WB: imm_size = 3; break;
    case IMM_MOFFS: break;
    case IMM_REL8: imm_size = 1; break;
    case IMM_REL32: imm_size = 4; break;
    }
    if (imm == IMM_MOFFS) {
        out->moffs = true;
        out->disp_offset = (u8)at;
        out->disp_size = out->addr32 ? 4 : 8;
        at += out->disp_size;
    }
    if (imm_size) {
        out->imm_offset = (u8)at;
        out->imm_size = imm_size;
        at += imm_size;
    }
    if (at > avail) // truncated, or longer than 15 bytes
        return false;
    out->length = (u8)at;
    if (entry & ODD)
        out->privileged_or_odd = true;

    // Control flow.
    if (imm == IMM_REL8 || imm == IMM_REL32) {
        out->rel_branch = true;
        out->rel_size = imm_size;
        out->rel_target_delta = read_signed(p + out->imm_offset, imm_size);
    }
    if (map == 0) {
        if ((op >= 0x70 && op <= 0x7F) || (op >= 0xE0 && op <= 0xE3)) {
            out->is_cond = true;
        } else if (op == 0xE8) {
            out->is_call = true;
        } else if (op == 0xE9 || op == 0xEB) {
            out->is_jump = true;
            out->stops = true;
        } else if (op == 0xC2 || op == 0xC3 || op == 0xCA || op == 0xCB || op == 0xCF) {
            out->is_ret = true;
            out->stops = true;
        } else if (op == 0xCC || op == 0xF4) {
            out->stops = true;
        } else if (op == 0xFF && reg >= 2 && reg <= 5) {
            out->indirect = true;
            if (reg <= 3) {
                out->is_call = true;
            } else {
                out->is_jump = true;
                out->stops = true;
            }
            if (reg == 3 || reg == 5)
                out->privileged_or_odd = true; // far call/jmp
        }
    } else if (map == 1 && legacy) {
        if (op >= 0x80 && op <= 0x8F)
            out->is_cond = true;
        else if (op == 0x0B || op == 0xB9) // ud2, ud1
            out->stops = true;
    }
    return true;
}
