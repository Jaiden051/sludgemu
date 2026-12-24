#pragma once

#include "gpu/gpu.h"
#include "gpu/gpu_ring.h"

// The GPU address directory: how translated programs read title GPU memory at addresses they compute, or
// through buffer descriptors they only have the dwords of at run time (layout in shader/translate.h).
//
// The page tables (gpu/page_tables.h) decide where the GPU reads each page of title memory: a segment
// mapped to video memory tiles, or a window over title memory. The directory mirrors those decisions page
// by page, as entries naming a raw buffer view of the segment or window and the page's place in it. The
// views sit at the top of every shader-visible resource heap (GPU_DIRECTORY_VIEW_BASE on), the same slots
// in each, so one directory serves every heap.
//
// The page tables hand changes over as they make them and the entries go up on their queue, after the
// mappings and uploads of the same flush, which every title submission waits for. There is one copy of the
// directory: work already running may see an entry change, as console work sees the title remap pages
// under it. That is safe because both copies of a page hold the same contents by then (a page moving from a
// window to a tile is uploaded first), and a changed mapping is the title's to order, as on console. Views
// of buffers no entry names any more are dropped once the GPU is done with the work submitted until then.
//
// A page the directory knows nothing of reads as zeros and is noted in the miss record; the report hands
// the noted pages to the page tables, which route them for later work (so pages only translated programs
// reach are served from their second use on), and logs pages nothing is mapped at.

// The directory's views: the last slots below the desktop limit of a shader-visible resource heap (one
// million slots: tier 3's minimum). View 0 is a null view.
#define GPU_DIRECTORY_VIEWS     4096u
#define GPU_DIRECTORY_HEAP_SIZE 1000000u
#define GPU_DIRECTORY_VIEW_BASE (GPU_DIRECTORY_HEAP_SIZE - GPU_DIRECTORY_VIEWS)

// The last views are the desktop acceleration structures lifted ray queries trace (SHADER_RT_TABLE_OFFSET):
// GPU_DIRECTORY_STRUCTURE_VIEWS of them, then the null structure (SHADER_RT_EMPTY_VIEW), which every ray
// misses.
#define GPU_DIRECTORY_STRUCTURE_VIEWS      255u
#define GPU_DIRECTORY_FIRST_STRUCTURE_VIEW (SHADER_RT_EMPTY_VIEW - GPU_DIRECTORY_STRUCTURE_VIEWS)

// Makes the directory and its miss record; once, with the device. Logged and left without on failure
// (translated programs then read zeros through null views).
void gpu_directory_init();

// Desktop GPU addresses of the directory (root SRV) and the miss record (root UAV), 0 without them.
u64 gpu_directory_address();
u64 gpu_directory_misses_address();
// The miss record's buffer (it holds the eager units' part too, see gpu/eager_units.h), null without it.
ID3D12Resource* gpu_directory_misses_buffer();

// The slots a resource heap that joins has: the directory's views end at GPU_DIRECTORY_HEAP_SIZE, and
// buffers' read-only views come after them where the device has the room (SHADER_READ_VIEW_OFFSET).
u32 gpu_directory_heap_size();
// A shader-visible resource heap of gpu_directory_heap_size() slots joins (gets every view written)
// or leaves.
void gpu_directory_add_heap(ID3D12DescriptorHeap* heap);
void gpu_directory_remove_heap(ID3D12DescriptorHeap* heap);

// For the page tables, under their lock. Title page `address` (64 KiB aligned) is read through `buffer` at
// byte `offset` (the page's start, 64 KiB aligned), or nowhere (`buffer` null): the entry changes at the
// next gpu_directory_record. Pages of descriptor heap memory (gpu_directory_add_descriptors) keep theirs.
void gpu_directory_set(u64 address, ID3D12Resource* buffer, u64 offset);

// The `bytes` bytes of a shader-visible resource heap's memory from `address` (64 KiB aligned) whose slots
// keep their index on desktop (so the descriptor shadow holds their console descriptors): translated
// programs read descriptors there from the shadow (SHADER_DIRECTORY_DESCRIPTORS), not the slot markers the
// memory holds. Removed with the heap; its pages then read nothing until the page tables route them again.
void gpu_directory_add_descriptors(u64 address, u64 bytes);
void gpu_directory_remove_descriptors(u64 address);
// Top-level acceleration structures: records on `list` the change of title structure `address`'s (256-byte
// aligned) table entry, from which point of the list's queue on its rays trace the desktop structure at
// GPU address `location` (0: none, they miss): in queue order, after the work recorded before is done, so
// that no ray traces a structure before it is built, or one dropped before the title stopped tracing it
// (an upload of the table would land where it lands). A changed entry names a new view; the call returns
// the old one (0 if none), for gpu_directory_release_structure_view once the list is submitted (it stays
// as it was until the GPU is done with the work submitted until then). The structure's rays miss (logged
// once) when the table or the views are full.
u32 gpu_directory_record_structure(ID3D12GraphicsCommandList2* list, u64 address, u64 location);
void gpu_directory_release_structure_view(u32 view);

// Bottom-level acceleration structures: a table after the blocks, of GPU_DIRECTORY_BOTTOM_ENTRIES entries of
// GPU_DIRECTORY_BOTTOM_ENTRY_DWORDS dwords: the title structure address, the desktop structure address and
// the title GPU address of its stand-in nodes (0 if it has none; see gpu/rt_structures.h), low dwords first,
// then unused dwords. Instance descriptions name bottom-level structures by title address; the pass that
// copies them for desktop builds (gpu/rt_structures.h) looks them up here. An entry's place: as for the
// top-level table, the first free or matching one of GPU_DIRECTORY_BOTTOM_PROBES from the hash of address >>
// 8 (an address of 1 is an entry that was freed: lookups go on past it, insertions take it).
#define GPU_DIRECTORY_BOTTOM_BITS         14
#define GPU_DIRECTORY_BOTTOM_ENTRIES      (1u << GPU_DIRECTORY_BOTTOM_BITS)
#define GPU_DIRECTORY_BOTTOM_PROBES       32
#define GPU_DIRECTORY_BOTTOM_ENTRY_DWORDS 8
#define GPU_DIRECTORY_BOTTOM_FREED        1u
// Where the table starts in the directory (bytes).
u64 gpu_directory_bottom_offset();
// Title structure `address` (256-byte aligned) is the desktop structure at `location`, with its stand-in
// nodes at title GPU address `nodes`, from the next gpu_directory_record on (0 `location`: no longer). False
// (logged once) when its probes are all taken.
bool gpu_directory_set_bottom(u64 address, u64 location, u64 nodes);

// Records the upload of the entries changed since the last call on `list`, a list of the page tables'
// queue, staged in `staging`; true if it recorded any.
bool gpu_directory_record(ID3D12GraphicsCommandList* list, GpuRing* staging);
bool gpu_directory_pending();

// Every few seconds (or now, with `force`): records a copy of the miss record on `list` for the CPU to read
// later without waiting, and hands pages noted since the last look to the page tables to route
// (gpu_page_tables_route).
void gpu_directory_report(ID3D12GraphicsCommandList7* list, bool force);
