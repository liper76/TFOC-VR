// VR output (OpenXR, D3D11): theater screen (menus) and alternate-eye stereo (camera.cpp).
// The game renders D3D9 -> dgVoodoo2 -> D3D11; we hook the final IDXGISwapChain::Present, copy the back buffer
// into an OpenXR swapchain and show it as a flat screen in front of the player (a quad layer).
// Ported from the War for Cybertron mod (TWFC-VR, _vrmod\src\vr.cpp), with its VR controller input (an Xbox pad).
//
// Frame pacing: while the session runs, Present is called with sync interval 0 and xrWaitFrame paces the game.
// The game's own frame cap stays on - removing it breaks vehicles in this game.
#include "common.h"
#include "progression.h"
#include "vrkeyboard.h"
#include "voice.h"
#include "textchat.h"
#include "menuroom.h"
#include "net.h"
#include "serverbrowser.h"
#include "bossmode.h"
#include "customchar.h"
#include "wristhud.h"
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
#include <exception>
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
cbuffer C : register(b0) {
    float linearize; float hud; float pad0; float scope;
    float4 uvRect;
    float4 bezelRect;
    float bezelOn; float _bpad0; float _bpad1; float _bpad2;
};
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
    // (hud 2: hud.cpp blends the layers' alpha on its own, so it is the coverage as it is)
    if (hud > 1.5) a = saturate(max(s.a, max(c.r, max(c.g, c.b))));
    else if (hud > 0.5) a = saturate(max(sqrt(saturate(s.a)), max(c.r, max(c.g, c.b))));
    // Screen border overlay disabled per user preference (screen floats cleanly without border)
    if (false && bezelOn > 0.5) {
        float2 bsz = max(bezelRect.zw - bezelRect.xy, float2(0.05, 0.05));
        float2 buv = (uv - bezelRect.xy) / bsz;
        if (buv.x >= 0.0 && buv.x <= 1.0 && buv.y >= 0.0 && buv.y <= 1.0) {
            float dx = min(buv.x, 1.0 - buv.x);
            float dy = min(buv.y, 1.0 - buv.y) * (bsz.y / bsz.x);
            float edge = min(dx, dy);
            float maxCorner = max(dx, dy);
            if (edge < 0.0022) {
                bool isCorner = maxCorner < 0.048;
                float3 bcol = isCorner ? float3(1.0, 0.60, 0.14) : float3(0.16, 0.78, 1.0);
                c = bcol;
                a = 0.94;
            } else if (edge < 0.0042) {
                c = lerp(c, float3(0.02, 0.05, 0.08), 0.75);
                a = max(a, 0.72);
            }
        }
    }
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
    [loop] for (uint y = (h * 7) / 10; y < h; y += 4)
        [loop] for (uint x = x0; x < x1; x += 2) {
            float4 s = src.Load(int3(x, y, 0));
            m = max(m, max(s.a, max(s.r, max(s.g, s.b))));
        }
    return m.xxxx;
}
)";

bool HudTrueAlpha();   // hud.cpp: the HUD layers' alpha is their coverage (not a*a)

struct Blitter {
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11PixelShader* psExtent = nullptr;   // the subtitles' fit (PSExtent)
    ID3D11SamplerState* smp = nullptr;
    ID3D11Buffer* cb = nullptr;   // 64 bytes: {linearize, hud, circular, scope, uvRect, bezelRect, bezelOn, pad}
    ID3D11BlendState* over = nullptr;   // premultiplied "over" (ONE, INV_SRC_ALPHA)
    ID3D11DeviceContext* dc = nullptr;

    void Reset()
    {
        SafeRelease(dc); SafeRelease(over); SafeRelease(cb);
        SafeRelease(smp); SafeRelease(psExtent); SafeRelease(ps); SafeRelease(vs);
    }

    bool Init(ID3D11Device* dev)
    {
        Reset();
        HMODULE dcMod = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = dcMod ? (pD3DCompile)GetProcAddress(dcMod, "D3DCompile") : nullptr;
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
        D3D11_BUFFER_DESC bd = { 64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        dev->CreateBuffer(&bd, nullptr, &cb);
        D3D11_BLEND_DESC bl = {};
        D3D11_RENDER_TARGET_BLEND_DESC& rb = bl.RenderTarget[0];
        rb.BlendEnable = TRUE;
        rb.SrcBlend = rb.SrcBlendAlpha = D3D11_BLEND_ONE;
        rb.DestBlend = rb.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rb.BlendOp = rb.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rb.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev->CreateBlendState(&bl, &over);
        dev->CreateDeferredContext(0, &dc);
        return vs && ps && smp && cb && over && dc;
    }

    // Draws on a reusable deferred context so the game's immediate-context state is untouched.
    void Draw(ID3D11Device* /*dev*/, ID3D11DeviceContext* imm, ID3D11ShaderResourceView* srv, ID3D11RenderTargetView* rtv,
              UINT w, UINT h, bool linearize, bool hud = false, const D3D11_VIEWPORT* at = nullptr, bool blendOver = false,
              bool clearFirst = false, ID3D11PixelShader* psOther = nullptr, bool circular = false, const float* scopeRect = nullptr,
              const float* bezelRect = nullptr)
    {
        if (!dc || !imm) return;
        float consts[16] = {
            linearize ? 1.0f : 0.0f, hud ? (HudTrueAlpha() ? 2.0f : 1.0f) : 0.0f, circular ? 1.0f : 0.0f, scopeRect ? 1.0f : 0.0f,
            0, 0, 1, 1,
            0, 0, 1, 1,
            bezelRect ? 1.0f : 0.0f, 0, 0, 0
        };
        if (scopeRect) for (int i = 0; i < 4; i++) consts[4 + i] = scopeRect[i];
        if (bezelRect) for (int i = 0; i < 4; i++) consts[8 + i] = bezelRect[i];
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
    XrSpace stageSpace = XR_NULL_HANDLE;
    int64_t format = 0;
    bool linearize = false;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    bool failed = false;
    bool hasCylinder = false;
    ID3D11Device* device = nullptr;
    Blitter blit;
};
static XR xr;
static bool g_retryLater;   // runtime or headset not available yet: try again in a few seconds
static std::atomic<float> g_aspect{ 16.0f / 9.0f };

static XrResult CreateXrInstance()
{
    if (xr.instance) return XR_SUCCESS;
    bool hasCyl = false;
    uint32_t extN = 0;
    if (XR_SUCCEEDED(xrEnumerateInstanceExtensionProperties(nullptr, 0, &extN, nullptr)) && extN > 0) {
        std::vector<XrExtensionProperties> props(extN, { XR_TYPE_EXTENSION_PROPERTIES });
        if (XR_SUCCEEDED(xrEnumerateInstanceExtensionProperties(nullptr, extN, &extN, props.data()))) {
            for (const auto& ep : props) {
                if (!strcmp(ep.extensionName, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME)) {
                    hasCyl = true;
                    break;
                }
            }
        }
    }
    const char* exts[2] = { XR_KHR_D3D11_ENABLE_EXTENSION_NAME, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME };
    XrInstanceCreateInfo ici = { XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy_s(ici.applicationInfo.applicationName, "TFOC VR");
    strcpy_s(ici.applicationInfo.engineName, "UnrealEngine3");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = hasCyl ? 2u : 1u;
    ici.enabledExtensionNames = exts;
    XrResult r = xrCreateInstance(&ici, &xr.instance);
    if (XR_FAILED(r) && hasCyl) {
        hasCyl = false;
        ici.enabledExtensionCount = 1;
        r = xrCreateInstance(&ici, &xr.instance);
    }
    if (XR_FAILED(r)) {
        xr.instance = XR_NULL_HANDLE;
        return r;
    }
    xr.hasCylinder = hasCyl;
    XrInstanceProperties ip = { XR_TYPE_INSTANCE_PROPERTIES };
    xrGetInstanceProperties(xr.instance, &ip);
    Log("vr: runtime %s %u.%u.%u (cylinder %s)", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
        XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion), xr.hasCylinder ? "on" : "quad-fallback");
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
    SuggestBindings("/interaction_profiles/htc/vive_controller", {
        { xr.stick[0], "/user/hand/left/input/trackpad" }, { xr.stick[1], "/user/hand/right/input/trackpad" },
        { xr.trigger[0], "/user/hand/left/input/trigger/value" }, { xr.trigger[1], "/user/hand/right/input/trigger/value" },
        { xr.grip[0], "/user/hand/left/input/squeeze/click" }, { xr.grip[1], "/user/hand/right/input/squeeze/click" },
        { xr.btn[kA], "/user/hand/right/input/trackpad/click" }, { xr.btn[kB], "/user/hand/right/input/menu/click" },
        { xr.btn[kX], "/user/hand/left/input/trackpad/click" }, { xr.btn[kY], "/user/hand/left/input/menu/click" },
        { xr.btn[kLClick], "/user/hand/left/input/trackpad/click" }, { xr.btn[kRClick], "/user/hand/right/input/trackpad/click" },
        { xr.btn[kMenu], "/user/hand/left/input/menu/click" },
        { xr.thumbTouch[0], "/user/hand/left/input/trackpad/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/trackpad/touch" },
        { xr.aimPose[0], "/user/hand/left/input/aim/pose" }, { xr.aimPose[1], "/user/hand/right/input/aim/pose" },
        { xr.gripPose[0], "/user/hand/left/input/grip/pose" }, { xr.gripPose[1], "/user/hand/right/input/grip/pose" },
        { xr.haptic, "/user/hand/left/output/haptic" }, { xr.haptic, "/user/hand/right/output/haptic" },
    });
    SuggestBindings("/interaction_profiles/microsoft/motion_controller", {
        { xr.stick[0], "/user/hand/left/input/thumbstick" }, { xr.stick[1], "/user/hand/right/input/thumbstick" },
        { xr.trigger[0], "/user/hand/left/input/trigger/value" }, { xr.trigger[1], "/user/hand/right/input/trigger/value" },
        { xr.grip[0], "/user/hand/left/input/squeeze/click" }, { xr.grip[1], "/user/hand/right/input/squeeze/click" },
        { xr.btn[kA], "/user/hand/right/input/trackpad/click" }, { xr.btn[kB], "/user/hand/right/input/menu/click" },
        { xr.btn[kX], "/user/hand/left/input/trackpad/click" }, { xr.btn[kY], "/user/hand/left/input/menu/click" },
        { xr.btn[kLClick], "/user/hand/left/input/thumbstick/click" }, { xr.btn[kRClick], "/user/hand/right/input/thumbstick/click" },
        { xr.btn[kMenu], "/user/hand/left/input/menu/click" },
        { xr.thumbTouch[0], "/user/hand/left/input/trackpad/touch" }, { xr.thumbTouch[1], "/user/hand/right/input/trackpad/touch" },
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
// (registry.cpp, d3d9modes.cpp, focus.cpp). With RenderScale > 0, VREnsureRuntimeRenderSize() queries the active
// OpenXR runtime out-of-process via tfocvr_xrprobe.exe (so OpenXR runtime DLLs stay out of TFOC.exe until first
// Present) for recommendedImageRectWidth x Height (and max limits) and scales 1:1 by RenderScale (clamped with aspect
// preserved to [640 .. min(maxImg, maxCap)], where MaxRenderSize defaults to 2560 for 32-bit D3D9/VA safety and 0 is
// a manual ceiling up to 4096). If the probe fails, it falls back to tfocvr_headset.txt (skipping MockXR) or ini.

static void SafeHeadsetName(char* name)
{
    for (char* c = name; *c; c++)
        if (*c == '\t' || *c == '\r' || *c == '\n') *c = ' ';
    if (!*name) strcpy_s(name, XR_MAX_SYSTEM_NAME_SIZE, "headset");
}

static char g_vrSystemName[XR_MAX_SYSTEM_NAME_SIZE] = "";
static volatile long g_vrCtrlKind = kVRCtrlQuest;
static volatile long g_vrDebugCtrlKind = -1;

const char* VRControllerTypeName(VRControllerKind k)
{
    switch (k) {
    case kVRCtrlQuest: return "quest";
    case kVRCtrlIndex: return "index";
    case kVRCtrlVive:  return "vive";
    case kVRCtrlPico:  return "pico";
    case kVRCtrlWmr:   return "wmr";
    default:           return "quest";
    }
}

VRControllerKind VRControllerType()
{
    long dbg = g_vrDebugCtrlKind;
    if (dbg >= 0 && dbg < kVRCtrlCount) return (VRControllerKind)dbg;
    long cur = g_vrCtrlKind;
    if (cur >= 0 && cur < kVRCtrlCount) return (VRControllerKind)cur;
    return kVRCtrlQuest;
}

void VRSetDebugControllerType(int k)
{
    if (k < 0 || k >= kVRCtrlCount) {
        g_vrDebugCtrlKind = -1;
        Log("vr: controller type override cleared (auto=%s)", VRControllerTypeName((VRControllerKind)g_vrCtrlKind));
    } else {
        g_vrDebugCtrlKind = k;
        Log("vr: controller type override = %s", VRControllerTypeName((VRControllerKind)k));
    }
}

static void UpdateControllerKind()
{
    if (!xr.instance || !xr.session) return;
    char prof[256] = "";
    PFN_xrGetCurrentInteractionProfile pGetProf = nullptr;
    PFN_xrPathToString pPathToStr = nullptr;
    if (XR_SUCCEEDED(xrGetInstanceProcAddr(xr.instance, "xrGetCurrentInteractionProfile", (PFN_xrVoidFunction*)&pGetProf)) &&
        pGetProf &&
        XR_SUCCEEDED(xrGetInstanceProcAddr(xr.instance, "xrPathToString", (PFN_xrVoidFunction*)&pPathToStr)) &&
        pPathToStr) {
        for (int h = 1; h >= 0; h--) {
            if (xr.hand[h] == XR_NULL_PATH) continue;
            XrInteractionProfileState st = { XR_TYPE_INTERACTION_PROFILE_STATE };
            if (XR_SUCCEEDED(pGetProf(xr.session, xr.hand[h], &st)) &&
                st.interactionProfile != XR_NULL_PATH) {
                uint32_t outLen = 0;
                if (XR_SUCCEEDED(pPathToStr(xr.instance, st.interactionProfile, sizeof(prof), &outLen, prof)) && prof[0])
                    break;
            }
        }
    }
    auto containsCI = [](const char* hay, const char* needle) -> bool {
        if (!hay || !needle || !*needle) return false;
        size_t nlen = strlen(needle);
        for (const char* p = hay; *p; p++) {
            if (_strnicmp(p, needle, nlen) == 0) return true;
        }
        return false;
    };
    VRControllerKind detected = kVRCtrlQuest;
    if (containsCI(prof, "index"))          detected = kVRCtrlIndex;
    else if (containsCI(prof, "vive"))      detected = kVRCtrlVive;
    else if (containsCI(prof, "pico") || containsCI(prof, "bytedance")) detected = kVRCtrlPico;
    else if (containsCI(prof, "microsoft") || containsCI(prof, "hp/mixed_reality")) detected = kVRCtrlWmr;
    else if (containsCI(g_vrSystemName, "pico")) detected = kVRCtrlPico;
    else if (containsCI(g_vrSystemName, "index")) detected = kVRCtrlIndex;
    else if (containsCI(g_vrSystemName, "vive"))  detected = kVRCtrlVive;
    else if (containsCI(g_vrSystemName, "mixed reality") || containsCI(g_vrSystemName, "wmr") || containsCI(g_vrSystemName, "reverb"))
        detected = kVRCtrlWmr;

    if (g_vrCtrlKind != (long)detected || prof[0]) {
        g_vrCtrlKind = (long)detected;
        Log("vr: controller profile '%s' (system='%s') -> %s",
            prof[0] ? prof : "<none>", g_vrSystemName[0] ? g_vrSystemName : "<unknown>",
            VRControllerTypeName(detected));
    }
}

// The headset's name, recommended eye size, and optional max image rect (from the larger eye view).
static bool QueryHeadset(XrSystemId sys, char* name, int rec[2], int* maxImg = nullptr)
{
    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
    name[0] = 0;
    if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, sys, &sp))) {
        strcpy_s(name, XR_MAX_SYSTEM_NAME_SIZE, sp.systemName);
        strcpy_s(g_vrSystemName, XR_MAX_SYSTEM_NAME_SIZE, sp.systemName);
    }
    SafeHeadsetName(name);
    XrViewConfigurationView v[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    uint32_t n = 0;
    XrResult r = xrEnumerateViewConfigurationViews(xr.instance, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, v);
    if (XR_FAILED(r) || !n) return false;
    rec[0] = rec[1] = 0;
    if (maxImg) maxImg[0] = maxImg[1] = 0;
    for (uint32_t i = 0; i < n && i < 2; i++) {
        rec[0] = std::max(rec[0], (int)v[i].recommendedImageRectWidth);
        rec[1] = std::max(rec[1], (int)v[i].recommendedImageRectHeight);
        if (maxImg) {
            maxImg[0] = std::max(maxImg[0], (int)v[i].maxImageRectWidth);
            maxImg[1] = std::max(maxImg[1], (int)v[i].maxImageRectHeight);
        }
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

static int MaxRenderSide() { return g_cfg.maxRenderSize > 0 ? std::max(g_cfg.maxRenderSize, 640) : 4096; }

static int Round8(float v) { return (int)lroundf(v / 8.0f) * 8; }

// Follow runtime recW x recH 1:1 times RenderScale (default cap 2560 for 32-bit D3D9/VA safety; MaxRenderSize=0 -> 4096),
// rounded to 8 px and clamped with aspect preserved.
static void ComputeRenderSize(int recW, int recH, int maxImgW, int maxImgH, int& outW, int& outH)
{
    const int maxCap = MaxRenderSide();
    const int capW = std::max(640, (maxImgW > 0) ? std::min(maxImgW, maxCap) : maxCap);
    const int capH = std::max(640, (maxImgH > 0) ? std::min(maxImgH, maxCap) : maxCap);
    float rawW = (float)recW * g_cfg.renderScale;
    float rawH = (float)recH * g_cfg.renderScale;
    if (rawW > (float)capW || rawH > (float)capH) {
        const float k = std::min((float)capW / rawW, (float)capH / rawH);
        rawW *= k;
        rawH *= k;
    }
    if (rawW < 640.0f || rawH < 640.0f) {
        const float k = std::max(640.0f / std::max(rawW, 1.0f), 640.0f / std::max(rawH, 1.0f));
        rawW = std::min(rawW * k, (float)capW);
        rawH = std::min(rawH * k, (float)capH);
    }
    int w = Round8(rawW);
    int h = Round8(rawH);
    if (w > capW) w = (capW / 8) * 8;
    if (h > capH) h = (capH / 8) * 8;
    outW = std::max(w, 640);
    outH = std::max(h, 640);
}

static bool ApplyHeadsetFileRenderSize()
{
    HeadsetLine h;
    for (const std::string& l : ReadHeadsetFile()) {
        if (ParseHeadsetLine(l, h) && !StrContainsCI(h.name.c_str(), "MockXR")) {
            int w = 0, hgt = 0;
            ComputeRenderSize(h.rec[0], h.rec[1], 0, 0, w, hgt);
            g_cfg.renderWidth = w;
            g_cfg.renderHeight = hgt;
            g_aspect = (float)w / (float)hgt;
            Log("vr: render size %dx%d from tfocvr_headset.txt fallback (%s, recommended %dx%d, RenderScale %.2f, cap %d)",
                w, hgt, h.name.c_str(), h.rec[0], h.rec[1], g_cfg.renderScale, MaxRenderSide());
            return true;
        }
    }
    return false;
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
    int rec[2], maxImg[2];
    if (!QueryHeadset(xr.system, name, rec, maxImg)) return true;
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
    int wantW = g_cfg.renderWidth, wantH = g_cfg.renderHeight;
    if (g_cfg.renderScale > 0.0f) ComputeRenderSize(rec[0], rec[1], maxImg[0], maxImg[1], wantW, wantH);
    Log("vr: headset %s: %dx%d per eye recommended (max %dx%d); the game renders %dx%d, at RenderScale %.2f target is %dx%d",
        name, rec[0], rec[1], maxImg[0], maxImg[1], g_cfg.renderWidth, g_cfg.renderHeight, g_cfg.renderScale, wantW, wantH);
    if (StrContainsCI(name, "MockXR")) {
        Log("vr: MockXR headset detected - skipping tfocvr_headset.txt update");
        return true;
    }
    std::vector<std::string> lines = ReadHeadsetFile();
    if (!lines.empty() && lines[0] == line) return true;
    FILE* f = _wfopen(HeadsetFile().c_str(), L"w");
    if (!f) { Log("vr: cannot write tfocvr_headset.txt"); return true; }
    fprintf(f, "%s\n", line);
    HeadsetLine h;
    for (const std::string& l : lines)
        if (!ParseHeadsetLine(l, h) || h.name != name) fprintf(f, "%s\n", l.c_str());
    fclose(f);
    Log("vr: headset FOV saved (tfocvr_headset.txt)%s",
        g_cfg.renderScale > 0.0f && (wantW != g_cfg.renderWidth || wantH != g_cfg.renderHeight) ?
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

static bool EnsureXrInstance(XrResult* outErr = nullptr)
{
    if (xr.instance) {
        if (outErr) *outErr = XR_SUCCESS;
        return true;
    }
    XrResult r = CreateXrInstance();
    if (r == XR_ERROR_RUNTIME_UNAVAILABLE && UseA32BitRuntime()) r = CreateXrInstance();
    if (outErr) *outErr = r;
    return XR_SUCCEEDED(r) && xr.instance != XR_NULL_HANDLE;
}

// Out-of-process OpenXR render-size query: never load OpenXR runtime DLLs inside TFOC.exe before InitXR on first Present.
static bool RunXrProbe(int& recW, int& recH, int& maxW, int& maxH, char name[XR_MAX_SYSTEM_NAME_SIZE])
{
    std::wstring dir = ModDir();
    std::wstring exe = dir + L"tfocvr_xrprobe.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log("vr: OpenXR probe not found (%ls) - falling back", exe.c_str());
        return false;
    }
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        Log("vr: OpenXR probe CreatePipe failed (%lu) - falling back", GetLastError());
        return false;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    PROCESS_INFORMATION pi = {};
    std::wstring cmd = L"\"" + exe + L"\"";
    BOOL ok = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        Log("vr: OpenXR probe CreateProcessW failed (%lu) - falling back", GetLastError());
        CloseHandle(rd);
        return false;
    }
    DWORD wait = WaitForSingleObject(pi.hProcess, 2500);
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 500);
        Log("vr: OpenXR probe timed out (>2500 ms) - falling back");
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(rd);
        return false;
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    std::string out;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
        char buf[512];
        DWORD want = std::min<DWORD>(avail, sizeof(buf));
        DWORD got = 0;
        if (!ReadFile(rd, buf, want, &got, nullptr) || got == 0) break;
        out.append(buf, got);
        if (out.size() >= 1024) break;
    }
    CloseHandle(rd);

    if (exitCode != 0) {
        Log("vr: OpenXR probe exited %lu - falling back", exitCode);
        return false;
    }
    size_t eol = out.find_first_of("\r\n");
    if (eol != std::string::npos) out.resize(eol);
    size_t tab = out.find('\t');
    if (tab == std::string::npos) {
        Log("vr: OpenXR probe output malformed ('%s') - falling back", out.c_str());
        return false;
    }
    int rw = 0, rh = 0, mw = 0, mh = 0;
    if (sscanf_s(out.substr(0, tab).c_str(), "%d %d %d %d", &rw, &rh, &mw, &mh) != 4 || rw <= 0 || rh <= 0) {
        Log("vr: OpenXR probe sizes invalid ('%s') - falling back", out.c_str());
        return false;
    }
    strncpy_s(name, XR_MAX_SYSTEM_NAME_SIZE, out.substr(tab + 1).c_str(), _TRUNCATE);
    SafeHeadsetName(name);
    recW = rw; recH = rh; maxW = mw; maxH = mh;
    return true;
}

// Lazily called outside DllMain right before the game reads g_cfg.renderWidth / g_cfg.renderHeight.
void VREnsureRuntimeRenderSize()
{
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        if (!g_cfg.vrEnabled || g_cfg.fakeHmd || g_cfg.renderScale <= 0.0f) {
            if (g_cfg.vrEnabled && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0)
                g_aspect = (float)g_cfg.renderWidth / (float)g_cfg.renderHeight;
            return;
        }
        int recW = 0, recH = 0, maxW = 0, maxH = 0;
        char name[XR_MAX_SYSTEM_NAME_SIZE] = "headset";
        if (RunXrProbe(recW, recH, maxW, maxH, name)) {
            int w = 0, h = 0;
            ComputeRenderSize(recW, recH, maxW, maxH, w, h);
            g_cfg.renderWidth = w;
            g_cfg.renderHeight = h;
            g_aspect = (float)w / (float)h;
            Log("vr: render size %dx%d live from OpenXR probe (%s, recommended %dx%d, max %dx%d, RenderScale %.2f, cap %d)",
                w, h, name, recW, recH, maxW, maxH, g_cfg.renderScale, MaxRenderSide());
            return;
        }
        if (ApplyHeadsetFileRenderSize()) return;
        if (g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0)
            g_aspect = (float)g_cfg.renderWidth / (float)g_cfg.renderHeight;
        Log("vr: render size: OpenXR probe and tfocvr_headset.txt unavailable - keeping ini %dx%d",
            g_cfg.renderWidth, g_cfg.renderHeight);
    });
}

// Called on the first Present with the game's D3D11 device (never from DllMain or at startup).
static uint32_t g_maxLayers;   // the runtime's limit on composition layers (marks beyond it are left out)

static bool InitXR(ID3D11Device* dev)
{
    g_retryLater = false;
    XrResult r = XR_SUCCESS;
    if (!EnsureXrInstance(&r)) {
        // no runtime running (e.g. the Virtual Desktop streamer closed) - keep polling
        Log("vr: xrCreateInstance failed: %d (will retry)", (int)r);
        g_retryLater = true;
        return false;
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

    XrReferenceSpaceCreateInfo srs = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    srs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    srs.poseInReferenceSpace.orientation.w = 1.0f;
    if (XR_SUCCEEDED(xrCreateReferenceSpace(xr.session, &srs, &xr.stageSpace))) {
        Log("vr: STAGE reference space ready (real physical floor tracking enabled)");
    } else {
        xr.stageSpace = XR_NULL_HANDLE;
        Log("vr: STAGE reference space unavailable - using PlayerHeight (fallback 1.65 m) for floor scale");
    }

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

static unsigned AvailVirtualMB()
{
    MEMORYSTATUSEX ms = { sizeof(ms) };
    return GlobalMemoryStatusEx(&ms) ? (unsigned)(ms.ullAvailVirtual / (1024ull * 1024ull)) : 0u;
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
    XrResult r = xrCreateSwapchain(xr.session, &ci, &c.sc);
    if (XR_FAILED(r)) {
        Log("vr: xrCreateSwapchain(%ux%u) failed: %d (32-bit VA free %u MB)", w, h, (int)r, AvailVirtualMB());
        c.sc = XR_NULL_HANDLE;
        DestroyChain(c);
        return false;
    }
    uint32_t n = 0;
    r = xrEnumerateSwapchainImages(c.sc, 0, &n, nullptr);
    if (XR_FAILED(r) || n == 0) {
        Log("vr: xrEnumerateSwapchainImages(count, %ux%u) failed: %d n=%u (32-bit VA free %u MB)",
            w, h, (int)r, n, AvailVirtualMB());
        DestroyChain(c);
        return false;
    }
    c.images.assign(n, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
    r = xrEnumerateSwapchainImages(c.sc, n, &n, (XrSwapchainImageBaseHeader*)c.images.data());
    if (XR_FAILED(r)) {
        Log("vr: xrEnumerateSwapchainImages(%ux%u, n=%u) failed: %d (32-bit VA free %u MB)",
            w, h, n, (int)r, AvailVirtualMB());
        DestroyChain(c);
        return false;
    }
    c.images.resize(n);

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

static DXGI_FORMAT BaseFormat8(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return f;
    }
}

// Copies the game's back buffer into the next image of a swapchain (or, with scopeRect, a part of it into a
// size x size round lens image; optional maxSide caps non-scope chain dimensions with aspect preserved).
static bool CopyToChain(Chain& c, ID3D11Texture2D* bb, const float* scopeRect = nullptr, UINT size = 0,
                        const float* bezelRect = nullptr, UINT maxSide = 0)
{
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    UINT cw = scopeRect ? size : bd.Width, ch = scopeRect ? size : bd.Height;
    if (!scopeRect && maxSide > 0 && (cw > maxSide || ch > maxSide)) {
        const float k = (float)maxSide / (float)std::max(cw, ch);
        const int cap = std::max(640, (int)maxSide);
        int w = Round8((float)cw * k);
        int h = Round8((float)ch * k);
        if (w > cap) w = (cap / 8) * 8;
        if (h > cap) h = (cap / 8) * 8;
        cw = (UINT)std::max(w, 640);
        ch = (UINT)std::max(h, 640);
    }
    if (!c.sc || c.width != cw || c.height != ch)
        if (!CreateChain(c, cw, ch)) return false;

    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) return false;
    if (XR_FAILED(xrWaitSwapchainImage(c.sc, &wi))) {
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(c.sc, &ri);
        return false;
    }

    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);

    // Zero-overhead fast path: direct GPU CopyResource when no linearization/scope/bezel/MSAA and dims+format match
    if (!xr.linearize && !scopeRect && !bezelRect && bd.SampleDesc.Count == 1 &&
        bd.Width == c.width && bd.Height == c.height &&
        BaseFormat8(bd.Format) == BaseFormat8((DXGI_FORMAT)xr.format) && idx < c.images.size() && c.images[idx].texture) {
        imm->CopyResource(c.images[idx].texture, bb);
        SafeRelease(imm);
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(c.sc, &ri);
        return true;
    }

    // Persistent lazily-resized staging/resolve textures + 4-slot SRV cache (avoids 180+ CreateTexture2D/SRV calls/sec)
    static ID3D11Device* s_cacheDev = nullptr;
    static ID3D11Texture2D* s_resTex = nullptr;
    static UINT s_resW = 0, s_resH = 0; static DXGI_FORMAT s_resFmt = DXGI_FORMAT_UNKNOWN;
    static ID3D11Texture2D* s_copyTex = nullptr;
    static ID3D11ShaderResourceView* s_copySrv = nullptr;
    static UINT s_copyW = 0, s_copyH = 0; static DXGI_FORMAT s_copyFmt = DXGI_FORMAT_UNKNOWN;
    struct SrvSlot { ID3D11Texture2D* tex = nullptr; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN; ID3D11ShaderResourceView* srv = nullptr; };
    static SrvSlot s_srvRing[4];
    static int s_srvNext = 0;
    if (s_cacheDev != xr.device) {
        s_cacheDev = xr.device;
        SafeRelease(s_resTex); s_resW = s_resH = 0; s_resFmt = DXGI_FORMAT_UNKNOWN;
        SafeRelease(s_copyTex); SafeRelease(s_copySrv); s_copyW = s_copyH = 0; s_copyFmt = DXGI_FORMAT_UNKNOWN;
        for (auto& sl : s_srvRing) { SafeRelease(sl.srv); sl.tex = nullptr; sl.fmt = DXGI_FORMAT_UNKNOWN; }
    }

    ID3D11Texture2D* src = bb;
    const DXGI_FORMAT readFmt = ReadFormat(bd.Format);
    if (imm && bd.SampleDesc.Count > 1) {
        if (!s_resTex || s_resW != bd.Width || s_resH != bd.Height || s_resFmt != bd.Format) {
            SafeRelease(s_resTex);
            D3D11_TEXTURE2D_DESC rd = bd;
            rd.SampleDesc = { 1, 0 };
            rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            rd.MiscFlags = 0;
            if (SUCCEEDED(xr.device->CreateTexture2D(&rd, nullptr, &s_resTex))) {
                s_resW = bd.Width; s_resH = bd.Height; s_resFmt = bd.Format;
            }
        }
        if (s_resTex) {
            imm->ResolveSubresource(s_resTex, 0, bb, 0, readFmt);
            src = s_resTex;
        }
    }

    ID3D11ShaderResourceView* srv = nullptr;
    for (auto& sl : s_srvRing) {
        if (sl.tex == src && sl.fmt == readFmt && sl.srv) { srv = sl.srv; break; }
    }
    if (!srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = readFmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        ID3D11ShaderResourceView* created = nullptr;
        if (SUCCEEDED(xr.device->CreateShaderResourceView(src, &sd, &created)) && created) {
            auto& sl = s_srvRing[s_srvNext++ & 3];
            SafeRelease(sl.srv);
            sl.tex = src; sl.fmt = readFmt; sl.srv = created;
            srv = created;
        } else {
            // Back buffer not bindable as SRV: copy into persistent sampleable texture.
            if (!s_copyTex || !s_copySrv || s_copyW != bd.Width || s_copyH != bd.Height || s_copyFmt != bd.Format) {
                SafeRelease(s_copyTex); SafeRelease(s_copySrv);
                D3D11_TEXTURE2D_DESC cd = bd;
                cd.SampleDesc = { 1, 0 };
                cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                cd.MiscFlags = 0;
                cd.Usage = D3D11_USAGE_DEFAULT;
                if (SUCCEEDED(xr.device->CreateTexture2D(&cd, nullptr, &s_copyTex)) && s_copyTex) {
                    if (SUCCEEDED(xr.device->CreateShaderResourceView(s_copyTex, &sd, &s_copySrv))) {
                        s_copyW = bd.Width; s_copyH = bd.Height; s_copyFmt = bd.Format;
                    }
                }
            }
            if (s_copyTex && s_copySrv) {
                imm->CopyResource(s_copyTex, src);
                srv = s_copySrv;
            }
        }
    }
    if (srv) xr.blit.Draw(xr.device, imm, srv, c.rtvs[idx], c.width, c.height, xr.linearize, false, nullptr, false, false, nullptr,
                          false, scopeRect, bezelRect);
    SafeRelease(imm);
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(c.sc, &ri);
    return true;
}

// World-locked Pause Menu & Main Menu screen panels (must sit before PollEvents / UpdateStageFloor for recenter resets)
static struct WorldMenuPanel {
    bool placed = false;
    XrPosef pose = { { 0, 0, 0, 1 }, { 0, 0, 0 } };
    float yaw = 0.0f;
} g_pausePanel, g_mainPanel;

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
                if (xr.running) UpdateControllerKind();
            } else if (s->state == XR_SESSION_STATE_FOCUSED) {
                UpdateControllerKind();
            } else if (s->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(xr.session);
                xr.running = false;
            } else if (s->state == XR_SESSION_STATE_EXITING || s->state == XR_SESSION_STATE_LOSS_PENDING) {
                xr.running = false;
                xr.failed = true;   // keep the game running flat
                MenuRoomShutdown();
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
            UpdateControllerKind();
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            xr.running = false;
            xr.failed = true;
            MenuRoomShutdown();
        } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            g_mainPanel.placed = false;
            g_pausePanel.placed = false;
            extern void ResetCustomCharVRStateRef();
            ResetCustomCharVRStateRef();
            Log("vr: reference space recentered -> menu reset to calibrated forward");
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
    bool brutSlamTrigWas = false;
    DWORD yAt = 0;           // Y held since (gameplay, [Input] LeftWheel)
    bool yHeld = false;      // ... long enough: the left hand's wheel, not a tap
    int yPulse = 0;          // a tap of Y: the game's B for a few updates
    int grimExecPulse = 0;   // Grimlock robot: short B tap -> native Execute (XINPUT_GAMEPAD_Y) for a few updates
    int aPulse = 0;          // the designator's trigger: the game's A (the strike called) for a few updates
    int lxDir = 0;           // Menu + the left stick pushed left (-1) / right (1)
    bool rClickWas = false;
    DWORD dashAt = 0;        // the right stick click's press in robot form (DashAlongHead): LB held back until the aim turned
    int stickDir = 0;        // the right stick held up (1) or down (-1)
    int weaponPulse = 0;     // a flick of it: the game's next weapon (Y) for a few updates
    DWORD meleeAt = 0;       // last punch
    DWORD punchAt = 0;       // last punch that went to the game (meleeAt: a throw too)
    int meleePulse = 0;      // a punch: the game's melee (RS) for a few updates
    int bruticusMeleePulse = 0; // Bruticus punch (control mode 4: B = Melee)
    bool menuGripLock[2] = {};  // grip already held on entering !gameplay: ignore until released so grabs never inject LB/RB!
    bool wasGameplay = false;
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
    bool pullLatched[2] = {}; // grip pull started on this hold: block climbing until grip released
    bool menuCombo = false;  // the menu button opened / closed the settings menu: no Start / Back until let go
    bool afterMenu = false;  // the settings menu closed: A and the right trigger stay out of the game until let go
    WORD logged = 0;         // buttons last logged
} g_in;
static std::atomic<bool> g_wristAimingDock{ false };
static std::atomic<bool> g_wristPreview{ false };
static std::atomic<int>  g_wristPreviewHover{ 0 };
static std::atomic<bool> g_wristDbgLog{ false };
static std::atomic<DWORD> g_wristPulse2At{ 0 };
static std::atomic<int>   g_wristPulse2Right{ 1 };
static std::atomic<int>   g_wristPulse2Left{ 0 };

static std::atomic<bool> g_wristDbgReset{ false };
static std::atomic<bool> g_wristForceRedraw{ false };
static std::atomic<int>  g_wristDumpStripReq{ -1 };
static std::atomic<int>  g_wristDumpCardReq{ -1 };

void VRDebugWrist(const char* args)
{
    if (!args) return;
    while (*args == ' ' || *args == '\t') ++args;
    if (!_stricmp(args, "off")) {
        g_wristPreview.store(false, std::memory_order_relaxed);
        g_wristPreviewHover.store(-1, std::memory_order_relaxed);
        g_wristDbgLog.store(false, std::memory_order_relaxed);
        g_wristDbgReset.store(true, std::memory_order_relaxed);
        Log("vr: wrist preview=0 log=0");
        return;
    }
    if (!_strnicmp(args, "dump", 4)) {
        const char* p = args + 4;
        while (*p == ' ' || *p == '\t') ++p;
        int tag = *p ? atoi(p) : 0;
        g_wristDumpStripReq.store(tag, std::memory_order_relaxed);
        g_wristDumpCardReq.store(tag, std::memory_order_relaxed);
        g_wristForceRedraw.store(true, std::memory_order_relaxed);
        Log("vr: wrist dump queued (tag=%d)", tag);
        return;
    }
    if (!_strnicmp(args, "preview", 7)) {
        const char* p = args + 7;
        while (*p == ' ' || *p == '\t') ++p;
        if (!_stricmp(p, "off")) {
            g_wristPreview.store(false, std::memory_order_relaxed);
            g_wristPreviewHover.store(-1, std::memory_order_relaxed);
            g_wristDbgReset.store(true, std::memory_order_relaxed);
            Log("vr: wrist preview=0");
        } else {
            int hov = 0;
            if (*p) sscanf_s(p, "%d", &hov);
            g_wristPreviewHover.store(hov, std::memory_order_relaxed);
            g_wristPreview.store(true, std::memory_order_relaxed);
            Log("vr: wrist preview=1 hover=%d slots=%u", hov, WeaponsEquipmentSlots());
        }
        return;
    }
    if (!_strnicmp(args, "log", 3)) {
        const char* p = args + 3;
        while (*p == ' ' || *p == '\t') ++p;
        int on = *p ? atoi(p) : 1;
        g_wristDbgLog.store(on != 0, std::memory_order_relaxed);
        Log("vr: wrist log=%d", on != 0 ? 1 : 0);
        return;
    }
    Log("vr: wrist usage: wrist preview [hoverSlot|off] | wrist off | wrist log [0|1]");
}

bool VRGetPad(XINPUT_GAMEPAD& out)
{
    std::lock_guard<std::mutex> lock(g_padMutex);
    const DWORD maxAge = xr.running ? 1500u : 200u;
    if (!g_padTick || GetTickCount() - g_padTick > maxAge) return false;
    out = g_pad;
    return true;
}

static void VRHapticGameRumble(float leftAmp, float rightAmp);
static bool LeverWantInteract();

void VRSetRumble(float left, float right)
{
    g_rumble[0] = left;
    g_rumble[1] = right;
    VRHapticGameRumble(left, right);
}

static void VRHaptic(int hand, float amplitude, float seconds);

void VRDamageHaptic(float intensity)
{
    float amp = std::min(std::max(0.25f + intensity * 0.50f, 0.25f), 0.75f);
    VRHaptic(0, amp, 0.07f);
    VRHaptic(1, amp, 0.07f);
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
    struct StickHold { XrAction act; XrVector2f val; DWORD at; };
    static StickHold s_holds[4] = {};
    const DWORD now = GetTickCount();
    for (auto& h : s_holds) {
        if (h.act == a) {
            if (s.isActive) { h.val = s.currentState; h.at = now; return s.currentState; }
            if (xr.state == XR_SESSION_STATE_FOCUSED && h.at && now - h.at <= 45u) return h.val;
            return XrVector2f{ 0, 0 };
        }
        if (!h.act) {
            h.act = a;
            if (s.isActive) { h.val = s.currentState; h.at = now; return s.currentState; }
            return XrVector2f{ 0, 0 };
        }
    }
    return s.isActive ? s.currentState : XrVector2f{ 0, 0 };
}

static SHORT AxisToShort(float v)
{
    float a = fabsf(v);
    if (a < kStickDeadzone) return 0;
    a = std::min((a - kStickDeadzone) / (1.0f - kStickDeadzone), 1.0f);
    return (SHORT)((v < 0 ? -a : a) * 32767.0f);
}

// Radial inner deadzone + outer saturation + anti-deadzone for TFOC's UHmPlayerInput 0.25 radial deadzone:
// eliminates diagonal dead-stops on circular VR thumbsticks (ported from TWFC-VR Issue #6 + TFOC compensation).
static void StickToShorts(XrVector2f s, SHORT& outX, SHORT& outY, bool antiDeadzone, bool menuSquare)
{
    float dz = std::min(std::max(g_cfg.stickDeadzone, 0.0f), 0.70f);
    float outer = std::min(std::max(g_cfg.stickOuterDeadzone, dz + 0.10f), 1.0f);
    float r = sqrtf(s.x * s.x + s.y * s.y);
    if (r <= dz || r < 1e-5f) { outX = 0; outY = 0; return; }
    float t = std::min((r - dz) / (outer - dz), 1.0f);
    float ux = s.x / r, uy = s.y / r;
    if (antiDeadzone) {
        // Pure Euclidean radial anti-deadzone matching TFOC's 0.25 UHmPlayerInput radial deadzone (zero diagonal overdrive).
        const float rad = 0.255f + 0.745f * t;
        const float ox = std::min(std::max(ux * rad, -1.0f), 1.0f);
        const float oy = std::min(std::max(uy * rad, -1.0f), 1.0f);
        outX = (SHORT)std::min(std::max((int)lroundf(ox * 32767.0f), -32767), 32767);
        outY = (SHORT)std::min(std::max((int)lroundf(oy * 32767.0f), -32767), 32767);
        return;
    }
    if (menuSquare && t > 0.55f) {
        float m = std::max(fabsf(ux), fabsf(uy));
        if (m > 1e-4f) { ux /= m; uy /= m; }
    }
    int ix = (int)lroundf(ux * t * 32767.0f);
    int iy = (int)lroundf(uy * t * 32767.0f);
    outX = (SHORT)std::min(std::max(ix, -32767), 32767);
    outY = (SHORT)std::min(std::max(iy, -32767), 32767);
}

bool VRTwoHanded();   // defined below

static std::mutex g_hapticMutex;
static std::atomic<uint8_t> g_fireTriggerDown{ 0 };
static DWORD g_hapticBusyUntil[2];      // high-priority pulse end time per logical hand (low-priority game rumble yields)
static DWORD g_offHandSuppressUntil;    // briefly suppress game XInput gunfire rumble on the free off-hand during 1-handed shots
static int   g_offHandSuppressHand = -1;
static DWORD g_lastShotAt;
static DWORD g_lastHitAt;
static DWORD g_pendingHitAt;            // deferred hit-confirmation tick so hitscan hits feel distinct from recoil
static float g_rumbleLeft, g_rumbleRight;
static DWORD g_rumbleAt;
static DWORD g_rumbleSentAt;
static bool  g_rumbleActive;
static int   g_hapticShotLogN;
static int   g_hapticHitLogN;
static int   g_hapticRumbleLogN;

static bool ContainsCI(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    size_t nl = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) ++i;
        if (i == nl) return true;
    }
    return false;
}

static void ApplyHaptic(int hand, float amplitude, float seconds, float frequency, bool highPriority)
{
    if (hand < 0 || hand > 1 || !xr.running || !xr.haptic) return;
    amplitude = std::min(std::max(amplitude, 0.0f), 1.0f);
    seconds = std::min(std::max(seconds, 0.005f), 2.0f);
    if (amplitude <= 0.001f) return;
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lock(g_hapticMutex);
    if (!highPriority && (int)(g_hapticBusyUntil[hand] - now) > 0) return;
    XrHapticVibration v = { XR_TYPE_HAPTIC_VIBRATION };
    v.amplitude = amplitude;
    v.duration = (XrDuration)(seconds * 1e9);
    v.frequency = frequency;
    XrHapticActionInfo hi = { XR_TYPE_HAPTIC_ACTION_INFO };
    hi.action = xr.haptic;
    hi.subactionPath = xr.hand[hand];
    xrApplyHapticFeedback(xr.session, &hi, (const XrHapticBaseHeader*)&v);
    if (highPriority) {
        DWORD until = now + (DWORD)(seconds * 1000.0f) + 10;
        if ((int)(until - g_hapticBusyUntil[hand]) > 0) g_hapticBusyUntil[hand] = until;
    }
}

void VRHapticEx(int hand, float amplitude, float seconds, float frequency)
{
    ApplyHaptic(hand, amplitude, seconds, frequency, true);
}

static void VRHaptic(int hand, float amplitude, float seconds)
{
    ApplyHaptic(hand, amplitude, seconds, XR_FREQUENCY_UNSPECIFIED, true);
}

static void FireHitPulse(DWORD now)
{
    (void)now;
    float s = std::min(std::max(g_cfg.hitHapticsStrength, 0.0f), 1.0f);
    if (s <= 0.0f || !xr.running) return;
    float amp = std::min(1.0f, 0.60f * s);
    // Logical hand 1 is always the gun hand (ApplyHandSwap swaps xr.hand[0]/[1]).
    const int gun = 1;
    ApplyHaptic(gun, amp, 0.030f, 320.0f, true);
    if (g_cfg.weaponHaptics >= 2)
        ApplyHaptic(0, amp * 0.70f, 0.030f, 320.0f, true);
    if (g_cfg.logFps || g_hapticHitLogN < 30) {
        g_hapticHitLogN++;
        Log("haptic: hit hand=%d%s amp=%.2f dur=30ms freq=320Hz", gun, g_cfg.weaponHaptics >= 2 ? "+off" : "", amp);
    }
}

void VRHapticShot(const char* cls, bool heavyType, bool vehicle, bool turret)
{
    if (g_cfg.weaponHaptics <= 0 || g_cfg.weaponHapticsStrength <= 0.0f || !xr.running) return;
    float amp = vehicle ? 0.62f : 0.55f;
    float dur = vehicle ? 0.045f : 0.036f;
    float freq = vehicle ? 160.0f : 190.0f;
    if (cls && cls[0]) {
        if (ContainsCI(cls, "Repair") || ContainsCI(cls, "Heal")) {
            amp = 0.28f; dur = 0.075f; freq = 260.0f;
        } else if (ContainsCI(cls, "FlameThrower") || ContainsCI(cls, "Corrosive") || ContainsCI(cls, "Slime")) {
            amp = 0.58f; dur = 0.070f; freq = 135.0f;
        } else if (ContainsCI(cls, "Rocket") || ContainsCI(cls, "Bazooka") || ContainsCI(cls, "Plasma") ||
                   ContainsCI(cls, "Cannon") || ContainsCI(cls, "GrenadeLauncher") || ContainsCI(cls, "Launcher") ||
                   ContainsCI(cls, "Thermo") || ContainsCI(cls, "Fusion") || ContainsCI(cls, "Mortar") ||
                   ContainsCI(cls, "Missile") || ContainsCI(cls, "Riot") || ContainsCI(cls, "Combustor") ||
                   ContainsCI(cls, "Sludge") || ContainsCI(cls, "GearShredder") || ContainsCI(cls, "Harvester") ||
                   heavyType) {
            amp = 0.95f; dur = 0.085f; freq = 120.0f;
        } else if (turret || ContainsCI(cls, "Shotgun") || ContainsCI(cls, "Scatter") ||
                   ContainsCI(cls, "Sniper") || ContainsCI(cls, "NullRay") || ContainsCI(cls, "Eliminator") ||
                   ContainsCI(cls, "PathBlaster") || ContainsCI(cls, "Turret") || ContainsCI(cls, "Mounted") ||
                   ContainsCI(cls, "Artillery")) {
            amp = 0.85f; dur = 0.065f; freq = 150.0f;
        } else if (ContainsCI(cls, "Pistol") || ContainsCI(cls, "Burst") || ContainsCI(cls, "Neutron") ||
                   ContainsCI(cls, "Nucleon")) {
            amp = 0.70f; dur = 0.048f; freq = 175.0f;
        }
    } else if (heavyType) {
        amp = 0.95f; dur = 0.085f; freq = 120.0f;
    } else if (turret) {
        amp = 0.85f; dur = 0.065f; freq = 150.0f;
    }
    float s = std::min(std::max(g_cfg.weaponHapticsStrength, 0.0f), 1.0f);
    amp = std::min(1.0f, amp * s);
    // Logical hand 1 is always the gun hand (ApplyHandSwap swaps xr.hand[0]/[1]).
    const int gun = 1;
    const int off = 0;
    ApplyHaptic(gun, amp, dur, freq, true);
    const bool both = g_cfg.weaponHaptics >= 2;
    const bool offHand = both || VRTwoHanded() || turret || vehicle;
    if (offHand) {
        float offAmp = both ? amp : amp * 0.65f;
        float offDur = both ? dur : dur * 0.90f;
        ApplyHaptic(off, offAmp, offDur, freq, true);
    }
    {
        std::lock_guard<std::mutex> lock(g_hapticMutex);
        DWORD now = GetTickCount();
        g_lastShotAt = now;
        // If _global.CausedDamage fired just before WeaponsUpdate on the same hitscan tick, push the pending
        // hit-confirmation click to ~55 ms after this shot so it lands cleanly after recoil ("THUMP ... tick!").
        if (g_pendingHitAt && (int)(g_pendingHitAt - now) < 55)
            g_pendingHitAt = (now + 55) ? (now + 55) : 1;
        if (!offHand) {
            g_offHandSuppressHand = off;
            g_offHandSuppressUntil = now + 180;
        } else {
            g_offHandSuppressHand = -1;
        }
    }
    if (g_cfg.logFps || g_hapticShotLogN < 30) {
        g_hapticShotLogN++;
        Log("haptic: shot %s hand=%d%s amp=%.2f dur=%.0fms freq=%.0fHz",
            (cls && cls[0]) ? cls : "?", gun, offHand ? (both ? "+both" : "+off") : "", amp, dur * 1000.0f, freq);
    }
}

void VRHapticHit()
{
    if (!g_cfg.hitHaptics || g_cfg.hitHapticsStrength <= 0.0f || !xr.running) return;
    DWORD now = GetTickCount();
    {
        std::lock_guard<std::mutex> lock(g_hapticMutex);
        if (g_lastHitAt && now - g_lastHitAt < 45) return;
        g_lastHitAt = now;
        // If a weapon shot haptic just kicked off (<55 ms ago), defer the sharper hit tick slightly
        // so hitscan hits feel like a crisp "THUMP ... tick!" instead of being masked by recoil.
        // In FOC, _global.CausedDamage also fires inside ProcessInstantHit ~4 ms BEFORE WeaponsUpdate();
        // always holding 18 ms (~1 frame) lets VRHapticShot push it to +55 ms cleanly for every hitscan
        // source while adding <1 frame of latency to projectile/grenade hits.
        DWORD target = now + 18;
        if (g_lastShotAt && now - g_lastShotAt < 55) {
            target = g_lastShotAt + 55;
            if ((int)(target - now) < 25) target = now + 25;
        }
        g_pendingHitAt = target ? target : 1;
    }
}

static void VRHapticGameRumble(float leftAmp, float rightAmp)
{
    std::lock_guard<std::mutex> lock(g_hapticMutex);
    g_rumbleLeft = leftAmp > 0.01f ? std::min(leftAmp, 1.0f) : 0.0f;
    g_rumbleRight = rightAmp > 0.01f ? std::min(rightAmp, 1.0f) : 0.0f;
    g_rumbleAt = GetTickCount();
}

static void VRUpdateHaptics(DWORD now, bool allowRumble)
{
    if (!xr.running || !xr.haptic) return;
    bool fireHit = false;
    float l = 0.0f, r = 0.0f;
    DWORD rAt = 0, offSuppressUntil = 0;
    int offSuppressHand = -1;
    {
        std::lock_guard<std::mutex> lock(g_hapticMutex);
        if (g_pendingHitAt && (int)(now - g_pendingHitAt) >= 0) {
            g_pendingHitAt = 0;
            fireHit = true;
        }
        l = g_rumbleLeft;
        r = g_rumbleRight;
        rAt = g_rumbleAt;
        offSuppressHand = g_offHandSuppressHand;
        offSuppressUntil = g_offHandSuppressUntil;
    }
    if (fireHit) FireHitPulse(now);

    bool active = allowRumble && g_cfg.gameRumble && g_cfg.gameRumbleStrength > 0.0f &&
                  (l > 0.02f || r > 0.02f) && (now - rAt < 350);
    if (active) {
        if (!g_rumbleActive && (g_cfg.logFps || g_hapticRumbleLogN < 20)) {
            g_hapticRumbleLogN++;
            Log("haptic: game rumble L=%.2f R=%.2f", l, r);
        }
        g_rumbleActive = true;
        if (now - g_rumbleSentAt >= 50) {
            g_rumbleSentAt = now;
            float s = std::min(std::max(g_cfg.gameRumbleStrength, 0.0f), 1.0f);
            bool skipL = (offSuppressHand == 0 && (int)(offSuppressUntil - now) > 0);
            bool skipR = (offSuppressHand == 1 && (int)(offSuppressUntil - now) > 0);
            if (l > 0.02f && !skipL) ApplyHaptic(0, l * s, 0.065f, 140.0f, false);
            if (r > 0.02f && !skipR) ApplyHaptic(1, r * s, 0.065f, 220.0f, false);
        }
    } else {
        g_rumbleActive = false;
    }
}

// The right stick held up (1) or down (-1), clearly more than sideways; once held it stays so until it comes back.
static int StickVertical(XrVector2f s, int was)
{
    float ax = fabsf(s.x), ay = fabsf(s.y);
    if (was && s.y * was > 0.4f && ay > ax) return was;
    if (ay > 0.7f && ay > ax * 1.5f) return s.y > 0 ? 1 : -1;
    return 0;
}

static bool StereoActive();
static bool SettingsIsOpen();
static void SettingsOpen();
static std::atomic<int> g_menuVrBtnClick{ 0 };   // 0=none, 1=VR Settings, 2=Server Browser
static std::atomic<bool> g_menuVrBtnHover{ false };
static std::atomic<bool> g_ccVrBtnHover{ false };
static void SettingsClose();
static void SettingsUpdate(DWORD now);
static void SettingsSetTab(int tab, int netViewOverride = -1);
static volatile long g_dbgSettings = -1;   // debug "settings <0|1>"
static volatile long g_dbgSetTab = -1;
static volatile long g_dbgSetSubView = -1;
void VRDebugSettings(int open) { g_dbgSettings = open; }
void VRDebugSettingsTab(int tab) { g_dbgSetTab = tab; g_dbgSetSubView = -1; g_dbgSettings = 1; }
void VRDebugSettingsTabView(int tab, int subView) { g_dbgSetTab = tab; g_dbgSetSubView = subView; g_dbgSettings = 1; }
static bool WheelIsOpen();
static void WheelOpenHand(int hand);
static volatile bool g_rightEmpty;
static int WheelHand();
static void WheelCloseRight(bool choose);
static void WheelTrack();
static void WheelStepWeapon(int dir);
static bool MeleePunch();
static bool DuelSwordSwing();
static bool CutsceneHandSwing();
static bool BruticusMeleePunch(int& outHand, float outDirWorld[3]);
static bool BruticusShieldGuard(DWORD now);
void PullBruticusSwing(int hand, const float dirWorld[3]);   // pull.cpp
void PullKickImpulse();                                      // pull.cpp
int CameraBodyYaw();                                         // camera.cpp
static std::atomic<bool> g_brutShieldActive{ false };
static std::atomic<bool> g_duelBlocking{ false };
static std::atomic<bool> g_brutGrip[2] = { false, false };
static std::atomic<bool> g_physGrip[2] = { false, false };
static std::atomic<bool> g_climbGrip[2] = { false, false };
static std::atomic<bool> g_rawGripHeld[2] = { false, false };
static std::atomic<float> g_bonelabSprint01{ 0.0f };
static std::atomic<float> g_leftStickX{ 0.0f };
static std::atomic<float> g_leftStickY{ 0.0f };
static std::atomic<bool> g_adsHeld{ false };
static std::atomic<bool> g_combatSlow{ false };
static std::atomic<bool> g_grimlockBlocking{ false };
static std::atomic<float> g_gripVal[2] = { 0.0f, 0.0f };
static std::atomic<DWORD> g_kickAt{ 0 };
static std::atomic<DWORD> g_kickCdMs{ 4000 };
static std::atomic<DWORD> g_kickEarlyAt{ 0 };
static std::atomic<DWORD> g_kickReadyAt{ 0 };
static std::atomic<bool> g_kickImpSent{ true };
static std::atomic<bool> g_kickReadyPending{ false };
static std::atomic<DWORD> g_duelEarlyAt{ 0 };
static volatile bool g_sightsRaised = false;
static std::atomic<float> g_crouchStickAxis{ 0.0f };
float VRCrouchStickAxis() { return g_crouchStickAxis.load(); }
float VRBonelabSprint01() { return g_bonelabSprint01.load(std::memory_order_relaxed); }
float VRGripValue(int hand) { return (hand == 0 || hand == 1) ? g_gripVal[hand].load(std::memory_order_relaxed) : 0.0f; }
bool VRCombatSlow() { return g_combatSlow.load(std::memory_order_relaxed); }
bool VRGrimlockBlocking() { return g_grimlockBlocking.load(std::memory_order_relaxed); }
bool VRClimbGripHeld(int hand) { return (hand == 0 || hand == 1) && g_climbGrip[hand].load(std::memory_order_relaxed); }
bool VRAnyGripHeld(int hand) { return (hand == 0 || hand == 1) && g_rawGripHeld[hand].load(std::memory_order_relaxed); }
void VRGetLeftStick(float& x, float& y)
{
    x = g_leftStickX.load(std::memory_order_relaxed);
    y = g_leftStickY.load(std::memory_order_relaxed);
}
bool VRIsRightAimingADS() { return g_adsHeld.load(std::memory_order_relaxed); }
bool VRBruticusShieldActive() { return g_brutShieldActive.load(); }
bool VRDuelBlocking() { return g_duelBlocking.load(); }
bool VRBruticusGrip(int hand) { return (hand == 0 || hand == 1) && g_brutGrip[hand].load(); }
bool VRPhysPropGrip(int hand) { return (hand == 0 || hand == 1) && g_physGrip[hand].load(); }
float VRKickPhase()
{
    DWORD at = g_kickAt.load();
    if (!at) return 0.0f;
    DWORD el = GetTickCount() - at;
    if (el >= 1050) return 0.0f;
    return (float)el / 1050.0f;
}
void VRDebugKick()
{
    g_kickAt = GetTickCount();
    g_kickImpSent = false;
    g_kickReadyPending = true;
    g_kickReadyAt = 0;
    g_kickEarlyAt = 0;
    BodyTriggerNativeKick();
    Log("vr: debug Bruticus kick triggered");
}
static int LeftPocket();
static int LeftHipItem();   // the left hand at the belt: -1 nothing, 0 / 1 a pocket, 2 the designator
static bool LeftThrow();
static bool LeftFromHead(float out[3]);
static bool LocateSpace(XrSpace s, XrTime t, XrPosef& out);
static bool BombGrip(int h, bool pressed, bool down);   // the det-pack by the player (PlantByHand): a grip at it
static bool LeverPull(bool down0, bool down1, bool walk, float& stickY);   // a held lever pulled by the hand (LeverByHand)
static bool LeverCancelB();   // the game's B that cancels a lever's pull let go of
static bool LeverStart(bool fresh0, bool fresh1, bool down0, bool down1, int& hand);   // a lever in front taken by the hand (LeverGrabStart)
static bool UpdateTurretGrips(float sq0, float sq1, bool& held, bool& exitX);   // a mounted turret's handles (TurretGrips)
static bool IsMountedTurretNow(DWORD now);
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
    if (!wi || !IsLiveObject(wi)) return;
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
    bool grip = false, fore = false, scopeSet = false, aimSet = false, aimOffSet = false;
    float gunGrip[7] = { 0, 0, 0, 1, 0, 0, 0 }, foregrip[3] = {}, scope[4] = {};   // scope: the lens' right, up, forward, size
    float aimTurn[3] = {};     // AimTurn: the shot's turn off the gun (degrees right, up, projectile roll; right hand's)
    float aimOffset[3] = {};   // AimOffset: bullet origin offset relative to the gun (right, up, forward, m)
} g_wg;
static struct GripCalib {
    volatile bool active = false;
    // the grip being set and the one it started from, as kept (the right hand's: GripAdjust mirrors it for the left)
    float edit[7] = { 0, 0, 0, 1, 0, 0, 0 }, start[7] = { 0, 0, 0, 1, 0, 0, 0 };
    float fore[3] = {}, foreStart[3] = {};   // the front grip being set (as kept) - and set at all (else TwoHandReach)
    bool foreSet = false, foreSetStart = false;
    // what the left grip holds / would take now: 0 nothing, 4 the front grip, 5 bullet origin; grabFrozen: the gun was held still then
    volatile int grab = 0, hover = 0;
    XrVector3f l0p = {}, f0 = {}, m0 = {};
    bool grabFrozen = false;
    // the gun hand's grip held: the gun still at the poses it had then (adjusted, LOCAL); rotate (B): let go, the hand's
    // turn is taken too (else only where it is)
    volatile bool frozen = false;
    bool rotate = false, holdWas = false;
    VRHandPose frozenAim = {}, frozenGrip = {};
    bool aWas = false, bWas = false, yWas = false, gripWas = false, turning = false, told = false;
    DWORD turnAt = 0;
    // the shot's own turn & muzzle offset being set; stickMode (R3 click): 0 = gun, 1 = aim dir + proj tilt, 2 = bullet origin + proj tilt
    float aimEdit[3] = {}, aimStart[3] = {};
    float aimOffEdit[3] = {}, aimOffStart[3] = {};
    int stickMode = 0;
    bool rcWas = false;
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
static std::atomic<int> g_wgVerAtomic{ -1 };
static void GripRefresh()
{
    char cls[128] = "";
    int v = WeaponsInHandName(cls, sizeof cls);
    if (v == g_wgVerAtomic.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g_wgMutex);
    if (v == g_wg.version) return;
    g_wg.version = v;
    g_wgVerAtomic.store(v, std::memory_order_release);
    strcpy_s(g_wg.cls, cls);
    g_wg.grip = g_wg.fore = g_wg.scopeSet = g_wg.aimSet = g_wg.aimOffSet = false;
    g_wg.aimTurn[0] = g_wg.aimTurn[1] = g_wg.aimTurn[2] = 0;
    g_wg.aimOffset[0] = g_wg.aimOffset[1] = g_wg.aimOffset[2] = 0;
    if (!cls[0]) return;
    std::wstring sec = WeaponSection(cls);
    const bool isMeleeOrSpecial =
        !_stricmp(cls, "TnWeaponEnergoSword") || !_stricmp(cls, "TnWeaponOptimusPrimeSword") ||
        !_stricmp(cls, "TnWeaponMegatronSword") || !_stricmp(cls, "TnWeaponBruticusFlameThrower") ||
        !_stricmp(cls, "TnWeaponTRexFlameThrower") || !_stricmp(cls, "TnWeaponFuse") ||
        !_stricmp(cls, "TnWeaponOptimusFuse");
    const bool hasAutoAlignTag = GetPrivateProfileIntW(sec.c_str(), L"AutoAlign", 0, (ModDir() + L"tfocvr.ini").c_str()) >= 2;
    const bool loadGripAndAim = !g_cfg.autoAlignWeapons || hasAutoAlignTag || isMeleeOrSpecial;
    float g[7], f[3], s[4], at[3] = {}, ao[3];
    if (loadGripAndAim) {
        int nAt = ReadIniFloats(sec.c_str(), L"AimTurn", at, 3);
        if (nAt >= 2 && isfinite(at[0]) && isfinite(at[1])) {
            g_wg.aimTurn[0] = remainderf(at[0], 360.0f);
            g_wg.aimTurn[1] = remainderf(at[1], 360.0f);
            g_wg.aimTurn[2] = (nAt >= 3 && isfinite(at[2])) ? remainderf(at[2], 360.0f) : 0.0f;
            g_wg.aimSet = (fabsf(g_wg.aimTurn[0]) + fabsf(g_wg.aimTurn[1]) + fabsf(g_wg.aimTurn[2])) > 0.01f;
        }
        if (ReadIniFloats(sec.c_str(), L"AimOffset", ao, 3) == 3 && isfinite(ao[0]) && isfinite(ao[1]) && isfinite(ao[2])) {
            for (int k = 0; k < 3; k++) g_wg.aimOffset[k] = fminf(fmaxf(ao[k], -0.50f), 0.50f);
            g_wg.aimOffSet = (fabsf(g_wg.aimOffset[0]) + fabsf(g_wg.aimOffset[1]) + fabsf(g_wg.aimOffset[2])) > 0.001f;
        }
    }
    if (ReadIniFloats(sec.c_str(), L"Scope", s, 4) == 4 && s[3] > 0.005f) {
        memcpy(g_wg.scope, s, sizeof s);
        g_wg.scopeSet = true;
    }
    if (loadGripAndAim && ReadIniFloats(sec.c_str(), L"GunGrip", g, 7) == 7 && g[0] * g[0] + g[1] * g[1] + g[2] * g[2] + g[3] * g[3] > 0.5f) {
        memcpy(g_wg.gunGrip, g, sizeof g);
        g_wg.grip = true;
    }
    if (loadGripAndAim && ReadIniFloats(sec.c_str(), L"Foregrip", f, 3) == 3 && f[0] * f[0] + f[1] * f[1] + f[2] * f[2] > 0.0025f) {
        memcpy(g_wg.foregrip, f, sizeof f);
        g_wg.fore = true;
    }
    Log("vr: grip for %s: %s, front grip %s, aim %s (%.1f right, %.1f up, %.1f roll deg)", cls, g_wg.grip ? "its own" : "the global one",
        g_wg.fore ? "its own" : g_cfg.foregripSet ? "the global one" : "TwoHandReach", g_wg.aimSet ? "its own" : "along the gun",
        g_wg.aimTurn[0], g_wg.aimTurn[1], g_wg.aimTurn[2]);
}

static void GripFor(float g[7])
{
    std::lock_guard<std::mutex> lock(g_wgMutex);
    memcpy(g, g_calib.active ? g_calib.edit : g_wg.grip ? g_wg.gunGrip : g_cfg.gunGrip, 7 * sizeof(float));
}

// the front grip (relative to the right grip, aim axes); false: none set (TwoHandReach along the barrel)
static bool ForegripFor(float f[3])
{
    bool have = false;
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        const float* s = g_calib.active ? (g_calib.foreSet ? g_calib.fore : nullptr)
                       : g_wg.fore ? g_wg.foregrip : g_cfg.foregripSet ? g_cfg.foregrip : nullptr;
        if (s) {
            memcpy(f, s, 3 * sizeof(float));
            have = true;
        }
    }
    if (!have && !g_calib.active && BodyWeaponAutoForegrip(f)) have = true;
    if (have && g_handsSwapped) f[0] = -f[0];   // (the gun in the left hand: mirrored)
    return have;
}

// a gun in the right hand (robot form) — stay active while folding/unfolding so zero frame-0 grip jump!
static bool GunInRightHand() { return WeaponsRobotForm() && (!VRRightEmpty() || BodyGunMorph() > 0.12f) && !BodyRightHandFree(); }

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
static bool AimTurnFor(float t[3])
{
    std::lock_guard<std::mutex> lock(g_wgMutex);
    const float* s = g_calib.active ? g_calib.aimEdit : g_wg.aimSet ? g_wg.aimTurn : nullptr;
    t[0] = s ? s[0] : 0.0f;
    t[1] = s ? s[1] : 0.0f;
    t[2] = s ? s[2] : 0.0f;
    return t[0] != 0.0f || t[1] != 0.0f || t[2] != 0.0f;
}

static bool AimOffsetFor(float o[3])
{
    std::lock_guard<std::mutex> lock(g_wgMutex);
    const float* s = g_calib.active ? g_calib.aimOffEdit : g_wg.aimOffSet ? g_wg.aimOffset : nullptr;
    o[0] = s ? s[0] : 0.0f;
    o[1] = s ? s[1] : 0.0f;
    o[2] = s ? s[2] : 0.0f;
    if (g_handsSwapped) o[0] = -o[0];
    return (fabsf(o[0]) + fabsf(o[1]) + fabsf(o[2])) > 0.001f;
}

// LocateEyes: the gun hand's aim turned to where it shoots; when autoAligned, origin stays at physical grip
// so camera.cpp adds BodyWeaponMuzzleInHand() ONCE (eliminating the double muzzle offset bug!).
static VRHandPose ShotPose(const VRHandPose& aim, const VRHandPose& grip)
{
    float t[3] = {}, off[3] = {};
    if (!aim.valid || !(g_calib.active || GunInRightHand())) return aim;
    float autoOff[3] = {};
    const bool autoAligned = !g_calib.active && g_cfg.autoAlignWeapons && BodyWeaponMuzzleOffset(autoOff);
    const bool hasTurn = AimTurnFor(t);
    const bool hasUserOff = AimOffsetFor(off);
    if (!hasTurn && !hasUserOff && !(autoAligned && grip.valid)) return aim;
    VRHandPose s = aim;
    if (autoAligned && grip.valid) {
        // Anchor shot pose at physical controller grip (camera.cpp applies BodyWeaponMuzzleInHand ONCE).
        s.px = grip.px;
        s.py = grip.py;
        s.pz = grip.pz;
    }
    if (hasUserOff) {
        XrQuaternionf aq = { aim.qx, aim.qy, aim.qz, aim.qw };
        XrVector3f right = QRot(aq, { 1, 0, 0 }), up = QRot(aq, { 0, 1, 0 }), fwd = QRot(aq, { 0, 0, -1 });
        s.px += right.x * off[0] + up.x * off[1] + fwd.x * off[2];
        s.py += right.y * off[0] + up.y * off[1] + fwd.y * off[2];
        s.pz += right.z * off[0] + up.z * off[1] + fwd.z * off[2];
    }
    if (hasTurn) {
        const float m = g_handsSwapped ? -1.0f : 1.0f, k = 0.0174533f;
        XrQuaternionf turnQ = QMul(CalAxis({ 0, 1, 0 }, -m * t[0] * k), CalAxis({ 1, 0, 0 }, t[1] * k));
        if (fabsf(t[2]) > 0.01f) turnQ = QMul(turnQ, CalAxis({ 0, 0, -1 }, m * t[2] * k));
        XrQuaternionf q = QMul({ aim.qx, aim.qy, aim.qz, aim.qw }, turnQ);   // (right: -Y, roll around forward -Z)
        s.qx = q.x; s.qy = q.y; s.qz = q.z; s.qw = q.w;
    }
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
    XrVector3f s, f, at, front, mVec, muzzle;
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
    VRHandPose adjAim = c.aim, adjGrip = c.grip;
    if (frozen) {
        c.at = { fg.px, fg.py, fg.pz };
        c.rot = { fa.qx, fa.qy, fa.qz, fa.qw };
        adjAim = fa; adjGrip = fg;
    } else {
        c.at = CalAdd({ c.grip.px, c.grip.py, c.grip.pz }, QRot(rq, c.s));   // (as GripAdjust: the grip shifted)
        c.rot = QMul(rq, c.gq);
        GripAdjust(adjAim, adjGrip);
    }
    c.front = CalAdd(c.at, QRot(c.rot, c.f));
    float ao[3] = {};
    AimOffsetFor(ao);
    XrVector3f aimBaseGun = QRot(QConj(c.rot), CalSub({ adjAim.px, adjAim.py, adjAim.pz }, c.at));
    c.mVec = CalAdd(aimBaseGun, { ao[0], ao[1], -ao[2] });
    c.muzzle = CalAdd(c.at, QRot(c.rot, c.mVec));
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
    float g[7], f[3], at[3], ao[3];
    bool fs;
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        memcpy(g, g_calib.edit, sizeof g);
        memcpy(f, g_calib.fore, sizeof f);
        memcpy(at, g_calib.aimEdit, sizeof at);
        memcpy(ao, g_calib.aimOffEdit, sizeof ao);
        fs = g_calib.foreSet;
    }
    char front[64] = "TwoHandReach";
    if (fs) sprintf_s(front, "%.3f %.3f %.3f m", f[0], f[1], f[2]);
    float ang = 2.0f * acosf(fminf(fabsf(g[3]), 1.0f)) * 57.29578f;
    Log("vr: grip adjustment: %s - turn %.4f %.4f %.4f %.4f (%.1f deg), shift %.3f %.3f %.3f m, front grip %s, the aim "
        "%.1f right %.1f up %.1f roll deg, muzzle %.3f %.3f %.3f m", what, g[0], g[1], g[2], g[3], ang, g[4], g[5], g[6], front, at[0], at[1], at[2], ao[0], ao[1], ao[2]);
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
    float g[7], f[3] = {}, at[3] = {}, ao[3] = {};
    GripFor(g);
    bool fs = ForegripFor(f);
    if (fs && g_handsSwapped) f[0] = -f[0];   // (as kept)
    AimTurnFor(at);
    AimOffsetFor(ao);
    if (g_handsSwapped) ao[0] = -ao[0];       // (as kept)
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        memcpy(g_calib.edit, g, sizeof g);
        memcpy(g_calib.start, g, sizeof g);
        memcpy(g_calib.fore, f, sizeof f);
        memcpy(g_calib.foreStart, f, sizeof f);
        g_calib.foreSet = g_calib.foreSetStart = fs;
        memcpy(g_calib.aimEdit, at, sizeof at);
        memcpy(g_calib.aimStart, at, sizeof at);
        memcpy(g_calib.aimOffEdit, ao, sizeof ao);
        memcpy(g_calib.aimOffStart, ao, sizeof ao);
        g_calib.stickMode = 0;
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
    float dFore = haveLeft ? CalLen(CalSub(lg, c.f)) : 1e9f;
    float dMuz  = haveLeft ? CalLen(CalSub(lg, c.mVec)) : 1e9f;
    int hover = (dMuz < kCalibPick && dMuz <= dFore) ? 5 : (dFore < kCalibPick) ? 4 : 0;
    if (squeeze && !g_calib.gripWas && haveLeft) {   // a new squeeze: takes the front grip or bullet origin if near
        g_calib.grab = hover;
        g_calib.l0p = lg; g_calib.f0 = c.f; g_calib.grabFrozen = frozen;
        const float m = g_handsSwapped ? -1.0f : 1.0f;
        { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.m0 = { m * g_calib.aimOffEdit[0], g_calib.aimOffEdit[1], -g_calib.aimOffEdit[2] }; }
        VRHaptic(0, hover ? 0.5f : 0.15f, hover ? 0.05f : 0.02f);
        if (hover == 5) Log("vr: grip adjustment: the left grip takes the bullet origin (%.1f cm away)", dMuz * 100.0f);
        else if (hover == 4) Log("vr: grip adjustment: the left grip takes the front grip (%.1f cm away)", dFore * 100.0f);
        else Log("vr: grip adjustment: the left grip takes nothing (front %.1f cm, muzzle %.1f cm)", dFore * 100.0f, dMuz * 100.0f);
    } else if (g_calib.grab && (!squeeze || !haveLeft)) {
        const char* relMsg = (g_calib.grab == 5) ? "the bullet origin let go" : "the front grip let go";
        g_calib.grab = 0;
        VRHaptic(0, 0.25f, 0.03f);
        CalibLogSet(relMsg);
    }
    g_calib.gripWas = squeeze;
    const int grab = g_calib.grab;
    g_calib.hover = grab ? grab : hover;
    if (grab == 4) {   // the front grip: where the hand goes, on the gun
        if (g_calib.grabFrozen != frozen) { g_calib.l0p = lg; g_calib.f0 = c.f; g_calib.grabFrozen = frozen; }   // (the gun let go meanwhile)
        XrVector3f nf = CalAdd(g_calib.f0, CalSub(lg, g_calib.l0p));
        CalibSetGun(c.gq, c.s, &nf);
    } else if (grab == 5) {   // bullet origin cyan dot dragged directly in 3D
        const float m = g_handsSwapped ? -1.0f : 1.0f;
        if (g_calib.grabFrozen != frozen) {
            g_calib.l0p = lg; g_calib.f0 = c.f; g_calib.grabFrozen = frozen;
            std::lock_guard<std::mutex> lock(g_wgMutex);
            g_calib.m0 = { m * g_calib.aimOffEdit[0], g_calib.aimOffEdit[1], -g_calib.aimOffEdit[2] };
        }
        XrVector3f nm = CalAdd(g_calib.m0, CalSub(lg, g_calib.l0p));
        auto cl = [](float v) { return fminf(fmaxf(v, -0.50f), 0.50f); };
        std::lock_guard<std::mutex> lock(g_wgMutex);
        g_calib.aimOffEdit[0] = cl(m * nm.x);
        g_calib.aimOffEdit[1] = cl(nm.y);
        g_calib.aimOffEdit[2] = cl(-nm.z);
    }
    // the sticks (nothing held): stickMode 0 turns gun, 1 turns aim direction, 2 moves bullet origin
    float dt = g_calib.turnAt ? (now - g_calib.turnAt) * 0.001f : 0.0f;
    g_calib.turnAt = now;
    if (dt > 0.1f) dt = 0.1f;
    auto axis = [](float v) { return fabsf(v) < 0.25f ? 0.0f : (v - (v > 0 ? 0.25f : -0.25f)) / 0.75f; };
    if (g_calib.stickMode == 1) {   // the aim & projectile tilt: RS X/Y turns ray (8 deg/s), LS X rolls projectile tilt (35 deg/s)
        const float ar = axis(rs.x) * (g_handsSwapped ? -1.0f : 1.0f), au = axis(rs.y);   // (kept as the right hand's)
        const float aroll = axis(ls.x) * (g_handsSwapped ? -1.0f : 1.0f);
        const bool aimTurn = !grab && (ar != 0 || au != 0 || aroll != 0);
        if (aimTurn && dt > 0) {
            std::lock_guard<std::mutex> lock(g_wgMutex);
            g_calib.aimEdit[0] = remainderf(g_calib.aimEdit[0] + ar * 8.0f * dt, 360.0f);
            g_calib.aimEdit[1] = remainderf(g_calib.aimEdit[1] + au * 8.0f * dt, 360.0f);
            g_calib.aimEdit[2] = remainderf(g_calib.aimEdit[2] + aroll * 35.0f * dt, 360.0f);
        }
        if (g_calib.turning && !aimTurn) CalibLogSet("the aim turned by the stick");
        g_calib.turning = aimTurn;
        return;
    } else if (g_calib.stickMode == 2) {   // bullet origin (RS X/Y, LS fwd/back) + projectile tilt (LS left/right)
        const float ar = axis(rs.x) * (g_handsSwapped ? -1.0f : 1.0f);
        const float au = axis(rs.y);
        const float af = axis(ls.y);
        const float aroll = axis(ls.x) * (g_handsSwapped ? -1.0f : 1.0f);
        const bool offMove = !grab && (ar != 0 || au != 0 || af != 0 || aroll != 0);
        if (offMove && dt > 0) {
            auto cl = [](float v) { return fminf(fmaxf(v, -0.50f), 0.50f); };
            std::lock_guard<std::mutex> lock(g_wgMutex);
            g_calib.aimOffEdit[0] = cl(g_calib.aimOffEdit[0] + ar * 0.20f * dt);
            g_calib.aimOffEdit[1] = cl(g_calib.aimOffEdit[1] + au * 0.20f * dt);
            g_calib.aimOffEdit[2] = cl(g_calib.aimOffEdit[2] + af * 0.20f * dt);
            if (aroll != 0)
                g_calib.aimEdit[2] = remainderf(g_calib.aimEdit[2] + aroll * 35.0f * dt, 360.0f);
        }
        if (g_calib.turning && !offMove) CalibLogSet("muzzle origin moved by stick");
        g_calib.turning = offMove;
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

// the right stick click cycles sticks between: 0 = gun, 1 = aim direction, 2 = bullet origin
static void GripCalibAimToggle()
{
    g_calib.stickMode = (g_calib.stickMode + 1) % 3;
    if (g_calib.turning) CalibLogSet("turned by the sticks");
    g_calib.turning = false;
    HintPanelRedraw();
    VRHaptic(1, g_calib.stickMode ? 0.5f : 0.25f, 0.04f);
    static const char* const kModes[3] = {
        "the gun",
        "the aim direction (red line)",
        "the bullet origin (cyan dot, LS fwd/back)"
    };
    Log("vr: grip adjustment: R3 click -> sticks control %s", kModes[g_calib.stickMode]);
}

// Y: back to the grip it started from
static void GripCalibUndo()
{
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        memcpy(g_calib.edit, g_calib.start, sizeof g_calib.edit);
        memcpy(g_calib.fore, g_calib.foreStart, sizeof g_calib.fore);
        memcpy(g_calib.aimEdit, g_calib.aimStart, sizeof g_calib.aimEdit);
        memcpy(g_calib.aimOffEdit, g_calib.aimOffStart, sizeof g_calib.aimOffEdit);
        g_calib.foreSet = g_calib.foreSetStart;
        g_calib.grab = 0;
        g_calib.frozen = false;
    }
    VRHaptic(1, 0.3f, 0.05f);
    CalibLogSet("back to how it was (Y)");
}

// A: the grip as set saved for this weapon ([Weapon.<class>] GunGrip, Foregrip, AimTurn, AimOffset) and in use
static void GripCalibSave()
{
    if (g_calib.frozen) {   // (A with the gun still held: the hand's place taken first)
        CalibFrame c;
        if (CalibLocate(c)) CalibRelease(c);
        else { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.frozen = false; }
    }
    float g[7], f[3], at[3], ao[3];
    bool fs;
    char cls[128];
    {
        std::lock_guard<std::mutex> lock(g_wgMutex);
        memcpy(g, g_calib.edit, sizeof g);
        memcpy(f, g_calib.fore, sizeof f);
        memcpy(at, g_calib.aimEdit, sizeof at);
        memcpy(ao, g_calib.aimOffEdit, sizeof ao);
        fs = g_calib.foreSet;
        strcpy_s(cls, g_wg.cls);
    }
    std::wstring sec = cls[0] ? WeaponSection(cls) : L"VR";
    WriteIniFloats(sec.c_str(), L"GunGrip", g, 7);
    if (g_cfg.autoAlignWeapons) WritePrivateProfileStringW(sec.c_str(), L"AutoAlign", L"2", (ModDir() + L"tfocvr.ini").c_str());
    if (fs) WriteIniFloats(sec.c_str(), L"Foregrip", f, 3);
    const bool aimSet = cls[0] && (fabsf(at[0]) + fabsf(at[1]) + fabsf(at[2])) > 0.05f;   // (the aim: per weapon only)
    const bool aimOffSet = cls[0] && (fabsf(ao[0]) + fabsf(ao[1]) + fabsf(ao[2])) > 0.002f;
    if (cls[0]) {
        if (aimSet) WriteIniFloats(sec.c_str(), L"AimTurn", at, fabsf(at[2]) > 0.05f ? 3 : 2);
        else WritePrivateProfileStringW(sec.c_str(), L"AimTurn", nullptr, (ModDir() + L"tfocvr.ini").c_str());
        if (aimOffSet) WriteIniFloats(sec.c_str(), L"AimOffset", ao, 3);
        else WritePrivateProfileStringW(sec.c_str(), L"AimOffset", nullptr, (ModDir() + L"tfocvr.ini").c_str());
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
            g_wg.aimTurn[2] = aimSet ? at[2] : 0.0f;
            g_wg.aimOffSet = aimOffSet;
            g_wg.aimOffset[0] = aimOffSet ? ao[0] : 0.0f;
            g_wg.aimOffset[1] = aimOffSet ? ao[1] : 0.0f;
            g_wg.aimOffset[2] = aimOffSet ? ao[2] : 0.0f;
        } else {
            memcpy(g_cfg.gunGrip, g, sizeof g);
            if (fs) { memcpy(g_cfg.foregrip, f, sizeof f); g_cfg.foregripSet = 1; }
        }
    }
    CalibLogSet("saved (A)");
    { std::lock_guard<std::mutex> lock(g_wgMutex); g_calib.active = g_calib.frozen = false; g_calib.grab = 0; }
    VRHaptic(0, 0.8f, 0.15f);
    VRHaptic(1, 0.8f, 0.15f);
    Log("vr: grip saved in [%ls]%s%s%s", sec.c_str(), fs ? " with the front grip" : "", aimSet ? ", the aim turned off the gun" : "",
        aimOffSet ? ", with bullet origin offset" : "");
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
    WritePrivateProfileStringW(sec.c_str(), L"AimOffset", nullptr, ini.c_str());
    { std::lock_guard<std::mutex> lock(g_wgMutex); g_wg.version = -1; }
    g_wgVerAtomic.store(-1, std::memory_order_release);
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

// VRChat / Boneworks-style one-button T-Pose Body & Arm Auto-Calibration:
// Stand straight, spread both arms wide into a T-pose, and press BOTH triggers (LT + RT) -> measures real arm span,
// shoulder-to-wrist ArmLength, ShoulderWidth, and real standing eye height (PlayerHeight) and saves live to tfocvr.ini.
static struct {
    bool active;
    bool trigArm;
    bool bWas;
    float liveSpan;
    float liveEyeH;
    DWORD redrawAt;
} g_tpose;

static bool TPoseMeasure(float& outSpan, float& outEyeH)
{
    XrTime t = g_lastDisplayTime.load();
    if (!t || !xr.gripSpace[0] || !xr.gripSpace[1]) return false;
    VRHandPose g0, g1;
    if (!LocateHandPose(xr.gripSpace[0], t, g0) || !LocateHandPose(xr.gripSpace[1], t, g1)) return false;
    float dx = g1.px - g0.px, dy = g1.py - g0.py, dz = g1.pz - g0.pz;
    float span = sqrtf(dx * dx + dy * dy + dz * dz);
    outSpan = fminf(fmaxf(span, 0.85f), 2.35f);
    // Exact floor-to-eye height via OpenXR STAGE space when supported; else anatomical ratio (~0.94 * grip-span).
    float eyeH = 0.0f;
    if (xr.stageSpace) {
        XrSpaceLocation vloc = { XR_TYPE_SPACE_LOCATION };
        if (XR_SUCCEEDED(xrLocateSpace(xr.viewSpace, xr.stageSpace, t, &vloc)) &&
            (vloc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
            vloc.pose.position.y > 0.85f && vloc.pose.position.y < 2.30f) {
            eyeH = vloc.pose.position.y;
        }
    }
    if (eyeH < 0.85f) eyeH = fminf(fmaxf((outSpan + 0.16f) * 0.935f, 1.40f), 2.05f);
    outEyeH = eyeH;
    return true;
}

static void TPoseToggle(bool on)
{
    if (!on) {
        if (g_tpose.active) {
            g_tpose.active = false;
            Log("vr: T-Pose body calibration cancelled");
        }
        return;
    }
    g_tpose = {};
    g_tpose.active = true;
    g_tpose.trigArm = false;
    g_tpose.bWas = true;
    TPoseMeasure(g_tpose.liveSpan, g_tpose.liveEyeH);
    HintPanelPlace();
    VRHaptic(0, 0.35f, 0.05f);
    VRHaptic(1, 0.35f, 0.05f);
    Log("vr: T-Pose body calibration started (spread arms wide and squeeze BOTH triggers LT+RT)");
}

static void TPoseCapture()
{
    float span = 1.60f, eyeH = 1.65f;
    if (!TPoseMeasure(span, eyeH)) {
        Log("vr: T-Pose capture failed (controllers not tracked)");
        g_tpose.active = false;
        return;
    }
    const float shW = fminf(fmaxf(span * 0.22f, 0.28f), 0.48f);
    const float armL = fminf(fmaxf((span - shW) * 0.50f, 0.42f), 0.92f);
    const float shDrop = fminf(fmaxf(eyeH * 0.125f, 0.16f), 0.28f);
    std::wstring ini = ModDir() + L"tfocvr.ini";
    auto writeF = [&](const wchar_t* sec, const wchar_t* key, float val) {
        wchar_t buf[32];
        swprintf_s(buf, L"%.2f", val);
        WritePrivateProfileStringW(sec, key, buf, ini.c_str());
    };
    writeF(L"VR", L"PlayerHeight", eyeH);
    writeF(L"VR", L"UserArmSpan", span);
    writeF(L"VR", L"ArmLength", armL);
    writeF(L"VR", L"ShoulderWidth", shW);
    writeF(L"VR", L"ShoulderDrop", shDrop);
    // Clear stale per-character ArmLength override on active character so calibrated length applies immediately!
    std::wstring csec = ConfigCharacterSection();
    if (!csec.empty()) {
        wchar_t cur[32] = {};
        if (GetPrivateProfileStringW(csec.c_str(), L"ArmLength", L"", cur, 32, ini.c_str()) > 0)
            WritePrivateProfileStringW(csec.c_str(), L"ArmLength", nullptr, ini.c_str());
    }
    g_cfg.playerHeight = eyeH;
    g_cfg.userArmSpan = span;
    g_cfg.armLength = armL;
    g_cfg.shoulderWidth = shW;
    g_cfg.shoulderDrop = shDrop;
    g_tpose.active = false;
    CameraSnapFloorScale();
    VRHaptic(0, 0.85f, 0.14f);
    VRHaptic(1, 0.85f, 0.14f);
    Log("vr: T-Pose body calibration SAVED: span=%.2f m -> ArmLength=%.2f m, ShoulderWidth=%.2f m, ShoulderDrop=%.2f m, PlayerHeight=%.2f m",
        span, armL, shW, shDrop, eyeH);
}

void VRDebugTPose(int action)
{
    if (action == 1) TPoseToggle(true);
    else if (action == 2) TPoseCapture();
    else TPoseToggle(false);
}

static bool TwoHandGun()
{
    return g_cfg.twoHanded && !BodyIsBruticus() && !BodyIsGrimlock() && !WeaponsSwordDuel() && WeaponsRobotForm() && !WheelIsOpen() && !VRRightEmpty() && !BodyRightHandFree();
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
    int lastWgVer = -1;
    bool wasCalib = false;
    XrQuaternionf smooth = { 0, 0, 0, 1 };
    XrVector3f rear = {};
    DWORD logAt = 0;
    // Physical VR weapon recoil state (spring-damped kickback + muzzle pitch rise + slight roll flutter)
    float recPitch = 0.0f, recPitchVel = 0.0f;
    float recBack  = 0.0f, recBackVel  = 0.0f;
    float recYaw   = 0.0f, recYawVel   = 0.0f;
    unsigned lastShotSeq = 0;
    bool shotTrackerLive = false;
    bool wasTrig = false;
    float prevRumble = 0.0f;
    DWORD lastKickAt = 0;
    unsigned rng = 0x5EED1234u;
} g_gp;
// g_fireTriggerDown moved above VRHapticHit

// The right hand's aim and grip poses (LOCAL) as the gun is held (LocateEyes, every located frame): the two-handed
// hold's turn and the smoothing applied about the grip.
static void GunPoseApply(VRHandPose& aim, VRHandPose& grip, const VRHandPose& left, const XrPosef& head, XrTime t)
{
    bool gun = TwoHandGun();
    if (!gun) g_twoHand = false;
    if (!aim.valid || !grip.valid || !gun) { g_gp.filtered = g_gp.damped = false; g_gp.t = t; return; }
    const int curWgVer = g_wgVerAtomic.load(std::memory_order_acquire);
    if (curWgVer != g_gp.lastWgVer || g_calib.active != g_gp.wasCalib) {
        g_gp.lastWgVer = curWgVer;
        g_gp.wasCalib = g_calib.active;
        g_gp.filtered = false;
        g_gp.damped = false;
        g_gp.recPitch = g_gp.recPitchVel = g_gp.recBack = g_gp.recBackVel = g_gp.recYaw = g_gp.recYawVel = 0.0f;
    }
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

    // Physical VR Weapon Recoil (Alyx / Pavlov / Boneworks): genuine kickback & muzzle climb on shot,
    // strongly damped & stabilized when gripping the foregrip with two hands!
    const float recScale = std::min(std::max(g_cfg.recoilScale, 0.0f), 2.5f);
    if (recScale > 0.01f && !BodyIsBruticus() && !BodyIsGrimlock() && !WeaponsSwordDuel() && !VRRightEmpty() && !CameraSceneOn()) {
        bool heavy = false;
        unsigned seq = WeaponsShotCount(&heavy);
        DWORD nowR = GetTickCount();
        bool kick = false;
        if (seq != g_gp.lastShotSeq) {
            if (seq > g_gp.lastShotSeq) kick = true;
            g_gp.lastShotSeq = seq;
            g_gp.shotTrackerLive = true;
        } else if (!g_gp.shotTrackerLive) {
            // Fallback for weapons without clip ammo counter (infinite energy/turret weapons)
            bool trig = g_fireTriggerDown.load() > 110;
            float rmb = std::max(g_rumble[0].load(), g_rumble[1].load());
            if (trig && ((!g_gp.wasTrig && nowR - g_gp.lastKickAt >= 75) ||
                         ((rmb > g_gp.prevRumble + 0.06f || rmb > 0.14f) && nowR - g_gp.lastKickAt >= 90))) {
                kick = true;
            }
            g_gp.wasTrig = trig;
            g_gp.prevRumble = rmb;
        }
        if (kick && nowR - g_gp.lastKickAt >= 45) {
            g_gp.lastKickAt = nowR;
            // Classify heavy/punchy weapons by class name or _WeaponType == 2
            char wn[96] = {};
            WeaponsInHandName(wn, sizeof wn);
            float wMul = heavy ? 1.45f : 1.0f;
            if (strstr(wn, "Shotgun") || strstr(wn, "Scatter") || strstr(wn, "Launcher") ||
                strstr(wn, "Cannon") || strstr(wn, "Sniper") || strstr(wn, "Riot")) wMul = 1.65f;
            else if (strstr(wn, "Pistol") || strstr(wn, "SubMachine") || strstr(wn, "SMG")) wMul = 0.85f;
            const float scopeMul = VRSniperScopeActive() ? 0.55f : 1.0f;
            const float amp = recScale * wMul * scopeMul;
            // Two-handed stabilization: noticeably tighter muzzle climb & faster recovery
            const float pitchMul = two ? 0.38f : 1.0f;
            const float backMul  = two ? 0.55f : 1.0f;
            const float yawMul   = two ? 0.25f : 1.0f;
            g_gp.rng = g_gp.rng * 1664525u + 1013904223u;
            float rnd = ((float)((g_gp.rng >> 16) & 0xFFFF) / 32767.5f) - 1.0f;   // [-1, 1]
            g_gp.recPitchVel += (1.15f * amp * pitchMul);       // rad/s upward muzzle kick (+X rotation)
            g_gp.recBackVel  += (0.34f * amp * backMul);        // m/s backward push (+Z local)
            g_gp.recYawVel   += (0.22f * rnd * amp * yawMul);   // subtle horizontal jitter
            if (two && g_cfg.weaponHaptics <= 0) VRHaptic(0, std::min(0.18f + 0.12f * wMul, 0.45f), 0.025f);
            static int s_recLogN = 0;
            if (s_recLogN < 8) {
                s_recLogN++;
                Log("vr: physical recoil #%d (%s, %s, amp=%.2f, pitchMul=%.2f, src=%s)",
                    s_recLogN, wn[0] ? wn : "?", two ? "2-hand" : "1-hand", amp, pitchMul,
                    g_gp.shotTrackerLive ? "ammo" : "fallback");
            }
        }
        if (dt > 0.0f && (fabsf(g_gp.recPitch) + fabsf(g_gp.recPitchVel) + fabsf(g_gp.recBack) + fabsf(g_gp.recBackVel) > 1e-4f)) {
            const float omega = two ? 26.0f : 18.0f;   // rad/s spring natural frequency
            const float damp  = 2.0f * 0.84f * omega;
            // Semi-implicit Euler in small substeps for guaranteed stability at any framerate
            float hdt = std::min(dt, 0.04f);
            g_gp.recPitchVel += (-omega * omega * g_gp.recPitch - damp * g_gp.recPitchVel) * hdt;
            g_gp.recPitch = std::min(std::max(g_gp.recPitch + g_gp.recPitchVel * hdt, -0.05f), 0.24f);
            g_gp.recBackVel  += (-omega * omega * g_gp.recBack  - damp * g_gp.recBackVel) * hdt;
            g_gp.recBack  = std::min(std::max(g_gp.recBack  + g_gp.recBackVel  * hdt, -0.008f), 0.045f);
            g_gp.recYawVel   += (-omega * omega * g_gp.recYaw   - damp * g_gp.recYawVel) * hdt;
            g_gp.recYaw   = std::min(std::max(g_gp.recYaw   + g_gp.recYawVel   * hdt, -0.06f), 0.06f);

            // Apply recoil rotation (pitch up around local +X, slight yaw around local +Y) & kickback (+Z)
            XrQuaternionf qP = { sinf(g_gp.recPitch * 0.5f), 0.0f, 0.0f, cosf(g_gp.recPitch * 0.5f) };
            XrQuaternionf qY = { 0.0f, sinf(g_gp.recYaw * 0.5f), 0.0f, cosf(g_gp.recYaw * 0.5f) };
            q = QMul(q, QMul(qY, qP));
            XrVector3f kb = QRot(q, { 0.0f, 0.0f, g_gp.recBack });
            rear.x += kb.x; rear.y += kb.y; rear.z += kb.z;
        }
    } else {
        g_gp.recPitch = g_gp.recPitchVel = g_gp.recBack = g_gp.recBackVel = g_gp.recYaw = g_gp.recYawVel = 0.0f;
    }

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
    {
        std::lock_guard<std::mutex> lock(g_hapticMutex);
        std::swap(xr.hand[0], xr.hand[1]);                 // (haptics go to the hand they are meant for)
        std::swap(g_hapticBusyUntil[0], g_hapticBusyUntil[1]);
        if (g_offHandSuppressHand >= 0) g_offHandSuppressHand ^= 1;
    }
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
bool VRDesignatorOn() { return DesignatorOn(); }
static bool DesignatorShown() { return g_cfg.designator && DesignatorKnown() && g_desigHas.load() && !g_desigHeld.load(); }

bool VRDesignatorTip(float local[3])
{
    if (!g_desigHeld && !DesignatorOn()) return false;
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

static std::atomic<bool> g_brutSlamAimOn{false};
static std::atomic<DWORD> g_brutSlamAimAt{0};

// [VR] 3-Phase Mechanical Servo Haptics during transformation (TransformMode 1 & 2):
// Phase 1 (start): crisp symmetrical joint-unlock click
// Phase 2 (mid 12..80%): alternating L/R hydraulic servo cascade every 90 ms
// Phase 3 (end >=82%): heavy mechanical chassis lock-in thump (scaled for Grimlock / Bruticus)
static void UpdateTransformHaptics(bool gameplay, DWORD now)
{
    static bool  s_wasActive = false;
    static bool  s_lockFired = false;
    static DWORD s_lastServoAt = 0;
    static int   s_servoSide = 0;
    if (!gameplay || g_cfg.transformMode <= 0 || CameraSceneOn()) {
        s_wasActive = false;
        s_lockFired = false;
        return;
    }
    const bool act = WeaponsTransforming();
    const float prog = std::min(std::max(WeaponsTransformProgress(), 0.0f), 1.0f);
    const float wMul = BodyIsBruticus() ? 1.30f : (BodyIsGrimlock() || WeaponsTRexForm()) ? 1.20f : 1.0f;

    if (act && !s_wasActive) {
        s_wasActive = true;
        s_lockFired = false;
        s_lastServoAt = now;
        s_servoSide = 0;
        const float amp = std::min(0.45f * wMul, 1.0f);
        VRHaptic(0, amp, 0.035f);
        VRHaptic(1, amp, 0.035f);
        Log("vr: transform haptics start (mode=%d, toVeh=%d, wMul=%.2f)",
            g_cfg.transformMode, WeaponsTransformToVehicle() ? 1 : 0, wMul);
    } else if (act) {
        if (prog >= 0.12f && prog <= 0.80f && now - s_lastServoAt >= 90) {
            s_lastServoAt = now;
            s_servoSide ^= 1;
            const float bell = sinf(prog * 3.14159265f);
            const float amp = std::min((0.18f + 0.20f * bell) * wMul, 0.90f);
            VRHaptic(s_servoSide, amp, 0.025f);
        }
        if (prog >= 0.82f && !s_lockFired) {
            s_lockFired = true;
            const float amp = std::min(0.68f * wMul, 1.0f);
            VRHaptic(0, amp, 0.075f);
            VRHaptic(1, amp, 0.075f);
        }
    } else if (s_wasActive) {
        if (!s_lockFired) {
            const float amp = std::min(0.68f * wMul, 1.0f);
            VRHaptic(0, amp, 0.075f);
            VRHaptic(1, amp, 0.075f);
        }
        s_wasActive = false;
        s_lockFired = false;
    }
}

// Unified dual-hand menu pointer & world-locked screen state shared between UpdateInput and PresentFrame
static std::atomic<int>   g_menuHand{ 1 };
static std::atomic<bool>  g_menuRayOnPanel{ false };
static std::atomic<bool>  g_menuRecenterReq{ false };
static std::atomic<float> g_menuWheelPending{ 0.0f };
static std::atomic<bool>  g_menuPtrBtnDown[2] = {};
static std::atomic<DWORD> g_panoHideUntil{ 0 };
static std::mutex g_panoCapMutex;
static char g_panoCapPrefix[64] = {};
static int g_panoCapFace = -1;

static float TakeMenuWheelDelta() { return g_menuWheelPending.exchange(0.0f); }

void VRStartPanoCap(const char* prefix)
{
    g_panoHideUntil = GetTickCount() + 450;
    if (!prefix || !*prefix) return;
    std::lock_guard<std::mutex> lock(g_panoCapMutex);
    const char* hash = strrchr(prefix, '#');
    if (hash) {
        size_t len = (size_t)(hash - prefix);
        if (len >= sizeof(g_panoCapPrefix)) len = sizeof(g_panoCapPrefix) - 1;
        memcpy(g_panoCapPrefix, prefix, len);
        g_panoCapPrefix[len] = 0;
        g_panoCapFace = atoi(hash + 1);
    } else {
        strncpy_s(g_panoCapPrefix, prefix, sizeof(g_panoCapPrefix) - 1);
        g_panoCapFace = 0;
    }
}

bool VRPanoCapHideOverlay()
{
    return (int)(g_panoHideUntil.load() - GetTickCount()) > 0;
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
        static bool waitRelease = false;
        static bool wasMovie = false;
        const bool face = GetBool(xr.btn[kB]) || GetBool(xr.btn[kY]);
        if (!movie) {
            skipAt = 0;
            skipDone = false;
            waitRelease = false;
        } else {
            if (!wasMovie && face) waitRelease = true;
            if (waitRelease && !face) waitRelease = false;
            if (waitRelease || !face) {
                skipAt = 0;
                skipDone = false;
            } else {
                if (!skipAt) skipAt = now;
                if (!skipDone && now - skipAt >= (DWORD)(std::max(g_cfg.skipHold, 0.0f) * 1000.0f)) {
                    skipDone = true;
                    MovieSkip();
                    VRHaptic(0, 0.5f, 0.08f);
                    VRHaptic(1, 0.5f, 0.08f);
                }
            }
        }
        wasMovie = movie;
    }
    ApplyHandSwap(g_cfg.swapHands && gameplay && WeaponsRobotForm() && BodyGunSide() == 0);
    static DWORD cfgAt;   // tfocvr.ini edited (the settings menu, or by hand): applied live
    if (now - cfgAt > 500) { cfgAt = now; ConfigReloadIfChanged(); ApplyFpsCap(); ApplyPhysicsStep(); }

    // The VR settings menu opens directly from the real in-game Pause Menu / Main Menu (docked "НАСТРОЙКИ VR" button
    // via laser+trigger, or Y hotkey), or via Menu+A in gameplay; Menu / B / cutscene closes it cleanly.
    // While it is open the game gets an empty pad so clicks never leak into the Pause/Main menu behind it.
    const bool pauseMenu = (CameraHeldPair() || (CameraInGameplay() && UIMenuCapturesInput())) && !StoreInUse() && !MovieAnyPlaying();
    const bool mainMenu  = (!StereoActive() || CameraLiveMenuRoomActive()) && !CameraInGameplay() && !MovieAnyPlaying();
    const bool loadingMenu = !CameraInGameplay() && !MoviePlaying();
    const bool storeMenu = CameraHeldPair() && StoreInUse() && !MovieAnyPlaying();
    const bool gameMenu  = pauseMenu || mainMenu;
    const bool pointerMenu = gameMenu || storeMenu;
    // Dual-hand auto switch on fresh trigger press inside any native menu
    {
        static bool s_trigWas[2] = {};
        for (int h = 0; h < 2; ++h) {
            bool down = GetFloat(xr.trigger[h]) > 0.55f;
            if (pointerMenu && !SettingsIsOpen() && down && !s_trigWas[h]) {
                g_menuHand = h;
            }
            g_menuPtrBtnDown[h] = down;
            s_trigWas[h] = down;
        }
    }
    bool menuBtn = GetBool(xr.btn[kMenu]);
    bool yBtnNow = GetBool(xr.btn[kY]);
    bool bBtnNow = GetBool(xr.btn[kB]);
    const bool ccMode = CustomCharActive();
    static bool s_yMenuWas = false, s_bMenuWas = false;
    bool vrBtnAction = false;
    int vrBtnWhich = g_menuVrBtnClick.exchange(0);
    vrBtnAction = (vrBtnWhich != 0);
    {
        DWORD p2 = g_wristPulse2At.load(std::memory_order_relaxed);
        if (p2 && (int)(now - p2) >= 0) {
            g_wristPulse2At.store(0, std::memory_order_relaxed);
            ApplyHaptic(g_wristPulse2Right.load(std::memory_order_relaxed), 0.85f, 0.042f, 320.0f, true);
            ApplyHaptic(g_wristPulse2Left.load(std::memory_order_relaxed), 0.56f, 0.034f, 260.0f, true);
        }
    }
    long dbgSet = InterlockedExchange(&g_dbgSettings, -1);
    long dbgTab = InterlockedExchange(&g_dbgSetTab, -1);
    long dbgSub = InterlockedExchange(&g_dbgSetSubView, -1);
    if (!SettingsIsOpen() &&
        (((gameMenu || loadingMenu) && (vrBtnAction || (yBtnNow && !s_yMenuWas && !ServerBrowserIsOpen() && !ccMode))) ||
         ((gameplay || loadingMenu) && menuBtn && GetBool(xr.btn[kA]) && !g_in.menuCombo) ||
         ((gameplay || gameMenu || loadingMenu) && dbgSet == 1))) {
        SettingsOpen();
        if (vrBtnWhich == 2) SettingsSetTab(kVRMenuNetTab, 0);
        else if (dbgTab >= 0) SettingsSetTab((int)dbgTab, (int)dbgSub);
        g_in.menuCombo = menuBtn;
    } else if (SettingsIsOpen() && dbgSet == 1 && (dbgTab >= 0 || dbgSub >= 0)) {
        if (dbgTab >= 0) SettingsSetTab((int)dbgTab, (int)dbgSub);
        else if (dbgSub >= 0) SettingsSetTab(kVRMenuNetTab, (int)dbgSub);
    } else if (SettingsIsOpen() &&
               ((menuBtn && !g_in.menuWas) ||
                ((gameplay || gameMenu || loadingMenu) && bBtnNow && !s_bMenuWas) ||
                (!gameplay && !gameMenu && !loadingMenu) ||
                dbgSet == 0)) {
        SettingsClose();
        g_in.menuCombo = menuBtn;
    }
    static bool s_vrWasGameplay = false;
    if (gameplay && !s_vrWasGameplay) VRCloseOverlaysOnTravel();
    s_vrWasGameplay = gameplay;
    s_yMenuWas = yBtnNow;
    s_bMenuWas = bBtnNow;
    if (SettingsIsOpen()) SettingsUpdate(now);
    if (SettingsIsOpen() || VrKeyboardIsOpen()) {
        g_duelBlocking = false;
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
        g_in.pullLatched[0] = g_in.pullLatched[1] = false;
        g_crouchStickAxis = 0.0f;
        g_climbGrip[0] = g_climbGrip[1] = false;
        g_bonelabSprint01 = 0.0f;
        g_leftStickX = 0.0f; g_leftStickY = 0.0f;
        g_adsHeld = false;
        if (WheelIsOpen()) WheelCloseRight(false);
        std::lock_guard<std::mutex> lock(g_padMutex);
        g_pad = {};
        g_padTick = now;
        return;
    }
    UpdateTransformHaptics(gameplay, now);
    XINPUT_GAMEPAD p = {};
    XrVector2f ls = GetStick(xr.stick[0]), rs = GetStick(xr.stick[1]);
    const bool stickMenu = !gameplay || UIMenuCapturesInput() || StoreInUse();
    StickToShorts(ls, p.sThumbLX, p.sThumbLY, !stickMenu, stickMenu);
    StickToShorts(rs, p.sThumbRX, p.sThumbRY, false, stickMenu);
    if (g_cfg.logFps) {
        float r = sqrtf(ls.x * ls.x + ls.y * ls.y);
        static DWORD lastStickLog;
        if (r > 0.05f && now - lastStickLog >= 250) {
            lastStickLog = now;
            Log("vr: L-stick raw (%.3f, %.3f) r=%.3f -> out (%d, %d) [dz=%.2f outer=%.2f]",
                ls.x, ls.y, r, (int)p.sThumbLX, (int)p.sThumbLY, g_cfg.stickDeadzone, g_cfg.stickOuterDeadzone);
        }
    }
    p.bLeftTrigger = (BYTE)(std::min(GetFloat(xr.trigger[0]), 1.0f) * 255.0f);
    p.bRightTrigger = (BYTE)(std::min(GetFloat(xr.trigger[1]), 1.0f) * 255.0f);
    const bool hoveringVrBtn = (gameMenu && g_menuVrBtnHover.load()) || (ccMode && g_ccVrBtnHover.load());
    const bool ccActiveInteractive = ccMode && !CustomCharIsModal() && !SettingsIsOpen() && !VrKeyboardIsOpen();
    const bool menuPtrHit = pointerMenu && !SettingsIsOpen() && (g_menuRayOnPanel.load() || hoveringVrBtn);
    const bool wristAimNow = g_wristAimingDock.load(std::memory_order_relaxed) && !pointerMenu && !gameMenu && !SettingsIsOpen();
    if (menuPtrHit) {
        if (g_menuHand.load() == 0) p.bLeftTrigger = 0;
        else p.bRightTrigger = 0;
        if (pauseMenu && (GetFloat(xr.trigger[g_menuHand.load()]) > 0.5f)) g_in.afterMenu = true;
    } else if (wristAimNow) {
        if (!VRHandsSwapped()) p.bRightTrigger = 0;
        else p.bLeftTrigger = 0;
    }
    // Right stick Y scrolls native Scaleform menus smoothly while laser points at screen
    static DWORD s_ccTickAt = 0;
    float ccDt = s_ccTickAt ? std::min(0.05f, std::max(0.001f, (now - s_ccTickAt) * 0.001f)) : 0.016f;
    s_ccTickAt = now;
    if (ccActiveInteractive) {
        CustomCharVRState ccSt = {};
        CustomCharGetVRState(ccSt);
        CustomCharAdjustCamera(rs.x, rs.y, ccSt.rayOnWing, ccDt);
        if (ccSt.rayOnWing && fabsf(rs.y) > 0.35f) {
            static DWORD s_ccWheelAt = 0;
            if (now - s_ccWheelAt >= 90) {
                s_ccWheelAt = now;
                g_menuWheelPending = rs.y > 0.0f ? 3.0f : -3.0f;
            }
        }
        p.sThumbRX = 0;
        p.sThumbRY = 0;
    } else if (pointerMenu && !SettingsIsOpen() && !hoveringVrBtn && g_menuRayOnPanel.load() && fabsf(rs.y) > 0.35f) {
        static DWORD s_wheelAt = 0;
        if (now - s_wheelAt >= 90) {
            s_wheelAt = now;
            g_menuWheelPending = rs.y > 0.0f ? 3.0f : -3.0f;
        }
        p.sThumbRY = 0;
    }
    if (g_in.afterMenu) {   // (the menu's last press is no jump, shot, or stray pause click)
        if (GetBool(xr.btn[kA]) || bBtnNow || yBtnNow || p.bRightTrigger > 76 || p.bLeftTrigger > 76) {
            p.bRightTrigger = 0;
            p.bLeftTrigger = 0;
        } else g_in.afterMenu = false;
    }
    if (GetBool(xr.btn[kA]) && !g_in.afterMenu && !hoveringVrBtn && !wristAimNow) p.wButtons |= XINPUT_GAMEPAD_A;
    if (GfxAutoConfirmModalActive()) {
        static int s_autoPromptTick = 0;
        if ((s_autoPromptTick & 7) < 4) p.wButtons |= XINPUT_GAMEPAD_A;
        s_autoPromptTick++;
        g_in.afterMenu = true;
    }
    if (GetBool(xr.btn[kX]) && !LeverInteractionActive() && !LeverNearPlayer()) p.wButtons |= XINPUT_GAMEPAD_X;
    bool b = bBtnNow && !(g_in.afterMenu && gameMenu), y = yBtnNow && (!gameMenu || ServerBrowserIsOpen() || ccActiveInteractive);
    bool lClick = GetBool(xr.btn[kLClick]), rClick = GetBool(xr.btn[kRClick]);
    // L3 click recenters the world-locked Main/Pause Menu screen in front of the player
    {
        static bool s_lClickMenuWas = false;
        if (gameMenu && !SettingsIsOpen() && !ccActiveInteractive && lClick) {
            if (!s_lClickMenuWas) g_menuRecenterReq = true;
            lClick = false;
        }
        s_lClickMenuWas = GetBool(xr.btn[kLClick]);
    }
    if (!gameplay) {
        g_duelBlocking = false;
        VoiceSetRadioPtt(false);
        const bool gL = GetFloat(xr.grip[0]) > 0.6f;
        const bool gR = GetFloat(xr.grip[1]) > 0.6f;
        if (g_in.wasGameplay) {
            g_in.menuGripLock[0] = gL;
            g_in.menuGripLock[1] = gR;
            g_in.wasGameplay = false;
        }
        if (!gL) g_in.menuGripLock[0] = false;
        if (!gR) g_in.menuGripLock[1] = false;
        static DWORD s_ccGripGraceUntil = 0;
        if (ccMode) s_ccGripGraceUntil = now + 450u;
        const bool ccBlockGrips = ccMode || ((int)(s_ccGripGraceUntil - now) > 0);
        bool menuUp = UIMenuCapturesInput() || StoreInUse() || ServerBrowserIsOpen();
        if (b && (menuUp || !CameraCutsceneSkipBlocked())) p.wButtons |= XINPUT_GAMEPAD_B;
        if (y && !ccActiveInteractive) p.wButtons |= XINPUT_GAMEPAD_Y;
        if (menuUp && !ccBlockGrips && gL && !g_in.menuGripLock[0]) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        if (menuUp && !ccBlockGrips && gR && !g_in.menuGripLock[1]) p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
        if (ccActiveInteractive) {
            XrPosef pL = {}, pR = {}, pHead = {};
            float lp[3] = {}, rp[3] = {}, hr[3] = { 1.0f, 0.0f, 0.0f };
            XrTime lt = g_lastDisplayTime.load();
            bool okL = lt && xr.gripSpace[0] && LocateSpace(xr.gripSpace[0], lt, pL);
            bool okR = lt && xr.gripSpace[1] && LocateSpace(xr.gripSpace[1], lt, pR);
            if (lt && xr.viewSpace && LocateSpace(xr.viewSpace, lt, pHead)) {
                XrVector3f right = QRot(pHead.orientation, { 1.0f, 0.0f, 0.0f });
                float len = sqrtf(right.x * right.x + right.z * right.z);
                if (len > 1e-4f) { hr[0] = right.x / len; hr[1] = 0.0f; hr[2] = right.z / len; }
            }
            if (okL) { lp[0] = pL.position.x; lp[1] = pL.position.y; lp[2] = pL.position.z; }
            if (okR) { rp[0] = pR.position.x; rp[1] = pR.position.y; rp[2] = pR.position.z; }
            CustomCharApplyTurntable(gL && okL && !g_in.menuGripLock[0], gR && okR && !g_in.menuGripLock[1], lp, rp, ccDt, hr);
            static bool s_ccWasA = false, s_ccWasB = false, s_ccWasX = false, s_ccWasR3 = false;
            bool aDown = GetBool(xr.btn[kA]) && !hoveringVrBtn && !g_in.afterMenu;
            bool xDown = GetBool(xr.btn[kX]);
            if (aDown && !s_ccWasA) CustomCharNotifyPhysicalA();
            if (b && !s_ccWasB) CustomCharNotifyPhysicalB();
            if (xDown && !s_ccWasX) CustomCharNotifyPhysicalX();
            if (rClick && !s_ccWasR3) g_menuRecenterReq = true;
            s_ccWasA = aDown; s_ccWasB = b; s_ccWasX = xDown; s_ccWasR3 = rClick;
            CustomCharPollGamePad(p.wButtons);
            for (int hh = 0; hh < 2; ++hh) {
                float hAmp = 0.0f, hSec = 0.0f;
                if (CustomCharTakeHaptic(hh, hAmp, hSec)) VRHaptic(hh, hAmp, hSec);
            }
        } else if (ccMode) {
            float z3[3] = {};
            CustomCharApplyTurntable(false, false, z3, z3, ccDt);
        }
        if (lClick && !(ccActiveInteractive && CustomCharIsOverview())) p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
        static int s_cutXformPulse = 0;
        if (!movie && !menuUp && CameraInCutscene() && TransformGesture(gL && !g_in.menuGripLock[0], gR && !g_in.menuGripLock[1]))
            s_cutXformPulse = 8;
        if (s_cutXformPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB; s_cutXformPulse--; }
        if (rClick && !ServerBrowserIsOpen() && !ccActiveInteractive) {
            p.wButtons |= (XINPUT_GAMEPAD_RIGHT_THUMB | XINPUT_GAMEPAD_B);
            if (!menuUp && !CameraGrappleActive() && (CameraInCutscene() || CameraCinematic())) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        }
        if (!movie && !menuUp && (CameraCutsceneAllowsQTE() || GfxMeleePromptActive())) {
            if (CameraSceneOn() && CameraCinematic() && !CameraLeverViewActive() && !CameraSceneHandsOn() && !CameraSceneShooting() && ls.y > 0.65f)
                p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
            if (gR && !g_in.menuGripLock[1] && !g_in.grip1Was && now - g_in.meleeAt > 280) {
                g_in.meleeAt = now;
                g_in.bruticusMeleePulse = 10;
                g_in.scenePunch = 10;
                VRHaptic(1, 0.50f, 0.05f);
                Log("vr: cutscene QTE R-Grip (!gameplay) -> B");
            }
            // a scene's "press RS/B" prompt (Megatron's end, Shockwave bite...): hand swing or R-Grip -> B + RS.
            if (g_cfg.meleeGesture && now - g_in.meleeAt > 350) {
                int smashH = -1;
                float smashDir[3] = {};
                if (BodyIsBruticus() && BruticusMeleePunch(smashH, smashDir)) {
                    g_in.meleeAt = g_in.punchAt = now;
                    g_in.bruticusMeleePulse = 8;
                    PullBruticusSwing(smashH, smashDir);
                } else if (!BodyIsBruticus() && CutsceneHandSwing()) {
                    g_in.meleeAt = now;
                    g_in.scenePunch = 10;
                    g_in.bruticusMeleePulse = 10;
                    VRHaptic(1, 0.55f, 0.055f);
                    Log("vr: cutscene QTE hand swing (!gameplay) -> B");
                }
            }
        }
        if (g_in.scenePunch > 0) { p.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB; g_in.scenePunch--; }
        if (g_in.bruticusMeleePulse > 0) { p.wButtons |= XINPUT_GAMEPAD_B; g_in.bruticusMeleePulse--; }
        // (a B still held when the menu goes - the store's close - counts as held: its release is no ability tap)
        g_in.bAt = b ? now : 0; g_in.bHeld = b; g_in.abilityAt = 0;
        g_in.yAt = y ? now : 0; g_in.yHeld = y; g_in.yPulse = 0;
        g_in.stickDir = 0; g_in.weaponPulse = 0; g_in.meleePulse = 0;
        g_in.equipHeld = false; g_in.equipPulse = 0; g_in.defPulse = 0; TechDrop(); DesigDrop();
        g_in.gripWas = GetFloat(xr.grip[0]) > 0.6f;
        g_in.grip1Was = GetFloat(xr.grip[1]) > 0.6f;
        g_in.use[0] = g_in.use[1] = false;
        g_in.pullLatched[0] = g_in.pullLatched[1] = false;
        g_crouchStickAxis = 0.0f;
        g_climbGrip[0] = g_climbGrip[1] = false;
        g_bonelabSprint01 = 0.0f;
        g_leftStickX = 0.0f; g_leftStickY = 0.0f;
        g_adsHeld = false;
        if (WheelIsOpen()) WheelCloseRight(false);
    } else {
        g_in.wasGameplay = true;
        g_in.menuGripLock[0] = g_in.menuGripLock[1] = false;
        // Menu + B: the gun's grip adjustment (on / cancel); while it is on, the grips, the sticks, A, Y and B are its
        // own (GripCalibUpdate). In vehicle form: the seat adjustment (SeatCalibUpdate: the grips, A, Y, B).
        if (menuBtn && b && !g_in.menuCombo) {
            if (g_seatCal.active || (!g_calib.active && (WeaponsVehicleForm() || WeaponsTRexForm()))) SeatCalibToggle();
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
            p.wButtons = 0;
            b = y = lClick = rClick = false;
            g_in.bAt = 0; g_in.bHeld = false;
            g_in.yAt = 0; g_in.yHeld = false;
            g_in.abilityAt = 0; g_in.grimExecPulse = 0; g_in.yPulse = 0; g_in.weaponPulse = 0;
            if (!g_calib.active) g_in.afterMenu = true;   // (the saving A is no jump, a trigger still pulled no shot)
        } else if (g_seatCal.active) {
            // the grips pull the world, A saves, Y undoes, B cancels; nothing reaches the game meanwhile (the vehicle
            // stands)
            if (!WeaponsVehicleForm() && !WeaponsTRexForm()) {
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
            p.wButtons = 0;
            b = y = lClick = rClick = false;
            g_in.bAt = 0; g_in.bHeld = false;
            g_in.yAt = 0; g_in.yHeld = false;
            g_in.abilityAt = 0; g_in.grimExecPulse = 0; g_in.yPulse = 0; g_in.weaponPulse = 0;
            if (!g_seatCal.active) g_in.afterMenu = true;   // (the saving A is no jump)
        } else if (g_tpose.active) {
            // VRChat / Boneworks T-Pose auto-calibration: both triggers capture, B cancels
            const float lt = GetFloat(xr.trigger[0]), rt = GetFloat(xr.trigger[1]);
            bool aBtn = GetBool(xr.btn[kA]);
            if (lt < 0.25f && rt < 0.25f && !aBtn) g_tpose.trigArm = true;
            if (now - g_tpose.redrawAt >= 150) {
                g_tpose.redrawAt = now;
                TPoseMeasure(g_tpose.liveSpan, g_tpose.liveEyeH);
                HintPanelRedraw();
            }
            if (g_tpose.trigArm && ((lt > 0.72f && rt > 0.72f) || aBtn)) {
                TPoseCapture();
            } else if (b && !g_tpose.bWas && !menuBtn) {
                TPoseToggle(false);
            }
            g_tpose.bWas = b;
            calibHeld = true;
            p.bRightTrigger = p.bLeftTrigger = 0;
            p.sThumbLX = p.sThumbLY = p.sThumbRX = p.sThumbRY = 0;
            p.wButtons = 0;
            b = y = lClick = rClick = false;
            g_in.bAt = 0; g_in.bHeld = false;
            g_in.yAt = 0; g_in.yHeld = false;
            g_in.abilityAt = 0; g_in.grimExecPulse = 0; g_in.yPulse = 0; g_in.weaponPulse = 0;
            if (!g_tpose.active) g_in.afterMenu = true;
        } else if (calibHeld && GetFloat(xr.grip[0]) < 0.3f && GetFloat(xr.grip[1]) < 0.3f) {
            calibHeld = false;
        }
        // In cutscenes (Matinee / scripted view-target scenes), a fresh hold of Y (or B when not in QTE)
        // for [Input] SkipHold skips the scene cleanly without auto-skipping on carried-over button holds.
        bool cine = CameraCinematic();
        const bool inCut = CameraInCutscene() && !LeverInteractionActive() && !PlantBusy();
        const bool canSkipCut = (cine || inCut) && !CameraCutsceneSkipBlocked();
        const bool qteCut = CameraCutsceneAllowsQTE();
        {
            static bool s_skipWaitRelease = false, s_wasSkipCut = false;
            const bool skipKey = y || (b && !qteCut);
            if (!canSkipCut) {
                g_in.skipAt = 0;
                g_in.skipSent = false;
                s_skipWaitRelease = false;
            } else {
                if (!s_wasSkipCut && skipKey) s_skipWaitRelease = true;
                if (s_skipWaitRelease && !b && !y) s_skipWaitRelease = false;
                if (!s_skipWaitRelease && skipKey) {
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
                } else if (!skipKey) {
                    g_in.skipAt = 0;
                    g_in.skipSent = false;
                }
            }
            s_wasSkipCut = canSkipCut;
        }
        if (g_in.skipPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_B; g_in.skipPulse--; }
        const bool isBrut = BodyIsBruticus();
        // Auto-equip character's primary weapon on character change OR checkpoint/level respawn (same char new pawn)
        {
            static int s_lastCharVer = -1;
            static uintptr_t s_lastLivePawn = 0;
            char cname[64] = "";
            int cver = BodyCharacterName(cname, sizeof cname);
            uintptr_t livePawn = CameraPlayerPawn();
            const bool pawnChanged = (livePawn && s_lastLivePawn && livePawn != s_lastLivePawn);
            if (livePawn) s_lastLivePawn = livePawn;
            if (cver != s_lastCharVer || pawnChanged) {
                if ((s_lastCharVer >= 0 || pawnChanged) && g_rightEmpty) {
                    g_rightEmpty = false;
                    Log("vr: %s -> restored weapon in right hand",
                        (cver != s_lastCharVer) ? cname : "respawn/checkpoint");
                }
                g_kickAt = 0;
                g_kickImpSent = true;
                g_kickEarlyAt = 0;
                g_kickReadyAt = 0;
                g_kickCdMs = 4000;
                g_kickReadyPending = false;
                s_lastCharVer = cver;
            }
        }
        const bool isGrim = BodyIsGrimlock();
        const bool isTRex = WeaponsTRexForm();
        const bool isDuel = WeaponsSwordDuel();
        const bool mountedTurret = IsMountedTurretNow(now);
        // B:
        // - Grimlock T-Rex: B directly triggers native Execution/Finisher (XINPUT_GAMEPAD_Y; no weapon wheel in dino form).
        // - Grimlock robot: short tap B triggers native Execution/Finisher (XINPUT_GAMEPAD_Y); held 0.35 s opens weapon wheel!
        //   Transform to/from T-Rex is on L3 + chest-spread TransformGesture (like every other Transformer).
        // - Vehicle form, mounted turret, or L09 Final Sword Duel: B directly drives RB (secondary weapon / Dodge).
        // - Normal robot on foot: short tap is ability (RB), held 0.35 s opens weapon selector.
        if (qteCut && !WheelIsOpen() && !SettingsIsOpen()) {
            if (b) {
                p.wButtons |= (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_RIGHT_THUMB);
                if (!isDuel && !isGrim) p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
            }
            g_in.bAt = 0; g_in.bHeld = false;
        } else if (isTRex && !cine) {
            if (b) p.wButtons |= XINPUT_GAMEPAD_Y;
            g_in.bAt = 0; g_in.bHeld = false;
        } else if ((WeaponsVehicleForm() || mountedTurret || isDuel) && !cine) {
            static bool s_duelDodgeWas = false;
            if (b) {
                p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                if (isDuel && !s_duelDodgeWas) VRHaptic(1, 0.30f, 0.035f);
            }
            s_duelDodgeWas = isDuel && b;
            g_in.bAt = 0; g_in.bHeld = false;
        } else if (b) {
            if (!g_in.bAt) g_in.bAt = now;
            if (!canSkipCut && !g_in.bHeld && now - g_in.bAt > 350) { g_in.bHeld = true; WheelOpenHand(1); }
        } else if (g_in.bAt) {
            if (WheelIsOpen() && WheelHand() == 1) WheelCloseRight(true);
            else if (!g_in.bHeld) {
                float grappleTarget[3]; uintptr_t grappleMove;
                const bool artilReady = !isBrut && !isGrim && !cine && DesignatorKnown() && g_desigHas.load();
                if (isGrim && !isTRex && !cine) {
                    g_in.grimExecPulse = 10;   // short B tap on Grimlock robot -> native Execution (Y)
                } else if (artilReady && !DesignatorOn() && g_desigReady.load()) {
                    g_in.abilityAt = now;      // Prioritize artillery / airstrike (e.g. L09 Jazz) over nearby grapple targets
                } else if (artilReady && DesignatorOn() && !g_desigHeld) {
                    g_in.yPulse = 8;           // Second B tap cancels artillery targeting cleanly
                } else if (CameraGrappleTarget(grappleTarget, grappleMove)) g_in.yPulse = 8;
                else if (isBrut && !cine && !WheelIsOpen()) {
                    // Bruticus 2-Step Holographic Ground-Slam:
                    // Press #1 opens the 3D ground shockwave trajectory hologram (only when ability is ready);
                    // Press #2 (or RT) confirms & launches!
                    if (!g_brutSlamAimOn.load(std::memory_order_relaxed)) {
                        if (!WeaponsMainAbilityReady()) {
                            VRHaptic(1, 0.18f, 0.03f);
                            VRSound(kSndBack);
                            Log("vr: Bruticus ground-slam on cooldown - ignoring B");
                        } else {
                            g_brutSlamAimOn.store(true, std::memory_order_relaxed);
                            g_brutSlamAimAt.store(now, std::memory_order_relaxed);
                            VRHaptic(0, 0.40f, 0.045f);
                            VRHaptic(1, 0.40f, 0.045f);
                            VRSound(kSndReveal);
                            Log("vr: Bruticus ground-slam holographic aim ON (press B again or RT to confirm, Y to cancel)");
                        }
                    } else {
                        g_brutSlamAimOn.store(false, std::memory_order_relaxed);
                        g_in.abilityAt = now;
                        VRHaptic(0, 0.95f, 0.09f);
                        VRHaptic(1, 0.95f, 0.09f);
                        VRSound(kSndTake);
                        Log("vr: Bruticus ground-slam CONFIRMED via B -> firing RB shockwave along previewed path");
                    }
                }
                else if (!isBrut) g_in.abilityAt = now;
            }
            g_in.bAt = 0;
            g_in.bHeld = false;
        }
        if (g_in.grimExecPulse > 0) {
            if (!g_calib.active && !g_seatCal.active && !g_tpose.active) p.wButtons |= XINPUT_GAMEPAD_Y;
            g_in.grimExecPulse--;
        }
        // Bruticus 2-Step Holographic Ground-Slam: RT fresh press confirms; Y, cooldown, or timeout (8 s) cancels cleanly!
        if (g_brutSlamAimOn.load(std::memory_order_relaxed)) {
            const DWORD aimAt = g_brutSlamAimAt.load(std::memory_order_relaxed);
            const bool rtDown = p.bRightTrigger > 140;
            const bool rtEdge = rtDown && !g_in.brutSlamTrigWas;
            g_in.brutSlamTrigWas = rtDown;
            if (!isBrut || cine || !WeaponsMainAbilityReady() || WheelIsOpen() || SettingsIsOpen() || UIMenuCapturesInput() || y || (now - aimAt > 8000)) {
                g_brutSlamAimOn.store(false, std::memory_order_relaxed);
                if (y) {
                    p.wButtons &= ~XINPUT_GAMEPAD_Y;
                    y = false;
                    VRHaptic(0, 0.22f, 0.03f);
                    VRSound(kSndBack);
                    Log("vr: Bruticus ground-slam holographic aim CANCELLED via Y");
                }
            } else if (rtEdge && (now - aimAt > 180)) {
                g_brutSlamAimOn.store(false, std::memory_order_relaxed);
                g_in.abilityAt = now;
                p.bRightTrigger = 0;
                VRHaptic(0, 0.95f, 0.09f);
                VRHaptic(1, 0.95f, 0.09f);
                VRSound(kSndTake);
                Log("vr: Bruticus ground-slam CONFIRMED via RT -> firing RB shockwave along previewed path");
            } else if (rtDown) {
                p.bRightTrigger = 0; // don't accidentally fire flamethrower while confirming slam
            }
        } else {
            g_in.brutSlamTrigWas = (p.bRightTrigger > 140);
        }
        // Y: on Bruticus NEVER send vanilla game melee (B)! Y is strictly ground-slam cancel (above).
        // In L09 Final Sword Duel, Y sends native Execute QTE (XINPUT_GAMEPAD_Y).
        // On Grimlock robot, holding Y opens the sword selector (since B is now instant Execution); in T-Rex/Vehicle Y never opens the wheel.
        const bool wantLeftWheel = !isBrut && !isTRex && !isDuel && !mountedTurret && !LeverInteractionActive() &&
                                   !WeaponsVehicleForm() && g_cfg.leftWheel;
        const DWORD yHoldMs = 350;
        if ((isBrut || isTRex) && !cine) {
            g_in.yAt = 0; g_in.yHeld = false;
        } else if (isDuel && !cine) {
            if (y) p.wButtons |= XINPUT_GAMEPAD_Y;
            g_in.yAt = 0; g_in.yHeld = false;
        } else if (LeverInteractionActive() && !cine) {
            if (y) p.wButtons |= XINPUT_GAMEPAD_B;
            g_in.yAt = 0; g_in.yHeld = false;
        } else if (!wantLeftWheel) {
            if (y) p.wButtons |= XINPUT_GAMEPAD_B;
            g_in.yAt = 0; g_in.yHeld = false;
        } else if (y && !menuBtn) {
            if (!g_in.yAt) g_in.yAt = now;
            if (!g_in.yHeld && now - g_in.yAt > yHoldMs) { g_in.yHeld = true; WheelOpenHand(0); }
        } else if (g_in.yAt) {
            if (WheelIsOpen() && WheelHand() == 0) WheelCloseRight(true);
            else if (!g_in.yHeld) g_in.yPulse = 8;
            g_in.yAt = 0;
            g_in.yHeld = false;
        }
        if (g_in.yPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_B; g_in.yPulse--; }
        const bool brutShield = isBrut && !CameraSceneOn() && BruticusShieldGuard(now);
        g_brutShieldActive = brutShield;
        if (brutShield) {
            // Bruticus Vortex Rotor Shield is bound to XboxTypeS_LeftTrigger (Block)
            p.bLeftTrigger = 255;
        }
        // L09 Final Sword Duel (Optimus vs Megatron, both sides): track LT Sword Block for shoulder-armor clearance & clash haptics
        {
            const bool duelBlk = isDuel && !cine && !CameraSceneOn() && p.bLeftTrigger > 80;
            static bool s_duelBlkWas = false;
            static DWORD s_duelClashAt = 0;
            g_duelBlocking = duelBlk;
            if (duelBlk && !s_duelBlkWas) {
                VRHaptic(0, 0.36f, 0.04f);
                VRHaptic(1, 0.36f, 0.04f);
            }
            if (duelBlk && now - s_duelClashAt > 240 &&
                (std::max(g_rumble[0].load(), g_rumble[1].load()) > 0.18f || (now - CameraLastDamageTick() < 120))) {
                s_duelClashAt = now;
                VRHaptic(0, 0.88f, 0.085f);
                VRHaptic(1, 0.88f, 0.085f);
            }
            s_duelBlkWas = duelBlk;
        }
        if (WheelIsOpen() && (WeaponsVehicleForm() || isTRex)) WheelCloseRight(false);
        WheelTrack();
        // Boneworks / Bonelab virtual crouch on right thumbstick up/down (on foot, outside wheel/turret/cutscenes):
        // Smooth analog crouch down to minimum floor clearance & rise up to max standing height; keeps horizontal turn clean.
        // In vehicle form (or with StickCrouch=0), right stick up/down flicks weapons as before.
        const bool stickCrouchMode = g_cfg.stickCrouch && !WeaponsVehicleForm() && !isTRex && !mountedTurret &&
                                     !WheelIsOpen() && !CameraSceneOn() && !calibHeld;
        if (stickCrouchMode) {
            g_in.stickDir = 0;
            const float ax = fabsf(rs.x), ay = fabsf(rs.y);
            static bool s_crouchStickHeld = false;
            const float dz = s_crouchStickHeld ? 0.20f : 0.28f;
            if (ay > dz && ay > ax * 1.15f) {
                s_crouchStickHeld = true;
                float t = std::min(std::max((ay - 0.20f) / 0.80f, 0.0f), 1.0f);
                g_crouchStickAxis = (rs.y > 0.0f ? 1.0f : -1.0f) * t;
                if (ay > 0.35f && ay > ax * 1.25f) p.sThumbRX = 0;   // prevent accidental yaw turn while crouching
            } else {
                s_crouchStickHeld = false;
                g_crouchStickAxis = 0.0f;
            }
        } else if (WeaponsVehicleForm() && WeaponsFlyingForm() && !calibHeld) {
            // Flying vehicles (user, 2026-11-29): right stick up/down drives strictly vertical hover Ascend (A) /
            // Descend (B) when not boosting (same native action as A / Y buttons).
            g_crouchStickAxis = 0.0f;
            g_in.stickDir = 0;
            const bool boosting = WeaponsNitro() || p.bLeftTrigger > 64;
            static bool s_flyVertHeld = false;
            const float ax = fabsf(rs.x), ay = fabsf(rs.y);
            const float dz = s_flyVertHeld ? 0.20f : 0.28f;
            if (!boosting && !WheelIsOpen() && !CameraSceneOn() && ay > dz && ay > ax * 0.75f) {
                s_flyVertHeld = true;
                if (rs.y > 0.0f) p.wButtons |= XINPUT_GAMEPAD_A;   // Ascend (vertical up)
                else             p.wButtons |= XINPUT_GAMEPAD_B;   // Descend (vertical down)
                if (ay > 0.35f && ay > ax * 1.25f) p.sThumbRX = 0; // suppress stray yaw turn on pure up/down
            } else {
                s_flyVertHeld = false;
            }
        } else {
            g_crouchStickAxis = 0.0f;
            int dir = calibHeld ? 0 : StickVertical(rs, g_in.stickDir);
            if (dir != g_in.stickDir) {
                g_in.stickDir = dir;
                if (dir && !WheelIsOpen()) {
                    if (!WeaponsVehicleForm()) WheelStepWeapon(dir);
                }
            }
            if (g_in.stickDir) p.sThumbRX = 0;   // (held up or down: no turning meanwhile)
        }
        if (WeaponsWantPress()) g_in.weaponPulse = 6;   // (weapons.cpp: one press at a time towards the wheel's choice)
        if (isGrim && !isTRex && !canSkipCut && !qteCut && !WeaponsVehicleForm()) {
            p.bRightTrigger = 0;   // Grip drives pure VR grab & explosive canister detach (no flatscreen grab anim pulse)
        } else if (VRRightEmpty() && !isDuel && !canSkipCut) {
            p.bRightTrigger = 0;   // the gun put away: nothing to fire (never suppress triggers in Final Duel / The Choice / cutscenes!)
            if (!isBrut && !isGrim && !isTRex && !WeaponsVehicleForm())
                p.bLeftTrigger = 0;   // Empty hands: never trigger weapon-specific ADS reticle/scope!
        }
        g_grimlockBlocking.store(isGrim && !isTRex && !cine && !WeaponsVehicleForm() && !CameraSceneOn() && p.bLeftTrigger > 60, std::memory_order_relaxed);
        p.sThumbRY = 0;
        if (g_in.abilityAt && now - g_in.abilityAt < 150) p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
        else g_in.abilityAt = 0;
        if (g_in.weaponPulse > 0) {
            p.wButtons |= XINPUT_GAMEPAD_Y;
            g_in.weaponPulse--;
        }
        // the game's equipment (T.E.C.H.: offensive = d-pad left, defensive = d-pad right). This game has no grenades:
        // its items (the attack drone, the mine layer, the shield, ...) are one-use abilities that start at once, nothing
        // is thrown. Two pockets on the belt (user, 2026-11-15): the left grip squeezed at the left one takes the
        // offensive item, at the right one the defensive item (GrenadeGrab=0: the offensive one anywhere); let go with
        // the hand brought away from there (or thrown forward) uses it; let go where it was taken puts it back - a
        // one-use item is not spent by accident
        float grip0 = calibHeld ? 0.0f : GetFloat(xr.grip[0]);
        g_gripVal[0].store(grip0, std::memory_order_relaxed);
        float gripRel0 = 0.4f;
        if (PullHoldingProp(0)) {
            float hv[3] = {}, ha[3] = {};
            if (CameraRawHandVel(0, hv, ha) && (hv[0] * hv[0] + hv[1] * hv[1] + hv[2] * hv[2]) > 1.44f)
                gripRel0 = 0.52f;
        }
        bool gripDown = g_in.gripWas ? grip0 > gripRel0 : grip0 > 0.6f;
        // a mounted turret's handles (TurretGrips): on a turret the grips are for them - no use, equipment, pull or
        // two-handed hold
        bool turretHeld = false, turretX = false;
        const bool onTurret = UpdateTurretGrips(grip0, calibHeld ? 0.0f : GetFloat(xr.grip[1]), turretHeld, turretX);
        const float grip1 = calibHeld ? 0.0f : GetFloat(xr.grip[1]);
        g_gripVal[1].store(grip1, std::memory_order_relaxed);
        float gripRel1 = 0.4f;
        if (PullHoldingProp(1)) {
            float hv[3] = {}, ha[3] = {};
            if (CameraRawHandVel(1, hv, ha) && (hv[0] * hv[0] + hv[1] * hv[1] + hv[2] * hv[2]) > 1.44f)
                gripRel1 = 0.52f;
        }
        const bool grip1Down = g_in.grip1Was ? grip1 > gripRel1 : grip1 > 0.6f;
        g_rawGripHeld[0].store(gripDown, std::memory_order_relaxed);
        g_rawGripHeld[1].store(grip1Down, std::memory_order_relaxed);
        const bool driving = WeaponsVehicleForm();
        int leverHand = -1;
        const bool leverAhead = !onTurret && !driving && !WheelIsOpen() &&
            LeverStart(gripDown && !g_in.gripWas && !g_twoHand && !g_in.equipHeld && !g_desigHeld,
                       grip1Down && !g_in.grip1Was, gripDown, grip1Down, leverHand);
        // the det-pack by the player (PlantByHand): its grip before anything else the left grip does
        const bool bombL = BombGrip(0, leverHand != 0 && gripDown && !g_in.gripWas && !g_twoHand && !g_in.equipHeld, gripDown);
        // the two-handed hold: a new squeeze at the gun's front, kept while the grip stays squeezed
        if (!TwoHandGun()) g_twoHand = false;
        else if (g_twoHand) g_twoHand = grip0 > 0.35f;
        else if (leverHand != 0 && gripDown && !g_in.gripWas && !g_in.equipHeld && !bombL && !onTurret && LeftAtForegrip()) {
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
        // Belt/pocket T.E.C.H. activation removed: picked-up equipment is activated exclusively via the Left-Hand Wrist Dock.
        g_tech.hover = -1;
        g_in.equipHeld = false;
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
            if (leverHand != 0 && atHip && gripDown && !g_in.gripWas) {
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
        // Menu + right stick click = melee (RS) with 950 ms MP anti-spam cooldown.
        if (menuBtn && !g_in.menuCombo) {
            static DWORD s_comboMeleeAt = 0;
            if (rClick && !g_in.rClickWas && (!BodyNoVrMelee() || CameraInCutscene())) {
                if (CameraInCutscene() || !s_comboMeleeAt || now - s_comboMeleeAt >= 950u) {
                    if (!CameraInCutscene()) s_comboMeleeAt = now;
                    g_in.meleePulse = 10;
                    g_in.bruticusMeleePulse = 10;
                    g_in.meleeAt = g_in.punchAt = now;
                    VRHaptic(1, 0.5f, 0.05f);
                    Log("vr: Menu + right stick click -> melee");
                }
                g_in.menuCombo = true;
            }
        } else {
            g_in.lxDir = 0;
        }
        if (menuBtn) { p.sThumbLX = 0; p.sThumbLY = 0; }   // (the stick of a combo is no walking)
        if (g_in.defPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT; g_in.defPulse--; }
        // the use button (X) on the grips: a new squeeze of the left grip away from the pockets (at one it is the
        // equipment) or of the right grip, held - takes a weapon lying there, pulls a lever, presses a button
        const bool bombR = BombGrip(1, leverHand != 1 && grip1Down && !g_in.grip1Was, grip1Down);
        bool fuseGrip = false;
        if (FuseNearby()) {
            const bool eligible = !leverAhead && !onTurret && !driving && WeaponsRobotForm() &&
                !CameraSceneOn() && !CameraSpecialMove() && (!WheelIsOpen() || FuseHolding()) && !twoHand && !bombL && !bombR &&
                !g_in.equipHeld && !g_desigHeld;
            const bool down[2] = {gripDown, grip1Down};
            const bool fresh[2] = {gripDown && !g_in.gripWas, grip1Down && !g_in.grip1Was};
            VRHandPose head = {}, hands[2] = {};
            const XrTime t = g_lastDisplayTime.load();
            if (eligible && t) {
                LocateHandPose(xr.viewSpace, t, head);
                const bool needFuseHands = WeaponsHoldingFuse() || FuseHolding();
                for (int hand = 0; hand < 2; ++hand)
                    if (down[hand] || needFuseHands) LocateHandPose(xr.gripSpace[hand], t, hands[hand]);
            }
            bool fuseUse = false;
            int fuseFeedback = -1;
            fuseGrip = FuseInput(eligible, fresh, down, head, hands, fuseUse, fuseFeedback);
            if (fuseFeedback >= 0) VRHaptic(fuseFeedback, fuseUse ? 0.65f : 0.35f, fuseUse ? 0.10f : 0.045f);
            if (fuseUse) p.wButtons |= XINPUT_GAMEPAD_X;
        }
        // Contractors VR style left-chest/collarbone Grip Radio PTT (multiplayer-only team tactical radio)
        static bool g_radioPttHeld = false;
        static int  g_radioPttHand = -1;
        {
            XrPosef headR = {};
            bool wantRadio = false;
            int radioH = -1;
            const bool mpActive = NetIsMultiplayerSession();
            const XrTime rt = g_lastDisplayTime.load();
            if (mpActive && g_cfg.voiceEnabled && !g_cfg.voiceMuted && rt && LocateSpace(xr.viewSpace, rt, headR)) {
                XrVector3f fwdR = QRot(headR.orientation, { 0, 0, -1 });
                float hYaw = atan2f(-fwdR.x, -fwdR.z);
                XrQuaternionf qHeadYaw = { 0.0f, sinf(hYaw * 0.5f), 0.0f, cosf(hYaw * 0.5f) };
                XrVector3f chestOff = QRot(qHeadYaw, { VRHandsSwapped() ? 0.14f : -0.14f, -0.22f, -0.10f });
                XrVector3f chestPos = { headR.position.x + chestOff.x, headR.position.y + chestOff.y, headR.position.z + chestOff.z };
                for (int h = 0; h < 2; ++h) {
                    const bool gDownH = (h == 0) ? gripDown : grip1Down;
                    if (!gDownH) continue;
                    if (h == 0 && (twoHand || bombL || g_in.equipHeld || g_desigHeld || onTurret || fuseGrip || leverAhead || PullHoldingProp(0))) continue;
                    if (h == 1 && (bombR || onTurret || fuseGrip || leverAhead || PullHoldingProp(1))) continue;
                    XrPosef hp = {};
                    if (LocateSpace(xr.gripSpace[h], rt, hp)) {
                        float dx = hp.position.x - chestPos.x, dy = hp.position.y - chestPos.y, dz = hp.position.z - chestPos.z;
                        float rLim = (g_radioPttHeld && g_radioPttHand == h) ? 0.22f : 0.14f;
                        if (dx * dx + dy * dy + dz * dz <= rLim * rLim) {
                            wantRadio = true;
                            radioH = h;
                            break;
                        }
                    }
                }
            }
            if (!mpActive) {
                g_radioPttHeld = false;
                g_radioPttHand = -1;
            } else if (wantRadio && !g_radioPttHeld) {
                VRHapticEx(radioH, 0.35f, 0.03f, 260.0f);
                g_radioPttHand = radioH;
            } else if (!wantRadio && g_radioPttHeld) {
                if (g_radioPttHand >= 0) VRHapticEx(g_radioPttHand, 0.20f, 0.02f, 180.0f);
                g_radioPttHand = -1;
            }
            g_radioPttHeld = wantRadio;
            VoiceSetRadioPtt(wantRadio);
        }
        const bool radioL = g_radioPttHeld && g_radioPttHand == 0;
        const bool radioR = g_radioPttHeld && g_radioPttHand == 1;
        bool useOk = g_cfg.gripUse && !WheelIsOpen() && WeaponsRobotForm() && !PlantBlocksUse() && !onTurret && !leverAhead && !LeverNearPlayer() && !fuseGrip && !g_radioPttHeld;
        // (a free hand pointing at a pickup pulls it instead: pull.cpp — enabled for Bruticus too!)
        bool pulled0 = !fuseGrip && !radioL && gripDown && !g_in.gripWas && !twoHand && !bombL && !onTurret && !driving && !g_in.equipHeld && !g_desigHeld && !WheelIsOpen() && !g_brutShieldActive.load() && !PullHoldingProp(0) && !PullCanGrabProp(0) && PullGrab(0);
        bool pulled1 = !fuseGrip && !radioR && grip1Down && !g_in.grip1Was && !bombR && !onTurret && !driving && !WheelIsOpen() && ((!isBrut && !isGrim) || VRRightEmpty()) && !PullHoldingProp(1) && !PullCanGrabProp(1) && PullGrab(1);
        if (pulled0) g_in.pullLatched[0] = true;
        if (!gripDown) g_in.pullLatched[0] = false;
        if (pulled1) g_in.pullLatched[1] = true;
        if (!grip1Down) g_in.pullLatched[1] = false;
        const bool hold0 = PullHoldingProp(0);
        const bool hold1 = PullHoldingProp(1);
        g_physGrip[0] = !CameraSceneOn() && WeaponsRobotForm() && gripDown && !twoHand && !bombL && !onTurret && !driving && !g_in.equipHeld && !g_desigHeld && !fuseGrip && !leverAhead && (!WheelIsOpen() || hold0) && !g_brutShieldActive.load() && !pulled0;
        g_physGrip[1] = !CameraSceneOn() && WeaponsRobotForm() && grip1Down && VRRightEmpty() && !bombR && !onTurret && !driving && !fuseGrip && !leverAhead && (!WheelIsOpen() || hold1) && !pulled1;
        bool prop0 = hold0 || PullCanGrabProp(0);
        bool prop1 = hold1 || PullCanGrabProp(1);
        const bool climbingNow = CameraIsClimbing();
        // Allow BOTH hands to climb ledges, crates, rails & walls on normal Cybertronians (never on Bruticus/Grimlock/T-Rex,
        // and NEVER when standing next to an interactive lever or pulling/taking a weapon pickup!).
        const bool blockClimbByInteract = leverAhead || LeverNearPlayer() || FuseNearby() || PlantBusy() ||
                                          PullActive() || PullWantInteract() || g_in.pullLatched[0] || g_in.pullLatched[1];
        g_climbGrip[0] = g_cfg.physLocomotion && g_cfg.physClimb > 0 && !CameraSceneOn() && WeaponsRobotForm() &&
                         gripDown && !twoHand && !bombL && !onTurret && !driving && !g_in.equipHeld && !g_desigHeld &&
                         !fuseGrip && !blockClimbByInteract && !WheelIsOpen() && !g_brutShieldActive.load() && !pulled0 && !prop0 && !isBrut && !isGrim && !isTRex;
        g_climbGrip[1] = g_cfg.physLocomotion && g_cfg.physClimb > 0 && !CameraSceneOn() && WeaponsRobotForm() &&
                         grip1Down && VRRightEmpty() && !bombR && !onTurret && !driving && !fuseGrip && !blockClimbByInteract && !WheelIsOpen() &&
                         !pulled1 && !prop1 && !isDuel && !isBrut && !isGrim && !isTRex;
        if (useOk && !climbingNow && gripDown && !g_in.gripWas && !twoHand && !bombL && !g_in.equipHeld && !g_desigHeld && !pulled0 && !prop0) { g_in.use[0] = true; VRHaptic(0, 0.2f, 0.02f); }
        const bool grip1Fresh = grip1Down && !g_in.grip1Was;
        if ((isDuel || isTRex || (isGrim && !driving && !WeaponsVehicleForm() && !VRRightEmpty())) && !cine && !WheelIsOpen()) {
            // Final Sword Duel, T-Rex, & Grimlock (when sword drawn): Right Grip drives native XboxTypeS_B (Melee / Bite / Sword)!
            if (isDuel) {
                if (grip1Fresh) {
                    if (!g_in.meleeAt || now - g_in.meleeAt >= 800) {
                        g_in.meleeAt = g_in.punchAt = now;
                        g_in.bruticusMeleePulse = 6;
                        VRHaptic(1, 0.42f, 0.04f);
                    } else {
                        g_duelEarlyAt.store(now, std::memory_order_relaxed);
                    }
                }
            } else if (grip1Down) {
                p.wButtons |= XINPUT_GAMEPAD_B;
                if (!g_in.grip1Was) {
                    g_in.meleeAt = g_in.punchAt = now;
                    VRHaptic(1, 0.42f, 0.04f);
                }
            }
            g_in.use[1] = false;
        } else if (useOk && !climbingNow && grip1Down && !g_in.grip1Was && !bombR && !pulled1 && !prop1) { g_in.use[1] = true; VRHaptic(1, 0.2f, 0.02f); }
        if (!gripDown || !useOk || twoHand || PullHoldingProp(0) || climbingNow) g_in.use[0] = false;
        if (!grip1Down || !useOk || isDuel || isTRex || (isGrim && !driving && !WeaponsVehicleForm() && !VRRightEmpty()) || PullHoldingProp(1) || climbingNow) g_in.use[1] = false;
        g_in.grip1Was = grip1Down;
        if (g_in.use[0] || g_in.use[1] || PullWantInteract() || PlantWantInteract() || LeverWantInteract()) p.wButtons |= XINPUT_GAMEPAD_X;
        // a lever the game holds (lever.cpp): the hand pulled back with a grip squeezed is the left stick held back
        float leverY;
        const bool walk = (float)p.sThumbLX * p.sThumbLX + (float)p.sThumbLY * p.sThumbLY > 0.36f * 32767.0f * 32767.0f;
        if (LeverPull(gripDown, grip1Down, walk, leverY)) { p.sThumbLX = 0; p.sThumbLY = AxisToShort(leverY); }
        else if (LeverInteractionActive()) { p.sThumbLX = 0; p.sThumbLY = 0; }
        if (LeverCancelB()) p.wButtons |= XINPUT_GAMEPAD_B;
        // Mounted turret firing: either hand's trigger fires (whether 0, 1, or 2 handles are gripped);
        // dismounting is strictly explicit X button (NO 0.5 s auto-exit on releasing handles!).
        if (onTurret || mountedTurret) {
            p.bRightTrigger = (BYTE)(std::min(std::max(GetFloat(xr.trigger[0]), GetFloat(xr.trigger[1])), 1.0f) * 255.0f);
            p.bLeftTrigger = 0;
        }
        if (turretX) p.wButtons |= XINPUT_GAMEPAD_X;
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
        } else if (!g_desigHeld && DesignatorOn() && !cine) {
            const float rt = (float)p.bRightTrigger / 255.0f;
            const bool down = g_desig.trigWas ? rt > 0.35f : rt > 0.6f;
            if (down && !g_desig.trigWas) {
                g_in.aPulse = 6;
                g_desig.confirmedAt = now;
                VRSound(kSndArm);
                VRHaptic(1, 0.8f, 0.1f);
                Log("vr: B-activated designator RT: strike confirmed (game A)");
            }
            g_desig.trigWas = down;
        }
        if (g_in.aPulse > 0 && g_in.aPulse < 5 && !DesignatorOn()) g_in.aPulse = 0;   // the strike called: A no longer held
        if (g_in.aPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_A; g_in.aPulse--; }
        g_in.equipHeld = false;
        g_in.gripWas = gripDown;
        if (g_in.equipPulse > 0) { p.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT; g_in.equipPulse--; }
        // a swing of the gun hand is the game's melee attack (RS); not in vehicle form. A scripted third-person
        // moment (Megatron's end: "press RS") has no form known (first person is off): the swing counts there too.
        // On Bruticus (control mode 4), melee is XboxTypeS_B (both hands smash!) and two-handed downward slam is RB (Shockwave).
        // Bruticus & Grimlock free-hand grip state for physical NPC / debris grab & throw (pull.cpp).
        g_in.wasGameplay = true;
        g_in.menuGripLock[0] = g_in.menuGripLock[1] = false;
        g_brutGrip[0] = (isBrut || isGrim) && !isTRex && !driving && !WeaponsVehicleForm() && !CameraSceneOn() && gripDown && !g_in.equipHeld && !g_brutShieldActive.load() && (!WheelIsOpen() || hold0) && !pulled0 && (!isGrim || p.bLeftTrigger < 60) && !CameraClimbHandActive(0);
        g_brutGrip[1] = (isBrut || isGrim) && !isTRex && !driving && !WeaponsVehicleForm() && !CameraSceneOn() && grip1Down && VRRightEmpty() && (!WheelIsOpen() || hold1) && !pulled1 && !CameraClimbHandActive(1);
        if (isDuel && !cine && !CameraSceneOn() && !g_duelBlocking.load() && g_cfg.meleeGesture && !calibHeld) {
            // L09 Final Sword Duel (Optimus Energon Sword / Megatron Dark Star Saber): fast physical right-hand
            // sword slash triggers native Melee combo (XboxTypeS_B) with strict 800 ms cooldown!
            if (!g_in.meleeAt || now - g_in.meleeAt >= 800) {
                if (DuelSwordSwing()) {
                    g_in.meleeAt = g_in.punchAt = now;
                    g_in.bruticusMeleePulse = 6;
                }
            } else {
                static DWORD s_earlyCheckAt = 0;
                if (now - s_earlyCheckAt >= 90 && DuelSwordSwing()) {
                    s_earlyCheckAt = now;
                    g_duelEarlyAt.store(now, std::memory_order_relaxed);
                }
            }
        } else if (isTRex && !cine && !CameraSceneOn() && g_cfg.meleeGesture && !calibHeld) {
            if (DuelSwordSwing() && now - g_in.meleeAt > 500) {
                g_in.meleeAt = g_in.punchAt = now;
                g_in.bruticusMeleePulse = 6;
                VRHaptic(1, 0.55f, 0.055f);
            }
        }
        // Standard gameplay melee is now driven by real physical hand/weapon contact in pull.cpp (Boneworks model —
        // no canned air-swing animations; scripted !gameplay prompts keep scenePunch, QTE R3/R-Grip/swing keeps native B).
        static bool s_wasInCutsceneQte = false;
        const bool inCutNowQte = !CameraGrappleActive() && (CameraInCutscene() || CameraCinematic());
        if (s_wasInCutsceneQte && !inCutNowQte) {
            g_in.meleePulse = 0;
            g_in.bruticusMeleePulse = 0;
            g_in.scenePunch = 0;
        }
        s_wasInCutsceneQte = inCutNowQte;
        if (g_in.meleePulse > 0) { p.wButtons |= (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_RIGHT_THUMB); g_in.meleePulse--; }
        if (g_in.scenePunch > 0) { p.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB; g_in.scenePunch--; }
        if (g_in.bruticusMeleePulse > 0) { p.wButtons |= XINPUT_GAMEPAD_B; g_in.bruticusMeleePulse--; }
        // Heavy Stomp-Kick (Blade & Sorcery style) for Bruticus & Grimlock (4.0s SP / 6.5s MP Bruticus, 4.5s Grimlock).
        // Outside combat, standing in cutscenes or during a scripted melee/R3 prompt allows bare R3 or fast hand swing.
        static bool s_kickBtnWas;
        static DWORD s_kickDenySndAt;
        const bool stickMovingKick = (ls.x * ls.x + ls.y * ls.y) > (0.25f * 0.25f);
        const bool qteCutNow = CameraInCutscene() && !CameraLeverViewActive() && !CameraSceneHandsOn() && !CameraSceneShooting() && !menuBtn && CameraCutsceneAllowsQTE();
        const bool qtePromptNow = !qteCutNow && !menuBtn && !WheelIsOpen() && !SettingsIsOpen() && !driving && !WeaponsVehicleForm() && !mountedTurret && GfxMeleePromptActive();
        if (qteCutNow || qtePromptNow) {
            s_kickBtnWas = false;
            const bool qteSwing = g_cfg.meleeGesture && CutsceneHandSwing();
            const bool qteRGrip = qteCutNow && grip1Fresh && !WheelIsOpen() && !leverAhead && !fuseGrip;
            const bool qteR3 = rClick && !g_in.rClickWas;
            if (qteCutNow && rClick) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
            if (qteCutNow && CameraSceneOn() && CameraCinematic() && !CameraCutsceneMoveLocked() && ls.y > 0.65f)
                p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
            if ((qteR3 || qteRGrip || qteSwing) && now - g_in.meleeAt > 280) {
                const bool needB = qteCutNow || isBrut || isGrim || isTRex || isDuel;
                if (needB) {
                    g_in.meleePulse = 10;
                    g_in.bruticusMeleePulse = 10;
                    p.wButtons |= (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_RIGHT_THUMB);
                } else {
                    g_in.scenePunch = 10;
                    p.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;
                }
                g_in.meleeAt = now;
                VRHaptic(1, 0.50f, 0.05f);
                Log("vr: %s QTE %s -> native %s",
                    qteCutNow ? "cutscene" : "scripted-prompt",
                    qteR3 ? "R3" : qteRGrip ? "R-Grip" : "hand swing",
                    needB ? "B+R3" : "R3");
            }
            g_in.rClickWas = rClick;
        } else if ((isBrut || (isGrim && !isTRex)) && !driving && !WeaponsVehicleForm() && !CameraSceneOn() && !menuBtn && !WheelIsOpen()) {
            const DWORD cdMs = isBrut ? (EngineIsMultiplayer(CameraPlayerPawn()) ? 6500u : 4000u) : 4500u;
            g_kickCdMs.store(cdMs, std::memory_order_relaxed);
            const bool grimRtKick = isGrim && !isBrut && (GetFloat(xr.trigger[1]) > 0.65f);
            bool kickBtn = isBrut ? (rClick || lClick) : (grimRtKick || (rClick && !stickMovingKick));
            DWORD kAt = g_kickAt.load();
            if (kickBtn && !s_kickBtnWas) {
                if (!kAt || now - kAt >= cdMs) {
                    g_kickAt = now ? now : 1;
                    g_kickImpSent = false;
                    g_kickReadyPending = true;
                    g_kickEarlyAt = 0;
                    g_kickReadyAt = 0;
                    BodyTriggerNativeKick();
                    VRHaptic(0, 0.35f, 0.06f);
                    VRHaptic(1, 0.35f, 0.06f);
                    Log("vr: %s heavy stomp-kick (cd=%ums)", isBrut ? "Bruticus" : "Grimlock", (unsigned)cdMs);
                } else {
                    g_kickEarlyAt.store(now ? now : 1, std::memory_order_relaxed);
                    VRHaptic(0, 0.14f, 0.025f);
                    if (now - s_kickDenySndAt > 250) {
                        s_kickDenySndAt = now;
                        VRSound(kSndBack);
                    }
                }
            }
            kAt = g_kickAt.load();
            if (g_kickReadyPending.load() && kAt && now - kAt >= cdMs) {
                g_kickReadyPending = false;
                g_kickReadyAt.store(now ? now : 1, std::memory_order_relaxed);
                VRHaptic(0, 0.25f, 0.03f);
                VRSound(kSndMeleeReady);
            }
            const DWORD impDelay = isBrut ? 580u : BodyGrimSlamImpactMs();
            if (kAt && !g_kickImpSent.load() && now - kAt >= impDelay) {
                g_kickImpSent = true;
                PullKickImpulse();
                VRHaptic(0, 0.90f, 0.14f);
                VRHaptic(1, 0.90f, 0.14f);
            }
            s_kickBtnWas = kickBtn;
            // For Grimlock, still allow R3 Dash while thumbstick is moving!
            if (isGrim && stickMovingKick) {
                const bool dashHead = g_cfg.dashAlongHead && WeaponsRobotForm() && !mountedTurret;
                if (rClick && !g_in.rClickWas) g_in.dashAt = now ? now : 1;
                const DWORD dashDelay = dashHead ? 60u : 0u;
                const DWORD dashEnd = dashDelay + 150u;
                if (g_in.dashAt) {
                    DWORD el = now - g_in.dashAt;
                    if (el < dashEnd) {
                        if (dashHead) g_sprintAt = now;
                        if (el >= dashDelay) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                    } else {
                        g_in.dashAt = 0;
                    }
                }
            } else {
                g_in.dashAt = 0;
            }
            g_in.rClickWas = rClick;
        } else {
            s_kickBtnWas = false;
            // Sprint is NEVER bound to holding right-stick click (R3) — holding R3 wears out thumbsticks.
            // Fresh R3 click fires a crisp 150 ms Dash tap only (except T-Rex which has no dash).
            bool dashHead = g_cfg.dashAlongHead && WeaponsRobotForm() && !mountedTurret;
            if (!isTRex && rClick && !menuBtn && !g_in.rClickWas) {
                g_in.dashAt = now ? now : 1;
            }
            const DWORD dashDelay = dashHead ? 60u : 0u;
            const DWORD dashEnd = dashDelay + 150u;
            if (g_in.dashAt) {
                DWORD el = now - g_in.dashAt;
                if (el < dashEnd) {
                    if (dashHead) g_sprintAt = now;
                    if (el >= dashDelay) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                } else {
                    g_in.dashAt = 0;
                }
            }
            g_in.rClickWas = rClick;
        }
        // Export live stick/jump/ADS state & compute Boneworks/Bonelab progressive sprint (0..1)
        g_leftStickX.store(menuBtn ? 0.0f : ls.x, std::memory_order_relaxed);
        g_leftStickY.store(menuBtn ? 0.0f : ls.y, std::memory_order_relaxed);
        const bool adsHeld = (p.bLeftTrigger > 30) && !isBrut && !isDuel && !isGrim && !isTRex && !WeaponsVehicleForm() && !mountedTurret;
        const bool fireHeld = (p.bRightTrigger > 30) && !isBrut && !isDuel && !isGrim && !isTRex && !WeaponsVehicleForm() && !mountedTurret;
        g_adsHeld.store(adsHeld, std::memory_order_relaxed);
        // Vanilla TFOC slows movement during LT FineAim (0.5x) and HeavyMG/ChainBeam firing natively via
        // ATnPawn::SpeedModifiers, and does NOT slow normal hip-fire shooting (RT). Never add an artificial 0.76x slowdown.
        g_combatSlow.store(false, std::memory_order_relaxed);
        {
            static DWORD s_sprintTick = 0;
            static float s_sprintVal = 0.0f;
            const float dtS = s_sprintTick ? fminf((float)(now - s_sprintTick) * 0.001f, 0.1f) : 0.016f;
            s_sprintTick = now;

            // Automatic forward sprint speed (no weapon-lowering LB animation on robot form!).
            // Activates smoothly from unit direction uy = ls.y / r without firing or aiming, and drops on shoot/aim.
            const bool canAutoSprint = (g_cfg.bonelabSprint != 0) && (WeaponsRobotForm() || isTRex) &&
                                       !WeaponsVehicleForm() && !mountedTurret && !onTurret && !CameraSceneOn() &&
                                       !CameraSpecialMove() && !WheelIsOpen() && !menuBtn && !CameraIsClimbing() &&
                                       !adsHeld && !fireHeld;
            if (canAutoSprint) {
                const float mag = sqrtf(ls.x * ls.x + ls.y * ls.y);
                const float dzS = 0.20f;
                const float uy = (mag > 1e-4f) ? (ls.y / mag) : 0.0f;
                const bool fwdPush = (mag > dzS && uy > 0.10f);
                float fwdFrac = 0.0f;
                if (fwdPush) {
                    const float magT = std::min(std::max((mag - dzS) / (0.65f - dzS), 0.0f), 1.0f);
                    const float wRaw = std::min(std::max((uy - 0.10f) / 0.45f, 0.0f), 1.0f);
                    const float fwdW = wRaw * wRaw * (3.0f - 2.0f * wRaw);
                    fwdFrac = fwdW * magT;
                }
                const float rate = fwdFrac > s_sprintVal ? (dtS / 0.14f) : (dtS / 0.08f);
                if (s_sprintVal < fwdFrac) s_sprintVal = std::min(fwdFrac, s_sprintVal + rate);
                else s_sprintVal = std::max(fwdFrac, s_sprintVal - rate);
                if (isTRex && fwdPush && uy > 0.35f) {
                    p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                }
            } else {
                // Firing or aiming immediately turns off sprint speed.
                if (fireHeld || adsHeld) s_sprintVal = 0.0f;
                else s_sprintVal = std::max(0.0f, s_sprintVal - dtS / 0.08f);
            }
            g_bonelabSprint01.store(s_sprintVal, std::memory_order_relaxed);
        }
        // Mounted ship turret steering (e.g. Combaticons Energon Transport before Bruticus):
        // Left Stick Left / Right directly drives native LB / RB (move/bank ship left / right).
        static int s_turretSteerDir = 0;
        if ((mountedTurret || onTurret) && !cine && !menuBtn && !calibHeld) {
            const float thresh = s_turretSteerDir != 0 ? 0.22f : 0.32f;
            int steerDir = ls.x < -thresh ? -1 : ls.x > thresh ? 1 : 0;
            if (steerDir < 0) p.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
            else if (steerDir > 0) p.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
            if (steerDir != s_turretSteerDir) {
                if (steerDir != 0) {
                    VRHaptic(0, 0.22f, 0.025f);
                    Log("vr: turret ship steer %s (left stick %.2f -> %s)", steerDir < 0 ? "LEFT" : "RIGHT", ls.x, steerDir < 0 ? "LB" : "RB");
                }
                s_turretSteerDir = steerDir;
            }
        } else {
            s_turretSteerDir = 0;
        }
        // Spread both gripped hands sideways from the chest. The left stick click also transforms.
        // On Grimlock (robot AND T-Rex), native transform/Rage is RB (XINPUT_GAMEPAD_RIGHT_SHOULDER) rather than L3.
        static int transformPulse;
        if (!isBrut && !isDuel && !onTurret && !WheelIsOpen() && !CameraIsClimbing() && TransformGesture(gripDown && !fuseGrip, grip1Down && !fuseGrip)) {
            transformPulse = 8;
            DesigBack(now, "transforming");
            g_twoHand = false;
        }
        const WORD xformBtn = (isGrim || isTRex) ? XINPUT_GAMEPAD_RIGHT_SHOULDER : XINPUT_GAMEPAD_LEFT_THUMB;
        if (transformPulse > 0) { p.wButtons |= xformBtn; transformPulse--; }
        if (lClick && !isBrut && !isDuel) p.wButtons |= xformBtn;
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

    g_boostSteeringAt = gameplay && WeaponsVehicleForm() && !WeaponsTankForm() && p.bLeftTrigger > 30 ? now : 0;
    float pullY = 0.0f;
    int grappleHand = GrapplePull(pullY);
    if (grappleHand >= 0 && pullY < 0.0f) {
        p.sThumbLX = 0;
        p.sThumbLY = AxisToShort(pullY);
    }
    if (gameplay && BossModeLocalIsGrabbedHunter(nullptr)) {
        BossModeReportGrabPad(p.sThumbLX, p.sThumbLY, p.wButtons);
        p.sThumbLX = 0;
        p.sThumbLY = 0;
        p.bRightTrigger = 0;
        p.bLeftTrigger = 0;
        p.wButtons &= ~(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_Y |
                        XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_RIGHT_THUMB);
    }
    if (gameplay && !UIMenuCapturesInput() && !StoreInUse() && CameraCutsceneMoveLocked()) {
        p.sThumbLX = 0;
        p.sThumbLY = 0;
        p.wButtons &= ~(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_LEFT_THUMB);
        g_leftStickX.store(0.0f, std::memory_order_relaxed);
        g_leftStickY.store(0.0f, std::memory_order_relaxed);
    }
    const bool suppressBrutWalkRumble = gameplay && BodyIsBruticus() && !CameraSceneOn() &&
                                        p.bRightTrigger < 40 && VRKickPhase() <= 0.01f &&
                                        (now - CameraLastDamageTick() > 350);
    VRUpdateHaptics(now, grappleHand < 0 && !suppressBrutWalkRumble && !SettingsIsOpen() && !WheelIsOpen());

    if (p.wButtons != g_in.logged) {
        Log("vr: pad buttons %04X (%s)", p.wButtons, gameplay ? "gameplay" : "menu");
        g_in.logged = p.wButtons;
    }
    {   // the left trigger squeezed or let go: what reached the pad (a squeeze the mod swallowed shows as pad 0)
        static int s_ltWas = -1;
        const float ltRaw = GetFloat(xr.trigger[0]);
        const int ltNow = (ltRaw > 0.5f ? 1 : 0) | (p.bLeftTrigger > 60 ? 2 : 0);
        if (ltNow != s_ltWas) {
            s_ltWas = ltNow;
            Log("vr: left trigger %.2f -> pad %d (%s)", ltRaw, (int)p.bLeftTrigger, gameplay ? "gameplay" : "menu");
        }
    }
    g_fireTriggerDown = IsMountedTurretNow(now) ? std::max(p.bRightTrigger, p.bLeftTrigger) : p.bRightTrigger;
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
static void LogEyesVirtualMemoryOnce()
{
    static bool s_logged = false;
    if (!s_logged && g_eyes[0].sc && g_eyes[1].sc) {
        s_logged = true;
        Log("vr: 32-bit VA free %u MB (g_eyes %ux%u)", AvailVirtualMB(), g_eyes[0].width, g_eyes[0].height);
    }
}
static XrCompositionLayerProjectionView g_eyeViews[2];
static bool g_eyeHave[2];
static int g_nextEye;
static volatile DWORD g_lastStereoTick;

static bool StereoActive() { return GetTickCount() - g_lastStereoTick < 1500; }

static EyeFrame g_pairEyes[2];         // the stereo pair located for this tick's double drawing
static volatile int g_drawEye = -1;     // the eye the viewport drawing under way is for (-1: none)
void VRSetDrawEye(int eye) { g_drawEye = eye; }
int VRDrawEye() { return g_drawEye; }

static std::atomic<float> g_stageLocalY{ 0.0f };
static std::atomic<float> g_stageStandEyeY{ 0.0f };
static std::atomic<bool>  g_stageFloorValid{ false };

static void UpdateStageFloor(XrTime t)
{
    if (!xr.stageSpace || !xr.localSpace || !t) return;
    static DWORD lastAt = 0;
    DWORD now = GetTickCount();
    if (lastAt && now - lastAt < 80) return;
    lastAt = now;
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    if (XR_FAILED(xrLocateSpace(xr.localSpace, xr.stageSpace, t, &loc)) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) return;
    float ly = loc.pose.position.y;
    if (!isfinite(ly) || ly < 0.70f || ly > 2.35f) return;
    float prevL = g_stageLocalY.load();
    bool recentered = fabsf(ly - prevL) > 0.10f;
    g_stageLocalY.store(ly);

    float standY = g_stageStandEyeY.load();
    if (recentered || standY < 0.70f) standY = ly;
    if (xr.viewSpace) {
        XrSpaceLocation vloc = { XR_TYPE_SPACE_LOCATION };
        if (XR_SUCCEEDED(xrLocateSpace(xr.viewSpace, xr.stageSpace, t, &vloc)) &&
            (vloc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
            isfinite(vloc.pose.position.y) && vloc.pose.position.y > standY && vloc.pose.position.y <= 2.25f) {
            // Smoothly raise standing eye height if the player launched seated and then stood up
            standY += (vloc.pose.position.y - standY) * 0.25f;
        }
    }
    standY = std::max(1.05f, std::min(standY, 2.25f));
    g_stageStandEyeY.store(standY);
    if (!g_stageFloorValid.exchange(true) || recentered) {
        if (recentered) { g_mainPanel.placed = false; g_pausePanel.placed = false; }
        Log("vr: physical floor calibrated via STAGE (LOCAL origin %.2f m, standing eye %.2f m above real floor)", ly, standY);
    }
}

bool VRFloorCalibration(float& standingEyeM, float& stageBiasM)
{
    const bool hasStage = g_stageFloorValid.load();
    const float localY = g_stageLocalY.load();
    const float autoStand = hasStage ? g_stageStandEyeY.load() : 1.65f;
    standingEyeM = (g_cfg.playerHeight >= 0.90f && g_cfg.playerHeight <= 2.30f) ? g_cfg.playerHeight : autoStand;
    stageBiasM = hasStage ? (localY - standingEyeM) : 0.0f;
    // Clamp stage bias conservatively so anomalous tracking spikes cannot teleport the camera vertically
    if (stageBiasM < -1.0f) stageBiasM = -1.0f;
    if (stageBiasM > 1.0f) stageBiasM = 1.0f;
    return hasStage;
}

static VRHandPose g_reticleAim;   // (g_stereoMutex) the gun hand's shot ray (ShotPose)
static VRHandPose g_gunAim;       // (g_stereoMutex) ... and its aim as the gun sits (the gun's own line while adjusting)
static bool LocateEyes(const int* eyes, int count, VREyeView* outs)
{
    if (!xr.running || !g_lastDisplayTime.load()) return false;
    UpdateStageFloor(g_lastDisplayTime.load());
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
            XrSpaceVelocity vel = { XR_TYPE_SPACE_VELOCITY };
            XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION, (k == 1) ? &vel : nullptr };
            if (XR_FAILED(xrLocateSpace(sp[k], xr.localSpace, li.displayTime, &loc))) continue;
            const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
            if ((loc.locationFlags & need) != need) continue;
            VRHandPose& d = *dst[k];
            d.valid = true;
            d.px = loc.pose.position.x; d.py = loc.pose.position.y; d.pz = loc.pose.position.z;
            d.qx = loc.pose.orientation.x; d.qy = loc.pose.orientation.y; d.qz = loc.pose.orientation.z;
            d.qw = loc.pose.orientation.w;
            if (k == 1 && (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT)) {
                d.velValid = true;
                d.linVel[0] = vel.linearVelocity.x;
                d.linVel[1] = vel.linearVelocity.y;
                d.linVel[2] = vel.linearVelocity.z;
                if (vel.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) {
                    d.angVel[0] = vel.angularVelocity.x;
                    d.angVel[1] = vel.angularVelocity.y;
                    d.angVel[2] = vel.angularVelocity.z;
                }
            }
        }
        if (grip[h].velValid && aim[h].valid) {
            memcpy(aim[h].linVel, grip[h].linVel, sizeof(aim[h].linVel));
            memcpy(aim[h].angVel, grip[h].angVel, sizeof(aim[h].angVel));
            aim[h].velValid = true;
        }
    }
    GripRefresh();
    VRHandPose rawAim[2] = { aim[0], aim[1] }, rawGrip[2] = { grip[0], grip[1] };
    GripApply(aim[1], grip[1]);                                // (how the gun sits in the hand; frozen while adjusting)
    GunPoseApply(aim[1], grip[1], grip[0], views[0].pose, li.displayTime);   // (two-handed, smoothed)
    VRHandPose shot = ShotPose(aim[1], grip[1]);               // (where it shoots: muzzle origin + AimTurn)
    // the designator in the hand with its call on (designator.cpp): the game aims along it, from its tip - the marker
    // where it points, the beam out of it
    if (DesignatorOn() && (g_desigHeld ? aim[0].valid : aim[1].valid)) {
        const VRHandPose& src = g_desigHeld ? aim[0] : shot;
        const XrVector3f f = QRot({ src.qx, src.qy, src.qz, src.qw }, { 0, 0, -1 });
        shot = src;
        shot.px += f.x * 0.06f; shot.py += f.y * 0.06f; shot.pz += f.z * 0.06f;
        std::lock_guard<std::mutex> lock(g_desigTipMutex);
        g_desigTip = { shot.px, shot.py, shot.pz };
        g_desigTipAt = GetTickCount();
    }
    // PhysicalAim: the gun raised to the ready position - in front of the face and pointing where you look (TWFC-VR's
    // rule: the gun hand within 0.45 m of the head, not below it, along the gaze) - aims finely without LT
    g_raised = false;
    g_sightsRaised = false;
    if (aim[1].valid && !g_rightEmpty && !BodyIsBruticus() && !BodyIsGrimlock() && !WeaponsSwordDuel()) {
        const XrPosef& h = views[0].pose;
        XrVector3f hf = QRot(h.orientation, { 0, 0, -1 });
        XrVector3f gf = QRot({ shot.qx, shot.qy, shot.qz, shot.qw }, { 0, 0, -1 });
        float dx = aim[1].px - h.position.x, dy = aim[1].py - h.position.y, dz = aim[1].pz - h.position.z;
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        float along = gf.x * hf.x + gf.y * hf.y + gf.z * hf.z;
        g_sightsRaised = dist < 0.45f && dy > -0.30f && along > 0.72f;
        if (g_twoHand)
            g_raised = dist < 0.45f && dy > -0.30f && along > 0.8f;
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
        for (int h = 0; h < 2; h++) { o.aim[h] = aim[h]; o.grip[h] = grip[h]; o.rawAim[h] = rawAim[h]; o.rawGrip[h] = rawGrip[h]; }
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

static bool ScopeWanted(VRHandPose& a, VRHandPose* gunOut = nullptr)
{
    if (!g_cfg.scope || g_cfg.aimMode != 1 || !CameraOwnsTurning() || !VRSniperScopeActive()) return false;
    std::lock_guard<std::mutex> lock(g_stereoMutex);
    a = g_reticleAim;
    if (gunOut) *gunOut = g_gunAim.valid ? g_gunAim : a;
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
    VRHandPose a, gunA;
    if (!ScopeWanted(a, &gunA)) return;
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
    XrVector3f c = ScopeCenter(gunA, sc);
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
    if (!CopyToChain(c, bb, nullptr, 0, nullptr)) return;
    LogEyesVirtualMemoryOnce();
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
    if (!CopyToChain(c, bb, nullptr, 0, nullptr)) return;
    LogEyesVirtualMemoryOnce();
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
static XrRect2Di ComputeMenuCrop(UINT w, UINT h, float* outNormRect = nullptr, bool movie16x9 = false);
static void BlitServerBrowserIntoTarget(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11RenderTargetView* rtv,
                                        UINT targetW, UINT targetH, const float* cropNorm, bool linearize);

static bool CopyHud(ID3D11ShaderResourceView* srv, ID3D11ShaderResourceView* subs)
{
    const bool drawSubs = subs && !CameraHeldPair() && !CameraLiveMenuRoomActive() && !UIMenuCapturesInput();
    if (!srv && !drawSubs) return false;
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
    if (srv) {
        float bezelRect[4] = {};
        bool drawBezel = ((CameraHeldPair() && !StoreInUse()) || CameraLiveMenuRoomActive()) && !MovieAnyPlaying();
        if (drawBezel) ComputeMenuCrop(w, h, bezelRect, false);
        xr.blit.Draw(xr.device, imm, srv, g_hudChain.rtvs[idx], w, h, xr.linearize, true,
                     nullptr, false, false, nullptr, false, nullptr, nullptr);
        if (ServerBrowserIsOpen() && CameraLiveMenuRoomActive() && !CameraInGameplay() && !MovieAnyPlaying()) {
            BlitServerBrowserIntoTarget(xr.device, imm, g_hudChain.rtvs[idx], w, h, drawBezel ? bezelRect : nullptr, xr.linearize);
        }
    }
    if (drawSubs) {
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
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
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

// Unified VR Menu Surface descriptor supporting curved 16:9 cylinder (XR_KHR_composition_layer_cylinder) & flat 16:9 quad fallback
struct MenuSurface {
    bool valid = false;
    bool curved = false;
    bool blendAlpha = false;
    XrPosef screenPose = { { 0, 0, 0, 1 }, { 0, 0, 0 } };   // center of the 16:9 image facing +Z
    XrPosef layerPose = { { 0, 0, 0, 1 }, { 0, 0, 0 } };    // cylinder axis center (if curved) or screenPose (if flat)
    float width = 2.6f, height = 1.4625f;
    float radius = 3.7f, centralAngle = 0.698f;
    XrRect2Di crop = {};
    uint32_t texW = 0, texH = 0;
    XrSwapchain sc = XR_NULL_HANDLE;
};

static void ComputeServerBrowserRect(float targetW, float targetH, const float* cropNorm,
                                     float& outPx0, float& outPy0, float& outPw, float& outPh,
                                     float& outCropU0, float& outCropV0, float& outCropU1, float& outCropV1)
{
    const float cu0 = cropNorm ? cropNorm[0] : 0.0f;
    const float cv0 = cropNorm ? cropNorm[1] : 0.0f;
    const float cu1 = cropNorm ? cropNorm[2] : 1.0f;
    const float cv1 = cropNorm ? cropNorm[3] : 1.0f;
    const float cx0 = cu0 * targetW;
    const float cy0 = cv0 * targetH;
    const float cw  = std::max(1.0f, (cu1 - cu0) * targetW);
    const float ch  = std::max(1.0f, (cv1 - cv0) * targetH);
    const float sbAspect = (float)kServerBrowserW / (float)kServerBrowserH;
    float pw = std::min(cw * 0.86f, ch * 0.82f * sbAspect);
    float ph = pw / sbAspect;
    outPx0 = cx0 + (cw - pw) * 0.5f;
    outPy0 = cy0 + (ch - ph) * 0.5f;
    outPw  = pw;
    outPh  = ph;
    outCropU0 = (outPx0 - cx0) / cw;
    outCropV0 = (outPy0 - cy0) / ch;
    outCropU1 = (outPx0 + pw - cx0) / cw;
    outCropV1 = (outPy0 + ph - cy0) / ch;
}

static void BlitServerBrowserIntoTarget(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11RenderTargetView* rtv,
                                        UINT targetW, UINT targetH, const float* cropNorm, bool linearize)
{
    if (!dev || !imm || !rtv || !targetW || !targetH || !ServerBrowserIsOpen()) return;
    static struct {
        ID3D11Device* dev = nullptr;
        Blitter blit;
        ID3D11Texture2D* tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        bool failed = false;
    } s_sb;
    bool freshTex = false;
    if (s_sb.dev != dev) {
        SafeRelease(s_sb.srv); SafeRelease(s_sb.tex);
        s_sb.dev = dev; s_sb.failed = !s_sb.blit.Init(dev);
        if (!s_sb.failed) {
            D3D11_TEXTURE2D_DESC td = { (UINT)kServerBrowserW, (UINT)kServerBrowserH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
            if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &s_sb.tex)) && s_sb.tex) {
                dev->CreateShaderResourceView(s_sb.tex, nullptr, &s_sb.srv);
                freshTex = true;
            }
        }
    }
    static std::vector<uint32_t> s_sbPx;
    int sbW = 0, sbH = 0; bool sbChg = false;
    if (!s_sb.failed && s_sb.tex && s_sb.srv && ServerBrowserRenderPixels(s_sbPx, sbW, sbH, sbChg) && !s_sbPx.empty()) {
        if (sbChg || freshTex) imm->UpdateSubresource(s_sb.tex, 0, nullptr, s_sbPx.data(), (UINT)sbW * 4, 0);
        float px0 = 0, py0 = 0, pw = 0, ph = 0, cu0 = 0, cv0 = 0, cu1 = 1, cv1 = 1;
        ComputeServerBrowserRect((float)targetW, (float)targetH, cropNorm, px0, py0, pw, ph, cu0, cv0, cu1, cv1);
        ServerBrowserSetViewportNorm(cu0, cv0, cu1, cv1);
        D3D11_VIEWPORT vp = { px0, py0, pw, ph, 0.0f, 1.0f };
        s_sb.blit.Draw(dev, imm, s_sb.srv, rtv, targetW, targetH, linearize, true, &vp, true);
    }
}

static XrRect2Di ComputeMenuCrop(UINT w, UINT h, float* outNormRect, bool movie16x9)
{
    XrRect2Di r = { { 0, 0 }, { (int32_t)w, (int32_t)h } };
    const float maxRatio = movie16x9 ? 1.72f : 1.52f;
    const float heightMul = movie16x9 ? (9.0f / 16.0f) : (9.0f / 14.0f);
    if (w > 0 && h > 0 && (float)w / (float)h < maxRatio) {
        int32_t ch = (int32_t)lroundf((float)w * heightMul);
        if (ch > 0 && (UINT)ch <= h) {
            r.offset.y = ((int32_t)h - ch) / 2;
            r.extent.height = ch;
        }
    }
    if (outNormRect && w > 0 && h > 0) {
        outNormRect[0] = (float)r.offset.x / (float)w;
        outNormRect[1] = (float)r.offset.y / (float)h;
        outNormRect[2] = (float)(r.offset.x + r.extent.width) / (float)w;
        outNormRect[3] = (float)(r.offset.y + r.extent.height) / (float)h;
    }
    return r;
}

static bool InitMenuSurface(MenuSurface& s, XrSwapchain sc, uint32_t texW, uint32_t texH,
                            const XrPosef& centerPose, float width, float curveDeg, bool blendAlpha, bool movie16x9 = false)
{
    if (!sc || !texW || !texH) { s = {}; return false; }
    s.valid = true;
    s.sc = sc;
    s.texW = texW;
    s.texH = texH;
    s.crop = ComputeMenuCrop(texW, texH, nullptr, movie16x9);
    s.blendAlpha = blendAlpha;
    s.screenPose = centerPose;
    s.width = std::max(0.1f, width);
    const float imgAspect = (s.crop.extent.height > 0) ? ((float)s.crop.extent.width / (float)s.crop.extent.height) : (16.0f / 9.0f);
    s.height = s.width / imgAspect;
    float angRad = curveDeg * 0.0174532925f;
    s.curved = xr.hasCylinder && g_cfg.menuCurved != 0 && angRad > 0.05f;
    if (s.curved) {
        s.centralAngle = std::min(std::max(angRad, 0.10f), 1.57f);
        s.radius = s.width / s.centralAngle;
        XrVector3f back = QRot(centerPose.orientation, { 0.0f, 0.0f, 1.0f });
        s.layerPose.orientation = centerPose.orientation;
        s.layerPose.position = {
            centerPose.position.x + back.x * s.radius,
            centerPose.position.y + back.y * s.radius,
            centerPose.position.z + back.z * s.radius
        };
    } else {
        s.centralAngle = 0.0f;
        s.radius = 0.0f;
        s.layerPose = centerPose;
    }
    return true;
}

static const XrCompositionLayerBaseHeader* BuildMenuSurfaceLayer(const MenuSurface& s,
                                                                 XrCompositionLayerCylinderKHR& cyl,
                                                                 XrCompositionLayerQuad& quad)
{
    if (!s.valid) return nullptr;
    if (s.curved) {
        cyl = { XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
        cyl.layerFlags = s.blendAlpha ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
        cyl.space = xr.localSpace;
        cyl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        cyl.subImage.swapchain = s.sc;
        cyl.subImage.imageRect = s.crop;
        cyl.pose = s.layerPose;
        cyl.radius = s.radius;
        cyl.centralAngle = s.centralAngle;
        cyl.aspectRatio = s.width / std::max(s.height, 0.01f);
        return (const XrCompositionLayerBaseHeader*)&cyl;
    }
    quad = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    quad.layerFlags = s.blendAlpha ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
    quad.space = xr.localSpace;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage.swapchain = s.sc;
    quad.subImage.imageRect = s.crop;
    quad.pose = s.screenPose;
    quad.size = { s.width, s.height };
    return (const XrCompositionLayerBaseHeader*)&quad;
}

static XrQuaternionf BasisToQuat(XrVector3f x, XrVector3f y, XrVector3f z);

static void PlaceUprightInFront(const XrPosef& head, float dist, float dy, XrPosef& outPose, float& outYaw)
{
    XrVector3f f = QRot(head.orientation, { 0.0f, 0.0f, -1.0f });
    float l = sqrtf(f.x * f.x + f.z * f.z);
    f = l > 1e-3f ? XrVector3f{ f.x / l, 0.0f, f.z / l } : XrVector3f{ 0.0f, 0.0f, -1.0f };
    outYaw = atan2f(-f.x, -f.z);
    outPose.position = { head.position.x + f.x * dist, head.position.y + dy, head.position.z + f.z * dist };
    XrVector3f back = { -f.x, 0.0f, -f.z }, right = { back.z, 0.0f, -back.x }, up = { 0.0f, 1.0f, 0.0f };
    outPose.orientation = BasisToQuat(right, up, back);
}

static void PlaceAtCalibratedForward(const XrPosef& head, float dist, float dy, XrPosef& outPose, float& outYaw)
{
    outYaw = 0.0f;
    outPose.position = { head.position.x, head.position.y + dy, head.position.z - dist };
    outPose.orientation = { 0.0f, 0.0f, 0.0f, 1.0f };
}

static bool ShouldRecenterMenuPose(const XrPosef& head, float panelYaw, bool allowAuto = true)
{
    if (g_menuRecenterReq.exchange(false)) return true;
    if (!allowAuto) return false;
    XrVector3f hf = QRot(head.orientation, { 0.0f, 0.0f, -1.0f });
    if (hf.x * hf.x + hf.z * hf.z < 0.05f) return false;
    float headYaw = atan2f(-hf.x, -hf.z);
    float dy = headYaw - panelYaw;
    while (dy > 3.14159265f) dy -= 6.2831853f;
    while (dy < -3.14159265f) dy += 6.2831853f;
    return fabsf(dy) > (70.0f * 0.0174532925f);
}

static bool BuildPauseScreen(const XrPosef& headPose, MenuSurface& surf)
{
    if (!g_hudHasImage) return false;
    if (!g_pausePanel.placed || ShouldRecenterMenuPose(headPose, g_pausePanel.yaw)) {
        PlaceUprightInFront(headPose, std::max(0.7f, g_cfg.pauseScreenDist), -0.04f, g_pausePanel.pose, g_pausePanel.yaw);
        g_pausePanel.placed = true;
    }
    return InitMenuSurface(surf, g_hudChain.sc, g_hudChain.width, g_hudChain.height,
                           g_pausePanel.pose, g_cfg.pauseScreenWidth, g_cfg.pauseCurveDeg, true);
}

static bool BuildMainMenuScreen(const XrPosef& headPose, XrSwapchain sc, uint32_t w, uint32_t h, bool blendAlpha, MenuSurface& surf)
{
    if (!sc || !w || !h) return false;
    const float dist = std::max(1.0f, g_cfg.menuScreenDist);
    if (!g_mainPanel.placed) {
        PlaceAtCalibratedForward(headPose, dist, -0.04f, g_mainPanel.pose, g_mainPanel.yaw);
        g_mainPanel.placed = true;
        Log("vr: main menu placed at calibrated forward (yaw=0.0, dist=%.2f)", dist);
    } else if (ShouldRecenterMenuPose(headPose, g_mainPanel.yaw, !MovieAnyPlaying())) {
        PlaceUprightInFront(headPose, dist, -0.04f, g_mainPanel.pose, g_mainPanel.yaw);
    }
    return InitMenuSurface(surf, sc, w, h, g_mainPanel.pose, g_cfg.menuScreenWidth, g_cfg.menuCurveDeg, blendAlpha, MovieAnyPlaying());
}

// [VR] StoreScreen (the user, 2026-11-16: "the upgrade screen on the Teletraan itself"): stands on the console
// (camera.cpp places it: StoreScreenAt), turned toward where the player stands, StoreScreenAt's width (m).
static bool BuildStoreScreen(MenuSurface& surf)
{
    float c[3], lc[3];
    if (!g_cfg.storeScreen || !g_hudHasImage || !CameraStoreScreen(c) || !CameraWorldToVR(c, lc)) return false;
    const float* o = g_cfg.storeScreenAt;
    float turn = atan2f(-lc[0], -lc[2]);
    XrPosef sp = { { 0.0f, sinf(turn * 0.5f), 0.0f, cosf(turn * 0.5f) }, { lc[0], lc[1], lc[2] } };
    float w = std::max(0.1f, o[3]);
    static DWORD logAt;
    if (GetTickCount() - logAt > 3000) {
        logAt = GetTickCount();
        Log("vr: the store's screen at %.2f %.2f %.2f (local), turned %.0f deg, %.2f m wide", lc[0], lc[1], lc[2], turn * 57.2958f, w);
    }
    return InitMenuSurface(surf, g_hudChain.sc, g_hudChain.width, g_hudChain.height, sp, w, 0.0f, true);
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

// L09 Final Sword Duel: slash detection accepts horizontal, diagonal, and overhead arcs (not just forward punch).
static bool DuelSwordSwing()
{
    XrPosef hand, head;
    float speed, along;
    if (!HandMotion(1, hand, head, speed, along)) return false;
    // Fallback to position-delta velocity if an OpenXR runtime omits XR_SPACE_VELOCITY_LINEAR_VALID_BIT.
    static bool s_havePrev = false;
    static XrVector3f s_prevRel = {};
    static DWORD s_prevAt = 0;
    DWORD now = GetTickCount();
    XrVector3f rel = { hand.position.x - head.position.x, hand.position.y - head.position.y, hand.position.z - head.position.z };
    if (speed < 0.05f && s_havePrev) {
        DWORD dtMs = now - s_prevAt;
        if (dtMs >= 8 && dtMs <= 250) {
            float dt = (float)dtMs * 0.001f;
            float vx = (rel.x - s_prevRel.x) / dt, vy = (rel.y - s_prevRel.y) / dt, vz = (rel.z - s_prevRel.z) / dt;
            float s2 = sqrtf(vx * vx + vy * vy + vz * vz);
            if (s2 > 0.05f && s2 < 18.0f) {
                speed = s2;
                const XrQuaternionf& o = head.orientation;
                float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
                along = (vx * fx + vy * fy + vz * fz) / s2;
            }
        }
    }
    if (!s_havePrev || now - s_prevAt >= 12) { s_prevRel = rel; s_prevAt = now; s_havePrev = true; }
    const float thresh = std::max(g_cfg.meleeSpeed * 0.85f, 1.35f);
    if (speed <= thresh || along < -0.55f) return false;
    VRHaptic(1, 0.60f, 0.055f);
    Log("vr: final duel sword slash (%.1f m/s)", speed);
    return true;
}

static bool CutsceneHandSwing()
{
    if (MeleePunch() || DuelSwordSwing()) return true;
    XrPosef hand, head;
    float speed = 0.0f, along = 0.0f;
    if (!LeftHandMotion(hand, head, speed, along)) return false;
    const float thresh = std::max(g_cfg.meleeSpeed * 0.85f, 1.35f);
    if (speed <= thresh || along < -0.45f) return false;
    VRHaptic(0, 0.60f, 0.055f);
    Log("vr: cutscene left hand swing (%.1f m/s)", speed);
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

static bool HandVelocityWorld(int h, XrPosef& hand, XrPosef& head, XrVector3f& velOut, float& speed, float& along)
{
    velOut = { 0, 0, 0 };
    speed = along = 0.0f;
    XrTime t = g_lastDisplayTime.load();
    if (!t || !xr.gripSpace[h] || !LocateSpace(xr.viewSpace, t, head)) return false;
    XrSpaceVelocity vel = { XR_TYPE_SPACE_VELOCITY };
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION, &vel };
    if (XR_FAILED(xrLocateSpace(xr.gripSpace[h], xr.localSpace, t, &loc)) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT))
        return false;
    hand = loc.pose;
    if (!(vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT)) return true;
    velOut = vel.linearVelocity;
    speed = sqrtf(velOut.x * velOut.x + velOut.y * velOut.y + velOut.z * velOut.z);
    const XrQuaternionf& o = head.orientation;
    float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
    if (speed > 0.01f) along = (velOut.x * fx + velOut.y * fy + velOut.z * fz) / speed;
    return true;
}

// Bruticus physical both-hand smashing: either left or right fist swung forward, sideways or downward triggers
// native melee damage (B) plus physical impulse in the exact direction of the player's hand swing.
static bool BruticusMeleePunch(int& outHand, float outDirWorld[3])
{
    outHand = -1;
    int bestH = -1;
    float bestSpd = 0.0f;
    XrVector3f bestV = { 0, 0, -1 };
    for (int h = 0; h < 2; h++) {
        if (h == 1 && !VRRightEmpty()) continue;
        XrPosef hand, head;
        XrVector3f v;
        float speed = 0.0f, along = 0.0f;
        if (!HandVelocityWorld(h, hand, head, v, speed, along)) continue;
        float grip = GetFloat(xr.grip[h]);
        float thresh = grip > 0.5f ? 1.50f : 1.85f;
        bool hit = (speed >= thresh && along > 0.10f) || (v.y < -1.65f && speed >= thresh) || (speed >= 2.25f && along > -0.35f);
        if (hit && speed > bestSpd) {
            bestSpd = speed;
            bestH = h;
            bestV = v;
        }
    }
    if (bestH < 0) return false;
    outHand = bestH;
    // Convert OpenXR room velocity (-Z fwd, +X right, +Y up) to UE world direction via CameraBodyYaw().
    float inv = bestSpd > 0.01f ? 1.0f / bestSpd : 1.0f;
    float ux = -bestV.z * inv, uy = bestV.x * inv, uz = bestV.y * inv;
    float yawRad = (int)CameraBodyYaw() * (6.2831853f / 65536.0f);
    float cy = cosf(yawRad), sy = sinf(yawRad);
    outDirWorld[0] = ux * cy - uy * sy;
    outDirWorld[1] = ux * sy + uy * cy;
    outDirWorld[2] = uz;
    VRHaptic(bestH, 0.95f, 0.11f);
    Log("vr: Bruticus melee smash (%s hand, %.1f m/s)", bestH ? "right" : "left", bestSpd);
    return true;
}

// Bruticus Vortex spinning rotor shield: STRICTLY button-only on Left Trigger (LT — NO arm-raise gesture).
// Displays and spins the forearm-mounted rotor blades and slices destructibles & enemies on contact with impact haptics.
static bool BruticusShieldGuard(DWORD now)
{
    static bool active = false;
    static DWORD lastHeld = 0;
    const bool ltHeld = GetFloat(xr.trigger[0]) > 0.45f;
    if (ltHeld) lastHeld = now;
    bool want = ltHeld || (active && now - lastHeld < 100);
    if (want && !active) {
        active = true;
        VRHaptic(0, 0.55f, 0.05f);
        Log("vr: Bruticus rotor shield on (LT)");
    } else if (!want && active) {
        active = false;
        VRHaptic(0, 0.20f, 0.025f);
        Log("vr: Bruticus rotor shield off");
    }
    return active;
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
    if (!DesignatorShown()) return -1;
    XrPosef hand, head;
    float speed, along;
    if (!LeftHandMotion(hand, head, speed, along)) return -1;
    XrVector3f at = DesignatorAt(head);
    float dx = hand.position.x - at.x, dy = hand.position.y - at.y, dz = hand.position.z - at.z;
    return (dx * dx + dy * dy + dz * dz < 0.15f * 0.15f) ? 2 : -1;
}

// Legacy belt T.E.C.H. pockets removed: Left-Hand Wrist Dock is the sole T.E.C.H. activation UI.
static int LeftPocket()
{
    return -1;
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
    DWORD openedAt = 0, snapAt = 0;
    int hand = 1;
    XrVector3f center = {}, right = {}, up = {};
    XrQuaternionf orient = { 0, 0, 0, 1 };
    int count = 0, hot = -1, current = -1;
    int item[10] = {};                       // weapon list index per slot, or kItemNext
    int weaponKind[10] = {};                 // 3D hologram silhouette kind for HoloWeaponSelect
    uint8_t weaponType[10] = {};             // TnWeapon._WeaponType: 1 = Primary (blue), 2 = Heavy (yellow)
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

// "Empty hand" chosen on the wheel (or auto-holstered near the wrist watch / while right hand climbs a ledge).
static std::atomic<bool> g_wristEmptyRight{ false };
bool VRRightEmpty() { return (g_rightEmpty || g_wristEmptyRight.load() || CameraClimbHandActive(1)) && WeaponsRobotForm(); }
void VRClearRightEmpty()
{
    if (g_rightEmpty) {
        g_rightEmpty = false;
        Log("vr: empty hand cleared (weapon picked up -> auto-equip)");
    }
}

// inputblock.cpp: the headset session is running (mouse/keyboard blocked meanwhile)
bool VRIsRunning() { return xr.running; }
// the dash button (right stick click, LB) held, or let go less than 0.8 s ago: the body goes where the head looks
bool VRSprinting() { DWORD t = g_sprintAt; return t && GetTickCount() - t < 800; }

// pull.cpp: a hand that holds nothing and may pull a pickup (robot form, not the equipment, no wheel open)
bool VRHandFree(int hand)
{
    if (!WeaponsRobotForm() || g_wheel.open) return false;
    if (PullHoldingProp(hand)) return false;
    if (hand == 0 && g_brutShieldActive.load()) return false;
    return hand == 0 ? !g_in.equipHeld : VRRightEmpty() || BodyRightHandFree();
}

void VRBuzz(int hand, float amplitude, float seconds) { VRHaptic(hand, amplitude, seconds); }
DWORD VRMeleeAt() { return g_in.punchAt; }

static int WeaponHoloKindFromLabel(const wchar_t* lbl)
{
    if (!lbl) return 0;
    wchar_t up[48] = {};
    for (int i = 0; i < 47 && lbl[i]; i++) up[i] = towupper(lbl[i]);
    if (wcsstr(up, L"ROCKET") || wcsstr(up, L"BAZOOKA") || wcsstr(up, L"MISSILE") || wcsstr(up, L"THERMO")) return 1;
    if (wcsstr(up, L"SNIPER") || wcsstr(up, L"SCOPED") || wcsstr(up, L"NULL") || wcsstr(up, L"PHOTON")) return 2;
    if (wcsstr(up, L"SHOTGUN") || wcsstr(up, L"SCATTER") || wcsstr(up, L"EMP")) return 3;
    if (wcsstr(up, L"HEAVY") || wcsstr(up, L"MG") || wcsstr(up, L"CHAIN") || wcsstr(up, L"X18") || wcsstr(up, L"SCRAP")) return 4;
    if (wcsstr(up, L"SAW") || wcsstr(up, L"GEAR") || wcsstr(up, L"SHREDDER") || wcsstr(up, L"DISC")) return 5;
    if (wcsstr(up, L"PISTOL") || wcsstr(up, L"CORRUPT") || wcsstr(up, L"PATH") || wcsstr(up, L"BLASTER")) return 6;
    if (wcsstr(up, L"REPAIR") || wcsstr(up, L"HEAL") || wcsstr(up, L"GRENADE") || wcsstr(up, L"RUST") || wcsstr(up, L"SLIME")) return 7;
    return 0;   // Assault rifle / Burst rifle / Ion blaster
}

static bool WeaponIsHeavySlot(const wchar_t* lbl, uint8_t wt, int slotIdx)
{
    if (wt == 2 || wt == 6) return true;
    if (wt == 1) return false;
    if (!lbl || !lbl[0]) return slotIdx == 1;
    wchar_t up[64] = {};
    for (int i = 0; i < 63 && lbl[i]; i++) up[i] = towupper(lbl[i]);
    if (wcsstr(up, L"ROCKET") || wcsstr(up, L"BAZOOKA") || wcsstr(up, L"MISSILE") || wcsstr(up, L"THERMO") ||
        wcsstr(up, L"SNIPER") || wcsstr(up, L"NULL") || wcsstr(up, L"HEAVY") || wcsstr(up, L"MG") ||
        wcsstr(up, L"X18") || wcsstr(up, L"SCRAP") || wcsstr(up, L"SAW") || wcsstr(up, L"GEAR") ||
        wcsstr(up, L"SHREDDER") || wcsstr(up, L"CLUSTER") || wcsstr(up, L"RIOT") || wcsstr(up, L"GRENADE") ||
        wcsstr(up, L"SLIME") || wcsstr(up, L"RUST") || wcsstr(up, L"SLOW") || wcsstr(up, L"SHOCK") ||
        wcsstr(up, L"CANNON") || wcsstr(up, L"MORTAR")) {
        if (wcsstr(up, L"PISTOL") || wcsstr(up, L"PLANEHEAVY")) return false;
        return true;
    }
    return false;
}

static void WheelAdd(Wheel& w, int item, const wchar_t* label, uint8_t wt = 0)
{
    if (w.count >= 10) return;
    w.item[w.count] = item;
    w.weaponKind[w.count] = WeaponHoloKindFromLabel(label);
    w.weaponType[w.count] = wt;
    wcscpy_s(w.label[w.count++], label);
}

static void WheelOpen(int handIndex)
{
    if (WeaponsVehicleForm() || WeaponsTRexForm() || BodyNoVrMelee()) {
        static DWORD s_toldAt;
        if (GetTickCount() - s_toldAt > 3000) {
            s_toldAt = GetTickCount();
            Log("vr: weapon wheel not opened (vehicle %d, t-rex %d, unarmed character %d)",
                (int)WeaponsVehicleForm(), (int)WeaponsTRexForm(), (int)BodyNoVrMelee());
        }
        return;
    }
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
    if (BodyIsBruticus() && !WeaponsVehicleForm()) {
        // Bruticus: only real weapon slot (Flamethrower); releasing outside leaves right hand empty for grab/smash.
        static const wchar_t kLabelFlame[] = L"\x041E\x0433\x043D\x0435\x043C\x0451\x0442"; // "Огнемёт"
        WheelAdd(w, 0, Tr(kLabelFlame, L"Flamethrower"), 2);
        w.current = g_rightEmpty ? -1 : 0;
    } else if (BodyIsGrimlock() && !WeaponsTRexForm() && !WeaponsVehicleForm()) {
        // Grimlock: only real weapon slot (Energon Sword); releasing outside leaves right hand empty.
        static const wchar_t kLabelSword[] = L"\x041C\x0435\x0447"; // "Меч"
        WheelAdd(w, 0, Tr(kLabelSword, L"Energon Sword"), 1);
        w.current = g_rightEmpty ? -1 : 0;
    } else {
        for (int i = 0; i < wl.count && w.count < 8; i++) {
            if (i == wl.current && !g_rightEmpty) w.current = w.count;
            WheelAdd(w, i, wl.name[i], wl.weaponType[i]);
        }
        // Consistent left=Primary(blue), right=Heavy(yellow) layout whenever we have 2 weapons
        if (w.count == 2 && WeaponIsHeavySlot(w.label[0], w.weaponType[0], 0) && !WeaponIsHeavySlot(w.label[1], w.weaponType[1], 1)) {
            std::swap(w.item[0], w.item[1]);
            std::swap(w.weaponKind[0], w.weaponKind[1]);
            std::swap(w.weaponType[0], w.weaponType[1]);
            wchar_t tmp[40]; wcscpy_s(tmp, w.label[0]); wcscpy_s(w.label[0], w.label[1]); wcscpy_s(w.label[1], tmp);
            if (w.current == 0) w.current = 1;
            else if (w.current == 1) w.current = 0;
        }
        if (!wl.count) {
            if (wl.known) { Log("vr: weapon wheel not opened (no robot weapons in the inventory)"); return; }
            WheelAdd(w, kItemNext, Tr(kLabelNext, L"Next weapon"));   // inventory unknown: still "next weapon"
        }
    }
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
    w.openedAt = GetTickCount();
    VRHaptic(handIndex, 0.3f, 0.03f);
    Log("vr: weapon wheel open (%d slots%s)", w.count, WeaponsVehicleForm() ? ", vehicle" : "");
}

static void WheelChoose()
{
    Wheel& w = g_wheel;
    g_wristEmptyRight.store(false);
    if (g_cfg.holoWeaponSelect && (w.hot < 0 || w.hot >= w.count)) {
        // In robot form, releasing outside any weapon leaves the hand empty; in vehicle form, simply keep current weapon
        if (!WeaponsVehicleForm()) {
            g_rightEmpty = true;
            Log("vr: holo weapon selector -> hand left empty");
            VRHaptic(w.hand, 0.22f, 0.025f);
        }
        return;
    }
    if (w.hot < 0 || w.hot >= w.count) return;
    int item = w.item[w.hot];
    g_rightEmpty = (item == kItemEmpty) && !WeaponsVehicleForm();
    if (item == kItemNext) g_in.weaponPulse = 6;
    else if (item >= 0) WeaponsSelect(item);
    Log("vr: %s -> slot %d (item %d)", g_cfg.holoWeaponSelect ? "holo weapon glove" : "weapon wheel", w.hot, item);
    VRHaptic(w.hand, g_cfg.holoWeaponSelect ? 0.85f : 0.6f, g_cfg.holoWeaponSelect ? 0.06f : 0.05f);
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
    float lx = d.x * w.right.x + d.y * w.right.y + d.z * w.right.z;
    float ly = d.x * w.up.x + d.y * w.up.y + d.z * w.up.z;
    int hot = -1;
    if (g_cfg.holoWeaponSelect && w.count > 0) {
        // Simple up + left/right hand motion (no forward push required!)
        const float dist2D = hypotf(lx, ly);
        if (ly >= 0.028f || (ly >= -0.015f && dist2D >= 0.052f)) {
            if (w.count == 1) {
                hot = 0;
            } else if (w.count == 2) {
                const float xHyst = (w.hot == 0) ? 0.014f : (w.hot == 1) ? -0.014f : 0.0f;
                hot = (lx < xHyst) ? 0 : 1;
            } else {
                const int n = std::min(w.count, 4);
                const float ang = atan2f(lx, std::max(ly, 0.020f)) * 57.2957795f;
                const float sectorDeg = 148.0f / (float)n;
                hot = std::max(0, std::min(n - 1, (int)floorf((ang + 74.0f) / sectorDeg)));
            }
        }
        if (hot != w.hot) {
            w.hot = hot;
            w.dirty = true;
            if (hot >= 0) {
                w.snapAt = GetTickCount();
                VRHaptic(w.hand, 0.72f, 0.045f);
            } else {
                VRHaptic(w.hand, 0.18f, 0.02f);
            }
        }
        return;
    }
    if (sqrtf(lx * lx + ly * ly) > g_cfg.wheelSize * 0.12f && w.count) {
        float a = atan2f(lx, ly);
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
    if ((BodyIsBruticus() || (BodyIsGrimlock() && !WeaponsTRexForm())) && !WeaponsVehicleForm()) {
        g_rightEmpty = !g_rightEmpty;
        Log("vr: %s right stick -> %s", BodyIsBruticus() ? "Bruticus" : "Grimlock", g_rightEmpty ? "Empty hand" : "Weapon");
        return;
    }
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
    const float u = std::min((GetTickCount() - g_wheel.openedAt) / 110.0f, 1.0f);
    const float ease = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);   // smooth holographic pop-in
    const float sz = g_cfg.wheelSize * (0.78f + 0.22f * ease);
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_wheelChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kWheelPx, (int32_t)kWheelPx } };
    q.pose.orientation = g_wheel.orient;
    q.pose.position = g_wheel.center;
    q.size = { sz, sz };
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
static const float kTurretReticleCut = 0.92f;
static bool IsMountedTurretNow(DWORD now);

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
static bool g_reticleGameTurret = false;

static void UpdateGameReticle(ID3D11ShaderResourceView* hud)
{
    bool scope = VRNativeScope();
    const bool turret = !scope && (IsMountedTurretNow(GetTickCount()) || WeaponsMountedTurret(CameraFirstPersonPawn()));
    if (!hud || (!scope && g_cfg.reticleStyle != 1)) return;
    ID3D11Resource* r = nullptr;
    hud->GetResource(&r);
    ID3D11Texture2D* tex = nullptr;
    if (r) { r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex); r->Release(); }
    if (!tex) return;
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    const float cut = scope ? 1.0f : (turret ? kTurretReticleCut : kReticleCut);
    UINT S = (UINT)(d.Width * cut) & ~1u;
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
        xr.blit.Draw(xr.device, imm, g_reticleCutSrv, g_reticleGame.rtvs[idx], C, C, xr.linearize, true, nullptr, false, false, nullptr, scope);
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(g_reticleGame.sc, &ri);
        g_reticleGameScope = scope;
        g_reticleGameTurret = turret;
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
    // cycle every image once, uploading inside acquire/wait/release so OpenXR spec is obeyed
    for (size_t i = 0; i < g_reticle.images.size(); i++) {
        uint32_t idx;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(g_reticle.sc, &ai, &idx))) {
            if (XR_SUCCEEDED(xrWaitSwapchainImage(g_reticle.sc, &wi)) && imm && idx < g_reticle.images.size()) {
                imm->UpdateSubresource(g_reticle.images[idx].texture, 0, nullptr, px.data(), S * 4, 0);
            }
            xrReleaseSwapchainImage(g_reticle.sc, &ri);
        }
    }
    SafeRelease(imm);
    Log("vr: aim reticle ready");
    return true;
}

static Chain g_reticleFlame;
static bool CreateFlameReticle()
{
    const UINT S = 128;
    if (!CreateChain(g_reticleFlame, S, S)) return false;
    std::vector<uint32_t> px(S * S, 0);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    const float c = S * 0.5f;
    for (UINT y = 0; y < S; y++) {
        for (UINT x = 0; x < S; x++) {
            float dx = (x + 0.5f) - c, dy = (y + 0.5f) - c;
            float r = sqrtf(dx * dx + dy * dy);
            float adx = fabsf(dx), ady = fabsf(dy);
            // Outer tactical flame ring (broken into 4 crisp arcs) + 4 diagonal corner ticks + glowing center dot
            float ringDist = fabsf(r - 36.0f);
            float diagGap = fabsf(adx - ady);
            bool inArc = (adx > 9.0f && ady > 9.0f);
            float ring = inArc ? clamp01(3.2f - ringDist) : 0.0f;
            float tick = (r > 24.0f && r < 52.0f) ? clamp01(2.4f - diagGap * 0.7071f) : 0.0f;
            float dot = clamp01(6.5f - r);
            float core = std::max({ ring, tick, dot });
            float outline = std::max({
                inArc ? clamp01(5.4f - ringDist) : 0.0f,
                (r > 22.0f && r < 54.0f) ? clamp01(4.4f - diagGap * 0.7071f) : 0.0f,
                clamp01(9.0f - r)
            });
            float glow = (inArc ? 0.35f * expf(-ringDist / 6.0f) : 0.0f) + 0.45f * expf(-r / 10.0f);
            float a = clamp01(std::max(outline * 0.85f, core + glow * (1.0f - core)));
            if (a < 0.01f) continue;
            // Bright fiery orange-amber with hot yellow-white core
            float cr = (dot > 0.3f ? 1.0f : 1.0f) * core + 1.0f * glow * (1.0f - core);
            float cg = (dot > 0.3f ? 0.90f : 0.48f) * core + 0.38f * glow * (1.0f - core);
            float cb = (dot > 0.3f ? 0.45f : 0.08f) * core + 0.04f * glow * (1.0f - core);
            uint32_t R = (uint32_t)(255.0f * clamp01(cr));
            uint32_t G = (uint32_t)(255.0f * clamp01(cg));
            uint32_t B = (uint32_t)(255.0f * clamp01(cb));
            uint32_t A = (uint32_t)(255.0f * a);
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
        }
    }
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    for (size_t i = 0; i < g_reticleFlame.images.size(); i++) {
        uint32_t idx;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(g_reticleFlame.sc, &ai, &idx))) {
            if (XR_SUCCEEDED(xrWaitSwapchainImage(g_reticleFlame.sc, &wi)) && imm && idx < g_reticleFlame.images.size()) {
                imm->UpdateSubresource(g_reticleFlame.images[idx].texture, 0, nullptr, px.data(), S * 4, 0);
            }
            xrReleaseSwapchainImage(g_reticleFlame.sc, &ri);
        }
    }
    SafeRelease(imm);
    Log("vr: Bruticus flamethrower reticle ready");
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

static std::mutex g_grabHintMutex;
static struct { bool active; int kind; XrVector3f at; XrVector3f norm; float radius; DWORD tick; } g_grabHints[2];
static Chain g_grabHintChains[5];

void VRSetGrabHint(int hand, const VRGrabHint& h)
{
    if (hand != 0 && hand != 1) return;
    std::lock_guard<std::mutex> lock(g_grabHintMutex);
    auto& dst = g_grabHints[hand];
    dst.active = h.active && (h.kind != kHintNone);
    if (dst.active) {
        dst.kind = h.kind;
        dst.at = { h.posLocal[0], h.posLocal[1], h.posLocal[2] };
        dst.norm = { h.normLocal[0], h.normLocal[1], h.normLocal[2] };
        dst.radius = h.radiusM;
        dst.tick = GetTickCount();
    }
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
static XrVector3f g_grappleCableDir{};
static float g_grappleAlignW = 0.0f;
static DWORD g_grappleFeedbackAt = 0;
static std::atomic<float> g_grappleTension01{ 0.0f };

bool VRGrappleHandFeedback(int hand, float offset[3], float cableDirXR[3], float& alignWeight)
{
    std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
    if (hand != 1 || !g_grappleFeedbackAt || GetTickCount() - g_grappleFeedbackAt > 150) {
        alignWeight = 0.0f;
        return false;
    }
    offset[0] = g_grappleOffset.x; offset[1] = g_grappleOffset.y; offset[2] = g_grappleOffset.z;
    if (cableDirXR) {
        cableDirXR[0] = g_grappleCableDir.x;
        cableDirXR[1] = g_grappleCableDir.y;
        cableDirXR[2] = g_grappleCableDir.z;
    }
    alignWeight = g_grappleAlignW;
    return true;
}

bool VRGrappleHandOffset(int hand, float offset[3])
{
    float dir[3] = {}, alignW = 0.0f;
    return VRGrappleHandFeedback(hand, offset, dir, alignW);
}

float VRGrappleTension01()
{
    return g_grappleTension01.load(std::memory_order_relaxed);
}

static int GrapplePull(float& stickY)
{
    static uintptr_t heldMove;
    static XrVector3f start, axis;
    static bool pulling, latchFired, wasPullMove;
    static float stretch, maxAhead, lastPullLoad;
    static XrVector3f lastPullAxis;
    static DWORD lastTick, hapticTick, feedbackLogTick, lastValid, attachTick;
    static DWORD recoilUntil, recoilStart;
    static XrVector3f recoilAxis, recoilCableDir;
    static float recoilAmp;
    uintptr_t move = 0;
    float target[3] = {};
    bool isLedge = false, isPull = false;
    const DWORD now = GetTickCount();
    XrPosef grip;
    XrTime t = g_lastDisplayTime.load();
    // Pose slots already follow the equipped hand, including SwapHands.
    const int hand = 1;
    const bool gameplay = CameraInGameplay(), menu = UIMenuCapturesInput(), store = StoreInUse(), movie = MoviePlaying();
    bool active = gameplay && !menu && !store && !movie;
    bool targetValid = active && CameraGrappleTargetEx(target, move, isLedge, isPull);
    if (!active && CameraGrappleTargetEx(target, move, isLedge, isPull)) {
        static DWORD told;
        if (now - told > 2000) {
            told = now;
            Log("vr: a grapple held off the hand: gameplay %d, a menu has the pad %d, store %d, movie %d", gameplay, menu, store, movie);
        }
    }
    bool tracked = targetValid && t && xr.gripSpace[hand] && LocateSpace(xr.gripSpace[hand], t, grip);
    if (!tracked) {
        if (active && heldMove != 0 && wasPullMove && lastPullLoad > 0.20f) {
            // Phase 4: Yield/Break damped recoil snap-back opposite the cable axis
            recoilStart = now;
            recoilUntil = now + 220;
            recoilAxis = lastPullAxis;
            recoilCableDir = { -lastPullAxis.x, -lastPullAxis.y, -lastPullAxis.z };
            recoilAmp = fminf(0.04f + lastPullLoad * 0.10f, 0.14f);
            VRHaptic(hand, 0.85f, 0.065f);
            VRHaptic(1 - hand, 0.30f, 0.040f);
            Log("vr: grapple yield snap-back (load=%.2f, amp=%.3f m)", lastPullLoad, recoilAmp);
            heldMove = 0; stretch = 0; pulling = false; wasPullMove = false; maxAhead = 0; lastPullLoad = 0; lastTick = 0; lastValid = 0;
        } else if (!active || !lastValid || now - lastValid > 500) {
            heldMove = 0; stretch = 0; pulling = false; wasPullMove = false; maxAhead = 0; lastPullLoad = 0; lastTick = 0; lastValid = 0;
        }
        if (active && recoilUntil && (int)(recoilUntil - now) > 0) {
            float rt = (now - recoilStart) * 0.001f;
            float decay = expf(-rt / 0.065f);
            float kick = recoilAmp * decay * cosf(rt * 26.0f);
            std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
            g_grappleOffset = { recoilAxis.x * kick, recoilAxis.y * kick, recoilAxis.z * kick };
            g_grappleCableDir = recoilCableDir;
            g_grappleAlignW = 0.55f * decay;
            g_grappleFeedbackAt = now;
            g_grappleTension01.store(0.0f, std::memory_order_relaxed);
            return -1;
        }
        recoilUntil = 0;
        std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
        g_grappleFeedbackAt = 0;
        g_grappleAlignW = 0.0f;
        g_grappleTension01.store(0.0f, std::memory_order_relaxed);
        return -1;
    }
    recoilUntil = 0;
    lastValid = now;
    XrVector3f live = { grip.position.x - target[0], grip.position.y - target[1], grip.position.z - target[2] };
    float liveLen = sqrtf(live.x * live.x + live.y * live.y + live.z * live.z);
    XrPosef headPose{};
    bool hasHead = xr.viewSpace && LocateSpace(xr.viewSpace, t, headPose);
    if (heldMove != move) {
        if (liveLen < 0.05f) {
            heldMove = 0; stretch = 0; wasPullMove = false; maxAhead = 0; lastPullLoad = 0;
            std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
            g_grappleFeedbackAt = 0;
            g_grappleAlignW = 0.0f;
            g_grappleTension01.store(0.0f, std::memory_order_relaxed);
            return -1;
        }
        start = grip.position;
        axis = { live.x / liveLen, live.y / liveLen, live.z / liveLen };
        float initAhead = hasHead
            ? ((headPose.position.x - grip.position.x) * axis.x +
               (headPose.position.y - grip.position.y) * axis.y +
               (headPose.position.z - grip.position.z) * axis.z)
            : 0.40f;
        maxAhead = initAhead;
        pulling = false; stretch = 0; lastTick = now; hapticTick = now; attachTick = now;
        latchFired = false; wasPullMove = isPull; lastPullAxis = axis; lastPullLoad = 0;
        heldMove = move;
        // Phase 1: Forward grapple launch shot
        VRHaptic(hand, 0.85f, 0.055f);
        Log("vr: grapple fired (%s, initAhead=%.2f m)", isLedge ? "ledge-zip" : isPull ? "env-pull" : "latch", initAhead);
    }
    XrVector3f liveAxis = (liveLen > 0.05f)
        ? XrVector3f{ live.x / liveLen, live.y / liveLen, live.z / liveLen }
        : axis;
    if (isPull) {
        wasPullMove = true;
        lastPullAxis = liveAxis;
    }
    float curAhead = hasHead
        ? ((headPose.position.x - grip.position.x) * liveAxis.x +
           (headPose.position.y - grip.position.y) * liveAxis.y +
           (headPose.position.z - grip.position.z) * liveAxis.z)
        : 0.40f;
    if (curAhead > maxAhead) maxAhead = curAhead;
    float ageS = (now - attachTick) * 0.001f;
    // Phase 1 & 2: Forward arm shoot-out (0..85 ms) + magnetic latch punch along -liveAxis (toward anchor)
    float launchBlend = fminf(ageS / 0.085f, 1.0f);
    float launchEase = 1.0f - (1.0f - launchBlend) * (1.0f - launchBlend);
    float punchFwd = 0.0f;
    if (ageS < 0.085f) {
        punchFwd = 0.08f * sinf(3.14159265f * (ageS / 0.085f));
    } else {
        if (!latchFired) {
            latchFired = true;
            VRHaptic(hand, 0.98f, 0.075f);
            VRHaptic(1 - hand, 0.25f, 0.040f);
        }
        if (ageS < 0.24f) {
            punchFwd = 0.07f * expf(-(ageS - 0.085f) / 0.060f);
        }
    }
    float dt = fminf((now - lastTick) * 0.001f, 0.05f);
    lastTick = now;
    XrVector3f off = {};
    float alignW = 0.0f;
    if (isPull) {
        // Phase 3A: Ergonomic head-relative pull anchor — arm launches out front and resists pull
        float pullDist = hasHead
            ? fmaxf(maxAhead - curAhead, 0.0f)
            : fmaxf((grip.position.x - start.x) * axis.x + (grip.position.y - start.y) * axis.y + (grip.position.z - start.z) * axis.z, 0.0f);
        float comfortScale = fminf(fmaxf((maxAhead - 0.06f) / 0.26f, 0.0f), 1.0f);
        float startThresh  = 0.07f + 0.09f * comfortScale;
        float keepThresh   = 0.04f + 0.06f * comfortScale;
        bool pull = pullDist > (pulling ? keepThresh : startThresh);
        if (pull != pulling) Log("vr: grapple pull %s (pullDist=%.2f m, maxAhead=%.2f m)", pull ? "started" : "released", pullDist, maxAhead);
        pulling = pull;
        if (pulling) stickY = -1.0f;
        float restAhead = fmaxf(maxAhead + 0.05f, 0.44f);
        float virtualAhead = restAhead - pullDist * 0.28f;
        float rawLead = hasHead ? (virtualAhead - curAhead) : (0.05f + pullDist * 0.72f);
        float desired = launchEase * fminf(fmaxf(rawLead, 0.04f) + punchFwd, 0.34f);
        stretch += (desired - stretch) * (1.0f - expf(-dt / 0.045f));
        float load = fminf(fmaxf((pullDist - 0.02f) / fmaxf(startThresh + 0.14f, 0.18f), 0.0f), 1.0f);
        lastPullLoad = load;
        g_grappleTension01.store(load, std::memory_order_relaxed);
        // 2-axis perpendicular strain micro-tremor scaled by load^2
        XrVector3f ref = (fabsf(liveAxis.y) < 0.85f) ? XrVector3f{ 0.0f, 1.0f, 0.0f } : XrVector3f{ 1.0f, 0.0f, 0.0f };
        XrVector3f u = { liveAxis.y * ref.z - liveAxis.z * ref.y,
                         liveAxis.z * ref.x - liveAxis.x * ref.z,
                         liveAxis.x * ref.y - liveAxis.y * ref.x };
        float uLen = sqrtf(u.x * u.x + u.y * u.y + u.z * u.z);
        if (uLen > 1e-4f) { u.x /= uLen; u.y /= uLen; u.z /= uLen; }
        XrVector3f v = { liveAxis.y * u.z - liveAxis.z * u.y,
                         liveAxis.z * u.x - liveAxis.x * u.z,
                         liveAxis.x * u.y - liveAxis.y * u.x };
        float tSec = now * 0.001f;
        float tremAmp = 0.0065f * load * load;
        float tu = tremAmp * sinf(tSec * 176.0f);
        float tv = tremAmp * cosf(tSec * 232.0f);
        off = { -liveAxis.x * stretch + u.x * tu + v.x * tv,
                -liveAxis.y * stretch + u.y * tu + v.y * tv,
                -liveAxis.z * stretch + u.z * tu + v.z * tv };
        alignW = fminf(ageS / 0.10f, 1.0f) * 0.82f;
        if (now - hapticTick >= 40 && ageS >= 0.12f) {
            float native = std::max(g_rumble[0].load(), g_rumble[1].load());
            float pulse = 0.82f + 0.18f * sinf(now * 0.085f);
            float hAmp = fminf(1.0f, std::max(native, (0.18f + load * 0.72f) * pulse));
            VRHaptic(hand, hAmp, 0.055f);
            hapticTick = now;
            if (now - feedbackLogTick > 500) {
                Log("vr: grapple tension %.3f m, load %.2f, haptic %.2f", stretch, load, hAmp);
                feedbackLogTick = now;
            }
        }
    } else {
        // Phase 3B: Ledge grapple zip / pre-input latch — forward reach & cable-zip rumble
        float restAhead = fmaxf(curAhead + 0.10f, isLedge ? 0.48f : 0.44f);
        float rawLead = hasHead ? (restAhead - curAhead) : (isLedge ? 0.12f : 0.06f);
        float desired = launchEase * fminf(fmaxf(rawLead, 0.06f) + punchFwd, 0.34f);
        stretch += (desired - stretch) * (1.0f - expf(-dt / 0.045f));
        g_grappleTension01.store(0.0f, std::memory_order_relaxed);
        off = { -liveAxis.x * stretch, -liveAxis.y * stretch, -liveAxis.z * stretch };
        alignW = fminf(ageS / 0.09f, 1.0f) * 0.85f;
        if (isLedge && now - hapticTick >= 45 && ageS >= 0.14f) {
            float zipAmp = 0.16f + 0.16f * (0.5f + 0.5f * sinf(now * 0.12f));
            VRHaptic(hand, zipAmp, 0.05f);
            hapticTick = now;
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_grappleFeedbackMutex);
        g_grappleOffset = off;
        g_grappleCableDir = { -liveAxis.x, -liveAxis.y, -liveAxis.z };
        g_grappleAlignW = alignW;
        g_grappleFeedbackAt = now;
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
// a new squeeze with the hand touching the crossbar or reaching towards any point along it. The reach allowance
// covers the gap left by the lever's collision while keeping the hand near crossbar height. The mod
// holds the game's X (LeverWantInteract) until the game's pull starts (through the game's take: the robot stood at the
// lever, the gun away - as a grip held on the use button did), and that hand holds the crossbar from there (LeverPull).
// A grip elsewhere with the crossbar that near uses nothing (true: no grip-use) - no button starts it.
static const float kLeverTouch = 0.50f;
static const float kLeverReachOut = 0.25f;
static const float kLeverReachSide = 0.35f;
static const float kLeverReachBelow = 0.55f;
static const float kLeverReachAbove = 0.25f;
static const float kLeverReachGap = 1.25f;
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

static const float kLeverContactGrab = 0.42f;   // m: max crossbar distance when gripping directly

static bool LeverStart(bool fresh0, bool fresh1, bool down0, bool down1, int& grabbedHand)
{
    XrTime t = g_lastDisplayTime.load();
    std::lock_guard<std::mutex> lock(g_leverMutex);
    DWORD now = GetTickCount();
    bool live = g_leverSite.lever && now - g_leverSite.tick < 600;
    if (g_lever.startHand >= 0) {
        bool held = (g_lever.startHand ? down1 : down0);
        if (!held) {
            Log("vr: the lever let go before the game took it");
            g_lever.startHand = -1;
        } else if (!live || g_leverSite.lever != g_lever.startLever) {
            Log("vr: the lever reached for is gone");
            g_lever.startHand = -1;
        } else if (!g_leverSite.started && !g_leverSite.taking && now - g_lever.startAt > kLeverStartWait) {
            Log("vr: the game did not take the lever in %.1f s (out of its reach, or not facing it?) - reach again",
                kLeverStartWait / 1000.0f);
            g_lever.startHand = -1;
        } else if (!g_leverSite.started && now - g_lever.startAt > kLeverTakeWait) {
            Log("vr: the game took the lever but its pull did not start in %.1f s - reach again", kLeverTakeWait / 1000.0f);
            g_lever.startHand = -1;
        } else {
            g_lever.tick = now;
        }
    }
    if (!g_cfg.leverByHand || !g_cfg.leverGrabStart || !live || g_leverSite.started || !g_leverSite.socket || !t) return false;
    XrVector3f a = g_leverSite.a, b = g_leverSite.b;
    XrPosef head, hand;
    if (!LocateSpace(xr.viewSpace, t, head)) return false;
    float barX = b.x - a.x, barZ = b.z - a.z;
    float barLength2 = barX * barX + barZ * barZ;
    auto alongBar = [&](const XrVector3f& pos) {
        return barLength2 > 1e-6f ? std::min(std::max(
            ((pos.x - a.x) * barX + (pos.z - a.z) * barZ) / barLength2, 0.0f), 1.0f) : 0.5f;
    };
    float headAlong = alongBar(head.position);
    if (hypotf(a.x + headAlong * barX - head.position.x, a.z + headAlong * barZ - head.position.z) > kLeverStartFar) {
        g_lever.startHand = -1;
        return false;
    }
    if (g_lever.startHand >= 0) {
        grabbedHand = g_lever.startHand;
        return true;
    }
    int h = -1;
    float best = 0.0f;
    for (int i = 0; i < 2; ++i) {
        bool grip = (i ? down1 : down0);
        if (!grip) continue;
        if (!xr.gripSpace[i] || !LocateSpace(xr.gripSpace[i], t, hand)) continue;
        float d = SegmentDist(hand.position, a, b);
        bool contact = d <= kLeverContactGrab;
        bool squeeze = (i ? fresh1 : fresh0);
        if (!contact && !squeeze) continue;
        float ox = hand.position.x - head.position.x, oz = hand.position.z - head.position.z;
        float along = alongBar(hand.position);
        float targetX = a.x + along * barX - head.position.x;
        float targetZ = a.z + along * barZ - head.position.z;
        float targetDist = hypotf(targetX, targetZ);
        float height = hand.position.y - (a.y + along * (b.y - a.y));
        float ahead = 0.0f, side = 0.0f;
        bool reached = false;
        if (targetDist >= 0.05f && targetDist <= kLeverStartFar) {
            ahead = (ox * targetX + oz * targetZ) / targetDist;
            side = fabsf(ox * targetZ - oz * targetX) / targetDist;
            reached = ahead >= kLeverReachOut && targetDist - ahead <= kLeverReachGap &&
                ahead <= targetDist + kLeverTouch && side <= kLeverReachSide &&
                height >= -kLeverReachBelow && height <= kLeverReachAbove;
        }
        bool ok = contact || (squeeze && (d <= kLeverTouch || (reached && d <= 0.72f)));
        if (squeeze || ok) {
            Log("vr: %s by the lever: the %s hand %.2f m from its crossbar, %.2f m out, %.2f m to the side, "
                "%+.2f m from bar height - %s", contact ? "grip contact" : "a squeeze", i ? "right" : "left", d, ahead, side, height,
                ok ? "grabbed it" : "not at it");
        }
        if (ok && (h < 0 || d < best)) { h = i; best = d; }
    }
    if (h >= 0) {
        grabbedHand = h;
        g_lever.startHand = h;
        g_lever.startLever = g_leverSite.lever;
        g_lever.startAt = now;
        g_lever.tick = now;
        VRHaptic(h, 0.4f, 0.05f);
        Log("vr: the lever grabbed by the %s hand - pulling directly", h ? "right" : "left");
    }
    return true;
}

static bool LeverWantInteract()
{
    uintptr_t actor = VRLeverGrabRequest();
    return actor && LeverUseReady(actor);
}

uintptr_t VRLeverGrabRequest()
{
    std::lock_guard<std::mutex> lock(g_leverMutex);
    const DWORD now = GetTickCount();
    return g_lever.startHand >= 0 && !g_leverSite.started &&
        g_lever.startLever == g_leverSite.lever && now - g_leverSite.tick < 600 &&
        now - g_lever.startAt <= kLeverTakeWait ? g_lever.startLever : 0;
}

bool VRLeverHand(uintptr_t lever, int& hand)
{
    std::lock_guard<std::mutex> lock(g_leverMutex);
    const DWORD now = GetTickCount();
    if (g_leverSite.lever != lever || now - g_leverSite.tick > 600) return false;
    if (g_lever.hand >= 0 && g_lever.lever == lever && now - g_lever.tick <= 600) {
        hand = g_lever.hand;
        return true;
    }
    if (g_lever.startHand >= 0 && g_lever.startLever == lever && now - g_lever.startAt <= kLeverTakeWait) {
        hand = g_lever.startHand;
        return true;
    }
    return false;
}

// VR input thread: true while a held lever is pulled by a hand (stickY: the left stick, -1 all the way back .. 0).
static bool LeverPull(bool down0, bool down1, bool walk, float& stickY)
{
    XrTime t = g_lastDisplayTime.load();
    std::lock_guard<std::mutex> lock(g_leverMutex);
    DWORD now = GetTickCount();
    bool on = g_leverSite.lever && g_leverSite.started && now - g_leverSite.tick < 600;
    XrVector3f at = { 0.5f * (g_leverSite.a.x + g_leverSite.b.x), 0.5f * (g_leverSite.a.y + g_leverSite.b.y),
                      0.5f * (g_leverSite.a.z + g_leverSite.b.z) };
    static DWORD s_leverFinishAt = 0;
    if (!g_cfg.leverByHand || !on || !t) {
        if (g_lever.hand >= 0 || g_lever.onSince)
            Log("vr: the lever's pull over%s", g_lever.finishing ? " (pulled to its end)" : g_lever.cancelAt ? " (cancelled)" : "");
        g_lever.hand = -1;
        g_lever.finishing = false;
        s_leverFinishAt = 0;
        g_lever.cancelPulse = 0;
        g_lever.cancelAt = 0;
        g_lever.onSince = 0;
        return false;
    }
    if (!g_lever.onSince) g_lever.onSince = now ? now : 1;
    (void)walk;
    if (g_lever.hand >= 0 && !g_lever.finishing && LeverHeldProgress() >= 0.97f && LeverWantsPush()) {
        g_lever.finishing = true;
        s_leverFinishAt = now ? now : 1;
    }
    // Abort hands-off finish immediately on native red-beam rollback or 1.2 s timeout so right lever never softlocks!
    const float natProg = LeverNativeProgress();
    if (g_lever.finishing && ((natProg >= 0.0f && natProg < 0.88f) || (g_lever.hand < 0 && s_leverFinishAt && now - s_leverFinishAt > 1200u))) {
        g_lever.finishing = false;
        s_leverFinishAt = 0;
    }
    bool handStillOn = g_lever.hand >= 0 && (g_lever.hand ? down1 : down0);
    bool lost = g_lever.hand >= 0 && (g_lever.lever != g_leverSite.lever || !handStillOn);
    if (g_lever.hand >= 0 && lost) {
        if (g_lever.finishing) {
            s_leverFinishAt = now ? now : 1;
            Log("vr: the lever let go at its end - the game finishes the pull");
        } else {
            Log("vr: the lever let go by the hand at %.2f - the game's B cancels its pull", g_lever.progress);
            g_lever.cancelPulse = 10;
            g_lever.cancelAt = now ? now : 1;
        }
        g_lever.hand = -1;
    }
    if (g_lever.hand < 0 && g_lever.finishing) { stickY = -1.0f; return true; }
    if (g_lever.cancelAt && now - g_lever.cancelAt < 450) { stickY = 0.0f; return true; }
    if (g_lever.hand < 0 && g_lever.startHand >= 0 && g_lever.startLever == g_leverSite.lever) {
        // (the hand that touched/reached for it - LeverStart - holds it now the game took it)
        g_lever.hand = g_lever.startHand;
        g_lever.lever = g_leverSite.lever;
        g_lever.quarter = 0;
        g_lever.startHand = -1;
        VRHaptic(g_lever.hand, 0.4f, 0.05f);
        Log("vr: the game took the lever - in the %s hand that grabbed it; pull it back", g_lever.hand ? "right" : "left");
    }
    if (g_lever.hand < 0) {
        XrPosef head, candidate;
        int h = -1;
        float out = 0.0f, l = 0.0f, bestD = 999.0f;
        if (LocateSpace(xr.viewSpace, t, head)) {
            float fx = at.x - head.position.x, fz = at.z - head.position.z;
            l = sqrtf(fx * fx + fz * fz);
            for (int i = 0; l >= 0.05f && i < 2; ++i) {
                if (!(i ? down1 : down0)) continue;
                if (!xr.gripSpace[i] || !LocateSpace(xr.gripSpace[i], t, candidate)) continue;
                float d = SegmentDist(candidate.position, g_leverSite.a, g_leverSite.b);
                if (d <= kLeverContactGrab && d < bestD) {
                    h = i; bestD = d; out = kLeverTakeAhead + 0.1f;
                } else if (bestD > kLeverContactGrab) {
                    float ahead = ((candidate.position.x - head.position.x) * fx + (candidate.position.z - head.position.z) * fz) / l;
                    if (h < 0 || ahead > out) { h = i; out = ahead; }
                }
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
            return false;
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

// [VR] TurretGrips (Pavlov / Alyx Variant A direct mounted-gun feel):
// - Gripping 1 handle aims barrels directly along that controller's aim orientation (delta from grab moment -> zero jump).
// - Gripping 2 handles blends direct average hand aim orientation (70%) + twin-handlebar steering (30%) for crisp,
//   intuitive heavy-turret feel without swinging arms in wide arcs around the head!
// - Releasing handles NEVER auto-exits the turret: dismounting is strictly explicit X button, and the right controller
//   continues steering smoothly even with 0 handles gripped. Either trigger (LT/RT) fires.
static const XrVector3f kTurretGrip[2] = { { -0.23f, -0.22f, -0.46f }, { 0.23f, -0.22f, -0.46f } };
static const float kTurretGripHalf = 0.06f;
static const float kRadToUU = 65536.0f / 6.2831853f;
static std::mutex g_turretMutex;
static struct { bool on; float seatYaw, seatPitch; int tp, ty; DWORD tick; } g_turretSite;
static struct {
    bool on, aimOn;
    XrVector3f anchor;
    XrQuaternionf seat;
    int held[2], hover;
    int baseP, baseY, aimP, aimY;
    float handYaw[2], handPitch[2];
    float barYaw, barPitch;
    bool haveBarBase;
    DWORD stopSince;
    DWORD stickTurnUntil;
} g_tg = { false, false, {}, { 0, 0, 0, 1 }, { -1, -1 }, -1 };

static std::atomic<DWORD> g_turretSiteTick{0};
static bool IsMountedTurretNow(DWORD now)
{
    DWORD tk = g_turretSiteTick.load();
    return tk != 0 && (now - tk) < 400;
}

void VRSetTurret(bool on, float seatYaw, float seatPitch, int tp, int ty)
{
    DWORD now = GetTickCount();
    g_turretSiteTick = on ? (now ? now : 1) : 0;
    std::lock_guard<std::mutex> lock(g_turretMutex);
    g_turretSite.on = on;
    if (on) { g_turretSite.seatYaw = seatYaw; g_turretSite.seatPitch = seatPitch; g_turretSite.tp = tp; g_turretSite.ty = ty; g_turretSite.tick = now; }
}

void VRTurretAddBodyYawTurn(float turnUU)
{
    if (fabsf(turnUU) < 0.5f) return;
    std::lock_guard<std::mutex> lock(g_turretMutex);
    if (!g_tg.on) return;
    const int dY = (int)turnUU;
    const bool anyHeld = (g_tg.held[0] >= 0 || g_tg.held[1] >= 0);
    if (anyHeld) {
        // Rotate gripped turret reference smoothly with right-stick turn, clamped tightly to +-15 deg of live
        // mechanical turret yaw so pushing into a yaw stop NEVER winds up lag or twists your hands off the grips!
        g_tg.baseY = (g_tg.baseY + dY) & 0xFFFF;
        g_tg.aimY  = (g_tg.aimY + dY) & 0xFFFF;
        const int maxLead = (int)(15.0f * 65536.0f / 360.0f);
        int rel = (int)(int16_t)((g_tg.aimY - g_turretSite.ty) & 0xFFFF);
        if (rel > maxLead) {
            int excess = rel - maxLead;
            g_tg.aimY  = (g_tg.aimY - excess) & 0xFFFF;
            g_tg.baseY = (g_tg.baseY - excess) & 0xFFFF;
        } else if (rel < -maxLead) {
            int excess = rel + maxLead;
            g_tg.aimY  = (g_tg.aimY - excess) & 0xFFFF;
            g_tg.baseY = (g_tg.baseY - excess) & 0xFFFF;
        }
    } else {
        // Even with handles released, right-stick turning smoothly turns the mounted turret along with your view!
        if (!g_tg.aimOn) {
            g_tg.aimP = g_turretSite.tp;
            g_tg.aimY = g_turretSite.ty;
        }
        g_tg.aimY = (g_tg.aimY + dY) & 0xFFFF;
        {
            const int maxLead = (int)(18.0f * 65536.0f / 360.0f);
            int rel = (int)(int16_t)((g_tg.aimY - g_turretSite.ty) & 0xFFFF);
            if (rel > maxLead) g_tg.aimY = (g_turretSite.ty + maxLead) & 0xFFFF;
            else if (rel < -maxLead) g_tg.aimY = (g_turretSite.ty - maxLead) & 0xFFFF;
        }
        g_tg.aimOn = true;
        g_tg.stickTurnUntil = GetTickCount() + 650;
    }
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

// VR input thread: true while on a turret; held: 1 or 2 handles gripped; exitX: always false (explicit X dismount only!)
static bool UpdateTurretGrips(float sq0, float sq1, bool& held, bool& exitX)
{
    held = exitX = false;
    XrTime t = g_lastDisplayTime.load();
    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lock(g_turretMutex);
    bool on = g_cfg.turretGrips && g_turretSite.on && now - g_turretSite.tick < 400 && t;
    if (!on) {
        if (g_tg.on) Log("vr: turret: off - the handles gone");
        g_tg.on = g_tg.aimOn = g_tg.haveBarBase = false;
        g_tg.held[0] = g_tg.held[1] = g_tg.hover = -1;
        return false;
    }
    if (!g_tg.on) {
        XrPosef head;
        if (!LocateSpace(xr.viewSpace, t, head)) return false;
        g_tg.on = true;
        g_tg.aimOn = g_tg.haveBarBase = false;
        g_tg.held[0] = g_tg.held[1] = g_tg.hover = -1;
        g_tg.stopSince = 0;
        g_tg.anchor = head.position;
        Log("vr: turret: on (Pavlov/Alyx direct aim, explicit X dismount) anchor (%.2f %.2f %.2f)", head.position.x, head.position.y, head.position.z);
    }
    float sy = g_turretSite.seatYaw, sp = g_turretSite.seatPitch;
    g_tg.seat = QMul({ 0, sinf(sy * 0.5f), 0, cosf(sy * 0.5f) }, { sinf(sp * 0.5f), 0, 0, cosf(sp * 0.5f) });
    const int tp = g_turretSite.tp, ty = g_turretSite.ty;
    float sq[2] = { sq0, sq1 };
    XrVector3f hp[2] = {};
    XrVector3f hFwd[2] = {};
    bool ok[2] = {};
    for (int h = 0; h < 2; h++) {
        XrPosef gPose = {}, aPose = {};
        bool gOk = xr.gripSpace[h] && LocateSpace(xr.gripSpace[h], t, gPose);
        bool aOk = xr.aimSpace[h] && LocateSpace(xr.aimSpace[h], t, aPose);
        ok[h] = gOk || aOk;
        const XrPosef& posSrc = gOk ? gPose : aPose;
        const XrPosef& rotSrc = aOk ? aPose : gPose;
        if (ok[h]) {
            hp[h] = { posSrc.position.x - g_tg.anchor.x, posSrc.position.y - g_tg.anchor.y, posSrc.position.z - g_tg.anchor.z };
            hFwd[h] = QRot(rotSrc.orientation, { 0.0f, 0.0f, -1.0f });
        }
    }
    bool changed = false;
    int hover = -1;
    for (int h = 0; h < 2; h++) {
        if (g_tg.held[h] >= 0) {
            if (sq[h] < 0.35f) { g_tg.held[h] = -1; changed = true; VRHaptic(h, 0.14f, 0.02f); }
            continue;
        }
        if (!ok[h]) continue;
        // Generous ergonomic grab zone around turret handles (or anywhere comfortably forward of chest)
        int pref = h;   // left hand prefers left handle (0), right hand prefers right handle (1)
        int order[2] = { pref, 1 - pref };
        for (int oi = 0; oi < 2; oi++) {
            int g = order[oi];
            if (g_tg.held[1 - h] == g) continue;
            XrVector3f c = QRot(g_tg.seat, kTurretGrip[g]);
            float dx = hp[h].x - c.x, dy = hp[h].y - c.y, dz = hp[h].z - c.z;
            bool nearHandle = (dx * dx + dz * dz <= 0.24f * 0.24f && fabsf(dy) <= 0.26f);
            bool inFrontComfort = (oi == 0 && sq[h] > 0.6f && hp[h].x * hp[h].x + hp[h].z * hp[h].z <= 0.72f * 0.72f && hp[h].y > -0.65f && hp[h].y < 0.25f);
            if (!nearHandle && !inFrontComfort) continue;
            if (sq[h] > 0.6f) {
                g_tg.held[h] = g;
                changed = true;
                VRHaptic(h, 0.35f, 0.045f);
                Log("vr: turret: %s handle gripped by %s hand", g ? "right" : "left", h ? "right" : "left");
            } else if (nearHandle) {
                if (g_tg.hover != g) VRHaptic(h, 0.08f, 0.015f);
                hover = g;
            }
            break;
        }
    }
    g_tg.hover = hover;
    // 1:1 hand position around the turret pivot anchor (OpenXR LOCAL: +yaw = left, +pitch = up):
    // because camera.cpp keeps g_bodyYaw fixed to the turret seat, moving your hands left/right/up/down around
    // g_tg.anchor rotates both the turret barrels (ty/tp) AND seatYaw = -(ty - g_bodyYaw) 1:1 so the visual handles
    // stay locked directly inside your hands at every angle!
    float hy[2] = {}, hpi[2] = {};
    for (int h = 0; h < 2; h++) {
        if (!ok[h]) continue;
        hy[h] = atan2f(-hp[h].x, -hp[h].z);
        hpi[h] = atan2f(hp[h].y, fmaxf(sqrtf(hp[h].x * hp[h].x + hp[h].z * hp[h].z), 0.12f));
    }
    if (changed) {   // lock reference seamlessly to wherever the turret currently points (zero jump!)
        g_tg.baseP = tp;
        g_tg.baseY = ty;
        for (int h = 0; h < 2; h++) { g_tg.handYaw[h] = hy[h]; g_tg.handPitch[h] = hpi[h]; }
        g_tg.haveBarBase = false;
        g_tg.stopSince = 0;
    }
    int n = 0;
    float dyaw = 0.0f, dpitch = 0.0f;
    for (int h = 0; h < 2; h++) {
        if (g_tg.held[h] >= 0 && ok[h]) {
            dyaw += remainderf(hy[h] - g_tg.handYaw[h], 6.2831853f);
            dpitch += hpi[h] - g_tg.handPitch[h];
            n++;
        }
    }
    if (n > 0) {
        float avgYaw = dyaw / n;
        float avgPitch = dpitch / n;
        g_tg.aimOn = true;
        g_tg.aimY = g_tg.baseY - (int)(avgYaw * kRadToUU);   // (local yaw + = left, UE + = right)
        g_tg.aimP = g_tg.baseP + (int)(avgPitch * kRadToUU);
        const int lim = 2731;   // 15 deg mechanical stop slip
        int ey = (short)(uint16_t)((g_tg.aimY - ty) & 0xFFFF), ep = (short)(uint16_t)((g_tg.aimP - tp) & 0xFFFF);
        if (abs(ey) > lim || abs(ep) > lim) {
            if (!g_tg.stopSince) g_tg.stopSince = now;
            else if (now - g_tg.stopSince > 500) {
                int cy = ey > lim ? lim : ey < -lim ? -lim : ey, cp = ep > lim ? lim : ep < -lim ? -lim : ep;
                g_tg.baseY -= ey - cy;
                g_tg.baseP -= ep - cp;
                g_tg.aimY = ty + cy;
                g_tg.aimP = tp + cp;
            }
        } else {
            g_tg.stopSince = 0;
        }
        static DWORD told;
        if (now - told > 2000) {
            told = now;
            Log("vr: turret: %d hand(s) on handles, hands turned %.1f/%.1f deg -> aim %d/%d (turret %d/%d)", n,
                avgYaw * 57.29578f, avgPitch * 57.29578f, g_tg.aimP, g_tg.aimY, tp, ty);
        }
    } else {
        if (!g_tg.stickTurnUntil || (int)(g_tg.stickTurnUntil - now) <= 0) {
            g_tg.aimOn = false;
            g_tg.stickTurnUntil = 0;
        } else {
            // Clamp stick-driven turret follow yaw to mechanical stops if it stalls against turret yaw limit
            int ey = (short)(uint16_t)((g_tg.aimY - ty) & 0xFFFF);
            if (abs(ey) < 364) { g_tg.aimOn = false; g_tg.stickTurnUntil = 0; }
        }
    }
    held = n > 0;
    return true;
}

// Stylized Cybertronian mechanical turret handles (left/right mirrored x 3 states: idle / hover / gripped)
// + 3 pre-cached minimalist holographic gunner HUD frames (idle / gripped / firing: ZERO per-frame CPU/GDI/swapchain cost!)
static Chain g_turretHandleChain[2][3];
static int   g_turretHandleFaction = -1;
static Chain g_turretHudChains[3];
static int   g_turretHudCacheKey = -1;

static bool UploadRectChain(Chain& c, UINT W, UINT H, const std::vector<uint32_t>& px);

static bool IsDecepticonFaction()
{
    std::wstring sec = ConfigCharacterSection();
    if (sec.empty()) return false;
    for (wchar_t& ch : sec) ch = (wchar_t)towlower(ch);
    static const wchar_t* kDecep[] = {
        L"swindle", L"megatron", L"starscream", L"soundwave",
        L"vortex", L"bruticus", L"brawl", L"blastoff", L"onslaught", L"shockwave"
    };
    for (const wchar_t* n : kDecep)
        if (sec.find(n) != std::wstring::npos) return true;
    return false;
}

static uint32_t PackPremul(bool rgba, float r, float g, float b, float a)
{
    a = a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
    uint32_t R = (uint32_t)std::min(255.0f, std::max(0.0f, r * a));
    uint32_t G = (uint32_t)std::min(255.0f, std::max(0.0f, g * a));
    uint32_t B = (uint32_t)std::min(255.0f, std::max(0.0f, b * a));
    uint32_t A = (uint32_t)(a * 255.0f + 0.5f);
    return (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
}

static void BlendPremulPx(std::vector<uint32_t>& px, int W, int H, bool rgba, int x, int y, float r, float g, float b, float a)
{
    if (x < 0 || x >= W || y < 0 || y >= H || a <= 0.004f) return;
    a = a > 1.0f ? 1.0f : a;
    uint32_t& dst = px[(size_t)y * W + x];
    float da = ((dst >> 24) & 0xFF) / 255.0f;
    float dr = (float)(rgba ? (dst & 0xFF) : ((dst >> 16) & 0xFF));
    float dg = (float)((dst >> 8) & 0xFF);
    float db = (float)(rgba ? ((dst >> 16) & 0xFF) : (dst & 0xFF));
    float outA = a + da * (1.0f - a);
    float outR = r * a + dr * (1.0f - a);
    float outG = g * a + dg * (1.0f - a);
    float outB = b * a + db * (1.0f - a);
    uint32_t R = (uint32_t)std::min(255.0f, std::max(0.0f, outR));
    uint32_t G = (uint32_t)std::min(255.0f, std::max(0.0f, outG));
    uint32_t B = (uint32_t)std::min(255.0f, std::max(0.0f, outB));
    uint32_t A = (uint32_t)std::min(255.0f, std::max(0.0f, outA * 255.0f + 0.5f));
    dst = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
}

// High-res 128x256 Cybertronian mechanical gunner grip (chamfered armor hood, thumb-fire LED, 5 grooved finger ribs,
// mirrored outer armored knuckle-guard with glowing Energon conduit, mounting collar, and glowing corner brackets).
static bool CreateTurretHandleChain(Chain& c, int side, int state, bool decepticon)
{
    const UINT W = 128, H = 256;
    std::vector<uint32_t> px((size_t)W * H, 0);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto cl01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
    auto sdBox = [](float x, float y, float bx, float by) {
        float dx = fabsf(x) - bx, dy = fabsf(y) - by;
        return hypotf(fmaxf(dx, 0.0f), fmaxf(dy, 0.0f)) + fminf(fmaxf(dx, dy), 0.0f);
    };
    auto sdChamferBox = [](float x, float y, float bx, float by, float ch) {
        float ax = fabsf(x), ay = fabsf(y);
        float d1 = fmaxf(ax - bx, ay - by);
        float d2 = (ax + ay - (bx + by - ch)) * 0.70710678f;
        return fmaxf(d1, d2);
    };

    // Faction Energon glow palette (idle / hover / gripped)
    float gr, gg, gb;       // main Energon glow
    float br, bg, bb;       // bright highlight core
    float glowGain = (state == 2) ? 1.15f : (state == 1 ? 0.98f : 0.62f);
    if (state == 2) {
        // Gripped: Hot Cybertronian overdrive amber/crimson-orange
        if (decepticon) { gr = 255.0f; gg = 108.0f; gb = 42.0f;  br = 255.0f; bg = 210.0f; bb = 135.0f; }
        else            { gr = 255.0f; gg = 182.0f; gb = 46.0f;  br = 255.0f; bg = 240.0f; bb = 175.0f; }
    } else if (decepticon) {
        gr = 186.0f; gg = 76.0f;  gb = 255.0f;
        br = 232.0f; bg = 165.0f; bb = 255.0f;
    } else {
        gr = 42.0f;  gg = 224.0f; gb = 255.0f;
        br = 165.0f; bg = 246.0f; bb = 255.0f;
    }
    const float arBaseR = decepticon ? 24.0f : 18.0f;
    const float arBaseG = decepticon ? 20.0f : 26.0f;
    const float arBaseB = decepticon ? 36.0f : 38.0f;

    for (UINT yi = 0; yi < H; ++yi) {
        const float v = ((float)yi + 0.5f) / (float)H * 2.0f - 1.0f; // -1 top .. +1 bottom
        const float scan = (yi & 4) ? 0.95f : 1.0f;
        for (UINT xi = 0; xi < W; ++xi) {
            float u = ((float)xi + 0.5f) / (float)W * 2.0f - 1.0f; // -1 left .. +1 right
            // Mirror horizontally for right handle so knuckle-guard always sits on the outer side!
            if (side == 1) u = -u;

            // 1) Sculpted Cybertronian handle geometry (in normalized -1..+1 coordinates)
            // Top armored firing-cap hood (v in -0.78..-0.40)
            float dCap   = sdChamferBox(u - 0.04f, (v + 0.59f) * 1.45f, 0.44f, 0.25f, 0.14f);
            // Main ergonomic armored grip shaft (v in -0.45..+0.54)
            float shaftW = 0.27f - 0.03f * sinf((v + 0.45f) * 3.14159f);
            float dShaft = sdChamferBox(u - 0.06f, v - 0.04f, shaftW, 0.51f, 0.08f);
            // Lower mechanical mounting collar (v in +0.52..+0.78)
            float dBase  = sdChamferBox(u - 0.04f, (v - 0.65f) * 1.6f, 0.42f, 0.20f, 0.11f);
            // Outer curved knuckle-guard blade on the -u side (u in -0.68..-0.28, v in -0.58..+0.58)
            float guardCurve = -0.52f - 0.12f * cosf(v * 2.4f);
            float dGuard = sdChamferBox((u - guardCurve) * 1.7f, v - 0.02f, 0.14f, 0.56f, 0.07f);
            // Top & bottom struts connecting knuckle-guard to hood & collar
            float dStrutT = sdBox(u + 0.28f, (v + 0.55f) * 2.2f, 0.24f, 0.09f);
            float dStrutB = sdBox(u + 0.28f, (v - 0.58f) * 2.2f, 0.24f, 0.09f);

            float dBody = fminf(fminf(fminf(dCap, dShaft), dBase), fminf(dGuard, fminf(dStrutT, dStrutB)));

            float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;

            if (dBody < 0.0f) {
                // Cylindrical metallic specular shading across grip width + beveled edge highlights
                float cylShade = 0.65f + 0.55f * cl01(1.0f - fabsf(u - 0.14f) / 0.45f);
                float bevel = cl01((-dBody) / 0.045f);
                float edgeSpec = cl01(1.0f - fabsf(dBody + 0.018f) / 0.022f) * 0.55f;

                // 5 horizontal ergonomic finger-grip grooves on the shaft
                float ribMod = 1.0f;
                if (dShaft < -0.02f && v > -0.34f && v < 0.44f && fabsf(u - 0.06f) < 0.23f) {
                    float ribWave = sinf((v + 0.34f) * 40.2f);
                    ribMod = 0.72f + 0.28f * ribWave;
                }

                r = (arBaseR * (1.0f + 1.15f * cylShade) * ribMod + 52.0f * edgeSpec) * scan;
                g = (arBaseG * (1.0f + 1.15f * cylShade) * ribMod + 58.0f * edgeSpec) * scan;
                b = (arBaseB * (1.0f + 1.15f * cylShade) * ribMod + 68.0f * edgeSpec) * scan;
                a = 0.74f + 0.18f * bevel;
                if (state == 0) a *= 0.86f;

                // Recessed glowing Energon power conduit down the central grip spine
                float dConduit = sdBox(u - 0.07f, v - 0.04f, 0.048f, 0.41f);
                if (dConduit < 0.05f) {
                    float e = cl01((0.025f - dConduit) / 0.035f) * glowGain;
                    float seg = (sinf(v * 28.0f) > -0.65f) ? 1.0f : 0.25f;
                    e *= seg;
                    r += gr * e * 0.95f; g += gg * e * 0.95f; b += gb * e * 0.95f;
                    a = fmaxf(a, cl01(e * 0.95f));
                }

                // Glowing Energon strip along the outer knuckle-guard blade
                float dGuardGlow = sdBox((u - (guardCurve - 0.01f)) * 2.2f, v - 0.02f, 0.045f, 0.46f);
                if (dGuardGlow < 0.04f) {
                    float e = cl01((0.02f - dGuardGlow) / 0.03f) * glowGain * 0.85f;
                    r += gr * e; g += gg * e; b += gb * e;
                    a = fmaxf(a, cl01(e));
                }

                // Top circular/hex thumb-fire actuator LED button!
                float dBtn = hypotf((u - 0.06f) * 1.15f, (v + 0.59f) * 2.15f);
                if (dBtn < 0.22f) {
                    float ring = cl01(1.0f - fabsf(dBtn - 0.15f) / 0.045f);
                    float core = cl01((0.10f - dBtn) / 0.07f);
                    float fireB = (state == 2) ? 1.25f : (state == 1 ? 0.95f : 0.55f);
                    r = r * (1.0f - core) + br * core * fireB + gr * ring * glowGain;
                    g = g * (1.0f - core) + bg * core * fireB + gg * ring * glowGain;
                    b = b * (1.0f - core) + bb * core * fireB + gb * ring * glowGain;
                    a = fmaxf(a, cl01(fmaxf(core, ring) * 0.98f));
                }

                // Lower mounting collar accent bar
                float dBaseGlow = sdBox(u - 0.04f, (v - 0.66f) * 2.2f, 0.28f, 0.035f);
                if (dBaseGlow < 0.03f) {
                    float e = cl01((0.015f - dBaseGlow) / 0.025f) * glowGain * 0.78f;
                    r += gr * e; g += gg * e; b += gb * e;
                }
            }

            // 2) Crisp outer Energon rim outline & bloom around the silhouette
            float rim = cl01(1.0f - fabsf(dBody) / (state == 2 ? 0.042f : 0.030f));
            float bloom = (dBody >= 0.0f) ? expf(-dBody / (state == 2 ? 0.095f : (state == 1 ? 0.075f : 0.045f))) * (0.48f * glowGain) : 0.0f;
            if (rim > 0.01f) {
                float k = rim * glowGain;
                r = r * (1.0f - rim * 0.65f) + br * k;
                g = g * (1.0f - rim * 0.65f) + bg * k;
                b = b * (1.0f - rim * 0.65f) + bb * k;
                a = fmaxf(a, cl01(rim * (state == 0 ? 0.68f : 0.96f)));
            } else if (bloom > 0.01f) {
                r = gr; g = gg; b = gb;
                a = fmaxf(a, cl01(bloom));
            }

            // 3) Cybertronian angled corner lock brackets around top & bottom of grip
            float au = fabsf(u), av = fabsf(v);
            bool inBracketZone = (au > 0.56f && au < 0.92f && av > 0.74f && av < 0.94f);
            if (inBracketZone) {
                float dHoriz = fabsf(av - 0.90f);
                float dVert  = fabsf(au - 0.88f);
                bool hBar = (dHoriz < 0.024f && au > 0.58f && au < 0.90f);
                bool vBar = (dVert  < 0.032f && av > 0.76f && av < 0.92f);
                if (hBar || vBar) {
                    float bk = (state == 2) ? 0.96f : (state == 1 ? 0.85f : 0.42f);
                    r = br; g = bg; b = bb;
                    a = fmaxf(a, bk);
                }
            }

            // 4) Hover/Gripped top/bottom directional chevrons inviting grip
            if (state >= 1 && au < 0.34f) {
                float topCh = fabsf((v + 0.89f) - au * 0.24f);
                float botCh = fabsf((v - 0.89f) + au * 0.24f);
                if (topCh < 0.018f || botCh < 0.018f) {
                    r = br; g = bg; b = bb;
                    a = fmaxf(a, state == 2 ? 0.95f : 0.78f);
                }
            }

            if (a > 0.006f) px[(size_t)yi * W + xi] = PackPremul(rgba, r, g, b, a);
        }
    }
    return UploadRectChain(c, W, H, px);
}

// Minimalist Pre-Cached 512x256 Cybertronian Gunner HUD (built ONCE per state on mount -> 0.00 ms per frame!):
// 100% open center (NO duplicate crosshair, NO compass/elevation clutter) — just clean Cybertronian corner brackets,
// compact top status pill, and crisp bottom controls strip!
static bool CreateTurretHudStateChain(Chain& c, bool decepticon, int mode)
{
    const int W = 512, H = 256;
    std::vector<uint32_t> px((size_t)W * H, 0);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto cl01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };

    const bool gripped = (mode >= 1);
    const bool firing  = (mode == 2);
    float pr = decepticon ? 186.0f : 42.0f;
    float pg = decepticon ? 76.0f  : 224.0f;
    float pb = 255.0f;
    float br = decepticon ? 245.0f : 205.0f;
    float bg = decepticon ? 210.0f : 252.0f;
    float bb = 255.0f;
    float hr = 255.0f;
    float hg = decepticon ? 124.0f : 196.0f;
    float hb = 52.0f;
    float ar = firing ? hr : (gripped ? br : pr);
    float ag = firing ? hg : (gripped ? bg : pg);
    float ab = firing ? hb : (gripped ? bb : pb);

    const float cx = W * 0.5f, cy = H * 0.5f;
    for (int y = 0; y < H; ++y) {
        const float dy = (y + 0.5f) - cy;
        const float ady = fabsf(dy);
        const bool inTopPill = (y >= 8 && y <= 50);
        const bool inBotPill = (y >= H - 48 && y <= H - 8);
        for (int x = 0; x < W; ++x) {
            const float dx = (x + 0.5f) - cx;
            const float adx = fabsf(dx);
            float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;

            // Sleek chamfered corner L-brackets ONLY (leaves 100% of center completely transparent & unobstructed!)
            float dOuter = fmaxf(fmaxf(adx - 244.0f, ady - 118.0f), (adx + ady - 332.0f) * 0.7071f);
            bool inCorner = (adx > 186.0f && ady > 72.0f);
            if (inCorner && fabsf(dOuter) < 3.0f) {
                float k = cl01(1.0f - fabsf(dOuter) / 3.0f);
                r = ar; g = ag; b = ab;
                a = fmaxf(a, k * (firing ? 0.96f : (gripped ? 0.85f : 0.62f)));
            }

            // Compact top status pill (y: 8..50, x: centered +-158)
            if (inTopPill && adx < 164.0f) {
                float dPill = fmaxf(fmaxf(adx - 154.0f, fabsf((float)y - 29.0f) - 19.0f), (adx + fabsf((float)y - 29.0f) - 163.0f) * 0.7071f);
                if (dPill < 0.0f) {
                    r = decepticon ? 16.0f : 8.0f; g = decepticon ? 10.0f : 18.0f; b = 28.0f;
                    a = fmaxf(a, 0.62f);
                }
                if (fabsf(dPill) < 2.2f) {
                    float k = cl01(1.0f - fabsf(dPill) / 2.2f);
                    r = ar; g = ag; b = ab;
                    a = fmaxf(a, k * 0.90f);
                }
            }

            // Compact bottom controls pill (y: H-48..H-8, x: centered +-168)
            if (inBotPill && adx < 174.0f) {
                float by = (float)y - (float)(H - 28);
                float dPill = fmaxf(fmaxf(adx - 164.0f, fabsf(by) - 18.0f), (adx + fabsf(by) - 173.0f) * 0.7071f);
                if (dPill < 0.0f) {
                    r = decepticon ? 14.0f : 8.0f; g = decepticon ? 9.0f : 16.0f; b = 24.0f;
                    a = fmaxf(a, 0.56f);
                }
                if (fabsf(dPill) < 2.0f) {
                    float k = cl01(1.0f - fabsf(dPill) / 2.0f);
                    r = pr; g = pg; b = pb;
                    a = fmaxf(a, k * 0.72f);
                }
            }

            if (a > 0.005f) px[(size_t)y * W + x] = PackPremul(rgba, r, g, b, a);
        }
    }

    // Crisp GDI text baked ONCE into this static swapchain
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp && bits) {
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)W * H * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        HFONT fTop = CreateFontW(22, 0, 0, 0, FW_EXTRABOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FF_SWISS, L"Segoe UI");
        HFONT fBot = CreateFontW(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FF_SWISS, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, fTop);

        RECT rTop = { 98, 10, W - 98, 48 };
        const wchar_t* topTxt =
            firing  ? Tr(L"\x041E\x0413\x041E\x041D\x042C!", L"FIRING!") :
            gripped ? Tr(L"\x0422\x0423\x0420\x0415\x041B\x042C: \x0417\x0410\x0425\x0412\x0410\x0422", L"TURRET: LOCKED") :
                      Tr(L"\x0421\x0425\x0412\x0410\x0422\x0418 \x0420\x0423\x041A\x041E\x042F\x0422\x041A\x0418", L"GRAB HANDLES");
        DrawTextW(dc, topTxt, -1, &rTop, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        SelectObject(dc, fBot);
        RECT rBot = { 90, H - 46, W - 90, H - 10 };
        DrawTextW(dc, Tr(L"[LT/RT] \x041E\x0413\x041E\x041D\x042C  \x00B7  [X] \x0412\x042B\x0425\x041E\x0414", L"[LT/RT] FIRE  \x00B7  [X] EXIT"),
                  -1, &rBot, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        const uint32_t* tpx = (const uint32_t*)bits;
        auto isTextRow = [&](int y) { return (y >= 8 && y <= 52) || (y >= H - 50 && y <= H - 6); };
        for (int y = 1; y < H - 1; ++y) {
            if (!isTextRow(y)) continue;
            for (int x = 1; x < W - 1; ++x) {
                float lum = (float)(tpx[(size_t)y * W + x] & 0xFF) / 255.0f;
                if (lum <= 0.12f) continue;
                BlendPremulPx(px, W, H, rgba, x + 1, y + 1, 4.0f, 2.0f, 8.0f, lum * 0.72f);
            }
        }
        for (int y = 0; y < H; ++y) {
            if (!isTextRow(y)) continue;
            bool isTop = (y < 60);
            float tr = (isTop && (firing || gripped)) ? hr : br;
            float tg = (isTop && (firing || gripped)) ? hg : bg;
            float tb = (isTop && (firing || gripped)) ? hb : bb;
            for (int x = 0; x < W; ++x) {
                float lum = (float)(tpx[(size_t)y * W + x] & 0xFF) / 255.0f;
                if (lum <= 0.02f) continue;
                BlendPremulPx(px, W, H, rgba, x, y, tr, tg, tb, cl01(lum * 1.18f));
            }
        }
        SelectObject(dc, oldFont);
        SelectObject(dc, oldBmp);
        DeleteObject(fTop);
        DeleteObject(fBot);
        DeleteObject(bmp);
    }
    DeleteDC(dc);
    return UploadRectChain(c, (UINT)W, (UINT)H, px);
}

static bool EnsureTurretHudChains(bool decepticon, int needMode)
{
    const int cacheKey = (decepticon ? 1 : 0) | ((g_cfg.english ? 1 : 0) << 1);
    if (g_turretHudCacheKey != cacheKey) {
        g_turretHudCacheKey = cacheKey;
        for (int m = 0; m < 3; ++m) {
            if (g_turretHudChains[m].sc) { xrDestroySwapchain(g_turretHudChains[m].sc); g_turretHudChains[m] = {}; }
        }
    }
    if (needMode < 0 || needMode >= 3) needMode = 0;
    if (!g_turretHudChains[needMode].sc) {
        if (!CreateTurretHudStateChain(g_turretHudChains[needMode], decepticon, needMode)) return false;
    }
    return true;
}

// (Unified MenuSurface pointer replaces legacy StoreCursor)

static int BuildTurretGrips(const XrPosef& head, XrCompositionLayerQuad* q, int max)
{
    XrVector3f mid[2], anchor;
    XrQuaternionf seat;
    int state[2];
    int tp = 0, ty = 0;
    {
        std::lock_guard<std::mutex> lock(g_turretMutex);
        if (!g_tg.on) return 0;
        anchor = g_tg.anchor;
        seat = g_tg.seat;
        tp = g_turretSite.tp;
        ty = g_turretSite.ty;
        for (int g = 0; g < 2; g++) {
            mid[g] = TurretGripMid(g);
            state[g] = g_tg.held[0] == g || g_tg.held[1] == g ? 2 : g_tg.hover == g ? 1 : 0;
        }
    }
    const bool decepticon = IsDecepticonFaction();
    const int facKey = decepticon ? 1 : 0;
    if (g_turretHandleFaction != facKey) {
        g_turretHandleFaction = facKey;
        for (int s = 0; s < 2; ++s)
            for (int st = 0; st < 3; ++st)
                DestroyChain(g_turretHandleChain[s][st]);
    }
    // Create active handle swapchains lazily as state is reached (never 6 synchronous creations in 1 frame!)
    for (int g = 0; g < 2; ++g) {
        int st = state[g];
        if (!g_turretHandleChain[g][st].sc) {
            if (!CreateTurretHandleChain(g_turretHandleChain[g][st], g, st, decepticon)) {
                g_cfg.turretGrips = 0;
                return 0;
            }
        }
    }
    int k = 0;
    // 1) Twin stylized Cybertronian mechanical gunner handles (left & right mirrored, tilted slightly inward)
    for (int g = 0; g < 2 && k < max; g++) {
        XrCompositionLayerQuad& l = q[k++];
        l = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        l.space = xr.localSpace;
        l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        l.subImage.swapchain = g_turretHandleChain[g][state[g]].sc;
        l.subImage.imageRect = { { 0, 0 }, { 128, 256 } };
        // Face gunner smoothly in turret seat frame with ergonomic +-10 deg spade-grip roll & slight 12 deg pitch tilt
        const float roll = (g == 0 ? 0.17f : -0.17f);
        const float tilt = 0.20f;
        XrQuaternionf qRoll = { 0.0f, 0.0f, sinf(roll * 0.5f), cosf(roll * 0.5f) };
        XrQuaternionf qTilt = { sinf(tilt * 0.5f), 0.0f, 0.0f, cosf(tilt * 0.5f) };
        l.pose.orientation = QMul(seat, QMul(qTilt, qRoll));
        l.pose.position = mid[g];
        l.size = { 0.088f, 0.176f };
    }
    // 2) Zero-lag pre-cached minimalist Cybertronian Gunner HUD (100% open center — no duplicate crosshair!)
    const bool anyGripped = (state[0] == 2 || state[1] == 2);
    const bool firing     = g_fireTriggerDown.load(std::memory_order_relaxed) > 90;
    const int  hudMode    = firing ? 2 : (anyGripped ? 1 : 0);
    if (k < max && EnsureTurretHudChains(decepticon, hudMode)) {
        XrCompositionLayerQuad& h = q[k++];
        h = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        h.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        h.space = xr.localSpace;
        h.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        h.subImage.swapchain = g_turretHudChains[hudMode].sc;
        h.subImage.imageRect = { { 0, 0 }, { 512, 256 } };
        XrVector3f hudOff = QRot(seat, { 0.0f, -0.02f, -0.60f });
        const float hudTilt = -0.08f;
        XrQuaternionf qHudTilt = { sinf(hudTilt * 0.5f), 0.0f, 0.0f, cosf(hudTilt * 0.5f) };
        h.pose.orientation = QMul(seat, qHudTilt);
        h.pose.position = { anchor.x + hudOff.x, anchor.y + hudOff.y, anchor.z + hudOff.z };
        h.size = { 0.44f, 0.22f };
    }
    (void)head; (void)tp; (void)ty;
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
    static bool fired, chestLatched;
    if (!g_cfg.transformGesture || !down0 || !down1) { n = 0; fired = false; chestLatched = false; return false; }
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
    if (s.chest && !chestLatched && now - firedAt >= 1500) {
        chestLatched = true;
        VRHaptic(0, 0.22f, 0.025f);
        VRHaptic(1, 0.22f, 0.025f);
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
    for (size_t i = 0; i < c.images.size(); i++) {   // (each image once, uploaded inside acquire/wait/release)
        uint32_t idx;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        if (XR_SUCCEEDED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) {
            if (XR_SUCCEEDED(xrWaitSwapchainImage(c.sc, &wi)) && imm && idx < c.images.size()) {
                imm->UpdateSubresource(c.images[idx].texture, 0, nullptr, px.data(), S * 4, 0);
            }
            xrReleaseSwapchainImage(c.sc, &ri);
        }
    }
    SafeRelease(imm);
    return true;
}

// 3D Holographic Cybertronian Gyro-Compass Sphere over the physical left hand during vehicle boost steering:
// - Quad 0: billboarded Fresnel holo-sphere shell with subtle latitude/meridian aura
// - Quads 1-2: dual counter-rotating segmented gyro gimbal rings (true stereo 3D depth, 0.00 ms per-frame CPU)
// - Quads 3-4: crossed 3D glowing double-chevron vector pointer inside the orb pointing dead along aim -Z
static int BuildBoostArrow(const XrPosef& head, XrTime time, XrCompositionLayerQuad (&marks)[6])
{
    if (!VRVehicleBoostSteering() || !WeaponsVehicleForm() || WeaponsTankForm() || !CameraOwnsTurning() ||
        CameraSceneOn() || UIMenuCapturesInput() || StoreInUse() || SettingsIsOpen() || WheelIsOpen()) return 0;
    const int hand = VRHandsSwapped() ? 1 : 0;
    XrPosef aim;
    if (!time || !xr.aimSpace[hand] || !LocateSpace(xr.aimSpace[hand], time, aim)) return 0;

    static Chain chOrb, chRing, chArrow;
    static bool ready = false;
    const UINT S_ORB = 256, S_RING = 256, S_ARR = 192;
    if (!ready) {
        if ((!chOrb.sc   && !CreateChain(chOrb,   S_ORB,  S_ORB))  ||
            (!chRing.sc  && !CreateChain(chRing,  S_RING, S_RING)) ||
            (!chArrow.sc && !CreateChain(chArrow, S_ARR,  S_ARR))) return 0;
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        auto pack = [rgba](float r, float g, float b, float a) -> uint32_t {
            a = fminf(fmaxf(a, 0.0f), 1.0f);
            auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v; };
            uint32_t R = cl(r * a), G = cl(g * a), B = cl(b * a), A = cl(255.0f * a);
            return (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
        };

        // 1. Translucent Fresnel Holographic Orb shell (Cybertronian cyan glass + crisp glowing equator/rim)
        {
            std::vector<uint32_t> px(S_ORB * S_ORB, 0);
            for (UINT y = 0; y < S_ORB; ++y) {
                float ny = ((y + 0.5f) / S_ORB) * 2.0f - 1.0f;
                float scan = (y & 3) ? 0.92f : 1.0f;
                for (UINT x = 0; x < S_ORB; ++x) {
                    float nx = ((x + 0.5f) / S_ORB) * 2.0f - 1.0f;
                    float r = hypotf(nx, ny);
                    if (r > 0.98f) continue;
                    float rr = r / 0.88f;
                    float a = 0.0f, cr = 24.0f, cg = 200.0f, cb = 255.0f;
                    if (rr <= 1.0f) {
                        float z = sqrtf(fmaxf(1.0f - rr * rr, 0.0f));
                        float fres = powf(1.0f - z, 2.6f);
                        float rim = expf(-powf((rr - 0.965f) / 0.032f, 2.0f));
                        // Subtle holographic latitude lines & polar dot on sphere surface
                        float lat = fabsf(sinf(asinf(fminf(fmaxf(ny / 0.88f, -1.0f), 1.0f)) * 4.0f));
                        float grid = expf(-lat * 18.0f) * 0.14f * (1.0f - z * 0.55f);
                        a = (0.045f + fres * 0.34f + rim * 0.55f + grid) * scan;
                        cr = 26.0f + rim * 165.0f;
                        cg = 195.0f + rim * 55.0f;
                        cb = 255.0f;
                    } else {
                        float halo = expf(-(rr - 1.0f) * 14.0f) * 0.38f;
                        a = halo;
                        cr = 32.0f; cg = 210.0f; cb = 255.0f;
                    }
                    if (a > 0.008f) px[y * S_ORB + x] = pack(cr, cg, cb, a);
                }
            }
            if (!UploadChain(chOrb, S_ORB, px)) return 0;
        }

        // 2. Segmented Cybertronian Gyro Compass Ring (cyan arcs + 4 bright amber cardinal ticks)
        {
            std::vector<uint32_t> px(S_RING * S_RING, 0);
            for (UINT y = 0; y < S_RING; ++y) {
                float ny = ((y + 0.5f) / S_RING) * 2.0f - 1.0f;
                for (UINT x = 0; x < S_RING; ++x) {
                    float nx = ((x + 0.5f) / S_RING) * 2.0f - 1.0f;
                    float r = hypotf(nx, ny);
                    if (r < 0.68f || r > 0.99f) continue;
                    float ang = atan2f(ny, nx);
                    float mainRing = expf(-powf((r - 0.86f) / 0.024f, 2.0f));
                    float innerTrack = expf(-powf((r - 0.78f) / 0.011f, 2.0f)) * 0.45f;
                    // 12 crisp degree ticks + 4 bright amber cardinal notches
                    float tick12 = powf(fmaxf(0.0f, cosf(ang * 12.0f)), 16.0f);
                    float card4  = powf(fmaxf(0.0f, cosf(ang * 4.0f)), 32.0f);
                    float gap4   = 0.25f + 0.75f * (1.0f - powf(fmaxf(0.0f, cosf(ang * 4.0f + 0.7854f)), 10.0f));
                    float tickMask = (r > 0.78f && r < 0.93f) ? tick12 * 0.55f : 0.0f;
                    float cardMask = (r > 0.74f && r < 0.96f) ? card4 * 0.95f : 0.0f;
                    float a = fminf((mainRing * gap4 * 0.78f + innerTrack + tickMask + cardMask), 0.92f);
                    float amber = fminf(cardMask * 1.4f, 1.0f);
                    float cr = 45.0f * (1.0f - amber) + 255.0f * amber;
                    float cg = 220.0f * (1.0f - amber) + 168.0f * amber;
                    float cb = 255.0f * (1.0f - amber) + 42.0f  * amber;
                    if (a > 0.01f) px[y * S_RING + x] = pack(cr, cg, cb, a);
                }
            }
            if (!UploadChain(chRing, S_RING, px)) return 0;
        }

        // 3. Sleek glowing 3D Cybertronian double-chevron vector needle (+Y tip = forward -Z)
        {
            std::vector<uint32_t> px(S_ARR * S_ARR, 0);
            for (UINT y = 0; y < S_ARR; ++y) {
                float along = (y + 0.5f) / S_ARR;   // 0 = tip, 1 = tail
                for (UINT x = 0; x < S_ARR; ++x) {
                    float across = fabsf(((x + 0.5f) / S_ARR) * 2.0f - 1.0f);
                    // Primary sharp arrowhead + sleek core spine + secondary trailing chevron
                    float a = 0.0f, core = 0.0f, amber = 0.0f;
                    // Front glowing chevron arrowhead (along 0.04..0.46)
                    if (along >= 0.04f && along <= 0.48f) {
                        float t = (along - 0.04f) / 0.40f;
                        float outerW = t * 0.82f;
                        float innerW = fmaxf(0.0f, (t - 0.34f) * 0.72f);
                        float dHead = fmaxf(across - outerW, innerW - across);
                        float hGlow = expf(-fmaxf(dHead, 0.0f) * 22.0f) * (dHead < 0.0f ? 0.92f : 0.40f);
                        float hCore = dHead < -0.025f ? 1.0f : 0.0f;
                        a = fmaxf(a, hGlow);
                        core = fmaxf(core, hCore * (1.0f - t * 0.4f));
                        amber = fmaxf(amber, (1.0f - t) * 0.85f);
                    }
                    // Center energy needle spine (along 0.14..0.88)
                    if (along >= 0.14f && along <= 0.90f) {
                        float fade = fminf((along - 0.14f) * 6.0f, (0.90f - along) * 4.5f);
                        float sp = expf(-powf(across / 0.085f, 2.0f)) * fminf(fmaxf(fade, 0.0f), 1.0f);
                        a = fmaxf(a, sp * 0.80f);
                        core = fmaxf(core, sp * 0.75f);
                    }
                    // Secondary holographic trailing chevron (along 0.50..0.80)
                    if (along >= 0.48f && along <= 0.82f) {
                        float t = (along - 0.48f) / 0.30f;
                        float outerW = t * 0.58f;
                        float innerW = fmaxf(0.0f, (t - 0.30f) * 0.52f);
                        float d2 = fmaxf(across - outerW, innerW - across);
                        float g2 = expf(-fmaxf(d2, 0.0f) * 20.0f) * (d2 < 0.0f ? 0.62f : 0.22f);
                        a = fmaxf(a, g2);
                    }
                    if (a > 0.01f) {
                        float cr = 40.0f + amber * 215.0f + core * 140.0f;
                        float cg = 218.0f - amber * 28.0f + core * 40.0f;
                        float cb = 255.0f - amber * 170.0f + core * 60.0f;
                        px[y * S_ARR + x] = pack(fminf(cr, 255.0f), fminf(cg, 255.0f), fminf(cb, 255.0f), a);
                    }
                }
            }
            if (!UploadChain(chArrow, S_ARR, px)) return 0;
        }
        ready = true;
    }

    // Anchor the holographic gyro-orb directly AT the physical left controller center (not floating out ahead!)
    XrPosef grip = aim;
    if (xr.gripSpace[hand]) LocateSpace(xr.gripSpace[hand], time, grip);
    XrVector3f pos = { grip.position.x, grip.position.y + 0.015f, grip.position.z };
    const float spinT = (float)(GetTickCount() & 0xFFFFF) * 0.001f;

    auto mkQuad = [&](XrCompositionLayerQuad& q, Chain& ch, UINT sz, XrQuaternionf ori, float w, float h) {
        q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        q.space = xr.localSpace;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = ch.sc;
        q.subImage.imageRect.extent = { (int32_t)sz, (int32_t)sz };
        q.pose.position = pos;
        q.pose.orientation = ori;
        q.size = { w, h };
    };

    // Quad 0: Billboarded translucent Fresnel sphere shell facing the eyes
    XrVector3f toHead = CalSub(head.position, pos);
    float dhl = CalLen(toHead);
    XrVector3f bN = dhl > 1e-3f ? XrVector3f{ toHead.x / dhl, toHead.y / dhl, toHead.z / dhl } : XrVector3f{ 0, 0, 1 };
    XrVector3f upRef = fabsf(bN.y) < 0.92f ? XrVector3f{ 0, 1, 0 } : XrVector3f{ 1, 0, 0 };
    XrVector3f bR = { upRef.y * bN.z - upRef.z * bN.y, upRef.z * bN.x - upRef.x * bN.z, upRef.x * bN.y - upRef.y * bN.x };
    float brl = CalLen(bR);
    bR = brl > 1e-3f ? XrVector3f{ bR.x / brl, bR.y / brl, bR.z / brl } : XrVector3f{ 1, 0, 0 };
    XrVector3f bU = { bN.y * bR.z - bN.z * bR.y, bN.z * bR.x - bN.x * bR.z, bN.x * bR.y - bN.y * bR.x };
    mkQuad(marks[0], chOrb, S_ORB, BasisToQuat(bR, bU, bN), 0.165f, 0.165f);

    // Quad 1: Equatorial gyro ring (horizontal plane around controller Y, rotating smoothly)
    XrQuaternionf qPitch90 = { -0.70710678f, 0, 0, 0.70710678f };
    float a1 = spinT * 1.25f;
    XrQuaternionf qSpin1 = { 0, 0, sinf(a1 * 0.5f), cosf(a1 * 0.5f) };
    mkQuad(marks[1], chRing, S_RING, QMul(aim.orientation, QMul(qPitch90, qSpin1)), 0.185f, 0.185f);

    // Quad 2: Canted outer gimbal ring (tilted 38 deg & counter-rotating for 3D stereo parallax)
    float a2 = -spinT * 1.65f;
    XrQuaternionf qCant  = { sinf(0.33f), 0, 0, cosf(0.33f) };
    XrQuaternionf qRoll2 = { 0, sinf(0.45f), 0, cosf(0.45f) };
    XrQuaternionf qSpin2 = { 0, 0, sinf(a2 * 0.5f), cosf(a2 * 0.5f) };
    mkQuad(marks[2], chRing, S_RING, QMul(aim.orientation, QMul(qRoll2, QMul(qCant, qSpin2))), 0.175f, 0.175f);

    // Quads 3 & 4: Crossed 3D double-chevron vector pointer inside the orb pointing dead along aim -Z
    XrQuaternionf qArrH = QMul(aim.orientation, qPitch90);
    XrQuaternionf qArrV = QMul(aim.orientation, QMul(XrQuaternionf{ 0, 0, 0.70710678f, 0.70710678f }, qPitch90));
    mkQuad(marks[3], chArrow, S_ARR, qArrH, 0.088f, 0.195f);
    mkQuad(marks[4], chArrow, S_ARR, qArrV, 0.088f, 0.195f);
    return 5;
}

// ---- the T.E.C.H. holograms (item 7 of the 2026-11-16 list; g_tech above UpdateInput) ----
// A hologram of the item (128 px, premultiplied alpha) in one colour: a glow about it, its body filled see-through
// with scan lines, a bright rim, its lines and a light (uses shared WristEvalTechShape in wristhud.cpp).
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
            WristEvalTechShape(kind, fx, fy, body, line, spot);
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

static const int kTechMarks = 16;

// ---- 3D translucent Cybertronian hologram models for T.E.C.H. pockets, palm, armed & flight ----
static Chain g_techHolo3D[4];   // dynamic 128x128 chains: 0=pocket0, 1=pocket1, 2=held/fly/back, 3=designator

static bool UploadChainDynamic(Chain& c, UINT S, const uint32_t* px)
{
    if (!c.sc) {
        if (!CreateChain(c, S, S)) return false;
        std::vector<uint32_t> init(px, px + (size_t)S * S);
        return UploadChain(c, S, init);
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) return false;
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(xrWaitSwapchainImage(c.sc, &wi)) && idx < c.images.size()) {
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        if (imm) {
            imm->UpdateSubresource(c.images[idx].texture, 0, nullptr, px, S * 4, 0);
            imm->Release();
        }
    }
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(c.sc, &ri);
    return true;
}

struct HoloV3 { float x, y, z; };
struct HoloTri { uint16_t a, b, c; };
struct HoloEdge { uint16_t a, b; uint8_t bright; };
struct HoloSpot { float x, y, z, r; };
struct HoloMesh {
    std::vector<HoloV3> v;
    std::vector<HoloTri> tri;
    std::vector<HoloEdge> edge;
    std::vector<HoloSpot> spot;
    bool fromGame = false;
    DWORD retryAt = 0;
};

static uint16_t HoloAddV(HoloMesh& m, float x, float y, float z)
{
    uint16_t id = (uint16_t)m.v.size();
    m.v.push_back({ x, y, z });
    return id;
}
static void HoloAddTri(HoloMesh& m, uint16_t a, uint16_t b, uint16_t c) { m.tri.push_back({ a, b, c }); }
static void HoloAddEdge(HoloMesh& m, uint16_t a, uint16_t b, uint8_t bright = 0) { m.edge.push_back({ a, b, bright }); }

// Shared normalizer & sharp-edge extractor for both UStaticMesh and USkeletalMesh real game geometry
static bool BuildHoloFromRawGeometry(const std::vector<float>& rawV, const std::vector<uint16_t>& rawI,
                                     const char* meshName, HoloMesh& out)
{
    const uint32_t numVerts = (uint32_t)(rawV.size() / 3);
    const uint32_t numIdx = (uint32_t)rawI.size();
    if (numVerts < 3 || numIdx < 3) return false;

    // Validate & compute bounding box (convert UE3 X-fwd Y-right Z-up -> hologram x=Y, y=Z, z=X)
    float minX = 1e9f, minY = 1e9f, minZ = 1e9f, maxX = -1e9f, maxY = -1e9f, maxZ = -1e9f;
    for (uint32_t i = 0; i < numVerts; i++) {
        float x = rawV[i * 3 + 1], y = rawV[i * 3 + 2], z = rawV[i * 3 + 0];
        if (!isfinite(x) || !isfinite(y) || !isfinite(z) || fabsf(x) > 1e5f || fabsf(y) > 1e5f || fabsf(z) > 1e5f) return false;
        if (x < minX) minX = x; if (x > maxX) maxX = x;
        if (y < minY) minY = y; if (y > maxY) maxY = y;
        if (z < minZ) minZ = z; if (z > maxZ) maxZ = z;
    }
    const float cx = 0.5f * (minX + maxX), cy = 0.5f * (minY + maxY), cz = 0.5f * (minZ + maxZ);
    const float span = std::max({ maxX - minX, maxY - minY, maxZ - minZ, 1e-3f });
    if (span < 1.0f) return false;
    const float invScale = 1.72f / span;   // fit cleanly inside [-0.86, 0.86]

    HoloMesh m;
    m.fromGame = true;
    m.v.resize(numVerts);
    for (uint32_t i = 0; i < numVerts; i++) {
        m.v[i] = {
            (rawV[i * 3 + 1] - cx) * invScale,
            (rawV[i * 3 + 2] - cy) * invScale,
            (rawV[i * 3 + 0] - cz) * invScale
        };
    }

    struct TriInfo { uint16_t a, b, c; float nx, ny, nz; };
    const uint32_t totalTris = numIdx / 3;
    std::vector<TriInfo> tris;
    tris.reserve(totalTris);
    for (uint32_t t = 0; t < totalTris; t++) {
        uint16_t a = rawI[t * 3], b = rawI[t * 3 + 1], c = rawI[t * 3 + 2];
        if (a >= numVerts || b >= numVerts || c >= numVerts || a == b || b == c || c == a) continue;
        const HoloV3 &va = m.v[a], &vb = m.v[b], &vc = m.v[c];
        float e1x = vb.x - va.x, e1y = vb.y - va.y, e1z = vb.z - va.z;
        float e2x = vc.x - va.x, e2y = vc.y - va.y, e2z = vc.z - va.z;
        float nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
        float nl = sqrtf(nx * nx + ny * ny + nz * nz);
        if (nl < 1e-6f) continue;
        tris.push_back({ a, b, c, nx / nl, ny / nl, nz / nl });
    }
    if (tris.empty()) return false;

    const size_t maxFillTris = 520;
    const size_t tStep = tris.size() > maxFillTris ? (tris.size() + maxFillTris - 1) / maxFillTris : 1;
    m.tri.reserve(std::min(tris.size(), maxFillTris));
    for (size_t i = 0; i < tris.size(); i += tStep)
        m.tri.push_back({ tris[i].a, tris[i].b, tris[i].c });

    auto qkey = [](const HoloV3& p) -> uint64_t {
        int64_t qx = (int64_t)llroundf((p.x + 2.0f) * 200.0f) & 0xFFFFF;
        int64_t qy = (int64_t)llroundf((p.y + 2.0f) * 200.0f) & 0xFFFFF;
        int64_t qz = (int64_t)llroundf((p.z + 2.0f) * 200.0f) & 0xFFFFF;
        return ((uint64_t)qx << 40) | ((uint64_t)qy << 20) | (uint64_t)qz;
    };
    struct EdgeRec { uint64_t k0, k1; uint16_t a, b; float nx, ny, nz, len2; };
    std::vector<EdgeRec> erecs;
    erecs.reserve(tris.size() * 3);
    for (const auto& tr : tris) {
        const uint16_t ev[3][2] = { { tr.a, tr.b }, { tr.b, tr.c }, { tr.c, tr.a } };
        for (auto& e : ev) {
            uint64_t k0 = qkey(m.v[e[0]]), k1 = qkey(m.v[e[1]]);
            if (k0 == k1) continue;
            if (k0 > k1) std::swap(k0, k1);
            float dx = m.v[e[1]].x - m.v[e[0]].x, dy = m.v[e[1]].y - m.v[e[0]].y, dz = m.v[e[1]].z - m.v[e[0]].z;
            erecs.push_back({ k0, k1, e[0], e[1], tr.nx, tr.ny, tr.nz, dx * dx + dy * dy + dz * dz });
        }
    }
    std::sort(erecs.begin(), erecs.end(), [](const EdgeRec& a, const EdgeRec& b) {
        return a.k0 != b.k0 ? a.k0 < b.k0 : a.k1 < b.k1;
    });
    struct SharpE { uint16_t a, b; float len2; uint8_t bright; };
    std::vector<SharpE> sharp;
    for (size_t i = 0; i < erecs.size(); ) {
        size_t j = i + 1;
        while (j < erecs.size() && erecs[j].k0 == erecs[i].k0 && erecs[j].k1 == erecs[i].k1) j++;
        bool keep = (j - i == 1);
        uint8_t bright = 0;
        if (!keep) {
            float minDot = 1.0f;
            for (size_t p = i + 1; p < j; p++) {
                float d = erecs[i].nx * erecs[p].nx + erecs[i].ny * erecs[p].ny + erecs[i].nz * erecs[p].nz;
                if (d < minDot) minDot = d;
            }
            if (minDot < 0.78f) { keep = true; bright = minDot < 0.35f ? 1 : 0; }
        }
        if (keep && erecs[i].len2 > 0.0004f)
            sharp.push_back({ erecs[i].a, erecs[i].b, erecs[i].len2, bright });
        i = j;
    }
    if (sharp.size() > 260) {
        std::nth_element(sharp.begin(), sharp.begin() + 260, sharp.end(),
            [](const SharpE& a, const SharpE& b) { return a.len2 > b.len2; });
        sharp.resize(260);
    }
    m.edge.reserve(sharp.size());
    for (const auto& s : sharp) m.edge.push_back({ s.a, s.b, s.bright });
    m.spot.push_back({ 0.0f, 0.0f, 0.0f, 10.0f });

    Log("vr: 3D holo loaded game mesh %s (%u verts, %zu/%u tris, %zu sharp edges)",
        meshName, numVerts, m.tri.size(), totalTris, m.edge.size());
    out = std::move(m);
    return true;
}

// Load a real 3D StaticMesh directly from UE3 memory (UStaticMesh -> LODModels[0] -> PositionVertexBuffer + IndexBuffer)
static bool LoadGameStaticMeshHolo(const char* meshName, HoloMesh& out)
{
    uintptr_t sm = FindObject(meshName);
    if (!sm) return false;
    bool ok1 = false, ok2 = false, ok3 = false, ok4 = false, ok5 = false;
    uintptr_t lodArr = ReadU32(sm + 0x28, &ok1);
    uint32_t lodNum = ReadU32(sm + 0x2C, &ok2);
    if (!ok1 || !ok2 || !lodArr || lodNum == 0 || lodNum > 16) return false;
    uintptr_t lod0 = ReadU32(lodArr, &ok1);
    if (!ok1 || !lod0) return false;
    uintptr_t posData = ReadU32(lod0 + 0x50, &ok1);
    uint32_t stride = ReadU32(lod0 + 0x54, &ok2);
    uint32_t numVerts = ReadU32(lod0 + 0x58, &ok3);
    uintptr_t idxData = ReadU32(lod0 + 0xCC, &ok4);
    uint32_t numIdx = ReadU32(lod0 + 0xD0, &ok5);
    if (!ok1 || !ok2 || !ok3 || !ok4 || !ok5) return false;
    if (!posData || !idxData || stride != 12 || numVerts < 3 || numVerts > 16384 || numIdx < 3 || numIdx > 49152 || (numIdx % 3) != 0)
        return false;

    std::vector<float> rawV(numVerts * 3);
    SIZE_T gotV = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)posData, rawV.data(), numVerts * 12, &gotV) || gotV != numVerts * 12)
        return false;
    std::vector<uint16_t> rawI(numIdx);
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)idxData, rawI.data(), numIdx * 2, &got) || got != numIdx * 2)
        return false;
    return BuildHoloFromRawGeometry(rawV, rawI, meshName, out);
}

// Load a real 3D weapon SkeletalMesh directly from UE3 memory (USkeletalMesh +0x78 LODModels[0] -> VertexBuffer + IndexBuffer)
static bool LoadGameSkeletalMeshHolo(const char* skelName, HoloMesh& out)
{
    uintptr_t sk = FindObject(skelName);
    if (!sk) return false;
    bool ok1 = false, ok2 = false, ok3 = false, ok4 = false, ok5 = false;
    uintptr_t lodArr = ReadU32(sk + 0x78, &ok1);
    uint32_t lodNum = ReadU32(sk + 0x7C, &ok2);
    if (!ok1 || !ok2 || !lodArr || lodNum == 0 || lodNum > 16) return false;
    uintptr_t lod0 = ReadU32(lodArr, &ok1);
    if (!ok1 || !lod0) return false;
    // FStaticLODModel: IndexBuffer (+0x4C Data, +0x50 Num), VertexBufferGPUSkin (+0x98 Data, +0x9C Stride, +0xA0 NumVerts)
    uintptr_t idxData = ReadU32(lod0 + 0x4C, &ok1);
    uint32_t numIdx = ReadU32(lod0 + 0x50, &ok2);
    uintptr_t vertData = ReadU32(lod0 + 0x98, &ok3);
    uint32_t stride = ReadU32(lod0 + 0x9C, &ok4);
    uint32_t numVerts = ReadU32(lod0 + 0xA0, &ok5);
    if (!ok1 || !ok2 || !ok3 || !ok4 || !ok5) return false;
    if (!vertData || !idxData || stride < 12 || stride > 64 || numVerts < 3 || numVerts > 24576 || numIdx < 3 || numIdx > 65535 || (numIdx % 3) != 0)
        return false;

    std::vector<uint8_t> rawBuf((size_t)numVerts * stride);
    SIZE_T gotV = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)vertData, rawBuf.data(), rawBuf.size(), &gotV) || gotV != rawBuf.size())
        return false;
    std::vector<uint16_t> rawI(numIdx);
    SIZE_T gotI = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)idxData, rawI.data(), numIdx * 2, &gotI) || gotI != numIdx * 2)
        return false;

    // Auto-detect FVector Position offset within FGPUSkinVertex (UE3 36-byte vertex has Position at +0x10 or +0x00)
    int posOff = -1;
    const int cands[] = { 16, 0, 20, 24, 12 };
    for (int off : cands) {
        if ((uint32_t)(off + 12) > stride) continue;
        bool valid = true;
        float mn = 1e9f, mx = -1e9f;
        uint32_t sampleN = std::min(numVerts, 32u);
        for (uint32_t i = 0; i < sampleN; i++) {
            float p[3];
            memcpy(p, rawBuf.data() + (size_t)i * stride + off, 12);
            for (int k = 0; k < 3; k++) {
                if (!isfinite(p[k]) || fabsf(p[k]) > 5000.0f) { valid = false; break; }
                if (p[k] < mn) mn = p[k]; if (p[k] > mx) mx = p[k];
            }
            if (!valid) break;
        }
        if (valid && (mx - mn) > 1.5f) { posOff = off; break; }
    }
    if (posOff < 0) return false;

    std::vector<float> rawV(numVerts * 3);
    for (uint32_t i = 0; i < numVerts; i++)
        memcpy(&rawV[i * 3], rawBuf.data() + (size_t)i * stride + posOff, 12);
    return BuildHoloFromRawGeometry(rawV, rawI, skelName, out);
}

static void HoloAddBox(HoloMesh& m, float cx, float cy, float cz, float hx, float hy, float hz, uint8_t bright = 0)
{
    uint8_t b = (uint8_t)m.v.size();
    for (int i = 0; i < 8; i++)
        HoloAddV(m, cx + (i & 1 ? hx : -hx), cy + (i & 2 ? hy : -hy), cz + (i & 4 ? hz : -hz));
    static const uint8_t T[12][3] = {
        {0,2,3},{0,3,1}, {4,5,7},{4,7,6}, {0,1,5},{0,5,4},
        {2,6,7},{2,7,3}, {0,4,6},{0,6,2}, {1,3,7},{1,7,5}
    };
    static const uint8_t E[12][2] = {
        {0,1},{1,3},{3,2},{2,0}, {4,5},{5,7},{7,6},{6,4}, {0,4},{1,5},{2,6},{3,7}
    };
    for (auto& t : T) HoloAddTri(m, (uint8_t)(b + t[0]), (uint8_t)(b + t[1]), (uint8_t)(b + t[2]));
    for (auto& e : E) HoloAddEdge(m, (uint8_t)(b + e[0]), (uint8_t)(b + e[1]), bright);
}

static void HoloAddOcta(HoloMesh& m, float cx, float cy, float cz, float rx, float ry, float rz, uint8_t bright = 1)
{
    uint8_t b = (uint8_t)m.v.size();
    HoloAddV(m, cx, cy + ry, cz); HoloAddV(m, cx, cy - ry, cz);
    HoloAddV(m, cx + rx, cy, cz); HoloAddV(m, cx - rx, cy, cz);
    HoloAddV(m, cx, cy, cz + rz); HoloAddV(m, cx, cy, cz - rz);
    const uint8_t eq[4] = { (uint8_t)(b + 2), (uint8_t)(b + 4), (uint8_t)(b + 3), (uint8_t)(b + 5) };
    for (int i = 0; i < 4; i++) {
        uint8_t n = eq[(i + 1) & 3];
        HoloAddTri(m, b, eq[i], n);
        HoloAddTri(m, (uint8_t)(b + 1), n, eq[i]);
        HoloAddEdge(m, b, eq[i], bright);
        HoloAddEdge(m, (uint8_t)(b + 1), eq[i], bright);
        HoloAddEdge(m, eq[i], n, bright);
    }
}

static void HoloAddPrismY(HoloMesh& m, int sides, float cx, float cy, float cz, float rTop, float rBot, float hy, float phase = 0.0f)
{
    uint8_t top = (uint8_t)m.v.size();
    for (int i = 0; i < sides; i++) {
        float a = phase + i * 6.2831853f / sides;
        HoloAddV(m, cx + rTop * cosf(a), cy + hy, cz + rTop * sinf(a));
    }
    uint8_t bot = (uint8_t)m.v.size();
    for (int i = 0; i < sides; i++) {
        float a = phase + i * 6.2831853f / sides;
        HoloAddV(m, cx + rBot * cosf(a), cy - hy, cz + rBot * sinf(a));
    }
    uint16_t tc = HoloAddV(m, cx, cy + hy, cz), bc = HoloAddV(m, cx, cy - hy, cz);
    for (int i = 0; i < sides; i++) {
        int j = (i + 1) % sides;
        HoloAddTri(m, tc, (uint8_t)(top + i), (uint8_t)(top + j));
        HoloAddTri(m, bc, (uint8_t)(bot + j), (uint8_t)(bot + i));
        HoloAddTri(m, (uint8_t)(top + i), (uint8_t)(bot + i), (uint8_t)(bot + j));
        HoloAddTri(m, (uint8_t)(top + i), (uint8_t)(bot + j), (uint8_t)(top + j));
        HoloAddEdge(m, (uint8_t)(top + i), (uint8_t)(top + j));
        HoloAddEdge(m, (uint8_t)(bot + i), (uint8_t)(bot + j));
        HoloAddEdge(m, (uint8_t)(top + i), (uint8_t)(bot + i));
    }
}

static const HoloMesh& GetHoloMesh(int kind)
{
    static HoloMesh meshes[kTechKinds];
    static bool built = false;
    if (!built) {
        built = true;
        // 0: kTechDrone - faceted Cybertronian hover drone with twin 3D thruster rings & optic eye
        {
            HoloMesh& m = meshes[kTechDrone];
            HoloAddPrismY(m, 6, 0.0f, 0.08f, 0.0f, 0.30f, 0.42f, 0.16f, 0.523599f);
            HoloAddPrismY(m, 6, 0.0f, -0.14f, 0.0f, 0.42f, 0.22f, 0.10f, 0.523599f);
            for (int s = -1; s <= 1; s += 2) {
                float sx = (float)s;
                uint16_t root = HoloAddV(m, sx * 0.36f, 0.02f, 0.0f);
                uint16_t tip  = HoloAddV(m, sx * 0.78f, -0.16f, -0.06f);
                HoloAddEdge(m, root, tip, 1);
                // 3D hexagonal rotor shroud ring
                uint16_t r0 = (uint16_t)m.v.size();
                for (int i = 0; i < 6; i++) {
                    float a = i * 6.2831853f / 6.0f;
                    HoloAddV(m, sx * 0.78f + 0.24f * cosf(a), -0.16f, -0.06f + 0.24f * sinf(a));
                }
                for (int i = 0; i < 6; i++) {
                    int j = (i + 1) % 6;
                    HoloAddEdge(m, (uint16_t)(r0 + i), (uint16_t)(r0 + j), 1);
                    if (i < 3) HoloAddEdge(m, (uint16_t)(r0 + i), (uint16_t)(r0 + i + 3), 0);
                }
            }
            uint16_t antB = HoloAddV(m, 0.0f, 0.24f, -0.08f), antT = HoloAddV(m, 0.0f, 0.66f, -0.12f);
            HoloAddEdge(m, antB, antT, 1);
            m.spot.push_back({ 0.0f, 0.02f, 0.44f, 11.0f });
            m.spot.push_back({ 0.0f, 0.68f, -0.12f, 6.0f });
        }
        // 1: kTechMine - beveled octagonal Cybertronian proximity mine with 8 radial 3D spikes
        {
            HoloMesh& m = meshes[kTechMine];
            HoloAddPrismY(m, 8, 0.0f, 0.0f, 0.0f, 0.46f, 0.46f, 0.16f, 0.392699f);
            for (int i = 0; i < 8; i++) {
                float a = i * 6.2831853f / 8.0f, c = cosf(a), s = sinf(a);
                uint16_t tip = HoloAddV(m, 0.90f * c, 0.0f, 0.90f * s);
                uint16_t b0  = HoloAddV(m, 0.46f * cosf(a - 0.22f), 0.12f, 0.46f * sinf(a - 0.22f));
                uint16_t b1  = HoloAddV(m, 0.46f * cosf(a + 0.22f), 0.12f, 0.46f * sinf(a + 0.22f));
                uint16_t b2  = HoloAddV(m, 0.46f * c, -0.14f, 0.46f * s);
                HoloAddTri(m, tip, b0, b1); HoloAddTri(m, tip, b1, b2); HoloAddTri(m, tip, b2, b0);
                HoloAddEdge(m, tip, b0, 1); HoloAddEdge(m, tip, b1, 1); HoloAddEdge(m, tip, b2, 0);
            }
            uint16_t topTip = HoloAddV(m, 0.0f, 0.56f, 0.0f), botTip = HoloAddV(m, 0.0f, -0.50f, 0.0f);
            HoloAddEdge(m, topTip, 0, 1); HoloAddEdge(m, topTip, 4, 1);
            HoloAddEdge(m, botTip, 8, 0); HoloAddEdge(m, botTip, 12, 0);
            m.spot.push_back({ 0.0f, 0.0f, 0.0f, 13.0f });
            m.spot.push_back({ 0.0f, 0.58f, 0.0f, 7.0f });
        }
        // 2: kTechBarrier - 3D hexagonal energy shield emitter prism with inner hex lattice
        {
            HoloMesh& m = meshes[kTechBarrier];
            const float R = 0.84f, rIn = 0.48f, dz = 0.15f;
            uint16_t fOut = (uint16_t)m.v.size();
            for (int i = 0; i < 6; i++) { float a = i * 6.2831853f / 6.0f; HoloAddV(m, R * cosf(a), R * sinf(a), dz); }
            uint16_t bOut = (uint16_t)m.v.size();
            for (int i = 0; i < 6; i++) { float a = i * 6.2831853f / 6.0f; HoloAddV(m, R * cosf(a), R * sinf(a), -dz); }
            uint16_t fIn = (uint16_t)m.v.size();
            for (int i = 0; i < 6; i++) { float a = i * 6.2831853f / 6.0f; HoloAddV(m, rIn * cosf(a), rIn * sinf(a), dz * 1.15f); }
            uint16_t ctrF = HoloAddV(m, 0.0f, 0.0f, dz * 1.3f), ctrB = HoloAddV(m, 0.0f, 0.0f, -dz * 1.3f);
            for (int i = 0; i < 6; i++) {
                int j = (i + 1) % 6;
                HoloAddTri(m, ctrF, (uint16_t)(fOut + i), (uint16_t)(fOut + j));
                HoloAddTri(m, ctrB, (uint16_t)(bOut + j), (uint16_t)(bOut + i));
                HoloAddTri(m, (uint16_t)(fOut + i), (uint16_t)(bOut + i), (uint16_t)(bOut + j));
                HoloAddTri(m, (uint16_t)(fOut + i), (uint16_t)(bOut + j), (uint16_t)(fOut + j));
                HoloAddEdge(m, (uint16_t)(fOut + i), (uint16_t)(fOut + j), 1);
                HoloAddEdge(m, (uint16_t)(bOut + i), (uint16_t)(bOut + j), 0);
                HoloAddEdge(m, (uint16_t)(fOut + i), (uint16_t)(bOut + i), 0);
                HoloAddEdge(m, (uint16_t)(fIn + i), (uint16_t)(fIn + j), 1);
                HoloAddEdge(m, (uint16_t)(fOut + i), (uint16_t)(fIn + i), 0);
            }
            m.spot.push_back({ 0.0f, 0.0f, 0.0f, 14.0f });
        }
        // 3: kTechSentry - 3D deployable sentry turret: tripod base, angular turret head, dual barrels
        {
            HoloMesh& m = meshes[kTechSentry];
            // Turret head & twin barrels
            HoloAddBox(m, 0.0f, 0.24f, -0.05f, 0.34f, 0.24f, 0.38f, 1);
            HoloAddBox(m, -0.15f, 0.26f, 0.62f, 0.07f, 0.07f, 0.32f, 1);
            HoloAddBox(m,  0.15f, 0.26f, 0.62f, 0.07f, 0.07f, 0.32f, 1);
            // Collar & 3D tripod legs
            uint16_t hub = HoloAddV(m, 0.0f, -0.06f, 0.0f);
            for (int i = 0; i < 3; i++) {
                float a = 0.523599f + i * 2.0943951f;
                uint16_t knee = HoloAddV(m, 0.34f * cosf(a), -0.34f, 0.34f * sinf(a));
                uint16_t foot = HoloAddV(m, 0.62f * cosf(a), -0.82f, 0.62f * sinf(a));
                HoloAddEdge(m, hub, knee, 1);
                HoloAddEdge(m, knee, foot, 1);
                HoloAddEdge(m, hub, foot, 0);
            }
            m.spot.push_back({ 0.0f, 0.34f, 0.35f, 10.0f });
        }
        // 4: kTechDesignator - sleek 3D Cybertronian laser target designator
        {
            HoloMesh& m = meshes[kTechDesignator];
            HoloAddBox(m, 0.0f, 0.14f, 0.0f, 0.16f, 0.16f, 0.52f, 1);
            HoloAddBox(m, 0.0f, -0.24f, -0.28f, 0.11f, 0.28f, 0.14f, 0);
            HoloAddBox(m, 0.0f, 0.14f, 0.64f, 0.12f, 0.12f, 0.14f, 1);
            uint16_t emit = HoloAddV(m, 0.0f, 0.14f, 0.78f), beam = HoloAddV(m, 0.0f, 0.14f, 1.05f);
            HoloAddEdge(m, emit, beam, 1);
            m.spot.push_back({ 0.0f, 0.14f, 0.78f, 11.0f });
        }
        // 5: kTechGeneric - fallback 3D Energon Cube
        {
            HoloMesh& m = meshes[kTechGeneric];
            HoloAddBox(m, 0.0f, 0.0f, 0.0f, 0.58f, 0.58f, 0.58f, 1);
            HoloAddOcta(m, 0.0f, 0.0f, 0.0f, 0.34f, 0.34f, 0.34f, 1);
            m.spot.push_back({ 0.0f, 0.0f, 0.0f, 12.0f });
        }
    }
    const int k = (kind >= 0 && kind < kTechKinds) ? kind : kTechGeneric;
    HoloMesh& m = meshes[k];
    // Prefer real 3D StaticMesh models directly from the game's ability/pickup crates (lazy-loaded ONCE per level;
    // never retry absent MP pickup meshes every 3 s on campaign maps -> eliminates 125 ms frame hitches!).
    const DWORD now = GetTickCount();
    if (!m.fromGame && (!m.retryAt || now - m.retryAt > 30000)) {
        const uint32_t curObjs = ObjCount();
        static uint32_t s_holoTriedObjs[kTechKinds] = {};
        const uint32_t objDiff = curObjs > s_holoTriedObjs[k] ? (curObjs - s_holoTriedObjs[k]) : (s_holoTriedObjs[k] - curObjs);
        if (!m.retryAt || objDiff > 15000) {
            m.retryAt = now ? now : 1;
            s_holoTriedObjs[k] = curObjs;
        static const char* const kCandidates[kTechKinds][4] = {
            { "MP_Pickup_AttackDrone_STAT", nullptr, nullptr, nullptr },                                            // kTechDrone
            { "WEP_KamikazeMinePickUp_STAT", "MP_Pickup_KamikazeMine_STAT", "WEP_Grenade_Flak_STAT", nullptr },     // kTechMine
            { "MP_Pickup_Barrier_STAT", "WEP_RepairBeamShield_STAT", "hexoShield1_STAT", nullptr },                 // kTechBarrier
            { "MP_Pickup_AmmoCrate_STAT", "MP_Pickup_Intercooler_STAT", "MP_Pickup_AttackDrone_STAT", nullptr },    // kTechSentry
            { "MP_Pickup_ORB_STAT", "WEP_StandardRocket_STAT", nullptr, nullptr },                                  // kTechDesignator
            { "PROP_NEU_EnergonCube_STAT", "MP_Pickup_EnergonRecharger_STAT", "PROP_NEU_Overshield_STAT", nullptr } // kTechGeneric
        };
        for (int i = 0; i < 4 && kCandidates[k][i]; i++) {
            HoloMesh loaded;
            if (LoadGameStaticMeshHolo(kCandidates[k][i], loaded)) {
                m = std::move(loaded);
                break;
            }
        }
        }
    }
    return m;
}

// Render a 3D translucent Cybertronian hologram into g_techHolo3D[holoSlot] (160x160 premultiplied RGBA/BGRA)
static const UINT kHoloPx = 160;
static const Chain* RenderHoloMeshToChain(Chain& chain, const HoloMesh& m, int colour, const XrPosef& head, XrVector3f itemPos,
                                          float t, float spinYaw, float tumblePitch, float mat, float alphaMul, float armPulse)
{
    static const float col[5][3] = {
        { 1.0f, 0.56f, 0.14f },   // 0: offensive (Cybertronian amber-orange)
        { 0.22f, 0.80f, 1.0f },   // 1: defensive (Energon cyan-blue)
        { 1.0f, 0.22f, 0.10f },   // 2: armed (overdrive crimson)
        { 0.32f, 1.0f, 0.45f },   // 3: designator ready (tactical green)
        { 0.55f, 0.62f, 0.68f },  // 4: designator cooling (cool steel)
    };
    const int ci = (colour >= 0 && colour < 5) ? colour : 0;
    float r = col[ci][0], g = col[ci][1], b = col[ci][2];
    if (armPulse > 0.0f) {
        // armed overdrive pulses between hot crimson and energized gold
        r = r + (1.0f - r) * armPulse;
        g = g + (0.68f - g) * armPulse * 0.65f;
        b = b * (1.0f - 0.55f * armPulse);
    }

    const UINT S = kHoloPx;
    static float bufR[kHoloPx * kHoloPx], bufG[kHoloPx * kHoloPx], bufB[kHoloPx * kHoloPx], bufA[kHoloPx * kHoloPx];
    static uint32_t px[kHoloPx * kHoloPx];
    memset(bufR, 0, sizeof(bufR)); memset(bufG, 0, sizeof(bufG));
    memset(bufB, 0, sizeof(bufB)); memset(bufA, 0, sizeof(bufA));

    // View-parallax angles from headset to hologram + spin
    const float dx = itemPos.x - head.position.x, dy = itemPos.y - head.position.y, dz = itemPos.z - head.position.z;
    const float flat = hypotf(dx, dz);
    const float viewYaw = flat > 0.02f ? atan2f(dx, dz) : 0.0f;
    const float viewPitch = flat > 0.02f ? std::max(-0.55f, std::min(0.55f, atan2f(dy, flat) * 0.45f)) : 0.0f;
    const float yaw = spinYaw - viewYaw * 0.65f;
    const float pitch = 0.34f - viewPitch + tumblePitch;
    const float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);

    const size_t nv = m.v.size();
    static std::vector<float> vx, vy, vz, sx, sy2;
    if (vx.size() < nv) { vx.resize(nv); vy.resize(nv); vz.resize(nv); sx.resize(nv); sy2.resize(nv); }
    const float fov = 185.0f, camZ = 3.15f;
    auto xform = [&](float ix, float iy, float iz, float& ox, float& oy, float& oz, float& px2, float& py2) {
        float x1 = ix * cy + iz * sy;
        float z1 = -ix * sy + iz * cy;
        float y2 = iy * cp - z1 * sp;
        float z2 = iy * sp + z1 * cp;
        ox = x1; oy = y2; oz = z2;
        float inv = fov / (z2 + camZ);
        px2 = S * 0.5f + x1 * inv;
        py2 = S * 0.5f - y2 * inv;
    };
    for (size_t i = 0; i < nv; i++)
        xform(m.v[i].x, m.v[i].y, m.v[i].z, vx[i], vy[i], vz[i], sx[i], sy2[i]);

    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    auto addPx = [&](int x, int y, float cr, float cg, float cb, float ca) {
        int idx = y * (int)S + x;
        const float rem = 1.0f - bufA[idx] * 0.72f;
        bufR[idx] += cr * ca * rem;
        bufG[idx] += cg * ca * rem;
        bufB[idx] += cb * ca * rem;
        bufA[idx] = std::min(1.0f, bufA[idx] + ca * rem);
    };

    const float matCut = clamp01(mat);
    const bool matActive = matCut < 0.99f;
    // Scale face opacity inversely with mesh complexity so dense game meshes stay crisply translucent
    const float faceDensity = m.tri.size() > 80 ? std::max(0.32f, 9.0f / sqrtf((float)m.tri.size())) : 1.0f;

    // 1) Translucent Fresnel-shaded faces + holographic scanlines + rising scan-wave
    for (const auto& tri : m.tri) {
        const float ax = sx[tri.a], ay = sy2[tri.a], bx = sx[tri.b], by = sy2[tri.b], cx = sx[tri.c], cy2 = sy2[tri.c];
        const float area = (bx - ax) * (cy2 - ay) - (by - ay) * (cx - ax);
        if (fabsf(area) < 0.5f) continue;
        // View-space normal Z for Fresnel rim brightening
        const float e1x = vx[tri.b] - vx[tri.a], e1y = vy[tri.b] - vy[tri.a], e1z = vz[tri.b] - vz[tri.a];
        const float e2x = vx[tri.c] - vx[tri.a], e2y = vy[tri.c] - vy[tri.a], e2z = vz[tri.c] - vz[tri.a];
        const float nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
        const float nl = sqrtf(nx * nx + ny * ny + nz * nz);
        const float absNz = nl > 1e-5f ? fabsf(nz / nl) : 0.5f;
        const float fresnel = (0.14f + 0.28f * (1.0f - absNz)) * alphaMul * faceDensity;
        const float invArea = 1.0f / area;

        int minX = std::max(0, (int)floorf(std::min({ ax, bx, cx })));
        int maxX = std::min((int)S - 1, (int)ceilf(std::max({ ax, bx, cx })));
        int minY = std::max(0, (int)floorf(std::min({ ay, by, cy2 })));
        int maxY = std::min((int)S - 1, (int)ceilf(std::max({ ay, by, cy2 })));
        for (int y = minY; y <= maxY; y++) {
            const float yNorm = (float)(S - 1 - y) / (float)(S - 1);
            if (matActive && yNorm > matCut) continue;
            const float scan = ((y >> 1) & 1) ? 0.74f : 1.0f;
            const float wavePhase = fmodf(y * 0.045f - t * 2.8f + 100.0f, 3.6f) - 1.8f;
            const float wave = 0.86f + 0.26f * expf(-wavePhase * wavePhase * 2.8f);
            float beam = 0.0f;
            if (matActive) {
                float db = fabsf(yNorm - matCut);
                if (db < 0.06f) beam = (1.0f - db / 0.06f) * 0.75f;
            }
            const float fy = y + 0.5f;
            for (int x = minX; x <= maxX; x++) {
                const float fx = x + 0.5f;
                const float w0 = ((bx - ax) * (fy - ay) - (by - ay) * (fx - ax)) * invArea;
                const float w1 = ((cx - bx) * (fy - by) - (cy2 - by) * (fx - bx)) * invArea;
                const float w2 = 1.0f - w0 - w1;
                if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                    const float fa = fresnel * scan * wave;
                    addPx(x, y, r * 0.85f + beam, g * 0.85f + beam, b * 0.85f + beam, fa + beam * 0.5f);
                }
            }
        }
    }

    // 2) Glowing 3D structural wireframe edges with depth cueing
    const float lr = r + (1.0f - r) * 0.58f, lg = g + (1.0f - g) * 0.58f, lb = b + (1.0f - b) * 0.58f;
    for (const auto& ed : m.edge) {
        const float ax = sx[ed.a], ay = sy2[ed.a], bx = sx[ed.b], by = sy2[ed.b];
        const float dxE = bx - ax, dyE = by - ay, len2 = dxE * dxE + dyE * dyE;
        if (len2 < 0.01f) continue;
        const float avgZ = 0.5f * (vz[ed.a] + vz[ed.b]);
        const float depth = 0.52f + 0.48f * clamp01((0.9f - avgZ) * 0.55f);
        const float boost = (ed.bright ? 1.0f : 0.72f) * depth * alphaMul;
        const float pad = 4.0f;
        int minX = std::max(0, (int)floorf(std::min(ax, bx) - pad));
        int maxX = std::min((int)S - 1, (int)ceilf(std::max(ax, bx) + pad));
        int minY = std::max(0, (int)floorf(std::min(ay, by) - pad));
        int maxY = std::min((int)S - 1, (int)ceilf(std::max(ay, by) + pad));
        const float invLen2 = 1.0f / len2;
        for (int y = minY; y <= maxY; y++) {
            const float yNorm = (float)(S - 1 - y) / (float)(S - 1);
            if (matActive && yNorm > matCut) continue;
            const float fy = y + 0.5f;
            for (int x = minX; x <= maxX; x++) {
                const float fx = x + 0.5f;
                float h = ((fx - ax) * dxE + (fy - ay) * dyE) * invLen2;
                h = h < 0.0f ? 0.0f : h > 1.0f ? 1.0f : h;
                const float d = hypotf(fx - (ax + dxE * h), fy - (ay + dyE * h));
                if (d > pad) continue;
                const float core = clamp01(1.35f - d);
                const float glow = 0.45f * expf(-d / 2.0f);
                const float a = (core + glow * (1.0f - core)) * boost;
                if (a > 0.01f)
                    addPx(x, y, r + (lr - r) * core, g + (lg - g) * core, b + (lb - b) * core, a);
            }
        }
    }

    // 3) Glowing 3D emitter / visor / core flares
    for (const auto& sp2 : m.spot) {
        float ox, oy, oz, px2, py2;
        xform(sp2.x, sp2.y, sp2.z, ox, oy, oz, px2, py2);
        const float rad = sp2.r * (1.0f + 0.25f * armPulse);
        int minX = std::max(0, (int)floorf(px2 - rad * 1.8f));
        int maxX = std::min((int)S - 1, (int)ceilf(px2 + rad * 1.8f));
        int minY = std::max(0, (int)floorf(py2 - rad * 1.8f));
        int maxY = std::min((int)S - 1, (int)ceilf(py2 + rad * 1.8f));
        for (int y = minY; y <= maxY; y++) {
            const float yNorm = (float)(S - 1 - y) / (float)(S - 1);
            if (matActive && yNorm > matCut) continue;
            const float fy = y + 0.5f;
            for (int x = minX; x <= maxX; x++) {
                const float d = hypotf(x + 0.5f - px2, fy - py2) / rad;
                if (d > 1.8f) continue;
                const float e = expf(-d * d * 2.4f) * alphaMul;
                addPx(x, y, r + (1.0f - r) * 0.78f, g + (1.0f - g) * 0.78f, b + (1.0f - b) * 0.78f, e);
            }
        }
    }

    // Pack to premultiplied RGBA/BGRA
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    for (UINT i = 0; i < S * S; i++) {
        const float a = clamp01(bufA[i]);
        const uint32_t R = (uint32_t)(255.0f * clamp01(bufR[i]));
        const uint32_t G = (uint32_t)(255.0f * clamp01(bufG[i]));
        const uint32_t B = (uint32_t)(255.0f * clamp01(bufB[i]));
        px[i] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255.0f * a) << 24);
    }

    static bool loggedOnce = false;
    if (!UploadChainDynamic(chain, S, px)) { g_techBroken = true; return nullptr; }
    if (!loggedOnce) { loggedOnce = true; Log("vr: 3D T.E.C.H. hologram renderer active (%ux%u)", S, S); }
    return &chain;
}

static const Chain* RenderTechHolo3D(int holoSlot, int kind, int colour, const XrPosef& head, XrVector3f itemPos,
                                     float t, float spinYaw, float tumblePitch, float mat, float alphaMul, float armPulse)
{
    if (holoSlot < 0 || holoSlot >= 4) return nullptr;
    static DWORD s_lastMs[4] = {};
    static int s_lastKind[4] = { -1, -1, -1, -1 };
    static int s_lastColour[4] = { -1, -1, -1, -1 };
    DWORD now = GetTickCount();
    const bool activeAnim = (mat < 0.98f || armPulse > 0.02f || holoSlot >= 2);
    if (g_techHolo3D[holoSlot].sc && s_lastKind[holoSlot] == kind && s_lastColour[holoSlot] == colour && !activeAnim) {
        // Frustum-cull off-view idle belt pockets & throttle visible idle pockets to 30 Hz
        const float dx = itemPos.x - head.position.x, dy = itemPos.y - head.position.y, dz = itemPos.z - head.position.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > 1e-4f) {
            const float inv = 1.0f / sqrtf(d2);
            const XrQuaternionf& q = head.orientation;
            const float fx = -2.0f * (q.x * q.z + q.w * q.y);
            const float fy = -2.0f * (q.y * q.z - q.w * q.x);
            const float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
            const float dot = (dx * fx + dy * fy + dz * fz) * inv;
            if (dot < 0.35f) return &g_techHolo3D[holoSlot];
        }
        if (now - s_lastMs[holoSlot] < 33u) return &g_techHolo3D[holoSlot];
    }
    s_lastMs[holoSlot] = now;
    s_lastKind[holoSlot] = kind;
    s_lastColour[holoSlot] = colour;
    return RenderHoloMeshToChain(g_techHolo3D[holoSlot], GetHoloMesh(kind), colour, head, itemPos, t, spinYaw, tumblePitch, mat, alphaMul, armPulse);
}

// 3D Cybertronian weapon hologram meshes for glove-style weapon selection (prefers real StaticMesh if loaded)
static const HoloMesh& GetWeaponHoloMesh(int wkind)
{
    static HoloMesh wmeshes[8];
    static bool built = false;
    if (!built) {
        built = true;
        // 0: Assault / Burst / Ion Rifle - long Cybertronian rifle with top rail, energy core & underbarrel
        {
            HoloMesh& m = wmeshes[0];
            HoloAddBox(m, 0.0f, 0.06f, 0.0f, 0.14f, 0.16f, 0.72f, 1);
            HoloAddBox(m, 0.0f, 0.08f, 0.78f, 0.08f, 0.08f, 0.24f, 1);
            HoloAddBox(m, 0.0f, 0.24f, -0.05f, 0.09f, 0.06f, 0.42f, 0);
            HoloAddBox(m, 0.0f, -0.18f, -0.32f, 0.08f, 0.20f, 0.12f, 0);
            m.spot.push_back({ 0.0f, 0.08f, 0.18f, 10.0f });
            m.spot.push_back({ 0.0f, 0.08f, 1.00f, 7.0f });
        }
        // 1: Rocket Launcher / Swindle Rockets - bulky twin-tube Cybertronian launcher
        {
            HoloMesh& m = wmeshes[1];
            HoloAddBox(m, 0.0f, 0.04f, -0.04f, 0.24f, 0.24f, 0.68f, 1);
            HoloAddBox(m, -0.12f, 0.12f, 0.66f, 0.10f, 0.10f, 0.28f, 1);
            HoloAddBox(m,  0.12f, 0.12f, 0.66f, 0.10f, 0.10f, 0.28f, 1);
            HoloAddBox(m, 0.0f, -0.22f, -0.18f, 0.10f, 0.18f, 0.14f, 0);
            m.spot.push_back({ 0.0f, 0.10f, 0.90f, 11.0f });
        }
        // 2: Sniper Rifle - sleek long barrel + tall optical scope
        {
            HoloMesh& m = wmeshes[2];
            HoloAddBox(m, 0.0f, 0.02f, -0.08f, 0.11f, 0.12f, 0.56f, 1);
            HoloAddBox(m, 0.0f, 0.05f, 0.66f, 0.05f, 0.05f, 0.36f, 1);
            HoloAddBox(m, 0.0f, 0.24f, 0.02f, 0.07f, 0.08f, 0.34f, 1);
            HoloAddBox(m, 0.0f, -0.18f, -0.34f, 0.07f, 0.18f, 0.10f, 0);
            m.spot.push_back({ 0.0f, 0.24f, 0.36f, 9.0f });
        }
        // 3: Shotgun / Scatterblaster / EMP - wide aggressive twin-chamber barrel
        {
            HoloMesh& m = wmeshes[3];
            HoloAddBox(m, 0.0f, 0.04f, 0.0f, 0.22f, 0.18f, 0.56f, 1);
            HoloAddBox(m, 0.0f, 0.08f, 0.62f, 0.18f, 0.12f, 0.20f, 1);
            HoloAddBox(m, 0.0f, -0.18f, -0.24f, 0.10f, 0.18f, 0.12f, 0);
            m.spot.push_back({ 0.0f, 0.06f, 0.80f, 11.0f });
        }
        // 4: Heavy MG / X18 Scrapmaker - massive rotary multi-barrel cannon
        {
            HoloMesh& m = wmeshes[4];
            HoloAddBox(m, 0.0f, 0.02f, -0.18f, 0.26f, 0.24f, 0.44f, 1);
            HoloAddPrismY(m, 6, 0.0f, 0.04f, 0.48f, 0.16f, 0.16f, 0.38f, 0.0f);
            HoloAddBox(m, 0.0f, 0.04f, 0.56f, 0.14f, 0.14f, 0.36f, 1);
            m.spot.push_back({ 0.0f, 0.04f, 0.90f, 11.0f });
        }
        // 5: Gear Shredder / Sawblade - circular energy blade emitter
        {
            HoloMesh& m = wmeshes[5];
            HoloAddBox(m, 0.0f, 0.0f, -0.22f, 0.18f, 0.18f, 0.42f, 1);
            HoloAddPrismY(m, 8, 0.0f, 0.04f, 0.46f, 0.44f, 0.44f, 0.06f, 0.0f);
            m.spot.push_back({ 0.0f, 0.04f, 0.46f, 12.0f });
        }
        // 6: Heavy Pistol / Path Blaster - compact angular Cybertronian sidearm
        {
            HoloMesh& m = wmeshes[6];
            HoloAddBox(m, 0.0f, 0.12f, 0.06f, 0.13f, 0.15f, 0.44f, 1);
            HoloAddBox(m, 0.0f, -0.20f, -0.20f, 0.10f, 0.24f, 0.13f, 1);
            m.spot.push_back({ 0.0f, 0.14f, 0.52f, 9.0f });
        }
        // 7: Repair Beam / Grenade Launcher - drum-fed Cybertronian emitter
        {
            HoloMesh& m = wmeshes[7];
            HoloAddBox(m, 0.0f, 0.08f, 0.0f, 0.16f, 0.16f, 0.54f, 1);
            HoloAddPrismY(m, 8, 0.0f, -0.06f, 0.14f, 0.24f, 0.24f, 0.14f, 0.0f);
            m.spot.push_back({ 0.0f, 0.08f, 0.58f, 11.0f });
        }
    }
    const int k = (wkind >= 0 && wkind < 8) ? wkind : 0;
    HoloMesh& m = wmeshes[k];
    const DWORD now = GetTickCount();
    if (!m.fromGame && (!m.retryAt || now - m.retryAt > 30000)) {
        const uint32_t curObjs = ObjCount();
        static uint32_t s_weapHoloTriedObjs[8] = {};
        const uint32_t objDiff = curObjs > s_weapHoloTriedObjs[k] ? (curObjs - s_weapHoloTriedObjs[k]) : (s_weapHoloTriedObjs[k] - curObjs);
        if (!m.retryAt || objDiff > 15000) {
            m.retryAt = now ? now : 1;
            s_weapHoloTriedObjs[k] = curObjs;
            static const char* const kWeapSkel[8][3] = {
                { "RB_AssaultRifleR_SKEL", "RB_BurstRifleR_SKEL", "RB_IonBlasterR_SKEL" },         // 0: Assault / Burst / Ion
                { "RB_RocketLauncherR_SKEL", "RB_BazookaR_SKEL", "WEP_RocketLauncherVH_SKEL" },    // 1: Rocket / Swindle Rockets
                { "RB_SniperRifleR_SKEL", "RB_RetroScopedPistolR_SKEL", nullptr },                 // 2: Sniper
                { "RB_ScatterblasterR_SKEL", "RB_EmpShotgunR_SKEL", nullptr },                     // 3: Shotgun / EMP
                { "RB_HeavyMGR_SKEL", "RB_ShockewaveGunR_SKEL", nullptr },                         // 4: Heavy MG
                { "RB_SawbladeR_SKEL", nullptr, nullptr },                                         // 5: Sawblade
                { "RB_HeavyPistolR_SKEL", "RB_SysCorruptorR_SKEL", "RB_RetroBlasterR_SKEL" },      // 6: Pistol
                { "RB_GrenadeLauncherR_SKEL", "RB_RepairBeamR_SKEL", "RB_RustCannonR_SKEL" },      // 7: Grenade / Repair
            };
            for (int i = 0; i < 3 && kWeapSkel[k][i]; i++) {
                HoloMesh loaded;
                if (LoadGameSkeletalMeshHolo(kWeapSkel[k][i], loaded)) { m = std::move(loaded); break; }
            }
        }
    }
    return m;
}

struct WeaponIconCache {
    std::string texName;
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    int minX = 0, minY = 0, maxX = 0, maxY = 0;
    bool tried = false, ok = false;
};

static const char* WeaponIconTexName(const wchar_t* lbl)
{
    if (!lbl) return "GameMessageIconAssaultRifle";
    wchar_t up[64] = {};
    for (int i = 0; i < 63 && lbl[i]; i++) up[i] = towupper(lbl[i]);
    // Bruticus Flamethrower & Empty Hand use crisp custom procedural icons inside RenderWeaponHoloArc.
    // Check both cases for Cyrillic since C-locale towupper does not uppercase Russian characters.
    if (wcsstr(up, L"FLAME") || wcsstr(lbl, L"\x0433\x043D\x0435\x043C") || wcsstr(lbl, L"\x0413\x041D\x0415\x041C") ||
        wcsstr(up, L"SWORD") || wcsstr(lbl, L"\x041C\x0435\x0447") || wcsstr(lbl, L"\x043C\x0435\x0447") || wcsstr(lbl, L"\x041C\x0415\x0427") ||
        wcsstr(up, L"EMPTY") || wcsstr(lbl, L"\x0443\x0441\x0442\x0430\x044F") || wcsstr(lbl, L"\x0423\x0421\x0422\x0410\x042F"))
        return nullptr;
    // Unified store-thumbnail weapon icons (ItemThumb* in UI_GFxStore_p.xxx; fallback to ItemWireframe* / GameMessageIcon*)
    if (wcsstr(up, L"RETRO") && wcsstr(up, L"BLASTER")) return "ItemThumbRetroBlaster";
    if (wcsstr(up, L"RETRO") && (wcsstr(up, L"SCOPED") || wcsstr(up, L"PISTOL"))) return "ItemThumbRetroScopedPistol";
    if (wcsstr(up, L"TORQUE")) return "ItemThumbRetroTorqueRifle";
    if (wcsstr(up, L"SHOCKWAVE") && wcsstr(up, L"GUN")) return "ItemThumbShockwaveGun";
    if (wcsstr(up, L"BURST") || wcsstr(up, L"PHOTON")) return "ItemThumbBurstRifle";
    if (wcsstr(up, L"ION") || wcsstr(up, L"BLASTER")) return "ItemThumbIonBlaster";
    if (wcsstr(up, L"BAZOOKA")) return "ItemThumbBazooka";
    if (wcsstr(up, L"ROCKET") || wcsstr(up, L"MISSILE") || wcsstr(up, L"THERMO") || wcsstr(up, L"MORTAR")) return "ItemThumbHomingRocket";
    if (wcsstr(up, L"SNIPER") || wcsstr(up, L"SCOPED") || wcsstr(up, L"NULL")) return "ItemThumbSniperRifle";
    if (wcsstr(up, L"SHOTGUN") || wcsstr(up, L"SCATTER") || wcsstr(up, L"EMP")) return "ItemThumbShotgun";
    if (wcsstr(up, L"HEAVY") && wcsstr(up, L"PISTOL")) return "ItemThumbHeavyPistol";
    if (wcsstr(up, L"PLANE") && (wcsstr(up, L"MG") || wcsstr(up, L"MACHINE"))) return "ItemThumbAssaultRifle";
    if (wcsstr(up, L"HEAVY") || wcsstr(up, L"MG") || wcsstr(up, L"X18") || wcsstr(up, L"SCRAP")) return "ItemThumbHeavyMG";
    if (wcsstr(up, L"SAW") || wcsstr(up, L"GEAR") || wcsstr(up, L"SHREDDER") || wcsstr(up, L"DISC")) return "ItemThumbSawBlade";
    if (wcsstr(up, L"PISTOL") || wcsstr(up, L"PATH")) return "ItemThumbHeavyPistol";
    if (wcsstr(up, L"CORRUPT") || wcsstr(up, L"DART")) return "ItemThumbSysCorruptor";
    if (wcsstr(up, L"GRENADE")) return "ItemThumbGrenadeLauncher";
    if (wcsstr(up, L"CLUSTER") || wcsstr(up, L"RIOT")) return "ItemThumbClusterCannon";
    if (wcsstr(up, L"CHAIN") || wcsstr(up, L"REPAIR") || wcsstr(up, L"HEAL")) return "ItemThumbChainBeam";
    if (wcsstr(up, L"DRAIN") || wcsstr(up, L"HARVEST")) return "ItemThumbDrainGun";
    if (wcsstr(up, L"SLOW") || wcsstr(up, L"SLIME") || wcsstr(up, L"RUST") || wcsstr(up, L"CORROS")) return "ItemThumbAoESlow";
    if (wcsstr(up, L"SHOCK") || wcsstr(up, L"WAVE")) return "ItemThumbShockwaveGun";
    return "ItemThumbAssaultRifle";
}

static const WeaponIconCache* GetWeaponGameIcon(const wchar_t* label)
{
    static std::vector<WeaponIconCache> cache;
    const char* name = WeaponIconTexName(label);
    if (!name) return nullptr;
    for (auto& e : cache) {
        if (e.texName == name) return e.ok ? &e : nullptr;
    }
    WeaponIconCache e;
    e.texName = name;
    e.tried = true;
    const char* loadedName = name;
    std::string fallbackName;
    uintptr_t tex = FindObject(name);
    if (!tex && strncmp(name, "ItemThumb", 9) == 0) {
        const char* suf = name + 9;
        fallbackName = std::string("ItemWireframe") + suf;
        tex = FindObject(fallbackName.c_str());
        if (!tex) {
            if (!strcmp(suf, "HomingRocket")) fallbackName = "GameMessageIconRocketLauncher";
            else if (!strcmp(suf, "ShockwaveGun")) fallbackName = "GameMessageIconShockwave";
            else fallbackName = std::string("GameMessageIcon") + suf;
            tex = FindObject(fallbackName.c_str());
        }
        if (tex) loadedName = fallbackName.c_str();
    } else if (!tex && strncmp(name, "ItemWireframe", 13) == 0) {
        fallbackName = std::string("ItemThumb") + (name + 13);
        tex = FindObject(fallbackName.c_str());
        if (tex) loadedName = fallbackName.c_str();
    }
    if (tex && GameTexturePixels(tex, e.px, e.w, e.h) && e.w > 0 && e.h > 0 && e.px.size() == (size_t)e.w * e.h) {
        size_t transCnt = 0;
        for (uint32_t c : e.px) if ((c >> 24) <= 20) ++transCnt;
        if (transCnt < e.px.size() / 10) {
            // Opaque RGB texture (e.g. ItemThumb on dark background): derive alpha from RGB luminance
            for (uint32_t& c : e.px) {
                uint32_t r = c & 0xFFu, g = (c >> 8) & 0xFFu, b = (c >> 16) & 0xFFu;
                uint32_t lum = std::max(r, std::max(g, b));
                uint32_t a = (lum > 24u) ? std::min(255u, (lum - 24u) * 255u / 231u) : 0u;
                c = (c & 0x00FFFFFFu) | (a << 24);
            }
        }
        int x0 = e.w, y0 = e.h, x1 = -1, y1 = -1;
        for (int y = 0; y < e.h; y++)
            for (int x = 0; x < e.w; x++)
                if ((e.px[y * e.w + x] >> 24) > 20) {
                    if (x < x0) x0 = x; if (x > x1) x1 = x;
                    if (y < y0) y0 = y; if (y > y1) y1 = y;
                }
        if (x1 >= x0 && y1 >= y0) {
            e.minX = x0; e.minY = y0; e.maxX = x1; e.maxY = y1;
            e.ok = true;
            Log("vr: weapon arc loaded game icon %s (%dx%d, crop %dx%d)", loadedName, e.w, e.h, x1 - x0 + 1, y1 - y0 + 1);
        }
    }
    cache.push_back(std::move(e));
    return cache.back().ok ? &cache.back() : nullptr;
}

static Chain g_weapArcChain;
static const UINT kArcW = 512, kArcH = 320;

// Render After-The-Fall style translucent holographic fan-arc: blue for Primary (type 1), yellow/amber for Heavy (type 2)
// Uses precomputed active-band pixel LUT (zero per-frame hypotf/atan2f) + 8-entry LRU pixel buffer cache!
static bool RenderWeaponHoloArc(const Wheel& w)
{
    static int lastCount = -1, lastHot = -99;
    static uint64_t lastHash = 0;
    static uint8_t lastT0 = 255, lastT1 = 255, lastT2 = 255, lastT3 = 255;
    const int n = std::max(1, std::min(w.count, 4));
    uint64_t lblHash = 14695981039346656037ULL;
    for (int i = 0; i < n; ++i) {
        for (const wchar_t* p = w.label[i]; *p; ++p) { lblHash ^= (uint64_t)*p; lblHash *= 1099511628211ULL; }
        lblHash ^= (uint64_t)w.item[i] * 1315423911ULL;
    }
    const bool needDraw = !g_weapArcChain.sc || w.count != lastCount || w.hot != lastHot ||
                          lblHash != lastHash || w.weaponType[0] != lastT0 || w.weaponType[1] != lastT1 ||
                          w.weaponType[2] != lastT2 || w.weaponType[3] != lastT3;
    if (!needDraw) return true;
    lastCount = w.count; lastHot = w.hot; lastHash = lblHash;
    lastT0 = w.weaponType[0]; lastT1 = w.weaponType[1]; lastT2 = w.weaponType[2]; lastT3 = w.weaponType[3];

    const int W = (int)kArcW, H = (int)kArcH;
    const float cx = W * 0.5f, cy = 266.0f;
    const float rIn = 114.0f, rOut = 232.0f;
    const float spanDeg = 148.0f, startDeg = -74.0f, gapDeg = 2.6f;
    const float sectorDeg = spanDeg / (float)n;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };

    struct ArcCache {
        int count, hot; uint8_t t0, t1; uint64_t hash; DWORD usedAt;
        std::vector<uint32_t> px;
    };
    static ArcCache s_arcCache[8];
    const DWORD nowMs = GetTickCount();
    const uint32_t* uploadPx = nullptr;
    int cacheHit = -1;
    for (int ci = 0; ci < 8; ++ci) {
        if (!s_arcCache[ci].px.empty() && s_arcCache[ci].count == w.count && s_arcCache[ci].hot == w.hot &&
            s_arcCache[ci].t0 == w.weaponType[0] && s_arcCache[ci].t1 == w.weaponType[1] && s_arcCache[ci].hash == lblHash) {
            s_arcCache[ci].usedAt = nowMs;
            cacheHit = ci;
            uploadPx = s_arcCache[ci].px.data();
            break;
        }
    }

    if (cacheHit < 0) {
        struct ArcLutPx { int idx; uint16_t x, y; float r, angDeg; };
        static std::vector<ArcLutPx> s_lut;
        if (s_lut.empty()) {
            s_lut.reserve(52000);
            for (int y = 0; y < H; y++) {
                const float dy = cy - (y + 0.5f);
                for (int x = 0; x < W; x++) {
                    const float dx = (x + 0.5f) - cx;
                    const float r = sqrtf(dx * dx + dy * dy);
                    if (r < rIn - 10.0f || r > rOut + 10.0f) continue;
                    const float angDeg = atan2f(dx, dy) * 57.2957795f;
                    if (angDeg >= startDeg - 6.0f && angDeg <= -startDeg + 6.0f) {
                        s_lut.push_back({ y * W + x, (uint16_t)x, (uint16_t)y, r, angDeg });
                    }
                }
            }
        }

        static std::vector<float> bR, bG, bB, bA;
        bR.assign((size_t)W * H, 0.0f); bG.assign((size_t)W * H, 0.0f);
        bB.assign((size_t)W * H, 0.0f); bA.assign((size_t)W * H, 0.0f);

        float secA0[4], secA1[4];
        for (int i = 0; i < n; ++i) {
            secA0[i] = startDeg + i * sectorDeg + (i > 0 ? gapDeg * 0.5f : 0.0f);
            secA1[i] = startDeg + (i + 1) * sectorDeg - (i + 1 < n ? gapDeg * 0.5f : 0.0f);
        }

        // 1) Translucent glass fan sectors + glowing neon rim (LUT pixels only, zero hypotf/atan2f!)
        for (const ArcLutPx& lp : s_lut) {
            const float r = lp.r, angDeg = lp.angDeg;
            const float radK = 0.01745329f * std::max(r, rIn);
            const float drIn = rIn - r, drOut = r - rOut;
            int bestI = -1;
            float bestSd = 1e9f;
            for (int i = 0; i < n; i++) {
                const float da0 = (secA0[i] - angDeg) * radK;
                const float da1 = (angDeg - secA1[i]) * radK;
                const float sd = std::max({ drIn, drOut, da0, da1 });
                if (sd < bestSd) { bestSd = sd; bestI = i; }
            }
            if (bestI >= 0 && bestSd < 10.0f) {
                const bool act = (bestI == w.hot);
                const bool heavy = WeaponIsHeavySlot(w.label[bestI], w.weaponType[bestI], bestI);
                const float cr = heavy ? 1.0f : 0.14f;
                const float cg = heavy ? 0.72f : 0.72f;
                const float cb = heavy ? 0.12f : 1.0f;
                const float lr = act ? (cr + (1.0f - cr) * 0.65f) : (heavy ? 1.0f : 0.42f);
                const float lg = act ? (cg + (1.0f - cg) * 0.65f) : (heavy ? 0.86f : 0.90f);
                const float lb = act ? (cb + (1.0f - cb) * 0.65f) : (heavy ? 0.30f : 1.0f);
                float R = 0, G = 0, B = 0, A = 0;
                if (bestSd < 0.0f) {
                    const float rf = clamp01((r - rIn) / (rOut - rIn));
                    const float edgeBoost = expf(bestSd / 14.0f) * (act ? 0.30f : 0.22f);
                    const float scan = (lp.y & 2) ? 0.90f : 1.0f;
                    const float fa = ((act ? 0.42f : 0.24f) + 0.16f * rf + edgeBoost) * scan;
                    R = cr * fa; G = cg * fa; B = cb * fa; A = fa;
                }
                const float rim = clamp01((act ? 2.8f : 2.1f) - fabsf(bestSd));
                const float glow = (act ? 0.65f : 0.38f) * expf(-fabsf(bestSd) / (act ? 4.8f : 3.6f));
                const float ba = clamp01(rim + glow * (1.0f - rim));
                R = std::min(1.0f, R + lr * ba); G = std::min(1.0f, G + lg * ba); B = std::min(1.0f, B + lb * ba);
                A = std::min(1.0f, A + ba * (1.0f - A));
                const int idx = lp.idx;
                bR[idx] = R; bG[idx] = G; bB[idx] = B; bA[idx] = A;
            }
        }

        // 2) Composite crisp in-game Teletraan/HUD weapon icons (or procedural Flamethrower / Empty Hand icons)
        const float rMid = 174.0f;
        for (int i = 0; i < n; i++) {
            const float midRad = (startDeg + (i + 0.5f) * sectorDeg) * 0.01745329f;
            const float icx = cx + rMid * sinf(midRad);
            const float icy = cy - rMid * cosf(midRad);
            const bool act = (i == w.hot);
            const float tilt = midRad * 0.50f;
            const float ct = cosf(tilt), st = sinf(tilt);
            const float gr = act ? 1.0f : 0.88f, gg = act ? 0.96f : 0.99f, gb = act ? 0.85f : 1.0f;
            const WeaponIconCache* ic = GetWeaponGameIcon(w.label[i]);
            if (!ic) {
                const bool isSword = (wcsstr(w.label[i], L"Sword") || wcsstr(w.label[i], L"SWORD") ||
                                      wcsstr(w.label[i], L"\x041C\x0435\x0447") || wcsstr(w.label[i], L"\x043C\x0435\x0447"));
                const float sc = (n <= 2 ? 1.15f : 0.92f) * (act ? 1.12f : 1.0f);
                const float radBox = 54.0f * sc;
                int x0 = std::max(0, (int)floorf(icx - radBox)), x1 = std::min(W - 1, (int)ceilf(icx + radBox));
                int y0 = std::max(0, (int)floorf(icy - radBox)), y1 = std::min(H - 1, (int)ceilf(icy + radBox));
                auto segDist = [](float px2, float py2, float ax, float ay, float bx, float by) {
                    float dx = bx - ax, dy = by - ay;
                    float l2 = dx * dx + dy * dy;
                    float t = l2 > 1e-5f ? std::max(0.0f, std::min(1.0f, ((px2 - ax) * dx + (py2 - ay) * dy) / l2)) : 0.0f;
                    float rx2 = px2 - (ax + dx * t), ry2 = py2 - (ay + dy * t);
                    return sqrtf(rx2 * rx2 + ry2 * ry2);
                };
                for (int y = y0; y <= y1; y++) {
                    for (int x = x0; x <= x1; x++) {
                        float lx = (x + 0.5f) - icx, ly = (y + 0.5f) - icy;
                        float rx = (lx * ct + ly * st) / sc;
                        float ry = (-lx * st + ly * ct) / sc;
                        float d = 1e9f;
                        if (isSword) {
                            float blade = segDist(rx, ry, -10.0f, 10.0f, 26.0f, -26.0f) - 4.2f;
                            float tip = segDist(rx, ry, 22.0f, -22.0f, 30.0f, -30.0f) - 2.4f;
                            float guard = segDist(rx, ry, -18.0f, 2.0f, -2.0f, 18.0f) - 2.6f;
                            float hilt = segDist(rx, ry, -24.0f, 24.0f, -11.0f, 11.0f) - 2.8f;
                            d = std::min({ blade, tip, guard, hilt });
                        } else {
                            float body = std::max(fabsf(rx + 18.0f) - 16.0f, fabsf(ry - 8.0f) - 7.0f);
                            float barrel = std::max(fabsf(rx + 1.0f) - 9.0f, fabsf(ry - 6.0f) - 4.0f);
                            float fl1 = segDist(rx, ry, 10.0f, 5.0f, 32.0f, -6.0f) - (7.5f - (rx - 10.0f) * 0.22f);
                            float fl2 = segDist(rx, ry, 12.0f, 6.0f, 28.0f, -18.0f) - (6.0f - (rx - 12.0f) * 0.20f);
                            float fl3 = segDist(rx, ry, 14.0f, 9.0f, 34.0f,  5.0f) - (5.5f - (rx - 14.0f) * 0.18f);
                            d = std::min({ body, barrel, fl1, fl2, fl3 });
                        }
                        float a = clamp01(1.4f - d * 0.65f);
                        if (a < 0.03f) continue;
                        float cr = 1.0f;
                        float cg = act ? 0.92f : 0.78f;
                        float cb = act ? 0.65f : 0.38f;
                        int idx = y * W + x;
                        bR[idx] = std::min(1.0f, bR[idx] * (1.0f - a) + cr * a);
                        bG[idx] = std::min(1.0f, bG[idx] * (1.0f - a) + cg * a);
                        bB[idx] = std::min(1.0f, bB[idx] * (1.0f - a) + cb * a);
                        bA[idx] = std::min(1.0f, bA[idx] + a * (1.0f - bA[idx]));
                    }
                }
                continue;
            }
            const float cw = (float)(ic->maxX - ic->minX + 1), ch = (float)(ic->maxY - ic->minY + 1);
            const float maxW = (n <= 2 ? 128.0f : 94.0f) * (act ? 1.12f : 1.0f);
            const float maxH = (n <= 2 ? 72.0f : 56.0f) * (act ? 1.12f : 1.0f);
            const float sc = std::min(maxW / cw, maxH / ch);
            const float dw = cw * sc, dh = ch * sc;
            const float radBox = 0.5f * sqrtf(dw * dw + dh * dh) + 3.0f;
            int x0 = std::max(0, (int)floorf(icx - radBox)), x1 = std::min(W - 1, (int)ceilf(icx + radBox));
            int y0 = std::max(0, (int)floorf(icy - radBox)), y1 = std::min(H - 1, (int)ceilf(icy + radBox));
            for (int y = y0; y <= y1; y++) {
                for (int x = x0; x <= x1; x++) {
                    float lx = (x + 0.5f) - icx, ly = (y + 0.5f) - icy;
                    float rx = lx * ct + ly * st;
                    float ry = -lx * st + ly * ct;
                    float u = rx / dw + 0.5f, v = ry / dh + 0.5f;
                    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) continue;
                    float sx = ic->minX + u * (cw - 1.0f), sy = ic->minY + v * (ch - 1.0f);
                    int ix0 = (int)floorf(sx), iy0 = (int)floorf(sy);
                    int ix1 = std::min(ic->w - 1, ix0 + 1), iy1 = std::min(ic->h - 1, iy0 + 1);
                    float fx = sx - ix0, fy = sy - iy0;
                    auto sampA = [&](int px2, int py2) { return (ic->px[py2 * ic->w + px2] >> 24) / 255.0f; };
                    float a = (sampA(ix0, iy0) * (1 - fx) + sampA(ix1, iy0) * fx) * (1 - fy) +
                              (sampA(ix0, iy1) * (1 - fx) + sampA(ix1, iy1) * fx) * fy;
                    if (a < 0.03f) continue;
                    float ia = clamp01(a * 1.15f);
                    int idx = y * W + x;
                    bR[idx] = std::min(1.0f, bR[idx] * (1.0f - ia) + gr * ia);
                    bG[idx] = std::min(1.0f, bG[idx] * (1.0f - ia) + gg * ia);
                    bB[idx] = std::min(1.0f, bB[idx] * (1.0f - ia) + gb * ia);
                    bA[idx] = std::min(1.0f, bA[idx] + ia * (1.0f - bA[idx]));
                }
            }
        }

        int slot = 0;
        for (int ci = 0; ci < 8; ++ci) {
            if (s_arcCache[ci].px.empty()) { slot = ci; break; }
            if (s_arcCache[ci].usedAt < s_arcCache[slot].usedAt) slot = ci;
        }
        ArcCache& dst = s_arcCache[slot];
        dst.count = w.count; dst.hot = w.hot;
        dst.t0 = w.weaponType[0]; dst.t1 = w.weaponType[1]; dst.hash = lblHash; dst.usedAt = nowMs;
        dst.px.resize((size_t)W * H);
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (int i = 0; i < W * H; i++) {
            uint32_t R = (uint32_t)(255.0f * clamp01(bR[i]));
            uint32_t G = (uint32_t)(255.0f * clamp01(bG[i]));
            uint32_t B = (uint32_t)(255.0f * clamp01(bB[i]));
            uint32_t A = (uint32_t)(255.0f * clamp01(bA[i]));
            dst.px[i] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
        }
        uploadPx = dst.px.data();
    }
    if (!g_weapArcChain.sc) {
        if (!CreateChain(g_weapArcChain, kArcW, kArcH)) return false;
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        for (auto& img : g_weapArcChain.images) imm->UpdateSubresource(img.texture, 0, nullptr, uploadPx, kArcW * 4, 0);
        imm->Release();
        for (size_t i = 0; i < g_weapArcChain.images.size(); i++) {
            uint32_t idx;
            XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
            XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO }; wi.timeout = XR_INFINITE_DURATION;
            XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            if (XR_SUCCEEDED(xrAcquireSwapchainImage(g_weapArcChain.sc, &ai, &idx))) {
                xrWaitSwapchainImage(g_weapArcChain.sc, &wi);
                xrReleaseSwapchainImage(g_weapArcChain.sc, &ri);
            }
        }
        return true;
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(xrAcquireSwapchainImage(g_weapArcChain.sc, &ai, &idx))) return false;
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO }; wi.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(xrWaitSwapchainImage(g_weapArcChain.sc, &wi)) && idx < g_weapArcChain.images.size()) {
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        if (imm) { imm->UpdateSubresource(g_weapArcChain.images[idx].texture, 0, nullptr, uploadPx, kArcW * 4, 0); imm->Release(); }
    }
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_weapArcChain.sc, &ri);
    return true;
}

// After-The-Fall style holographic arc weapon selector with crisp Teletraan/HUD weapon icons
static int BuildHoloWeaponSelector(const XrPosef& head, XrCompositionLayerQuad* out, int maxOut)
{
    (void)head;
    Wheel& w = g_wheel;
    if (!w.open || !g_cfg.holoWeaponSelect || w.count <= 0 || maxOut <= 0) return 0;
    const DWORD now = GetTickCount();
    const float openU = std::min((now - w.openedAt) / 130.0f, 1.0f);
    const float ease = 1.0f - (1.0f - openU) * (1.0f - openU) * (1.0f - openU);
    const float snapSec = w.hot >= 0 ? std::min((now - w.snapAt) / 1000.0f, 1.0f) : 1.0f;
    const float pop = w.hot >= 0 && snapSec < 0.12f ? (1.05f - 0.40f * snapSec) : 1.0f;

    if (!RenderWeaponHoloArc(w)) return 0;

    const XrVector3f fwd = QRot(w.orient, { 0, 0, -1 });
    const float arcW = 0.40f * (0.80f + 0.20f * ease) * pop;
    const float arcH = arcW * ((float)kArcH / (float)kArcW);
    XrCompositionLayerQuad& q = out[0];
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_weapArcChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kArcW, (int32_t)kArcH } };
    q.pose.orientation = w.orient;
    q.pose.position = {
        w.center.x + fwd.x * 0.025f + w.up.x * 0.068f,
        w.center.y + fwd.y * 0.025f + w.up.y * 0.068f,
        w.center.z + fwd.z * 0.025f + w.up.z * 0.068f
    };
    q.size = { arcW, arcH };
    return 1;
}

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
static int BuildFuseMarks(const XrPosef& head, XrTime time, XrCompositionLayerQuad (&marks)[2])
{
    if (!WeaponsRobotForm() || !CameraOwnsTurning() || CameraSceneOn() || CameraSpecialMove() ||
        UIMenuCapturesInput() || StoreInUse() || SettingsIsOpen() || WheelIsOpen()) return 0;
    int hand;
    float socket[3];
    if (!FuseVisual(hand, socket)) return 0;

    static Chain socketRing;
    static bool ringReady = MakeRingChain(socketRing, 1.0f, 0.70f, 0.20f);
    int count = 0;
    // Real 3D fuse mesh is carried directly in-world by fuse.cpp (zero fake 2D bomb sprite); only show subtle socket ring.
    if (ringReady) {
        XrCompositionLayerQuad& mark = marks[count++];
        mark = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        mark.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        mark.space = xr.localSpace;
        mark.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        mark.subImage.swapchain = socketRing.sc;
        mark.subImage.imageRect = {{0, 0}, {128, 128}};
        mark.pose = {head.orientation, {socket[0], socket[1], socket[2]}};
        const float sz = hand >= 0 ? 0.20f : 0.14f;
        mark.size = {sz, sz};
    }
    return count;
}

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
    if (g_techBroken || BodyIsBruticus() || BodyIsGrimlock() || WeaponsSwordDuel() || (!g_cfg.throwGesture && !desig) || !WeaponsRobotForm() || !CameraOwnsTurning() || CameraSceneOn() ||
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
    const bool holo3d = g_cfg.tech3DHolo != 0;
    // Belt pocket T.E.C.H. holograms & rings removed: Left-Hand Wrist Dock is the sole T.E.C.H. activation UI.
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
            if (holo3d) {
                const Chain* hc = RenderTechHolo3D(3, kTechDesignator, colour, head, at, tt, tt * (0.9f + 0.8f * e), 0.0f, e > 0.02f ? 0.3f + 0.7f * e : 1.0f, 0.55f + 0.45f * e, 0.0f);
                add(hc, (int)kHoloPx, at, ring * (0.68f + 0.18f * e), 0.0f);
                if (e > 0.02f) { g_desig.shown = at; g_desig.shownAt = t; }
            } else if (e > 0.02f) {
                add(TechIcon(kTechDesignator, colour), 128, at, ring * 0.75f * e, 0.0f);
                g_desig.shown = at;
                g_desig.shownAt = t;
            }
        }
        if (g_desig.backing) {
            float u = std::min((float)((t - g_desig.backAt) / 0.25), 1.0f);
            u = u * u * (3.0f - 2.0f * u);
            const XrVector3f p = lerp(g_desig.backFrom, DesignatorAt(head), u);
            if (holo3d) {
                const Chain* hc = RenderTechHolo3D(3, kTechDesignator, colour, head, p, tt, tt * 2.5f, 0.0f, 1.0f, 1.0f - 0.3f * u, 0.0f);
                add(hc, (int)kHoloPx, p, 0.09f - 0.05f * u, 0.0f);
            } else {
                add(TechIcon(kTechDesignator, colour), 128, p, 0.075f - 0.05f * u, 0.0f);
            }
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
            if (holo3d) {
                const Chain* hc = RenderTechHolo3D(3, kTechDesignator, colour, head, p, tt, tt * (DesignatorOn() ? 3.5f : 1.3f), 0.0f, 1.0f, 1.0f, DesignatorOn() ? 0.4f : 0.0f);
                add(hc, (int)kHoloPx, p, 0.095f, 0.0f);
            } else {
                add(TechIcon(kTechDesignator, colour), 128, p, 0.075f, 0.0f);
            }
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
            add(&g_techRing[1], 128, p, 0.11f * (1.0f + 0.16f * pulse), 0.0f);
            // Expanding holographic activation shock-ring every 0.55 s while armed
            const float wave = fmodf(a, 0.55f) / 0.55f;
            if (wave < 0.75f) add(&g_techRing[2], 128, p, 0.085f + 0.11f * wave, 0.0f);
            if (holo3d) {
                const float pop = a < 0.18f ? (1.32f - 1.55f * a) : (1.04f + 0.06f * pulse);
                const Chain* hc = RenderTechHolo3D(2, g_tech.kind, 2, head, p, tt, tt * 5.2f, 0.16f * sinf(a * 10.0f), 1.0f, 1.0f, pulse);
                add(hc, (int)kHoloPx, p, 0.095f * pop, 0.0f);
            } else {
                const auto look = TechLook(g_tech.held, g_tech.kind, 2);
                if (look.first == &g_techGame[g_tech.held & 1]) add(&g_techBack, 128, p, 0.11f, 0.0f);
                add(look.first, look.second, p, 0.075f * (a < 0.15f ? 1.3f - 2.0f * a : 1.0f), 0.0f);
            }
        } else {
            add(&g_techRing[0], 128, p, 0.10f, 0.0f);
            if (holo3d) {
                const float bob = 0.004f * sinf(tt * 3.0f);
                const XrVector3f hp = { p.x, p.y + bob, p.z };
                const float mat = u < 1.0f ? (0.4f + 0.6f * u) : 1.0f;
                const Chain* hc = RenderTechHolo3D(2, g_tech.kind, g_tech.held, head, hp, tt, tt * 1.5f, 0.0f, mat, 1.0f, 0.0f);
                add(hc, (int)kHoloPx, hp, 0.095f, 0.0f);
            } else {
                const auto look = TechLook(g_tech.held, g_tech.kind, g_tech.held);
                if (look.first == &g_techGame[g_tech.held & 1]) add(&g_techBack, 128, p, 0.10f, 0.0f);
                add(look.first, look.second, p, 0.075f, 0.0f);
            }
        }
    }
    // thrown: flying off the hand, spinning and falling (0.5 s), then gone in a flash with a white ring (0.4 s)
    if (g_tech.flyKind >= 0) {
        const float s = (float)(t - g_tech.flyAt), f = std::min(s, 0.5f);
        const XrVector3f p = { g_tech.flyFrom.x + g_tech.flyVel.x * f, g_tech.flyFrom.y + g_tech.flyVel.y * f - 4.9f * f * f,
                               g_tech.flyFrom.z + g_tech.flyVel.z * f };
        if (s < 0.5f) {
            if (holo3d) {
                const Chain* hc = RenderTechHolo3D(2, g_tech.flyKind, 2, head, p, tt, 11.0f * s, 7.0f * s, 1.0f, 1.0f, 0.85f);
                add(hc, (int)kHoloPx, p, 0.095f + 0.13f * s, 0.0f);
            } else {
                const auto look = TechLook(g_tech.flySlot, g_tech.flyKind, 2);
                add(look.first, look.second, p, 0.075f + 0.12f * s, 14.0f * s);
            }
        } else {
            const float u = std::min((s - 0.5f) / 0.4f, 1.0f);
            add(&g_techBurst[u < 0.35f ? 0 : u < 0.7f ? 1 : 2], 128, p, 0.25f + 0.45f * sqrtf(u), 0.0f);
            add(&g_techRing[2], 128, p, 0.15f + 1.1f * u, 0.0f);
            if (u < 0.2f) {
                if (holo3d) {
                    const Chain* hc = RenderTechHolo3D(2, g_tech.flyKind, 2, head, p, tt, 11.0f * s, 7.0f * s, 1.0f, 1.0f - 4.0f * u, 1.0f);
                    add(hc, (int)kHoloPx, p, 0.15f * (1.0f + 2.2f * u), 0.0f);
                } else {
                    const auto look = TechLook(g_tech.flySlot, g_tech.flyKind, 2);
                    add(look.first, look.second, p, 0.135f * (1.0f + 2.5f * u), 7.0f);
                }
            }
        }
    }
    return k;
}

static void SettingsOpen();   // forward declaration for WristDock

// ---- Batman Arkham Knight VR-style forearm holographic bar + 2nd OpenXR popup card ----
static Chain g_wristDockChain;
static Chain g_wristCardChain;
static struct WristDock {
    bool open = false;
    bool cardOpen = false;
    float openAnim = 0.0f;      // 0..1 smooth ~0.18 s fade/scale-in
    float cardAnim = 0.0f;      // 0..1 smooth ~0.14 s popup card fade/scale-in
    DWORD fireAt = 0, occSince = 0, dbgLogAt = 0;
    int hover = -1;             // active item index (0..count-1)
    int hoverAction = -1;       // WristAction (-1 = none)
    int cardAction = -1;        // WristAction shown on floating card (kept during close fade)
    int cardTechKind = 0;
    char cardTechId[96] = {};
    int lastFireAction = -1;
    bool tileWasTouch = false;
    bool trigWas = false;
    LARGE_INTEGER prevQpc = {};
} g_wrist;

// Shared cache of Teletraan-1 / HUD T.E.C.H. icons for both the forearm strip and popup card
static std::vector<uint32_t> g_wristIconPx[2];
static int g_wristIconS[2] = { 0, 0 };
static unsigned g_wristIconVer[2] = { 0, 0 };
static unsigned g_wristIconGen = 0;

static void RefreshWristIcons()
{
    for (int s = 0; s < 2; s++) {
        std::vector<uint32_t> tmp;
        int sz = 0;
        if (WeaponsEquipmentIcon(s, g_wristIconVer[s], tmp, sz)) {
            g_wristIconPx[s] = std::move(tmp);
            g_wristIconS[s] = sz;
            g_wristIconGen++;
        }
    }
}

static bool UploadRectChain(Chain& c, UINT W, UINT H, const std::vector<uint32_t>& px)
{
    if (!c.sc || c.width != W || c.height != H) {
        if (!CreateChain(c, W, H)) return false;
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        for (size_t i = 0; i < c.images.size(); i++) {
            uint32_t idx;
            XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
            XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO }; wi.timeout = XR_INFINITE_DURATION;
            XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            if (XR_SUCCEEDED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) {
                if (XR_SUCCEEDED(xrWaitSwapchainImage(c.sc, &wi)) && imm && idx < c.images.size()) {
                    imm->UpdateSubresource(c.images[idx].texture, 0, nullptr, px.data(), W * 4, 0);
                }
                xrReleaseSwapchainImage(c.sc, &ri);
            }
        }
        SafeRelease(imm);
        return true;
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(xrAcquireSwapchainImage(c.sc, &ai, &idx))) return false;
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO }; wi.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(xrWaitSwapchainImage(c.sc, &wi)) && idx < c.images.size()) {
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        if (imm) { imm->UpdateSubresource(c.images[idx].texture, 0, nullptr, px.data(), W * 4, 0); imm->Release(); }
    }
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(c.sc, &ri);
    return true;
}

static void SaveWristCompositeBmp(const char* path, int w, int h, const std::vector<uint32_t>& px, bool rgba)
{
    CreateDirectoryA("C:\\tmp_vr", nullptr);
    BITMAPFILEHEADER bfh = { 0x4D42, (DWORD)(sizeof(bfh) + sizeof(BITMAPINFOHEADER) + (size_t)w * h * 4), 0, 0, sizeof(bfh) + sizeof(BITMAPINFOHEADER) };
    BITMAPINFOHEADER bih = { sizeof(bih), w, -h, 1, 32, BI_RGB };
    std::vector<uint32_t> out((size_t)w * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint32_t c = px[(size_t)y * w + x];
            float a = ((c >> 24) & 255) / 255.0f;
            float r = (float)(rgba ? (c & 255) : ((c >> 16) & 255));
            float g = (float)((c >> 8) & 255);
            float b = (float)(rgba ? ((c >> 16) & 255) : (c & 255));
            int bg = (((x >> 4) ^ (y >> 4)) & 1) ? 30 : 42;
            uint32_t R = (uint32_t)std::min(255.0f, r + bg * (1.0f - a));
            uint32_t G = (uint32_t)std::min(255.0f, g + bg * (1.0f - a));
            uint32_t B = (uint32_t)std::min(255.0f, b + bg * (1.0f - a));
            out[(size_t)y * w + x] = B | (G << 8) | (R << 16) | (255u << 24);
        }
    }
    FILE* f = nullptr;
    fopen_s(&f, path, "wb");
    if (f) {
        fwrite(&bfh, sizeof bfh, 1, f);
        fwrite(&bih, sizeof bih, 1, f);
        fwrite(out.data(), out.size() * 4, 1, f);
        fclose(f);
        Log("vr: wrist dumped %s (%dx%d)", path, w, h);
    }
}

static bool DrawWristStrip(const WristStripDesc& desc)
{
    const int qx = desc.curX >= 0 ? (desc.curX & ~3) : -1;
    const int qy = desc.curY >= 0 ? (desc.curY & ~3) : -1;
    const int qFlash = (desc.flashIdx >= 0 && desc.flashU > 0.01f) ? (int)(desc.flashU * 10.0f) : 0;
    const int qAlpha = (int)(std::min(1.0f, std::max(0.0f, desc.alpha)) * 24.0f + 0.5f);

    uint32_t sig = 2166136261u;
    auto mix = [&](uint32_t v) { sig = (sig ^ v) * 16777619u; };
    mix((uint32_t)desc.count);
    for (int i = 0; i < desc.count; i++) {
        mix((uint32_t)desc.items[i].action);
        mix((uint32_t)desc.items[i].techKind);
        for (const char* p = desc.items[i].techId; *p; ++p) mix((uint8_t)*p);
    }
    mix((uint32_t)(desc.hoverIdx + 16));
    mix((uint32_t)(qx + 1024));
    mix((uint32_t)(qy + 1024));
    mix((uint32_t)(desc.flashIdx + 16));
    mix((uint32_t)qFlash);
    mix((uint32_t)qAlpha);
    mix((uint32_t)desc.english);
    mix(desc.techIconGen);

    static uint32_t s_lastSig = 0;
    const bool forceRedraw = g_wristForceRedraw.exchange(false, std::memory_order_relaxed);
    if (!forceRedraw && g_wristDumpStripReq.load(std::memory_order_relaxed) < 0 &&
        g_wristDockChain.sc && g_wristDockChain.width == kWristStripW && g_wristDockChain.height == kWristStripH && sig == s_lastSig)
        return true;

    static std::vector<uint32_t> px;
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!WristRenderStrip(px, rgba, desc, g_wristIconPx, g_wristIconS)) return false;
    int dumpTag = g_wristDumpStripReq.exchange(-1, std::memory_order_relaxed);
    if (dumpTag >= 0) {
        char path[128] = "";
        snprintf(path, sizeof path, "C:\\tmp_vr\\wrist_live_strip_%d.bmp", dumpTag);
        SaveWristCompositeBmp(path, (int)kWristStripW, (int)kWristStripH, px, rgba);
    }
    if (!UploadRectChain(g_wristDockChain, kWristStripW, kWristStripH, px)) return false;
    s_lastSig = sig;
    return true;
}

static bool DrawWristCard(const WristCardDesc& desc)
{
    const int qFlash = (desc.flashU > 0.01f) ? (int)(desc.flashU * 10.0f) : 0;
    const int qAlpha = (int)(std::min(1.0f, std::max(0.0f, desc.alpha)) * 24.0f + 0.5f);

    uint32_t sig = 2166136261u;
    auto mix = [&](uint32_t v) { sig = (sig ^ v) * 16777619u; };
    mix((uint32_t)desc.action);
    mix((uint32_t)desc.techKind);
    for (const char* p = desc.techId; *p; ++p) mix((uint8_t)*p);
    mix((uint32_t)qFlash);
    mix((uint32_t)qAlpha);
    mix((uint32_t)desc.english);
    mix(desc.techIconGen);

    static uint32_t s_lastSig = 0;
    if (g_wristDumpCardReq.load(std::memory_order_relaxed) < 0 &&
        g_wristCardChain.sc && g_wristCardChain.width == kWristCardW && g_wristCardChain.height == kWristCardH && sig == s_lastSig)
        return true;

    static std::vector<uint32_t> px;
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!WristRenderCard(px, rgba, desc, g_wristIconPx, g_wristIconS)) return false;
    int dumpTag = g_wristDumpCardReq.exchange(-1, std::memory_order_relaxed);
    if (dumpTag >= 0) {
        char path[128] = "";
        snprintf(path, sizeof path, "C:\\tmp_vr\\wrist_live_card_%d.bmp", dumpTag);
        SaveWristCompositeBmp(path, (int)kWristCardW, (int)kWristCardH, px, rgba);
    }
    if (!UploadRectChain(g_wristCardChain, kWristCardW, kWristCardH, px)) return false;
    s_lastSig = sig;
    return true;
}

static int BuildWristDock(const XrPosef& head, XrTime time, XrCompositionLayerQuad (&out)[2])
{
    const DWORD now = GetTickCount();
    float dt = 0.016f;
    {
        static LARGE_INTEGER s_freq = {};
        if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
        LARGE_INTEGER qNow;
        QueryPerformanceCounter(&qNow);
        if (g_wrist.prevQpc.QuadPart && s_freq.QuadPart) {
            dt = (float)(qNow.QuadPart - g_wrist.prevQpc.QuadPart) / (float)s_freq.QuadPart;
            if (dt < 0.001f) dt = 0.001f;
            if (dt > 0.05f) dt = 0.05f;
        }
        g_wrist.prevQpc = qNow;
    }

    static DWORD s_watchMissAt = 0, s_watchNearSince = 0, s_watchFarSince = 0;
    auto resetWatch = [&](bool immediate = false) {
        if (immediate) {
            s_watchMissAt = s_watchNearSince = s_watchFarSince = 0;
            if (g_wristEmptyRight.exchange(false)) Log("vr: wrist watch holster off (gun hand restored)");
            g_wrist.open = false;
            g_wrist.cardOpen = false;
            g_wrist.openAnim = 0.0f;
            g_wrist.cardAnim = 0.0f;
            g_wrist.occSince = 0;
        } else if (g_wristEmptyRight.load()) {
            if (!s_watchMissAt) s_watchMissAt = now ? now : 1;
            if (now - s_watchMissAt >= 180) {
                s_watchMissAt = 0;
                if (g_wristEmptyRight.exchange(false)) Log("vr: wrist watch holster off (gun hand restored)");
            }
        }
        g_wrist.hover = -1;
        g_wrist.hoverAction = -1;
        g_wrist.tileWasTouch = false;
        g_wristAimingDock.store(false, std::memory_order_relaxed);
    };

    const bool preview = g_wristPreview.load(std::memory_order_relaxed);
    if (g_wristDbgReset.exchange(false, std::memory_order_relaxed)) {
        resetWatch(true);
    }
    if ((!g_cfg.wristMenu && !preview) || BodyIsBruticus() || BodyIsGrimlock() || BodyNoVrMelee() ||
        WeaponsSwordDuel() || !WeaponsRobotForm() || !CameraOwnsTurning() || CameraSceneOn() ||
        CameraSpecialMove() || UIMenuCapturesInput() || StoreInUse() || SettingsIsOpen() || WheelIsOpen()) {
        if (WheelIsOpen() && PullHoldingProp(1)) {
            g_wrist.hover = -1;
            g_wrist.hoverAction = -1;
            g_wrist.tileWasTouch = false;
            g_wristAimingDock.store(false, std::memory_order_relaxed);
            return 0;
        }
        resetWatch(true);
        return 0;
    }

    const int leftIdx  = VRHandsSwapped() ? 1 : 0;   // physical LEFT hand (after ApplyHandSwap)
    const int rightIdx = 1 - leftIdx;                // physical RIGHT hand

    // Build dynamic holographic slot list: T.E.C.H. gadgets ONLY (no VR Settings or Servers on forearm!)
    const unsigned slots = WeaponsEquipmentSlots();
    WristSlotItem items[2] = {};
    int itemCount = 0;
    auto pushItem = [&](WristAction act, int slotIdx, int kind, const char* fallbackId) {
        if (itemCount >= 2) return;
        WristSlotItem it = {};
        it.action = act;
        it.techKind = kind;
        if (slotIdx >= 0) WeaponsEquipmentId(slotIdx, it.techId, sizeof it.techId);
        if (!it.techId[0] && fallbackId) strcpy_s(it.techId, fallbackId);
        items[itemCount++] = it;
    };
    if (slots & 1u) pushItem(kWristActTechOff, 0, WeaponsEquipmentKind(0), "");
    if (slots & 2u) pushItem(kWristActTechDef, 1, WeaponsEquipmentKind(1), "");
    if (preview && itemCount == 0) {
        pushItem(kWristActTechOff, -1, kTechDrone, "TnAbilitySpawnDrone");
        pushItem(kWristActTechDef, -1, kTechBarrier, "TnAbilityBarrier");
    }
    if (itemCount == 0) {
        resetWatch(true);
        return 0;
    }

    const float stepPx = 196.0f;
    const float midIdx = 0.5f * (float)(itemCount - 1);
    for (int i = 0; i < itemCount; i++) {
        items[i].cxPx = (float)kWristStripW * 0.5f + ((float)i - midIdx) * stepPx;
        items[i].cxM  = (items[i].cxPx / (float)kWristStripW - 0.5f) * kWristStripWorldW;
    }

    XrVector3f headUp = QRot(head.orientation, { 0.0f, 1.0f, 0.0f });
    XrVector3f hFwd   = QRot(head.orientation, { 0.0f, 0.0f, -1.0f });
    XrVector3f watchPos = {}, wR = {}, wU = {}, wN = {};
    XrQuaternionf watchOrient = { 0, 0, 0, 1 };
    bool wantOpen = false;
    int hov = -1;
    int curX = -1, curY = -1;
    bool rayHit = false;
    float lz = 1.0f, nearStripM = 1.0f, wDist = 0.0f, lookEff = 0.0f, faceDot = 0.0f;

    if (preview) {
        // Guaranteed front-of-eyes preview placement for MockXR inspection (still honours real campaign vs MP slots)
        XrVector3f hRight = QRot(head.orientation, { 1.0f, 0.0f, 0.0f });
        watchPos = {
            head.position.x + hFwd.x * 0.42f - headUp.x * 0.058f,
            head.position.y + hFwd.y * 0.42f - headUp.y * 0.058f,
            head.position.z + hFwd.z * 0.42f - headUp.z * 0.058f
        };
        XrVector3f toHead = { head.position.x - watchPos.x, head.position.y - watchPos.y, head.position.z - watchPos.z };
        wDist = sqrtf(toHead.x * toHead.x + toHead.y * toHead.y + toHead.z * toHead.z);
        wN = wDist > 1e-4f ? XrVector3f{ toHead.x / wDist, toHead.y / wDist, toHead.z / wDist } : XrVector3f{ 0, 0, 1 };
        wR = { hRight.x - wN.x * (hRight.x * wN.x + hRight.y * wN.y + hRight.z * wN.z),
               hRight.y - wN.y * (hRight.x * wN.x + hRight.y * wN.y + hRight.z * wN.z),
               hRight.z - wN.z * (hRight.x * wN.x + hRight.y * wN.y + hRight.z * wN.z) };
        float wrl = sqrtf(wR.x * wR.x + wR.y * wR.y + wR.z * wR.z);
        wR = wrl > 1e-4f ? XrVector3f{ wR.x / wrl, wR.y / wrl, wR.z / wrl } : XrVector3f{ 1, 0, 0 };
        wU = { wN.y * wR.z - wN.z * wR.y, wN.z * wR.x - wN.x * wR.z, wN.x * wR.y - wN.y * wR.x };
        watchOrient = BasisToQuat(wR, wU, wN);

        wantOpen = true;
        g_wrist.open = true;
        g_wrist.openAnim = 1.0f;
        int pHov = g_wristPreviewHover.load(std::memory_order_relaxed);
        hov = (pHov >= 0 && itemCount > 0) ? std::min(pHov, itemCount - 1) : -1;
        g_wrist.hover = hov;
        g_wrist.hoverAction = (hov >= 0) ? (int)items[hov].action : -1;
        if (hov >= 0) {
            g_wrist.cardAction = (int)items[hov].action;
            g_wrist.cardTechKind = items[hov].techKind;
            strcpy_s(g_wrist.cardTechId, items[hov].techId);
        }
        g_wrist.cardAnim = (hov >= 0) ? 1.0f : 0.0f;
        g_wrist.cardOpen = (hov >= 0);
        g_wristAimingDock.store(false, std::memory_order_relaxed);
    } else {
        XrPosef gFree = {}, gAct = {};
        if (!time || !xr.gripSpace[leftIdx] || !xr.aimSpace[rightIdx] ||
            !LocateSpace(xr.gripSpace[leftIdx], time, gFree) || !LocateSpace(xr.aimSpace[rightIdx], time, gAct)) {
            resetWatch();
            return 0;
        }
        // Align strip 0.00 deg dead-parallel to solved left robot forearm bone (elbow -> wrist)
        const float backSign = -1.0f;
        XrVector3f wAxis = {};
        bool haveForearm = false;
        {
            float axW[3] = {}, nW[3] = {}, axL[3] = {}, nL[3] = {};
            if (g_cfg.showBody > 0 && BodyWristWatchFrame(0, axW, nW) &&
                CameraWorldDirToVR(axW, axL) && CameraWorldDirToVR(nW, nL)) {
                wAxis = { axL[0], axL[1], axL[2] };
                wN    = { nL[0],  nL[1],  nL[2]  };
                float d = wN.x * wAxis.x + wN.y * wAxis.y + wN.z * wAxis.z;
                wN = { wN.x - wAxis.x * d, wN.y - wAxis.y * d, wN.z - wAxis.z * d };
                float nl = sqrtf(wN.x * wN.x + wN.y * wN.y + wN.z * wN.z);
                if (nl > 0.2f) {
                    wN = { wN.x / nl, wN.y / nl, wN.z / nl };
                    haveForearm = true;
                }
            }
        }
        if (!haveForearm) {
            const XrVector3f dorsalLocal = { backSign * 0.9578f, 0.2873f, 0.0f };
            wAxis = QRot(gFree.orientation, { 0.0f, 0.0f, -1.0f });
            wN    = QRot(gFree.orientation, dorsalLocal);
            float nl = sqrtf(wN.x * wN.x + wN.y * wN.y + wN.z * wN.z);
            if (nl > 1e-3f) wN = { wN.x / nl, wN.y / nl, wN.z / nl };
        }
        const float surfOff = haveForearm ? BodyWristSurfaceOffsetMeters(0) : 0.062f;
        watchPos = {
            gFree.position.x - wAxis.x * 0.085f + wN.x * surfOff,
            gFree.position.y - wAxis.y * 0.085f + wN.y * surfOff,
            gFree.position.z - wAxis.z * 0.085f + wN.z * surfOff
        };

        // Keep strip upright relative to headUp
        wR = wAxis;
        wU = { wN.y * wR.z - wN.z * wR.y, wN.z * wR.x - wN.x * wR.z, wN.x * wR.y - wN.y * wR.x };
        float wul = sqrtf(wU.x * wU.x + wU.y * wU.y + wU.z * wU.z);
        if (wul > 1e-4f) wU = { wU.x / wul, wU.y / wul, wU.z / wul };
        if (wU.x * headUp.x + wU.y * headUp.y + wU.z * headUp.z < 0.0f) {
            wR = { -wR.x, -wR.y, -wR.z };
            wU = { -wU.x, -wU.y, -wU.z };
        }
        watchOrient = BasisToQuat(wR, wU, wN);

        XrVector3f toHead = { head.position.x - watchPos.x, head.position.y - watchPos.y, head.position.z - watchPos.z };
        wDist = sqrtf(toHead.x * toHead.x + toHead.y * toHead.y + toHead.z * toHead.z);
        XrVector3f toHeadN = wDist > 1e-4f ? XrVector3f{ toHead.x / wDist, toHead.y / wDist, toHead.z / wDist } : XrVector3f{ 0, 0, 1 };
        float lookDot = -(toHeadN.x * hFwd.x + toHeadN.y * hFwd.y + toHeadN.z * hFwd.z);
        lookEff = lookDot;
        if (g_wrist.cardOpen) {
            XrVector3f cardApprox = { watchPos.x + wU.x * 0.082f, watchPos.y + wU.y * 0.082f, watchPos.z + wU.z * 0.082f };
            XrVector3f toCard = { head.position.x - cardApprox.x, head.position.y - cardApprox.y, head.position.z - cardApprox.z };
            float cDist = sqrtf(toCard.x * toCard.x + toCard.y * toCard.y + toCard.z * toCard.z);
            if (cDist > 1e-4f) {
                float lookCard = -((toCard.x * hFwd.x + toCard.y * hFwd.y + toCard.z * hFwd.z) / cDist);
                if (lookCard > lookEff) lookEff = lookCard;
            }
        }
        faceDot = wN.x * toHeadN.x + wN.y * toHeadN.y + wN.z * toHeadN.z;

        // Fingertip point & distance to active icon strip segment
        XrVector3f actFwd = QRot(gAct.orientation, { 0, 0, -1 });
        XrVector3f touchPt = { gAct.position.x + actFwd.x * 0.032f, gAct.position.y + actFwd.y * 0.032f, gAct.position.z + actFwd.z * 0.032f };
        XrVector3f dTouch = { touchPt.x - watchPos.x, touchPt.y - watchPos.y, touchPt.z - watchPos.z };
        float lx = dTouch.x * wR.x + dTouch.y * wR.y + dTouch.z * wR.z;
        float ly = dTouch.x * wU.x + dTouch.y * wU.y + dTouch.z * wU.z;
        lz       = dTouch.x * wN.x + dTouch.y * wN.y + dTouch.z * wN.z;

        const float minCx = items[0].cxM, maxCx = items[itemCount - 1].cxM;
        float lxClamp = std::max(minCx, std::min(maxCx, lx));
        float distTouch = sqrtf((lx - lxClamp) * (lx - lxClamp) + ly * ly + lz * lz);

        XrVector3f dHand = { gAct.position.x - watchPos.x, gAct.position.y - watchPos.y, gAct.position.z - watchPos.z };
        float hx = dHand.x * wR.x + dHand.y * wR.y + dHand.z * wR.z;
        float hy = dHand.x * wU.x + dHand.y * wU.y + dHand.z * wU.z;
        float hz = dHand.x * wN.x + dHand.y * wN.y + dHand.z * wN.z;
        float hxClamp = std::max(minCx, std::min(maxCx, hx));
        float distHand = sqrtf((hx - hxClamp) * (hx - hxClamp) + hy * hy + hz * hz);
        nearStripM = std::min(distTouch, distHand);

        // Short right-hand aim ray pre-test so aiming from up to ~0.55 m also holds strip open
        float rlx = 0.0f, rly = 0.0f;
        bool preRayHit = false;
        {
            float denom = actFwd.x * wN.x + actFwd.y * wN.y + actFwd.z * wN.z;
            if (denom < -0.15f) {
                XrVector3f toPlane = { watchPos.x - gAct.position.x, watchPos.y - gAct.position.y, watchPos.z - gAct.position.z };
                float tRay = (toPlane.x * wN.x + toPlane.y * wN.y + toPlane.z * wN.z) / denom;
                if (tRay > 0.02f && tRay < 0.55f) {
                    XrVector3f hitP = { gAct.position.x + actFwd.x * tRay, gAct.position.y + actFwd.y * tRay, gAct.position.z + actFwd.z * tRay };
                    XrVector3f hd = { hitP.x - watchPos.x, hitP.y - watchPos.y, hitP.z - watchPos.z };
                    rlx = hd.x * wR.x + hd.y * wR.y + hd.z * wR.z;
                    rly = hd.x * wU.x + hd.y * wU.y + hd.z * wU.z;
                    if (rlx >= minCx - 0.036f && rlx <= maxCx + 0.036f && fabsf(rly) < 0.042f)
                        preRayHit = true;
                }
            }
        }

        const bool wasVisible = g_wrist.open || g_wrist.openAnim > 0.15f;
        const bool engaged = wasVisible && (nearStripM <= 0.18f || g_wrist.hover >= 0 || preRayHit);
        const float minDist = wasVisible ? 0.12f : 0.15f;
        const float maxDist = wasVisible ? 0.88f : 0.72f;
        const float minLook = engaged ? 0.28f : (wasVisible ? 0.40f : 0.56f);
        const float minFace = engaged ? 0.26f : (wasVisible ? 0.34f : 0.50f);

        bool rawOk = (wDist >= minDist && wDist <= maxDist && lookEff >= minLook && faceDot >= minFace);

        // Occlusion guard (forearm / right hand blocking view between eyes and wrist)
        bool occludedNow = false;
        if (rawOk && wDist > 0.08f) {
            XrVector3f rayD = { -toHeadN.x, -toHeadN.y, -toHeadN.z };
            auto occluded = [&](const XrVector3f& p, float rad) -> bool {
                XrVector3f hp = { p.x - head.position.x, p.y - head.position.y, p.z - head.position.z };
                float t = hp.x * rayD.x + hp.y * rayD.y + hp.z * rayD.z;
                if (t <= 0.06f || t >= wDist - 0.05f) return false;
                float px = hp.x - rayD.x * t, py = hp.y - rayD.y * t, pz = hp.z - rayD.z * t;
                return (px * px + py * py + pz * pz) < (rad * rad);
            };
            XrVector3f armNear = { gFree.position.x - wAxis.x * 0.10f, gFree.position.y - wAxis.y * 0.10f, gFree.position.z - wAxis.z * 0.10f };
            XrVector3f armFar  = { gFree.position.x - wAxis.x * 0.20f, gFree.position.y - wAxis.y * 0.20f, gFree.position.z - wAxis.z * 0.20f };
            if (occluded(armNear, 0.056f) || occluded(armFar, 0.068f)) occludedNow = true;
            if (!occludedNow && nearStripM > 0.16f) {
                const XrVector3f occPts[3] = {
                    gAct.position,
                    { gAct.position.x + actFwd.x * 0.12f, gAct.position.y + actFwd.y * 0.12f, gAct.position.z + actFwd.z * 0.12f },
                    { gAct.position.x - actFwd.x * 0.12f, gAct.position.y - actFwd.y * 0.12f, gAct.position.z - actFwd.z * 0.12f }
                };
                for (const auto& p : occPts)
                    if (occluded(p, 0.095f)) { occludedNow = true; break; }
            }
        }
        if (occludedNow) {
            if (!wasVisible) rawOk = false;
            else {
                if (!g_wrist.occSince) g_wrist.occSince = now ? now : 1;
                if (now - g_wrist.occSince >= 120u) rawOk = false;
            }
        } else {
            g_wrist.occSince = 0;
        }

        wantOpen = rawOk;
        if (wantOpen != g_wrist.open) {
            g_wrist.open = wantOpen;
            Log("vr: wrist dock %s (items=%d, look=%.2f, face=%.2f, dist=%.2f)",
                wantOpen ? "opening" : "closing", itemCount, lookEff, faceDot, wDist);
        }

        // Smooth ~0.18 s fade & scale-in
        const float fadeStep = dt / 0.18f;
        if (wantOpen) g_wrist.openAnim = std::min(1.0f, g_wrist.openAnim + fadeStep);
        else          g_wrist.openAnim = std::max(0.0f, g_wrist.openAnim - fadeStep);

        // Two-stage hover + tap/trigger interaction (active once dock is visibly open)
        const bool interactive = wantOpen && g_wrist.openAnim >= 0.35f;
        if (interactive) {
            const float prevHoverCx = (g_wrist.hover >= 0 && g_wrist.hover < itemCount) ? items[g_wrist.hover].cxM : 1e9f;
            const float lzLo = (g_wrist.hover >= 0) ? -0.030f : 0.018f;
            const float lzHi = (g_wrist.hover >= 0) ? 0.105f : 0.095f;
            const float lyMax = (g_wrist.hover >= 0) ? 0.044f : 0.036f;
            auto pickNearestSlot = [&](float xLocal, float halfCell) -> int {
                int best = -1;
                float bestD = 1e9f;
                for (int i = 0; i < itemCount; i++) {
                    float d = fabsf(xLocal - items[i].cxM);
                    float eff = (i == g_wrist.hover) ? (d - 0.006f) : d;
                    if (d <= halfCell && eff < bestD) { bestD = eff; best = i; }
                }
                return best;
            };

            if (lz >= lzLo && lz <= lzHi && fabsf(ly) <= lyMax) {
                float halfCell = (g_wrist.hover >= 0) ? 0.033f : 0.027f;
                hov = pickNearestSlot(lx, halfCell);
                if (hov < 0 && g_wrist.hover >= 0 && fabsf(lx - prevHoverCx) <= 0.033f) hov = g_wrist.hover;
                if (lx >= minCx - 0.040f && lx <= maxCx + 0.040f) {
                    curX = (int)((lx / kWristStripWorldW + 0.5f) * (float)kWristStripW);
                    curY = (int)((0.5f - ly / kWristStripWorldH) * (float)kWristStripH);
                }
            }
            if (hov < 0 && preRayHit) {
                hov = pickNearestSlot(rlx, 0.030f);
                if (hov >= 0) {
                    rayHit = true;
                    curX = (int)((rlx / kWristStripWorldW + 0.5f) * (float)kWristStripW);
                    curY = (int)((0.5f - rly / kWristStripWorldH) * (float)kWristStripH);
                }
            }
        }

        // g_wristEmptyRight MUST only activate while wrist HUD is genuinely visible & active
        const bool allowHolster = interactive && !VRHandsSwapped() && !WeaponsHoldingFuse();
        if (!allowHolster) {
            s_watchNearSince = 0;
            if ((!wantOpen && g_wrist.openAnim < 0.20f) || VRHandsSwapped() || WeaponsHoldingFuse()) {
                s_watchFarSince = 0;
                if (g_wristEmptyRight.exchange(false))
                    Log("vr: wrist watch holster off (%s)", VRHandsSwapped() ? "swapped hands" : WeaponsHoldingFuse() ? "holding fuse" : "dock hidden");
            } else if (g_wristEmptyRight.load()) {
                if (!s_watchFarSince) s_watchFarSince = now ? now : 1;
                if (now - s_watchFarSince >= 180u) {
                    s_watchFarSince = 0;
                    if (g_wristEmptyRight.exchange(false)) Log("vr: wrist watch holster off (dock closing)");
                }
            }
        } else if (!g_wristEmptyRight.load()) {
            s_watchFarSince = 0;
            if (nearStripM < 0.185f || hov >= 0) {
                if (!s_watchNearSince) s_watchNearSince = now ? now : 1;
                if (now - s_watchNearSince >= 60u) {
                    g_wristEmptyRight.store(true);
                    s_watchNearSince = 0;
                    Log("vr: wrist watch holster on (gun hand empty, %.2f m from watch)", nearStripM);
                }
            } else {
                s_watchNearSince = 0;
            }
        } else {
            s_watchNearSince = 0;
            if (nearStripM > 0.24f && hov < 0) {
                if (!s_watchFarSince) s_watchFarSince = now ? now : 1;
                if (now - s_watchFarSince >= 180u) {
                    g_wristEmptyRight.store(false);
                    s_watchFarSince = 0;
                    Log("vr: wrist watch holster off (gun hand restored, %.2f m from watch)", nearStripM);
                }
            } else {
                s_watchFarSince = 0;
            }
        }

        // Hover state change -> light haptic + sci-fi hover sound
        if (hov != g_wrist.hover) {
            g_wrist.hover = hov;
            g_wrist.hoverAction = (hov >= 0) ? (int)items[hov].action : -1;
            if (hov >= 0) {
                g_wrist.cardAction = (int)items[hov].action;
                g_wrist.cardTechKind = items[hov].techKind;
                strcpy_s(g_wrist.cardTechId, items[hov].techId);
                VRHapticEx(rightIdx, 0.20f, 0.018f, 240.0f);
                VRHapticEx(leftIdx,  0.12f, 0.016f, 200.0f);
                VRSound(kSndWristHover);
                Log("vr: wrist hover -> slot %d (%s) lz=%.3f ray=%d",
                    hov, WristActionLogName(items[hov].action, items[hov].techKind), lz, rayHit ? 1 : 0);
            }
        } else if (hov >= 0) {
            g_wrist.hoverAction = (int)items[hov].action;
            g_wrist.cardAction = (int)items[hov].action;
            g_wrist.cardTechKind = items[hov].techKind;
            strcpy_s(g_wrist.cardTechId, items[hov].techId);
        }

        // Activation: finger push deeper (lz < 0.028 m) OR right trigger > 0.65 while hovering
        const bool wTrig = GetFloat(xr.trigger[rightIdx]) > 0.65f;
        const bool trigPress = (hov >= 0) && (wTrig && !g_wrist.trigWas);
        const float touchThresh = g_wrist.tileWasTouch ? 0.034f : 0.028f;
        const bool tileTouch = (hov >= 0 && !rayHit && lz > -0.030f && lz < touchThresh);
        const bool fingerPress = tileTouch && !g_wrist.tileWasTouch;
        g_wrist.trigWas = wTrig;
        g_wrist.tileWasTouch = tileTouch;

        if ((fingerPress || trigPress) && (!g_wrist.fireAt || now - g_wrist.fireAt > 450u)) {
            g_wrist.fireAt = now;
            const WristAction act = items[hov].action;
            g_wrist.lastFireAction = (int)act;
            if (act == kWristActTechOff && (slots & 1u)) {
                g_in.equipPulse = 10;
            } else if (act == kWristActTechDef && (slots & 2u)) {
                g_in.defPulse = 10;
            }
            // Crisp double haptic impulse + sci-fi activation sound
            VRHapticEx(rightIdx, 0.72f, 0.032f, 260.0f);
            VRHapticEx(leftIdx,  0.48f, 0.028f, 220.0f);
            g_wristPulse2Right.store(rightIdx, std::memory_order_relaxed);
            g_wristPulse2Left.store(leftIdx, std::memory_order_relaxed);
            g_wristPulse2At.store(now + 72u, std::memory_order_relaxed);
            VRSound(kSndWristActivate);
            Log("vr: wrist activate -> %s via %s (lz=%.3f)",
                WristActionLogName(act, items[hov].techKind), fingerPress ? "finger" : "trigger", lz);
        }

        g_wristAimingDock.store(hov >= 0 || (g_wrist.fireAt && now - g_wrist.fireAt < 250u), std::memory_order_relaxed);

        // Smooth popup card fade/scale (~0.14 s)
        const float cardStep = dt / 0.14f;
        if (interactive && hov >= 0) g_wrist.cardAnim = std::min(1.0f, g_wrist.cardAnim + cardStep);
        else                         g_wrist.cardAnim = std::max(0.0f, g_wrist.cardAnim - cardStep);
        g_wrist.cardOpen = (g_wrist.cardAnim > 0.001f && g_wrist.cardAction >= 0);

        if (g_wristDbgLog.load(std::memory_order_relaxed) && now - g_wrist.dbgLogAt >= 250u) {
            g_wrist.dbgLogAt = now;
            Log("wristdbg: open=%d anim=%.2f card=%.2f dist=%.2f look=%.2f face=%.2f lx=%.3f ly=%.3f lz=%.3f near=%.2f hov=%d emptyR=%d watch=(%.3f,%.3f,%.3f) wR=(%.2f,%.2f,%.2f) wN=(%.2f,%.2f,%.2f)",
                wantOpen ? 1 : 0, g_wrist.openAnim, g_wrist.cardAnim, wDist, lookEff, faceDot,
                lx, ly, lz, nearStripM, hov, g_wristEmptyRight.load() ? 1 : 0,
                watchPos.x, watchPos.y, watchPos.z, wR.x, wR.y, wR.z, wN.x, wN.y, wN.z);
        }

        if (g_wrist.openAnim <= 0.001f) {
            g_wrist.hover = -1;
            g_wrist.hoverAction = -1;
            g_wrist.cardAnim = 0.0f;
            g_wrist.cardOpen = false;
            g_wristAimingDock.store(false, std::memory_order_relaxed);
            return 0;
        }
    }

    RefreshWristIcons();
    const float flashElapsed = g_wrist.fireAt ? (float)(now - g_wrist.fireAt) : 9999.0f;
    const float flashU = (g_wrist.lastFireAction >= 0 && flashElapsed < 240.0f) ? (1.0f - flashElapsed / 240.0f) : 0.0f;
    int flashIdx = -1;
    if (flashU > 0.01f) {
        for (int i = 0; i < itemCount; i++) {
            if ((int)items[i].action == g_wrist.lastFireAction) { flashIdx = i; break; }
        }
    }

    const float openEase = g_wrist.openAnim * g_wrist.openAnim * (3.0f - 2.0f * g_wrist.openAnim);
    const float stripScale = 0.72f + 0.28f * openEase;

    WristStripDesc sDesc = {};
    sDesc.count = itemCount;
    for (int i = 0; i < itemCount; i++) sDesc.items[i] = items[i];
    sDesc.hoverIdx = hov;
    sDesc.curX = curX;
    sDesc.curY = curY;
    sDesc.flashIdx = flashIdx;
    sDesc.flashU = flashU;
    sDesc.alpha = openEase;
    sDesc.english = g_cfg.english;
    sDesc.techIconGen = g_wristIconGen;
    if (!DrawWristStrip(sDesc)) return 0;

    XrCompositionLayerQuad& q = out[0];
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_wristDockChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kWristStripW, (int32_t)kWristStripH } };
    q.pose.orientation = watchOrient;
    q.pose.position = watchPos;
    q.size = { kWristStripWorldW * stripScale, kWristStripWorldH * stripScale };

    int layerCount = 1;
    if (g_wrist.cardOpen && g_wrist.cardAction >= 0) {
        const float cardEase = g_wrist.cardAnim * g_wrist.cardAnim * (3.0f - 2.0f * g_wrist.cardAnim);
        const float cardAlpha = openEase * cardEase;
        if (cardAlpha > 0.01f) {
            float iconCxM = 0.0f;
            int cardTechKind = g_wrist.cardTechKind;
            const char* cardTechId = g_wrist.cardTechId;
            for (int i = 0; i < itemCount; i++) {
                if ((int)items[i].action == g_wrist.cardAction) {
                    iconCxM = items[i].cxM;
                    cardTechKind = items[i].techKind;
                    cardTechId = items[i].techId;
                    break;
                }
            }
            WristCardDesc cDesc = {};
            cDesc.action = (WristAction)g_wrist.cardAction;
            cDesc.techKind = cardTechKind;
            strcpy_s(cDesc.techId, cardTechId);
            cDesc.flashU = (g_wrist.lastFireAction == g_wrist.cardAction) ? flashU : 0.0f;
            cDesc.alpha = cardAlpha;
            cDesc.english = g_cfg.english;
            cDesc.techIconGen = g_wristIconGen;
            if (DrawWristCard(cDesc)) {
                XrVector3f iconPos = {
                    watchPos.x + wR.x * iconCxM,
                    watchPos.y + wR.y * iconCxM,
                    watchPos.z + wR.z * iconCxM
                };
                auto normV = [](XrVector3f v, XrVector3f fb) -> XrVector3f {
                    float l = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
                    return l > 1e-4f ? XrVector3f{ v.x / l, v.y / l, v.z / l } : fb;
                };
                auto crossV = [](XrVector3f a, XrVector3f b) -> XrVector3f {
                    return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
                };
                XrVector3f n0 = normV({ head.position.x - iconPos.x, head.position.y - iconPos.y, head.position.z - iconPos.z }, { 0, 0, 1 });
                XrVector3f r0 = normV(crossV(headUp, n0), { 1, 0, 0 });
                XrVector3f u0 = crossV(n0, r0);
                const float lift = 0.084f - 0.012f * (1.0f - cardEase);
                XrVector3f cardPos = {
                    iconPos.x + wN.x * 0.022f + u0.x * lift,
                    iconPos.y + wN.y * 0.022f + u0.y * lift,
                    iconPos.z + wN.z * 0.022f + u0.z * lift
                };
                XrVector3f cN = normV({ head.position.x - cardPos.x, head.position.y - cardPos.y, head.position.z - cardPos.z }, n0);
                XrVector3f cR = normV(crossV(headUp, cN), r0);
                XrVector3f cU = crossV(cN, cR);
                const float cardScale = 0.80f + 0.20f * cardEase;

                XrCompositionLayerQuad& qc = out[1];
                qc = { XR_TYPE_COMPOSITION_LAYER_QUAD };
                qc.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                qc.space = xr.localSpace;
                qc.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                qc.subImage.swapchain = g_wristCardChain.sc;
                qc.subImage.imageRect = { { 0, 0 }, { (int32_t)kWristCardW, (int32_t)kWristCardH } };
                qc.pose.orientation = BasisToQuat(cR, cU, cN);
                qc.pose.position = cardPos;
                qc.size = { kWristCardWorldW * cardScale, kWristCardWorldH * cardScale };
                layerCount = 2;
            }
        }
    }
    return layerCount;
}

// ---- Diegetic 3D Cybertronian Melee Cooldown Radial Arc (per-hand) + Ready Flash & Haptic Click ----
// Invisible when ready (zero HUD clutter). While a hand is on melee cooldown (physical contact strike,
// Final Sword Duel slash, Grimlock/T-Rex/native TnMeleeManager recovery, Bruticus stomp-kick / ground slam),
// floats a sleek 8.4 cm segmented radial recharge ring over the dorsal hand/wrist:
//   - Amber -> Gold clockwise sweep (0..100%) with sword/fist emblem inside
//   - Crimson warning flash if player swings again before cooldown expires
//   - Bright Energon Cyan expanding ring flash (220 ms) + crisp ready-tick haptic + subtle chime on ready!
static const UINT kMeleeArcS = 128;
static Chain g_meleeArcChain[2];
static struct {
    bool wasActive = false;
    DWORD flashAt = 0;
    DWORD dbgStart = 0;
    DWORD dbgDur = 0;
    bool  dbgEarly = false;
    int   lastStateKey = -1;
} g_meleeInd[2];
static DWORD g_meleeReadySndAt = 0;

void VRDebugMeleeCd(int hand, int durationMs)
{
    const int h = (hand == 0) ? 0 : 1;
    const DWORD now = GetTickCount();
    const bool early = durationMs < 0;
    const DWORD dur = (DWORD)(durationMs == 0 ? 0 : std::abs(durationMs));
    g_meleeInd[h].dbgStart = dur ? now : 0;
    g_meleeInd[h].dbgDur = dur;
    g_meleeInd[h].dbgEarly = early;
    Log("vr: debug melee cooldown hand %d = %u ms%s", h, (unsigned)dur, early ? " (early-swing warn)" : "");
}

static bool DrawMeleeCooldownArc(int hand, float prog01, bool readyFlash, float flashU, bool earlyWarn, bool isSword)
{
    if (!g_meleeArcChain[hand].sc && !CreateChain(g_meleeArcChain[hand], kMeleeArcS, kMeleeArcS)) return false;
    const int key = (readyFlash ? 10000 : 0) + (earlyWarn ? 5000 : 0) + (isSword ? 2500 : 0) +
                    (int)((readyFlash ? flashU : prog01) * 48.0f + 0.5f);
    if (key == g_meleeInd[hand].lastStateKey) return true;
    g_meleeInd[hand].lastStateKey = key;

    const UINT S = kMeleeArcS;
    std::vector<uint32_t> px((size_t)S * S, 0);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto cl01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
    // Already-premultiplied RGBA pack (OpenXR XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT)
    auto packPremul = [&](float r, float g, float b, float a) -> uint32_t {
        float aa = cl01(a);
        uint32_t R = (uint32_t)(cl01(r / 255.0f) * 255.0f);
        uint32_t G = (uint32_t)(cl01(g / 255.0f) * 255.0f);
        uint32_t B = (uint32_t)(cl01(b / 255.0f) * 255.0f);
        uint32_t A = (uint32_t)(aa * 255.0f);
        return (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
    };
    auto over = [&](float& r, float& g, float& b, float& a, float cr, float cg, float cb, float alpha) {
        float ca = cl01(alpha);
        if (ca <= 0.0001f) return;
        float inv = 1.0f - ca;
        r = cr * ca + r * inv;
        g = cg * ca + g * inv;
        b = cb * ca + b * inv;
        a = ca + a * inv;
    };
    auto addGlow = [&](float& r, float& g, float& b, float& a, float cr, float cg, float cb, float ga) {
        float g1 = cl01(ga);
        if (g1 <= 0.0001f) return;
        r = fminf(255.0f, r + cr * g1);
        g = fminf(255.0f, g + cg * g1);
        b = fminf(255.0f, b + cb * g1);
        a = cl01(a + g1 * (1.0f - a));
    };
    auto sdSeg = [&](float x, float y, float ax, float ay, float bx, float by, float rad) {
        float pax = x - ax, pay = y - ay, bax = bx - ax, bay = by - ay;
        float den = bax * bax + bay * bay;
        float h = den > 1e-6f ? cl01((pax * bax + pay * bay) / den) : 0.0f;
        float dx = pax - bax * h, dy = pay - bay * h;
        return sqrtf(dx * dx + dy * dy) - rad;
    };
    auto sdTaperSeg = [&](float x, float y, float ax, float ay, float bx, float by, float rA, float rB) {
        float pax = x - ax, pay = y - ay, bax = bx - ax, bay = by - ay;
        float den = bax * bax + bay * bay;
        float h = den > 1e-6f ? cl01((pax * bax + pay * bay) / den) : 0.0f;
        float dx = pax - bax * h, dy = pay - bay * h;
        return sqrtf(dx * dx + dy * dy) - (rA + (rB - rA) * h);
    };
    auto sdBox = [&](float x, float y, float cx, float cy, float hx, float hy, float rad) {
        float dx = fabsf(x - cx) - (hx - rad), dy = fabsf(y - cy) - (hy - rad);
        float qx = dx > 0 ? dx : 0.0f, qy = dy > 0 ? dy : 0.0f;
        return sqrtf(qx * qx + qy * qy) + fminf(fmaxf(dx, dy), 0.0f) - rad;
    };

    const float kTwoPi = 6.2831853f;
    const float kHalfPi = 1.5707963f;
    const float fillAng = cl01(prog01) * kTwoPi;
    // Punchy hold-then-fade envelope so the Ready Flash pops cleanly in peripheral VR vision
    const float fadeOut = readyFlash ? (flashU > 0.45f ? 1.0f : powf(cl01(flashU / 0.45f), 1.15f)) : 1.0f;

    // Active accent color: Blazing Energon Cyan on ready flash, Crimson on early-swing warning, Amber->Gold recharging
    float ar, ag, ab;
    if (readyFlash) {
        ar = 52.0f; ag = 248.0f; ab = 255.0f;
    } else if (earlyWarn) {
        ar = 255.0f; ag = 54.0f; ab = 42.0f;
    } else {
        ar = 255.0f;
        ag = 128.0f + 96.0f * cl01(prog01);
        ab = 36.0f  + 24.0f * cl01(prog01);
    }

    // Tip spark position on ring (clockwise from 12 o'clock)
    const float tipAng = -kHalfPi + fillAng;
    const float tipX = cosf(tipAng) * 0.695f, tipY = sinf(tipAng) * 0.695f;
    const float haloR = readyFlash ? (0.70f + (1.0f - flashU) * 0.27f) : 0.72f;

    for (UINT y = 0; y < S; y++) {
        const float v = ((float)y + 0.5f) / (float)S * 2.0f - 1.0f;
        for (UINT x = 0; x < S; x++) {
            const float u = ((float)x + 0.5f) / (float)S * 2.0f - 1.0f;
            const float dist = sqrtf(u * u + v * v);
            if (dist > 0.99f) continue;

            // Clockwise angle [0 .. 2pi) starting from 12 o'clock (u=0, v=-1)
            float ang = atan2f(v, u) + kHalfPi;
            if (ang < 0.0f) ang += kTwoPi;

            float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;

            // 1) Sleek dark tactical Cybertronian glass backing inside the ring + thin inner tech bezel
            float dInner = dist - 0.575f;
            float bgCov = cl01((0.018f - dInner) / 0.036f);
            if (bgCov > 0.0f) {
                over(r, g, b, a, 10.0f, 20.0f, 34.0f, bgCov * (readyFlash ? 0.52f * fadeOut : 0.68f));
            }
            float dBezel = fabsf(dist - 0.555f) - 0.010f;
            float bezCov = cl01((0.014f - dBezel) / 0.028f);
            if (bezCov > 0.0f) {
                over(r, g, b, a, ar * 0.55f + 50.0f, ag * 0.55f + 60.0f, ab * 0.55f + 75.0f,
                     bezCov * (readyFlash ? 0.78f * fadeOut : 0.36f));
            }

            // 2) 12-segment Cybertronian radial gauge track (r in [0.61 .. 0.78])
            float dRing = fabsf(dist - 0.695f) - 0.082f;
            float ringCov = cl01((0.018f - dRing) / 0.036f);
            float segPhase = fmodf(ang, kTwoPi / 12.0f);
            float notchDist = fminf(segPhase, (kTwoPi / 12.0f) - segPhase) * dist;
            float notchMask = cl01((notchDist - 0.011f) / 0.015f);

            if (ringCov > 0.0f) {
                if (!readyFlash) {
                    float trkCov = ringCov * (0.28f + 0.72f * notchMask);
                    over(r, g, b, a, 32.0f, 58.0f, 84.0f, trkCov * 0.52f);
                }
                bool inArc = readyFlash || (ang <= fillAng);
                float arcEdge = readyFlash ? 1.0f : cl01((fillAng - ang) * dist / 0.022f);
                if (inArc && arcEdge > 0.0f) {
                    float fCov = ringCov * arcEdge * (readyFlash ? (0.72f + 0.28f * notchMask) : (0.35f + 0.65f * notchMask));
                    float core = cl01(1.0f - fabsf(dist - 0.695f) / 0.062f);
                    float cr = ar + (255.0f - ar) * (core * (readyFlash ? 0.62f : 0.30f));
                    float cg = ag + (255.0f - ag) * (core * (readyFlash ? 0.62f : 0.30f));
                    float cb = ab + (255.0f - ab) * (core * (readyFlash ? 0.62f : 0.30f));
                    over(r, g, b, a, cr, cg, cb, fCov * (readyFlash ? 0.99f * fadeOut : (earlyWarn ? 0.96f : 0.94f)));
                }
            }

            // 3) Soft additive outer bloom around filled arc / expanding cyan shock-halo on Ready Flash
            if (readyFlash) {
                float dHalo = fabsf(dist - haloR) - 0.024f;
                if (dHalo < 0.11f) {
                    float hCov = cl01((0.020f - dHalo) / 0.040f) + expf(-fmaxf(dHalo, 0.0f) * 24.0f) * 0.68f;
                    addGlow(r, g, b, a, 125.0f, 252.0f, 255.0f, cl01(hCov) * fadeOut * 0.92f);
                }
            } else if (dRing > 0.0f && dRing < 0.12f && ang <= fillAng + 0.12f) {
                float bloom = expf(-dRing * 22.0f) * (earlyWarn ? 0.58f : 0.34f);
                addGlow(r, g, b, a, ar, ag, ab, bloom);
            }

            // 4) Pure additive white-gold plasma spark at leading sweep edge (zero grey halo!)
            if (!readyFlash && prog01 > 0.02f && prog01 < 0.99f) {
                float dTip = hypotf(u - tipX, v - tipY);
                if (dTip < 0.17f) {
                    float spark = expf(-dTip * 18.0f);
                    addGlow(r, g, b, a, 255.0f, 252.0f, 232.0f, spark * 0.95f);
                }
            }

            // 5) Center SDF Cybertronian Energon Sword or Sculpted Knuckle-Fist Emblem
            float dEmb = 10.0f;
            float dCut = 10.0f;
            if (isSword) {
                dEmb = sdTaperSeg(u, v, -0.14f, 0.14f, 0.35f, -0.35f, 0.068f, 0.016f);       // tapered energon blade
                dEmb = fminf(dEmb, sdSeg(u, v, -0.27f, 0.01f, -0.01f, 0.27f, 0.036f));        // angled crossguard
                dEmb = fminf(dEmb, sdSeg(u, v, -0.16f, 0.16f, -0.33f, 0.33f, 0.038f));        // hilt + pommel
            } else {
                // Sculpted robotic gauntlet fist: 4 curled knuckles + palm + wrapped thumb + cuff + impact sparks
                dEmb = sdBox(u, v, 0.01f, 0.06f, 0.20f, 0.12f, 0.055f);                       // palm core
                for (int k = 0; k < 4; ++k) {
                    float kx = -0.145f + k * 0.098f;
                    float ky = -0.065f + (k == 0 || k == 3 ? 0.022f : 0.0f);
                    dEmb = fminf(dEmb, sdSeg(u, v, kx, ky - 0.045f, kx, ky + 0.055f, 0.044f));
                }
                dEmb = fminf(dEmb, sdSeg(u, v, -0.21f, 0.07f, -0.04f, 0.135f, 0.045f));       // thumb lock
                dEmb = fminf(dEmb, sdBox(u, v, 0.01f, 0.255f, 0.145f, 0.052f, 0.024f));       // wrist cuff
                // Impact shock-rays above knuckles
                dEmb = fminf(dEmb, sdSeg(u, v, -0.22f, -0.22f, -0.33f, -0.33f, 0.024f));
                dEmb = fminf(dEmb, sdSeg(u, v,  0.22f, -0.22f,  0.33f, -0.33f, 0.024f));
                dEmb = fminf(dEmb, sdSeg(u, v,  0.00f, -0.24f,  0.00f, -0.38f, 0.026f));
                // Crisp dark knuckle separation grooves for instant readability
                dCut = sdSeg(u, v, -0.096f, -0.12f, -0.096f, -0.01f, 0.011f);
                dCut = fminf(dCut, sdSeg(u, v,  0.002f, -0.13f,  0.002f, -0.01f, 0.011f));
                dCut = fminf(dCut, sdSeg(u, v,  0.100f, -0.12f,  0.100f, -0.01f, 0.011f));
                dCut = fminf(dCut, sdSeg(u, v, -0.15f,  0.185f,  0.16f,  0.185f, 0.013f));    // palm/cuff split
            }
            float embCov = cl01((0.018f - dEmb) / 0.034f);
            float cutMask = isSword ? 1.0f : cl01((dCut + 0.004f) / 0.018f);
            embCov *= (0.28f + 0.72f * cutMask);
            if (embCov > 0.0f) {
                float bright = readyFlash ? 1.0f : (earlyWarn ? 1.0f : (0.72f + 0.28f * cl01(prog01)));
                float er = (readyFlash ? 235.0f : fminf(255.0f, ar * 0.80f + 68.0f)) * bright;
                float eg = (readyFlash ? 255.0f : fminf(255.0f, ag * 0.80f + 68.0f)) * bright;
                float eb = (readyFlash ? 255.0f : fminf(255.0f, ab * 0.80f + 68.0f)) * bright;
                over(r, g, b, a, er, eg, eb, embCov * (readyFlash ? 0.99f * fadeOut : 0.94f));
            }

            if (a > 0.006f) px[(size_t)y * S + x] = packPremul(r, g, b, a);
        }
    }
    return UploadRectChain(g_meleeArcChain[hand], S, S, px);
}

static int BuildMeleeCooldownArcs(const XrPosef& head, XrTime time, XrCompositionLayerQuad (&out)[2])
{
    if (!g_cfg.meleeIndicator || CameraSceneOn() || WheelIsOpen() || WeaponsVehicleForm()) return 0;
    const DWORD now = GetTickCount();
    const bool isBrut = BodyIsBruticus();
    const bool isGrim = BodyIsGrimlock();
    const bool isDuel = WeaponsSwordDuel();
    int emitted = 0;

    for (int h = 0; h < 2; h++) {
        bool active = false;
        bool earlyWarn = false;
        float bestProg = 1.0f;

        // 1) Physical per-hand contact strike cooldown (pull.cpp)
        float pProg = 1.0f;
        bool pEarly = false;
        if (PullMeleeCooldown(h, pProg, pEarly)) {
            active = true;
            bestProg = std::min(bestProg, pProg);
            if (pEarly) earlyWarn = true;
        }

        // 2) Left-wrist Bruticus/Grimlock kick cooldown; right-hand sword duel / native TnMeleeManager recovery
        if (h == 0 && !WeaponsVehicleForm() && (isBrut || (isGrim && !WeaponsTRexForm()))) {
            DWORD kAt = g_kickAt.load(std::memory_order_relaxed);
            DWORD kCd = g_kickCdMs.load(std::memory_order_relaxed);
            if (kAt && kCd && now - kAt < kCd) {
                active = true;
                bestProg = std::min(bestProg, (float)(now - kAt) / (float)kCd);
                DWORD ke = g_kickEarlyAt.load(std::memory_order_relaxed);
                if (ke && now - ke < 240) earlyWarn = true;
            }
        }
        if (h == 1) {
            if (isDuel && g_in.meleeAt && now - g_in.meleeAt < 800) {
                active = true;
                bestProg = std::min(bestProg, (float)(now - g_in.meleeAt) / 800.0f);
                DWORD ea = g_duelEarlyAt.load(std::memory_order_relaxed);
                if (ea && now - ea < 190) earlyWarn = true;
            }
            float natProg = 1.0f;
            if (BodyNativeMeleeBusy(natProg)) {
                active = true;
                bestProg = std::min(bestProg, natProg);
            }
        }

        // 3) Debug verification override (meleecd <hand> <ms>)
        if (g_meleeInd[h].dbgStart && g_meleeInd[h].dbgDur) {
            DWORD el = now - g_meleeInd[h].dbgStart;
            if (el < g_meleeInd[h].dbgDur) {
                active = true;
                bestProg = std::min(bestProg, (float)el / (float)g_meleeInd[h].dbgDur);
                if (g_meleeInd[h].dbgEarly) earlyWarn = true;
            } else {
                g_meleeInd[h].dbgStart = 0;
                g_meleeInd[h].dbgDur = 0;
                g_meleeInd[h].dbgEarly = false;
            }
        }

        // Detect exact cooldown -> READY transition: trigger Cyan Ready Flash + haptic tick + subtle chime!
        if (g_meleeInd[h].wasActive && !active) {
            g_meleeInd[h].flashAt = now ? now : 1;
            VRHaptic(h, 0.24f, 0.026f);
            if (now - g_meleeReadySndAt > 150) {
                g_meleeReadySndAt = now;
                VRSound(kSndMeleeReady);
            }
        }
        g_meleeInd[h].wasActive = active;

        const bool inFlash = !active && g_meleeInd[h].flashAt && (now - g_meleeInd[h].flashAt < 280);
        if (!active && !inFlash) continue;

        XrPosef hp = {};
        if (!xr.aimSpace[h] || !LocateSpace(xr.aimSpace[h], time, hp)) continue;

        const float flashU = inFlash ? (1.0f - (float)(now - g_meleeInd[h].flashAt) / 280.0f) : 0.0f;
        const bool isSword = (h == 1) && (isDuel || (isGrim && !WeaponsVehicleForm() && !WeaponsTRexForm()));
        if (!DrawMeleeCooldownArc(h, bestProg, inFlash, flashU, earlyWarn, isSword)) continue;

        // Float cleanly 5.5 cm above the dorsal wrist/hand, slightly outward so it never blocks sights or wristwatch
        const XrVector3f upH  = QRot(hp.orientation, { 0, 1, 0 });
        const XrVector3f latH = QRot(hp.orientation, { h ? 1.0f : -1.0f, 0, 0 });
        const XrVector3f bckH = QRot(hp.orientation, { 0, 0, 1 });
        XrVector3f pos = {
            hp.position.x + upH.x * 0.058f + latH.x * 0.022f + bckH.x * 0.020f,
            hp.position.y + upH.y * 0.058f + latH.y * 0.022f + bckH.y * 0.020f,
            hp.position.z + upH.z * 0.058f + latH.z * 0.022f + bckH.z * 0.020f
        };
        // Billboard cleanly toward the eyes
        XrVector3f toH = { head.position.x - pos.x, head.position.y - pos.y, head.position.z - pos.z };
        float toL = sqrtf(toH.x * toH.x + toH.y * toH.y + toH.z * toH.z);
        if (toL < 0.06f) continue;
        toH = { toH.x / toL, toH.y / toL, toH.z / toL };
        XrVector3f hUp = QRot(head.orientation, { 0, 1, 0 });
        XrVector3f right = { hUp.y * toH.z - hUp.z * toH.y, hUp.z * toH.x - hUp.x * toH.z, hUp.x * toH.y - hUp.y * toH.x };
        float rL = sqrtf(right.x * right.x + right.y * right.y + right.z * right.z);
        if (rL < 1e-4f) continue;
        right = { right.x / rL, right.y / rL, right.z / rL };
        XrVector3f up = { toH.y * right.z - toH.z * right.y, toH.z * right.x - toH.x * right.z, toH.x * right.y - toH.y * right.x };

        const float sz = inFlash ? (0.084f + (1.0f - flashU) * 0.018f) : (earlyWarn ? 0.092f : 0.084f);
        XrCompositionLayerQuad& q = out[emitted++];
        q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        q.space = xr.localSpace;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = g_meleeArcChain[h].sc;
        q.subImage.imageRect = { { 0, 0 }, { (int32_t)kMeleeArcS, (int32_t)kMeleeArcS } };
        q.pose.orientation = BasisToQuat(right, up, toH);
        q.pose.position = pos;
        q.size = { sz, sz };
    }
    return emitted;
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

static bool MakeGrabHintChain(int kind)
{
    if (kind < 1 || kind > 3) return false;
    Chain& c = g_grabHintChains[kind];
    if (c.sc) return true;
    const UINT S = 64;
    if (!CreateChain(c, S, S)) return false;
    std::vector<uint32_t> px(S * S, 0);
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };

    float cr = 0.2f, cg = 0.9f, cb = 1.0f;
    if (kind == kHintBreakRip)       { cr = 1.00f; cg = 0.62f; cb = 0.14f; } // Amber fracture chevron
    else if (kind == kHintGrabProp)  { cr = 0.22f; cg = 0.92f; cb = 1.00f; } // Cyan diamond
    else if (kind == kHintGrabEnemy) { cr = 1.00f; cg = 0.28f; cb = 0.20f; } // Crimson-orange corners
    else if (kind == kHintClimb)     { cr = 0.56f; cg = 0.86f; cb = 1.00f; } // Ice-blue ledge bracket

    for (UINT y = 0; y < S; ++y) {
        for (UINT x = 0; x < S; ++x) {
            float u = (x + 0.5f - S * 0.5f) / (S * 0.5f);
            float v = (y + 0.5f - S * 0.5f) / (S * 0.5f);
            float ax = fabsf(u), ay = fabsf(v);
            float shapeD = 1e9f;
            if (kind == kHintBreakRip) {
                // Hollow hexagon outline + fracture X cracks at center
                float hexD = fabsf(fmaxf(ax * 0.866025f + ay * 0.5f, ay) - 0.72f);
                float cross1 = fabsf(u - v) * 0.707f, cross2 = fabsf(u + v) * 0.707f;
                float cracks = (fmaxf(ax, ay) < 0.42f) ? fminf(cross1, cross2) : 1e9f;
                shapeD = fminf(hexD, cracks);
            } else if (kind == kHintGrabProp) {
                // Hollow diamond + central grip bead
                float diamD = fabsf((ax + ay) * 0.707f - 0.54f);
                float beadD = sqrtf(u * u + v * v) - 0.14f;
                shapeD = fminf(diamD, fmaxf(beadD, 0.0f));
            } else if (kind == kHintGrabEnemy) {
                // Corner lock brackets + inner reticle ring
                float boxD = fabsf(fmaxf(ax, ay) - 0.72f);
                bool cornerZone = (ax > 0.36f && ay > 0.36f);
                float ringD = fabsf(sqrtf(u * u + v * v) - 0.26f);
                shapeD = fminf(cornerZone ? boxD : 1e9f, ringD);
            } else {
                // Climb ledge clamp bracket: horizontal top rail + side downward hooks
                float bar = (ax <= 0.68f) ? fabsf(v + 0.42f) : 1e9f;
                float legs = (v >= -0.42f && v <= 0.32f) ? fabsf(ax - 0.68f) : 1e9f;
                float chev = (ax <= 0.38f) ? fabsf(v - (0.05f + ax * 0.8f)) : 1e9f;
                shapeD = fminf(fminf(bar, legs), chev);
            }
            float stroke = clamp01((0.095f - shapeD) / 0.045f);
            float halo = clamp01((0.175f - shapeD) / 0.08f) * 0.45f;
            float a = fmaxf(stroke * 0.92f, halo);
            if (a <= 0.01f) continue;
            float mul = stroke * 0.92f;
            uint32_t R = (uint32_t)(255.0f * cr * mul);
            uint32_t G = (uint32_t)(255.0f * cg * mul);
            uint32_t B = (uint32_t)(255.0f * cb * mul);
            px[y * S + x] = (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | ((uint32_t)(255.0f * a) << 24);
        }
    }
    return UploadChain(c, S, px);
}

static int BuildGrabHints(const XrPosef& head, XrCompositionLayerQuad (&out)[2])
{
    if (!g_cfg.pullMark) return 0;
    DWORD now = GetTickCount();
    bool act[2] = {};
    int kind[2] = {};
    XrVector3f at[2] = {};
    float rad[2] = { 0.05f, 0.05f };
    {
        std::lock_guard<std::mutex> lock(g_grabHintMutex);
        for (int h = 0; h < 2; ++h) {
            const auto& g = g_grabHints[h];
            if (g.active && g.kind >= 1 && g.kind <= 3 && now - g.tick < 260u) {
                act[h] = true;
                kind[h] = g.kind;
                at[h] = g.at;
                rad[h] = g.radius;
            }
        }
    }
    // Deduplicate identical/same-target enemy grab markers across both hands (show at most 1 clean red reticle)
    if (act[0] && act[1]) {
        const float dx = at[0].x - at[1].x, dy = at[0].y - at[1].y, dz = at[0].z - at[1].z;
        const bool sameEnemy = (kind[0] == 2 && kind[1] == 2);
        if (sameEnemy || (dx * dx + dy * dy + dz * dz) < 0.35f * 0.35f) {
            act[0] = false;
        }
    }
    int emitted = 0;
    for (int h = 0; h < 2; ++h) {
        if (!act[h] || !MakeGrabHintChain(kind[h])) continue;
        float dx = at[h].x - head.position.x, dy = at[h].y - head.position.y, dz = at[h].z - head.position.z;
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        if (dist < 0.04f) continue;
        // Pull reticle slightly toward camera so it never sinks inside wall/mesh geometry
        float pullM = std::min(dist * 0.14f, 0.16f);
        XrVector3f pos = { at[h].x - (dx / dist) * pullM, at[h].y - (dy / dist) * pullM, at[h].z - (dz / dist) * pullM };
        float pulse = 1.0f + 0.08f * sinf(now * 0.0085f + h * 1.57f);
        float sz = std::max(std::min(rad[h] * 1.10f, 0.22f), std::max(dist * 0.036f, 0.032f)) * pulse;
        XrCompositionLayerQuad& q = out[emitted++];
        q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        q.space = xr.localSpace;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = g_grabHintChains[kind[h]].sc;
        q.subImage.imageRect = { { 0, 0 }, { 64, 64 } };
        q.pose.orientation = head.orientation;
        q.pose.position = pos;
        q.size = { sz, sz };
    }
    return emitted;
}

// While the grip is adjusted (Menu + B) marks over the scene show the gun as it is being set (GripCalibUpdate), as
// TWFC-VR's: green - the front grip (where the left hand holds it with both; yellow and bigger while the left grip
// would take it or holds it); white - its grip (where the game's hand holds it); while the gun is held still (the gun
// hand's grip) orange - where the hand really is now, small orange dots from there to the grip. A red line goes from the
// gun hand where the gun shoots (its aim: the reticle at its end); while the sticks turn the aim (the right stick click)
// a white one where the gun points too.
static Chain g_gripMarkChain[5];
static Chain g_gripLineChain[3];   // red (the shot), white (the gun), cyan (projectile tilt crossbar)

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
    static const float col[5][3] = { { 1.0f, 1.0f, 1.0f }, { 1.0f, 0.55f, 0.12f }, { 0.16f, 0.85f, 0.31f },
                                     { 1.0f, 0.95f, 0.15f }, { 0.15f, 0.92f, 1.0f } };
    for (int i = 0; i < 5; i++)
        if (!g_gripMarkChain[i].sc && !MakeDotChain(g_gripMarkChain[i], col[i][0], col[i][1], col[i][2])) return 0;
    if (!g_gripLineChain[0].sc && (!MakeLineChain(g_gripLineChain[0], 1.0f, 0.18f, 0.12f) ||
                                   !MakeLineChain(g_gripLineChain[1], 0.95f, 0.95f, 0.95f) ||
                                   !MakeLineChain(g_gripLineChain[2], 0.18f, 0.92f, 1.0f))) return 0;
    CalibFrame c;
    if (!CalibLocate(c)) return 0;
    int k = 0;
    VRHandPose ray[2];
    {
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        ray[0] = g_gunAim; ray[1] = g_reticleAim;
    }
    {   // the lines: the gun's (adjusting aim/muzzle), then the shot's over it starting cleanly at 0 m from bullet origin!
        for (int i = g_calib.stickMode ? 0 : 1; i < 2 && k < max; i++) {
            const VRHandPose& r = ray[i];
            if (!r.valid) continue;
            const float len = 1.2f;
            const float startOff = (i == 1) ? 0.0f : 0.05f;
            XrVector3f dir = QRot({ r.qx, r.qy, r.qz, r.qw }, { 0, 0, -1 });
            XrVector3f mid = { r.px + dir.x * (startOff + len / 2), r.py + dir.y * (startOff + len / 2), r.pz + dir.z * (startOff + len / 2) };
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
        float at[3] = {};
        AimTurnFor(at);
        if (ray[1].valid && k < max && (g_calib.stickMode == 1 || g_calib.stickMode == 2 || fabsf(at[2]) > 0.5f)) {
            const VRHandPose& r = ray[1];
            XrQuaternionf rq = { r.qx, r.qy, r.qz, r.qw };
            XrVector3f fwd = QRot(rq, { 0, 0, -1 });
            XrVector3f dir = QRot(rq, { 1, 0, 0 });
            XrVector3f mid = { r.px + fwd.x * 0.18f, r.py + fwd.y * 0.18f, r.pz + fwd.z * 0.18f };
            XrVector3f v = CalSub(head.position, mid), x = { dir.y * v.z - dir.z * v.y, dir.z * v.x - dir.x * v.z, dir.x * v.y - dir.y * v.x };
            const float xl = CalLen(x);
            if (xl >= 1e-4f) {
                x = { x.x / xl, x.y / xl, x.z / xl };
                XrVector3f z = { x.y * dir.z - x.z * dir.y, x.z * dir.x - x.x * dir.z, x.x * dir.y - x.y * dir.x };
                XrCompositionLayerQuad& l = q[k++];
                l = { XR_TYPE_COMPOSITION_LAYER_QUAD };
                l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                l.space = xr.localSpace;
                l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                l.subImage.swapchain = g_gripLineChain[2].sc;
                l.subImage.imageRect = { { 0, 0 }, { 16, 128 } };
                l.pose.orientation = BasisToQuat(x, dir, z);
                l.pose.position = mid;
                l.size = { 0.012f, 0.24f };
            }
        }
    }
    const bool hot = g_calib.hover == 4, hotMuz = g_calib.hover == 5;
    struct M { XrVector3f at; int chain; float size; } m[7];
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
    m[n++] = { c.front, hot ? 3 : 2, hot ? (g_calib.grab == 4 ? 0.07f : 0.06f) : 0.045f };
    XrVector3f muzAt = ray[1].valid ? XrVector3f{ ray[1].px, ray[1].py, ray[1].pz } : c.muzzle;
    m[n++] = { muzAt, hotMuz ? 3 : 4, (hotMuz || g_calib.stickMode == 2) ? 0.040f : 0.024f };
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

// (Unified BuildMenuPointerLayers replaces legacy BuildPausedStoreHands)

// Head-locked peripheral red vignette directly in the eyes on damage hits and low health (<40%).
static bool BuildDamageVignette(XrCompositionLayerQuad& q)
{
    if (!g_cfg.damageVignette || !xr.viewSpace || SettingsIsOpen() || StoreInUse() || UIMenuCapturesInput()) return false;
    const DWORD now = GetTickCount();
    const float hp = CameraHealthFraction();
    float lowA = 0.0f;
    if (hp > 0.0f && hp < 0.40f) {
        float t = (0.40f - hp) / 0.40f;
        lowA = 0.14f + 0.46f * t;
        if (hp < 0.25f) lowA += 0.08f * (0.5f + 0.5f * sinf((float)(now & 0xFFFF) * 0.0075f));
    }
    float hitA = 0.0f;
    const DWORD dmgAt = CameraLastDamageTick();
    if (dmgAt && now - dmgAt < 380) {
        float decay = 1.0f - (float)(now - dmgAt) / 380.0f;
        hitA = (0.22f + 0.36f * CameraLastDamageFrac()) * decay;
    }
    const float intensity = fminf(fmaxf(lowA, hitA), 0.72f);
    if (intensity < 0.02f) return false;
    static Chain vig;
    static float uploaded = -1.0f;
    const UINT S = 128;
    if (!vig.sc && !CreateChain(vig, S, S)) return false;
    if (fabsf(intensity - uploaded) >= 0.03f) {
        std::vector<uint32_t> pixels(S * S);
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (UINT y = 0; y < S; ++y) {
            float ny = ((y + 0.5f) / S) * 2.0f - 1.0f;
            for (UINT x = 0; x < S; ++x) {
                float nx = ((x + 0.5f) / S) * 2.0f - 1.0f;
                float r = sqrtf(nx * nx + ny * ny);
                float edge = fminf(fmaxf((r - 0.58f) / 0.52f, 0.0f), 1.0f);
                float a = edge * edge * intensity;
                uint32_t cr = (uint32_t)(190.0f * a);
                uint32_t cg = (uint32_t)(12.0f * a);
                uint32_t cb = (uint32_t)(12.0f * a);
                uint32_t ca = (uint32_t)(255.0f * a);
                pixels[y * S + x] = (rgba ? (cr | (cg << 8) | (cb << 16)) : (cb | (cg << 8) | (cr << 16))) | (ca << 24);
            }
        }
        if (!UploadChain(vig, S, pixels)) return false;
        uploaded = intensity;
    }
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.viewSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = vig.sc;
    q.subImage.imageRect.extent = { S, S };
    q.pose = { { 0, 0, 0, 1 }, { 0, 0, -0.45f } };
    q.size = { 1.35f, 1.35f };
    return true;
}

// [VR] Bruticus 2-Step Ground-Slam Shockwave Trajectory Hologram + Game-Styled Cybertronian Prompt!
// Pre-cached static textures (ZERO per-frame redraw/swapchain stalls!):
//   q[0]: glowing Decepticon purple/amber shockwave corridor projected on the deck ahead of Bruticus
//   q[1]: authentic Transformers: FoC dark-metallic & Decepticon Energon prompt showing [B / RT] SLAM · [Y] CANCEL
static int BuildBruticusSlamHolo(const XrPosef& head, XrCompositionLayerQuad* q, int max)
{
    if (max <= 0 || !g_brutSlamAimOn.load(std::memory_order_relaxed) || !BodyIsBruticus() || !xr.localSpace ||
        SettingsIsOpen() || StoreInUse() || UIMenuCapturesInput() || CameraSceneOn())
        return 0;

    static Chain s_slamChain;
    static Chain s_hintChain;
    static int   s_hintLang = -1;
    const UINT W = 128, H = 256;
    const UINT HW = 512, HH = 96;
    const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    auto cl01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };

    // 1) Bake the glowing Decepticon shockwave corridor ONCE (0.00 ms per frame thereafter!)
    if (!s_slamChain.sc) {
        std::vector<uint32_t> px((size_t)W * H, 0);
        for (UINT y = 0; y < H; ++y) {
            const float v = (y + 0.5f) / (float)H;
            const float invV = 1.0f - v;
            for (UINT x = 0; x < W; ++x) {
                const float u = ((x + 0.5f) / (float)W) * 2.0f - 1.0f;
                const float au = fabsf(u);
                const float halfW = 0.28f + 0.52f * invV;
                if (au > halfW + 0.10f) continue;

                float dRail = fabsf(au - halfW);
                float rail = cl01((0.055f - dRail) / 0.045f);
                float chevCoord = invV * 6.0f - (au / fmaxf(halfW, 0.1f)) * 0.65f;
                float chevFrac = chevCoord - floorf(chevCoord);
                float chev = (au <= halfW && invV > 0.06f && invV < 0.92f)
                           ? cl01((0.22f - fabsf(chevFrac - 0.5f)) / 0.16f) : 0.0f;
                float dxE = u / 0.68f, dyE = (invV - 0.86f) / 0.12f;
                float rEnd = sqrtf(dxE * dxE + dyE * dyE);
                float ring = cl01((0.20f - fabsf(rEnd - 0.85f)) / 0.16f);
                float fill = (au <= halfW) ? 0.16f * (0.4f + 0.6f * invV) : 0.0f;

                float intensity = fminf(rail * 0.92f + chev * 0.85f + ring * 0.95f + fill, 1.0f);
                float endFade = cl01(invV / 0.08f) * cl01((1.0f - invV) / 0.05f);
                float a = intensity * endFade * 0.88f;
                if (a <= 0.01f) continue;

                float hot = fminf(chev * 0.7f + ring * 0.9f, 1.0f);
                float cr = 178.0f + 77.0f * hot;
                float cg = 42.0f  + 145.0f * hot;
                float cb = 255.0f * (1.0f - 0.65f * hot);
                px[(size_t)y * W + x] = PackPremul(rgba, cr, cg, cb, a);
            }
        }
        if (!UploadRectChain(s_slamChain, W, H, px)) return 0;
    }

    // 2) Bake game-styled Cybertronian Decepticon control prompt ONCE per language!
    const int wantLang = g_cfg.english ? 1 : 0;
    if (!s_hintChain.sc || s_hintLang != wantLang) {
        std::vector<uint32_t> px((size_t)HW * HH, 0);
        const float cx = HW * 0.5f, cy = HH * 0.5f;
        for (UINT y = 0; y < HH; ++y) {
            const float ady = fabsf((y + 0.5f) - cy);
            const float scan = (y & 2) ? 0.94f : 1.0f;
            for (UINT x = 0; x < HW; ++x) {
                const float adx = fabsf((x + 0.5f) - cx);
                // Chamfered Cybertronian hexagonal tactical banner (FoC HUD style)
                float dBox = fmaxf(fmaxf(adx - 242.0f, ady - 34.0f), (adx + ady - 260.0f) * 0.7071f);
                if (dBox > 6.0f) continue;
                float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
                if (dBox < 0.0f) {
                    r = 22.0f * scan; g = 11.0f * scan; b = 36.0f * scan;
                    a = 0.78f;
                    // Subtle top/bottom Energon accent bars
                    if (ady > 26.0f && adx < 210.0f) {
                        r = 188.0f; g = 68.0f; b = 255.0f; a = 0.55f;
                    }
                }
                if (fabsf(dBox) < 2.6f) {
                    float rim = cl01(1.0f - fabsf(dBox) / 2.6f);
                    bool corner = (adx > 196.0f);
                    r = corner ? 255.0f : 196.0f;
                    g = corner ? 148.0f : 82.0f;
                    b = corner ? 52.0f  : 255.0f;
                    a = fmaxf(a, rim * 0.96f);
                }
                if (a > 0.005f) px[(size_t)y * HW + x] = PackPremul(rgba, r, g, b, a);
            }
        }
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)HW, -(LONG)HH, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp && bits) {
            HGDIOBJ oldBmp = SelectObject(dc, bmp);
            memset(bits, 0, (size_t)HW * HH * 4);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            HFONT fnt = CreateFontW(26, 0, 0, 0, FW_EXTRABOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                    OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FF_SWISS, L"Segoe UI");
            HGDIOBJ oldFont = SelectObject(dc, fnt);
            RECT rc = { 20, 14, (LONG)HW - 20, (LONG)HH - 14 };
            DrawTextW(dc,
                Tr(L"[B / RT] \x0423\x0414\x0410\x0420 \x0412\x041E\x041B\x041D\x041E\x0419   \x00B7   [Y] \x041E\x0422\x041C\x0415\x041D\x0410",
                   L"[B / RT] SHOCKWAVE SLAM   \x00B7   [Y] CANCEL"),
                -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            const uint32_t* tpx = (const uint32_t*)bits;
            for (UINT y = 1; y < HH - 1; ++y) {
                for (UINT x = 1; x < HW - 1; ++x) {
                    float lum = (float)(tpx[(size_t)y * HW + x] & 0xFF) / 255.0f;
                    if (lum <= 0.10f) continue;
                    BlendPremulPx(px, (int)HW, (int)HH, rgba, (int)x + 1, (int)y + 1, 6.0f, 2.0f, 10.0f, lum * 0.78f);
                }
            }
            for (UINT y = 0; y < HH; ++y) {
                for (UINT x = 0; x < HW; ++x) {
                    float lum = (float)(tpx[(size_t)y * HW + x] & 0xFF) / 255.0f;
                    if (lum <= 0.02f) continue;
                    // Right side ([Y] CANCEL) subtly highlighted in crisp Cybertronian cyan-white, left side warm amber-gold
                    bool isCancel = (x > HW * 60 / 100);
                    float tr = isCancel ? 236.0f : 255.0f;
                    float tg = isCancel ? 218.0f : 210.0f;
                    float tb = isCancel ? 255.0f : 115.0f;
                    BlendPremulPx(px, (int)HW, (int)HH, rgba, (int)x, (int)y, tr, tg, tb, cl01(lum * 1.18f));
                }
            }
            SelectObject(dc, oldFont);
            SelectObject(dc, oldBmp);
            DeleteObject(fnt);
            DeleteObject(bmp);
        }
        DeleteDC(dc);
        if (UploadRectChain(s_hintChain, HW, HH, px)) s_hintLang = wantLang;
    }

    XrVector3f hFwd = QRot(head.orientation, { 0.0f, 0.0f, -1.0f });
    float hl = hypotf(hFwd.x, hFwd.z);
    XrVector3f fwd = (hl > 1e-4f) ? XrVector3f{ hFwd.x / hl, 0.0f, hFwd.z / hl } : XrVector3f{ 0.0f, 0.0f, -1.0f };
    XrVector3f right = { -fwd.z, 0.0f, fwd.x };
    XrVector3f upN = { 0.0f, 1.0f, 0.0f };
    XrQuaternionf flatQ = BasisToQuat(right, fwd, upN);

    const float lengthM = 5.4f;
    const float widthM  = 2.2f;
    const float floorY  = head.position.y - 1.35f;
    const float centerD = 0.85f + lengthM * 0.5f;

    int count = 0;
    {
        XrCompositionLayerQuad& l = q[count++];
        l = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        l.space = xr.localSpace;
        l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        l.subImage.swapchain = s_slamChain.sc;
        l.subImage.imageRect.extent = { (int32_t)W, (int32_t)H };
        l.pose.orientation = flatQ;
        l.pose.position = { head.position.x + fwd.x * centerD, floorY, head.position.z + fwd.z * centerD };
        l.size = { widthM, lengthM };
    }
    if (count < max && s_hintChain.sc) {
        // Upright game-styled prompt hovering cleanly ahead & slightly below eye line (always readable while aiming!)
        XrVector3f backToPlayer = { -fwd.x, 0.0f, -fwd.z };
        XrQuaternionf uprightQ = BasisToQuat(right, upN, backToPlayer);
        XrCompositionLayerQuad& p = q[count++];
        p = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        p.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        p.space = xr.localSpace;
        p.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        p.subImage.swapchain = s_hintChain.sc;
        p.subImage.imageRect.extent = { (int32_t)HW, (int32_t)HH };
        p.pose.orientation = uprightQ;
        p.pose.position = { head.position.x + fwd.x * 1.45f, head.position.y - 0.36f, head.position.z + fwd.z * 1.45f };
        p.size = { 0.64f, 0.12f };
    }
    return count;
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
    bool emptyHand = (VRRightEmpty() || WeaponsHoldingFuse()) && !turret;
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
    const bool brutFlame = (BodyIsBruticus() || WeaponsTRexForm()) && !emptyHand && !scope;
    if (brutFlame) {
        if (!g_reticleFlame.sc && !CreateFlameReticle()) return false;
    } else if (!g_reticle.sc && !CreateReticle()) {
        g_cfg.reticle = 0; return false;
    }
    XrQuaternionf o = { a.qx, a.qy, a.qz, a.qw };
    // forward = -Z of the aim pose
    float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
    // on what the gun points at, near or far (ReticleDistance only while that is unknown)
    float hit = point ? pt[0] : CameraAimHitMeters();
    float d = brutFlame ? std::min(std::max(hit > 0.0f ? hit : 12.0f, 1.5f), 45.0f)
                        : std::min(std::max(hit > 0.0f ? hit : g_cfg.reticleDistance, 0.4f), 300.0f);
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    bool game = !brutFlame && (scope || g_cfg.reticleStyle == 1) && scope == g_reticleGameScope && g_reticleGame.sc && GetTickCount() - g_reticleGameAt < 300;
    if (scope && !game) return false;
    const Chain& rc = brutFlame ? g_reticleFlame : (game ? g_reticleGame : g_reticle);
    q.subImage.swapchain = rc.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)rc.width, (int32_t)rc.height } };
    q.pose.orientation = o;   // quad front (+Z) faces back along the ray, towards the player
    q.pose.position = { a.px + fx * d, a.py + fy * d, a.pz + fz * d };
    float size = d * (brutFlame ? 0.135f : 0.05f) * g_cfg.reticleSize;   // Bruticus wide-cone flame reticle (~7.7 deg) vs standard ~3 deg
    q.size = { size, size };
    // the game's crosshair at its own angular size (x ReticleSize): the cut is kReticleCut of the view's width
    if (game) {
        float angR = g_eyeViews[0].fov.angleRight;
        if (!isfinite(angR) || angR <= 0.1f || angR >= 1.5f) angR = 0.85f;
        const float cut = g_reticleGameTurret ? kTurretReticleCut : kReticleCut;
        q.size.width = q.size.height = d * cut * 2.0f * tanf(angR) * g_cfg.reticleSize;
    }
    if (scope) q.size = {0.55f * d, 0.55f * d};
    return true;
}

// The sniper's lens quad (UpdateScope): at its place on the gun, facing back along the barrel, upright as the eye
// image is (the world in it does not roll with the gun; its crosshair stays level).
static bool BuildScope(const XrPosef& head, XrCompositionLayerQuad& q)
{
    VRHandPose a, gunA;
    bool on = g_scopeHasImage && g_scope.sc && ScopeWanted(a, &gunA);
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
    q.pose.position = ScopeCenter(gunA, sc);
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

struct SettingItem { int tab; const wchar_t* sec; const wchar_t* key; const wchar_t* label; const wchar_t* en; float def, step, lo, hi; };   // sec null: an action
static const int kMenuTabCount = 7;
static_assert(kVRMenuNetTab == kMenuTabCount - 1, "common.h kVRMenuNetTab: the ONLINE tab is the last");
static const wchar_t* const kMenuTabRu[kMenuTabCount] = {
    L"\x041E\x0421\x041D\x041E\x0412\x041D\x041E\x0415",   // ОСНОВНОЕ
    L"\x0422\x0415\x041B\x041E",   // ТЕЛО
    L"\x0414\x0412\x0418\x0416\x0415\x041D\x0418\x0415",   // ДВИЖЕНИЕ
    L"\x041E\x0420\x0423\x0416\x0418\x0415",   // ОРУЖИЕ
    L"\x0414\x0415\x0419\x0421\x0422\x0412\x0418\x042F",   // ДЕЙСТВИЯ
    L"\x042D\x041A\x0420\x0410\x041D",   // ЭКРАН
    L"\x0421\x0415\x0422\x042C"   // СЕТЬ
};
static const wchar_t* const kMenuTabEn[kMenuTabCount] = { L"MAIN", L"BODY", L"MOVEMENT", L"WEAPONS", L"ACTIONS", L"DISPLAY", L"ONLINE" };

// Each tab lists its rows in this order. A row with key "#" is a section title (IsHeader): drawn as an amber
// caption, skipped by the pointer, the stick and A.
static const SettingItem kSettings[] = {
    // Tab 0: MAIN (first-time setup: preset, language, calibration, height & scale)
    { 0, nullptr, L"#", L"\x0411\x044B\x0441\x0442\x0440\x0430\x044F \x043D\x0430\x0441\x0442\x0440\x043E\x0439\x043A\x0430", L"Quick setup", 0, 0, 0, 0 },   // -- Быстрая настройка
    { 0, nullptr, L"@preset", L"\x041F\x0440\x0435\x0441\x0435\x0442 \x043A\x043E\x043C\x0444\x043E\x0440\x0442\x0430 VR", L"VR comfort preset", 0, 0, 0, 0 },
    { 0, nullptr, L"@lang", L"Language / \x042F\x0437\x044B\x043A", L"Language / \x042F\x0437\x044B\x043A", 0, 0, 0, 0 },
    { 0, nullptr, L"@tpose", L"\x0410\x0432\x0442\x043E-\x043A\x0430\x043B\x0438\x0431\x0440\x043E\x0432\x043A\x0430 \x0442\x0435\x043B\x0430 (T-\x043F\x043E\x0437\x0430)", L"Auto-calibrate body (T-Pose)", 0, 0, 0, 0 },
    { 0, nullptr, L"#", L"\x0420\x043E\x0441\x0442 \x0438 \x043C\x0430\x0441\x0448\x0442\x0430\x0431", L"Height & scale", 0, 0, 0, 0 },   // -- Рост и масштаб
    { 0, L"VR", L"FloorMatchScale", L"\x041F\x043E\x043B \x043A \x043F\x043E\x043B\x0443 (\x0432\x044B\x043A\x043B = \x0441\x0438\x0434\x044F)", L"Match floor (off = seated)", 1, 1, 0, 1 },
    { 0, L"VR", L"PlayerHeight", L"\x0412\x044B\x0441\x043E\x0442\x0430 \x0433\x043B\x0430\x0437 \x043E\x0442 \x043F\x043E\x043B\x0430, \x043C (0 \x0430\x0432\x0442\x043E)", L"Real eye height, m (0 auto)", 0.0f, 0.05f, 0.0f, 2.2f },
    { 0, L"VR", L"WorldScale", L"\x041C\x0430\x0441\x0448\x0442\x0430\x0431 \x043C\x0438\x0440\x0430 (\x0440\x0443\x0447\x043D\x043E\x0439)", L"World scale (manual)", 200, 10, 100, 1400 },
    { 0, L"VR", L"FirstPersonEyeHeight", L"\x0413\x043B\x0430\x0437\x0430 \x0440\x043E\x0431\x043E\x0442\x0430: \x0432\x044B\x0441\x043E\x0442\x0430", L"Robot eyes: height", 190, 5, 50, 700 },
    { 0, L"VR", L"FirstPersonEyeForward", L"\x0413\x043B\x0430\x0437\x0430 \x0440\x043E\x0431\x043E\x0442\x0430: \x0432\x043F\x0435\x0440\x0451\x0434", L"Robot eyes: forward", 30, 5, -100, 200 },

    // Tab 1: BODY (what of the body is seen, collisions, proportions)
    { 1, nullptr, L"#", L"\x0412\x0438\x0434\x0438\x043C\x043E\x0441\x0442\x044C \x0442\x0435\x043B\x0430", L"Body visibility", 0, 0, 0, 0 },   // -- Видимость тела
    { 1, L"VR", L"ShowBody", L"\x0422\x0435\x043B\x043E: 0 \x0440\x0443\x043A\x0438, 1+\x043D\x043E\x0433\x0438, 2 \x0432\x0441\x0451", L"Body: 0 arms, 1+legs, 2 all", 1, 1, 0, 2 },
    { 1, L"VR", L"HandIK", L"\x0420\x0443\x043A\x0438 \x0437\x0430 \x043A\x043E\x043D\x0442\x0440\x043E\x043B\x043B\x0435\x0440\x0430\x043C\x0438 (IK)", L"Arms follow controllers (IK)", 1, 1, 0, 1 },
    { 1, L"VR", L"FingerPoses", L"\x041F\x0430\x043B\x044C\x0446\x044B \x043F\x043E \x043A\x043E\x043D\x0442\x0440\x043E\x043B\x043B\x0435\x0440\x0443", L"Fingers follow controller", 1, 1, 0, 1 },
    { 1, L"VR", L"CrouchLegs", L"\x041F\x0440\x0438\x0441\x0435\x0434\x0430\x043D\x0438\x0435 \x0441\x0433\x0438\x0431\x0430\x0435\x0442 \x043D\x043E\x0433\x0438", L"Crouching bends legs", 1, 1, 0, 1 },
    { 1, nullptr, L"#", L"\x0421\x0442\x043E\x043B\x043A\x043D\x043E\x0432\x0435\x043D\x0438\x044F", L"Collisions", 0, 0, 0, 0 },   // -- Столкновения
    { 1, L"VR", L"HandCollision", L"\x041A\x043E\x043B\x043B\x0438\x0437\x0438\x044F \x0440\x0443\x043A \x0441\x043E \x0441\x0442\x0435\x043D\x0430\x043C\x0438 (Alyx)", L"Physical hand collision (Alyx)", 1, 1, 0, 1 },
    { 1, L"Input", L"PhysPushback", L"\x041E\x0442\x0442\x0430\x043B\x043A\x0438\x0432\x0430\x043D\x0438\x0435 \x0442\x0435\x043B\x0430 \x043E\x0442 \x0441\x0442\x0435\x043D", L"Hand/body wall pushback", 1, 1, 0, 1 },
    { 1, L"VR", L"TightWallApproach", L"\x041F\x043E\x0434\x0445\x043E\x0434 \x0432\x043F\x043B\x043E\x0442\x043D\x0443\x044E \x043A \x0441\x0442\x0435\x043D\x0430\x043C", L"Tight wall approach (head limit)", 1, 1, 0, 1 },
    { 1, nullptr, L"#", L"\x041F\x0440\x043E\x043F\x043E\x0440\x0446\x0438\x0438", L"Proportions", 0, 0, 0, 0 },   // -- Пропорции
    { 1, L"VR", L"ArmLength", L"\x0414\x043B\x0438\x043D\x0430 \x0440\x0443\x043A\x0438, \x043C (0 \x0430\x0432\x0442\x043E)", L"Arm length, m (0 auto)", 0.0f, 0.02f, 0.0f, 1.2f },
    { 1, L"VR", L"ArmWidth", L"\x0422\x043E\x043B\x0449\x0438\x043D\x0430 \x0440\x0443\x043A", L"Arm thickness", 0.65f, 0.05f, 0.15f, 1.5f },
    { 1, L"VR", L"UpperArmWidth", L"\x0422\x043E\x043B\x0449\x0438\x043D\x0430 \x043F\x043B\x0435\x0447", L"Upper arm thickness", 0.70f, 0.05f, 0.15f, 1.5f },
    { 1, L"VR", L"HandScale", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043A\x0438\x0441\x0442\x0435\x0439", L"Hand size", 0.65f, 0.05f, 0.3f, 1.5f },
    { 1, L"VR", L"LegThickness", L"\x0422\x043E\x043B\x0449\x0438\x043D\x0430 \x043D\x043E\x0433", L"Leg thickness", 0.65f, 0.05f, 0.3f, 1.5f },

    // Tab 2: MOVEMENT (walking & turning, Bonelab body physics, transformation, vehicle)
    { 2, nullptr, L"#", L"\x0425\x043E\x0434\x044C\x0431\x0430 \x0438 \x043F\x043E\x0432\x043E\x0440\x043E\x0442", L"Walking & turning", 0, 0, 0, 0 },   // -- Ходьба и поворот
    { 2, L"Input", L"MoveByHead", L"\x0418\x0434\x0442\x0438 \x043A\x0443\x0434\x0430 \x0441\x043C\x043E\x0442\x0440\x044E", L"Walk where I look", 1, 1, 0, 1 },
    { 2, L"Input", L"SmoothTurnSpeed", L"\x0421\x043A\x043E\x0440\x043E\x0441\x0442\x044C \x043F\x043E\x0432\x043E\x0440\x043E\x0442\x0430", L"Smooth turn speed", 225, 15, 30, 360 },
    { 2, L"Input", L"SnapTurnDegrees", L"\x041F\x043E\x0432\x043E\x0440\x043E\x0442 \x0440\x044B\x0432\x043A\x0430\x043C\x0438, \x00B0 (0 \x043F\x043B\x0430\x0432\x043D\x043E)", L"Snap turn deg (0 smooth)", 0, 15, 0, 90 },
    { 2, L"Input", L"StickDeadzone", L"\x041C\x0451\x0440\x0442\x0432\x0430\x044F \x0437\x043E\x043D\x0430 \x0441\x0442\x0438\x043A\x043E\x0432", L"Stick dead zone", 0.15f, 0.05f, 0, 0.5f },
    { 2, L"Input", L"StickOuterDeadzone", L"\x041F\x043E\x0440\x043E\x0433 100% \x0441\x0442\x0438\x043A\x0430 (\x0432\x043D\x0435\x0448\x043D. \x0437\x043E\x043D\x0430)", L"Stick full-speed threshold (outer)", 0.85f, 0.05f, 0.40f, 1.0f },
    { 2, L"Input", L"StickCrouch", L"\x041F\x0440\x0438\x0441\x0435\x0434\x0430\x043D\x0438\x0435 \x043F\x0440\x0430\x0432\x044B\x043C \x0441\x0442\x0438\x043A\x043E\x043C (Boneworks)", L"Right-stick crouch (Boneworks)", 1, 1, 0, 1 },
    { 2, nullptr, L"#", L"\x0424\x0438\x0437\x0438\x043A\x0430 \x0442\x0435\x043B\x0430", L"Body physics", 0, 0, 0, 0 },   // -- Физика тела
    { 2, L"Input", L"PhysLocomotion", L"\x0424\x0438\x0437\x0438\x043A\x0430 \x0442\x0435\x043B\x0430 (Bonelab)", L"Physical body locomotion (Bonelab)", 1, 1, 0, 1 },
    { 2, L"Input", L"BonelabSprint", L"\x0411\x0435\x0433 \x043A\x0430\x043A \x0432 Bonelab (R3 = \x0440\x044B\x0432\x043E\x043A)", L"Bonelab sprint (R3 = dash only)", 1, 1, 0, 1 },
    { 2, L"Input", L"PhysClimb", L"\x041F\x0430\x0440\x043A\x0443\x0440 \x0438 \x043B\x0430\x0437\x0430\x043D\x0438\x0435 \x0440\x0443\x043A\x0430\x043C\x0438 (0/1/2)", L"Hand climbing & mantle (0/1/2)", 1, 1, 0, 2 },
    { 2, L"Input", L"PhysWeight", L"\x0412\x0435\x0441 \x0438 \x043F\x0440\x0443\x0436\x0438\x043D\x0430 \x043F\x0440\x0438\x0437\x0435\x043C\x043B\x0435\x043D\x0438\x044F", L"Body weight & landing spring", 1.0f, 0.25f, 0.0f, 1.5f },
    { 2, nullptr, L"#", L"\x0422\x0440\x0430\x043D\x0441\x0444\x043E\x0440\x043C\x0430\x0446\x0438\x044F", L"Transformation", 0, 0, 0, 0 },   // -- Трансформация
    { 2, L"Input", L"TransformGesture", L"\x0422\x0440\x0430\x043D\x0441\x0444\x043E\x0440\x043C\x0430\x0446\x0438\x044F \x0436\x0435\x0441\x0442\x043E\x043C", L"Transform by gesture", 1, 1, 0, 1 },
    { 2, L"VR", L"TransformMode", L"\x0422\x0440\x0430\x043D\x0441\x0444\x043E\x0440\x043C\x0430\x0446\x0438\x044F (VR \x0440\x0435\x0436\x0438\x043C)", L"Transformation (VR mode)", 1, 1, 0, 2 },
    { 2, L"VR", L"TRexFirstPerson", L"\x0422\x0438-\x0420\x0435\x043A\x0441: \x043E\x0442 1-\x0433\x043E \x043B\x0438\x0446\x0430 (\x0432\x044B\x043A\x043B = 3-\x0435)", L"T-Rex: 1st-person (off = 3rd)", 1, 1, 0, 1 },
    { 2, nullptr, L"#", L"\x0422\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442", L"Vehicle", 0, 0, 0, 0 },   // -- Транспорт
    { 2, L"VR", L"VehicleCamera", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x0432\x0438\x0434 \x043E\x0442 3-\x0433\x043E \x043B\x0438\x0446\x0430 (\x0441\x0437\x0430\x0434\x0438)", L"Vehicle: third-person view (behind)", 1, 1, 0, 1 },
    { 2, L"VR", L"ImmersiveVehicle", L"\x0418\x043C\x043C\x0435\x0440\x0441\x0438\x0432\x043D\x044B\x0439 \x0442\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442 (\x043D\x0430\x043A\x043B\x043E\x043D/\x043A\x0440\x0435\x043D)", L"Immersive vehicle (pitch & roll)", 1, 1, 0, 1 },
    { 2, L"VR", L"VehicleWorldScale", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x043C\x0430\x0441\x0448\x0442\x0430\x0431 \x043C\x0438\x0440\x0430", L"Vehicle: world scale", 140, 10, 0, 300 },
    { 2, L"VR", L"VehicleHeadLeash", L"\x041C\x0430\x0448\x0438\x043D\x0430: \x0433\x043E\x043B\x043E\x0432\x0430 \x043E\x0442 \x0441\x0438\x0434\x0435\x043D\x044C\x044F, \x043C", L"Vehicle: head leash, m", 0.15f, 0.05f, -1, 1 },
    { 2, nullptr, L"@seat", L"\x041D\x0430\x0441\x0442\x0440\x043E\x0438\x0442\x044C \x043C\x0435\x0441\x0442\x043E \x0432 \x0442\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442\x0435", L"Adjust the vehicle seat", 0, 0, 0, 0 },
    { 2, nullptr, L"@seatreset", L"\x0421\x0431\x0440\x043E\x0441\x0438\x0442\x044C \x043C\x0435\x0441\x0442\x043E \x044D\x0442\x043E\x0433\x043E \x0442\x0440\x0430\x043D\x0441\x043F\x043E\x0440\x0442\x0430", L"Reset this vehicle's seat", 0, 0, 0, 0 },

    // Tab 3: WEAPONS (grip, shooting, weapon select, haptics)
    { 3, nullptr, L"#", L"\x0425\x0432\x0430\x0442", L"Grip", 0, 0, 0, 0 },   // -- Хват
    { 3, nullptr, L"@weapon", L"\x041D\x0430\x0441\x0442\x0440\x043E\x0438\x0442\x044C \x0445\x0432\x0430\x0442 \x043E\x0440\x0443\x0436\x0438\x044F", L"Adjust the weapon's grip", 0, 0, 0, 0 },
    { 3, nullptr, L"@weaponreset", L"\x0421\x0431\x0440\x043E\x0441\x0438\x0442\x044C \x0445\x0432\x0430\x0442 \x044D\x0442\x043E\x0433\x043E \x043E\x0440\x0443\x0436\x0438\x044F", L"Reset this weapon's grip", 0, 0, 0, 0 },
    { 3, L"Input", L"TwoHanded", L"\x0414\x0432\x0443\x0440\x0443\x0447\x043D\x044B\x0439 \x0445\x0432\x0430\x0442", L"Two-handed hold", 1, 1, 0, 1 },
    { 3, L"Input", L"Gunstock", L"\x041F\x0440\x0438\x043A\x043B\x0430\x0434: 0 \x043D\x0435\x0442, 1 \x043F\x043B\x0435\x0447\x043E, 2 \x0446\x0435\x0432\x044C\x0451", L"Virtual stock: 0/1/2", 1, 1, 0, 2 },
    { 3, L"VR", L"AutoAlignWeapons", L"\x0410\x0432\x0442\x043E\x0432\x044B\x0440\x0430\x0432\x043D\x0438\x0432\x0430\x043D\x0438\x0435 \x043E\x0440\x0443\x0436\x0438\x044F", L"Auto-align weapons", 1, 1, 0, 1 },
    { 3, L"Input", L"WeaponSmoothing", L"\x0421\x0433\x043B\x0430\x0436\x0438\x0432\x0430\x043D\x0438\x0435 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon smoothing", 3.0f, 0.5f, 0.0f, 10.0f },
    { 3, L"VR", L"WeaponScale", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon size", 0.65f, 0.05f, 0.3f, 1.5f },
    { 3, nullptr, L"#", L"\x0421\x0442\x0440\x0435\x043B\x044C\x0431\x0430", L"Shooting", 0, 0, 0, 0 },   // -- Стрельба
    { 3, L"Input", L"RecoilScale", L"\x0424\x0438\x0437\x0438\x0447\x0435\x0441\x043A\x0430\x044F \x043E\x0442\x0434\x0430\x0447\x0430 (VR)", L"Physical weapon recoil", 1.0f, 0.25f, 0.0f, 2.0f },
    { 3, L"VR", L"Reticle", L"\x041A\x043E\x043B\x044C\x0446\x043E \x043F\x0440\x0438\x0446\x0435\x043B\x0430", L"Aim reticle", 1, 1, 0, 1 },
    { 3, L"VR", L"ReticleSize", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043F\x0440\x0438\x0446\x0435\x043B\x0430 \x0438\x0433\x0440\x044B", L"Crosshair size", 0.3f, 0.05f, 0.1f, 3 },
    { 3, L"VR", L"MuzzleFlashScale", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x0432\x0441\x043F\x044B\x0448\x043A\x0438 \x0432\x044B\x0441\x0442\x0440\x0435\x043B\x0430", L"Muzzle flash size", 0.35f, 0.05f, 0.05f, 1.5f },
    { 3, nullptr, L"#", L"\x0412\x044B\x0431\x043E\x0440 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon select", 0, 0, 0, 0 },   // -- Выбор оружия
    { 3, L"Input", L"HoloWeaponSelect", L"\x0413\x043E\x043B\x043E\x0433\x0440\x0430\x043C\x043C\x044B \x043E\x0440\x0443\x0436\x0438\x044F (\x043F\x0435\x0440\x0447\x0430\x0442\x043A\x0430)", L"3D holo weapon glove select", 1, 1, 0, 1 },
    { 3, L"Input", L"LeftWheel", L"\x0412\x044B\x0431\x043E\x0440 \x043E\x0440\x0443\x0436\x0438\x044F \x043D\x0430 \x043B\x0435\x0432\x043E\x0439 \x0440\x0443\x043A\x0435 (Y)", L"Weapon select on left hand (Y)", 1, 1, 0, 1 },
    { 3, L"Input", L"WheelSize", L"\x0420\x0430\x0437\x043C\x0435\x0440 \x043A\x043E\x043B\x0435\x0441\x0430 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon wheel size", 0.3f, 0.05f, 0.15f, 0.6f },
    { 3, nullptr, L"#", L"\x0412\x0438\x0431\x0440\x0430\x0446\x0438\x044F", L"Haptics", 0, 0, 0, 0 },   // -- Вибрация
    { 3, L"Input", L"WeaponHaptics", L"\x041E\x0442\x0434\x0430\x0447\x0430 \x043E\x0440\x0443\x0436\x0438\x044F (\x0432\x0438\x0431\x0440\x043E): 0 \x043D\x0435\x0442, 1 \x0440\x0443\x043A\x0430, 2 \x043E\x0431\x0435", L"Weapon recoil haptic: 0 off, 1 gun, 2 both", 1, 1, 0, 2 },
    { 3, L"Input", L"WeaponHapticsStrength", L"\x0421\x0438\x043B\x0430 \x0432\x0438\x0431\x0440\x043E\x043E\x0442\x0434\x0430\x0447\x0438 \x043E\x0440\x0443\x0436\x0438\x044F", L"Weapon haptic strength", 1.0f, 0.1f, 0, 1 },
    { 3, L"Input", L"HitHaptics", L"\x0412\x0438\x0431\x0440\x043E\x043E\x0442\x043A\x043B\x0438\x043A \x043F\x043E\x043F\x0430\x0434\x0430\x043D\x0438\x044F", L"Enemy hit feedback", 1, 1, 0, 1 },
    { 3, L"Input", L"GameRumble", L"\x0412\x0438\x0431\x0440\x0430\x0446\x0438\x044F \x0438\x0433\x0440\x044B (\x0432\x0437\x0440\x044B\x0432\x044B, \x0443\x0434\x0430\x0440\x044B)", L"Game rumble (explosions, hits)", 1, 1, 0, 1 },

    // Tab 4: ACTIONS (grab & throw, melee, T.E.C.H. belt & abilities)
    { 4, nullptr, L"#", L"\x0417\x0430\x0445\x0432\x0430\x0442 \x0438 \x0431\x0440\x043E\x0441\x043A\x0438", L"Grab & throw", 0, 0, 0, 0 },   // -- Захват и броски
    { 4, L"Input", L"GripUse", L"\x0413\x0440\x0438\x043F = \x0434\x0435\x0439\x0441\x0442\x0432\x0438\x0435 (\x0432\x0437\x044F\x0442\x044C, \x0440\x044B\x0447\x0430\x0433)", L"Grip = use (take, lever)", 1, 1, 0, 1 },
    { 4, L"Input", L"LeverByHand", L"\x0420\x044B\x0447\x0430\x0433 \x0440\x0443\x043A\x043E\x0439", L"Lever by hand", 1, 1, 0, 1 },
    { 4, L"Input", L"TurretGrips", L"\x0422\x0443\x0440\x0435\x043B\x044C \x0440\x0443\x043A\x0430\x043C\x0438", L"Turret by hand", 1, 1, 0, 1 },
    { 4, L"Input", L"ThrowAssist", L"\x0414\x043E\x0432\x043E\x0434\x043A\x0430 \x0431\x0440\x043E\x0441\x043A\x043E\x0432 \x043A \x0446\x0435\x043B\x0438", L"Throw aim assist", 1, 1, 0, 1 },
    { 4, nullptr, L"#", L"\x0411\x043B\x0438\x0436\x043D\x0438\x0439 \x0431\x043E\x0439", L"Melee", 0, 0, 0, 0 },   // -- Ближний бой
    { 4, L"Input", L"MeleeGesture", L"\x0423\x0434\x0430\x0440 \x0432\x0437\x043C\x0430\x0445\x043E\x043C \x0440\x0443\x043A\x0438", L"Melee by hand swing", 1, 1, 0, 1 },
    { 4, L"Input", L"MeleeSpeed", L"\x0423\x0434\x0430\x0440: \x0441\x043A\x043E\x0440\x043E\x0441\x0442\x044C \x0432\x0437\x043C\x0430\x0445\x0430 (\x043C/\x0441)", L"Melee swing speed (m/s)", 3, 0.25f, 1, 8 },
    { 4, nullptr, L"#", L"T.E.C.H. \x0438 \x0441\x043F\x043E\x0441\x043E\x0431\x043D\x043E\x0441\x0442\x0438", L"T.E.C.H. & abilities", 0, 0, 0, 0 },   // -- T.E.C.H. и способности
    { 4, L"Input", L"TechArm", L"T.E.C.H.: \x0432\x0437\x0432\x043E\x0434 \x043B\x0435\x0432\x044B\x043C \x043A\x0443\x0440\x043A\x043E\x043C", L"T.E.C.H.: arm on trigger", 1, 1, 0, 1 },
    { 4, L"Input", L"ThrowGesture", L"\x0411\x0440\x043E\x0441\x043E\x043A \x0441\x043D\x0430\x0440\x044F\x0436\x0435\x043D\x0438\x044F \x0436\x0435\x0441\x0442\x043E\x043C", L"Throw gesture", 1, 1, 0, 1 },
    { 4, L"Input", L"ThrowSpeed", L"\x0411\x0440\x043E\x0441\x043E\x043A: \x0441\x043A\x043E\x0440\x043E\x0441\x0442\x044C (\x043C/\x0441)", L"Throw speed (m/s)", 2.5f, 0.25f, 1, 8 },
    { 4, L"Input", L"ZoneHaptics", L"\x0412\x0438\x0431\x0440\x0430\x0446\x0438\x044F \x0443 \x0437\x043E\x043D \x043F\x043E\x044F\x0441\x0430", L"Belt zone haptics", 1, 1, 0, 1 },
    { 4, L"Input", L"WristMenu", L"\x041D\x0430\x0440\x0443\x0447\x043D\x043E\x0435 \x0433\x043E\x043B\x043E-\x043C\x0435\x043D\x044E \x0430\x0431\x0438\x043B\x043E\x043A", L"Wrist holographic ability dock", 1, 1, 0, 1 },
    { 4, L"Input", L"Tech3DHolo", L"3D \x0433\x043E\x043B\x043E\x0433\x0440\x0430\x043C\x043C\x044B \x0432 \x043A\x0430\x0440\x043C\x0430\x043D\x0430\x0445", L"3D pocket holograms", 1, 1, 0, 1 },
    { 4, L"Input", L"TechSound", L"T.E.C.H.: \x0437\x0432\x0443\x043A\x0438", L"T.E.C.H.: sounds", 1, 1, 0, 1 },
    { 4, L"Input", L"TechSoundVolume", L"T.E.C.H.: \x0433\x0440\x043E\x043C\x043A\x043E\x0441\x0442\x044C", L"T.E.C.H.: sound volume", 0.5f, 0.1f, 0, 1 },

    // Tab 5: DISPLAY (image, HUD, cutscenes, the game menu's VR room)
    { 5, nullptr, L"#", L"\x0418\x0437\x043E\x0431\x0440\x0430\x0436\x0435\x043D\x0438\x0435", L"Image", 0, 0, 0, 0 },   // -- Изображение
    { 5, L"VR", L"FovScale", L"\x041F\x043E\x043B\x0435 \x0437\x0440\x0435\x043D\x0438\x044F \x00D7", L"Field of view \x00D7", 1, 0.05f, 0.5f, 1.5f },
    { 5, L"VR", L"RenderScale", L"\x0420\x0430\x0437\x0440\x0435\x0448\x0435\x043D\x0438\x0435 (\x043F\x043E\x0441\x043B\x0435 \x043F\x0435\x0440\x0435\x0437\x0430\x043F\x0443\x0441\x043A\x0430)", L"Resolution (after restart)", 1, 0.05f, 0, 2 },
    { 5, L"VR", L"NearClip", L"\x0411\x043B\x0438\x0436\x043D\x044F\x044F \x0433\x0440\x0430\x043D\x0438\x0446\x0430 \x0432\x0438\x0434\x0438\x043C\x043E\x0441\x0442\x0438", L"Near clipping distance", 18, 2, 1, 100 },
    { 5, L"VR", L"MotionBlur", L"\x0420\x0430\x0437\x043C\x044B\x0442\x0438\x0435 \x0432 \x0434\x0432\x0438\x0436\x0435\x043D\x0438\x0438 (Motion Blur)", L"Motion Blur (off = sharper VR)", 0, 1, 0, 1 },
    { 5, L"VR", L"DepthOfField", L"\x0413\x043B\x0443\x0431\x0438\x043D\x0430 \x0440\x0435\x0437\x043A\x043E\x0441\x0442\x0438 (DOF / \x0431\x043B\x044E\x0440 \x0441\x0446\x0435\x043D)", L"Depth of Field blur (off = crisp VR)", 0, 1, 0, 1 },
    { 5, L"VR", L"DamageVignette", L"\x041F\x043E\x043A\x0440\x0430\x0441\x043D\x0435\x043D\x0438\x0435 \x0432 \x0433\x043B\x0430\x0437\x0430\x0445 (\x0443\x0440\x043E\x043D / HP)", L"Damage vignette in eyes", 1, 1, 0, 1 },
    { 5, nullptr, L"#", L"HUD", L"HUD", 0, 0, 0, 0 },   // -- HUD
    { 5, L"HUD", L"FloatingHud", L"\x041F\x043B\x0430\x0432\x0430\x044E\x0449\x0430\x044F \x043F\x0430\x043D\x0435\x043B\x044C HUD", L"Floating HUD panel", 1, 1, 0, 1 },
    { 5, L"HUD", L"Minimal", L"HUD: \x0442\x043E\x043B\x044C\x043A\x043E \x0433\x043B\x0430\x0432\x043D\x043E\x0435", L"HUD: minimal only", 1, 1, 0, 1 },
    { 5, L"HUD", L"MarkersInEyes", L"\x041C\x0435\x0442\x043A\x0438 \x0446\x0435\x043B\x0435\x0439 \x0432 \x0433\x043B\x0430\x0437\x0430\x0445", L"Objective markers in eyes", 1, 1, 0, 1 },
    { 5, L"HUD", L"VRPrompts", L"VR-\x043F\x043E\x0434\x0441\x043A\x0430\x0437\x043A\x0438 \x0438 \x043E\x0431\x0443\x0447\x0435\x043D\x0438\x0435", L"VR tutorials & button prompts", 1, 1, 0, 1 },
    { 5, L"HUD", L"Distance", L"\x041F\x0430\x043D\x0435\x043B\x044C HUD: \x0440\x0430\x0441\x0441\x0442\x043E\x044F\x043D\x0438\x0435", L"HUD panel distance", 1.6f, 0.1f, 0.5f, 4 },
    { 5, L"HUD", L"Width", L"\x041F\x0430\x043D\x0435\x043B\x044C HUD: \x0448\x0438\x0440\x0438\x043D\x0430", L"HUD panel width", 1.5f, 0.1f, 0.5f, 4 },
    { 5, nullptr, L"#", L"\x041A\x0430\x0442\x0441\x0446\x0435\x043D\x044B", L"Cutscenes", 0, 0, 0, 0 },   // -- Катсцены
    { 5, L"VR", L"CutsceneFirstPerson", L"\x0421\x0446\x0435\x043D\x044B \x043E\x0442 \x043F\x0435\x0440\x0432\x043E\x0433\x043E \x043B\x0438\x0446\x0430", L"Scenes in first person", 1, 1, 0, 1 },
    { 5, L"VR", L"CutsceneFollowAngle", L"\x041A\x0430\x0442\x0441\x0446\x0435\x043D\x044B: \x043C\x0438\x043D. \x0443\x0433\x043E\x043B \x043F\x043E\x0432\x043E\x0440\x043E\x0442\x0430, \x00B0 (0 \x0432\x044B\x043A\x043B)", L"Cutscene min turn, deg (0 off)", 60, 10, 0, 120 },
    { 5, L"VR", L"CutsceneExitGlide", L"\x041F\x043B\x0430\x0432\x043D\x044B\x0439 \x0432\x043B\x0451\x0442 \x0432 \x0442\x0435\x043B\x043E \x043F\x043E\x0441\x043B\x0435 \x043A\x0430\x0442\x0441\x0446\x0435\x043D\x044B", L"Smooth fly-in after cutscenes", 1, 1, 0, 1 },
    { 5, nullptr, L"@cutscenemode", L"\x041A\x0430\x0442\x0441\x0446\x0435\x043D\x0430 (\x0442\x0435\x043A\x0443\x0449\x0430\x044F): \x0440\x0435\x0436\x0438\x043C", L"Current cutscene mode", 0, 0, 0, 0 },
    { 5, nullptr, L"#", L"\x041C\x0435\x043D\x044E \x0438\x0433\x0440\x044B", L"Game menu", 0, 0, 0, 0 },   // -- Меню игры
    { 5, L"VR", L"MenuRoomTheme", L"\x0424\x043E\x043D \x043C\x0435\x043D\x044E (VR \x043A\x043E\x043C\x043D\x0430\x0442\x0430)", L"Menu VR room theme", 0, 1, 0, 2 },
    { 5, L"VR", L"MenuRoomMode", L"\x0420\x0435\x0436\x0438\x043C \x043A\x043E\x043C\x043D\x0430\x0442\x044B \x043C\x0435\x043D\x044E", L"Menu room engine mode", 1, 1, 0, 1 },
    { 5, L"VR", L"MenuCurved", L"\x0418\x0437\x043E\x0433\x043D\x0443\x0442\x044B\x0439 \x044D\x043A\x0440\x0430\x043D \x043C\x0435\x043D\x044E (16:9)", L"Curved 16:9 menu screen", 1, 1, 0, 1 },

    // Tab 6: ONLINE (Steam Spacewar 480 + Escalation & MP Listen/Join); no section titles: kVRMenuNetTab, its own views
    { 6, nullptr, L"@net_status", L"\x0421\x0442\x0430\x0442\x0443\x0441 Steam / \x0421\x0435\x0442\x044C", L"Steam / Network status", 0, 0, 0, 0 },
    { 6, nullptr, L"@net_mode", L"\x0420\x0435\x0436\x0438\x043C \x0438\x0433\x0440\x044B", L"Game mode", 0, 0, 0, 0 },
    { 6, nullptr, L"@net_map", L"\x041A\x0430\x0440\x0442\x0430", L"Map", 0, 0, 0, 0 },
    { 6, nullptr, L"@net_host", L"\x0421\x043E\x0437\x0434\x0430\x0442\x044C \x0438\x0433\x0440\x0443 (Spacewar / LAN)", L"Host match (Spacewar / LAN)", 0, 0, 0, 0 },
    { 6, nullptr, L"@net_invite", L"\x041F\x0440\x0438\x0433\x043B\x0430\x0441\x0438\x0442\x044C \x0434\x0440\x0443\x0433\x0430 Steam", L"Invite Steam friend", 0, 0, 0, 0 },
    { 6, nullptr, L"@net_direct", L"\x041F\x0440\x044F\x043C\x043E\x0435 \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435 (LAN/IP)", L"Direct connect (LAN/IP)", 0, 0, 0, 0 },
    { 6, nullptr, L"@net_leave", L"\x0412\x044B\x0439\x0442\x0438 \x0438\x0437 \x043B\x043E\x0431\x0431\x0438 / \x0412 \x043C\x0435\x043D\x044E", L"Leave lobby / Main menu", 0, 0, 0, 0 },
    { 6, L"Network", L"NetUseTcpDriver", L"TcpNetDriver (Spacewar/LAN)", L"TcpNetDriver (Spacewar/LAN)", 1, 1, 0, 1 },
};
static const int kSettingCount = sizeof(kSettings) / sizeof(kSettings[0]);
static const int kMenuRows = 10, kMenuTabY = 58, kMenuTabH = 36, kMenuTop = 108, kMenuRowH = 36, kMenuValueX = 525;
static const int kNetSubY = 102, kNetSubH = 34, kNetHostTop = 144, kNetHostRows = 8;
static const int kSrvHdrY = 144, kSrvHdrH = 24, kSrvTop = 172, kSrvRowH = 38, kSrvVisRows = 7;
static const UINT kSetW = 760, kSetH = 540;                                          // 1 px = 1 mm
static struct SettingsMenu {
    bool open = false, dirty = true;
    DWORD openedAt = 0, repeatAt = 0;
    XrPosef panel = {};
    float value[kSettingCount] = {};
    int tab = 0;                     // active category tab (0..kMenuTabCount-1)
    int sel = 0, first = 0, hover = -1, hoverTab = -1, heldDir = 0;   // sel/first/hover are tab-local indices
    int netView = 0;                 // the ONLINE tab's sub-view: 0 = Server Browser, 1 = Host / Setup, 2 = My Server
    int srvSel = 0, srvFirst = 0, srvHover = -1;
    bool srvHoverJoin = false;
    int srvHoverCtrl = -1;           // 0..18 interactive buttons inside the ONLINE tab
    DWORD lastSrvRefreshAt = 0;
    bool hoverClose = false;
    bool ptr = false;                // the right hand's ray is on the panel
    float u = 0, v = 0;              // ... there (0..1)
    bool trigWas = true, aWas = true;
    const wchar_t* note = nullptr;   // a line shown in the footer for a while (an action's result)
    const wchar_t* noteEn = nullptr;
    DWORD noteAt = 0;
    bool hint = false;               // the panel shows the grip adjustment's instructions (the menu closed)
    int drawn = -1;                  // what the picture holds: 0 the menu, 1 the instructions
} g_set;
static Chain g_setChain;
static Chain g_bossChain;
static const UINT kBossHudW = 640, kBossHudH = 76;
static std::mutex g_flatShotMu;
static std::string g_flatShotPath;

bool VRFlatSettingsOpen() { return !xr.running && g_set.open; }
static int TabItems(int tab, int outIdx[kSettingCount]);
static void SettingChange(int i, int dir);

bool VRFlatSettingsWndMsg(UINT msg, WPARAM w, LPARAM l)
{
    (void)l;
    if (xr.running || !g_set.open) return false;
    auto& m = g_set;
    if (msg == WM_MOUSEWHEEL) {
        short delta = GET_WHEEL_DELTA_WPARAM(w);
        int dir = (delta > 0) ? -1 : 1;
        if (m.tab == kVRMenuNetTab && m.netView == 0) {
            NetUiState ns = NetGetUiState();
            int maxScr = std::max(0, (int)ns.servers.size() - 7);
            m.srvFirst = std::max(0, std::min(maxScr, m.srvFirst + dir));
        } else {
            int idxs[kSettingCount]; int tabN = TabItems(m.tab, idxs);
            int maxScr = std::max(0, tabN - 10);
            m.first = std::max(0, std::min(maxScr, m.first + dir));
        }
        m.dirty = true;
        return true;
    }
    if (msg == WM_KEYDOWN) {
        if (w == VK_ESCAPE) { SettingsClose(); return true; }
        if (w == VK_TAB) { SettingsSetTab((m.tab + 1) % kMenuTabCount); return true; }
        int idxs[kSettingCount]; int tabN = TabItems(m.tab, idxs);
        if (w == VK_UP || w == VK_DOWN) {
            int dir = (w == VK_UP) ? -1 : 1;
            m.sel = std::max(0, std::min(std::max(0, tabN - 1), m.sel + dir));
            if (m.sel < m.first) m.first = m.sel;
            if (m.sel >= m.first + 10) m.first = m.sel - 9;
            m.dirty = true;
            return true;
        }
        if (w == VK_PRIOR || w == VK_NEXT) {
            int dir = (w == VK_PRIOR) ? -5 : 5;
            int maxScr = std::max(0, tabN - 10);
            m.first = std::max(0, std::min(maxScr, m.first + dir));
            m.dirty = true;
            return true;
        }
        if ((w == VK_LEFT || w == VK_RIGHT || w == VK_RETURN) && m.sel >= 0 && m.sel < tabN) {
            int dir = (w == VK_LEFT) ? -1 : 1;
            SettingChange(idxs[m.sel], dir);
            m.dirty = true;
            return true;
        }
    }
    return true;
}

bool VRFlatSettingsHandleGamepad(XINPUT_GAMEPAD& pad)
{
    if (xr.running || !g_set.open) return false;
    static WORD prevBtn = 0;
    WORD pressed = pad.wButtons & ~prevBtn;
    prevBtn = pad.wButtons;
    if (pressed & XINPUT_GAMEPAD_B) { SettingsClose(); }
    else if (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) { SettingsSetTab((g_set.tab + kMenuTabCount - 1) % kMenuTabCount); }
    else if (pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) { SettingsSetTab((g_set.tab + 1) % kMenuTabCount); }
    else if (pressed & XINPUT_GAMEPAD_DPAD_UP) { VRFlatSettingsWndMsg(WM_KEYDOWN, VK_UP, 0); }
    else if (pressed & XINPUT_GAMEPAD_DPAD_DOWN) { VRFlatSettingsWndMsg(WM_KEYDOWN, VK_DOWN, 0); }
    else if (pressed & XINPUT_GAMEPAD_DPAD_LEFT) { VRFlatSettingsWndMsg(WM_KEYDOWN, VK_LEFT, 0); }
    else if (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) { VRFlatSettingsWndMsg(WM_KEYDOWN, VK_RIGHT, 0); }
    else if (pressed & XINPUT_GAMEPAD_A) { VRFlatSettingsWndMsg(WM_KEYDOWN, VK_RETURN, 0); }
    pad = {};
    return true;
}
void VRDebugFlatShot(const char* path)
{
    if (!path || !*path) return;
    std::lock_guard<std::mutex> lk(g_flatShotMu);
    g_flatShotPath = path;
}

static std::vector<NetServerEntry> FilterNetServers(const NetUiState& st)
{
    std::vector<NetServerEntry> out;
    out.reserve(st.servers.size());
    for (const auto& s : st.servers) {
        if (st.serverFilter == 1 && s.source != kSrvSteam) continue;
        if (st.serverFilter == 2 && s.source != kSrvLan) continue;
        if (st.serverFilter == 3 && s.source != kSrvSaved) continue;
        out.push_back(s);
    }
    return out;
}

static void MaybeAutoRefreshServers(DWORD now)
{
    if (g_set.tab == kVRMenuNetTab && g_set.netView == 0 &&
        (g_set.lastSrvRefreshAt == 0 || (int)(now - g_set.lastSrvRefreshAt) > 3000)) {
        g_set.lastSrvRefreshAt = now;
        NetUiRefreshServers();
    }
}

static void SyncMyServerSelection()
{
    NetHostInfo hi = NetGetHostInfo();
    if (!hi.active) return;
    int mode = NetUiModeByTag(hi.modeTag.c_str());
    if (mode < 0) return;
    int map = -1;
    const int mc = NetUiMapCount(mode);
    for (int i = 0; i < mc; ++i) {
        if (!_stricmp(NetMapPackage(mode, i).c_str(), hi.mapPkg.c_str())) { map = i; break; }
    }
    NetUiSelect(mode, map);
}

static void StepMyServerMode(int dir)
{
    NetHostInfo hi = NetGetHostInfo();
    int cur = hi.active ? NetUiModeByTag(hi.modeTag.c_str()) : NetGetUiState().selMode;
    const bool wantEsc = (cur >= 0) ? NetModeIsEsc(cur) : false;
    for (int step = 0; step < 12; ++step) {
        NetUiStepMode(dir >= 0 ? 1 : -1);
        NetUiState ns = NetGetUiState();
        if (NetModeIsListen(ns.selMode) && NetModeIsEsc(ns.selMode) == wantEsc) break;
    }
}

static int TabItems(int tab, int outIdx[kSettingCount])
{
    int n = 0;
    for (int i = 0; i < kSettingCount; i++)
        if (kSettings[i].tab == tab) outIdx[n++] = i;
    return n;
}

static bool IsHeader(const SettingItem& it) { return !it.sec && it.key[0] == L'#'; }   // a section title row

// the first row from sel on (step +1 down / -1 up, wrapping) that is not a section title
static int SelSkip(const int* idxs, int n, int sel, int step)
{
    if (n <= 0) return 0;
    sel = std::min(std::max(sel, 0), n - 1);
    for (int k = 0; k < n; k++, sel = (sel + step + n) % n)
        if (!IsHeader(kSettings[idxs[sel]])) return sel;
    return 0;
}

// scrolls the list so the picked row is in view, with its section's title when it is the section's first row
static void SelInView(const int* idxs, int n, int visRows)
{
    SettingsMenu& m = g_set;
    int top = m.sel;
    if (top > 0 && top < n && IsHeader(kSettings[idxs[top - 1]])) top--;
    if (top < m.first) m.first = top;
    if (m.sel >= m.first + visRows) m.first = m.sel - visRows + 1;
}

static void SettingsSetTab(int tab, int netViewOverride)
{
    if (tab >= 0 && tab < kMenuTabCount) {
        int idxs[kSettingCount];
        g_set.tab = tab;
        g_set.sel = SelSkip(idxs, TabItems(tab, idxs), 0, 1);
        g_set.first = 0;
        if (tab == kVRMenuNetTab && netViewOverride >= 0) g_set.netView = netViewOverride;
        g_set.dirty = true;
        MaybeAutoRefreshServers(GetTickCount());
    }
}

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
    g_set.srvHover = -1;
    g_set.srvHoverJoin = false;
    g_set.srvHoverCtrl = -1;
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

static int DetectComfortPreset()
{
    if (g_cfg.cutsceneExitGlide && g_cfg.snapTurnDeg >= 25 && fabsf(g_cfg.cutsceneFollowAngle - 70.0f) < 2.0f) return 0; // Comfort
    if (g_cfg.cutsceneExitGlide && g_cfg.snapTurnDeg == 0  && fabsf(g_cfg.cutsceneFollowAngle - 60.0f) < 2.0f) return 1; // Standard
    return -1; // Custom
}

static void SettingChange(int i, int dir)
{
    const SettingItem& it = kSettings[i];
    if (IsHeader(it)) return;
    g_set.dirty = true;
    if (!it.sec) {
        if (!wcscmp(it.key, L"@preset")) {
            int cur = DetectComfortPreset();
            int nxt = (cur == 0) ? 1 : 0;
            std::wstring ini = IniFile();
            auto wr = [&](const wchar_t* sec, const wchar_t* key, const wchar_t* val) {
                WritePrivateProfileStringW(sec, key, val, ini.c_str());
            };
            if (nxt == 0) {
                wr(L"VR", L"ImmersiveHeadRot", L"0");
                wr(L"VR", L"ImmersiveVehicle", L"0");
                wr(L"VR", L"CutsceneFollowAngle", L"70");
                wr(L"VR", L"CutsceneExitGlide", L"1");
                wr(L"Input", L"SnapTurnDegrees", L"30");
                g_set.note = L"\x041F\x0440\x0435\x0441\x0435\x0442: \x041A\x041E\x041C\x0424\x041E\x0420\x0422 (\x0440\x044B\x0432\x043A\x0438 30\x00B0, \x0440\x043E\x0432\x043D\x044B\x0439 \x0433\x043E\x0440\x0438\x0437\x043E\x043D\x0442)";
                g_set.noteEn = L"Preset: COMFORT (30 deg snap turn, level horizon)";
                Log("vr: menu: comfort preset -> Comfort");
            } else {
                wr(L"VR", L"ImmersiveHeadRot", L"0");
                wr(L"VR", L"ImmersiveVehicle", L"1");
                wr(L"VR", L"CutsceneFollowAngle", L"60");
                wr(L"VR", L"CutsceneExitGlide", L"1");
                wr(L"Input", L"SnapTurnDegrees", L"0");
                g_set.note = L"\x041F\x0440\x0435\x0441\x0435\x0442: \x0421\x0422\x0410\x041D\x0414\x0410\x0420\x0422 (\x043F\x043B\x0430\x0432\x043D\x044B\x0439 \x043F\x043E\x0432\x043E\x0440\x043E\x0442, \x0440\x043E\x0432\x043D\x044B\x0439 \x0433\x043E\x0440\x0438\x0437\x043E\x043D\x0442)";
                g_set.noteEn = L"Preset: STANDARD (smooth turn, level horizon)";
                Log("vr: menu: comfort preset -> Standard");
            }
            g_set.noteAt = GetTickCount();
            ConfigReloadIfChanged();
            SettingsLoad();
            VRHaptic(1, 0.5f, 0.06f);
            return;
        }
        if (!wcscmp(it.key, L"@lang")) {   // English <-> Russian, kept in the ini
            g_cfg.english = !g_cfg.english;
            WritePrivateProfileStringW(L"General", L"Language", g_cfg.english ? L"en" : L"ru", IniFile().c_str());
            g_wheel.dirty = true;
            Log("vr: menu: language %s", g_cfg.english ? "en" : "ru");
        } else if (!wcscmp(it.key, L"@tpose")) {
            SettingsClose();
            g_in.afterMenu = true;
            TPoseToggle(true);
            return;
        } else if (!wcscmp(it.key, L"@cutscenemode")) {
            int nm = CameraCycleCutsceneMode();
            if (nm < 0) {
                g_set.note = L"\x041D\x0435\x0442 \x0430\x043A\x0442\x0438\x0432\x043D\x043E\x0439/\x043F\x043E\x0441\x043B\x0435\x0434\x043D\x0435\x0439 \x043A\x0430\x0442\x0441\x0446\x0435\x043D\x044B";
                g_set.noteEn = L"No active or recent cutscene yet";
                g_set.noteAt = GetTickCount();
                VRHaptic(1, 0.2f, 0.15f);
            } else {
                VRHaptic(1, 0.45f, 0.05f);
            }
            return;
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
        } else if (!wcscmp(it.key, L"@seat")) {   // the vehicle seat adjustment (Menu + B in vehicle or T-Rex form)
            if (!WeaponsVehicleForm() && !WeaponsTRexForm()) {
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
        } else if (!wcscmp(it.key, L"@net_mode")) {
            NetUiStepMode(dir);
        } else if (!wcscmp(it.key, L"@net_map")) {
            NetUiStepMap(dir);
        } else if (!wcscmp(it.key, L"@net_host")) {
            VRCloseOverlaysOnTravel();
            NetUiHost();
            SettingsSetTab(kVRMenuNetTab, 2);
            g_set.note = L"\x0421\x0435\x0440\x0432\x0435\x0440 \x0437\x0430\x043F\x0443\x0449\x0435\x043D \x2014 \x0443\x043F\x0440\x0430\x0432\x043B\x044F\x0439\x0442\x0435 \x043A\x0430\x0440\x0442\x043E\x0439 \x0438 \x0440\x0435\x0436\x0438\x043C\x043E\x043C \x0437\x0434\x0435\x0441\x044C";
            g_set.noteEn = L"Server created \x2014 manage mode & map here";
            g_set.noteAt = GetTickCount();
        } else if (!wcscmp(it.key, L"@net_status")) {
            NetUiRefreshServers();
        } else if (!wcscmp(it.key, L"@net_invite")) {
            NetUiInvite();
        } else if (!wcscmp(it.key, L"@net_direct")) {
            NetUiDirectJoin();
            SettingsClose();
        } else if (!wcscmp(it.key, L"@net_leave")) {
            NetUiLeave();
        }
        VRHaptic(1, 0.4f, 0.04f);
        return;
    }
    float& v = g_set.value[i];
    if (IsSwitch(it)) v = v > 0.5f ? 0.0f : 1.0f;   // a switch: any press flips it
    else v = std::min(std::max(roundf((v + dir * it.step) / it.step) * it.step, it.lo), it.hi);
    if (it.key && !wcscmp(it.key, L"NetUseTcpDriver")) NetSetTcpDriver(v > 0.5f);
    wchar_t b[32];
    swprintf_s(b, it.step >= 1.0f ? L"%.0f" : L"%.2f", v);
    // a calibration is the character's own (headset feedback 2026-11-17, item 19): [Character.<name>]
    std::wstring csec = ConfigCharacterSection();
    const wchar_t* sec = !csec.empty() && !wcscmp(it.sec, L"VR") && ConfigCharacterKey(it.key) ? csec.c_str() : it.sec;
    WritePrivateProfileStringW(sec, it.key, b, IniFile().c_str());
    ConfigReloadIfChanged();
    Log("vr: menu: [%ls] %ls = %ls", sec, it.key, b);
    VRHaptic(1, 0.2f, 0.02f);
}

static void SettingsUpdatePointerAndClick(DWORD now, bool ptrValid, float u, float v, bool clickDown, bool allowHaptics)
{
    SettingsMenu& m = g_set;
    bool was = m.ptr;
    m.ptr = ptrValid;
    if (ptrValid) { m.u = u; m.v = v; }

    const bool isHosting = NetIsHostingServer();
    if (m.tab == kVRMenuNetTab && m.netView == 2 && !isHosting) m.netView = 0;
    const bool srvMode = (m.tab == kVRMenuNetTab && m.netView == 0);
    const bool mySrvMode = (m.tab == kVRMenuNetTab && m.netView == 2);
    const int rowTop = (m.tab == kVRMenuNetTab) ? kNetHostTop : kMenuTop;
    const int visRows = mySrvMode ? 5 : (m.tab == kVRMenuNetTab) ? kNetHostRows : kMenuRows;
    int idxs[kSettingCount];
    int tabN = mySrvMode ? 5 : TabItems(m.tab, idxs);
    if (m.sel >= tabN) m.sel = std::max(0, tabN - 1);
    if (!mySrvMode) m.sel = SelSkip(idxs, tabN, m.sel, 1);   // never on a section title
    if (m.first > std::max(0, tabN - visRows)) m.first = std::max(0, tabN - visRows);

    NetUiState netSt;
    std::vector<NetServerEntry> srvs;
    int srvN = 0;
    if (srvMode) {
        netSt = NetGetUiState();
        srvs = FilterNetServers(netSt);
        srvN = (int)srvs.size();
        if (m.srvSel >= srvN) m.srvSel = std::max(0, srvN - 1);
        if (m.srvFirst > std::max(0, srvN - kSrvVisRows)) m.srvFirst = std::max(0, srvN - kSrvVisRows);
    }

    int hover = -1, hoverTab = -1, srvHover = -1, srvHoverCtrl = -1;
    bool hoverClose = false, srvHoverJoin = false;
    if (m.ptr) {
        int px = (int)(m.u * kSetW), py = (int)(m.v * kSetH);
        if (py >= 10 && py <= 46 && px >= (int)kSetW - 122 && px <= (int)kSetW - 20) {
            hoverClose = true;
        } else if (py >= kMenuTabY && py < kMenuTabY + kMenuTabH && px >= 20 && px < (int)kSetW - 20) {
            int tw = ((int)kSetW - 40) / kMenuTabCount;
            int ti = (px - 20) / tw;
            if (ti >= 0 && ti < kMenuTabCount) hoverTab = ti;
        } else if (m.tab == kVRMenuNetTab && py >= kNetSubY && py <= kNetSubY + kNetSubH) {
            if (isHosting) {
                if (px >= 20 && px <= 146) srvHoverCtrl = 0;
                else if (px >= 150 && px <= 246) srvHoverCtrl = 1;
                else if (px >= 250 && px <= 356) srvHoverCtrl = 18;
                else if (srvMode) {
                    if (px >= 364 && px <= 408) srvHoverCtrl = 2;
                    else if (px >= 412 && px <= 474) srvHoverCtrl = 3;
                    else if (px >= 478 && px <= 524) srvHoverCtrl = 4;
                    else if (px >= 528 && px <= 572) srvHoverCtrl = 5;
                    else if (px >= 578 && px <= 740) srvHoverCtrl = 6;
                }
            } else {
                if (px >= 20 && px <= 186) srvHoverCtrl = 0;
                else if (px >= 192 && px <= 346) srvHoverCtrl = 1;
                else if (srvMode) {
                    if (px >= 362 && px <= 414) srvHoverCtrl = 2;
                    else if (px >= 418 && px <= 484) srvHoverCtrl = 3;
                    else if (px >= 488 && px <= 540) srvHoverCtrl = 4;
                    else if (px >= 544 && px <= 590) srvHoverCtrl = 5;
                    else if (px >= 600 && px <= 740) srvHoverCtrl = 6;
                }
            }
        } else if (mySrvMode) {
            if (py >= 228 && py <= 274) {
                if (px >= 340 && px <= 388) srvHoverCtrl = 11;
                else if (px >= 686 && px <= 734) srvHoverCtrl = 12;
                else if (px >= 20 && px <= 734) hover = 0;
            } else if (py >= 284 && py <= 330) {
                if (px >= 340 && px <= 388) srvHoverCtrl = 13;
                else if (px >= 686 && px <= 734) srvHoverCtrl = 14;
                else if (px >= 20 && px <= 734) hover = 1;
            } else if (py >= 346 && py <= 396) {
                if (px >= 20 && px <= 366) { srvHoverCtrl = 15; hover = 2; }
                else if (px >= 376 && px <= 554) { srvHoverCtrl = 16; hover = 3; }
                else if (px >= 564 && px <= 740) { srvHoverCtrl = 17; hover = 4; }
            }
        } else if (srvMode) {
            if (py >= kSrvTop && py < kSrvTop + kSrvVisRows * kSrvRowH && px >= 20 && px <= 734) {
                int r = (py - kSrvTop) / kSrvRowH;
                if (r >= 0 && r < kSrvVisRows && m.srvFirst + r < srvN) {
                    srvHover = m.srvFirst + r;
                    srvHoverJoin = (px >= 640 && px <= 728);
                }
            } else if (srvN == 0 && !netSt.busy && py >= 326 && py <= 364 && px >= 250 && px <= 510) {
                srvHoverCtrl = 10;
            } else if (py >= 448 && py <= 480) {
                if (px >= 468 && px <= 510) srvHoverCtrl = 7;
                else if (px >= 590 && px <= 632) srvHoverCtrl = 8;
                else if (px >= 640 && px <= 740) srvHoverCtrl = 9;
            }
        } else if (px >= 18 && px <= kSetW - 24) {
            int row = (int)floorf((py - rowTop) / (float)kMenuRowH);
            if (row >= 0 && row < visRows && m.first + row < tabN && !IsHeader(kSettings[idxs[m.first + row]]))
                hover = m.first + row;
        }
    }
    if (m.noteAt && now - m.noteAt > 4000u) { m.noteAt = 0; m.note = nullptr; m.noteEn = nullptr; m.dirty = true; }
    if (hover != m.hover || hoverTab != m.hoverTab || hoverClose != m.hoverClose ||
        srvHover != m.srvHover || srvHoverJoin != m.srvHoverJoin || srvHoverCtrl != m.srvHoverCtrl ||
        (xr.running && (m.ptr || was))) {
        m.hover = hover; m.hoverTab = hoverTab; m.hoverClose = hoverClose;
        m.srvHover = srvHover; m.srvHoverJoin = srvHoverJoin; m.srvHoverCtrl = srvHoverCtrl;
        m.dirty = true;
    }
    if (clickDown && !m.trigWas) {
        if (hoverClose) { SettingsClose(); m.trigWas = clickDown; return; }
        if (hoverTab >= 0 && hoverTab != m.tab) {
            SettingsSetTab(hoverTab);
            if (allowHaptics) VRHaptic(1, 0.25f, 0.025f);
        } else if (m.tab == kVRMenuNetTab && srvHoverCtrl >= 0) {
            if (srvHoverCtrl == 0) {
                m.netView = 0; m.dirty = true; MaybeAutoRefreshServers(now);
                if (allowHaptics) VRHaptic(1, 0.25f, 0.025f);
            } else if (srvHoverCtrl == 1 || srvHoverCtrl == 10) {
                m.netView = 1; m.sel = 0; m.first = 0; m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.25f, 0.025f);
            } else if (srvHoverCtrl == 18 && isHosting) {
                SyncMyServerSelection();
                m.netView = 2; m.sel = 0; m.first = 0; m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.25f, 0.025f);
            } else if (srvHoverCtrl == 11 || srvHoverCtrl == 12) {
                StepMyServerMode(srvHoverCtrl == 12 ? 1 : -1); m.sel = 0; m.dirty = true;
                NetUiState ns = NetGetUiState();
                Log("vr: menu: my server step mode -> %d", ns.selMode);
                if (allowHaptics) VRHaptic(1, 0.25f, 0.025f);
            } else if (srvHoverCtrl == 13 || srvHoverCtrl == 14) {
                NetUiStepMap(srvHoverCtrl == 14 ? 1 : -1); m.sel = 1; m.dirty = true;
                NetUiState ns = NetGetUiState();
                Log("vr: menu: my server step map -> %d (mode=%d)", ns.selMap, ns.selMode);
                if (allowHaptics) VRHaptic(1, 0.25f, 0.025f);
            } else if (srvHoverCtrl == 15) {
                NetUiState ns = NetGetUiState();
                Log("vr: menu: my server apply (mode=%d map=%d)", ns.selMode, ns.selMap);
                NetUiUpdateServer();
                m.sel = 2;
                if (allowHaptics) VRHaptic(1, 0.5f, 0.06f);
                SettingsClose();
                m.trigWas = clickDown;
                return;
            } else if (srvHoverCtrl == 16) {
                NetUiInvite(); m.sel = 3; m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.35f, 0.04f);
            } else if (srvHoverCtrl == 17) {
                NetUiLeave(); m.netView = 0; m.sel = 0; m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.45f, 0.05f);
            } else if (srvHoverCtrl >= 2 && srvHoverCtrl <= 5) {
                NetUiSetServerFilter(srvHoverCtrl - 2);
                m.srvSel = 0; m.srvFirst = 0; m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.2f, 0.02f);
            } else if (srvHoverCtrl == 6) {
                m.lastSrvRefreshAt = now;
                NetUiRefreshServers();
                m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.35f, 0.03f);
            } else if (srvHoverCtrl == 7) {
                m.srvFirst = std::max(0, m.srvFirst - kSrvVisRows); m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.2f, 0.02f);
            } else if (srvHoverCtrl == 8) {
                m.srvFirst = std::min(std::max(0, srvN - kSrvVisRows), m.srvFirst + kSrvVisRows); m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.2f, 0.02f);
            } else if (srvHoverCtrl == 9 && srvMode && m.srvSel >= 0 && m.srvSel < srvN) {
                if (NetUiConnectServer(srvs[m.srvSel].id)) {
                    if (allowHaptics) VRHaptic(1, 0.5f, 0.06f);
                    SettingsClose(); m.trigWas = clickDown; return;
                }
                if (allowHaptics) VRHaptic(1, 0.25f, 0.05f);
            }
        } else if (srvMode && srvHover >= 0 && srvHover < srvN) {
            if (srvHoverJoin || srvHover == m.srvSel) {
                m.srvSel = srvHover;
                if (NetUiConnectServer(srvs[srvHover].id)) {
                    if (allowHaptics) VRHaptic(1, 0.5f, 0.06f);
                    SettingsClose(); m.trigWas = clickDown; return;
                }
                if (allowHaptics) VRHaptic(1, 0.25f, 0.05f);
            } else {
                m.srvSel = srvHover; m.dirty = true;
                if (allowHaptics) VRHaptic(1, 0.2f, 0.02f);
            }
        } else if (mySrvMode && hover >= 0) {
            m.sel = hover;
            if (hover == 0) StepMyServerMode(1);
            else if (hover == 1) NetUiStepMap(1);
            m.dirty = true;
        } else if (!srvMode && !mySrvMode && hover >= 0 && hover < tabN) {
            m.sel = hover;
            int gi = idxs[hover];
            const SettingItem& it = kSettings[gi];
            int x = (int)(m.u * kSetW);
            if (!it.sec || IsSwitch(it) || x >= kMenuValueX) SettingChange(gi, x < kMenuValueX + 95 ? -1 : 1);
        }
    }
    m.trigWas = clickDown;
}

static void SettingsUpdate(DWORD now)
{
    SettingsMenu& m = g_set;
    if ((int)(now - m.openedAt) > 180000) { SettingsClose(); return; }   // (left open: back to the game after 3 min; signed diff avoids 1ms tick underflow!)
    if (m.note && (int)(now - m.noteAt) > 4000) { m.note = m.noteEn = nullptr; m.dirty = true; }
    XrTime t = g_lastDisplayTime.load();
    // the right hand's ray onto the panel (its front, +Z, faces the player)
    XrPosef aim;
    int ptrH = g_menuHand.load();
    auto rayPanel = [&](int h, float& outU, float& outV) -> bool {
        if (!xr.aimSpace[h] || !LocateSpace(xr.aimSpace[h], t, aim)) return false;
        XrVector3f d = QRotate(aim.orientation, { 0, 0, -1 }), nrm = QRotate(m.panel.orientation, { 0, 0, 1 });
        float den = d.x * nrm.x + d.y * nrm.y + d.z * nrm.z;
        const XrVector3f& c = m.panel.position;
        if (den < -1e-3f) {
            float k = ((c.x - aim.position.x) * nrm.x + (c.y - aim.position.y) * nrm.y + (c.z - aim.position.z) * nrm.z) / den;
            XrVector3f hit = { aim.position.x + d.x * k, aim.position.y + d.y * k, aim.position.z + d.z * k };
            XrQuaternionf inv = { -m.panel.orientation.x, -m.panel.orientation.y, -m.panel.orientation.z, m.panel.orientation.w };
            XrVector3f lp = QRotate(inv, { hit.x - c.x, hit.y - c.y, hit.z - c.z });
            outU = lp.x / (kSetW / 1000.0f) + 0.5f; outV = 0.5f - lp.y / (kSetH / 1000.0f);
            if (k > 0 && k < 5 && outU > -0.05f && outU < 1.05f && outV > -0.05f && outV < 1.05f) return true;
        }
        return false;
    };
    float ru = 0, rv = 0;
    bool hitPtr = false;
    if (rayPanel(ptrH, ru, rv)) {
        hitPtr = true;
    } else if (rayPanel(ptrH ^ 1, ru, rv)) {
        ptrH ^= 1; g_menuHand = ptrH;
        hitPtr = true;
    }
    bool trig = GetFloat(xr.trigger[ptrH]) > 0.7f || GetFloat(xr.trigger[ptrH ^ 1]) > 0.7f;
    SettingsUpdatePointerAndClick(now, hitPtr, ru, rv, trig, true);
    if (!m.open) return;

    const bool isHosting = NetIsHostingServer();
    if (m.tab == kVRMenuNetTab && m.netView == 2 && !isHosting) m.netView = 0;
    const bool srvMode = (m.tab == kVRMenuNetTab && m.netView == 0);
    const bool mySrvMode = (m.tab == kVRMenuNetTab && m.netView == 2);
    const int visRows = mySrvMode ? 5 : (m.tab == kVRMenuNetTab) ? kNetHostRows : kMenuRows;
    int idxs[kSettingCount];
    int tabN = mySrvMode ? 5 : TabItems(m.tab, idxs);
    NetUiState netSt;
    std::vector<NetServerEntry> srvs;
    int srvN = 0;
    if (srvMode) {
        netSt = NetGetUiState();
        srvs = FilterNetServers(netSt);
        srvN = (int)srvs.size();
    }
    // A presses the picked item (or connects to selected server in Server Browser / applies My Server action)
    bool a = GetBool(xr.btn[kA]);
    if (a && !m.aWas) {
        if (srvMode) {
            if (m.srvSel >= 0 && m.srvSel < srvN && NetUiConnectServer(srvs[m.srvSel].id)) {
                VRHaptic(1, 0.5f, 0.06f);
                SettingsClose(); m.aWas = a; return;
            }
        } else if (mySrvMode) {
            if (m.sel == 0) {
                StepMyServerMode(1);
                NetUiState ns = NetGetUiState();
                Log("vr: menu: my server step mode -> %d", ns.selMode);
            } else if (m.sel == 1) {
                NetUiStepMap(1);
                NetUiState ns = NetGetUiState();
                Log("vr: menu: my server step map -> %d (mode=%d)", ns.selMap, ns.selMode);
            } else if (m.sel == 2) {
                NetUiState ns = NetGetUiState();
                Log("vr: menu: my server apply (mode=%d map=%d)", ns.selMode, ns.selMap);
                NetUiUpdateServer();
                VRHaptic(1, 0.5f, 0.06f);
                SettingsClose();
                m.aWas = a;
                return;
            } else if (m.sel == 3) {
                NetUiInvite();
            } else if (m.sel == 4) {
                NetUiLeave(); m.netView = 0; m.sel = 0;
            }
            m.dirty = true;
        } else if (m.sel >= 0 && m.sel < tabN && !IsHeader(kSettings[idxs[m.sel]])) {
            SettingChange(idxs[m.sel], 1);
        }
    }
    m.aWas = a;
    if (!m.open) return;
    // Sticks: left up/down = pick, left left/right = change value/filter, right up/down = scroll, right left/right = switch tabs
    XrVector2f ls = GetStick(xr.stick[0]), rs = GetStick(xr.stick[1]);
    float th = 0.6f * std::min(std::max(g_cfg.stickOuterDeadzone, 0.4f), 1.0f);
    int dir = ls.y > th ? 1 : ls.y < -th ? 2 : ls.x > th ? 3 : ls.x < -th ? 4 :
              rs.y > th ? 5 : rs.y < -th ? 6 : rs.x > th ? 7 : rs.x < -th ? 8 : 0;
    if (!dir) { m.heldDir = 0; return; }
    if (dir == m.heldDir && now < m.repeatAt) return;
    m.repeatAt = now + (dir == m.heldDir ? 120 : 380);
    m.heldDir = dir;
    if (dir == 7 || dir == 8) {
        SettingsSetTab((m.tab + (dir == 7 ? 1 : kMenuTabCount - 1)) % kMenuTabCount);
        VRHaptic(1, 0.25f, 0.025f);
    } else if (srvMode) {
        if (dir == 1 && srvN > 0) m.srvSel = (m.srvSel + srvN - 1) % srvN;
        else if (dir == 2 && srvN > 0) m.srvSel = (m.srvSel + 1) % srvN;
        else if (dir == 3 || dir == 4) {
            NetUiSetServerFilter((netSt.serverFilter + (dir == 3 ? 1 : 3)) % 4);
            m.srvSel = 0; m.srvFirst = 0;
        }
        else if (dir == 5) m.srvFirst = std::max(m.srvFirst - 1, 0);
        else if (dir == 6) m.srvFirst = std::min(m.srvFirst + 1, std::max(srvN - kSrvVisRows, 0));
        if (dir <= 2) {
            if (m.srvSel < m.srvFirst) m.srvFirst = m.srvSel;
            if (m.srvSel >= m.srvFirst + kSrvVisRows) m.srvFirst = m.srvSel - kSrvVisRows + 1;
        }
    } else if (mySrvMode) {
        if (dir == 1) m.sel = (m.sel + 4) % 5;
        else if (dir == 2) m.sel = (m.sel + 1) % 5;
        else if (dir == 3 || dir == 4) {
            if (m.sel == 0) StepMyServerMode(dir == 3 ? 1 : -1);
            else if (m.sel == 1) NetUiStepMap(dir == 3 ? 1 : -1);
        }
    } else {
        if (dir == 1 && tabN > 0) m.sel = SelSkip(idxs, tabN, (m.sel + tabN - 1) % tabN, -1);   // over section titles
        else if (dir == 2 && tabN > 0) m.sel = SelSkip(idxs, tabN, (m.sel + 1) % tabN, 1);
        else if (dir == 5) m.first = std::max(m.first - 1, 0);
        else if (dir == 6) m.first = std::min(m.first + 1, std::max(tabN - visRows, 0));
        else if (m.sel >= 0 && m.sel < tabN &&
                 (kSettings[idxs[m.sel]].sec || (kSettings[idxs[m.sel]].key && !wcsncmp(kSettings[idxs[m.sel]].key, L"@net_", 5))))
            SettingChange(idxs[m.sel], dir == 3 ? 1 : -1);
        if (dir <= 2) SelInView(idxs, tabN, visRows);
    }
    m.dirty = true;
}

// Cybertronian chamfered holographic VR settings panel with category tabs, neon toggles & progress sliders
static bool RenderSettingsPixels(std::vector<uint32_t>& px, bool wantRgba)
{
    SettingsMenu& m = g_set;
    static uint32_t s_lastNetVer = 0;
    uint32_t curNetVer = NetUiVersion();
    if (m.open && m.tab == kVRMenuNetTab && curNetVer != s_lastNetVer) { s_lastNetVer = curNetVer; m.dirty = true; }
    int mode = m.open ? 0 : g_tpose.active ? 3 : g_seatCal.active ? 2 : 1;
    if (mode != m.drawn) m.dirty = true;
    if (m.dirty || px.empty()) {
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)kSetW, -(LONG)kSetH, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return false; }
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        const int W = (int)kSetW, H = (int)kSetH, cut = 18;
        // Transparent black exterior (alpha=0 outside chamfered octagon)
        memset(bits, 0, (size_t)W * H * 4);
        auto drawChamfer = [&](int x0, int y0, int x1, int y1, int c, COLORREF fill, COLORREF border, int penW) {
            POINT pts[8] = {
                { x0 + c, y0 }, { x1 - c, y0 }, { x1, y0 + c }, { x1, y1 - c },
                { x1 - c, y1 }, { x0 + c, y1 }, { x0, y1 - c }, { x0, y0 + c }
            };
            HBRUSH br = CreateSolidBrush(fill);
            HPEN pn = penW > 0 ? CreatePen(PS_SOLID, penW, border) : (HPEN)GetStockObject(NULL_PEN);
            HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
            Polygon(dc, pts, 8);
            SelectObject(dc, op); SelectObject(dc, ob);
            DeleteObject(br); if (penW > 0) DeleteObject(pn);
        };
        // Outer Cybertronian Teletraan-1 petrol-teal holo shell + mint-aqua border (1:1 TFOC palette)
        drawChamfer(2, 2, W - 3, H - 3, cut, RGB(10, 26, 30), RGB(84, 232, 224), 3);
        drawChamfer(7, 7, W - 8, H - 8, cut - 4, RGB(13, 33, 38), RGB(38, 108, 114), 1);
        // Subtle header banner + glowing mint-aqua Teletraan-1 tech corner brackets
        {
            RECT hdr = { 12, 10, W - 12, 50 };
            HBRUSH hb = CreateSolidBrush(RGB(16, 42, 48));
            FillRect(dc, &hdr, hb); DeleteObject(hb);
            HPEN ap = CreatePen(PS_SOLID, 3, RGB(136, 248, 242));
            HGDIOBJ op = SelectObject(dc, ap);
            MoveToEx(dc, cut + 4, 4, nullptr); LineTo(dc, cut + 74, 4);
            MoveToEx(dc, W - cut - 74, 4, nullptr); LineTo(dc, W - cut - 4, 4);
            MoveToEx(dc, cut + 4, H - 5, nullptr); LineTo(dc, cut + 74, H - 5);
            MoveToEx(dc, W - cut - 74, H - 5, nullptr); LineTo(dc, W - cut - 4, H - 5);
            SelectObject(dc, op); DeleteObject(ap);
        }

        HFONT title = CreateFontW(-32, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT tabFont = CreateFontW(-21, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT body = CreateFontW(-23, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT smallF = CreateFontW(-19, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT tinyF = CreateFontW(-17, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HGDIOBJ oldFont = SelectObject(dc, title);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(234, 255, 252));
        RECT rt = { 24, 13, W - 135, 48 };
        wchar_t setTitle[96];
        {
            std::wstring cs = ConfigCharacterSection();
            const wchar_t* t = Tr(L"\x041A\x0418\x0411\x0415\x0420\x0422\x0420\x041E\x041D  //  VR", L"CYBERTRON  //  VR");
            if (cs.size() > 10) _snwprintf_s(setTitle, _TRUNCATE, L"%ls  \x00B7  %ls", t, cs.c_str() + 10);
            else wcscpy_s(setTitle, t);
        }
        DrawTextW(dc, mode == 3 ? Tr(L"\x041A\x0410\x041B\x0418\x0411\x0420\x041E\x0412\x041A\x0410 \x0422\x0415\x041B\x0410 (T-\x041F\x041E\x0417\x0410)", L"BODY AUTO-CALIBRATION (T-POSE)")
                      : mode == 2 ? (g_seatCal.which ? Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0410 \x0412\x0418\x0414\x0410 \x0421\x0417\x0410\x0414\x0418", L"CHASE CAMERA ADJUSTMENT")
                                                   : Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0410 \x041C\x0415\x0421\x0422\x0410", L"SEAT ADJUSTMENT"))
                      : mode ? Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0410 \x0425\x0412\x0410\x0422\x0410", L"GRIP ADJUSTMENT")
                      : setTitle, -1, &rt, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        if (!mode) {
            // Top-right chamfered EXIT button
            drawChamfer(W - 122, 13, W - 20, 45, 7, m.hoverClose ? RGB(220, 62, 42) : RGB(42, 22, 26), RGB(255, 100, 72), 2);
            SelectObject(dc, tabFont);
            SetTextColor(dc, m.hoverClose ? RGB(255, 255, 255) : RGB(255, 165, 145));
            RECT rc = { W - 122, 15, W - 20, 44 };
            DrawTextW(dc, Tr(L"\x2715 \x0412\x042B\x0425\x041E\x0414", L"\x2715 EXIT"), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            // Cybertronian category tabs
            const int tw = (W - 40) / kMenuTabCount;
            for (int ti = 0; ti < kMenuTabCount; ti++) {
                const int tx0 = 20 + ti * tw, tx1 = tx0 + tw - 6;
                const bool act = (ti == m.tab), hov = (ti == m.hoverTab);
                COLORREF fill = act ? RGB(255, 140, 32) : hov ? RGB(26, 68, 92) : RGB(14, 32, 46);
                COLORREF brd  = act ? RGB(255, 210, 120) : hov ? RGB(80, 220, 255) : RGB(36, 118, 154);
                drawChamfer(tx0, kMenuTabY, tx1, kMenuTabY + kMenuTabH, 8, fill, brd, act ? 2 : 1);
                SetTextColor(dc, act ? RGB(18, 10, 4) : hov ? RGB(230, 250, 255) : RGB(135, 210, 238));
                RECT rtab = { tx0, kMenuTabY + 2, tx1, kMenuTabY + kMenuTabH - 2 };
                DrawTextW(dc, Tr(kMenuTabRu[ti], kMenuTabEn[ti]), -1, &rtab, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
        }

        SelectObject(dc, body);
        int y = mode ? 62 : kMenuTop;
        if (mode == 3) {   // VRChat / Boneworks T-Pose body & arm-span auto-calibration
            wchar_t liveRu[128], liveEn[128];
            const float armEst = fminf(fmaxf((g_tpose.liveSpan * 0.78f) * 0.50f, 0.42f), 0.92f);
            swprintf_s(liveRu, L"\x0420\x0430\x0437\x043C\x0430\x0445: %.2f \x043C  \x00B7  \x0420\x0443\x043A\x0430: %.2f \x043C  \x00B7  \x0413\x043B\x0430\x0437\x0430: %.2f \x043C", g_tpose.liveSpan, armEst, g_tpose.liveEyeH);
            swprintf_s(liveEn, L"Arm span: %.2f m  \x00B7  Arm: %.2f m  \x00B7  Eye height: %.2f m", g_tpose.liveSpan, armEst, g_tpose.liveEyeH);
            const wchar_t* const ru[] = {
                L"1. \x0412\x0441\x0442\x0430\x043D\x044C\x0442\x0435 \x0440\x043E\x0432\x043D\x043E \x0438 \x0441\x043C\x043E\x0442\x0440\x0438\x0442\x0435 \x0432\x043F\x0435\x0440\x0451\x0434",
                L"2. \x0420\x0430\x0437\x0432\x0435\x0434\x0438\x0442\x0435 \x043E\x0431\x0435 \x0440\x0443\x043A\x0438 \x0432 \x0441\x0442\x043E\x0440\x043E\x043D\x044B (\x0432 T-\x043F\x043E\x0437\x0443)",
                L"3. \x041D\x0430\x0436\x043C\x0438\x0442\x0435 \x041E\x0411\x0410 \x041A\x0423\x0420\x041A\x0410 (LT + RT) \x0438\x043B\x0438 A",
                L"",
                liveRu,
                L"",
                L"\x0410\x0432\x0442\x043E\x043C\x0430\x0442\x0438\x0447\x0435\x0441\x043A\x0438 \x0441\x043E\x0445\x0440\x0430\x043D\x0438\x0442 \x0440\x043E\x0441\x0442, \x0434\x043B\x0438\x043D\x0443 \x0440\x0443\x043A \x0438 \x043F\x043B\x0435\x0447\x0438",
                L"B \x2014 \x043E\x0442\x043C\x0435\x043D\x0430",
            };
            const wchar_t* const en[] = {
                L"1. Stand straight and look forward",
                L"2. Spread both arms wide out to your sides (T-Pose)",
                L"3. Press BOTH TRIGGERS (LT + RT) or A to capture",
                L"",
                liveEn,
                L"",
                L"Automatically saves PlayerHeight, ArmLength & ShoulderWidth",
                L"B \x2014 cancel",
            };
            static const COLORREF col[] = { RGB(245, 245, 245), RGB(255, 214, 150), RGB(140, 235, 160), RGB(245, 245, 245),
                                            RGB(64, 235, 255), RGB(245, 245, 245), RGB(160, 210, 235), RGB(255, 150, 130) };
            for (int i = 0; i < 8; i++) {
                SetTextColor(dc, col[i]);
                RECT rl = { 24, y, W - 24, y + 28 };
                DrawTextW(dc, Tr(ru[i], en[i]), -1, &rl, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                y += 30;
            }
        } else if (mode == 2) {   // the seat adjustment's instructions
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
                RECT rl = { 24, y, W - 24, y + 28 };
                DrawTextW(dc, Tr(ru[i], en[i]), -1, &rl, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                y += 30;
            }
        } else if (mode) {   // the grip adjustment instructions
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
            const bool rot = g_calib.rotate;
            const int sm = g_calib.stickMode;
            for (int i = 0; i < 8; i++) {
                SetTextColor(dc, i == 5 ? (sm == 1 ? RGB(255, 120, 100) : sm == 2 ? RGB(64, 235, 255) : col[i]) : col[i]);
                RECT rl = { 24, y, W - 24, y + 28 };
                const wchar_t* line = i == 5 ? (sm == 1 ?
                    Tr(L"R3 \x2014 \x041D\x0410\x041F\x0420\x0410\x0412\x041B\x0415\x041D\x0418\x0415 (\x043A\x0440\x0430\x0441\x043D\x0430\x044F \x043B\x0438\x043D\x0438\x044F) | \x041B\x0421 \x0432\x043B\x0435\x0432\x043E/\x0432\x043F\x0440\x0430\x0432\x043E \x2014 \x043D\x0430\x043A\x043B\x043E\x043D \x0441\x043D\x0430\x0440\x044F\x0434\x0430", L"R3 \x2014 AIM DIR (red) | LS L/R: proj tilt (cyan bar)") :
                    sm == 2 ?
                    Tr(L"R3 \x2014 \x0422\x041E\x0427\x041A\x0410 \x041F\x0423\x041B\x042C (\x041F\x0421 \x0432\x0431\x043E\x043A/\x0432\x0432\x0435\x0440\x0445, \x041B\x0421 \x0432\x043F\x0435\x0440\x0451\x0434, \x041B\x0421 \x0432\x043B./\x0432\x043F\x0440. \x2014 \x043D\x0430\x043A\x043B\x043E\x043D)", L"R3 \x2014 BULLET ORIGIN (RS X/Y, LS fwd, LS L/R: proj tilt)") :
                    Tr(L"\x0421\x0442\x0438\x043A\x0438 \x2014 \x043F\x043E\x0432\x043E\x0440\x043E\x0442 \x043E\x0440\x0443\x0436\x0438\x044F; R3 \x2014 \x043F\x0440\x0438\x0446\x0435\x043B / \x043D\x0430\x043A\x043B\x043E\x043D / \x0442\x043E\x0447\x043A\x0430 \x043F\x0443\x043B\x044C", L"Sticks \x2014 turn gun; R3 \x2014 aim dir / proj tilt / bullet origin")) :
                    i == 3 ? Tr(L"\x041B\x0435\x0432\x044B\x0439 \x0433\x0440\x0438\x043F: \x0437\x0435\x043B\x0451\x043D\x044B\x0439 \x043A\x0443\x0431 (\x0446\x0435\x0432\x044C\x0451) \x0438\x043B\x0438 \x0433\x043E\x043B\x0443\x0431\x0430\x044F \x0442\x043E\x0447\x043A\x0430 (\x043F\x0443\x043B\x0438)", L"Left grip: green cube (foregrip) or cyan dot (muzzle origin)") :
                    i == 4 ? Tr(rot ? L"B \x2014 \x043F\x043E\x0432\x043E\x0440\x043E\x0442 \x0440\x0443\x043A\x0438 \x0442\x043E\x0436\x0435: \x0412\x041A\x041B" : L"B \x2014 \x043F\x043E\x0432\x043E\x0440\x043E\x0442 \x0440\x0443\x043A\x0438 \x0442\x043E\x0436\x0435: \x0412\x042B\x041A\x041B (\x0442\x043E\x043B\x044C\x043A\x043E \x0441\x0434\x0432\x0438\x0433)", rot ? L"B \x2014 the hand's turn too: ON" : L"B \x2014 the hand's turn too: OFF (shift only)") : Tr(ru[i], en[i]);
                DrawTextW(dc, line, -1, &rl, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                y += 30;
            }
        } else {
            NetUiState netSt = (m.tab == kVRMenuNetTab) ? NetGetUiState() : NetUiState{};
            auto drawSubBtn = [&](int x0, int y0, int x1, int y1, const wchar_t* label, bool act, bool hov, COLORREF accBrd, COLORREF accFill, HFONT fnt) {
                COLORREF fCol = act ? accFill : hov ? RGB(26, 62, 82) : RGB(14, 30, 44);
                COLORREF bCol = act ? accBrd : hov ? RGB(90, 225, 255) : RGB(36, 108, 142);
                drawChamfer(x0, y0, x1, y1, 6, fCol, bCol, act ? 2 : 1);
                SelectObject(dc, fnt);
                SetTextColor(dc, act ? RGB(18, 10, 4) : hov ? RGB(238, 252, 255) : RGB(165, 224, 245));
                RECT rb = { x0 + 2, y0 + 1, x1 - 2, y1 - 1 };
                DrawTextW(dc, label, -1, &rb, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            };
            const bool isHosting = NetIsHostingServer();
            if (m.tab == kVRMenuNetTab && m.netView == 2 && !isHosting) m.netView = 0;
            auto utf8ToWide = [](const std::string& src, const wchar_t* fallback) -> std::wstring {
                if (src.empty()) return fallback ? std::wstring(fallback) : std::wstring();
                int wn = MultiByteToWideChar(CP_UTF8, 0, src.c_str(), -1, nullptr, 0);
                if (wn > 1) {
                    std::wstring out((size_t)(wn - 1), L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, src.c_str(), -1, &out[0], wn);
                    return out;
                }
                return std::wstring(src.begin(), src.end());
            };
            auto drawSteamPill = [&](int px0) {
                drawChamfer(px0, kNetSubY + 2, 740, kNetSubY + kNetSubH - 2, 6, RGB(12, 26, 38), RGB(32, 92, 122), 1);
                SelectObject(dc, tinyF);
                SetTextColor(dc, netSt.bridgeOnline ? RGB(100, 240, 255) : RGB(255, 196, 105));
                wchar_t sb[128];
                if (netSt.bridgeOnline) {
                    std::wstring wSteam = utf8ToWide(netSt.steamName, L"VR");
                    _snwprintf_s(sb, _TRUNCATE, L"Steam 480 \x00B7 %ls \x00B7 %S (%d/%d)",
                                 wSteam.c_str(), netSt.role.c_str(), netSt.members, netSt.maxMembers);
                } else {
                    wcsncpy_s(sb, Tr(L"LAN UDP 7777 (\x0431\x0435\x0437 Steam Bridge)", L"LAN UDP 7777 (offline Steam)"), _TRUNCATE);
                }
                RECT rs = { 370, kNetSubY + 2, 732, kNetSubY + kNetSubH - 2 };
                DrawTextW(dc, sb, -1, &rs, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            };
            if (m.tab == kVRMenuNetTab) {
                if (isHosting) {
                    drawSubBtn(20, kNetSubY, 146, kNetSubY + kNetSubH,
                               Tr(L"\x0421\x0415\x0420\x0412\x0415\x0420\x042B", L"SERVERS"),
                               m.netView == 0, m.srvHoverCtrl == 0, RGB(255, 210, 120), RGB(245, 145, 38), tinyF);
                    drawSubBtn(150, kNetSubY, 246, kNetSubY + kNetSubH,
                               Tr(L"\x0421\x041E\x0417\x0414\x0410\x0422\x042C", L"HOST"),
                               m.netView == 1, m.srvHoverCtrl == 1, RGB(255, 210, 120), RGB(245, 145, 38), tinyF);
                    drawSubBtn(250, kNetSubY, 356, kNetSubY + kNetSubH,
                               Tr(L"\x041C\x041E\x0419 \x0421\x0415\x0420\x0412\x0415\x0420", L"MY SERVER"),
                               m.netView == 2, m.srvHoverCtrl == 18, RGB(125, 245, 175), RGB(48, 196, 118), tinyF);
                    if (m.netView == 0) {
                        drawSubBtn(364, kNetSubY + 2, 408, kNetSubY + kNetSubH - 2, Tr(L"\x0412\x0421\x0415", L"ALL"),
                                   netSt.serverFilter == 0, m.srvHoverCtrl == 2, RGB(120, 240, 255), RGB(56, 200, 235), tinyF);
                        drawSubBtn(412, kNetSubY + 2, 474, kNetSubY + kNetSubH - 2, L"STEAM",
                                   netSt.serverFilter == 1, m.srvHoverCtrl == 3, RGB(120, 240, 255), RGB(56, 200, 235), tinyF);
                        drawSubBtn(478, kNetSubY + 2, 524, kNetSubY + kNetSubH - 2, L"LAN",
                                   netSt.serverFilter == 2, m.srvHoverCtrl == 4, RGB(125, 245, 175), RGB(72, 215, 130), tinyF);
                        drawSubBtn(528, kNetSubY + 2, 572, kNetSubY + kNetSubH - 2, L"IP",
                                   netSt.serverFilter == 3, m.srvHoverCtrl == 5, RGB(255, 205, 110), RGB(240, 160, 48), tinyF);
                        drawSubBtn(578, kNetSubY, 740, kNetSubY + kNetSubH,
                                   netSt.busy ? Tr(L"\x041F\x041E\x0418\x0421\x041A...", L"SCANNING...") : Tr(L"\x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C", L"REFRESH"),
                                   false, m.srvHoverCtrl == 6, RGB(90, 240, 255), RGB(34, 165, 200), tinyF);
                    } else {
                        drawSteamPill(364);
                    }
                } else {
                    drawSubBtn(20, kNetSubY, 186, kNetSubY + kNetSubH,
                               Tr(L"\x0421\x041F\x0418\x0421\x041E\x041A \x0421\x0415\x0420\x0412\x0415\x0420\x041E\x0412", L"SERVER LIST"),
                               m.netView == 0, m.srvHoverCtrl == 0, RGB(255, 210, 120), RGB(245, 145, 38), tinyF);
                    drawSubBtn(192, kNetSubY, 346, kNetSubY + kNetSubH,
                               Tr(L"\x0421\x041E\x0417\x0414\x0410\x0422\x042C \x0418\x0413\x0420\x0423", L"HOST / SETUP"),
                               m.netView == 1, m.srvHoverCtrl == 1, RGB(255, 210, 120), RGB(245, 145, 38), tinyF);
                    if (m.netView == 0) {
                        drawSubBtn(362, kNetSubY + 2, 414, kNetSubY + kNetSubH - 2, Tr(L"\x0412\x0421\x0415", L"ALL"),
                                   netSt.serverFilter == 0, m.srvHoverCtrl == 2, RGB(120, 240, 255), RGB(56, 200, 235), tinyF);
                        drawSubBtn(418, kNetSubY + 2, 484, kNetSubY + kNetSubH - 2, L"STEAM",
                                   netSt.serverFilter == 1, m.srvHoverCtrl == 3, RGB(120, 240, 255), RGB(56, 200, 235), tinyF);
                        drawSubBtn(488, kNetSubY + 2, 540, kNetSubY + kNetSubH - 2, L"LAN",
                                   netSt.serverFilter == 2, m.srvHoverCtrl == 4, RGB(125, 245, 175), RGB(72, 215, 130), tinyF);
                        drawSubBtn(544, kNetSubY + 2, 590, kNetSubY + kNetSubH - 2, L"IP",
                                   netSt.serverFilter == 3, m.srvHoverCtrl == 5, RGB(255, 205, 110), RGB(240, 160, 48), tinyF);
                        drawSubBtn(600, kNetSubY, 740, kNetSubY + kNetSubH,
                                   netSt.busy ? Tr(L"\x041F\x041E\x0418\x0421\x041A...", L"SCANNING...") : Tr(L"\x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C", L"REFRESH"),
                                   false, m.srvHoverCtrl == 6, RGB(90, 240, 255), RGB(34, 165, 200), tinyF);
                    } else {
                        drawSteamPill(362);
                    }
                }
            }

            if (m.tab == kVRMenuNetTab && m.netView == 0) {
                std::vector<NetServerEntry> srvs = FilterNetServers(netSt);
                const int srvN = (int)srvs.size();
                if (m.srvSel >= srvN) m.srvSel = std::max(0, srvN - 1);
                if (m.srvFirst > std::max(0, srvN - kSrvVisRows)) m.srvFirst = std::max(0, srvN - kSrvVisRows);

                // Table header bar
                drawChamfer(20, kSrvHdrY, W - 26, kSrvHdrY + kSrvHdrH, 4, RGB(14, 34, 48), RGB(32, 98, 128), 1);
                SelectObject(dc, tinyF);
                SetTextColor(dc, RGB(130, 212, 238));
                RECT ch1 = { 28, kSrvHdrY, 84, kSrvHdrY + kSrvHdrH };
                RECT ch2 = { 92, kSrvHdrY, 272, kSrvHdrY + kSrvHdrH };
                RECT ch3 = { 278, kSrvHdrY, 494, kSrvHdrY + kSrvHdrH };
                RECT ch4 = { 500, kSrvHdrY, 564, kSrvHdrY + kSrvHdrH };
                RECT ch5 = { 568, kSrvHdrY, 632, kSrvHdrY + kSrvHdrH };
                DrawTextW(dc, Tr(L"\x0422\x0418\x041F", L"SRC"), -1, &ch1, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                DrawTextW(dc, Tr(L"\x0421\x0415\x0420\x0412\x0415\x0420 / \x0425\x041E\x0421\x0422", L"SERVER / HOST"), -1, &ch2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                DrawTextW(dc, Tr(L"\x0420\x0415\x0416\x0418\x041C \x0418 \x041A\x0410\x0420\x0422\x0410", L"MODE & MAP"), -1, &ch3, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                DrawTextW(dc, Tr(L"\x0418\x0413\x0420.", L"PLR"), -1, &ch4, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                DrawTextW(dc, Tr(L"\x041F\x0418\x041D\x0413", L"PING"), -1, &ch5, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                if (srvN == 0) {
                    drawChamfer(24, kSrvTop + 12, W - 26, kSrvTop + 216, 10, RGB(11, 22, 34), RGB(26, 74, 98), 1);
                    SelectObject(dc, body);
                    SetTextColor(dc, netSt.busy ? RGB(95, 228, 255) : RGB(195, 224, 240));
                    RECT re = { 44, kSrvTop + 56, W - 44, kSrvTop + 122 };
                    const wchar_t* emptyMsg = netSt.busy
                        ? Tr(L"\x041F\x043E\x0438\x0441\x043A \x0441\x0435\x0440\x0432\x0435\x0440\x043E\x0432 Steam Spacewar, LAN \x0438 \x0441\x043E\x0445\x0440\x0430\x043D\x0451\x043D\x043D\x044B\x0445 IP...",
                             L"Scanning Steam Spacewar, LAN and saved IPs...")
                        : Tr(L"\x0421\x0435\x0440\x0432\x0435\x0440\x044B \x043D\x0435 \x043D\x0430\x0439\x0434\x0435\x043D\x044B \x2014 \x043D\x0430\x0436\x043C\x0438\x0442\x0435 \x00AB\x041E\x0431\x043D\x043E\x0432\x0438\x0442\x044C\x00BB \x0438\x043B\x0438 \x00AB\x0421\x043E\x0437\x0434\x0430\x0442\x044C \x0438\x0433\x0440\x0443\x00BB",
                             L"No servers found \x2014 click Refresh or Host Game");
                    DrawTextW(dc, emptyMsg, -1, &re, DT_CENTER | DT_WORDBREAK);
                    if (!netSt.busy) {
                        bool hovCta = (m.srvHoverCtrl == 10);
                        drawChamfer(250, 326, 510, 364, 7, hovCta ? RGB(255, 145, 38) : RGB(24, 62, 84), RGB(255, 180, 75), hovCta ? 2 : 1);
                        SelectObject(dc, tabFont);
                        SetTextColor(dc, hovCta ? RGB(18, 10, 4) : RGB(255, 222, 165));
                        RECT rcta = { 250, 326, 510, 364 };
                        DrawTextW(dc, Tr(L"+ \x0421\x041E\x0417\x0414\x0410\x0422\x042C \x0421\x0415\x0420\x0412\x0415\x0420", L"+ HOST SERVER"), -1, &rcta, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                } else {
                    for (int vis = 0; vis < kSrvVisRows && (m.srvFirst + vis) < srvN; ++vis) {
                        const int si = m.srvFirst + vis;
                        const NetServerEntry& srv = srvs[si];
                        const int ry0 = kSrvTop + vis * kSrvRowH, ry1 = ry0 + kSrvRowH - 4;
                        const bool sel = (si == m.srvSel), hot = (si == m.srvHover);
                        COLORREF rFill = sel ? RGB(34, 60, 78) : hot ? RGB(20, 44, 60) : (vis & 1 ? RGB(13, 25, 36) : RGB(10, 20, 30));
                        COLORREF rBrd  = sel ? RGB(255, 148, 42) : hot ? RGB(56, 195, 240) : RGB(18, 46, 64);
                        drawChamfer(20, ry0, W - 26, ry1, 6, rFill, rBrd, sel ? 2 : 1);
                        if (sel) {
                            RECT bar = { 21, ry0 + 3, 26, ry1 - 3 };
                            HBRUSH ab = CreateSolidBrush(RGB(255, 148, 42));
                            FillRect(dc, &bar, ab); DeleteObject(ab);
                        }

                        // Source badge
                        COLORREF bFill = RGB(16, 86, 118), bBrd = RGB(64, 225, 255), bTxt = RGB(215, 252, 255);
                        const wchar_t* bLbl = L"STEAM";
                        if (srv.source == kSrvLan) {
                            bFill = RGB(18, 92, 56); bBrd = RGB(85, 235, 145); bTxt = RGB(210, 255, 228); bLbl = L"LAN";
                        } else if (srv.source == kSrvSaved) {
                            bFill = RGB(98, 62, 18); bBrd = RGB(255, 175, 65); bTxt = RGB(255, 235, 195); bLbl = L"IP";
                        }
                        drawChamfer(28, ry0 + 4, 84, ry1 - 4, 5, bFill, bBrd, 1);
                        SelectObject(dc, tinyF);
                        SetTextColor(dc, bTxt);
                        RECT rbd = { 28, ry0 + 4, 84, ry1 - 4 };
                        DrawTextW(dc, bLbl, -1, &rbd, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                        // Server / Host name
                        SelectObject(dc, smallF);
                        SetTextColor(dc, sel ? RGB(255, 248, 228) : RGB(215, 244, 255));
                        std::wstring sName = utf8ToWide(srv.name, L"Server");
                        if (srv.isLocalSelf) sName += Tr(L" (\x0412\x044B)", L" (You)");
                        RECT rnm = { 92, ry0 + 2, 272, ry1 - 2 };
                        DrawTextW(dc, sName.c_str(), -1, &rnm, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                        // Mode & Map
                        std::wstring mmTxt = NetFormatServerModeMap(srv.mode, srv.map, srv.address, g_cfg.english != 0);
                        const bool noMap = !srv.map.empty() && srv.map != "?" && !NetHasMapPackage(srv.map.c_str());
                        SetTextColor(dc, noMap ? RGB(255, 130, 95) : srv.online ? RGB(155, 222, 245) : RGB(150, 172, 188));
                        RECT rmm = { 278, ry0 + 2, 494, ry1 - 2 };
                        DrawTextW(dc, mmTxt.c_str(), -1, &rmm, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                        // Players
                        wchar_t pBuf[24] = L"--";
                        if (srv.maxPlayers > 0) swprintf_s(pBuf, L"%d/%d", srv.players, srv.maxPlayers);
                        SetTextColor(dc, srv.maxPlayers > 0 ? RGB(220, 248, 255) : RGB(130, 154, 170));
                        RECT rpl = { 500, ry0 + 2, 564, ry1 - 2 };
                        DrawTextW(dc, pBuf, -1, &rpl, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                        // Ping
                        wchar_t pgBuf[24];
                        COLORREF pgCol = RGB(145, 215, 235);
                        if (srv.pingMs >= 0) {
                            swprintf_s(pgBuf, g_cfg.english ? L"%d ms" : L"%d \x043C\x0441", srv.pingMs);
                            pgCol = srv.pingMs < 60 ? RGB(115, 245, 160) : srv.pingMs < 140 ? RGB(255, 220, 95) : RGB(255, 138, 90);
                        } else if (srv.source == kSrvSteam) {
                            wcscpy_s(pgBuf, L"P2P");
                            pgCol = RGB(90, 225, 255);
                        } else {
                            wcscpy_s(pgBuf, L"IP");
                            pgCol = RGB(180, 195, 210);
                        }
                        SetTextColor(dc, pgCol);
                        RECT rpg = { 568, ry0 + 2, 632, ry1 - 2 };
                        DrawTextW(dc, pgBuf, -1, &rpg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                        // Per-row Join button
                        const bool hotJoin = (hot && m.srvHoverJoin);
                        const bool selfSteam = (srv.source == kSrvSteam && srv.isLocalSelf), dimBtn = selfSteam || noMap;
                        COLORREF jFill = dimBtn ? RGB(26, 40, 52) : hotJoin ? RGB(255, 165, 52) : sel ? RGB(230, 128, 28) : RGB(24, 86, 114);
                        COLORREF jBrd  = dimBtn ? RGB(64, 92, 112) : hotJoin ? RGB(255, 235, 165) : sel ? RGB(255, 200, 105) : RGB(64, 210, 250);
                        drawChamfer(640, ry0 + 3, 728, ry1 - 3, 5, jFill, jBrd, hotJoin && !dimBtn ? 2 : 1);
                        SelectObject(dc, tinyF);
                        SetTextColor(dc, dimBtn ? RGB(135, 160, 178) : (hotJoin || sel) ? RGB(18, 10, 4) : RGB(220, 250, 255));
                        RECT rjn = { 640, ry0 + 3, 728, ry1 - 3 };
                        DrawTextW(dc, noMap ? Tr(L"\x041D\x0415\x0422 \x041A\x0410\x0420\x0422\x042B", L"NO MAP")
                                            : selfSteam ? Tr(L"\x0425\x041E\x0421\x0422", L"HOST")
                                            : Tr(L"\x0412\x041E\x0419\x0422\x0418", L"JOIN"),
                                  -1, &rjn, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                    if (srvN > kSrvVisRows) {
                        int h = kSrvVisRows * kSrvRowH - 4, top = kSrvTop + h * m.srvFirst / srvN, len = std::max(24, h * kSrvVisRows / srvN);
                        RECT sb = { W - 18, top, W - 12, top + len };
                        HBRUSH hb = CreateSolidBrush(RGB(48, 200, 245));
                        FillRect(dc, &sb, hb); DeleteObject(hb);
                    }
                }

                // Bottom summary & paging bar
                drawChamfer(20, 448, 460, 480, 6, RGB(11, 24, 36), RGB(26, 78, 106), 1);
                SelectObject(dc, tinyF);
                SetTextColor(dc, RGB(155, 218, 240));
                wchar_t infoBuf[160];
                int focusIdx = (m.srvHover >= 0 && m.srvHover < srvN) ? m.srvHover : m.srvSel;
                if (focusIdx >= 0 && focusIdx < srvN) {
                    const NetServerEntry& fsrv = srvs[focusIdx];
                    if (fsrv.source == kSrvSteam) {
                        _snwprintf_s(infoBuf, _TRUNCATE, L"Steam %llu  \x00B7  %S  (%d/%d)",
                                     (unsigned long long)fsrv.lobbyId, fsrv.map.c_str(), fsrv.players, fsrv.maxPlayers);
                    } else {
                        _snwprintf_s(infoBuf, _TRUNCATE, L"IP: %S  \x00B7  %ls",
                                     fsrv.address.c_str(),
                                     fsrv.online ? Tr(L"\x041E\x043D\x043B\x0430\x0439\x043D", L"Online") : Tr(L"\x041F\x0440\x044F\x043C\x043E\x0435 \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0435\x043D\x0438\x0435", L"Direct connect"));
                    }
                } else {
                    _snwprintf_s(infoBuf, _TRUNCATE, L"Steam: %d  \x00B7  LAN: %d  \x00B7  IP: %d  (tfocvr_servers.txt)",
                                 netSt.countSteam, netSt.countLan, netSt.countSaved);
                }
                RECT rinf = { 28, 448, 452, 480 };
                DrawTextW(dc, infoBuf, -1, &rinf, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                drawSubBtn(468, 448, 510, 480, L"\x25B2", false, m.srvHoverCtrl == 7, RGB(90, 225, 255), RGB(34, 150, 190), tinyF);
                wchar_t pgRange[32];
                if (srvN == 0) wcscpy_s(pgRange, L"0 / 0");
                else swprintf_s(pgRange, L"%d-%d / %d", m.srvFirst + 1, std::min(m.srvFirst + kSrvVisRows, srvN), srvN);
                SetTextColor(dc, RGB(170, 225, 245));
                RECT rpr = { 514, 448, 586, 480 };
                DrawTextW(dc, pgRange, -1, &rpr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                drawSubBtn(590, 448, 632, 480, L"\x25BC", false, m.srvHoverCtrl == 8, RGB(90, 225, 255), RGB(34, 150, 190), tinyF);
                drawSubBtn(640, 448, 740, 480, Tr(L"\x0412\x041E\x0419\x0422\x0418", L"JOIN"),
                           srvN > 0, m.srvHoverCtrl == 9, RGB(255, 200, 100), RGB(235, 132, 30), tinyF);

                // Footer note / hint
                SelectObject(dc, smallF);
                RECT rh = { 24, 492, W - 24, 518 };
                if (m.note) {
                    SetTextColor(dc, RGB(255, 196, 90));
                    DrawTextW(dc, Tr(m.note, m.noteEn), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                } else if (!netSt.noteRu.empty() || !netSt.noteEn.empty()) {
                    SetTextColor(dc, RGB(120, 235, 255));
                    DrawTextW(dc, Tr(netSt.noteRu.c_str(), netSt.noteEn.c_str()), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                } else {
                    SetTextColor(dc, RGB(115, 185, 210));
                    DrawTextW(dc, Tr(L"\x041A\x043B\x0438\x043A \x00AB\x0412\x043E\x0439\x0442\x0438\x00BB \x0438\x043B\x0438 A \x2014 \x043F\x043E\x0434\x043A\x043B\x044E\x0447\x0438\x0442\x044C\x0441\x044F  \x00B7  tfocvr_servers.txt \x2014 \x0441\x0432\x043E\x0438 IP",
                                     L"Click Join or A \x2014 connect  \x00B7  tfocvr_servers.txt \x2014 custom IPs"),
                              -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                }
            } else if (m.tab == kVRMenuNetTab && m.netView == 2) {
                // Dedicated "MY SERVER" management panel (live map/mode change + Apply without recreating Steam lobby)
                drawChamfer(20, 148, W - 26, 216, 8, RGB(12, 32, 42), RGB(56, 205, 145), 2);
                SelectObject(dc, tabFont);
                SetTextColor(dc, RGB(115, 248, 175));
                wchar_t hdrTxt[160];
                if (netSt.lobbyId) {
                    _snwprintf_s(hdrTxt, _TRUNCATE, L"STEAM LOBBY #%llu  \x00B7  %d / %d %ls",
                                 (unsigned long long)netSt.lobbyId, netSt.members, netSt.maxMembers,
                                 Tr(L"\x0438\x0433\x0440.", L"PLR"));
                } else {
                    _snwprintf_s(hdrTxt, _TRUNCATE, L"LAN LISTEN :7777  \x00B7  %d / %d %ls",
                                 netSt.members, netSt.maxMembers, Tr(L"\x0438\x0433\x0440.", L"PLR"));
                }
                RECT rsh = { 34, 154, W - 36, 184 };
                DrawTextW(dc, hdrTxt, -1, &rsh, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                NetHostInfo hi = NetGetHostInfo();
                std::wstring matchTxt = L"-";
                if (hi.active) {
                    matchTxt = NetFormatServerModeMap(hi.modeTag, hi.mapPkg, "", g_cfg.english != 0);
                } else {
                    std::string curUrl = NetGetCurrentHostUrl();
                    if (!curUrl.empty()) {
                        const size_t q = curUrl.find('?');
                        std::string mapPkg = (q == std::string::npos) ? curUrl : curUrl.substr(0, q);
                        std::wstring wPkg(mapPkg.begin(), mapPkg.end());
                        matchTxt = NetModeLabel(netSt.selMode, g_cfg.english != 0) + L" \x00B7 "
                                 + NetMapLabel(netSt.selMode, netSt.selMap, g_cfg.english != 0)
                                 + L" (" + wPkg + L")";
                    }
                }
                SelectObject(dc, smallF);
                SetTextColor(dc, RGB(180, 232, 248));
                std::wstring urlLine = std::wstring(Tr(L"\x0422\x0435\x043A\x0443\x0449\x0438\x0439 \x043C\x0430\x0442\x0447", L"Active match"))
                                     + L": " + matchTxt;
                RECT rsu = { 34, 184, W - 36, 212 };
                DrawTextW(dc, urlLine.c_str(), -1, &rsu, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                auto drawSelRow = [&](int ry, const wchar_t* lbl, const std::wstring& val, bool selRow, int leftCtrl, int rightCtrl) {
                    drawChamfer(20, ry, W - 26, ry + 46, 7, selRow ? RGB(34, 58, 76) : RGB(13, 26, 38),
                                selRow ? RGB(255, 148, 42) : RGB(28, 78, 104), selRow ? 2 : 1);
                    SelectObject(dc, body);
                    SetTextColor(dc, selRow ? RGB(255, 242, 218) : RGB(180, 230, 248));
                    RECT rl = { 36, ry + 4, 332, ry + 42 };
                    DrawTextW(dc, lbl, -1, &rl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                    drawSubBtn(340, ry + 5, 388, ry + 41, L"\x25C2", false, m.srvHoverCtrl == leftCtrl, RGB(90, 225, 255), RGB(34, 150, 190), body);
                    drawChamfer(394, ry + 5, 680, ry + 41, 5, RGB(10, 22, 34), RGB(38, 110, 142), 1);
                    SelectObject(dc, smallF);
                    SetTextColor(dc, RGB(242, 252, 255));
                    RECT rv = { 400, ry + 5, 674, ry + 41 };
                    DrawTextW(dc, val.c_str(), -1, &rv, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    drawSubBtn(686, ry + 5, 734, ry + 41, L"\x25B8", false, m.srvHoverCtrl == rightCtrl, RGB(90, 225, 255), RGB(34, 150, 190), body);
                };
                drawSelRow(228, Tr(L"\x0420\x0435\x0436\x0438\x043C \x0441\x0435\x0440\x0432\x0435\x0440\x0430", L"Server mode"),
                           NetModeLabel(netSt.selMode, g_cfg.english != 0), m.sel == 0, 11, 12);
                drawSelRow(284, Tr(L"\x041A\x0430\x0440\x0442\x0430", L"Map"),
                           NetMapLabel(netSt.selMode, netSt.selMap, g_cfg.english != 0), m.sel == 1, 13, 14);

                drawSubBtn(20, 346, 366, 396,
                           Tr(L"\x041F\x0420\x0418\x041C\x0415\x041D\x0418\x0422\x042C / \x041E\x0411\x041D\x041E\x0412\x0418\x0422\x042C", L"APPLY / UPDATE"),
                           m.sel == 2, m.srvHoverCtrl == 15, RGB(125, 250, 175), RGB(40, 188, 108), tabFont);
                drawSubBtn(376, 346, 554, 396,
                           Tr(L"\x041F\x0420\x0418\x0413\x041B\x0410\x0421\x0418\x0422\x042C", L"INVITE STEAM"),
                           m.sel == 3, m.srvHoverCtrl == 16, RGB(90, 225, 255), RGB(34, 150, 190), tabFont);
                drawSubBtn(564, 346, 740, 396,
                           Tr(L"\x041E\x0421\x0422\x0410\x041D\x041E\x0412\x0418\x0422\x042C", L"STOP SERVER"),
                           m.sel == 4, m.srvHoverCtrl == 17, RGB(255, 110, 90), RGB(210, 56, 44), tabFont);

                drawChamfer(20, 412, W - 26, 456, 6, RGB(11, 22, 34), RGB(24, 68, 92), 1);
                SelectObject(dc, smallF);
                SetTextColor(dc, RGB(145, 205, 228));
                RECT rhint = { 30, 416, W - 36, 452 };
                DrawTextW(dc, Tr(L"\x00AB\x041F\x0440\x0438\x043C\x0435\x043D\x0438\x0442\x044C\x00BB \x043C\x0435\x043D\x044F\x0435\x0442 \x043A\x0430\x0440\x0442\x0443 \x0438 \x0440\x0435\x0436\x0438\x043C \x0431\x0435\x0437 \x043F\x0435\x0440\x0435\x0441\x043E\x0437\x0434\x0430\x043D\x0438\x044F \x0441\x0435\x0440\x0432\x0435\x0440\x0430",
                                 L"Apply switches map & mode in-place without recreating the server"), -1, &rhint, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                RECT rh = { 24, 468, W - 24, 496 };
                if (m.note) {
                    SetTextColor(dc, RGB(255, 196, 90));
                    DrawTextW(dc, Tr(m.note, m.noteEn), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                } else if (!netSt.noteRu.empty() || !netSt.noteEn.empty()) {
                    SetTextColor(dc, RGB(120, 235, 255));
                    DrawTextW(dc, Tr(netSt.noteRu.c_str(), netSt.noteEn.c_str()), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
                }
            } else {
            const int rowTop = (m.tab == kVRMenuNetTab) ? kNetHostTop : kMenuTop;
            const int visRows = (m.tab == kVRMenuNetTab) ? kNetHostRows : kMenuRows;
            y = rowTop;
            int idxs[kSettingCount];
            int tabN = TabItems(m.tab, idxs);
            for (int r = m.first; r < m.first + visRows && r < tabN; r++) {
                const int gi = idxs[r];
                const SettingItem& it = kSettings[gi];
                if (IsHeader(it)) {   // a section title: amber caps low in the row, a thin rule after it, no plate
                    SelectObject(dc, tabFont);
                    SetTextColor(dc, RGB(255, 172, 64));
                    const wchar_t* ht = Tr(it.label, it.en);
                    RECT rt = { 30, y + 4, W - 26, y + kMenuRowH - 3 };
                    DrawTextW(dc, ht, -1, &rt, DT_LEFT | DT_BOTTOM | DT_SINGLELINE);
                    SIZE ts = {};
                    GetTextExtentPoint32W(dc, ht, (int)wcslen(ht), &ts);
                    RECT rule = { 30 + ts.cx + 12, y + kMenuRowH - 14, W - 26, y + kMenuRowH - 12 };
                    HBRUSH rb = CreateSolidBrush(RGB(150, 92, 30));
                    if (rule.right > rule.left) FillRect(dc, &rule, rb);
                    DeleteObject(rb);
                    SelectObject(dc, body);
                    y += kMenuRowH;
                    continue;
                }
                const bool sel = (r == m.sel), hot = (r == m.hover);
                // Alternating subtle cybertronian row plate + highlight on select/hover
                COLORREF rFill = sel ? RGB(42, 68, 84) : hot ? RGB(22, 46, 62) : (r & 1 ? RGB(13, 25, 36) : RGB(10, 20, 30));
                COLORREF rBrd  = sel ? RGB(255, 148, 42) : hot ? RGB(56, 195, 240) : RGB(18, 42, 58);
                drawChamfer(20, y, W - 26, y + kMenuRowH - 4, 6, rFill, rBrd, sel ? 2 : 1);
                if (sel) {   // bright orange left accent bar
                    RECT bar = { 21, y + 3, 27, y + kMenuRowH - 7 };
                    HBRUSH ab = CreateSolidBrush(RGB(255, 148, 42));
                    FillRect(dc, &bar, ab); DeleteObject(ab);
                }
                SetTextColor(dc, sel ? RGB(255, 245, 225) : !it.sec ? RGB(255, 198, 110) : RGB(175, 232, 250));
                RECT rl = { 36, y + 3, kMenuValueX - 10, y + kMenuRowH - 6 };
                DrawTextW(dc, Tr(it.label, it.en), -1, &rl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                const int vx0 = kMenuValueX, vx1 = W - 38, vy0 = y + 4, vy1 = y + kMenuRowH - 8;
                if (!it.sec) {
                    // Action button (Language, Cutscene Mode Override, Calibrate Seat/Grip/T-Pose, Online/VR, Reset)
                    wchar_t dynTxt[96] = L"";
                    const wchar_t* actTxt = Tr(L"\x041E\x0422\x041A\x0420\x042B\x0422\x042C  \x25B8", L"OPEN  \x25B8");
                    if (!wcscmp(it.key, L"@preset")) {
                        int pr = DetectComfortPreset();
                        if (pr == 0) actTxt = Tr(L"\x041A\x041E\x041C\x0424\x041E\x0420\x0422", L"COMFORT");
                        else if (pr == 1) actTxt = Tr(L"\x0421\x0422\x0410\x041D\x0414\x0410\x0420\x0422", L"STANDARD");
                        else if (pr == 2) actTxt = Tr(L"\x0418\x041C\x041C\x0415\x0420\x0421\x0418\x042F", L"IMMERSION");
                        else actTxt = Tr(L"\x0421\x0412\x041E\x0419", L"CUSTOM");
                    } else if (!wcscmp(it.key, L"@lang")) {
                        actTxt = g_cfg.english ? L"ENGLISH" : L"\x0420\x0423\x0421\x0421\x041A\x0418\x0419";
                    } else if (!wcscmp(it.key, L"@net_status")) {
                        if (netSt.bridgeOnline) {
                            _snwprintf_s(dynTxt, _TRUNCATE, L"480 %S %d/%d", netSt.role.c_str(), netSt.members, netSt.maxMembers);
                        } else {
                            wcsncpy_s(dynTxt, Tr(L"LAN / \x041E\x0444\x0444\x043B\x0430\x0439\x043D", L"LAN / Offline"), _TRUNCATE);
                        }
                        actTxt = dynTxt;
                    } else if (!wcscmp(it.key, L"@net_mode")) {
                        std::wstring ml = NetModeLabel(netSt.selMode, g_cfg.english != 0);
                        _snwprintf_s(dynTxt, _TRUNCATE, L"\x25C2 %ls \x25B8", ml.c_str());
                        actTxt = dynTxt;
                    } else if (!wcscmp(it.key, L"@net_map")) {
                        std::wstring mp = NetMapLabel(netSt.selMode, netSt.selMap, g_cfg.english != 0);
                        _snwprintf_s(dynTxt, _TRUNCATE, L"\x25C2 %ls \x25B8", mp.c_str());
                        actTxt = dynTxt;
                    } else if (!wcscmp(it.key, L"@net_direct")) {
                        _snwprintf_s(dynTxt, _TRUNCATE, L"%S", g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777");
                        actTxt = dynTxt;
                    } else if (!wcscmp(it.key, L"@net_host")) {
                        actTxt = Tr(L"\x0417\x0410\x041F\x0423\x0421\x0422\x0418\x0422\x042C  \x25B8", L"START  \x25B8");
                    } else if (!wcscmp(it.key, L"@net_invite") || !wcscmp(it.key, L"@net_leave")) {
                        actTxt = Tr(L"\x0412\x042B\x041F\x041E\x041B\x041D\x0418\x0422\x042C  \x25B8", L"RUN  \x25B8");
                    } else if (!wcscmp(it.key, L"@cutscenemode")) {
                        char cpkg[64] = ""; int cmode = 0;
                        if (!CameraCutsceneStatus(cpkg, sizeof cpkg, cmode))
                            actTxt = Tr(L"\x0410\x0412\x0422\x041E (-)", L"AUTO (-)");
                        else if (cmode == 1)
                            actTxt = Tr(L"1-\x0415 \x041B\x0418\x0426\x041E", L"1ST PERSON");
                        else if (cmode == 2)
                            actTxt = Tr(L"3-\x0415 \x041B\x0418\x0426\x041E", L"3RD PERSON");
                        else
                            actTxt = Tr(L"\x0410\x0412\x0422\x041E", L"AUTO");
                    }
                    drawChamfer(vx0 + 30, vy0, vx1, vy1, 5, sel ? RGB(255, 140, 32) : RGB(34, 52, 66), RGB(255, 170, 72), 1);
                    SelectObject(dc, smallF);
                    SetTextColor(dc, sel ? RGB(18, 10, 4) : RGB(255, 215, 140));
                    RECT rv = { vx0 + 30, vy0, vx1, vy1 };
                    DrawTextW(dc, actTxt, -1, &rv, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    SelectObject(dc, body);
                } else if (IsSwitch(it)) {
                    // Cybertronian neon toggle switch
                    const bool on = m.value[gi] > 0.5f;
                    drawChamfer(vx0 + 62, vy0, vx1, vy1, 6, on ? RGB(18, 128, 152) : RGB(24, 34, 44), on ? RGB(64, 235, 255) : RGB(70, 96, 112), 1);
                    RECT knob = on ? RECT{ vx1 - 24, vy0 + 3, vx1 - 5, vy1 - 3 } : RECT{ vx0 + 67, vy0 + 3, vx0 + 86, vy1 - 3 };
                    HBRUSH kb = CreateSolidBrush(on ? RGB(150, 255, 255) : RGB(96, 122, 138));
                    FillRect(dc, &knob, kb); DeleteObject(kb);
                    SelectObject(dc, smallF);
                    SetTextColor(dc, on ? RGB(230, 255, 255) : RGB(130, 158, 174));
                    RECT rv = on ? RECT{ vx0 + 66, vy0, vx1 - 26, vy1 } : RECT{ vx0 + 88, vy0, vx1 - 4, vy1 };
                    DrawTextW(dc, on ? Tr(L"\x0412\x041A\x041B", L"ON") : Tr(L"\x0412\x042B\x041A\x041B", L"OFF"), -1, &rv, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    SelectObject(dc, body);
                } else {
                    // Neon progress slider bar + numeric value
                    const float frac = it.hi > it.lo ? std::min(1.0f, std::max(0.0f, (m.value[gi] - it.lo) / (it.hi - it.lo))) : 0.0f;
                    drawChamfer(vx0, vy0, vx1, vy1, 5, RGB(14, 28, 40), RGB(44, 135, 168), 1);
                    int fillW = (int)((vx1 - vx0 - 4) * frac);
                    if (fillW > 2) {
                        RECT bar = { vx0 + 2, vy0 + 2, vx0 + 2 + fillW, vy1 - 2 };
                        HBRUSH fb = CreateSolidBrush(sel ? RGB(255, 140, 32) : RGB(32, 156, 198));
                        FillRect(dc, &bar, fb); DeleteObject(fb);
                    }
                    wchar_t v[48];
                    if (it.key && !wcscmp(it.key, L"TransformMode")) {
                        int tm = std::min(std::max((int)lroundf(m.value[gi]), 0), 2);
                        static const wchar_t* const kTmRu[3] = {
                            L"\x25C2  \x041A\x043B\x0430\x0441\x0441\x0438\x043A\x0430  \x25B8",
                            L"\x25C2  1P \x041A\x043E\x043D\x0435\x0447\x043D\x043E\x0441\x0442\x0438  \x25B8",
                            L"\x25C2  3P \x041E\x0431\x0437\x043E\x0440  \x25B8"
                        };
                        static const wchar_t* const kTmEn[3] = {
                            L"\x25C2  Classic  \x25B8",
                            L"\x25C2  1P Limbs  \x25B8",
                            L"\x25C2  3P Orbit  \x25B8"
                        };
                        wcscpy_s(v, Tr(kTmRu[tm], kTmEn[tm]));
                    } else if (it.key && !wcscmp(it.key, L"MenuRoomTheme")) {
                        int rt = std::min(std::max((int)lroundf(m.value[gi]), 0), 2);
                        static const wchar_t* const kRtRu[3] = {
                            L"\x25C2  \x0410\x043D\x0433\x0430\x0440 \x041A\x043E\x0432\x0447\x0435\x0433\x0430  \x25B8",
                            L"\x25C2  \x041C\x043E\x0441\x0442\x0438\x043A \x041A\x043E\x0432\x0447\x0435\x0433\x0430  \x25B8",
                            L"\x25C2  \x041A\x0438\x0431\x0435\x0440\x0442\x0440\x043E\x043D  \x25B8"
                        };
                        static const wchar_t* const kRtEn[3] = {
                            L"\x25C2  Ark Hangar  \x25B8",
                            L"\x25C2  Ark Bridge  \x25B8",
                            L"\x25C2  Cybertron Deck  \x25B8"
                        };
                        wcscpy_s(v, Tr(kRtRu[rt], kRtEn[rt]));
                    } else if (it.key && !wcscmp(it.key, L"MenuRoomMode")) {
                        int rm = std::min(std::max((int)lroundf(m.value[gi]), 0), 1);
                        static const wchar_t* const kRmRu[2] = {
                            L"\x25C2  D3D11  \x25B8",
                            L"\x25C2  \x0413\x0438\x0431\x0440\x0438\x0434 (UE3)  \x25B8"
                        };
                        static const wchar_t* const kRmEn[2] = {
                            L"\x25C2  D3D11  \x25B8",
                            L"\x25C2  Hybrid (UE3)  \x25B8"
                        };
                        wcscpy_s(v, Tr(kRmRu[rm], kRmEn[rm]));
                    } else {
                        swprintf_s(v, it.step >= 1.0f ? L"\x25C2   %.0f   \x25B8" : L"\x25C2   %.2f   \x25B8", m.value[gi]);
                    }
                    SelectObject(dc, smallF);
                    SetTextColor(dc, RGB(245, 252, 255));
                    RECT rv = { vx0, vy0, vx1, vy1 };
                    DrawTextW(dc, v, -1, &rv, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    SelectObject(dc, body);
                }
                y += kMenuRowH;
            }
            if (tabN > visRows) {   // neon scrollbar
                int h = visRows * kMenuRowH - 4, top = rowTop + h * m.first / tabN, len = std::max(24, h * visRows / tabN);
                RECT sb = { W - 18, top, W - 12, top + len };
                HBRUSH hb = CreateSolidBrush(RGB(48, 200, 245));
                FillRect(dc, &sb, hb); DeleteObject(hb);
            }
            // Footer help / status bar
            int fy = (m.tab == kVRMenuNetTab ? 462 : (kMenuTop + kMenuRows * kMenuRowH + 8));
            SelectObject(dc, smallF);
            RECT rh = { 24, fy, W - 24, fy + 24 };
            if (m.note) {
                SetTextColor(dc, RGB(255, 196, 90));
                DrawTextW(dc, Tr(m.note, m.noteEn), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else if (m.tab == kVRMenuNetTab && (!netSt.noteRu.empty() || !netSt.noteEn.empty())) {
                SetTextColor(dc, RGB(120, 235, 255));
                DrawTextW(dc, Tr(netSt.noteRu.c_str(), netSt.noteEn.c_str()), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else {
                SetTextColor(dc, RGB(115, 185, 210));
                DrawTextW(dc, Tr(L"\x041B\x0443\x0447 + \x043A\x0443\x0440\x043E\x043A \x2014 \x0432\x044B\x0431\x043E\x0440/\x0432\x043A\x043B\x0430\x0434\x043A\x0438  \x00B7  \x041F\x0440\x0430\x0432\x044B\x0439 \x0441\x0442\x0438\x043A \x2014 \x0432\x043A\x043B\x0430\x0434\x043A\x0438/\x043F\x0440\x043E\x043A\x0440\x0443\x0442\x043A\x0430  \x00B7  \x041C\x0435\x043D\x044E \x2014 \x0437\x0430\x043A\x0440\x044B\x0442\x044C", L"Ray + trigger \x2014 pick/tabs  \x00B7  Right stick \x2014 tabs/scroll  \x00B7  Menu \x2014 close"), -1, &rh, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
            }
            }
            if (m.ptr && xr.running) {   // glowing cyan pointer reticle (VR only; flatscreen uses crisp D3D11 arrow cursor)
                int cx = (int)(m.u * W), cy = (int)(m.v * H);
                HPEN cp = CreatePen(PS_SOLID, 2, RGB(64, 235, 255));
                HBRUSH cb = CreateSolidBrush(RGB(255, 255, 255));
                HGDIOBJ op = SelectObject(dc, cp), ob = SelectObject(dc, cb);
                Ellipse(dc, cx - 6, cy - 6, cx + 7, cy + 7);
                SelectObject(dc, op); SelectObject(dc, ob);
                DeleteObject(cp); DeleteObject(cb);
            }
        }
        GdiFlush();
        const uint32_t* src = (const uint32_t*)bits;
        bool rgba = wantRgba;
        px.assign((size_t)W * H, 0);
        for (int yy = 0; yy < H; yy++) {
            const float scan = (yy & 2) ? 0.94f : 1.0f;   // subtle Cybertronian holo scanlines
            for (int xx = 0; xx < W; xx++) {
                uint32_t c = src[yy * W + xx];
                if ((c & 0x00FFFFFF) == 0) { px[yy * W + xx] = 0; continue; }   // crisp transparent chamfered corners!
                const float a = 0.92f;
                uint32_t b = (uint32_t)((c & 0xFF) * a * scan), g = (uint32_t)(((c >> 8) & 0xFF) * a * scan), r = (uint32_t)(((c >> 16) & 0xFF) * a * scan);
                px[yy * W + xx] = (rgba ? (r | (g << 8) | (b << 16)) : (b | (g << 8) | (r << 16))) | ((uint32_t)(255 * a) << 24);
            }
        }
        SelectObject(dc, oldFont); DeleteObject(title); DeleteObject(tabFont); DeleteObject(body); DeleteObject(smallF); DeleteObject(tinyF);
        SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
        m.dirty = false;
        m.drawn = mode;
    }
    return true;
}

static bool DrawSettings()
{
    if (!g_setChain.sc && !CreateChain(g_setChain, kSetW, kSetH)) return false;
    static std::vector<uint32_t> px;
    bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!RenderSettingsPixels(px, rgba)) return false;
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

// Places a spatial Cybertronian visor overlay on the exact same lazy-following xr.localSpace HUD plane as BuildHud
// (NO xr.viewSpace face-gluing!). rightNorm / upNorm are fractions of the full HUD width / height from center.
static void PlaceOnHudPlane(const XrPosef& headPose, float rightNorm, float upNorm, float zPullM,
                            XrPosef& outPose, float& outHudW, float& outHudH)
{
    const XrQuaternionf& o = headPose.orientation;
    float fx = -2 * (o.x * o.z + o.y * o.w), fy = -2 * (o.y * o.z - o.x * o.w), fz = -(1 - 2 * (o.x * o.x + o.y * o.y));
    float headYaw = atan2f(-fx, -fz), headPitch = asinf(std::max(-1.0f, std::min(1.0f, fy)));
    float yaw = g_hudPoseInit ? g_hudYaw : headYaw;
    float pitch = g_hudPoseInit ? g_hudPitch : headPitch;

    float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);
    float d = std::max(0.75f, g_cfg.hudDistance - zPullM);
    float dx = -sy * cp, dyv = sp, dz = -cy * cp;
    float rx = cy, ry = 0.0f, rz = -sy;
    float ux = sy * sp, uy = cp, uz = cy * sp;

    float hudW = std::max(0.60f, g_cfg.hudWidth);
    float aspect = (g_hudChain.width > 0 && g_hudChain.height > 0)
                 ? ((float)g_hudChain.height / (float)g_hudChain.width)
                 : (9.0f / 16.0f);
    float hudH = hudW * aspect;
    outHudW = hudW;
    outHudH = hudH;

    float ox = dx * d + rx * (rightNorm * hudW) + ux * (upNorm * hudH);
    float oy = dyv * d + ry * (rightNorm * hudW) + uy * (upNorm * hudH);
    float oz = dz * d + rz * (rightNorm * hudW) + uz * (upNorm * hudH);
    outPose.position = { headPose.position.x + ox, headPose.position.y + oy, headPose.position.z + oz };

    float hy = yaw * 0.5f, hp = pitch * 0.5f;
    float qy0 = sinf(hy), qw0 = cosf(hy), qx1 = sinf(hp), qw1 = cosf(hp);
    outPose.orientation = { qw0 * qx1, qy0 * qw1, -qy0 * qx1, qw0 * qw1 };
}

static bool RenderBossHudPixels(std::vector<uint32_t>& px, const VrNetBossPkt& b, bool wantRgba)
{
    const int W = (int)kBossHudW, H = (int)kBossHudH, cut = 12;
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return false; }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * H * 4);

    auto drawChamfer = [&](int x0, int y0, int x1, int y1, int c, COLORREF fill, COLORREF border, int penW) {
        POINT pts[8] = {
            { x0 + c, y0 }, { x1 - c, y0 }, { x1, y0 + c }, { x1, y1 - c },
            { x1 - c, y1 }, { x0 + c, y1 }, { x0, y1 - c }, { x0, y0 + c }
        };
        HBRUSH br = CreateSolidBrush(fill);
        HPEN pn = penW > 0 ? CreatePen(PS_SOLID, penW, border) : (HPEN)GetStockObject(NULL_PEN);
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
        Polygon(dc, pts, 8);
        SelectObject(dc, op); SelectObject(dc, ob);
        DeleteObject(br); if (penW > 0) DeleteObject(pn);
    };

    const bool ended = (b.phase == kBossHuntersWin || b.phase == kBossBruticusWin);
    COLORREF brdCol = (b.phase == kBossHuntersWin) ? RGB(72, 238, 255) : RGB(255, 162, 52);
    const COLORREF bgPlate = RGB(6, 12, 20);
    drawChamfer(2, 2, W - 3, H - 3, cut, bgPlate, brdCol, 2);
    {
        HPEN tickP = CreatePen(PS_SOLID, 2, brdCol);
        HGDIOBJ op = SelectObject(dc, tickP);
        MoveToEx(dc, 16, 4, nullptr); LineTo(dc, 44, 4);
        MoveToEx(dc, W - 44, 4, nullptr); LineTo(dc, W - 16, 4);
        MoveToEx(dc, 16, H - 5, nullptr); LineTo(dc, 44, H - 5);
        MoveToEx(dc, W - 44, H - 5, nullptr); LineTo(dc, W - 16, H - 5);
        SelectObject(dc, op); DeleteObject(tickP);
    }

    HFONT hdrF = CreateFontW(-19, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT subF = CreateFontW(-16, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HGDIOBJ oldF = SelectObject(dc, hdrF);
    SetBkMode(dc, TRANSPARENT);

    std::wstring wBossName = L"Bruticus";
    if (b.bossName[0]) {
        int wn = MultiByteToWideChar(CP_UTF8, 0, b.bossName, -1, nullptr, 0);
        if (wn > 1) {
            wBossName.resize((size_t)(wn - 1));
            MultiByteToWideChar(CP_UTF8, 0, b.bossName, -1, &wBossName[0], wn);
        } else {
            wBossName.assign(b.bossName, b.bossName + strlen(b.bossName));
        }
    }
    wchar_t titleBuf[96];
    _snwprintf_s(titleBuf, _TRUNCATE, L"%ls  \x00B7  %ls",
                 Tr(L"\x0411\x0420\x0423\x0422\x0418\x041A\x0423\x0421 \x0411\x041E\x0421\x0421", L"BRUTICUS BOSS"),
                 wBossName.c_str());
    SetTextColor(dc, RGB(255, 192, 92));
    RECT rT = { 18, 7, 332, 33 };
    DrawTextW(dc, titleBuf, -1, &rT, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    const bool localIsBoss = BossModeLocalIsBoss();
    wchar_t roleBuf[64];
    if (localIsBoss) wcscpy_s(roleBuf, Tr(L"\x0412\x042B \x2014 \x0411\x0420\x0423\x0422\x0418\x041A\x0423\x0421", L"YOU ARE BRUTICUS"));
    else swprintf_s(roleBuf, L"%ls (%u/%u)", Tr(L"\x041E\x0425\x041E\x0422\x041D\x0418\x041A\x0418", L"HUNTERS"),
                    (unsigned)b.huntersAlive, (unsigned)std::max<uint8_t>(1, b.huntersTotal));
    drawChamfer(338, 8, 514, 32, 5, localIsBoss ? RGB(72, 28, 12) : RGB(14, 52, 74),
                localIsBoss ? RGB(255, 152, 42) : RGB(72, 230, 255), 1);
    SelectObject(dc, subF);
    SetTextColor(dc, localIsBoss ? RGB(255, 228, 172) : RGB(198, 248, 255));
    RECT rRole = { 338, 8, 514, 32 };
    DrawTextW(dc, roleBuf, -1, &rRole, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    wchar_t tmBuf[24];
    swprintf_s(tmBuf, L"%02u:%02u", (unsigned)(b.timeLeftSec / 60), (unsigned)(b.timeLeftSec % 60));
    SelectObject(dc, hdrF);
    SetTextColor(dc, b.timeLeftSec <= 30 ? RGB(255, 96, 76) : RGB(232, 252, 255));
    RECT rTm = { 520, 7, W - 18, 33 };
    DrawTextW(dc, tmBuf, -1, &rTm, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    const int bx0 = 18, by0 = 36, bx1 = W - 18, by1 = 58;
    drawChamfer(bx0, by0, bx1, by1, 5, RGB(12, 18, 26), RGB(62, 148, 192), 1);
    float hpFrac = b.bossHpMax > 1.0f ? std::min(1.0f, std::max(0.0f, b.bossHp / b.bossHpMax)) : 0.0f;
    float shFrac = b.bossShieldMax > 1.0f ? std::min(1.0f, std::max(0.0f, b.bossShield / b.bossShieldMax)) : 0.0f;
    int bw = bx1 - bx0 - 4;
    int hpW = (int)(bw * hpFrac);
    if (hpW > 1) {
        RECT rHp = { bx0 + 2, by0 + 2, bx0 + 2 + hpW, by1 - 2 };
        HBRUSH hb = CreateSolidBrush(RGB(232, 68, 44));
        FillRect(dc, &rHp, hb); DeleteObject(hb);
    }
    int shW = (int)(bw * shFrac);
    if (shW > 1) {
        RECT rSh = { bx0 + 2, by0 + 2, bx0 + 2 + shW, by0 + 5 };
        HBRUSH sb = CreateSolidBrush(RGB(72, 238, 255));
        FillRect(dc, &rSh, sb); DeleteObject(sb);
    }
    wchar_t hpTxt[96];
    if (ended) {
        wcscpy_s(hpTxt, b.phase == kBossHuntersWin
                 ? Tr(L"\x041F\x041E\x0411\x0415\x0414\x0410 \x041E\x0425\x041E\x0422\x041D\x0418\x041A\x041E\x0412!", L"HUNTERS WIN!")
                 : Tr(L"\x041F\x041E\x0411\x0415\x0414\x0410 \x0411\x0420\x0423\x0422\x0418\x041A\x0423\x0421\x0410!", L"BRUTICUS WINS!"));
    } else if (b.phase == kBossWaiting) {
        wcscpy_s(hpTxt, Tr(L"\x041F\x041E\x0414\x0413\x041E\x0422\x041E\x0412\x041A\x0410 \x0411\x0420\x0423\x0422\x0418\x041A\x0423\x0421\x0410...", L"SPAWNING BRUTICUS..."));
    } else {
        swprintf_s(hpTxt, L"HP %.0f / %.0f   |   %ls %.0f", b.bossHp, b.bossHpMax,
                   Tr(L"\x0429\x0418\x0422", L"SHIELD"), b.bossShield);
    }
    SelectObject(dc, subF);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT rHpTxt = { bx0, by0, bx1, by1 };
    DrawTextW(dc, hpTxt, -1, &rHpTxt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // 7 destructible armor zones (L.Leg | L.Shld | L.Chest | Center Core | R.Chest | R.Shld | R.Leg)
    {
        static const int kHudOrder[7] = { 5, 4, 1, 0, 2, 3, 6 };
        const uint8_t amask = (b.version >= 2) ? (b.armorIntactMask & 0x7Fu) : 0x7Fu;
        const uint16_t astages = (b.version >= 2) ? (b.armorStageMask & 0x3FFFu) : 0;
        const int gap = 5, segW = (bx1 - bx0 - gap * 6) / 7;
        const int sy0 = 61, sy1 = 69;
        for (int s = 0; s < 7; ++s) {
            const int p = kHudOrder[s];
            uint8_t st = (uint8_t)((astages >> (2 * p)) & 3u);
            if (!(amask & (1u << p))) st = 3u;
            int sx0 = bx0 + s * (segW + gap);
            int sx1 = (s == 6) ? bx1 : (sx0 + segW);
            COLORREF segBrd = (p == 0 && st == 3)
                ? RGB(255, 72, 72)
                : (st < 3 ? RGB(255, 224, 138) : RGB(84, 96, 114));
            drawChamfer(sx0, sy0, sx1, sy1, 2, RGB(24, 32, 42), segBrd, 1);
            if (st < 3) {
                int innerMax = std::max(2, sx1 - sx0 - 4);
                int fillW = std::max(2, (innerMax * (3 - (int)st)) / 3);
                COLORREF fillCol = (st == 0) ? RGB(255, 178, 48)
                                 : (st == 1 ? RGB(235, 132, 36) : RGB(210, 74, 34));
                RECT rSeg = { sx0 + 2, sy0 + 2, sx0 + 2 + fillW, sy1 - 2 };
                HBRUSH fb = CreateSolidBrush(fillCol);
                FillRect(dc, &rSeg, fb); DeleteObject(fb);
            }
        }
    }

    GdiFlush();
    const uint32_t* src = (const uint32_t*)bits;
    px.assign((size_t)W * H, 0);
    for (int yy = 0; yy < H; ++yy) {
        const float scan = (yy & 2) ? 0.92f : 1.0f;
        for (int xx = 0; xx < W; ++xx) {
            uint32_t c = src[yy * W + xx];
            if ((c & 0x00FFFFFF) == 0) { px[yy * W + xx] = 0; continue; }
            const int b0 = (int)(c & 0xFF), g0 = (int)((c >> 8) & 0xFF), r0 = (int)((c >> 16) & 0xFF);
            const bool isBg = (r0 <= 16 && g0 <= 24 && b0 <= 32);
            const float a = isBg ? 0.56f : 0.88f;
            uint32_t bC = (uint32_t)(b0 * a * scan), gC = (uint32_t)(g0 * a * scan), rC = (uint32_t)(r0 * a * scan);
            px[yy * W + xx] = (wantRgba ? (rC | (gC << 8) | (bC << 16)) : (bC | (gC << 8) | (rC << 16))) | ((uint32_t)(255 * a) << 24);
        }
    }
    SelectObject(dc, oldF); DeleteObject(hdrF); DeleteObject(subF);
    SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
    return true;
}

static bool BuildBossHud(const XrPosef& head, XrCompositionLayerQuad& q)
{
    VrNetBossPkt b = {};
    if (!NetGetBossState(b)) return false;
    if (!g_bossChain.sc && !CreateChain(g_bossChain, kBossHudW, kBossHudH)) return false;
    static std::vector<uint32_t> px;
    static DWORD lastUpload = 0;
    static uint32_t lastSeq = 0;
    static uint8_t lastMask = 0xFFu;
    static uint16_t lastStages = 0xFFFFu;
    DWORD now = GetTickCount();
    if (px.empty() || b.seq != lastSeq || b.armorIntactMask != lastMask ||
        b.armorStageMask != lastStages || (now - lastUpload) > 250) {
        lastSeq = b.seq;
        lastMask = b.armorIntactMask;
        lastStages = b.armorStageMask;
        lastUpload = now;
        bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!RenderBossHudPixels(px, b, rgba)) return false;
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrAcquireSwapchainImage(g_bossChain.sc, &ai, &idx))) return false;
    xrWaitSwapchainImage(g_bossChain.sc, &wi);
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    imm->UpdateSubresource(g_bossChain.images[idx].texture, 0, nullptr, px.data(), kBossHudW * 4, 0);
    imm->Release();
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(g_bossChain.sc, &ri);

    XrPosef hudPose = {};
    float hudW = 1.4f, hudH = 0.8f;
    PlaceOnHudPlane(head, 0.0f, 0.41f, 0.02f, hudPose, hudW, hudH);
    const float w = hudW * 0.48f;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_bossChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kBossHudW, (int32_t)kBossHudH } };
    q.pose = hudPose;
    q.size = { w, w * (float)kBossHudH / (float)kBossHudW };
    return true;
}

static const UINT kKickHudW = 256, kKickHudH = 64;
static Chain g_kickHudChain;

static bool RenderKickHudPixels(std::vector<uint32_t>& px, int state, int tenths, int barStep, bool earlyWarn,
                                float fadeAlpha, bool wantRgba)
{
    const int W = (int)kKickHudW, H = (int)kKickHudH, cut = 9;
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return false; }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * H * 4);

    auto drawChamfer = [&](int x0, int y0, int x1, int y1, int c, COLORREF fill, COLORREF border, int penW) {
        POINT pts[8] = {
            { x0 + c, y0 }, { x1 - c, y0 }, { x1, y0 + c }, { x1, y1 - c },
            { x1 - c, y1 }, { x0 + c, y1 }, { x0, y1 - c }, { x0, y0 + c }
        };
        HBRUSH br = CreateSolidBrush(fill);
        HPEN pn = penW > 0 ? CreatePen(PS_SOLID, penW, border) : (HPEN)GetStockObject(NULL_PEN);
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
        Polygon(dc, pts, 8);
        SelectObject(dc, op); SelectObject(dc, ob);
        DeleteObject(br); if (penW > 0) DeleteObject(pn);
    };

    const bool ready = (state == 2);
    const COLORREF bgCol = earlyWarn ? RGB(28, 8, 10) : RGB(6, 12, 20);
    const COLORREF accCol = ready ? RGB(64, 244, 255)
                          : earlyWarn ? RGB(255, 68, 52)
                          : RGB(255, 178, 56);
    drawChamfer(2, 2, W - 3, H - 3, cut, bgCol, accCol, 2);

    // Compact stylized Cybertronian boot glyph on the left badge
    drawChamfer(9, 9, 48, 54, 6, RGB(12, 22, 34), accCol, 1);
    {
        HBRUSH bootBr = CreateSolidBrush(accCol);
        HPEN bootPn = CreatePen(PS_SOLID, 2, accCol);
        HGDIOBJ ob = SelectObject(dc, bootBr), op = SelectObject(dc, bootPn);
        POINT bootPts[6] = {
            { 18, 15 }, { 29, 15 }, { 31, 30 }, { 42, 34 }, { 42, 41 }, { 17, 41 }
        };
        Polygon(dc, bootPts, 6);
        MoveToEx(dc, 16, 46, nullptr); LineTo(dc, 29, 50); LineTo(dc, 43, 46);
        SelectObject(dc, op); SelectObject(dc, ob);
        DeleteObject(bootBr); DeleteObject(bootPn);
    }

    HFONT lblF = CreateFontW(-16, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT numF = CreateFontW(-23, 0, 0, 0, FW_HEAVY, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HGDIOBJ oldF = SelectObject(dc, lblF);
    SetBkMode(dc, TRANSPARENT);

    SetTextColor(dc, ready ? RGB(158, 252, 255) : earlyWarn ? RGB(255, 168, 152) : RGB(222, 236, 248));
    const wchar_t* title = ready
        ? Tr(L"\x0423\x0414\x0410\x0420 \x041D\x041E\x0413\x041E\x0419", L"STOMP KICK")
        : earlyWarn
        ? Tr(L"\x041F\x0415\x0420\x0415\x0417\x0410\x0420\x042F\x0414\x041A\x0410", L"COOLDOWN")
        : Tr(L"\x0423\x0414\x0410\x0420 \x041D\x041E\x0413\x041E\x0419", L"STOMP KICK");
    RECT rLbl = { 56, 7, 174, 32 };
    DrawTextW(dc, title, -1, &rLbl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    wchar_t numBuf[32];
    if (ready) {
        wcscpy_s(numBuf, Tr(L"\x0413\x041E\x0422\x041E\x0412\x041E!", L"READY!"));
    } else {
        swprintf_s(numBuf, Tr(L"%d.%d \x0441", L"%d.%ds"), tenths / 10, tenths % 10);
    }
    SelectObject(dc, numF);
    SetTextColor(dc, ready ? RGB(64, 244, 255) : earlyWarn ? RGB(255, 96, 78) : RGB(255, 226, 136));
    RECT rNum = { 172, 5, W - 11, 35 };
    DrawTextW(dc, numBuf, -1, &rNum, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    // Compact bottom segmented recharge track (x=56..244, y=40..53)
    const int bx0 = 56, bx1 = W - 12, by0 = 40, by1 = 53;
    RECT rTrk = { bx0, by0, bx1, by1 };
    HBRUSH trkBr = CreateSolidBrush(RGB(14, 22, 34));
    FillRect(dc, &rTrk, trkBr); DeleteObject(trkBr);
    const int fillW = ready ? (bx1 - bx0) : std::max(2, ((bx1 - bx0) * barStep) / 48);
    RECT rFill = { bx0, by0, bx0 + fillW, by1 };
    HBRUSH fillBr = CreateSolidBrush(accCol);
    FillRect(dc, &rFill, fillBr); DeleteObject(fillBr);
    if (!ready && fillW > 3) {
        RECT rEdge = { bx0 + fillW - 2, by0, bx0 + fillW, by1 };
        HBRUSH edgeBr = CreateSolidBrush(RGB(255, 250, 235));
        FillRect(dc, &rEdge, edgeBr); DeleteObject(edgeBr);
    }
    HPEN divPn = CreatePen(PS_SOLID, 2, RGB(8, 14, 22));
    HGDIOBJ op = SelectObject(dc, divPn);
    for (int s = 1; s < 5; ++s) {
        int sx = bx0 + ((bx1 - bx0) * s) / 5;
        MoveToEx(dc, sx, by0, nullptr); LineTo(dc, sx, by1);
    }
    SelectObject(dc, op);
    DeleteObject(divPn);

    GdiFlush();
    const uint32_t* src = (const uint32_t*)bits;
    px.assign((size_t)W * H, 0);
    for (int yy = 0; yy < H; ++yy) {
        const float scan = (yy & 2) ? 0.92f : 1.0f;
        for (int xx = 0; xx < W; ++xx) {
            uint32_t c = src[yy * W + xx];
            if ((c & 0x00FFFFFF) == 0) { px[yy * W + xx] = 0; continue; }
            const int b0 = (int)(c & 0xFF), g0 = (int)((c >> 8) & 0xFF), r0 = (int)((c >> 16) & 0xFF);
            const bool isBg = (r0 <= 18 && g0 <= 26 && b0 <= 36);
            const float aBase = (isBg ? 0.56f : 0.90f) * fadeAlpha;
            uint32_t bC = (uint32_t)(b0 * aBase * scan);
            uint32_t gC = (uint32_t)(g0 * aBase * scan);
            uint32_t rC = (uint32_t)(r0 * aBase * scan);
            px[yy * W + xx] = (wantRgba ? (rC | (gC << 8) | (bC << 16)) : (bC | (gC << 8) | (rC << 16))) | ((uint32_t)(255 * aBase) << 24);
        }
    }
    SelectObject(dc, oldF); DeleteObject(lblF); DeleteObject(numF);
    SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
    return true;
}

static bool BuildKickCooldownHud(const XrPosef& head, XrCompositionLayerQuad& q)
{
    if (!xr.localSpace || !(BodyIsBruticus() || (BodyIsGrimlock() && !WeaponsTRexForm()))) return false;
    if (WeaponsVehicleForm() || CameraSceneOn() || SettingsIsOpen() || StoreInUse() || UIMenuCapturesInput() || WheelIsOpen())
        return false;

    const DWORD now = GetTickCount();
    const DWORD kAt = g_kickAt.load(std::memory_order_relaxed);
    const DWORD kCd = g_kickCdMs.load(std::memory_order_relaxed);
    const DWORD kEarly = g_kickEarlyAt.load(std::memory_order_relaxed);
    const DWORD kReadyAt = g_kickReadyAt.load(std::memory_order_relaxed);

    int state = 0; // 1 = recharging, 2 = ready flash
    int tenths = 0, barStep = 0;
    bool earlyWarn = false;
    float fadeAlpha = 1.0f;
    if (kAt && kCd && now - kAt < kCd) {
        state = 1;
        DWORD el = now - kAt;
        DWORD rem = kCd - el;
        tenths = (int)((rem + 99u) / 100u);
        barStep = std::min(48, std::max(0, (int)((el * 48u) / kCd)));
        earlyWarn = (kEarly != 0 && now - kEarly < 340u);
    } else if (kReadyAt && now - kReadyAt < 850u) {
        state = 2;
        DWORD el = now - kReadyAt;
        barStep = 48;
        if (el > 450u) fadeAlpha = fmaxf(0.0f, 1.0f - (float)(el - 450u) / 400.0f);
        if (fadeAlpha < 0.02f) return false;
    } else {
        return false;
    }

    static std::vector<uint32_t> s_px;
    static int s_lastKey[6] = { -1, -1, -1, -1, -1, -1 };
    const int fadeBucket = (int)(fadeAlpha * 16.0f + 0.5f);
    const int langId = (Tr(L"A", L"B")[0] == L'A') ? 0 : 1;
    const int curKey[6] = { state, tenths, barStep, earlyWarn ? 1 : 0, fadeBucket, langId };
    if (s_px.empty() || memcmp(s_lastKey, curKey, sizeof curKey) != 0) {
        bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!RenderKickHudPixels(s_px, state, tenths, barStep, earlyWarn, fadeAlpha, rgba)) return false;
        memcpy(s_lastKey, curKey, sizeof curKey);
    }
    if (!UploadRectChain(g_kickHudChain, kKickHudW, kKickHudH, s_px)) return false;

    float pulse = 1.0f;
    if (earlyWarn) {
        float u = (float)(now - kEarly) / 340.0f;
        pulse = 1.0f + 0.06f * sinf(u * 3.14159265f * 3.0f);
    }
    XrPosef hudPose = {};
    float hudW = 1.4f, hudH = 0.8f;
    PlaceOnHudPlane(head, 0.27f, -0.35f, 0.02f, hudPose, hudW, hudH);
    const float w = std::max(0.18f, hudW * 0.165f) * pulse;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_kickHudChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kKickHudW, (int32_t)kKickHudH } };
    q.pose = hudPose;
    q.size = { w, w * (float)kKickHudH / (float)kKickHudW };
    return true;
}

static const UINT kQteHudW = 520, kQteHudH = 124;
static Chain g_qteHudChain;

static bool RenderEscapeQtePixels(std::vector<uint32_t>& px, bool active, float progress01, int targetKey,
                                  float promptTime01, float wrongFlashSec, int wrongKey,
                                  float msgSec, DWORD now, bool wantRgba)
{
    const int W = (int)kQteHudW, H = (int)kQteHudH, cut = 12;
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return false; }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * H * 4);

    auto drawChamfer = [&](int x0, int y0, int x1, int y1, int c, COLORREF fill, COLORREF border, int penW) {
        POINT pts[8] = {
            { x0 + c, y0 }, { x1 - c, y0 }, { x1, y0 + c }, { x1, y1 - c },
            { x1 - c, y1 }, { x0 + c, y1 }, { x0, y1 - c }, { x0, y0 + c }
        };
        HBRUSH br = CreateSolidBrush(fill);
        HPEN pn = penW > 0 ? CreatePen(PS_SOLID, penW, border) : (HPEN)GetStockObject(NULL_PEN);
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
        Polygon(dc, pts, 8);
        SelectObject(dc, op); SelectObject(dc, ob);
        DeleteObject(br); if (penW > 0) DeleteObject(pn);
    };

    const bool flash = active && (((now / 140u) & 1u) != 0);
    const bool wrongOn = active && wrongFlashSec > 0.0f;
    COLORREF brdCol = wrongOn ? RGB(255, 42, 42)
                    : active ? (flash ? RGB(255, 118, 56) : RGB(255, 72, 48))
                    : RGB(78, 240, 255);
    drawChamfer(2, 2, W - 3, H - 3, cut, RGB(8, 15, 24), brdCol, 2);

    HFONT hdrF = CreateFontW(-19, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT subF = CreateFontW(-16, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HGDIOBJ oldF = SelectObject(dc, hdrF);
    SetBkMode(dc, TRANSPARENT);

    if (!active && msgSec > 0.0f) {
        SetTextColor(dc, RGB(120, 248, 255));
        RECT rMsg = { 12, 8, W - 12, H - 8 };
        DrawTextW(dc, Tr(L"\x0412\x042B\x0420\x0412\x0410\x041B\x0421\x042F!", L"BROKE FREE!"),
                  -1, &rMsg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        RECT rTop = { 16, 6, W - 16, 32 };
        if (wrongOn) {
            SetTextColor(dc, RGB(255, 92, 92));
            DrawTextW(dc, Tr(L"\x041E\x0428\x0418\x0411\x041A\x0410!  \x0425\x0412\x0410\x0422\x041A\x0410 \x0423\x0421\x0418\x041B\x0418\x041B\x0410\x0421\x042C!",
                             L"MISS!  GRIP TIGHTENED!"),
                      -1, &rTop, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            SetTextColor(dc, flash ? RGB(255, 224, 156) : RGB(255, 168, 92));
            DrawTextW(dc, Tr(L"\x0412\x042B\x0420\x042B\x0412\x0410\x0419\x0421\x042F!  \x0416\x041C\x0418 \x041F\x041E\x0414\x0421\x0412\x0415\x0427\x0415\x041D\x041D\x0423\x042E \x041A\x041B\x0410\x0412\x0418\x0428\x0423",
                             L"BREAK FREE!  PRESS HIGHLIGHTED KEY"),
                      -1, &rTop, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        SelectObject(dc, subF);
        static const wchar_t* kLabels[5] = {
            L"W / \x2191", L"A / \x2190", L"S / \x2193", L"D / \x2192", L"SPACE / A"
        };
        const int padX = 18, gap = 8;
        const int tileW = (W - padX * 2 - gap * 4) / 5;
        for (int k = 0; k < 5; ++k) {
            const int x0 = padX + k * (tileW + gap);
            const int x1 = x0 + tileW;
            const bool isTgt = (k == targetKey);
            const bool isErr = wrongOn && (k == wrongKey || wrongKey < 0);
            COLORREF fillC = isErr ? RGB(170, 28, 36)
                           : isTgt ? (flash ? RGB(255, 174, 52) : RGB(255, 122, 38))
                           : RGB(18, 30, 44);
            COLORREF brdC  = isErr ? RGB(255, 96, 96)
                           : isTgt ? RGB(255, 240, 188)
                           : RGB(64, 92, 118);
            COLORREF txtC  = isErr ? RGB(255, 224, 224)
                           : isTgt ? RGB(14, 18, 24)
                           : RGB(150, 176, 198);
            drawChamfer(x0, 36, x1, 76, 6, fillC, brdC, isTgt || isErr ? 2 : 1);
            SetTextColor(dc, txtC);
            RECT rK = { x0, 36, x1, 76 };
            DrawTextW(dc, kLabels[k], -1, &rK, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        const int bx0 = 18, bx1 = W - 18, by0 = 84, by1 = 106;
        drawChamfer(bx0, by0, bx1, by1, 5, RGB(14, 24, 36), wrongOn ? RGB(255, 84, 84) : RGB(76, 146, 186), 1);
        const float p01 = fminf(fmaxf(progress01, 0.0f), 1.0f);
        const int fillW = (int)((bx1 - bx0 - 6) * p01);
        if (fillW > 2) {
            RECT rFill = { bx0 + 3, by0 + 3, bx0 + 3 + fillW, by1 - 3 };
            COLORREF fCol = wrongOn ? RGB(255, 64, 64)
                          : (p01 > 0.72f) ? RGB(78, 244, 255)
                          : (p01 > 0.35f) ? RGB(255, 194, 64)
                          : RGB(255, 96, 52);
            HBRUSH fb = CreateSolidBrush(fCol);
            FillRect(dc, &rFill, fb);
            DeleteObject(fb);
        }

        // Thin per-prompt reaction timer bar underneath progress bar
        const int ty0 = 110, ty1 = 117;
        RECT rTrack = { bx0, ty0, bx1, ty1 };
        HBRUSH tb = CreateSolidBrush(RGB(14, 24, 36));
        FillRect(dc, &rTrack, tb);
        DeleteObject(tb);
        const float t01 = fminf(fmaxf(promptTime01, 0.0f), 1.0f);
        const int tw = (int)((bx1 - bx0) * t01);
        if (tw > 1) {
            RECT rTime = { bx0, ty0, bx0 + tw, ty1 };
            COLORREF tCol = (t01 < 0.30f) ? RGB(255, 68, 68) : RGB(92, 224, 255);
            HBRUSH tfb = CreateSolidBrush(tCol);
            FillRect(dc, &rTime, tfb);
            DeleteObject(tfb);
        }
    }

    GdiFlush();
    const uint32_t* src = (const uint32_t*)bits;
    px.assign((size_t)W * H, 0);
    for (int yy = 0; yy < H; ++yy) {
        const float scan = (yy & 2) ? 0.93f : 1.0f;
        for (int xx = 0; xx < W; ++xx) {
            uint32_t c = src[yy * W + xx];
            if ((c & 0x00FFFFFF) == 0) { px[yy * W + xx] = 0; continue; }
            const int b0 = (int)(c & 0xFF), g0 = (int)((c >> 8) & 0xFF), r0 = (int)((c >> 16) & 0xFF);
            const bool isBg = (r0 <= 18 && g0 <= 28 && b0 <= 38);
            const float a = isBg ? 0.72f : 0.94f;
            uint32_t bC = (uint32_t)(b0 * a * scan), gC = (uint32_t)(g0 * a * scan), rC = (uint32_t)(r0 * a * scan);
            px[yy * W + xx] = (wantRgba ? (rC | (gC << 8) | (bC << 16)) : (bC | (gC << 8) | (rC << 16))) | ((uint32_t)(255 * a) << 24);
        }
    }
    SelectObject(dc, oldF); DeleteObject(hdrF); DeleteObject(subF);
    SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
    return true;
}

static bool BuildEscapeQteHud(const XrPosef& head, XrCompositionLayerQuad& q)
{
    bool active = false;
    int targetKey = 0, wrongKey = -1;
    float prog = 0.0f, promptT = 0.0f, wrongSec = 0.0f, msgSec = 0.0f;
    if (!BossModeGetEscapeQteState(active, prog, targetKey, promptT, wrongSec, wrongKey, msgSec)) return false;

    DWORD now = GetTickCount();
    static std::vector<uint32_t> s_px;
    static int s_lastKey[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
    const int progBucket = (int)(fminf(fmaxf(prog, 0.0f), 1.0f) * 64.0f + 0.5f);
    const int promptBucket = (int)(fminf(fmaxf(promptT, 0.0f), 1.0f) * 24.0f + 0.5f);
    const int wrongBucket = (wrongSec > 0.0f) ? 1 : 0;
    const int flashBucket = active ? (int)((now / 140u) & 1u) : 0;
    const int langId = (Tr(L"A", L"B")[0] == L'A') ? 0 : 1;
    const int key[8] = { active ? 1 : 0, progBucket, targetKey, promptBucket, wrongBucket, wrongKey, flashBucket, langId };
    if (s_px.empty() || memcmp(s_lastKey, key, sizeof key) != 0) {
        bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!RenderEscapeQtePixels(s_px, active, prog, targetKey, promptT, wrongSec, wrongKey, msgSec, now, rgba)) return false;
        memcpy(s_lastKey, key, sizeof key);
    }
    if (!UploadRectChain(g_qteHudChain, kQteHudW, kQteHudH, s_px)) return false;

    XrPosef hudPose = {};
    float hudW = 1.4f, hudH = 0.8f;
    PlaceOnHudPlane(head, 0.0f, -0.22f, 0.05f, hudPose, hudW, hudH);
    const float w = hudW * 0.44f;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_qteHudChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kQteHudW, (int32_t)kQteHudH } };
    q.pose = hudPose;
    q.size = { w, w * (float)kQteHudH / (float)kQteHudW };
    return true;
}

static bool BuildSettings(XrCompositionLayerQuad& q)
{
    if (!g_calib.active && !g_seatCal.active && !g_tpose.active) g_set.hint = false;
    bool hint = !g_set.open && g_set.hint;
    if ((!g_set.open && !hint) || !DrawSettings()) return false;
    const int h = hint ? 62 + 8 * 30 + 16 : (int)kSetH;   // (the instructions: only the top of the picture)
    const float u = hint ? 1.0f : std::min((GetTickCount() - g_set.openedAt) / 110.0f, 1.0f);
    const float ease = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
    const float sc = 0.82f + 0.18f * ease;
    q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = xr.localSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = g_setChain.sc;
    q.subImage.imageRect = { { 0, 0 }, { (int32_t)kSetW, h } };
    q.pose = g_set.panel;
    q.size = { (kSetW / 1000.0f) * sc, (h / 1000.0f) * sc };
    return true;
}

// Shared 3D cyan laser ray from either aiming controller to a target quad (VR Settings panel or docked menu button)
static bool BuildPanelLaserRay(const XrPosef& head, const XrCompositionLayerQuad& panel, XrTime time, XrCompositionLayerQuad& outRay, bool onlyWhenHit, bool* outHit = nullptr, int* outHand = nullptr, float* outU = nullptr, float* outV = nullptr)
{
    if (outHit) *outHit = false;
    if (outU) *outU = 0.5f;
    if (outV) *outV = 0.5f;
    int prefH = g_menuHand.load();
    if (outHand) *outHand = prefH;
    if (!time) return false;

    static Chain beam;
    if (!beam.sc && !MakeLineChain(beam, 0.22f, 0.86f, 1.0f)) return false;

    float hitU = 0.5f, hitV = 0.5f;
    auto testHand = [&](int h, XrPosef& aim, XrVector3f& dir, float& beamLen) -> bool {
        if (!xr.aimSpace[h] || !LocateSpace(xr.aimSpace[h], time, aim)) return false;
        dir = QRot(aim.orientation, { 0, 0, -1 });
        beamLen = onlyWhenHit ? 0.20f : 1.05f;
        XrQuaternionf inv = QConj(panel.pose.orientation);
        XrVector3f d = QRot(inv, dir);
        const auto& p = panel.pose.position;
        XrVector3f o = QRot(inv, { aim.position.x - p.x, aim.position.y - p.y, aim.position.z - p.z });
        if (o.z >= 0.0f && d.z < -0.001f) {
            float along = -o.z / d.z;
            float x = o.x + along * d.x, y = o.y + along * d.y;
            float u = 0.5f + x / panel.size.width, v = 0.5f - y / panel.size.height;
            if (along > 0.05f && along < 5.0f && u >= -0.04f && u <= 1.04f && v >= -0.04f && v <= 1.04f) {
                hitU = u;
                hitV = v;
                XrVector3f hit = CalAdd(p, QRot(panel.pose.orientation, { x, y, 0.004f }));
                XrVector3f toHit = CalSub(hit, aim.position);
                float dist = CalLen(toHit);
                if (dist > 0.05f) {
                    dir = { toHit.x / dist, toHit.y / dist, toHit.z / dist };
                    beamLen = dist - 0.015f;
                }
                return true;
            }
        }
        return false;
    };

    XrPosef aim = {};
    XrVector3f dir = {};
    float beamLen = 0.0f;
    int useH = prefH;
    bool hitPanel = testHand(prefH, aim, dir, beamLen);
    if (!hitPanel) {
        XrPosef aimAlt = {}; XrVector3f dirAlt = {}; float lenAlt = 0.0f;
        if (testHand(prefH ^ 1, aimAlt, dirAlt, lenAlt)) {
            useH = prefH ^ 1;
            g_menuHand = useH;
            aim = aimAlt; dir = dirAlt; beamLen = lenAlt;
            hitPanel = true;
        }
    }
    if (outHand) *outHand = useH;
    if (outHit) *outHit = hitPanel;
    if (outU && hitPanel) *outU = hitU;
    if (outV && hitPanel) *outV = hitV;
    if ((onlyWhenHit && !hitPanel) || beamLen < 0.04f) return false;

    const float startOff = 0.02f;
    XrVector3f mid = { aim.position.x + dir.x * (startOff + beamLen * 0.5f),
                       aim.position.y + dir.y * (startOff + beamLen * 0.5f),
                       aim.position.z + dir.z * (startOff + beamLen * 0.5f) };
    XrVector3f v = CalSub(head.position, mid);
    XrVector3f x = { dir.y * v.z - dir.z * v.y, dir.z * v.x - dir.x * v.z, dir.x * v.y - dir.y * v.x };
    const float xl = CalLen(x);
    if (xl < 1e-4f) return false;
    x = { x.x / xl, x.y / xl, x.z / xl };
    XrVector3f z = { x.y * dir.z - x.z * dir.y, x.z * dir.x - x.x * dir.z, x.x * dir.y - x.y * dir.x };
    outRay = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    outRay.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    outRay.space = xr.localSpace;
    outRay.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    outRay.subImage.swapchain = beam.sc;
    outRay.subImage.imageRect = { { 0, 0 }, { 16, 128 } };
    outRay.pose.orientation = BasisToQuat(x, dir, z);
    outRay.pose.position = mid;
    outRay.size = { 0.009f, beamLen };
    return true;
}

// Interactive dual docked bar below any curved or flat 16:9 menu screen: [НАСТРОЙКИ VR [Y]] + [СЕРВЕРЫ]
static int BuildMenuVRButton(const XrPosef& head, const MenuSurface& menuSurf, XrTime time, XrCompositionLayerQuad (&out)[2])
{
    if (!menuSurf.valid || SettingsIsOpen() || MoviePlaying() || StoreInUse()) { g_menuVrBtnHover = false; return 0; }
    static Chain btnChain;
    const UINT W = 380, H = 86;
    static int s_lastHover = -1, s_lastLang = -1, s_prevSide = 0;
    static bool s_trigWas = false, s_aWas = false;

    const float bw = std::min(std::max(menuSurf.width * 0.24f, 0.34f), 0.54f);
    const float bh = bw * ((float)H / (float)W);
    XrVector3f mUp  = QRot(menuSurf.screenPose.orientation, { 0, 1, 0 });
    XrVector3f mNrm = QRot(menuSurf.screenPose.orientation, { 0, 0, 1 });
    float drop = menuSurf.height * 0.5f + bh * 0.66f + 0.024f;
    XrVector3f bPos = {
        menuSurf.screenPose.position.x - mUp.x * drop + mNrm.x * 0.03f,
        menuSurf.screenPose.position.y - mUp.y * drop + mNrm.y * 0.03f,
        menuSurf.screenPose.position.z - mUp.z * drop + mNrm.z * 0.03f
    };
    XrQuaternionf tiltUp = { sinf(0.08f), 0, 0, cosf(0.08f) };
    XrCompositionLayerQuad btn = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    btn.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    btn.space = xr.localSpace;
    btn.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    btn.pose.position = bPos;
    btn.pose.orientation = QMul(menuSurf.screenPose.orientation, tiltUp);
    btn.size = { bw, bh };

    XrCompositionLayerQuad ray;
    bool rawHit = false;
    float hitU = 0.5f;
    int hitHand = g_menuHand.load();
    bool haveRay = BuildPanelLaserRay(head, btn, time, ray, true, &rawHit, &hitHand, &hitU);
    int hoverSide = rawHit ? 1 : 0;
    const bool hovered = (hoverSide != 0);
    g_menuVrBtnHover = hovered;
    if (hoverSide != 0 && hoverSide != s_prevSide) VRHaptic(hitHand, 0.25f, 0.025f);
    s_prevSide = hoverSide;

    bool trig = GetFloat(xr.trigger[hitHand]) > 0.65f;
    bool aBtn = GetBool(xr.btn[kA]);
    if (hovered && ((trig && !s_trigWas) || (aBtn && !s_aWas))) {
        g_menuVrBtnClick = hoverSide;
        Log("vr: game menu button[%d] -> opening %s", hoverSide, hoverSide == 2 ? "server browser" : "VR settings");
    }
    s_trigWas = trig;
    s_aWas = aBtn;

    if (!btnChain.sc || s_lastHover != hoverSide || s_lastLang != g_cfg.english) {
        s_lastHover = hoverSide;
        s_lastLang = g_cfg.english;
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), (LONG)W, -(LONG)H, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { DeleteDC(dc); return 0; }
        HGDIOBJ ob = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)W * H * 4);
        HFONT fn = CreateFontW(-32, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HGDIOBJ of = SelectObject(dc, fn);
        SetBkMode(dc, TRANSPARENT);
        auto drawPill = [&](int x0, int y0, int x1, int y1, bool isHov, const wchar_t* label, COLORREF idleBrd, COLORREF hovBrd) {
            const int c = 15;
            POINT pts[8] = { {x0 + c, y0}, {x1 - c, y0}, {x1, y0 + c}, {x1, y1 - c},
                             {x1 - c, y1}, {x0 + c, y1}, {x0, y1 - c}, {x0, y0 + c} };
            HBRUSH br = CreateSolidBrush(isHov ? RGB(24, 92, 122) : RGB(10, 24, 36));
            HPEN pn = CreatePen(PS_SOLID, isHov ? 4 : 3, isHov ? hovBrd : idleBrd);
            HGDIOBJ ob2 = SelectObject(dc, br), op2 = SelectObject(dc, pn);
            Polygon(dc, pts, 8);
            SelectObject(dc, op2); SelectObject(dc, ob2);
            DeleteObject(br); DeleteObject(pn);
            SetTextColor(dc, isHov ? RGB(255, 248, 220) : RGB(205, 244, 255));
            RECT rc = { x0 + 12, y0 + 2, x1 - 12, y1 - 2 };
            DrawTextW(dc, label, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        };
        drawPill(4, 4, (int)W - 4, (int)H - 4, hoverSide == 1,
                 Tr(L"\x041D\x0410\x0421\x0422\x0420\x041E\x0419\x041A\x0418 VR   [Y]", L"VR SETTINGS   [Y]"),
                 RGB(48, 205, 250), RGB(255, 175, 58));
        GdiFlush();
        std::vector<uint32_t> px((size_t)W * H, 0);
        const uint32_t* src = (const uint32_t*)bits;
        const bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (UINT y = 0; y < H; y++) {
            float scan = (y & 2) ? 0.94f : 1.0f;
            for (UINT x = 0; x < W; x++) {
                uint32_t col = src[y * W + x];
                if ((col & 0x00FFFFFF) == 0) continue;
                float a = hovered ? 0.96f : 0.88f;
                uint32_t r = (uint32_t)(((col >> 16) & 0xFF) * a * scan);
                uint32_t g = (uint32_t)(((col >> 8) & 0xFF) * a * scan);
                uint32_t b = (uint32_t)((col & 0xFF) * a * scan);
                px[y * W + x] = (rgba ? (r | (g << 8) | (b << 16)) : (b | (g << 8) | (r << 16))) | ((uint32_t)(255 * a) << 24);
            }
        }
        SelectObject(dc, of); DeleteObject(fn);
        SelectObject(dc, ob); DeleteObject(bmp); DeleteDC(dc);
        if (!UploadRectChain(btnChain, W, H, px)) return 0;
    }
    btn.subImage.swapchain = btnChain.sc;
    btn.subImage.imageRect = { { 0, 0 }, { (int32_t)W, (int32_t)H } };
    out[0] = btn;
    if (hovered && haveRay) { out[1] = ray; return 2; }
    return 1;
}

static bool IntersectMenuSurface(const MenuSurface& s, const XrPosef& aim,
                                 float& outU, float& outV, XrVector3f& outHitPos, XrQuaternionf& outHitOri, float& outDist)
{
    if (!s.valid) return false;
    XrVector3f aimDir = QRot(aim.orientation, { 0.0f, 0.0f, -1.0f });
    if (s.curved && s.radius > 0.05f && s.centralAngle > 0.05f) {
        XrQuaternionf inv = QConj(s.layerPose.orientation);
        XrVector3f o = QRot(inv, { aim.position.x - s.layerPose.position.x,
                                   aim.position.y - s.layerPose.position.y,
                                   aim.position.z - s.layerPose.position.z });
        XrVector3f d = QRot(inv, aimDir);
        float A = d.x * d.x + d.z * d.z;
        if (A < 1e-5f) return false;
        float B = o.x * d.x + o.z * d.z;
        float C = o.x * o.x + o.z * o.z - s.radius * s.radius;
        if (C >= 0.0f && B >= 0.0f) return false;   // if outside radius, ray must point inward toward cylinder axis
        float disc = B * B - A * C;
        if (disc < 0.0f) return false;
        float t = (-B + sqrtf(disc)) / A;
        if (t < 0.03f || t > 8.0f) return false;
        float hx = o.x + t * d.x, hy = o.y + t * d.y, hz = o.z + t * d.z;
        float theta = atan2f(hx, -hz);
        float u = 0.5f + theta / s.centralAngle;
        float v = 0.5f - hy / s.height;
        if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
        float sn = sinf(theta), cs = cosf(theta);
        outU = u; outV = v;
        outHitPos = CalAdd(s.layerPose.position, QRot(s.layerPose.orientation, { hx - sn * 0.005f, hy, hz + cs * 0.005f }));
        outHitOri = QMul(s.layerPose.orientation, XrQuaternionf{ 0.0f, sinf(-theta * 0.5f), 0.0f, cosf(-theta * 0.5f) });
        outDist = t;
        return true;
    }
    XrQuaternionf inv = QConj(s.screenPose.orientation);
    XrVector3f o = QRot(inv, { aim.position.x - s.screenPose.position.x,
                               aim.position.y - s.screenPose.position.y,
                               aim.position.z - s.screenPose.position.z });
    XrVector3f d = QRot(inv, aimDir);
    if (o.z >= 0.0f && d.z < -0.001f) {
        float t = -o.z / d.z;
        if (t < 0.03f || t > 8.0f) return false;
        float x = o.x + t * d.x, y = o.y + t * d.y;
        float u = 0.5f + x / s.width, v = 0.5f - y / s.height;
        if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
        outU = u; outV = v;
        outHitPos = CalAdd(s.screenPose.position, QRot(s.screenPose.orientation, { x, y, 0.005f }));
        outHitOri = s.screenPose.orientation;
        outDist = t;
        return true;
    }
    return false;
}

// Unified VR laser + hit-dot (active on Main Menu, Pause Menu, Teletraan-1 Store) with dual-hand switching & short off-screen tail
static int BuildMenuPointerLayers(const XrPosef& head, const MenuSurface& surf, XrTime time,
                                  bool suppressed, XrCompositionLayerQuad (&out)[2])
{
    static bool s_armed[2] = {};
    static bool s_prevGfxHover = false;
    if (!time || !surf.valid || suppressed || MovieAnyPlaying()) {
        s_armed[0] = s_armed[1] = false;
        s_prevGfxHover = false;
        g_menuRayOnPanel = false;
        MenuPointer(-1.0f, -1.0f, false, 0.0f, false);
        return 0;
    }
    int h = g_menuHand.load();
    XrPosef aim = {};
    float u = 0, v = 0, dist = 0;
    XrVector3f hitPos = {};
    XrQuaternionf hitOri = { 0, 0, 0, 1 };
    bool haveAim = xr.aimSpace[h] && LocateSpace(xr.aimSpace[h], time, aim);
    bool hit = haveAim && IntersectMenuSurface(surf, aim, u, v, hitPos, hitOri, dist);
    if (!hit) {
        XrPosef altAim = {}; float altU = 0, altV = 0, altDist = 0;
        XrVector3f altPos = {}; XrQuaternionf altOri = { 0, 0, 0, 1 };
        int alt = h ^ 1;
        if (xr.aimSpace[alt] && LocateSpace(xr.aimSpace[alt], time, altAim) &&
            IntersectMenuSurface(surf, altAim, altU, altV, altPos, altOri, altDist)) {
            h = alt;
            g_menuHand = alt;
            aim = altAim; u = altU; v = altV; hitPos = altPos; hitOri = altOri; dist = altDist;
            haveAim = true;
            hit = true;
        }
    }
    if (!haveAim) {
        g_menuRayOnPanel = false;
        MenuPointer(-1.0f, -1.0f, false, 0.0f, true);
        return 0;
    }

    static Chain beam, dot, dotActive;
    if (!beam.sc && !MakeLineChain(beam, 0.22f, 0.86f, 1.0f)) return 0;
    if (!dot.sc && !MakeDotChain(dot, 0.25f, 0.88f, 1.0f)) return 0;
    if (!dotActive.sc && !MakeDotChain(dotActive, 1.0f, 0.72f, 0.20f)) return 0;

    bool down = GetFloat(xr.trigger[h]) > 0.55f;
    if (hit) {
        if (!down) s_armed[h] = true;
        float uFull = ((float)surf.crop.offset.x + u * (float)surf.crop.extent.width) / (float)surf.texW;
        float vFull = ((float)surf.crop.offset.y + v * (float)surf.crop.extent.height) / (float)surf.texH;
        g_menuRayOnPanel = true;
        bool hov = false;
        if (ServerBrowserIsOpen()) {
            MenuPointer(-1.0f, -1.0f, false, 0.0f, false);
            ServerBrowserPointer(u, v, s_armed[h] && down, TakeMenuWheelDelta(), true, false);
            hov = ServerBrowserPointerHover();
        } else {
            MenuPointer(uFull, vFull, s_armed[h] && down, TakeMenuWheelDelta(), true);
            hov = GfxMenuPointerHover();
        }
        if (hov && !s_prevGfxHover) VRHaptic(h, 0.16f, 0.014f);
        s_prevGfxHover = hov;
    } else {
        s_armed[h] = false;
        s_prevGfxHover = false;
        g_menuRayOnPanel = false;
        if (ServerBrowserIsOpen()) ServerBrowserPointer(-1.0f, -1.0f, false, 0.0f, false, false);
        MenuPointer(-1.0f, -1.0f, false, 0.0f, true);
    }

    XrVector3f dir = QRot(aim.orientation, { 0.0f, 0.0f, -1.0f });
    float beamLen = 0.20f;   // short ~20 cm emitter tail when pointing away from screen
    if (hit) {
        XrVector3f toHit = CalSub(hitPos, aim.position);
        float d = CalLen(toHit);
        if (d > 0.05f) {
            dir = { toHit.x / d, toHit.y / d, toHit.z / d };
            beamLen = d - 0.015f;
        }
    }
    int nLayers = 0;
    if (beamLen >= 0.04f) {
        const float startOff = 0.02f;
        XrVector3f mid = { aim.position.x + dir.x * (startOff + beamLen * 0.5f),
                           aim.position.y + dir.y * (startOff + beamLen * 0.5f),
                           aim.position.z + dir.z * (startOff + beamLen * 0.5f) };
        XrVector3f hv = CalSub(head.position, mid);
        XrVector3f bx = { dir.y * hv.z - dir.z * hv.y, dir.z * hv.x - dir.x * hv.z, dir.x * hv.y - dir.y * hv.x };
        const float xl = CalLen(bx);
        if (xl >= 1e-4f) {
            bx = { bx.x / xl, bx.y / xl, bx.z / xl };
            XrVector3f bz = { bx.y * dir.z - bx.z * dir.y, bx.z * dir.x - bx.x * dir.z, bx.x * dir.y - bx.y * dir.x };
            XrCompositionLayerQuad& ray = out[nLayers++];
            ray = { XR_TYPE_COMPOSITION_LAYER_QUAD };
            ray.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            ray.space = xr.localSpace;
            ray.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            ray.subImage.swapchain = beam.sc;
            ray.subImage.imageRect = { { 0, 0 }, { 16, 128 } };
            ray.pose.orientation = BasisToQuat(bx, dir, bz);
            ray.pose.position = mid;
            ray.size = { 0.008f, beamLen };
        }
    }
    if (hit) {
        const float dotSize = (s_armed[h] && down) ? 0.022f : 0.017f;
        XrCompositionLayerQuad& dLayer = out[nLayers++];
        dLayer = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        dLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        dLayer.space = xr.localSpace;
        dLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        dLayer.subImage.swapchain = (s_armed[h] && down) ? dotActive.sc : dot.sc;
        dLayer.subImage.imageRect = { { 0, 0 }, { 64, 64 } };
        dLayer.pose.position = hitPos;
        dLayer.pose.orientation = hitOri;
        dLayer.size = { dotSize, dotSize };
    }
    return nLayers;
}

static bool g_ccCockpitPlaced = false;
static XrVector3f g_ccAnchorPos = { 0.0f, 0.0f, 0.0f };
static float g_ccAnchorYaw = 0.0f;
static bool g_ccArmed[2] = {};
static bool g_ccTrigWas[2] = {};
static bool g_ccAWas = false;
static bool g_ccPrevOverview = false;
static int  g_ccPrevBtnHoverId = 0;

static void ResetCustomCharVRState()
{
    g_ccCockpitPlaced = false;
    g_ccVrBtnHover = false;
    g_ccArmed[0] = g_ccArmed[1] = false;
    g_ccTrigWas[0] = g_ccTrigWas[1] = false;
    g_ccAWas = false;
    g_ccPrevOverview = false;
    g_ccPrevBtnHoverId = 0;
    CustomCharSetLaserOnWing(false);
}
void ResetCustomCharVRStateRef() { ResetCustomCharVRState(); }

static std::wstring Utf8ToW(const char* s)
{
    if (!s || !s[0]) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

static bool BuildCustomCharLayers(const XrPosef& head, XrTime time, bool suppressed,
                                  const XrCompositionLayerBaseHeader** layers,
                                  uint32_t& count, uint32_t maxLayers)
{
    CustomCharVRState st = {};
    CustomCharGetVRState(st);
    if (!st.active || st.modal) return false;

    static XrCompositionLayerQuad s_ccQuads[12] = {};
    auto pushCc = [&](const XrCompositionLayerQuad& q) {
        if (q.subImage.swapchain == XR_NULL_HANDLE) return;
        if (count < maxLayers && count < 16) {
            uint32_t idx = count;
            if (idx < 12) {
                s_ccQuads[idx] = q;
                layers[count++] = (const XrCompositionLayerBaseHeader*)&s_ccQuads[idx];
            }
        }
    };

    const bool recenterNow = g_menuRecenterReq.exchange(false);
    if (!g_ccCockpitPlaced || recenterNow) {
        XrVector3f fwd = QRot(head.orientation, { 0.0f, 0.0f, -1.0f });
        float headYaw = atan2f(-fwd.x, -fwd.z);
        g_ccAnchorPos = head.position;
        g_ccAnchorYaw = headYaw;
        g_ccCockpitPlaced = true;
        float hp[3] = { head.position.x, head.position.y, head.position.z };
        if (recenterNow) CustomCharRecenter(headYaw, hp);
        else             CustomCharSetInitialAnchor(headYaw, hp);
    }

    auto yawQuatDeg = [](float deg) -> XrQuaternionf {
        float rad = deg * 0.0174532925f * 0.5f;
        return { 0.0f, sinf(rad), 0.0f, cosf(rad) };
    };
    XrQuaternionf anchorQ = { 0.0f, sinf(g_ccAnchorYaw * 0.5f), 0.0f, cosf(g_ccAnchorYaw * 0.5f) };
    auto makeQuad = [&](XrSwapchain sc, XrRect2Di rect, float dx, float dy, float dz,
                        float yawDeg, float tiltDeg, float w, float h) -> XrCompositionLayerQuad {
        XrCompositionLayerQuad q = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        q.space = xr.localSpace;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = sc;
        q.subImage.imageRect = rect;
        XrVector3f off = QRot(anchorQ, { dx, dy, dz });
        q.pose.position = { g_ccAnchorPos.x + off.x, g_ccAnchorPos.y + off.y, g_ccAnchorPos.z + off.z };
        float tRad = tiltDeg * 0.0174532925f * 0.5f;
        XrQuaternionf tiltQ = { sinf(tRad), 0.0f, 0.0f, cosf(tRad) };
        q.pose.orientation = QMul(anchorQ, QMul(yawQuatDeg(yawDeg), tiltQ));
        q.size = { w, h };
        return q;
    };

    static Chain s_arrowL, s_arrowR, s_hdrOverview, s_hdrEdit, s_overviewDeck, s_editDeck;
    static Chain s_rayBeam, s_rayDot, s_rayDotAct;
    if (!s_rayBeam.sc) MakeLineChain(s_rayBeam, 0.22f, 0.86f, 1.0f);
    if (!s_rayDot.sc) MakeDotChain(s_rayDot, 0.25f, 0.88f, 1.0f);
    if (!s_rayDotAct.sc) MakeDotChain(s_rayDotAct, 1.0f, 0.72f, 0.20f);

    // Hit-test targets collected before drawing textures so hover highlights match this exact frame
    struct CcTarget {
        int id;         // 1=LeftWing, 2=RightWing, 10=ArrowL, 11=ArrowR, 20=ClassBar, 25=OverviewDeck, 30=EditDeck
        XrCompositionLayerQuad quad;
    };
    std::vector<CcTarget> targets;
    targets.reserve(6);

    const bool haveEditHud = g_hudHasImage && (g_hudChain.sc != XR_NULL_HANDLE) && g_hudChain.width > 0 && g_hudChain.height > 0;
    XrRect2Di fullCrop = haveEditHud ? ComputeMenuCrop(g_hudChain.width, g_hudChain.height, nullptr, false) : XrRect2Di{ {0,0}, {1280,720} };

    // Cleanly framed Overview & Edit quads (zero overlap around 1.575 m figurine)
    XrCompositionLayerQuad qArrowL   = makeQuad(s_arrowL.sc,      { {0,0}, {120,160}  }, -0.58f, -0.02f, -1.26f, +16.0f,  0.0f, 0.13f, 0.175f);
    XrCompositionLayerQuad qArrowR   = makeQuad(s_arrowR.sc,      { {0,0}, {120,160}  }, +0.58f, -0.02f, -1.26f, -16.0f,  0.0f, 0.13f, 0.175f);
    XrCompositionLayerQuad qHdrOver  = makeQuad(s_hdrOverview.sc, { {0,0}, {1080,148} },  0.00f, +0.52f, -1.32f,   0.0f, -6.0f, 1.08f, 0.148f);
    XrCompositionLayerQuad qHdrEdit  = makeQuad(s_hdrEdit.sc,     { {0,0}, {1080,96}  },  0.00f, +0.53f, -1.34f,   0.0f, -6.0f, 1.08f, 0.096f);
    XrCompositionLayerQuad qOverDeck = makeQuad(s_overviewDeck.sc,{ {0,0}, {1140,154} },  0.00f, -0.52f, -1.10f,   0.0f,+22.0f, 1.10f, 0.148f);

    // Edit Scaleform wings: V=0.02..0.845 crops out duplicate native bottom bar (V=0.86..0.93) while keeping all cards & tabs
    constexpr float kWingV0 = 0.02f, kWingV1 = 0.845f;
    constexpr float kLeftU0 = 0.00f, kLeftU1 = 0.36f;
    constexpr float kRightU0 = 0.535f, kRightU1 = 1.00f;
    XrRect2Di leftRect = {
        { fullCrop.offset.x + lroundf(fullCrop.extent.width * kLeftU0),
          fullCrop.offset.y + lroundf(fullCrop.extent.height * kWingV0) },
        { std::max(1, (int)lroundf(fullCrop.extent.width * (kLeftU1 - kLeftU0))),
          std::max(1, (int)lroundf(fullCrop.extent.height * (kWingV1 - kWingV0))) }
    };
    XrRect2Di rightRect = {
        { fullCrop.offset.x + lroundf(fullCrop.extent.width * kRightU0), leftRect.offset.y },
        { std::max(1, (int)lroundf(fullCrop.extent.width * (kRightU1 - kRightU0))), leftRect.extent.height }
    };
    const float wingH = 1.10f;
    const float leftWingW  = wingH * ((float)leftRect.extent.width  / (float)leftRect.extent.height);
    const float rightWingW = wingH * ((float)rightRect.extent.width / (float)rightRect.extent.height);
    XrCompositionLayerQuad qLeftWing  = makeQuad(haveEditHud ? g_hudChain.sc : XR_NULL_HANDLE, leftRect,  -1.04f, -0.01f, -1.32f, +26.0f, 0.0f, leftWingW, wingH);
    XrCompositionLayerQuad qRightWing = makeQuad(haveEditHud ? g_hudChain.sc : XR_NULL_HANDLE, rightRect, +1.06f, -0.01f, -1.32f, -26.0f, 0.0f, rightWingW, wingH);
    XrCompositionLayerQuad qDeck      = makeQuad(s_editDeck.sc, { {0,0}, {1220,154} }, 0.00f, -0.53f, -1.10f, 0.0f, +22.0f, 1.18f, 0.148f);

    if (st.overview) {
        targets.push_back({ 10, qArrowL });
        targets.push_back({ 11, qArrowR });
        targets.push_back({ 20, qHdrOver });
        targets.push_back({ 25, qOverDeck });
    } else {
        if (haveEditHud) {
            targets.push_back({ 1, qLeftWing });
            targets.push_back({ 2, qRightWing });
        }
        targets.push_back({ 30, qDeck });
    }

    if (st.overview != g_ccPrevOverview) {
        g_ccArmed[0] = g_ccArmed[1] = false;
        g_ccPrevOverview = st.overview;
    }

    int hitTargetId = 0;
    int hitSubId = 0;   // 10=ArrowL, 11=ArrowR, 20..23=Classes, 24..27=OverDeck, 30..34=EditDeck
    float hitU = 0.5f, hitV = 0.5f, hitDist = 99.0f;
    XrVector3f bestHitPos = {};
    XrQuaternionf bestHitOri = { 0, 0, 0, 1 };
    int hitHand = g_menuHand.load();
    XrPosef hitAim = {};
    bool haveAnyAim = false;

    auto raycastTargets = [&](int h, XrPosef& outAim, int& outId, float& outU, float& outV,
                              XrVector3f& outPos, XrQuaternionf& outOri, float& outD) -> bool {
        if (!time || !xr.aimSpace[h] || !LocateSpace(xr.aimSpace[h], time, outAim)) return false;
        haveAnyAim = true;
        XrVector3f dir = QRot(outAim.orientation, { 0, 0, -1 });
        float bestD = 99.0f;
        bool found = false;
        for (const auto& t : targets) {
            XrQuaternionf inv = QConj(t.quad.pose.orientation);
            XrVector3f d = QRot(inv, dir);
            const auto& p = t.quad.pose.position;
            XrVector3f o = QRot(inv, { outAim.position.x - p.x, outAim.position.y - p.y, outAim.position.z - p.z });
            if (o.z >= 0.0f && d.z < -0.001f) {
                float along = -o.z / d.z;
                if (along > 0.05f && along < bestD && along < 6.0f) {
                    float x = o.x + along * d.x, y = o.y + along * d.y;
                    float u = 0.5f + x / t.quad.size.width;
                    float v = 0.5f - y / t.quad.size.height;
                    if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
                        bestD = along;
                        outId = t.id;
                        outU = u; outV = v;
                        outPos = CalAdd(p, QRot(t.quad.pose.orientation, { x, y, 0.005f }));
                        outOri = t.quad.pose.orientation;
                        outD = along;
                        found = true;
                    }
                }
            }
        }
        return found;
    };

    if (!suppressed && time) {
        if (!raycastTargets(hitHand, hitAim, hitTargetId, hitU, hitV, bestHitPos, bestHitOri, hitDist)) {
            XrPosef altAim = {}; int altId = 0; float altU = 0, altV = 0, altD = 99.0f;
            XrVector3f altPos = {}; XrQuaternionf altOri = { 0, 0, 0, 1 };
            if (raycastTargets(hitHand ^ 1, altAim, altId, altU, altV, altPos, altOri, altD)) {
                hitHand ^= 1;
                g_menuHand = hitHand;
                hitAim = altAim; hitTargetId = altId; hitU = altU; hitV = altV;
                bestHitPos = altPos; bestHitOri = altOri; hitDist = altD;
            }
        }
    }

    // Pixel-exact VR button hit-testing (gaps and margins return -1)
    if (hitTargetId == 10 || hitTargetId == 11) {
        hitSubId = hitTargetId;
    } else if (hitTargetId == 20) {
        int col = CustomCharHitTestClassBar(hitU, hitV, st.overview);
        if (col >= 0 && col < 4) hitSubId = 20 + col;
    } else if (hitTargetId == 25) {
        int col = CustomCharHitTestOverviewDeck(hitU, hitV);
        if (col >= 0 && col < 4) hitSubId = 24 + col; // 24=Edit, 25=Faction, 26=Scale, 27=Back
    } else if (hitTargetId == 30) {
        int col = CustomCharHitTestEditDeck(hitU, hitV);
        if (col >= 0 && col < 5) hitSubId = 30 + col; // 30=PrevTab, 31=NextTab, 32=Transform, 33=Scale, 34=Back
    }

    g_ccVrBtnHover = (hitSubId >= 10);
    g_menuRayOnPanel = (hitTargetId == 1 || hitTargetId == 2);
    CustomCharSetLaserOnWing(hitTargetId == 1 || hitTargetId == 2);

    if (hitSubId >= 10 && hitSubId != g_ccPrevBtnHoverId) VRHaptic(hitHand, 0.18f, 0.015f);
    g_ccPrevBtnHoverId = hitSubId;

    bool trig0 = !suppressed ? (GetFloat(xr.trigger[0]) > 0.55f) : false;
    bool trig1 = !suppressed ? (GetFloat(xr.trigger[1]) > 0.55f) : false;
    bool trigDown = (hitHand == 0) ? trig0 : trig1;
    bool aBtnNow = (!suppressed) ? GetBool(xr.btn[kA]) : false;
    if (!trig0) g_ccArmed[0] = true;
    if (!trig1) g_ccArmed[1] = true;

    if (hitSubId >= 10 && ((trigDown && !g_ccTrigWas[hitHand] && g_ccArmed[hitHand]) || (aBtnNow && !g_ccAWas))) {
        g_in.afterMenu = true; // prevent 1-frame A leak into XInput on VR button click
        if (hitSubId == 10) CustomCharTriggerPrevNext(-1);
        else if (hitSubId == 11) CustomCharTriggerPrevNext(+1);
        else if (hitSubId >= 20 && hitSubId <= 23) CustomCharSelectSlot(hitSubId - 20);
        else if (hitSubId == 24) CustomCharTriggerEdit();
        else if (hitSubId == 25) CustomCharTriggerFaction();
        else if (hitSubId == 26) CustomCharToggleScale();
        else if (hitSubId == 27) CustomCharTriggerBack();
        else if (hitSubId == 30) CustomCharTriggerPrevTab();
        else if (hitSubId == 31) CustomCharTriggerNextTab();
        else if (hitSubId == 32) CustomCharTriggerTransform();
        else if (hitSubId == 33) CustomCharToggleScale();
        else if (hitSubId == 34) CustomCharTriggerBack();
        MenuPointer(-1.0f, -1.0f, false, 0.0f, false);
    } else if (haveEditHud && (hitTargetId == 1 || hitTargetId == 2)) {
        float cropU0 = (hitTargetId == 1) ? kLeftU0 : kRightU0;
        float cropU1 = (hitTargetId == 1) ? kLeftU1 : kRightU1;
        float uMenu = cropU0 + hitU * (cropU1 - cropU0);
        float vMenu = kWingV0 + hitV * (kWingV1 - kWingV0);
        float uFull = ((float)fullCrop.offset.x + uMenu * (float)fullCrop.extent.width) / (float)g_hudChain.width;
        float vFull = ((float)fullCrop.offset.y + vMenu * (float)fullCrop.extent.height) / (float)g_hudChain.height;
        MenuPointer(uFull, vFull, g_ccArmed[hitHand] && trigDown, TakeMenuWheelDelta(), true);
    } else {
        MenuPointer(-1.0f, -1.0f, false, 0.0f, haveAnyAim);
    }
    g_ccTrigWas[0] = trig0;
    g_ccTrigWas[1] = trig1;
    g_ccAWas = aBtnNow;

    // Redraw native TFOC-styled VR textures on state, hover, faction, level, or language change
    const bool rgbaFmt = (xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM);
    const bool en = (g_cfg.english != 0);
    static int s_lastArrowHovL = -1, s_lastArrowHovR = -1;
    static int s_lastHdrOverSlot = -1, s_lastHdrOverHov = -1, s_lastHdrOverFac = -9;
    static int s_lastHdrEditSlot = -1, s_lastHdrEditFac = -9;
    static char s_lastLvlOver[64] = "", s_lastLvlEdit[64] = "";
    static int s_lastOverHov = -1, s_lastOverFig = -1, s_lastOverFac = -9;
    static int s_lastDeckHov = -1, s_lastDeckFig = -1;
    static int s_lastCcEng = -1;
    const bool langChanged = (s_lastCcEng != g_cfg.english);
    s_lastCcEng = g_cfg.english;

    std::vector<uint32_t> px;
    if (!s_arrowL.sc || s_lastArrowHovL != (hitSubId == 10)) {
        s_lastArrowHovL = (hitSubId == 10);
        CustomCharRenderArrow(px, 120, 160, false, s_lastArrowHovL != 0, rgbaFmt);
        UploadRectChain(s_arrowL, 120, 160, px);
    }
    if (!s_arrowR.sc || s_lastArrowHovR != (hitSubId == 11)) {
        s_lastArrowHovR = (hitSubId == 11);
        CustomCharRenderArrow(px, 120, 160, true, s_lastArrowHovR != 0, rgbaFmt);
        UploadRectChain(s_arrowR, 120, 160, px);
    }

    int barHov = (hitSubId >= 20 && hitSubId <= 23) ? (hitSubId - 20) : -1;
    if (st.overview) {
        if (!s_hdrOverview.sc || langChanged || s_lastHdrOverSlot != st.activeSlot ||
            s_lastHdrOverHov != barHov || s_lastHdrOverFac != st.factionId || strcmp(s_lastLvlOver, st.levelLabel) != 0) {
            s_lastHdrOverSlot = st.activeSlot;
            s_lastHdrOverHov = barHov;
            s_lastHdrOverFac = st.factionId;
            snprintf(s_lastLvlOver, sizeof s_lastLvlOver, "%s", st.levelLabel);
            CustomCharRenderHeader(px, 1080, 148, st, barHov, en, rgbaFmt);
            UploadRectChain(s_hdrOverview, 1080, 148, px);
        }
    } else {
        if (!s_hdrEdit.sc || langChanged || s_lastHdrEditSlot != st.activeSlot ||
            s_lastHdrEditFac != st.factionId || strcmp(s_lastLvlEdit, st.levelLabel) != 0) {
            s_lastHdrEditSlot = st.activeSlot;
            s_lastHdrEditFac = st.factionId;
            snprintf(s_lastLvlEdit, sizeof s_lastLvlEdit, "%s", st.levelLabel);
            CustomCharRenderHeader(px, 1080, 96, st, -1, en, rgbaFmt);
            UploadRectChain(s_hdrEdit, 1080, 96, px);
        }
    }

    int overHov = (hitSubId >= 24 && hitSubId <= 27) ? (hitSubId - 24) : -1;
    if (st.overview && (!s_overviewDeck.sc || langChanged || s_lastOverHov != overHov ||
                        s_lastOverFig != (st.isFigurine ? 1 : 0) || s_lastOverFac != st.factionId)) {
        s_lastOverHov = overHov;
        s_lastOverFig = st.isFigurine ? 1 : 0;
        s_lastOverFac = st.factionId;
        CustomCharRenderOverviewDeck(px, 1140, 154, st, overHov, en, rgbaFmt);
        UploadRectChain(s_overviewDeck, 1140, 154, px);
    }

    int deckHov = (hitSubId >= 30 && hitSubId <= 34) ? (hitSubId - 30) : -1;
    if (st.edit && (!s_editDeck.sc || langChanged || s_lastDeckHov != deckHov || s_lastDeckFig != (st.isFigurine ? 1 : 0))) {
        s_lastDeckHov = deckHov;
        s_lastDeckFig = st.isFigurine ? 1 : 0;
        CustomCharRenderEditDeck(px, 1220, 154, st, deckHov, en, rgbaFmt);
        UploadRectChain(s_editDeck, 1220, 154, px);
    }

    // Re-resolve quad swapchain handles after possible lazy upload & push layers
    if (st.overview) {
        qArrowL.subImage.swapchain = s_arrowL.sc;
        qArrowR.subImage.swapchain = s_arrowR.sc;
        qOverDeck.subImage.swapchain = s_overviewDeck.sc;
        qHdrOver.subImage.swapchain = s_hdrOverview.sc;
        pushCc(qArrowL);
        pushCc(qArrowR);
        pushCc(qOverDeck);
        pushCc(qHdrOver);
    } else {
        pushCc(qLeftWing);
        pushCc(qRightWing);
        qDeck.subImage.swapchain = s_editDeck.sc;
        qHdrEdit.subImage.swapchain = s_hdrEdit.sc;
        pushCc(qDeck);
        pushCc(qHdrEdit);
    }

    // Laser ray + hit dot
    if (!suppressed && haveAnyAim && s_rayBeam.sc) {
        XrVector3f dir = QRot(hitAim.orientation, { 0, 0, -1 });
        float beamLen = 0.22f;
        if (hitTargetId > 0) {
            XrVector3f toHit = CalSub(bestHitPos, hitAim.position);
            float d = CalLen(toHit);
            if (d > 0.05f) {
                dir = { toHit.x / d, toHit.y / d, toHit.z / d };
                beamLen = d - 0.015f;
            }
        }
        if (beamLen >= 0.04f) {
            const float startOff = 0.02f;
            XrVector3f mid = { hitAim.position.x + dir.x * (startOff + beamLen * 0.5f),
                               hitAim.position.y + dir.y * (startOff + beamLen * 0.5f),
                               hitAim.position.z + dir.z * (startOff + beamLen * 0.5f) };
            XrVector3f hv = CalSub(head.position, mid);
            XrVector3f bx = { dir.y * hv.z - dir.z * hv.y, dir.z * hv.x - dir.x * hv.z, dir.x * hv.y - dir.y * hv.x };
            float xl = CalLen(bx);
            if (xl >= 1e-4f) {
                bx = { bx.x / xl, bx.y / xl, bx.z / xl };
                XrVector3f bz = { bx.y * dir.z - bx.z * dir.y, bx.z * dir.x - bx.x * dir.z, bx.x * dir.y - bx.y * dir.x };
                XrCompositionLayerQuad ray = { XR_TYPE_COMPOSITION_LAYER_QUAD };
                ray.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                ray.space = xr.localSpace;
                ray.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                ray.subImage.swapchain = s_rayBeam.sc;
                ray.subImage.imageRect = { { 0, 0 }, { 16, 128 } };
                ray.pose.orientation = BasisToQuat(bx, dir, bz);
                ray.pose.position = mid;
                ray.size = { 0.008f, beamLen };
                pushCc(ray);
            }
        }
        if (hitTargetId > 0 && s_rayDot.sc) {
            const float ds = (g_ccArmed[hitHand] && trigDown) ? 0.022f : 0.017f;
            XrCompositionLayerQuad dl = { XR_TYPE_COMPOSITION_LAYER_QUAD };
            dl.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            dl.space = xr.localSpace;
            dl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            dl.subImage.swapchain = (g_ccArmed[hitHand] && trigDown) ? s_rayDotAct.sc : s_rayDot.sc;
            dl.subImage.imageRect = { { 0, 0 }, { 64, 64 } };
            dl.pose.position = bestHitPos;
            dl.pose.orientation = bestHitOri;
            dl.size = { ds, ds };
            pushCc(dl);
        }
    }
    return true;
}

static void SavePanoFaceIfPending(ID3D11Texture2D* bb)
{
    char prefix[64] = {};
    int face = -1;
    {
        std::lock_guard<std::mutex> lock(g_panoCapMutex);
        if (g_panoCapFace < 0 || g_panoCapFace >= 6 || !g_panoCapPrefix[0]) return;
        strcpy_s(prefix, g_panoCapPrefix);
        face = g_panoCapFace;
        g_panoCapFace = -1;
    }
    if (!bb || !xr.device) return;
    D3D11_TEXTURE2D_DESC bd = {};
    bb->GetDesc(&bd);
    if (!bd.Width || !bd.Height) return;

    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    ID3D11Texture2D* resolved = nullptr;
    ID3D11Texture2D* src = bb;
    if (imm && bd.SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC rd = bd;
        rd.SampleDesc = { 1, 0 };
        rd.BindFlags = 0; rd.MiscFlags = 0;
        if (SUCCEEDED(xr.device->CreateTexture2D(&rd, nullptr, &resolved)) && resolved) {
            imm->ResolveSubresource(resolved, 0, bb, 0, ReadFormat(bd.Format));
            src = resolved;
        }
    }
    D3D11_TEXTURE2D_DESC sd = bd;
    sd.SampleDesc = { 1, 0 };
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0; sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.Format = ReadFormat(bd.Format);
    ID3D11Texture2D* stage = nullptr;
    if (imm && SUCCEEDED(xr.device->CreateTexture2D(&sd, nullptr, &stage)) && stage) {
        imm->CopyResource(stage, src);
        D3D11_MAPPED_SUBRESOURCE mr = {};
        if (SUCCEEDED(imm->Map(stage, 0, D3D11_MAP_READ, 0, &mr))) {
            std::wstring dir = ModDir() + L"menu_rooms";
            CreateDirectoryW(dir.c_str(), nullptr);
            wchar_t wp[MAX_PATH];
            swprintf_s(wp, L"%ls\\raw_%S_f%d.bmp", dir.c_str(), prefix, face);
            const int S = (int)std::min(bd.Width, bd.Height);
            const int ox = ((int)bd.Width - S) / 2, oy = ((int)bd.Height - S) / 2;
            const bool isBg = (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM || sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                               sd.Format == DXGI_FORMAT_B8G8R8X8_UNORM || sd.Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
            const int rowBytes = ((S * 3 + 3) & ~3);
            std::vector<uint8_t> bmp((size_t)rowBytes * S, 0);
            for (int y = 0; y < S; ++y) {
                const uint8_t* sp = (const uint8_t*)mr.pData + (size_t)(oy + y) * mr.RowPitch + (size_t)ox * 4;
                uint8_t* dp = bmp.data() + (size_t)y * rowBytes;
                for (int x = 0; x < S; ++x) {
                    if (isBg) { dp[x * 3 + 0] = sp[x * 4 + 0]; dp[x * 3 + 1] = sp[x * 4 + 1]; dp[x * 3 + 2] = sp[x * 4 + 2]; }
                    else      { dp[x * 3 + 0] = sp[x * 4 + 2]; dp[x * 3 + 1] = sp[x * 4 + 1]; dp[x * 3 + 2] = sp[x * 4 + 0]; }
                }
            }
            BITMAPFILEHEADER bfh = {};
            BITMAPINFOHEADER bih = {};
            bfh.bfType = 0x4D42;
            bfh.bfOffBits = sizeof(bfh) + sizeof(bih);
            bfh.bfSize = bfh.bfOffBits + (DWORD)bmp.size();
            bih.biSize = sizeof(bih);
            bih.biWidth = S;
            bih.biHeight = -S;   // top-down
            bih.biPlanes = 1;
            bih.biBitCount = 24;
            bih.biCompression = BI_RGB;
            FILE* f = _wfopen(wp, L"wb");
            if (f) {
                fwrite(&bfh, sizeof(bfh), 1, f);
                fwrite(&bih, sizeof(bih), 1, f);
                fwrite(bmp.data(), bmp.size(), 1, f);
                fclose(f);
                Log("vr: panocap saved %ls (%dx%d)", wp, S, S);
            }
            imm->Unmap(stage, 0);
        }
        stage->Release();
    }
    SafeRelease(resolved);
    SafeRelease(imm);
}

// debug: a watchdog that logs the game thread's stack when a frame takes far too long (finds what freezes it)
static std::atomic<LONGLONG> g_wdLast{ 0 };
static std::atomic<DWORD> g_wdThread{ 0 };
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
        LONGLONG last = g_wdLast.load(std::memory_order_relaxed);
        DWORD tid = g_wdThread.load(std::memory_order_relaxed);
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

static bool RenderMenuRoomProjection(ID3D11Texture2D* bb, XrTime displayTime, const MenuSurface* ptrSurf, XrPosef& outHead)
{
    outHead = { { 0, 0, 0, 1 }, { 0, 0, 0 } };
    if (!bb || !xr.device || !displayTime) return false;
    D3D11_TEXTURE2D_DESC bd = {};
    bb->GetDesc(&bd);
    if (!bd.Width || !bd.Height) return false;
    for (int e = 0; e < 2; ++e) {
        if (!g_eyes[e].sc || g_eyes[e].width != bd.Width || g_eyes[e].height != bd.Height)
            if (!CreateChain(g_eyes[e], bd.Width, bd.Height)) return false;
    }
    LogEyesVirtualMemoryOnce();
    UpdateStageFloor(displayTime);
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = displayTime;
    li.space = xr.localSpace;
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    XrView views[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(xr.session, &li, &vs, 2, &n, views)) || n != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
        return false;
    outHead = views[0].pose;
    outHead.position.x = 0.5f * (views[0].pose.position.x + views[1].pose.position.x);
    outHead.position.y = 0.5f * (views[0].pose.position.y + views[1].pose.position.y);
    outHead.position.z = 0.5f * (views[0].pose.position.z + views[1].pose.position.z);

    float standEye = 1.65f, bias = 0.0f;
    VRFloorCalibration(standEye, bias);
    float floorY = -(standEye - bias);
    if (floorY < -1.95f) floorY = -1.95f;
    if (floorY > -1.05f) floorY = -1.05f;

    MenuRoomHands hands = {};
    hands.activeHand = g_menuHand.load();
    hands.showEmitters = !CameraInGameplay() && (!MoviePlaying() || SettingsIsOpen());
    for (int h = 0; h < 2; ++h) {
        XrPosef aim = {};
        if (xr.aimSpace[h] && LocateSpace(xr.aimSpace[h], displayTime, aim)) {
            hands.valid[h] = true;
            hands.pos[h][0] = aim.position.x; hands.pos[h][1] = aim.position.y; hands.pos[h][2] = aim.position.z;
            XrVector3f f = QRot(aim.orientation, { 0.0f, 0.0f, -1.0f });
            hands.fwd[h][0] = f.x; hands.fwd[h][1] = f.y; hands.fwd[h][2] = f.z;
        }
    }
    (void)ptrSurf;
    ID3D11DeviceContext* imm = nullptr;
    xr.device->GetImmediateContext(&imm);
    const float timeSec = (float)(GetTickCount() & 0xFFFFF) * 0.001f;
    for (int e = 0; e < 2; ++e) {
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(xrAcquireSwapchainImage(g_eyes[e].sc, &ai, &idx))) {
            SafeRelease(imm);
            return false;
        }
        if (XR_FAILED(xrWaitSwapchainImage(g_eyes[e].sc, &wi))) {
            XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            xrReleaseSwapchainImage(g_eyes[e].sc, &ri);
            SafeRelease(imm);
            return false;
        }
        MenuRoomEye eye = {};
        eye.pos[0] = views[e].pose.position.x; eye.pos[1] = views[e].pose.position.y; eye.pos[2] = views[e].pose.position.z;
        eye.quat[0] = views[e].pose.orientation.x; eye.quat[1] = views[e].pose.orientation.y;
        eye.quat[2] = views[e].pose.orientation.z; eye.quat[3] = views[e].pose.orientation.w;
        eye.tanL = tanf(views[e].fov.angleLeft);
        eye.tanR = tanf(views[e].fov.angleRight);
        eye.tanU = tanf(views[e].fov.angleUp);
        eye.tanD = tanf(views[e].fov.angleDown);
        eye.rtv = g_eyes[e].rtvs[idx];
        eye.width = g_eyes[e].width;
        eye.height = g_eyes[e].height;
        MenuRoomRenderEye(xr.device, imm, eye, hands, g_cfg.menuRoomTheme, floorY, timeSec, xr.linearize);
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(g_eyes[e].sc, &ri);

        XrCompositionLayerProjectionView& pv = g_eyeViews[e];
        pv = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
        pv.pose = views[e].pose;
        pv.fov = views[e].fov;
        pv.subImage.swapchain = g_eyes[e].sc;
        pv.subImage.imageRect = { { 0, 0 }, { (int32_t)g_eyes[e].width, (int32_t)g_eyes[e].height } };
    }
    SafeRelease(imm);
    return true;
}

static Chain g_chatChain;
static bool  g_chatUploaded = false;

static bool BuildTextChatHud(const XrPosef& head, XrCompositionLayerQuad& out)
{
    int cw = 0, ch = 0;
    bool dirty = false;
    const uint32_t* px = TextChatPixels(cw, ch, dirty, VrKeyboardIsOpen());
    if (!px || cw <= 0 || ch <= 0) return false;
    if (!g_chatChain.sc && !CreateChain(g_chatChain, (uint32_t)cw, (uint32_t)ch)) return false;
    if (dirty || !g_chatUploaded) {
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        uint32_t idx = 0;
        if (XR_FAILED(xrAcquireSwapchainImage(g_chatChain.sc, &ai, &idx))) return false;
        xrWaitSwapchainImage(g_chatChain.sc, &wi);
        bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        if (rgba) {
            static std::vector<uint32_t> tmp;
            tmp.resize((size_t)cw * (size_t)ch);
            for (size_t i = 0; i < tmp.size(); ++i) {
                uint32_t c = px[i];
                tmp[i] = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
            }
            imm->UpdateSubresource(g_chatChain.images[idx].texture, 0, nullptr, tmp.data(), (UINT)cw * 4u, 0);
        } else {
            imm->UpdateSubresource(g_chatChain.images[idx].texture, 0, nullptr, px, (UINT)cw * 4u, 0);
        }
        imm->Release();
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(g_chatChain.sc, &ri);
        g_chatUploaded = true;
    }
    XrVector3f fwd = QRot(head.orientation, { 0, 0, -1 });
    float yaw = atan2f(-fwd.x, -fwd.z);
    XrQuaternionf qYaw = { 0.0f, sinf(yaw * 0.5f), 0.0f, cosf(yaw * 0.5f) };
    XrVector3f dir = QRot(qYaw, { 0, 0, -1 });
    XrVector3f rgt = QRot(qYaw, { 1, 0, 0 });
    const float dist = 1.25f;
    XrVector3f pos = {
        head.position.x + dir.x * dist - rgt.x * 0.34f,
        head.position.y - 0.28f,
        head.position.z + dir.z * dist - rgt.z * 0.34f
    };
    const float w = 0.62f;
    const float h = w * ((float)ch / (float)cw);
    out = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    out.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    out.space = xr.localSpace;
    out.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    out.subImage.swapchain = g_chatChain.sc;
    out.subImage.imageRect = { { 0, 0 }, { cw, ch } };
    out.pose = { qYaw, pos };
    out.size = { w, h };
    return true;
}

static Chain g_vrKbChain;
static bool  g_vrKbUploaded = false;
static float g_vrKbYaw = 0.0f;
static bool  g_vrKbYawInit = false;

static bool BuildVrKeyboard(const XrPosef& head, XrTime dispTime, XrCompositionLayerQuad& out)
{
    if (!VrKeyboardIsOpen()) { g_vrKbYawInit = false; return false; }
    int kw = 0, kh = 0;
    bool dirty = false;
    const uint32_t* px = VrKeyboardPixels(kw, kh, dirty);
    if (!px || kw <= 0 || kh <= 0) return false;
    if (!g_vrKbChain.sc && !CreateChain(g_vrKbChain, (uint32_t)kw, (uint32_t)kh)) return false;
    if (dirty || !g_vrKbUploaded) {
        XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        uint32_t idx = 0;
        if (XR_FAILED(xrAcquireSwapchainImage(g_vrKbChain.sc, &ai, &idx))) return false;
        xrWaitSwapchainImage(g_vrKbChain.sc, &wi);
        bool rgba = xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || xr.format == DXGI_FORMAT_R8G8B8A8_UNORM;
        ID3D11DeviceContext* imm = nullptr;
        xr.device->GetImmediateContext(&imm);
        if (rgba) {
            static std::vector<uint32_t> tmp;
            tmp.resize((size_t)kw * (size_t)kh);
            for (size_t i = 0; i < tmp.size(); ++i) {
                uint32_t c = px[i];
                tmp[i] = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
            }
            imm->UpdateSubresource(g_vrKbChain.images[idx].texture, 0, nullptr, tmp.data(), (UINT)kw * 4u, 0);
        } else {
            imm->UpdateSubresource(g_vrKbChain.images[idx].texture, 0, nullptr, px, (UINT)kw * 4u, 0);
        }
        imm->Release();
        XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(g_vrKbChain.sc, &ri);
        g_vrKbUploaded = true;
    }
    if (!g_vrKbYawInit) {
        XrVector3f fwd = QRot(head.orientation, { 0, 0, -1 });
        g_vrKbYaw = atan2f(-fwd.x, -fwd.z);
        g_vrKbYawInit = true;
    }
    const float w = 1.02f;
    const float h = w * ((float)kh / (float)kw);
    const float dist = 1.05f;
    XrQuaternionf qYaw  = { 0.0f, sinf(g_vrKbYaw * 0.5f), 0.0f, cosf(g_vrKbYaw * 0.5f) };
    const float tiltRad = 14.0f * (3.14159265f / 180.0f);
    XrQuaternionf qTilt = { sinf(tiltRad * 0.5f), 0.0f, 0.0f, cosf(tiltRad * 0.5f) };
    XrQuaternionf ori = QMul(qYaw, qTilt);
    XrVector3f dir = QRot(qYaw, { 0, 0, -1 });
    XrVector3f pos = { head.position.x + dir.x * dist, head.position.y - 0.16f, head.position.z + dir.z * dist };

    int hand = g_menuHand;
    bool hit = false;
    float u = -1.0f, v = -1.0f;
    auto testKbHand = [&](int h, float& outU, float& outV) -> bool {
        XrPosef aim = {};
        if (!LocateSpace(xr.aimSpace[h], dispTime, aim)) return false;
        XrVector3f rayD = QRot(aim.orientation, { 0, 0, -1 });
        XrVector3f n = QRot(ori, { 0, 0, 1 });
        float denom = rayD.x * n.x + rayD.y * n.y + rayD.z * n.z;
        if (denom >= -1e-4f) return false;
        XrVector3f d = { pos.x - aim.position.x, pos.y - aim.position.y, pos.z - aim.position.z };
        float t = (d.x * n.x + d.y * n.y + d.z * n.z) / denom;
        if (t <= 0.05f || t >= 5.0f) return false;
        XrVector3f hp = { aim.position.x + rayD.x * t - pos.x, aim.position.y + rayD.y * t - pos.y, aim.position.z + rayD.z * t - pos.z };
        XrVector3f rx = QRot(ori, { 1, 0, 0 });
        XrVector3f ry = QRot(ori, { 0, 1, 0 });
        outU = (hp.x * rx.x + hp.y * rx.y + hp.z * rx.z) / w + 0.5f;
        outV = 0.5f - (hp.x * ry.x + hp.y * ry.y + hp.z * ry.z) / h;
        return (outU >= 0.0f && outU <= 1.0f && outV >= 0.0f && outV <= 1.0f);
    };
    if (testKbHand(hand, u, v)) {
        hit = true;
    } else if (testKbHand(1 - hand, u, v)) {
        hand = 1 - hand;
        g_menuHand = hand;
        hit = true;
    }
    bool trig = GetFloat(xr.trigger[hand]) > 0.55f;
    VrKeyboardPointer(u, v, hit, trig);

    out = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    out.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    out.space = xr.localSpace;
    out.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    out.subImage.swapchain = g_vrKbChain.sc;
    out.subImage.imageRect = { { 0, 0 }, { kw, kh } };
    out.pose = { ori, pos };
    out.size = { w, h };
    return true;
}

static void PresentFrame(ID3D11Texture2D* bb)
{
    if (g_cfg.logFps || g_cfg.debugDumps) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        g_wdLast.store(t.QuadPart, std::memory_order_relaxed);
        DWORD expTid = 0;
        if (g_wdThread.compare_exchange_strong(expTid, GetCurrentThreadId(), std::memory_order_relaxed)) {
            HANDLE h = CreateThread(nullptr, 0, WatchdogThread, nullptr, 0, nullptr);
            if (h) CloseHandle(h);
        }
    }
    SavePanoFaceIfPending(bb);
    int drawEye = g_drawEye;
    if (drawEye >= 0) {
        StorePairEye(bb, drawEye);
        if (drawEye == 0) return;   // the right eye's present submits the pair (one headset frame per game tick)
    }
    XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
    XrFrameState fs = { XR_TYPE_FRAME_STATE };
    {
        PerfScope waitScope(kPerfXrWait);
        if (XR_FAILED(xrWaitFrame(xr.session, &wi, &fs))) return;
    }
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
            }
            // Keep tracking sustained framerate shifts (e.g., 144 Hz menu -> 45-72 Hz gameplay) without letting large spikes skew avg.
            if (ms < 80) avg += (ms - avg) * 0.02;
        }
        last = t;
    }
    static bool fovSaved;
    if (!fovSaved && fs.shouldRender) fovSaved = SaveHeadsetFov(fs.predictedDisplayTime);
    XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };
    xrBeginFrame(xr.session, &bi);

    static int s_stereoFrames = 0;
    bool stereo = StereoActive();
    if (!stereo) {
        s_stereoFrames = 0;
        std::lock_guard<std::mutex> lock(g_stereoMutex);
        g_pending.clear();
        g_eyeHave[0] = g_eyeHave[1] = false;
    } else if (fs.shouldRender && drawEye < 0) {
        TakeEyeImage(bb);
    }
    if (stereo && g_eyeHave[0] && g_eyeHave[1]) {
        if (s_stereoFrames < 30) ++s_stereoFrames;
        if (s_stereoFrames >= 30 && g_theater.sc != XR_NULL_HANDLE) {
            const uint32_t tw = g_theater.width, th = g_theater.height;
            DestroyChain(g_theater);
            Log("vr: freed theater swapchain (%ux%u) after %d stereo frames (32-bit VA free %u MB)",
                tw, th, s_stereoFrames, AvailVirtualMB());
        }
        XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        proj.space = xr.localSpace;
        proj.viewCount = 2;
        proj.views = g_eyeViews;
        const XrCompositionLayerBaseHeader* layers[48] = { (const XrCompositionLayerBaseHeader*)&proj };
        uint32_t count = 1;
        auto pushLayer = [&](const XrCompositionLayerBaseHeader* hdr) {
            if (hdr && count < 48) layers[count++] = hdr;
        };
        XrPosef head = g_eyeViews[0].pose;   // (between the eyes, the left eye's turn)
        head.position.x = (head.position.x + g_eyeViews[1].pose.position.x) * 0.5f;
        head.position.y = (head.position.y + g_eyeViews[1].pose.position.y) * 0.5f;
        head.position.z = (head.position.z + g_eyeViews[1].pose.position.z) * 0.5f;

        const bool held = CameraHeldPair();
        const bool liveFrontEnd = !held && CameraLiveMenuRoomActive() && !CameraInGameplay();
        const bool mpPauseMenu = !held && !liveFrontEnd && UIMenuCapturesInput() && !StoreInUse() && !MovieAnyPlaying() && !GfxAutoConfirmModalActive();
        if (!held && !mpPauseMenu) g_pausePanel.placed = false;
        if (!liveFrontEnd) g_mainPanel.placed = false;

        MenuSurface menuSurf;
        XrCompositionLayerCylinderKHR menuCyl = { XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
        XrCompositionLayerQuad menuQuad = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        bool isStore = false, isMenuScreen = false;
        const bool ccScreen = liveFrontEnd && CustomCharActive() && !CustomCharIsModal();
        if (held && BuildStoreScreen(menuSurf)) {
            isStore = true;
            isMenuScreen = true;
        } else if ((held || mpPauseMenu) && !StoreInUse() && !MovieAnyPlaying() && BuildPauseScreen(head, menuSurf)) {
            isMenuScreen = true;
        } else if (liveFrontEnd && !ccScreen && g_hudHasImage &&
                   BuildMainMenuScreen(head, g_hudChain.sc, g_hudChain.width, g_hudChain.height, true, menuSurf)) {
            isMenuScreen = true;
        }
        bool haveHud = false;
        XrCompositionLayerQuad hud;
        if (ccScreen) {
            bool suppressCcPtr = SettingsIsOpen() || VrKeyboardIsOpen();
            haveHud = BuildCustomCharLayers(head, fs.predictedDisplayTime, suppressCcPtr, layers, count, 15);
            g_menuVrBtnHover = false;
        } else {
            ResetCustomCharVRState();
            if (isMenuScreen) {
                if (const XrCompositionLayerBaseHeader* hdr = BuildMenuSurfaceLayer(menuSurf, menuCyl, menuQuad)) {
                    pushLayer(hdr);
                    haveHud = true;
                }
            } else {
                haveHud = BuildHud(head, hud);
                if (haveHud) pushLayer((const XrCompositionLayerBaseHeader*)&hud);
            }
        }

        const bool showMenuControls = isMenuScreen && !MovieAnyPlaying() && !ccScreen;
        XrCompositionLayerQuad menuVrBtn[2];
        if (!ccScreen && (((held || mpPauseMenu) && !isStore && !MovieAnyPlaying() && isMenuScreen) || (liveFrontEnd && isMenuScreen))) {
            for (int i = 0, k = BuildMenuVRButton(head, menuSurf, fs.predictedDisplayTime, menuVrBtn); i < k; ++i)
                pushLayer((const XrCompositionLayerBaseHeader*)&menuVrBtn[i]);
        } else {
            g_menuVrBtnHover = false;
        }
        XrCompositionLayerQuad menuPtr[2];
        if (showMenuControls) {
            bool suppressPtr = SettingsIsOpen() || VrKeyboardIsOpen() || g_menuVrBtnHover.load();
            for (int i = 0, k = BuildMenuPointerLayers(head, menuSurf, fs.predictedDisplayTime, suppressPtr, menuPtr); i < k; ++i)
                pushLayer((const XrCompositionLayerBaseHeader*)&menuPtr[i]);
        } else if (!ccScreen) {
            g_menuRayOnPanel = false;
            MenuPointer(-1.0f, -1.0f, false, 0.0f, false);
        }

        const bool playMarks = !held && !liveFrontEnd;
        const uint32_t marksFrom = count;   // (the marks: the first left out over the runtime's layer limit)
        XrCompositionLayerQuad pullMark;
        if (playMarks && BuildPullMark(head, pullMark)) pushLayer((const XrCompositionLayerBaseHeader*)&pullMark);
        XrCompositionLayerQuad grabHints[2];
        for (int i = 0, k = playMarks ? BuildGrabHints(head, grabHints) : 0; i < k; ++i)
            pushLayer((const XrCompositionLayerBaseHeader*)&grabHints[i]);
        XrCompositionLayerQuad gripMarks[10];
        for (int i = 0, k = playMarks ? BuildGripMarks(head, gripMarks, 10) : 0; i < k; i++) pushLayer((const XrCompositionLayerBaseHeader*)&gripMarks[i]);
        XrCompositionLayerQuad plantMarks[3];
        for (int i = 0, k = playMarks ? BuildPlantMarks(head, plantMarks, 3) : 0; i < k; i++) pushLayer((const XrCompositionLayerBaseHeader*)&plantMarks[i]);
        XrCompositionLayerQuad fuseMarks[2];
        for (int i = 0, k = playMarks ? BuildFuseMarks(head, fs.predictedDisplayTime, fuseMarks) : 0; i < k; ++i)
            pushLayer((const XrCompositionLayerBaseHeader*)&fuseMarks[i]);
        XrCompositionLayerQuad equipmentMarks[kTechMarks];
        for (int i = 0, k = (playMarks && (DesignatorShown() || g_desigHeld)) ? BuildEquipmentMarks(head, fs.predictedDisplayTime, equipmentMarks) : 0; i < k; i++) pushLayer((const XrCompositionLayerBaseHeader*)&equipmentMarks[i]);
        XrCompositionLayerQuad turretGrips[3];
        for (int i = 0, k = playMarks ? BuildTurretGrips(head, turretGrips, 3) : 0; i < k; i++) pushLayer((const XrCompositionLayerBaseHeader*)&turretGrips[i]);
        XrCompositionLayerQuad boostArrow[6];
        for (int i = 0, k = playMarks ? BuildBoostArrow(head, fs.predictedDisplayTime, boostArrow) : 0; i < k; ++i) pushLayer((const XrCompositionLayerBaseHeader*)&boostArrow[i]);
        const uint32_t marksTo = count;
        XrCompositionLayerQuad wristDock[2];
        for (int i = 0, k = playMarks ? BuildWristDock(head, fs.predictedDisplayTime, wristDock) : 0; i < k; i++) pushLayer((const XrCompositionLayerBaseHeader*)&wristDock[i]);
        // Melee cooldown indicator arcs removed per user request (clean hands).
        XrCompositionLayerQuad wheel;
        XrCompositionLayerQuad reticle;
        if (playMarks && BuildReticle(reticle)) pushLayer((const XrCompositionLayerBaseHeader*)&reticle);
        XrCompositionLayerQuad dmgVig;
        if (playMarks && BuildDamageVignette(dmgVig)) pushLayer((const XrCompositionLayerBaseHeader*)&dmgVig);
        XrCompositionLayerQuad slamHolo[2];
        for (int i = 0, k = playMarks ? BuildBruticusSlamHolo(head, slamHolo, 2) : 0; i < k; i++)
            pushLayer((const XrCompositionLayerBaseHeader*)&slamHolo[i]);
        XrCompositionLayerQuad scope;
        if (playMarks && BuildScope(head, scope)) pushLayer((const XrCompositionLayerBaseHeader*)&scope);
        XrCompositionLayerQuad holoWeapons[10];
        if (playMarks && g_cfg.holoWeaponSelect) {
            for (int i = 0, k = BuildHoloWeaponSelector(head, holoWeapons, 10); i < k; i++)
                pushLayer((const XrCompositionLayerBaseHeader*)&holoWeapons[i]);
        } else if (playMarks && BuildWheel(wheel)) {
            pushLayer((const XrCompositionLayerBaseHeader*)&wheel);
        }
        XrCompositionLayerQuad settings;
        XrCompositionLayerQuad setRay;
        if (BuildSettings(settings)) {
            pushLayer((const XrCompositionLayerBaseHeader*)&settings);
            if (SettingsIsOpen() && BuildPanelLaserRay(head, settings, fs.predictedDisplayTime, setRay, false))
                pushLayer((const XrCompositionLayerBaseHeader*)&setRay);
        }
        XrCompositionLayerQuad vrKb;
        XrCompositionLayerQuad vrKbRay;
        if (BuildVrKeyboard(head, fs.predictedDisplayTime, vrKb)) {
            pushLayer((const XrCompositionLayerBaseHeader*)&vrKb);
            if (BuildPanelLaserRay(head, vrKb, fs.predictedDisplayTime, vrKbRay, false))
                pushLayer((const XrCompositionLayerBaseHeader*)&vrKbRay);
        }
        XrCompositionLayerQuad chatHud;
        if (BuildTextChatHud(head, chatHud)) pushLayer((const XrCompositionLayerBaseHeader*)&chatHud);
        XrCompositionLayerQuad bossHud;
        if (playMarks && BuildBossHud(head, bossHud)) pushLayer((const XrCompositionLayerBaseHeader*)&bossHud);
        XrCompositionLayerQuad qteHud;
        if (playMarks && BuildEscapeQteHud(head, qteHud)) pushLayer((const XrCompositionLayerBaseHeader*)&qteHud);
        XrCompositionLayerQuad kickHud;
        if (playMarks && count < 48 && (!g_maxLayers || (count - (marksTo - marksFrom)) < g_maxLayers) && BuildKickCooldownHud(head, kickHud))
            pushLayer((const XrCompositionLayerBaseHeader*)&kickHud);
        if (g_maxLayers && count > g_maxLayers) {   // over the runtime's limit: the last marks left out (the panels kept)
            const uint32_t drop = std::min(count - g_maxLayers, marksTo - marksFrom);
            memmove(&layers[marksTo - drop], &layers[marksTo], (count - marksTo) * sizeof(layers[0]));
            count -= drop;
            if (count > g_maxLayers) count = g_maxLayers;
            static DWORD said;
            if (GetTickCount() - said > 5000) { said = GetTickCount(); Log("vr: %u marks left out (the runtime takes %u layers at most)", drop, g_maxLayers); }
        }
        XrFrameEndInfo ei = { XR_TYPE_FRAME_END_INFO };
        ei.displayTime = fs.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        ei.layerCount = fs.shouldRender ? count : 0;
        ei.layers = fs.shouldRender ? layers : nullptr;
        XrResult r;
        {
            PerfScope endScope(kPerfXrEnd);
            r = xrEndFrame(xr.session, &ei);
        }
        if (XR_FAILED(r) && menuSurf.curved && xr.hasCylinder) {
            xr.hasCylinder = false;
            Log("vr: cylinder layer rejected in stereo (%d) -> switching to flat 16:9 quad fallback", (int)r);
        }
        static DWORD logged;
        if (XR_FAILED(r) && GetTickCount() - logged > 2000) { logged = GetTickCount(); Log("vr: xrEndFrame (stereo) failed %d", (int)r); }
        return;
    }

    g_pausePanel.placed = false;
    ResetCustomCharVRState();
    D3D11_TEXTURE2D_DESC tbd = {};
    bb->GetDesc(&tbd);
    float bezelRect[4] = {};
    const bool interactiveMainMenu = !CameraInGameplay() && !MovieAnyPlaying();
    const bool allowLoadingVrMenu = !CameraInGameplay() && !MoviePlaying();
    const bool drawBezel = interactiveMainMenu;
    if (drawBezel) ComputeMenuCrop(tbd.Width, tbd.Height, bezelRect, false);
    if (xr.device && bb && ServerBrowserIsOpen() && !CameraInGameplay()) {
        ID3D11DeviceContext* imm = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        xr.device->GetImmediateContext(&imm);
        D3D11_TEXTURE2D_DESC bd = {}; bb->GetDesc(&bd);
        if (imm && SUCCEEDED(xr.device->CreateRenderTargetView(bb, nullptr, &rtv)) && rtv) {
            BlitServerBrowserIntoTarget(xr.device, imm, rtv, bd.Width, bd.Height, drawBezel ? bezelRect : nullptr, false);
        }
        SafeRelease(rtv); SafeRelease(imm);
    }
    bool ok = fs.shouldRender && !stereo && CopyToChain(g_theater, bb, nullptr, 0, nullptr, 1920);

    const XrCompositionLayerBaseHeader* layers[16] = {};
    uint32_t tCount = 0;
    auto pushT = [&](const XrCompositionLayerBaseHeader* hdr) {
        if (hdr && tCount < 16) layers[tCount++] = hdr;
    };
    XrPosef headPose = { { 0, 0, 0, 1 }, { 0, 0, 0 } };
    XrCompositionLayerProjection roomProj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    if (ok && RenderMenuRoomProjection(bb, fs.predictedDisplayTime, nullptr, headPose)) {
        roomProj.space = xr.localSpace;
        roomProj.viewCount = 2;
        roomProj.views = g_eyeViews;
        pushT((const XrCompositionLayerBaseHeader*)&roomProj);
    } else {
        LocateSpace(xr.viewSpace, fs.predictedDisplayTime, headPose);
    }

    MenuSurface mainSurf;
    XrCompositionLayerCylinderKHR mainCyl = { XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
    XrCompositionLayerQuad mainQuad = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad menuVrBtn[2], menuPtr[2], theaterSet, theaterRay;
    if (ok && BuildMainMenuScreen(headPose, g_theater.sc, g_theater.width, g_theater.height, false, mainSurf)) {
        if (const XrCompositionLayerBaseHeader* hdr = BuildMenuSurfaceLayer(mainSurf, mainCyl, mainQuad))
            pushT(hdr);
        if (interactiveMainMenu || allowLoadingVrMenu) {
            for (int i = 0, k = BuildMenuVRButton(headPose, mainSurf, fs.predictedDisplayTime, menuVrBtn); i < k; ++i)
                pushT((const XrCompositionLayerBaseHeader*)&menuVrBtn[i]);
        } else {
            g_menuVrBtnHover = false;
        }
        if (interactiveMainMenu) {
            bool suppressPtr = SettingsIsOpen() || VrKeyboardIsOpen() || g_menuVrBtnHover.load();
            for (int i = 0, k = BuildMenuPointerLayers(headPose, mainSurf, fs.predictedDisplayTime, suppressPtr, menuPtr); i < k; ++i)
                pushT((const XrCompositionLayerBaseHeader*)&menuPtr[i]);
        } else {
            g_menuRayOnPanel = false;
            MenuPointer(-1.0f, -1.0f, false, 0.0f, false);
        }
    } else {
        g_menuVrBtnHover = false;
        g_menuRayOnPanel = false;
        MenuPointer(-1.0f, -1.0f, false, 0.0f, false);
    }
    if ((interactiveMainMenu || allowLoadingVrMenu || SettingsIsOpen()) && BuildSettings(theaterSet)) {
        pushT((const XrCompositionLayerBaseHeader*)&theaterSet);
        if (SettingsIsOpen() && BuildPanelLaserRay(headPose, theaterSet, fs.predictedDisplayTime, theaterRay, false))
            pushT((const XrCompositionLayerBaseHeader*)&theaterRay);
    }
    XrCompositionLayerQuad theaterKb = {};
    XrCompositionLayerQuad theaterKbRay = {};
    if (BuildVrKeyboard(headPose, fs.predictedDisplayTime, theaterKb)) {
        pushT((const XrCompositionLayerBaseHeader*)&theaterKb);
        if (BuildPanelLaserRay(headPose, theaterKb, fs.predictedDisplayTime, theaterKbRay, false))
            pushT((const XrCompositionLayerBaseHeader*)&theaterKbRay);
    }
    XrCompositionLayerQuad theaterChat = {};
    if (BuildTextChatHud(headPose, theaterChat)) {
        pushT((const XrCompositionLayerBaseHeader*)&theaterChat);
    }
    if (g_maxLayers && tCount > g_maxLayers) tCount = g_maxLayers;
    XrFrameEndInfo ei = { XR_TYPE_FRAME_END_INFO };
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = tCount;
    ei.layers = tCount ? layers : nullptr;
    XrResult r = xrEndFrame(xr.session, &ei);
    if (XR_FAILED(r) && mainSurf.curved && xr.hasCylinder) {
        xr.hasCylinder = false;
        Log("vr: cylinder layer rejected in menu (%d) -> switching to flat 16:9 quad fallback", (int)r);
    }
    static DWORD logged;
    if (XR_FAILED(r) && GetTickCount() - logged > 2000) { logged = GetTickCount(); Log("vr: xrEndFrame failed %d", (int)r); }
}

static void ClearStereoImages()
{
    std::lock_guard<std::mutex> lock(g_stereoMutex);
    g_pending.clear();
    g_eyeHave[0] = g_eyeHave[1] = false;
}

static void SaveBackbufferBmp(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* bb, const char* path)
{
    if (!dev || !imm || !bb || !path || !*path) return;
    D3D11_TEXTURE2D_DESC bd = {};
    bb->GetDesc(&bd);
    if (!bd.Width || !bd.Height) return;
    ID3D11Texture2D* resolved = nullptr;
    ID3D11Texture2D* src = bb;
    DXGI_FORMAT fmt = ReadFormat(bd.Format);
    if (imm && bd.SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC rd = bd;
        rd.SampleDesc = { 1, 0 };
        rd.BindFlags = 0; rd.MiscFlags = 0; rd.Format = fmt;
        if (SUCCEEDED(dev->CreateTexture2D(&rd, nullptr, &resolved)) && resolved) {
            imm->ResolveSubresource(resolved, 0, bb, 0, fmt);
            src = resolved;
        }
    }
    D3D11_TEXTURE2D_DESC sd = bd;
    sd.SampleDesc = { 1, 0 };
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0; sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.Format = fmt;
    ID3D11Texture2D* stage = nullptr;
    if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &stage)) && stage) {
        imm->CopyResource(stage, src);
        D3D11_MAPPED_SUBRESOURCE mr = {};
        if (SUCCEEDED(imm->Map(stage, 0, D3D11_MAP_READ, 0, &mr))) {
            const int W = (int)bd.Width, H = (int)bd.Height;
            const int rowBytes = ((W * 3 + 3) & ~3);
            std::vector<uint8_t> bmp((size_t)rowBytes * H, 0);
            const bool isBg = (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                               fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
            for (int y = 0; y < H; ++y) {
                const uint8_t* sp = (const uint8_t*)mr.pData + (size_t)y * mr.RowPitch;
                uint8_t* dp = bmp.data() + (size_t)y * rowBytes;
                for (int x = 0; x < W; ++x) {
                    if (isBg) { dp[x * 3 + 0] = sp[x * 4 + 0]; dp[x * 3 + 1] = sp[x * 4 + 1]; dp[x * 3 + 2] = sp[x * 4 + 2]; }
                    else      { dp[x * 3 + 0] = sp[x * 4 + 2]; dp[x * 3 + 1] = sp[x * 4 + 1]; dp[x * 3 + 2] = sp[x * 4 + 0]; }
                }
            }
            FILE* f = fopen(path, "wb");
            if (f) {
                uint32_t imgSz = (uint32_t)bmp.size();
                BITMAPFILEHEADER bfh = { 0x4D42, 54u + imgSz, 0, 0, 54u };
                BITMAPINFOHEADER bih = { sizeof(BITMAPINFOHEADER), W, -H, 1, 24, BI_RGB, imgSz, 0, 0, 0, 0 };
                fwrite(&bfh, sizeof(bfh), 1, f);
                fwrite(&bih, sizeof(bih), 1, f);
                fwrite(bmp.data(), imgSz, 1, f);
                fclose(f);
                Log("vr: flatshot saved %s (%dx%d)", path, W, H);
            }
            imm->Unmap(stage, 0);
        }
        stage->Release();
    }
    if (resolved) resolved->Release();
}

void VRCloseOverlaysOnTravel()
{
    g_set.open = false;
    g_set.ptr = false;
    ServerBrowserSetOpen(false);
    VrKeyboardClose();
    FocusReleaseClipCursor();
}

static void FlatOverlayPresent(IDXGISwapChain* sc)
{
    static ID3D11Device* fDev = nullptr;
    static Blitter fBlit;
    static ID3D11Texture2D* fSetTex = nullptr;
    static ID3D11ShaderResourceView* fSetSrv = nullptr;
    static ID3D11Texture2D* fBossTex = nullptr;
    static ID3D11ShaderResourceView* fBossSrv = nullptr;
    static ID3D11Texture2D* fQteTex = nullptr;
    static ID3D11ShaderResourceView* fQteSrv = nullptr;
    static ID3D11Texture2D* fHintTex = nullptr;
    static ID3D11ShaderResourceView* fHintSrv = nullptr;
    static ID3D11Texture2D* fCurTex = nullptr;
    static ID3D11ShaderResourceView* fCurSrv = nullptr;
    static ID3D11Texture2D* fChatTex = nullptr;
    static ID3D11ShaderResourceView* fChatSrv = nullptr;
    static ID3D11Texture2D* fKbTex = nullptr;
    static ID3D11ShaderResourceView* fKbSrv = nullptr;
    static bool fChatUploaded = false, fKbUploaded = false;
    static bool s_f9Was = false, s_escWas = false, s_hintReady = false, s_wasGameplay = false;

    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return;
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) || !dev) { bb->Release(); return; }
    if (fDev != dev) {
        SafeRelease(fSetSrv); SafeRelease(fSetTex);
        SafeRelease(fBossSrv); SafeRelease(fBossTex);
        SafeRelease(fQteSrv); SafeRelease(fQteTex);
        SafeRelease(fHintSrv); SafeRelease(fHintTex);
        SafeRelease(fCurSrv); SafeRelease(fCurTex);
        SafeRelease(fChatSrv); SafeRelease(fChatTex);
        SafeRelease(fKbSrv); SafeRelease(fKbTex);
        fChatUploaded = false;
        fKbUploaded = false;
        s_hintReady = false;
        fBlit.Reset();
        fBlit.Init(dev);
        fDev = dev;
    }
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    D3D11_TEXTURE2D_DESC bd = {};
    bb->GetDesc(&bd);
    DXGI_SWAP_CHAIN_DESC sd = {};
    sc->GetDesc(&sd);

    const bool inGameplay = CameraInGameplay();
    if (inGameplay && !s_wasGameplay) VRCloseOverlaysOnTravel();
    s_wasGameplay = inGameplay;

    DWORD now = GetTickCount();
    HWND rootWnd = sd.OutputWindow ? GetAncestor(sd.OutputWindow, GA_ROOT) : nullptr;
    if (!rootWnd) rootWnd = sd.OutputWindow;
    HWND fgNow = GetForegroundWindow();
    DWORD fgNowPid = 0;
    if (fgNow) GetWindowThreadProcessId(fgNow, &fgNowPid);
    const bool realFg = (fgNowPid == GetCurrentProcessId());
    if (!VRIsRunning()) {
        const bool mpActive = NetIsMultiplayerSession();
        bool vKey = mpActive && realFg && !VrKeyboardIsOpen() && ((GetAsyncKeyState('V') & 0x8000) != 0);
        VoiceSetRadioPtt(vKey);
        static bool s_tWas = false, s_yWas = false;
        bool tKey = mpActive && realFg && !VrKeyboardIsOpen() && !g_set.open && !ServerBrowserIsOpen() && ((GetAsyncKeyState('T') & 0x8000) != 0);
        bool yKey = mpActive && realFg && !VrKeyboardIsOpen() && !g_set.open && !ServerBrowserIsOpen() && ((GetAsyncKeyState('Y') & 0x8000) != 0);
        if (tKey && !s_tWas) VrKeyboardOpenChat(false);
        else if (yKey && !s_yWas) VrKeyboardOpenChat(true);
        s_tWas = tKey; s_yWas = yKey;
    }
    bool f9 = realFg && ((GetAsyncKeyState(VK_F9) & 0x8000) != 0);
    bool esc = realFg && ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0);
    long dbgSet = InterlockedExchange(&g_dbgSettings, -1);
    long dbgTab = InterlockedExchange(&g_dbgSetTab, -1);
    long dbgSub = InterlockedExchange(&g_dbgSetSubView, -1);

    if (((f9 && !s_f9Was) || dbgSet == 1) && !g_set.open) {
        SettingsLoad();
        g_set.open = true;
        g_set.openedAt = now;
        g_set.trigWas = true;
        g_set.dirty = true;
        FocusReleaseClipCursor();
        if (f9 && !s_f9Was) SettingsSetTab(kVRMenuNetTab, NetIsHostingServer() ? 2 : 0);
    } else if (((f9 && !s_f9Was) || (esc && !s_escWas) || dbgSet == 0) && g_set.open) {
        g_set.open = false;
        g_set.ptr = false;
    }
    if (dbgTab >= 0 || dbgSub >= 0) SettingsSetTab(dbgTab >= 0 ? (int)dbgTab : kVRMenuNetTab, (int)dbgSub);
    s_f9Was = f9;
    s_escWas = esc;

    const bool sbOpen = ServerBrowserIsOpen() && !inGameplay;
    const bool kbOpen = VrKeyboardIsOpen();
    bool curValid = false;
    float curSx = 0.0f, curSy = 0.0f, curNormU = -1.0f, curNormV = -1.0f;
    if ((g_set.open || sbOpen || kbOpen) && sd.OutputWindow) {
        FocusEnsureSubclassHwnd(sd.OutputWindow);
        HWND fg = GetForegroundWindow();
        DWORD fgPid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
        const bool fgOk = (fgPid == GetCurrentProcessId());
        POINT cur = {};
        RECT cr = {};
        if (GetCursorPos(&cur) && ScreenToClient(sd.OutputWindow, &cur) &&
            GetClientRect(sd.OutputWindow, &cr) && cr.right > cr.left && cr.bottom > cr.top) {
            const float cw = (float)(cr.right - cr.left);
            const float ch = (float)(cr.bottom - cr.top);
            curNormU = (float)cur.x / cw;
            curNormV = (float)cur.y / ch;
            curSx = curNormU * (float)bd.Width;
            curSy = curNormV * (float)bd.Height;
            curValid = (curNormU >= 0.0f && curNormU <= 1.0f && curNormV >= 0.0f && curNormV <= 1.0f);
        }
        if (sbOpen && !g_set.open) {
            ServerBrowserPollFlatInput(curNormU, curNormV, curValid, fgOk);
        }
    }

    ID3D11RenderTargetView* rtv = nullptr;
    if (imm && fBlit.ps && SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv)) && rtv && bd.Width > 64 && bd.Height > 64) {
        const bool isLinear = (bd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || bd.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);

        // 1) Boss Mode HUD strip at top-center
        VrNetBossPkt bs = {};
        if (NetGetBossState(bs)) {
            static std::vector<uint32_t> bpx;
            static uint32_t lastSeq = 0;
            static uint8_t lastMask = 0xFFu;
            static uint16_t lastStages = 0xFFFFu;
            static DWORD lastUp = 0;
            if (!fBossTex) {
                D3D11_TEXTURE2D_DESC td = { kBossHudW, kBossHudH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
                if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &fBossTex)) && fBossTex) dev->CreateShaderResourceView(fBossTex, nullptr, &fBossSrv);
            }
            if (fBossTex && fBossSrv && (bpx.empty() || bs.seq != lastSeq || bs.armorIntactMask != lastMask ||
                bs.armorStageMask != lastStages || now - lastUp > 250)) {
                lastSeq = bs.seq; lastMask = bs.armorIntactMask; lastStages = bs.armorStageMask; lastUp = now;
                if (RenderBossHudPixels(bpx, bs, false))
                    imm->UpdateSubresource(fBossTex, 0, nullptr, bpx.data(), kBossHudW * 4, 0);
            }
            if (fBossSrv) {
                float hw = std::min((float)bd.Width * 0.46f, 700.0f);
                float hh = hw * ((float)kBossHudH / (float)kBossHudW);
                D3D11_VIEWPORT vp = { ((float)bd.Width - hw) * 0.5f, 12.0f, hw, hh, 0.0f, 1.0f };
                fBlit.Draw(dev, imm, fBossSrv, rtv, bd.Width, bd.Height, isLinear, true, &vp, true);
            }
        }

        // 1.2) Grabbed Hunter Escape QTE Bar (bottom-center on PC flatscreen)
        bool qteAct = false;
        int qteTgt = 0, qteWrongKey = -1;
        float qteProg = 0.0f, qtePromptT = 0.0f, qteWrongSec = 0.0f, qteMsg = 0.0f;
        if (inGameplay && BossModeGetEscapeQteState(qteAct, qteProg, qteTgt, qtePromptT, qteWrongSec, qteWrongKey, qteMsg)) {
            static std::vector<uint32_t> qpx;
            static int lastKey[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
            const int progB = (int)(fminf(fmaxf(qteProg, 0.0f), 1.0f) * 64.0f + 0.5f);
            const int promptB = (int)(fminf(fmaxf(qtePromptT, 0.0f), 1.0f) * 24.0f + 0.5f);
            const int wrongB = (qteWrongSec > 0.0f) ? 1 : 0;
            const int flB = qteAct ? (int)((now / 140u) & 1u) : 0;
            const int lId = (Tr(L"A", L"B")[0] == L'A') ? 0 : 1;
            const int kQ[8] = { qteAct ? 1 : 0, progB, qteTgt, promptB, wrongB, qteWrongKey, flB, lId };
            if (!fQteTex) {
                D3D11_TEXTURE2D_DESC td = { kQteHudW, kQteHudH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
                if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &fQteTex)) && fQteTex) dev->CreateShaderResourceView(fQteTex, nullptr, &fQteSrv);
            }
            if (fQteTex && fQteSrv && (qpx.empty() || memcmp(lastKey, kQ, sizeof kQ) != 0)) {
                memcpy(lastKey, kQ, sizeof kQ);
                if (RenderEscapeQtePixels(qpx, qteAct, qteProg, qteTgt, qtePromptT, qteWrongSec, qteWrongKey, qteMsg, now, false))
                    imm->UpdateSubresource(fQteTex, 0, nullptr, qpx.data(), kQteHudW * 4, 0);
            }
            if (fQteSrv) {
                float qw = std::min((float)bd.Width * 0.42f, 560.0f);
                float qh = qw * ((float)kQteHudH / (float)kQteHudW);
                D3D11_VIEWPORT vp = { ((float)bd.Width - qw) * 0.5f, (float)bd.Height * 0.72f, qw, qh, 0.0f, 1.0f };
                fBlit.Draw(dev, imm, fQteSrv, rtv, bd.Width, bd.Height, isLinear, true, &vp, true);
            }
        }

        // 1.5) Native-integrated Cybertronian Server Browser overlay (flatscreen PC mode, menus only)
        if (sbOpen) {
            BlitServerBrowserIntoTarget(dev, imm, rtv, bd.Width, bd.Height, nullptr, isLinear);
        }

        // 1.75) Virtual Keyboard / Nickname Prompt overlay (flatscreen PC mode)
        {
            int cw = 0, ch = 0; bool cDirty = false;
            const uint32_t* cpx = TextChatPixels(cw, ch, cDirty, kbOpen);
            if (cpx && cw > 0 && ch > 0) {
                if (!fChatTex) {
                    D3D11_TEXTURE2D_DESC td = { (UINT)cw, (UINT)ch, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
                    if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &fChatTex)) && fChatTex) dev->CreateShaderResourceView(fChatTex, nullptr, &fChatSrv);
                    fChatUploaded = false;
                }
                if (fChatTex && fChatSrv) {
                    if (cDirty || !fChatUploaded) {
                        imm->UpdateSubresource(fChatTex, 0, nullptr, cpx, (UINT)cw * 4u, 0);
                        fChatUploaded = true;
                    }
                    float pw = std::min((float)bd.Width * 0.36f, 520.0f);
                    float ph = pw * ((float)ch / (float)cw);
                    D3D11_VIEWPORT vp = { 24.0f, (float)bd.Height - ph - 32.0f, pw, ph, 0.0f, 1.0f };
                    fBlit.Draw(dev, imm, fChatSrv, rtv, bd.Width, bd.Height, isLinear, true, &vp, true);
                }
            }
        }
        if (kbOpen) {
            int kw = 0, kh = 0; bool kDirty = false;
            const uint32_t* kpx = VrKeyboardPixels(kw, kh, kDirty);
            if (kpx && kw > 0 && kh > 0) {
                if (!fKbTex) {
                    D3D11_TEXTURE2D_DESC td = { (UINT)kw, (UINT)kh, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
                    if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &fKbTex)) && fKbTex) dev->CreateShaderResourceView(fKbTex, nullptr, &fKbSrv);
                    fKbUploaded = false;
                }
                if (fKbTex && fKbSrv) {
                    if (kDirty || !fKbUploaded) {
                        imm->UpdateSubresource(fKbTex, 0, nullptr, kpx, (UINT)kw * 4u, 0);
                        fKbUploaded = true;
                    }
                    float pw = std::min((float)bd.Width * 0.68f, 920.0f);
                    float ph = pw * ((float)kh / (float)kw);
                    float px0 = ((float)bd.Width - pw) * 0.5f;
                    float py0 = ((float)bd.Height - ph) * 0.56f;
                    if (curValid) {
                        float mu = (curSx - px0) / pw;
                        float mv = (curSy - py0) / ph;
                        bool lmb = realFg && ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
                        VrKeyboardPointer(mu, mv, mu >= 0.0f && mu <= 1.0f && mv >= 0.0f && mv <= 1.0f, lmb);
                    } else {
                        VrKeyboardPointer(-1.0f, -1.0f, false, false);
                    }
                    D3D11_VIEWPORT vp = { px0, py0, pw, ph, 0.0f, 1.0f };
                    fBlit.Draw(dev, imm, fKbSrv, rtv, bd.Width, bd.Height, isLinear, true, &vp, true);
                }
            }
        }

        // 2) Flatscreen Server Browser / VR Settings overlay (F9)
        if (g_set.open) {
            float pw = std::min((float)bd.Width * 0.62f, (float)bd.Height * 0.80f * ((float)kSetW / (float)kSetH));
            float ph = pw * ((float)kSetH / (float)kSetW);
            float px0 = ((float)bd.Width - pw) * 0.5f;
            float py0 = ((float)bd.Height - ph) * 0.5f;

            bool ptrIn = false;
            float mu = 0.5f, mv = 0.5f;
            if (curValid) {
                mu = (curSx - px0) / pw;
                mv = (curSy - py0) / ph;
                ptrIn = (mu >= -0.03f && mu <= 1.03f && mv >= -0.03f && mv <= 1.03f);
            }
            bool lbtn = realFg && ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
            SettingsUpdatePointerAndClick(now, ptrIn, mu, mv, lbtn, false);

            if (g_set.open) {
                static std::vector<uint32_t> spx;
                if (!fSetTex) {
                    D3D11_TEXTURE2D_DESC td = { kSetW, kSetH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
                    if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &fSetTex)) && fSetTex) dev->CreateShaderResourceView(fSetTex, nullptr, &fSetSrv);
                }
                if (fSetTex && fSetSrv && RenderSettingsPixels(spx, false)) {
                    imm->UpdateSubresource(fSetTex, 0, nullptr, spx.data(), kSetW * 4, 0);
                    D3D11_VIEWPORT vp = { px0, py0, pw, ph, 0.0f, 1.0f };
                    fBlit.Draw(dev, imm, fSetSrv, rtv, bd.Width, bd.Height, isLinear, true, &vp, true);
                }
            }
        } else if (!inGameplay) {
            // 3) Subtle F9 hotkey hint in menus on PC flatscreen
            if (!s_hintReady) {
                s_hintReady = true;
                D3D11_TEXTURE2D_DESC td = { 280, 34, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
                if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &fHintTex)) && fHintTex &&
                    SUCCEEDED(dev->CreateShaderResourceView(fHintTex, nullptr, &fHintSrv)) && fHintSrv) {
                    BITMAPINFO bi = {};
                    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), 280, -34, 1, 32, BI_RGB };
                    void* bits = nullptr;
                    HDC dc = CreateCompatibleDC(nullptr);
                    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                    if (bmp) {
                        HGDIOBJ ob = SelectObject(dc, bmp);
                        memset(bits, 0, 280 * 34 * 4);
                        RECT rBg = { 1, 1, 279, 33 };
                        HBRUSH hb = CreateSolidBrush(RGB(12, 34, 40));
                        FillRect(dc, &rBg, hb); DeleteObject(hb);
                        HFONT fnt = CreateFontW(-17, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
                        HGDIOBJ of = SelectObject(dc, fnt);
                        SetBkMode(dc, TRANSPARENT);
                        SetTextColor(dc, RGB(128, 246, 240));
                        DrawTextW(dc, g_cfg.english ? L"[F9] SERVERS / BRUTICUS 1v4" : L"[F9] \x0421\x0415\x0420\x0412\x0415\x0420\x042B / \x0411\x0420\x0423\x0422\x0418\x041A\x0423\x0421 1v4", -1, &rBg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                        GdiFlush();
                        std::vector<uint32_t> hpx(280 * 34, 0);
                        const uint32_t* src = (const uint32_t*)bits;
                        for (size_t i = 0; i < hpx.size(); ++i) {
                            if (src[i] & 0xFFFFFFu) hpx[i] = (src[i] & 0xFFFFFFu) | 0xD8000000u;
                        }
                        imm->UpdateSubresource(fHintTex, 0, nullptr, hpx.data(), 280 * 4, 0);
                        SelectObject(dc, of); DeleteObject(fnt);
                        SelectObject(dc, ob); DeleteObject(bmp);
                    }
                    DeleteDC(dc);
                }
            }
            if (fHintSrv) {
                D3D11_VIEWPORT vp = { 18.0f, (float)bd.Height - 48.0f, 280.0f, 34.0f, 0.0f, 1.0f };
                fBlit.Draw(dev, imm, fHintSrv, rtv, bd.Width, bd.Height, isLinear, true, &vp, true);
            }
        }

        // 4) Unified top-most crisp 32x32 D3D11 arrow cursor (always ABOVE Boss HUD, Server Browser, and F9 overlay)
        if ((g_set.open || sbOpen) && curValid) {
            if (!fCurTex) {
                static const char* kCurArt[20] = {
                    "#...............",
                    "##..............",
                    "#@#.............",
                    "#@@#............",
                    "#@@@#...........",
                    "#@@@@#..........",
                    "#@@@@@#.........",
                    "#@@@@@@#........",
                    "#@@@@@@@#.......",
                    "#@@@@@@@@#......",
                    "#@@@@@@@@@#.....",
                    "#@@@@@@@@@@#....",
                    "#@@@@@@#####....",
                    "#@@@#@@#........",
                    "#@@#.#@@#.......",
                    "#@#..#@@#.......",
                    "##....#@@#......",
                    "#.....#@@#......",
                    ".......##.......",
                    "................",
                };
                uint32_t cpx[32 * 32] = {};
                for (int y = 0; y < 20; ++y) {
                    for (int x = 0; x < 16; ++x) {
                        char ch = kCurArt[y][x];
                        uint32_t col = 0;
                        if (ch == '#') col = 0xFF0A141Cu;       // dark outline
                        else if (ch == '@') col = 0xFFECF8FFu;  // crisp cyan-white fill
                        cpx[y * 32 + x] = col;
                    }
                }
                D3D11_TEXTURE2D_DESC td = { 32, 32, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1,0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
                D3D11_SUBRESOURCE_DATA initD = { cpx, 32 * 4, 0 };
                if (SUCCEEDED(dev->CreateTexture2D(&td, &initD, &fCurTex)) && fCurTex)
                    dev->CreateShaderResourceView(fCurTex, nullptr, &fCurSrv);
            }
            if (fCurSrv) {
                const float curSize = std::max(28.0f, std::min(44.0f, (float)bd.Height * 0.036f));
                D3D11_VIEWPORT vp = { curSx, curSy, curSize, curSize, 0.0f, 1.0f };
                fBlit.Draw(dev, imm, fCurSrv, rtv, bd.Width, bd.Height, isLinear, true, &vp, true);
            }
        }
    }
    if (rtv) rtv->Release();

    std::string shot;
    {
        std::lock_guard<std::mutex> lk(g_flatShotMu);
        if (!g_flatShotPath.empty()) shot.swap(g_flatShotPath);
    }
    if (!shot.empty() && imm) SaveBackbufferBmp(dev, imm, bb, shot.c_str());

    if (imm) imm->Release();
    dev->Release();
    bb->Release();
}

static void VRFrame(IDXGISwapChain* sc)
{
    if (!g_cfg.vrEnabled) {
        if (!xr.failed) { xr.failed = true; Log("vr: flatscreen PC mode (VR disabled)"); }
        return;
    }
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
    if (!(g_cfg.stereoPerFrame && g_drawEye == 0)) {
        PollEvents();
        if (!xr.running) return;
        UpdateInput();
    } else if (!xr.running) {
        return;
    }
    DXGI_SWAP_CHAIN_DESC desc = {};
    static bool wasMinimized;
    bool minimized = SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow && IsIconic(desc.OutputWindow);
    if (!xr.running && minimized) return;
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

static void RunVRFrameGuarded(IDXGISwapChain* sc)
{
    try {
        VRFrame(sc);
        if (!xr.running) FlatOverlayPresent(sc);
    } catch (const std::exception& e) {
        static DWORD s_lastCppErrAt = 0;
        DWORD now = GetTickCount();
        if (now - s_lastCppErrAt > 1500) {
            s_lastCppErrAt = now;
            Log("vr: recovered C++ exception in VRFrame: %s", e.what() ? e.what() : "(unknown)");
        }
    } catch (...) {
        static DWORD s_lastUnkErrAt = 0;
        DWORD now = GetTickCount();
        if (now - s_lastUnkErrAt > 1500) {
            s_lastUnkErrAt = now;
            Log("vr: recovered unknown C++ exception in VRFrame");
        }
    }
}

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
        RunVRFrameGuarded(sc);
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
// with VR the back buffer stays at the render size (matches runtime eye aspect).
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static PFN_ResizeBuffers g_origResizeBuffers;
static HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    UINT fw = w, fh = h;
    DXGI_SWAP_CHAIN_DESC scd = {};
    bool skipForce = !xr.running && (w == 0 || h == 0) && SUCCEEDED(sc->GetDesc(&scd)) && scd.OutputWindow && IsIconic(scd.OutputWindow);
    if (!skipForce && g_cfg.vrEnabled && g_cfg.renderWidth > 0 && g_cfg.renderHeight > 0) { fw = g_cfg.renderWidth; fh = g_cfg.renderHeight; }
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
