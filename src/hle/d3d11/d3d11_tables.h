#pragma once

#include "common/types.h"

// Entry names of the Direct3D 11 and DXGI function tables of the first Xbox One system, indexed like the
// tables themselves in version 1 of the runtime, with the entries only version 2 has last. Tables with the
// same entries share one list.

extern const char* const k_d3d11_device_entries[86];
extern const char* const k_d3d11_context_entries[273];
extern const char* const k_d3d11_dma_context_entries[38];
extern const char* const k_d3d11_compute_context_entries[60];
extern const char* const k_d3d11_resource_entries[14];
extern const char* const k_d3d11_shader_resource_view_entries[13];
extern const char* const k_d3d11_view_entries[11];
extern const char* const k_d3d11_state_entries[11];
extern const char* const k_d3d11_query_entries[11];
extern const char* const k_d3d11_shader_entries[9];
extern const char* const k_d3d11_dxgi_device_entries[18];
extern const char* const k_d3d11_dxgi_adapter_entries[13];
extern const char* const k_d3d11_dxgi_output_entries[24];
extern const char* const k_d3d11_dxgi_factory_entries[26];
extern const char* const k_d3d11_swap_chain_entries[31];

// Version 2 has entries of its own among those of version 1. Fills `out` (`count` of them) with the index in
// `names` of each entry the title's table has, and returns how many it has. `version` is the one the title
// creates its device with, the major one in the high half.
u32 d3d11_table_layout(const char* const* names, u32 count, u32 version, u16* out);
