// Windows.Xbox.Chat: voice chat. There are no microphones or headsets, so a session never has anything to
// capture or to play on, whoever takes part in it.

#include "hle/winrt/winrt.h"

#include <vector>

// A list the title changes (IVector). Titles read it on their audio threads too.
struct ListInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetAt(u32 index, IInspectable** item) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(u32* size) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetView(WinRtListInterface** view) = 0;
    virtual HRESULT STDMETHODCALLTYPE IndexOf(IInspectable* item, u32* index, boolean* found) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetAt(u32 index, IInspectable* item) = 0;
    virtual HRESULT STDMETHODCALLTYPE InsertAt(u32 index, IInspectable* item) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveAt(u32 index) = 0;
    virtual HRESULT STDMETHODCALLTYPE Append(IInspectable* item) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveAtEnd() = 0;
    virtual HRESULT STDMETHODCALLTYPE Clear() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMany(u32 start, u32 capacity, IInspectable** items, u32* count) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReplaceAll(u32 count, IInspectable** items) = 0;
};

struct List : WinRtObject<ListInterface> {
    typedef Microsoft::WRL::ComPtr<IInspectable> Item;
    SRWLOCK m_lock = SRWLOCK_INIT;
    std::vector<Item> m_items;
    List() : WinRtObject(L"Windows.Foundation.Collections.IVector") {}

    HRESULT STDMETHODCALLTYPE GetAt(u32 index, IInspectable** item) override {
        u32 count;
        GetMany(index, 1, item, &count);
        return count ? S_OK : E_BOUNDS;
    }
    HRESULT STDMETHODCALLTYPE get_Size(u32* size) override {
        AcquireSRWLockShared(&m_lock);
        *size = (u32)m_items.size();
        ReleaseSRWLockShared(&m_lock);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetView(WinRtListInterface**) override { return WINRT_NOT_IMPLEMENTED(); }
    HRESULT STDMETHODCALLTYPE IndexOf(IInspectable* item, u32* index, boolean* found) override {
        AcquireSRWLockShared(&m_lock);
        u32 i = 0;
        while (i < m_items.size() && m_items[i].Get() != item)
            i++;
        *found = i < m_items.size();
        *index = *found ? i : 0;
        ReleaseSRWLockShared(&m_lock);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetAt(u32 index, IInspectable* item) override {
        return replace(index, 1, &item, 1);
    }
    HRESULT STDMETHODCALLTYPE InsertAt(u32 index, IInspectable* item) override {
        return replace(index, 0, &item, 1);
    }
    HRESULT STDMETHODCALLTYPE RemoveAt(u32 index) override { return replace(index, 1, nullptr, 0); }
    HRESULT STDMETHODCALLTYPE Append(IInspectable* item) override { return replace(END, 0, &item, 1); }
    HRESULT STDMETHODCALLTYPE RemoveAtEnd() override { return replace(END, 1, nullptr, 0); }
    HRESULT STDMETHODCALLTYPE Clear() override { return replace(0, END, nullptr, 0); }
    HRESULT STDMETHODCALLTYPE GetMany(u32 start, u32 capacity, IInspectable** items, u32* count) override {
        AcquireSRWLockShared(&m_lock);
        for (*count = 0; *count < capacity && start + *count < m_items.size(); ++*count)
            m_items[start + *count].CopyTo(&items[*count]);
        ReleaseSRWLockShared(&m_lock);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReplaceAll(u32 count, IInspectable** items) override {
        return replace(0, END, items, count);
    }

  private:
    static constexpr u32 END = ~0u;

    // Puts `count` items in place of the `removed` ones at `index`. END: at the list's end; all of them.
    HRESULT replace(u32 index, u32 removed, IInspectable** items, u32 count) {
        std::vector<Item> old; // released once the lock is
        AcquireSRWLockExclusive(&m_lock);
        u32 size = (u32)m_items.size();
        if (removed == END)
            removed = size;
        if (index == END)
            index = size >= removed ? size - removed : size;
        bool valid = index <= size && removed <= size - index;
        if (valid) {
            auto at = m_items.begin() + index;
            old.assign(at, at + removed);
            m_items.insert(m_items.erase(at, at + removed), items, items + count);
        }
        ReleaseSRWLockExclusive(&m_lock);
        return valid ? S_OK : E_BOUNDS;
    }
};

#define PARTICIPANT_LISTENER 1
#define PARTICIPANT_TALKER   2

struct ParticipantInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_User(IInspectable** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ParticipantType(u32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE set_ParticipantType(u32 value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Volume(f32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE set_Volume(f32 value) = 0;
};

static const IID k_iid_participant = {
    0x61c41b43, 0xcbb3, 0x4f33, {0xab, 0x96, 0xd8, 0xb2, 0xdb, 0xdc, 0x49, 0xdf}};

struct Participant : WinRtObject<ParticipantInterface> {
    Microsoft::WRL::ComPtr<IInspectable> m_user;
    u32 m_type = PARTICIPANT_LISTENER | PARTICIPANT_TALKER;
    f32 m_volume = 1.0f;
    Participant(IInspectable* user)
        : WinRtObject(L"Windows.Xbox.Chat.ChatParticipant", k_iid_participant), m_user(user) {}
    HRESULT STDMETHODCALLTYPE get_User(IInspectable** value) override { return m_user.CopyTo(value); }
    HRESULT STDMETHODCALLTYPE get_ParticipantType(u32* value) override {
        *value = m_type;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE set_ParticipantType(u32 value) override {
        m_type = value;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Volume(f32* value) override {
        *value = m_volume;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE set_Volume(f32 value) override {
        m_volume = value;
        return S_OK;
    }
};

MIDL_INTERFACE("176e29d1-fad2-4cf8-bdee-997ff11f0a00")
ParticipantFactoryInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateInstance(IInspectable * user, ParticipantInterface * *value) = 0;
};

struct ParticipantFactory : WinRtObject<ParticipantFactoryInterface> {
    ParticipantFactory() : WinRtObject(L"Windows.Xbox.Chat.ChatParticipant") {}
    HRESULT STDMETHODCALLTYPE CreateInstance(IInspectable* user, ParticipantInterface** value) override {
        *value = new Participant(user);
        return S_OK;
    }
};

// A channel's participants and a session's channels: classes with a list in them.
struct ListOwnerInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_List(ListInterface** value) = 0;
};

static const IID k_iid_channel = {
    0xfb458d63, 0x37c1, 0x4aaa, {0xa1, 0x46, 0xec, 0x2b, 0xc6, 0xe3, 0x10, 0xef}};

struct Channel : WinRtObject<ListOwnerInterface> {
    Microsoft::WRL::ComPtr<ListInterface> m_participants;
    Channel() : WinRtObject(L"Windows.Xbox.Chat.ChatChannel", k_iid_channel) {
        m_participants.Attach(new List());
    }
    HRESULT STDMETHODCALLTYPE get_List(ListInterface** value) override {
        return m_participants.CopyTo(value);
    }
};

static HRESULT channel_activate(IInspectable** instance) {
    *instance = new Channel();
    return S_OK;
}

struct SessionStateInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_CaptureSources(WinRtListInterface** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_RenderTargets(WinRtListInterface** value) = 0;
};

static const IID k_iid_session_state = {
    0x762671af, 0x03d9, 0x43a6, {0xba, 0xac, 0x75, 0x65, 0xb5, 0xda, 0x2a, 0x57}};

struct SessionState : WinRtObject<SessionStateInterface> {
    SessionState() : WinRtObject(L"Windows.Xbox.Chat.ChatSessionState", k_iid_session_state) {}
    HRESULT STDMETHODCALLTYPE get_CaptureSources(WinRtListInterface** value) override {
        *value = new WinRtList(nullptr, __uuidof(IInspectable));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_RenderTargets(WinRtListInterface** value) override {
        return get_CaptureSources(value);
    }
};

struct SessionInterface : public ListOwnerInterface {
    WINRT_EVENT_SLOTS(StateChanged); // never raised: the state is always the same
    virtual HRESULT STDMETHODCALLTYPE GetStateAsync(WinRtAsyncInterface** operation) = 0;
};

static const IID k_iid_session = {
    0x9af8480a, 0x16a5, 0x4905, {0xac, 0x0a, 0x55, 0x14, 0xf3, 0x42, 0x78, 0x93}};

struct Session : WinRtObject<SessionInterface> {
    Microsoft::WRL::ComPtr<ListInterface> m_channels;
    Session() : WinRtObject(L"Windows.Xbox.Chat.ChatSession", k_iid_session) {
        m_channels.Attach(new List());
    }
    HRESULT STDMETHODCALLTYPE get_List(ListInterface** value) override { return m_channels.CopyTo(value); }
    HRESULT STDMETHODCALLTYPE GetStateAsync(WinRtAsyncInterface** operation) override {
        *operation = new WinRtAsync(new SessionState());
        return S_OK;
    }
    WINRT_EVENT(StateChanged)
};

MIDL_INTERFACE("53cb6065-c211-4b21-a3ef-cd544d22aba1")
SessionFactoryInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateInstance(s64 period, u32 features, SessionInterface * *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateInstance2(s64 period, u32 affinity, u32 features,
                                                      SessionInterface * *value) = 0;
};

struct SessionFactory : WinRtObject<SessionFactoryInterface> {
    SessionFactory() : WinRtObject(L"Windows.Xbox.Chat.ChatSession") {}
    HRESULT STDMETHODCALLTYPE CreateInstance(s64, u32, SessionInterface** value) override {
        *value = new Session();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance2(s64 period, u32, u32 features,
                                              SessionInterface** value) override {
        return CreateInstance(period, features, value);
    }
};

static SessionFactory g_session_factory;
static ParticipantFactory g_participant_factory;

static IInspectable* session_statics(REFIID iid) {
    return iid == __uuidof(SessionFactoryInterface) ? &g_session_factory : nullptr;
}

static IInspectable* participant_statics(REFIID iid) {
    return iid == __uuidof(ParticipantFactoryInterface) ? &g_participant_factory : nullptr;
}

const WinRtClass g_chat_classes[] = {
    {L"Windows.Xbox.Chat.ChatSession", session_statics, nullptr},
    {L"Windows.Xbox.Chat.ChatChannel", nullptr, channel_activate},
    {L"Windows.Xbox.Chat.ChatParticipant", participant_statics, nullptr},
};
const u32 g_chat_class_count = ARRAY_COUNT(g_chat_classes);
