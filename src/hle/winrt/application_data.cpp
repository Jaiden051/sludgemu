// Windows.Storage.ApplicationData, the storage a title keeps for itself, and SharedStorageHelper.dll, which
// packages of titles for earlier consoles come with: storage those titles share. Both are folders among the
// title's data here.

#include "hle/winrt/winrt.h"

#include "core/title.h"
#include "hle/hle.h"

static HRESULT data_folder(const wchar_t* name, HSTRING* path) {
    wchar_t dir[MAX_PATH];
    if (!title_data_dir(name, dir, MAX_PATH))
        return E_FAIL;
    return WindowsCreateString(dir, (UINT32)wcslen(dir), path);
}

// The console's IStorageItem starts with what comes later on the desktop.
struct DECLSPEC_UUID("4207A996-CA2F-42F7-BDE8-8B10457A7F30") IConsoleStorageItem : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Name(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Path(HSTRING* value) = 0;
};
struct LocalFolder : WinRtObject<IConsoleStorageItem> {
    LocalFolder() : WinRtObject(L"Windows.Storage.StorageFolder", __uuidof(IConsoleStorageItem)) {}
    HRESULT STDMETHODCALLTYPE get_Name(HSTRING* value) override {
        return WindowsCreateString(L"local", 5, value);
    }
    HRESULT STDMETHODCALLTYPE get_Path(HSTRING* value) override { return data_folder(L"local", value); }
};

struct IConsoleApplicationData : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_LocalFolder(IConsoleStorageItem** value) = 0;
};
struct ApplicationData : WinRtObject<IConsoleApplicationData> {
    ApplicationData() : WinRtObject(L"Windows.Storage.ApplicationData") {}
    HRESULT STDMETHODCALLTYPE get_LocalFolder(IConsoleStorageItem** value) override {
        *value = new LocalFolder;
        return S_OK;
    }
};

struct DECLSPEC_UUID("5612147B-E843-45E3-94D8-06169E3C8E17") IConsoleApplicationDataStatics : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Current(IConsoleApplicationData** value) = 0;
};
struct ApplicationDataStatics : WinRtObject<IConsoleApplicationDataStatics> {
    ApplicationDataStatics() : WinRtObject(L"Windows.Storage.ApplicationData") {}
    HRESULT STDMETHODCALLTYPE get_Current(IConsoleApplicationData** value) override {
        *value = new ApplicationData;
        return S_OK;
    }
};

static IInspectable* application_data_statics(REFIID iid) {
    static ApplicationDataStatics s_statics;
    return iid == __uuidof(IConsoleApplicationDataStatics) ? &s_statics : nullptr;
}

const WinRtClass g_application_data_classes[] = {
    {L"Windows.Storage.ApplicationData", application_data_statics, nullptr},
};
const u32 g_application_data_class_count = ARRAY_COUNT(g_application_data_classes);

struct SharedStorageManager {
    virtual HRESULT WINAPI mount(HSTRING* path) { return data_folder(L"shared", path); }
    virtual HRESULT WINAPI unmount() { return S_OK; }
};

static HRESULT WINAPI GetSharedStorageManager(SharedStorageManager** out) {
    static SharedStorageManager s_manager;
    if (!out)
        return E_POINTER;
    *out = &s_manager;
    return S_OK;
}

static const HleExport k_exports[] = {
    HLE_EXPORT(GetSharedStorageManager),
};
extern const HleModule g_hle_module_shared_storage = {"sharedstoragehelper.dll", k_exports,
                                                      ARRAY_COUNT(k_exports)};
