#include "test.h"

#include "hle/xgameruntime/display_timeout.h"
#include "hle/xgameruntime/launch.h"

void test_launch() {
    // These must fail before dispatching to any installed application.
    CHECK(XLaunchUri(nullptr, nullptr, nullptr) == E_INVALIDARG);
    CHECK(XLaunchUri(nullptr, nullptr, "relative/path") == E_INVALIDARG);
    CHECK(XLaunchUri(nullptr, nullptr, "https://invalid/\xff") == HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION));
    CHECK(XLaunchUri(nullptr, nullptr, "file:///C:/") == E_ACCESSDENIED);
    CHECK(XLaunchUri(nullptr, nullptr, "MS-BGM-FiLe:///C:/") == E_ACCESSDENIED);

    CHECK(XDisplayAcquireTimeoutDeferral(nullptr, nullptr) == E_INVALIDARG);
    HANDLE first = nullptr, second = nullptr;
    display_timeout_set_active(false);
    CHECK(XDisplayAcquireTimeoutDeferral(nullptr, &first) == S_OK);
    CHECK(XDisplayAcquireTimeoutDeferral(nullptr, &second) == S_OK);
    CHECK(first && second && first != second);
    display_timeout_set_active(true);
    if (first)
        XDisplayCloseTimeoutDeferralHandle(nullptr, first);
    display_timeout_set_active(false);
    display_timeout_set_active(true);
    if (second)
        XDisplayCloseTimeoutDeferralHandle(nullptr, second);
    display_timeout_set_active(false);
}
