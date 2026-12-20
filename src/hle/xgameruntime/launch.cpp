#include "hle/xgameruntime/launch.h"

#include <windows.system.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>

#include "common/log.h"
#include "hle/xgameruntime/user.h"

namespace {
using namespace Microsoft::WRL;
using namespace Microsoft::WRL::Wrappers;
using namespace ABI::Windows::Foundation;

// Use the URI broker rather than shell execution: a guest string must never be treated as a
// path or command line. The PC launcher strips the console's background-media prefix.
static HRESULT launch(const wchar_t* text, unsigned length) {
    RoInitializeWrapper apartment(RO_INIT_MULTITHREADED);
    if (FAILED(apartment))
        return apartment;
    ComPtr<IUriRuntimeClassFactory> factory;
    HRESULT hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Foundation_Uri).Get(),
                                        IID_PPV_ARGS(&factory));
    if (FAILED(hr))
        return hr;
    ComPtr<IUriRuntimeClass> uri;
    hr = factory->CreateUri(HStringReference(text, length).Get(), &uri);
    if (FAILED(hr))
        return hr;
    HString scheme;
    hr = uri->get_SchemeName(scheme.GetAddressOf());
    if (FAILED(hr))
        return hr;
    if (scheme.Length() <= 1 || !_wcsicmp(scheme.GetRawBuffer(nullptr), L"file"))
        return E_ACCESSDENIED;

    ComPtr<ABI::Windows::System::ILauncherStatics> launcher;
    hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_System_Launcher).Get(),
                                IID_PPV_ARGS(&launcher));
    if (FAILED(hr))
        return hr;
    Event done(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!done.IsValid())
        return HRESULT_FROM_WIN32(GetLastError());
    auto completion = Callback<IAsyncOperationCompletedHandler<bool>>(
        [event = done.Get()](IAsyncOperation<bool>*, AsyncStatus) -> HRESULT {
            SetEvent(event);
            return S_OK;
        });
    if (!completion)
        return E_OUTOFMEMORY;
    ComPtr<IAsyncOperation<bool>> operation;
    hr = launcher->LaunchUriAsync(uri.Get(), &operation);
    if (FAILED(hr))
        return hr;
    hr = operation->put_Completed(completion.Get());
    if (FAILED(hr))
        return hr;
    WaitForSingleObject(done.Get(), INFINITE);
    boolean launched = false;
    hr = operation->GetResults(&launched);
    if (FAILED(hr))
        return hr;
    return launched ? S_OK : HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION);
}

struct LaunchRequest {
    const wchar_t* text;
    unsigned length;
};

static DWORD WINAPI launch_thread(void* context) {
    const auto* request = (const LaunchRequest*)context;
    return (DWORD)launch(request->text, request->length);
}
} // namespace

HRESULT WINAPI XLaunchUri(RuntimeSelf, void* user, const char* uri) {
    if (!uri || (user && !xuser_is_local(user)))
        return E_INVALIDARG;
    if (!_strnicmp(uri, "ms-bgm-", 7))
        uri += 7;
    const char* colon = strchr(uri, ':');
    if (!colon || colon == uri)
        return E_INVALIDARG;
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, uri, -1, nullptr, 0);
    if (!count)
        return HRESULT_FROM_WIN32(GetLastError());
    auto* wide = (wchar_t*)malloc((usize)count * sizeof(wchar_t));
    if (!wide)
        return E_OUTOFMEMORY;
    HRESULT hr;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, uri, -1, wide, count)) {
        hr = HRESULT_FROM_WIN32(GetLastError());
    } else {
        // The guest call blocks, but the caller may already belong to an STA.
        LaunchRequest request = {wide, (unsigned)count - 1};
        HANDLE thread = CreateThread(nullptr, 0, launch_thread, &request, 0, nullptr);
        if (thread) {
            WaitForSingleObject(thread, INFINITE);
            DWORD result;
            hr = GetExitCodeThread(thread, &result) ? (HRESULT)result : HRESULT_FROM_WIN32(GetLastError());
            CloseHandle(thread);
        } else {
            hr = HRESULT_FROM_WIN32(GetLastError());
        }
    }
    free(wide);
    if (FAILED(hr))
        LOG_W("xgr", "XLaunchUri: the URI could not be launched (0x%08lx)", (unsigned long)hr);
    return hr;
}
