#pragma once

#include "common/types.h"
#include <nlohmann/json_fwd.hpp>

// Before guest startup only. Never sends local player state or progress.
void openxbl_sync(const wchar_t* dir, u32 title_id);

// Convert Xbox definitions to our offline catalog, discarding all player state.
bool openxbl_catalog(u32 title_id, const nlohmann::json& definitions,
                     const nlohmann::json& title_metadata, nlohmann::json& catalog);
