#include "hle/xgameruntime/openxbl.h"

#include <charconv>
#include <nlohmann/json.hpp>
#include <unordered_map>

namespace {
using Json = nlohmann::json;

bool text(const Json& value, usize limit) {
    if (!value.is_string())
        return false;
    auto& s = value.get_ref<const std::string&>();
    return s.size() <= limit && s.find('\0') == s.npos;
}

bool identifier(const Json& value) {
    return text(value, 128) && !value.get_ref<const std::string&>().empty() &&
           value.get_ref<const std::string&>().find_first_of("\r\n") == std::string::npos;
}

bool points(const Json& value, u32& out) {
    if (value.is_number_unsigned() && value <= UINT32_MAX) {
        out = value.get<u32>();
        return true;
    }
    if (!text(value, 10))
        return false;
    auto& s = value.get_ref<const std::string&>();
    auto end = s.data() + s.size();
    auto result = std::from_chars(s.data(), end, out);
    return result.ec == std::errc{} && result.ptr == end;
}

bool score(const Json& row, u32& out) {
    if (row.contains("gamerscore"))
        return points(row["gamerscore"], out);
    if (!row.contains("rewards") || !row["rewards"].is_array())
        return false;
    for (auto& reward : row["rewards"]) {
        if (reward.contains("type") && reward["type"] == "Gamerscore")
            return reward.contains("value") && points(reward["value"], out);
    }
    return true; // Non-Gamerscore rewards and zero-point achievements.
}

bool matches_title(const Json& row, u32 title_id) {
    if (row.contains("titleId") && row["titleId"] != title_id && row["titleId"] != std::to_string(title_id))
        return false;
    if (!row.contains("titleAssociations"))
        return true;
    for (auto& assoc : row["titleAssociations"])
        if (assoc.contains("id") && (assoc["id"] == title_id || assoc["id"] == std::to_string(title_id)))
            return true;
    return false;
}
} // namespace

bool openxbl_icon_url(const std::string& url) {
    if (!url.starts_with(openxbl_icon_origin) || url.size() > 4096)
        return false;
    for (unsigned char c : url)
        if (c <= ' ' || c >= 127 || c == '\\' || c == '#')
            return false;
    return true;
}

std::wstring openxbl_icon_path(const wchar_t* dir, const std::string& url) {
    // Stable FNV-1a cache key. Changed artwork URLs cannot reuse an old thumbnail.
    u64 hash = 0xcbf29ce484222325ull;
    for (unsigned char c : url)
        hash = (hash ^ c) * 0x100000001b3ull;
    wchar_t file[40];
    swprintf_s(file, L"icon-%016llx.img", (unsigned long long)hash);
    return std::wstring(dir) + file;
}

bool openxbl_page(Json& response, Json& rows, std::string& next) {
    // OpenXBL wraps the Xbox response in content. Both the rows and pagingInfo live there.
    Json& data = response.contains("content") ? response["content"] : response;
    if (!data.is_object() || !data["achievements"].is_array() || data["achievements"].empty())
        return false;
    auto& page = data["achievements"];
    auto& paging = data["pagingInfo"];
    next.clear();
    if (!paging.is_null()) {
        if (!paging.is_object())
            return false;
        auto& token = paging["continuationToken"];
        if (!token.is_null()) {
            if (!text(token, 2048))
                return false;
            next = token.get<std::string>();
        }
        auto& total = paging["totalRecords"];
        if (next.empty() && !total.is_null() && total != rows.size() + page.size())
            return false;
    }
    for (auto& row : page)
        rows.push_back(std::move(row));
    return true;
}

bool openxbl_catalog(u32 title_id, const Json& definitions, const Json& title_metadata, Json& catalog) {
    if (!title_id || !definitions.is_array() || definitions.empty() || !title_metadata.is_array())
        return false;
    // Optional player endpoint supplies localized definitions where the title endpoint only has rarity.
    std::unordered_map<std::string, const Json*> by_id;
    for (const auto& row : title_metadata) {
        if (!row.contains("id") || !identifier(row["id"]) || !matches_title(row, title_id) ||
            !by_id.emplace(row["id"].get<std::string>(), &row).second)
            return false;
    }
    Json entries = Json::array();
    std::string service;
    for (const auto& row : definitions) {
        if (!row.contains("id") || !identifier(row["id"]) || !matches_title(row, title_id) ||
            !row.contains("name") || !identifier(row["name"]) ||
            !row.contains("description") || !text(row["description"], 8192) ||
            !row.contains("serviceConfigId") || !identifier(row["serviceConfigId"]) ||
            !row.contains("isSecret") || !row["isSecret"].is_boolean())
            return false;
        auto id = row["id"].get<std::string>();
        auto [it, inserted] = by_id.try_emplace(id, &row);
        if (!it->second || (!title_metadata.empty() && inserted))
            return false;
        const Json& meta = *it->second;
        it->second = nullptr; // Reject duplicate IDs, including across page boundaries.
        if (service.empty())
            service = row["serviceConfigId"].get<std::string>();
        if (row["serviceConfigId"] != service || (meta.contains("serviceConfigId") && meta["serviceConfigId"] != service))
            return false;
        u32 value = 0;
        if (!score(row, value))
            return false;
        Json entry = {{"id", id}, {"name", row["name"]}, {"description", row["description"]},
                      {"secret", row["isSecret"]}, {"score", value}};
        for (auto* source : {&row, &meta}) {
            if (!source->contains("mediaAssets") || !(*source)["mediaAssets"].is_array())
                continue;
            for (const auto& asset : (*source)["mediaAssets"]) {
                if (asset.contains("type") && asset["type"] == "Icon" && asset.contains("url") &&
                    asset["url"].is_string() && openxbl_icon_url(asset["url"].get_ref<const std::string&>())) {
                    entry["iconUrl"] = asset["url"];
                    break;
                }
            }
            if (entry.contains("iconUrl") || &row == &meta)
                break;
        }
        if (row.contains("lockedDescription") && !row["lockedDescription"].is_null()) {
            if (!text(row["lockedDescription"], 8192))
                return false;
            entry["lockedDescription"] = row["lockedDescription"];
        }
        if (meta.contains("rarity") && !meta["rarity"].is_null()) {
            auto& rarity = meta["rarity"];
            if (!rarity.is_object())
                return false;
            if (rarity.contains("currentCategory"))
                entry["rare"] = rarity["currentCategory"] == "Rare";
            if (rarity.contains("currentPercentage") && !rarity["currentPercentage"].is_null()) {
                auto& percent = rarity["currentPercentage"];
                if (!percent.is_number() || percent < 0 || percent > 100)
                    return false;
                entry["rarityPercent"] = percent;
            }
        }
        entries.push_back(std::move(entry));
    }
    if (entries.size() != by_id.size())
        return false;
    // SCIDs are GUIDs; the local service uses the lowercase form in routes and progress files.
    for (char& c : service)
        if (c >= 'A' && c <= 'F')
            c += 'a' - 'A';
    catalog = {{"titleId", title_id}, {"serviceConfigId", service}, {"mediaAssetsImported", true},
               {"achievements", std::move(entries)}};
    return true;
}
