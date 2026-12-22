// D3D9 entry point of PrlFixer.dll (registered as the adapter's D3D9 driver too).
// Nothing is changed for D3D9; the call only goes to the next driver:
//   Genshin Impact Cloud.exe,          runtime -> this -> PrlFixerDecoder.dll (DXVA2 decoder) -> prl_umddx64.dll
//   Genshin Impact Cloud Game.exe
//   any other program                  runtime -> this -> prl_umddx64.dll
#pragma once
#include <windows.h>

namespace d3d9route {

typedef HRESULT (APIENTRY* PfnOpenAdapter9)(void*);   // D3DDDIARG_OPENADAPTER*
static PfnOpenAdapter9 g_next9;
static INIT_ONCE g_once9 = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK Load(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    const wchar_t* base = wcsrchr(exe, L'\\'); base = base ? base + 1 : exe;
    const bool cloud = !_wcsicmp(base, L"Genshin Impact Cloud.exe") || !_wcsicmp(base, L"Genshin Impact Cloud Game.exe");
    wchar_t sys[MAX_PATH], path[MAX_PATH];
    if (!GetSystemDirectoryW(sys, MAX_PATH)) return TRUE;
    if (cloud) {
        swprintf_s(path, L"%s\\PrlFixerDecoder.dll", sys);
        if (HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH))
            g_next9 = (PfnOpenAdapter9)GetProcAddress(m, "OpenAdapter");
    }
    if (!g_next9) {   // other programs, or a decoder without a D3D9 entry point
        swprintf_s(path, L"%s\\prl_umddx64.dll", sys);
        if (HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH))
            g_next9 = (PfnOpenAdapter9)GetProcAddress(m, "OpenAdapter");
    }
    return TRUE;
}

} // namespace d3d9route

extern "C" HRESULT APIENTRY OpenAdapter(void* a) {
    InitOnceExecuteOnce(&d3d9route::g_once9, d3d9route::Load, NULL, NULL);
    return d3d9route::g_next9 ? d3d9route::g_next9(a) : E_FAIL;
}
