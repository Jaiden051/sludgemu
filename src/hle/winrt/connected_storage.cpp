// Windows.Xbox.Storage: the user's saves, containers of named blobs. They are kept like XGameSave's
// (hle/xgameruntime/game_save_store.h). Every operation is done by the time it is returned.

#include "hle/winrt/winrt.h"

#include <robuffer.h>
#include <windows.storage.streams.h>

#include <string>
#include <vector>

#include "core/title.h"
#include "hle/xgameruntime/game_save_store.h"
#include "hle/xgameruntime/user.h"

using ABI::Windows::Storage::Streams::IBuffer;
using ABI::Windows::Storage::Streams::IBufferFactory;
using Microsoft::WRL::ComPtr;

static SRWLOCK g_store_lock = SRWLOCK_INIT;

struct StoreLock {
    StoreLock() { AcquireSRWLockExclusive(&g_store_lock); }
    ~StoreLock() { ReleaseSRWLockExclusive(&g_store_lock); }
};

static std::string utf8(HSTRING text) {
    UINT32 length;
    const wchar_t* wide = WindowsGetStringRawBuffer(text, &length);
    std::string out(WideCharToMultiByte(CP_UTF8, 0, wide, (int)length, nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, wide, (int)length, out.data(), (int)out.size(), nullptr, nullptr);
    return out;
}

static HRESULT string_from_utf8(const std::string& text, HSTRING* out) {
    std::wstring wide(MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), wide.data(), (int)wide.size());
    return WindowsCreateString(wide.data(), (UINT32)wide.size(), out);
}

// --- collections ---------------------------------------------------------------------------------------

template <typename T> struct IteratorInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Current(T* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_HasCurrent(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveNext(boolean* has_current) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMany(u32 capacity, T* items, u32* count) = 0;
};
template <typename T> struct IterableInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE First(IteratorInterface<T>** iterator) = 0;
};
struct PairInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Key(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Value(IBuffer** value) = 0;
};
struct BlobMapInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Lookup(HSTRING key, IBuffer** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(u32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE HasKey(HSTRING key, boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE Split(BlobMapInterface** first, BlobMapInterface** second) = 0;
};

static const IID k_iid_pair = {0x9114f794, 0x2ceb, 0x5b03, {0x9b, 0x22, 0x36, 0x88, 0x4e, 0x1f, 0x58, 0xb3}};
static const IID k_iid_pairs = {0x3c9ffa92, 0x5123, 0x5ac4, {0xb1, 0x11, 0x03, 0xc2, 0x15, 0xf0, 0xc5, 0x1c}};
static const IID k_iid_pair_iterator = {
    0x790acb62, 0xc4b3, 0x57ea, {0xa1, 0x52, 0x9e, 0x21, 0x93, 0x71, 0xc6, 0xdc}};
static const IID k_iid_blob_map = {
    0x2cfeec4f, 0xe261, 0x5f4c, {0xae, 0xe1, 0xc7, 0x85, 0x18, 0xe9, 0xd5, 0xb9}};

struct Blob {
    std::string name;
    ComPtr<IBuffer> buffer;
};

struct Pair : WinRtObject<PairInterface> {
    Blob m_blob;
    Pair(const Blob& blob)
        : WinRtObject(L"Windows.Foundation.Collections.IKeyValuePair", k_iid_pair), m_blob(blob) {}
    HRESULT STDMETHODCALLTYPE get_Key(HSTRING* value) override {
        return string_from_utf8(m_blob.name, value);
    }
    HRESULT STDMETHODCALLTYPE get_Value(IBuffer** value) override { return m_blob.buffer.CopyTo(value); }
};

struct PairIterator : WinRtObject<IteratorInterface<PairInterface*>> {
    std::vector<Blob> m_blobs;
    usize m_at = 0;
    PairIterator(const std::vector<Blob>& blobs)
        : WinRtObject(L"Windows.Foundation.Collections.IIterator", k_iid_pair_iterator), m_blobs(blobs) {}
    HRESULT STDMETHODCALLTYPE get_Current(PairInterface** value) override {
        *value = m_at < m_blobs.size() ? new Pair(m_blobs[m_at]) : nullptr;
        return *value ? S_OK : E_BOUNDS;
    }
    HRESULT STDMETHODCALLTYPE get_HasCurrent(boolean* value) override {
        *value = m_at < m_blobs.size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE MoveNext(boolean* has_current) override {
        if (m_at < m_blobs.size())
            m_at++;
        return get_HasCurrent(has_current);
    }
    HRESULT STDMETHODCALLTYPE GetMany(u32 capacity, PairInterface** items, u32* count) override {
        for (*count = 0; *count < capacity && m_at < m_blobs.size(); ++*count)
            items[*count] = new Pair(m_blobs[m_at++]);
        return S_OK;
    }
};

// Blobs that were read, as a map and as the pairs in it.
struct BlobMap : WinRtObject<BlobMapInterface> {
    struct Pairs : IterableInterface<PairInterface*> {
        BlobMap* m_map;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
            return m_map->QueryInterface(iid, out);
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return m_map->AddRef(); }
        ULONG STDMETHODCALLTYPE Release() override { return m_map->Release(); }
        HRESULT STDMETHODCALLTYPE GetIids(ULONG* count, IID** iids) override {
            return m_map->GetIids(count, iids);
        }
        HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* name) override {
            return m_map->GetRuntimeClassName(name);
        }
        HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* level) override {
            return m_map->GetTrustLevel(level);
        }
        HRESULT STDMETHODCALLTYPE First(IteratorInterface<PairInterface*>** iterator) override {
            *iterator = new PairIterator(m_map->m_blobs);
            return S_OK;
        }
    };
    Pairs m_pairs;
    std::vector<Blob> m_blobs;

    BlobMap() : WinRtObject(L"Windows.Foundation.Collections.IMapView", k_iid_blob_map) {
        m_pairs.m_map = this;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != k_iid_pairs)
            return WinRtObject::QueryInterface(iid, out);
        AddRef();
        *out = &m_pairs;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Lookup(HSTRING key, IBuffer** value) override {
        std::string name = utf8(key);
        for (const Blob& b : m_blobs)
            if (b.name == name)
                return b.buffer.CopyTo(value);
        *value = nullptr;
        return E_BOUNDS;
    }
    HRESULT STDMETHODCALLTYPE get_Size(u32* value) override {
        *value = (u32)m_blobs.size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE HasKey(HSTRING key, boolean* value) override {
        ComPtr<IBuffer> buffer;
        *value = SUCCEEDED(Lookup(key, &buffer));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Split(BlobMapInterface** first, BlobMapInterface** second) override {
        *first = *second = nullptr; // allowed for maps not worth splitting
        return S_OK;
    }
};

// What a title's own list of strings holds.
static HRESULT read_names(IterableInterface<HSTRING>* list, std::vector<std::string>* out) {
    ComPtr<IteratorInterface<HSTRING>> it;
    boolean more = false;
    HRESULT hr = list->First(&it);
    if (SUCCEEDED(hr))
        hr = it->get_HasCurrent(&more);
    while (SUCCEEDED(hr) && more) {
        HSTRING name = nullptr;
        hr = it->get_Current(&name);
        if (FAILED(hr))
            break;
        out->push_back(utf8(name));
        WindowsDeleteString(name);
        hr = it->MoveNext(&more);
    }
    return hr;
}

// What a title's own map of blobs holds.
static HRESULT read_map(IInspectable* map, std::vector<Blob>* out) {
    ComPtr<IterableInterface<PairInterface*>> pairs;
    ComPtr<IteratorInterface<PairInterface*>> it;
    boolean more = false;
    HRESULT hr = map->QueryInterface(k_iid_pairs, (void**)pairs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = pairs->First(&it);
    if (SUCCEEDED(hr))
        hr = it->get_HasCurrent(&more);
    while (SUCCEEDED(hr) && more) {
        ComPtr<PairInterface> pair;
        HSTRING name = nullptr;
        Blob blob;
        hr = it->get_Current(&pair);
        if (SUCCEEDED(hr))
            hr = pair->get_Key(&name);
        if (SUCCEEDED(hr))
            hr = pair->get_Value(&blob.buffer);
        blob.name = utf8(name);
        WindowsDeleteString(name);
        if (SUCCEEDED(hr) && !blob.buffer)
            hr = E_POINTER;
        if (FAILED(hr))
            break;
        out->push_back(blob);
        hr = it->MoveNext(&more);
    }
    return hr;
}

static HRESULT buffer_bytes(IBuffer* buffer, u8** bytes) {
    ComPtr<Windows::Storage::Streams::IBufferByteAccess> access;
    HRESULT hr = buffer->QueryInterface(IID_PPV_ARGS(&access));
    return SUCCEEDED(hr) ? access->Buffer(bytes) : hr;
}

static HRESULT new_buffer(u32 size, IBuffer** out) {
    static const wchar_t k_name[] = L"Windows.Storage.Streams.Buffer";
    HSTRING_HEADER header;
    HSTRING name;
    ComPtr<IBufferFactory> factory;
    HRESULT hr = WindowsCreateStringReference(k_name, ARRAY_COUNT(k_name) - 1, &header, &name);
    if (SUCCEEDED(hr))
        hr = RoGetActivationFactory(name, IID_PPV_ARGS(&factory));
    return SUCCEEDED(hr) ? factory->Create(size, out) : hr;
}

// --- operations ----------------------------------------------------------------------------------------

// An action (IAsyncAction), which has no result.
struct Action : WinRtAsync {
    Action(HRESULT error) : WinRtAsync(nullptr, error) {}
    HRESULT STDMETHODCALLTYPE GetResults(IInspectable**) override { return m_error; }
};

struct SizeOperation : WinRtAsync {
    s64 m_size;
    SizeOperation(s64 size) : WinRtAsync(nullptr), m_size(size) {}
    HRESULT STDMETHODCALLTYPE GetResults(IInspectable** result) override {
        *(s64*)result = m_size;
        return S_OK;
    }
};

// --- containers ----------------------------------------------------------------------------------------

// A space's folder, which its containers share.
struct Folder {
    wchar_t root[SAVE_PATH_MAX]; // with a trailing backslash
};

struct ContainerInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Name(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_OwningSpace(IInspectable** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE SubmitUpdatesAsync(IInspectable* blobs,
                                                         IterableInterface<HSTRING>* deleted,
                                                         WinRtAsyncInterface** action) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReadAsync(IInspectable* blobs, WinRtAsyncInterface** action) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAsync(IterableInterface<HSTRING>* names,
                                               WinRtAsyncInterface** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE SubmitPropertySetUpdatesAsync(IInspectable* blobs,
                                                                    IterableInterface<HSTRING>* deleted,
                                                                    WinRtAsyncInterface** action) = 0;
};

struct Container : WinRtObject<ContainerInterface> {
    ComPtr<IInspectable> m_space;
    std::string m_container;
    wchar_t m_dir[SAVE_PATH_MAX];
    Container(IInspectable* space, const Folder& folder, const std::string& name)
        : WinRtObject(L"Windows.Xbox.Storage.ConnectedStorageContainer"), m_space(space), m_container(name) {
        save_container_dir(folder.root, name.c_str(), m_dir, SAVE_PATH_MAX);
    }
    HRESULT STDMETHODCALLTYPE get_Name(HSTRING* value) override {
        return string_from_utf8(m_container, value);
    }
    HRESULT STDMETHODCALLTYPE get_OwningSpace(IInspectable** value) override { return m_space.CopyTo(value); }
    HRESULT STDMETHODCALLTYPE SubmitUpdatesAsync(IInspectable* blobs, IterableInterface<HSTRING>* deleted,
                                                 WinRtAsyncInterface** action) override {
        *action = new Action(submit(blobs, deleted));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReadAsync(IInspectable* blobs, WinRtAsyncInterface** action) override {
        std::vector<Blob> wanted;
        HRESULT hr = blobs ? read_map(blobs, &wanted) : E_POINTER;
        *action = new Action(SUCCEEDED(hr) ? read(&wanted) : hr);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAsync(IterableInterface<HSTRING>* names,
                                       WinRtAsyncInterface** operation) override {
        std::vector<std::string> wanted;
        BlobMap* map = new BlobMap();
        HRESULT hr = names ? read_names(names, &wanted) : E_POINTER;
        for (const std::string& name : wanted)
            map->m_blobs.push_back({name, nullptr});
        if (SUCCEEDED(hr))
            hr = read(&map->m_blobs);
        *operation = new WinRtAsync(map, hr);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SubmitPropertySetUpdatesAsync(IInspectable*, IterableInterface<HSTRING>*,
                                                            WinRtAsyncInterface**) override {
        return WINRT_NOT_IMPLEMENTED();
    }

  private:
    HRESULT submit(IInspectable* blobs, IterableInterface<HSTRING>* deleted) {
        std::vector<Blob> written;
        std::vector<std::string> names;
        HRESULT hr = blobs ? read_map(blobs, &written) : S_OK;
        if (SUCCEEDED(hr) && deleted)
            hr = read_names(deleted, &names);
        std::vector<SaveChange> changes;
        for (usize i = 0; i < names.size(); i++)
            changes.push_back({names[i].data(), nullptr, 0, true});
        u64 total = 0;
        for (usize i = 0; i < written.size() && SUCCEEDED(hr); i++) {
            SaveChange change = {written[i].name.data()};
            u32 size = 0;
            hr = written[i].buffer->get_Length(&size);
            if (SUCCEEDED(hr))
                hr = buffer_bytes(written[i].buffer.Get(), &change.data);
            change.size = size;
            total += size;
            changes.push_back(change);
        }
        if (FAILED(hr))
            return hr;
        if (total > SAVE_UPDATE_MAX)
            return E_SAVE_UPDATE_TOO_BIG;
        StoreLock lock;
        return save_submit(m_dir, m_container.c_str(), nullptr, changes.data(), (u32)changes.size());
    }

    // Reads `blobs` into their buffers, or into new ones for those without.
    HRESULT read(std::vector<Blob>* blobs) {
        StoreLock lock;
        SaveContainer saved;
        HRESULT hr = save_container_read(m_dir, m_container.c_str(), &saved);
        if (hr != S_OK)
            return FAILED(hr) ? hr : E_SAVE_BLOB_NOT_FOUND;
        for (usize i = 0; i < blobs->size() && SUCCEEDED(hr); i++) {
            Blob& b = (*blobs)[i];
            u32 index = 0;
            while (index < saved.blobs.count && b.name != saved.blobs[index].name)
                index++;
            hr = index < saved.blobs.count ? read_blob(saved, index, &b) : E_SAVE_BLOB_NOT_FOUND;
        }
        save_container_free(&saved);
        return hr;
    }

    static HRESULT read_blob(const SaveContainer& saved, u32 index, Blob* b) {
        u32 size = (u32)saved.blobs[index].size; // updates are far smaller than 4 GiB
        u32 capacity = 0;
        u8* bytes;
        HRESULT hr = b->buffer ? S_OK : new_buffer(size, &b->buffer);
        if (SUCCEEDED(hr))
            hr = b->buffer->get_Capacity(&capacity);
        if (SUCCEEDED(hr) && capacity < size)
            hr = E_SAVE_BUFFER_TOO_SMALL;
        if (SUCCEEDED(hr))
            hr = buffer_bytes(b->buffer.Get(), &bytes);
        if (SUCCEEDED(hr) && size)
            hr = save_read_blob(&saved, index, bytes);
        return SUCCEEDED(hr) ? b->buffer->put_Length(size) : hr;
    }
};

// --- the containers there are ----------------------------------------------------------------------------

struct ContainerInfo {
    HSTRING name;
    u32 size;
};

struct ContainerInfoListInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetAt(u32 index, ContainerInfo* item) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(u32* size) = 0;
    virtual HRESULT STDMETHODCALLTYPE IndexOf(ContainerInfo item, u32* index, boolean* found) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMany(u32 start, u32 capacity, ContainerInfo* items, u32* count) = 0;
};

struct ContainerInfoList : WinRtObject<ContainerInfoListInterface> {
    struct Item {
        std::string name;
        u32 size;
    };
    std::vector<Item> m_items;
    ContainerInfoList() : WinRtObject(L"Windows.Foundation.Collections.IVectorView") {}
    HRESULT STDMETHODCALLTYPE GetAt(u32 index, ContainerInfo* item) override {
        if (index >= m_items.size())
            return E_BOUNDS;
        item->size = m_items[index].size;
        return string_from_utf8(m_items[index].name, &item->name);
    }
    HRESULT STDMETHODCALLTYPE get_Size(u32* size) override {
        *size = (u32)m_items.size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IndexOf(ContainerInfo item, u32* index, boolean* found) override {
        std::string name = utf8(item.name);
        for (*index = 0; *index < m_items.size() && m_items[*index].name != name;)
            ++*index;
        *found = *index < m_items.size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMany(u32 start, u32 capacity, ContainerInfo* items, u32* count) override {
        for (*count = 0; *count < capacity && SUCCEEDED(GetAt(start + *count, &items[*count]));)
            ++*count;
        return S_OK;
    }
};

struct QueryInterfaceSlots : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetItemsAsync(u32 start, u32 count,
                                                    WinRtAsyncInterface** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAllItemsAsync(WinRtAsyncInterface** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetItemCountAsync(WinRtAsyncInterface** operation) = 0;
};

struct ContainerQuery : WinRtObject<QueryInterfaceSlots> {
    Folder m_folder;
    std::string m_prefix;
    ContainerQuery(const Folder& folder, const std::string& prefix)
        : WinRtObject(L"Windows.Xbox.Storage.ContainerInfoQueryResult"), m_folder(folder), m_prefix(prefix) {}
    HRESULT STDMETHODCALLTYPE GetItemsAsync(u32 start, u32 count, WinRtAsyncInterface** operation) override {
        *operation = new WinRtAsync(list(start, count));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAllItemsAsync(WinRtAsyncInterface** operation) override {
        return GetItemsAsync(0, ~0u, operation);
    }
    HRESULT STDMETHODCALLTYPE GetItemCountAsync(WinRtAsyncInterface** operation) override {
        ContainerInfoList* all = list(0, ~0u);
        *operation = new SizeOperation((s64)all->m_items.size());
        all->Release();
        return S_OK;
    }

  private:
    ContainerInfoList* list(u32 start, u32 count) {
        ContainerInfoList* out = new ContainerInfoList();
        Array<SaveContainer> all = {};
        StoreLock lock;
        save_list(m_folder.root, &all);
        u32 at = 0;
        for (u32 i = 0; i < all.count; i++) {
            if (strncmp(all[i].name, m_prefix.c_str(), m_prefix.size()) != 0 || at++ < start ||
                out->m_items.size() >= count)
                continue;
            u64 size = 0;
            for (u32 b = 0; b < all[i].blobs.count; b++)
                size += all[i].blobs[b].size;
            out->m_items.push_back({all[i].name, (u32)size});
        }
        save_list_free(&all);
        return out;
    }
};

// --- spaces --------------------------------------------------------------------------------------------

struct SpaceInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_User(IInspectable** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ServiceConfigurationId(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsReadOnly(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateContainer(HSTRING name, ContainerInterface** container) = 0;
    virtual HRESULT STDMETHODCALLTYPE DeleteContainerAsync(HSTRING name, WinRtAsyncInterface** action) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateContainerInfoQuery(HSTRING prefix,
                                                               QueryInterfaceSlots** query) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetRemainingBytesInQuotaAsync(WinRtAsyncInterface** operation) = 0;
};

struct Space : WinRtObject<SpaceInterface> {
    Folder m_folder;
    ComPtr<IInspectable> m_user;
    Space(const Folder& folder, IInspectable* user)
        : WinRtObject(L"Windows.Xbox.Storage.ConnectedStorageSpace"), m_folder(folder), m_user(user) {}
    HRESULT STDMETHODCALLTYPE get_User(IInspectable** value) override { return m_user.CopyTo(value); }
    HRESULT STDMETHODCALLTYPE get_ServiceConfigurationId(HSTRING* value) override {
        return winrt_string("", value); // there is no service to configure
    }
    HRESULT STDMETHODCALLTYPE get_IsReadOnly(boolean* value) override {
        *value = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateContainer(HSTRING name, ContainerInterface** container) override {
        std::string text = utf8(name);
        bool valid = save_valid_container_name(text.c_str());
        *container = valid ? new Container(this, m_folder, text) : nullptr;
        return valid ? S_OK : E_SAVE_INVALID_CONTAINER_NAME;
    }
    HRESULT STDMETHODCALLTYPE DeleteContainerAsync(HSTRING name, WinRtAsyncInterface** action) override {
        std::string text = utf8(name);
        if (!save_valid_container_name(text.c_str()))
            return E_SAVE_INVALID_CONTAINER_NAME;
        StoreLock lock;
        *action = new Action(save_delete(m_folder.root, text.c_str()));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateContainerInfoQuery(HSTRING prefix, QueryInterfaceSlots** query) override {
        *query = new ContainerQuery(m_folder, utf8(prefix));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRemainingBytesInQuotaAsync(WinRtAsyncInterface** operation) override {
        StoreLock lock;
        *operation = new SizeOperation((s64)save_remaining(m_folder.root));
        return S_OK;
    }
};

MIDL_INTERFACE("07020414-b3e9-47c8-a36f-f24e2dc65573")
SpaceStaticsInterface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetForUserAsync(IInspectable * user,
                                                      WinRtAsyncInterface * *operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSyncOnDemandForUserAsync(IInspectable * user,
                                                                  WinRtAsyncInterface * *operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetForMachineAsync(WinRtAsyncInterface * *operation) = 0;
};

struct SpaceStatics : WinRtObject<SpaceStaticsInterface> {
    SpaceStatics() : WinRtObject(L"Windows.Xbox.Storage.ConnectedStorageSpace") {}
    HRESULT STDMETHODCALLTYPE GetForUserAsync(IInspectable* user, WinRtAsyncInterface** operation) override {
        if (!user)
            return E_INVALIDARG;
        SaveOwner owner = {};
        *operation = FAILED(xuser_save_owner(nullptr, &owner)) ? new WinRtAsync(nullptr, E_SAVE_NO_ACCESS)
                                                               : open(owner.folder, user);
        return S_OK;
    }
    // There is no other device to sync with.
    HRESULT STDMETHODCALLTYPE GetSyncOnDemandForUserAsync(IInspectable* user,
                                                          WinRtAsyncInterface** operation) override {
        return GetForUserAsync(user, operation);
    }
    HRESULT STDMETHODCALLTYPE GetForMachineAsync(WinRtAsyncInterface** operation) override {
        *operation = open(L"machine", nullptr);
        return S_OK;
    }

  private:
    static WinRtAsync* open(const wchar_t* owner, IInspectable* user);
};

WinRtAsync* SpaceStatics::open(const wchar_t* owner, IInspectable* user) {
    wchar_t saves[MAX_PATH], prefixed[SAVE_PATH_MAX];
    Folder folder;
    if (!title_data_dir(L"saves", saves, MAX_PATH))
        return new WinRtAsync(nullptr, E_SAVE_NO_ACCESS);
    swprintf_s(prefixed, L"\\\\?\\%s", saves); // no MAX_PATH limit below
    StoreLock lock;
    if (!save_open_provider(prefixed, owner, nullptr, folder.root, SAVE_PATH_MAX))
        return new WinRtAsync(nullptr, E_SAVE_NO_ACCESS);
    return new WinRtAsync(new Space(folder, user));
}

static SpaceStatics g_space_statics;

static IInspectable* space_statics(REFIID iid) {
    return iid == __uuidof(SpaceStaticsInterface) ? &g_space_statics : nullptr;
}

const WinRtClass g_storage_classes[] = {
    {L"Windows.Xbox.Storage.ConnectedStorageSpace", space_statics, nullptr},
};
const u32 g_storage_class_count = ARRAY_COUNT(g_storage_classes);
