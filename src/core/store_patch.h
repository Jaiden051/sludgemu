#pragma once

#include <windows.h>

#include "common/types.h"

// Store patches: title code that keeps storing to write-watched memory is rewritten so those stores stop
// faulting.
//
// A CPU store to a watched page costs a fault, a protection change, and another protection change when
// the watch is armed again. Titles keep small CPU-side fields (counts, flags, record headers) on pages
// the GPU reads, so a few hundred store instructions cause most of that. Once such an instruction has
// faulted a few times, it is replaced by a jump to a thunk that asks write tracking where the store may
// go: to the address itself when the page isn't watched, or to our own writable view of the memory when
// it is, in which case the page stays read-only and the store is reported to the watch's owner
// (MEM_STORE_SERVED). Nothing depends on a site being patched: an unpatched store faults as before.

// An image of title code: where it is mapped and its table of functions (its exception data, sorted).
struct StorePatchImage {
    const u8* base;
    u64 size;
    const RUNTIME_FUNCTION* functions;
    u32 function_count;
};

// The image holding `rip`. False if there is none (such code isn't patched).
typedef bool (*StorePatchImageOf)(u64 rip, StorePatchImage* out);

// Starts the patcher: its code goes within reach of `code_end`, the end of the title's image. Without
// this call title code is left alone (notes are ignored).
void store_patch_init(const u8* code_end, StorePatchImageOf image_of);

// A store instruction at `rip` ended a write watch by faulting. Callable from the exception handler:
// takes no lock and allocates nothing.
void store_patch_note(u64 rip);

// For reports: sites patched, sites refused (not a store we take, or not provably safe to move).
void store_patch_counts(u32* patched, u32* refused);

// --- for tests ---------------------------------------------------------------------------------------

// Patches the store at `code` at once, without learning. `function` and `function_size` bound the code that
// may branch into the instructions moved with it; `others_run`: other threads may be running it, so they are
// stopped meanwhile. False if refused.
bool store_patch_test_site(u8* code, u8* function, u32 function_size, bool others_run = false);
