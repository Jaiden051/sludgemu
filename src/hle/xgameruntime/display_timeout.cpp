#include "hle/xgameruntime/display_timeout.h"

#include <stdlib.h>

#include "common/log.h"

// Each deferral handle is a host power request (PowerCreateRequest) with
// PowerRequestDisplayRequired set while the title has focus. Multiple handles are independent:
// every handle holds its own request and closing one only releases that handle; the host keeps
// the display awake until all handles are closed or the title loses focus.

struct Deferral {
    Deferral* next;
    HANDLE request;
    bool applied; // request currently has PowerRequestDisplayRequired set
};

static SRWLOCK g_display_timeout_lock = SRWLOCK_INIT;
static Deferral* g_deferrals;
static bool g_active; // title has focus

static HRESULT apply(Deferral* d, bool active) {
    if (active == d->applied)
        return S_OK;
    BOOL ok = active ? PowerSetRequest(d->request, PowerRequestDisplayRequired)
                     : PowerClearRequest(d->request, PowerRequestDisplayRequired);
    if (!ok)
        return HRESULT_FROM_WIN32(GetLastError());
    d->applied = active;
    return S_OK;
}

void display_timeout_set_active(bool active) {
    AcquireSRWLockExclusive(&g_display_timeout_lock);
    if (g_active != active) {
        g_active = active;
        for (Deferral* d = g_deferrals; d; d = d->next) {
            HRESULT hr = apply(d, active);
            if (FAILED(hr))
                LOG_W("xgr", "display deferral focus change failed (0x%08lx)", (unsigned long)hr);
        }
    }
    ReleaseSRWLockExclusive(&g_display_timeout_lock);
}

HRESULT WINAPI XDisplayAcquireTimeoutDeferral(RuntimeSelf, HANDLE* handle) {
    if (!handle)
        return E_INVALIDARG;
    *handle = nullptr;

    static wchar_t reason[] = L"sludgemu screen timeout deferral";
    REASON_CONTEXT context = {};
    context.Version = POWER_REQUEST_CONTEXT_VERSION;
    context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    context.Reason.SimpleReasonString = reason;

    Deferral* d = (Deferral*)calloc(1, sizeof(Deferral));
    if (!d)
        return E_OUTOFMEMORY;
    d->request = PowerCreateRequest(&context);
    if (d->request == INVALID_HANDLE_VALUE) {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        free(d);
        return hr;
    }

    AcquireSRWLockExclusive(&g_display_timeout_lock);
    HRESULT hr = apply(d, g_active);
    if (SUCCEEDED(hr)) {
        d->next = g_deferrals;
        g_deferrals = d;
        *handle = d;
    }
    ReleaseSRWLockExclusive(&g_display_timeout_lock);
    if (FAILED(hr)) {
        CloseHandle(d->request);
        free(d);
    }
    return hr;
}

void WINAPI XDisplayCloseTimeoutDeferralHandle(RuntimeSelf, HANDLE handle) {
    if (!handle)
        return;
    Deferral* d = (Deferral*)handle;

    AcquireSRWLockExclusive(&g_display_timeout_lock);
    Deferral** pp = &g_deferrals;
    while (*pp && *pp != d)
        pp = &(*pp)->next;
    if (*pp != d) {
        ReleaseSRWLockExclusive(&g_display_timeout_lock);
        return;
    }
    *pp = d->next;
    ReleaseSRWLockExclusive(&g_display_timeout_lock);
    // Closing the last handle releases its request even if clearing it fails.
    if (FAILED(apply(d, false)))
        LOG_W("xgr", "failed to clear display deferral on close");
    CloseHandle(d->request);
    free(d);
}
