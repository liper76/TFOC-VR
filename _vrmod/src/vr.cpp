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
#include <string>
#include <stdio.h>
#include <intrin.h>
#include "MinHook.h"

#define XR_CHECK(call) do { XrResult _r = (call); if (XR_FAILED(_r)) { Log("vr: %s failed: %d", #call, (int)_r); return false; } } while (0)

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// Theater screen placement (metres, LOCAL space: origin at the head's position when the session started).
#define kScreenWidth (g_cfg.screenWidth)         // theater screen ([VR] ScreenWidth / ScreenHeight / ScreenDistance, metres)
#define kScreenHeight (g_cfg.screenHeight)
#define kScreenDistance (g_cfg.screenDistance)

// ---------------------------------------------------------------------------------------------
// Blit: back buffer -> OpenXR swapchain image (handles format / size / gamma differences)
static const char* kBlitHLSL = R"(
Texture2D src : register(t0);
SamplerState smp : register(s0);
cbuffer C : register(b0) { float linearize; float hud; float pad0; float scope; float4 uvRect; };
void VS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 PS(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    if (scope > 0.5) {
        // the sniper's lens: a round cut of the eye image (uvRect = offset, size), a thin crosshair and a dark rim
        float r = length(uv - 0.5);
        if (r > 0.5) return float4(0, 0, 0, 0);
        float2 at = uvRect.xy + uv * uvRect.zw;
        float3 l = (any(at < 0) || any(at > 1)) ? float3(0, 0, 0) : src.Sample(smp, at).rgb;
        float2 d = abs(uv - 0.5);
        if ((min(d.x, d.y) < 0.004 && r > 0.03 && r < 0.42) || r > 0.47) l = 0;
        if (linearize > 0.5) l = pow(abs(l), 2.2);
        return float4(l, 1);
    }
    float4 s = src.Sample(smp, uv);
    float3 c = s.rgb;
    float a = 1;
    // the HUD layer: drawn onto transparent black with SRCALPHA/INVSRCALPHA, so rgb is premultiplied and alpha ends
    // up as a*a; additive elements may leave alpha at 0, so their brightness counts as coverage
    if (hud > 0.5) a = saturate(max(sqrt(saturate(s.a)), max(c.r, max(c.g, c.b))));
    if (linearize > 0.5) c = pow(abs(c), 2.2);
    float mask = pad0 > 0.5 ? 1.0 - smoothstep(0.46, 0.48, length(uv - 0.5)) : 1.0;
    return float4(c * mask, a * mask);
}
// the subtitles' fit: into a 256x1 target, each pixel the coverage of its band of the source's columns
float4 PSExtent(float4 pos : SV_Position) : SV_Target {
    uint w, h;
    src.GetDimensions(w, h);
    uint x0 = (uint)pos.x * w / 256, x1 = ((uint)pos.x + 1) * w / 256;
    float m = 0;
    [loop] for (uint y = 1; y < h; y += 4)
        [loop] for (uint x = x0; x < x1; x += 2) {
            float4 s = src.Load(int3(x, y, 0));
            m = max(m, max(s.a, max(s.r, max(s.g, s.b))));
        }
    return m.xxxx;
}
)";

struct Blitter {
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11PixelShader* psExtent = nullptr;   // the subtitles' fit (PSExtent)
    ID3D11SamplerState* smp = nullptr;
    ID3D11Buffer* cb = nullptr;   // {linearize, hud, circular, scope, uvRect}
    ID3D11BlendState* over = nullptr;   // premultiplied "over" (ONE, INV_SRC_ALPHA)

    bool Init(ID3D11Device* dev)
    {
        HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
        if (!compile) { Log("vr: d3dcompiler_47.dll not available"); return false; }
        ID3DBlob *vsb = nullptr, *psb = nullptr, *peb = nullptr, *err = nullptr;
        if (FAILED(compile(kBlitHLSL, strlen(kBlitHLSL), "blit", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, &err)) ||
            FAILED(compile(kBlitHLSL, strlen(kBlitHLSL), "blit", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb, &err))) {
            Log("vr: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
            SafeRelease(err); SafeRelease(vsb); SafeRelease(psb);
            return false;
        }
        if (SUCCEEDED(compile(kBlitHLSL, strlen(kBlitHLSL), "blit", nullptr, nullptr, "PSExtent", "ps_4_0", 0, 0, &peb, &err))) {
            dev->CreatePixelShader(peb->GetBufferPointer(), peb->GetBufferSize(), nullptr, &psExtent);
            peb->Release();
        } else {
            Log("vr: subtitle fit shader: %s", err ? (const char*)err->GetBufferPointer() : "?");
            SafeRelease(err);
        }
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        vsb->Release(); psb->Release();
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        dev->CreateSamplerState(&sd, &smp);
        D3D11_BUFFER_DESC bd = { 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        dev->CreateBuffer(&bd, nullptr, &cb);
        D3D11_BLEND_DESC bl = {};
        D3D11_RENDER_TARGET_BLEND_DESC& rb = bl.RenderTarget[0];
        rb.BlendEnable = TRUE;
        rb.SrcBlend = rb.SrcBlendAlpha = D3D11_BLEND_ONE;
        rb.DestBlend = rb.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rb.BlendOp = rb.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rb.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev->CreateBlendState(&bl, &over);
        return vs && ps && smp && cb && over;
    }

    // Draws on a deferred context so the game's immediate-context state is untouched.
    void Draw(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11ShaderResourceView* srv, ID3D11RenderTargetView* rtv,
              UINT w, UINT h, bool linearize, bool hud = false, const D3D11_VIEWPORT* at = nullptr, bool blendOver = false,
              bool clearFirst = false, ID3D11PixelShader* psOther = nullptr, bool circular = false, const float* scopeRect = nullptr)
    {
        ID3D11DeviceContext* dc = nullptr;
        if (FAILED(dev->CreateDeferredContext(0, &dc))) return;
        float consts[8] = { linearize ? 1.0f : 0.0f, hud ? 1.0f : 0.0f, circular ? 1.0f : 0.0f, scopeRect ? 1.0f : 0.0f, 0, 0, 1, 1 };
        if (scopeRect) for (int i = 0; i < 4; i++) consts[4 + i] = scopeRect[i];
        dc->UpdateSubresource(cb, 0, nullptr, consts, 0, 0);
        D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
        dc->RSSetViewports(1, at ? at : &vp);
        dc->OMSetRenderTargets(1, &rtv, nullptr);
        if (clearFirst) { const float z[4] = {}; dc->ClearRenderTargetView(rtv, z); }
        if (blendOver) dc->OMSetBlendState(over, nullptr, 0xFFFFFFFF);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->VSSetShader(vs, nullptr, 0);
        dc->PSSetShader(psOther ? psOther : ps, nullptr, 0);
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
enum { kA, kB, kX, kY, kLClick, kRClick, kMenu, kBtnCount };
static volatile DWORD g_sprintAt;   // the right stick click (LB, the dash) last held in robot form   // controller buttons (actions)

struct XR {
    // controller input
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction stick[2] = {}, trigger[2] = {}, grip[2] = {}, btn[kBtnCount] = {};
    XrAction aimPose[2] = {}, gripPose[2] = {};
    XrAction triggerTouch[2] = {}, thumbTouch[2] = {};   // finger curls of the free hands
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
        sprintf_s(n, "%s_trigger_touch", names[h]); if (!CreateAction(XR_ACTION_TYPE_BOOLEAN_INPUT, n, &xr.triggerTouch[h], false)) xr.triggerTouch[h] = XR_NULL_HANDLE;
        sprintf_s(n, "%s_thumb_touch", names[h]);   if (!CreateAction(XR_ACTION_TYPE_BOOLEAN_INPUT, n, &xr.thumbTouch[h], false)) xr.thumbTouch[h] = XR_NULL_HANDLE;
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
        { xr.triggerTouch[0], "/user/hand/left/input/trigger/touch" }, { xr.triggerTouch[1], "/user/hand/right/input/trigger/touch" },
        { xr.thumbTouch[0], "/user/hand/left/input/thumbstick/touch" }, { xr.thumbTouch[0], "/user/hand/left/input/thumbrest/touch" },
        { xr.thumbTouch[0], "/user/hand/left/input/x/touch" }, { xr.thumbTouch[0], "/user/hand/left/input/y/touch" },
        { xr.thumbTouch[1], "/user/hand/right/input/thumbstick/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/thumbrest/touch" },
        { xr.thumbTouch[1], "/user/hand/right/input/a/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/b/touch" },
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
        { xr.triggerTouch[0], "/user/hand/left/input/trigger/touch" }, { xr.triggerTouch[1], "/user/hand/right/input/trigger/touch" },
        { xr.thumbTouch[0], "/user/hand/left/input/thumbstick/touch" }, { xr.thumbTouch[0], "/user/hand/left/input/trackpad/touch" },
        { xr.thumbTouch[0], "/user/hand/left/input/a/touch" }, { xr.thumbTouch[0], "/user/hand/left/input/b/touch" },
        { xr.thumbTouch[1], "/user/hand/right/input/thumbstick/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/trackpad/touch" },
        { xr.thumbTouch[1], "/user/hand/right/input/a/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/b/touch" },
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

// The game draws the eyes into its back buffer, which is the size the game is told the screen is
// (registry.cpp, d3d9modes.cpp, focus.cpp) - fixed before the game reads it at startup. With RenderScale > 0 that
// size follows the headset: the runtime's recommended eye size (Virtual Desktop: its quality setting), at the same
// pixels per tangent area over the square frustum the game draws for both eyes (LocateEyes), times RenderScale, at most
// MaxRenderSize. The runtime is not asked at startup: the headset's name, recommended size and eyes' FOV are kept in
// tfocvr_headset.txt from the last session (written once one runs), so a new headset or Virtual Desktop quality applies
// from the next start; never seen one: RenderWidth/RenderHeight from the ini. (Asked at startup - an instance and its
// system made from DllMain on a thread of their own - and at 3456x3456 for Quest 3, the game ended at its first 3D
// frame in Virtual Desktop; MockXR ran at that size.)

static void SafeHeadsetName(char* name)
{
    for (char* c = name; *c; c++)
        if (*c == '\t' || *c == '\r' || *c == '\n') *c = ' ';
    if (!*name) strcpy_s(name, XR_MAX_SYSTEM_NAME_SIZE, "headset");
}

// The session's headset: its name and the recommended eye size (the larger eye's).
static bool QueryHeadset(char* name, int rec[2])
{
    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
    name[0] = 0;
    if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, xr.system, &sp))) strcpy_s(name, XR_MAX_SYSTEM_NAME_SIZE, sp.systemName);
    SafeHeadsetName(name);
    XrViewConfigurationView v[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    uint32_t n = 0;
    XrResult r = xrEnumerateViewConfigurationViews(xr.instance, xr.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, v);
    if (XR_FAILED(r) || !n) return false;
    rec[0] = rec[1] = 0;
    for (uint32_t i = 0; i < n && i < 2; i++) {
        rec[0] = std::max(rec[0], (int)v[i].recommendedImageRectWidth);
        rec[1] = std::max(rec[1], (int)v[i].recommendedImageRectHeight);
    }
    return rec[0] > 0 && rec[1] > 0;
}

// tfocvr_headset.txt: a line per headset - "name<TAB>recW recH<TAB>the eyes' FOV tangents (left eye: left right up
// down, then the right eye's)", the last one used first.
struct HeadsetLine { std::string name; int rec[2]; float tan[8]; };
static std::wstring HeadsetFile() { return ModDir() + L"tfocvr_headset.txt"; }

static std::vector<std::string> ReadHeadsetFile()
{
    std::vector<std::string> lines;
    FILE* f = _wfopen(HeadsetFile().c_str(), L"r");
    if (!f) return lines;
    char buf[512];
    while (fgets(buf, sizeof(buf), f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        if (buf[0]) lines.push_back(buf);
    }
    fclose(f);
    return lines;
}

static bool ParseHeadsetLine(const std::string& s, HeadsetLine& h)
{
    size_t t = s.find('\t');
    if (t == std::string::npos) return false;
    h.name = s.substr(0, t);
    float* a = h.tan;
    return sscanf_s(s.c_str() + t + 1, "%d %d %f %f %f %f %f %f %f %f", &h.rec[0], &h.rec[1], &a[0], &a[1], &a[2], &a[3],
                    &a[4], &a[5], &a[6], &a[7]) == 10 && h.rec[0] > 0 && h.rec[1] > 0;
}

static int MaxRenderSide() { return g_cfg.maxRenderSize > 0 ? std::max(g_cfg.maxRenderSize, 640) : 8192; }

// The square back buffer's side for a headset: its recommended pixels per tangent area over the frustum LocateEyes
// draws (both eyes' FOV, symmetric, square; FovScale), times RenderScale, at most MaxRenderSize. (Per area: the
// recommended size need not have its FOV's shape - Virtual Desktop's Quest 3: 1123 pixels per unit up and down, 810
// across; the larger of the two gave 3456.)
static int RenderSideFor(const int rec[2], const float* tan)
{
    float density = 0.0f, ext = 0.0f;
    for (int e = 0; e < 2; e++) {
        const float* t = tan + 4 * e;   // left right up down
        float area = (t[1] - t[0]) * (t[2] - t[3]);
        if (area > 1e-4f) density = std::max(density, sqrtf((float)rec[0] * (float)rec[1] / area));
        for (int i = 0; i < 4; i++) ext = std::max(ext, fabsf(t[i]));
    }
    ext = tanf(std::min(atanf(ext * g_cfg.fovScale), 1.39f));
    int s = (int)(2.0f * ext * density * g_cfg.renderScale + 4.0f) / 8 * 8;
    return std::min(std::max(s, 640), MaxRenderSide());
}

// Called from DllMain, before the game reads its resolution: the last headset's size (the file's first line).
void VRRenderSizeStart()
{
    if (!g_cfg.vrEnabled || g_cfg.fakeHmd || g_cfg.renderScale <= 0.0f) return;
    HeadsetLine h;
    for (const std::string& l : ReadHeadsetFile())
        if (ParseHeadsetLine(l, h)) {
            g_cfg.renderWidth = g_cfg.renderHeight = RenderSideFor(h.rec, h.tan);
            Log("vr: render size %dx%d for %s, the last headset (recommended %dx%d per eye, RenderScale %.2f, at most %d)",
                g_cfg.renderWidth, g_cfg.renderHeight, h.name.c_str(), h.rec[0], h.rec[1], g_cfg.renderScale, MaxRenderSide());
            return;
        }
    Log("vr: render size: no headset seen yet - %dx%d from the ini, the headset's from the next start", g_cfg.renderWidth,
        g_cfg.renderHeight);
}

// Once a session runs: the eyes' FOV (and the size now recommended) written to tfocvr_headset.txt for the next start.
// False while the views are not there yet.
static bool SaveHeadsetFov(XrTime time)
{
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = time;
    li.space = xr.localSpace;
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    XrView views[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(xr.session, &li, &vs, 2, &n, views)) || n != 2) return false;
    for (const XrView& v : views)
        if (!(v.fov.angleRight > v.fov.angleLeft && v.fov.angleUp > v.fov.angleDown)) return false;
    char name[XR_MAX_SYSTEM_NAME_SIZE];
    int rec[2];
    if (!QueryHeadset(name, rec)) return true;
    float tan[8];
    for (int e = 0; e < 2; e++) {
        tan[4 * e + 0] = tanf(views[e].fov.angleLeft);
        tan[4 * e + 1] = tanf(views[e].fov.angleRight);
        tan[4 * e + 2] = tanf(views[e].fov.angleUp);
        tan[4 * e + 3] = tanf(views[e].fov.angleDown);
    }
    char line[512];
    sprintf_s(line, "%s\t%d %d\t%.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", name, rec[0], rec[1], tan[0], tan[1], tan[2], tan[3],
              tan[4], tan[5], tan[6], tan[7]);
    int want = RenderSideFor(rec, tan);
    Log("vr: headset %s: %dx%d per eye recommended; the game renders %dx%d, at RenderScale %.2f it would be %dx%d", name,
        rec[0], rec[1], g_cfg.renderWidth, g_cfg.renderHeight, g_cfg.renderScale, want, want);
    std::vector<std::string> lines = ReadHeadsetFile();
    if (!lines.empty() && lines[0] == line) return true;
    FILE* f = _wfopen(HeadsetFile().c_str(), L"w");
    if (!f) { Log("vr: cannot write tfocvr_headset.txt"); return true; }
    fprintf(f, "%s\n", line);
    HeadsetLine h;
    for (const std::string& l : lines)
        if (!ParseHeadsetLine(l, h) || h.name != name) fprintf(f, "%s\n", l.c_str());
    fclose(f);
    Log("vr: headset FOV saved (tfocvr_headset.txt)%s", g_cfg.renderScale > 0.0f && want != g_cfg.renderWidth ?
        " - the new render size applies from the next start" : "");
    return true;
}

// ---- A 32-bit OpenXR runtime ----
#pragma comment(lib, "advapi32.lib")   // (the registry: RegOpenKeyExW ...)
// The game is 32-bit, so the loader reads the 32-bit registry view's ActiveRuntime (WOW6432Node). SteamVR (and other
// runtimes) set only the 64-bit one when made the active runtime, though SteamVR ships a 32-bit build next to it
// (steamxr_win32.json -> bin\vrclient.dll): the loader then finds no runtime (XR_ERROR_RUNTIME_UNAVAILABLE, the game
// stayed flat - PSVR2 through SteamVR). Then a 32-bit manifest is looked for - next to the 64-bit active one, among
// the 32-bit view's AvailableRuntimes, SteamVR's own - and given to the loader by XR_RUNTIME_JSON.

static std::wstring RegString(HKEY root, const wchar_t* key, const wchar_t* value, REGSAM view)
{
    HKEY k;
    if (RegOpenKeyExW(root, key, 0, KEY_READ | view, &k) != ERROR_SUCCESS) return L"";
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD type = 0, size = sizeof(buf) - sizeof(wchar_t);
    LSTATUS s = RegQueryValueExW(k, value, nullptr, &type, (BYTE*)buf, &size);
    RegCloseKey(k);
    return s == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) ? buf : L"";
}

static std::wstring DirOf(const std::wstring& path)
{
    size_t s = path.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"" : path.substr(0, s + 1);
}

// The manifest's runtime library, if it is a 32-bit (x86) DLL that exists.
static bool Is32BitRuntimeManifest(const std::wstring& json)
{
    FILE* f = _wfopen(json.c_str(), L"rb");
    if (!f) return false;
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < 65536) text.append(buf, n);
    fclose(f);
    size_t p = text.find("\"library_path\"");
    if (p == std::string::npos || (p = text.find(':', p)) == std::string::npos || (p = text.find('"', p)) == std::string::npos)
        return false;
    std::string lib;
    for (p++; p < text.size() && text[p] != '"'; p++) {
        if (text[p] == '\\' && p + 1 < text.size()) p++;   // \\ and \/
        lib += text[p];
    }
    if (lib.empty()) return false;
    std::wstring path(lib.begin(), lib.end());
    bool absolute = path.size() > 1 && (path[1] == L':' || (path[0] == L'\\' && path[1] == L'\\'));
    if (!absolute) path = DirOf(json) + path;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos = {};
    IMAGE_FILE_HEADER fh = {};
    DWORD got = 0, sig = 0;
    bool ok = ReadFile(h, &dos, sizeof(dos), &got, nullptr) && got == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
              SetFilePointer(h, dos.e_lfanew, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
              ReadFile(h, &sig, sizeof(sig), &got, nullptr) && sig == IMAGE_NT_SIGNATURE &&
              ReadFile(h, &fh, sizeof(fh), &got, nullptr) && got == sizeof(fh) && fh.Machine == IMAGE_FILE_MACHINE_I386;
    CloseHandle(h);
    return ok;
}

// SteamVR's folder (openvrpaths.vrpath, written by SteamVR: "runtime" : [ "<folder>" ]).
static std::wstring SteamVRFolder()
{
    wchar_t la[MAX_PATH];
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) return L"";
    FILE* f = _wfopen((std::wstring(la) + L"\\openvr\\openvrpaths.vrpath").c_str(), L"rb");
    if (!f) return L"";
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < 65536) text.append(buf, n);
    fclose(f);
    size_t p = text.find("\"runtime\"");
    if (p == std::string::npos || (p = text.find('[', p)) == std::string::npos || (p = text.find('"', p)) == std::string::npos)
        return L"";
    std::string dir;
    for (p++; p < text.size() && text[p] != '"'; p++) {
        if (text[p] == '\\' && p + 1 < text.size()) p++;
        dir += text[p];
    }
    if (dir.empty()) return L"";
    int wn = MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0);
    std::wstring w(wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, &w[0], wn);
    w.resize(wcslen(w.c_str()));
    if (!w.empty() && w.back() != L'\\' && w.back() != L'/') w += L'\\';
    return w;
}

static std::wstring Find32BitRuntime(const std::wstring& active64);

// Once: a 32-bit runtime manifest set as XR_RUNTIME_JSON, if none is registered for 32-bit apps. True if one was set.
static bool UseA32BitRuntime()
{
    static bool tried;
    if (tried) return false;
    tried = true;
    wchar_t env[8];
    if (GetEnvironmentVariableW(L"XR_RUNTIME_JSON", env, 8)) return false;   // the user's own choice
    const wchar_t* kKey = L"SOFTWARE\\Khronos\\OpenXR\\1";
    std::wstring active64 = RegString(HKEY_LOCAL_MACHINE, kKey, L"ActiveRuntime", KEY_WOW64_64KEY);
    std::wstring active32 = RegString(HKEY_LOCAL_MACHINE, kKey, L"ActiveRuntime", KEY_WOW64_32KEY);
    if (!active32.empty() && Is32BitRuntimeManifest(active32)) return false;   // registered - just not running yet
    Log("vr: no OpenXR runtime for 32-bit apps (32-bit ActiveRuntime '%ls', 64-bit '%ls') - looking for a 32-bit one",
        active32.c_str(), active64.c_str());
    std::wstring use = Find32BitRuntime(active64);
    if (use.empty()) {
        Log("vr: no 32-bit OpenXR runtime found - the game is 32-bit and needs one (SteamVR, Virtual Desktop)");
        return false;
    }
    SetEnvironmentVariableW(L"XR_RUNTIME_JSON", use.c_str());
    Log("vr: using the 32-bit runtime %ls", use.c_str());
    return true;
}

// A 32-bit runtime manifest: the 64-bit active runtime's own 32-bit build, one registered for 32-bit apps but not
// active, SteamVR's. Empty if none.
static std::wstring Find32BitRuntime(const std::wstring& active64)
{
    std::vector<std::wstring> cand;
    // the active runtime's own 32-bit build, next to it (SteamVR: steamxr_win32.json, Virtual Desktop: *-32.json)
    std::wstring dir = DirOf(active64);
    if (!dir.empty()) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"*.json").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do cand.push_back(dir + fd.cFileName); while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    // runtimes registered for 32-bit apps but not active
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1\\AvailableRuntimes", 0, KEY_READ | KEY_WOW64_32KEY, &k) ==
        ERROR_SUCCESS) {
        wchar_t name[MAX_PATH * 2];
        for (DWORD i = 0;; i++) {
            DWORD nlen = MAX_PATH * 2, type = 0, val = 1, vlen = sizeof(val);
            if (RegEnumValueW(k, i, name, &nlen, nullptr, &type, (BYTE*)&val, &vlen) != ERROR_SUCCESS) break;
            if (type == REG_DWORD && val == 0) cand.push_back(name);
        }
        RegCloseKey(k);
    }
    std::wstring svr = SteamVRFolder();
    if (!svr.empty()) cand.push_back(svr + L"steamxr_win32.json");
    for (const std::wstring& c : cand)
        if (Is32BitRuntimeManifest(c)) return c;
    return L"";
}

// Called on the first Present with the game's D3D11 device (never from DllMain or at startup).
static uint32_t g_maxLayers;   // the runtime's limit on composition layers (marks beyond it are left out)

static bool InitXR(ID3D11Device* dev)
{
    g_retryLater = false;
    if (!xr.instance) {
        XrResult r = CreateXrInstance();
        if (r == XR_ERROR_RUNTIME_UNAVAILABLE && UseA32BitRuntime()) r = CreateXrInstance();
        if (XR_FAILED(r)) {
            // no runtime running (e.g. the Virtual Desktop streamer closed) - keep polling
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
    g_maxLayers = sp.graphicsProperties.maxLayerCount;
    Log("vr: headset found: %s (%u layers at most)", sp.systemName, g_maxLayers);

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
    HudInstall(dev);
    GfxInstall();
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

// Copies the game's back buffer into the next image of a swapchain (or, with scopeRect, a part of it into a
// size x size round lens image).
static bool CopyToChain(Chain& c, ID3D11Texture2D* bb, const float* scopeRect = nullptr, UINT size = 0)
{
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    UINT cw = scopeRect ? size : bd.Width, ch = scopeRect ? size : bd.Height;
    if (!c.sc || c.width != cw || c.height != ch)
        if (!CreateChain(c, cw, ch)) return false;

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
    if (srv) xr.blit.Draw(xr.device, imm, srv, c.rtvs[idx], c.width, c.height, xr.linearize, false, nullptr, false, false, nullptr,
                          false, scopeRect);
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
//   per flick (previous / next on the wheel's list, weapons.cpp) - its vertical axis is not the game's (the head looks up and down); right trigger = fire (RT), left
//   trigger = fine aim / boost (LT); A = jump; X = use / reload / pick up; B tapped = main ability (RB), B held = the
//   right hand's weapon wheel; the right stick click = second ability (LB); Y = the game's B (interact, skip a
//   cutscene, descend); the left stick click = transform (LS). The game's melee (RS) comes from a punch of the left hand
//   ([Input] MeleeGesture) - the right stick click is the second ability. The grips stay free for the hands (pickups, two-handed hold).
// - menus: the plain pad, with the grips as the bumpers (tabs).
// - the menu button: a short press = Start (pause); held 0.6 s = Back (gameplay: Focus, the objective).
#define kStickDeadzone (g_cfg.stickDeadzone)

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
    DWORD abilityAt = 0;    // a tap of B holds the main ability (RB) across input updates
    DWORD yAt = 0;           // Y held since (gameplay, [Input] LeftWheel)
    bool yHeld = false;      // ... long enough: the left hand's wheel, not a tap
    int yPulse = 0;          // a tap of Y: the game's B for a few updates
    int aPulse = 0;          // the designator's trigger: the game's A (the strike called) for a few updates
    int lxDir = 0;           // Menu + the left stick pushed left (-1) / right (1)
    bool rClickWas = false;
    DWORD dashAt = 0;        // the right stick click's press in robot form (DashAlongHead): LB held back until the aim turned
    int stickDir = 0;        // the right stick held up (1) or down (-1)
    int weaponPulse = 0;     // a flick of it: the game's next weapon (Y) for a few updates
    DWORD meleeAt = 0;       // last punch
    DWORD punchAt = 0;       // last punch that went to the game (meleeAt: a throw too)
    int meleePulse = 0;      // a punch: the game's melee (RS) for a few updates
    int scenePunch = 0;      // the same outside gameplay (a scene's RS prompt)
    DWORD skipAt = 0;        // B / Y held since then in a cinematic (the skip)
    bool skipSent = false;
    int skipPulse = 0;       // the game's B for SkipMatinee
    bool gripWas = false;    // the left grip squeezed
    bool equipHeld = false;  // ... at a belt pocket: its equipment is in the hand
    int equipSlot = 0;       // ... from the left pocket (0: the offensive one) or the right one (1: the defensive one)
    float equipAt[3] = {};   // where it was taken, from the head (tracking space, m)
    int equipPulse = 0;      // thrown: the game's offensive equipment (d-pad left) for a few updates
    int defPulse = 0;        // thrown: the game's defensive equipment (d-pad right) for a few updates
    bool grip1Was = false;   // the right grip squeezed
    bool use[2] = {};        // a grip squeeze that is the game's use button (X) while held
    bool menuCombo = false;  // the menu button opened / closed the settings menu: no Start / Back until let go
    bool afterMenu = false;  // the settings menu closed: A and the right trigger stay out of the game until let go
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

static int GetTouch(XrAction a)
{
    if (!a) return -1;
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    gi.action = a;
    XrActionStateBoolean s = { XR_TYPE_ACTION_STATE_BOOLEAN };
    if (XR_FAILED(xrGetActionStateBoolean(xr.session, &gi, &s)) || !s.isActive) return -1;
    return s.currentState ? 1 : 0;
}

// How bent the fingers of a free hand are (0 = straight, 1 = closed): index, middle, ring, thumb (TWFC-VR's). The
// trigger bends the index (resting on it: a little; lifted off: pointing), the grip the middle and ring fingers, and
// the thumb lies down while it touches the stick, the buttons or the thumb rest (lifted: thumbs up).
static float g_fingers[2][4] = { { 0.3f, 0.2f, 0.2f, 1.0f }, { 0.3f, 0.2f, 0.2f, 1.0f } };

static void UpdateFingers()
{
    for (int h = 0; h < 2; h++) {
        float trig = GetFloat(xr.trigger[h]), grip = GetFloat(xr.grip[h]);
        int tt = GetTouch(xr.triggerTouch[h]), th = GetTouch(xr.thumbTouch[h]);
        float index = trig > 0.02f ? 0.35f + 0.65f * trig : (tt == 0 ? 0.0f : 0.3f);
        float rest = 0.15f + 0.85f * grip;
        float thumb = th == 0 ? 0.0f : 1.0f;
        float want[4] = { index, rest, rest, thumb };
        for (int k = 0; k < 4; k++) g_fingers[h][k] += (want[k] - g_fingers[h][k]) * 0.5f;   // (a little smoothing)
    }
}

void VRFingerCurls(int hand, float out[4])
{
    for (int k = 0; k < 4; k++) out[k] = g_fingers[hand & 1][k];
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

static bool SettingsIsOpen();
static void SettingsOpen();
static void SettingsClose();
static void SettingsUpdate(DWORD now);
static volatile long g_dbgSettings = -1;   // debug "settings <0|1>"
void VRDebugSettings(int open) { g_dbgSettings = open; }
static bool WheelIsOpen();
static void WheelOpenHand(int hand);
static int WheelHand();
static void WheelCloseRight(bool choose);
static void WheelTrack();
static void WheelStepWeapon(int dir);
static bool MeleePunch();
static int LeftPocket();
static int LeftHipItem();   // the left hand at the belt: -1 nothing, 0 / 1 a pocket, 2 the designator
static bool LeftThrow();
static bool LeftFromHead(float out[3]);
static bool LocateSpace(XrSpace s, XrTime t, XrPosef& out);
static bool BombGrip(int h, bool pressed, bool down);   // the det-pack by the player (PlantByHand): a grip at it
static bool LeverPull(bool down0, bool down1, bool walk, float& stickY);   // a held lever pulled by the hand (LeverByHand)
static bool LeverCancelB();   // the game's B that cancels a lever's pull let go of
static bool LeverStart(bool fresh0, bool fresh1, bool down0, bool down1);   // a lever in front taken by the hand (LeverGrabStart)
static bool UpdateTurretGrips(float sq0, float sq1, bool& held, bool& exitX);   // a mounted turret's handles (TurretGrips)
static bool TransformGesture(bool down0, bool down1);   // both grips together at the chest spread apart (TransformGesture)
static std::atomic<DWORD> g_boostSteeringAt{0};
bool VRVehicleBoostSteering()
{
    DWORD at = g_boostSteeringAt.load();
    return at && GetTickCount() - at < 250;
}
static int GrapplePull(float& stickY);
static std::atomic<XrTime> g_lastDisplayTime{ 0 };
static std::atomic<XrDuration> g_displayPeriod{ 0 };   // (xrWaitFrame's: the headset's refresh)

// The engine's frame cap: the game's UGameEngine::GetMaxTickRate (vtable +0x148, RVA 0x845B50) ignores
// MaxSmoothedFrameRate and returns a constant 60 (.rdata RVA 0x1111ED0, read by other code too: not patched). Each
// game frame is one stereo pair, so at 60 a 72 / 90 / 120 Hz headset reprojected or judders. The function is hooked:
// with the headset the cap is VRFpsLimit, 0 = the headset's refresh rate (a cap stays: uncapped, vehicles misbehave);
// without it FpsLimit (0 = the game's own 60). PhysX keeps its fixed 1/60 s substeps (WorldInfo MaxPhysicsDeltaTime),
// so vehicle physics does not change with the cap (TWFC-VR's fly-off came from a held frame's ~0 delta time).
typedef float(__fastcall* PFN_MaxTickRate)(void* self, void* edx, float dt, int allowSmoothing);
static PFN_MaxTickRate g_origMaxTickRate;
static volatile float g_tickCap;   // 0 = the game's own
static float __fastcall HookMaxTickRate(void* self, void* edx, float dt, int allowSmoothing)
{
    float cap = g_tickCap;
    return cap > 0.0f ? cap : g_origMaxTickRate(self, edx, dt, allowSmoothing);
}
// The PhysX scene's timing (WorldInfo.PhysicsSceneTiming, PhysXTiming: bFixedTimeStep, TimeStep 1/60, MaxSubSteps 5).
// Fixed, the scene steps 1/60 s whenever that much time has gathered: at 90 frames/s some frames get no step, so a
// vehicle (its place comes from the physics) moves in a choppy 60 against the smooth view (MockXR, L02a: the place
// repeated every 3rd-4th frame), and a car held against a wall shook up to 11 units a frame and climbed ~80 (the
// vehicle code's per-frame forces of a frame without a step add up into the next one). Variable (the engine's other
// mode): each frame is stepped by its own time, in substeps of TimeStep at most. Set on the level's WorldInfo, found
// through the player's pawn.
static void ApplyPhysicsStep()
{
    static int offWI = -2, offTiming, tries;
    uintptr_t pawn = CameraPlayerPawn();
    if (!pawn) return;
    if (offWI < 0 && tries < 20) {   // (looked up with a pawn: at the title menu the lookup is not ready yet)
        tries++;
        offWI = PropOffset("Engine.Actor.WorldInfo");
        offTiming = PropOffset("Engine.WorldInfo.PhysicsSceneTiming");
        if ((offWI >= 0 && offTiming >= 0) || tries == 20)
            Log("vr: Actor.WorldInfo +%X, WorldInfo.PhysicsSceneTiming +%X", offWI, offTiming);
    }
    if (offWI < 0 || offTiming < 0) return;
    uintptr_t wi = ReadU32(pawn + offWI);
    if (!wi) return;
    bool ok;
    uint32_t flags = ReadU32(wi + offTiming, &ok);
    uint32_t stepBits = ReadU32(wi + offTiming + 4);
    float step;
    memcpy(&step, &stepBits, 4);
    if (!ok || !(step > 0.001f && step < 0.1f)) return;   // (not the struct as known)
    uint32_t want = g_cfg.physicsVariableStep ? (flags & ~1u) : (flags | 1u);
    if (want != flags) *(volatile uint32_t*)(wi + offTiming) = want;
    static int gameSubs;
    int subs = (int)ReadU32(wi + offTiming + 8);
    if (subs < 1 || subs > 100) subs = 0;   // (not the struct as known)
    if (subs && !gameSubs) gameSubs = subs;
    int wantSubs = g_cfg.physicsMaxSubSteps > 0 ? (g_cfg.physicsMaxSubSteps < 100 ? g_cfg.physicsMaxSubSteps : 100) : gameSubs;
    if (subs && wantSubs && subs != wantSubs) *(volatile int*)(wi + offTiming + 8) = subs = wantSubs;
    static uintptr_t toldWi;
    static uint32_t toldFlags = ~0u;
    static int toldSubs = -1;
    if (wi != toldWi || want != toldFlags || subs != toldSubs) {
        toldWi = wi; toldFlags = want; toldSubs = subs;
        Log("vr: physics %s step (%.4f s), %d substeps a frame at most (%.3f s)", want & 1 ? "fixed" : "variable", step, subs,
            step * (float)subs);
    }
}

static void ApplyFpsCap()
{
    static int hooked;   // 0 not yet, 1 hooked, -1 not this build
    if (!hooked) {
        uint8_t* t = (uint8_t*)GetModuleHandleW(nullptr) + 0x845B50;
        static const uint8_t ex[] = { 0xD9, 0x05 }, ex2[] = { 0xC2, 0x08, 0x00 };   // fld dword [abs]; ret 8
        hooked = !memcmp(t, ex, sizeof ex) && !memcmp(t + 6, ex2, sizeof ex2) &&
                 MH_CreateHook(t, (void*)HookMaxTickRate, (void**)&g_origMaxTickRate) == MH_OK &&
                 MH_EnableHook(t) == MH_OK ? 1 : -1;
        Log(hooked > 0 ? "vr: GetMaxTickRate hooked (frame cap)" : "vr: GetMaxTickRate not found - the game's 60 fps cap stays");
    }
    if (hooked < 0) return;
    float want = g_cfg.fpsLimit;
    if (VRIsRunning()) {
        XrDuration p = g_displayPeriod.load();
        want = g_cfg.vrFpsLimit > 0.0f ? g_cfg.vrFpsLimit : p > 0 ? floorf(1e9f / (float)p + 0.5f) : 0.0f;
    }
    if (want < 20.0f || want > 400.0f) want = 0.0f;   // (0 or out of range: the game's own)
    static float told = -1.0f;
    g_tickCap = want;
    if (want != told) { told = want; Log("vr: engine frame cap %.1f", want > 0.0f ? want : 60.0f); }
}

// ---------------------------------------------------------------------------------------------
// Two-handed hold (TWFC-VR's): the left grip squeezed at the held gun's front - TwoHandReach in front of the right
// controller, within TwoHandRadius - holds it with both hands until let go: the barrel then runs from the right hand
// to the left one (Gunstock=2: the right hand's sideways shake damped). The left grip then is no equipment, use or
// pull, the left hand no punch. WeaponSmoothing filters the gun's turn (a slow turn hard, a fast flick hardly).
static volatile bool g_twoHand;
static volatile bool g_handsSwapped;   // the controllers' roles are swapped: the gun is in the left hand (ApplyHandSwap)
bool VRHandsSwapped() { return g_handsSwapped; }
static volatile bool g_raised;   // the gun held with both hands in front of the face, pointing where you look
bool VRTwoHanded() { return g_twoHand; }

static XrQuaternionf QMul(const XrQuaternionf& a, const XrQuaternionf& b)
{
    return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
             a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
}
static XrQuaternionf QConj(const XrQuaternionf& q) { return { -q.x, -q.y, -q.z, q.w }; }
static XrVector3f QRot(const XrQuaternionf& q, XrVector3f v)
{
    XrVector3f t = { 2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x) };
    return { v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z),
             v.z + q.w * t.z + (q.x * t.y - q.y * t.x) };
}
// Rotation taking direction a onto direction b.
static XrQuaternionf QFromTo(XrVector3f a, XrVector3f b)
{
    float la = sqrtf(a.x * a.x + a.y * a.y + a.z * a.z), lb = sqrtf(b.x * b.x + b.y * b.y + b.z * b.z);
    if (la < 1e-4f || lb < 1e-4f) return { 0, 0, 0, 1 };
    a = { a.x / la, a.y / la, a.z / la };
    b = { b.x / lb, b.y / lb, b.z / lb };
    float d = a.x * b.x + a.y * b.y + a.z * b.z;
    if (d < -0.999f) return { 0, 0, 0, 1 };   // opposite: not a hold anyone does
    XrQuaternionf q = { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x, 1.0f + d };
    float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return { q.x / l, q.y / l, q.z / l, q.w / l };
}
static XrQuaternionf QSlerp(XrQuaternionf a, XrQuaternionf b, float t)
{
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = { -b.x, -b.y, -b.z, -b.w }; d = -d; }
    float wa = 1.0f - t, wb = t;
    if (d < 0.9995f) {
        float th = acosf(d), s = sinf(th);
        wa = sinf((1.0f - t) * th) / s;
        wb = sinf(t * th) / s;
    }
    XrQuaternionf q = { a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb };
    float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return { q.x / l, q.y / l, q.z / l, q.w / l };
}
static float QAngleDeg(const XrQuaternionf& a, const XrQuaternionf& b)
{
    float d = fabsf(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0f * acosf(d > 1.0f ? 1.0f : d) * 57.29578f;
}

// A gun in the right hand that the left one may hold too (robot form, no wheel, not put away).
// ---------------------------------------------------------------------------------------------
// How the gun sits in the right hand (TWFC-VR's GunGrip / Foregrip): a turn and a shift in the controller's aim axes
// applied to the right hand's aim and grip poses - the gun (and the game's hand on it) goes there. Per weapon class:
// ini section [Weapon.<class>] (GunGrip, Foregrip), else the global [VR] GunGrip / Foregrip. Foregrip: where the left
// hand holds the gun's front (relative to the right grip, aim axes) - the two-handed hold is taken there and the barrel
// lines up with it.
// Adjusting in the headset as in TWFC-VR (user, 2026-11-16: "I liked the weapon calibration in the old WFC mod"; before:
// "the old mod showed the two-handed hold's place and where the hand is as you move it against the gun - now it is
// blind", and "it must not end without a confirmation"): hold the menu button and press B (or the VR menu's "Adjust
// the weapon's grip"). The gun hand's grip held: the gun stays still where it is (GripApply gives the game the poses
// frozen at the squeeze) - move the hand under it and let go: the grip is where the hand is now (only the shift, or
// the hand's turn too after B). An orange dot shows where the hand really is meanwhile, a white one where the game's
// hand holds the gun (BuildGripMarks). The left grip at the green cube takes the front grip (where the left hand holds
// the gun with both) and moves it. The sticks turn the gun finely about its grip (the right one: left-right, up-down;
// the left one: the roll). A saves it for this weapon and ends, Y goes back to how it was, Menu + B cancels: nothing
// ends it but these (and the gun gone from the hand) - nothing is saved without A.
static std::mutex g_wgMutex;
static struct WeaponGrip {
    int version = -1;
    char cls[128] = "";
    bool grip = false, fore = false, scopeSet = false, aimSet = false;
    float gunGrip[7] = { 0, 0, 0, 1, 0, 0, 0 }, foregrip[3] = {}, scope[4] = {};   // scope: the lens' right, up, forward, size
    float aimTurn[2] = {};   // AimTurn: the shot's turn off the gun (degrees right, up; the right hand's)
} g_wg;
static struct GripCalib {
    volatile bool active = false;
    // the grip being set and the one it started from, as kept (the right hand's: GripAdjust mirrors it for the left)
    float edit[7] = { 0, 0, 0, 1, 0, 0, 0 }, start[7] = { 0, 0, 0, 1, 0, 0, 0 };
    float fore[3] = {}, foreStart[3] = {};   // the front grip being set (as kept) - and set at all (else TwoHandReach)
    bool foreSet = false, foreSetStart = false;
    // what the left grip holds / would take now: 0 nothing, 4 the front grip; at the take, in the gun's frame
    // (CalibLocate): the left hand and the front grip; grabFrozen: the gun was held still then
    volatile int grab = 0, hover = 0;
    XrVector3f l0p = {}, f0 = {};
    bool grabFrozen = false;
    // the gun hand's grip held: the gun still at the poses it had then (adjusted, LOCAL); rotate (B): let go, the hand's
    // turn is taken too (else only where it is)
    volatile bool frozen = false;
    bool rotate = false, holdWas = false;
    VRHandPose frozenAim = {}, frozenGrip = {};
    bool aWas = false, bWas = false, yWas = false, gripWas = false, turning = false, told = false;
    DWORD turnAt = 0;
    // the shot's own turn being set (AimTurn, as kept) and the one it started from; aimMode (the right stick click): the
    // sticks turn it, not the gun
    float aimEdit[2] = {}, aimStart[2] = {};
    bool aimMode = false, rcWas = false;
} g_calib;
static void HintPanelPlace();   // (the instructions panel while adjusting: the settings menu's quad)
static void HintPanelRedraw();

static int ReadIniFloats(const wchar_t* sec, const wchar_t* key, float* out, int n)
{
    wchar_t buf[256];
    GetPrivateProfileStringW(sec, key, L"", buf, 256, (ModDir() + L"tfocvr.ini").c_str());
    int k = 0;
    wchar_t* ctx = nullptr;
    for (wchar_t* t = wcstok_s(buf, L", ", &ctx); t && k < n; t = wcstok_s(nullptr, L", ", &ctx)) out[k++] = (float)_wtof(t);
    return k;
}

static std::wstring WeaponSection(const char* cls)
{
    std::wstring s = L"Weapon.";
    for (const char* c = cls; *c; c++) s += (wchar_t)*c;
    return s;
}

// the weapon in hand changed (or its section was saved): its own grip read again
static void GripRefresh()
{
    char cls[128] = "";
    int v = WeaponsInHandName(cls, sizeof cls);
    std::lock_guard<std::mutex> lock(g_wgMutex);
    if (v == g_wg.version) return;
    g_wg.version = v;
    strcpy_s(g_wg.cls, cls);
    g_wg.grip = g_wg.fore = g_wg.scopeSet = g_wg.aimSet = false;
    if (!cls[0]) return;
    std::wstring sec = WeaponSection(cls);
    float g[7], f[3], s[4], at[2];
    if (ReadIniFloats(sec.c_str(), L"AimTurn", at, 2) == 2 && fabsf(at[0]) + fabsf(at[1]) > 0.01f) {
        g_wg.aimTurn[0] = std::min(std::max(at[0], -45.0f), 45.0f);
        g_wg.aimTurn[1] = std::min(std::max(at[1], -45.0f), 45.0f);
        g_wg.aimSet = true;
    }
    if (ReadIniFloats(sec.c_str(), L"Scope", s, 4) == 4 && s[3] > 0.005f) {
        memcpy(g_wg.scope, s, sizeof s);
        g_wg.scopeSet = true;
    }
    if (ReadIniFloats(sec.c_str(), L"GunGrip", g, 7) == 7 && g[0] * g[0] + g[1] * g[1] + g[2] * g[2] + g[3] * g[3] > 0.5f) {
        memcpy(g_wg.gunGrip, g, sizeof g);
        g_wg.grip = true;
    }
    if (ReadIniFloats(sec.c_str(), L"Foregrip", f, 3) == 3 && f[0] * f[0] + f[1] * f[1] + f[2] * f[2] > 0.0025f) {
        memcpy(g_wg.foregrip, f, sizeof f);
        g_wg.fore = true;
    }
    Log("vr: grip for %s: %s, front grip %s, aim %s (%.1f right, %.1f up deg)", cls, g_wg.grip ? "its own" : "the global one",
        g_wg.fore ? "its own" : g_cfg.foregripSet ? "the global one" : "TwoHandReach", g_wg.aimSet ? "its own" : "along the gun",
        g_wg.aimTurn[0], g_wg.aimTurn[1]);
}

static void GripFor(float g[7])
{
    std::lock_guard<std::mutex> lock(g_wgMutex);
    memcpy(g, g_calib.active ? g_calib.edit : g_wg.grip ? g_wg.gunGrip : g_cfg.gunGrip, 7 * sizeof(float));
}

// the front grip (relative to the right grip, aim axes); false: none set (TwoHandReach along the barrel)
static bool ForegripFor(float f[3])
{
    std::lock_guard<std::mutex> lock(g_wgMutex);
    const float* s = g_calib.active ? (g_calib.foreSet ? g_calib.fore : nullptr)
                   : g_wg.fore ? g_wg.foregrip : g_cfg.foregripSet ? g_cfg.foregrip : nullptr;
    if (s) memcpy(f, s, 3 * sizeof(float));
    if (s && g_handsSwapped) f[0] = -f[0];   // (the gun in the left hand: mirrored)
    return s != nullptr;
}

// a gun in the right hand (robot form)
static bool GunInRightHand() { return WeaponsRobotForm() && !VRRightEmpty() && !BodyRightHandFree(); }

// the grip applied to the right hand's raw aim / grip poses: the gun (the aim, and the grip the game's hand holds it
// by) turned about the grip and shifted, as one
static void GripAdjust(VRHandPose& aim, VRHandPose& grip)
{
    if (!aim.valid) return;
    float g[7];
    GripFor(g);
    if (g_handsSwapped) { g[1] = -g[1]; g[2] = -g[2]; g[4] = -g[4]; }   // (the left hand: the right hand's grip mirrored)
    XrQuaternionf q = { aim.qx, aim.qy, aim.qz, aim.qw };
    XrQuaternionf r = QMul(q, { g[0], g[1], g[2], g[3] });
    XrQuaternionf turn = QMul(r, QConj(q));   // (the turn in LOCAL space)
    XrVector3f d = QRot(q, { g[4], g[5], g[6] });
    XrVector3f pivot = grip.valid ? XrVector3f{ grip.px, grip.py, grip.pz } : XrVector3f{ aim.px, aim.py, aim.pz };
    XrVector3f a = QRot(turn, { aim.px - pivot.x, aim.py - pivot.y, aim.pz - pivot.z });
    aim.px = pivot.x + a.x + d.x; aim.py = pivot.y + a.y + d.y; aim.pz = pivot.z + a.z + d.z;
    aim.qx = r.x; aim.qy = r.y; aim.qz = r.z; aim.qw = r.w;
    if (grip.valid) {
        XrQuaternionf gq = QMul(turn, { grip.qx, grip.qy, grip.qz, grip.qw });
        grip.px += d.x; grip.py += d.y; grip.pz += d.z;
        grip.qx = gq.x; grip.qy = gq.y; grip.qz = gq.z; grip.qw = gq.w;
    }
}

// LocateEyes: the right hand's poses as the gun is held (while adjusting: as it is being set)
static void GripApply(VRHandPose& aim, VRHandPose& grip)
{
    static int said = -1;
    int state = g_calib.active ? 2 : GunInRightHand() ? 1 : 0;
    if (state != said) {
        said = state;
        float g[7];
        GripFor(g);
        Log("vr: gun grip %s (turn %.3f %.3f %.3f %.3f, shift %.3f %.3f %.3f m)", state == 2 ? "being adjusted" : state ? "on" : "off (no gun)",
            g[0], g[1], g[2], g[3], g[4], g[5], g[6]);
    }
    if (g_calib.active) {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        if (g_calib.frozen) { aim = g_calib.frozenAim; grip = g_calib.frozenGrip; return; }   // (held still)
    }
    if (g_calib.active || GunInRightHand()) GripAdjust(aim, grip);
}

static bool LocateHandPose(XrSpace s, XrTime t, VRHandPose& out)
{
    XrPosef p;
    out = {};
    if (!s || !LocateSpace(s, t, p)) return false;
    out = { true, p.position.x, p.position.y, p.position.z, p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w };
    return true;
}

static void WriteIniFloats(const wchar_t* sec, const wchar_t* key, const float* v, int n)
{
    wchar_t buf[256] = L"";
    for (int i = 0; i < n; i++) swprintf_s(buf + wcslen(buf), 256 - wcslen(buf), i ? L",%.4f" : L"%.4f", v[i]);
    WritePrivateProfileStringW(sec, key, buf, (ModDir() + L"tfocvr.ini").c_str());
}

static const float kCalibPick = 0.12f;   // the green cube (the front grip) this near the left hand is taken (m)

static XrVector3f CalAdd(XrVector3f a, XrVector3f b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static XrVector3f CalSub(XrVector3f a, XrVector3f b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static float CalLen(XrVector3f a) { return sqrtf(a.x * a.x + a.y * a.y + a.z * a.z); }
static XrQuaternionf CalAxis(XrVector3f axis, float rad)
{
    float l = CalLen(axis), s = sinf(rad * 0.5f);
    if (l < 1e-5f) return { 0, 0, 0, 1 };
    return { axis.x / l * s, axis.y / l * s, axis.z / l * s, cosf(rad * 0.5f) };
}

// [Weapon.<class>] AimTurn: where the gun shoots turned off where it points (headset feedback 2026-11-17, item 4: "set
// the aim apart from the model's direction - some guns' reticle is off the gun - and save it"). The gun model and the
// hand on it keep the aim pose (GunGrip); the shot, the reticle and the sniper's lens go along it turned so many
// degrees right and up (in the gun's own axes; mirrored with the gun in the left hand). Set in the grip adjustment:
// the right stick click, then the sticks.
static bool AimTurnFor(float t[2])
{
    std::lock_guard<std::mutex> lock(g_wgMutex);
    const float* s = g_calib.active ? g_calib.aimEdit : g_wg.aimSet ? g_wg.aimTurn : nullptr;
    t[0] = s ? s[0] : 0.0f;
    t[1] = s ? s[1] : 0.0f;
    return t[0] != 0.0f || t[1] != 0.0f;
}

// LocateEyes: the gun hand's aim (as the gun sits) turned to where it shoots
static VRHandPose ShotPose(const VRHandPose& aim)
{
    float t[2];
    if (!aim.valid || !(g_calib.active || GunInRightHand()) || !AimTurnFor(t)) return aim;
    const float m = g_handsSwapped ? -1.0f : 1.0f, k = 0.0174533f;
    XrQuaternionf q = QMul({ aim.qx, aim.qy, aim.qz, aim.qw },
                           QMul(CalAxis({ 0, 1, 0 }, -m * t[0] * k), CalAxis({ 1, 0, 0 }, t[1] * k)));   // (right: -Y)
    VRHandPose s = aim;
    s.qx = q.x; s.qy = q.y; s.qz = q.z; s.qw = q.w;
    return s;
}

// The gun as it is being set, in the gun hand's own frame (its raw grip at 0, its raw aim axes): the turn gq, the grip
// point s (where the game's hand holds it) and the front grip f (from s, in the gun's axes; when none is set,
// TwoHandReach along the barrel from the aim, as LeftAtForegrip takes it).
static void CalibGun(const VRHandPose& aim, const VRHandPose& grip, XrQuaternionf& gq, XrVector3f& s, XrVector3f& f)
{
    const float m = g_handsSwapped ? -1.0f : 1.0f;   // (kept as the right hand's: mirrored for the left)
    bool fs;
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        const float* g = g_calib.edit;
        gq = { g[0], m * g[1], m * g[2], g[3] };
        s = { m * g[4], g[5], g[6] };
        f = { m * g_calib.fore[0], g_calib.fore[1], g_calib.fore[2] };
        fs = g_calib.foreSet;
    }
    if (!fs) {
        XrVector3f a0 = QRot(QConj({ aim.qx, aim.qy, aim.qz, aim.qw }), { aim.px - grip.px, aim.py - grip.py, aim.pz - grip.pz });
        f = { a0.x, a0.y, a0.z - g_cfg.twoHandReach };
    }
}

// The gun hand and the gun now (LOCAL): the raw poses, the gun as set in their frame (CalibGun), and the gun itself -
// its grip point (where the game's hand holds it) and axes (the adjusted aim's), held still while frozen - with the
// front grip on it
struct CalibFrame {
    VRHandPose aim, grip;
    XrQuaternionf gq, rot;
    XrVector3f s, f, at, front;
};
static bool CalibLocate(CalibFrame& c)
{
    XrTime t = g_lastDisplayTime.load();
    if (!t || !LocateHandPose(xr.aimSpace[1], t, c.aim) || !LocateHandPose(xr.gripSpace[1], t, c.grip)) return false;
    CalibGun(c.aim, c.grip, c.gq, c.s, c.f);
    XrQuaternionf rq = { c.aim.qx, c.aim.qy, c.aim.qz, c.aim.qw };
    bool frozen;
    VRHandPose fa, fg;
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        frozen = g_calib.frozen;
        fa = g_calib.frozenAim; fg = g_calib.frozenGrip;
    }
    if (frozen) {
        c.at = { fg.px, fg.py, fg.pz };
        c.rot = { fa.qx, fa.qy, fa.qz, fa.qw };
    } else {
        c.at = CalAdd({ c.grip.px, c.grip.py, c.grip.pz }, QRot(rq, c.s));   // (as GripAdjust: the grip shifted)
        c.rot = QMul(rq, c.gq);
    }
    c.front = CalAdd(c.at, QRot(c.rot, c.f));
    return true;
}

// the gun set (in CalibGun's terms; f: the front grip too)
static void CalibSetGun(XrQuaternionf gq, XrVector3f s, const XrVector3f* f)
{
    float l = sqrtf(gq.x * gq.x + gq.y * gq.y + gq.z * gq.z + gq.w * gq.w);
    if (!(l > 0.5f)) return;
    if (gq.w < 0) l = -l;   // (kept with w >= 0)
    const float m = g_handsSwapped ? -1.0f : 1.0f;
    std::lock_guard<std::mutex> lock(g_wgMutex);
    float* g = g_calib.edit;
    g[0] = gq.x / l; g[1] = m * gq.y / l; g[2] = m * gq.z / l; g[3] = gq.w / l;
    g[4] = m * s.x; g[5] = s.y; g[6] = s.z;
    if (f) {
        g_calib.fore[0] = m * f->x; g_calib.fore[1] = f->y; g_calib.fore[2] = f->z;
        g_calib.foreSet = true;
    }
}

static void CalibLogSet(const char* what)
{
    float g[7], f[3], at[2];
    bool fs;
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        memcpy(g, g_calib.edit, sizeof g);
        memcpy(f, g_calib.fore, sizeof f);
        memcpy(at, g_calib.aimEdit, sizeof at);
        fs = g_calib.foreSet;
    }
    char front[64] = "TwoHandReach";
    if (fs) sprintf_s(front, "%.3f %.3f %.3f m", f[0], f[1], f[2]);
    float ang = 2.0f * acosf(fminf(fabsf(g[3]), 1.0f)) * 57.29578f;
    Log("vr: grip adjustment: %s - turn %.4f %.4f %.4f %.4f (%.1f deg), shift %.3f %.3f %.3f m, front grip %s, the aim "
        "%.1f right %.1f up deg off the gun", what, g[0], g[1], g[2], g[3], ang, g[4], g[5], g[6], front, at[0], at[1]);
}

// on / cancel; true: it is on now (false with no gun in the hand: nothing to adjust)
static bool GripCalibToggle()
{
    if (g_calib.active) {
        { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.active = g_calib.frozen = false; g_calib.grab = 0; }
        VRHaptic(1, 0.3f, 0.08f);
        Log("vr: grip adjustment cancelled - nothing saved");
        return false;
    }
    if (!g_lastDisplayTime.load() || !GunInRightHand()) {
        VRHaptic(1, 0.2f, 0.25f);
        Log("vr: grip adjustment not started (no gun in the hand)");
        return false;
    }
    float g[7], f[3] = {}, at[2];
    GripFor(g);
    bool fs = ForegripFor(f);
    if (fs && g_handsSwapped) f[0] = -f[0];   // (as kept)
    AimTurnFor(at);
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        memcpy(g_calib.edit, g, sizeof g);
        memcpy(g_calib.start, g, sizeof g);
        memcpy(g_calib.fore, f, sizeof f);
        memcpy(g_calib.foreStart, f, sizeof f);
        g_calib.foreSet = g_calib.foreSetStart = fs;
        memcpy(g_calib.aimEdit, at, sizeof at);
        memcpy(g_calib.aimStart, at, sizeof at);
        g_calib.aimMode = false;
        g_calib.rcWas = true;
        g_calib.grab = g_calib.hover = 0;
        g_calib.aWas = g_calib.bWas = g_calib.yWas = g_calib.gripWas = g_calib.holdWas = true;   // (held already: nothing)
        g_calib.turning = g_calib.told = g_calib.frozen = g_calib.rotate = false;
        g_calib.turnAt = 0;
        g_calib.active = true;
    }
    HintPanelPlace();
    VRHaptic(0, 0.5f, 0.1f);
    VRHaptic(1, 0.5f, 0.1f);
    Log("vr: grip adjustment on - the gun hand's grip held: the gun stays still, the hand moves under it, let go: the "
        "grip is there; the left grip at the green cube moves the front grip; the sticks turn it (after the right stick "
        "click: the aim, where it shoots); B: the hand's turn too; A saves and ends, Y undoes, Menu + B cancels");
    CalibLogSet("from");
    return true;
}

// the gun hand's grip let go (c: located while held still): the grip is where the hand is now - the gun stays where it
// was held (its grip point; its turn too with rotate, else the hand's turn in it as before)
static void CalibRelease(const CalibFrame& c)
{
    XrQuaternionf iq = QConj({ c.aim.qx, c.aim.qy, c.aim.qz, c.aim.qw });
    VRHandPose fa, fg;
    bool rotate = g_calib.rotate;
    { std::lock_guard<std::mutex> lock(g_wgMutex); fa = g_calib.frozenAim; fg = g_calib.frozenGrip; }
    XrVector3f s = QRot(iq, { fg.px - c.grip.px, fg.py - c.grip.py, fg.pz - c.grip.pz });
    XrQuaternionf gq = rotate ? QMul(iq, { fa.qx, fa.qy, fa.qz, fa.qw }) : c.gq;
    CalibSetGun(gq, s, nullptr);
    { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.frozen = false; }
    VRHaptic(1, 0.35f, 0.04f);
    char what[96];
    sprintf_s(what, "the hand moved under the gun %.1f cm%s", CalLen(CalSub(s, c.s)) * 100.0f, rotate ? ", turned too" : "");
    CalibLogSet(what);
}

// UpdateInput, every frame while adjusting: hold (the gun hand's grip) holds the gun still - let go, the grip is where
// the hand is (CalibRelease); squeeze (the left grip, a new squeeze at the green cube) takes the front grip and moves
// it; the sticks (nothing held) turn the gun about its grip (25 degrees a second at full tilt)
static void GripCalibUpdate(bool squeeze, bool hold, XrVector2f ls, XrVector2f rs, DWORD now)
{
    CalibFrame c;
    if (!CalibLocate(c)) return;
    if (hold && !g_calib.holdWas && !g_calib.frozen) {   // a new squeeze: the gun held still as it is now
        VRHandPose fa = c.aim, fg = c.grip;
        GripAdjust(fa, fg);
        { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.frozenAim = fa; g_calib.frozenGrip = fg; g_calib.frozen = true; }
        VRHaptic(1, 0.5f, 0.05f);
        Log("vr: grip adjustment: the gun held still (the gun hand's grip) - move the hand under it and let go%s",
            g_calib.rotate ? " (its turn taken too)" : "");
        CalibLocate(c);
    } else if (!hold && g_calib.frozen) {
        CalibRelease(c);
        CalibLocate(c);
    }
    g_calib.holdWas = hold;
    const bool frozen = g_calib.frozen;
    VRHandPose left;
    XrTime t = g_lastDisplayTime.load();
    bool haveLeft = LocateHandPose(xr.gripSpace[0], t, left);
    if (!g_calib.told) {   // (where the marks are, LOCAL - the log, the tests)
        g_calib.told = true;
        Log("vr: grip adjustment marks (LOCAL m): the grip %.3f %.3f %.3f, front grip %.3f %.3f %.3f, the controller %.3f "
            "%.3f %.3f, the left hand %.3f %.3f %.3f", c.at.x, c.at.y, c.at.z, c.front.x, c.front.y, c.front.z,
            c.grip.px, c.grip.py, c.grip.pz, left.px, left.py, left.pz);
    }
    // the left hand in the gun's frame (from its grip point, its axes)
    XrVector3f lg = haveLeft ? QRot(QConj(c.rot), CalSub({ left.px, left.py, left.pz }, c.at)) : XrVector3f{};
    float nearest = haveLeft ? CalLen(CalSub(lg, c.f)) : 1e9f;
    int hover = nearest < kCalibPick ? 4 : 0;
    if (squeeze && !g_calib.gripWas && haveLeft) {   // a new squeeze: takes the front grip if it is there
        g_calib.grab = hover;
        g_calib.l0p = lg; g_calib.f0 = c.f; g_calib.grabFrozen = frozen;
        VRHaptic(0, hover ? 0.5f : 0.15f, hover ? 0.05f : 0.02f);
        if (hover) Log("vr: grip adjustment: the left grip takes the front grip (%.1f cm from it)", nearest * 100.0f);
        else Log("vr: grip adjustment: the left grip takes nothing (the green cube %.1f cm away)", nearest * 100.0f);
    } else if (g_calib.grab && (!squeeze || !haveLeft)) {
        g_calib.grab = 0;
        VRHaptic(0, 0.25f, 0.03f);
        CalibLogSet("the front grip let go");
    }
    g_calib.gripWas = squeeze;
    const int grab = g_calib.grab;
    g_calib.hover = grab ? grab : hover;
    if (grab == 4) {   // the front grip: where the hand goes, on the gun
        if (g_calib.grabFrozen != frozen) { g_calib.l0p = lg; g_calib.f0 = c.f; g_calib.grabFrozen = frozen; }   // (the gun let go meanwhile)
        XrVector3f nf = CalAdd(g_calib.f0, CalSub(lg, g_calib.l0p));
        CalibSetGun(c.gq, c.s, &nf);
    }
    // the sticks (nothing held): the right one turns the barrel left-right / up-down in the hand's axes, the left one
    // rolls the gun about its barrel - all about the grip
    float dt = g_calib.turnAt ? (now - g_calib.turnAt) * 0.001f : 0.0f;
    g_calib.turnAt = now;
    if (dt > 0.1f) dt = 0.1f;
    auto axis = [](float v) { return fabsf(v) < 0.25f ? 0.0f : (v - (v > 0 ? 0.25f : -0.25f)) / 0.75f; };
    if (g_calib.aimMode) {   // the aim (where it shoots) turned off the gun: the right stick, 8 degrees a second at full tilt
        const float ar = axis(rs.x) * (g_handsSwapped ? -1.0f : 1.0f), au = axis(rs.y);   // (kept as the right hand's)
        const bool aimTurn = !grab && (ar != 0 || au != 0);
        if (aimTurn && dt > 0) {
            std::lock_guard<std::mutex> lock(g_wgMutex);
            g_calib.aimEdit[0] = std::min(std::max(g_calib.aimEdit[0] + ar * 8.0f * dt, -45.0f), 45.0f);
            g_calib.aimEdit[1] = std::min(std::max(g_calib.aimEdit[1] + au * 8.0f * dt, -45.0f), 45.0f);
        }
        if (g_calib.turning && !aimTurn) CalibLogSet("the aim turned by the stick");
        g_calib.turning = aimTurn;
        return;
    }
    float yaw = -axis(rs.x), pitch = axis(rs.y), roll = axis(ls.x);
    bool turn = !grab && !frozen && (yaw != 0 || pitch != 0 || roll != 0);
    if (turn && dt > 0) {
        const float k = 25.0f * 0.0174533f * dt;
        XrQuaternionf q = QMul(QMul(CalAxis({ 0, 1, 0 }, yaw * k), CalAxis({ 1, 0, 0 }, pitch * k)), c.gq);
        q = QMul(CalAxis(QRot(q, { 0, 0, -1 }), roll * k), q);
        CalibSetGun(q, c.s, nullptr);
    }
    if (g_calib.turning && !turn) CalibLogSet("turned by the sticks");
    g_calib.turning = turn;
}

// B: the hand's turn taken too when the gun hand's grip is let go (or only where it is)
static void GripCalibRotate()
{
    g_calib.rotate = !g_calib.rotate;
    HintPanelRedraw();
    VRHaptic(1, g_calib.rotate ? 0.5f : 0.25f, 0.04f);
    Log("vr: grip adjustment: B - %s", g_calib.rotate ? "the hand's turn taken too when let go" : "only where the hand is when let go");
}

// the right stick click: the sticks turn the aim (where it shoots, the red line) off the gun - or the gun again
static void GripCalibAimToggle()
{
    g_calib.aimMode = !g_calib.aimMode;
    if (g_calib.turning) CalibLogSet("turned by the sticks");
    g_calib.turning = false;
    HintPanelRedraw();
    VRHaptic(1, g_calib.aimMode ? 0.5f : 0.25f, 0.04f);
    Log("vr: grip adjustment: the right stick click - the sticks turn %s", g_calib.aimMode ?
        "the aim (where it shoots: the red line, the reticle) off the gun" : "the gun");
}

// Y: back to the grip it started from
static void GripCalibUndo()
{
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        memcpy(g_calib.edit, g_calib.start, sizeof g_calib.edit);
        memcpy(g_calib.fore, g_calib.foreStart, sizeof g_calib.fore);
        memcpy(g_calib.aimEdit, g_calib.aimStart, sizeof g_calib.aimEdit);
        g_calib.foreSet = g_calib.foreSetStart;
        g_calib.grab = 0;
        g_calib.frozen = false;
    }
    VRHaptic(1, 0.3f, 0.05f);
    CalibLogSet("back to how it was (Y)");
}

// A: the grip as set saved for this weapon ([Weapon.<class>] GunGrip; Foregrip when the front grip was set) and in use
static void GripCalibSave()
{
    if (g_calib.frozen) {   // (A with the gun still held: the hand's place taken first)
        CalibFrame c;
        if (CalibLocate(c)) CalibRelease(c);
        else { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.frozen = false; }
    }
    float g[7], f[3], at[2];
    bool fs;
    char cls[128];
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        memcpy(g, g_calib.edit, sizeof g);
        memcpy(f, g_calib.fore, sizeof f);
        memcpy(at, g_calib.aimEdit, sizeof at);
        fs = g_calib.foreSet;
        strcpy_s(cls, g_wg.cls);
    }
    std::wstring sec = cls[0] ? WeaponSection(cls) : L"VR";
    WriteIniFloats(sec.c_str(), L"GunGrip", g, 7);
    if (fs) WriteIniFloats(sec.c_str(), L"Foregrip", f, 3);
    const bool aimSet = cls[0] && fabsf(at[0]) + fabsf(at[1]) > 0.05f;   // (the aim: per weapon only)
    if (cls[0]) {
        if (aimSet) WriteIniFloats(sec.c_str(), L"AimTurn", at, 2);
        else WritePrivateProfileStringW(sec.c_str(), L"AimTurn", nullptr, (ModDir() + L"tfocvr.ini").c_str());
    }
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);   // (in use at once: no frame of the old one)
        if (cls[0]) {
            memcpy(g_wg.gunGrip, g, sizeof g);
            g_wg.grip = true;
            if (fs) { memcpy(g_wg.foregrip, f, sizeof f); g_wg.fore = true; }
            g_wg.aimSet = aimSet;
            g_wg.aimTurn[0] = aimSet ? at[0] : 0.0f;
            g_wg.aimTurn[1] = aimSet ? at[1] : 0.0f;
        } else {
            memcpy(g_cfg.gunGrip, g, sizeof g);
            if (fs) { memcpy(g_cfg.foregrip, f, sizeof f); g_cfg.foregripSet = 1; }
        }
    }
    CalibLogSet("saved (A)");
    { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.active = g_calib.frozen = false; g_calib.grab = 0; }
    VRHaptic(0, 0.8f, 0.15f);
    VRHaptic(1, 0.8f, 0.15f);
    Log("vr: grip saved in [%ls]%s%s", sec.c_str(), fs ? " with the front grip" : "", aimSet ? ", the aim turned off the gun" : "");
}

// the settings menu: this weapon's own grip removed (the global one again)
static bool GripReset()
{
    char cls[128];
    { std::lock_guard<std::mutex> lock(g_wgMutex); strcpy_s(cls, g_wg.cls); }
    if (!cls[0]) { Log("vr: grip reset - no weapon in the hand"); return false; }
    std::wstring sec = WeaponSection(cls), ini = ModDir() + L"tfocvr.ini";
    WritePrivateProfileStringW(sec.c_str(), L"GunGrip", nullptr, ini.c_str());
    WritePrivateProfileStringW(sec.c_str(), L"Foregrip", nullptr, ini.c_str());
    WritePrivateProfileStringW(sec.c_str(), L"AimTurn", nullptr, ini.c_str());
    { std::lock_guard<std::mutex> lock(g_wgMutex); g_wg.version = -1; }
    Log("vr: grip reset for [%ls]", sec.c_str());
    return true;
}

// [VR] The vehicle seat by hand (headset feedback 2026-11-15, item 7: "vehicle seat calibration: no numbers - move
// yourself relative to the vehicle with the grips, then save"). Menu + B in vehicle form (or the settings menu's "Adjust
// the vehicle seat"): the vehicle stands (nothing reaches the game), a grip squeezed takes hold of the world and pulls it -
// the hand pulled towards you moves you forward, down moves you up, sideways aside (the eyes' base on the vehicle goes
// against the hand, so the world point in the hand stays in it). It sets the view in use: the driver's seat, or the
// chase camera when that is on. A saves it for this vehicle form (camera.cpp: [Vehicle.<form>] Seat / Chase), Y goes
// back to how it was, B cancels; nothing is saved without A.
static struct SeatCalib {
    volatile bool active = false;
    int which = 0;                                   // 0 the driver's seat, 1 the chase camera
    float start[3] = {}, edit[3] = {}, e0[3] = {};   // forward up right uu: as it started, now, at the take
    int hand = -1;                                   // the grip holding the world (0 left, 1 right), -1 none
    XrVector3f h0 = {};                              // that hand at the take (LOCAL, m)
    bool aWas = false, bWas = false, yWas = false, gripWas[2] = {};
    char form[160] = "";
} g_seatCal;

static void SeatCalibLog(const char* what)
{
    Log("vr: seat adjustment - %s: the %s %.1f forward, %.1f up, %.1f right uu (%s)", what,
        g_seatCal.which ? "chase camera" : "seat", g_seatCal.edit[0], g_seatCal.edit[1], g_seatCal.edit[2], g_seatCal.form);
}

static bool SeatCalibToggle()
{
    if (g_seatCal.active) {
        g_seatCal.active = false;
        CameraVehicleViewEnd(false);
        VRHaptic(1, 0.3f, 0.08f);
        Log("vr: seat adjustment cancelled - nothing saved");
        return false;
    }
    float v[3];
    int chase = 0;
    if (!g_lastDisplayTime.load() || !CameraVehicleViewBegin(v, &chase, g_seatCal.form, sizeof g_seatCal.form)) {
        VRHaptic(1, 0.2f, 0.25f);
        Log("vr: seat adjustment not started (not in vehicle form in first person)");
        return false;
    }
    g_seatCal.which = chase;
    memcpy(g_seatCal.start, v, sizeof v);
    memcpy(g_seatCal.edit, v, sizeof v);
    g_seatCal.hand = -1;
    g_seatCal.aWas = g_seatCal.bWas = g_seatCal.yWas = true;   // (held already: does nothing)
    g_seatCal.gripWas[0] = g_seatCal.gripWas[1] = true;
    g_seatCal.active = true;
    HintPanelPlace();
    VRHaptic(0, 0.5f, 0.1f);
    VRHaptic(1, 0.5f, 0.1f);
    Log("vr: seat adjustment on (the %s of %s) - a grip pulls the world; A saves, Y undoes, B cancels",
        chase ? "chase camera" : "driver's seat", g_seatCal.form);
    SeatCalibLog("from");
    return true;
}

// UpdateInput, every frame while adjusting: a new squeeze of either grip (the other let go) takes hold of the world
static void SeatCalibUpdate(float lg, float rg)
{
    XrTime t = g_lastDisplayTime.load();
    const float g[2] = { lg, rg };
    for (int h = 0; h < 2; h++) {
        bool sq = g[h] > (g_seatCal.hand == h ? 0.4f : 0.6f);
        if (sq && !g_seatCal.gripWas[h] && g_seatCal.hand < 0) {
            VRHandPose p;
            if (t && LocateHandPose(xr.gripSpace[h], t, p)) {
                g_seatCal.hand = h;
                g_seatCal.h0 = { p.px, p.py, p.pz };
                memcpy(g_seatCal.e0, g_seatCal.edit, sizeof g_seatCal.e0);
                VRHaptic(h, 0.4f, 0.05f);
                SeatCalibLog(h ? "the right grip took the world" : "the left grip took the world");
            }
        } else if (g_seatCal.hand == h && !sq) {
            g_seatCal.hand = -1;
            VRHaptic(h, 0.25f, 0.04f);
            SeatCalibLog("let go");
        }
        g_seatCal.gripWas[h] = sq;
    }
    VRHandPose p;
    if (g_seatCal.hand < 0 || !t || !LocateHandPose(xr.gripSpace[g_seatCal.hand], t, p)) return;
    // the eyes against the hand (LOCAL = the body's axes: forward -z, right x, up y), in the vehicle's uu
    const float s = CameraWorldScale();
    const float dx = p.px - g_seatCal.h0.x, dy = p.py - g_seatCal.h0.y, dz = p.pz - g_seatCal.h0.z;
    float e[3] = { g_seatCal.e0[0] + dz * s, g_seatCal.e0[1] - dy * s, g_seatCal.e0[2] - dx * s };
    static const float lo[2][3] = { { -400, 0, -300 }, { -2500, -200, -800 } };
    static const float hi[2][3] = { { 400, 600, 300 }, { -50, 1500, 800 } };
    for (int i = 0; i < 3; i++) e[i] = fminf(fmaxf(e[i], lo[g_seatCal.which][i]), hi[g_seatCal.which][i]);
    memcpy(g_seatCal.edit, e, sizeof e);
    CameraVehicleViewSet(e);
}

static void SeatCalibUndo()
{
    memcpy(g_seatCal.edit, g_seatCal.start, sizeof g_seatCal.edit);
    g_seatCal.hand = -1;
    CameraVehicleViewSet(g_seatCal.edit);
    VRHaptic(0, 0.4f, 0.06f);
    SeatCalibLog("back to how it was");
}

static void SeatCalibSave()
{
    SeatCalibLog("saved");
    g_seatCal.active = false;
    CameraVehicleViewEnd(true);
    VRHaptic(0, 0.8f, 0.15f);
    VRHaptic(1, 0.8f, 0.15f);
}

// debug: "calib" = Menu + B, "calibok" = A (saves), "calibok 3" = Y (back to how it was), "calibok 2" = B (the turn too),
// "calibok 4" = the right stick click (the sticks turn the aim / the gun)
void VRDebugCalib(int confirm, int left)
{
    if (confirm) {
        if (g_calib.active) {
            if (left == 4) GripCalibAimToggle();
            else if (left == 3) GripCalibUndo();
            else if (left == 2) GripCalibRotate();
            else GripCalibSave();
        }
    }
    else GripCalibToggle();
}

static bool TwoHandGun()
{
    return g_cfg.twoHanded && WeaponsRobotForm() && !WheelIsOpen() && !VRRightEmpty() && !BodyRightHandFree();
}

// The left grip at the gun's front (UpdateInput, a new squeeze).
static bool LeftAtForegrip()
{
    XrTime t = g_lastDisplayTime.load();
    VRHandPose aim, grip, left;
    if (!t || !LocateHandPose(xr.aimSpace[1], t, aim) || !LocateHandPose(xr.gripSpace[0], t, left)) return false;
    LocateHandPose(xr.gripSpace[1], t, grip);
    GripAdjust(aim, grip);
    XrQuaternionf q = { aim.qx, aim.qy, aim.qz, aim.qw };
    float fg[3];
    XrVector3f f, from = { aim.px, aim.py, aim.pz };
    if (grip.valid && ForegripFor(fg)) { f = QRot(q, { fg[0], fg[1], fg[2] }); from = { grip.px, grip.py, grip.pz }; }
    else f = QRot(q, { 0, 0, -g_cfg.twoHandReach });
    float dx = left.px - from.x - f.x, dy = left.py - from.y - f.y, dz = left.pz - from.z - f.z;
    return dx * dx + dy * dy + dz * dz < g_cfg.twoHandRadius * g_cfg.twoHandRadius;
}

static struct GunPose {
    XrTime t = 0;
    bool filtered = false, damped = false;
    XrQuaternionf smooth = { 0, 0, 0, 1 };
    XrVector3f rear = {};
    DWORD logAt = 0;
} g_gp;

// The right hand's aim and grip poses (LOCAL) as the gun is held (LocateEyes, every located frame): the two-handed
// hold's turn and the smoothing applied about the grip.
static void GunPoseApply(VRHandPose& aim, VRHandPose& grip, const VRHandPose& left, const XrPosef& head, XrTime t)
{
    bool gun = TwoHandGun();
    if (!gun) g_twoHand = false;
    if (!aim.valid || !grip.valid || !gun) { g_gp.filtered = g_gp.damped = false; g_gp.t = t; return; }
    float dt = g_gp.t && t > g_gp.t ? (float)((t - g_gp.t) * 1e-9) : 0.0f;
    g_gp.t = t;
    if (dt > 0.1f) dt = 0.1f;
    const XrQuaternionf q0 = { aim.qx, aim.qy, aim.qz, aim.qw };
    XrVector3f rear = { grip.px, grip.py, grip.pz };
    XrQuaternionf q = q0;
    bool two = g_twoHand && left.valid;
    if (two && g_cfg.gunstock == 2) {   // the gun hand: along the barrel as it goes, sideways damped
        if (!g_gp.damped) { g_gp.rear = rear; g_gp.damped = true; }
        XrVector3f fwd = QRot(q0, { 0, 0, -1 });
        XrVector3f d = { rear.x - g_gp.rear.x, rear.y - g_gp.rear.y, rear.z - g_gp.rear.z };
        float along = d.x * fwd.x + d.y * fwd.y + d.z * fwd.z;
        float k = dt > 0.0f ? 1.0f - expf(-30.0f * dt) : 0.0f;
        g_gp.rear.x += fwd.x * along + (d.x - fwd.x * along) * k;
        g_gp.rear.y += fwd.y * along + (d.y - fwd.y * along) * k;
        g_gp.rear.z += fwd.z * along + (d.z - fwd.z * along) * k;
        rear = g_gp.rear;
    } else g_gp.damped = false;
    if (two) {   // the barrel (the aim's forward) along the line from the gun hand to the front hand
        float fg[3];
        XrVector3f fwd = QRot(q0, { 0, 0, -1 });
        if (ForegripFor(fg) && fg[0] * fg[0] + fg[1] * fg[1] + fg[2] * fg[2] > 0.0025f) fwd = QRot(q0, { fg[0], fg[1], fg[2] });
        XrVector3f to = { left.px - rear.x, left.py - rear.y, left.pz - rear.z };
        q = QMul(QFromTo(fwd, to), q0);
    }
    int stock = two ? g_cfg.gunstock : 0;
    if (two && stock == 1) {
        // the virtual butt at the shoulder (TWFC-VR's Gunstock=1): the gun turns about its grip so that the butt meets
        // the gun hand's shoulder, the barrel running from it through the front hand; blended in as the butt gets there
        const XrQuaternionf& o = head.orientation;
        float fx = -2.0f * (o.x * o.z + o.y * o.w), fz = -(1.0f - 2.0f * (o.x * o.x + o.y * o.y));
        float fl = sqrtf(fx * fx + fz * fz);
        if (fl < 1e-3f) { fx = 0; fz = -1; } else { fx /= fl; fz /= fl; }
        const float* sh = g_cfg.stockShoulder;   // (aside, up, back from the eyes)
        const float aside = g_handsSwapped ? -sh[0] : sh[0];   // (the gun in the left hand: the left shoulder)
        XrVector3f shoulder = { head.position.x - aside * fz - sh[2] * fx, head.position.y + sh[1],
                                head.position.z + aside * fx - sh[2] * fz };
        XrVector3f butt = { g_handsSwapped ? -g_cfg.stockButt[0] : g_cfg.stockButt[0], g_cfg.stockButt[1], g_cfg.stockButt[2] };
        XrVector3f b = QRot(q, butt);
        float dx = rear.x + b.x - shoulder.x, dy = rear.y + b.y - shoulder.y, dz = rear.z + b.z - shoulder.z;
        XrVector3f fwd = QRot(q, { 0, 0, -1 });
        float look = fwd.x * fx + fwd.z * fz;   // (the gun along the gaze)
        if (look > 1) look = 1; else if (look < 0) look = 0;
        float w = 1.0f - sqrtf(dx * dx + dy * dy + dz * dz) / 0.28f;
        if (w > 1) w = 1; else if (w < 0) w = 0;
        w *= look;
        w = w * w * (3.0f - 2.0f * w);
        if (w > 0.02f) {
            XrVector3f to = { left.px - shoulder.x, left.py - shoulder.y, left.pz - shoulder.z };
            XrQuaternionf qa = QMul(QFromTo(fwd, to), q);
            q = QSlerp(q, qa, w);
            XrVector3f want = { shoulder.x - QRot(qa, butt).x, shoulder.y - QRot(qa, butt).y, shoulder.z - QRot(qa, butt).z };
            rear = { rear.x + (want.x - rear.x) * w, rear.y + (want.y - rear.y) * w, rear.z + (want.z - rear.z) * w };
            stock = 1;
        } else stock = 0;
    }
    float level = g_cfg.weaponSmoothing;
    if (level > 0.0f && g_gp.filtered) {
        if (dt > 0.0f) {
            float n = std::min(std::max(level / 10.0f, 0.0f), 1.0f);
            float flick = std::min(QAngleDeg(g_gp.smooth, q) / dt / 120.0f, 1.0f);
            float lo = 35.0f + (4.0f - 35.0f) * n, hi = 90.0f + (35.0f - 90.0f) * n;
            g_gp.smooth = QSlerp(g_gp.smooth, q, 1.0f - expf(-(lo + (hi - lo) * flick) * dt));
        }
        q = g_gp.smooth;
    } else g_gp.smooth = q;
    g_gp.filtered = level > 0.0f;
    // the change applied to both poses about the (damped) grip
    XrQuaternionf r = QMul(q, QConj(q0));
    XrVector3f da = QRot(r, { aim.px - grip.px, aim.py - grip.py, aim.pz - grip.pz });
    aim.px = rear.x + da.x; aim.py = rear.y + da.y; aim.pz = rear.z + da.z;
    aim.qx = q.x; aim.qy = q.y; aim.qz = q.z; aim.qw = q.w;
    XrQuaternionf g = QMul(r, { grip.qx, grip.qy, grip.qz, grip.qw });
    grip.px = rear.x; grip.py = rear.y; grip.pz = rear.z;
    grip.qx = g.x; grip.qy = g.y; grip.qz = g.z; grip.qw = g.w;
    DWORD now = GetTickCount();
    if (g_cfg.logFps && two && now - g_gp.logAt > 1000) {
        g_gp.logAt = now;
        XrVector3f f = QRot(q, { 0, 0, -1 });
        Log("vr: two-handed: stock %d, %.1f deg from the one-hand aim, aim (%.3f %.3f %.3f)", stock, QAngleDeg(q, q0), f.x, f.y, f.z);
    }
}

// Render thread, once per presented frame.
// The gun in the left hand (the game's ChangeHandedness; body.cpp reads TnArmAttachmentManager._CurrentHandedness):
// the two controllers swap roles. Everything hand-specific in this file reads its actions and spaces by index - 1 the
// gun hand (aim, fire, the wheel, the grip adjustment), 0 the free hand (fine aim trigger, equipment, two-handed hold,
// pulling, melee) - so the handles themselves change places; the sticks and the face buttons stay where they are.
// body.cpp puts each arm on its own controller (VRHandsSwapped).
static void ApplyHandSwap(bool want)
{
    if (want == g_handsSwapped) return;
    std::swap(xr.trigger[0], xr.trigger[1]);
    std::swap(xr.grip[0], xr.grip[1]);
    std::swap(xr.aimPose[0], xr.aimPose[1]);
    std::swap(xr.gripPose[0], xr.gripPose[1]);
    std::swap(xr.aimSpace[0], xr.aimSpace[1]);
    std::swap(xr.gripSpace[0], xr.gripSpace[1]);
    std::swap(xr.triggerTouch[0], xr.triggerTouch[1]);
    std::swap(xr.thumbTouch[0], xr.thumbTouch[1]);
    std::swap(xr.hand[0], xr.hand[1]);                 // (haptics go to the hand they are meant for)
    for (int k = 0; k < 4; k++) std::swap(g_fingers[0][k], g_fingers[1][k]);
    g_handsSwapped = want;
    // nothing held over from the other hand: a grip still squeezed is no new squeeze, the two-handed hold and the
    // gun's smoothing start again, a trigger still pulled is no shot until it is let go
    g_twoHand = false;
    g_gp.filtered = g_gp.damped = false;
    g_in.gripWas = g_in.grip1Was = true;
    g_in.use[0] = g_in.use[1] = false;
    g_in.afterMenu = true;
    if (g_calib.active) { g_calib.active = g_calib.frozen = false; Log("vr: grip adjustment ended (the gun changed hands)"); }
    Log("vr: the gun is in the %s hand: %s", want ? "left" : "right",
        want ? "the controllers swap roles (left trigger fires, right trigger aims)" : "the controllers are back to their own roles");
}

// T.E.C.H. pockets like Half-Life: Alyx (item 7 of the 2026-11-16 list: "the hand over a pocket - a smooth animation
// shows the item in it; taken out it stays in the hand; armed / disarmed marked by a look, a vibration and a sound;
// thrown it starts, is seen flying and goes with an animation"). UpdateInput sets the events, BuildEquipmentMarks
// draws them (both on the present thread). The item is a hologram of its kind (the game's own item models are not
// loaded in every level - Jazz's has no drone or barrier mesh - and the mod makes no components of its own).
struct TechState {
    int hover = -1;            // the pocket the free left hand is over (its item risen out of it)
    float grow[2] = {};        // how far each pocket's item has risen (0..1, by the frames)
    XrVector3f shown[2] = {};  // where each risen item was last drawn (local)
    double shownAt[2] = {};
    int held = -1;             // the pocket whose item is in the hand
    int kind = 0;              // its look (kTech...)
    bool armed = false;
    bool trigWas = false;      // the left trigger (TechArm)
    double takenAt = 0, armedAt = 0;
    DWORD beepAt = 0;
    XrVector3f from = {};      // the take: the item comes from there into the hand
    bool fromOk = false;
    XrVector3f inHand = {};    // where the item in the hand was last drawn
    double inHandAt = 0;
    int flyKind = -1;          // let go armed: the item flying (its kind), then gone
    int flySlot = 0;           // ... out of this pocket (its icon)
    double flyAt = 0;
    bool popped = false;
    XrVector3f flyFrom = {}, flyVel = {};
    int backSlot = -1, backKind = 0;   // let go unarmed (or transforming): back to its pocket
    double backAt = 0;
    XrVector3f backFrom = {};
} g_tech;

static double TechClock()
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)freq.QuadPart;
}

static const char* TechName(int kind)
{
    static const char* names[kTechKinds] = { "item", "drone", "mine", "barrier", "sentry", "designator" };
    return kind >= 0 && kind < kTechKinds ? names[kind] : "item";
}

// taken from pocket slot: it comes out of the pocket (from where it was risen) into the palm
static void TechTake(int slot)
{
    const double t = TechClock();
    g_tech.held = slot;
    g_tech.kind = WeaponsEquipmentKind(slot);
    g_tech.armed = false;
    g_tech.takenAt = t;
    g_tech.fromOk = t - g_tech.shownAt[slot] < 0.25;
    g_tech.from = g_tech.shown[slot];
    g_tech.grow[slot] = 0.0f;
    g_tech.hover = -1;
    g_tech.trigWas = GetFloat(xr.trigger[0]) > 0.35f;   // (a trigger already squeezed with the grip does not arm it)
    if (g_tech.backSlot == slot) g_tech.backSlot = -1;
    VRSound(kSndTake);
}

// let go armed (TechArm=0: thrown): it flies off the hand with the hand's speed (12 m/s at most) and falls, then goes
static void TechThrow(float& speed)
{
    const double t = TechClock();
    XrVector3f v = {}, p = g_tech.inHand;
    XrTime time = g_lastDisplayTime.load();
    XrSpaceVelocity vel = { XR_TYPE_SPACE_VELOCITY };
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION, &vel };
    if (time && xr.gripSpace[0] && XR_SUCCEEDED(xrLocateSpace(xr.gripSpace[0], xr.localSpace, time, &loc))) {
        if (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) v = vel.linearVelocity;
        if (t - g_tech.inHandAt > 0.1 && (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) p = loc.pose.position;
    }
    speed = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
    if (speed > 12.0f) { float k = 12.0f / speed; v.x *= k; v.y *= k; v.z *= k; }
    g_tech.flyKind = g_tech.kind;
    g_tech.flySlot = g_tech.held;
    g_tech.flyAt = t;
    g_tech.popped = false;
    g_tech.flyFrom = p;
    g_tech.flyVel = v;
    g_tech.held = -1;
    g_tech.armed = false;
    VRSound(kSndThrow);
}

// let go unarmed or transforming: back into its pocket, shrinking
static void TechBack()
{
    if (g_tech.held < 0) return;
    const double t = TechClock();
    g_tech.backSlot = t - g_tech.inHandAt < 0.2 ? g_tech.held : -1;
    g_tech.backKind = g_tech.kind;
    g_tech.backAt = t;
    g_tech.backFrom = g_tech.inHand;
    g_tech.held = -1;
    g_tech.armed = false;
    VRSound(kSndBack);
}

// a menu took the input: the item silently out of the hand
static void TechDrop()
{
    g_tech.held = -1;
    g_tech.armed = false;
    g_tech.hover = -1;
}

// The designator (VR_DESIGN stage 2, a laser pointer; designator.cpp reads the game): on the left hip, behind the left
// pocket ([Input] DesignatorOffset from it), while the player has an artillery ability (Optimus' call of Metroplex).
// The free hand at it: a tick, and its ring grows and shows it (green: ready, grey: not yet). Taken with the left grip:
// in the hand, and the call on (the game's RB) if it is ready - the game's marker where it points (LocateEyes aims the
// game along it), its beam out of its tip (designator.cpp). The left trigger: the strike there (the game's A); not on
// yet, the trigger turns it on. Let go: back on the hip, and the call off (the game's B) unless the strike was called.
static std::atomic<bool> g_desigHas, g_desigReady, g_desigActive, g_desigHeld;
static std::atomic<DWORD> g_desigTick;   // the game thread's last word on it (VRSetDesignator)
static struct {
    bool hover = false;            // the free hand at it
    DWORD outSince = 0;            // ... away since (a tick once per visit)
    float grow = 0.0f;             // risen out of its ring (0..1, by the frames)
    XrVector3f shown = {};         // where it was last drawn risen
    double shownAt = 0;
    double takenAt = 0;
    XrVector3f from = {};          // the take: it comes from there into the hand
    bool fromOk = false;
    XrVector3f inHand = {};        // where it was last drawn in the hand
    double inHandAt = 0;
    bool backing = false;          // let go: back to the hip (0.25 s)
    double backAt = 0;
    XrVector3f backFrom = {};
    bool trigWas = false;          // the left trigger
    DWORD askedAt = 0;             // the call asked on (RB)
    int asks = 0;                  // RBs since it was last on (the game can let one pass: again, at most 3)
    DWORD confirmedAt = 0;         // the strike called (A)
    DWORD cancelAt = 0;            // let go before the call came on: off (B) as soon as it does (1.5 s)
} g_desig;
static std::mutex g_desigTipMutex;
static XrVector3f g_desigTip;      // its tip (local space, LocateEyes): the beam's start
static DWORD g_desigTipAt;

void VRSetDesignator(bool has, bool ready, bool active)
{
    g_desigHas = has;
    g_desigReady = ready;
    g_desigActive = active;
    g_desigTick = GetTickCount();
}

static bool DesignatorKnown() { return GetTickCount() - g_desigTick.load() < 500; }
static bool DesignatorOn() { return DesignatorKnown() && g_desigActive.load(); }
static bool DesignatorShown() { return g_cfg.designator && DesignatorKnown() && g_desigHas.load() && !g_desigHeld.load(); }

bool VRDesignatorTip(float local[3])
{
    if (!g_desigHeld) return false;
    std::lock_guard<std::mutex> lock(g_desigTipMutex);
    if (GetTickCount() - g_desigTipAt > 200) return false;
    local[0] = g_desigTip.x; local[1] = g_desigTip.y; local[2] = g_desigTip.z;
    return true;
}

// let go (or transforming, or the ability gone): back to the hip; its call off (B) unless the strike was called
static void DesigBack(DWORD now, const char* why)
{
    if (!g_desigHeld) return;
    g_desigHeld = false;
    const double t = TechClock();
    g_desig.backing = t - g_desig.inHandAt < 0.2;
    g_desig.backAt = t;
    g_desig.backFrom = g_desig.inHand;
    g_desig.hover = false;
    g_desig.outSince = now;
    VRSound(kSndBack);
    VRHaptic(0, 0.2f, 0.03f);
    const char* call = "";
    if (g_desig.confirmedAt && now - g_desig.confirmedAt < 3000) call = " - the strike was called";
    else if (DesignatorOn()) { g_in.yPulse = 8; call = " - its call off (the game's B)"; }
    else if (g_desig.askedAt && now - g_desig.askedAt < 1500) { g_desig.cancelAt = now; call = " - its call off as soon as it comes on"; }
    Log("vr: the designator back on the hip (%s)%s", why, call);
}

// a menu or a scene took the input: out of the hand silently
static void DesigDrop()
{
    if (g_desigHeld) Log("vr: the designator out of the hand (a menu or a scene)");
    g_desigHeld = false;
    g_desig.hover = false;
    g_desig.backing = false;
    g_desig.cancelAt = 0;
    g_in.aPulse = 0;
}

static void UpdateInput()
{
    if (!xr.running || !xr.actionSet) return;
    XrActiveActionSet as = { xr.actionSet, XR_NULL_PATH };
    XrActionsSyncInfo si = { XR_TYPE_ACTIONS_SYNC_INFO };
    si.countActiveActionSets = 1;
    si.activeActionSets = &as;
    if (XR_FAILED(xrSyncActions(xr.session, &si))) return;

    UpdateFingers();
    DWORD now = GetTickCount();
    bool gameplay = CameraInGameplay();
    // a game menu over gameplay (the Teletraan-1 store...) takes the pad: the plain pad layout (B = back)
    if (gameplay && (UIMenuCapturesInput() || StoreInUse())) gameplay = false;
    // a movie (a logo, a story video; the game keeps ticking its camera under some): the plain pad, and a face button
    // held [Input] SkipHold skips it (movie.cpp) - the game itself skips none of them
    bool movie = MoviePlaying();
    if (movie) gameplay = false;
    {
        static DWORD skipAt;
        static bool skipDone;
        bool face = GetBool(xr.btn[kA]) || GetBool(xr.btn[kB]) || GetBool(xr.btn[kX]) || GetBool(xr.btn[kY]);
        if (!movie || !face) { skipAt = 0; skipDone = false; }
        else {
            if (!skipAt) skipAt = now;
            if (!skipDone && now - skipAt >= (DWORD)(std::max(g_cfg.skipHold, 0.0f) * 1000.0f)) {
                skipDone = true;
                MovieSkip();
                VRHaptic(0, 0.5f, 0.08f);
                VRHaptic(1, 0.5f, 0.08f);
            }
        }
    }
    ApplyHandSwap(g_cfg.swapHands && gameplay && WeaponsRobotForm() && BodyGunSide() == 0);
    static DWORD cfgAt;   // tfocvr.ini edited (the settings menu, or by hand): applied live
    if (now - cfgAt > 500) { cfgAt = now; ConfigReloadIfChanged(); ApplyFpsCap(); ApplyPhysicsStep(); }

    // the VR settings menu: Menu + A opens it (gameplay); Menu again, a cutscene or the pause menu closes it.
    // While it is open the game gets an empty pad.
    bool menuBtn = GetBool(xr.btn[kMenu]);
    long dbgSet = InterlockedExchange(&g_dbgSettings, -1);
    if (!SettingsIsOpen() && gameplay && ((menuBtn && GetBool(xr.btn[kA]) && !g_in.menuCombo) || dbgSet == 1)) {
        SettingsOpen();
        g_in.menuCombo = menuBtn;
    } else if (SettingsIsOpen() && ((menuBtn && !g_in.menuWas) || !gameplay || dbgSet == 0)) {
        SettingsClose();
        g_in.menuCombo = menuBtn;
    }
    if (SettingsIsOpen()) SettingsUpdate(now);
    if (SettingsIsOpen()) {
        g_in.menuWas = menuBtn;
        g_in.startPulse = 0;
        g_in.afterMenu = true;
        g_in.bAt = 0; g_in.bHeld = false; g_in.abilityAt = 0;
        g_in.yAt = 0; g_in.yHeld = false; g_in.yPulse = 0;
        g_in.stickDir = 0; g_in.weaponPulse = 0; g_in.meleePulse = 0;
        g_in.equipHeld = false; g_in.equipPulse = 0; g_in.defPulse = 0; TechDrop(); DesigDrop();
        g_in.gripWas = GetFloat(xr.grip[0]) > 0.6f;
        g_in.grip1Was = GetFloat(xr.grip[1]) > 0.6f;
        g_in.use[0] = g_in.use[1] = false;
        if (WheelIsOpen()) WheelCloseRight(false);
        std::lock_guard<std::mutex> lock(g_padMutex);
        g_pad = {};
        g_padTick = now;
        return;
    }
    XINPUT_GAMEPAD p = {};
    XrVector2f ls = GetStick(xr.stick[0]), rs = GetStick(xr.stick[1]);
    p.sThumbLX = AxisToShort(ls.x); p.sThumbLY = AxisToShort(ls.y);
    p.sThumbRX = AxisToShort(rs.x); p.sThumbRY = AxisToShort(rs.y);
    p.bLeftTrigger = (BYTE)(std::min(GetFloat(xr.trigger[0]), 1.0f) * 255.0f);
    p.bRightTrigger = (BYTE)(std::min(GetFloat(xr.trigger[1]), 1.0f) * 255.0f);
    if (g_in.afterMenu) {   // (the menu's last press is no jump or shot)
        if (GetBool(xr.btn[kA]) || p.bRightTrigger > 76) p.bRightTrigger = 0;
        else g_in.afterMenu = false;
    }
    if (GetBool(xr.btn[kA]) && !g_in.afterMenu) p.wButtons |= XINPUT_GAMEPAD_A;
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
        // a scene's "press RS" prompt (Megatron's end...): the gun hand's swing, as in gameplay. Not over a menu or
        // the store (their RS is no melee).
        bool menuUp = UIMenuCapturesInput() || StoreInUse();
        if (g_cfg.meleeGesture && !menuUp && now - g_in.meleeAt > 600 && MeleePunch()) {
            g_in.meleeAt = g_in.punchAt = now;
            g_in.scenePunch = 10;
        }
        if (g_in.scenePunch > 0) { p.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB; g_in.scenePunch--; }
        // (a B still held when the menu goes - the store's close - counts as held: its release is no ability tap)
        g_in.bAt = b ? now : 0; g_in.bHeld = b; g_in.abilityAt = 0;
        g_in.yAt = y ? now : 0; g_in.yHeld = y; g_in.yPulse = 0;
        g_in.stickDir = 0; g_in.weaponPulse = 0; g_in.meleePulse = 0;
        g_in.equipHeld = false; g_in.equipPulse = 0; g_in.defPulse = 0; TechDrop(); DesigDrop();
        g_in.gripWas = GetFloat(xr.grip[0]) > 0.6f;
        g_in.grip1Was = GetFloat(xr.grip[1]) > 0.6f;
        g_in.use[0] = g_in.use[1] = false;
        if (WheelIsOpen()) WheelCloseRight(false);
    } else {
        // Menu + B: the gun's grip adjustment (on / cancel); while it is on, the grips, the sticks, A, Y and B are its
        // own (GripCalibUpdate). In vehicle form: the seat adjustment (SeatCalibUpdate: the grips, A, Y, B).
        if (menuBtn && b && !g_in.menuCombo) {
            if (g_seatCal.active || (!g_calib.active && WeaponsVehicleForm())) SeatCalibToggle();
            else GripCalibToggle();
            g_in.menuCombo = true;
            g_in.bAt = now; g_in.bHeld = true;   // (this B is no ability, no wheel)
        }
        static bool calibHeld;   // (adjusting, and after it until both grips are let go: no use, hold, pull, melee)
        if (g_calib.active) {
            // the gun hand's grip holds the gun still (the hand moved under it), the left grip moves the front grip,
            // the sticks turn it (the right stick click: the aim instead), B: the hand's turn too, A saves, Y undoes,
            // Menu + B cancels; none of them - nor the triggers, X or the stick clicks - reaches the game meanwhile
            if (!GunInRightHand()) {
                { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.active = g_calib.frozen = false; g_calib.grab = 0; }
                Log("vr: grip adjustment ended (no gun in hand) - nothing saved");
            }
            bool a = GetBool(xr.btn[kA]);
            if (g_calib.active) {
                float lg = GetFloat(xr.grip[0]), rg = GetFloat(xr.grip[1]);
                GripCalibUpdate(g_calib.grab ? lg > 0.4f : lg > 0.6f, g_calib.frozen ? rg > 0.35f : rg > 0.6f, ls, rs, now);
                if (a && !g_calib.aWas) GripCalibSave();
                else if (y && !g_calib.yWas) GripCalibUndo();
                else if (b && !g_calib.bWas && !menuBtn) GripCalibRotate();
                else if (rClick && !g_calib.rcWas) GripCalibAimToggle();
            }
            g_calib.aWas = a; g_calib.bWas = b; g_calib.yWas = y; g_calib.rcWas = rClick;
            calibHeld = true;
            p.bRightTrigger = p.bLeftTrigger = 0;
            p.sThumbLX = p.sThumbLY = p.sThumbRX = p.sThumbRY = 0;
            p.wButtons &= ~(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_X);
            y = lClick = rClick = false;
            if (b) { g_in.bAt = now; g_in.bHeld = true; }   // (no ability, no wheel)
            if (!g_calib.active) g_in.afterMenu = true;   // (the saving A is no jump, a trigger still pulled no shot)
        } else if (g_seatCal.active) {
            // the grips pull the world, A saves, Y undoes, B cancels; nothing reaches the game meanwhile (the vehicle
            // stands)
            if (!WeaponsVehicleForm()) {
                g_seatCal.active = false;
                CameraVehicleViewEnd(false);
                Log("vr: seat adjustment ended (out of vehicle form) - nothing saved");
            }
            bool a = GetBool(xr.btn[kA]);
            if (g_seatCal.active) {
                SeatCalibUpdate(GetFloat(xr.grip[0]), GetFloat(xr.grip[1]));
                if (a && !g_seatCal.aWas) SeatCalibSave();
                else if (y && !g_seatCal.yWas) SeatCalibUndo();
                else if (b && !g_seatCal.bWas && !menuBtn) SeatCalibToggle();
            }
            g_seatCal.aWas = a; g_seatCal.bWas = b; g_seatCal.yWas = y;
            calibHeld = true;
            p.bRightTrigger = p.bLeftTrigger = 0;
            p.sThumbLX = p.sThumbLY = p.sThumbRX = p.sThumbRY = 0;
            p.wButtons &= ~(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_X);
            y = lClick = rClick = false;
            if (b) { g_in.bAt = now; g_in.bHeld = true; }   // (no ability, no wheel)
            if (!g_seatCal.active) g_in.afterMenu = true;   // (the saving A is no jump)
        } else if (calibHeld && GetFloat(xr.grip[0]) < 0.3f && GetFloat(xr.grip[1]) < 0.3f) {
            calibHeld = false;
        }
        // In the game's cinematic mode (a Matinee scene) B or Y held [Input] SkipHold skips it: the game's B
        // (SkipMatinee) for a moment, or with [Input] ForceSkipScenes the jump to its end (camera.cpp) - no wheel, no
        // ability meanwhile
        bool cine = CameraCinematic();
        if (cine && (b || y)) {
            if (!g_in.skipAt) g_in.skipAt = now;
            if (!g_in.skipSent && now - g_in.skipAt >= (DWORD)(std::max(g_cfg.skipHold, 0.0f) * 1000.0f)) {
                g_in.skipSent = true;
                g_in.skipPulse = g_cfg.forceSkipScenes ? 0 : 12;   // (ForceSkipScenes: the jump, no B)
                CameraAskSceneSkip();
                VRHaptic(0, 0.5f, 0.08f);
                VRHaptic(1, 0.5f, 0.08f);
                Log("vr: scene skip asked (%s)", g_cfg.forceSkipScenes ? "the jump to its end" : "the game's B");
            }
            // Keep timing B so a short release can still activate the character ability.
            // A long hold is reserved for skip and never opens the weapon wheel.
            if (b && !g_in.bAt) g_in.bAt = now;
            if (g_in.skipSent) g_in.bHeld = true;
            g_in.yAt = now; g_in.yHeld = true;
            y = false;
        } else if (!b && !y) {
            g_in.skipAt = 0; g_in.skipSent = false;
        }
        if (g_in.skipPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_B; g_in.skipPulse--; }
        // B: a tap is the main ability, sent when it is let go; held 0.35 s it opens the right hand's weapon wheel,
        // let go to take the slot under the hand
        if (b) {
            if (!g_in.bAt) g_in.bAt = now;
            if (!cine && !g_in.bHeld && now - g_in.bAt > 350) { g_in.bHeld = true; WheelOpenHand(1); }
        } else if (g_in.bAt) {
            if (WheelIsOpen() && WheelHand() == 1) WheelCloseRight(true);
            else if (!g_in.bHeld) {
                float grappleTarget[3]; uintptr_t grappleMove;
                if (CameraGrappleTarget(grappleTarget, grappleMove)) g_in.yPulse = 8;
                else g_in.abilityAt = now;
            }
            g_in.bAt = 0;
            g_in.bHeld = false;
        }
        // Y: the game's B (cancel / the gun to the other hand). [Input] LeftWheel=1: a tap is that B (sent when let
        // go), held 0.35 s it opens the same weapon wheel on the left hand
        if (!g_cfg.leftWheel) {
            if (y) p.wButtons |= XINPUT_GAMEPAD_B;
            g_in.yAt = 0; g_in.yHeld = false;
        } else if (y && !menuBtn) {
            if (!g_in.yAt) g_in.yAt = now;
            if (!g_in.yHeld && now - g_in.yAt > 350) { g_in.yHeld = true; WheelOpenHand(0); }
        } else if (g_in.yAt) {
            if (WheelIsOpen() && WheelHand() == 0) WheelCloseRight(true);
            else if (!g_in.yHeld) g_in.yPulse = 8;
            g_in.yAt = 0;
            g_in.yHeld = false;
        }
        if (g_in.yPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_B; g_in.yPulse--; }
        WheelTrack();
        // the right stick flicked up / down: the previous / next weapon, once per flick (not while the wheel is open)
        int dir = calibHeld ? 0 : StickVertical(rs, g_in.stickDir);
        if (dir != g_in.stickDir) {
            g_in.stickDir = dir;
            if (dir && !WheelIsOpen()) WheelStepWeapon(dir);
        }
        if (WeaponsWantPress()) g_in.weaponPulse = 6;   // (weapons.cpp: one press at a time towards the wheel's choice)
        if (VRRightEmpty()) p.bRightTrigger = 0;   // the gun put away: nothing to fire
        if (g_in.stickDir) p.sThumbRX = 0;   // (held up or down: no turning meanwhile)
        p.sThumbRY = 0;
        if (g_in.abilityAt && now - g_in.abilityAt < 150) p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
        else g_in.abilityAt = 0;
        if (g_in.weaponPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_Y; g_in.weaponPulse--; }
        // the game's equipment (T.E.C.H.: offensive = d-pad left, defensive = d-pad right). This game has no grenades:
        // its items (the attack drone, the mine layer, the shield, ...) are one-use abilities that start at once, nothing
        // is thrown. Two pockets on the belt (user, 2026-11-15): the left grip squeezed at the left one takes the
        // offensive item, at the right one the defensive item (GrenadeGrab=0: the offensive one anywhere); let go with
        // the hand brought away from there (or thrown forward) uses it; let go where it was taken puts it back - a
        // one-use item is not spent by accident
        float grip0 = calibHeld ? 0.0f : GetFloat(xr.grip[0]);
        bool gripDown = g_in.gripWas ? grip0 > 0.4f : grip0 > 0.6f;
        // a mounted turret's handles (TurretGrips): on a turret the grips are for them - no use, equipment, pull or
        // two-handed hold
        bool turretHeld = false, turretX = false;
        const bool onTurret = UpdateTurretGrips(grip0, calibHeld ? 0.0f : GetFloat(xr.grip[1]), turretHeld, turretX);
        // the det-pack by the player (PlantByHand): its grip before anything else the left grip does
        const bool bombL = BombGrip(0, gripDown && !g_in.gripWas && !g_twoHand && !g_in.equipHeld, gripDown);
        // the two-handed hold: a new squeeze at the gun's front, kept while the grip stays squeezed
        if (!TwoHandGun()) g_twoHand = false;
        else if (g_twoHand) g_twoHand = grip0 > 0.35f;
        else if (gripDown && !g_in.gripWas && !g_in.equipHeld && !bombL && !onTurret && LeftAtForegrip()) {
            g_twoHand = true;
            VRHaptic(0, 0.4f, 0.05f);
            Log("vr: two-handed hold");
        }
        const bool twoHand = g_twoHand;
        // PhysicalAim: a gun held with both hands and raised to the face gets fine aim without the left trigger
        // (TWFC-VR's rule; a grenade in the hand and the wheel do not aim)
        static bool aimWas;
        bool aimNow = g_cfg.physicalAim && twoHand && g_raised && WeaponsRobotForm() && !WheelIsOpen() && !GrenadeHeld();
        if (aimNow != aimWas) { aimWas = aimNow; Log("vr: physical aim %s", aimNow ? "on (LT held by the mod)" : "off"); }
        if (aimNow) p.bLeftTrigger = 255;
        // the pockets felt and seen (VR_DESIGN: a buzz when the hand is over a slot; T.E.C.H. like Half-Life: Alyx):
        // the free hand coming to the left pocket (the offensive item) or the right one (the defensive) - a light tick
        // and a shimmer, once per visit (out 0.3 s first); the item rises out of it (BuildEquipmentMarks)
        {
            const int over = g_cfg.throwGesture && g_cfg.grenadeGrab && !twoHand && !onTurret && !bombL && !g_in.equipHeld && !g_desigHeld &&
                             !WheelIsOpen() && WeaponsRobotForm() ? LeftPocket() : -1;
            static DWORD outSince;
            if (over >= 0 && over != g_tech.hover && (g_tech.hover >= 0 || now - outSince > 300)) {
                if (g_cfg.zoneHaptics) VRHaptic(0, over ? 0.18f : 0.12f, 0.02f);
                VRSound(kSndReveal);
                Log("vr: T.E.C.H. %s item (%s) shown over the %s pocket", over ? "defensive" : "offensive",
                    TechName(WeaponsEquipmentKind(over)), over ? "right" : "left");
            }
            if (over < 0 && g_tech.hover >= 0) outSince = now;
            g_tech.hover = over;
        }
        const int pocket = g_cfg.throwGesture && gripDown && !g_in.gripWas && !twoHand && !bombL && !onTurret && !WheelIsOpen() && !g_desigHeld &&
                           WeaponsRobotForm() ? LeftPocket() : -1;
        if (pocket >= 0) {
            g_in.equipHeld = true;
            g_in.equipSlot = pocket;
            VRHaptic(0, 0.4f, 0.04f);
            TechTake(pocket);
            Log("vr: %s equipment taken from the %s pocket (left hand): the %s%s", pocket ? "defensive" : "offensive",
                pocket ? "right" : "left", TechName(g_tech.kind), g_cfg.techArm ? " - the left trigger arms it" : "");
            LeftFromHead(g_in.equipAt);
        }
        // the designator on the left hip (g_desig above): the free hand at it - a tick, once per visit; a new squeeze
        // there takes it, and its call comes on (RB) if it is ready
        {
            const bool atHip = !g_desigHeld && DesignatorShown() && WeaponsRobotForm() && !twoHand && !onTurret && !bombL &&
                               !g_in.equipHeld && !WheelIsOpen() && LeftHipItem() == 2;
            if (atHip && !g_desig.hover && now - g_desig.outSince > 300) {
                if (g_cfg.zoneHaptics) VRHaptic(0, 0.15f, 0.02f);
                VRSound(kSndReveal);
                Log("vr: the designator shown on the left hip (%s)", g_desigReady ? "ready" : "not ready yet");
            }
            if (!atHip && g_desig.hover) g_desig.outSince = now;
            g_desig.hover = atHip;
            if (atHip && gripDown && !g_in.gripWas) {
                const double t = TechClock();
                g_desigHeld = true;
                g_desig.takenAt = t;
                g_desig.fromOk = t - g_desig.shownAt < 0.25;
                g_desig.from = g_desig.shown;
                g_desig.grow = 0.0f;
                g_desig.hover = false;
                g_desig.backing = false;
                g_desig.trigWas = GetFloat(xr.trigger[0]) > 0.35f;   // (a trigger already squeezed with the grip calls nothing)
                g_desig.confirmedAt = g_desig.cancelAt = 0;
                VRSound(kSndTake);
                VRHaptic(0, 0.4f, 0.04f);
                const bool on = DesignatorOn(), ready = g_desigReady;
                g_desig.asks = 0;
                if (ready && !on) { g_in.abilityAt = now; g_desig.askedAt = now; g_desig.asks = 1; }
                Log("vr: the designator taken from the left hip (left hand) - %s", on ? "its call already on" : ready ?
                    "its call on (RB): the left trigger calls the strike there, let go cancels it" : "not ready yet");
            }
        }
        // Button doubles of the gestures (every game bind has a button): Menu + the left stick left / right = the
        // offensive / defensive equipment (d-pad left / right), Menu + the right stick click = melee (RS). The menu
        // button then is no Start / Back.
        if (menuBtn && !g_in.menuCombo) {
            int lx = ls.x < -0.7f ? -1 : ls.x > 0.7f ? 1 : 0;
            if (lx && lx != g_in.lxDir) {
                if (lx < 0) { g_in.equipPulse = 10; Log("vr: Menu + left stick left -> offensive equipment"); }
                else { g_in.defPulse = 10; Log("vr: Menu + left stick right -> defensive equipment"); }
                VRHaptic(0, 0.5f, 0.05f);
                g_in.menuCombo = true;
            }
            g_in.lxDir = lx;
            if (rClick && !g_in.rClickWas) {
                g_in.meleePulse = 10;
                g_in.meleeAt = g_in.punchAt = now;
                VRHaptic(1, 0.5f, 0.05f);
                Log("vr: Menu + right stick click -> melee");
                g_in.menuCombo = true;
            }
        } else {
            g_in.lxDir = 0;
        }
        if (menuBtn) { p.sThumbLX = 0; p.sThumbLY = 0; }   // (the stick of a combo is no walking)
        if (g_in.defPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT; g_in.defPulse--; }
        // the use button (X) on the grips: a new squeeze of the left grip away from the pockets (at one it is the
        // equipment) or of the right grip, held - takes a weapon lying there, pulls a lever, presses a button
        float grip1 = calibHeld ? 0.0f : GetFloat(xr.grip[1]);
        bool grip1Down = g_in.grip1Was ? grip1 > 0.4f : grip1 > 0.6f;
        const bool bombR = BombGrip(1, grip1Down && !g_in.grip1Was, grip1Down);
        // Vehicle grips remain available for the transformation gesture.
        const bool driving = WeaponsVehicleForm();
        // (a lever in front: a squeeze at its crossbar takes it, a grip elsewhere is no use button - LeverStart)
        const bool leverAhead = !onTurret && !driving && !WheelIsOpen() &&
            LeverStart(gripDown && !g_in.gripWas && !twoHand && !bombL && !g_in.equipHeld && !g_desigHeld, grip1Down && !g_in.grip1Was && !bombR,
                       gripDown, grip1Down);
        bool useOk = g_cfg.gripUse && !WheelIsOpen() && WeaponsRobotForm() && !PlantBlocksUse() && !onTurret && !leverAhead;
        // (a free hand pointing at a pickup pulls it instead: pull.cpp)
        bool pulled0 = gripDown && !g_in.gripWas && !twoHand && !bombL && !onTurret && !driving && !g_in.equipHeld && !g_desigHeld && !WheelIsOpen() && PullGrab(0);
        bool pulled1 = grip1Down && !g_in.grip1Was && !bombR && !onTurret && !driving && !WheelIsOpen() && PullGrab(1);
        if (useOk && gripDown && !g_in.gripWas && !twoHand && !bombL && !g_in.equipHeld && !g_desigHeld && !pulled0) { g_in.use[0] = true; VRHaptic(0, 0.2f, 0.02f); }
        if (useOk && grip1Down && !g_in.grip1Was && !bombR && !pulled1) { g_in.use[1] = true; VRHaptic(1, 0.2f, 0.02f); }
        if (!gripDown || !useOk || twoHand) g_in.use[0] = false;
        if (!grip1Down || !useOk) g_in.use[1] = false;
        g_in.grip1Was = grip1Down;
        if (g_in.use[0] || g_in.use[1] || PullWantInteract() || PlantWantInteract() || LeverWantInteract()) p.wButtons |= XINPUT_GAMEPAD_X;
        // a lever the game holds (lever.cpp): the hand pulled back with a grip squeezed is the left stick held back
        float leverY;
        const bool walk = (float)p.sThumbLX * p.sThumbLX + (float)p.sThumbLY * p.sThumbLY > 0.36f * 32767.0f * 32767.0f;
        if (LeverPull(gripDown, grip1Down, walk, leverY)) { p.sThumbLX = 0; p.sThumbLY = AxisToShort(leverY); }
        if (LeverCancelB()) p.wButtons |= XINPUT_GAMEPAD_B;
        // the turret's handles held: either hand's trigger fires (no aim button on a turret); both let go = X, off
        if (turretHeld) {
            p.bRightTrigger = (BYTE)(std::min(std::max(GetFloat(xr.trigger[0]), GetFloat(xr.trigger[1])), 1.0f) * 255.0f);
            p.bLeftTrigger = 0;
        }
        if (turretX) p.wButtons |= XINPUT_GAMEPAD_X;
        if (g_in.equipHeld) p.bLeftTrigger = 0;   // (no fine aim with the equipment in the hand)
        // TechArm: the left trigger arms the item in the hand (red, a pulsing red ring, a rising double beep, a buzz;
        // then a beep and a tick every half second) and disarms it (back to its colour, a falling double beep)
        if (g_in.equipHeld && g_cfg.techArm) {
            float lt = GetFloat(xr.trigger[0]);
            bool down = g_tech.trigWas ? lt > 0.35f : lt > 0.6f;
            if (down && !g_tech.trigWas) {
                g_tech.armed = !g_tech.armed;
                if (g_tech.armed) {
                    g_tech.armedAt = TechClock();
                    g_tech.beepAt = now;
                    VRSound(kSndArm);
                    VRHaptic(0, 0.5f, 0.05f);
                } else {
                    VRSound(kSndDisarm);
                    VRHaptic(0, 0.25f, 0.03f);
                }
                Log("vr: T.E.C.H. %s (%s) %s", TechName(g_tech.kind), g_in.equipSlot ? "defensive" : "offensive",
                    g_tech.armed ? "armed (the left trigger): let go or thrown it is used" : "disarmed (the left trigger)");
            }
            g_tech.trigWas = down;
            if (g_tech.armed && now - g_tech.beepAt >= 500) {
                g_tech.beepAt = now;
                VRSound(kSndBeep);
                VRHaptic(0, 0.12f, 0.015f);
            }
        }
        // the designator in the hand: the left trigger is the game's A (the strike where it points) while its call is
        // on, else the call on (RB) if it is ready; let go - back on the hip (DesigBack)
        if (g_desigHeld) {
            p.bLeftTrigger = 0;   // (no fine aim with it in the hand)
            const float lt = GetFloat(xr.trigger[0]);
            const bool down = g_desig.trigWas ? lt > 0.35f : lt > 0.6f;
            if (down && !g_desig.trigWas) {
                if (DesignatorOn()) {
                    g_in.aPulse = 6;
                    g_desig.confirmedAt = now;
                    VRSound(kSndArm);
                    VRHaptic(0, 0.8f, 0.1f);
                    Log("vr: the designator's trigger: the strike called there (the game's A)");
                } else if (g_desigReady && now - g_desig.askedAt > 1000) {
                    g_in.abilityAt = now;
                    g_desig.askedAt = now;
                    g_desig.asks = 1;
                    VRHaptic(0, 0.3f, 0.03f);
                    Log("vr: the designator's trigger: its call on (RB)");
                } else {
                    VRHaptic(0, 0.1f, 0.02f);
                    Log("vr: the designator's trigger: %s", g_desigReady ? "its call coming on" : "not ready yet");
                }
            }
            g_desig.trigWas = down;
            // in the hand, ready and not on: the call (again) - one RB the game let pass (seen just after a load), or
            // ready again while held; at most 3 RBs a second apart until it is on, none just after a strike
            if (DesignatorOn()) g_desig.asks = 0;
            else if (g_desigReady && DesignatorKnown() && g_desig.asks < 3 && now - g_desig.askedAt > 1000 &&
                     (!g_desig.confirmedAt || now - g_desig.confirmedAt > 3000) && gripDown) {
                g_in.abilityAt = now;
                g_desig.askedAt = now;
                Log("vr: the designator in the hand, its call not on: RB %s", g_desig.asks ? "again" : "(ready now)");
                g_desig.asks++;
            }
            if (!gripDown) DesigBack(now, "let go");
            else if (!WeaponsRobotForm()) DesigBack(now, "not in robot form");
            else if (!DesignatorKnown() || !g_desigHas) DesigBack(now, "the ability gone");
        }
        if (g_desig.cancelAt && (DesignatorOn() || now - g_desig.cancelAt > 1500)) {
            if (DesignatorOn()) { g_in.yPulse = 8; Log("vr: the designator's call came on after it was let go: off (the game's B)"); }
            g_desig.cancelAt = 0;
        }
        if (g_in.aPulse > 0 && g_in.aPulse < 5 && !DesignatorOn()) g_in.aPulse = 0;   // the strike called: A no longer held
        if (g_in.aPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_A; g_in.aPulse--; }
        if (!gripDown && g_in.equipHeld) {
            g_in.equipHeld = false;
            float at[3], moved = 0.0f;
            if (g_cfg.grenadeGrab && LeftFromHead(at))
                moved = sqrtf((at[0] - g_in.equipAt[0]) * (at[0] - g_in.equipAt[0]) + (at[1] - g_in.equipAt[1]) * (at[1] - g_in.equipAt[1]) +
                              (at[2] - g_in.equipAt[2]) * (at[2] - g_in.equipAt[2]));
            // TechArm: let go armed = used (thrown or dropped), unarmed = back to its pocket; TechArm=0: brought away
            // from where it was taken (or thrown forward) = used
            const bool armed = g_tech.armed;
            if (g_cfg.techArm ? armed : moved > 0.25f || LeftThrow()) {
                (g_in.equipSlot ? g_in.defPulse : g_in.equipPulse) = 10;
                g_in.meleeAt = now;   // (the throw is no punch)
                VRHaptic(0, 0.7f, 0.06f);
                const int kind = g_tech.kind;
                float speed = 0.0f;
                TechThrow(speed);
                Log("vr: %s equipment used: the %s %s (hand moved %.2f m, %.1f m/s) - flying, then gone", g_in.equipSlot ?
                    "defensive" : "offensive", TechName(kind), g_cfg.techArm ? "let go armed" : "thrown", moved, speed);
            } else {
                VRHaptic(0, 0.2f, 0.03f);
                TechBack();
                Log("vr: equipment put back%s", g_cfg.techArm ? " (let go not armed: back into its pocket)" : "");
            }
        }
        g_in.gripWas = gripDown;
        if (g_in.equipPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT; g_in.equipPulse--; }
        // a swing of the gun hand is the game's melee attack (RS); not in vehicle form. A scripted third-person
        // moment (Megatron's end: "press RS") has no form known (first person is off): the swing counts there too.
        bool meleeForm = WeaponsRobotForm() || !CameraFirstPersonPawn();
        if (g_cfg.meleeGesture && !g_in.equipHeld && !WheelIsOpen() && meleeForm && now - g_in.meleeAt > 600 && !(gripDown && grip1Down) &&
            !calibHeld && MeleePunch()) {
            g_in.meleeAt = g_in.punchAt = now;
            g_in.meleePulse = 10;
        }
        if (g_in.meleePulse > 0) { p.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB; g_in.meleePulse--; }
        // right stick click = LB, Ability1: the robot's dash. [Input] DashAlongHead: it goes where the head looks
        // (camera.cpp turns the aim to the head while VRSprinting) - in robot form only (LB in vehicle form is the
        // vehicle's ability, the car would steer to the head). (The left stick click is Transform in FOC.)
        // The game starts the dash along the aim it has when LB comes, so LB is held back 60 ms after the press
        // (camera.cpp has turned the aim to the head by then); a click shorter than that still sends LB, 150 ms long.
        bool dashHead = g_cfg.dashAlongHead && WeaponsRobotForm();
        if (rClick && !menuBtn && !g_in.rClickWas && dashHead) g_in.dashAt = now ? now : 1;
        if (g_in.dashAt && (!dashHead || (!rClick && now - g_in.dashAt > 210))) g_in.dashAt = 0;
        if (g_in.dashAt) {
            g_sprintAt = now;
            if (now - g_in.dashAt >= 60) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        } else if (rClick && !menuBtn) {
            p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        }
        g_in.rClickWas = rClick;
        // Spread both gripped hands sideways from the chest. The left stick click also transforms. What
        // the grips started there - the equipment in the left hand, the two-handed hold - is dropped, not used
        static int transformPulse;
        if (!onTurret && !WheelIsOpen() && TransformGesture(gripDown, grip1Down)) {
            transformPulse = 8;
            if (g_in.equipHeld) { g_in.equipHeld = false; TechBack(); Log("vr: the equipment put back (transforming)"); }
            DesigBack(now, "transforming");
            g_twoHand = false;
        }
        if (transformPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB; transformPulse--; }
        if (lClick) p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
    }

    bool menu = menuBtn;
    if (g_in.menuCombo) {   // (pressed for the settings menu: not the game's)
        if (!menu) g_in.menuCombo = false;
        g_in.startPulse = 0;
    } else {
        if (menu && !g_in.menuWas) g_in.menuDownAt = now;
        // (a face button down with it is a combo being pressed: no Back)
        if (menu && now - g_in.menuDownAt > 600 && !b && !y && !GetBool(xr.btn[kA]) && !GetBool(xr.btn[kX])) p.wButtons |= XINPUT_GAMEPAD_BACK;
        if (!menu && g_in.menuWas && now - g_in.menuDownAt <= 600) g_in.startPulse = 8;
    }
    g_in.menuWas = menu;
    if (g_in.startPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_START; g_in.startPulse--; }

    g_boostSteeringAt = gameplay && WeaponsVehicleForm() && p.bLeftTrigger > 30 ? now : 0;
    float pullY = 0.0f;
    int grappleHand = GrapplePull(pullY);
    if (grappleHand >= 0 && pullY < 0.0f) {
        p.sThumbLX = 0;
        p.sThumbLY = AxisToShort(pullY);
    }
    for (int h = 0; h < 2; h++) {
        float a = g_rumble[h];
        if (grappleHand < 0 && a > 0.02f) VRHaptic(h, std::min(a, 1.0f), 0.05f);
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
static std::atomic<float> g_aspect{ 16.0f / 9.0f };
static volatile DWORD g_lastStereoTick;

static bool StereoActive() { return GetTickCount() - g_lastStereoTick < 250; }

static EyeFrame g_pairEyes[2];         // the stereo pair located for this tick's double drawing
static volatile int g_drawEye = -1;     // the eye the viewport drawing under way is for (-1: none)
void VRSetDrawEye(int eye) { g_drawEye = eye; }
int VRDrawEye() { return g_drawEye; }

static VRHandPose g_reticleAim;   // (g_stereoMutex) the gun hand's shot ray (ShotPose)
static VRHandPose g_gunAim;       // (g_stereoMutex) ... and its aim as the gun sits (the gun's own line while adjusting)
static bool LocateEyes(const int* eyes, int count, VREyeView* outs)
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
    float half = std::min(atanf(std::max(tanH, tanV * aspect) * g_cfg.fovScale), 1.39f);
    tanH = tanf(half);
    VRHandPose aim[2], grip[2];
    // the controllers at the same time (the actions were synced by the latest UpdateInput)
    for (int h = 0; h < 2; h++) {
        XrSpace sp[2] = { xr.aimSpace[h], xr.gripSpace[h] };
        VRHandPose* dst[2] = { &aim[h], &grip[h] };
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
    GripRefresh();
    GripApply(aim[1], grip[1]);                                // (how the gun sits in the hand; frozen while adjusting)
    GunPoseApply(aim[1], grip[1], grip[0], views[0].pose, li.displayTime);   // (two-handed, smoothed)
    VRHandPose shot = ShotPose(aim[1]);                        // (where it shoots: the gun's AimTurn)
    // the designator in the hand with its call on (designator.cpp): the game aims along it, from its tip - the marker
    // where it points, the beam out of it
    if (g_desigHeld && DesignatorOn() && aim[0].valid) {
        const XrVector3f f = QRot({ aim[0].qx, aim[0].qy, aim[0].qz, aim[0].qw }, { 0, 0, -1 });
        shot = aim[0];
        shot.px += f.x * 0.06f; shot.py += f.y * 0.06f; shot.pz += f.z * 0.06f;
        std::lock_guard<std::mutex> lock(g_desigTipMutex);
        g_desigTip = { shot.px, shot.py, shot.pz };
        g_desigTipAt = GetTickCount();
    }
    // PhysicalAim: the gun raised to the ready position - in front of the face and pointing where you look (TWFC-VR's
    // rule: the gun hand within 0.45 m of the head, not below it, along the gaze) - aims finely without LT
    g_raised = false;
    if (aim[1].valid && g_twoHand) {
        const XrPosef& h = views[0].pose;
        XrVector3f hf = QRot(h.orientation, { 0, 0, -1 });
        XrVector3f gf = QRot({ shot.qx, shot.qy, shot.qz, shot.qw }, { 0, 0, -1 });
        float dx = aim[1].px - h.position.x, dy = aim[1].py - h.position.y, dz = aim[1].pz - h.position.z;
        float along = gf.x * hf.x + gf.y * hf.y + gf.z * hf.z;
        g_raised = sqrtf(dx * dx + dy * dy + dz * dz) < 0.45f && dy > -0.30f && along > 0.8f;
    }
    // the right aim of the newest located frame: the VR reticle (the game shoots along this same ray)
    if (aim[1].valid) {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        g_reticleAim = shot;
        g_gunAim = aim[1];
    }
    for (int i = 0; i < count; i++) {
        EyeFrame f;
        f.eye = eyes[i];
        f.pose = views[f.eye].pose;
        f.fov.angleLeft = -half;
        f.fov.angleRight = half;
        f.fov.angleUp = atanf(tanH / aspect);
        f.fov.angleDown = -f.fov.angleUp;
        if (count == 2) {
            g_pairEyes[f.eye] = f;   // drawn and presented later in this same tick
        } else {
            std::lock_guard<std::mutex> lock(g_stereoMutex);
            g_pending.push_back(f);
            while (g_pending.size() > 4) g_pending.pop_front();   // presents fell behind (loading etc.)
        }
        VREyeView& o = outs[i];
        o.eye = f.eye;
        o.px = f.pose.position.x; o.py = f.pose.position.y; o.pz = f.pose.position.z;
        o.qx = f.pose.orientation.x; o.qy = f.pose.orientation.y; o.qz = f.pose.orientation.z; o.qw = f.pose.orientation.w;
        o.renderFovDeg = half * 2.0f * 57.2957795f;
        o.headX = 0.5f * (views[0].pose.position.x + views[1].pose.position.x);
        o.headY = 0.5f * (views[0].pose.position.y + views[1].pose.position.y);
        o.headZ = 0.5f * (views[0].pose.position.z + views[1].pose.position.z);
        for (int h = 0; h < 2; h++) { o.aim[h] = aim[h]; o.grip[h] = grip[h]; }
        o.shot = shot;
    }
    if (count == 1) g_lastStereoTick = GetTickCount();
    return true;
}

// Alternate-eye mode: one eye per game frame.
bool VRBeginGameFrame(VREyeView& out)
{
    int eye = g_nextEye;
    if (!LocateEyes(&eye, 1, &out)) return false;
    g_nextEye ^= 1;
    return true;
}

// Both eyes from one game frame (the viewport is drawn twice, see camera.cpp): left, then right.
bool VRBeginStereoPair(VREyeView& left, VREyeView& right)
{
    static const int eyes[2] = { 0, 1 };
    VREyeView v[2];
    if (!LocateEyes(eyes, 2, v)) return false;
    left = v[0];
    right = v[1];
    return true;
}

// ---------------------------------------------------------------------------------------------
// The sniper's lens (TWFC-VR's; the user, 2026-11-15: "a TWFC-style zoom lens, only under LT"): the sniper rifle in
// hand and LT held, a round lens on the gun shows the part of the right eye's image around where the shot lands,
// magnified as much as the game's own zoom magnifies (the ratio of its FOVs under LT, CameraGameZoom; the last one
// seen, ScopeZoom before that): what it shows is its angle from the eye divided by that. It is cut from the eye
// image (no extra rendering), so it is only as sharp as that part of it. Scope=0: the game's scope picture
// on the reticle layer instead (VRNativeScope). Its place: [Weapon.<class>] Scope (right, up, forward, size; metres
// in the gun's aim axes), else ScopeUp / ScopeForward / ScopeSize.
static Chain g_scope;
static bool g_scopeHasImage;
static volatile DWORD g_scopeShownTick;
bool VRScopeHidesGun() { return g_cfg.scopeHideGun && GetTickCount() - g_scopeShownTick < 200; }

static bool ScopeWanted(VRHandPose& a)
{
    if (!g_cfg.scope || g_cfg.aimMode != 1 || !CameraOwnsTurning() || !VRSniperScopeActive()) return false;
    std::lock_guard<std::mutex> lock(g_stereoMutex);
    a = g_reticleAim;
    return a.valid;
}

static float ScopeZoom(const char** from = nullptr)
{
    static float last;
    float m;
    bool now = CameraGameZoom(m);
    if (now) last = std::min(m, 20.0f);
    if (from) *from = now ? "the game's zoom" : last > 1.0f ? "the game's zoom seen last" : "ScopeZoom";
    return last > 1.0f ? last : std::max(g_cfg.scopeZoom, 1.0f);
}

static void ScopePlace(float s[4])   // right, up, forward, size (m)
{
    std::lock_guard<std::mutex> lock(g_wgMutex);
    if (g_wg.scopeSet) memcpy(s, g_wg.scope, 4 * sizeof(float));
    else { s[0] = 0; s[1] = g_cfg.scopeUp; s[2] = g_cfg.scopeForward; s[3] = g_cfg.scopeSize; }
    if (g_handsSwapped) s[0] = -s[0];
}

static XrVector3f ScopeCenter(const VRHandPose& a, const float sc[4])
{
    XrQuaternionf o = { a.qx, a.qy, a.qz, a.qw };
    XrVector3f fwd = QRot(o, { 0, 0, -1 }), up = QRot(o, { 0, 1, 0 }), right = QRot(o, { 1, 0, 0 });
    return { a.px + right.x * sc[0] + up.x * sc[1] + fwd.x * sc[2], a.py + right.y * sc[0] + up.y * sc[1] + fwd.y * sc[2],
             a.pz + right.z * sc[0] + up.z * sc[1] + fwd.z * sc[2] };
}

// The right eye's image: the part around where the shot lands cut out of it into the lens.
static void UpdateScope(ID3D11Texture2D* bb, const XrPosef& eye, const XrFovf& fov)
{
    g_scopeHasImage = false;
    VRHandPose a;
    if (!ScopeWanted(a)) return;
    XrVector3f fwd = QRot({ a.qx, a.qy, a.qz, a.qw }, { 0, 0, -1 });
    float hit = CameraAimHitMeters();
    float d = hit > 0.0f ? std::min(std::max(hit, 0.4f), 300.0f) : 50.0f;   // (unknown: 50 m)
    XrVector3f dir = { a.px + fwd.x * d - eye.position.x, a.py + fwd.y * d - eye.position.y, a.pz + fwd.z * d - eye.position.z };
    XrVector3f e = QRot(QConj(eye.orientation), dir);   // into eye space (forward = -Z)
    if (e.z > -0.1f * sqrtf(e.x * e.x + e.y * e.y + e.z * e.z)) return;   // (not in front of the eye)
    float tl = tanf(fov.angleLeft), tr = tanf(fov.angleRight), tu = tanf(fov.angleUp), td = tanf(fov.angleDown);
    float u = (e.x / -e.z - tl) / (tr - tl), v = (tu - e.y / -e.z) / (tu - td);
    float sc[4];
    ScopePlace(sc);
    XrVector3f c = ScopeCenter(a, sc);
    c = { c.x - eye.position.x, c.y - eye.position.y, c.z - eye.position.z };
    float dist = std::max(sqrtf(c.x * c.x + c.y * c.y + c.z * c.z), 0.08f), zoom = ScopeZoom();
    float s = sc[3] / dist / zoom;   // (2 tan of half its angle from the eye, / the zoom)
    float rect[4] = { 0, 0, s / (tr - tl), s / (tu - td) };
    rect[0] = u - rect[2] * 0.5f;
    rect[1] = v - rect[3] * 0.5f;
    g_scopeHasImage = CopyToChain(g_scope, bb, rect, 512);
    static DWORD logAt;
    if (GetTickCount() - logAt > 3000) {
        logAt = GetTickCount();
        Log("vr: scope cut at %.3f %.3f of the right eye, %.3f x %.3f (the lens %.0f cm from it, x%.2f)", u, v, rect[2], rect[3], dist * 100.0f, zoom);
    }
}

// A present of a stereo pair's drawing: its image goes to that eye's swapchain.
static void StorePairEye(ID3D11Texture2D* bb, int eye)
{
    const EyeFrame& f = g_pairEyes[eye];
    Chain& c = g_eyes[eye];
    g_lastStereoTick = GetTickCount();
    if (!CopyToChain(c, bb)) return;
    if (eye == 1) UpdateScope(bb, f.pose, f.fov);
    XrCompositionLayerProjectionView& v = g_eyeViews[eye];
    v = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
    v.pose = f.pose;
    v.fov = f.fov;
    v.subImage.swapchain = c.sc;
    v.subImage.imageRect = { { 0, 0 }, { (int32_t)c.width, (int32_t)c.height } };
    g_eyeHave[eye] = true;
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
    if (f.eye == 1) UpdateScope(bb, f.pose, f.fov);
    XrCompositionLayerProjectionView& v = g_eyeViews[f.eye];
    v = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
    v.pose = f.pose;
    v.fov = f.fov;
    v.subImage.swapchain = c.sc;
    v.subImage.imageRect = { { 0, 0 }, { (int32_t)c.width, (int32_t)c.height } };
    g_eyeHave[f.eye] = true;
}

// ---------------------------------------------------------------------------------------------
// Floating HUD: the game's HUD (split off by hud.cpp) on a panel in front of the player that follows the head with
// some lag, like a helmet display that settles where you look.
static Chain g_hudChain;
static bool g_hudHasImage;
static float g_hudYaw, g_hudPitch;             // smoothed panel direction (radians, OpenXR LOCAL)
static bool g_hudPoseInit;
static LARGE_INTEGER g_hudLastT;

// Subtitle fit: the subtitles' horizontal extent (the widest line, 0..1 of the width about the centre), measured on the
// GPU into 256 columns and read back two pairs later; CopyHud scales a long line down so that it stays on the panel.
static ID3D11Texture2D* g_extTex;
static ID3D11RenderTargetView* g_extRtv;
static ID3D11Texture2D* g_extStage[3];
static long g_extN;
static float g_subExtent;

static void MeasureSubtitles(ID3D11DeviceContext* imm, ID3D11ShaderResourceView* subs)
{
    if (!xr.blit.psExtent) return;
    if (!g_extTex) {
        D3D11_TEXTURE2D_DESC d = { 256, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
        if (FAILED(xr.device->CreateTexture2D(&d, nullptr, &g_extTex)) ||
            FAILED(xr.device->CreateRenderTargetView(g_extTex, nullptr, &g_extRtv))) { xr.blit.psExtent = nullptr; return; }
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& t : g_extStage)
            if (FAILED(xr.device->CreateTexture2D(&d, nullptr, &t))) { xr.blit.psExtent = nullptr; return; }
    }
    if (g_extN >= 2) {
        ID3D11Texture2D* st = g_extStage[(g_extN - 2) % 3];
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(imm->Map(st, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
            const uint8_t* p = (const uint8_t*)m.pData;
            int lo = -1, hi = -1;
            for (int i = 0; i < 256; i++)
                if (p[i * 4] > 24) { if (lo < 0) lo = i; hi = i; }
            imm->Unmap(st, 0);
            g_subExtent = lo < 0 ? 0.0f : 2 * std::max(fabsf(lo / 256.0f - 0.5f), fabsf((hi + 1) / 256.0f - 0.5f));
        }
    }
    D3D11_VIEWPORT vp = { 0, 0, 256, 1, 0, 1 };
    xr.blit.Draw(xr.device, imm, subs, g_extRtv, 256, 1, false, false, &vp, false, false, xr.blit.psExtent);
    imm->CopyResource(g_extStage[g_extN % 3], g_extTex);
    g_extN++;
}

// the panel layer (or null: only subtitles this pair) and the subtitles' layer over it, scaled up about the bottom centre
static bool CopyHud(ID3D11ShaderResourceView* srv, ID3D11ShaderResourceView* subs)
{
    ID3D11Resource* r = nullptr;
    (srv ? srv : subs)->GetResource(&r);
    UINT w = 0, h = 0;
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) {
        D3D11_TEXTURE2D_DESC d;
        t->GetDesc(&d);
        w = d.Width;
        h = d.Height;
        t->Release();
    }
    SafeRelease(r);
    if (!w) return false;
    if (!g_hudChain.sc || g_hudChain.width != w || g_hudChain.height != h)
        if (!CreateChain(g_hudChain, w, h)) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_hudChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_hudChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    if (srv) xr.blit.Draw(xr.device, imm, srv, g_hudChain.rtvs[idx], w, h, xr.linearize, true);
    if (subs) {
        // the viewport may reach past the image: D3D11 clips to it. Anchor: the bottom centre, at the HUD bars' top - the
        // subtitle line (at 0.895 of the height) rises to ~0.86 at x2, between the button hints (0.78) and the bars
        MeasureSubtitles(imm, subs);
        float k = std::max(0.5f, std::min(3.0f, g_cfg.subtitleScale)), ax = 0.5f * w, ay = 0.93f * h;
        if (g_subExtent > 0.05f) k = std::min(k, std::max(1.0f, 0.97f / g_subExtent));   // a long line: as big as fits
        D3D11_VIEWPORT vp = { ax - ax * k, ay - ay * k, w * k, h * k, 0, 1 };
        xr.blit.Draw(xr.device, imm, subs, g_hudChain.rtvs[idx], w, h, xr.linearize, true, &vp, true, !srv);
    }
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_hudChain.sc, &ri);
    return true;
}

static bool BuildHud(const XrPosef& headPose, XrCompositionLayerQuad& q)
{
    if (!g_hudHasImage) return false;
    // head yaw / pitch from the orientation (forward = -Z)
    const XrQuaternionf& o = headPose.orientation;
    float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
    float yaw = atan2f(-fx, -fz), pitch = asinf(std::max(-1.0f, std::min(1.0f, fy)));
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    float dt = g_hudPoseInit ? (float)(now.QuadPart - g_hudLastT.QuadPart) / freq.QuadPart : 0.0f;
    g_hudLastT = now;
    if (!g_hudPoseInit || dt > 1.0f) { g_hudYaw = yaw; g_hudPitch = pitch; g_hudPoseInit = true; dt = 0.0f; }
    float k = 1.0f - expf(-dt * g_cfg.hudFollowSpeed);
    float dy = yaw - g_hudYaw;
    while (dy > 3.14159265f) dy -= 6.2831853f;
    while (dy < -3.14159265f) dy += 6.2831853f;
    g_hudYaw += dy * k;
    g_hudPitch += (pitch - g_hudPitch) * k;

    float cy = cosf(g_hudYaw), sy = sinf(g_hudYaw), cp = cosf(g_hudPitch), sp = sinf(g_hudPitch);
    float d = g_cfg.hudDistance;
    // direction for yaw (about +Y, 0 = -Z) and pitch (positive = up)
    float dx = -sy * cp, dyv = sp, dz = -cy * cp;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_hudChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)g_hudChain.width, (int32_t)g_hudChain.height } };
    q.pose.position = { headPose.position.x + dx * d, headPose.position.y + dyv * d, headPose.position.z + dz * d };
    // orientation: yaw about Y, then pitch about X (quad faces +Z, i.e. back towards the player)
    float hy = g_hudYaw * 0.5f, hp = g_hudPitch * 0.5f;
    float qy0 = sinf(hy), qw0 = cosf(hy), qx1 = sinf(hp), qw1 = cosf(hp);
    q.pose.orientation = { qw0 * qx1, qy0 * qw1, -qy0 * qx1, qw0 * qw1 };
    float w = g_cfg.hudWidth;
    q.size = { w, w * (float)g_hudChain.height / (float)g_hudChain.width };
    return true;
}

// [VR] StoreScreen (the user, 2026-11-16: "the upgrade screen on the Teletraan itself"): while the store's pause holds
// the world in stereo (camera.cpp, MenuInWorld) its menu - the HUD panel - stands on the console, still in the world
// (camera.cpp places it: StoreScreenAt), turned to where the player stands, StoreScreenAt's width (m).
static bool BuildStoreScreen(XrCompositionLayerQuad& q)
{
    float c[3], lc[3];
    if (!g_cfg.storeScreen || !g_hudHasImage || !CameraStoreScreen(c) || !CameraWorldToVR(c, lc)) return false;
    const float* o = g_cfg.storeScreenAt;
    float turn = atan2f(-lc[0], -lc[2]);   // (the quad's +Z: towards the local origin, the player's place)
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_hudChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)g_hudChain.width, (int32_t)g_hudChain.height } };
    q.pose.position = { lc[0], lc[1], lc[2] };
    q.pose.orientation = { 0.0f, sinf(turn * 0.5f), 0.0f, cosf(turn * 0.5f) };
    float w = std::max(0.1f, o[3]);
    q.size = { w, w * (float)g_hudChain.height / (float)g_hudChain.width };
    static DWORD logAt;
    if (GetTickCount() - logAt > 3000) {
        logAt = GetTickCount();
        Log("vr: the store's screen at %.2f %.2f %.2f (local), turned %.0f deg, %.2f m wide", lc[0], lc[1], lc[2], turn * 57.2958f, w);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Weapon wheel (TWFC-VR's, like Half-Life: Alyx): B held opens a ring of the weapons around the right hand; move the
// hand onto one and let go of B to take it. Render thread (UpdateInput).
static bool LocateSpace(XrSpace s, XrTime t, XrPosef& out)
{
    if (!s || !t) return false;
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    if (XR_FAILED(xrLocateSpace(s, xr.localSpace, t, &loc))) return false;
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((loc.locationFlags & need) != need) return false;
    out = loc.pose;
    return true;
}

// Hand h now (0 left, 1 right): its position and the head's (local space), its speed (m/s) and how much of its
// motion goes where the head looks (-1..1).
static bool HandMotion(int h, XrPosef& hand, XrPosef& head, float& speed, float& along)
{
    XrTime t = g_lastDisplayTime.load();
    if (!t || !xr.gripSpace[h] || !LocateSpace(xr.viewSpace, t, head)) return false;
    XrSpaceVelocity vel = { XR_TYPE_SPACE_VELOCITY };
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION, &vel };
    if (XR_FAILED(xrLocateSpace(xr.gripSpace[h], xr.localSpace, t, &loc)) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT))
        return false;
    hand = loc.pose;
    speed = along = 0.0f;
    if (!(vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT)) return true;
    const XrVector3f& v = vel.linearVelocity;
    speed = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
    const XrQuaternionf& o = head.orientation;   // forward = -Z of the head
    float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
    if (speed > 0.01f) along = (v.x * fx + v.y * fy + v.z * fz) / speed;
    return true;
}

static bool LeftHandMotion(XrPosef& hand, XrPosef& head, float& speed, float& along)
{
    return HandMotion(0, hand, head, speed, along);
}

// The gun hand (the right role; with the hands swapped the left controller) swung fast (MeleeSpeed, m/s), not
// backwards: melee - a gun bash, or a punch with an empty hand. The other hand's swing is nothing (it throws,
// holds the gun's front, draws from the belt).
static bool MeleePunch()
{
    XrPosef hand, head;
    float speed, along;
    if (!HandMotion(1, hand, head, speed, along) || speed <= g_cfg.meleeSpeed || along <= 0.3f) return false;
    VRHaptic(1, 1.0f, 0.08f);
    Log("vr: melee swing (gun hand, %.1f m/s)", speed);
    return true;
}

// The left hand from the head (tracking space, m)
static bool LeftFromHead(float out[3])
{
    XrPosef hand, head;
    float speed, along;
    if (!LeftHandMotion(hand, head, speed, along)) return false;
    out[0] = hand.position.x - head.position.x; out[1] = hand.position.y - head.position.y; out[2] = hand.position.z - head.position.z;
    return true;
}

// The belt's two pockets (T.E.C.H., user 2026-11-15): BeltOffset from the eyes (right, up, forward, m) is the left
// one - the offensive item (d-pad left) - and its mirror the right one - the defensive item (d-pad right). They turn
// with the head's heading (looking down at the belt, the heading comes from the head's up).
static XrQuaternionf BeltHeading(const XrPosef& head)
{
    XrVector3f f = QRot(head.orientation, { 0, 0, -1 }), u = QRot(head.orientation, { 0, 1, 0 });
    float down = std::max(-f.y, 0.0f);
    float yaw = atan2f(-(f.x + u.x * down), -(f.z + u.z * down));
    return { 0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f) };
}

static XrVector3f PocketAt(const XrPosef& head, int slot)
{
    XrVector3f o = QRot(BeltHeading(head), { slot ? -g_cfg.beltOffset[0] : g_cfg.beltOffset[0], g_cfg.beltOffset[1], -g_cfg.beltOffset[2] });
    return { head.position.x + o.x, head.position.y + o.y, head.position.z + o.z };
}

// The designator's place on the belt (VR_DESIGN stage 2): the left pocket's plus [Input] DesignatorOffset (right, up,
// forward, m) - on the left hip, behind it
static XrVector3f DesignatorAt(const XrPosef& head)
{
    const float* b = g_cfg.beltOffset;
    const float* d = g_cfg.designatorOffset;
    XrVector3f o = QRot(BeltHeading(head), { b[0] + d[0], b[1] + d[1], -(b[2] + d[2]) });
    return { head.position.x + o.x, head.position.y + o.y, head.position.z + o.z };
}

// What the left hand is at on the belt - 0 the left pocket (offensive), 1 the right one (defensive), each within 0.2 m
// and with an item in it; 2 the designator, within 0.15 m while it is there - the nearest; -1 nothing. GrenadeGrab=0:
// the offensive one anywhere (but at the designator).
static int LeftHipItem()
{
    const unsigned slots = WeaponsEquipmentSlots();
    const bool desig = DesignatorShown();
    if (!g_cfg.grenadeGrab && !desig) return slots & 1 ? 0 : -1;
    XrPosef hand, head;
    float speed, along;
    if (!LeftHandMotion(hand, head, speed, along)) return -1;
    int item = -1;
    float nearest = 1e9f;
    auto check = [&](XrVector3f at, float r, int id) {
        float dx = hand.position.x - at.x, dy = hand.position.y - at.y, dz = hand.position.z - at.z;
        float d = dx * dx + dy * dy + dz * dz;
        if (d < r * r && d < nearest) { nearest = d; item = id; }
    };
    if (g_cfg.grenadeGrab)
        for (int slot = 0; slot < 2; slot++)
            if (slots & (1u << slot)) check(PocketAt(head, slot), 0.2f, slot);
    if (desig) check(DesignatorAt(head), 0.15f, 2);
    if (item < 0 && !g_cfg.grenadeGrab && (slots & 1)) item = 0;
    return item;
}

// The pocket the left hand is at (LeftHipItem): 0 / 1, -1 none
static int LeftPocket()
{
    const int item = LeftHipItem();
    return item == 0 || item == 1 ? item : -1;
}

// The left hand thrown forward (ThrowSpeed, m/s, mostly where the head looks).
static bool LeftThrow()
{
    XrPosef hand, head;
    float speed, along;
    if (!LeftHandMotion(hand, head, speed, along) || speed <= g_cfg.throwSpeed || along <= 0.6f) return false;
    VRHaptic(0, 0.7f, 0.06f);
    Log("vr: equipment thrown (%.1f m/s)", speed);
    return true;
}

static XrQuaternionf BasisToQuat(XrVector3f x, XrVector3f y, XrVector3f z)
{
    float tr = x.x + y.y + z.z;
    if (tr > 0) { float s = sqrtf(tr + 1.0f) * 2; return { (y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s }; }
    if (x.x > y.y && x.x > z.z) { float s = sqrtf(1.0f + x.x - y.y - z.z) * 2; return { 0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s }; }
    if (y.y > z.z) { float s = sqrtf(1.0f + y.y - x.x - z.z) * 2; return { (y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s }; }
    float s = sqrtf(1.0f + z.z - x.x - y.y) * 2;
    return { (z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s };
}

struct Wheel {
    bool open = false;
    int hand = 1;
    XrVector3f center = {}, right = {}, up = {};
    XrQuaternionf orient = { 0, 0, 0, 1 };
    int count = 0, hot = -1, current = -1;
    int item[10] = {};                       // weapon list index per slot, or kItemNext
    wchar_t label[10][40] = {};
    bool dirty = true;
};
enum { kItemNext = -2, kItemEmpty = -3 };
static Wheel g_wheel;
static Chain g_wheelChain;
static const UINT kWheelPx = 384;
static volatile int g_dbgWheelHand = -2, g_dbgWheelHot = -1;   // debug "wheel <hand> <slot>" (hand -1 = choose)
void VRDebugWheel(int hand, int hot) { g_dbgWheelHot = hot; g_dbgWheelHand = hand; }
static bool WheelIsOpen() { return g_wheel.open; }
static const wchar_t* Tr(const wchar_t* ru, const wchar_t* en) { return g_cfg.english ? en : ru; }
static const wchar_t kLabelNext[] = L"\x0421\x043B\x0435\x0434. \x043E\x0440\x0443\x0436\x0438\x0435";   // "Next weapon" in Russian
static const wchar_t kLabelEmpty[] = L"\x041F\x0443\x0441\x0442\x0430\x044F \x0440\x0443\x043A\x0430";   // "Empty hand"

// "Empty hand" chosen on the wheel (always offered): the gun is put away - hidden (body.cpp), it does not fire - and
// the right hand is free like the left one. Choosing a weapon, or the right stick flicked, takes the gun back.
static volatile bool g_rightEmpty;
bool VRRightEmpty() { return g_rightEmpty && WeaponsRobotForm(); }

// inputblock.cpp: the headset session is running (mouse/keyboard blocked meanwhile)
bool VRIsRunning() { return xr.running; }
// the dash button (right stick click, LB) held, or let go less than 0.8 s ago: the body goes where the head looks
bool VRSprinting() { DWORD t = g_sprintAt; return t && GetTickCount() - t < 800; }

// pull.cpp: a hand that holds nothing and may pull a pickup (robot form, not the equipment, no wheel open)
bool VRHandFree(int hand)
{
    if (!WeaponsRobotForm() || g_wheel.open) return false;
    return hand == 0 ? !g_in.equipHeld : VRRightEmpty() || BodyRightHandFree();
}

void VRBuzz(int hand, float amplitude, float seconds) { VRHaptic(hand, amplitude, seconds); }
DWORD VRMeleeAt() { return g_in.punchAt; }

static void WheelAdd(Wheel& w, int item, const wchar_t* label)
{
    if (w.count >= 10) return;
    w.item[w.count] = item;
    wcscpy_s(w.label[w.count++], label);
}

static void WheelOpen(int handIndex)
{
    XrTime t = g_lastDisplayTime.load();
    XrPosef hand, head;
    if (!LocateSpace(xr.gripSpace[handIndex], t, hand) || !LocateSpace(xr.viewSpace, t, head)) {
        Log("vr: weapon wheel: no hand / head pose");
        return;
    }
    Wheel& w = g_wheel;
    w.count = 0;
    w.current = -1;
    WeaponList wl;
    WeaponsGetList(wl);
    for (int i = 0; i < wl.count && w.count < 8; i++) {
        if (i == wl.current && !g_rightEmpty) w.current = w.count;
        WheelAdd(w, i, wl.name[i]);
    }
    if (!wl.count) WheelAdd(w, kItemNext, Tr(kLabelNext, L"Next weapon"));   // inventory unknown: still "next weapon"
    if (g_rightEmpty || wl.current < 0) w.current = w.count;
    WheelAdd(w, kItemEmpty, Tr(kLabelEmpty, L"Empty hand"));
    // the ring faces the head, upright
    w.center = hand.position;
    XrVector3f f = { head.position.x - hand.position.x, head.position.y - hand.position.y, head.position.z - hand.position.z };
    float l = sqrtf(f.x * f.x + f.y * f.y + f.z * f.z);
    f = l > 0.05f ? XrVector3f{ f.x / l, f.y / l, f.z / l } : XrVector3f{ 0, 0, 1 };
    XrVector3f r = { f.z, 0.0f, -f.x };   // up(0,1,0) x f
    float lr = sqrtf(r.x * r.x + r.z * r.z);
    if (lr < 1e-3f) return;
    r = { r.x / lr, 0.0f, r.z / lr };
    XrVector3f u = { f.y * r.z - f.z * r.y, f.z * r.x - f.x * r.z, f.x * r.y - f.y * r.x };
    w.right = r; w.up = u;
    w.orient = BasisToQuat(r, u, f);
    w.hand = handIndex;
    w.hot = -1;
    w.dirty = true;
    w.open = true;
    VRHaptic(handIndex, 0.3f, 0.03f);
    Log("vr: weapon wheel open (%d slots)", w.count);
}

static void WheelChoose()
{
    Wheel& w = g_wheel;
    if (w.hot < 0 || w.hot >= w.count) return;
    int item = w.item[w.hot];
    g_rightEmpty = item == kItemEmpty;
    if (item == kItemNext) g_in.weaponPulse = 6;
    else if (item >= 0) WeaponsSelect(item);
    Log("vr: weapon wheel -> slot %d (item %d)", w.hot, item);
    VRHaptic(w.hand, 0.6f, 0.05f);
}

static void WheelOpenHand(int hand) { if (!g_wheel.open && g_dbgWheelHand == -2) WheelOpen(hand); }
static int WheelHand() { return g_wheel.hand; }

static void WheelCloseRight(bool choose)
{
    if (!g_wheel.open || g_dbgWheelHand != -2) return;
    if (choose) WheelChoose();
    g_wheel.open = false;
}

// the slot under the hand (slot 0 at the top, then clockwise); the debug command's slot instead
static void WheelTrack()
{
    Wheel& w = g_wheel;
    if (g_dbgWheelHand >= 0) {
        if (!w.open) WheelOpen(g_dbgWheelHand);
        if (w.open && w.hot != g_dbgWheelHot) { w.hot = g_dbgWheelHot; w.dirty = true; }
        return;
    }
    if (g_dbgWheelHand == -1) {
        if (w.open) WheelChoose();
        w.open = false;
        g_dbgWheelHand = -2;
        return;
    }
    XrPosef hand;
    if (!w.open || !LocateSpace(xr.gripSpace[w.hand], g_lastDisplayTime.load(), hand)) return;
    XrVector3f d = { hand.position.x - w.center.x, hand.position.y - w.center.y, hand.position.z - w.center.z };
    float x = d.x * w.right.x + d.y * w.right.y + d.z * w.right.z, y = d.x * w.up.x + d.y * w.up.y + d.z * w.up.z;
    int hot = -1;
    if (sqrtf(x * x + y * y) > g_cfg.wheelSize * 0.12f && w.count) {
        float a = atan2f(x, y);
        if (a < 0) a += 6.2831853f;
        hot = (int)floorf(a / (6.2831853f / w.count) + 0.5f) % w.count;
    }
    if (hot != w.hot) { w.hot = hot; w.dirty = true; if (hot >= 0) VRHaptic(w.hand, 0.15f, 0.02f); }
}

// The right stick flicked up (dir 1) = the previous weapon of the list, down (-1) = the next one; the list unknown:
// the game's "next weapon".
static void WheelStepWeapon(int dir)
{
    VRHaptic(1, 0.6f, 0.05f);
    if (g_rightEmpty) {   // the empty hand takes the gun back first
        g_rightEmpty = false;
        Log("vr: right stick -> the gun back in the hand");
        return;
    }
    WeaponList wl;
    WeaponsGetList(wl);
    if (wl.count < 2 || wl.current < 0) {
        g_in.weaponPulse = 6;
        Log("vr: right stick %s -> next weapon (list unknown)", dir > 0 ? "up" : "down");
        return;
    }
    int i = (wl.current + (dir > 0 ? wl.count - 1 : 1)) % wl.count;
    WeaponsSelect(i);
    Log("vr: right stick %s -> weapon %d of %d", dir > 0 ? "up" : "down", i, wl.count);
}

// Draws the ring in the look of the game's own interface: dark see-through panels with thin cyan edges, the choice
// under the hand lit in orange, the weapon in hand in cyan, names in capitals in a square condensed face. GDI into a
// bitmap twice the size (no anti-aliasing of its own), then halved into the swapchain image.
static bool DrawWheel()
{
    Wheel& w = g_wheel;
    const UINT S = kWheelPx, K = 2, B = S * K;
    if (!g_wheelChain.sc && !CreateChain(g_wheelChain, S, S)) return false;
    static std::vector<uint32_t> px;
    if (w.dirty || px.empty()) {
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)B, -(LONG)B, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return false; }
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        const COLORREF kKey = RGB(255, 0, 255);   // background: left transparent
        const COLORREF kPanel = RGB(10, 22, 28), kCurrent = RGB(18, 62, 76), kHot = RGB(255, 147, 51);
        const COLORREF kEdge = RGB(64, 186, 222), kHotEdge = RGB(255, 214, 150), kText = RGB(150, 222, 245), kHotText = RGB(26, 16, 6);
        {
            HBRUSH key = CreateSolidBrush(kKey);
            RECT all = { 0, 0, (LONG)B, (LONG)B };
            FillRect(dc, &all, key);
            DeleteObject(key);
        }
        float c = B / 2.0f, R = B / 2.0f - 2.0f * K;
        float rIn = R * 0.36f, rOut = R - 1.0f * K;
        auto pt = [&](float a, float r) { return POINT{ (LONG)lroundf(c + sinf(a) * r), (LONG)lroundf(c - cosf(a) * r) }; };
        int n = std::max(w.count, 1);
        float step = 6.2831853f / n, gap = std::min(0.05f, step * 0.08f);
        HPEN edge = CreatePen(PS_SOLID, 2 * K, kEdge), hotEdge = CreatePen(PS_SOLID, 3 * K, kHotEdge);
        HBRUSH panel = CreateSolidBrush(kPanel), current = CreateSolidBrush(kCurrent), hot = CreateSolidBrush(kHot);
        HGDIOBJ oldPen = SelectObject(dc, edge), oldBrush = SelectObject(dc, panel);
        for (int i = 0; i < w.count; i++) {
            float a0 = i * step - step / 2 + gap, a1 = i * step + step / 2 - gap;
            POINT p[48];
            int m = 0;
            const int arc = 20;
            for (int k = 0; k <= arc; k++) p[m++] = pt(a0 + (a1 - a0) * k / arc, rOut);
            for (int k = arc; k >= 0; k--) p[m++] = pt(a0 + (a1 - a0) * k / arc, rIn);
            SelectObject(dc, i == w.hot ? hot : i == w.current ? current : panel);
            SelectObject(dc, i == w.hot ? hotEdge : edge);
            Polygon(dc, p, m);
        }
        {
            POINT p[8];
            float r0 = R * 0.29f;
            for (int k = 0; k < 8; k++) p[k] = pt(6.2831853f * (k + 0.5f) / 8, r0);
            SelectObject(dc, panel);
            SelectObject(dc, edge);
            Polygon(dc, p, 8);
        }
        HFONT font = CreateFontW(-(int)(B / 15), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0,
                                 L"Bahnschrift SemiBold Condensed");
        HFONT smallFont = CreateFontW(-(int)(B / 19), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0,
                                      L"Bahnschrift SemiBold Condensed");
        HGDIOBJ oldFont = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        auto text = [&](const wchar_t* s, POINT q, int hw, COLORREF col) {
            wchar_t u[48];
            wcsncpy_s(u, s, _TRUNCATE);
            CharUpperW(u);
            RECT m = { q.x - hw, 0, q.x + hw, 0 };
            DrawTextW(dc, u, -1, &m, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
            int th = m.bottom - m.top;
            RECT rc = { q.x - hw, q.y - th / 2, q.x + hw, q.y - th / 2 + th };
            SetTextColor(dc, col);
            DrawTextW(dc, u, -1, &rc, DT_CENTER | DT_WORDBREAK);
        };
        for (int i = 0; i < w.count; i++) {
            float mid = (rIn + rOut) / 2;
            int hw = (int)std::min(R * 0.30f, mid * 2.0f * sinf(std::min(step / 2 - gap, 1.4f)) * 0.45f + R * 0.05f);
            text(w.label[i], pt(i * step, mid), hw, i == w.hot ? kHotText : kText);
        }
        int centerItem = w.hot >= 0 ? w.hot : w.current;
        if (centerItem >= 0 && centerItem < w.count) {
            SelectObject(dc, smallFont);
            text(w.label[centerItem], POINT{ (LONG)c, (LONG)c }, (int)(R * 0.24f), w.hot >= 0 ? kHot : kText);
        }
        GdiFlush();
        // halve: covered sub-pixels give the alpha (panels slightly see-through), their colours the colour
        const uint32_t* src = (const uint32_t*)bits;
        bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        const uint32_t key = 0xFF00FF;
        px.assign(S * S, 0);
        for (UINT y = 0; y < S; y++)
            for (UINT x = 0; x < S; x++) {
                uint32_t r = 0, g = 0, b = 0, cov = 0;
                for (UINT sy = 0; sy < K; sy++)
                    for (UINT sx = 0; sx < K; sx++) {
                        uint32_t v = src[(y * K + sy) * B + x * K + sx] & 0xFFFFFF;
                        if (v == key) continue;
                        b += v & 0xFF; g += (v >> 8) & 0xFF; r += (v >> 16) & 0xFF; cov++;
                    }
                if (!cov) continue;
                float a = 0.9f * cov / (K * K);
                r = (uint32_t)(r / cov * a); g = (uint32_t)(g / cov * a); b = (uint32_t)(b / cov * a);   // premultiplied
                px[y * S + x] = (rgba ? (r | (g << 8) | (b << 16)) : (b | (g << 8) | (r << 16))) | ((uint32_t)(255 * a) << 24);
            }
        SelectObject(dc, oldFont); DeleteObject(font); DeleteObject(smallFont);
        SelectObject(dc, oldPen); SelectObject(dc, oldBrush);
        DeleteObject(edge); DeleteObject(hotEdge); DeleteObject(panel); DeleteObject(current); DeleteObject(hot);
        SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
        w.dirty = false;
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_wheelChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_wheelChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(g_wheelChain.images[idx].texture, 0, nullptr, px.data(), S * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_wheelChain.sc, &ri);
    return true;
}

static bool BuildWheel(XrCompositionLayerQuad& q)
{
    if (!g_wheel.open || !DrawWheel()) return false;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_wheelChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kWheelPx, (int32_t)kWheelPx } };
    q.pose.orientation = g_wheel.orient;
    q.pose.position = g_wheel.center;
    q.size = { g_cfg.wheelSize, g_cfg.wheelSize };
    return true;
}

// ---------------------------------------------------------------------------------------------
// Aim reticle (TWFC-VR's): a small ring drawn by the compositor along the right controller's aim ray, which is
// where the game shoots in first person. With ReticleStyle=1 the game's own crosshair is shown on it instead (gfx.cpp
// draws it into a layer of its own and hides it from the HUD panel).
static Chain g_reticle;

// The game's own crosshair: the middle of the HUD's crosshair layer - drawn there for the view centre - cut out
// (kReticleCut of the HUD's width, square) and shown on the VR reticle instead of the ring.
// [VR] The cut was 0.2 of the width (user, 2026-11-16: "when jumping the top of the reticle sometimes leaves the
// frame"): the crosshair is a tripod - its top prong at the full spread radius, the side ones at 0.87 of it and half
// of it below - and the spread opens in a jump (MockXR L03b, the assault rifle: the top prong from 0.056 to 0.069 of
// the width out, the cut's edge at 0.1); a wider spread cut the top prong off first. Now 0.4 (the prongs whole out to
// 0.2 of the width); the quad grows with it, so the crosshair keeps its angular size.
static Chain g_reticleGame;
static DWORD g_reticleGameAt;
static ID3D11Texture2D* g_reticleCut;
static ID3D11ShaderResourceView* g_reticleCutSrv;
static UINT g_reticleCutS;
static const float kReticleCut = 0.4f;

static volatile bool g_scopeAnyWeapon;   // debug "scopeany 1": any gun counts as the sniper (test saves own none)
void VRDebugScopeAnyWeapon(bool on) { g_scopeAnyWeapon = on; Log("vr: the lens for %s", on ? "any gun (debug)" : "the sniper rifle only"); }
bool VRSniperScopeActive()
{
    if (!CameraInGameplay() || CameraSceneOn() || UIMenuCapturesInput() || StoreInUse() ||
        SettingsIsOpen() || WheelIsOpen() || VRRightEmpty() || !WeaponsRobotForm()) return false;
    char weapon[96] = {};
    WeaponsInHandName(weapon, sizeof weapon);
    XINPUT_GAMEPAD pad = {};
    return (!strcmp(weapon, "TnWeaponSniperRifle") || (g_scopeAnyWeapon && weapon[0])) && VRGetPad(pad) && pad.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
}
bool VRNativeScope() { return !g_cfg.scope && VRSniperScopeActive(); }   // (Scope=1: the lens instead, UpdateScope)
static bool g_reticleGameScope;

static void UpdateGameReticle(ID3D11ShaderResourceView* hud)
{
    bool scope = VRNativeScope();
    if (!hud || (!scope && g_cfg.reticleStyle != 1)) return;
    ID3D11Resource* r = nullptr;
    hud->GetResource(&r);
    ID3D11Texture2D* tex = nullptr;
    if (r) { r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex); r->Release(); }
    if (!tex) return;
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    UINT S = (UINT)(d.Width * (scope ? 1.0f : kReticleCut)) & ~1u;
    if (!g_reticleCut || g_reticleCutS != S) {
        SafeRelease(g_reticleCutSrv);
        SafeRelease(g_reticleCut);
        D3D11_TEXTURE2D_DESC c = d;
        c.Width = c.Height = S;
        c.MipLevels = c.ArraySize = 1;
        c.SampleDesc = { 1, 0 };
        c.Usage = D3D11_USAGE_DEFAULT;
        c.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        c.CPUAccessFlags = c.MiscFlags = 0;
        std::vector<uint32_t> zero((size_t)S * S);   // (the rows above and below the HUD's stay transparent)
        D3D11_SUBRESOURCE_DATA init = { zero.data(), S * 4, 0 };
        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        hud->GetDesc(&sd);
        if (FAILED(xr.device->CreateTexture2D(&c, &init, &g_reticleCut)) ||
            FAILED(xr.device->CreateShaderResourceView(g_reticleCut, &sd, &g_reticleCutSrv))) {
            SafeRelease(g_reticleCut);
            tex->Release();
            return;
        }
        g_reticleCutS = S;
    }
    const UINT C = 1024;   // (the cut's pixels about 1:1 at a 2560 HUD: its thin lines stay)
    if (!g_reticleGame.sc && !CreateChain(g_reticleGame, C, C)) { tex->Release(); return; }
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    UINT rows = std::min(S, d.Height);
    D3D11_BOX box = { (d.Width - S) / 2, (d.Height - rows) / 2, 0, (d.Width - S) / 2 + S, (d.Height - rows) / 2 + rows, 1 };
    imm->CopySubresourceRegion(g_reticleCut, 0, 0, (S - rows) / 2, 0, tex, 0, &box);
    tex->Release();
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(xrAcquireSwapchainImage(g_reticleGame.sc, &ai, &idx))) {
        xrWaitSwapchainImage(g_reticleGame.sc, &wi);
        float clear[4] = {};
        imm->ClearRenderTargetView(g_reticleGame.rtvs[idx], clear);
        xr.blit.Draw(xr.device, imm, g_reticleCutSrv, g_reticleGame.rtvs[idx], C, C, xr.linearize, true, nullptr, false, false, nullptr, scope);
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(g_reticleGame.sc, &ri);
        g_reticleGameScope = scope;
        g_reticleGameAt = GetTickCount();
    }
    imm->Release();
}

static bool CreateReticle()
{
    const UINT S = 64;
    if (!CreateChain(g_reticle, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float dx = x + 0.5f - S / 2.0f, dy = y + 0.5f - S / 2.0f, r = sqrtf(dx * dx + dy * dy);
            // white ring (r 18..24) with a dark outline, plus a centre dot; premultiplied alpha
            float white = (r > 18.5f && r < 23.5f) || r < 3.0f ? 1.0f : 0.0f;
            float dark = !white && ((r > 16.5f && r < 25.5f) || r < 4.5f) ? 0.8f : 0.0f;
            uint32_t a = (uint32_t)(255 * (white ? 1.0f : dark));
            uint32_t c = (uint32_t)(255 * white);
            px[y * S + x] = c | (c << 8) | (c << 16) | (a << 24);
        }
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    for (auto& img : g_reticle.images) imm->UpdateSubresource(img.texture, 0, nullptr, px.data(), S * 4, 0);
    imm->Release();
    // cycle every image once so the runtime has released content to show
    for (size_t i = 0; i < g_reticle.images.size(); i++) {
        uint32_t idx;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(g_reticle.sc, &ai, &idx))) {
            xrWaitSwapchainImage(g_reticle.sc, &wi);
            xrReleaseSwapchainImage(g_reticle.sc, &ri);
        }
    }
    Log("vr: aim reticle ready");
    return true;
}

// The pickup a squeeze of the pointing hand's grip would pull (pull.cpp, placed by camera.cpp): a small pulsing blue
// dot at its middle, over the scene (TWFC-VR's, as Boneworks marks it).
static std::mutex g_pullMarkMutex;
static struct { bool on; XrVector3f at; float radius; DWORD tick; } g_pullMark;
static Chain g_pullDot;

void VRSetPullMark(bool on, const float local[3], float radiusM)
{
    std::lock_guard<std::mutex> lock(g_pullMarkMutex);
    g_pullMark.on = on;
    if (on) { g_pullMark.at = { local[0], local[1], local[2] }; g_pullMark.radius = radiusM; g_pullMark.tick = GetTickCount(); }
}

static bool UploadChain(Chain& c, UINT S, const std::vector<uint32_t>& px);
static bool MakeDotChain(Chain& c, float r, float g, float b)
{
    const UINT S = 64;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float dx = x + 0.5f - S / 2.0f, dy = y + 0.5f - S / 2.0f, d = sqrtf(dx * dx + dy * dy);
            // a coloured disc (radius 20 of 32), lighter in the middle, in a thin dark outline (to 25), soft edges;
            // premultiplied alpha
            float core = clamp01(20.5f - d), edge = clamp01(25.5f - d);
            float hi = 0.45f * clamp01((9.0f - d) / 6.0f);
            float a = core * 0.95f + (edge - core) * 0.55f;
            float cr = (r + (1.0f - r) * hi) * core, cg = (g + (1.0f - g) * hi) * core, cb = (b + (1.0f - b) * hi) * core;
            uint32_t R = (uint32_t)(255 * cr * 0.95f), G = (uint32_t)(255 * cg * 0.95f), B = (uint32_t)(255 * cb * 0.95f);
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    return UploadChain(c, S, px);
}

// [VR] PlantByHand (plant.cpp finds the det-pack spot - the game's white ghost on the wall - and gives its place here):
// near the spot the det-pack floats by the player in the lower view (PlantBombAt from the eyes, by the head's heading,
// which it follows lazily), bobbing and turning a little in a pulsing ring (green with a hand at it); both hands buzz
// once as it comes. plant.cpp draws the game's own det-pack there (VRPlantBomb). A grip within PlantReach takes it;
// carried within PlantSnap of the ghost it is put there - the game's use (X) then plants it. Let go elsewhere, it floats
// back by the player.
static std::mutex g_plantMutex;
static struct { bool on; XrVector3f site; DWORD tick; } g_plantSite;
static struct {
    int hand;
    XrVector3f at;
    XrQuaternionf rot;
    bool placed, atSite, announced, gameMesh;
    unsigned nearMask;     // the hands at the floating det-pack
    float yaw;             // the floating place's heading (lags the head's)
    float radius;          // metres (plant.cpp: the det-pack's bounds)
    DWORD tick;
} g_bomb = { -1 };
static volatile LONG g_plantPlaced;

void VRSetPlantSite(bool on, const float local[3])
{
    std::lock_guard<std::mutex> lock(g_plantMutex);
    if (on && !g_plantSite.on) { g_bomb.hand = -1; g_bomb.placed = false; g_bomb.announced = false; g_bomb.nearMask = 0; g_bomb.tick = 0; }
    g_plantSite.on = on;
    if (on) { g_plantSite.site = { local[0], local[1], local[2] }; g_plantSite.tick = GetTickCount(); }
}
bool VRPlantPlaced() { return InterlockedExchange(&g_plantPlaced, 0) != 0; }

void VRSetPlantBomb(float radius, bool gameMesh)
{
    std::lock_guard<std::mutex> lock(g_plantMutex);
    g_bomb.radius = std::max(0.03f, std::min(radius, 0.4f));
    g_bomb.gameMesh = gameMesh;
}

bool VRPlantBomb(float at[3], float fwd[3], float up[3], int* hand)
{
    std::lock_guard<std::mutex> lock(g_plantMutex);
    if (!g_plantSite.on || g_bomb.placed || !g_bomb.tick || GetTickCount() - g_bomb.tick > 300) return false;
    XrVector3f f = QRot(g_bomb.rot, { 0, 0, -1 }), u = QRot(g_bomb.rot, { 0, 1, 0 });
    at[0] = g_bomb.at.x; at[1] = g_bomb.at.y; at[2] = g_bomb.at.z;
    fwd[0] = f.x; fwd[1] = f.y; fwd[2] = f.z;
    up[0] = u.x; up[1] = u.y; up[2] = u.z;
    *hand = g_bomb.hand;
    return true;
}

// the floating det-pack's place and turn (g_plantMutex held)
static void BombFloat(const XrPosef& head, DWORD now)
{
    XrVector3f f = QRot(head.orientation, { 0, 0, -1 }), u = QRot(head.orientation, { 0, 1, 0 });
    float down = std::max(-f.y, 0.0f);
    float yaw = atan2f(-(f.x + u.x * down), -(f.z + u.z * down));
    if (!g_bomb.tick) g_bomb.yaw = yaw;
    float d = yaw - g_bomb.yaw;
    while (d > 3.14159265f) d -= 6.2831853f;
    while (d < -3.14159265f) d += 6.2831853f;
    const float kLag = 0.45f;   // (radians the head turns before the det-pack is pulled along)
    if (d > kLag) g_bomb.yaw += d - kLag;
    else if (d < -kLag) g_bomb.yaw += d + kLag;
    float t = (now % 600000) * 0.001f;
    XrQuaternionf h = { 0, sinf(g_bomb.yaw * 0.5f), 0, cosf(g_bomb.yaw * 0.5f) };
    XrVector3f o = QRot(h, { g_cfg.plantBombAt[0], g_cfg.plantBombAt[1] + 0.012f * sinf(t * 2.4f), -g_cfg.plantBombAt[2] });
    g_bomb.at = { head.position.x + o.x, head.position.y + o.y, head.position.z + o.z };
    float turn = g_bomb.yaw + 0.3f * sinf(t * 1.1f);
    g_bomb.rot = { 0, sinf(turn * 0.5f), 0, cosf(turn * 0.5f) };
    g_bomb.tick = now;
}

static float Dist3(const XrVector3f& a, const XrVector3f& b)
{
    float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return sqrtf(x * x + y * y + z * z);
}

// Visual stretch is separate from the raw grip used to request native pull input.
static std::mutex g_grappleFeedbackMutex;
static XrVector3f g_grappleOffset{};
static DWORD g_grappleFeedbackAt;

bool VRGrappleHandOffset(int hand, float offset[3])
{
    std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
    if (hand != 1 || !g_grappleFeedbackAt || GetTickCount() - g_grappleFeedbackAt > 150) return false;
    offset[0] = g_grappleOffset.x; offset[1] = g_grappleOffset.y; offset[2] = g_grappleOffset.z;
    return true;
}

static int GrapplePull(float& stickY)
{
    static uintptr_t heldMove;
    static XrVector3f start, axis;
    static bool pulling;
    static float stretch;
    static DWORD lastTick, hapticTick, feedbackLogTick, lastValid;
    uintptr_t move;
    float target[3];
    const DWORD now = GetTickCount();
    XrPosef grip;
    XrTime t = g_lastDisplayTime.load();
    // Pose slots already follow the equipped hand, including SwapHands.
    const int hand = 1;
    const bool gameplay = CameraInGameplay(), menu = UIMenuCapturesInput(), store = StoreInUse(), movie = MoviePlaying();
    bool active = gameplay && !menu && !store && !movie;
    bool targetValid = active && CameraGrappleTarget(target, move);
    if (!active && CameraGrappleTarget(target, move)) {
        static DWORD told;
        if (now - told > 2000) {
            told = now;
            Log("vr: a grapple held off the hand: gameplay %d, a menu has the pad %d, store %d, movie %d", gameplay, menu, store, movie);
        }
    }
    bool tracked = targetValid && t && xr.gripSpace[hand] && LocateSpace(xr.gripSpace[hand], t, grip);
    if (!tracked) {
        if (!active || !lastValid || now - lastValid > 500) {
            heldMove = 0; stretch = 0; pulling = false; lastTick = 0; lastValid = 0;
        }
        std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
        g_grappleFeedbackAt = 0;
        return -1;
    }
    lastValid = now;
    if (!heldMove) {
        start = grip.position;
        axis = { start.x - target[0], start.y - target[1], start.z - target[2] };
        float len = sqrtf(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
        if (len < 0.05f) {
            heldMove = 0; stretch = 0;
            std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
            g_grappleFeedbackAt = 0;
            return -1;
        }
        axis = { axis.x / len, axis.y / len, axis.z / len };
        pulling = false; stretch = 0; lastTick = now; hapticTick = now;
        heldMove = move;
        VRHaptic(hand, 0.45f, 0.07f);
        Log("vr: grapple attached; resistant pull with the equipped hand");
    }
    float distance = (grip.position.x - start.x) * axis.x + (grip.position.y - start.y) * axis.y +
                     (grip.position.z - start.z) * axis.z;
    bool pull = distance > (pulling ? 0.10f : 0.18f);
    if (pull != pulling) Log("vr: grapple pull %s (%.2f m)", pull ? "started" : "released", distance);
    pulling = pull;
    if (pulling) stickY = -1.0f;
    // A bounded spring keeps the virtual hand towards the hook under load.
    // Native gameplay still decides when the object yields and the move ends.
    float desired = fminf(fmaxf(distance - 0.025f, 0.0f) * 0.65f, 0.22f);
    float dt = fminf((now - lastTick) * 0.001f, 0.05f);
    stretch += (desired - stretch) * (1.0f - expf(-dt / 0.06f));
    lastTick = now;
    {
        std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
        g_grappleOffset = { -axis.x * stretch, -axis.y * stretch, -axis.z * stretch };
        g_grappleFeedbackAt = now;
    }
    if (now - hapticTick >= 40 && stretch > 0.003f) {
        float load = stretch / 0.22f;
        float native = std::max(g_rumble[0].load(), g_rumble[1].load());
        float pulse = 0.85f + 0.15f * sinf(now * 0.075f);
        VRHaptic(hand, fminf(1.0f, std::max(native, (0.12f + load * 0.65f) * pulse)), 0.055f);
        hapticTick = now;
        if (now - feedbackLogTick > 500) {
            Log("vr: grapple tension %.3f m, haptic %.2f", stretch, fminf(1.0f, std::max(native, (0.12f + load * 0.65f) * pulse)));
            feedbackLogTick = now;
        }
    }
    return hand;
}

// VR input thread, each hand each frame: true while the det-pack is in this hand or was just taken or let go by it
// (the grip then is no use, equipment, pull or two-handed hold)
static bool BombGrip(int h, bool pressed, bool down)
{
    XrTime t = g_lastDisplayTime.load();
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lock(g_plantMutex);
    if (!g_cfg.plantByHand || !g_plantSite.on || now - g_plantSite.tick > 400 || g_bomb.placed || !t) {
        g_bomb.hand = -1;
        g_bomb.nearMask = 0;
        return false;
    }
    XrPosef grip, head;
    bool gripOk = xr.gripSpace[h] && LocateSpace(xr.gripSpace[h], t, grip);
    if (g_bomb.hand < 0) {
        if (LocateSpace(xr.viewSpace, t, head)) BombFloat(head, now);
        if (!g_bomb.announced && g_bomb.tick) {
            g_bomb.announced = true;
            VRHaptic(0, 0.3f, 0.12f);
            VRHaptic(1, 0.3f, 0.12f);
            Log("vr: the det-pack floats by the player (%.2f %.2f %.2f local; its spot at %.2f %.2f %.2f, %.2f m away)", g_bomb.at.x,
                g_bomb.at.y, g_bomb.at.z, g_plantSite.site.x, g_plantSite.site.y, g_plantSite.site.z, Dist3(g_bomb.at, g_plantSite.site));
        }
        float d = gripOk ? Dist3(grip.position, g_bomb.at) : 9.0f;
        bool atBomb = d < g_cfg.plantReach + g_bomb.radius * 0.5f;
        if (atBomb && !(g_bomb.nearMask & (1u << h))) VRHaptic(h, 0.15f, 0.02f);
        g_bomb.nearMask = atBomb ? g_bomb.nearMask | (1u << h) : g_bomb.nearMask & ~(1u << h);
        if (!pressed || !atBomb) return false;
        g_bomb.hand = h;
        g_bomb.atSite = false;
        g_bomb.nearMask = 0;
        VRHaptic(h, 0.45f, 0.05f);
        Log("vr: the det-pack taken in the %s hand (%.2f m from it)", h ? "right" : "left", d);
    }
    if (g_bomb.hand != h) return false;
    if (gripOk) {
        XrVector3f f = QRot(grip.orientation, { 0.0f, -0.01f, -(0.04f + g_bomb.radius * 0.5f) });
        g_bomb.at = { grip.position.x + f.x, grip.position.y + f.y, grip.position.z + f.z };
        g_bomb.rot = grip.orientation;
        g_bomb.tick = now;
    }
    float d = Dist3(g_bomb.at, g_plantSite.site);
    bool atSite = gripOk && d < g_cfg.plantSnap;
    if (atSite && !g_bomb.atSite) VRHaptic(h, 0.3f, 0.04f);
    g_bomb.atSite = atSite;
    if (atSite) {
        g_bomb.placed = true;
        InterlockedExchange(&g_plantPlaced, 1);
        VRHaptic(h, 0.7f, 0.1f);
        Log("vr: the det-pack put on its spot (%.2f m off) - planting", d);
    } else if (down) {
        return true;
    } else {
        VRHaptic(h, 0.2f, 0.03f);
        Log("vr: the det-pack let go %.2f m from its spot - it floats back by the player", d);
    }
    g_bomb.hand = -1;
    return true;
}

// [VR] LeverByHand (lever.cpp: a lever the game holds - the player put in front of it, the gun away - its place here).
// The game pulls it with the left stick held back; here a grip squeezed with the hand reached out towards its crossbar
// is the hand on the lever and lever.cpp tilts it with the hand (the stick back only to keep it or to finish). A tick
// in the hand at each quarter of the way.
static std::mutex g_leverMutex;
// (socket: the crossbar known; started: the game's pull is on - else a lever the hand may take, LeverStart; taking:
// the game taking it - its pull action the player's, the pull not on yet)
static struct { uintptr_t lever; XrVector3f a, b; DWORD tick; bool socket, started, taking; } g_leverSite;
static struct {
    int hand; uintptr_t lever; float progress; DWORD tick; int quarter;
    int startHand; uintptr_t startLever; DWORD startAt;   // (LeverStart: the hand that reached for a lever, X held)
    bool finishing;     // the lever at its end: the game finishes the pull, held or not
    int cancelPulse;    // polls left of the game's B that cancels the pull (LeverCancelB)
    DWORD cancelAt;     // when the hand let go of it (0: not)
    DWORD onSince;      // the pull on since
    DWORD strainAt;     // the last strain buzz
} g_lever = { -1, 0, 0.0f, 0, 0, -1 };
static const float kLeverTakeAhead = 0.2f;   // metres: a squeezed hand this far ahead of the head (flat, to the crossbar) takes it

void VRSetLever(uintptr_t lever, const float a[3], const float b[3], bool bar, int state)
{
    std::lock_guard<std::mutex> lock(g_leverMutex);
    g_leverSite = { lever, { a[0], a[1], a[2] }, { b[0], b[1], b[2] }, GetTickCount(), bar, state == 2, state == 1 };
}

// [VR] LeverGrabStart (user, 2026-11-16: "no button to start the lever - walk up in the game and pull it with the
// hand"): a lever the player could take (lever.cpp's offer: near, not pulled to its end; its crossbar here) is taken by
// a new squeeze with the hand at its crossbar (kLeverTouch) or reached out towards it (kLeverReachOut ahead of the
// head, flat, within kLeverReachSide of the head -> crossbar line) while the crossbar is within kLeverStartFar: the mod
// holds the game's X (LeverWantInteract) until the game's pull starts (through the game's take: the robot stood at the
// lever, the gun away - as a grip held on the use button did), and that hand holds the crossbar from there (LeverPull).
// A grip elsewhere with the crossbar that near uses nothing (true: no grip-use) - no button starts it.
static const float kLeverTouch = 0.30f;
static const float kLeverReachOut = 0.25f;
static const float kLeverReachSide = 0.5f;
static const float kLeverStartFar = 1.9f;   // (item 14: the player is not walked to the lever's spot any more - 1.45 m from the crossbar at the closest the robot gets)
static const DWORD kLeverStartWait = 4000;   // ms: the game not taking it by then - let go of X (log why; its pull came 1.7 s after X at OBJ06 - 2 s once missed it)
static const DWORD kLeverTakeWait = 8000;    // ms: the game taking it but its pull not on by then - let go of X

static float SegmentDist(const XrVector3f& q, const XrVector3f& a, const XrVector3f& b)
{
    XrVector3f ab = { b.x - a.x, b.y - a.y, b.z - a.z }, aq = { q.x - a.x, q.y - a.y, q.z - a.z };
    float l2 = ab.x * ab.x + ab.y * ab.y + ab.z * ab.z;
    float s = l2 > 1e-6f ? std::min(std::max((aq.x * ab.x + aq.y * ab.y + aq.z * ab.z) / l2, 0.0f), 1.0f) : 0.0f;
    XrVector3f d = { aq.x - s * ab.x, aq.y - s * ab.y, aq.z - s * ab.z };
    return sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
}

static bool LeverStart(bool fresh0, bool fresh1, bool down0, bool down1)
{
    XrTime t = g_lastDisplayTime.load();
    std::lock_guard<std::mutex> lock(g_leverMutex);
    DWORD now = GetTickCount();
    bool live = g_leverSite.lever && now - g_leverSite.tick < 600;
    if (g_lever.startHand >= 0) {
        if (!(g_lever.startHand ? down1 : down0)) {
            Log("vr: the lever let go before the game took it");
            g_lever.startHand = -1;
        } else if (!live || g_leverSite.lever != g_lever.startLever) {
            Log("vr: the lever reached for is gone");
            g_lever.startHand = -1;
        } else if (!g_leverSite.started && !g_leverSite.taking && now - g_lever.startAt > kLeverStartWait) {
            Log("vr: the game did not take the lever in %.1f s (out of its reach, or not facing it?) - squeeze again",
                kLeverStartWait / 1000.0f);
            g_lever.startHand = -1;
        } else if (!g_leverSite.started && now - g_lever.startAt > kLeverTakeWait) {
            Log("vr: the game took the lever but its pull did not start in %.1f s - squeeze again", kLeverTakeWait / 1000.0f);
            g_lever.startHand = -1;
        }
    }
    if (!g_cfg.leverByHand || !g_cfg.leverGrabStart || !live || g_leverSite.started || !g_leverSite.socket || !t) return false;
    XrPosef head, hand;
    if (!LocateSpace(xr.viewSpace, t, head)) return false;
    XrVector3f a = g_leverSite.a, b = g_leverSite.b;
    XrVector3f mid = { 0.5f * (a.x + b.x), 0.5f * (a.y + b.y), 0.5f * (a.z + b.z) };
    float fx = mid.x - head.position.x, fz = mid.z - head.position.z, l = sqrtf(fx * fx + fz * fz);
    if (l > kLeverStartFar || l < 0.05f) return false;   // (farther: the grip is the use button as ever)
    fx /= l;
    fz /= l;
    if (g_lever.startHand >= 0) return true;
    int h = -1;
    float best = 0.0f;
    for (int i = 0; i < 2; ++i) {
        if (!(i ? fresh1 : fresh0) || !xr.gripSpace[i] || !LocateSpace(xr.gripSpace[i], t, hand)) continue;
        float d = SegmentDist(hand.position, a, b);
        float ox = hand.position.x - head.position.x, oz = hand.position.z - head.position.z;
        float ahead = ox * fx + oz * fz, side = fabsf(ox * fz - oz * fx);
        bool ok = d < kLeverTouch || (ahead >= kLeverReachOut && side <= kLeverReachSide && hand.position.y > head.position.y - 0.8f);
        Log("vr: a squeeze by the lever: the %s hand %.2f m from its crossbar (%.1f m ahead of the eyes), %.2f m out, "
            "%.2f m to the side - %s", i ? "right" : "left", d, l, ahead, side, ok ? "reached for it" : "not at it");
        if (ok && (h < 0 || d < best)) { h = i; best = d; }
    }
    if (h >= 0) {
        g_lever.startHand = h;
        g_lever.startLever = g_leverSite.lever;
        g_lever.startAt = now;
        VRHaptic(h, 0.4f, 0.05f);
        Log("vr: the lever reached for by the %s hand - the game's X held until it takes it", h ? "right" : "left");
    }
    return true;
}

bool LeverWantInteract()
{
    std::lock_guard<std::mutex> lock(g_leverMutex);
    return g_lever.startHand >= 0 && !g_leverSite.started && GetTickCount() - g_lever.startAt <= kLeverTakeWait;
}

bool VRLeverHand(uintptr_t lever, int& hand)
{
    std::lock_guard<std::mutex> lock(g_leverMutex);
    // (600 ms: a stall of either thread - a hitch - does not let go of it)
    if (g_lever.hand < 0 || g_lever.lever != lever || g_leverSite.lever != lever || GetTickCount() - g_lever.tick > 600)
        return false;
    hand = g_lever.hand;
    return true;
}

// VR input thread: true while a held lever is pulled by a hand (stickY: the left stick, -1 all the way back .. 0).
// [VR] item 14 (user, 2026-11-17: "let go any time and walk off; no lock while it runs"): the hand let go of it, or
// the stick pushed (walk: the player walking off), is the game's B - the pull cancelled where it is, as the game's own
// cancel (MockXR, OBJ06: the gun back in the right hand, no hand swap - B outside a pull is the swap, so the B only
// while the pull is on: LeverCancelB); the stick held off till the pull is over (backwards would pull it). Let go at
// its end (the travel past 0.9: lever.cpp), the game finishes it. A pull on with no hand on it (the hand let go as the
// game took it) is cancelled the same way.
static bool LeverPull(bool down0, bool down1, bool walk, float& stickY)
{
    XrTime t = g_lastDisplayTime.load();
    std::lock_guard<std::mutex> lock(g_leverMutex);
    DWORD now = GetTickCount();
    bool on = g_leverSite.lever && g_leverSite.started && now - g_leverSite.tick < 600;
    XrVector3f at = { 0.5f * (g_leverSite.a.x + g_leverSite.b.x), 0.5f * (g_leverSite.a.y + g_leverSite.b.y),
                      0.5f * (g_leverSite.a.z + g_leverSite.b.z) };
    if (!g_cfg.leverByHand || !on || !t) {
        if (g_lever.hand >= 0 || g_lever.onSince)
            Log("vr: the lever's pull over%s", g_lever.finishing ? " (pulled to its end)" : g_lever.cancelAt ? " (cancelled)" : "");
        g_lever.hand = -1;
        g_lever.finishing = false;
        g_lever.cancelPulse = 0;
        g_lever.cancelAt = 0;
        g_lever.onSince = 0;
        return false;
    }
    if (!g_lever.onSince) g_lever.onSince = now ? now : 1;
    if (g_lever.hand >= 0 && !g_lever.finishing && LeverHeldProgress() >= 0.9f) g_lever.finishing = true;
    bool lost = g_lever.hand >= 0 && (g_lever.lever != g_leverSite.lever || !(g_lever.hand ? down1 : down0));
    if (g_lever.hand >= 0 && (lost || (walk && !g_lever.finishing))) {
        if (g_lever.finishing) {
            Log("vr: the lever let go at its end - the game finishes the pull");
        } else {
            Log("vr: the lever let go %s at %.2f - the game's B cancels its pull", lost ? "by the hand" : "to walk off",
                g_lever.progress);
            g_lever.cancelPulse = 10;
            g_lever.cancelAt = now ? now : 1;
        }
        g_lever.hand = -1;
    }
    if (g_lever.hand < 0 && g_lever.finishing) { stickY = -1.0f; return true; }
    if (g_lever.cancelAt && now - g_lever.cancelAt < 1500) { stickY = 0.0f; return true; }
    if (g_lever.hand < 0 && g_lever.startHand >= 0 && g_lever.startLever == g_leverSite.lever &&
        (g_lever.startHand ? down1 : down0)) {
        // (the hand that reached for it - LeverStart - holds it now the game took it, wherever it is)
        g_lever.hand = g_lever.startHand;
        g_lever.lever = g_leverSite.lever;
        g_lever.quarter = 0;
        g_lever.startHand = -1;
        VRHaptic(g_lever.hand, 0.4f, 0.05f);
        Log("vr: the game took the lever - in the %s hand that reached for it; pull it back", g_lever.hand ? "right" : "left");
    }
    if (g_lever.hand < 0) {
        // the crossbar is over a metre away (the game stands the robot there; its long arm holds it - the player is
        // not moved to it): a squeezed hand reached out towards it (kLeverTakeAhead ahead of the head, flat) takes
        // it - the one farthest out (the crossbar not known: any squeezed grip, as before)
        XrPosef head, candidate;
        int h = -1;
        float out = 0.0f, l = 0.0f;
        if (LocateSpace(xr.viewSpace, t, head)) {
            float fx = at.x - head.position.x, fz = at.z - head.position.z;
            l = sqrtf(fx * fx + fz * fz);
            for (int i = 0; l >= 0.05f && i < 2; ++i) {
                if (!(i ? down1 : down0) || !xr.gripSpace[i] || !LocateSpace(xr.gripSpace[i], t, candidate)) continue;
                float ahead = ((candidate.position.x - head.position.x) * fx + (candidate.position.z - head.position.z) * fz) / l;
                if (h < 0 || ahead > out) { h = i; out = ahead; }
            }
        }
        if (h >= 0 && g_leverSite.socket && out < kLeverTakeAhead) {
            static DWORD told;
            if (now - told > 1000) {
                told = now;
                Log("vr: the lever's crossbar %.1f m ahead, the %s hand %.2f m out - reach out to it", l,
                    h ? "right" : "left", out);
            }
            h = -1;
        }
        if (h < 0) {
            if (!g_cfg.leverGrabStart) return false;   // (the game's X started it: the stick pulls it, as ever)
            if (now - g_lever.onSince > 400) {
                Log("vr: the lever's pull on with no hand on it - the game's B cancels it");
                g_lever.cancelPulse = 10;
                g_lever.cancelAt = now ? now : 1;
            }
            stickY = 0.0f;
            return true;
        }
        g_lever.hand = h;
        g_lever.lever = g_leverSite.lever;
        g_lever.quarter = 0;
        VRHaptic(h, 0.4f, 0.05f);
        Log("vr: the lever in the %s hand (%.1f m ahead) - pull it back", h ? "right" : "left", l);
    }
    // (lever.cpp moves the handle with the hand: the stick back only while the hand is ahead of it, or to finish)
    float k = LeverHeldProgress();
    if (k >= 0.0f) {
        int q = (int)(k * 4.0f);
        if (q > g_lever.quarter) { VRHaptic(g_lever.hand, 0.15f + 0.1f * q, 0.03f); Log("vr: the lever at %d/4", q); }
        g_lever.quarter = q;
    }
    // (item 22: the heavy lever behind the hand - lever.cpp - a strain buzzing in it)
    float strain = fabsf(LeverHeldStrain());
    if (k >= 0.0f && strain > 0.08f && now - g_lever.strainAt >= 90) {
        g_lever.strainAt = now;
        VRHaptic(g_lever.hand, std::min(0.08f + 0.3f * strain, 0.35f), 0.03f);
    }
    g_lever.progress = k;
    g_lever.tick = now;
    stickY = LeverWantsPush() ? -1.0f : 0.0f;
    return true;
}

// the game's B for a lever's pull let go of (LeverPull) - only while the pull is on: B outside one swaps the gun's hand
static bool LeverCancelB()
{
    std::lock_guard<std::mutex> lock(g_leverMutex);
    bool on = g_leverSite.lever && g_leverSite.started && GetTickCount() - g_leverSite.tick < 600;
    if (!on || g_lever.cancelPulse <= 0) {
        g_lever.cancelPulse = 0;
        return false;
    }
    g_lever.cancelPulse--;
    return true;
}

// [VR] TurretGrips (VR_DESIGN: turrets - both handles taken with the grips, turned with the hands, the trigger fires,
// both let go = off). camera.cpp tells where the turret points (VRSetTurret, while on one); two handles float in front
// of where the head was when the player got on - 0.18 m to each side, 0.30 m down, 0.40 m ahead (TWFC-VR's), turned
// with the turret about that point (it turns under the hands, the view does not turn with it). A squeeze at a handle
// takes it; the held ones turn the turret by how far the hands went round that point since they took hold (both: the
// mean), from where the turret pointed then - so taking hold never moves it. At the turret's stops (it lags the aim by
// more than 15 degrees for 0.5 s) the hands' start slips along: turning back moves it at once. Both handles let go
// (after one was held) for 0.5 s = the game's X: off the turret.
static const XrVector3f kTurretGrip[2] = { { -0.18f, -0.30f, -0.40f }, { 0.18f, -0.30f, -0.40f } };
static const float kTurretGripHalf = 0.07f;
static const float kRadToUU = 65536.0f / 6.2831853f;
static std::mutex g_turretMutex;
static struct { bool on; float seatYaw, seatPitch; int tp, ty; DWORD tick; } g_turretSite;
static struct {
    bool on, everHeld, aimOn;
    XrVector3f anchor;
    XrQuaternionf seat;
    int held[2], hover;
    int baseP, baseY, aimP, aimY;
    float handYaw[2], handPitch[2];
    DWORD freeSince, stopSince;
    int exitPulse;
} g_tg = { false, false, false, {}, { 0, 0, 0, 1 }, { -1, -1 }, -1 };

void VRSetTurret(bool on, float seatYaw, float seatPitch, int tp, int ty)
{
    std::lock_guard<std::mutex> lock(g_turretMutex);
    g_turretSite.on = on;
    if (on) { g_turretSite.seatYaw = seatYaw; g_turretSite.seatPitch = seatPitch; g_turretSite.tp = tp; g_turretSite.ty = ty; g_turretSite.tick = GetTickCount(); }
}

bool VRTurretGripAim(int& pitch, int& yaw)
{
    std::lock_guard<std::mutex> lock(g_turretMutex);
    if (!g_tg.on || !g_tg.aimOn) return false;
    pitch = g_tg.aimP;
    yaw = g_tg.aimY;
    return true;
}

static XrVector3f TurretGripMid(int g)
{
    XrVector3f r = QRot(g_tg.seat, kTurretGrip[g]);
    return { g_tg.anchor.x + r.x, g_tg.anchor.y + r.y, g_tg.anchor.z + r.z };
}

// VR input thread: true while on a turret (with the handles); held: one is in a hand; exitX: press X now (get off)
static bool UpdateTurretGrips(float sq0, float sq1, bool& held, bool& exitX)
{
    held = exitX = false;
    XrTime t = g_lastDisplayTime.load();
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lock(g_turretMutex);
    bool on = g_cfg.turretGrips && g_turretSite.on && now - g_turretSite.tick < 400 && t;
    if (!on) {
        if (g_tg.on) Log("vr: turret: off - the handles gone");
        g_tg.on = g_tg.everHeld = g_tg.aimOn = false;
        g_tg.held[0] = g_tg.held[1] = g_tg.hover = -1;
        g_tg.exitPulse = 0;
        return false;
    }
    if (!g_tg.on) {
        XrPosef head;
        if (!LocateSpace(xr.viewSpace, t, head)) return false;
        g_tg.on = true;
        g_tg.everHeld = g_tg.aimOn = false;
        g_tg.held[0] = g_tg.held[1] = g_tg.hover = -1;
        g_tg.freeSince = g_tg.stopSince = 0;
        g_tg.exitPulse = 0;
        g_tg.anchor = head.position;
        Log("vr: turret: on - the handles in front (anchor %.2f %.2f %.2f) - take them with the grips", head.position.x, head.position.y, head.position.z);
    }
    float sy = g_turretSite.seatYaw, sp = g_turretSite.seatPitch;
    g_tg.seat = QMul({ 0, sinf(sy * 0.5f), 0, cosf(sy * 0.5f) }, { sinf(sp * 0.5f), 0, 0, cosf(sp * 0.5f) });
    const int tp = g_turretSite.tp, ty = g_turretSite.ty;
    float sq[2] = { sq0, sq1 };
    XrVector3f hp[2] = {};
    bool ok[2];
    for (int h = 0; h < 2; h++) {
        XrPosef pose;
        ok[h] = xr.gripSpace[h] && LocateSpace(xr.gripSpace[h], t, pose);
        if (ok[h]) hp[h] = { pose.position.x - g_tg.anchor.x, pose.position.y - g_tg.anchor.y, pose.position.z - g_tg.anchor.z };
    }
    bool changed = false;
    int hover = -1;
    for (int h = 0; h < 2; h++) {
        if (g_tg.held[h] >= 0) {
            if (sq[h] < 0.35f) { g_tg.held[h] = -1; changed = true; VRHaptic(h, 0.15f, 0.02f); }
            continue;
        }
        if (!ok[h]) continue;
        for (int g = 0; g < 2; g++) {
            XrVector3f c = QRot(g_tg.seat, kTurretGrip[g]);
            float dx = hp[h].x - c.x, dy = hp[h].y - c.y, dz = hp[h].z - c.z;
            if (g_tg.held[1 - h] == g || dx * dx + dz * dz > 0.1f * 0.1f || fabsf(dy) > kTurretGripHalf + 0.06f) continue;
            if (sq[h] > 0.6f) {
                g_tg.held[h] = g;
                changed = true;
                VRHaptic(h, 0.4f, 0.05f);
                Log("vr: turret: the %s handle taken in the %s hand", g ? "right" : "left", h ? "right" : "left");
            } else {
                if (g_tg.hover != g) VRHaptic(h, 0.1f, 0.02f);
                hover = g;
            }
            break;
        }
    }
    g_tg.hover = hover;
    float hy[2], hpi[2];
    for (int h = 0; h < 2; h++) {
        hy[h] = atan2f(-hp[h].x, -hp[h].z);
        hpi[h] = atan2f(hp[h].y, sqrtf(hp[h].x * hp[h].x + hp[h].z * hp[h].z));
    }
    if (changed) {   // (the hands now holding take the turret as it points)
        g_tg.baseP = tp;
        g_tg.baseY = ty;
        for (int h = 0; h < 2; h++) { g_tg.handYaw[h] = hy[h]; g_tg.handPitch[h] = hpi[h]; }
        g_tg.stopSince = 0;
    }
    int n = 0;
    float dyaw = 0.0f, dpitch = 0.0f;
    for (int h = 0; h < 2; h++)
        if (g_tg.held[h] >= 0 && ok[h]) {
            dyaw += remainderf(hy[h] - g_tg.handYaw[h], 6.2831853f);
            dpitch += hpi[h] - g_tg.handPitch[h];
            n++;
        }
    int nHeld = (g_tg.held[0] >= 0) + (g_tg.held[1] >= 0);
    if (nHeld) g_tg.everHeld = true;
    if (n) {
        g_tg.aimOn = true;
        g_tg.aimY = g_tg.baseY - (int)(dyaw / n * kRadToUU);   // (local yaw + = left, the game's + = right)
        g_tg.aimP = g_tg.baseP + (int)(dpitch / n * kRadToUU);
        const int lim = 2731;   // 15 degrees
        int ey = (short)(uint16_t)((g_tg.aimY - ty) & 0xFFFF), ep = (short)(uint16_t)((g_tg.aimP - tp) & 0xFFFF);
        if (abs(ey) > lim || abs(ep) > lim) {
            if (!g_tg.stopSince) g_tg.stopSince = now;
            else if (now - g_tg.stopSince > 500) {
                int cy = ey > lim ? lim : ey < -lim ? -lim : ey, cp = ep > lim ? lim : ep < -lim ? -lim : ep;
                g_tg.baseY -= ey - cy;
                g_tg.baseP -= ep - cp;
                g_tg.aimY = ty + cy;
                g_tg.aimP = tp + cp;
                static DWORD told;
                if (now - told > 2000) { told = now; Log("vr: turret: at its stop - the handles slip (%.0f %.0f deg)", ey / kRadToUU * 57.29578f, ep / kRadToUU * 57.29578f); }
            }
        } else {
            g_tg.stopSince = 0;
        }
        static DWORD told;
        if (now - told > 2000) {
            told = now;
            Log("vr: turret: %d hand(s) on the handles, hands turned %.1f / %.1f deg -> aim %d/%d (turret %d/%d)", n,
                dyaw / n * 57.29578f, dpitch / n * 57.29578f, g_tg.aimP, g_tg.aimY, tp, ty);
        }
    } else {
        g_tg.aimOn = false;   // (let go: the turret stays where it was turned - the controller aim takes over only if)
    }
    held = nHeld > 0;
    if (!nHeld && g_tg.everHeld) {
        if (!g_tg.freeSince) g_tg.freeSince = now;
        else if (now - g_tg.freeSince > 500) {
            g_tg.exitPulse = 10;
            g_tg.everHeld = false;
            Log("vr: turret: both handles let go - X (get off)");
        }
    } else {
        g_tg.freeSince = 0;
    }
    if (g_tg.exitPulse > 0) { exitX = true; g_tg.exitPulse--; }
    return true;
}

// the handles: an upright bar each (a stretched dot): dim blue, bright when a hand is at it, orange in a hand
static Chain g_turretDot[3];
static int BuildTurretGrips(const XrPosef& head, XrCompositionLayerQuad* q, int max)
{
    XrVector3f mid[2];
    int state[2];
    {
        std::lock_guard<std::mutex> lock(g_turretMutex);
        if (!g_tg.on) return 0;
        for (int g = 0; g < 2; g++) {
            mid[g] = TurretGripMid(g);
            state[g] = g_tg.held[0] == g || g_tg.held[1] == g ? 2 : g_tg.hover == g ? 1 : 0;
        }
    }
    if (!g_turretDot[0].sc && (!MakeDotChain(g_turretDot[0], 0.2f, 0.45f, 0.8f) || !MakeDotChain(g_turretDot[1], 0.4f, 0.85f, 1.0f) ||
                               !MakeDotChain(g_turretDot[2], 1.0f, 0.6f, 0.15f))) { g_cfg.turretGrips = 0; return 0; }
    int k = 0;
    for (int g = 0; g < 2 && k < max; g++) {
        XrCompositionLayerQuad& l = q[k++];
        l = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        l.space = xr.localSpace;
        l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        l.subImage.swapchain = g_turretDot[state[g]].sc;
        l.subImage.imageRect = { { 0, 0 }, { 64, 64 } };
        // (upright, turned to face the head about the vertical)
        float fx = head.position.x - mid[g].x, fz = head.position.z - mid[g].z, yaw = atan2f(fx, fz);
        l.pose.orientation = { 0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f) };
        l.pose.position = mid[g];
        l.size = { 0.05f, kTurretGripHalf * 2.0f + 0.02f };
    }
    return k;
}

// [VR] TransformGesture (user, round 3: "squeeze both grips in front of the chest and spread the hands apart"): both
// grips squeezed with the hands together in front of the chest (0.1 - 0.6 m under the eyes, within 0.6 m flat, under
// 0.35 m apart), then spread at least 0.35 m further apart within 0.4 s (to 0.6 m or more) - the game's transform
// (the left stick click). Once per 1.5 s; a grip let go starts it again.
static bool TransformGesture(bool down0, bool down1)
{
    static struct { DWORD at; float side[2]; bool chest; } ring[64];
    static int n, head_;
    static DWORD firedAt;
    static bool fired;
    if (!g_cfg.transformGesture || !down0 || !down1) { n = 0; fired = false; return false; }
    if (fired) return false;
    DWORD now = GetTickCount();
    XrTime t = g_lastDisplayTime.load();
    XrPosef head, g[2];
    if (!t || !LocateSpace(xr.viewSpace, t, head) || !xr.gripSpace[0] || !xr.gripSpace[1] ||
        !LocateSpace(xr.gripSpace[0], t, g[0]) || !LocateSpace(xr.gripSpace[1], t, g[1])) {
        n = 0;   // (a grip let go: the gesture starts again)
        return false;
    }
    auto& s = ring[head_];
    s.at = now;
    float sx = g[1].position.x - g[0].position.x, sy = g[1].position.y - g[0].position.y, sz = g[1].position.z - g[0].position.z;
    s.chest = sx * sx + sy * sy + sz * sz < 0.35f * 0.35f;
    XrVector3f lateral = QRot(head.orientation, { 1, 0, 0 });
    float flat = sqrtf(lateral.x * lateral.x + lateral.z * lateral.z);
    if (flat < 0.1f) { n = 0; return false; }
    for (int h = 0; h < 2; h++) {
        float dx = g[h].position.x - head.position.x, dz = g[h].position.z - head.position.z;
        float drop = head.position.y - g[h].position.y;
        s.side[h] = (dx * lateral.x + dz * lateral.z) / flat;
        float forward = (dx * lateral.z - dz * lateral.x) / flat;
        s.chest = s.chest && drop > 0.1f && drop < 0.6f && forward > 0.1f && dx * dx + dz * dz < 0.6f * 0.6f;
    }
    int cur = head_;
    head_ = (head_ + 1) % 64;
    if (n < 64) n++;
    if (now - firedAt < 1500) return false;
    // a sample with the hands together at the chest 0.4 s back or less, the hands at least 0.35 m further apart now
    for (int i = 1; i < n; i++) {
        const auto& o = ring[(cur - i + 64) % 64];
        if (now - o.at > 400) break;
        float left = o.side[0] - s.side[0], right = s.side[1] - o.side[1];
        if (o.chest && left > 0.10f && right > 0.10f && left + right > 0.35f && s.side[1] - s.side[0] > 0.6f) {
            firedAt = now;
            fired = true;
            n = 0;
            VRHaptic(0, 0.6f, 0.08f);
            VRHaptic(1, 0.6f, 0.08f);
            Log("vr: transform gesture (hands spread %.2f m in %u ms) -> transform", left + right, now - o.at);
            return true;
        }
    }
    return false;
}

static Chain g_bombChain;

static bool MakeBombChain(Chain& c)
{
    const UINT S = 128;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    const float hx = 48.0f, hy = 16.0f, rr = 9.0f;
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float X = x + 0.5f - S / 2.0f, Y = y + 0.5f - S / 2.0f;
            float qx = fabsf(X) - (hx - rr), qy = fabsf(Y) - (hy - rr);
            float out = sqrtf(fmaxf(qx, 0.0f) * fmaxf(qx, 0.0f) + fmaxf(qy, 0.0f) * fmaxf(qy, 0.0f)) + fminf(fmaxf(qx, qy), 0.0f) - rr;
            float inside = clamp01(0.5f - out);
            float glow = out > 0.0f ? 0.85f * expf(-out / 7.0f) : 0.0f;   // (premultiplied alpha)
            float r = 0.2f * glow, g = 0.85f * glow, b = 1.0f * glow, a = glow;
            if (inside > 0.0f) {
                float shade = 0.23f + 0.30f * sqrtf(fmaxf(0.0f, 1.0f - Y * Y / (hy * hy)));
                float cr = shade, cg = shade * 1.02f, cb = shade * 1.08f;
                if (fabsf(fabsf(X) - 26.0f) < 6.0f) { cr *= 1.18f; cg *= 0.35f; cb *= 1.55f; }
                float edge = clamp01(1.0f - fabsf(out + 1.5f) / 1.5f);   // a light cyan edge
                cr += (0.7f - cr) * edge; cg += (0.97f - cg) * edge; cb += (1.0f - cb) * edge;
                r = r * (1 - inside) + cr * inside; g = g * (1 - inside) + cg * inside; b = b * (1 - inside) + cb * inside;
                a = a * (1 - inside) + inside;
            }
            uint32_t R = (uint32_t)(255 * clamp01(r)), G = (uint32_t)(255 * clamp01(g)), B = (uint32_t)(255 * clamp01(b));
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * clamp01(a)) << 24);
        }
    return UploadChain(c, S, px);
}

// a glowing ring (radius 50 of 64), premultiplied alpha: about the floating det-pack
static bool MakeRingChain(Chain& c, float r, float g, float b)
{
    const UINT S = 128;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float dx = x + 0.5f - S / 2.0f, dy = y + 0.5f - S / 2.0f, d = fabsf(sqrtf(dx * dx + dy * dy) - 50.0f);
            float core = clamp01(3.0f - d), glow = 0.6f * expf(-d / 4.0f);
            float a = clamp01(core + glow * (1.0f - core));
            float w = 0.55f * core;   // (whiter in the middle of the line)
            float cr = (r + (1.0f - r) * w) * a, cg = (g + (1.0f - g) * w) * a, cb = (b + (1.0f - b) * w) * a;
            uint32_t R = (uint32_t)(255 * clamp01(cr)), G = (uint32_t)(255 * clamp01(cg)), B = (uint32_t)(255 * clamp01(cb));
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    return UploadChain(c, S, px);
}

static Chain g_plantDot[2];    // the ghost's spot: cyan, green once the det-pack is near enough
static Chain g_plantRing[2];   // about the floating det-pack: cyan, green with a hand at it
static int BuildPlantMarks(const XrPosef& head, XrCompositionLayerQuad* q, int max)
{
    XrVector3f at, site;
    bool atSite, held, handNear, gameMesh;
    float radius;
    DWORD now = GetTickCount();
    {
        std::lock_guard<std::mutex> lock(g_plantMutex);
        if (!g_cfg.plantByHand || !g_plantSite.on || now - g_plantSite.tick > 400 || g_bomb.placed || !g_bomb.tick ||
            now - g_bomb.tick > 300) return 0;
        at = g_bomb.at; site = g_plantSite.site;
        atSite = g_bomb.atSite;
        held = g_bomb.hand >= 0;
        handNear = g_bomb.nearMask != 0;
        gameMesh = g_bomb.gameMesh;
        radius = g_bomb.radius > 0.0f ? g_bomb.radius : 0.12f;
    }
    if (!gameMesh && !g_bombChain.sc && !MakeBombChain(g_bombChain)) { g_cfg.plantByHand = 0; return 0; }
    if (!g_plantDot[0].sc && (!MakeDotChain(g_plantDot[0], 0.3f, 0.8f, 1.0f) || !MakeDotChain(g_plantDot[1], 0.35f, 1.0f, 0.45f))) return 0;
    if (!g_plantRing[0].sc && (!MakeRingChain(g_plantRing[0], 0.25f, 0.85f, 1.0f) || !MakeRingChain(g_plantRing[1], 0.35f, 1.0f, 0.45f))) return 0;
    float pulse = 0.5f + 0.5f * sinf((now % 600000) * 0.0063f);   // (about once a second)
    int k = 0;
    auto add = [&](const Chain& c, UINT S, XrVector3f p, float size) {
        if (k >= max || Dist3(p, head.position) < 0.05f) return;
        XrCompositionLayerQuad& l = q[k++];
        l = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        l.space = xr.localSpace;
        l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        l.subImage.swapchain = c.sc;
        l.subImage.imageRect = { { 0, 0 }, { (int32_t)S, (int32_t)S } };
        l.pose.orientation = head.orientation;
        l.pose.position = p;
        l.size = { size, size };
    };
    float ds = Dist3(site, head.position);
    // the ghost's spot: bigger and pulsing while the det-pack is carried
    add(g_plantDot[atSite ? 1 : 0], 64, site, std::max(ds * 0.04f, 0.02f) * (atSite ? 1.5f : held ? 1.2f + 0.4f * pulse : 1.0f));
    if (!gameMesh) add(g_bombChain, 128, at, 0.17f);
    if (!held) add(g_plantRing[handNear ? 1 : 0], 128, at, std::max(radius * 2.0f * 1.35f, 0.12f) * (1.0f + 0.12f * pulse));
    return k;
}

static bool UploadChain(Chain& c, UINT S, const std::vector<uint32_t>& px)
{
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    for (auto& img : c.images) imm->UpdateSubresource(img.texture, 0, nullptr, px.data(), S * 4, 0);
    imm->Release();
    for (size_t i = 0; i < c.images.size(); i++) {   // (each image once, so the runtime has released content to show)
        uint32_t idx;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) {
            xrWaitSwapchainImage(c.sc, &wi);
            xrReleaseSwapchainImage(c.sc, &ri);
        }
    }
    return true;
}

// Crossed, double-sided arrow fins: the tip follows the physical left aim ray.
// Four small quads keep the direction readable from above and from either side.
static int BuildBoostArrow(XrTime time, XrCompositionLayerQuad (&marks)[4])
{
    if (!VRVehicleBoostSteering() || !WeaponsVehicleForm() || !CameraOwnsTurning() ||
        CameraSceneOn() || UIMenuCapturesInput() || StoreInUse() || SettingsIsOpen() || WheelIsOpen()) return 0;
    const int hand = VRHandsSwapped() ? 1 : 0;
    XrPosef aim;
    if (!time || !xr.aimSpace[hand] || !LocateSpace(xr.aimSpace[hand], time, aim)) return 0;
    static Chain arrow;
    static bool ready;
    const UINT S = 128;
    if (!ready) {
        if (!arrow.sc && !CreateChain(arrow, S, S)) return 0;
        std::vector<uint32_t> pixels(S * S);
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (UINT y = 0; y < S; ++y) for (UINT x = 0; x < S; ++x) {
            float across = fabsf((x + 0.5f) / S * 2.0f - 1.0f);
            float along = (y + 0.5f) / S; // texture top is the forward tip
            float halfWidth = along < 0.38f ? along / 0.38f * 0.90f : 0.19f;
            float edge = fminf(halfWidth - across, fminf(along, 0.96f - along) * 2.0f);
            float alpha = fminf(fmaxf(edge * S * 0.5f, 0.0f), 1.0f) * 0.55f;
            uint32_t r = (uint32_t)(30 * alpha), g = (uint32_t)(160 * alpha), b = (uint32_t)(255 * alpha);
            pixels[y * S + x] = (rgba ? r | g << 8 | b << 16 : b | g << 8 | r << 16) | ((uint32_t)(255 * alpha) << 24);
        }
        if (!UploadChain(arrow, S, pixels)) return 0;
        ready = true;
    }
    XrVector3f offset = QRot(aim.orientation, { 0, 0, -0.20f });
    for (int i = 0; i < 4; ++i) {
        auto& q = marks[i];
        q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        q.space = xr.localSpace;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = arrow.sc;
        q.subImage.imageRect.extent = { S, S };
        // Rotate the texture's +Y tip onto controller -Z, then cross the fins.
        XrQuaternionf roll = i < 2 ? XrQuaternionf{0, 0, 0, 1} : XrQuaternionf{0, 0, 0.70710678f, 0.70710678f};
        q.pose.orientation = QMul(aim.orientation, QMul(roll, {-0.70710678f, 0, 0, 0.70710678f}));
        if (i & 1) q.pose.orientation = QMul(q.pose.orientation, {0, 1, 0, 0});
        q.pose.position = { aim.position.x + offset.x, aim.position.y + offset.y, aim.position.z + offset.z };
        q.size = { 0.10f, 0.32f };
    }
    return 4;
}

// ---- the T.E.C.H. holograms (item 7 of the 2026-11-16 list; g_tech above UpdateInput) ----
// Signed distances (pixels, y up, the texture's middle at 0): < 0 inside.
static float SdCircle(float x, float y, float cx, float cy, float r) { return hypotf(x - cx, y - cy) - r; }
static float SdSeg(float x, float y, float ax, float ay, float bx, float by, float w)
{
    float px = x - ax, py = y - ay, dx = bx - ax, dy = by - ay;
    float h = (px * dx + py * dy) / (dx * dx + dy * dy);
    h = h < 0.0f ? 0.0f : h > 1.0f ? 1.0f : h;
    return hypotf(px - dx * h, py - dy * h) - w;
}
static float SdBox(float x, float y, float cx, float cy, float hx, float hy, float r)
{
    float qx = fabsf(x - cx) - hx + r, qy = fabsf(y - cy) - hy + r;
    return hypotf(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
}
// a regular hexagon, r its inner radius: flat top and bottom, or pointed (the cube's outline)
static float SdHex(float x, float y, float r, bool pointy)
{
    if (pointy) std::swap(x, y);
    const float kx = -0.866025404f, ky = 0.5f, kz = 0.577350269f;
    x = fabsf(x); y = fabsf(y);
    float d = 2.0f * std::min(kx * x + ky * y, 0.0f);
    x -= d * kx; y -= d * ky;
    x -= std::max(-kz * r, std::min(x, kz * r)); y -= r;
    return hypotf(x, y) * (y < 0.0f ? -1.0f : 1.0f);
}

// The item's shape by its kind: the body (filled, scan-lined, a bright rim), its lines and a bright spot.
static void TechShape(int kind, float x, float y, float& body, float& line, float& spot)
{
    const float kFar = 1e6f;
    line = spot = kFar;
    switch (kind) {
    case kTechDrone: {   // a round body, two arms with rotor rings, an antenna; one eye
        body = SdCircle(x, y, 0, 6, 22);
        for (int s = -1; s <= 1; s += 2) {
            body = std::min(body, SdSeg(x, y, 0, 6, 40.0f * s, -14, 4));
            body = std::min(body, fabsf(SdCircle(x, y, 40.0f * s, -18, 13)) - 2.5f);
        }
        body = std::min(body, std::min(SdSeg(x, y, 0, 26, 0, 40, 2), SdCircle(x, y, 0, 42, 3.5f)));
        line = SdSeg(x, y, -15, 14, 15, 14, 1.5f);
        spot = SdCircle(x, y, 0, 3, 7);
        break;
    }
    case kTechMine: {    // a disc with eight spikes; a ring and a light in it
        body = SdCircle(x, y, 0, 0, 26);
        for (int i = 0; i < 8; i++) {
            float a = i * 0.785398163f, c = cosf(a), s = sinf(a);
            body = std::min(body, SdSeg(x, y, 24 * c, 24 * s, 44 * c, 44 * s, 4));
        }
        line = fabsf(SdCircle(x, y, 0, 0, 15)) - 1.5f;
        spot = SdCircle(x, y, 0, 0, 7);
        break;
    }
    case kTechBarrier:   // a hexagonal shield, two hexagons inside
        body = SdHex(x, y, 42, false);
        line = std::min(fabsf(SdHex(x, y, 24, false)) - 1.5f, fabsf(SdHex(x, y, 10, false)) - 1.5f);
        spot = SdCircle(x, y, 0, 0, 4);
        break;
    case kTechSentry: {  // a turret: a head with a barrel on three legs; an eye
        body = std::min(SdBox(x, y, -4, 10, 24, 15, 6), SdSeg(x, y, 16, 14, 50, 14, 5));
        body = std::min(body, std::min(SdSeg(x, y, 0, -6, -30, -44, 4), SdSeg(x, y, 0, -6, 30, -44, 4)));
        body = std::min(body, std::min(SdSeg(x, y, 0, -6, 0, -48, 4), SdCircle(x, y, 0, -6, 8)));
        line = SdSeg(x, y, -22, 2, 14, 2, 1.5f);
        spot = SdCircle(x, y, -10, 14, 5);
        break;
    }
    case kTechDesignator:   // the designator: a pointer - a body with a grip, a lens at its front, a ray out of it
        body = std::min(SdBox(x, y, -5, 8, 35, 8, 4), std::min(SdSeg(x, y, -20, 0, -28, -30, 7), SdCircle(x, y, 34, 8, 9)));
        line = std::min(SdSeg(x, y, 44, 8, 62, 8, 1.5f), SdSeg(x, y, -30, 12, 10, 12, 1.5f));
        spot = SdCircle(x, y, 34, 8, 4);
        break;
    default:             // anything else: a cube (a pointed hexagon, three edges from the middle)
        body = SdHex(x, y, 40, true);
        line = std::min(SdSeg(x, y, 0, 0, 0, 46, 1.5f), std::min(SdSeg(x, y, 0, 0, -40, -23, 1.5f), SdSeg(x, y, 0, 0, 40, -23, 1.5f)));
        spot = SdCircle(x, y, 0, 0, 4);
        break;
    }
}

// A hologram of the item (128 px, premultiplied alpha) in one colour: a glow about it, its body filled see-through
// with scan lines, a bright rim, its lines and a light
static bool MakeTechIcon(Chain& c, int kind, float r, float g, float b)
{
    const UINT S = 128;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float fx = x + 0.5f - S / 2.0f, fy = S / 2.0f - (y + 0.5f);
            float body, line, spot;
            TechShape(kind, fx, fy, body, line, spot);
            float C[3] = { 0, 0, 0 }, A = 0;
            auto over = [&](float cr, float cg, float cb, float a) {
                a = clamp01(a);
                C[0] = cr * a + C[0] * (1 - a); C[1] = cg * a + C[1] * (1 - a); C[2] = cb * a + C[2] * (1 - a);
                A = a + A * (1 - a);
            };
            const float lr = r + (1 - r) * 0.45f, lg = g + (1 - g) * 0.45f, lb = b + (1 - b) * 0.45f;   // (lighter)
            if (body > 0) over(r, g, b, 0.55f * expf(-body / 5.0f));
            over(r * 0.85f, g * 0.85f, b * 0.85f, clamp01(0.5f - body) * 0.55f * ((y >> 1) & 1 ? 0.72f : 1.0f));
            over(lr, lg, lb, clamp01(1.8f - fabsf(body + 1.4f)));
            over(lr, lg, lb, clamp01(1.2f - line));
            over(r + (1 - r) * 0.75f, g + (1 - g) * 0.75f, b + (1 - b) * 0.75f,
                 clamp01(0.5f - spot) + (spot > 0 ? 0.5f * expf(-spot / 3.0f) : 0.0f));
            uint32_t R = (uint32_t)(255 * clamp01(C[0])), G = (uint32_t)(255 * clamp01(C[1])), B = (uint32_t)(255 * clamp01(C[2]));
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * clamp01(A)) << 24);
        }
    return UploadChain(c, S, px);
}

// The item going: a flash with twelve rays, white in the middle, yellow out - at three strengths (quads have no fade);
// a broad core and halo so it reads at a few metres (MockXR's dump: the first one's 0.12 core was a speck there)
static bool MakeBurstChain(Chain& c, float level)
{
    const UINT S = 128;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float fx = (x + 0.5f - S / 2.0f) / (S / 2.0f), fy = (y + 0.5f - S / 2.0f) / (S / 2.0f);
            float d = sqrtf(fx * fx + fy * fy), ang = atan2f(fy, fx);
            float core = expf(-(d / 0.22f) * (d / 0.22f)), halo = 0.85f * expf(-d / 0.30f);
            float rays = (powf(fabsf(cosf(6.0f * ang)), 14.0f) + 0.5f * powf(fabsf(sinf(6.0f * ang)), 40.0f)) *
                         clamp01(1.0f - d) * 0.9f;
            float a = clamp01((core + halo + rays) * level) * clamp01((1.0f - d) * 6.0f);
            float t = clamp01(d * 2.0f);
            float cr = a, cg = (1.0f - 0.25f * t) * a, cb = (1.0f - 0.75f * t) * a;
            uint32_t R = (uint32_t)(255 * clamp01(cr)), G = (uint32_t)(255 * clamp01(cg)), B = (uint32_t)(255 * clamp01(cb));
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    return UploadChain(c, S, px);
}

static Chain g_techIcon[kTechKinds][5];   // each kind's hologram: orange (offensive), blue (defensive), red (armed),
                                         // green / grey (the designator ready / not yet)
static Chain g_techPocket[2];             // the pockets' rings: orange, blue
static Chain g_techBack;                  // a dark see-through disc behind the game's icon (it reads over any ground)
static Chain g_techRing[3];               // cyan (in the hand), red (armed), white (gone)
static Chain g_desigRing[2];              // the designator's: green (ready, its call on), grey (not ready yet)
static Chain g_techBurst[3];              // the flash, strong to faint
static Chain g_techGame[2];               // each pocket's item as the game shows it (weapons.cpp reads its icon)
static bool g_techGameOk[2];
static unsigned g_techGameVer[2];
static bool g_techBroken;                 // (a swapchain not made: no T.E.C.H. marks)

// the dark disc: radius 47 of 128 (inside the ring's line), premultiplied
static bool MakeBackChain(Chain& c)
{
    const UINT S = 128;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    for (UINT y = 0; y < S; y++)
        for (UINT x = 0; x < S; x++) {
            float dx = x + 0.5f - S / 2.0f, dy = y + 0.5f - S / 2.0f, d = sqrtf(dx * dx + dy * dy);
            float a = 0.5f * std::min(std::max(47.5f - d, 0.0f), 1.0f);
            uint32_t R = (uint32_t)(255 * a * 0.03f), G = (uint32_t)(255 * a * 0.05f), B = (uint32_t)(255 * a * 0.09f);
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    return UploadChain(c, S, px);
}

// The pockets' items as the game shows them (its HUD's and store's icons), once weapons.cpp has read a new one: into
// a chain (premultiplied, the swapchain's channel order). None read: the hologram of its kind is drawn instead.
static void TechGameIcons()
{
    for (int slot = 0; slot < 2; slot++) {
        std::vector<uint32_t> px;
        int S = 0;
        if (!WeaponsEquipmentIcon(slot, g_techGameVer[slot], px, S)) continue;
        g_techGameOk[slot] = false;
        if (S <= 0 || px.size() != (size_t)S * S) continue;
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (uint32_t& c : px) {
            const uint32_t A = c >> 24, R = (c & 255) * A / 255, G = (c >> 8 & 255) * A / 255, B = (c >> 16 & 255) * A / 255;
            c = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
        }
        Chain& c = g_techGame[slot];
        if ((c.sc && c.width == (uint32_t)S) || CreateChain(c, S, S)) g_techGameOk[slot] = UploadChain(c, S, px);
        Log("vr: T.E.C.H. %s pocket: %s", slot ? "defensive" : "offensive",
            g_techGameOk[slot] ? "the game's icon" : "no icon of the game's - the hologram");
    }
}

static const Chain* TechIcon(int kind, int colour)
{
    static const float col[5][3] = { { 1.0f, 0.58f, 0.15f }, { 0.25f, 0.78f, 1.0f }, { 1.0f, 0.2f, 0.12f }, { 0.35f, 1.0f, 0.45f },
                                     { 0.55f, 0.6f, 0.65f } };
    if (kind < 0 || kind >= kTechKinds) kind = kTechGeneric;
    Chain& c = g_techIcon[kind][colour];
    if (!c.sc && !MakeTechIcon(c, kind, col[colour][0], col[colour][1], col[colour][2])) { g_techBroken = true; return nullptr; }
    return &c;
}

static const int kTechMarks = 12;

// the item of a pocket as drawn: the game's icon, else the hologram of its kind (colour: the pocket's, 2 armed)
static std::pair<const Chain*, int> TechLook(int slot, int kind, int colour)
{
    if (slot >= 0 && slot < 2 && g_techGameOk[slot] && g_techGame[slot].sc) return { &g_techGame[slot], (int)g_techGame[slot].width };
    return { TechIcon(kind, colour), 128 };
}

// The T.E.C.H. pockets drawn (Half-Life: Alyx's way): a ring at each pocket with an item (orange offensive, blue
// defensive); the free hand over one, the ring grows and shows the item inside it - the game's own icon, as its HUD
// and store show it (headset feedback 2026-11-17, item 11: no dots, just rings, and over one what is in it), else a
// hologram of its kind; taken, it comes into the palm and stays there (a pulsing red ring as it is armed); let go
// armed it flies off the hand, spinning and falling, and goes in a flash with a white ring; let go unarmed it goes
// back into its pocket, shrinking.
static int BuildEquipmentMarks(const XrPosef& head, XrTime time, XrCompositionLayerQuad (&marks)[kTechMarks])
{
    const double t = TechClock();
    static double last;
    const float dt = last ? (float)std::min(t - last, 0.1) : 0.0f;
    last = t;
    // the flight's end heard, the item seen or not
    if (g_tech.flyKind >= 0 && !g_tech.popped && t - g_tech.flyAt >= 0.5) {
        g_tech.popped = true;
        VRSound(kSndPop);
        Log("vr: T.E.C.H. %s gone (the end of its flight)", TechName(g_tech.flyKind));
    }
    if (g_tech.flyKind >= 0 && t - g_tech.flyAt > 0.9) g_tech.flyKind = -1;
    if (g_tech.backSlot >= 0 && t - g_tech.backAt > 0.25) g_tech.backSlot = -1;
    // (the designator: on the hip while there is an artillery ability, or in the hand, or going back)
    if (g_desig.backing && t - g_desig.backAt > 0.25) g_desig.backing = false;
    const bool desig = g_cfg.designator && (DesignatorShown() || g_desigHeld || g_desig.backing);
    if (g_techBroken || (!g_cfg.throwGesture && !desig) || !WeaponsRobotForm() || !CameraOwnsTurning() || CameraSceneOn() ||
        CameraSpecialMove() || UIMenuCapturesInput() || StoreInUse() || SettingsIsOpen() || WheelIsOpen()) {
        g_tech.grow[0] = g_tech.grow[1] = 0.0f;
        g_desig.grow = 0.0f;
        return 0;
    }
    const unsigned slots = g_cfg.throwGesture ? WeaponsEquipmentSlots() : 0;
    if (!slots && g_tech.held < 0 && g_tech.flyKind < 0 && g_tech.backSlot < 0 && !desig) return 0;
    if (!g_techPocket[0].sc && (!MakeRingChain(g_techPocket[0], 1.0f, 0.58f, 0.15f) || !MakeRingChain(g_techPocket[1], 0.25f, 0.78f, 1.0f) ||
                                !MakeBackChain(g_techBack) ||
                             !MakeRingChain(g_techRing[0], 0.3f, 0.85f, 1.0f) || !MakeRingChain(g_techRing[1], 1.0f, 0.2f, 0.12f) ||
                             !MakeRingChain(g_techRing[2], 1.0f, 0.95f, 0.85f) || !MakeBurstChain(g_techBurst[0], 1.0f) ||
                             !MakeBurstChain(g_techBurst[1], 0.55f) || !MakeBurstChain(g_techBurst[2], 0.25f))) {
        g_techBroken = true;
        Log("vr: T.E.C.H. marks: a swapchain not made - none drawn");
        return 0;
    }
    TechGameIcons();
    const float tt = (float)fmod(t, 1000.0);
    int k = 0;
    auto add = [&](const Chain* c, int S, XrVector3f p, float size, float roll) {
        if (!c || !c->sc || k >= kTechMarks || size <= 0.001f) return;
        XrCompositionLayerQuad& q = marks[k++];
        q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        q.space = xr.localSpace;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = c->sc;
        q.subImage.imageRect.extent = { S, S };
        // (facing the eyes - seen from above too - turned about the line of sight by roll)
        q.pose.orientation = roll != 0.0f ? QMul(head.orientation, { 0, 0, sinf(roll * 0.5f), cosf(roll * 0.5f) }) : head.orientation;
        q.pose.position = p;
        q.size = { size, size };
    };
    auto lerp = [](XrVector3f a, XrVector3f b, float u) {
        return XrVector3f{ a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u, a.z + (b.z - a.z) * u };
    };
    // the pockets: a ring; the hand over one - it grows and shows the item inside it (0.2 s open, 0.15 s shut)
    if (g_cfg.grenadeGrab) {
        for (int slot = 0; slot < 2; slot++) {
            const bool has = (slots >> slot) & 1;
            float& grow = g_tech.grow[slot];
            grow = has && g_tech.hover == slot && g_tech.held < 0 ? std::min(grow + dt / 0.2f, 1.0f) : std::max(grow - dt / 0.15f, 0.0f);
            if (!has || g_tech.held == slot || g_tech.backSlot == slot) continue;
            const XrVector3f at = PocketAt(head, slot);
            const float e = grow * grow * (3.0f - 2.0f * grow), ring = 0.075f + 0.075f * e;   // (a ring 6 cm across, 12 open)
            add(&g_techPocket[slot], 128, at, ring, 0.0f);
            if (e > 0.02f) {
                const auto look = TechLook(slot, WeaponsEquipmentKind(slot), slot);
                if (look.first == &g_techGame[slot]) add(&g_techBack, 128, at, ring, 0.0f);
                add(look.first, look.second, at, ring * 0.68f * e, 0.0f);
                g_tech.shown[slot] = at;
                g_tech.shownAt[slot] = t;
            }
        }
    }
    // let go unarmed: back into its pocket (0.25 s)
    if (g_tech.backSlot >= 0 && g_cfg.grenadeGrab) {
        float u = std::min((float)((t - g_tech.backAt) / 0.25), 1.0f);
        u = u * u * (3.0f - 2.0f * u);
        const auto look = TechLook(g_tech.backSlot, g_tech.backKind, g_tech.backSlot);
        add(look.first, look.second, lerp(g_tech.backFrom, PocketAt(head, g_tech.backSlot), u), 0.075f - 0.05f * u, 0.0f);
    }
    // the designator (g_desig above UpdateInput): a ring on the left hip, green ready / grey not yet; the free hand at
    // it, the ring grows and shows it; taken, in the palm (from where it had risen, 0.12 s), a pulsing green ring while
    // its call is on; let go, back to the hip, shrinking (0.25 s)
    if (desig) {
        if (!g_desigRing[0].sc && (!MakeRingChain(g_desigRing[0], 0.35f, 1.0f, 0.45f) || !MakeRingChain(g_desigRing[1], 0.55f, 0.6f, 0.65f))) {
            g_techBroken = true;
            Log("vr: the designator's marks: a swapchain not made - none drawn");
            return k;
        }
        const bool ready = g_desigReady || DesignatorOn();   // (on, the game has spent the resource: still green)
        const int colour = ready ? 3 : 4;
        float& grow = g_desig.grow;
        grow = g_desig.hover ? std::min(grow + dt / 0.2f, 1.0f) : std::max(grow - dt / 0.15f, 0.0f);
        if (DesignatorShown() && !g_desig.backing) {
            const XrVector3f at = DesignatorAt(head);
            const float e = grow * grow * (3.0f - 2.0f * grow), ring = 0.06f + 0.06f * e;   // (a ring 6 cm across, 12 open)
            add(&g_desigRing[ready ? 0 : 1], 128, at, ring, 0.0f);
            if (e > 0.02f) {
                add(TechIcon(kTechDesignator, colour), 128, at, ring * 0.75f * e, 0.0f);
                g_desig.shown = at;
                g_desig.shownAt = t;
            }
        }
        if (g_desig.backing) {
            float u = std::min((float)((t - g_desig.backAt) / 0.25), 1.0f);
            u = u * u * (3.0f - 2.0f * u);
            add(TechIcon(kTechDesignator, colour), 128, lerp(g_desig.backFrom, DesignatorAt(head), u), 0.075f - 0.05f * u, 0.0f);
        }
        XrPosef dg;
        if (g_desigHeld && time && xr.gripSpace[0] && LocateSpace(xr.gripSpace[0], time, dg)) {
            XrVector3f o = QRot(dg.orientation, { VRHandsSwapped() ? -0.035f : 0.035f, 0.0f, -0.03f });   // (the palm's side)
            XrVector3f p = { dg.position.x + o.x, dg.position.y + o.y, dg.position.z + o.z };
            const float u = (float)((t - g_desig.takenAt) / 0.12);
            if (g_desig.fromOk && u < 1.0f) p = lerp(g_desig.from, p, u * u * (3.0f - 2.0f * u));
            g_desig.inHand = p;
            g_desig.inHandAt = t;
            if (DesignatorOn()) add(&g_desigRing[0], 128, p, 0.10f * (1.0f + 0.12f * sinf(tt * 9.0f)), 0.0f);
            add(TechIcon(kTechDesignator, colour), 128, p, 0.075f, 0.0f);
        }
    }
    // in the palm of the free hand (from where it had risen, 0.12 s)
    XrPosef grip;
    if (g_tech.held >= 0 && time && xr.gripSpace[0] && LocateSpace(xr.gripSpace[0], time, grip)) {
        XrVector3f o = QRot(grip.orientation, { VRHandsSwapped() ? -0.035f : 0.035f, 0.0f, -0.03f });   // (the palm's side)
        XrVector3f p = { grip.position.x + o.x, grip.position.y + o.y, grip.position.z + o.z };
        float u = (float)((t - g_tech.takenAt) / 0.12);
        if (g_tech.fromOk && u < 1.0f) p = lerp(g_tech.from, p, u * u * (3.0f - 2.0f * u));
        g_tech.inHand = p;
        g_tech.inHandAt = t;
        if (g_tech.armed) {
            const float a = (float)(t - g_tech.armedAt), pulse = 0.5f + 0.5f * sinf(a * 12.6f);
            const auto look = TechLook(g_tech.held, g_tech.kind, 2);
            if (look.first == &g_techGame[g_tech.held & 1]) add(&g_techBack, 128, p, 0.11f, 0.0f);
            add(&g_techRing[1], 128, p, 0.11f * (1.0f + 0.15f * pulse), 0.0f);
            add(look.first, look.second, p, 0.075f * (a < 0.15f ? 1.3f - 2.0f * a : 1.0f), 0.0f);
        } else {
            const auto look = TechLook(g_tech.held, g_tech.kind, g_tech.held);
            if (look.first == &g_techGame[g_tech.held & 1]) add(&g_techBack, 128, p, 0.10f, 0.0f);
            add(&g_techRing[0], 128, p, 0.10f, 0.0f);
            add(look.first, look.second, p, 0.075f, 0.0f);
        }
    }
    // thrown: flying off the hand, spinning and falling (0.5 s), then gone in a flash with a white ring (0.4 s)
    if (g_tech.flyKind >= 0) {
        const float s = (float)(t - g_tech.flyAt), f = std::min(s, 0.5f);
        const XrVector3f p = { g_tech.flyFrom.x + g_tech.flyVel.x * f, g_tech.flyFrom.y + g_tech.flyVel.y * f - 4.9f * f * f,
                               g_tech.flyFrom.z + g_tech.flyVel.z * f };
        const auto look = TechLook(g_tech.flySlot, g_tech.flyKind, 2);
        if (s < 0.5f) {
            add(look.first, look.second, p, 0.075f + 0.12f * s, 14.0f * s);
        } else {
            const float u = std::min((s - 0.5f) / 0.4f, 1.0f);
            add(&g_techBurst[u < 0.35f ? 0 : u < 0.7f ? 1 : 2], 128, p, 0.25f + 0.45f * sqrtf(u), 0.0f);
            add(&g_techRing[2], 128, p, 0.15f + 1.1f * u, 0.0f);
            if (u < 0.2f) add(look.first, look.second, p, 0.135f * (1.0f + 2.5f * u), 7.0f);
        }
    }
    return k;
}

static bool BuildPullMark(const XrPosef& head, XrCompositionLayerQuad& q)
{
    XrVector3f at;
    {
        std::lock_guard<std::mutex> lock(g_pullMarkMutex);
        if (!g_pullMark.on || GetTickCount() - g_pullMark.tick > 300) return false;
        at = g_pullMark.at;
    }
    if (!g_cfg.pullMark) return false;
    if (!g_pullDot.sc && !MakeDotChain(g_pullDot, 0.3f, 0.8f, 1.0f)) { g_cfg.pullMark = 0; return false; }
    float dx = at.x - head.position.x, dy = at.y - head.position.y, dz = at.z - head.position.z;
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    if (dist < 0.05f) return false;
    // the same small size in view whatever the item (~1 degree, not under ~1 cm close up), gently pulsing
    float size = std::max(dist * 0.028f, 0.014f) * (1.0f + 0.12f * sinf(GetTickCount() * 0.0094f));
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_pullDot.sc;
    q.subImage.imageRect = { { 0, 0 }, { 64, 64 } };
    q.pose.orientation = head.orientation;
    q.pose.position = at;
    q.size = { size, size };
    return true;
}

// While the grip is adjusted (Menu + B) marks over the scene show the gun as it is being set (GripCalibUpdate), as
// TWFC-VR's: green - the front grip (where the left hand holds it with both; yellow and bigger while the left grip
// would take it or holds it); white - its grip (where the game's hand holds it); while the gun is held still (the gun
// hand's grip) orange - where the hand really is now, small orange dots from there to the grip. A red line goes from the
// gun hand where the gun shoots (its aim: the reticle at its end); while the sticks turn the aim (the right stick click)
// a white one where the gun points too.
static Chain g_gripMarkChain[4];
static Chain g_gripLineChain[2];   // red (the shot), white (the gun)

// a line along a quad's height: a soft stripe 3 of 16 pixels wide, fading out over its far third (the top)
static bool MakeLineChain(Chain& c, float r, float g, float b)
{
    const UINT W = 16, H = 128;
    if (!CreateChain(c, W, H)) return false;
    std::vector<uint32_t> px(W * H);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    for (UINT y = 0; y < H; y++)
        for (UINT x = 0; x < W; x++) {
            const float d = fabsf(x + 0.5f - W / 2.0f), along = clamp01((y + 0.5f) / H * 3.0f) * clamp01((H - y) / 4.0f);
            const float core = clamp01(2.0f - d) * along, a = (core * 0.9f + (clamp01(4.0f - d) * along - core) * 0.45f);
            uint32_t R = (uint32_t)(255 * r * core * 0.9f), G = (uint32_t)(255 * g * core * 0.9f), B = (uint32_t)(255 * b * core * 0.9f);
            px[y * W + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255 * a) << 24);
        }
    return UploadChain(c, W, px);
}

static int BuildGripMarks(const XrPosef& head, XrCompositionLayerQuad* q, int max)
{
    if (!g_calib.active || max < 1) return 0;
    static const float col[4][3] = { { 1.0f, 1.0f, 1.0f }, { 1.0f, 0.55f, 0.12f }, { 0.16f, 0.85f, 0.31f },
                                     { 1.0f, 0.95f, 0.15f } };
    for (int i = 0; i < 4; i++)
        if (!g_gripMarkChain[i].sc && !MakeDotChain(g_gripMarkChain[i], col[i][0], col[i][1], col[i][2])) return 0;
    if (!g_gripLineChain[0].sc && (!MakeLineChain(g_gripLineChain[0], 1.0f, 0.18f, 0.12f) ||
                                   !MakeLineChain(g_gripLineChain[1], 0.95f, 0.95f, 0.95f))) return 0;
    CalibFrame c;
    if (!CalibLocate(c)) return 0;
    int k = 0;
    {   // the lines: the gun's (adjusting the aim), then the shot's over it - 1.2 m from 5 cm out of the hand
        VRHandPose ray[2];
        {
            std::lock_guard<std::mutex> lock(g_stereoMutex);
            ray[0] = g_gunAim; ray[1] = g_reticleAim;
        }
        for (int i = g_calib.aimMode ? 0 : 1; i < 2 && k < max; i++) {
            const VRHandPose& r = ray[i];
            if (!r.valid) continue;
            const float len = 1.2f;
            XrVector3f dir = QRot({ r.qx, r.qy, r.qz, r.qw }, { 0, 0, -1 });
            XrVector3f mid = { r.px + dir.x * (0.05f + len / 2), r.py + dir.y * (0.05f + len / 2), r.pz + dir.z * (0.05f + len / 2) };
            XrVector3f v = CalSub(head.position, mid), x = { dir.y * v.z - dir.z * v.y, dir.z * v.x - dir.x * v.z, dir.x * v.y - dir.y * v.x };
            const float xl = CalLen(x);
            if (xl < 1e-4f) continue;   // (looked at along the line)
            x = { x.x / xl, x.y / xl, x.z / xl };
            XrVector3f z = { x.y * dir.z - x.z * dir.y, x.z * dir.x - x.x * dir.z, x.x * dir.y - x.y * dir.x };
            XrCompositionLayerQuad& l = q[k++];
            l = { XR_TYPE_COMPOSITION_LAYER_QUAD };
            l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            l.space = xr.localSpace;
            l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            l.subImage.swapchain = g_gripLineChain[i ? 0 : 1].sc;
            l.subImage.imageRect = { { 0, 0 }, { 16, 128 } };
            l.pose.orientation = BasisToQuat(x, dir, z);
            l.pose.position = mid;
            l.size = { 0.012f, len };
        }
    }
    const bool hot = g_calib.hover == 4;
    struct M { XrVector3f at; int chain; float size; } m[6];
    int n = 0;
    if (g_calib.frozen) {   // where the hand really is, and the way from there to the gun's grip
        XrVector3f hand = { c.grip.px, c.grip.py, c.grip.pz }, way = CalSub(c.at, hand);
        if (CalLen(way) > 0.03f) {
            m[n++] = { CalAdd(hand, { way.x / 3, way.y / 3, way.z / 3 }), 1, 0.012f };
            m[n++] = { CalAdd(hand, { way.x * 2 / 3, way.y * 2 / 3, way.z * 2 / 3 }), 1, 0.012f };
        }
        m[n++] = { hand, 1, 0.035f };
    }
    m[n++] = { c.at, 0, 0.025f };
    m[n++] = { c.front, hot ? 3 : 2, hot ? (g_calib.grab ? 0.07f : 0.06f) : 0.045f };
    for (int i = 0; i < n && k < max; i++) {
        float dx = m[i].at.x - head.position.x, dy = m[i].at.y - head.position.y, dz = m[i].at.z - head.position.z;
        if (dx * dx + dy * dy + dz * dz < 0.0025f) continue;
        XrCompositionLayerQuad& l = q[k++];
        l = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        l.space = xr.localSpace;
        l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        l.subImage.swapchain = g_gripMarkChain[m[i].chain].sc;
        l.subImage.imageRect = { { 0, 0 }, { 64, 64 } };
        l.pose.orientation = head.orientation;
        l.pose.position = m[i].at;
        l.size = { m[i].size, m[i].size };
    }
    return k;
}

static bool BuildReticle(XrCompositionLayerQuad& q)
{
    // a vehicle's or a turret's shots: the reticle on the point they go to (camera.cpp), the gun hand empty or not
    float pt[3];
    XrPosef head;
    bool scope = VRNativeScope();
    bool point = CameraReticlePoint(pt) && LocateSpace(xr.viewSpace, g_lastDisplayTime.load(), head);
    // the wheel's empty hand: no reticle (camera.cpp sets the point in robot form every frame, so "no point" never
    // told it - the last gun's reticle stayed; the user's item 3 of 2026-11-17); a turret's still shows
    bool turret;
    {
        std::lock_guard<std::mutex> lock(g_turretMutex);
        turret = g_turretSite.on;
    }
    bool emptyHand = VRRightEmpty() && !turret;
    static bool s_emptyHand;
    if (emptyHand != s_emptyHand) {
        s_emptyHand = emptyHand;
        Log("vr: reticle %s", emptyHand ? "hidden: the gun hand is empty" : "back: a gun in hand");
    }
    if ((!g_cfg.reticle && !scope) || g_cfg.aimMode != 1 || g_wheel.open || !CameraOwnsTurning() || emptyHand) return false;   // first person, a gun in hand
    int pitch, yaw;
    if (!CameraAimRotation(pitch, yaw)) return false;   // (the game aims with the controller just now)
    VRHandPose a;
    {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        a = g_reticleAim;
    }
    if (point) {   // (as if aimed from the head at that point: placed and sized by its distance from the eyes)
        float dx = pt[0] - head.position.x, dy = pt[1] - head.position.y, dz = pt[2] - head.position.z;
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        if (dist < 0.3f) point = false;
        else {
            a = { true, head.position.x, head.position.y, head.position.z, head.orientation.x, head.orientation.y, head.orientation.z, head.orientation.w };
            // the orientation whose -Z points from the head to the point (the quad faces the player)
            XrVector3f f = { dx / dist, dy / dist, dz / dist }, back = { -f.x, -f.y, -f.z };
            XrVector3f up0 = fabsf(f.y) > 0.95f ? XrVector3f{ 0, 0, -1 } : XrVector3f{ 0, 1, 0 };
            XrVector3f right = { up0.y * back.z - up0.z * back.y, up0.z * back.x - up0.x * back.z, up0.x * back.y - up0.y * back.x };
            float rl = sqrtf(right.x * right.x + right.y * right.y + right.z * right.z);
            right = { right.x / rl, right.y / rl, right.z / rl };
            XrVector3f up = { back.y * right.z - back.z * right.y, back.z * right.x - back.x * right.z, back.x * right.y - back.y * right.x };
            XrQuaternionf bq = BasisToQuat(right, up, back);
            a.qx = bq.x; a.qy = bq.y; a.qz = bq.z; a.qw = bq.w;
            point = true;
            pt[0] = dist;   // (the distance along that ray)
        }
    }
    if (!a.valid) return false;
    if (!g_reticle.sc && !CreateReticle()) { g_cfg.reticle = 0; return false; }
    XrQuaternionf o = { a.qx, a.qy, a.qz, a.qw };
    // forward = -Z of the aim pose
    float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
    // on what the gun points at, near or far (ReticleDistance only while that is unknown)
    float hit = point ? pt[0] : CameraAimHitMeters();
    float d = std::min(std::max(hit > 0.0f ? hit : g_cfg.reticleDistance, 0.4f), 300.0f);
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    bool game = (scope || g_cfg.reticleStyle == 1) && scope == g_reticleGameScope && g_reticleGame.sc && GetTickCount() - g_reticleGameAt < 300;
    if (scope && !game) return false;
    const Chain& rc = game ? g_reticleGame : g_reticle;
    q.subImage.swapchain = rc.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)rc.width, (int32_t)rc.height } };
    q.pose.orientation = o;   // quad front (+Z) faces back along the ray, towards the player
    q.pose.position = { a.px + fx * d, a.py + fy * d, a.pz + fz * d };
    float size = d * 0.05f * g_cfg.reticleSize;   // ~3 degrees x ReticleSize
    q.size = { size, size };
    // the game's crosshair at its own angular size (x ReticleSize): the cut is kReticleCut of the view's width
    if (game) q.size.width = q.size.height = d * kReticleCut * 2.0f * tanf(g_pairEyes[0].fov.angleRight) * g_cfg.reticleSize;
    if (scope) q.size = {0.55f * d, 0.55f * d};
    return true;
}

// The sniper's lens quad (UpdateScope): at its place on the gun, facing back along the barrel, upright as the eye
// image is (the world in it does not roll with the gun; its crosshair stays level).
static bool BuildScope(const XrPosef& head, XrCompositionLayerQuad& q)
{
    VRHandPose a;
    bool on = g_scopeHasImage && g_scope.sc && ScopeWanted(a);
    static bool onWas;
    if (on != onWas) {
        onWas = on;
        const char* from;
        float m = ScopeZoom(&from);
        Log("vr: scope lens %s (x%.2f: %s)", on ? "shown" : "hidden", m, from);
    }
    if (!on) return false;
    g_scopeShownTick = GetTickCount();
    XrQuaternionf o = { a.qx, a.qy, a.qz, a.qw };
    XrVector3f fwd = QRot(o, { 0, 0, -1 });
    float sc[4];
    ScopePlace(sc);
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_scope.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)g_scope.width, (int32_t)g_scope.height } };
    q.pose.position = ScopeCenter(a, sc);
    XrVector3f back = { -fwd.x, -fwd.y, -fwd.z }, hu = QRot(head.orientation, { 0, 1, 0 });
    XrVector3f r = { hu.y * back.z - hu.z * back.y, hu.z * back.x - hu.x * back.z, hu.x * back.y - hu.y * back.x };
    float rl = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z);
    if (rl < 0.05f) q.pose.orientation = o;   // (the barrel along the head's up)
    else {
        r = { r.x / rl, r.y / rl, r.z / rl };
        XrVector3f u = { back.y * r.z - back.z * r.y, back.z * r.x - back.x * r.z, back.x * r.y - back.y * r.x };
        q.pose.orientation = BasisToQuat(r, u, back);
    }
    q.size = { sc[3], sc[3] };
    return true;
}

// ---------------------------------------------------------------------------------------------
// The VR settings menu (TWFC-VR's): Menu + A in gameplay opens a panel in front of the player. The right hand's ray
// and trigger, or the left stick and A, pick and change; the right stick scrolls; Menu again (or "Exit") closes it.
// Every change is written to tfocvr.ini at once and applied live (ConfigReloadIfChanged). Render thread.
static XrVector3f QRotate(XrQuaternionf q, XrVector3f v)
{
    XrVector3f t = { 2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x) };
    return { v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z),
             v.z + q.w * t.z + (q.x * t.y - q.y * t.x) };
}

struct SettingItem { const wchar_t* sec; const wchar_t* key; const wchar_t* label; const wchar_t* en; float def, step, lo, hi; };   // sec null: an action
static const SettingItem kSettings[] = {
    { nullptr, L"@lang", L"Language / \x042F\x0437\x044B\x043A", L"Language / \x042F\x0437\x044B\x043A", 0, 0, 0, 0 },
    { nullptr, L"@weapon", L"\x041D\x0430\x0441\x0442\x0440\x043E\x0438\x0442\x044C \x0445\x0432\x0430\x0442 \x043E\x0440\x0443\x0436\x0438\x044F", L"Adjust the weapon's grip", 0, 0, 0, 0 },
    { nullptr, L"@weaponreset", L"\x0421\x0431\x0440\x043E\x0441\x0438\x0442\x044C \x0445\x0432\x0430\x0442 \x044D\x0442\x043E\x0433\x043E \x043E\x0440\x0443\x0436\x0438\x044F", L"Reset this weapon's grip", 0, 0, 0, 0 },
    { L"VR", L"WorldScale", L"\x041C\x0430\x0441\x0448\x0442\x0430\x0431 \x043C\x0438\x0440\x0430", L"World scale", 200, 10, 100, 400 },
    { L"VR", L"FirstPersonEyeHeight", L"\x0412\x044B\x0441\x043E\x0442\x0430 \x0433\x043B\x0430\x0437", L"Eye height", 190, 5, 50, 300 },
    { L"VR", L"FirstPersonEyeForward", L"\x0413\x043B\x0430\x0437\x0430: \x0432\x043F\x0435\x0440\x0451\x0434", L"Eyes: forward", 30, 5, -100, 150 },
    { L"VR", L"ShowBody", L"\x0422\x0435\x043B\x043E: 0 \x0440\x0443\x043A\x0438, 1 + \x043D\x043E\x0433\x0438, 2 \x0432\x0441\x0451", L"Body: 0 arms, 1 + legs, 2 all", 1, 1, 0, 2 },
    { L"VR", L"HandIK", L"\x0420\x0443\x043A\x0438 \x0437\x0430 \x043A\x043E\x043D\x0442\x0440\x043E\x043B\x043B\x0435\x0440\x0430\x043C\x0438", L"Arms follow the controllers", 1, 1, 0, 1 },
    { L"VR", L"ArmWidth", L"\x0422\x043E\x043B\x0449\x0438\x043D\x0430 \x0440\x0443\x043A", L"Arm thickness", 0.75f, 0.05f, 0.3f, 1.5f },
    { L"VR", L"UpperArmWidth", L"\x0422\x043E\x043B\x0449\x0438\x043D\x0430 \x043F\x043B\x0435\x0447", L"Upper arm thickness", 0.8f, 0.05f, 0.3f, 1.5f },
    { L"VR", L"ArmLength", L"\x0414\x043B\x0438\x043D\x0430 \x0440\x0443\x043A\x0438, \x043C (0 \x0430\x0432\x0442\x043E)", L"Arm length, m (0 auto)", 0.0f, 0.02f, 0.0f, 0.9f },
    { L"VR", L"LegThickness", L"\x0422\x043E\x043B\x0449\x0438\x043D\x0430 \x043D\x043E\x0433", L"Leg thickness", 0.65f, 0.05f, 0.3f, 1.5f },
    { L"VR", L"HandScale", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043A\x0438\x0441\x0442\x0435\x0439", L"Hand size", 0.65f, 0.05f, 0.3f, 1.5f },
    { L"VR", L"WeaponScale", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon size", 0.65f, 0.05f, 0.3f, 1.5f },
    { L"VR", L"FingerPoses", L"\x041F\x0430\x043B\x044C\x0446\x044B\x0020\x043F\x043E\x0020\x043A\x043E\x043D\x0442\x0440\x043E\x043B\x043B\x0435\x0440\x0443", L"Fingers follow the controller", 1, 1, 0, 1 },
    { L"VR", L"CrouchLegs", L"\x041F\x0440\x0438\x0441\x0435\x0434\x0430\x043D\x0438\x0435\x0020\x0441\x0433\x0438\x0431\x0430\x0435\x0442\x0020\x043D\x043E\x0433\x0438", L"Crouching bends the legs", 1, 1, 0, 1 },
    { L"VR", L"VehicleCamera", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x0432\x0438\x0434 \x043E\x0442 3-\x0433\x043E \x043B\x0438\x0446\x0430 (\x0441\x0437\x0430\x0434\x0438)", L"Vehicle: third-person view (behind)", 1, 1, 0, 1 },
    { L"VR", L"CutsceneFirstPerson", L"\x0421\x0446\x0435\x043D\x044B \x043E\x0442 \x043F\x0435\x0440\x0432\x043E\x0433\x043E \x043B\x0438\x0446\x0430", L"Scenes in first person", 1, 1, 0, 1 },
    { L"VR", L"VehicleWorldScale", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x043C\x0430\x0441\x0448\x0442\x0430\x0431 \x043C\x0438\x0440\x0430 (\x043C\x0435\x043D\x044C\x0448\x0435 = \x0431\x044B\x0441\x0442\x0440\x0435\x0435)", L"Vehicle: world scale (less = faster)", 140, 10, 0, 300 },
    { nullptr, L"@seat", L"\x041D\x0430\x0441\x0442\x0440\x043E\x0438\x0442\x044C \x043C\x0435\x0441\x0442\x043E \x0432 \x0442\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442\x0435", L"Adjust the vehicle seat", 0, 0, 0, 0 },
    { nullptr, L"@seatreset", L"\x0421\x0431\x0440\x043E\x0441\x0438\x0442\x044C \x043C\x0435\x0441\x0442\x043E \x044D\x0442\x043E\x0433\x043E \x0442\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442\x0430", L"Reset this vehicle's seat", 0, 0, 0, 0 },
    { L"VR", L"VehicleHeadLeash", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x0433\x043E\x043B\x043E\x0432\x0430 \x043E\x0442 \x0441\x0438\x0434\x0435\x043D\x044C\x044F, \x043C (-1 \x043D\x0435\x0442)", L"Vehicle: head leash, m (-1 off)", 0.15f, 0.05f, -1, 1 },
    { L"VR", L"VehicleViewFollow", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x0432\x0438\x0434 \x0437\x0430 \x043C\x0430\x0448\x0438\x043D\x043E\x0439, \x0441 (0 \x043D\x0435\x0442)", L"Vehicle: view follows the vehicle, s (0 off)", 0.3f, 0.1f, 0, 3 },
    { L"VR", L"VehicleViewReturn", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x0432\x0438\x0434 \x043D\x0430\x0437\x0430\x0434 \x043F\x043E\x0441\x043B\x0435 \x0441\x0442\x0438\x043A\x0430, \x0441", L"Vehicle: view back after the stick, s", 2.5f, 0.5f, 0, 10 },
    { L"VR", L"Reticle", L"\x041A\x043E\x043B\x044C\x0446\x043E \x043F\x0440\x0438\x0446\x0435\x043B\x0430", L"Aim ring", 1, 1, 0, 1 },
    { L"VR", L"ReticleSize", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043F\x0440\x0438\x0446\x0435\x043B\x0430 \x0438\x0433\x0440\x044B", L"Game crosshair size", 0.3f, 0.05f, 0.1f, 3 },
    { L"VR", L"NearClip", L"\x0411\x043B\x0438\x0436\x043D\x044F\x044F \x0433\x0440\x0430\x043D\x0438\x0446\x0430 \x0432\x0438\x0434\x0438\x043C\x043E\x0441\x0442\x0438", L"Near clipping distance", 30, 5, 1, 100 },
    { L"VR", L"FovScale", L"\x041F\x043E\x043B\x0435 \x0437\x0440\x0435\x043D\x0438\x044F \x00D7", L"Field of view \x00D7", 1, 0.05f, 0.5f, 1.5f },
    { L"VR", L"RenderScale", L"\x0420\x0430\x0437\x0440\x0435\x0448\x0435\x043D\x0438\x0435: \x0448\x043B\x0435\x043C \x00D7 (\x043F\x043E\x0441\x043B\x0435 \x043F\x0435\x0440\x0435\x0437\x0430\x043F\x0443\x0441\x043A\x0430)", L"Resolution: headset \x00D7 (after restart)", 1, 0.05f, 0, 2 },
    { L"HUD", L"FloatingHud", L"\x041F\x043B\x0430\x0432\x0430\x044E\x0449\x0430\x044F \x043F\x0430\x043D\x0435\x043B\x044C HUD", L"Floating HUD panel", 1, 1, 0, 1 },
    { L"HUD", L"Distance", L"\x041F\x0430\x043D\x0435\x043B\x044C HUD: \x0440\x0430\x0441\x0441\x0442\x043E\x044F\x043D\x0438\x0435", L"HUD panel distance", 1.6f, 0.1f, 0.5f, 4 },
    { L"HUD", L"Width", L"\x041F\x0430\x043D\x0435\x043B\x044C HUD: \x0448\x0438\x0440\x0438\x043D\x0430", L"HUD panel width", 1.5f, 0.1f, 0.5f, 4 },
    { L"Input", L"SmoothTurnSpeed", L"\x0421\x043A\x043E\x0440\x043E\x0441\x0442\x044C \x043F\x043E\x0432\x043E\x0440\x043E\x0442\x0430", L"Turn speed", 225, 15, 30, 360 },
    { L"Input", L"SnapTurnDegrees", L"\x041F\x043E\x0432\x043E\x0440\x043E\x0442 \x0440\x044B\x0432\x043A\x0430\x043C\x0438, \x00B0 (0 \x043F\x043B\x0430\x0432\x043D\x043E)", L"Snap turn, \x00B0 (0 smooth)", 0, 15, 0, 90 },
    { L"Input", L"MoveByHead", L"\x0418\x0434\x0442\x0438 \x043A\x0443\x0434\x0430 \x0441\x043C\x043E\x0442\x0440\x044E", L"Walk where I look", 1, 1, 0, 1 },
    { L"Input", L"StickDeadzone", L"\x041C\x0451\x0440\x0442\x0432\x0430\x044F \x0437\x043E\x043D\x0430 \x0441\x0442\x0438\x043A\x043E\x0432", L"Stick dead zone", 0.15f, 0.05f, 0, 0.5f },
    { L"Input", L"MeleeGesture", L"\x0423\x0434\x0430\x0440 \x0432\x0437\x043C\x0430\x0445\x043E\x043C \x0440\x0443\x043A\x0438", L"Melee by swinging the hand", 1, 1, 0, 1 },
    { L"Input", L"MeleeSpeed", L"\x0423\x0434\x0430\x0440: \x0441\x043A\x043E\x0440\x043E\x0441\x0442\x044C \x0432\x0437\x043C\x0430\x0445\x0430 (\x043C/\x0441)", L"Melee: swing speed (m/s)", 3, 0.25f, 1, 8 },
    { L"Input", L"ThrowGesture", L"\x042D\x043A\x0438\x043F\x0438\x0440\x043E\x0432\x043A\x0430 \x0436\x0435\x0441\x0442\x043E\x043C \x043B\x0435\x0432\x043E\x0439 \x0440\x0443\x043A\x0438", L"Equipment by the left hand's gesture", 1, 1, 0, 1 },
    { L"Input", L"ThrowSpeed", L"\x0411\x0440\x043E\x0441\x043E\x043A: \x0441\x043A\x043E\x0440\x043E\x0441\x0442\x044C (\x043C/\x0441)", L"Throw: speed (m/s)", 2.5f, 0.25f, 1, 8 },
    { L"Input", L"GrenadeGrab", L"\x041B\x0435\x0432\x044B\x0439 \x0433\x0440\x0438\x043F \x0443 \x043A\x0430\x0440\x043C\x0430\x043D\x043E\x0432 \x043F\x043E\x044F\x0441\x0430", L"Left grip at the belt pockets", 1, 1, 0, 1 },
    { L"Input", L"ZoneHaptics", L"\x0412\x0438\x0431\x0440\x0430\x0446\x0438\x044F \x0443 \x0437\x043E\x043D \x0441\x043D\x0430\x0440\x044F\x0436\x0435\x043D\x0438\x044F", L"Buzz at the equipment zones", 1, 1, 0, 1 },
    { L"Input", L"TechArm", L"T.E.C.H.: \x0432\x0437\x0432\x043E\x0434 \x043B\x0435\x0432\x044B\x043C \x043A\x0443\x0440\x043A\x043E\x043C", L"T.E.C.H.: armed by the left trigger", 1, 1, 0, 1 },
    { L"Input", L"TechSound", L"T.E.C.H.: \x0437\x0432\x0443\x043A\x0438", L"T.E.C.H.: sounds", 1, 1, 0, 1 },
    { L"Input", L"TechSoundVolume", L"T.E.C.H.: \x0433\x0440\x043E\x043C\x043A\x043E\x0441\x0442\x044C \x0437\x0432\x0443\x043A\x043E\x0432", L"T.E.C.H.: sound volume", 0.5f, 0.1f, 0, 1 },
    { L"Input", L"TransformGesture", L"\x0422\x0440\x0430\x043D\x0441\x0444\x043E\x0440\x043C\x0430\x0446\x0438\x044F \x0436\x0435\x0441\x0442\x043E\x043C", L"Transform by gesture", 1, 1, 0, 1 },
    { L"Input", L"TurretGrips", L"\x0422\x0443\x0440\x0435\x043B\x044C \x0440\x0443\x043A\x0430\x043C\x0438", L"Turret by hand", 1, 1, 0, 1 },
    { L"Input", L"LeverByHand", L"\x0420\x044B\x0447\x0430\x0433 \x0440\x0443\x043A\x043E\x0439", L"Lever by hand", 1, 1, 0, 1 },
    { L"Input", L"GripUse", L"\x0413\x0440\x0438\x043F = \x0434\x0435\x0439\x0441\x0442\x0432\x0438\x0435 (\x0432\x0437\x044F\x0442\x044C, \x0440\x044B\x0447\x0430\x0433)", L"Grip = use (take, lever)", 1, 1, 0, 1 },
    { L"Input", L"WheelSize", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043A\x043E\x043B\x0435\x0441\x0430 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon wheel size", 0.3f, 0.05f, 0.15f, 0.6f },
    { L"Input", L"LeftWheel", L"\x041A\x043E\x043B\x0435\x0441\x043E \x043D\x0430 \x043B\x0435\x0432\x043E\x0439 \x0440\x0443\x043A\x0435 (Y)", L"Wheel on the left hand (Y)", 1, 1, 0, 1 },

    { L"Input", L"TwoHanded", L"\x0414\x0432\x0443\x0440\x0443\x0447\x043D\x044B\x0439 \x0445\x0432\x0430\x0442", L"Two-handed hold", 1, 1, 0, 1 },
    { L"Input", L"Gunstock", L"\x041F\x0440\x0438\x043A\x043B\x0430\x0434: 0 \x043D\x0435\x0442, 1 \x043F\x043B\x0435\x0447\x043E, 2 \x0446\x0435\x0432\x044C\x0451", L"Virtual stock: 0 off, 1 shoulder, 2 front hand", 1, 1, 0, 2 },
    { L"Input", L"WeaponSmoothing", L"\x0421\x0433\x043B\x0430\x0436\x0438\x0432\x0430\x043D\x0438\x0435 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon smoothing", 3, 0.5, 0, 10 },
    { L"VR", L"MuzzleFlashScale", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x0432\x0441\x043F\x044B\x0448\x043A\x0438 \x0432\x044B\x0441\x0442\x0440\x0435\x043B\x0430", L"Muzzle flash size", 0.35, 0.05, 0.05, 1.5 },
    { L"HUD", L"Minimal", L"HUD: \x0442\x043E\x043B\x044C\x043A\x043E \x0433\x043B\x0430\x0432\x043D\x043E\x0435", L"HUD: minimal only", 1, 1, 0, 1 },
    { L"HUD", L"MarkersInEyes", L"\x041C\x0435\x0442\x043A\x0438 \x0446\x0435\x043B\x0435\x0439 \x0432 \x0433\x043B\x0430\x0437\x0430\x0445", L"Objective markers in the eyes", 1, 1, 0, 1 },
    { nullptr, L"@exit", L"\x0412\x044B\x0439\x0442\x0438", L"Exit", 0, 0, 0, 0 },
};
static const int kSettingCount = sizeof(kSettings) / sizeof(kSettings[0]);
static const int kMenuRows = 12, kMenuTop = 62, kMenuRowH = 29, kMenuValueX = 470;   // panel pixels
static const UINT kSetW = 640, kSetH = 500;                                          // 1 px = 1 mm
static struct SettingsMenu {
    bool open = false, dirty = true;
    DWORD openedAt = 0, repeatAt = 0;
    XrPosef panel = {};
    float value[kSettingCount] = {};
    int sel = 0, first = 0, hover = -1, heldDir = 0;
    bool ptr = false;          // the right hand's ray is on the panel
    float u = 0, v = 0;        // ... there (0..1)
    bool trigWas = true, aWas = true;
    const wchar_t* note = nullptr;   // a line shown in the footer for a while (an action's result)
    const wchar_t* noteEn = nullptr;
    DWORD noteAt = 0;
    bool hint = false;               // the panel shows the grip adjustment's instructions (the menu closed)
    int drawn = -1;                  // what the picture holds: 0 the menu, 1 the instructions
} g_set;
static Chain g_setChain;

static std::wstring IniFile() { return ModDir() + L"tfocvr.ini"; }
static bool SettingsIsOpen() { return g_set.open; }
static bool IsSwitch(const SettingItem& it) { return it.sec && it.lo == 0 && it.hi == 1 && it.step == 1; }

static void SettingsLoad()
{
    std::wstring ini = IniFile(), csec = ConfigCharacterSection();
    for (int i = 0; i < kSettingCount; i++) {
        const SettingItem& it = kSettings[i];
        if (!it.sec) continue;
        wchar_t b[32] = {};
        if (!csec.empty() && !wcscmp(it.sec, L"VR") && ConfigCharacterKey(it.key))   // the character's own (item 19)
            GetPrivateProfileStringW(csec.c_str(), it.key, L"", b, 32, ini.c_str());
        if (!b[0]) GetPrivateProfileStringW(it.sec, it.key, L"", b, 32, ini.c_str());
        g_set.value[i] = b[0] ? (float)_wtof(b) : it.def;
    }
}

// the panel in front of the head (dist m), dy m up, facing it, upright
static bool PanelPlace(float dist, float dy)
{
    XrTime t = g_lastDisplayTime.load();
    XrPosef head;
    if (!LocateSpace(xr.viewSpace, t, head)) return false;
    XrVector3f f = QRotate(head.orientation, { 0, 0, -1 });
    float l = sqrtf(f.x * f.x + f.z * f.z);
    f = l > 1e-3f ? XrVector3f{ f.x / l, 0, f.z / l } : XrVector3f{ 0, 0, -1 };
    g_set.panel.position = { head.position.x + f.x * dist, head.position.y + dy, head.position.z + f.z * dist };
    XrVector3f back = { -f.x, 0, -f.z }, right = { back.z, 0, -back.x }, up = { 0, 1, 0 };
    g_set.panel.orientation = BasisToQuat(right, up, back);
    return true;
}

// the grip adjustment's instructions: above the hands, out of the way
static void HintPanelPlace()
{
    g_set.hint = PanelPlace(1.1f, 0.22f);
    g_set.dirty = true;
}

static void HintPanelRedraw() { g_set.dirty = true; }

static void SettingsOpen()
{
    if (!PanelPlace(0.9f, -0.12f)) return;
    SettingsLoad();
    g_set.open = true;
    g_set.openedAt = GetTickCount();
    g_set.trigWas = g_set.aWas = true;   // (held buttons do nothing yet)
    g_set.heldDir = 0;
    g_set.hover = -1;
    g_set.dirty = true;
    VRHaptic(0, 0.5f, 0.1f);
    VRHaptic(1, 0.5f, 0.1f);
    Log("vr: settings menu open");
}

static void SettingsClose()
{
    if (!g_set.open) return;
    g_set.open = false;
    g_set.ptr = false;
    VRHaptic(0, 0.6f, 0.12f);
    VRHaptic(1, 0.6f, 0.12f);
    Log("vr: settings menu closed");
}

static void SettingChange(int i, int dir)
{
    const SettingItem& it = kSettings[i];
    g_set.dirty = true;
    if (!it.sec) {
        if (!wcscmp(it.key, L"@lang")) {   // English <-> Russian, kept in the ini
            g_cfg.english = !g_cfg.english;
            WritePrivateProfileStringW(L"General", L"Language", g_cfg.english ? L"en" : L"ru", IniFile().c_str());
            g_wheel.dirty = true;
            Log("vr: menu: language %s", g_cfg.english ? "en" : "ru");
        } else if (!wcscmp(it.key, L"@exit")) {
            SettingsClose();
            return;
        } else if (!wcscmp(it.key, L"@weapon")) {   // the grip adjustment (Menu + B), with its instructions
            if (!GunInRightHand()) {
                g_set.note = L"\x0412\x043E\x0437\x044C\x043C\x0438\x0442\x0435 \x043E\x0440\x0443\x0436\x0438\x0435 \x0432 \x0440\x0443\x043A\x0443 (\x043D\x0435 \x043F\x0443\x0441\x0442\x0443\x044E \x0440\x0443\x043A\x0443)";
                g_set.noteEn = L"Take a weapon in the hand (not the empty hand)";
                g_set.noteAt = GetTickCount();
                VRHaptic(1, 0.2f, 0.25f);
                Log("vr: menu: grip adjustment - no gun in the hand");
                return;
            }
            SettingsClose();
            g_in.afterMenu = true;
            GripCalibToggle();
            return;
        } else if (!wcscmp(it.key, L"@seat")) {   // the vehicle seat adjustment (Menu + B in vehicle form)
            if (!WeaponsVehicleForm()) {
                g_set.note = L"\x0421\x043D\x0430\x0447\x0430\x043B\x0430 \x043F\x0435\x0440\x0435\x0439\x0434\x0438\x0442\x0435 \x0432 \x0444\x043E\x0440\x043C\x0443 \x0442\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442\x0430";
                g_set.noteEn = L"Transform into the vehicle first";
                g_set.noteAt = GetTickCount();
                VRHaptic(1, 0.2f, 0.25f);
                Log("vr: menu: seat adjustment - not in vehicle form");
                return;
            }
            SettingsClose();
            g_in.afterMenu = true;
            SeatCalibToggle();
            return;
        } else if (!wcscmp(it.key, L"@seatreset")) {
            bool ok = CameraVehicleViewReset();
            g_set.note = ok ? L"\x041C\x0435\x0441\x0442\x043E \x0441\x0431\x0440\x043E\x0448\x0435\x043D\x043E" : L"\x0421\x043D\x0430\x0447\x0430\x043B\x0430 \x043F\x0435\x0440\x0435\x0439\x0434\x0438\x0442\x0435 \x0432 \x0444\x043E\x0440\x043C\x0443 \x0442\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442\x0430";
            g_set.noteEn = ok ? L"Seat reset" : L"Transform into the vehicle first";
            g_set.noteAt = GetTickCount();
        } else if (!wcscmp(it.key, L"@weaponreset")) {
            bool ok = GripReset();
            g_set.note = ok ? L"\x0425\x0432\x0430\x0442 \x0441\x0431\x0440\x043E\x0448\x0435\x043D" : L"\x041D\x0435\x0442 \x043E\x0440\x0443\x0436\x0438\x044F \x0432 \x0440\x0443\x043A\x0435";
            g_set.noteEn = ok ? L"Grip reset" : L"No weapon in the hand";
            g_set.noteAt = GetTickCount();
        }
        VRHaptic(1, 0.4f, 0.04f);
        return;
    }
    float& v = g_set.value[i];
    if (IsSwitch(it)) v = v > 0.5f ? 0.0f : 1.0f;   // a switch: any press flips it
    else v = std::min(std::max(roundf((v + dir * it.step) / it.step) * it.step, it.lo), it.hi);
    wchar_t b[32];
    swprintf_s(b, it.step >= 1.0f ? L"%.0f" : L"%.2f", v);
    // a calibration is the character's own (headset feedback 2026-11-17, item 19): [Character.<name>]
    std::wstring csec = ConfigCharacterSection();
    const wchar_t* sec = !csec.empty() && !wcscmp(it.sec, L"VR") && ConfigCharacterKey(it.key) ? csec.c_str() : it.sec;
    WritePrivateProfileStringW(sec, it.key, b, IniFile().c_str());
    Log("vr: menu: [%ls] %ls = %ls", sec, it.key, b);
    VRHaptic(1, 0.2f, 0.02f);
}

static void SettingsUpdate(DWORD now)
{
    SettingsMenu& m = g_set;
    if (now - m.openedAt > 180000) { SettingsClose(); return; }   // (left open: back to the game after 3 min)
    if (m.note && now - m.noteAt > 4000) { m.note = m.noteEn = nullptr; m.dirty = true; }
    XrTime t = g_lastDisplayTime.load();
    // the right hand's ray onto the panel (its front, +Z, faces the player)
    XrPosef aim;
    bool was = m.ptr;
    m.ptr = false;
    if (LocateSpace(xr.aimSpace[1], t, aim)) {
        XrVector3f d = QRotate(aim.orientation, { 0, 0, -1 }), nrm = QRotate(m.panel.orientation, { 0, 0, 1 });
        float den = d.x * nrm.x + d.y * nrm.y + d.z * nrm.z;
        const XrVector3f& c = m.panel.position;
        if (den < -1e-3f) {
            float k = ((c.x - aim.position.x) * nrm.x + (c.y - aim.position.y) * nrm.y + (c.z - aim.position.z) * nrm.z) / den;
            XrVector3f hit = { aim.position.x + d.x * k, aim.position.y + d.y * k, aim.position.z + d.z * k };
            XrQuaternionf inv = { -m.panel.orientation.x, -m.panel.orientation.y, -m.panel.orientation.z, m.panel.orientation.w };
            XrVector3f lp = QRotate(inv, { hit.x - c.x, hit.y - c.y, hit.z - c.z });
            float u = lp.x / (kSetW / 1000.0f) + 0.5f, v = 0.5f - lp.y / (kSetH / 1000.0f);
            if (k > 0 && k < 5 && u > -0.05f && u < 1.05f && v > -0.05f && v < 1.05f) { m.ptr = true; m.u = u; m.v = v; }
        }
    }
    int hover = -1;
    if (m.ptr) {
        int row = (int)floorf((m.v * kSetH - kMenuTop) / kMenuRowH);
        if (row >= 0 && row < kMenuRows && m.first + row < kSettingCount) hover = m.first + row;
    }
    if (hover != m.hover || m.ptr || was) { m.hover = hover; m.dirty = true; }
    // the right trigger: on a number's label only picks it, on its value lowers (left half) / raises (right half)
    bool trig = GetFloat(xr.trigger[1]) > 0.7f;
    if (trig && !m.trigWas && hover >= 0) {
        m.sel = hover;
        const SettingItem& it = kSettings[hover];
        int x = (int)(m.u * kSetW);
        if (!it.sec || IsSwitch(it) || x >= kMenuValueX) SettingChange(hover, x < kMenuValueX + 70 ? -1 : 1);
    }
    m.trigWas = trig;
    if (!m.open) return;
    // A presses the picked item
    bool a = GetBool(xr.btn[kA]);
    if (a && !m.aWas) SettingChange(m.sel, 1);
    m.aWas = a;
    if (!m.open) return;
    // sticks: left - pick and change (held: repeats), right - scroll
    XrVector2f ls = GetStick(xr.stick[0]), rs = GetStick(xr.stick[1]);
    int dir = ls.y > 0.6f ? 1 : ls.y < -0.6f ? 2 : ls.x > 0.6f ? 3 : ls.x < -0.6f ? 4 : rs.y > 0.6f ? 5 : rs.y < -0.6f ? 6 : 0;
    if (!dir) { m.heldDir = 0; return; }
    if (dir == m.heldDir && now < m.repeatAt) return;
    m.repeatAt = now + (dir == m.heldDir ? 120 : 400);
    m.heldDir = dir;
    if (dir == 1) m.sel = (m.sel + kSettingCount - 1) % kSettingCount;
    else if (dir == 2) m.sel = (m.sel + 1) % kSettingCount;
    else if (dir == 5) m.first = std::max(m.first - 1, 0);
    else if (dir == 6) m.first = std::min(m.first + 1, std::max(kSettingCount - kMenuRows, 0));
    else if (kSettings[m.sel].sec) SettingChange(m.sel, dir == 3 ? 1 : -1);
    if (dir <= 2) {   // the picked one stays in view
        if (m.sel < m.first) m.first = m.sel;
        if (m.sel >= m.first + kMenuRows) m.first = m.sel - kMenuRows + 1;
    }
    m.dirty = true;
}

// The panel in the look of the weapon wheel: dark, a thin cyan edge, the picked row in orange.
static bool DrawSettings()
{
    SettingsMenu& m = g_set;
    if (!g_setChain.sc && !CreateChain(g_setChain, kSetW, kSetH)) return false;
    static std::vector<uint32_t> px;
    int mode = m.open ? 0 : g_seatCal.active ? 2 : 1;
    if (mode != m.drawn) m.dirty = true;
    if (m.dirty || px.empty()) {
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)kSetW, -(LONG)kSetH, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return false; }
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        {
            HBRUSH bg = CreateSolidBrush(RGB(10, 22, 28)), edge = CreateSolidBrush(RGB(64, 186, 222));
            RECT all = { 0, 0, (LONG)kSetW, (LONG)kSetH };
            FillRect(dc, &all, edge);
            RECT in = { 3, 3, (LONG)kSetW - 3, (LONG)kSetH - 3 };
            FillRect(dc, &in, bg);
            DeleteObject(bg); DeleteObject(edge);
        }
        HFONT title = CreateFontW(-34, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT body = CreateFontW(-24, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HGDIOBJ oldFont = SelectObject(dc, title);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 147, 51));
        RECT rt = { 18, 12, (LONG)kSetW - 18, 50 };
        wchar_t setTitle[96];   // whose calibrations the menu sets (item 19)
        {
            std::wstring cs = ConfigCharacterSection();
            const wchar_t* t = Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0418 VR", L"VR SETTINGS");
            if (cs.size() > 10) swprintf_s(setTitle, L"%ls  \x00B7  %ls", t, cs.c_str() + 10);   // ("Character.")
            else wcscpy_s(setTitle, t);
        }
        DrawTextW(dc, mode == 2 ? (g_seatCal.which ? Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0410 \x0412\x0418\x0414\x0410 \x0421\x0417\x0410\x0414\x0418", L"CHASE CAMERA ADJUSTMENT")
                                                   : Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0410 \x041C\x0415\x0421\x0422\x0410", L"SEAT ADJUSTMENT"))
                      : mode ? Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0410 \x0425\x0412\x0410\x0422\x0410", L"GRIP ADJUSTMENT")
                      : setTitle, -1, &rt, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(dc, body);
        int y = kMenuTop;
        if (mode == 2) {   // the seat adjustment's instructions
            static const wchar_t* const ru[] = {
                L"\x0422\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442 \x0441\x0442\x043E\x0438\x0442. \x0421\x043E\x0436\x043C\x0438\x0442\x0435 \x0433\x0440\x0438\x043F \x0438 \x0442\x044F\x043D\x0438\x0442\x0435 \x043C\x0438\x0440:",
                L"\x043A \x0441\x0435\x0431\x0435 \x2014 \x0432\x044B \x0441\x0434\x0432\x0438\x0433\x0430\x0435\x0442\x0435\x0441\x044C \x0432\x043F\x0435\x0440\x0451\x0434, \x043E\x0442 \x0441\x0435\x0431\x044F \x2014 \x043D\x0430\x0437\x0430\x0434",
                L"\x0432\x043D\x0438\x0437 \x2014 \x0432\x044B \x0432\x044B\x0448\x0435, \x0432\x0432\x0435\x0440\x0445 \x2014 \x043D\x0438\x0436\x0435",
                L"\x0432\x0431\x043E\x043A \x2014 \x0441\x0434\x0432\x0438\x0433 \x0432 \x0441\x0442\x043E\x0440\x043E\x043D\x0443",
                L"\x0417\x0430\x043F\x043E\x043C\x0438\x043D\x0430\x0435\x0442\x0441\x044F \x0434\x043B\x044F \x044D\x0442\x043E\x0433\x043E \x043F\x0435\x0440\x0441\x043E\x043D\x0430\x0436\x0430 \x0438 \x0444\x043E\x0440\x043C\x044B \x0442\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442\x0430",
                L"(\x0432\x0438\x0434 \x0441\x0437\x0430\x0434\x0438 \x2014 \x0442\x0430\x043A \x0436\x0435, \x0438\x0437 \x0432\x0438\x0434\x0430 \x0441\x0437\x0430\x0434\x0438)",
                L"Y \x2014 \x0432\x0435\x0440\x043D\x0443\x0442\x044C \x043A\x0430\x043A \x0431\x044B\x043B\x043E, B \x2014 \x043E\x0442\x043C\x0435\x043D\x0430",
                L"A \x2014 \x0441\x043E\x0445\x0440\x0430\x043D\x0438\x0442\x044C (\x0431\x0435\x0437 A \x043D\x0438\x0447\x0435\x0433\x043E \x043D\x0435 \x0441\x043E\x0445\x0440\x0430\x043D\x0438\x0442\x0441\x044F)",
            };
            static const wchar_t* const en[] = {
                L"The vehicle stands. Squeeze a grip, pull the world:",
                L"towards you \x2014 you move forward, away \x2014 back",
                L"down \x2014 you go up, up \x2014 you go down",
                L"sideways \x2014 a side shift",
                L"Kept for this character and vehicle form",
                L"(the chase camera: the same, from the chase view)",
                L"Y \x2014 back to how it was, B \x2014 cancel",
                L"A \x2014 save (nothing is saved without A)",
            };
            static const COLORREF col[] = { RGB(255, 214, 150), RGB(245, 245, 245), RGB(245, 245, 245), RGB(245, 245, 245),
                                            RGB(140, 235, 160), RGB(130, 175, 255), RGB(150, 222, 245), RGB(255, 214, 150) };
            for (int i = 0; i < 8; i++) {
                SetTextColor(dc, col[i]);
                RECT rl = { 22, y, (LONG)kSetW - 22, y + 26 };
                DrawTextW(dc, Tr(ru[i], en[i]), -1, &rl, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                y += kMenuRowH;
            }
        } else if (mode) {   // the instructions (the top kHintH pixels are shown)
            static const wchar_t* const ru[] = {
                L"\x041F\x0440\x0430\x0432\x044B\x0439 \x0433\x0440\x0438\x043F: \x0434\x0435\x0440\x0436\x0438\x0442\x0435 \x2014 \x043E\x0440\x0443\x0436\x0438\x0435 \x0441\x0442\x043E\x0438\x0442 \x043D\x0430 \x043C\x0435\x0441\x0442\x0435,",
                L"\x043F\x0435\x0440\x0435\x0434\x0432\x0438\x043D\x044C\x0442\x0435 \x0440\x0443\x043A\x0443 \x043F\x043E\x0434 \x043D\x0438\x043C \x0438 \x043E\x0442\x043F\x0443\x0441\x0442\x0438\x0442\x0435 \x2014 \x0445\x0432\x0430\x0442 \x0442\x0430\x043C",
                L"\x041E\x0440\x0430\x043D\x0436\x0435\x0432\x0430\x044F \x0442\x043E\x0447\x043A\x0430 \x2014 \x0433\x0434\x0435 \x0432\x0430\x0448\x0430 \x0440\x0443\x043A\x0430 \x0441\x0435\x0439\x0447\x0430\x0441, \x0431\x0435\x043B\x0430\x044F \x2014 \x0445\x0432\x0430\x0442",
                L"\x041B\x0435\x0432\x044B\x0439 \x0433\x0440\x0438\x043F \x0443 \x0437\x0435\x043B\x0451\x043D\x043E\x0433\x043E \x043A\x0443\x0431\x0438\x043A\x0430 \x2014 \x043F\x0435\x0440\x0435\x0434\x043D\x0438\x0439 \x0445\x0432\x0430\x0442",
                nullptr,
                nullptr,
                L"Y \x2014 \x0432\x0435\x0440\x043D\x0443\x0442\x044C \x043A\x0430\x043A \x0431\x044B\x043B\x043E, Menu+B \x2014 \x043E\x0442\x043C\x0435\x043D\x0430",
                L"A \x2014 \x0441\x043E\x0445\x0440\x0430\x043D\x0438\x0442\x044C \x0438 \x0432\x044B\x0439\x0442\x0438 (\x0431\x0435\x0437 A \x043D\x0438\x0447\x0435\x0433\x043E \x043D\x0435 \x0441\x043E\x0445\x0440\x0430\x043D\x0438\x0442\x0441\x044F)",
            };
            static const wchar_t* const en[] = {
                L"Right grip: hold \x2014 the gun stays where it is,",
                L"move your hand under it and let go \x2014 the grip is there",
                L"Orange dot \x2014 where your hand is now, white \x2014 the grip",
                L"Left grip at the green cube \x2014 the front grip",
                nullptr,
                nullptr,
                L"Y \x2014 back to how it was, Menu+B \x2014 cancel",
                L"A \x2014 save and exit (nothing is saved without A)",
            };
            static const COLORREF col[] = { RGB(255, 214, 150), RGB(245, 245, 245), RGB(255, 170, 90), RGB(140, 235, 160),
                                            RGB(255, 240, 90), RGB(130, 175, 255), RGB(150, 222, 245), RGB(255, 214, 150) };
            const bool rot = g_calib.rotate;   // (B, the stick click: the lines redrawn as they change - HintPanelRedraw)
            for (int i = 0; i < 8; i++) {
                SetTextColor(dc, i == 5 && g_calib.aimMode ? RGB(255, 120, 100) : col[i]);
                RECT rl = { 22, y, (LONG)kSetW - 22, y + 26 };
                const wchar_t* line = i == 5 ? (g_calib.aimMode ?
                    Tr(L"\x0421\x0442\x0438\x043A\x0438 \x2014 \x041F\x0420\x0418\x0426\x0415\x041B (\x043A\x0440\x0430\x0441\x043D\x0430\x044F \x043B\x0438\x043D\x0438\x044F), \x043A\x043B\x0438\x043A \x2014 \x043E\x0440\x0443\x0436\x0438\x0435", L"Sticks \x2014 the AIM (the red line), click \x2014 the gun") :
                    Tr(L"\x0421\x0442\x0438\x043A\x0438 \x2014 \x043F\x043E\x0432\x043E\x0440\x043E\x0442 \x043E\x0440\x0443\x0436\x0438\x044F; \x043A\x043B\x0438\x043A \x043F\x0440\x0430\x0432\x043E\x0433\x043E \x2014 \x043F\x0440\x0438\x0446\x0435\x043B", L"Sticks \x2014 turn the gun; right stick click \x2014 the aim")) :
                    i == 4 ? Tr(rot ? L"B \x2014 \x043F\x043E\x0432\x043E\x0440\x043E\x0442 \x0440\x0443\x043A\x0438 \x0442\x043E\x0436\x0435: \x0412\x041A\x041B" : L"B \x2014 \x043F\x043E\x0432\x043E\x0440\x043E\x0442 \x0440\x0443\x043A\x0438 \x0442\x043E\x0436\x0435: \x0412\x042B\x041A\x041B (\x0442\x043E\x043B\x044C\x043A\x043E \x0441\x0434\x0432\x0438\x0433)", rot ? L"B \x2014 the hand's turn too: ON" : L"B \x2014 the hand's turn too: OFF (shift only)") : Tr(ru[i], en[i]);
                DrawTextW(dc, line, -1, &rl, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                y += kMenuRowH;
            }
        }
        for (int i = m.first; !mode && i < m.first + kMenuRows && i < kSettingCount; i++) {
            const SettingItem& it = kSettings[i];
            RECT rr = { 12, y - 2, (LONG)kSetW - 14, y + kMenuRowH - 3 };
            bool sel = i == m.sel, hot = i == m.hover;
            if (sel || hot) {
                HBRUSH hb = CreateSolidBrush(sel ? RGB(255, 147, 51) : RGB(30, 70, 86));
                FillRect(dc, &rr, hb);
                DeleteObject(hb);
            }
            SetTextColor(dc, sel ? RGB(26, 16, 6) : !it.sec ? RGB(255, 214, 150) : RGB(150, 222, 245));
            RECT rl = { 22, y, kMenuValueX, y + 26 };
            DrawTextW(dc, Tr(it.label, it.en), -1, &rl, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            wchar_t v[32] = L"\x25B8";   // an action
            if (!wcscmp(it.key, L"@lang")) wcscpy_s(v, g_cfg.english ? L"English" : L"\x0420\x0443\x0441\x0441\x043A\x0438\x0439");
            else if (IsSwitch(it)) wcscpy_s(v, m.value[i] > 0.5f ? Tr(L"\x0412\x041A\x041B", L"ON") : Tr(L"\x0412\x042B\x041A\x041B", L"OFF"));
            else if (it.sec) swprintf_s(v, it.step >= 1.0f ? L"\x25C2  %.0f  \x25B8" : L"\x25C2  %.2f  \x25B8", m.value[i]);
            RECT rv = { kMenuValueX, y, (LONG)kSetW - 22, y + 26 };
            DrawTextW(dc, v, -1, &rv, DT_CENTER | DT_SINGLELINE);
            y += kMenuRowH;
        }
        if (!mode && kSettingCount > kMenuRows) {   // scroll bar
            int h = kMenuRows * kMenuRowH, top = kMenuTop + h * m.first / kSettingCount, len = h * kMenuRows / kSettingCount;
            RECT sb = { (LONG)kSetW - 11, top, (LONG)kSetW - 6, top + len };
            HBRUSH hb = CreateSolidBrush(RGB(64, 186, 222));
            FillRect(dc, &sb, hb);
            DeleteObject(hb);
        }
        y = kMenuTop + kMenuRows * kMenuRowH + 12;
        SetTextColor(dc, RGB(110, 170, 190));
        RECT rh = { 18, y, (LONG)kSetW - 18, y + 28 };
        if (!mode && m.note) {   // an action's result, over the first help line
            SetTextColor(dc, RGB(255, 214, 150));
            DrawTextW(dc, Tr(m.note, m.noteEn), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            SetTextColor(dc, RGB(110, 170, 190));
        } else if (!mode) DrawTextW(dc, Tr(L"\x041B\x0443\x0447 \x043F\x0440\x0430\x0432\x043E\x0439 \x0440\x0443\x043A\x0438 + \x043A\x0443\x0440\x043E\x043A, \x0438\x043B\x0438 \x043B\x0435\x0432\x044B\x0439 \x0441\x0442\x0438\x043A \x0438 A; \x043F\x0440\x0430\x0432\x044B\x0439 \x0441\x0442\x0438\x043A \x2014 \x043F\x0440\x043E\x043A\x0440\x0443\x0442\x043A\x0430", L"Right hand ray + trigger, or left stick and A; right stick \x2014 scroll"), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
        rh.top += 30; rh.bottom += 30;
        if (!mode) DrawTextW(dc, Tr(L"\x041C\x0435\x043D\x044E \x2014 \x0437\x0430\x043A\x0440\x044B\x0442\x044C. \x0421\x043E\x0445\x0440\x0430\x043D\x044F\x0435\x0442\x0441\x044F \x0432 tfocvr.ini \x0441\x0440\x0430\x0437\x0443", L"Menu \x2014 close. Saved to tfocvr.ini at once"), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (!mode && m.ptr) {   // the ray's dot
            int cx = (int)(m.u * kSetW), cy = (int)(m.v * kSetH);
            HBRUSH hb = CreateSolidBrush(RGB(255, 255, 255));
            HGDIOBJ ob = SelectObject(dc, hb);
            HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
            Ellipse(dc, cx - 6, cy - 6, cx + 7, cy + 7);
            SelectObject(dc, op);
            SelectObject(dc, ob);
            DeleteObject(hb);
        }
        GdiFlush();
        const uint32_t* src = (const uint32_t*)bits;
        bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        px.assign(kSetW * kSetH, 0);
        const float a = 0.92f;   // premultiplied, slightly see-through
        for (UINT i = 0; i < kSetW * kSetH; i++) {
            uint32_t c = src[i], b = (uint32_t)((c & 0xFF) * a), g = (uint32_t)(((c >> 8) & 0xFF) * a), r = (uint32_t)(((c >> 16) & 0xFF) * a);
            px[i] = (rgba ? (r | (g << 8) | (b << 16)) : (b | (g << 8) | (r << 16))) | ((uint32_t)(255 * a) << 24);
        }
        SelectObject(dc, oldFont); DeleteObject(title); DeleteObject(body);
        SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
        m.dirty = false;
        m.drawn = mode;
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_setChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_setChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(g_setChain.images[idx].texture, 0, nullptr, px.data(), kSetW * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_setChain.sc, &ri);
    return true;
}

static bool BuildSettings(XrCompositionLayerQuad& q)
{
    if (!g_calib.active && !g_seatCal.active) g_set.hint = false;
    bool hint = !g_set.open && g_set.hint;
    if ((!g_set.open && !hint) || !DrawSettings()) return false;
    const int h = hint ? kMenuTop + 8 * kMenuRowH + 8 : (int)kSetH;   // (the instructions: only the top of the picture)
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_setChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kSetW, h } };
    q.pose = g_set.panel;
    q.size = { kSetW / 1000.0f, h / 1000.0f };
    return true;
}

// debug: a watchdog that logs the game thread's stack when a frame takes far too long (finds what freezes it)
static volatile LONGLONG g_wdLast;
static volatile DWORD g_wdThread;
static void WdModule(uintptr_t a, char* out, int n)
{
    HMODULE m = nullptr;
    wchar_t path[MAX_PATH];
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m)
        && GetModuleFileNameW(m, path, MAX_PATH)) {
        const wchar_t* f = wcsrchr(path, 92);
        sprintf_s(out, n, "%ls+%X", f ? f + 1 : path, (unsigned)(a - (uintptr_t)m));
    } else out[0] = 0;
}
static DWORD WINAPI WatchdogThread(LPVOID)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    LONGLONG sampledFor = 0;
    int samples = 0, logs = 0;
    for (;;) {
        Sleep(15);
        LONGLONG last = g_wdLast;
        DWORD tid = g_wdThread;
        if (!last || !tid || logs > 60) continue;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        double ms = (now.QuadPart - last) * 1000.0 / f.QuadPart;
        if (last != sampledFor) samples = 0;
        if (ms < 70 || ms > 3000 || samples >= 3 || (samples && ms < 70 + samples * 50)) continue;
        sampledFor = last;
        samples++;
        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
        if (!th) continue;
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL;
        static uint32_t stack[4096];
        SIZE_T got = 0;
        if (SuspendThread(th) != (DWORD)-1) {
            if (GetThreadContext(th, &c))
                ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(uintptr_t)c.Esp, stack, sizeof stack, &got);
            ResumeThread(th);
        }
        CloseHandle(th);
        char buf[1400], mod[160];
        WdModule(c.Eip, mod, sizeof mod);
        int len = sprintf_s(buf, "watchdog: frame stalled %.0f ms, game thread at %s:", ms, mod[0] ? mod : "?");
        int k = 0;
        for (size_t i = 0; i < got / 4 && k < 22 && len < 1250; i++) {
            uint32_t v = stack[i];
            if (v < 0x400000) continue;
            WdModule(v, mod, sizeof mod);
            if (!mod[0]) continue;
            const uint8_t* code = (const uint8_t*)v;
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery(code - 6, &mi, sizeof mi) || !(mi.Protect & 0xF0)) continue;   // executable only
            if (!(code[-5] == 0xE8 || (code[-6] == 0xFF && (code[-5] & 0x38) == 0x10) || (code[-2] == 0xFF && (code[-1] & 0x38) == 0x10)
                  || (code[-3] == 0xFF && (code[-2] & 0x38) == 0x10))) continue;   // after a call
            len += sprintf_s(buf + len, sizeof buf - len, " %s", mod);
            k++;
        }
        Log("%s", buf);
        logs++;
    }
}

static void PresentFrame(ID3D11Texture2D* bb)
{
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        g_wdLast = t.QuadPart;
        if (!g_wdThread) {
            g_wdThread = GetCurrentThreadId();
            CreateThread(nullptr, 0, WatchdogThread, nullptr, 0, nullptr);
        }
    }
    int drawEye = g_drawEye;
    if (drawEye >= 0) {
        StorePairEye(bb, drawEye);
        if (drawEye == 0) return;   // the right eye's present submits the pair (one headset frame per game tick)
    }
    XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
    XrFrameState fs = { XR_TYPE_FRAME_STATE };
    if (XR_FAILED(xrWaitFrame(xr.session, &wi, &fs))) return;
    g_lastDisplayTime = fs.predictedDisplayTime;
    g_displayPeriod = fs.predictedDisplayPeriod;
    {   // hitch log: a frame far longer than the usual ones
        static LARGE_INTEGER last, freq;
        static double avg = 11.0;
        static int hitches;
        static DWORD hitchLogAt;
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        if (last.QuadPart) {
            double ms = (t.QuadPart - last.QuadPart) * 1000.0 / freq.QuadPart;
            if (ms > avg * 2.5 && ms > avg + 12 && ms < 3000) {
                hitches++;
                if (hitches < 200 || GetTickCount() - hitchLogAt > 5000) { hitchLogAt = GetTickCount(); Log("frame: hitch %.0f ms (usual %.1f ms)", ms, avg); }
            } else if (ms < 200) avg += (ms - avg) * 0.02;
        }
        last = t;
    }
    static bool fovSaved;
    if (!fovSaved && fs.shouldRender) fovSaved = SaveHeadsetFov(fs.predictedDisplayTime);
    XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };
    xrBeginFrame(xr.session, &bi);

    bool stereo = StereoActive();
    if (!stereo) {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        g_pending.clear();
        g_eyeHave[0] = g_eyeHave[1] = false;
    } else if (fs.shouldRender && drawEye < 0) {
        TakeEyeImage(bb);
    }
    if (stereo && g_eyeHave[0] && g_eyeHave[1]) {
        XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        proj.space = xr.localSpace;
        proj.viewCount = 2;
        proj.views = g_eyeViews;
        const XrCompositionLayerBaseHeader* layers[40] = { (const XrCompositionLayerBaseHeader*)&proj };
        uint32_t count = 1;
        XrCompositionLayerQuad hud;
        XrPosef head = g_eyeViews[0].pose;   // (between the eyes, the left eye's turn)
        head.position.x = (head.position.x + g_eyeViews[1].pose.position.x) * 0.5f;
        head.position.y = (head.position.y + g_eyeViews[1].pose.position.y) * 0.5f;
        head.position.z = (head.position.z + g_eyeViews[1].pose.position.z) * 0.5f;
        // a menu pausing the game (camera.cpp: the world held in stereo): only the menu's panel - nothing of play
        bool held = CameraHeldPair();
        if ((held && BuildStoreScreen(hud)) || BuildHud(head, hud)) layers[count++] = (const XrCompositionLayerBaseHeader*)&hud;
        const uint32_t marksFrom = count;   // (the marks: the first left out over the runtime's layer limit)
        XrCompositionLayerQuad pullMark;
        if (!held && BuildPullMark(head, pullMark)) layers[count++] = (const XrCompositionLayerBaseHeader*)&pullMark;
        XrCompositionLayerQuad gripMarks[8];
        for (int i = 0, k = held ? 0 : BuildGripMarks(head, gripMarks, 8); i < k; i++) layers[count++] = (const XrCompositionLayerBaseHeader*)&gripMarks[i];
        XrCompositionLayerQuad plantMarks[3];
        for (int i = 0, k = held ? 0 : BuildPlantMarks(head, plantMarks, 3); i < k; i++) layers[count++] = (const XrCompositionLayerBaseHeader*)&plantMarks[i];
        XrCompositionLayerQuad equipmentMarks[kTechMarks];
        for (int i = 0, k = held ? 0 : BuildEquipmentMarks(head, fs.predictedDisplayTime, equipmentMarks); i < k; i++) layers[count++] = (const XrCompositionLayerBaseHeader*)&equipmentMarks[i];
        XrCompositionLayerQuad turretGrips[2];
        for (int i = 0, k = held ? 0 : BuildTurretGrips(head, turretGrips, 2); i < k; i++) layers[count++] = (const XrCompositionLayerBaseHeader*)&turretGrips[i];
        XrCompositionLayerQuad boostArrow[4];
        for (int i = 0, k = held ? 0 : BuildBoostArrow(fs.predictedDisplayTime, boostArrow); i < k; ++i) layers[count++] = (const XrCompositionLayerBaseHeader*)&boostArrow[i];
        const uint32_t marksTo = count;
        XrCompositionLayerQuad wheel;
        XrCompositionLayerQuad reticle;
        if (!held && BuildReticle(reticle)) layers[count++] = (const XrCompositionLayerBaseHeader*)&reticle;
        XrCompositionLayerQuad scope;
        if (!held && BuildScope(head, scope)) layers[count++] = (const XrCompositionLayerBaseHeader*)&scope;
        if (!held && BuildWheel(wheel)) layers[count++] = (const XrCompositionLayerBaseHeader*)&wheel;
        XrCompositionLayerQuad settings;
        if (BuildSettings(settings)) layers[count++] = (const XrCompositionLayerBaseHeader*)&settings;
        if (g_maxLayers && count > g_maxLayers) {   // over the runtime's limit: the last marks left out (the panels kept)
            const uint32_t drop = std::min(count - g_maxLayers, marksTo - marksFrom);
            memmove(&layers[marksTo - drop], &layers[marksTo], (count - marksTo) * sizeof(layers[0]));
            count -= drop;
            static DWORD said;
            if (GetTickCount() - said > 5000) { said = GetTickCount(); Log("vr: %u marks left out (the runtime takes %u layers at most)", drop, g_maxLayers); }
        }
        XrFrameEndInfo ei = { XR_TYPE_FRAME_END_INFO };
        ei.displayTime = fs.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        ei.layerCount = fs.shouldRender ? count : 0;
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

static void ClearStereoImages()
{
    std::lock_guard<std::mutex> lock(g_stereoMutex);
    g_pending.clear();
    g_eyeHave[0] = g_eyeHave[1] = false;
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
    DXGI_SWAP_CHAIN_DESC desc = {};
    static bool wasMinimized;
    bool minimized = SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow && IsIconic(desc.OutputWindow);
    if (minimized != wasMinimized) ClearStereoImages();
    wasMinimized = minimized;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return;
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    if (bd.Height) g_aspect = (float)bd.Width / (float)bd.Height;
    ID3D11ShaderResourceView* hud = HudEndFrame(bd.Width, bd.Height);
    if (g_drawEye != 0) {   // (drawn in the right eye's drawing of a pair)
        ID3D11ShaderResourceView* subs = HudSubtitleLayer();
        g_hudHasImage = (hud || subs) && CopyHud(hud, subs);
        UpdateGameReticle(HudReticleLayer());
    }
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
    static IDXGISwapChain* s_lastSc;
    static UINT s_lastW, s_lastH;
    {   // the back buffer's size (the game may resize it or make a new swapchain)
        DXGI_SWAP_CHAIN_DESC d = {};
        sc->GetDesc(&d);
        if (n > 1 && (sc != s_lastSc || d.BufferDesc.Width != s_lastW || d.BufferDesc.Height != s_lastH))
            Log("vr: Present on swapchain %p: %ux%u (was %p %ux%u)", sc, d.BufferDesc.Width, d.BufferDesc.Height, s_lastSc, s_lastW, s_lastH);
        s_lastSc = sc; s_lastW = d.BufferDesc.Width; s_lastH = d.BufferDesc.Height;
    }
    if (n == 1) {
        DXGI_SWAP_CHAIN_DESC d = {};
        sc->GetDesc(&d);
        Log("vr: first Present on swapchain %p: %ux%u format %d windowed %d swapeffect %d", sc, d.BufferDesc.Width,
            d.BufferDesc.Height, (int)d.BufferDesc.Format, d.Windowed, d.SwapEffect);
    }
    {   // frame rate, to check the pacing (the game's cap must stay; the headset only paces downwards)
        static DWORD t0 = GetTickCount();
        static long n0 = 0, d0 = 0;
        extern volatile long g_viewportDraws;
        DWORD now = GetTickCount();
        if (now - t0 >= 10000) {
            long d = g_viewportDraws;
            Log("fps: %.1f presents, %.1f game frames (xr running %d)", (n - n0) * 1000.0f / (now - t0),
                (d - d0) * 1000.0f / (now - t0), xr.running);
            t0 = now;
            n0 = n;
            d0 = d;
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

// The game resizes its back buffer when a level starts (to the resolution of its own settings, e.g. 1680x1050):
// with VR the back buffer stays at the render size (the eyes' square images).
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static PFN_ResizeBuffers g_origResizeBuffers;
static HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    UINT fw = w, fh = h;
    if (g_cfg.vrEnabled && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0) { fw = g_cfg.renderWidth; fh = g_cfg.renderHeight; }
    HRESULT hr = g_origResizeBuffers(sc, count, fw, fh, fmt, flags);
    Log("vr: ResizeBuffers %ux%u%s -> %08X", w, h, fw != w || fh != h ? " (kept at the render size)" : "", (unsigned)hr);
    return hr;
}

// ... and a new swapchain when a level starts: created at the render size as well.
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateSwapChain)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
static PFN_CreateSwapChain g_origCreateSwapChain;
static HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
{
    DXGI_SWAP_CHAIN_DESC d;
    if (desc) {
        d = *desc;
        UINT w = d.BufferDesc.Width, h = d.BufferDesc.Height;
        if (g_cfg.vrEnabled && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0 && w > 64 && h > 64) {   // (not its 1x1 one)
            d.BufferDesc.Width = g_cfg.renderWidth;
            d.BufferDesc.Height = g_cfg.renderHeight;
        }
        Log("vr: CreateSwapChain %ux%u windowed %d%s", w, h, d.Windowed,
            w != d.BufferDesc.Width || h != d.BufferDesc.Height ? " (made at the render size)" : "");
        desc = &d;
    }
    return g_origCreateSwapChain(f, dev, desc, out);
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
    void* resize = vt[13];
    void* present1 = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1))) {
        present1 = (*(void***)sc1)[22];
        sc1->Release();
    }
    void* createSc = nullptr;
    {
        IDXGIDevice* dxgiDev = nullptr;
        IDXGIAdapter* ad = nullptr;
        IDXGIFactory* fac = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&ad)) &&
            SUCCEEDED(ad->GetParent(__uuidof(IDXGIFactory), (void**)&fac)))
            createSc = (*(void***)fac)[10];
        if (fac) fac->Release();
        if (ad) ad->Release();
        if (dxgiDev) dxgiDev->Release();
    }
    sc->Release(); ctx->Release(); dev->Release();
    DestroyWindow(hwnd);

    MH_Initialize();
    bool ok = MH_CreateHook(present, (void*)HookPresent, (void**)&g_origPresent) == MH_OK;
    if (!createSc || MH_CreateHook(createSc, (void*)HookCreateSwapChain, (void**)&g_origCreateSwapChain) != MH_OK)
        Log("vr: CreateSwapChain hook FAILED");
    if (MH_CreateHook(resize, (void*)HookResizeBuffers, (void**)&g_origResizeBuffers) != MH_OK) Log("vr: ResizeBuffers hook FAILED");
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
