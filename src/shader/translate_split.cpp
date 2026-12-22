// Console shader translation: which wave64 programs may run as split waves, every console wave of 64 lanes
// as two desktop waves of 32 that know nothing of each other.
//
// Desktop waves of 32 can also run a wave64 program with two lanes per thread, which emits every vector
// instruction twice: twice the code to compile, twice the registers alive. Split waves emit it once.
//
// What a lane computes doesn't depend on how many lanes run beside it unless the program looks at them.
// Where it does so through one lane's value (v_readfirstlane) or by asking whether any lane is on, smaller
// waves are as good: groups here have several waves, which do that each for themselves already. Only code
// that takes a mask for the number its 64 bits make, or numbers for a mask, or that counts lanes or reads
// chosen ones, needs the wave whole.
//
// So the analysis follows what every scalar register may hold, a mask, a number or, by the path taken,
// either; a register that may hold either is read as whichever the instruction reading it wants (compiled
// code knows which path it came by). The lane's index in its wave (v_mbcnt of a full mask) stays 0..63.

#include <stdlib.h>
#include <string.h>

#include "shader/translate_internal.h"

// What a register may hold; none of them: not written yet.
enum : u8 {
    HOLDS_NUMBER = 1,
    HOLDS_MASK = 2,
    HOLDS_EITHER = HOLDS_NUMBER | HOLDS_MASK,
};

struct SplitState {
    u8 holds[128]; // per SGPR
    bool reached;
};

struct SplitAnalysis {
    const Translator* t;
    u8* spilled; // per spill slot and lane, what the program parks there anywhere
    bool changed;
    bool checking; // the registers' contents are known: look for what split waves can't run
    bool whole;    // found some
};

static u32 width(const RdnaOperand& o) {
    return o.count ? o.count : 1u;
}

static bool is_exec(const RdnaOperand& o) {
    return is_scalar_register(o) && (o.reg == SRC_EXEC_LO || o.reg == SRC_EXEC_HI);
}

// What a scalar operand may hold: constants of equal bits are full or empty masks as well.
static u8 held(const SplitState& s, const RdnaOperand& o) {
    if (o.kind == OPND_INLINE)
        return o.reg == SRC_ZERO || o.reg == SRC_INT_MAX + 1 ? HOLDS_EITHER : HOLDS_NUMBER;
    if (o.kind == OPND_LITERAL)
        return o.value == 0 || o.value == ~0u ? HOLDS_EITHER : HOLDS_NUMBER;
    if (is_exec(o))
        return HOLDS_MASK;
    if (!is_scalar_register(o) || o.reg == SRC_NULL)
        return HOLDS_NUMBER;
    u8 all = 0;
    for (u32 k = 0; k < width(o); k++)
        all |= s.holds[(o.reg + k) & 127];
    return all;
}

static void expect(SplitAnalysis& a, const SplitState& s, const RdnaOperand& o, u8 wanted) {
    u8 h = held(s, o);
    a.whole |= a.checking && h && !(h & wanted);
}

static void reject(SplitAnalysis& a) {
    a.whole |= a.checking;
}

static void write(SplitState& s, const RdnaOperand& o, u8 what) {
    if (is_scalar_register(o))
        for (u32 k = 0; k < width(o); k++)
            s.holds[(o.reg + k) & 127] = what;
}

static bool is_saveexec(RdnaOp op) {
    return (op >= OP_S_AND_SAVEEXEC_B64 && op <= OP_S_XNOR_SAVEEXEC_B64) ||
           (op >= OP_S_ANDN1_SAVEEXEC_B64 && op <= OP_S_ANDN2_WREXEC_B64);
}

static void scalar_instruction(SplitAnalysis& a, SplitState& s, const RdnaInst& in) {
    if (is_saveexec(in.op)) {
        expect(a, s, in.src[0], HOLDS_MASK);
        write(s, in.dst[0], HOLDS_MASK);
        return;
    }
    switch (in.op) {
    case OP_S_MOV_B32:
    case OP_S_CMOV_B32:
    case OP_S_CSELECT_B32:
    case OP_S_MOV_B64:
    case OP_S_CMOV_B64:
    case OP_S_CSELECT_B64: {
        bool keeps = in.op == OP_S_CMOV_B32 || in.op == OP_S_CMOV_B64;
        if (is_exec(in.dst[0]))
            for (u32 i = 0; i < in.num_src; i++)
                expect(a, s, in.src[i], HOLDS_MASK);
        for (u32 k = 0; k < width(in.dst[0]) && is_scalar_register(in.dst[0]); k++) {
            u8 what = keeps ? s.holds[(in.dst[0].reg + k) & 127] : 0;
            for (u32 i = 0; i < in.num_src; i++) {
                bool dword = is_scalar_register(in.src[i]) && !is_exec(in.src[i]) && width(in.src[i]) > k;
                what |= dword ? s.holds[(in.src[i].reg + k) & 127] : held(s, in.src[i]);
            }
            s.holds[(in.dst[0].reg + k) & 127] = what;
        }
        return;
    }
    case OP_S_NOT_B64:
    case OP_S_AND_B64:
    case OP_S_OR_B64:
    case OP_S_XOR_B64:
    case OP_S_ANDN2_B64:
    case OP_S_ORN2_B64:
    case OP_S_NAND_B64:
    case OP_S_NOR_B64:
    case OP_S_XNOR_B64: {
        bool masks = is_exec(in.dst[0]);
        u8 what = HOLDS_EITHER;
        for (u32 i = 0; i < in.num_src; i++) {
            u8 h = held(s, in.src[i]);
            masks |= h == HOLDS_MASK;
            what &= h;
        }
        for (u32 i = 0; i < in.num_src && masks; i++)
            expect(a, s, in.src[i], HOLDS_MASK);
        write(s, in.dst[0], masks ? (u8)HOLDS_MASK : what ? what : (u8)HOLDS_NUMBER);
        return;
    }
    default:
        break;
    }
    for (u32 i = 0; i < in.num_src; i++)
        expect(a, s, in.src[i], HOLDS_NUMBER);
    if (is_exec(in.dst[0]) || (in.op >= OP_S_AND_SAVEEXEC_B32 && in.op <= OP_S_ANDN2_WREXEC_B32))
        reject(a); // a number as a lane mask
    for (u32 d = 0; d < 2; d++)
        write(s, in.dst[d], HOLDS_NUMBER);
}

static void vector_instruction(SplitAnalysis& a, SplitState& s, const RdnaInst& in, u32 index) {
    u8 result = HOLDS_MASK; // of compares and carries
    switch (in.op) {
    case OP_V_READFIRSTLANE_B32:
        result = HOLDS_NUMBER;
        break;
    case OP_V_READLANE_B32:
    case OP_V_WRITELANE_B32: {
        u32 slot, lane;
        if (!spill_access(*a.t, in, index, &slot, &lane)) {
            reject(a); // a chosen lane's register
            write(s, in.dst[0], HOLDS_NUMBER);
            return;
        }
        u8& parked = a.spilled[slot * 64 + lane];
        if (in.op == OP_V_READLANE_B32) {
            write(s, in.dst[0], parked);
        } else {
            u8 now = parked | held(s, in.src[0]);
            a.changed |= now != parked;
            parked = now;
        }
        return;
    }
    case OP_V_MBCNT_LO_U32_B32:
    case OP_V_MBCNT_HI_U32_B32:
        if (in.src[0].kind != OPND_INLINE || in.src[0].reg != SRC_INT_MAX + 1)
            reject(a); // lanes counted
        break;
    case OP_V_PERMLANE16_B32:
    case OP_V_PERMLANEX16_B32:
    case OP_DS_PERMUTE_B32:
    case OP_DS_BPERMUTE_B32:
    case OP_DS_SWIZZLE_B32:
        reject(a); // lanes permuted
        break;
    case OP_DS_APPEND:
    case OP_DS_CONSUME:
    case OP_DS_ORDERED_COUNT:
        reject(a); // lanes counted
        break;
    default:
        break;
    }
    if (in.has_dpp)
        reject(a); // lanes permuted
    for (u32 i = 0; i < in.num_src; i++) {
        if (is_valu(in) && mask_position(in, i))
            expect(a, s, in.src[i], HOLDS_MASK);
        else if (is_scalar_register(in.src[i]))
            expect(a, s, in.src[i], HOLDS_NUMBER);
    }
    for (u32 d = 0; d < 2; d++)
        if (!is_exec(in.dst[d]))
            write(s, in.dst[d], result);
}

static void run_block(SplitAnalysis& a, SplitState& s, u32 block) {
    const Program& p = a.t->program;
    for (u32 i = p.blocks[block].first; i < p.blocks[block].end; i++) {
        const RdnaInst& in = p.insts[i];
        RdnaEncoding e = rdna_op_encoding(in.op);
        if (e == ENC_SOP1 || e == ENC_SOP2 || e == ENC_SOPC || e == ENC_SOPK || e == ENC_SOPP ||
            e == ENC_SMEM)
            scalar_instruction(a, s, in);
        else
            vector_instruction(a, s, in, i);
    }
}

bool waves_split(const Translator& t) {
    const Program& p = t.program;
    SplitState* in = (SplitState*)calloc(p.block_count + 1, sizeof(SplitState));
    u8* spilled = (u8*)calloc(t.spill_vgpr_count + 1, 64);
    SplitAnalysis a = {&t, spilled, true, false, false};
    if (!in || !spilled || !p.block_count) {
        free(in);
        free(spilled);
        return false; // out of memory: whole waves are always right
    }
    // What registers may hold only grows, so this settles.
    in[0].reached = true;
    while (a.changed) {
        a.changed = false;
        for (u32 b = 0; b < p.block_count; b++) {
            if (!in[b].reached)
                continue;
            SplitState s = in[b];
            run_block(a, s, b);
            for (u32 n = 0; n < 2; n++) {
                s32 next = p.blocks[b].next[n];
                if (next < 0)
                    continue;
                SplitState& to = in[next];
                a.changed |= !to.reached;
                to.reached = true;
                for (u32 r = 0; r < 128; r++) {
                    a.changed |= (s.holds[r] & ~to.holds[r]) != 0;
                    to.holds[r] |= s.holds[r];
                }
            }
        }
    }
    a.checking = true;
    for (u32 b = 0; b < p.block_count; b++)
        if (in[b].reached) {
            SplitState s = in[b];
            run_block(a, s, b);
        }
    free(in);
    free(spilled);
    return !a.whole;
}
