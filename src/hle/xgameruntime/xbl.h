#pragma once

#include "common/types.h"
#include <nlohmann/json_fwd.hpp>
#include <string>

// Unqualified legacy caches may contain the account's default language. The name predates direct
// Xbox Live lookups; the catalog format is unchanged, so existing caches stay valid.
inline constexpr wchar_t xbl_cache_name[] = L"openxbl.en-US.json";

// Only fixed HTTPS origins are allowed. Never use an asset or achievement ID as a file name.
inline constexpr char xbl_icon_origin[] = "https://images-eds-ssl.xboxlive.com/";
inline constexpr usize xbl_icon_limit = KiB(256);
bool xbl_icon_url(const std::string& url);
std::wstring xbl_icon_path(const wchar_t* dir, const std::string& url);

// Before guest startup only. Never sends local player state or progress.
void xbl_sync(const wchar_t* dir, u32 title_id);

// Append one Xbox Live achievements page and return the next token (empty for the final page).
bool xbl_page(nlohmann::json& response, nlohmann::json& rows, std::string& next);

// Convert Xbox definitions to our offline catalog, discarding all player state.
bool xbl_catalog(u32 title_id, const nlohmann::json& definitions, nlohmann::json& catalog);
