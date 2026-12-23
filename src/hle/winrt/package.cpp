// Windows.ApplicationModel.Package and Windows.Xbox.Management.Deployment: the title's package, which is
// completely installed, and its downloadable content.

#include "hle/winrt/winrt.h"

#include <stdio.h>
#include <stdlib.h>

#include "core/title.h"

#include <windows.applicationmodel.h>

using namespace ABI::Windows::ApplicationModel;

typedef __FIVectorView_1_Windows__CApplicationModel__CPackage PackageList;

struct TitlePackage : WinRtObject<IPackage> {
    TitlePackage() : WinRtObject(L"Windows.ApplicationModel.Package") {}
    HRESULT STDMETHODCALLTYPE get_Id(IPackageId**) override { return WINRT_NOT_IMPLEMENTED(); }
    HRESULT STDMETHODCALLTYPE get_InstalledLocation(ABI::Windows::Storage::IStorageFolder**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE get_IsFramework(boolean* value) override {
        *value = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Dependencies(PackageList**) override { return WINRT_NOT_IMPLEMENTED(); }
};

static TitlePackage g_package;

struct PackageStatics : WinRtObject<IPackageStatics> {
    PackageStatics() : WinRtObject(L"Windows.ApplicationModel.Package") {}
    HRESULT STDMETHODCALLTYPE get_Current(IPackage** value) override {
        g_package.AddRef();
        *value = &g_package;
        return S_OK;
    }
};

struct TransferWatcherInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_ChunkIds(WinRtListInterface** value) = 0;
    WINRT_EVENT_SLOTS(ChunkCompleted);
    WINRT_EVENT_SLOTS(ProgressChanged);
    WINRT_EVENT_SLOTS(TransferCompleted);
};

struct TransferWatcher : WinRtObject<TransferWatcherInterface> {
    TransferWatcher() : WinRtObject(L"Windows.Xbox.Management.Deployment.PackageTransferWatcher") {}
    HRESULT STDMETHODCALLTYPE get_ChunkIds(WinRtListInterface** value) override {
        *value = new WinRtList(nullptr, __uuidof(IInspectable));
        return S_OK;
    }
    WINRT_EVENT(ChunkCompleted)
    WINRT_EVENT(ProgressChanged)
    WINRT_EVENT(TransferCompleted)
};

MIDL_INTERFACE("a306e506-12f9-460a-b0ae-50ba328c786c")
TransferWatcherStaticsInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateForChunks(IPackage * package, IInspectable * chunk_ids,
                                                      TransferWatcherInterface * *watcher) = 0;
    virtual HRESULT STDMETHODCALLTYPE Create(IPackage * package, TransferWatcherInterface * *watcher) = 0;
};

struct TransferWatcherStatics : WinRtObject<TransferWatcherStaticsInterface> {
    TransferWatcherStatics() : WinRtObject(L"Windows.Xbox.Management.Deployment.PackageTransferWatcher") {}
    HRESULT STDMETHODCALLTYPE CreateForChunks(IPackage* package, IInspectable*,
                                              TransferWatcherInterface** watcher) override {
        return Create(package, watcher);
    }
    HRESULT STDMETHODCALLTYPE Create(IPackage*, TransferWatcherInterface** watcher) override {
        *watcher = new TransferWatcher();
        return S_OK;
    }
};

MIDL_INTERFACE("971feaaf-98f8-4038-b8c1-3a5f1a043b97")
ContentManagerInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE FindPackages(s32 filter, WinRtListInterface * *packages) = 0;
    WINRT_EVENT_SLOTS(DownloadableContentPackageInstallCompleted);
    WINRT_EVENT_SLOTS(DownloadableContentPackageInstallCompletedWithDetails);
};

static const IID k_iid_content_list = {
    0xa4bc9ce8, 0xd7a3, 0x5781, {0x8d, 0xb4, 0xd2, 0x72, 0x07, 0x57, 0xa8, 0x72}};

struct ContentManager : WinRtObject<ContentManagerInterface> {
    ContentManager()
        : WinRtObject(L"Windows.Xbox.Management.Deployment.DownloadableContentPackageManager",
                      __uuidof(ContentManagerInterface)) {}
    HRESULT STDMETHODCALLTYPE FindPackages(s32, WinRtListInterface** packages) override {
        *packages = new WinRtList(nullptr, k_iid_content_list);
        return S_OK;
    }
    WINRT_EVENT(DownloadableContentPackageInstallCompleted)
    WINRT_EVENT(DownloadableContentPackageInstallCompletedWithDetails)
};

static HRESULT content_manager_activate(IInspectable** instance) {
    *instance = new ContentManager();
    return S_OK;
}

MIDL_INTERFACE("00193376-6a84-4c67-84a5-3b8a8aaea712")
LiveConfigurationInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_TitleId(HSTRING * value) = 0; // in decimal
    virtual HRESULT STDMETHODCALLTYPE get_PrimaryServiceConfigId(HSTRING * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SandboxId(HSTRING * value) = 0;
};

struct LiveConfiguration : WinRtObject<LiveConfigurationInterface> {
    LiveConfiguration() : WinRtObject(L"Windows.Xbox.Services.XboxLiveConfiguration") {}
    HRESULT STDMETHODCALLTYPE get_TitleId(HSTRING* value) override {
        char text[16];
        snprintf(text, sizeof(text), "%lu", strtoul(g_title.title_id, nullptr, 16));
        return winrt_string(text, value);
    }
    HRESULT STDMETHODCALLTYPE get_PrimaryServiceConfigId(HSTRING* value) override {
        return winrt_string("", value); // there is no service to configure
    }
    HRESULT STDMETHODCALLTYPE get_SandboxId(HSTRING* value) override { return winrt_string("RETAIL", value); }
};

static LiveConfiguration g_live_configuration;

static IInspectable* live_configuration_statics(REFIID iid) {
    return iid == __uuidof(LiveConfigurationInterface) ? &g_live_configuration : nullptr;
}

static PackageStatics g_package_statics;
static TransferWatcherStatics g_watcher_statics;

static IInspectable* package_statics(REFIID iid) {
    return iid == __uuidof(IPackageStatics) ? &g_package_statics : nullptr;
}

static IInspectable* watcher_statics(REFIID iid) {
    return iid == __uuidof(TransferWatcherStaticsInterface) ? &g_watcher_statics : nullptr;
}

const WinRtClass g_package_classes[] = {
    {L"Windows.ApplicationModel.Package", package_statics, nullptr},
    {L"Windows.Xbox.Management.Deployment.PackageTransferWatcher", watcher_statics, nullptr},
    {L"Windows.Xbox.Management.Deployment.DownloadableContentPackageManager", nullptr,
     content_manager_activate},
    {L"Windows.Xbox.Services.XboxLiveConfiguration", live_configuration_statics, nullptr},
};
const u32 g_package_class_count = ARRAY_COUNT(g_package_classes);
