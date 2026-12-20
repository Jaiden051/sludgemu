// shader_tool ir-stats: what the optimized IR of runtime dump programs is made of, inside and outside loops.
//
//   shader_tool ir-stats <dir> [-o <csv>] [-l] [-b | -f] [key ...]
//
// Every program of the dump (or only the keys named) through the IR front end and ir_optimize; per program,
// its instructions by category (phis, integer and float arithmetic, compares, selects by type, casts,
// descriptor shadow and address directory reads, other memory, handles, wave operations, ...), the same
// counts for instructions inside natural loops, and how many of those are loop invariant: pure,
// speculatable and with every operand defined outside their innermost loop (or itself such an
// instruction), so a loop-invariant code motion pass could run them once before the loop. Also counted:
// switches on a value a dominating switch already branched on. A total line sums the programs; -o writes
// a CSV row per program; -l lists each loop: its blocks, its instructions, and those in the blocks every
// iteration runs. -b builds every program with its branches, -f every compute program it can flat (see
// emit_flat), to compare the two lowerings. The CSV also has each program's blocks and translation time.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "shader/dxil/dxil_shader.h"
#include "shader/dxil_ops.h"
#include "shader/ir.h"
#include "shader/translate.h"
#include "shader/translate_ir.h"

bool shader_tool_load_dump(const char* dir, const char* key, ShaderInfo* info, u8** code, u32* size);

enum StatCategory : u32 {
    STAT_PHI,
    STAT_INT,
    STAT_FLOAT,
    STAT_CMP,
    STAT_SELECT_I1,
    STAT_SELECT_I32,
    STAT_SELECT_OTHER,
    STAT_BITCAST,
    STAT_CAST,
    STAT_EXTRACT,
    STAT_SHADOW_LOAD,    // descriptor shadow (space 101) reads
    STAT_DIRECTORY_LOAD, // address directory reads
    STAT_CBUFFER,
    STAT_MEMORY_LOAD, // other buffer and texture reads, array loads
    STAT_STORE,       // buffer and texture writes, atomics, array stores
    STAT_HANDLE,      // handle creation and annotation
    STAT_WAVE,        // wave and quad operations
    STAT_MATH,        // other readnone dx.op calls
    STAT_OTHER_DXOP,
    STAT_BRANCH,
    STAT_SWITCH,
    STAT_COUNT,
};

static const char* const k_stat_names[STAT_COUNT] = {
    "phi",     "int",    "float",   "cmp",    "sel.i1", "sel.i32", "sel.oth",
    "bitcast", "cast",   "extract", "shadow", "dir.ld", "cbuf",    "mem.ld",
    "store",   "handle", "wave",    "math",   "dxop",   "branch",  "switch",
};

enum : u8 {
    LOOP_ONE_ENTRY = 1,
    LOOP_ONE_EXIT = 2,
};

struct ProgramStats {
    u32 all[STAT_COUNT];
    u32 in_loop[STAT_COUNT];
    u32 invariant[STAT_COUNT]; // in a loop and invariant in its innermost one
    u32 total, loop_total, invariant_total;
    // Of the invariant ones: in loops entered from one block, and of those in loops left by one edge.
    u32 invariant_one_entry, invariant_one_exit;
    u32 single_entry_loops, single_exit_loops;
    u32 loops, max_depth, blocks;
    u32 repeated_switches; // a dominating switch branched on the same value
    bool reducible;
};

// Per-run scratch, grown as needed.
struct StatsScratch {
    u32* pred_offsets;
    u32* preds;
    u32* loop_of; // innermost loop (header block) of each block, ~0 for none
    u32* loop_size;
    u8* loop_shape; // per header: LOOP_ONE_ENTRY, LOOP_ONE_EXIT
    u32* depth;
    u8* in_body;
    u8* invariant; // per value
    u32* stack;
    u32 block_cap, edge_cap;
};

struct DefIndex {
    u32* block;
    u32* index;
    u32 cap;
};

static StatCategory categorize(const IrModule* m, const IrInstView& in, const DefIndex& defs) {
    switch (in.opcode) {
    case IR_OP_PHI:
        return STAT_PHI;
    case IR_OP_BINOP:
        return in.sub >= IR_FADD ? STAT_FLOAT : STAT_INT;
    case IR_OP_ICMP:
    case IR_OP_FCMP:
        return STAT_CMP;
    case IR_OP_SELECT:
        return in.type == IR_I1 ? STAT_SELECT_I1 : in.type == IR_I32 ? STAT_SELECT_I32 : STAT_SELECT_OTHER;
    case IR_OP_CAST:
        return in.sub == IR_BITCAST ? STAT_BITCAST : STAT_CAST;
    case IR_OP_EXTRACT:
        return STAT_EXTRACT;
    case IR_OP_LOAD:
        return STAT_MEMORY_LOAD;
    case IR_OP_STORE:
    case IR_OP_ATOMIC:
    case IR_OP_CMPXCHG:
        return STAT_STORE;
    case IR_OP_BR:
    case IR_OP_CBR:
    case IR_OP_RET:
        return STAT_BRANCH;
    case IR_OP_SWITCH:
        return STAT_SWITCH;
    case IR_OP_DXOP:
        break;
    }
    const DxilOpInfo* op = dxil_op_info(in.aux);
    if (!op)
        return STAT_OTHER_DXOP;
    if (in.aux == DXOP_CreateHandleFromBinding || in.aux == DXOP_CreateHandleFromHeap ||
        in.aux == DXOP_AnnotateHandle)
        return STAT_HANDLE;
    if (!strncmp(op->op_class, "wave", 4) || !strncmp(op->op_class, "quad", 4))
        return STAT_WAVE;
    if (in.aux == DXOP_CBufferLoadLegacy || in.aux == DXOP_CBufferLoad)
        return STAT_CBUFFER;
    if (in.aux == DXOP_RawBufferLoad && in.arg_count >= 2) {
        // The handle: annotateHandle(createHandleFromBinding(ResBind {.., .., space, ..})).
        u32 space = ~0u, resource_class = ~0u;
        IrVal h = in.args[1];
        for (u32 step = 0; step < 2 && h < defs.cap && defs.block[h] != ~0u; step++) {
            IrInstView d = ir_inst(m, defs.block[h], defs.index[h]);
            if (d.opcode != IR_OP_DXOP)
                break;
            if (d.aux == DXOP_AnnotateHandle) {
                h = d.args[1];
                continue;
            }
            if (d.aux == DXOP_CreateHandleFromBinding) {
                u32 fields[4];
                if (ir_const_fields(m, d.args[1], fields, 4) >= 4) {
                    space = fields[2];
                    resource_class = fields[3];
                }
            }
            break;
        }
        // SRVs only: the directory's space also holds the miss record, a UAV the program writes.
        if (resource_class == DXIL_CLASS_SRV && space == SHADER_DESCRIPTOR_SHADOW_SPACE)
            return STAT_SHADOW_LOAD;
        if (resource_class == DXIL_CLASS_SRV && space == SHADER_DIRECTORY_SPACE)
            return STAT_DIRECTORY_LOAD;
    }
    switch (dxil_op_ir_attr(op)) {
    case IR_OP_READNONE:
        return STAT_MATH;
    case IR_OP_READONLY:
        return STAT_MEMORY_LOAD;
    default:
        break;
    }
    if (strstr(op->op_class, "Store") || strstr(op->op_class, "store") || strstr(op->op_class, "tomic"))
        return STAT_STORE;
    return STAT_OTHER_DXOP;
}

// Whether a loop-invariant code motion pass could run `in` before its loop on every path: no side effects,
// no memory a loop may write (only the host-filled shadow and directory, read-only constant buffers), no
// fault or undefined result when executed where it was not (no division), and no dependence on the lanes
// that run it (wave operations, derivatives). The read interface does not say which other reads the front
// end declared invariant (the eager units' tables): those count as memory here.
static bool hoistable(const IrInstView& in, StatCategory c) {
    switch (in.opcode) {
    case IR_OP_BINOP:
        return in.sub != IR_UDIV && in.sub != IR_SDIV && in.sub != IR_UREM && in.sub != IR_SREM &&
               in.sub != IR_FDIV && in.sub != IR_FREM;
    case IR_OP_ICMP:
    case IR_OP_FCMP:
    case IR_OP_SELECT:
    case IR_OP_CAST:
    case IR_OP_EXTRACT:
        return true;
    case IR_OP_DXOP:
        if (in.aux >= DXOP_DerivCoarseX && in.aux <= DXOP_DerivFineY)
            return false;
        return c == STAT_SHADOW_LOAD || c == STAT_DIRECTORY_LOAD || c == STAT_CBUFFER || c == STAT_HANDLE ||
               c == STAT_MATH;
    default:
        return false;
    }
}

static void program_stats(const IrModule* m, ProgramStats* s, StatsScratch& w, DefIndex& defs,
                          bool list_loops) {
    memset(s, 0, sizeof(*s));
    u32 nb = ir_block_count(m), nv = ir_value_count(m);
    s->blocks = nb;
    s->reducible = ir_is_reducible(m);
    if (defs.cap < nv) {
        defs.cap = nv + nv / 2 + 16;
        defs.block = (u32*)realloc(defs.block, defs.cap * sizeof(u32));
        defs.index = (u32*)realloc(defs.index, defs.cap * sizeof(u32));
    }
    for (u32 v = 0; v < defs.cap; v++)
        defs.block[v] = ~0u;
    w.invariant = (u8*)realloc(w.invariant, nv + 1);
    memset(w.invariant, 0, nv + 1);
    u32 edges = 0;
    for (u32 b = 0; b < nb; b++) {
        u32 n = ir_inst_count(m, b);
        for (u32 i = 0; i < n; i++) {
            IrInstView in = ir_inst(m, b, i);
            if (in.value) {
                defs.block[in.value] = b;
                defs.index[in.value] = i;
            }
        }
        edges += ir_inst(m, b, n - 1).block_count;
    }
    // Predecessor lists (CSR).
    if (w.block_cap < nb + 1) {
        w.block_cap = nb + 1 + nb / 2 + 16;
        w.pred_offsets = (u32*)realloc(w.pred_offsets, w.block_cap * sizeof(u32));
        w.loop_of = (u32*)realloc(w.loop_of, w.block_cap * sizeof(u32));
        w.loop_size = (u32*)realloc(w.loop_size, w.block_cap * sizeof(u32));
        w.loop_shape = (u8*)realloc(w.loop_shape, w.block_cap);
        w.depth = (u32*)realloc(w.depth, w.block_cap * sizeof(u32));
        w.stack = (u32*)realloc(w.stack, w.block_cap * sizeof(u32));
        w.in_body = (u8*)realloc(w.in_body, w.block_cap);
    }
    if (w.edge_cap < edges + 1) {
        w.edge_cap = edges + 1 + edges / 2 + 16;
        w.preds = (u32*)realloc(w.preds, w.edge_cap * sizeof(u32));
    }
    memset(w.pred_offsets, 0, (nb + 1) * sizeof(u32));
    for (u32 b = 0; b < nb; b++) {
        IrInstView t = ir_inst(m, b, ir_inst_count(m, b) - 1);
        for (u32 k = 0; k < t.block_count; k++)
            w.pred_offsets[t.blocks[k] + 1]++;
    }
    for (u32 b = 0; b < nb; b++)
        w.pred_offsets[b + 1] += w.pred_offsets[b];
    for (u32 b = 0; b < nb; b++) {
        w.loop_of[b] = ~0u;
        w.loop_size[b] = 0;
        w.loop_shape[b] = 0;
        w.depth[b] = 0;
        w.stack[b] = w.pred_offsets[b]; // fill cursor
    }
    for (u32 b = 0; b < nb; b++) {
        IrInstView t = ir_inst(m, b, ir_inst_count(m, b) - 1);
        for (u32 k = 0; k < t.block_count; k++)
            w.preds[w.stack[t.blocks[k]]++] = b;
    }
    // Natural loops: a back edge's target dominates its source. Bodies by a backward walk from the sources
    // to the header. A block's innermost loop is the smallest body holding it.
    for (u32 h = 0; h < nb; h++) {
        u32 top = 0;
        bool header = false;
        memset(w.in_body, 0, nb);
        w.in_body[h] = 1;
        for (u32 p = w.pred_offsets[h]; p < w.pred_offsets[h + 1]; p++) {
            u32 src = w.preds[p];
            if (!ir_dominates(m, h, src))
                continue;
            header = true; // a back edge (a block branching to itself is a loop too)
            if (!w.in_body[src]) {
                w.in_body[src] = 1;
                w.stack[top++] = src;
            }
        }
        if (!header)
            continue;
        s->loops++;
        u32 count = 1;
        u32 walk_top = top;
        while (walk_top) {
            u32 b = w.stack[--walk_top];
            count++;
            for (u32 p = w.pred_offsets[b]; p < w.pred_offsets[b + 1]; p++) {
                u32 q = w.preds[p];
                if (!w.in_body[q]) {
                    w.in_body[q] = 1;
                    w.stack[walk_top++] = q;
                }
            }
        }
        if (list_loops) {
            // Its instructions, and those of the blocks every iteration runs (the ones dominating every
            // back edge's source): the least one iteration costs.
            u32 insts = 0, always = 0, nblocks = 0;
            for (u32 b = 0; b < nb; b++) {
                if (!w.in_body[b])
                    continue;
                nblocks++;
                u32 n = ir_inst_count(m, b);
                insts += n;
                bool every = true;
                for (u32 p = w.pred_offsets[h]; p < w.pred_offsets[h + 1] && every; p++)
                    if (ir_dominates(m, h, w.preds[p]))
                        every = ir_dominates(m, b, w.preds[p]);
                always += every ? n : 0;
            }
            printf("  loop at block%u: %u blocks, %u instructions, %u in blocks every iteration runs\n", h,
                   nblocks, insts, always);
        }
        // Its shape: one predecessor outside (a place before the loop), one edge leaving it.
        u32 entries = 0, exits = 0;
        for (u32 p = w.pred_offsets[h]; p < w.pred_offsets[h + 1]; p++)
            entries += !w.in_body[w.preds[p]];
        for (u32 b = 0; b < nb; b++) {
            if (!w.in_body[b])
                continue;
            IrInstView t = ir_inst(m, b, ir_inst_count(m, b) - 1);
            for (u32 k = 0; k < t.block_count; k++)
                exits += !w.in_body[t.blocks[k]];
        }
        w.loop_shape[h] = (entries == 1 ? LOOP_ONE_ENTRY : 0) | (exits == 1 ? LOOP_ONE_EXIT : 0);
        s->single_entry_loops += entries == 1;
        s->single_exit_loops += exits == 1;
        for (u32 b = 0; b < nb; b++) {
            if (!w.in_body[b])
                continue;
            w.depth[b]++;
            if (w.loop_of[b] == ~0u || w.loop_size[b] > count) {
                w.loop_of[b] = h;
                w.loop_size[b] = count;
            }
        }
    }
    for (u32 b = 0; b < nb; b++)
        if (w.depth[b] > s->max_depth)
            s->max_depth = w.depth[b];

    // Categories and invariance. Blocks are in reverse post order, so an operand inside the loop is
    // defined before its use (but for phis, which are never invariant).
    for (u32 b = 0; b < nb; b++) {
        u32 n = ir_inst_count(m, b);
        u32 loop = w.loop_of[b];
        for (u32 i = 0; i < n; i++) {
            IrInstView in = ir_inst(m, b, i);
            StatCategory c = categorize(m, in, defs);
            s->all[c]++;
            s->total++;
            if (loop == ~0u)
                continue;
            s->in_loop[c]++;
            s->loop_total++;
            if (!in.value || !hoistable(in, c))
                continue;
            bool inv = true;
            for (u32 a = 0; a < in.arg_count && inv; a++) {
                IrVal v = in.args[a];
                if (ir_value_kind(m, v) != IR_VALUE_INST)
                    continue;
                u32 db = defs.block[v];
                // An operand's definition dominates the use, so it is inside the loop exactly when the
                // header dominates it (blocks after the loop's exits dominate nothing inside).
                bool inside = db != ~0u && ir_dominates(m, loop, db);
                if (inside && !w.invariant[v])
                    inv = false;
            }
            if (inv) {
                w.invariant[in.value] = 1;
                s->invariant[c]++;
                s->invariant_total++;
                if (w.loop_shape[loop] & LOOP_ONE_ENTRY) {
                    s->invariant_one_entry++;
                    s->invariant_one_exit += (w.loop_shape[loop] & LOOP_ONE_EXIT) != 0;
                }
            }
        }
    }
    // Switches on a value some dominating switch already branched on.
    for (u32 b = 0; b < nb; b++) {
        IrInstView t = ir_inst(m, b, ir_inst_count(m, b) - 1);
        if (t.opcode != IR_OP_SWITCH)
            continue;
        for (u32 o = 0; o < nb; o++) {
            if (o == b || !ir_dominates(m, o, b))
                continue;
            IrInstView u = ir_inst(m, o, ir_inst_count(m, o) - 1);
            if (u.opcode == IR_OP_SWITCH && u.args[0] == t.args[0]) {
                s->repeated_switches++;
                break;
            }
        }
    }
}

static void print_header() {
    printf("%-16s %5s %7s %7s %7s %7s %7s %5s %4s %4s %3s |", "key", "stage", "total", "inloop", "invar",
           "inv1en", "inv1ex", "loops", "dep", "rsw", "red");
    for (u32 c = 0; c < STAT_COUNT; c++)
        printf(" %7s", k_stat_names[c]);
    printf("\n");
}

static void print_row(const char* key, const char* stage, const ProgramStats& s, u32 what) {
    const u32* v = what == 0 ? s.all : what == 1 ? s.in_loop : s.invariant;
    const char* tag = what == 0 ? "" : what == 1 ? "  loop" : "  inv";
    char name[40];
    snprintf(name, sizeof(name), "%s%s", what == 0 ? key : "", tag);
    if (what == 0)
        printf("%-16s %5s %7u %7u %7u %7u %7u %5u %4u %4u %3d |", name, stage, s.total, s.loop_total,
               s.invariant_total, s.invariant_one_entry, s.invariant_one_exit, s.loops, s.max_depth,
               s.repeated_switches, s.reducible);
    else if (what == 1)
        printf("%-16s %5s %7s %7s %7s %7s %7s %5u %4s %4s %3s |", name, "", "", "", "", "1entry", "1exit",
               s.single_entry_loops, "", "", "");
    else
        printf("%-16s %5s %7s %7s %7s %7s %7s %5u %4s %4s %3s |", name, "", "", "", "", "", "",
               s.single_exit_loops, "", "", "");
    for (u32 c = 0; c < STAT_COUNT; c++)
        printf(" %7u", v[c]);
    printf("\n");
}

static void add_stats(ProgramStats* sum, const ProgramStats& s) {
    for (u32 c = 0; c < STAT_COUNT; c++) {
        sum->all[c] += s.all[c];
        sum->in_loop[c] += s.in_loop[c];
        sum->invariant[c] += s.invariant[c];
    }
    sum->total += s.total;
    sum->loop_total += s.loop_total;
    sum->invariant_total += s.invariant_total;
    sum->invariant_one_entry += s.invariant_one_entry;
    sum->invariant_one_exit += s.invariant_one_exit;
    sum->single_entry_loops += s.single_entry_loops;
    sum->single_exit_loops += s.single_exit_loops;
    sum->loops += s.loops;
    sum->repeated_switches += s.repeated_switches;
    if (s.max_depth > sum->max_depth)
        sum->max_depth = s.max_depth;
    sum->reducible = sum->reducible && s.reducible;
}

int ir_stats_command(int argc, char** argv, const ShaderTarget& target) {
    if (argc < 3) {
        fprintf(stderr, "usage: shader_tool ir-stats <dir> [-o <csv>] [-l] [-b | -f] [key ...]\n");
        return 1;
    }
    const char* dir = argv[2];
    const char* csv_path = nullptr;
    bool list_loops = false;
    IrTranslateOptions options = {};
    char** keys = (char**)malloc(sizeof(char*) * (usize)(argc + 1));
    u32 key_count = 0;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc)
            csv_path = argv[++i];
        else if (!strcmp(argv[i], "-l"))
            list_loops = true;
        else if (!strcmp(argv[i], "-b"))
            options.flat = IR_FLAT_NEVER;
        else if (!strcmp(argv[i], "-f"))
            options.flat = IR_FLAT_ALWAYS;
        else
            keys[key_count++] = argv[i];
    }
    // Without keys: every program of the directory.
    u32 listed = key_count;
    char (*found)[32] = nullptr;
    if (!listed) {
        char pattern[MAX_PATH];
        snprintf(pattern, sizeof(pattern), "%s\\*.info", dir);
        WIN32_FIND_DATAA fd;
        HANDLE find = FindFirstFileA(pattern, &fd);
        u32 cap = 0;
        if (find != INVALID_HANDLE_VALUE) {
            do {
                if (key_count == cap) {
                    cap = cap * 2 + 64;
                    found = (char (*)[32])realloc(found, (usize)cap * 32);
                }
                snprintf(found[key_count++], 32, "%.16s", fd.cFileName);
            } while (FindNextFileA(find, &fd));
            FindClose(find);
        }
    }
    FILE* csv = csv_path ? fopen(csv_path, "w") : nullptr;
    if (csv) {
        fprintf(csv, "key,stage,total,in_loop,invariant,invariant_one_entry,invariant_one_exit,loops,"
                     "single_entry_loops,single_exit_loops,max_depth,repeated_switches,reducible,blocks,"
                     "translate_ms");
        for (u32 w = 0; w < 3; w++)
            for (u32 c = 0; c < STAT_COUNT; c++)
                fprintf(csv, ",%s%s", w == 0 ? "" : w == 1 ? "loop_" : "inv_", k_stat_names[c]);
        fprintf(csv, "\n");
    }
    static const char* const k_stages[4] = {"vs", "ps", "cs", "ms"};
    IrModule* ir = ir_create();
    TranslatedShader out = {};
    IrShaderDesc desc;
    StatsScratch scratch = {};
    DefIndex defs = {};
    ProgramStats sum = {};
    sum.reducible = true;
    u32 programs = 0;
    print_header();
    for (u32 k = 0; k < key_count; k++) {
        const char* key = listed ? keys[k] : found[k];
        ShaderInfo info;
        u8* code = nullptr;
        u32 size = 0;
        if (!shader_tool_load_dump(dir, key, &info, &code, &size)) {
            fprintf(stderr, "%s: cannot load\n", key);
            continue;
        }
        LARGE_INTEGER t0, t1, freq;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        bool ok = shader_translate_ir(code, size, info, target, ir, &desc, &out, &options);
        QueryPerformanceCounter(&t1);
        f64 translate_ms = (f64)(t1.QuadPart - t0.QuadPart) * 1000.0 / (f64)freq.QuadPart;
        free(code);
        if (!ok) {
            if (listed)
                printf("%s: translation fails: %s\n", key, out.error);
            continue;
        }
        ProgramStats s;
        program_stats(ir, &s, scratch, defs, list_loops);
        const char* stage = info.stage < 4 ? k_stages[info.stage] : "?";
        if (listed) {
            print_row(key, stage, s, 0);
            print_row(key, stage, s, 1);
            print_row(key, stage, s, 2);
        }
        add_stats(&sum, s);
        programs++;
        if (csv) {
            fprintf(csv, "%s,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%.3f", key, stage, s.total, s.loop_total,
                    s.invariant_total, s.invariant_one_entry, s.invariant_one_exit, s.loops,
                    s.single_entry_loops, s.single_exit_loops, s.max_depth, s.repeated_switches, s.reducible,
                    s.blocks, translate_ms);
            for (u32 w = 0; w < 3; w++) {
                const u32* v = w == 0 ? s.all : w == 1 ? s.in_loop : s.invariant;
                for (u32 c = 0; c < STAT_COUNT; c++)
                    fprintf(csv, ",%u", v[c]);
            }
            fprintf(csv, "\n");
        }
    }
    char name[32];
    snprintf(name, sizeof(name), "TOTAL(%u)", programs);
    print_row(name, "", sum, 0);
    print_row(name, "", sum, 1);
    print_row(name, "", sum, 2);
    if (csv)
        fclose(csv);
    out.hlsl.release();
    ir_destroy(ir);
    free(scratch.pred_offsets);
    free(scratch.preds);
    free(scratch.loop_of);
    free(scratch.loop_size);
    free(scratch.loop_shape);
    free(scratch.depth);
    free(scratch.in_body);
    free(scratch.invariant);
    free(scratch.stack);
    free(defs.block);
    free(defs.index);
    free(found);
    free(keys);
    return 0;
}
