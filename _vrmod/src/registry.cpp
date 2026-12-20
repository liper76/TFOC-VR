// Windowed mode for the VR copy of the game: it reads
// HKCU\Software\Activision\Transformers Fall of Cybertron\ScreenResolution = "Width:W Height:H Fullscreen:F".
// We answer that query with Fullscreen:0 (the user's size kept) and drop the game's writes of the value, so the
// registry itself never changes and the user's normal (flat) game keeps its own setting.
// Windowed matters for VR: a fullscreen swapchain cannot be moved off screen and loses its output on focus changes.
#include "common.h"
#include "MinHook.h"
#include <stdio.h>
#include <wchar.h>

typedef LSTATUS(WINAPI* PFN_QueryW)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LSTATUS(WINAPI* PFN_QueryA)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LSTATUS(WINAPI* PFN_SetW)(HKEY, LPCWSTR, DWORD, DWORD, const BYTE*, DWORD);
typedef LSTATUS(WINAPI* PFN_SetA)(HKEY, LPCSTR, DWORD, DWORD, const BYTE*, DWORD);
static PFN_QueryW g_origQueryW;
static PFN_QueryA g_origQueryA;
static PFN_SetW g_origSetW;
static PFN_SetA g_origSetA;

static bool ForceSize() { return g_cfg.vrEnabled != 0 && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0; }

// RenderWidth x RenderHeight (VR: runtime-recommended via VREnsureRuntimeRenderSize), windowed.
static LSTATUS Answer(LPDWORD type, LPBYTE data, LPDWORD cb, const void* str, DWORD bytes)
{
    if (type) *type = REG_SZ;
    if (!cb) return data ? ERROR_INVALID_PARAMETER : ERROR_SUCCESS;
    if (!data) { *cb = bytes; return ERROR_SUCCESS; }
    if (*cb < bytes) { *cb = bytes; return ERROR_MORE_DATA; }
    memcpy(data, str, bytes);
    *cb = bytes;
    return ERROR_SUCCESS;
}

static LSTATUS WINAPI HookQueryW(HKEY k, LPCWSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD cb)
{
    const bool isScreenRes = (name && !_wcsicmp(name, L"ScreenResolution"));
    if (isScreenRes) {
        VREnsureRuntimeRenderSize();
        if (ForceSize()) {
            wchar_t s[96];
            swprintf_s(s, L"Width:%d Height:%d Fullscreen:0", g_cfg.renderWidth, g_cfg.renderHeight);
            static bool logged;
            if (!logged) { Log("registry: ScreenResolution -> %dx%d windowed", g_cfg.renderWidth, g_cfg.renderHeight); logged = true; }
            return Answer(type, data, cb, s, (DWORD)((wcslen(s) + 1) * sizeof(wchar_t)));
        }
    }
    LSTATUS r = g_origQueryW(k, name, res, type, data, cb);
    if (isScreenRes && g_cfg.vrEnabled != 0 && r == ERROR_SUCCESS && data && cb && (!type || *type == REG_SZ)) {
        wchar_t* s = (wchar_t*)data;
        size_t n = *cb / sizeof(wchar_t);
        for (size_t i = 0; i + 12 <= n; i++)
            if (!wcsncmp(s + i, L"Fullscreen:1", 12)) s[i + 11] = L'0';
        static bool logged;
        if (!logged) { Log("registry: ScreenResolution -> windowed (%.*ls)", (int)n, s); logged = true; }
    }
    return r;
}

static LSTATUS WINAPI HookQueryA(HKEY k, LPCSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD cb)
{
    const bool isScreenRes = (name && !_stricmp(name, "ScreenResolution"));
    if (isScreenRes) {
        VREnsureRuntimeRenderSize();
        if (ForceSize()) {
            char s[96];
            sprintf_s(s, "Width:%d Height:%d Fullscreen:0", g_cfg.renderWidth, g_cfg.renderHeight);
            static bool logged;
            if (!logged) { Log("registry: ScreenResolution (A) -> %dx%d windowed", g_cfg.renderWidth, g_cfg.renderHeight); logged = true; }
            return Answer(type, data, cb, s, (DWORD)(strlen(s) + 1));
        }
    }
    LSTATUS r = g_origQueryA(k, name, res, type, data, cb);
    if (isScreenRes && g_cfg.vrEnabled != 0 && r == ERROR_SUCCESS && data && cb && (!type || *type == REG_SZ)) {
        char* s = (char*)data;
        size_t n = *cb;
        for (size_t i = 0; i + 12 <= n; i++)
            if (!strncmp(s + i, "Fullscreen:1", 12)) s[i + 11] = '0';
        static bool logged;
        if (!logged) { Log("registry: ScreenResolution (A) -> windowed (%.*s)", (int)n, s); logged = true; }
    }
    return r;
}

static LSTATUS WINAPI HookSetW(HKEY k, LPCWSTR name, DWORD r, DWORD type, const BYTE* data, DWORD cb)
{
    if (g_cfg.vrEnabled != 0 && name && !_wcsicmp(name, L"ScreenResolution")) return ERROR_SUCCESS;
    return g_origSetW(k, name, r, type, data, cb);
}

static LSTATUS WINAPI HookSetA(HKEY k, LPCSTR name, DWORD r, DWORD type, const BYTE* data, DWORD cb)
{
    if (g_cfg.vrEnabled != 0 && name && !_stricmp(name, "ScreenResolution")) return ERROR_SUCCESS;
    return g_origSetA(k, name, r, type, data, cb);
}

// Called from DllMain: the game reads the value during startup, before a worker thread would run.
void RegistryInstallHooks()
{
    MH_Initialize();
    void* pQW = nullptr; void* pQA = nullptr; void* pSW = nullptr; void* pSA = nullptr;
    MH_CreateHookApiEx(L"advapi32", "RegQueryValueExW", (void*)HookQueryW, (void**)&g_origQueryW, &pQW);
    MH_CreateHookApiEx(L"advapi32", "RegQueryValueExA", (void*)HookQueryA, (void**)&g_origQueryA, &pQA);
    MH_CreateHookApiEx(L"advapi32", "RegSetValueExW", (void*)HookSetW, (void**)&g_origSetW, &pSW);
    MH_CreateHookApiEx(L"advapi32", "RegSetValueExA", (void*)HookSetA, (void**)&g_origSetA, &pSA);
    if (pQW) MH_EnableHook(pQW);
    if (pQA) MH_EnableHook(pQA);
    if (pSW) MH_EnableHook(pSW);
    if (pSA) MH_EnableHook(pSA);
}
