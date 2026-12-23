// Windows.Xbox.SmartGlass: companion apps on phones and tablets. None ever connects.

#include "hle/winrt/winrt.h"

struct DeviceWatcherInterface : public IInspectable {
    WINRT_EVENT_SLOTS(DeviceAdded);
    WINRT_EVENT_SLOTS(DeviceRemoved);
};

static const IID k_iid_device_watcher = {
    0x0e9b9ff2, 0x8b3e, 0x4e4e, {0xad, 0x80, 0x6d, 0xf4, 0xee, 0x94, 0x73, 0x7b}};

struct DeviceWatcher : WinRtObject<DeviceWatcherInterface> {
    DeviceWatcher() : WinRtObject(L"Windows.Xbox.SmartGlass.SmartGlassDeviceWatcher", k_iid_device_watcher) {}
    WINRT_EVENT(DeviceAdded)
    WINRT_EVENT(DeviceRemoved)
};

static HRESULT device_watcher_activate(IInspectable** instance) {
    *instance = new DeviceWatcher();
    return S_OK;
}

MIDL_INTERFACE("913ef096-097b-4672-be90-f3a75ab5ca11")
DeviceStaticsInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateFromIdAsync(HSTRING id, WinRtAsyncInterface * *operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindAllAsync(WinRtAsyncInterface * *operation) = 0;
};

struct DeviceStatics : WinRtObject<DeviceStaticsInterface> {
    DeviceStatics() : WinRtObject(L"Windows.Xbox.SmartGlass.SmartGlassDevice") {}
    HRESULT STDMETHODCALLTYPE CreateFromIdAsync(HSTRING, WinRtAsyncInterface**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE FindAllAsync(WinRtAsyncInterface** operation) override {
        *operation = new WinRtAsync(new WinRtList(nullptr, __uuidof(IInspectable)));
        return S_OK;
    }
};

static DeviceStatics g_device_statics;

static IInspectable* device_statics(REFIID iid) {
    return iid == __uuidof(DeviceStaticsInterface) ? &g_device_statics : nullptr;
}

const WinRtClass g_smart_glass_classes[] = {
    {L"Windows.Xbox.SmartGlass.SmartGlassDeviceWatcher", nullptr, device_watcher_activate},
    {L"Windows.Xbox.SmartGlass.SmartGlassDevice", device_statics, nullptr},
};
const u32 g_smart_glass_class_count = ARRAY_COUNT(g_smart_glass_classes);
