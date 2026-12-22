// Before the title starts, warm dispatched compute pipelines and drawn graphics recipes from the
// pipeline book. Helpers (gpu/warm_pool.h) populate the driver-specific pipeline store. A kept blob
// with matching shader and signature digests can be reused across translator generations. The warm
// log records failures separately for each shader generation and driver.
//
// A pipeline is made from its program's DXIL in the current shader cache generation. A new translator
// build starts a generation with an empty cache (and a book carried over from the last one): programs
// the cache lacks are first translated in this process from the code store (gpu/code_store.h), on every
// shader worker, as the title's process would translate them later, and those built stay built for the
// title (DXIL can be reloaded after a shrink). Missing inputs are left to the title, as are programs
// still building when the warm-up stops seeing progress.
// Compute pipelines dispatched before come first and are never cut short, nor is translating their programs.
// Graphics pipelines get three minutes from there on (their programs too), the rest waiting for the next
// run. Compute pipelines that were only created wait for their first dispatch. Helper crashes, hangs
// and runaway compiles are isolated; a normal driver refusal is recorded as such, so later warm-ups skip
// it for that driver while the title's process stays free to make it on demand.
//
// Progress shows in a small window of ours ("<title> - translating shaders 12/80", then "<title> -
// preparing shaders 123/890"), from a second into the warm-up on (quick ones show nothing); closing it
// quits, as closing the title's window would.

#pragma once

#include "common/types.h"

// Runs the warm-up (creating the desktop device and opening the shader cache first, as the title would
// on its first D3D12 call). Returns once it is done. `everything`: makes also the recorded compute
// pipelines no run has dispatched and the undrawn graphics recipes, and lets nothing wait for the next run. It takes minutes the first time;
// what is made when its window is closed is kept.
void pipeline_warmup_run(const wchar_t* display_name, const wchar_t* exe_path, bool everything);
