#include "test.h"

#include <windows.h>
#include <nlohmann/json.hpp>

#include "hle/xgameruntime/achievements.h"
#include "hle/xgameruntime/user.h"

int g_failures;
using Json = nlohmann::json;

int main() {
    wchar_t temp[MAX_PATH], folder[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"ach", 0, folder) ||
        !DeleteFileW(folder) || !CreateDirectoryW(folder, nullptr))
        return 1;
    std::wstring dir = std::wstring(folder) + L"\\";
    auto state = dir + L"progress.json";
    auto catalog = dir + L"definitions.json";
    const std::string user = std::to_string(LOCAL_USER_XUID);
    const std::string base = "https://achievements.xboxlive.com/users/xuid(" + user + ")/achievements";
    std::string response;
    auto post = [&](const std::string& changes, u32 title = 42) {
        std::string body = R"({"action":"progressUpdate","serviceConfigId":"abc","titleId":)" +
                           std::to_string(title) + ",\"userId\":\"" + user + "\",\"achievements\":[" + changes + "]}";
        return achievement_request("POST", (base + "/abc/update").c_str(), (const u8*)body.data(),
                                   body.size(), response);
    };
    const char* unlock = R"({"id":"1","percentComplete":100})";
    Achievement toast;
    std::vector<Achievement> list;
    u64 revision = 0;
    CHECK(achievements_init(dir.c_str(), 42));
    CHECK(post(unlock, 43) == 400);
    CHECK(post(R"({"id":"1","percentComplete":100},{"id":"2","percentComplete":101})") == 400);
    CHECK(!achievements_pending());
    CHECK(post(R"({"id":"1","percentComplete":70})") == 200);
    CHECK(post(R"({"id":"1","percentComplete":10})") == 200);
    achievements_snapshot(list, revision);
    CHECK(list.size() == 1 && list[0].progress == 70 && list[0].name == "Achievement #1");
    CHECK(!achievements_take_toast(toast));
    FILE* f = _wfopen(catalog.c_str(), L"wb");
    if (!f)
        return 1;
    fputs(R"({"serviceConfigId":"abc","achievements":[{"id":"1","name":"First steps","score":10},)"
          R"({"id":"2","name":"Hidden","secret":true}]})", f);
    fclose(f);
    CHECK(achievements_init(dir.c_str(), 42));
    CHECK(achievement_request("GET", (base + "?titleId=42").c_str(), nullptr, 0, response) == 200);
    Json data = Json::parse(response, nullptr, false);
    CHECK(data.is_object() && data["achievements"][0]["progression"]["requirements"][0]["current"] == "70");
    CHECK(SetFileAttributesW(state.c_str(), FILE_ATTRIBUTE_READONLY));
    CHECK(post(unlock) == 500);
    CHECK(!achievements_pending());
    CHECK(SetFileAttributesW(state.c_str(), FILE_ATTRIBUTE_NORMAL));
    CHECK(post(unlock) == 200);
    CHECK(post(unlock) == 200);
    CHECK(achievements_take_toast(toast) && toast.name == "First steps" && toast.score == 10 && toast.unlocked);
    CHECK(!achievements_take_toast(toast));
    CHECK(achievements_init(dir.c_str(), 42));
    CHECK(post(unlock) == 200);
    CHECK(!achievements_pending());
    achievements_snapshot(list, revision);
    CHECK(list.size() == 2 && list[0].unlocked == toast.unlocked && list[1].secret && !list[1].progress);
    CHECK(achievement_request("GET", (base + "?titleId=42&unlockedOnly=true").c_str(), nullptr, 0, response) == 200);
    data = Json::parse(response, nullptr, false);
    CHECK(data.is_object() && data["achievements"].size() == 1 && data["achievements"][0]["progressState"] == "Achieved");
    CHECK(achievement_request("GET", (base + "/abc/1").c_str(), nullptr, 0, response) == 200);
    CHECK(achievement_request("GET", (base + "?titleId=420").c_str(), nullptr, 0, response) == 404);
    CHECK(achievement_request("GET", "https://achievements.xboxlive.com/users/xuid(2)/achievements?titleId=42",
                              nullptr, 0, response) == 404);
    DeleteFileW(state.c_str());
    DeleteFileW(catalog.c_str());
    RemoveDirectoryW(folder);
    printf("Local achievements: %d failures\n", g_failures);
    return g_failures;
}
