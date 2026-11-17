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

// A UTexture2D's top mip as straight RGBA, read on the game thread (it renders there): Texture.Resource (the
// FTexture2DResource) -> its TextureRHI (+0x14) -> the D3D9 texture the RHI object holds just before that pointer
// (found by debug texprobe 2026-11-18: [vtable, refs, IDirect3DTexture9*] then the RHI pointer's target). The UI icons
// are DXT5 64x64 in the managed pool, so LockRect reads them. False if anything does not look as expected.
bool GameTexturePixels(uintptr_t tex2d, std::vector<uint32_t>& rgba, int& w, int& h)
{
    static const int ro = PropOffset("Engine.Texture.Resource");
    if (ro <= 0 || !g_dev || !tex2d) return false;
    static uintptr_t lo, hi;
    if (!lo) {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR) * (void**)g_dev, &m) || !m) return false;
        lo = (uintptr_t)m;
        auto nt = (IMAGE_NT_HEADERS*)(lo + ((IMAGE_DOS_HEADER*)lo)->e_lfanew);
        hi = lo + nt->OptionalHeader.SizeOfImage;
    }
    bool ok;
    uintptr_t res = ReadU32(tex2d + ro, &ok);
    uintptr_t rhi = ok && res ? ReadU32(res + 0x14, &ok) : 0;
    uintptr_t d3d = ok && rhi ? ReadU32(rhi - 4, &ok) : 0;
    uintptr_t vt = ok && d3d ? ReadU32(d3d, &ok) : 0;
    uintptr_t qi = ok && vt >= lo && vt < hi ? ReadU32(vt, &ok) : 0;   // (IUnknown::QueryInterface, in the module too)
    if (!ok || qi < lo || qi >= hi) return false;
    IDirect3DTexture9* t = nullptr;
    if (FAILED(((IUnknown*)d3d)->QueryInterface(__uuidof(IDirect3DTexture9), (void**)&t)) || !t) return false;
    D3DSURFACE_DESC d = {};
    bool done = false;
    if (SUCCEEDED(t->GetLevelDesc(0, &d)) && d.Width >= 4 && d.Height >= 4 && d.Width <= 1024 && d.Height <= 1024) {
        const int fmt = d.Format == D3DFMT_DXT1 ? 1 : d.Format == D3DFMT_DXT2 || d.Format == D3DFMT_DXT3 ? 3 :
                        d.Format == D3DFMT_DXT4 || d.Format == D3DFMT_DXT5 ? 5 :
                        d.Format == D3DFMT_A8R8G8B8 ? 32 : d.Format == D3DFMT_X8R8G8B8 ? 24 : 0;
        D3DLOCKED_RECT lr = {};
        if (fmt && SUCCEEDED(t->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) {
            w = (int)d.Width; h = (int)d.Height;
            rgba.assign((size_t)w * h, 0);
            const uint8_t* src = (const uint8_t*)lr.pBits;
            if (fmt <= 5) {
                const int bs = fmt == 1 ? 8 : 16;
                for (int by = 0; by < h / 4; by++)
                    for (int bx = 0; bx < w / 4; bx++) {
                        uint32_t px[16];
                        DxtBlock(src + by * lr.Pitch + bx * bs, fmt, px);
                        for (int i = 0; i < 16; i++) rgba[(size_t)(by * 4 + i / 4) * w + bx * 4 + i % 4] = px[i];
                    }
            } else {
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++) {
                        uint32_t c = *(const uint32_t*)(src + y * lr.Pitch + x * 4);   // (A R G B from the high byte)
                        uint32_t A = fmt == 32 ? c >> 24 : 255;
                        rgba[(size_t)y * w + x] = (c >> 16 & 255) | (c & 0xFF00) | (c & 255) << 16 | A << 24;
                    }
            }
            t->UnlockRect(0);
            done = true;
        }
    }
    t->Release();
    return done;
}
