// Windows.Xbox.Input: the gamepad, and the Menu and View buttons that Windows.Xbox.Media reports.

#include "hle/winrt/winrt.h"

#include "hle/input/gameinput.h"
#include "hle/input/hid_pad.h"

// GamepadButtons as this system numbers them.
#define PAD_MENU 0x0004u
#define PAD_VIEW 0x0008u

static const struct {
    u32 host;
    u32 console;
} k_buttons[] = {
    {GI_BTN_MENU, PAD_MENU},     {GI_BTN_VIEW, PAD_VIEW},    {GI_BTN_A, 0x0010},
    {GI_BTN_B, 0x0020},          {GI_BTN_X, 0x0040},         {GI_BTN_Y, 0x0080},
    {GI_BTN_DPAD_UP, 0x0100},    {GI_BTN_DPAD_DOWN, 0x0200}, {GI_BTN_DPAD_LEFT, 0x0400},
    {GI_BTN_DPAD_RIGHT, 0x0800}, {GI_BTN_LB, 0x1000},        {GI_BTN_RB, 0x2000},
    {GI_BTN_LS, 0x4000},         {GI_BTN_RS, 0x8000},
};

// Windows.Xbox.Media.GameTransportControls: the system takes the media buttons and hands them out as
// events. Menu and View count as media buttons here.
#define TRANSPORT_BUTTON_MENU      2
#define TRANSPORT_BUTTON_VIEW      3
#define TRANSPORT_SOUND_LEVEL_FULL 2

#define PROPERTY_SLOTS(type, name)                                                                           \
    virtual HRESULT STDMETHODCALLTYPE get_##name(type* value) = 0;                                           \
    virtual HRESULT STDMETHODCALLTYPE put_##name(type value) = 0
#define PROPERTY(type, name)                                                                                 \
    type name = {};                                                                                          \
    HRESULT STDMETHODCALLTYPE get_##name(type* value) override {                                             \
        *value = name;                                                                                       \
        return S_OK;                                                                                         \
    }                                                                                                        \
    HRESULT STDMETHODCALLTYPE put_##name(type value) override {                                              \
        name = value;                                                                                        \
        return S_OK;                                                                                         \
    }

MIDL_INTERFACE("f5ba60d7-9303-44cd-ac0c-4e532702cd00")
TransportInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Title(HSTRING * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Title(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Subtitle(HSTRING * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Subtitle(HSTRING value) = 0;
    PROPERTY_SLOTS(s32, PlaybackStatus);
    virtual HRESULT STDMETHODCALLTYPE get_SoundLevel(s32 * value) = 0;
    PROPERTY_SLOTS(boolean, IsEnabled);
    PROPERTY_SLOTS(boolean, IsPlayEnabled);
    PROPERTY_SLOTS(boolean, IsPauseEnabled);
    PROPERTY_SLOTS(boolean, IsMenuEnabled);
    PROPERTY_SLOTS(boolean, IsViewEnabled);
    PROPERTY_SLOTS(boolean, IsBackEnabled);
    WINRT_EVENT_SLOTS(ButtonPressed);
    WINRT_EVENT_SLOTS(PropertyChanged);
};

struct Transport : WinRtObject<TransportInterface> {
    Transport() : WinRtObject(L"Windows.Xbox.Media.GameTransportControls", __uuidof(TransportInterface)) {}
    HRESULT STDMETHODCALLTYPE get_Title(HSTRING* value) override {
        *value = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_Title(HSTRING) override { return S_OK; } // shown by the shell
    HRESULT STDMETHODCALLTYPE get_Subtitle(HSTRING* value) override { return get_Title(value); }
    HRESULT STDMETHODCALLTYPE put_Subtitle(HSTRING) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_SoundLevel(s32* value) override {
        *value = TRANSPORT_SOUND_LEVEL_FULL;
        return S_OK;
    }
    PROPERTY(s32, PlaybackStatus)
    PROPERTY(boolean, IsEnabled)
    PROPERTY(boolean, IsPlayEnabled)
    PROPERTY(boolean, IsPauseEnabled)
    PROPERTY(boolean, IsMenuEnabled)
    PROPERTY(boolean, IsViewEnabled)
    PROPERTY(boolean, IsBackEnabled)
    WINRT_EVENT(ButtonPressed)
    WINRT_EVENT(PropertyChanged)

    void press(s32 button) {
        auto* args =
            new WinRtValue<s32>(L"Windows.Xbox.Media.GameTransportControlsButtonPressedEventArgs", button);
        ButtonPressed.InvokeAll(this, args);
        args->Release();
    }
};

static Transport g_transport; // every instance speaks for the same shell controls

static HRESULT transport_activate(IInspectable** instance) {
    g_transport.AddRef();
    *instance = &g_transport;
    return S_OK;
}

struct RawGamepadReading {
    u64 timestamp;
    u32 buttons;
    f32 left_trigger;
    f32 right_trigger;
    f32 left_thumbstick_x;
    f32 left_thumbstick_y;
    f32 right_thumbstick_x;
    f32 right_thumbstick_y;
};

struct ReadingInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Timestamp(u64* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Buttons(u32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsDPadUpPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsDPadDownPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsDPadLeftPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsDPadRightPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsMenuPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsViewPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsLeftThumbstickPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsRightThumbstickPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsLeftShoulderPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsRightShoulderPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsAPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsBPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsXPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsYPressed(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_LeftTrigger(f32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_RightTrigger(f32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_LeftThumbstickX(f32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_LeftThumbstickY(f32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_RightThumbstickX(f32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_RightThumbstickY(f32* value) = 0;
};

#define READING(type, name, expression)                                                                      \
    HRESULT STDMETHODCALLTYPE get_##name(type* value) override {                                             \
        *value = expression;                                                                                 \
        return S_OK;                                                                                         \
    }

struct Reading : WinRtObject<ReadingInterface> {
    RawGamepadReading m_raw;
    Reading() : WinRtObject(L"Windows.Xbox.Input.GamepadReading") {}
    READING(u64, Timestamp, m_raw.timestamp)
    READING(u32, Buttons, m_raw.buttons)
    READING(boolean, IsDPadUpPressed, (m_raw.buttons & 0x0100) != 0)
    READING(boolean, IsDPadDownPressed, (m_raw.buttons & 0x0200) != 0)
    READING(boolean, IsDPadLeftPressed, (m_raw.buttons & 0x0400) != 0)
    READING(boolean, IsDPadRightPressed, (m_raw.buttons & 0x0800) != 0)
    READING(boolean, IsMenuPressed, (m_raw.buttons & PAD_MENU) != 0)
    READING(boolean, IsViewPressed, (m_raw.buttons & PAD_VIEW) != 0)
    READING(boolean, IsLeftThumbstickPressed, (m_raw.buttons & 0x4000) != 0)
    READING(boolean, IsRightThumbstickPressed, (m_raw.buttons & 0x8000) != 0)
    READING(boolean, IsLeftShoulderPressed, (m_raw.buttons & 0x1000) != 0)
    READING(boolean, IsRightShoulderPressed, (m_raw.buttons & 0x2000) != 0)
    READING(boolean, IsAPressed, (m_raw.buttons & 0x0010) != 0)
    READING(boolean, IsBPressed, (m_raw.buttons & 0x0020) != 0)
    READING(boolean, IsXPressed, (m_raw.buttons & 0x0040) != 0)
    READING(boolean, IsYPressed, (m_raw.buttons & 0x0080) != 0)
    READING(f32, LeftTrigger, m_raw.left_trigger)
    READING(f32, RightTrigger, m_raw.right_trigger)
    READING(f32, LeftThumbstickX, m_raw.left_thumbstick_x)
    READING(f32, LeftThumbstickY, m_raw.left_thumbstick_y)
    READING(f32, RightThumbstickX, m_raw.right_thumbstick_x)
    READING(f32, RightThumbstickY, m_raw.right_thumbstick_y)
};

struct GamepadVibration {
    f32 left_motor;
    f32 right_motor;
    f32 left_trigger;
    f32 right_trigger;
};

MIDL_INTERFACE("082e402c-07df-45e1-a5ab-a3127af197b5")
GamepadInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE SetVibration(GamepadVibration vibration) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentReading(IInspectable * *reading) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetRawCurrentReading(RawGamepadReading * reading) = 0;
};

MIDL_INTERFACE("9776ff56-9bfd-4581-ad45-b645bba526d6")
ControllerInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Id(u64 * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Type(HSTRING * value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_User(IInspectable * *value) = 0;
};

// One controller, as a gamepad and as a controller.
struct Gamepad : WinRtObject<GamepadInterface> {
    volatile LONG m_buttons = 0;
    Gamepad() : WinRtObject(L"Windows.Xbox.Input.Gamepad", __uuidof(GamepadInterface)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override;
    HRESULT STDMETHODCALLTYPE SetVibration(GamepadVibration vibration) override {
        hid_pad_set_rumble(vibration.left_motor, vibration.right_motor);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentReading(IInspectable** reading) override {
        Reading* r = new Reading();
        *reading = r;
        return GetRawCurrentReading(&r->m_raw);
    }
    HRESULT STDMETHODCALLTYPE GetRawCurrentReading(RawGamepadReading* reading) override {
        GiGamepadState s = gameinput_gamepad_state();
        *reading = {GetTickCount64() * 10000, // in 100 ns
                    0,
                    s.left_trigger,
                    s.right_trigger,
                    s.left_thumbstick_x,
                    s.left_thumbstick_y,
                    s.right_thumbstick_x,
                    s.right_thumbstick_y};
        for (const auto& b : k_buttons)
            if (s.buttons & b.host)
                reading->buttons |= b.console;
        u32 pressed = reading->buttons & ~(u32)InterlockedExchange(&m_buttons, (LONG)reading->buttons);
        if ((pressed & PAD_MENU) && g_transport.IsMenuEnabled)
            g_transport.press(TRANSPORT_BUTTON_MENU);
        if ((pressed & PAD_VIEW) && g_transport.IsViewEnabled)
            g_transport.press(TRANSPORT_BUTTON_VIEW);
        return S_OK;
    }
};

struct Controller : WinRtObject<ControllerInterface> {
    Controller() : WinRtObject(L"Windows.Xbox.Input.Gamepad", __uuidof(ControllerInterface)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override;
    HRESULT STDMETHODCALLTYPE get_Id(u64* value) override {
        *value = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Type(HSTRING* value) override { return GetRuntimeClassName(value); }
    HRESULT STDMETHODCALLTYPE get_User(IInspectable** value) override {
        *value = winrt_user();
        (*value)->AddRef();
        return S_OK;
    }
};

static Gamepad g_gamepad;
static Controller g_controller;

HRESULT STDMETHODCALLTYPE Gamepad::QueryInterface(REFIID iid, void** out) {
    return iid == __uuidof(ControllerInterface) ? g_controller.QueryInterface(iid, out)
                                                : WinRtObject::QueryInterface(iid, out);
}

HRESULT STDMETHODCALLTYPE Controller::QueryInterface(REFIID iid, void** out) {
    return iid == __uuidof(ControllerInterface) ? WinRtObject::QueryInterface(iid, out)
                                                : g_gamepad.QueryInterface(iid, out);
}

IInspectable* winrt_controller() {
    return &g_controller;
}

MIDL_INTERFACE("8c4c1bcd-fdab-4bf8-bde9-abb2b1d6fdd3")
GamepadStaticsInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Gamepads(WinRtListInterface * *value) = 0;
    WINRT_EVENT_SLOTS(GamepadAdded);
    WINRT_EVENT_SLOTS(GamepadRemoved);
};

// The virtual gamepad is always there, so nothing is ever added or removed.
struct GamepadStatics : WinRtObject<GamepadStaticsInterface> {
    GamepadStatics() : WinRtObject(L"Windows.Xbox.Input.Gamepad") {}
    HRESULT STDMETHODCALLTYPE get_Gamepads(WinRtListInterface** value) override {
        *value = new WinRtList(&g_gamepad, __uuidof(IInspectable));
        return S_OK;
    }
    WINRT_EVENT(GamepadAdded)
    WINRT_EVENT(GamepadRemoved)
};

MIDL_INTERFACE("7400624f-144b-47fc-9f3b-1dcafb482873")
ControllerStaticsInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Controllers(WinRtListInterface * *value) = 0;
    WINRT_EVENT_SLOTS(ControllerAdded);
    WINRT_EVENT_SLOTS(ControllerRemoved);
    WINRT_EVENT_SLOTS(ControllerPairingChanged);
    WINRT_EVENT_SLOTS(ControllerOrderChanged);
    virtual HRESULT STDMETHODCALLTYPE GetControllerById(u64 id, ControllerInterface * *controller) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetControllerMetadata(u64 id, s32 version, u32 * size, u8 * *data) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetControllersOrderedLeftToRight(s32 filter,
                                                                       WinRtListInterface * *value) = 0;
};

struct ControllerStatics : WinRtObject<ControllerStaticsInterface> {
    ControllerStatics() : WinRtObject(L"Windows.Xbox.Input.Controller") {}
    HRESULT STDMETHODCALLTYPE get_Controllers(WinRtListInterface** value) override {
        *value = new WinRtList(&g_controller, __uuidof(IInspectable));
        return S_OK;
    }
    WINRT_EVENT(ControllerAdded)
    WINRT_EVENT(ControllerRemoved)
    WINRT_EVENT(ControllerPairingChanged)
    WINRT_EVENT(ControllerOrderChanged)
    HRESULT STDMETHODCALLTYPE GetControllerById(u64 id, ControllerInterface** controller) override {
        *controller = nullptr;
        if (id != 1)
            return E_INVALIDARG;
        g_controller.AddRef();
        *controller = &g_controller;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetControllerMetadata(u64, s32, u32*, u8**) override {
        return WINRT_NOT_IMPLEMENTED();
    }
    HRESULT STDMETHODCALLTYPE GetControllersOrderedLeftToRight(s32, WinRtListInterface** value) override {
        return get_Controllers(value);
    }
};

static GamepadStatics g_gamepad_statics;
static ControllerStatics g_controller_statics;

static IInspectable* gamepad_statics(REFIID iid) {
    return iid == __uuidof(GamepadStaticsInterface) ? &g_gamepad_statics : nullptr;
}

static IInspectable* controller_statics(REFIID iid) {
    return iid == __uuidof(ControllerStaticsInterface) ? &g_controller_statics : nullptr;
}

const WinRtClass g_input_classes[] = {
    {L"Windows.Xbox.Input.Gamepad", gamepad_statics, nullptr},
    {L"Windows.Xbox.Input.Controller", controller_statics, nullptr},
    {L"Windows.Xbox.Media.GameTransportControls", nullptr, transport_activate},
};
const u32 g_input_class_count = ARRAY_COUNT(g_input_classes);
