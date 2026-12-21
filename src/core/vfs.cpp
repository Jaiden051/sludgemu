#include "core/vfs.h"

#include <windows.h>

#include "core/title.h"

static bool is_separator(wchar_t c) {
    return c == L'\\' || c == L'/';
}

static wchar_t g_temp_dir[MAX_PATH];
static INIT_ONCE g_temp_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK init_temp_dir(INIT_ONCE*, void*, void**) {
    if (!title_data_dir(L"temp", g_temp_dir, MAX_PATH))
        g_temp_dir[0] = 0;
    return TRUE;
}

// The host folder behind the console drive `path` starts with, or null where it names none.
static const wchar_t* drive_root(const wchar_t* path) {
    if (!path[0] || path[1] != L':' || (path[2] && !is_separator(path[2])))
        return nullptr;
    switch (path[0] | 0x20) {
    case L'g':
        return g_title.dir;
    case L't':
        InitOnceExecuteOnce(&g_temp_once, init_temp_dir, nullptr, nullptr);
        return g_temp_dir[0] ? g_temp_dir : nullptr;
    }
    return nullptr;
}

bool vfs_translate(const wchar_t* path, wchar_t* out, usize cap) {
    const wchar_t* root = drive_root(path);
    if (!root) {
        usize len = wcslen(path);
        if (len + 1 > cap)
            return false;
        memcpy(out, path, (len + 1) * sizeof(wchar_t));
        return true;
    }

    usize n = wcslen(root);
    if (n + 1 > cap)
        return false;
    memcpy(out, root, n * sizeof(wchar_t));
    if (n && is_separator(out[n - 1]))
        n--;

    for (const wchar_t* p = path + 2; *p; p++) {
        wchar_t c = is_separator(*p) ? L'\\' : *p;
        if (c == L'\\' && n && out[n - 1] == L'\\')
            continue;
        if (n + 2 > cap)
            return false;
        out[n++] = c;
    }
    out[n] = 0;
    return true;
}
