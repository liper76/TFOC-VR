// Immersive VR Character Creator Hangar (UI_CustomCharacter_m / CustomCharacter_GFX).
// Keeps the 3D hangar and TnCustomizationPawn(s) in true alternate-eye stereo while Scaleform UI
// renders cleanly onto a separate left-angled grabbable Teletraan console (vr.cpp + hud.cpp).
#include "common.h"
#include "customchar.h"
#include <atomic>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <vector>

bool CameraIsLobbyOrCustomMap();

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kUURad = 65536.0f / (2.0f * kPi);

// Scale presets (scaleFactor = perceived size multiplier relative to ~3.8m full-size cybertronian).
// Full-size: 95 UU/m (~3.8 m tall for a 360 UU robot). Figurine: 360 UU/m (~1.0 m tall).
constexpr float kFullSizeWorldScale = 95.0f;
constexpr float kFigurineScaleFactor = 0.265f;  // 95 / 0.265 ~= 358 UU/m -> ~1.0 m figurine
constexpr float kMinScaleFactor = 0.18f;        // ~0.68 m macro detail figurine
constexpr float kMaxScaleFactor = 1.35f;        // ~5.1 m giant

// Atomic state shared across game thread & VR render thread
std::atomic<bool>      g_movieActive{ false };
std::atomic<bool>      g_otherMenuOpen{ false };
std::atomic<bool>      g_forceMovie{ false };
std::atomic<bool>      g_active{ false };
std::atomic<bool>      g_isOverview{ true };
std::atomic<bool>      g_uiEditMode{ false };
std::atomic<int>       g_selClassIdx{ 0 };
std::atomic<float>     g_selU0{ 0.04f };
std::atomic<float>     g_selU1{ 0.33f };
std::atomic<int>       g_navDirReq{ 0 };
std::atomic<DWORD>     g_navLockUntilMs{ 0 };
std::atomic<int>       g_slotOpenReq{ -1 };
std::atomic<bool>      g_factionReq{ false };
std::atomic<bool>      g_backReq{ false };
std::atomic<bool>      g_tryOn1P{ false };
std::atomic<bool>      g_focusOn{ false };
std::atomic<bool>      g_inVehicle{ false };
std::atomic<float>     g_worldScale{ kFullSizeWorldScale / kFigurineScaleFactor };
std::atomic<float>     g_targetScaleFactor{ kFigurineScaleFactor };
std::atomic<float>     g_curScaleFactor{ kFigurineScaleFactor };
std::atomic<uintptr_t> g_activePawn{ 0 };
std::atomic<uintptr_t> g_activeMeshComp{ 0 };
std::atomic<bool>      g_consoleResetReq{ false };
std::atomic<bool>      g_transformReq{ false };

// Turntable rotation & vertical elevation state (written by VR gestures / stick, applied on game thread)
std::atomic<float>     g_userYawRad{ 0.0f };
std::atomic<float>     g_userYawVel{ 0.0f };   // rad/s inertia
std::atomic<float>     g_userHeightM{ 0.0f };  // vertical camera elevation offset in metres (right stick Y)
std::atomic<float>     g_anchorL[3] = { 0.0f, 0.0f, -3.25f };
float                  g_smoothHeightM = 0.0f;
float                  g_detentAccumRad = 0.0f;

// Gesture tracking (render thread)
int   g_rotHand = -1;
float g_rotLastX = 0.0f;
bool  g_pinchActive = false;
float g_pinchStartDist = 0.25f;
float g_pinchStartScale = 1.0f;
float g_pinchTickAccum = 0.0f;

// Game-thread state
struct Offsets {
    bool      ready = false;
    uintptr_t pawnCls = 0;
    uintptr_t smcCls = 0;
    int       locOff = -1;
    int       rotOff = -1;
    int       hiddenOff = -1;
    uint32_t  hiddenMask = 0;
    int       meshOff = -1;
    int       compsOff = -1;
    int       skelMeshOff = -1;
    int       targetFormOff = 0x9C8;  // TransGame.TnCustomizationPawnBase._CustomizationTargetForm (verified in MockXR)
};
Offsets g_off;

bool ResolveOffsets()
{
    if (g_off.ready) return true;
    if (ObjCount() < 1000) return false;
    g_off.pawnCls = FindObject("TransGame.TnCustomizationPawnBase");
    if (!g_off.pawnCls) g_off.pawnCls = FindObject("TransContent.TnCustomizationPawn");
    g_off.smcCls = FindObject("Engine.SkeletalMeshComponent");
    g_off.locOff = PropOffset("Engine.Actor.Location");
    g_off.rotOff = PropOffset("Engine.Actor.Rotation");
    g_off.hiddenOff = PropOffset("Engine.Actor.bHidden", &g_off.hiddenMask);
    g_off.meshOff = PropOffset("Engine.Pawn.Mesh");
    g_off.compsOff = PropOffset("Engine.Actor.Components");
    g_off.skelMeshOff = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    int tfOff = PropOffset("TransGame.TnCustomizationPawnBase._CustomizationTargetForm");
    if (tfOff > 0) g_off.targetFormOff = tfOff;
    g_off.ready = (g_off.locOff >= 0 && g_off.rotOff >= 0);
    return g_off.ready;
}

static inline uint8_t SafeReadU8(uintptr_t addr)
{
    uint8_t v = 0;
    ReadMem(addr, &v, 1);
    return v;
}
static inline void SafeWriteU8(uintptr_t addr, uint8_t v)
{
    __try { *(uint8_t*)addr = v; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static inline void SafeWriteMem(uintptr_t addr, const void* src, size_t n)
{
    __try { memcpy((void*)addr, src, n); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static inline float WrapRad(float a)
{
    while (a > kPi) a -= 2.0f * kPi;
    while (a < -kPi) a += 2.0f * kPi;
    return a;
}

static inline float ClampF(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static bool IsPawnHidden(uintptr_t pawn)
{
    if (g_off.hiddenOff < 0 || !g_off.hiddenMask) return false;
    uint32_t bits = ReadU32(pawn + g_off.hiddenOff);
    return (bits & g_off.hiddenMask) != 0;
}

// Find the active visible TnCustomizationPawn best matching TFOC's native camera gaze.
struct PawnCandidate {
    uintptr_t ptr;
    float loc[3];
    int   rot[3];
};

static uintptr_t FindActiveCustomPawn(const float rawPos[3], int rawYaw, int rawPitch,
                                      float outLoc[3], int outRot[3], int& outVisCount,
                                      float outGroupCenter[3], float& outBestDist)
{
    outVisCount = 0;
    outBestDist = 9999.0f;
    outGroupCenter[0] = outGroupCenter[1] = outGroupCenter[2] = 0.0f;
    if (!ResolveOffsets()) return 0;
    if (!g_off.pawnCls || !IsLiveObject(g_off.pawnCls)) {
        g_off.pawnCls = FindObject("TransGame.TnCustomizationPawnBase");
        if (!g_off.pawnCls) g_off.pawnCls = FindObject("TransContent.TnCustomizationPawn");
        if (!g_off.pawnCls) return 0;
    }

    struct ScanCtx {
        uintptr_t cls;
        std::vector<PawnCandidate> list;
    } ctx;
    ctx.cls = g_off.pawnCls;

    ForEachActor([](uintptr_t a, void* u) -> bool {
        auto& c = *(ScanCtx*)u;
        if (!a || !IsLiveObject(a)) return true;
        if (!IsA(a, c.cls)) return true;
        if (IsPawnHidden(a)) return true;
        PawnCandidate pc = {};
        pc.ptr = a;
        if (!ReadMem(a + g_off.locOff, pc.loc, 12) || !isfinite(pc.loc[0])) return true;
        ReadMem(a + g_off.rotOff, pc.rot, 12);
        c.list.push_back(pc);
        return true;
    }, &ctx);

    outVisCount = (int)ctx.list.size();
    if (ctx.list.empty()) return 0;

    // Sort visible pawns left-to-right by Location.Y descending (UE3 left-handed: facing -X -> +Y is left, -Y is right)
    std::sort(ctx.list.begin(), ctx.list.end(), [](const PawnCandidate& a, const PawnCandidate& b) {
        return a.loc[1] > b.loc[1];
    });

    for (const auto& cand : ctx.list) {
        outGroupCenter[0] += cand.loc[0];
        outGroupCenter[1] += cand.loc[1];
        outGroupCenter[2] += cand.loc[2];
    }
    for (int k = 0; k < 3; ++k) outGroupCenter[k] /= (float)outVisCount;

    // When multiple pawns are visible (Overview or Edit), lock onto the UI-selected class index,
    // or in Edit mode / close camera zoom sync to the pawn the native camera moved onto.
    if (outVisCount >= 2) {
        const bool editNow = g_uiEditMode.load(std::memory_order_acquire);
        float yr = (float)(rawYaw & 0xFFFF) * (2.0f * kPi / 65536.0f);
        float pr = (float)(short)(uint16_t)rawPitch * (2.0f * kPi / 65536.0f);
        float fx = cosf(pr) * cosf(yr), fy = cosf(pr) * sinf(yr), fz = sinf(pr);
        float minDist = 1e30f, bestScore = 1e30f;
        int bestIdx = 0;
        for (int ci = 0; ci < outVisCount; ++ci) {
            const PawnCandidate& cand = ctx.list[ci];
            float dx = cand.loc[0] - rawPos[0], dy = cand.loc[1] - rawPos[1], dz = cand.loc[2] - rawPos[2];
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            float invD = dist > 1.0f ? (1.0f / dist) : 1.0f;
            float dot = ClampF((dx * fx + dy * fy + dz * fz) * invD, -1.0f, 1.0f);
            float score = dist * (1.25f - 0.65f * dot);
            if (dist < minDist) minDist = dist;
            if (score < bestScore) { bestScore = score; bestIdx = ci; }
        }
        int idx = std::min(std::max(g_selClassIdx.load(std::memory_order_relaxed), 0), outVisCount - 1);
        if (editNow || minDist < 1050.0f) {
            idx = bestIdx;
            g_selClassIdx.store(bestIdx, std::memory_order_relaxed);
        }
        const PawnCandidate& sel = ctx.list[idx];
        float dx = sel.loc[0] - rawPos[0], dy = sel.loc[1] - rawPos[1], dz = sel.loc[2] - rawPos[2];
        outBestDist = sqrtf(dx * dx + dy * dy + dz * dz);
        memcpy(outLoc, sel.loc, 12);
        memcpy(outRot, sel.rot, 12);
        return sel.ptr;
    }

    // Camera forward vector in UE3 coords
    float yr = (float)(rawYaw & 0xFFFF) * (2.0f * kPi / 65536.0f);
    float pr = (float)(short)(uint16_t)rawPitch * (2.0f * kPi / 65536.0f);
    float fx = cosf(pr) * cosf(yr), fy = cosf(pr) * sinf(yr), fz = sinf(pr);

    float bestScore = 1e30f;
    float bestDist = 9999.0f;
    const PawnCandidate* best = &ctx.list[0];
    for (const auto& cand : ctx.list) {
        float dx = cand.loc[0] - rawPos[0];
        float dy = cand.loc[1] - rawPos[1];
        float dz = cand.loc[2] - rawPos[2];
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        float invD = dist > 1.0f ? (1.0f / dist) : 1.0f;
        float dot = (dx * fx + dy * fy + dz * fz) * invD;
        // Prefer pawn closest to camera center ray and closest in distance
        float score = dist * (1.25f - 0.65f * ClampF(dot, -1.0f, 1.0f));
        if (score < bestScore) { bestScore = score; bestDist = dist; best = &cand; }
    }
    outBestDist = bestDist;
    memcpy(outLoc, best->loc, 12);
    memcpy(outRot, best->rot, 12);
    return best->ptr;
}

// Compute a fast structural hash of the pawn's attached mesh/parts to detect armor/part swaps for haptics.
static uint64_t HashPawnParts(uintptr_t pawn)
{
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    if (g_off.meshOff >= 0) {
        uintptr_t m = ReadU32(pawn + g_off.meshOff);
        mix(m);
        if (m && IsLiveObject(m) && g_off.skelMeshOff >= 0) mix(ReadU32(m + g_off.skelMeshOff));
    }
    if (g_off.compsOff >= 0) {
        uint32_t data = ReadU32(pawn + g_off.compsOff);
        uint32_t num  = ReadU32(pawn + g_off.compsOff + 4);
        if (data > 0x10000 && num > 0 && num < 128) {
            mix(num);
            for (uint32_t i = 0; i < num; ++i) {
                uintptr_t c = ReadU32(data + i * 4);
                mix(c);
                if (c && g_off.smcCls && IsLiveObject(c) && IsA(c, g_off.smcCls) && g_off.skelMeshOff >= 0) {
                    mix(ReadU32(c + g_off.skelMeshOff));
                }
            }
        }
    }
    return h;
}

// Smoothed hangar camera state (game thread)
bool      g_wasActive = false;
uintptr_t g_lastPawn = 0;
uint64_t  g_lastPartsHash = 0;
DWORD     g_lastPartHapticAt = 0;
uint8_t   g_lastTargetForm = 0xFF;
DWORD     g_lastTransformHapticAt = 0;
int       g_basePawnYaw = 0;
float     g_autoTurnYawRad = 0.0f;
float     g_smoothCenter[3] = {};
bool      g_centerInit = false;
float     g_smoothMidZ = 0.0f;
float     g_smoothFocusZ = 0.0f;
bool      g_glideActive = false;
float     g_glideT = 1.0f;
float     g_glideFromCenter[3] = {};
float     g_glideFromMidZ = 0.0f;
float     g_glideSwivelSign = 0.0f;
DWORD     g_lastTickMs = 0;

void ResetAllState()
{
    g_uiEditMode.store(false, std::memory_order_release);
    g_isOverview.store(true, std::memory_order_release);
    g_tryOn1P.store(false, std::memory_order_relaxed);
    g_focusOn.store(false, std::memory_order_relaxed);
    g_targetScaleFactor.store(kFigurineScaleFactor, std::memory_order_relaxed);
    g_curScaleFactor.store(kFigurineScaleFactor, std::memory_order_relaxed);
    g_worldScale.store(kFullSizeWorldScale / kFigurineScaleFactor, std::memory_order_relaxed);
    g_userYawRad.store(0.0f, std::memory_order_relaxed);
    g_userYawVel.store(0.0f, std::memory_order_relaxed);
    g_userHeightM.store(0.0f, std::memory_order_relaxed);
    g_smoothHeightM = 0.0f;
    g_autoTurnYawRad = 0.0f;
    g_glideActive = false;
    g_glideT = 1.0f;
    g_glideSwivelSign = 0.0f;
    g_detentAccumRad = 0.0f;
    g_rotHand = -1;
    g_pinchActive = false;
    g_consoleResetReq.store(true, std::memory_order_release);
}

}  // namespace

bool CustomCharIsActive()           { return g_active.load(std::memory_order_acquire); }
bool CustomCharIsOverview()         { return g_active.load(std::memory_order_acquire) && !g_uiEditMode.load(std::memory_order_acquire); }
bool CustomCharIsTryOn1P()          { return g_active.load(std::memory_order_acquire) && g_tryOn1P.load(std::memory_order_acquire); }
bool CustomCharIsFocusOn()          { return g_focusOn.load(std::memory_order_relaxed); }
bool CustomCharIsFigurine()         { return g_targetScaleFactor.load(std::memory_order_relaxed) < 0.55f; }
float CustomCharWorldScale()        { return g_worldScale.load(std::memory_order_relaxed); }
uintptr_t CustomCharTryOnPawn()     { return CustomCharIsTryOn1P() ? g_activePawn.load(std::memory_order_acquire) : 0; }
uintptr_t CustomCharTryOnMeshComp() { return CustomCharIsTryOn1P() ? g_activeMeshComp.load(std::memory_order_acquire) : 0; }
bool CustomCharTryOnInVehicle()     { return g_inVehicle.load(std::memory_order_relaxed); }

void CustomCharSetUiLayout(bool isEditMode, int selClassIdx, float selU0, float selU1)
{
    g_uiEditMode.store(isEditMode, std::memory_order_release);
    if (!isEditMode) {
        if (GetTickCount() >= g_navLockUntilMs.load(std::memory_order_relaxed)) {
            g_selClassIdx.store(std::min(std::max(selClassIdx, 0), 3), std::memory_order_relaxed);
        }
        g_selU0.store(ClampF(selU0, 0.02f, 0.80f), std::memory_order_relaxed);
        g_selU1.store(ClampF(selU1, 0.20f, 0.98f), std::memory_order_relaxed);
    }
}
int CustomCharSelectedClass() { return g_selClassIdx.load(std::memory_order_relaxed); }
void CustomCharGetSelectedPanelUV(float& u0, float& u1)
{
    u0 = g_selU0.load(std::memory_order_relaxed);
    u1 = g_selU1.load(std::memory_order_relaxed);
    if (u1 - u0 < 0.16f) { u0 = 0.04f; u1 = 0.33f; }
}
void CustomCharQueueNavDir(int dir)
{
    g_navDirReq.store(dir, std::memory_order_release);
    if (dir != 0) {
        int cur = g_selClassIdx.load(std::memory_order_relaxed);
        int next = (cur + (dir < 0 ? -1 : 1) + 4) % 4;
        g_selClassIdx.store(next, std::memory_order_relaxed);
        g_navLockUntilMs.store(GetTickCount() + 450u, std::memory_order_relaxed);
    }
}
int  CustomCharTakeNavDir()              { return g_navDirReq.exchange(0, std::memory_order_acq_rel); }
void CustomCharQueueSlotOpen(int slot)   { g_slotOpenReq.store(slot, std::memory_order_release); }
int  CustomCharTakeSlotOpen()            { return g_slotOpenReq.exchange(-1, std::memory_order_acq_rel); }
void CustomCharQueueFactionToggle()      { g_factionReq.store(true, std::memory_order_release); }
bool CustomCharTakeFactionToggle()       { return g_factionReq.exchange(false, std::memory_order_acq_rel); }
void CustomCharQueueBack()               { g_backReq.store(true, std::memory_order_release); }
bool CustomCharTakeBack()                { return g_backReq.exchange(false, std::memory_order_acq_rel); }

void CustomCharSetMovieActive(bool active)
{
    g_movieActive.store(active, std::memory_order_release);
}
void CustomCharSetMovieState(bool customCharOpen, bool otherMenuOpen)
{
    g_movieActive.store(customCharOpen, std::memory_order_release);
    g_otherMenuOpen.store(otherMenuOpen, std::memory_order_release);
}

static void DeactivateInternal(const char* reason)
{
    if (g_wasActive || g_active.load(std::memory_order_acquire)) {
        Log("customchar: deactivated (%s)", reason ? reason : "?");
        g_wasActive = false;
        g_active.store(false, std::memory_order_release);
        g_isOverview.store(false, std::memory_order_release);
        g_uiEditMode.store(false, std::memory_order_release);
        g_tryOn1P.store(false, std::memory_order_release);
        g_activePawn.store(0, std::memory_order_release);
        g_activeMeshComp.store(0, std::memory_order_release);
        g_movieActive.store(false, std::memory_order_release);
        g_navDirReq.store(0, std::memory_order_release);
        g_slotOpenReq.store(-1, std::memory_order_release);
        g_factionReq.store(false, std::memory_order_release);
        g_backReq.store(false, std::memory_order_release);
        g_lastPawn = 0;
        g_centerInit = false;
        g_glideActive = false;
        g_glideT = 1.0f;
    }
}

void CustomCharDeactivate(const char* reason)
{
    DeactivateInternal(reason);
}

bool CustomCharConsumeConsoleReset()
{
    return g_consoleResetReq.exchange(false, std::memory_order_acq_rel);
}

void CustomCharToggleFigurine()
{
    bool isFig = g_targetScaleFactor.load(std::memory_order_relaxed) < 0.55f;
    float next = isFig ? 1.0f : kFigurineScaleFactor;
    g_targetScaleFactor.store(next, std::memory_order_relaxed);
    VRHapticEx(0, 0.28f, 0.035f, 220.0f);
    VRHapticEx(1, 0.28f, 0.035f, 220.0f);
    Log("customchar: scale preset -> %s (factor=%.2f)", isFig ? "FULL SIZE" : "FIGURINE 1m", next);
}

void CustomCharToggleFocus()
{
    bool next = !g_focusOn.load(std::memory_order_relaxed);
    g_focusOn.store(next, std::memory_order_relaxed);
    VRHapticEx(1, 0.25f, 0.03f, 240.0f);
    Log("customchar: focus mode -> %s", next ? "ON" : "OFF");
}

void CustomCharTriggerTransform()
{
    g_transformReq.store(true, std::memory_order_release);
    VRHapticEx(0, 0.65f, 0.28f, 95.0f);
    VRHapticEx(1, 0.65f, 0.28f, 95.0f);
    Log("customchar: transform requested");
}

void CustomCharToggleTryOn1P()
{
    bool next = !g_tryOn1P.load(std::memory_order_relaxed);
    g_tryOn1P.store(next, std::memory_order_release);
    VRHapticEx(0, 0.35f, 0.05f, 180.0f);
    VRHapticEx(1, 0.35f, 0.05f, 180.0f);
    Log("customchar: 1P Try-On -> %s", next ? "ON" : "OFF");
}

void CustomCharResetView()
{
    ResetAllState();
    VRHapticEx(0, 0.30f, 0.04f, 200.0f);
    VRHapticEx(1, 0.30f, 0.04f, 200.0f);
    Log("customchar: view & console reset");
}

void CustomCharAddStickYaw(float rightStickX, float dt)
{
    if (fabsf(rightStickX) < 0.15f || dt <= 0.0f || dt > 0.2f) return;
    float delta = rightStickX * 2.1f * dt;
    float cur = g_userYawRad.load(std::memory_order_relaxed);
    g_userYawRad.store(WrapRad(cur + delta), std::memory_order_relaxed);
}

void CustomCharAddStickHeight(float rightStickY, float dt)
{
    if (fabsf(rightStickY) < 0.15f || dt <= 0.0f || dt > 0.2f) return;
    float cur = g_userHeightM.load(std::memory_order_relaxed);
    float next = ClampF(cur + rightStickY * 1.85f * dt, -1.20f, 2.60f);
    g_userHeightM.store(next, std::memory_order_relaxed);
}

bool CustomCharGetAnchorLocal(float outLocal[3])
{
    if (!CustomCharIsActive() || !outLocal) return false;
    outLocal[0] = g_anchorL[0].load(std::memory_order_relaxed);
    outLocal[1] = g_anchorL[1].load(std::memory_order_relaxed);
    outLocal[2] = g_anchorL[2].load(std::memory_order_relaxed);
    return true;
}

void CustomCharUpdateGestures(float dt, const float headPos[3], const float headQuat[4],
                              const float gripPos[2][3], const bool gripValid[2],
                              const float gripVal[2], bool consoleGrabbed, bool onConsoleRay)
{
    if (dt <= 0.0f || dt > 0.25f) return;
    if (consoleGrabbed) {
        g_rotHand = -1;
        g_pinchActive = false;
        return;
    }

    const bool g0 = gripValid[0] && gripVal[0] > 0.65f;
    const bool g1 = gripValid[1] && gripVal[1] > 0.65f;

    // 1. Two-hand Grip pinch-to-zoom (smooth continuous scale between figurine and giant)
    if (g0 && g1) {
        g_rotHand = -1;
        float dx = gripPos[1][0] - gripPos[0][0];
        float dy = gripPos[1][1] - gripPos[0][1];
        float dz = gripPos[1][2] - gripPos[0][2];
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        if (!g_pinchActive) {
            g_pinchActive = true;
            g_pinchStartDist = std::max(dist, 0.08f);
            g_pinchStartScale = g_targetScaleFactor.load(std::memory_order_relaxed);
            g_pinchTickAccum = g_pinchStartScale;
        } else if (dist > 0.05f) {
            float ratio = dist / g_pinchStartDist;
            float nextScale = ClampF(g_pinchStartScale * ratio, kMinScaleFactor, kMaxScaleFactor);
            g_targetScaleFactor.store(nextScale, std::memory_order_relaxed);
            if (fabsf(nextScale - g_pinchTickAccum) >= 0.08f) {
                g_pinchTickAccum = nextScale;
                VRHapticEx(0, 0.14f, 0.012f, 260.0f);
                VRHapticEx(1, 0.14f, 0.012f, 260.0f);
            }
        }
        return;
    }
    g_pinchActive = false;

    // 2. Single-hand open-air Grip turntable rotation with inertia + 15 deg detent haptics
    int activeH = -1;
    if (g1 && !onConsoleRay) activeH = 1;
    else if (g0 && !onConsoleRay) activeH = 0;

    if (activeH >= 0) {
        // Project hand position onto head-right axis in OpenXR LOCAL space
        float qx = headQuat[0], qy = headQuat[1], qz = headQuat[2], qw = headQuat[3];
        float rx = 1.0f - 2.0f * (qy * qy + qz * qz);
        float rz = 2.0f * (qx * qz - qy * qw);
        float rl = sqrtf(rx * rx + rz * rz);
        if (rl > 1e-3f) { rx /= rl; rz /= rl; } else { rx = 1.0f; rz = 0.0f; }
        float projX = (gripPos[activeH][0] - headPos[0]) * rx + (gripPos[activeH][2] - headPos[2]) * rz;

        if (g_rotHand != activeH) {
            g_rotHand = activeH;
            g_rotLastX = projX;
            g_userYawVel.store(0.0f, std::memory_order_relaxed);
        } else {
            float dX = projX - g_rotLastX;
            g_rotLastX = projX;
            // ~5.5 rad per metre of lateral hand sweep feels natural and responsive
            float dYaw = dX * 5.5f;
            float cur = g_userYawRad.load(std::memory_order_relaxed);
            g_userYawRad.store(WrapRad(cur + dYaw), std::memory_order_relaxed);
            float instVel = ClampF(dYaw / std::max(dt, 0.004f), -8.0f, 8.0f);
            float prevVel = g_userYawVel.load(std::memory_order_relaxed);
            g_userYawVel.store(prevVel * 0.5f + instVel * 0.5f, std::memory_order_relaxed);

            g_detentAccumRad += fabsf(dYaw);
            if (g_detentAccumRad >= 15.0f * kDegToRad) {
                g_detentAccumRad = fmodf(g_detentAccumRad, 15.0f * kDegToRad);
                VRHapticEx(activeH, 0.18f, 0.014f, 240.0f);
            }
        }
    } else {
        g_rotHand = -1;
        // Exponential inertia decay on release
        float vel = g_userYawVel.load(std::memory_order_relaxed);
        if (fabsf(vel) > 0.02f) {
            float cur = g_userYawRad.load(std::memory_order_relaxed);
            float dYaw = vel * dt;
            g_userYawRad.store(WrapRad(cur + dYaw), std::memory_order_relaxed);
            vel *= expf(-dt * 4.5f);
            if (fabsf(vel) < 0.02f) vel = 0.0f;
            g_userYawVel.store(vel, std::memory_order_relaxed);
        }
    }
}

bool CustomCharUpdateCamera(const float rawPos[3], int rawPitch, int rawYaw, int /*rawRoll*/,
                            float outBase[3], float& outBodyYaw, float& outWorldScale)
{
    auto deactivate = [&](const char* reason) {
        DeactivateInternal(reason);
    };

    const bool mapOk = CameraIsLobbyOrCustomMap();
    if (!mapOk) {
        deactivate("left lobby/custom map");
        return false;
    }

    const bool forced = g_forceMovie.load(std::memory_order_relaxed);
    const bool movieOn = g_movieActive.load(std::memory_order_acquire);
    if (GfxIsNonCCMenuDrawnWithoutCC() && !forced) {
        deactivate("CustomTransformers_GFX closed");
        return false;
    }

    // Throttle actor scan to 120 ms when inactive so lobby screen has zero overhead;
    // the exact millisecond TFOC Kismet fires UNHIDE_PreviewAll / UNHIDE_Preview*, pawn != 0 -> instant 0 ms activation!
    // Scan BEFORE checking otherMenu because MPLobby_GFX remains open with bCaptureInput=1 while inside Character Creator!
    static DWORD s_idleScanAt = 0;
    const DWORD scanNow = GetTickCount();
    if (!g_wasActive && !forced && (scanNow - s_idleScanAt < 120)) {
        return false;
    }
    s_idleScanAt = scanNow;

    float pawnLoc[3] = {}, groupCenter[3] = {};
    int pawnRot[3] = {};
    int visCount = 0;
    float bestDist = 9999.0f;
    uintptr_t pawn = FindActiveCustomPawn(rawPos, rawYaw, rawPitch, pawnLoc, pawnRot, visCount, groupCenter, bestDist);
    if (!pawn) {
        deactivate("all customization pawns hidden");
        return false;
    }
    float gdx = groupCenter[0] - rawPos[0], gdy = groupCenter[1] - rawPos[1], gdz = groupCenter[2] - rawPos[2];
    float groupDist = sqrtf(gdx * gdx + gdy * gdy + gdz * gdz);
    if (fminf(bestDist, groupDist) > 3500.0f && !movieOn && !forced) {
        deactivate("native camera left customization podium");
        return false;
    }
    const bool isOverview = !g_uiEditMode.load(std::memory_order_acquire);
    g_isOverview.store(isOverview, std::memory_order_release);

    const DWORD now = GetTickCount();
    float dt = g_lastTickMs ? ClampF((float)(now - g_lastTickMs) * 0.001f, 0.001f, 0.1f) : 0.016f;
    g_lastTickMs = now;

    if (!g_wasActive) {
        g_wasActive = true;
        ResetAllState();
        g_lastPawn = 0;
        g_centerInit = false;
        Log("customchar: ACTIVE (visPawns=%d, pawn=%08X at %.0f %.0f %.0f)",
            visCount, (unsigned)pawn, pawnLoc[0], pawnLoc[1], pawnLoc[2]);
    }
    g_active.store(true, std::memory_order_release);
    g_activePawn.store(pawn, std::memory_order_release);

    uintptr_t meshComp = (g_off.meshOff >= 0) ? ReadU32(pawn + g_off.meshOff) : 0;
    if (meshComp && !IsLiveObject(meshComp)) meshComp = 0;
    g_activeMeshComp.store(meshComp, std::memory_order_release);

    // Track active pawn changes (class switch) -> launch crisp 0.35 s ease-out camera glide + reset turntable yaw
    if (pawn != g_lastPawn) {
        if (g_centerInit && g_lastPawn != 0) {
            memcpy(g_glideFromCenter, g_smoothCenter, 12);
            g_glideFromMidZ = g_smoothMidZ;
            float dy = pawnLoc[1] - g_smoothCenter[1];
            g_glideSwivelSign = (dy > 1.0f) ? 1.0f : (dy < -1.0f) ? -1.0f : 0.0f;
            g_glideT = 0.0f;
            g_glideActive = true;
        }
        g_lastPawn = pawn;
        g_basePawnYaw = pawnRot[1];
        g_userYawRad.store(0.0f, std::memory_order_relaxed);
        g_userYawVel.store(0.0f, std::memory_order_relaxed);
        g_autoTurnYawRad = 0.0f;
        g_lastPartsHash = HashPawnParts(pawn);
        g_lastTargetForm = SafeReadU8(pawn + g_off.targetFormOff);
        g_inVehicle.store(g_lastTargetForm == 1, std::memory_order_relaxed);
    }

    // Handle Transform button request: toggle _CustomizationTargetForm (0/2=Robot, 1=Vehicle)
    if (g_transformReq.exchange(false, std::memory_order_acq_rel)) {
        uint8_t curForm = SafeReadU8(pawn + g_off.targetFormOff);
        uint8_t nextForm = (curForm == 1) ? 0 : 1;
        SafeWriteU8(pawn + g_off.targetFormOff, nextForm);
        g_lastTargetForm = nextForm;
        g_inVehicle.store(nextForm == 1, std::memory_order_relaxed);
        Log("customchar: toggled _CustomizationTargetForm %u -> %u on pawn %08X",
            (unsigned)curForm, (unsigned)nextForm, (unsigned)pawn);
    }

    // Detect external transformation (e.g. user pressed native key/button) -> transformation rumble
    uint8_t curForm = SafeReadU8(pawn + g_off.targetFormOff);
    if (curForm != g_lastTargetForm) {
        g_lastTargetForm = curForm;
        g_inVehicle.store(curForm == 1, std::memory_order_relaxed);
        if (now - g_lastTransformHapticAt > 300) {
            g_lastTransformHapticAt = now;
            VRHapticEx(0, 0.72f, 0.35f, 90.0f);
            VRHapticEx(1, 0.72f, 0.35f, 90.0f);
        }
    }

    // Detect armor/part/color swap -> crisp metallic lock-in haptic
    uint64_t curHash = HashPawnParts(pawn);
    if (curHash != g_lastPartsHash) {
        g_lastPartsHash = curHash;
        if (now - g_lastPartHapticAt > 140) {
            g_lastPartHapticAt = now;
            VRHapticEx(0, 0.45f, 0.05f, 215.0f);
            VRHapticEx(1, 0.45f, 0.05f, 215.0f);
        }
    }

    // Compute true bone-measured vertical torso midpoint so the robot is dead-center in both Full Size & Figurine 1m
    float headPos[3] = {}, headFwd[3] = {};
    float feetZ = pawnLoc[2] - 165.0f;
    float rawMidZ = pawnLoc[2] + 95.0f;
    if (BodyGetCustomCharHeadWorld(pawn, headPos, headFwd, feetZ)) {
        rawMidZ = feetZ + 0.52f * ClampF(headPos[2] - feetZ, 120.0f, 450.0f);
    }

    // Smooth podium center: 0.35 s cubic ease-out camera glide on class switch, crisp follow otherwise
    float glideSwivelRad = 0.0f;
    if (!g_centerInit) {
        memcpy(g_smoothCenter, pawnLoc, 12);
        g_smoothMidZ = rawMidZ;
        g_smoothFocusZ = rawMidZ;
        g_centerInit = true;
        g_glideActive = false;
        g_glideT = 1.0f;
    } else if (g_glideActive) {
        g_glideT = fminf(g_glideT + dt / 0.35f, 1.0f);
        float u = 1.0f - g_glideT;
        float ease = 1.0f - u * u * u;
        for (int i = 0; i < 3; ++i) g_smoothCenter[i] = g_glideFromCenter[i] + (pawnLoc[i] - g_glideFromCenter[i]) * ease;
        g_smoothMidZ = g_glideFromMidZ + (rawMidZ - g_glideFromMidZ) * ease;
        glideSwivelRad = sinf(g_glideT * kPi) * g_glideSwivelSign * (7.5f * kDegToRad);
        if (g_glideT >= 1.0f) g_glideActive = false;
    } else {
        float k = 1.0f - expf(-dt * 9.0f);
        for (int i = 0; i < 3; ++i) g_smoothCenter[i] += (pawnLoc[i] - g_smoothCenter[i]) * k;
        g_smoothMidZ += (rawMidZ - g_smoothMidZ) * (1.0f - expf(-dt * 9.0f));
    }

    // Smooth scale factor interpolation
    float tgtScale = g_targetScaleFactor.load(std::memory_order_relaxed);
    float curScale = g_curScaleFactor.load(std::memory_order_relaxed);
    curScale += (tgtScale - curScale) * (1.0f - expf(-dt * 9.0f));
    g_curScaleFactor.store(curScale, std::memory_order_relaxed);

    // ---- Mode A: First-Person Try-On inside the custom robot ----
    if (g_tryOn1P.load(std::memory_order_acquire)) {
        float eyePos[3] = { pawnLoc[0], pawnLoc[1], pawnLoc[2] + 130.0f };
        float fwd[3] = { 1.0f, 0.0f, 0.0f };
        float feetZ = pawnLoc[2] - 165.0f;
        BodyGetCustomCharHeadWorld(pawn, eyePos, fwd, feetZ);

        // Floor-matched scale so Scout feels nimble (~3.5m) and Titan feels massive (~5m)
        float robotEyeH = ClampF(eyePos[2] - feetZ, 120.0f, 450.0f);
        float userEyeM = g_cfg.playerHeight > 0.5f ? g_cfg.playerHeight : 1.60f;
        float ws1P = ClampF(robotEyeH / userEyeM, 90.0f, 260.0f);
        g_worldScale.store(ws1P, std::memory_order_relaxed);

        outBase[0] = eyePos[0];
        outBase[1] = eyePos[1];
        outBase[2] = eyePos[2];
        outBodyYaw = (float)((int)(atan2f(fwd[1], fwd[0]) * kUURad) & 0xFFFF);
        outWorldScale = ws1P;
        return true;
    }

    // ---- Mode B: Hangar Podium Stereo View (Standard-Game Calm Stance + Smooth Camera Orbit) ----
    // NEVER write to pawn->Rotation (overwriting Actor.Rotation triggers UE3 TnPawn gameplay turn-in-place leg/arm anims!).
    // Instead, orbit the VR camera smoothly around the stationary robot on its pedestal.
    float desiredAuto = 0.0f;
    if (!isOverview) {
        float dxCam = rawPos[0] - pawnLoc[0];
        float dyCam = rawPos[1] - pawnLoc[1];
        if (dxCam * dxCam + dyCam * dyCam > 400.0f) {
            desiredAuto = atan2f(dyCam, dxCam);
        }
    }
    float diffAuto = WrapRad(desiredAuto - g_autoTurnYawRad);
    g_autoTurnYawRad = WrapRad(g_autoTurnYawRad + diffAuto * (1.0f - expf(-dt * 3.5f)));

    // WorldScale = 95 UU/m at scaleFactor=1.0 (~3.8 m robot), 358 UU/m at scaleFactor=0.265 (~1.0 m figurine)
    float ws = ClampF(kFullSizeWorldScale / std::max(curScale, 0.15f), 65.0f, 560.0f);
    g_worldScale.store(ws, std::memory_order_relaxed);

    // Focus target height (tracks where TFOC's native camera aims vertically when Focus is ON)
    float targetZ = g_smoothMidZ;
    if (g_focusOn.load(std::memory_order_relaxed)) {
        targetZ = ClampF(rawPos[2], g_smoothMidZ - 140.0f, g_smoothMidZ + 140.0f);
    }
    g_smoothFocusZ += (targetZ - g_smoothFocusZ) * (1.0f - expf(-dt * 7.0f));

    // Orbit camera around g_smoothCenter: continuous distance scaling from 1.55 m (~1m miniature) to 3.25 m (1:1 full size)
    const bool focus = g_focusOn.load(std::memory_order_relaxed);
    float scaleT = ClampF((curScale - kFigurineScaleFactor) / (1.0f - kFigurineScaleFactor), 0.0f, 1.0f);
    float distM = 1.55f + (3.25f - 1.55f) * scaleT;
    if (focus && !isOverview) distM *= 0.62f;
    float distUU = distM * ws;

    float tgtH = g_userHeightM.load(std::memory_order_relaxed);
    g_smoothHeightM += (tgtH - g_smoothHeightM) * (1.0f - expf(-dt * 10.0f));
    float baseEyeZ = focus ? g_smoothFocusZ : g_smoothMidZ;
    float eyeZ = baseEyeZ + g_smoothHeightM * ws;

    float orbitAng = WrapRad(g_autoTurnYawRad + glideSwivelRad - g_userYawRad.load(std::memory_order_relaxed));
    outBase[0] = g_smoothCenter[0] + distUU * cosf(orbitAng);
    outBase[1] = g_smoothCenter[1] + distUU * sinf(orbitAng);
    outBase[2] = eyeZ;
    outBodyYaw = (float)((32768 + (int)(orbitAng * kUURad)) & 0xFFFF);
    outWorldScale = ws;

    // Store character's torso anchor in OpenXR localSpace so fixed-size UI stays dead-center on the robot
    float adx = pawnLoc[0] - g_smoothCenter[0];
    float ady = pawnLoc[1] - g_smoothCenter[1];
    g_anchorL[0].store((adx * (-sinf(orbitAng)) + ady * (-cosf(orbitAng))) / std::max(ws, 1.0f), std::memory_order_relaxed);
    g_anchorL[1].store((g_smoothMidZ - eyeZ) / std::max(ws, 1.0f), std::memory_order_relaxed);
    g_anchorL[2].store(-distM, std::memory_order_relaxed);
    return true;
}

void CustomCharDebugCmd(const char* args)
{
    if (!args || !*args || !_stricmp(args, "status")) {
        Log("customchar: active=%d overview=%d sel=%d uv=[%.2f..%.2f] tryOn1P=%d focus=%d fig=%d veh=%d scale=%.2f ws=%.1f yaw=%.1fdeg pawn=%08X",
            (int)CustomCharIsActive(), (int)CustomCharIsOverview(), CustomCharSelectedClass(),
            g_selU0.load(), g_selU1.load(), (int)CustomCharIsTryOn1P(),
            (int)CustomCharIsFocusOn(), (int)CustomCharIsFigurine(), (int)CustomCharTryOnInVehicle(),
            g_curScaleFactor.load(), CustomCharWorldScale(), g_userYawRad.load() * kRadToDeg,
            (unsigned)g_activePawn.load());
        return;
    }
    if (!_stricmp(args, "figurine"))  { CustomCharToggleFigurine(); return; }
    if (!_stricmp(args, "focus"))     { CustomCharToggleFocus(); return; }
    if (!_stricmp(args, "transform")) { CustomCharTriggerTransform(); return; }
    if (!_stricmp(args, "reset"))     { CustomCharResetView(); return; }
    if (!_strnicmp(args, "tryon", 5)) {
        const char* p = args + 5;
        while (*p == ' ') p++;
        if (*p == '0' || *p == '1') {
            g_tryOn1P.store(*p == '1', std::memory_order_release);
            Log("customchar: 1P Try-On forced -> %d", (int)(*p == '1'));
        } else {
            CustomCharToggleTryOn1P();
        }
        return;
    }
    if (!_strnicmp(args, "scale", 5)) {
        float v = (float)atof(args + 5);
        if (v >= kMinScaleFactor && v <= kMaxScaleFactor) {
            g_targetScaleFactor.store(v, std::memory_order_relaxed);
            Log("customchar: target scale -> %.2f", v);
        }
        return;
    }
    if (!_strnicmp(args, "yaw", 3)) {
        float deg = (float)atof(args + 3);
        g_userYawRad.store(WrapRad(deg * kDegToRad), std::memory_order_relaxed);
        Log("customchar: user yaw -> %.1f deg", deg);
        return;
    }
    if (!_stricmp(args, "force 1") || !_stricmp(args, "force 0")) {
        bool on = args[6] == '1';
        g_forceMovie.store(on, std::memory_order_release);
        Log("customchar: force movieActive -> %d", (int)on);
        return;
    }
    Log("customchar: usage: cc status|figurine|focus|transform|tryon [0|1]|scale <f>|yaw <deg>|reset|force 0|1");
}
