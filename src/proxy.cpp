// proxy.cpp - lets the mod sit in the game folder as d3d9.dll. Every export is a trampoline to the
// same function of the real d3d9.dll from the system directory, loaded on first use.
// (No d3d9.h in this file: the stubs do not need, and must not clash with, the real prototypes.)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// name, bytes of stack arguments (stdcall), value returned when the system DLL lacks the function
#define D3D9_EXPORTS(X)                                   \
    X(Direct3DCreate9, 4, 0)                              \
    X(Direct3DCreate9Ex, 8, 0x80004001)                   \
    X(D3DPERF_BeginEvent, 8, 0)                           \
    X(D3DPERF_EndEvent, 0, 0)                             \
    X(D3DPERF_SetMarker, 8, 0)                            \
    X(D3DPERF_SetRegion, 8, 0)                            \
    X(D3DPERF_QueryRepeatFrame, 0, 0)                     \
    X(D3DPERF_SetOptions, 4, 0)                           \
    X(D3DPERF_GetStatus, 0, 0)                            \
    X(Direct3DShaderValidatorCreate9, 0, 0)               \
    X(Direct3D9EnableMaximizedWindowedModeShim, 4, 0)

extern "C" void proxy_ensure(void);

#define DEFINE_STUB(name, argBytes, failValue)                                              \
    extern "C" { __attribute__((used)) void* p_##name = nullptr; }                         \
    extern "C" __attribute__((naked)) void name(void) {                                     \
        __asm__ volatile("pushal\n\t"                                                       \
                         "call _proxy_ensure\n\t"                                           \
                         "popal\n\t"                                                        \
                         "jmp *_p_" #name "\n\t");                                          \
    }                                                                                       \
    extern "C" __attribute__((naked, used)) void fallback_##name(void) {                    \
        __asm__ volatile("movl $" #failValue ", %eax\n\t"                                   \
                         "ret $" #argBytes "\n\t");                                         \
    }
D3D9_EXPORTS(DEFINE_STUB)

static volatile LONG g_proxyState;   // 0 = not loaded, 1 = loading, 2 = ready

extern "C" void proxy_ensure(void) {
    if (g_proxyState == 2) return;
    if (InterlockedCompareExchange(&g_proxyState, 1, 0) == 0) {
        wchar_t path[MAX_PATH + 16];
        HMODULE real = nullptr;
        const UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (n && n < MAX_PATH) {
            lstrcpyW(path + n, L"\\d3d9.dll");
            real = LoadLibraryW(path);
        }
#define RESOLVE(name, argBytes, failValue)                                                   \
        p_##name = real ? reinterpret_cast<void*>(GetProcAddress(real, #name)) : nullptr;   \
        if (!p_##name) p_##name = reinterpret_cast<void*>(&fallback_##name);
        D3D9_EXPORTS(RESOLVE)
#undef RESOLVE
        InterlockedExchange(&g_proxyState, 2);
    } else {
        while (g_proxyState != 2) Sleep(0);
    }
}
