#pragma once

#include "common/types.h"

// The console resource flags (D3D12_RESOURCE_FLAGS and the console's own) that Direct3D 11 bind and
// miscellaneous flags stand for.
u32 xg_resource_flags(u32 bind, u32 misc);
