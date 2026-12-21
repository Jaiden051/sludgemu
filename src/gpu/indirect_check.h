#pragma once

#include <windows.h>
#include <d3d12.h>

#include "common/types.h"

// Indirect records checked against desktop limits on the GPU (shaders/indirect_check.hlsl). Titles write
// indirect arguments with GPU work, and work we can't translate leaves its outputs unwritten: consumers
// then read leftover data as arguments. Desktop drivers don't check them (a dispatch of 2^30 groups, a
// draw of a billion indices hangs the device), so before an ExecuteIndirect a small compute pass copies
// the records into memory of our own, zeroing those outside the limits, and ExecuteIndirect reads the
// copies. Zeroed records are counted on the GPU and logged once per kind, so nothing is hidden.
//
// Limits (exact desktop limits, or what the console's own work rules out):
//   dispatch       - a dimension above 65535 groups (D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION),
//                    except X on GPUs that run wider grids (gpu_indirect_check_wide_dispatch): there up to
//                    2^20 groups in all.
//   mesh dispatch  - a dimension above 65535 groups, or more than one row (y or z other than 1): console
//                    mesh dispatches are one row of groups (see list_dispatch_mesh). Rows of more than
//                    65535 groups are zeroed rather than split: a split record would be a 2-D grid of
//                    whole rows, and translated programs have no group count to stop the groups past
//                    the row's end with.
//   indexed draw   - indices past the end of the bound index buffer (first index + index count).
//   draw           - INDIRECT_CHECK_MAX_VERTICES or more vertices per instance.
//   both draws     - instance counts are clamped so that vertices times instances stay at most
//                    INDIRECT_CHECK_MAX_DRAWN.
// Records of empty work (no indices, vertices, instances or groups) are written as all zeros and not
// counted: producers write them for culled work and leave the other fields as they were, and desktop
// hardware, unlike console hardware, may walk a billion instances of a draw of no vertices.
// Nothing on desktop or console limits draw sizes, but a record that size isn't one the title wrote: it is
// what a producer left in memory it didn't fill (float bits read as counts), and a draw of billions of
// vertices outlives the GPU's timeout. The bounds sit far above what one console draw does.
#define INDIRECT_CHECK_MAX_VERTICES (1u << 23)
#define INDIRECT_CHECK_MAX_DRAWN    (1u << 26)

enum IndirectCheckKind : u32 {
    INDIRECT_CHECK_DRAW_INDEXED,
    INDIRECT_CHECK_DISPATCH,
    INDIRECT_CHECK_DISPATCH_MESH,
    INDIRECT_CHECK_DRAW,
    INDIRECT_CHECK_KINDS,
};

// Records one pass checks: one thread per record, one dispatch.
#define INDIRECT_CHECK_MAX_RECORDS (65535u * 64u)

// Makes the pipeline and the counters. Once, with the device; false (logged) if they can't be made.
bool gpu_indirect_check_init(ID3D12Device* device);

// Whether dispatch records may be wider than 65535 groups in X (up to 2^20 groups in all): the device's
// hardware runs them, as console hardware does.
bool gpu_indirect_check_wide_dispatch();
void gpu_indirect_check_shutdown();

// The checks cost a pass and a barrier before every ExecuteIndirect, and only work that was skipped (a
// pipeline that can't be made or wasn't in time, a call without a desktop equivalent) leaves records
// unwritten. So they start disarmed: gpu_indirect_check_arm, called wherever work is skipped, arms them
// for the rest of the run (what a skipped producer left may be read at any later time). The environment
// variable SLUDGE_INDIRECT_CHECK=1 arms them from the start. Disarmed, records a translated producer
// wrote wrongly reach the driver as they are.
void gpu_indirect_check_arm();
bool gpu_indirect_check_armed();

// Whether mesh dispatch records drawn with the mesh program `program` (its key) can be read where they are
// while the checks are disarmed. Console hardware takes X alone, and some titles leave Y and Z at 0, which
// draws nothing on desktop: the check sets both to 1. Titles that write 1 themselves don't need the pass, so
// it also notes what the records of each program held, and a program goes without it once the notes show
// records with 1 in both and none with anything else.
bool gpu_indirect_check_mesh_as_is(u64 program);

// Bytes of one checked record (the desktop command signature's stride): 20 for indexed draws, 16 for draws,
// 12 for dispatches.
u32 gpu_indirect_check_record_bytes(IndirectCheckKind kind);
// Bytes the checked copies of `max_count` records take: the records, then the record count.
u64 gpu_indirect_check_bytes(IndirectCheckKind kind, u32 max_count);

struct IndirectCheck {
    IndirectCheckKind kind;
    ID3D12Resource* records_buffer; // holds the records
    u64 records;     // desktop GPU address of the first record (4-byte aligned)
    u32 stride;      // bytes from one record to the next (a multiple of 4)
    u32 max_count;   // at most INDIRECT_CHECK_MAX_RECORDS
    ID3D12Resource* count_buffer; // holds the record count, if there is one
    u64 count;       // desktop GPU address of the record count, or 0 for max_count records
    u32 index_limit; // indexed draws: indices in the bound index buffer (0 without one)
    u64 mesh_program; // mesh dispatches: key of the mesh program (gpu_indirect_check_mesh_as_is)
    // Receives the checked copies (gpu_indirect_check_bytes): the records from `offset`, then the record
    // count (the count buffer's, clamped to max_count; written only with a count buffer). A buffer
    // allowing unordered access, used by nothing else until ExecuteIndirect read it.
    ID3D12Resource* destination;
    u64 offset; // 16-byte aligned
};

// Records the check of `c` on `list` (direct or compute), then a barrier making the copies ExecuteIndirect's
// arguments. Sets its own compute root signature and pipeline: the caller sets its own again. Barriers
// before must make the records readable by compute shaders (barriers.cpp gives indirect argument reads
// the check's access). False if the pipeline isn't there.
bool gpu_indirect_check(ID3D12GraphicsCommandList7* list, const IndirectCheck& c);

// --- batched checks ---
//
// A pass per ExecuteIndirect costs a pipeline switch, the title's pipeline and root arguments set again,
// and a barrier draining the GPU, thousands of times a second. Checks of consecutive ExecuteIndirects
// whose records nothing can change in between share one pass instead: the first records the pass
// reading a table of checks in upload memory (one indirect dispatch, a group per row) and one barrier;
// later ones only append rows to the table, which the CPU fills while recording and the GPU reads once
// the list runs. The pass runs where the first
// ExecuteIndirect of the batch is, so the caller ends the batch wherever later work could change what
// records hold (barriers, memory writes, list splits): a checked record is then what its ExecuteIndirect
// would have read. The checked copies are only read as indirect arguments after the one barrier, so
// nothing flips per call.
//
// The pass is a single dispatch on purpose. An ExecuteIndirect setting root arguments per check would
// do without the rows' offsets, but has the driver generate its commands on the GPU, and AMD's hangs the
// GPU now and then with thousands of those a second (device removed without a page fault, RDNA 4).
//
// Table: INDIRECT_CHECK_BATCH_HEADER bytes holding the pass's dispatch arguments, then rows of
// INDIRECT_CHECK_BATCH_ROW bytes, one for every 64 records of a check. Rows name places in the buffers
// the pass binds, so a batch takes checks of the same buffers only.
#define INDIRECT_CHECK_BATCH_HEADER 32
#define INDIRECT_CHECK_BATCH_ROW    32
#define INDIRECT_CHECK_BATCH_MAX    1024 // rows one table holds at most

struct IndirectCheckBatch {
    u8* table; // CPU-written memory the GPU reads once the list runs; null: no batch open
    u32 rows;  // put so far
    u32 capacity;
    ID3D12Resource* records_buffer;
    ID3D12Resource* count_buffer;
    ID3D12Resource* destination;
    u64 records_base; // what rows' offsets count from
    u64 count_base;
    u32 pending_count; // checks appended with count_stats=false, flushed on batch end
};

// Whether batched checks can be recorded (the pass's pipeline and command signature exist).
bool gpu_indirect_check_batching();

// Rows the check of `c` takes.
u32 gpu_indirect_check_batch_rows(const IndirectCheck& c);

// Whether the open batch `b` (if it is) can take the check of `c`.
bool gpu_indirect_check_batch_takes(const IndirectCheckBatch& b, const IndirectCheck& c);

// Puts the check of `c`, which `b` takes, in its table. When `count_stats` is false, increments
// `b->pending_count` locally instead of updating the global atomic counter per call (call
// gpu_indirect_check_batch_note when ending the batch).
void gpu_indirect_check_batch_put(IndirectCheckBatch* b, const IndirectCheck& c, bool count_stats = true);
// Adds `count` deferred batched-check counts to the global stats counter.
void gpu_indirect_check_batch_note(u32 count);

// Opens `b` with the check of `c` in the table at `offset` in `table` (an upload heap buffer, mapped at
// `cpu` there; the header and `capacity` rows long), and records on `list` the pass checking its rows,
// then a barrier making every copy it wrote ExecuteIndirect's arguments. Checks can be put until the list
// runs. Sets its own compute root signature and pipeline, as gpu_indirect_check. False (nothing recorded)
// if batching isn't available or can't take the check.
bool gpu_indirect_check_batch_begin(ID3D12GraphicsCommandList7* list, IndirectCheckBatch* b, u8* cpu,
                                    ID3D12Resource* table, u64 offset, u32 capacity, const IndirectCheck& c);

// Every few seconds (or now, with `force`): records a copy of the zeroed-record counters and the notes on mesh
// records on `list`, for the CPU to read later without waiting, takes in what earlier copies show, and logs
// kinds that turned up zeroed records since the last look.
void gpu_indirect_check_report(ID3D12GraphicsCommandList7* list, bool force);

// Checks recorded so far: in a pass of their own, put in batches, and batch passes (each saves its
// batch's other checks a pass and a barrier).
struct IndirectCheckStats {
    u32 per_call;
    u32 batched;
    u32 batches;
};
void gpu_indirect_check_stats(IndirectCheckStats* out);

// Records zeroed so far, per kind, as the copies the GPU has finished show them.
void gpu_indirect_check_counts(u32 out[INDIRECT_CHECK_KINDS]);
