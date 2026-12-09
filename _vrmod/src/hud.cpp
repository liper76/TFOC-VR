// HUD split (port of TWFC-VR's HUD panel): in stereo gameplay the game's HUD is not painted into the eyes.
// TFOC draws its Scaleform HUD inside the viewport drawing, after the scene: the GFx renderer binds the frame's target
// through the RHI's SetRenderTarget (exe+0x619600) called from exe+0x1FB674's function, and the HUD's draws follow.
// For that one bind the D3D9 render target is swapped for a transparent texture of ours, until the next
// SetRenderTarget call or the present; vr.cpp shows the texture on a floating panel.
// dgVoodoo turns D3D9 calls into D3D11 ones later (at the latest before the present), so the redirect is done on the D3D9
// device. The D3D11 texture dgVoodoo creates for our D3D9 texture is caught in ID3D11Device::CreateTexture2D while
// the D3D9 texture is created, and handed to vr.cpp at the right eye's present.
// gfx.cpp draws the HUD movie in passes (HudSetLayer): the markers into the eye image (the frame's target), the rest
// into the panel layer, the crosshair into a reticle layer of its own (the VR reticle).
#include "common.h"
#include "sdk_render.h"
#include <d3d9.h>
#include <d3d11.h>
#include "MinHook.h"
#include <intrin.h>
#include <stdio.h>
#include <vector>
#include <algorithm>
#include <mutex>
#include <atomic>
#include <math.h>

typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateTex2D)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*,
                                                     ID3D11Texture2D**);
static PFN_CreateTex2D g_oCreateTex2D;

bool UIMenuCapturesInput();
bool CameraHeldPair();
bool CustomCharIsActive();
bool CameraLiveMenuRoomActive();

static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_imm;
static std::atomic<bool> g_catch{ false };          // our D3D9 texture is being created: catch dgVoodoo's D3D11 texture
static std::atomic<DWORD> g_catchTid{ 0 };
static std::vector<ID3D11Texture2D*> g_caught;
static std::mutex g_catchMu;
static UINT g_frameRTW = 0, g_frameRTH = 0;

struct Layer {
    IDirect3DTexture9* tex9;           // our layer on the D3D9 side
    IDirect3DSurface9* surf9;
    UINT w, h;
    ID3D11Texture2D* tex11;            // its D3D11 texture (dgVoodoo's)
    ID3D11ShaderResourceView* srv;
    bool cleared;                      // cleared in this eye's drawing
    long draws;                        // drawn into in the right eye's drawing
    int fails;
};
static Layer g_layer[3];               // the panel's, the reticle's, the subtitles'
static Layer& g_panel = g_layer[0];
static ID3D11ShaderResourceView* g_reticleOut;   // the reticle layer of the pair just drawn (or null)
static ID3D11ShaderResourceView* g_subtitleOut;  // the subtitles' layer of the pair just drawn (or null)
volatile long g_hudSave;               // debug "hudsave": the next HUD layers saved as hud_panel.bmp, hud_reticle.bmp
volatile long g_hudWatch;              // debug "hudwatch <n>": the panel (hud_w) and the reticle layer (hud_r) saved every 30 pairs as hud_w<k>.bmp, n times

static HRESULT STDMETHODCALLTYPE HCreateTex2D(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init,
                                              ID3D11Texture2D** out)
{
    HRESULT hr = g_oCreateTex2D(d, desc, init, out);
    if (g_catch.load(std::memory_order_acquire) && GetCurrentThreadId() == g_catchTid.load(std::memory_order_relaxed) &&
        SUCCEEDED(hr) && out && *out) {
        std::lock_guard<std::mutex> lk(g_catchMu);
        (*out)->AddRef();
        g_caught.push_back(*out);
    }
    return hr;
}

static void FreeLayer(Layer& L)
{
    if (L.srv) { L.srv->Release(); L.srv = nullptr; }
    if (L.tex11) { L.tex11->Release(); L.tex11 = nullptr; }
    if (L.surf9) { L.surf9->Release(); L.surf9 = nullptr; }
    if (L.tex9) { L.tex9->Release(); L.tex9 = nullptr; }
    L.w = L.h = 0;
    L.draws = 0;
    L.cleared = false;
    L.fails = 0;
}

static bool IsOurs(IDirect3DSurface9* s) { return s && (s == g_layer[0].surf9 || s == g_layer[1].surf9 || s == g_layer[2].surf9); }

// Our D3D9 render target texture of the scene target's size, and the D3D11 texture behind it.
static bool EnsureLayer(Layer& L, IDirect3DDevice9* dev, UINT w, UINT h)
{
    if (L.surf9 && L.w == w && L.h == h) return L.srv != nullptr;
    if (L.fails > 3) return false;
    FreeLayer(L);
    {
        std::lock_guard<std::mutex> lk(g_catchMu);
        for (auto t : g_caught) t->Release();
        g_caught.clear();
    }
    g_catchTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    g_catch.store(true, std::memory_order_release);
    HRESULT hr = dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &L.tex9, nullptr);
    if (SUCCEEDED(hr)) hr = L.tex9->GetSurfaceLevel(0, &L.surf9);
    // (a clear makes dgVoodoo realise the texture if it creates it lazily)
    IDirect3DSurface9* old = nullptr;
    if (SUCCEEDED(hr)) hr = dev->GetRenderTarget(0, &old);
    if (SUCCEEDED(hr)) {
        D3DVIEWPORT9 vp;
        dev->GetViewport(&vp);
        dev->SetRenderTarget(0, L.surf9);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        dev->SetRenderTarget(0, old);
        dev->SetViewport(&vp);
        old->Release();
        D3D9Flush();
    }
    g_catch.store(false, std::memory_order_release);
    L.w = w;
    L.h = h;
    std::vector<ID3D11Texture2D*> caught;
    {
        std::lock_guard<std::mutex> lk(g_catchMu);
        caught.swap(g_caught);
    }
    for (auto t : caught) {
        D3D11_TEXTURE2D_DESC d;
        t->GetDesc(&d);
        Log("hud: dgVoodoo texture %ux%u fmt %u bind %X", d.Width, d.Height, (unsigned)d.Format, d.BindFlags);
        if (!L.tex11 && d.Width == w && d.Height == h && (d.BindFlags & D3D11_BIND_RENDER_TARGET) &&
            (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) &&
            (d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
             d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM)) {
            L.tex11 = t;
            L.tex11->AddRef();
        }
        t->Release();
    }
    if (L.tex11) {
        D3D11_TEXTURE2D_DESC d;
        L.tex11->GetDesc(&d);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = d.Format;
        if (d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(g_dev->CreateShaderResourceView(L.tex11, &sd, &L.srv))) L.srv = nullptr;
    }
    if (FAILED(hr) || !L.srv) {
        Log("hud: layer %d %ux%u FAILED (hr %08lX, d3d11 texture %p)", (int)(&L - g_layer), w, h, (unsigned long)hr, L.tex11);
        L.fails++;
        FreeLayer(L);
        return false;
    }
    Log("hud: layer %d %ux%u (d3d9 %p, d3d11 %p)", (int)(&L - g_layer), w, h, L.surf9, L.tex11);
    return true;
}

// ---- FD3D9DynamicRHI::SetRenderTarget (exe+0x619600, __thiscall: colour and depth surface refs; ret 8) ----
// It unbinds the textures and binds a render target: the argument's or, with none, the default one (this+0x10: the
// frame's target), then the full viewport. this+0xC is the D3D9 device. The whole frame's drawing goes through it;
// only the HUD's and the subtitles' binds of the frame's target (see below) are redirected to our layer.
static const uintptr_t kSetRTRva = 0x619600;
typedef void(__fastcall* SetRTFn)(void* self, void* edx, void* rt, void* depth);
static SetRTFn g_origSetRT;

static IDirect3DSurface9* g_frameRT;   // the frame's target our layer replaced (restored before the present)

// ---- the layers' alpha: true coverage ----
// The HUD's draws blend with one blend for colour and alpha: SRCALPHA/INVSRCALPHA leaves a*a in alpha, the filters'
// cached bitmaps (glows, shadows: premultiplied, ONE/INVSRCALPHA) leave a. No one curve takes both back: sqrt (as
// before) made the faint ends of the glows' quads look like dark boxes around the HUD's parts. While a layer of ours
// is the target, alpha blends on its own: ONE/INVSRCALPHA after normal and premultiplied draws (the coverage "over"
// leaves), kept for additive ones and the rest; the game's own separate-alpha states are held back and given back
// when the target changes.
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetRS9)(IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD);
static PFN_SetRS9 g_oSetRS9;
static bool g_onLayer;
static DWORD g_rsDst = D3DBLEND_INVSRCALPHA;   // the colour's DESTBLEND as the game set it
static DWORD g_rsKept[4];                       // the game's: SEPARATEALPHABLENDENABLE, SRCBLENDALPHA, DESTBLENDALPHA, BLENDOPALPHA
static const D3DRENDERSTATETYPE kRsAlpha[4] = { D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA, D3DRS_DESTBLENDALPHA,
                                                D3DRS_BLENDOPALPHA };

static int g_lastOver = -1;
static void ApplyLayerAlpha(IDirect3DDevice9* dev, bool force = false)
{
    int over = (g_rsDst == D3DBLEND_INVSRCALPHA) ? 1 : 0;
    if (force) {
        g_oSetRS9(dev, D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
        g_oSetRS9(dev, D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
    }
    if (force || over != g_lastOver) {
        g_lastOver = over;
        g_oSetRS9(dev, D3DRS_SRCBLENDALPHA, over ? D3DBLEND_ONE : D3DBLEND_ZERO);
        g_oSetRS9(dev, D3DRS_DESTBLENDALPHA, over ? D3DBLEND_INVSRCALPHA : D3DBLEND_ONE);
    }
}

static void LayerAlphaOn(IDirect3DDevice9* dev)
{
    if (!g_oSetRS9 || !dev) return;
    bool newlyOn = !g_onLayer;
    if (newlyOn) {
        static const DWORD def[4] = { FALSE, D3DBLEND_ONE, D3DBLEND_ZERO, D3DBLENDOP_ADD };
        for (int i = 0; i < 4; i++)
            if (FAILED(dev->GetRenderState(kRsAlpha[i], &g_rsKept[i]))) g_rsKept[i] = def[i];
        if (FAILED(dev->GetRenderState(D3DRS_DESTBLEND, &g_rsDst))) g_rsDst = D3DBLEND_INVSRCALPHA;
        g_onLayer = true;
    }
    ApplyLayerAlpha(dev, newlyOn);
}

static void LayerAlphaOff(IDirect3DDevice9* dev)
{
    if (!g_onLayer) return;
    g_onLayer = false;
    g_lastOver = -1;
    if (!g_oSetRS9 || !dev) return;
    for (int i = 0; i < 4; i++) g_oSetRS9(dev, kRsAlpha[i], g_rsKept[i]);
}

static HRESULT STDMETHODCALLTYPE HSetRS9(IDirect3DDevice9* d, D3DRENDERSTATETYPE st, DWORD v)
{
    if (!g_onLayer) return g_oSetRS9(d, st, v);
    for (int i = 0; i < 4; i++)
        if (st == kRsAlpha[i]) { g_rsKept[i] = v; return D3D_OK; }   // held back: ours stay until the target changes
    HRESULT hr = g_oSetRS9(d, st, v);
    if (st == D3DRS_DESTBLEND && v != g_rsDst) {
        g_rsDst = v;
        ApplyLayerAlpha(d);
    }
    return hr;
}

static void UnbindLayer(IDirect3DDevice9* dev)
{
    LayerAlphaOff(dev);
    if (!g_frameRT) return;
    IDirect3DSurface9* cur = nullptr;
    if (SUCCEEDED(dev->GetRenderTarget(0, &cur)) && cur) {
        if (IsOurs(cur)) {
            D3DVIEWPORT9 vp;
            dev->GetViewport(&vp);
            dev->SetRenderTarget(0, g_frameRT);
            dev->SetViewport(&vp);
        }
        cur->Release();
    }
    g_frameRT->Release();
    g_frameRT = nullptr;
}

// dgVoodoo stops presenting while a texture of ours is the bound target, and a reset needs our D3DPOOL_DEFAULT texture gone
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present9)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Reset9)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_EndScene9)(IDirect3DDevice9*);
static PFN_Present9 g_oPresent9;
static PFN_Reset9 g_oReset9;
static PFN_EndScene9 g_oEndScene9;
static std::atomic<bool> g_sdkDrewThisFrame{ false };

static HRESULT STDMETHODCALLTYPE HEndScene9(IDirect3DDevice9* d)
{
    if (d && !g_cfg.vrEnabled && !g_sdkDrewThisFrame.load(std::memory_order_relaxed)) {
        IDirect3DSurface9* curRT = nullptr;
        D3DSURFACE_DESC cd = {};
        const bool gotRT = SUCCEEDED(d->GetRenderTarget(0, &curRT)) && curRT && SUCCEEDED(curRT->GetDesc(&cd));
        if (curRT) curRT->Release();
        if (gotRT && cd.Width >= 640 && cd.Height >= 480) {
            g_sdkDrewThisFrame.store(true, std::memory_order_relaxed);
            SdkRenderWorld3D(d);
        }
    }
    return g_oEndScene9(d);
}

static HRESULT STDMETHODCALLTYPE HPresent9(IDirect3DDevice9* d, const RECT* a, const RECT* b, HWND w, const RGNDATA* r)
{
    g_sdkDrewThisFrame.store(false, std::memory_order_relaxed);
    UnbindLayer(d);
    return g_oPresent9(d, a, b, w, r);
}

static HRESULT STDMETHODCALLTYPE HReset9(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* pp)
{
    g_sdkDrewThisFrame.store(false, std::memory_order_relaxed);
    UnbindLayer(d);
    g_onLayer = false;
    D3D9BeforeReset();
    g_reticleOut = nullptr;
    g_subtitleOut = nullptr;
    FreeLayer(g_layer[0]);
    FreeLayer(g_layer[1]);
    FreeLayer(g_layer[2]);
    if (pp && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0) {
        pp->Windowed = TRUE;
        pp->FullScreen_RefreshRateInHz = 0;
        if (pp->BackBufferWidth == 0) pp->BackBufferWidth = g_cfg.renderWidth;
        if (pp->BackBufferHeight == 0) pp->BackBufferHeight = g_cfg.renderHeight;
    }
    Log("hud: D3D9 reset, layers freed");
    HRESULT hr = g_oReset9(d, pp);
    if (SUCCEEDED(hr)) D3D9AfterReset();
    return hr;
}

static void HookDevice9(IDirect3DDevice9* dev);
void HudEnsureResetHook(void* dev9)
{
    if (dev9) HookDevice9((IDirect3DDevice9*)dev9);
}

static void HookDevice9(IDirect3DDevice9* dev)
{
    static IDirect3DDevice9* hooked;
    if (hooked) return;
    hooked = dev;
    void** vt = *(void***)dev;
    MH_CreateHook(vt[17], (void*)HPresent9, (void**)&g_oPresent9);   // IDirect3DDevice9::Present
    MH_CreateHook(vt[16], (void*)HReset9, (void**)&g_oReset9);       // IDirect3DDevice9::Reset
    MH_CreateHook(vt[42], (void*)HEndScene9, (void**)&g_oEndScene9); // IDirect3DDevice9::EndScene
    MH_CreateHook(vt[57], (void*)HSetRS9, (void**)&g_oSetRS9);       // IDirect3DDevice9::SetRenderState
    MH_EnableHook(vt[17]);
    MH_EnableHook(vt[16]);
    MH_EnableHook(vt[42]);
    if (MH_EnableHook(vt[57]) != MH_OK) g_oSetRS9 = nullptr;
    Log("hud: SetRenderState %s: the layers' alpha %s", g_oSetRS9 ? "hooked" : "NOT hooked",
        g_oSetRS9 ? "blends on its own" : "stays a*a");
}

static size_t SafeStackDwords(const void* sp, size_t maxDwords)
{
    const NT_TIB* tib = (const NT_TIB*)NtCurrentTeb();
    const uintptr_t cur = (uintptr_t)sp;
    const uintptr_t top = tib ? (uintptr_t)tib->StackBase : 0;
    if (!top || cur >= top) return 0;
    const size_t avail = (top - cur) / sizeof(uintptr_t);
    return avail < maxDwords ? avail : maxDwords;
}

// Is one of the exe's return addresses (rva) on the stack just above this frame?
static bool CalledFrom(const void* sp, uintptr_t rva)
{
    static uintptr_t s_exe = (uintptr_t)GetModuleHandleW(nullptr);
    uintptr_t want = s_exe + rva;
    const uintptr_t* p = (const uintptr_t*)sp;
    const size_t n = SafeStackDwords(sp, 0xC0);
    for (size_t k = 0; k < n; k++)
        if (p[k] == want) return true;
    return false;
}

// the HUD's draw call (in the viewport client's drawing after the scene) - see the top of the file
static const uintptr_t kHudBindCallerRva = 0x1FB674;
// The canvas flush right after the HUD (exe+169E2A calls the canvas's render target set, exe+10B0E0): the engine's
// canvas text - the subtitles, the chapter titles - is drawn there, into the eye image before; it goes to the panel
// too, on a layer of their own (vr.cpp scales it up onto the panel: [HUD] SubtitleScale). (The frame's other canvas flushes, before the HUD and at exe+405E29, stay in the eyes; no fade was seen in
// this one.)
static const uintptr_t kSubtitleBindCallerRva = 0x169E2F;

volatile long g_rtTrace;   // debug "rttrace <n>": the next n SetRenderTarget calls logged with their callers

static void TraceSetRT(void* self, void* rt, const void* sp)
{
    char b[256];
    int len = sprintf_s(b, "hud: rt eye %d %s:", VRDrawEye(),
                        !rt ? "default" : (uint8_t*)rt - 0xC == *(void**)((uint8_t*)self + 0x10) ? "frame" : "other");
    uintptr_t lo = (uintptr_t)GetModuleHandleW(nullptr);
    const uintptr_t* p = (const uintptr_t*)sp;
    const size_t n = SafeStackDwords(sp, 0x100);
    for (size_t k = 0, m = 0; k < n && m < 8 && len < 240; k++)
        if (p[k] > lo + 0x1000 && p[k] < lo + 0xF61000) { len += sprintf_s(b + len, sizeof b - len, " %X", (unsigned)(p[k] - lo)); m++; }
    Log("%s", b);
}

static void __fastcall HookSetRT(void* self, void* edx, void* rt, void* depth)
{
    bool trace = g_rtTrace > 0;
    if (trace) { g_rtTrace--; TraceSetRT(self, rt, _AddressOfReturnAddress()); }
    if (g_frameRT) { g_frameRT->Release(); g_frameRT = nullptr; }   // the HUD's drawing ended: the call binds another target
    LayerAlphaOff(D3D9Device());
    g_origSetRT(self, edx, rt, depth);
    int eye = VRDrawEye();
    IDirect3DDevice9* dev = D3D9Device();
    const bool sdkActive = dev && SdkHasActiveRenderInstances();
    if (sdkActive && depth != nullptr) {
        IDirect3DSurface9* sRT = nullptr;
        IDirect3DSurface9* sDS = nullptr;
        if (SUCCEEDED(dev->GetRenderTarget(0, &sRT)) && sRT) {
            if (SUCCEEDED(dev->GetDepthStencilSurface(&sDS)) && sDS) {
                SdkRenderNoteSceneSurfaces(sRT, sDS);
                sDS->Release();
            }
            sRT->Release();
        }
    }
    if (trace && dev) {   // the target's size: which of the game's targets it is
        IDirect3DSurface9* s = nullptr;
        D3DSURFACE_DESC d = {};
        if (SUCCEEDED(dev->GetRenderTarget(0, &s)) && s) { s->GetDesc(&d); s->Release(); }
        Log("hud: rt -> %ux%u fmt %d", d.Width, d.Height, (int)d.Format);
    }
    void* target = rt ? (uint8_t*)rt - 0xC : nullptr;
    const bool isFrameTarget = (!target || target == *(void**)((uint8_t*)self + 0x10));
    if (!isFrameTarget) return;
    const bool menuNeedsLayer = UIMenuCapturesInput() || CameraHeldPair() || CustomCharIsActive() || CameraLiveMenuRoomActive();
    const bool wantHudLayer = g_cfg.vrHud || menuNeedsLayer;
    bool isHudBind = false, isSubBind = false;
    if ((sdkActive && g_cfg.vrEnabled) || (wantHudLayer && g_dev && dev && eye >= 0)) {
        static const uintptr_t s_lo = (uintptr_t)GetModuleHandleW(nullptr);
        const uintptr_t* sp = (const uintptr_t*)_AddressOfReturnAddress();
        const size_t n = SafeStackDwords(sp, 192);
        const uintptr_t hudAddr = s_lo + kHudBindCallerRva;
        const uintptr_t subAddr = s_lo + kSubtitleBindCallerRva;
        for (size_t k = 0; k < n; ++k) {
            if (sp[k] == hudAddr) { isHudBind = true; break; }
            if (sp[k] == subAddr) { isSubBind = true; break; }
        }
    }
    if (sdkActive && g_cfg.vrEnabled && isHudBind) {
        SdkRenderWorld3D(dev);
    }
    if (!wantHudLayer || !g_dev || !dev || eye < 0) return;
    if (!isSubBind && !isHudBind) return;   // not the HUD's or the subtitles' bind
    if (isSubBind && g_cfg.stereoPerFrame && eye == 0) return;   // eye 1 renders subtitles; skip redundant eye-0 clear/draw
    Layer& L = isSubBind ? g_layer[2] : g_panel;
    IDirect3DSurface9* cur = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &cur)) || !cur) return;
    D3DSURFACE_DESC cd;
    cur->GetDesc(&cd);
    HookDevice9(dev);
    if (IsOurs(cur) || !EnsureLayer(L, dev, cd.Width, cd.Height)) { cur->Release(); return; }
    g_frameRT = cur;   // (its reference kept)
    g_frameRTW = cd.Width;
    g_frameRTH = cd.Height;
    D3DVIEWPORT9 vp;
    dev->GetViewport(&vp);
    dev->SetRenderTarget(0, L.surf9);
    LayerAlphaOn(dev);
    if (!L.cleared) {   // once in each eye's drawing: both eyes draw the HUD into it, the right eye's is shown
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        L.cleared = true;
    }
    dev->SetViewport(&vp);
    static int dbg;
    if (dbg < 3) { dbg++; Log("hud: eye %d: layer bound for the %s (vp %lu %lu %lux%lu)", eye, isSubBind ? "subtitles" : "HUD", vp.X, vp.Y, vp.Width, vp.Height); }
    if (eye == 1 || !g_cfg.stereoPerFrame) L.draws++;
}

// gfx.cpp, in the HUD movie's drawing: the HUD's drawing goes to our layers just now
bool HudSplitActive() { return g_frameRT != nullptr; }

// vr.cpp's panel shader: the layers' alpha is their coverage (blended on its own, see above), not a*a
bool HudTrueAlpha() { return g_oSetRS9 != nullptr; }

// gfx.cpp: where the coming draws of the HUD's drawing go - kHudEyes: the eye image, kHudPanel, kHudReticle
void HudSetLayer(int layer)
{
    IDirect3DDevice9* dev = D3D9Device();
    if (!g_frameRT || !dev) return;
    IDirect3DSurface9* to = g_frameRT;
    Layer* L = layer == kHudPanel ? &g_layer[0] : layer == kHudReticle ? &g_layer[1] : nullptr;
    if (L) {
        if (!EnsureLayer(*L, dev, g_frameRTW, g_frameRTH)) return;
        to = L->surf9;
    }
    D3DVIEWPORT9 vp;
    dev->GetViewport(&vp);
    dev->SetRenderTarget(0, to);
    if (L) LayerAlphaOn(dev);
    else LayerAlphaOff(dev);
    if (L && !L->cleared) {
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        L->cleared = true;
    }
    dev->SetViewport(&vp);
    if (L && L != &g_panel && (VRDrawEye() == 1 || !g_cfg.stereoPerFrame)) L->draws++;
}

void HudInstallSetRtHook()
{
    static bool rtDone = false;
    if (rtDone) return;
    rtDone = true;
    // sub esp, 0x20; mov eax, [__security_cookie]
    static const uint8_t sig[] = { 0x83, 0xEC, 0x20, 0xA1 };
    uint8_t* fn = (uint8_t*)GetModuleHandleW(nullptr) + kSetRTRva;
    bool ok = !memcmp(fn, sig, sizeof sig) && MH_CreateHook(fn, (void*)HookSetRT, (void**)&g_origSetRT) == MH_OK &&
              MH_EnableHook(fn) == MH_OK;
    Log("hud: GFx SetRenderTarget %p %s", fn, ok ? "hooked" : "NOT FOUND - HUD/3D world overlay inactive");
}

void HudInstall(ID3D11Device* dev)
{
    HudInstallSetRtHook();
    static bool done;
    if (done || !g_cfg.vrHud) return;
    done = true;
    g_dev = dev;
    dev->AddRef();
    dev->GetImmediateContext(&g_imm);
    void** vt = *(void***)dev;
    MH_CreateHook(vt[5], (void*)HCreateTex2D, (void**)&g_oCreateTex2D);   // ID3D11Device::CreateTexture2D
    MH_EnableHook(vt[5]);
}

// debug "hudsave": the layer drawn over grey, as the panel's shader takes its coverage
static void SaveLayer(ID3D11Texture2D* tex, const wchar_t* name)
{
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return;
    g_imm->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_imm->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        UINT row = (d.Width * 3 + 3) & ~3u;
        std::vector<uint8_t> px((size_t)row * d.Height);
        for (UINT y = 0; y < d.Height; y++) {
            const uint8_t* s = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
            uint8_t* o = &px[(size_t)(d.Height - 1 - y) * row];   // (bottom-up)
            for (UINT x = 0; x < d.Width; x++, s += 4, o += 3) {
                float r = s[bgra ? 2 : 0] / 255.0f, g = s[1] / 255.0f, b = s[bgra ? 0 : 2] / 255.0f;
                float a0 = HudTrueAlpha() ? s[3] / 255.0f : sqrtf(s[3] / 255.0f);
                float a = std::min(1.0f, std::max(a0, std::max(r, std::max(g, b))));
                float bg = 0.3f * (1.0f - a);
                o[0] = (uint8_t)(std::min(1.0f, b + bg) * 255);
                o[1] = (uint8_t)(std::min(1.0f, g + bg) * 255);
                o[2] = (uint8_t)(std::min(1.0f, r + bg) * 255);
            }
        }
        {   // the raw layer too (BGRA rows after width, height): its coverage as drawn
            FILE* rf = nullptr;
            if (!_wfopen_s(&rf, (ModDir() + name + L".raw").c_str(), L"wb") && rf) {
                fwrite(&d.Width, 4, 1, rf);
                fwrite(&d.Height, 4, 1, rf);
                for (UINT y = 0; y < d.Height; y++) fwrite((const uint8_t*)m.pData + (size_t)y * m.RowPitch, 4, d.Width, rf);
                fclose(rf);
            }
        }
        g_imm->Unmap(st, 0);
        BITMAPFILEHEADER fh = { 0x4D42, (DWORD)(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + px.size()), 0, 0,
                                sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) };
        BITMAPINFOHEADER ih = { sizeof(BITMAPINFOHEADER), (LONG)d.Width, (LONG)d.Height, 1, 24, BI_RGB };
        FILE* f = nullptr;
        if (!_wfopen_s(&f, (ModDir() + name).c_str(), L"wb") && f) {
            fwrite(&fh, sizeof fh, 1, f);
            fwrite(&ih, sizeof ih, 1, f);
            fwrite(px.data(), 1, px.size(), f);
            fclose(f);
        }
    }
    st->Release();
}

// vr.cpp, at each present: the HUD layer of the pair just drawn (null: no HUD was drawn into it). The left eye's present
// gets null and leaves the state for the right eye's, which hands the layer out and starts the next pair.
ID3D11ShaderResourceView* HudEndFrame(UINT, UINT)
{
    g_layer[0].cleared = g_layer[1].cleared = g_layer[2].cleared = false;
    if (g_cfg.stereoPerFrame && VRDrawEye() == 0) return nullptr;   // (AFR: one eye a frame, every present takes the layer)
    ID3D11ShaderResourceView* out = g_panel.draws ? g_panel.srv : nullptr;
    g_reticleOut = g_layer[1].draws ? g_layer[1].srv : nullptr;
    g_subtitleOut = g_layer[2].draws ? g_layer[2].srv : nullptr;
    static long frames;
    if (g_panel.draws && (++frames == 1 || frames % 3000 == 0))
        Log("hud: pair %ld: HUD drawn into the layer (%ld binds, reticle %ld)", frames, g_panel.draws, g_layer[1].draws);
    if (g_hudSave && (out || g_subtitleOut)) {
        g_hudSave = 0;
        if (out && g_panel.tex11) SaveLayer(g_panel.tex11, L"hud_panel.bmp");
        if (g_reticleOut && g_layer[1].tex11) SaveLayer(g_layer[1].tex11, L"hud_reticle.bmp");
        if (g_subtitleOut && g_layer[2].tex11) SaveLayer(g_layer[2].tex11, L"hud_subs.bmp");
        Log("hud: saved hud_panel.bmp%s%s", g_reticleOut ? ", hud_reticle.bmp" : "", g_subtitleOut ? ", hud_subs.bmp" : "");
    }
    static long watchPairs, watchK;
    if (g_hudWatch > 0 && (out || g_subtitleOut) && ++watchPairs % 30 == 0) {
        g_hudWatch--;
        wchar_t nm[32];
        swprintf_s(nm, L"hud_w%03ld.bmp", watchK++);
        if (out && g_panel.tex11) SaveLayer(g_panel.tex11, nm);
        if (g_reticleOut && g_layer[1].tex11) {
            swprintf_s(nm, L"hud_r%03ld.bmp", watchK - 1);
            SaveLayer(g_layer[1].tex11, nm);
        }
        if (g_subtitleOut && g_layer[2].tex11) {
            swprintf_s(nm, L"hud_s%03ld.bmp", watchK - 1);
            SaveLayer(g_layer[2].tex11, nm);
        }
        Log("hud: saved %ls", nm);
    }
    g_layer[0].draws = g_layer[1].draws = g_layer[2].draws = 0;
    return out;
}

// vr.cpp, right after HudEndFrame: the reticle layer (the game's crosshair) of the pair just drawn, or null
ID3D11ShaderResourceView* HudReticleLayer() { return g_reticleOut; }
// ... and the subtitles' layer (the engine's canvas text), or null
ID3D11ShaderResourceView* HudSubtitleLayer() { return g_subtitleOut; }
