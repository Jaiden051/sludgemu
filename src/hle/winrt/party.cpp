// Windows.Xbox.Multiplayer.Party: the players who go from game to game together. Parties live on Xbox Live,
// which can't be reached, so nothing ever happens to one and every operation on one fails.

#include "hle/winrt/winrt.h"

static HRESULT offline(IInspectable** operation) {
    *operation = new WinRtAsync(nullptr, HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE));
    return S_OK;
}

// The class's static methods, called by their slots: only their shapes are known. An operation takes one or
// two arguments.
#define OPERATION_1_SLOT(slot)                                                                               \
    virtual HRESULT STDMETHODCALLTYPE Operation##slot(void* a, IInspectable** operation) = 0
#define OPERATION_2_SLOT(slot)                                                                               \
    virtual HRESULT STDMETHODCALLTYPE Operation##slot(void* a, void* b, IInspectable** operation) = 0
#define UNKNOWN_SLOT(slot) virtual HRESULT STDMETHODCALLTYPE Unknown##slot() = 0
#define OPERATION_1(slot)                                                                                    \
    HRESULT STDMETHODCALLTYPE Operation##slot(void*, IInspectable** operation) override {                    \
        return offline(operation);                                                                           \
    }
#define OPERATION_2(slot)                                                                                    \
    HRESULT STDMETHODCALLTYPE Operation##slot(void*, void*, IInspectable** operation) override {             \
        return offline(operation);                                                                           \
    }
#define UNKNOWN(slot)                                                                                        \
    HRESULT STDMETHODCALLTYPE Unknown##slot() override {                                                     \
        return WINRT_NOT_IMPLEMENTED();                                                                      \
    }

MIDL_INTERFACE("e6110c4c-3660-4230-9880-208b149a3ca4")
PartyStaticsInterface : public IInspectable {
    OPERATION_2_SLOT(6);
    OPERATION_2_SLOT(7);
    UNKNOWN_SLOT(8);
    UNKNOWN_SLOT(9);
    OPERATION_2_SLOT(10);
    OPERATION_2_SLOT(11);
    OPERATION_2_SLOT(12);
    OPERATION_1_SLOT(13);
    UNKNOWN_SLOT(14);
    UNKNOWN_SLOT(15);
    WINRT_EVENT_SLOTS(GameSessionReady);
    WINRT_EVENT_SLOTS(PartyStateChanged);
    WINRT_EVENT_SLOTS(PartyRosterChanged);
    WINRT_EVENT_SLOTS(MatchStatusChanged);
    WINRT_EVENT_SLOTS(GamePlayersChanged);
};

struct PartyStatics : WinRtObject<PartyStaticsInterface> {
    PartyStatics() : WinRtObject(L"Windows.Xbox.Multiplayer.Party") {}
    OPERATION_2(6)
    OPERATION_2(7)
    UNKNOWN(8)
    UNKNOWN(9)
    OPERATION_2(10)
    OPERATION_2(11)
    OPERATION_2(12)
    OPERATION_1(13)
    UNKNOWN(14)
    UNKNOWN(15)
    WINRT_EVENT(GameSessionReady)
    WINRT_EVENT(PartyStateChanged)
    WINRT_EVENT(PartyRosterChanged)
    WINRT_EVENT(MatchStatusChanged)
    WINRT_EVENT(GamePlayersChanged)
};

// Statics that later system versions added.
MIDL_INTERFACE("4b907f32-9165-4193-9cce-1d5ccddd060e")
PartyStatics2Interface : public IInspectable {
    UNKNOWN_SLOT(6);
    UNKNOWN_SLOT(7);
    OPERATION_2_SLOT(8);
    UNKNOWN_SLOT(9);
    OPERATION_2_SLOT(10);
};

struct PartyStatics2 : WinRtObject<PartyStatics2Interface> {
    PartyStatics2() : WinRtObject(L"Windows.Xbox.Multiplayer.Party") {}
    UNKNOWN(6)
    UNKNOWN(7)
    OPERATION_2(8)
    UNKNOWN(9)
    OPERATION_2(10)
};

MIDL_INTERFACE("15946429-17a1-4fdf-9d67-766ed0f4b868")
PartyStatics3Interface : public IInspectable {
    OPERATION_1_SLOT(6);
    UNKNOWN_SLOT(7);
    OPERATION_2_SLOT(8);
};

struct PartyStatics3 : WinRtObject<PartyStatics3Interface> {
    PartyStatics3() : WinRtObject(L"Windows.Xbox.Multiplayer.Party") {}
    OPERATION_1(6)
    UNKNOWN(7)
    OPERATION_2(8)
};

MIDL_INTERFACE("87521843-2298-43c4-81f1-c7c50ab794e1")
PartyStatics4Interface : public IInspectable {
    OPERATION_1_SLOT(6);
};

struct PartyStatics4 : WinRtObject<PartyStatics4Interface> {
    PartyStatics4() : WinRtObject(L"Windows.Xbox.Multiplayer.Party") {}
    OPERATION_1(6)
};

static PartyStatics g_party_statics;
static PartyStatics2 g_party_statics2;
static PartyStatics3 g_party_statics3;
static PartyStatics4 g_party_statics4;

static IInspectable* party_statics(REFIID iid) {
    if (iid == __uuidof(PartyStaticsInterface))
        return &g_party_statics;
    if (iid == __uuidof(PartyStatics2Interface))
        return &g_party_statics2;
    if (iid == __uuidof(PartyStatics3Interface))
        return &g_party_statics3;
    return iid == __uuidof(PartyStatics4Interface) ? &g_party_statics4 : nullptr;
}

const WinRtClass g_party_classes[] = {
    {L"Windows.Xbox.Multiplayer.Party", party_statics, nullptr},
};
const u32 g_party_class_count = ARRAY_COUNT(g_party_classes);
