// SPDX-License-Identifier: GPL-2.0-or-later
// version.dll proxy that is loaded before shadPS4 reserves the guest address space.
//
// DLSS runs on CUDA, which needs about 52 GB of unused addresses (not RAM) below 1 TB. shadPS4
// takes all of them at startup, so a gap is held here until the bridge creates the Vulkan device.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>

namespace {

// Below the addresses games choose for their own heaps, and with the space above left in one piece.
constexpr UINT DefaultGapStartGb = 320;
constexpr SIZE_T GapSize = 0x1000000000ULL;

void* g_gap{};
HMODULE g_real{};

} // namespace

extern "C" {

extern const char* const g_export_names[];

__declspec(dllexport) BOOL DlssBridgeReleaseGap() {
    void* gap = InterlockedExchangePointer(&g_gap, nullptr);
    return gap && VirtualFree(gap, 0, MEM_RELEASE);
}

void* ResolveExport(unsigned index) {
    if (!g_real) {
        wchar_t path[MAX_PATH];
        const UINT n = GetSystemDirectoryW(path, MAX_PATH);
        g_real = LoadLibraryExW((std::wstring(path, n) + L"\\version.dll").c_str(), nullptr,
                                LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    return reinterpret_cast<void*>(GetProcAddress(g_real, g_export_names[index]));
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        wchar_t path[MAX_PATH];
        std::wstring ini(path, GetModuleFileNameW(module, path, MAX_PATH));
        ini = ini.substr(0, ini.find_last_of(L'\\') + 1) + L"dlss_bridge.ini";
        if (GetPrivateProfileIntW(L"DLSS", L"Enabled", 1, ini.c_str())) {
            const ULONG_PTR base = static_cast<ULONG_PTR>(GetPrivateProfileIntW(
                                       L"DLSS", L"AddressGapGB", DefaultGapStartGb, ini.c_str()))
                                   << 30;
            g_gap = VirtualAlloc(reinterpret_cast<void*>(base), GapSize, MEM_RESERVE,
                                 PAGE_NOACCESS);
        }
    }
    return TRUE;
}

} // extern "C"
