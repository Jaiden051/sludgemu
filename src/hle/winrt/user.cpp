// Windows.Xbox.System.User: the signed-in user, player one's profile. No Xbox Live behind it.

#include "hle/winrt/winrt.h"

#include <stdio.h>

#include "hle/xgameruntime/user.h"

#define AGE_GROUP_ADULT      3
#define ONLINE_STATE_OFFLINE 0

static const IID k_iid_user_list = {
    0x39cf85cc, 0xa83f, 0x5bcd, {0x9b, 0x68, 0xd4, 0xd5, 0xcc, 0xcb, 0x6a, 0x9f}};
static const IID k_iid_u32_list = {
    0xe5ce1a07, 0x8d33, 0x5007, {0xba, 0x64, 0x7d, 0x25, 0x08, 0xcc, 0xf8, 0x5c}};

struct UserDisplayInfoInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Gamertag(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_GamerScore(u32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ApplicationDisplayName(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_GameDisplayName(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Reputation(s32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AgeGroup(s32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Privileges(WinRtListInterface** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetApplicationPictureAsync(s32 size, IInspectable* buffer,
                                                                 IInspectable** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGamerPictureAsync(s32 size, IInspectable* buffer,
                                                           IInspectable** operation) = 0;
};

struct UserDisplayInfo : WinRtObject<UserDisplayInfoInterface> {
    UserDisplayInfo() : WinRtObject(L"Windows.Xbox.System.UserDisplayInfo") {}
    HRESULT STDMETHODCALLTYPE get_Gamertag(HSTRING* value) override {
        return winrt_string(g_account.tags[0], value);
    }
    HRESULT STDMETHODCALLTYPE get_GamerScore(u32* value) override {
        *value = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_ApplicationDisplayName(HSTRING* value) override {
        return get_Gamertag(value);
    }
    HRESULT STDMETHODCALLTYPE get_GameDisplayName(HSTRING* value) override { return get_Gamertag(value); }
    HRESULT STDMETHODCALLTYPE get_Reputation(s32* value) override {
        *value = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_AgeGroup(s32* value) override {
        *value = AGE_GROUP_ADULT;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Privileges(WinRtListInterface** value) override {
        *value = new WinRtList(nullptr, k_iid_u32_list); // all of them need Xbox Live
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetApplicationPictureAsync(s32, IInspectable*, IInspectable**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE GetGamerPictureAsync(s32, IInspectable*, IInspectable**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
};

struct UserInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Id(u32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AudioDevices(WinRtListInterface** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Controllers(WinRtListInterface** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_DisplayInfo(UserDisplayInfoInterface** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsGuest(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsSignedIn(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Location(s32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Sponsor(UserInterface** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_XboxUserHash(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_XboxUserId(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTokenAndSignatureAsync(HSTRING method, HSTRING url, HSTRING headers,
                                                                IInspectable** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTokenAndSignatureBytesAsync(HSTRING method, HSTRING url,
                                                                     HSTRING headers, u32 size,
                                                                     const u8* body,
                                                                     IInspectable** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTokenAndSignatureTextAsync(HSTRING method, HSTRING url,
                                                                    HSTRING headers, HSTRING body,
                                                                    IInspectable** operation) = 0;
};

// Tokens come from Xbox Live, which can't be reached: the operation starts, then fails.
static HRESULT no_token(IInspectable** operation) {
    *operation = new WinRtAsync(nullptr, HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE));
    return S_OK;
}

struct User : WinRtObject<UserInterface> {
    UserDisplayInfo m_display_info;
    User() : WinRtObject(L"Windows.Xbox.System.User") {}
    HRESULT STDMETHODCALLTYPE get_Id(u32* value) override {
        *value = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_AudioDevices(WinRtListInterface** value) override {
        *value = new WinRtList(nullptr, __uuidof(IInspectable));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Controllers(WinRtListInterface** value) override {
        *value = new WinRtList(winrt_controller(), __uuidof(IInspectable));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_DisplayInfo(UserDisplayInfoInterface** value) override {
        m_display_info.AddRef();
        *value = &m_display_info;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_IsGuest(boolean* value) override {
        *value = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_IsSignedIn(boolean* value) override {
        *value = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Location(s32* value) override {
        *value = 0; // on this console
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Sponsor(UserInterface** value) override {
        *value = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_XboxUserHash(HSTRING* value) override { return get_XboxUserId(value); }
    HRESULT STDMETHODCALLTYPE get_XboxUserId(HSTRING* value) override {
        char text[24];
        snprintf(text, sizeof(text), "%llu", LOCAL_USER_XUID);
        return winrt_string(text, value);
    }
    HRESULT STDMETHODCALLTYPE GetTokenAndSignatureAsync(HSTRING, HSTRING, HSTRING,
                                                        IInspectable** operation) override {
        return no_token(operation);
    }
    HRESULT STDMETHODCALLTYPE GetTokenAndSignatureBytesAsync(HSTRING, HSTRING, HSTRING, u32, const u8*,
                                                             IInspectable** operation) override {
        return no_token(operation);
    }
    HRESULT STDMETHODCALLTYPE GetTokenAndSignatureTextAsync(HSTRING, HSTRING, HSTRING, HSTRING,
                                                            IInspectable** operation) override {
        return no_token(operation);
    }
};

static User g_user;

IInspectable* winrt_user() {
    return &g_user;
}

MIDL_INTERFACE("b4f23a93-7fc6-4a50-b153-950016389e50")
UserStaticsInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_OnlineState(s32 * value) = 0;
    WINRT_EVENT_SLOTS(OnlineStateChanged);
    virtual HRESULT STDMETHODCALLTYPE get_Users(WinRtListInterface * *value) = 0;
    WINRT_EVENT_SLOTS(UserAdded);
    WINRT_EVENT_SLOTS(UserRemoved);
    virtual HRESULT STDMETHODCALLTYPE GetUserById(u32 id, UserInterface * *user) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTokenAndSignatureForAllUsersAsync(
        HSTRING method, HSTRING url, HSTRING headers, IInspectable * *operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTokenAndSignatureBytesForAllUsersAsync(
        HSTRING method, HSTRING url, HSTRING headers, u32 size, const u8* body, IInspectable** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTokenAndSignatureTextForAllUsersAsync(
        HSTRING method, HSTRING url, HSTRING headers, HSTRING body, IInspectable * *operation) = 0;
    WINRT_EVENT_SLOTS(AudioDeviceAdded);
    WINRT_EVENT_SLOTS(AudioDeviceRemoved);
    WINRT_EVENT_SLOTS(AudioDeviceChanged);
    WINRT_EVENT_SLOTS(SignInCompleted);
    WINRT_EVENT_SLOTS(SignOutStarted);
    WINRT_EVENT_SLOTS(SignOutCompleted);
    WINRT_EVENT_SLOTS(UserDisplayInfoChanged);
    virtual HRESULT STDMETHODCALLTYPE GetNetworkCacheIdForUsers(WinRtListInterface * users, GUID * id) = 0;
};

struct UserStatics : WinRtObject<UserStaticsInterface> {
    UserStatics() : WinRtObject(L"Windows.Xbox.System.User") {}
    HRESULT STDMETHODCALLTYPE get_OnlineState(s32* value) override {
        *value = ONLINE_STATE_OFFLINE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Users(WinRtListInterface** value) override {
        *value = new WinRtList(&g_user, k_iid_user_list);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetUserById(u32 id, UserInterface** user) override {
        *user = nullptr;
        if (id != 1)
            return E_INVALIDARG;
        g_user.AddRef();
        *user = &g_user;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTokenAndSignatureForAllUsersAsync(HSTRING, HSTRING, HSTRING,
                                                                   IInspectable** operation) override {
        return no_token(operation);
    }
    HRESULT STDMETHODCALLTYPE GetTokenAndSignatureBytesForAllUsersAsync(HSTRING, HSTRING, HSTRING, u32,
                                                                        const u8*,
                                                                        IInspectable** operation) override {
        return no_token(operation);
    }
    HRESULT STDMETHODCALLTYPE GetTokenAndSignatureTextForAllUsersAsync(HSTRING, HSTRING, HSTRING, HSTRING,
                                                                       IInspectable** operation) override {
        return no_token(operation);
    }
    HRESULT STDMETHODCALLTYPE GetNetworkCacheIdForUsers(WinRtListInterface*, GUID*) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    WINRT_EVENT(OnlineStateChanged)
    WINRT_EVENT(UserAdded)
    WINRT_EVENT(UserRemoved)
    WINRT_EVENT(AudioDeviceAdded)
    WINRT_EVENT(AudioDeviceRemoved)
    WINRT_EVENT(AudioDeviceChanged)
    WINRT_EVENT(SignInCompleted)
    WINRT_EVENT(SignOutStarted)
    WINRT_EVENT(SignOutCompleted)
    WINRT_EVENT(UserDisplayInfoChanged)
};

static UserStatics g_user_statics;

static IInspectable* user_statics(REFIID iid) {
    return iid == __uuidof(UserStaticsInterface) ? &g_user_statics : nullptr;
}

// Windows.Xbox.ApplicationModel.Core.CoreApplicationContext: the user the title was started by, who stays.
MIDL_INTERFACE("d8d4c59f-b9ac-4d41-842d-a01c59b617e7")
ContextStaticsInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_CurrentUser(IInspectable * *value) = 0;
    WINRT_EVENT_SLOTS(CurrentUserChanged);
};

struct ContextStatics : WinRtObject<ContextStaticsInterface> {
    ContextStatics() : WinRtObject(L"Windows.Xbox.ApplicationModel.Core.CoreApplicationContext") {}
    HRESULT STDMETHODCALLTYPE get_CurrentUser(IInspectable** value) override {
        g_user.AddRef();
        *value = &g_user;
        return S_OK;
    }
    WINRT_EVENT(CurrentUserChanged)
};

static IInspectable* context_statics(REFIID iid) {
    static ContextStatics s_statics;
    return iid == __uuidof(ContextStaticsInterface) ? &s_statics : nullptr;
}

// Windows.Networking.XboxLive.XboxLiveDeviceAddress: this console's address, which other consoles reach it at
// with Xbox Live's help. It never changes.
struct DeviceAddressInterface : public IInspectable {
    WINRT_EVENT_SLOTS(SnapshotChanged);
};

struct DeviceAddress : WinRtObject<DeviceAddressInterface> {
    DeviceAddress() : WinRtObject(L"Windows.Networking.XboxLive.XboxLiveDeviceAddress") {}
    WINRT_EVENT(SnapshotChanged)
};

MIDL_INTERFACE("5954a819-4a79-4931-827c-7f503e963263")
DeviceAddressStaticsInterface : public IInspectable {
    UNKNOWN_SLOT(6);
    UNKNOWN_SLOT(7);
    UNKNOWN_SLOT(8);
    virtual HRESULT STDMETHODCALLTYPE GetLocal(DeviceAddressInterface * *address) = 0;
};

struct DeviceAddressStatics : WinRtObject<DeviceAddressStaticsInterface> {
    DeviceAddress m_local;
    DeviceAddressStatics() : WinRtObject(L"Windows.Networking.XboxLive.XboxLiveDeviceAddress") {}
    UNKNOWN(6)
    UNKNOWN(7)
    UNKNOWN(8)
    HRESULT STDMETHODCALLTYPE GetLocal(DeviceAddressInterface** address) override {
        m_local.AddRef();
        *address = &m_local;
        return S_OK;
    }
};

static IInspectable* device_address_statics(REFIID iid) {
    static DeviceAddressStatics s_statics;
    return iid == __uuidof(DeviceAddressStaticsInterface) ? &s_statics : nullptr;
}

const WinRtClass g_user_classes[] = {
    {L"Windows.Xbox.ApplicationModel.Core.CoreApplicationContext", context_statics, nullptr},
    {L"Windows.Networking.XboxLive.XboxLiveDeviceAddress", device_address_statics, nullptr},
    {L"Windows.Xbox.System.User", user_statics, nullptr},
};
const u32 g_user_class_count = ARRAY_COUNT(g_user_classes);
