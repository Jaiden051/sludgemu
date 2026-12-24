#pragma once

#include <windows.h>

#include <string>

#include "common/types.h"
#include "hle/xgameruntime/runtime_api.h"

// The console's system keyboard (XGameUiShowTextEntryAsync): a box the overlay draws and the PC keyboard
// types into. While it is open the title sees no keyboard, as on console.

struct XAsyncBlock;

struct TextEntry {
    XAsyncBlock* async;
    std::string title;
    std::string description;
    std::string text; // UTF-8
    u32 length;       // of the text, in characters
    u32 max_length;
    bool password;
    wchar_t high_surrogate; // typed, its other half still to come
    WPARAM closing_key;     // Enter or Escape went down in the box, which closes once it is up again
};

bool text_entry_open();

// Window thread: whether the message was the box's.
bool text_entry_message(UINT msg, WPARAM wp, LPARAM lp);

// The open entry or nullptr. It stays as it is until released (always, nullptr too).
const TextEntry* text_entry_lock();
void text_entry_unlock();

HRESULT WINAPI XGameUiShowTextEntryAsync(RuntimeSelf, XAsyncBlock* async, const char* title,
                                         const char* description, const char* text, u32 input_scope,
                                         u32 max_length);
HRESULT WINAPI XGameUiShowTextEntryResultSize(RuntimeSelf, XAsyncBlock* async, u32* size);
HRESULT WINAPI XGameUiShowTextEntryResult(RuntimeSelf, XAsyncBlock* async, u32 size, char* buffer, u32* used);
