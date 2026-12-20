// XSAPI is linked into the title. Its HTTP library offers a local response callback, so neither
// a system-wide proxy nor an Xbox account is needed. Only bind the achievements origin.
#include "hle/xgameruntime/achievements.h"

#include <windows.h>
#include <mutex>

#include "common/log.h"

namespace {
using Mock = void*;
using Matched = void CALLBACK(Mock, const char*, const char*, const u8*, u32, void*);
struct Http {
    HRESULT(WINAPI* create)(Mock*);
    HRESULT(WINAPI* close)(Mock);
    HRESULT(WINAPI* add)(Mock, const char*, const char*, const u8*, u32);
    HRESULT(WINAPI* remove)(Mock);
    HRESULT(WINAPI* callback)(Mock, Matched*, void*);
    HRESULT(WINAPI* status)(Mock, u32);
    HRESULT(WINAPI* bytes)(Mock, const u8*, u32);
};
Http http;
std::mutex registration;
Mock get, post;
constexpr char origin[] = "https://achievements.xboxlive.com/";

bool bind_http() {
    HMODULE dll = GetModuleHandleW(L"libHttpClient.GDK.dll");
    if (!dll)
        return false;
    Http api = {
        (decltype(api.create))GetProcAddress(dll, "HCMockCallCreate"),
        (decltype(api.close))GetProcAddress(dll, "HCMockCallCloseHandle"),
        (decltype(api.add))GetProcAddress(dll, "HCMockAddMock"),
        (decltype(api.remove))GetProcAddress(dll, "HCMockRemoveMock"),
        (decltype(api.callback))GetProcAddress(dll, "HCMockSetMockMatchedCallback"),
        (decltype(api.status))GetProcAddress(dll, "HCMockResponseSetStatusCode"),
        (decltype(api.bytes))GetProcAddress(dll, "HCMockResponseSetResponseBodyBytes"),
    };
    if (!api.create || !api.close || !api.add || !api.remove || !api.callback || !api.status || !api.bytes)
        return false;
    http = api;
    return true;
}

void CALLBACK respond(Mock mock, const char* method, const char* url, const u8* body, u32 size, void*) {
    std::string response;
    u32 status = achievement_request(method, url, body, size, response);
    if (FAILED(http.bytes(mock, (const u8*)response.data(), (u32)response.size())))
        status = 500;
    if (FAILED(http.status(mock, status)))
        LOG_E("xgr", "could not deliver local achievement response");
    else
        LOG_I("xgr", "local achievements %s: %u", method, status);
}
} // namespace

bool achievement_intercept(const char* method, const char* url) {
    if (!achievements_title_id() || strncmp(url, origin, sizeof(origin) - 1) ||
        (strcmp(method, "GET") && strcmp(method, "POST")))
        return false;
    std::lock_guard guard(registration);
    if (!http.create && !bind_http())
        return false;
    // HC cleanup or clearing mocks invalidates registrations. Install before releasing the
    // previous one so concurrent calls never see a gap. Add takes its own handle reference.
    Mock next = nullptr;
    if (FAILED(http.create(&next)))
        return false;
    if (FAILED(http.callback(next, respond, nullptr)) || FAILED(http.add(next, method, origin, nullptr, 0))) {
        http.close(next);
        return false;
    }
    Mock& previous = *method == 'G' ? get : post;
    if (previous) {
        http.remove(previous);
        http.close(previous);
    }
    previous = next;
    return true;
}
