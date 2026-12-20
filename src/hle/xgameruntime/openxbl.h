#pragma once

#include "common/types.h"
#include <nlohmann/json_fwd.hpp>
#include <string>

// Unqualified legacy caches may contain the account's default language.
inline constexpr wchar_t openxbl_cache_name[] = L"openxbl.en-US.json";

// Only fixed HTTPS origins are allowed. Never use an asset or achievement ID as a file name.
inline constexpr char openxbl_icon_origin[] = "https://images-eds-ssl.xboxlive.com/";
inline constexpr usize openxbl_icon_limit = KiB(256);
bool openxbl_icon_url(const std::string& url);
std::wstring openxbl_icon_path(const wchar_t* dir, const std::string& url);

// Before guest startup only. Never sends local player state or progress.
void openxbl_sync(const wchar_t* dir, u32 title_id);

// Append one OpenXBL page and return the next token (empty for the final page).
bool openxbl_page(nlohmann::json& response, nlohmann::json& rows, std::string& next);

// Convert Xbox definitions to our offline catalog, discarding all player state.
bool openxbl_catalog(u32 title_id, const nlohmann::json& definitions,
                     const nlohmann::json& title_metadata, nlohmann::json& catalog);
