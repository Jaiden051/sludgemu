#include "hle/winrt/winrt.h"

#include <activation.h>
#include <roapi.h>

#include "common/str.h"
#include "loader/loader.h"

HRESULT STDMETHODCALLTYPE WinRtWeakReference::QueryInterface(REFIID iid, void** out) {
    bool known = iid == __uuidof(IWeakReference) || iid == __uuidof(IUnknown);
    *out = known ? this : nullptr;
    if (known)
        AddRef();
    return known ? S_OK : E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE WinRtWeakReference::Release() {
    ULONG refs = (ULONG)InterlockedDecrement(&m_refs);
    if (!refs)
        delete this;
    return refs;
}

HRESULT STDMETHODCALLTYPE WinRtWeakReference::Resolve(REFIID iid, IInspectable** out) {
    *out = nullptr;
    AcquireSRWLockShared(&m_lock); // while it is held the object's memory stays
    IInspectable* object = m_object;
    LONG refs = object ? *m_object_refs : 0;
    while (refs) { // an object without references is on its way out
        LONG seen = InterlockedCompareExchange(m_object_refs, refs + 1, refs);
        if (seen == refs)
            break;
        refs = seen;
    }
    ReleaseSRWLockShared(&m_lock);
    if (!refs)
        return S_OK;
    HRESULT hr = object->QueryInterface(iid, (void**)out);
    object->Release();
    return hr;
}

void WinRtWeakReference::clear() {
    AcquireSRWLockExclusive(&m_lock);
    m_object = nullptr;
    ReleaseSRWLockExclusive(&m_lock);
    Release();
}

HRESULT STDMETHODCALLTYPE WinRtWeakSource::GetWeakReference(IWeakReference** out) {
    if (!m_reference) {
        WinRtWeakReference* made = new WinRtWeakReference(m_object, m_object_refs);
        if (InterlockedCompareExchangePointer((void* volatile*)&m_reference, made, nullptr))
            delete made;
    }
    m_reference->AddRef();
    *out = m_reference;
    return S_OK;
}

struct ClassTable {
    const WinRtClass* classes;
    const u32* count;
};

static const ClassTable k_tables[] = {
    {g_core_classes, &g_core_class_count},
    {g_user_classes, &g_user_class_count},
    {g_network_classes, &g_network_class_count},
    {g_input_classes, &g_input_class_count},
    {g_package_classes, &g_package_class_count},
    {g_chat_classes, &g_chat_class_count},
    {g_smart_glass_classes, &g_smart_glass_class_count},
    {g_storage_classes, &g_storage_class_count},
    {g_party_classes, &g_party_class_count},
    {g_application_data_classes, &g_application_data_class_count},
};

// The C++/CX runtime asks for IActivationFactory first, keeps it, and queries it for a class's statics.
struct Factory : WinRtObject<IActivationFactory> {
    const WinRtClass* m_class;
    Factory(const WinRtClass* c) : WinRtObject(c->name, __uuidof(IActivationFactory)), m_class(c) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (IInspectable* statics = m_class->statics ? m_class->statics(iid) : nullptr) {
            statics->AddRef();
            *out = statics;
            return S_OK;
        }
        return WinRtObject::QueryInterface(iid, out);
    }
    HRESULT STDMETHODCALLTYPE ActivateInstance(IInspectable** instance) override {
        return m_class->activate ? m_class->activate(instance) : WINRT_NOT_IMPLEMENTED();
    }
};

// Classes of the title's own components: a package names the DLL of each class, which is called like the
// namespace it's in (or one around that).
static HRESULT package_factory(HSTRING name, const wchar_t* class_name, REFIID iid, void** out) {
    char dll[256];
    str_to_narrow(dll, sizeof(dll) - 4, class_name);
    while (char* dot = strrchr(dll, '.')) {
        strcpy(dot, ".dll");
        ModuleRef module = g_loader.open_module(dll);
        if (module.kind == MODULE_TITLE || module.kind == MODULE_HOST) {
            auto get_factory = (HRESULT(WINAPI*)(HSTRING, IActivationFactory**))g_loader.resolve(
                module, dll, "DllGetActivationFactory", 0, false);
            IActivationFactory* factory = nullptr;
            HRESULT hr = get_factory ? get_factory(name, &factory) : REGDB_E_CLASSNOTREG;
            if (SUCCEEDED(hr)) {
                hr = factory->QueryInterface(iid, out);
                factory->Release();
            }
            return hr;
        }
        *dot = 0;
    }
    return REGDB_E_CLASSNOTREG;
}

HRESULT WINAPI hk_RoGetActivationFactory(HSTRING name, REFIID iid, void** out) {
    const wchar_t* class_name = WindowsGetStringRawBuffer(name, nullptr);
    for (const ClassTable& table : k_tables) {
        for (u32 i = 0; i < *table.count; i++) {
            if (wcscmp(table.classes[i].name, class_name) != 0)
                continue;
            Factory* factory = new Factory(&table.classes[i]);
            HRESULT hr = factory->QueryInterface(iid, out);
            factory->Release();
            return hr;
        }
    }
    HRESULT hr = RoGetActivationFactory(name, iid, out);
    if (hr == REGDB_E_CLASSNOTREG && wcsncmp(class_name, L"Windows.", 8) != 0) // those are the system's
        hr = package_factory(name, class_name, iid, out);
    if (FAILED(hr))
        LOG_E("winrt", "%ls isn't implemented (0x%08lx)", class_name, hr);
    return hr;
}

HRESULT winrt_string(const char* text, HSTRING* out) {
    wchar_t wide[256];
    str_to_wide(wide, ARRAY_COUNT(wide), text);
    return WindowsCreateString(wide, (UINT32)wcslen(wide), out);
}
