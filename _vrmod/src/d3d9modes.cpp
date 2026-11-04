// The game only accepts a resolution that is in the adapter's display mode list. The VR render size (square, e.g.
// 2560x2560) is appended to the list D3D9 (dgVoodoo) reports, so the registry's answer (registry.cpp) is accepted.
#include "common.h"
#include <d3d9.h>
#include "MinHook.h"

typedef IDirect3D9*(WINAPI* PFN_Create9)(UINT);
typedef UINT(STDMETHODCALLTYPE* PFN_ModeCount)(IDirect3D9*, UINT, D3DFORMAT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_EnumModes)(IDirect3D9*, UINT, D3DFORMAT, UINT, D3DDISPLAYMODE*);
static PFN_Create9 g_origCreate9;
static PFN_ModeCount g_origModeCount;
static PFN_EnumModes g_origEnumModes;
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDevice)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                                     IDirect3DDevice9**);
static PFN_CreateDevice g_origCreateDevice;
static IDirect3DDevice9* g_dev;
static IDirect3DQuery9* g_flushQuery;

// The game's D3D9 device is kept for D3D9Flush: an event query issued makes dgVoodoo hand the draws so far to D3D11
// (it holds the last one back until the next draw otherwise) - hud.cpp around the HUD movie.
static HRESULT STDMETHODCALLTYPE HookCreateDevice(IDirect3D9* d, UINT adapter, D3DDEVTYPE type, HWND wnd, DWORD flags,
                                                  D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    HRESULT hr = g_origCreateDevice(d, adapter, type, wnd, flags, pp, out);
    if (SUCCEEDED(hr) && out && *out) {
        g_dev = *out;
        if (g_flushQuery) g_flushQuery->Release();
        g_flushQuery = nullptr;
        g_dev->CreateQuery(D3DQUERYTYPE_EVENT, &g_flushQuery);
        Log("d3d9: device %p, flush query %p", g_dev, g_flushQuery);
    }
    return hr;
}

void D3D9Flush()
{
    if (g_flushQuery) g_flushQuery->Issue(D3DISSUE_END);
}

static bool Enabled() { return g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0; }

static UINT STDMETHODCALLTYPE HookModeCount(IDirect3D9* d, UINT adapter, D3DFORMAT fmt)
{
    UINT n = g_origModeCount(d, adapter, fmt);
    return n ? n + 1 : n;
}

static HRESULT STDMETHODCALLTYPE HookEnumModes(IDirect3D9* d, UINT adapter, D3DFORMAT fmt, UINT mode, D3DDISPLAYMODE* out)
{
    UINT n = g_origModeCount(d, adapter, fmt);
    if (n && mode == n && out) {
        D3DDISPLAYMODE last = {};
        g_origEnumModes(d, adapter, fmt, n - 1, &last);
        out->Width = g_cfg.renderWidth;
        out->Height = g_cfg.renderHeight;
        out->RefreshRate = last.RefreshRate;
        out->Format = last.Format;
        static bool logged;
        if (!logged) { Log("d3d9: added display mode %ux%u@%u", out->Width, out->Height, out->RefreshRate); logged = true; }
        return D3D_OK;
    }
    return g_origEnumModes(d, adapter, fmt, mode, out);
}

static IDirect3D9* WINAPI HookCreate9(UINT sdk)
{
    SingleThreadPatch();
    IDirect3D9* d = g_origCreate9(sdk);
    if (d && !g_origCreateDevice) {
        void** vt = *(void***)d;
        MH_CreateHook(vt[16], (void*)HookCreateDevice, (void**)&g_origCreateDevice);
        MH_EnableHook(vt[16]);
    }
    if (d && !g_origModeCount && Enabled()) {
        void** vt = *(void***)d;
        MH_CreateHook(vt[6], (void*)HookModeCount, (void**)&g_origModeCount);
        MH_CreateHook(vt[7], (void*)HookEnumModes, (void**)&g_origEnumModes);
        MH_EnableHook(vt[6]);
        MH_EnableHook(vt[7]);
        Log("d3d9: mode list hooks installed");
    }
    return d;
}

// DllMain, after MH_Initialize: D3D9.dll (dgVoodoo) is a static import of the game, so it is already loaded.
// FViewport::UpdateViewportRHI (exe+0x79C1B0, __thiscall: bDestroyed, SizeX, SizeY, bFullscreen). When a level starts
// the game resizes its viewport to the resolution of its own settings (e.g. 1680x1050) and resets the D3D9 device:
// the eyes would lose their square render size (and the frame rate dropped to ~10 with it). The size is kept.
static const uintptr_t kUpdateViewportRHIRva = 0x79C1B0;
typedef void(__fastcall* UpdateViewportRHIFn)(void* self, void* edx, int destroyed, unsigned w, unsigned h, int fullscreen);
static UpdateViewportRHIFn g_origUpdateViewportRHI;

static void __fastcall HookUpdateViewportRHI(void* self, void* edx, int destroyed, unsigned w, unsigned h, int fullscreen)
{
    if (!destroyed && Enabled() && w > 64 && h > 64 && (w != (unsigned)g_cfg.renderWidth || h != (unsigned)g_cfg.renderHeight)) {
        Log("d3d9: viewport resize %ux%u%s -> kept at %dx%d", w, h, fullscreen ? " fullscreen" : "", g_cfg.renderWidth,
            g_cfg.renderHeight);
        w = g_cfg.renderWidth;
        h = g_cfg.renderHeight;
        fullscreen = 0;
    }
    g_origUpdateViewportRHI(self, edx, destroyed, w, h, fullscreen);
}

static void HookViewportResize()
{
    // push -1; push <handler>; mov eax, fs:[0] ... mov esi, ecx
    uint8_t* fn = (uint8_t*)GetModuleHandleW(nullptr) + kUpdateViewportRHIRva;
    bool ok = fn[0] == 0x6A && fn[1] == 0xFF && fn[2] == 0x68 && fn[0x24] == 0x8B && fn[0x25] == 0xF1 &&
              MH_CreateHook(fn, (void*)HookUpdateViewportRHI, (void**)&g_origUpdateViewportRHI) == MH_OK && MH_EnableHook(fn) == MH_OK;
    Log("d3d9: viewport resize hook %s", ok ? "ok" : "FAILED (signature)");
}

void D3D9ModesInstall()
{
    if (Enabled()) HookViewportResize();
    if (!Enabled() && !g_cfg.singleThreadRender) return;
    MH_STATUS s = MH_CreateHookApi(L"d3d9", "Direct3DCreate9", (void*)HookCreate9, (void**)&g_origCreate9);
    if (s == MH_OK) s = MH_EnableHook(MH_ALL_HOOKS);
    Log("d3d9: Direct3DCreate9 hook %s", s == MH_OK ? "ok" : "FAILED");
}

IDirect3DDevice9* D3D9Device() { return g_dev; }
