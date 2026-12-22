#pragma once

#include <windows.h>
#include <d3d12.h>

#include "common/types.h"

struct ConsoleCommandList;
struct ConsoleResource;

// CPU reads of textures the GPU writes.
//
// On console a texture's memory is the title's: what a pass renders or stores through unordered access is
// there for the CPU to read once the GPU is done (titles read small results back that way, through Map or at
// the memory's own address, without waiting: last frame's value is good enough). Here GPU writes go to the
// desktop texture, and title memory keeps what it held. A texture the title maps is registered
// (target_readback_register); from then on, every title barrier that ends a pass writing its mip 0
// (console_barrier_ends_write) is followed, in the same list, by a pass writing the texture's elements
// back into title memory where the console layout puts them (gpu_retile). The CPU then reads them there,
// as on console, through the page tables' copy-back of GPU-written memory.
//
// Titles also read textures laid out linearly at their own address, without a Map. Few of those the GPU
// writes are read, and a write-back at each of their barriers costs far more GPU time than those are worth,
// so the CPU's first read is caught: accesses to the texture's pages are watched (mem_watch_accesses) from
// the end of a pass writing it, and a read inside it registers it at the next such barrier. Writes, and
// accesses next to it on the same host pages, end the watch there until that barrier.
//
// Formats with 32-bit channels (R32, R32G32, R32G32B32A32 as floats or unsigned integers) are written back:
// their bits move as they are. Others are named once and left as they are. Each registration holds one
// descriptor in a heap of our own until the resource goes (target_readback_forget), and its slot is handed
// out again only once no queue can still read it.

// ConsoleResource::cpu_reads.
enum CpuReads : long {
    CPU_READS_UNTRACKED, // not linear or not GPU-written, or registered (or refused) already
    CPU_READS_UNWATCHED, // its pages are to be watched when a pass writing it ends
    CPU_READS_WATCHED,   // its pages are watched
    CPU_READS_SEEN,      // the CPU read it
};

// Whether passes writing `r` are written back, called as one ends: registers `r` if the CPU was seen
// reading it, or watches its pages to see whether it does.
bool target_readback_due(ConsoleResource* r);

// Registers `r` (a texture whose flags allow GPU writes) for write-backs. Once per resource.
void target_readback_register(ConsoleResource* r);
// The resource is going: its registration ends.
void target_readback_forget(ConsoleResource* r);

// A write-back to record: of registered texture `r`, whose desktop texture `texture` is in `layout` (after
// the title's barrier; it stays its layout).
struct TargetWriteback {
    const ConsoleResource* r;
    ID3D12Resource* texture;
    D3D12_BARRIER_LAYOUT layout;
};
#define TARGET_WRITEBACKS_MAX 32

// Records `count` write-backs of different textures (up to TARGET_WRITEBACKS_MAX) into `list`, as one pass
// between two barriers: titles end the writes to many textures with one barrier call. True if any was
// recorded: the list's root signature, pipeline and descriptor heaps were changed, and the caller sets its
// own again.
bool target_readback_record(ConsoleCommandList* list, const TargetWriteback* items, u32 count);
