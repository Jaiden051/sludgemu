#include "hle/xgameruntime/openxbl.h"

#include <windows.h>
#include <winhttp.h>
#include <memory>
#include <nlohmann/json.hpp>

#include "common/log.h"

namespace {
using Json = nlohmann::json;
using Handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

// Only the continuation token is provider controlled. Encode even URL delimiters.
std::wstring encode(const std::string& token) {
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring result;
    for (unsigned char c : token) {
        result += L'%';
        result += hex[c >> 4];
        result += hex[c & 15];
    }
    return result;
}

bool fetch(HINTERNET connection, const wchar_t* header, const std::wstring& route, ULONGLONG deadline, Json& rows) {
    std::wstring url = route;
    std::string body;
    usize remaining = MiB(8);
    for (int page = 0; page < 32 && GetTickCount64() < deadline; ++page) {
        Handle req(WinHttpOpenRequest(connection, L"GET", url.c_str(), nullptr, nullptr, nullptr,
                                      WINHTTP_FLAG_SECURE | WINHTTP_FLAG_ESCAPE_DISABLE), WinHttpCloseHandle);
        DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!req || !WinHttpSetOption(req.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects)) ||
            !WinHttpSendRequest(req.get(), header, (DWORD)-1, nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(req.get(), nullptr))
            return false;
        DWORD status = 0, size = sizeof(status);
        if (!WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 nullptr, &status, &size, nullptr) || status != 200) {
            LOG_W("xgr", "OpenXBL achievement lookup: HTTP %lu", status);
            return false;
        }
        body.clear();
        for (;;) {
            char chunk[16384];
            DWORD bytes;
            if (GetTickCount64() >= deadline || !WinHttpReadData(req.get(), chunk, sizeof(chunk), &bytes) || bytes > remaining)
                return false;
            if (!bytes)
                break;
            remaining -= bytes;
            body.append(chunk, bytes);
        }
        Json data = Json::parse(body, nullptr, false);
        if (!data.is_object() || !data["achievements"].is_array() || data["achievements"].empty())
            return false;
        for (auto& row : data["achievements"])
            rows.push_back(std::move(row));
        auto& paging = data["pagingInfo"];
        if (paging.is_null())
            return true;
        if (!paging.is_object())
            return false;
        auto& token = paging["continuationToken"];
        if (token.is_null() || token == "")
            return !paging.contains("totalRecords") || paging["totalRecords"].is_null() || paging["totalRecords"] == rows.size();
        if (!token.is_string() || token.get_ref<const std::string&>().size() > 2048)
            return false;
        auto next = route + L"?continuationToken=" + encode(token.get_ref<const std::string&>());
        if (next == url)
            return false;
        url = std::move(next);
    }
    return false;
}

bool download(u32 title_id, const wchar_t* header, Json& catalog) {
    Handle session(WinHttpOpen(L"SludgeMu", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0), WinHttpCloseHandle);
    if (!session || !WinHttpSetTimeouts(session.get(), 3000, 3000, 3000, 5000))
        return false;
    Handle connection(WinHttpConnect(session.get(), L"api.xbl.io", INTERNET_DEFAULT_HTTPS_PORT, 0), WinHttpCloseHandle);
    if (!connection)
        return false;
    // One startup budget across both endpoints, checked between blocking WinHTTP operations.
    auto deadline = GetTickCount64() + 15000;
    auto id = std::to_wstring(title_id);
    Json titles = Json::array();
    if (!fetch(connection.get(), header, L"/v2/achievements/title/" + id, deadline, titles))
        return false;
    if (openxbl_catalog(title_id, titles, Json::array(), catalog))
        return true;
    wchar_t user[21];
    DWORD n = GetEnvironmentVariableW(L"OPENXBL_XUID", user, ARRAY_COUNT(user));
    if (!n || n >= ARRAY_COUNT(user) || wcsspn(user, L"0123456789") != n) {
        LOG_W("xgr", "OpenXBL title response lacks complete definitions; set OPENXBL_XUID for player lookup");
        return false;
    }
    Json player = Json::array();
    return fetch(connection.get(), header, std::wstring(L"/v2/achievements/player/") + user + L"/" + id,
                 deadline, player) && openxbl_catalog(title_id, player, titles, catalog);
}
} // namespace

void openxbl_sync(const wchar_t* dir, u32 title_id) {
    wchar_t header[512] = L"X-Authorization: ";
    wchar_t* key = header + wcslen(header);
    DWORD capacity = (DWORD)(ARRAY_COUNT(header) - (key - header));
    DWORD n = GetEnvironmentVariableW(L"OPENXBL_API_KEY", key, capacity);
    if (!n)
        return;
    SetEnvironmentVariableW(L"OPENXBL_API_KEY", nullptr);
    std::wstring cache = std::wstring(dir) + L"openxbl.json";
    if (GetFileAttributesW((std::wstring(dir) + L"definitions.json").c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(cache.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Json catalog;
        if (n >= capacity || wcspbrk(key, L"\r\n") || !download(title_id, header, catalog)) {
            LOG_W("xgr", "OpenXBL catalog unavailable or incomplete, continuing with local progress");
        } else {
            auto temp = cache + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
            FILE* f = _wfopen(temp.c_str(), L"wb");
            auto data = catalog.dump();
            bool written = f && fwrite(data.data(), 1, data.size(), f) == data.size();
            if (!f || fclose(f) || !written || !MoveFileW(temp.c_str(), cache.c_str())) {
                LOG_W("xgr", "could not cache OpenXBL achievements");
                if (f)
                    DeleteFileW(temp.c_str());
            } else {
                LOG_I("xgr", "cached %zu OpenXBL achievements", catalog["achievements"].size());
            }
        }
    }
    SecureZeroMemory(header, sizeof(header));
}
