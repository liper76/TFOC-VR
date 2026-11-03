// VR output (OpenXR, D3D11): theater screen (menus) and alternate-eye stereo (camera.cpp).
// The game renders D3D9 -> dgVoodoo2 -> D3D11; we hook the final IDXGISwapChain::Present, copy the back buffer
// into an OpenXR swapchain and show it as a flat screen in front of the player (a quad layer).
// Ported from the War for Cybertron mod (TWFC-VR, _vrmod\src\vr.cpp), with its VR controller input (an Xbox pad).
//
// Frame pacing: while the session runs, Present is called with sync interval 0 and xrWaitFrame paces the game.
// The game's own frame cap stays on - removing it breaks vehicles in this game.
#include "common.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <vector>
#include <atomic>
#include <deque>
#include <mutex>
#include <algorithm>
#include <math.h>
#include "MinHook.h"

#define XR_CHECK(call) do { XrResult _r = (call); if (XR_FAILED(_r)) { Log("vr: %s failed: %d", #call, (int)_r); return false; } } while (0)

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// Theater screen placement (metres, LOCAL space: origin at the head's position when the session started).
static const float kScreenWidth = 3.0f;
static const float kScreenHeight = 0.0f;
static const float kScreenDistance = 2.5f;

// ---------------------------------------------------------------------------------------------
// Blit: back buffer -> OpenXR swapchain image (handles format / size / gamma differences)
static const char* kBlitHLSL = R"(
Texture2D src : register(t0);
SamplerState smp : register(s0);
cbuffer C : register(b0) { float linearize; float3 pad; };
void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 PS(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 c = src.Sample(smp, uv).rgb;
    if (linearize > 0.5) c = pow(abs(c), 2.2);
    return float4(c, 1);
}
)";

struct Blitter {
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11SamplerState* smp = nullptr;
    ID3D11Buffer* cb = nullptr;   // {linearize, pad[3]}

    bool Init(ID3D11Device* dev)
    {
        HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
        if (!compile) { Log("vr: d3dcompiler_47.dll not available"); return false; }
        ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
        if (FAILED(compile(kBlitHLSL, strlen(kBlitHLSL), "blit", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, &err)) ||
            FAILED(compile(kBlitHLSL, strlen(kBlitHLSL), "blit", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb, &err))) {
            Log("vr: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
            SafeRelease(err); SafeRelease(vsb); SafeRelease(psb);
            return false;
        }
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        vsb->Release(); psb->Release();
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        dev->CreateSamplerState(&sd, &smp);
        D3D11_BUFFER_DESC bd = { 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        dev->CreateBuffer(&bd, nullptr, &cb);
        return vs && ps && smp && cb;
    }

    // Draws on a deferred context so the game's immediate-context state is untouched.
    void Draw(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11ShaderResourceView* srv, ID3D11RenderTargetView* rtv,
              UINT w, UINT h, bool linearize)
    {
        ID3D11DeviceContext* dc = nullptr;
        if (FAILED(dev->CreateDeferredContext(0, &dc))) return;
        float consts[4] = { linearize ? 1.0f : 0.0f, 0, 0, 0 };
        dc->UpdateSubresource(cb, 0, nullptr, consts, 0, 0);
        D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
        dc->RSSetViewports(1, &vp);
        dc->OMSetRenderTargets(1, &rtv, nullptr);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->VSSetShader(vs, nullptr, 0);
        dc->PSSetShader(ps, nullptr, 0);
        dc->PSSetShaderResources(0, 1, &srv);
        dc->PSSetSamplers(0, 1, &smp);
        dc->PSSetConstantBuffers(0, 1, &cb);
        dc->Draw(3, 0);
        ID3D11CommandList* cl = nullptr;
        if (SUCCEEDED(dc->FinishCommandList(FALSE, &cl))) {
            imm->ExecuteCommandList(cl, TRUE);
            cl->Release();
        }
        dc->Release();
    }
};

// ---------------------------------------------------------------------------------------------
// OpenXR session
enum { kA, kB, kX, kY, kLClick, kRClick, kMenu, kBtnCount };   // controller buttons (actions)

struct XR {
    // controller input
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction stick[2] = {}, trigger[2] = {}, grip[2] = {}, btn[kBtnCount] = {};
    XrAction aimPose[2] = {}, gripPose[2] = {};
    XrAction haptic = XR_NULL_HANDLE;    // per hand (subaction paths)
    XrSpace aimSpace[2] = {}, gripSpace[2] = {};
    XrSpace viewSpace = XR_NULL_HANDLE;  // the head
    XrPath hand[2] = {};

    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    int64_t format = 0;
    bool linearize = false;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    bool failed = false;
    ID3D11Device* device = nullptr;
    Blitter blit;
};
static XR xr;
static bool g_retryLater;   // runtime or headset not available yet: try again in a few seconds

static XrResult CreateXrInstance()
{
    if (xr.instance) return XR_SUCCESS;
    const char* exts[] = { XR_KHR_D3D11_ENABLE_EXTENSION_NAME };
    XrInstanceCreateInfo ici = { XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy_s(ici.applicationInfo.applicationName, "TFOC VR");
    strcpy_s(ici.applicationInfo.engineName, "UnrealEngine3");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = 1;
    ici.enabledExtensionNames = exts;
    XrResult r = xrCreateInstance(&ici, &xr.instance);
    if (XR_FAILED(r)) {
        xr.instance = XR_NULL_HANDLE;
        return r;
    }
    XrInstanceProperties ip = { XR_TYPE_INSTANCE_PROPERTIES };
    xrGetInstanceProperties(xr.instance, &ip);
    Log("vr: runtime %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion),
        XR_VERSION_PATCH(ip.runtimeVersion));
    return r;
}

// ---------------------------------------------------------------------------------------------
// Controller actions (as in TWFC-VR): sticks, triggers, grips, buttons, hand poses, haptics.
static XrPath Path(const char* s)
{
    XrPath p = XR_NULL_PATH;
    xrStringToPath(xr.instance, s, &p);
    return p;
}

static bool CreateAction(XrActionType type, const char* name, XrAction* out, bool perHand)
{
    XrActionCreateInfo ci = { XR_TYPE_ACTION_CREATE_INFO };
    ci.actionType = type;
    strcpy_s(ci.actionName, name);
    strcpy_s(ci.localizedActionName, name);
    if (perHand) { ci.countSubactionPaths = 2; ci.subactionPaths = xr.hand; }
    XR_CHECK(xrCreateAction(xr.actionSet, &ci, out));
    return true;
}

static void SuggestBindings(const char* profile, const std::vector<std::pair<XrAction, const char*>>& b)
{
    std::vector<XrActionSuggestedBinding> sb;
    for (auto& e : b) if (e.first) sb.push_back({ e.first, Path(e.second) });
    XrInteractionProfileSuggestedBinding s = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
    s.interactionProfile = Path(profile);
    s.suggestedBindings = sb.data();
    s.countSuggestedBindings = (uint32_t)sb.size();
    XrResult r = xrSuggestInteractionProfileBindings(xr.instance, &s);
    Log("vr: bindings for %s: %d", profile, (int)r);
}

static bool InitInput()
{
    XrActionSetCreateInfo ai = { XR_TYPE_ACTION_SET_CREATE_INFO };
    strcpy_s(ai.actionSetName, "gameplay");
    strcpy_s(ai.localizedActionSetName, "Gameplay");
    XR_CHECK(xrCreateActionSet(xr.instance, &ai, &xr.actionSet));
    xr.hand[0] = Path("/user/hand/left");
    xr.hand[1] = Path("/user/hand/right");
    const char* names[2] = { "left", "right" };
    for (int h = 0; h < 2; h++) {
        char n[64];
        sprintf_s(n, "%s_stick", names[h]);     if (!CreateAction(XR_ACTION_TYPE_VECTOR2F_INPUT, n, &xr.stick[h], false)) return false;
        sprintf_s(n, "%s_trigger", names[h]);   if (!CreateAction(XR_ACTION_TYPE_FLOAT_INPUT, n, &xr.trigger[h], false)) return false;
        sprintf_s(n, "%s_grip", names[h]);      if (!CreateAction(XR_ACTION_TYPE_FLOAT_INPUT, n, &xr.grip[h], false)) return false;
        sprintf_s(n, "%s_aim_pose", names[h]);  if (!CreateAction(XR_ACTION_TYPE_POSE_INPUT, n, &xr.aimPose[h], false)) return false;
        sprintf_s(n, "%s_grip_pose", names[h]); if (!CreateAction(XR_ACTION_TYPE_POSE_INPUT, n, &xr.gripPose[h], false)) return false;
    }
    const char* bn[kBtnCount] = { "button_a", "button_b", "button_x", "button_y", "left_stick_click", "right_stick_click", "menu" };
    for (int i = 0; i < kBtnCount; i++)
        if (!CreateAction(XR_ACTION_TYPE_BOOLEAN_INPUT, bn[i], &xr.btn[i], false)) return false;
    if (!CreateAction(XR_ACTION_TYPE_VIBRATION_OUTPUT, "haptic", &xr.haptic, true)) xr.haptic = XR_NULL_HANDLE;

    SuggestBindings("/interaction_profiles/oculus/touch_controller", {
        { xr.stick[0], "/user/hand/left/input/thumbstick" }, { xr.stick[1], "/user/hand/right/input/thumbstick" },
        { xr.trigger[0], "/user/hand/left/input/trigger/value" }, { xr.trigger[1], "/user/hand/right/input/trigger/value" },
        { xr.grip[0], "/user/hand/left/input/squeeze/value" }, { xr.grip[1], "/user/hand/right/input/squeeze/value" },
        { xr.btn[kA], "/user/hand/right/input/a/click" }, { xr.btn[kB], "/user/hand/right/input/b/click" },
        { xr.btn[kX], "/user/hand/left/input/x/click" }, { xr.btn[kY], "/user/hand/left/input/y/click" },
        { xr.btn[kLClick], "/user/hand/left/input/thumbstick/click" }, { xr.btn[kRClick], "/user/hand/right/input/thumbstick/click" },
        { xr.btn[kMenu], "/user/hand/left/input/menu/click" },
        { xr.aimPose[0], "/user/hand/left/input/aim/pose" }, { xr.aimPose[1], "/user/hand/right/input/aim/pose" },
        { xr.gripPose[0], "/user/hand/left/input/grip/pose" }, { xr.gripPose[1], "/user/hand/right/input/grip/pose" },
        { xr.haptic, "/user/hand/left/output/haptic" }, { xr.haptic, "/user/hand/right/output/haptic" },
    });
    SuggestBindings("/interaction_profiles/valve/index_controller", {
        { xr.stick[0], "/user/hand/left/input/thumbstick" }, { xr.stick[1], "/user/hand/right/input/thumbstick" },
        { xr.trigger[0], "/user/hand/left/input/trigger/value" }, { xr.trigger[1], "/user/hand/right/input/trigger/value" },
        { xr.grip[0], "/user/hand/left/input/squeeze/value" }, { xr.grip[1], "/user/hand/right/input/squeeze/value" },
        { xr.btn[kA], "/user/hand/right/input/a/click" }, { xr.btn[kB], "/user/hand/right/input/b/click" },
        { xr.btn[kX], "/user/hand/left/input/a/click" }, { xr.btn[kY], "/user/hand/left/input/b/click" },
        { xr.btn[kLClick], "/user/hand/left/input/thumbstick/click" }, { xr.btn[kRClick], "/user/hand/right/input/thumbstick/click" },
        { xr.btn[kMenu], "/user/hand/left/input/trackpad/force" },
        { xr.aimPose[0], "/user/hand/left/input/aim/pose" }, { xr.aimPose[1], "/user/hand/right/input/aim/pose" },
        { xr.gripPose[0], "/user/hand/left/input/grip/pose" }, { xr.gripPose[1], "/user/hand/right/input/grip/pose" },
        { xr.haptic, "/user/hand/left/output/haptic" }, { xr.haptic, "/user/hand/right/output/haptic" },
    });

    XrSessionActionSetsAttachInfo at = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
    at.countActionSets = 1;
    at.actionSets = &xr.actionSet;
    XR_CHECK(xrAttachSessionActionSets(xr.session, &at));

    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo sci = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
        sci.poseInActionSpace.orientation.w = 1.0f;
        sci.action = xr.aimPose[h];
        if (XR_FAILED(xrCreateActionSpace(xr.session, &sci, &xr.aimSpace[h]))) xr.aimSpace[h] = XR_NULL_HANDLE;
        sci.action = xr.gripPose[h];
        if (XR_FAILED(xrCreateActionSpace(xr.session, &sci, &xr.gripSpace[h]))) xr.gripSpace[h] = XR_NULL_HANDLE;
    }
    XrReferenceSpaceCreateInfo vci = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    vci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    vci.poseInReferenceSpace.orientation.w = 1.0f;
    if (XR_FAILED(xrCreateReferenceSpace(xr.session, &vci, &xr.viewSpace))) xr.viewSpace = XR_NULL_HANDLE;
    Log("vr: controller input ready (hand pose spaces %s)", xr.aimSpace[1] ? "ok" : "unavailable");
    return true;
}

// Called on the first Present with the game's D3D11 device (never from DllMain or at startup).
static bool InitXR(ID3D11Device* dev)
{
    g_retryLater = false;
    if (!xr.instance) {
        XrResult r = CreateXrInstance();
        if (XR_FAILED(r)) {
            Log("vr: xrCreateInstance failed: %d (will retry)", (int)r);
            g_retryLater = true;
            return false;
        }
    }

    XrSystemGetInfo sgi = { XR_TYPE_SYSTEM_GET_INFO };
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrResult sr = xrGetSystem(xr.instance, &sgi, &xr.system);
    if (sr == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
        static bool logged;
        if (!logged) Log("vr: headset not connected yet - the game runs flat until it is");
        logged = true;
        g_retryLater = true;
        return false;
    }
    XR_CHECK(sr);
    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
    xrGetSystemProperties(xr.instance, xr.system, &sp);
    Log("vr: headset found: %s", sp.systemName);

    PFN_xrGetD3D11GraphicsRequirementsKHR getReq = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(xr.instance, "xrGetD3D11GraphicsRequirementsKHR", (PFN_xrVoidFunction*)&getReq));
    XrGraphicsRequirementsD3D11KHR req = { XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR };
    XR_CHECK(getReq(xr.instance, xr.system, &req));

    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    DXGI_ADAPTER_DESC ad = {};
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&adapter)))
        adapter->GetDesc(&ad);
    SafeRelease(adapter); SafeRelease(dxgiDev);
    if (memcmp(&ad.AdapterLuid, &req.adapterLuid, sizeof(LUID)) != 0)
        Log("vr: WARNING game GPU (%ls) is not the headset GPU", ad.Description);

    XrGraphicsBindingD3D11KHR gb = { XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };
    gb.device = dev;
    XrSessionCreateInfo sci = { XR_TYPE_SESSION_CREATE_INFO };
    sci.next = &gb;
    sci.systemId = xr.system;
    XR_CHECK(xrCreateSession(xr.instance, &sci, &xr.session));

    XrReferenceSpaceCreateInfo rs = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    XR_CHECK(xrCreateReferenceSpace(xr.session, &rs, &xr.localSpace));

    xr.device = dev;
    dev->AddRef();
    if (!xr.blit.Init(dev)) return false;
    Log("vr: session created");
    if (!InitInput()) Log("vr: no controller input");
    return true;
}

// One OpenXR swapchain plus render target views.
struct Chain {
    XrSwapchain sc = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> images;
    std::vector<ID3D11RenderTargetView*> rtvs;
    uint32_t width = 0, height = 0;
};
static Chain g_theater;

static bool PickFormat()
{
    if (xr.format) return true;
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(xr.session, 0, &n, nullptr);
    std::vector<int64_t> fmts(n);
    xrEnumerateSwapchainFormats(xr.session, n, &n, fmts.data());
    // Prefer sRGB formats: the game's back buffer holds gamma-encoded colour, we write it through a UNORM view.
    const int64_t prefer[] = { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM,
                               DXGI_FORMAT_B8G8R8A8_UNORM };
    for (int64_t p : prefer) {
        for (int64_t f : fmts) if (f == p) { xr.format = f; break; }
        if (xr.format) break;
    }
    if (!xr.format) Log("vr: no usable swapchain format");
    return xr.format != 0;
}

static void DestroyChain(Chain& c)
{
    for (auto* r : c.rtvs) SafeRelease(r);
    c.rtvs.clear();
    c.images.clear();
    if (c.sc) { xrDestroySwapchain(c.sc); c.sc = XR_NULL_HANDLE; }
    c.width = c.height = 0;
}

static bool CreateChain(Chain& c, UINT w, UINT h)
{
    DestroyChain(c);
    if (!PickFormat()) return false;
    XrSwapchainCreateInfo ci = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = xr.format;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(xr.session, &ci, &c.sc));
    uint32_t n = 0;
    xrEnumerateSwapchainImages(c.sc, 0, &n, nullptr);
    c.images.assign(n, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
    XR_CHECK(xrEnumerateSwapchainImages(c.sc, n, &n, (XrSwapchainImageBaseHeader*)c.images.data()));

    DXGI_FORMAT unorm = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM
                      : xr.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : (DXGI_FORMAT)xr.format;
    xr.linearize = false;
    for (auto& img : c.images) {
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = unorm;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ID3D11RenderTargetView* rtv = nullptr;
        if (FAILED(xr.device->CreateRenderTargetView(img.texture, &rd, &rtv))) {
            // Texture is not typeless: write through the sRGB view and linearise in the shader instead.
            rd.Format = (DXGI_FORMAT)xr.format;
            xr.linearize = true;
            xr.device->CreateRenderTargetView(img.texture, &rd, &rtv);
        }
        c.rtvs.push_back(rtv);
    }
    c.width = w;
    c.height = h;
    Log("vr: swapchain %ux%u format %d images %u linearize %d", w, h, (int)xr.format, n, xr.linearize);
    return true;
}

// The format to read a texture through (dgVoodoo's D3D9 backbuffer texture is typeless).
static DXGI_FORMAT ReadFormat(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return f;
    }
}

// Copies the game's back buffer into the next image of a swapchain.
static bool CopyToChain(Chain& c, ID3D11Texture2D* bb)
{
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    if (!c.sc || c.width != bd.Width || c.height != bd.Height)
        if (!CreateChain(c, bd.Width, bd.Height)) return false;

    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) return false;
    if (XR_FAILED(xrWaitSwapchainImage(c.sc, &wi))) return false;

    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    ID3D11Texture2D* src = bb;
    ID3D11Texture2D* resolved = nullptr;
    if (bd.SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC rd = bd;
        rd.SampleDesc = { 1, 0 };
        rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        rd.MiscFlags = 0;
        if (SUCCEEDED(xr.device->CreateTexture2D(&rd, nullptr, &resolved))) {
            imm->ResolveSubresource(resolved, 0, bb, 0, ReadFormat(bd.Format));
            src = resolved;
        }
    }
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11Texture2D* copy = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = ReadFormat(bd.Format);
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(xr.device->CreateShaderResourceView(src, &sd, &srv))) {
        // Back buffer not bindable as SRV: copy it into a sampleable texture first.
        D3D11_TEXTURE2D_DESC cd = bd;
        cd.SampleDesc = { 1, 0 };
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        cd.MiscFlags = 0;
        cd.Usage = D3D11_USAGE_DEFAULT;
        if (SUCCEEDED(xr.device->CreateTexture2D(&cd, nullptr, &copy))) {
            imm->CopyResource(copy, src);
            xr.device->CreateShaderResourceView(copy, &sd, &srv);
        }
    }
    if (srv) xr.blit.Draw(xr.device, imm, srv, c.rtvs[idx], c.width, c.height, xr.linearize);
    SafeRelease(srv); SafeRelease(copy); SafeRelease(resolved); SafeRelease(imm);
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(c.sc, &ri);
    return true;
}

static void PollEvents()
{
    XrEventDataBuffer ev = { XR_TYPE_EVENT_DATA_BUFFER };
    while (xrPollEvent(xr.instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* s = (XrEventDataSessionStateChanged*)&ev;
            xr.state = s->state;
            Log("vr: session state %d", (int)s->state);
            if (s->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi = { XR_TYPE_SESSION_BEGIN_INFO };
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                xr.running = XR_SUCCEEDED(xrBeginSession(xr.session, &bi));
                Log("vr: session %s", xr.running ? "running" : "begin FAILED");
            } else if (s->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(xr.session);
                xr.running = false;
            } else if (s->state == XR_SESSION_STATE_EXITING || s->state == XR_SESSION_STATE_LOSS_PENDING) {
                xr.running = false;
                xr.failed = true;   // keep the game running flat
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            xr.running = false;
            xr.failed = true;
        }
        ev = { XR_TYPE_EVENT_DATA_BUFFER };
    }
}

// ---------------------------------------------------------------------------------------------
// VR controllers -> an Xbox pad (xinput_proxy.cpp merges it into player 1). The physical layout is TWFC-VR's, on the
// commands this game binds to the pad (Coalesced.ini [TransGame.TnPlayerInput] PadBindings):
// - gameplay: the left stick walks; the right stick turns sideways, flicked up / down = the game's Y (next weapon) once
//   per flick - its vertical axis is not the game's (the head looks up and down); right trigger = fire (RT), left
//   trigger = fine aim / boost (LT); A = jump; X = use / reload / pick up; B tapped = main ability (RB), B held = the
//   weapon wheel (not ported yet); the right stick click = second ability (LB); Y = the game's B (interact, skip a
//   cutscene, descend); the left stick click = transform (LS). The game's melee (RS) comes from a punch gesture
//   (later) - the right stick click is the second ability. The grips stay free for the hands (pickups, two-handed hold).
// - menus: the plain pad, with the grips as the bumpers (tabs).
// - the menu button: a short press = Start (pause); held 0.6 s = Back (gameplay: Focus, the objective).
static const float kStickDeadzone = 0.15f;

static std::mutex g_padMutex;
static XINPUT_GAMEPAD g_pad;
static DWORD g_padTick;                  // last controller update (a stale state is never held down)
static std::atomic<float> g_rumble[2];   // the game's rumble, left / right motor (0..1)

static struct PadLogic {
    DWORD menuDownAt = 0;
    bool menuWas = false;
    int startPulse = 0;
    DWORD bAt = 0;           // B held since (gameplay)
    bool bHeld = false;      // ... long enough: not a tap
    int bPulse = 0;          // a tap of B: the main ability (RB) for a few updates
    int stickDir = 0;        // the right stick held up (1) or down (-1)
    int weaponPulse = 0;     // a flick of it: the game's next weapon (Y) for a few updates
    WORD logged = 0;         // buttons last logged
} g_in;

bool VRGetPad(XINPUT_GAMEPAD& out)
{
    std::lock_guard<std::mutex> lock(g_padMutex);
    if (!g_padTick || GetTickCount() - g_padTick > 200) return false;
    out = g_pad;
    return true;
}

void VRSetRumble(float left, float right)
{
    g_rumble[0] = left;
    g_rumble[1] = right;
}

static float GetFloat(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = a;
    XrActionStateFloat s = { XR_TYPE_ACTION_STATE_FLOAT };
    xrGetActionStateFloat(xr.session, &gi, &s);
    return s.isActive ? s.currentState : 0.0f;
}

static bool GetBool(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = a;
    XrActionStateBoolean s = { XR_TYPE_ACTION_STATE_BOOLEAN };
    xrGetActionStateBoolean(xr.session, &gi, &s);
    return s.isActive && s.currentState;
}

static XrVector2f GetStick(XrAction a)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = a;
    XrActionStateVector2f s = { XR_TYPE_ACTION_STATE_VECTOR2F };
    xrGetActionStateVector2f(xr.session, &gi, &s);
    return s.isActive ? s.currentState : XrVector2f{ 0, 0 };
}

static SHORT AxisToShort(float v)
{
    float a = fabsf(v);
    if (a < kStickDeadzone) return 0;
    a = std::min((a - kStickDeadzone) / (1.0f - kStickDeadzone), 1.0f);
    return (SHORT)((v < 0 ? -a : a) * 32767.0f);
}

static void VRHaptic(int hand, float amplitude, float seconds)
{
    if (!xr.running || !xr.haptic) return;
    XrHapticVibration v = { XR_TYPE_HAPTIC_VIBRATION };
    v.amplitude = amplitude;
    v.duration = (XrDuration)(seconds * 1e9);
    v.frequency = XR_FREQUENCY_UNSPECIFIED;
    XrHapticActionInfo hi = { XR_TYPE_HAPTIC_ACTION_INFO };
    hi.action = xr.haptic;
    hi.subactionPath = xr.hand[hand];
    xrApplyHapticFeedback(xr.session, &hi, (const XrHapticBaseHeader*)&v);
}

// The right stick held up (1) or down (-1), clearly more than sideways; once held it stays so until it comes back.
static int StickVertical(XrVector2f s, int was)
{
    float ax = fabsf(s.x), ay = fabsf(s.y);
    if (was && s.y * was > 0.4f && ay > ax) return was;
    if (ay > 0.7f && ay > ax * 1.5f) return s.y > 0 ? 1 : -1;
    return 0;
}

// Render thread, once per presented frame.
static void UpdateInput()
{
    if (!xr.running || !xr.actionSet) return;
    XrActiveActionSet as = { xr.actionSet, XR_NULL_PATH };
    XrActionsSyncInfo si = { XR_TYPE_ACTIONS_SYNC_INFO };
    si.countActiveActionSets = 1;
    si.activeActionSets = &as;
    if (XR_FAILED(xrSyncActions(xr.session, &si))) return;

    DWORD now = GetTickCount();
    bool gameplay = CameraInGameplay();
    XINPUT_GAMEPAD p = {};
    XrVector2f ls = GetStick(xr.stick[0]), rs = GetStick(xr.stick[1]);
    p.sThumbLX = AxisToShort(ls.x); p.sThumbLY = AxisToShort(ls.y);
    p.sThumbRX = AxisToShort(rs.x); p.sThumbRY = AxisToShort(rs.y);
    p.bLeftTrigger = (BYTE)(std::min(GetFloat(xr.trigger[0]), 1.0f) * 255.0f);
    p.bRightTrigger = (BYTE)(std::min(GetFloat(xr.trigger[1]), 1.0f) * 255.0f);
    if (GetBool(xr.btn[kA])) p.wButtons |= XINPUT_GAMEPAD_A;
    if (GetBool(xr.btn[kX])) p.wButtons |= XINPUT_GAMEPAD_X;
    bool b = GetBool(xr.btn[kB]), y = GetBool(xr.btn[kY]);
    bool lClick = GetBool(xr.btn[kLClick]), rClick = GetBool(xr.btn[kRClick]);
    if (!gameplay) {
        if (b) p.wButtons |= XINPUT_GAMEPAD_B;
        if (y) p.wButtons |= XINPUT_GAMEPAD_Y;
        if (GetFloat(xr.grip[0]) > 0.6f) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        if (GetFloat(xr.grip[1]) > 0.6f) p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
        if (lClick) p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
        if (rClick) p.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;
        g_in.bAt = 0; g_in.bHeld = false; g_in.bPulse = 0;
        g_in.stickDir = 0; g_in.weaponPulse = 0;
    } else {
        // B: a tap is the main ability, sent when it is let go; held it is the weapon wheel's (not ported yet)
        if (b) {
            if (!g_in.bAt) g_in.bAt = now;
            if (!g_in.bHeld && now - g_in.bAt > 350) { g_in.bHeld = true; Log("vr: B held (the weapon wheel is not ported yet)"); }
        } else if (g_in.bAt) {
            if (!g_in.bHeld) g_in.bPulse = 8;
            g_in.bAt = 0;
            g_in.bHeld = false;
        }
        int dir = StickVertical(rs, g_in.stickDir);
        if (dir != g_in.stickDir) {
            g_in.stickDir = dir;
            if (dir) g_in.weaponPulse = 8;
        }
        if (g_in.stickDir) p.sThumbRX = 0;   // (held up or down: no turning meanwhile)
        p.sThumbRY = 0;
        if (g_in.bPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER; g_in.bPulse--; }
        if (g_in.weaponPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_Y; g_in.weaponPulse--; }
        if (y) p.wButtons |= XINPUT_GAMEPAD_B;
        if (rClick) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        if (lClick) p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
    }

    bool menu = GetBool(xr.btn[kMenu]);
    if (menu && !g_in.menuWas) g_in.menuDownAt = now;
    if (menu && now - g_in.menuDownAt > 600) p.wButtons |= XINPUT_GAMEPAD_BACK;
    if (!menu && g_in.menuWas && now - g_in.menuDownAt <= 600) g_in.startPulse = 8;
    g_in.menuWas = menu;
    if (g_in.startPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_START; g_in.startPulse--; }

    // the game's rumble on the controllers (re-applied each frame while it lasts)
    for (int h = 0; h < 2; h++) {
        float a = g_rumble[h];
        if (a > 0.02f) VRHaptic(h, std::min(a, 1.0f), 0.05f);
    }

    if (p.wButtons != g_in.logged) {
        Log("vr: pad buttons %04X (%s)", p.wButtons, gameplay ? "gameplay" : "menu");
        g_in.logged = p.wButtons;
    }
    std::lock_guard<std::mutex> lock(g_padMutex);
    g_pad = p;
    g_padTick = now;
}

// ---------------------------------------------------------------------------------------------
// Stereo, alternate-eye (AFR): the game thread locates the next eye when the camera is updated (camera.cpp) and
// queues it; the render thread's presents come later in the same order, so each present takes the oldest queued
// eye frame and its image goes into that eye's swapchain. Both eyes' latest images form the projection layer.
struct EyeFrame {
    int eye;
    XrPosef pose;
    XrFovf fov;
};
static std::mutex g_stereoMutex;
static std::deque<EyeFrame> g_pending;
static Chain g_eyes[2];
static XrCompositionLayerProjectionView g_eyeViews[2];
static bool g_eyeHave[2];
static int g_nextEye;
static std::atomic<XrTime> g_lastDisplayTime{ 0 };
static std::atomic<float> g_aspect{ 16.0f / 9.0f };
static volatile DWORD g_lastStereoTick;

static bool StereoActive() { return GetTickCount() - g_lastStereoTick < 250; }

bool VRBeginGameFrame(VREyeView& out)
{
    if (!xr.running || !g_lastDisplayTime.load()) return false;
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = g_lastDisplayTime.load();
    li.space = xr.localSpace;
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    XrView views[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(xr.session, &li, &vs, 2, &n, views)) || n != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
        return false;
    // one symmetric frustum covering both eyes' FOV at the back buffer's aspect ratio
    float aspect = g_aspect.load(), tanH = 0.0f, tanV = 0.0f;
    for (auto& v : views) {
        tanH = std::max(tanH, std::max(fabsf(tanf(v.fov.angleLeft)), fabsf(tanf(v.fov.angleRight))));
        tanV = std::max(tanV, std::max(fabsf(tanf(v.fov.angleDown)), fabsf(tanf(v.fov.angleUp))));
    }
    float half = std::min(atanf(std::max(tanH, tanV * aspect)), 1.39f);
    tanH = tanf(half);
    EyeFrame f;
    f.eye = g_nextEye;
    g_nextEye ^= 1;
    f.pose = views[f.eye].pose;
    f.fov.angleLeft = -half;
    f.fov.angleRight = half;
    f.fov.angleUp = atanf(tanH / aspect);
    f.fov.angleDown = -f.fov.angleUp;
    {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        g_pending.push_back(f);
        while (g_pending.size() > 4) g_pending.pop_front();   // presents fell behind (loading etc.)
    }
    g_lastStereoTick = GetTickCount();
    out.eye = f.eye;
    out.px = f.pose.position.x; out.py = f.pose.position.y; out.pz = f.pose.position.z;
    out.qx = f.pose.orientation.x; out.qy = f.pose.orientation.y; out.qz = f.pose.orientation.z; out.qw = f.pose.orientation.w;
    out.renderFovDeg = half * 2.0f * 57.2957795f;
    // the controllers at the same time (the actions were synced by the latest UpdateInput)
    for (int h = 0; h < 2; h++) {
        XrSpace sp[2] = { xr.aimSpace[h], xr.gripSpace[h] };
        VRHandPose* dst[2] = { &out.aim[h], &out.grip[h] };
        for (int k = 0; k < 2; k++) {
            *dst[k] = {};
            if (!sp[k]) continue;
            XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
            if (XR_FAILED(xrLocateSpace(sp[k], xr.localSpace, li.displayTime, &loc))) continue;
            const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
            if ((loc.locationFlags & need) != need) continue;
            VRHandPose& d = *dst[k];
            d.valid = true;
            d.px = loc.pose.position.x; d.py = loc.pose.position.y; d.pz = loc.pose.position.z;
            d.qx = loc.pose.orientation.x; d.qy = loc.pose.orientation.y; d.qz = loc.pose.orientation.z;
            d.qw = loc.pose.orientation.w;
        }
    }
    return true;
}

// The image of this present belongs to the oldest queued eye frame (if the 3D view is on).
static void TakeEyeImage(ID3D11Texture2D* bb)
{
    EyeFrame f;
    {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        if (g_pending.empty()) return;
        f = g_pending.front();
        g_pending.pop_front();
    }
    Chain& c = g_eyes[f.eye];
    if (!CopyToChain(c, bb)) return;
    XrCompositionLayerProjectionView& v = g_eyeViews[f.eye];
    v = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
    v.pose = f.pose;
    v.fov = f.fov;
    v.subImage.swapchain = c.sc;
    v.subImage.imageRect = { { 0, 0 }, { (int32_t)c.width, (int32_t)c.height } };
    g_eyeHave[f.eye] = true;
}

static void PresentFrame(ID3D11Texture2D* bb)
{
    XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
    XrFrameState fs = { XR_TYPE_FRAME_STATE };
    if (XR_FAILED(xrWaitFrame(xr.session, &wi, &fs))) return;
    g_lastDisplayTime = fs.predictedDisplayTime;
    XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };
    xrBeginFrame(xr.session, &bi);

    bool stereo = StereoActive();
    if (!stereo) {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        g_pending.clear();
        g_eyeHave[0] = g_eyeHave[1] = false;
    } else if (fs.shouldRender) {
        TakeEyeImage(bb);
    }
    if (stereo && g_eyeHave[0] && g_eyeHave[1]) {
        XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        proj.space = xr.localSpace;
        proj.viewCount = 2;
        proj.views = g_eyeViews;
        const XrCompositionLayerBaseHeader* layers[1] = { (const XrCompositionLayerBaseHeader*)&proj };
        XrFrameEndInfo ei = { XR_TYPE_FRAME_END_INFO };
        ei.displayTime = fs.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        ei.layerCount = fs.shouldRender ? 1 : 0;
        ei.layers = fs.shouldRender ? layers : nullptr;
        XrResult r = xrEndFrame(xr.session, &ei);
        static DWORD logged;
        if (XR_FAILED(r) && GetTickCount() - logged > 2000) { logged = GetTickCount(); Log("vr: xrEndFrame (stereo) failed %d", (int)r); }
        return;
    }

    XrCompositionLayerQuad quad = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    bool ok = fs.shouldRender && !stereo && CopyToChain(g_theater, bb);
    if (ok) {
        float w = kScreenWidth;
        float h = w * (float)g_theater.height / (float)g_theater.width;
        quad.space = xr.localSpace;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = g_theater.sc;
        quad.subImage.imageRect = { { 0, 0 }, { (int32_t)g_theater.width, (int32_t)g_theater.height } };
        quad.pose.orientation.w = 1.0f;
        quad.pose.position = { 0.0f, kScreenHeight, -kScreenDistance };
        quad.size = { w, h };
    }
    const XrCompositionLayerBaseHeader* layers[1] = { (const XrCompositionLayerBaseHeader*)&quad };
    XrFrameEndInfo ei = { XR_TYPE_FRAME_END_INFO };
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = ok ? 1 : 0;
    ei.layers = ok ? layers : nullptr;
    XrResult r = xrEndFrame(xr.session, &ei);
    static DWORD logged;
    if (XR_FAILED(r) && GetTickCount() - logged > 2000) { logged = GetTickCount(); Log("vr: xrEndFrame failed %d", (int)r); }
}

static void VRFrame(IDXGISwapChain* sc)
{
    if (xr.failed) return;
    if (!xr.session) {
        static DWORD nextTry;
        if (GetTickCount() < nextTry) return;
        ID3D11Device* dev = nullptr;
        if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev))) { xr.failed = true; Log("vr: swapchain has no D3D11 device"); return; }
        bool ok = InitXR(dev);
        dev->Release();
        if (!ok) {
            if (g_retryLater) nextTry = GetTickCount() + 3000;
            else { xr.failed = true; Log("vr: init failed, running flat"); }
            return;
        }
    }
    PollEvents();
    if (!xr.running) return;
    UpdateInput();
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return;
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    if (bd.Height) g_aspect = (float)bd.Width / (float)bd.Height;
    PresentFrame(bb);
    bb->Release();
}

// ---------------------------------------------------------------------------------------------
// Present hooks
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
static PFN_Present g_origPresent;
static PFN_Present1 g_origPresent1;
static std::atomic<long> g_frames;

static void OnPresent(IDXGISwapChain* sc, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST) return;
    long n = ++g_frames;
    if (n == 1) {
        DXGI_SWAP_CHAIN_DESC d = {};
        sc->GetDesc(&d);
        Log("vr: first Present on swapchain %p: %ux%u format %d windowed %d swapeffect %d", sc, d.BufferDesc.Width,
            d.BufferDesc.Height, (int)d.BufferDesc.Format, d.Windowed, d.SwapEffect);
    }
    {   // frame rate, to check the pacing (the game's cap must stay; the headset only paces downwards)
        static DWORD t0 = GetTickCount();
        static long n0 = 0;
        DWORD now = GetTickCount();
        if (now - t0 >= 10000) {
            Log("fps: %.1f (xr running %d)", (n - n0) * 1000.0f / (now - t0), xr.running);
            t0 = now;
            n0 = n;
        }
    }
    static void* s_faultAt;
    __try {
        VRFrame(sc);
    } __except (s_faultAt = (GetExceptionInformation())->ExceptionRecord->ExceptionAddress, EXCEPTION_EXECUTE_HANDLER) {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&OnPresent, &self);
        Log("vr: exception %08X at %p (mod+%X) in VRFrame - VR disabled", GetExceptionCode(), s_faultAt,
            (unsigned)((uintptr_t)s_faultAt - (uintptr_t)self));
        xr.failed = true;
        xr.running = false;
    }
}

static HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    OnPresent(sc, flags);
    return g_origPresent(sc, xr.running ? 0 : sync, flags);   // headset paces the game, not the monitor
}

static HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp)
{
    OnPresent(sc, flags);
    return g_origPresent1(sc, xr.running ? 0 : sync, flags, pp);
}

static LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

static bool InstallPresentHooks()
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DummyProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TFOCVRDummy";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.Width = sd.BufferDesc.Height = 64;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd,
                                               &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) { Log("vr: dummy swapchain failed %08X", hr); DestroyWindow(hwnd); return false; }
    void** vt = *(void***)sc;
    void* present = vt[8];
    void* present1 = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1))) {
        present1 = (*(void***)sc1)[22];
        sc1->Release();
    }
    sc->Release(); ctx->Release(); dev->Release();
    DestroyWindow(hwnd);

    MH_Initialize();
    bool ok = MH_CreateHook(present, (void*)HookPresent, (void**)&g_origPresent) == MH_OK;
    if (present1 && MH_CreateHook(present1, (void*)HookPresent1, (void**)&g_origPresent1) != MH_OK) present1 = nullptr;
    MH_EnableHook(MH_ALL_HOOKS);
    Log("vr: Present hook %s (%p), Present1 hook %s (%p)", ok ? "ok" : "FAILED", present, present1 ? "ok" : "none", present1);
    return ok;
}

static DWORD WINAPI VRThread(LPVOID)
{
    // The dummy device must not be created under the loader lock, hence this thread.
    InstallPresentHooks();
    return 0;
}

void VRStart()
{
    CloseHandle(CreateThread(nullptr, 0, VRThread, nullptr, 0, nullptr));
}
