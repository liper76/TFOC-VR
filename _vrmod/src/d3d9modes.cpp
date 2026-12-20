// The game only accepts a resolution that is in the adapter's display mode list. The VR render size (e.g.
// 2064x2208 or 3072x3264) is appended to the list D3D9 (dgVoodoo) reports, so the registry's answer (registry.cpp) is accepted.
#include "common.h"
#include "sdk_render.h"
#include <d3d9.h>
#include "MinHook.h"
#include <mutex>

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
static std::mutex g_flushMu;

// The game's D3D9 device is kept for D3D9Flush: an event query issued makes dgVoodoo hand the draws so far to D3D11
// (it holds the last one back until the next draw otherwise) - hud.cpp around the HUD movie.
static bool Enabled() { return g_cfg.vrEnabled != 0 && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0; }
static HWND g_d3d9Wnd = nullptr;

static HRESULT STDMETHODCALLTYPE HookCreateDevice(IDirect3D9* d, UINT adapter, D3DDEVTYPE type, HWND wnd, DWORD flags,
                                                  D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    if (wnd) g_d3d9Wnd = wnd;
    else if (pp && pp->hDeviceWindow) g_d3d9Wnd = pp->hDeviceWindow;
    if (Enabled() && pp && !pp->Windowed) {
        pp->Windowed = TRUE;
        pp->FullScreen_RefreshRateInHz = 0;
    }
    HRESULT hr = g_origCreateDevice(d, adapter, type, wnd, flags, pp, out);
    if (SUCCEEDED(hr) && out && *out) {
        std::lock_guard<std::mutex> lk(g_flushMu);
        g_dev = *out;
        if (g_flushQuery) { g_flushQuery->Release(); g_flushQuery = nullptr; }
        g_dev->CreateQuery(D3DQUERYTYPE_EVENT, &g_flushQuery);
        Log("d3d9: device %p, flush query %p", g_dev, g_flushQuery);
        HudEnsureResetHook(*out);
        HudInstallSetRtHook();
    }
    return hr;
}

void D3D9BeforeReset()
{
    SdkRenderBeforeReset();
    std::lock_guard<std::mutex> lk(g_flushMu);
    if (g_flushQuery) { g_flushQuery->Release(); g_flushQuery = nullptr; }
}

void D3D9AfterReset()
{
    SdkRenderAfterReset();
    std::lock_guard<std::mutex> lk(g_flushMu);
    if (g_dev && !g_flushQuery) g_dev->CreateQuery(D3DQUERYTYPE_EVENT, &g_flushQuery);
}

void D3D9Flush()
{
    std::lock_guard<std::mutex> lk(g_flushMu);
    if (g_flushQuery) g_flushQuery->Issue(D3DISSUE_END);
}

static UINT STDMETHODCALLTYPE HookModeCount(IDirect3D9* d, UINT adapter, D3DFORMAT fmt)
{
    VREnsureRuntimeRenderSize();
    UINT n = g_origModeCount(d, adapter, fmt);
    return (Enabled() && n) ? n + 1 : n;
}

static HRESULT STDMETHODCALLTYPE HookEnumModes(IDirect3D9* d, UINT adapter, D3DFORMAT fmt, UINT mode, D3DDISPLAYMODE* out)
{
    VREnsureRuntimeRenderSize();
    UINT n = g_origModeCount(d, adapter, fmt);
    if (Enabled() && n && mode == n && out) {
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

static void HookBinkTextures();

static IDirect3D9* WINAPI HookCreate9(UINT sdk)
{
    SingleThreadPatch();
    if (g_cfg.vrEnabled) {
        static bool s_binkHooked;
        if (!s_binkHooked) {
            s_binkHooked = true;
            HookBinkTextures();
        }
    }
    VREnsureRuntimeRenderSize();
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
    if (destroyed && w == 0 && h == 0 && Enabled() && g_d3d9Wnd && IsIconic(g_d3d9Wnd)) {
        Log("d3d9: skipped viewport destroy while minimized");
        return;
    }
    if (!destroyed && Enabled() && w > 64 && h > 64) {
        if (w != (unsigned)g_cfg.renderWidth || h != (unsigned)g_cfg.renderHeight || fullscreen) {
            Log("d3d9: viewport resize %ux%u%s -> kept at %dx%d", w, h, fullscreen ? " fullscreen" : "", g_cfg.renderWidth,
                g_cfg.renderHeight);
            w = g_cfg.renderWidth;
            h = g_cfg.renderHeight;
            fullscreen = 0;
        }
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

// ---- Bink D3D9 texture diagnostics + NULL-pointer crash guard ----
// If CreateBinkTextures fails (returns 0), the engine ignores the return value and immediately calls
// LockBinkTextures -> NULL->LockRect() (C0000005 at exe+0x5E2B0E). Restore g_binkD3D9Device if cleared, log
// exact D3D9/VA diagnostics on failure, and guard Lock/Draw/Unlock against null BINKTEXTURESET slots.
typedef int(__cdecl* PFN_CreateBinkTextures)(void* set);
typedef void(__cdecl* PFN_LockBinkTextures)(void* set);
typedef void(__cdecl* PFN_DrawBinkTextures)(void* set, uint32_t w, uint32_t h, float xOff, float yOff, float xScale, float yScale);
typedef void(__cdecl* PFN_UnlockBinkTextures)(void* set, void* bink);
static PFN_CreateBinkTextures g_origCreateBinkTextures;
static PFN_LockBinkTextures   g_origLockBinkTextures;
static PFN_DrawBinkTextures   g_origDrawBinkTextures;
static PFN_UnlockBinkTextures g_origUnlockBinkTextures;
static uintptr_t g_binkExeBase;

static bool CheckBinkSetReady(const void* set, const char* fnName, bool& logged)
{
    if (set && *(const int*)((const uint8_t*)set + 0x40) > 0 && *(void* const*)((const uint8_t*)set + 0x10) != nullptr)
        return true;
    if (!logged) {
        logged = true;
        Log("d3d9: %s skipped null texture set=%p frames=%d tex0=%p", fnName, set,
            set ? *(const int*)((const uint8_t*)set + 0x40) : -1,
            set ? *(void* const*)((const uint8_t*)set + 0x10) : nullptr);
    }
    return false;
}

static unsigned BinkAvailVirtualMB()
{
    MEMORYSTATUSEX ms = { sizeof(ms) };
    return GlobalMemoryStatusEx(&ms) ? (unsigned)(ms.ullAvailVirtual / (1024ull * 1024ull)) : 0u;
}

static HRESULT SafeProbeBinkTex(IDirect3DDevice9* dev, UINT w, UINT h, DWORD usage, D3DPOOL pool)
{
    IDirect3DTexture9* tex = nullptr;
    HRESULT hr = E_POINTER;
    __try {
        hr = dev->CreateTexture(w, h, 1, usage, D3DFMT_L8, pool, &tex, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        hr = E_FAIL;
    }
    if (tex) { __try { tex->Release(); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return hr;
}

static int __cdecl HookCreateBinkTextures(void* set)
{
    int res = g_origCreateBinkTextures(set);
    if (res == 0 && set && g_binkExeBase) {
        auto* pBinkDev = (IDirect3DDevice9**)(g_binkExeBase + 0x163477C);
        IDirect3DDevice9* binkDev = *pBinkDev;
        const uint8_t* s = (const uint8_t*)set;
        int frames = *(const int*)(s + 0x40);
        uint32_t yW = *(const uint32_t*)(s + 0x44);
        uint32_t yH = *(const uint32_t*)(s + 0x48);
        uint32_t cW = *(const uint32_t*)(s + 0x4C);
        uint32_t cH = *(const uint32_t*)(s + 0x50);

        if (!binkDev && D3D9Device()) {
            *pBinkDev = D3D9Device();
            binkDev = *pBinkDev;
            Log("d3d9: CreateBinkTextures restored null g_binkD3D9Device=%p, retrying", binkDev);
            res = g_origCreateBinkTextures(set);
            if (res != 0) return res;
        }
        HRESULT coop = E_POINTER, hrSys = E_POINTER, hrDyn = E_POINTER;
        if (binkDev) {
            __try { coop = binkDev->TestCooperativeLevel(); } __except (EXCEPTION_EXECUTE_HANDLER) { coop = E_FAIL; }
            if (yW > 0 && yH > 0) {
                hrSys = SafeProbeBinkTex(binkDev, yW, yH, 0, D3DPOOL_SYSTEMMEM);
                hrDyn = SafeProbeBinkTex(binkDev, yW, yH, D3DUSAGE_DYNAMIC, D3DPOOL_DEFAULT);
            }
        }
        Log("d3d9: CreateBinkTextures FAILED dev=%p coop=0x%08lX sys=0x%08lX dyn=0x%08lX %ux%u/%ux%u frames=%d vaFree=%uMB",
            binkDev, (unsigned long)coop, (unsigned long)hrSys, (unsigned long)hrDyn,
            yW, yH, cW, cH, frames, BinkAvailVirtualMB());
    }
    return res;
}

static void __cdecl HookLockBinkTextures(void* set)
{
    static bool s_logged;
    if (!CheckBinkSetReady(set, "LockBinkTextures", s_logged)) return;
    g_origLockBinkTextures(set);
}

static void __cdecl HookDrawBinkTextures(void* set, uint32_t w, uint32_t h, float xOff, float yOff, float xScale, float yScale)
{
    static bool s_logged;
    if (!CheckBinkSetReady(set, "DrawBinkTextures", s_logged)) return;
    g_origDrawBinkTextures(set, w, h, xOff, yOff, xScale, yScale);
}

static void __cdecl HookUnlockBinkTextures(void* set, void* bink)
{
    static bool s_logged;
    if (!CheckBinkSetReady(set, "UnlockBinkTextures", s_logged)) return;
    g_origUnlockBinkTextures(set, bink);
}

static bool InstallSigHook(uint8_t* fn, bool sigOk, void* detour, void** orig)
{
    return sigOk && MH_CreateHook(fn, detour, orig) == MH_OK && MH_EnableHook(fn) == MH_OK;
}

static void HookBinkTextures()
{
    uintptr_t base = 0;
    if (!EngineIsKnownTfocExe(&base) || !base) {
        Log("d3d9: Bink texture hooks skipped (unknown exe)");
        return;
    }
    g_binkExeBase = base;
    uint8_t* b = (uint8_t*)base;

    static const uint8_t kSigCreate[10] = { 0x53, 0x55, 0x56, 0x8B, 0x74, 0x24, 0x10, 0x57, 0x56, 0xE8 };
    static const uint8_t kSigLock[12]   = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x14, 0x8B, 0x45, 0x08 };

    uint8_t* fnCreate = b + 0x889FD0;
    uint8_t* fnLock   = b + 0x5E2AE0;
    uint8_t* fnDraw   = b + 0x015C40;
    uint8_t* fnUnlock = b + 0x6DE080;

    bool sigCreate = memcmp(fnCreate, kSigCreate, sizeof(kSigCreate)) == 0;
    bool sigLock   = memcmp(fnLock,   kSigLock,   sizeof(kSigLock))   == 0;
    bool sigDraw   = fnDraw[0] == 0x83 && fnDraw[1] == 0xEC && fnDraw[2] == 0x64 && fnDraw[3] == 0xA1 &&
                     *(uintptr_t*)(fnDraw + 4) == base + 0x14E3160 &&
                     fnDraw[8] == 0x33 && fnDraw[9] == 0xC4 &&
                     fnDraw[10] == 0x89 && fnDraw[11] == 0x44 && fnDraw[12] == 0x24 && fnDraw[13] == 0x60 &&
                     fnDraw[14] == 0x8B && fnDraw[15] == 0x0D &&
                     *(uintptr_t*)(fnDraw + 16) == base + 0x1634770 &&
                     fnDraw[20] == 0x57 && fnDraw[21] == 0x8B && fnDraw[22] == 0x7C && fnDraw[23] == 0x24 && fnDraw[24] == 0x6C;
    bool sigUnlock = fnUnlock[0] == 0x83 && fnUnlock[1] == 0xEC && fnUnlock[2] == 0x18 && fnUnlock[3] == 0xA1 &&
                     *(uintptr_t*)(fnUnlock + 4) == base + 0x14E3160 &&
                     fnUnlock[8] == 0x33 && fnUnlock[9] == 0xC4 &&
                     fnUnlock[10] == 0x89 && fnUnlock[11] == 0x44 && fnUnlock[12] == 0x24 && fnUnlock[13] == 0x14 &&
                     fnUnlock[14] == 0x8B && fnUnlock[15] == 0x44 && fnUnlock[16] == 0x24 && fnUnlock[17] == 0x20 &&
                     fnUnlock[18] == 0x53 && fnUnlock[19] == 0x8B && fnUnlock[20] == 0x5C && fnUnlock[21] == 0x24 &&
                     fnUnlock[22] == 0x20 && fnUnlock[23] == 0x55;

    bool okCreate = InstallSigHook(fnCreate, sigCreate, (void*)HookCreateBinkTextures, (void**)&g_origCreateBinkTextures);
    bool okLock   = InstallSigHook(fnLock,   sigLock,   (void*)HookLockBinkTextures,   (void**)&g_origLockBinkTextures);
    bool okDraw   = InstallSigHook(fnDraw,   sigDraw,   (void*)HookDrawBinkTextures,   (void**)&g_origDrawBinkTextures);
    bool okUnlock = InstallSigHook(fnUnlock, sigUnlock, (void*)HookUnlockBinkTextures, (void**)&g_origUnlockBinkTextures);
    Log("d3d9: Bink texture hooks %s (create=%d lock=%d draw=%d unlock=%d)",
        (okCreate && okLock) ? "installed" : "FAILED", okCreate ? 1 : 0, okLock ? 1 : 0, okDraw ? 1 : 0, okUnlock ? 1 : 0);
}

void D3D9ModesInstall()
{
    if (g_cfg.vrEnabled) HookViewportResize();
    // Always hook Direct3DCreate9 so SingleThreadPatch() notifies InitThread even in flatscreen PC mode (VR.Enabled=0).
    MH_STATUS s = MH_CreateHookApi(L"d3d9", "Direct3DCreate9", (void*)HookCreate9, (void**)&g_origCreate9);
    if (s == MH_OK) s = MH_EnableHook(MH_ALL_HOOKS);
    Log("d3d9: Direct3DCreate9 hook %s", s == MH_OK ? "ok" : "FAILED");
}

IDirect3DDevice9* D3D9Device() { return g_dev; }

// ---- a game texture's pixels (the T.E.C.H. pockets show the game's own item icons, item 11 of 2026-11-17) ----
// One DXT block (4x4) into straight RGBA (R in the low byte): DXT1 (1), DXT3 (3), DXT5 (5).
static void DxtBlock(const uint8_t* b, int fmt, uint32_t out[16])
{
    const uint8_t* cb = fmt == 1 ? b : b + 8;
    const unsigned c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8;
    int p[4][4];
    auto unpack = [](unsigned c, int* o) { o[0] = (c >> 11 & 31) * 255 / 31; o[1] = (c >> 5 & 63) * 255 / 63; o[2] = (c & 31) * 255 / 31; o[3] = 255; };
    unpack(c0, p[0]);
    unpack(c1, p[1]);
    if (fmt != 1 || c0 > c1) {
        for (int k = 0; k < 3; k++) { p[2][k] = (2 * p[0][k] + p[1][k]) / 3; p[3][k] = (p[0][k] + 2 * p[1][k]) / 3; }
        p[2][3] = p[3][3] = 255;
    } else {
        for (int k = 0; k < 3; k++) { p[2][k] = (p[0][k] + p[1][k]) / 2; p[3][k] = 0; }
        p[2][3] = 255; p[3][3] = 0;
    }
    const uint32_t idx = cb[4] | cb[5] << 8 | cb[6] << 16 | (uint32_t)cb[7] << 24;
    int alpha[16];
    if (fmt == 3) {
        for (int i = 0; i < 16; i++) alpha[i] = (b[i / 2] >> (i & 1) * 4 & 15) * 17;
    } else if (fmt == 5) {
        int a[8] = { b[0], b[1] };
        if (a[0] > a[1]) for (int k = 1; k < 7; k++) a[k + 1] = ((7 - k) * a[0] + k * a[1]) / 7;
        else { for (int k = 1; k < 5; k++) a[k + 1] = ((5 - k) * a[0] + k * a[1]) / 5; a[6] = 0; a[7] = 255; }
        uint64_t bits = 0;
        for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << 8 * k;
        for (int i = 0; i < 16; i++) alpha[i] = a[bits >> 3 * i & 7];
    }
    for (int i = 0; i < 16; i++) {
        const int* c = p[idx >> 2 * i & 3];
        const int A = fmt == 1 ? c[3] : alpha[i];
        out[i] = (uint32_t)c[0] | (uint32_t)c[1] << 8 | (uint32_t)c[2] << 16 | (uint32_t)A << 24;
    }
}

static IDirect3DTexture9* SafeQueryTex9(uintptr_t d3d)
{
    IDirect3DTexture9* t = nullptr;
    __try {
        if (FAILED(((IUnknown*)d3d)->QueryInterface(__uuidof(IDirect3DTexture9), (void**)&t))) return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    return t;
}

static IDirect3DTexture9* GameD3D9Texture(uintptr_t tex2d)
{
    static int ro = -2;
    if (ro == -2) {
        if (!ObjCount()) return nullptr;
        ro = PropOffset("Engine.Texture.Resource");
    }
    if (ro <= 0 || !g_dev || !tex2d || !IsLiveObject(tex2d)) return nullptr;
    static uintptr_t lo, hi;
    if (!lo) {
        HMODULE m = nullptr;
        void* vt0 = nullptr;
        __try { vt0 = *(void**)g_dev; } __except (EXCEPTION_EXECUTE_HANDLER) { vt0 = nullptr; }
        if (!vt0 || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)vt0, &m) || !m) return nullptr;
        lo = (uintptr_t)m;
        __try {
            auto nt = (IMAGE_NT_HEADERS*)(lo + ((IMAGE_DOS_HEADER*)lo)->e_lfanew);
            hi = lo + nt->OptionalHeader.SizeOfImage;
        } __except (EXCEPTION_EXECUTE_HANDLER) { lo = hi = 0; return nullptr; }
    }
    bool ok;
    uintptr_t res = ReadU32(tex2d + ro, &ok);
    uintptr_t rhi = ok && res ? ReadU32(res + 0x14, &ok) : 0;
    uintptr_t d3d = ok && rhi ? ReadU32(rhi - 4, &ok) : 0;
    uintptr_t vt = ok && d3d ? ReadU32(d3d, &ok) : 0;
    uintptr_t qi = ok && vt >= lo && vt < hi ? ReadU32(vt, &ok) : 0;   // (IUnknown::QueryInterface, in the module too)
    if (!ok || qi < lo || qi >= hi) return nullptr;
    return SafeQueryTex9(d3d);
}

static int DxtFormatCode(D3DFORMAT f)
{
    if (f == D3DFMT_DXT1) return 1;
    if (f == D3DFMT_DXT2 || f == D3DFMT_DXT3) return 3;
    if (f == D3DFMT_DXT4 || f == D3DFMT_DXT5) return 5;
    if (f == D3DFMT_A8R8G8B8) return 32;
    if (f == D3DFMT_X8R8G8B8) return 24;
    return 0;
}

static void EncodeDxtBlock(const uint32_t px[16], int fmt, uint8_t* out)
{
    auto pack565 = [](int r, int g, int b) -> uint16_t {
        return (uint16_t)(((r * 31 + 127) / 255) << 11 | ((g * 63 + 127) / 255) << 5 | ((b * 31 + 127) / 255));
    };
    auto unpack = [](unsigned c, int o[3]) {
        o[0] = (int)((c >> 11 & 31) * 255 / 31);
        o[1] = (int)((c >> 5 & 63) * 255 / 63);
        o[2] = (int)((c & 31) * 255 / 31);
    };
    if (fmt == 3) {
        for (int i = 0; i < 8; i++) {
            int a0 = (int)((px[i * 2] >> 24 & 255) * 15 + 127) / 255;
            int a1 = (int)((px[i * 2 + 1] >> 24 & 255) * 15 + 127) / 255;
            out[i] = (uint8_t)((a0 & 15) | ((a1 & 15) << 4));
        }
    } else if (fmt == 5) {
        int aMin = 255, aMax = 0;
        for (int i = 0; i < 16; i++) {
            int a = (int)(px[i] >> 24 & 255);
            if (a < aMin) aMin = a;
            if (a > aMax) aMax = a;
        }
        out[0] = (uint8_t)aMax;
        out[1] = (uint8_t)aMin;
        int pal[8] = { aMax, aMin };
        if (aMax > aMin) {
            for (int k = 1; k < 7; k++) pal[k + 1] = ((7 - k) * aMax + k * aMin) / 7;
        } else {
            for (int k = 2; k < 8; k++) pal[k] = aMax;
        }
        uint64_t bits = 0;
        if (aMax > aMin) {
            for (int i = 0; i < 16; i++) {
                int a = (int)(px[i] >> 24 & 255), best = 0, bestD = 9999;
                for (int k = 0; k < 8; k++) {
                    int d = abs(a - pal[k]);
                    if (d < bestD) { bestD = d; best = k; }
                }
                bits |= (uint64_t)best << (3 * i);
            }
        }
        for (int k = 0; k < 6; k++) out[2 + k] = (uint8_t)(bits >> (8 * k));
    }

    int mn[3] = { 255, 255, 255 }, mx[3] = { 0, 0, 0 };
    bool anyVis = false, anyAlpha = false;
    for (int i = 0; i < 16; i++) {
        int a = (int)(px[i] >> 24 & 255);
        if (fmt == 1 && a < 128) { anyAlpha = true; continue; }
        if (fmt != 1 && a < 16) continue;
        anyVis = true;
        int c[3] = { (int)(px[i] & 255), (int)(px[i] >> 8 & 255), (int)(px[i] >> 16 & 255) };
        for (int k = 0; k < 3; k++) { if (c[k] < mn[k]) mn[k] = c[k]; if (c[k] > mx[k]) mx[k] = c[k]; }
    }
    if (!anyVis) { mn[0] = mn[1] = mn[2] = mx[0] = mx[1] = mx[2] = 0; }
    uint16_t c0 = pack565(mx[0], mx[1], mx[2]), c1 = pack565(mn[0], mn[1], mn[2]);
    if (anyAlpha) {
        if (c0 > c1) { uint16_t tmp = c0; c0 = c1; c1 = tmp; }
    } else {
        if (c0 < c1) { uint16_t tmp = c0; c0 = c1; c1 = tmp; }
        else if (c0 == c1) {
            if (c0 < 0xFFFF) c0 = (uint16_t)(c0 + 1);
            else if (c1 > 0) c1 = (uint16_t)(c1 - 1);
        }
    }
    int p[4][3];
    unpack(c0, p[0]); unpack(c1, p[1]);
    if (c0 > c1) {
        for (int k = 0; k < 3; k++) { p[2][k] = (2 * p[0][k] + p[1][k]) / 3; p[3][k] = (p[0][k] + 2 * p[1][k]) / 3; }
    } else {
        for (int k = 0; k < 3; k++) { p[2][k] = (p[0][k] + p[1][k]) / 2; p[3][k] = 0; }
    }
    const int palN = (c0 <= c1) ? 3 : 4;
    uint32_t idx = 0;
    for (int i = 0; i < 16; i++) {
        int a = (int)(px[i] >> 24 & 255);
        if (anyAlpha && a < 128) { idx |= 3u << (2 * i); continue; }
        int c[3] = { (int)(px[i] & 255), (int)(px[i] >> 8 & 255), (int)(px[i] >> 16 & 255) };
        int best = 0, bestD = 0x7FFFFFFF;
        for (int k = 0; k < palN; k++) {
            int dr = c[0] - p[k][0], dg = c[1] - p[k][1], db = c[2] - p[k][2];
            int d = dr * dr + dg * dg + db * db;
            if (d < bestD) { bestD = d; best = k; }
        }
        idx |= (uint32_t)best << (2 * i);
    }
    uint8_t* cb = (fmt == 1) ? out : out + 8;
    cb[0] = (uint8_t)(c0 & 255); cb[1] = (uint8_t)(c0 >> 8);
    cb[2] = (uint8_t)(c1 & 255); cb[3] = (uint8_t)(c1 >> 8);
    cb[4] = (uint8_t)(idx & 255); cb[5] = (uint8_t)(idx >> 8 & 255);
    cb[6] = (uint8_t)(idx >> 16 & 255); cb[7] = (uint8_t)(idx >> 24 & 255);
}

// A UTexture2D's top mip as straight RGBA, read on the game thread (it renders there): Texture.Resource (the
// FTexture2DResource) -> its TextureRHI (+0x14) -> the D3D9 texture the RHI object holds just before that pointer
// (found by debug texprobe 2026-11-18: [vtable, refs, IDirect3DTexture9*] then the RHI pointer's target). The UI icons
// are DXT5 64x64 in the managed pool, so LockRect reads them. False if anything does not look as expected.
static bool SafeCopyD3D9TexturePixels(IDirect3DTexture9* t, uint32_t* dst, int w, int h, int fmt)
{
    bool done = false;
    D3DLOCKED_RECT lr = {};
    bool locked = false;
    __try {
        if (SUCCEEDED(t->LockRect(0, &lr, nullptr, D3DLOCK_READONLY)) && lr.pBits && lr.Pitch > 0) {
            locked = true;
            const uint8_t* src = (const uint8_t*)lr.pBits;
            if (fmt <= 5) {
                const int bs = fmt == 1 ? 8 : 16;
                for (int by = 0; by < h / 4; by++)
                    for (int bx = 0; bx < w / 4; bx++) {
                        uint32_t px[16];
                        DxtBlock(src + by * lr.Pitch + bx * bs, fmt, px);
                        for (int i = 0; i < 16; i++) dst[(size_t)(by * 4 + i / 4) * w + bx * 4 + i % 4] = px[i];
                    }
            } else {
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++) {
                        uint32_t c = *(const uint32_t*)(src + y * lr.Pitch + x * 4);   // (A R G B from the high byte)
                        uint32_t A = fmt == 32 ? c >> 24 : 255;
                        dst[(size_t)y * w + x] = (c >> 16 & 255) | (c & 0xFF00) | (c & 255) << 16 | A << 24;
                    }
            }
            done = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        done = false;
    }
    if (locked) {
        __try { t->UnlockRect(0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return done;
}

bool GameTexturePixels(uintptr_t tex2d, std::vector<uint32_t>& rgba, int& w, int& h)
{
    IDirect3DTexture9* t = GameD3D9Texture(tex2d);
    if (!t) return false;
    D3DSURFACE_DESC d = {};
    bool descOk = false;
    __try { descOk = SUCCEEDED(t->GetLevelDesc(0, &d)); } __except (EXCEPTION_EXECUTE_HANDLER) { descOk = false; }
    bool done = false;
    if (descOk && d.Width >= 4 && d.Height >= 4 && d.Width <= 1024 && d.Height <= 1024) {
        const int fmt = DxtFormatCode(d.Format);
        if (fmt) {
            w = (int)d.Width; h = (int)d.Height;
            rgba.assign((size_t)w * h, 0);
            done = SafeCopyD3D9TexturePixels(t, rgba.data(), w, h, fmt);
        }
    }
    __try { t->Release(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return done;
}

static bool WriteTextureAllMips(IDirect3DTexture9* dst, int fmt, int levels, const uint32_t* rgba, int w, int h)
{
    std::vector<uint32_t> cur(rgba, rgba + (size_t)w * h), nxt;
    int mw = w, mh = h;
    for (int lvl = 0; lvl < levels; lvl++) {
        D3DLOCKED_RECT lr = {};
        if (FAILED(dst->LockRect((UINT)lvl, &lr, nullptr, 0))) return false;
        uint8_t* pBits = (uint8_t*)lr.pBits;
        if (fmt <= 5) {
            const int bs = fmt == 1 ? 8 : 16;
            const int bw = (mw + 3) / 4, bh = (mh + 3) / 4;
            for (int by = 0; by < bh; by++) {
                for (int bx = 0; bx < bw; bx++) {
                    uint32_t px[16];
                    for (int i = 0; i < 16; i++) {
                        int sx = bx * 4 + (i % 4), sy = by * 4 + (i / 4);
                        if (sx >= mw) sx = mw - 1;
                        if (sy >= mh) sy = mh - 1;
                        px[i] = cur[(size_t)sy * mw + sx];
                    }
                    EncodeDxtBlock(px, fmt, pBits + by * lr.Pitch + bx * bs);
                }
            }
        } else {
            for (int y = 0; y < mh; y++) {
                uint32_t* row = (uint32_t*)(pBits + y * lr.Pitch);
                for (int x = 0; x < mw; x++) {
                    uint32_t c = cur[(size_t)y * mw + x];
                    uint32_t R = c & 255, G = (c >> 8) & 255, B = (c >> 16) & 255, A = fmt == 32 ? (c >> 24 & 255) : 255;
                    row[x] = B | (G << 8) | (R << 16) | (A << 24);
                }
            }
        }
        dst->UnlockRect((UINT)lvl);
        if (lvl + 1 >= levels) break;
        int nw = mw > 1 ? mw / 2 : 1, nh = mh > 1 ? mh / 2 : 1;
        nxt.assign((size_t)nw * nh, 0);
        for (int y = 0; y < nh; y++) {
            int y0 = y * 2, y1 = (y0 + 1 < mh) ? y0 + 1 : y0;
            for (int x = 0; x < nw; x++) {
                int x0 = x * 2, x1 = (x0 + 1 < mw) ? x0 + 1 : x0;
                uint32_t p00 = cur[(size_t)y0 * mw + x0], p10 = cur[(size_t)y0 * mw + x1];
                uint32_t p01 = cur[(size_t)y1 * mw + x0], p11 = cur[(size_t)y1 * mw + x1];
                uint32_t r = ((p00 & 255) + (p10 & 255) + (p01 & 255) + (p11 & 255) + 2) >> 2;
                uint32_t g = (((p00 >> 8) & 255) + ((p10 >> 8) & 255) + ((p01 >> 8) & 255) + ((p11 >> 8) & 255) + 2) >> 2;
                uint32_t b = (((p00 >> 16) & 255) + ((p10 >> 16) & 255) + ((p01 >> 16) & 255) + ((p11 >> 16) & 255) + 2) >> 2;
                uint32_t a = (((p00 >> 24) & 255) + ((p10 >> 24) & 255) + ((p01 >> 24) & 255) + ((p11 >> 24) & 255) + 2) >> 2;
                nxt[(size_t)y * nw + x] = r | (g << 8) | (b << 16) | (a << 24);
            }
        }
        cur.swap(nxt);
        mw = nw; mh = nh;
    }
    return true;
}

static bool SafeTexDescAndLevels(IDirect3DTexture9* t, D3DSURFACE_DESC& d, int& levels)
{
    __try {
        if (FAILED(t->GetLevelDesc(0, &d))) return false;
        levels = (int)t->GetLevelCount();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SafeCreateAndUpdateSysTex(IDirect3DTexture9* t, const D3DSURFACE_DESC& d, int fmt, int levels,
                                      const uint32_t* rgba, int w, int h)
{
    IDirect3DTexture9* sys = nullptr;
    bool ok = false;
    __try {
        if (SUCCEEDED(g_dev->CreateTexture(d.Width, d.Height, (UINT)levels, 0, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && sys) {
            if (WriteTextureAllMips(sys, fmt, levels, rgba, w, h) && SUCCEEDED(g_dev->UpdateTexture(sys, t)))
                ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (sys) {
        __try { sys->Release(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ok;
}

static void SafeReleaseTex9(IDirect3DTexture9* t)
{
    if (!t) return;
    __try { t->Release(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool GameTextureWriteRGBA(uintptr_t tex2d, const uint32_t* rgba, int w, int h)
{
    if (!rgba || w <= 0 || h <= 0) return false;
    IDirect3DTexture9* t = GameD3D9Texture(tex2d);
    if (!t) return false;
    D3DSURFACE_DESC d = {};
    bool done = false;
    int levels = 0;
    if (SafeTexDescAndLevels(t, d, levels) && (int)d.Width == w && (int)d.Height == h) {
        const int fmt = DxtFormatCode(d.Format);
        if (fmt && levels > 0) {
            if (d.Pool == D3DPOOL_MANAGED || d.Pool == D3DPOOL_SYSTEMMEM) {
                __try {
                    done = WriteTextureAllMips(t, fmt, levels, rgba, w, h);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    done = false;
                }
            } else {
                done = SafeCreateAndUpdateSysTex(t, d, fmt, levels, rgba, w, h);
            }
        }
    }
    SafeReleaseTex9(t);
    return done;
}
