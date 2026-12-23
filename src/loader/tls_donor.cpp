// Native TLS slot donor for hand-mapped title DLLs with implicit TLS.
//
// Title DLLs that import console modules are mapped by our loader, which cannot register their
// TLS with the Windows loader. This ordinary DLL is loaded natively once per such title DLL: the
// Windows loader gives each copy its own static TLS slot and manages its per-thread blocks. Its
// reserve starts at the block's beginning; for a title template that fits in it, the loader
// writes the title DLL's TLS index as this copy's slot and copies the template into the block
// (see loader.cpp setup_dll_tls).
//
// Built as a normal CMake clang-cl DLL with the static CRT (/MT) and /Zc:threadSafeInit- so the
// CRT adds no thread_local of its own ahead of the reserve.
#include <windows.h>
#include <intrin.h>

extern "C" ULONG _tls_index;
extern "C" IMAGE_DOS_HEADER __ImageBase;

// TLS_DONOR_RESERVE comes from the build, which makes donors of two sizes.
#define TLS_DONOR_SLACK 256

// sludgemu's only thread-local variable in this DLL. It must be the start of the TLS block.
__declspec(thread) __declspec(align(64)) static BYTE t_tls_donor_reserve[TLS_DONOR_RESERVE];

// Returns the usable reserve size of the calling thread's TLS block, or 0 if the reserve is not
// at the block's start (the layout the loader relies on). The slot index itself (`_tls_index`) is
// exported by the build (see src/CMakeLists.txt).
extern "C" __declspec(dllexport) ULONG __cdecl sludge_tls_donor_capacity() {
    const BYTE* base = (const BYTE*)&__ImageBase;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(base + __ImageBase.e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (!dir.Size)
        return 0;
    const IMAGE_TLS_DIRECTORY64* tls = (const IMAGE_TLS_DIRECTORY64*)(base + dir.VirtualAddress);
    ULONG capacity = (ULONG)(tls->EndAddressOfRawData - tls->StartAddressOfRawData) + tls->SizeOfZeroFill;
    void** slots = (void**)__readgsqword(0x58);
    const BYTE* block = (const BYTE*)slots[_tls_index];
    if (!block)
        return 0;
    const BYTE* reserve = &t_tls_donor_reserve[0];
    if (capacity < TLS_DONOR_RESERVE || reserve < block || (ULONG)(reserve - block) > TLS_DONOR_SLACK)
        return 0;
    return TLS_DONOR_RESERVE;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
