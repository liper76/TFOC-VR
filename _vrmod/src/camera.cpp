// VR camera. The player's own pawn in view: first person (like TWFC's main mode) - the eyes sit on the pawn (eye height
// up, a little forward along the VR body's yaw), the body is turned by the right stick (our own yaw, not the game's),
// the head pose (x WorldScale) on top; the weapon aims with the right controller. Any other view (cutscenes, scripted
// cameras): "head only" - the game camera keeps its position and yaw, the head turns and moves the view from there.
// Stereo is alternate-eye (AFR): every game frame is drawn for one eye; vr.cpp pairs the frames up.
//
// The aim. Per frame the engine (game thread) runs UpdateCamera -> FillCameraCache (here: the head view, drawn), then
//   exe+0x7E1530 SetLocationRotationFromPOV(const FTPOV&)  __thiscall, this = PlayerController + 0x10, ret 4: unless
//                exe+0x7560B0 says otherwise, PC.Location/Rotation = the POV's - called through a delegate right after
//                UpdateCamera with the camera cache. Hooked: it gets the aim POV (hand position, controller rotation),
//                so the pawn turns to and the weapons shoot along the controller.
//   exe+0x64F400 GetCameraViewPoint(FVector*, FRotator*)  __thiscall, this = camera + 0x10, ret 8: reads the cache.
//                Its callers are logged (render vs gameplay traces) - see LogViewPointCallers.
//
// Hook: exe+0x28CEA0 FillCameraCache(const FTPOV& NewPOV), __thiscall with this = camera + 0x10, ret 4 - called at
// the end of ACamera::UpdateCamera with the final view, which the engine then renders from (CameraCache.POV).
#include "common.h"
#include "customchar.h"
#include "net.h"
#include "bossmode.h"
#include "vrmath.h"
#include <atomic>
#include "MinHook.h"
#include <string.h>
#include <intrin.h>
#include <mutex>
#include <unordered_map>

bool ActorMoveTo(uintptr_t a, const float p[3]);                                     // pull.cpp
bool WorldLineClear(uintptr_t source, const float a[3], const float b[3], bool pawns); // pull.cpp
void ForEachActor(bool (*fn)(uintptr_t, void*), void*);                                // pull.cpp

static const uint32_t kFillCameraCacheRva = 0x28CEA0;
// Unreal units per metre: [VR] WorldScale, in vehicle form VehicleWorldScale (glided over ~0.3 s on a transform)
static float g_curScale;
#define kWorldScale (g_curScale > 0.0f ? g_curScale : g_cfg.worldScale)
static const uint32_t kSetFromPOVRva = 0x7E1530, kGetViewPointRva = 0x64F400, kPlayerViewPointRva = 0x3B04E0;
static const uint32_t kFindBestGrappleRva = 0x208C50; // UTnGrappler::FindBestGrappleTarget (default native impl)
static const uintptr_t kLineCheckRva = 0x5C7B0;      // UWorld::SingleLineCheck (pull.cpp calls it)
static const uint32_t kTargetingViewPointRet = 0x2B4FC5;   // GetCameraViewPoint returning to the targeting (exe+2B4F30)
#define g_eyeUp (g_cfg.eyeHeight)          // first-person eye base on the pawn ([VR] FirstPersonEyeHeight / Forward)
#define g_eyeForward (g_cfg.eyeForward)
#define kSmoothTurnDegPerSec (g_cfg.smoothTurnDegPerSec)
static struct {
    volatile bool ready;
    int pawn, viewTarget, location;   // Controller.Pawn, Camera.ViewTarget (FTViewTarget: Target first), Actor.Location
} g_fp;

typedef void(__fastcall* PFN_FillCameraCache)(void* self, void* edx, TPOV* pov);
static PFN_FillCameraCache g_origFill;

// Only a camera placed in a level (Map.TheWorld.PersistentLevel.TnCamera_N) is the gameplay camera; the main menu's
// camera (UI_FrontEnd_m..., or a transient one without a level) stays on the theater screen.
// The verdict is checked again every second even for the same address: a level's camera can take the freed menu
// camera's memory (or be asked about while still being set up), and a verdict cached by address alone kept a level
// on the theater screen in third person.
static volatile bool g_isFrontEndMap = false;
static volatile bool g_isLobbyOrCustomMap = false;
static volatile bool g_liveHangarActive = false;
static std::atomic<bool> g_l01BridgeLookAround{ false };
static std::atomic<DWORD> g_l01BridgeLookAroundUntil{ 0 };
static std::atomic<bool> g_l01ControlConfirm{ false };
static std::atomic<DWORD> g_l01VehUntil{ 0 };

bool CameraLiveMenuRoomActive() { return g_liveHangarActive; }
bool CameraIsLobbyOrCustomMap() { return g_isLobbyOrCustomMap; }
bool CameraIsMenuMap() { return g_isFrontEndMap || g_isLobbyOrCustomMap || g_liveHangarActive; }
bool CameraIsL01BridgeLookAround()
{
    return g_l01BridgeLookAround.load(std::memory_order_relaxed) ||
           ((int)(g_l01BridgeLookAroundUntil.load(std::memory_order_relaxed) - GetTickCount()) > 0);
}
bool CameraIsL01ControlConfirmContext()
{
    const DWORD vu = g_l01VehUntil.load(std::memory_order_relaxed);
    const bool vehGrace = vu != 0 && (int)(vu - GetTickCount()) > 0;
    return CameraIsL01BridgeLookAround() || vehGrace || g_l01ControlConfirm.load(std::memory_order_relaxed);
}

static bool IsMenuCamera(uintptr_t cam)
{
    static uintptr_t lastCam;
    static bool lastMenu;
    static DWORD checkedAt;
    DWORD now = GetTickCount();
    if (cam == lastCam && now - checkedAt < 1000) return lastMenu;
    checkedAt = now;
    char path[512] = "";
    ObjPath(cam, path, sizeof path);
    g_isFrontEndMap = !_strnicmp(path, "UI_FrontEnd", 11);
    g_isLobbyOrCustomMap = !_strnicmp(path, "UI_Lobby", 8) || !_strnicmp(path, "UI_CustomCharacter", 18);
    bool menu = g_isFrontEndMap || g_isLobbyOrCustomMap ||
                !strstr(path, ".PersistentLevel.");
    if (cam != lastCam || menu != lastMenu) Log("camera: %s camera %08X %s", menu ? "menu" : "game", (unsigned)cam, path);
    lastCam = cam;
    lastMenu = menu;
    return lastMenu;
}

static float ImmSmoothstep(float e0, float e1, float x);

static float ImmersiveDeadzoneScale(float rawDeg, float T)
{
    if (rawDeg <= 0.001f) return 0.0f;
    if (T <= 0.5f) return 1.0f;
    if (rawDeg <= T) return 0.0f;
    // Smooth excess-angle deadzone: zero tilt below T, ramps smoothly past T to reach 100% by 110 deg (flips).
    const float rampEnd = fmaxf(T + 35.0f, 110.0f);
    float u = ImmSmoothstep(T, rampEnd, rawDeg);
    float eff = (rawDeg - T) + T * u;
    return fminf(fmaxf(eff / rawDeg, 0.0f), 1.0f);
}

static inline Mat3 Mat3Tr(const Mat3& a)
{
    Mat3 r;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r.m[i][j] = a.m[j][i];
    return r;
}

static void ApplyHead(TPOV* pov, const VREyeView& eye, int yawOverride = -1, bool monoWipe = false)
{
    // KeepStickPitch=1 / ImmersiveHeadRot=1: keep the game camera's pitch (and roll in immersive mode) under the head's,
    // filtered by ImmersiveTiltAngle deadzone so minor cutscene camera sway stays level.
    const int baseYaw = yawOverride >= 0 ? (yawOverride & 0xFFFF) : pov->yaw;
    Mat3 bodyLevel = RotatorToMat(0, baseYaw, 0);
    const float rawPitchDeg = (float)(short)(uint16_t)pov->pitch * (360.0f / 65536.0f);
    int usePitch = g_cfg.keepStickPitch ? pov->pitch : 0;
    int useRoll  = 0;
    if (g_cfg.immersiveHeadRot) {
        const float dpu = 360.0f / 65536.0f;
        float pDeg = rawPitchDeg;
        float rDeg = (float)(short)(uint16_t)pov->roll * dpu;
        float mag = sqrtf(pDeg * pDeg + rDeg * rDeg);
        float sc = ImmersiveDeadzoneScale(mag, fminf(fmaxf(g_cfg.immersiveTiltAngle, 0.0f), 75.0f));
        usePitch = (int)(pDeg * sc / dpu);
        useRoll  = (int)(rDeg * sc / dpu);
    } else if (!g_cfg.keepStickPitch && rawPitchDeg > 10.0f) {
        const float dpu = 360.0f / 65536.0f;
        float cDeg = fminf((rawPitchDeg - 10.0f) * 0.45f, 18.0f);
        usePitch = (int)lroundf(cDeg / dpu);
        useRoll = 0;
    }
    Mat3 body = RotatorToMat(usePitch, baseYaw, useRoll);
    Mat3 view = Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
    MatToRotator(view, pov->pitch, pov->yaw, pov->roll);
    if (!monoWipe) {
        // Use a sane bounded world scale in 3P cutscenes (never the giant gameplay floorScale 450..933 uu/m).
        const float cutScale = fminf(g_cfg.worldScale > 10.0f ? g_cfg.worldScale : 200.0f, 260.0f);
        Vec3 headMid = XrToUE({ eye.headX, eye.headY, eye.headZ });
        Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
        Vec3 wHead = Mul(bodyLevel, Vec3{ headMid.x * cutScale, headMid.y * cutScale, headMid.z * cutScale });
        Vec3 wEye = Mul(body, Vec3{ (off.x - headMid.x) * cutScale, (off.y - headMid.y) * cutScale, (off.z - headMid.z) * cutScale });
        pov->x += wHead.x + wEye.x; pov->y += wHead.y + wEye.y; pov->z += wHead.z + wEye.z;
        // Compute upward-angle lift and floor clearance once on eye 0 so both eyes share identical Z-delta (0 stereo disparity).
        static float s_applyHeadZDelta = 0.0f;
        if (eye.eye == 0) {
            float zDelta = 0.0f;
            if (!g_cfg.keepStickPitch && rawPitchDeg > 10.0f) {
                float lift = fminf((rawPitchDeg - 10.0f) * 3.5f, 110.0f);
                float cu[3] = { pov->x, pov->y, pov->z }, cp[3] = { pov->x, pov->y, pov->z + lift + 40.0f }, ct = 1.0f;
                uintptr_t p = CameraPlayerPawn();
                if (p && WorldWallHit(p, cu, cp, &ct) && ct > 0.02f) {
                    lift = fminf(lift, fmaxf((cp[2] - cu[2]) * ct - 40.0f, 0.0f));
                }
                zDelta += lift;
            }
            if (uintptr_t p = CameraPlayerPawn()) {
                float zNow = pov->z + zDelta;
                float pa[3] = { pov->x, pov->y, zNow + 30.0f }, pb[3] = { pov->x, pov->y, zNow - 60.0f }, ft = 1.0f;
                if (WorldWallHit(p, pa, pb, &ft) && ft > 0.02f) {
                    float floorZ = pa[2] + (pb[2] - pa[2]) * ft;
                    const float minFloor = fmaxf((g_cfg.nearClip > 0.0f ? g_cfg.nearClip : 30.0f) + 15.0f, 45.0f);
                    if (zNow < floorZ + minFloor) zDelta += (floorZ + minFloor - zNow);
                }
            }
            s_applyHeadZDelta = zDelta;
        }
        pov->z += s_applyHeadZDelta;
    }
    pov->fov = eye.renderFovDeg;
}

static volatile DWORD g_gameplayTick;

bool CameraInGameplay() { return GetTickCount() - g_gameplayTick < 250; }

// Gamepad button prompts. The game shows keyboard/mouse prompts ("Use the Mouse to look around") while it takes the
// player for a keyboard user: PlayerController._IsControllerConnected (it stayed false although XInput user 0 is
// reported connected from the start), TnPlayerInput.PrefersGamepad (the profile option), PlayerInput.bUsingGamepad.
// The VR controllers are a gamepad, so the flags are kept set here, on the game thread, for the camera's owner.
// The profile option ("Active controls: keyboard/mouse") also decides the key bindings: TnPlayerInput builds Bindings
// from KbdBindings (and activates the keyboard control schemes) unless PrefersGamepad is set, and only rebuilds them
// when the option or the control mode changes - so after setting the flag the two native routines are called here:
//   exe+5CCD40 SetPrimaryControlMode(mode)  __thiscall, this = TnPlayerInput + 0x10: (de)activates the schemes of the
//              pad / keyboard modes by PrefersGamepad, rebuilds the bindings only when the mode changes
//   exe+7D9A20 RebuildBindings()            __thiscall, this = TnPlayerInput + 0x10: Bindings = defaults, minus the
//              keyboard keys, plus PadBindings (if PrefersGamepad), then the active schemes' edits
// The profile itself is never touched: the option stays as the player set it for normal play.
static const uint32_t kSetControlModeRva = 0x5CCD40, kRebuildBindingsRva = 0x7D9A20;
typedef void(__fastcall* PFN_SetControlMode)(void* self, void* edx, uint8_t mode);
typedef void(__fastcall* PFN_RebuildBindings)(void* self, void* edx);
static PFN_SetControlMode g_setControlMode;
static PFN_RebuildBindings g_rebuildBindings;
static struct {
    volatile bool ready;
    int pcOwner, playerInput, usingPad, prefersPad, connected, controlMode;
    uint32_t usingMask, prefersMask, connectedMask;
    uintptr_t tnPlayerInput;   // the class
} g_pad;

static DWORD WINAPI ResolvePadFields(LPVOID)
{
    for (int tries = 0; tries < 900; tries++, Sleep(200)) {
        auto& p = g_pad;
        p.tnPlayerInput = FindObject("TransGame.TnPlayerInput");
        p.pcOwner = PropOffset("Engine.Camera.PCOwner");
        p.playerInput = PropOffset("Engine.PlayerController.PlayerInput");
        p.usingPad = PropOffset("Engine.PlayerInput.bUsingGamepad", &p.usingMask);
        p.prefersPad = PropOffset("TransGame.TnPlayerInput.PrefersGamepad", &p.prefersMask);
        p.connected = PropOffset("Engine.PlayerController._IsControllerConnected", &p.connectedMask);
        p.controlMode = PropOffset("TransGame.TnPlayerInput.PrimaryControlMode");
        if (!p.tnPlayerInput || p.pcOwner <= 0 || p.playerInput <= 0 || p.usingPad <= 0 || !p.usingMask ||
            p.prefersPad <= 0 || !p.prefersMask || p.connected <= 0 || !p.connectedMask || p.controlMode <= 0)
            continue;
        g_fp.pawn = PropOffset("Engine.Controller.Pawn");
        g_fp.viewTarget = PropOffset("Engine.Camera.ViewTarget");
        g_fp.location = PropOffset("Engine.Actor.Location");
        if (g_fp.pawn >= 0 && g_fp.viewTarget >= 0 && g_fp.location >= 0) {
            g_fp.ready = true;
            Log("camera: first person - Controller.Pawn +%X, Camera.ViewTarget +%X, Actor.Location +%X", g_fp.pawn,
                g_fp.viewTarget, g_fp.location);
        } else {
            Log("camera: first-person fields not found (%d %d %d) - head only", g_fp.pawn, g_fp.viewTarget, g_fp.location);
        }
        Log("camera: gamepad prompts - PCOwner +%X, PlayerInput +%X, bUsingGamepad +%X/%X, PrefersGamepad +%X/%X, "
            "_IsControllerConnected +%X/%X", p.pcOwner, p.playerInput, p.usingPad, p.usingMask, p.prefersPad,
            p.prefersMask, p.connected, p.connectedMask);
        p.ready = true;
        return 0;
    }
    Log("camera: gamepad prompt fields not found");
    return 0;
}

static volatile uintptr_t g_playerInput;   // the local player's TnPlayerInput (last seen)

// debug "binds": the gamepad keys of the active bindings (Engine.Input.Bindings +6C: KeyBind {FName Name,
// FString Command, bits}, 0x14 bytes)
void CameraDumpBindings(bool all)
{
    uintptr_t pi = g_playerInput;
    if (!pi) { Log("binds: no player input yet"); return; }
    uintptr_t data = ReadU32(pi + 0x6C);
    int num = (int)ReadU32(pi + 0x70);
    Log("binds: %d bindings", num);
    for (int i = 0; data && i < num && i < 2000; i++) {
        uintptr_t e = data + i * 0x14;
        char name[128] = "";
        if (!FNameStr(ReadU32(e), name, sizeof name) || (!all && _strnicmp(name, "XboxTypeS", 9))) continue;
        const wchar_t* cmd = (const wchar_t*)(uintptr_t)ReadU32(e + 4);
        char text[256] = "";
        if (cmd && ReadU32(e + 8) > 0) WideCharToMultiByte(CP_UTF8, 0, cmd, -1, text, sizeof text, nullptr, nullptr);
        Log("binds: %s = %s", name, text);
    }
}

// The Scaleform UI (store, HUD hints, menus) picks pad or keyboard glyphs by asking
// HmDataStoreActionScriptBinding.ReadBoolValue("<OnlinePlayerData:ProfileData.PreferGamepad>"), i.e. the saved profile,
// not TnPlayerInput. The profile stays untouched: the native's Func pointer (UFunction +0x68) is wrapped so it answers
// true for that markup while VR runs. Called through ProcessEvent the parms are { FString markup; UBOOL ret; }, so the
// markup sits 0x0C before the result; anything else (a script call) is left alone.
typedef void(__fastcall* NativeFn)(void* self, void* edx, void* stack, void* result);
static NativeFn g_readBoolOrig;
static long g_readBoolForced;

static bool MarkupIsPreferGamepad(void* result)
{
    // (safe reads, no __try: dgVoodoo's vectored handler sees an access violation first - HANDOFF "Pitfall")
    uintptr_t s = (uintptr_t)result - 0x0C;
    bool ok = true;
    uintptr_t data = ReadU32(s, &ok);
    int num = ok ? (int)ReadU32(s + 4, &ok) : 0;
    int max = ok ? (int)ReadU32(s + 8, &ok) : 0;
    if (!ok || !data || num < 26 || num > 128 || max < num) return false;
    wchar_t buf[128];
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (void*)data, buf, num * sizeof(wchar_t), &got) || got != num * sizeof(wchar_t))
        return false;
    if (buf[num - 1] != 0) return false;
    return wcsstr(buf, L"ProfileData.PreferGamepad") != nullptr;
}

static void __fastcall ReadBoolHook(void* self, void* edx, void* stack, void* result)
{
    g_readBoolOrig(self, edx, stack, result);
    if (result && g_cfg.buttonHints && VRIsRunning() && MarkupIsPreferGamepad(result) && !*(uint32_t*)result) {
        *(uint32_t*)result = 1;
        if (InterlockedIncrement(&g_readBoolForced) <= 3) Log("hints: UI asked PreferGamepad -> pad glyphs");
    }
}

static void HookPreferGamepadRead()
{
    static int tries;
    if (g_readBoolOrig || tries >= 3) return;
    tries++;
    uintptr_t f = FindObject("HM_Engine.HmDataStoreActionScriptBinding.ReadBoolValue");
    if (!f) { Log("hints: ReadBoolValue not found"); return; }
    NativeFn* slot = (NativeFn*)(f + 0x68);
    uintptr_t fn = (uintptr_t)*slot;
    HMODULE exe = GetModuleHandleA(nullptr);
    MEMORY_BASIC_INFORMATION mbi;
    if (!fn || !VirtualQuery((void*)fn, &mbi, sizeof mbi) || mbi.AllocationBase != (void*)exe) {
        Log("hints: ReadBoolValue +0x68 = %08X is not game code, not hooked", (unsigned)fn);
        tries = 3;
        return;
    }
    g_readBoolOrig = (NativeFn)fn;
    *slot = ReadBoolHook;
    Log("hints: ReadBoolValue (%08X) hooked, native %08X", (unsigned)f, (unsigned)fn);
}

static int CountXboxBindings(uintptr_t pi)
{
    uintptr_t data = ReadU32(pi + 0x6C);
    int num = (int)ReadU32(pi + 0x70);
    if (!data || num <= 0) return 0;
    int count = 0;
    for (int i = 0; i < num && i < 2000; i++) {
        char name[32] = "";
        if (FNameStr(ReadU32(data + i * 0x14), name, sizeof name) && !_strnicmp(name, "XboxTypeS", 9)) count++;
    }
    return count;
}

static void CamSafeWriteU8(uintptr_t addr, uint8_t v)  { __try { *(volatile uint8_t*)addr  = v; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
static void CamSafeWriteU32(uintptr_t addr, uint32_t v){ __try { *(volatile uint32_t*)addr = v; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
static void CamSafeWriteI32(uintptr_t addr, int32_t v) { __try { *(volatile int32_t*)addr  = v; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
static void CamSafeWriteF(uintptr_t addr, float v)     { __try { *(volatile float*)addr    = v; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
static float g_comfortPitchDeg = 0.0f;
static bool  g_lowHeadLatched = false;
static uintptr_t g_proneLastPawn = 0;

static void PreferGamepad(uintptr_t cam)
{
    if (!g_cfg.vrEnabled || !VRIsRunning()) return;
    auto& p = g_pad;
    if (!p.ready) return;
    HookPreferGamepadRead();
    uintptr_t pc = ReadU32(cam + p.pcOwner);
    if (!pc || !IsLiveObject(pc)) return;
    uintptr_t pi = ReadU32(pc + p.playerInput);
    if (!pi || !IsLiveObject(pi) || ObjClass(pi) != p.tnPlayerInput) return;
    g_playerInput = pi;
    uint32_t usingVal = ReadU32(pi + p.usingPad);
    uint32_t prefersVal = ReadU32(pi + p.prefersPad);
    uint32_t connectedVal = ReadU32(pc + p.connected);
    bool flagsOk = (usingVal & p.usingMask) && (prefersVal & p.prefersMask) && (connectedVal & p.connectedMask);
    DWORD now = GetTickCount();
    static uintptr_t s_lastBindPi = 0, s_lastBindData = 0;
    static int s_lastBindNum = -1;
    static DWORD s_lastBindCheck = 0, s_lastRebuildAt = 0;
    if (pi != s_lastBindPi) { s_lastBindPi = pi; s_lastBindData = 0; s_lastBindNum = -1; s_lastBindCheck = 0; }
    bool missingPadBinds = false;
    if (!flagsOk || now - s_lastBindCheck >= 500u) {
        s_lastBindCheck = now;
        uintptr_t bData = ReadU32(pi + 0x6C);
        int bNum = (int)ReadU32(pi + 0x70);
        if (flagsOk && bData == s_lastBindData && bNum == s_lastBindNum && bNum >= 6) return;
        missingPadBinds = (CountXboxBindings(pi) < 6);
        if (!missingPadBinds) { s_lastBindData = bData; s_lastBindNum = bNum; }
        if (flagsOk && !missingPadBinds) return;
    } else {
        return;
    }
    if (!flagsOk) {
        static uintptr_t logged;
        if (logged != pi) {
            logged = pi;
            char path[256] = "";
            ObjPath(pi, path, sizeof path);
            Log("camera: gamepad prompts on for %s (were %s/%s/%s)", path, (usingVal & p.usingMask) ? "using" : "-",
                (prefersVal & p.prefersMask) ? "prefers" : "-", (connectedVal & p.connectedMask) ? "connected" : "-");
        }
    }
    bool rebuild = p.prefersMask && !(prefersVal & p.prefersMask);
    CamSafeWriteU32(pi + p.usingPad, usingVal | p.usingMask);
    CamSafeWriteU32(pi + p.prefersPad, prefersVal | p.prefersMask);
    CamSafeWriteU32(pc + p.connected, connectedVal | p.connectedMask);
    if ((rebuild || (missingPadBinds && now - s_lastRebuildAt >= 1000u)) &&
        g_setControlMode && g_rebuildBindings && p.controlMode > 0) {
        s_lastRebuildAt = now;
        uint8_t mode = 0xFF;
        if (ReadMem(pi + p.controlMode, &mode, 1) && mode < 16) {
            g_setControlMode((void*)(pi + 0x10), nullptr, mode);
            g_rebuildBindings((void*)(pi + 0x10), nullptr);
            Log("camera: pad bindings %s (control mode %u, xbox=%d)",
                rebuild ? "built" : "rebuilt", mode, CountXboxBindings(pi));
        }
    }
}

// ---- first person ----
static float g_turnInput;             // right stick x, from the XInput proxy
static float g_bodyYaw;               // our own body yaw (rotator units)
static float g_sceneUserTurn;         // the player's own stick turns in scenes, summed (UU; SceneLook takes them off the view's)
static bool g_bodyInit;
static Vec3 g_vehRef;                 // VehicleHeadLeash: the head's flat room offset taken off the vehicle's seat (body axes, m)
static struct { float rel[3]; DWORD tick; } g_seatPoint;   // VehicleSeatOnMesh: the seat from the pawn (world, uu)
static Vec3 g_seatShiftLast;          // ... its last move with the vehicle (world, uu)
static float g_seatShiftW;            // ... glided in / out (0..1)
bool CameraVehicleSeatNow(float rel[3])
{
    if (GetTickCount() - g_seatPoint.tick > 250) return false;
    memcpy(rel, g_seatPoint.rel, sizeof g_seatPoint.rel);
    return true;
}
static float g_turnDt;                // time since the body was last turned (it turns on left-eye frames)
static LARGE_INTEGER g_lastFrame;
static float g_headDrop;              // the head below its start height (Unreal units), first person
static float g_pawnCollHeight = 0.0f; // live CylinderComponent.CollisionHeight of the current player pawn (uu)
static volatile DWORD g_fpTick;       // last first-person view
static TPOV g_aimPov;                 // the aim for this frame (game thread)
volatile float g_turretStickX, g_turretStickY;   // a mounted turret: the look stick computed from the aim (vr.cpp)
static SRWLOCK g_povLock = SRWLOCK_INIT;
static TPOV g_headPov;                // the view drawn this frame
static TPOV g_pairPov[2];             // stereo pair: both eyes' views for this tick's double drawing
static volatile bool g_pairReady;     // a pair was located this tick (the viewport draw takes it)
static bool g_held;                   // a menu paused the game: the frozen world drawn in stereo (HookViewportDraw)
static DWORD g_lastPairTick;          // the last pair the camera update made, and whether it was the first-person view
static bool g_lastPairFirst;
static volatile int g_singleEye = -1;   // AFR: the eye of this frame (the viewport draw and the HUD split need it)
static volatile bool g_drawPovOn;     // the viewport drawing under way: the render's view point is g_drawPov
static TPOV g_drawPov;

static std::atomic<float> g_effNearClip{ 28.0f };
bool CameraGetDrawPov(float pos[3], int rot[3], float& fov, float& nearClip)
{
    AcquireSRWLockShared(&g_povLock);
    const TPOV p = g_drawPovOn ? g_drawPov : g_headPov;
    ReleaseSRWLockShared(&g_povLock);
    if (!isfinite(p.x) || !isfinite(p.y) || !isfinite(p.z) || p.fov < 10.0f) return false;
    pos[0] = p.x; pos[1] = p.y; pos[2] = p.z;
    rot[0] = p.pitch; rot[1] = p.yaw; rot[2] = p.roll;
    fov = p.fov;
    nearClip = g_cfg.vrEnabled ? g_effNearClip.load(std::memory_order_relaxed) : 100.0f;
    return true;
}
float CameraDrawRollDegrees()
{
    AcquireSRWLockShared(&g_povLock);
    const int roll = g_drawPovOn ? g_drawPov.roll : g_headPov.roll;
    ReleaseSRWLockShared(&g_povLock);
    return (short)(uint16_t)roll * (360.0f / 65536.0f);
}
static int g_debugPairSame;           // debug "pairsame 1": both drawings get the left eye's view
void CameraDebugPairSame(int on) { g_debugPairSame = on; Log("camera: pairsame %d", on); }
volatile int g_dbgVrik3P = 0;         // debug "vrik3p <0|1|2>": external 3rd-person orbit camera with 1st-person VRIK live
static void* g_pairCam;               // the camera (FillCameraCache's this) of the pair: its cache is the view drawn
static long g_drawPovCalls;           // debug: view point substitutions in the drawing under way
static bool g_pairDraw;             // FViewport::Draw is hooked: both eyes per tick
static volatile bool g_aimValid;
static uintptr_t g_aimPC;
static volatile float g_moveYawDelta;
static std::atomic<DWORD> g_dashBtnAt{ 0 };
static std::atomic<uint32_t> g_dashEdgeGen{ 0 };
static std::atomic<int> g_dashMoveYaw{ 0 };
static std::atomic<bool> g_dashMoveYawActive{ false };
static std::atomic<bool> g_jumpPadFlight{ false };
void CameraNotifyDashButton(bool pressed)
{
    static bool s_prevPressed = false;
    const bool rising = pressed && !s_prevPressed;
    s_prevPressed = pressed;
    if (rising && CameraOwnsTurning() && WeaponsRobotForm() && !WeaponsVehicleForm() &&
        !CameraSceneOn() && !CameraCinematic() && !LeverInteractionActive()) {
        DWORD now = GetTickCount();
        g_dashBtnAt.store(now ? now : 1, std::memory_order_relaxed);
        g_dashEdgeGen.fetch_add(1, std::memory_order_relaxed);
    }
}
static volatile uintptr_t g_playerPawn;  // the controller's pawn, any view
static volatile DWORD g_playerPawnTick;
static Vec3 g_headCal = { 0, 0, 0 };    // the eyes relative to the head bone, in the pawn's yaw frame (calibrated in play)
static bool g_headCalValid;
static bool g_scene;                   // a scripted view, seen from the robot's head
static bool g_sceneAlign;              // just entered: line the head's forward up with the game's camera
static int g_sceneYawOff;              // the scene's body yaw - the pawn's (a lying robot's yaw means nothing)
static int g_sceneFrames;
static volatile bool g_scripted3PCutscene = false;
static volatile bool g_turretGlideOutside = false;
static Vec3 g_lastEyeMidWorld = {};
static bool g_lastEyeMidValid = false;
static Vec3 g_pauseBase = {};
static float g_pauseYaw = 0.0f;
static bool g_hasPauseAnchor = false;
static Vec3 g_rawHandVelBodyM[2] = {};
static Vec3 g_rawHandAngVelBody[2] = {};
static bool g_rawHandVelValid[2] = {};
static DWORD g_rawHandVelTick[2] = {};
volatile DWORD g_fakeSceneUntil;       // debug `fakescene <s>`: treat the player's own view as a scripted one
// debug `fakeleverscene <lever s> <view s> <actor> [actor2]`: a by-hand lever's pull (the game's camera on <actor>),
// then the scene it sets off (<actor>, from its half <actor2>), then the pawn's view again
volatile DWORD g_fakeLeverUntil, g_fakeLeverViewUntil, g_fakeLeverCutAt;
volatile uintptr_t g_fakeLeverCam, g_fakeLeverCam2;
volatile DWORD g_frameLogUntil;         // debug `framelog <s>`: the pawn and the view every frame
volatile LONG g_dbgStallMs;             // debug `stall <ms>`: the game thread sleeps once (a hitch, for physics tests)
volatile DWORD g_posLogUntil;          // debug `poslog <s>`: log the pawn, body, head and aim yaw
volatile DWORD g_drawLogUntil;         // debug `drawlog <s>`: the eyes, the robot and its hands at the draw (body.cpp)
static volatile LONG g_faceYaw = -1;   // debug `face`: the body turns to this yaw (rotator units) on the next frame
void CameraFaceYaw(int yaw) { g_faceYaw = yaw & 0xFFFF; }
float CameraBodyYawDeg() { return g_bodyYaw * 360.0f / 65536.0f; }
bool CameraSceneOn() { return g_scene; }
static std::atomic<bool> g_sceneShoot{ false };
bool CameraSceneShooting() { return g_sceneShoot.load(std::memory_order_relaxed); }
static std::atomic<bool> g_sceneHands{ false };
bool CameraSceneHandsOn() { return g_sceneHands.load(std::memory_order_relaxed); }
static std::atomic<bool> g_sceneFreeWalk{ false };
bool CameraSceneFreeWalk() { return g_sceneFreeWalk.load(std::memory_order_relaxed); }

namespace {
struct ScenePropBool {
    const char* name;
    int off = -2;
    uint32_t mask = 0;
    DWORD triedAt = 0;
    bool get(uintptr_t obj, bool fallback) {
        if (!obj || !IsLiveObject(obj)) return fallback;
        if (off < 0 && (off == -2 || GetTickCount() - triedAt > 1000)) {
            triedAt = GetTickCount();
            off = PropOffset(name, &mask);
            if (off < 0 || !mask) off = -1;
        }
        if (off < 0) return fallback;
        bool ok = false;
        uint32_t v = ReadU32(obj + off, &ok);
        return ok ? ((v & mask) != 0) : fallback;
    }
};
}
static bool ScenePcIgnoreByte(uintptr_t pc, const char* pcProp, const char* ctrlProp, int& off, DWORD& triedAt)
{
    if (!pc || !IsLiveObject(pc)) return false;
    if (off < 0 && (off == -2 || GetTickCount() - triedAt > 1000)) {
        triedAt = GetTickCount();
        off = PropOffset(pcProp);
        if (off < 0) off = PropOffset(ctrlProp);
        if (off < 0) off = -1;
    }
    if (off < 0) return false;
    uint8_t val = 0;
    return ReadMem(pc + off, &val, 1) && val != 0;
}
static bool ScenePcIgnoreMoveInput(uintptr_t pc)
{
    static int off = -2; static DWORD triedAt = 0;
    return ScenePcIgnoreByte(pc, "Engine.PlayerController.bIgnoreMoveInput", "Engine.Controller.bIgnoreMoveInput", off, triedAt);
}
static bool ScenePcIgnoreLookInput(uintptr_t pc)
{
    static int off = -2; static DWORD triedAt = 0;
    return ScenePcIgnoreByte(pc, "Engine.PlayerController.bIgnoreLookInput", "Engine.Controller.bIgnoreLookInput", off, triedAt);
}
static bool ScenePawnHealthAlive(uintptr_t pawn)
{
    static int off = -2; static DWORD triedAt = 0;
    if (!pawn || !IsLiveObject(pawn)) return true;
    if (off < 0 && (off == -2 || GetTickCount() - triedAt > 1000)) {
        triedAt = GetTickCount();
        off = PropOffset("Engine.Pawn.health");
        if (off < 0) off = -1;
    }
    if (off < 0) return true;
    float hp = 1.0f;
    return ReadMem(pawn + off, &hp, 4) ? (hp > 0.0f) : true;
}
static bool ScenePawnIsDowned(uintptr_t pawn)
{
    static ScenePropBool p{ "TransGame.TnPawn._IsDowned" };
    return p.get(pawn, false);
}
static bool ScenePawnCanFight(uintptr_t pc, uintptr_t pawn, bool& outShootAllowed, bool& outMeleeAllowed)
{
    static ScenePropBool pShoot{ "TransGame.TnPawn._ShootingEnabled" };
    static ScenePropBool pMelee{ "TransGame.TnPawn._MeleeEnabled" };
    static ScenePropBool pPcFire{ "TransGame.TnPlayerController.IsAllowedToFire" };
    outShootAllowed = pShoot.get(pawn, true) && pPcFire.get(pc, true);
    outMeleeAllowed = pMelee.get(pawn, true);
    return outShootAllowed;
}
static std::atomic<bool> g_cutAllowsQTE{ false };
static std::atomic<bool> g_leverViewActive{ false };
static std::atomic<bool> g_cutMoveLockActive{ false };
static std::atomic<DWORD> g_cutMoveLockUntil{ 0 };
bool CameraInCutscene() { return g_scene || (CameraCinematic() && !g_leverViewActive.load(std::memory_order_relaxed) && !CameraGrappleActive()) || CameraSpecialMove() || g_scripted3PCutscene; }
bool CameraLeverViewActive() { return g_leverViewActive.load(std::memory_order_relaxed); }
bool CameraCutsceneAllowsQTE() { return CameraInCutscene() && !MovieAnyPlaying() && g_cutAllowsQTE.load(std::memory_order_relaxed); }
bool CameraCutsceneMoveLocked()
{
    if (!CameraInGameplay() || UIMenuCapturesInput()) return false;
    if (g_cutMoveLockActive.load(std::memory_order_relaxed)) return true;
    DWORD until = g_cutMoveLockUntil.load(std::memory_order_relaxed);
    return until != 0 && (int)(until - GetTickCount()) > 0;
}
bool CameraTurretGlideOutside() { return g_turretGlideOutside && GetTickCount() - g_fpTick < 250; }
// A first-person scene: the game's own camera (HookSetFromPOV gives it to the PC, not the head's view - item 15)
static TPOV g_sceneGamePov;
static uintptr_t g_scenePC;
static DWORD g_sceneGameTick;
static bool g_special;                 // a special move plays (FirstPerson)
static bool g_specialExec;             // assassination/execution special move (head-follow yaw/pitch/eye/lock)
static std::mutex g_grappleMutex;
static uintptr_t g_grappleMove;
static DWORD g_grappleTick;
static float g_grappleLocal[3];
static bool g_grappleIsLedge;
static bool g_grappleIsPull;

bool CameraGrappleTarget(float local[3], uintptr_t& move)
{
    std::lock_guard<std::mutex> lock(g_grappleMutex);
    if (!g_grappleMove || !g_grappleIsPull || GetTickCount() - g_grappleTick > 250) return false;
    move = g_grappleMove;
    memcpy(local, g_grappleLocal, sizeof g_grappleLocal);
    return true;
}

bool CameraGrappleTargetEx(float local[3], uintptr_t& move, bool& isLedge, bool& isPull)
{
    std::lock_guard<std::mutex> lock(g_grappleMutex);
    if (!g_grappleMove || GetTickCount() - g_grappleTick > 250) return false;
    move = g_grappleMove;
    isLedge = g_grappleIsLedge;
    isPull = g_grappleIsPull;
    memcpy(local, g_grappleLocal, sizeof g_grappleLocal);
    return true;
}
bool CameraSpecialMove() { return g_special && GetTickCount() - g_fpTick < 250; }
static Vec3 CAdd(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static Vec3 CSub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static Vec3 CScl(Vec3 a, float k) { return { a.x * k, a.y * k, a.z * k }; }
static float g_baseFwd, g_baseUp;      // the eye base on the pawn, gliding when it changes (transforming)
static float g_baseSide;               // ... and aside (a vehicle's own seat / chase camera set by hand)
static bool g_baseInit, g_chaseValid;
static Vec3 g_base, g_basePawn;        // the eye base (world) of this pair, and the pawn location it was made at
static volatile float g_vehicleSteer;  // vehicle form: right stick x that turns the vehicle towards the aim
static volatile DWORD g_vehicleTick;

void CameraSetTurnInput(float x) { g_turnInput = x; }
// A scripted view that looks around with the right stick ("look at the light"): the stick is driven so that the game's
// camera turns to where the head looks (the view itself is the head's). A camera that does not follow is left alone.
static volatile float g_sceneStick[2];
static volatile DWORD g_sceneStickTick;
bool CameraSceneStick(float& x, float& y)
{
    if (GetTickCount() - g_sceneStickTick > 250) return false;
    x = g_sceneStick[0]; y = g_sceneStick[1];
    return true;
}
bool CameraOwnsTurning() { return GetTickCount() - g_fpTick < 250; }
float CameraMoveYawDelta() { return CameraOwnsTurning() ? g_moveYawDelta : 0.0f; }
static volatile uintptr_t g_curCam;
uintptr_t CameraCurrentActor()
{
    uintptr_t c = g_curCam;
    return (c && IsLiveObject(c)) ? c : 0;
}
static volatile uintptr_t g_menuPC = 0;
static volatile uintptr_t g_lastSeenCam = 0;

uintptr_t CameraPlayerController()
{
    uintptr_t pc = g_aimPC;
    if (pc && IsLiveObject(pc)) return pc;
    uintptr_t mpc = g_menuPC;
    return (mpc && IsLiveObject(mpc)) ? mpc : 0;
}
// the game's cinematic mode (a Matinee scene: PlayerController.bCinematicMode) - the scenes the game's B
// (SkipMatinee) skips; not the levers' scripted views
static DWORD g_cineOnTick;   // cinematic mode came on then (the scene skip picks the scene started with it)
bool CameraCinematic()
{
    static int off = -2;
    static uint32_t mask;
    static DWORD s_triedAt;
    // (asked from the input loop at the title, before the engine's object scan: a failed lookup there stuck at -1 for
    // the whole run - cinematic mode never seen, the special moves' arms (Grimlock's door) fought by the VR hands)
    if (off < 0 && (off == -2 || GetTickCount() - s_triedAt > 1000)) {
        s_triedAt = GetTickCount();
        const bool first = off == -2;
        off = PropOffset("Engine.PlayerController.bCinematicMode", &mask);
        if (off < 0 || !mask) off = -1;
        if (first || off >= 0) Log("camera: PlayerController.bCinematicMode +%X/%X", off, mask);
    }
    uintptr_t pc = CameraPlayerController();
    if (off < 0 || !pc) return false;
    bool on = (ReadU32(pc + off) & mask) != 0;
    static bool was;
    if (on != was) { was = on; if (on) g_cineOnTick = GetTickCount(); Log("camera: cinematic mode %s", on ? "on" : "off"); }
    return on;
}
uintptr_t CameraPlayerPawn()
{
    uintptr_t p = (GetTickCount() - g_playerPawnTick < 500) ? g_playerPawn : 0;
    return (p && IsLiveObject(p)) ? p : 0;
}
float CameraVehicleSteer() { return GetTickCount() - g_vehicleTick < 250 ? g_vehicleSteer : 0.0f; }
int CameraBodyYaw() { return (int)g_bodyYaw; }
void CameraSetEyes(float up, float forward)
{
    g_eyeUp = up;
    g_eyeForward = forward;
    Log("camera: first-person eyes %.0f up, %.0f forward", up, forward);
}

static bool ReadVec(uintptr_t a, float v[3])
{
    bool ok = true;
    for (int i = 0; i < 3 && ok; i++) { uint32_t u = ReadU32(a + i * 4, &ok); memcpy(&v[i], &u, 4); }
    return ok;
}

static float PawnLiveAccelRate(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return -1.0f;
    static int s_accOff = -2;
    if (s_accOff == -2) s_accOff = PropOffset("Engine.Pawn.AccelRate");
    if (s_accOff <= 0) return -1.0f;
    bool ok = false;
    uint32_t u = ReadU32(pawn + s_accOff, &ok);
    if (!ok) return -1.0f;
    float v = 0.0f;
    memcpy(&v, &u, 4);
    return isfinite(v) ? v : -1.0f;
}

static volatile uintptr_t g_fpPawn;

// Half-Life: Alyx style physical hands against walls & world geometry:
// Each hand has a persistent 3D swept-box collider (MoveAndSlide via WorldWallSweep) so hands stop cleanly ON surfaces
// and slide naturally along walls, consoles, doors, and corners instead of retracting straight toward the player's face.
// Also exports surface normal + press depth (CameraHandWallContact) so body.cpp conforms the palm & splays fingers flat!
bool WorldWallHit(uintptr_t source, const float a[3], const float b[3], float* t, uintptr_t* actor);   // pull.cpp
bool PullIsPawnAttachedOrHeld(uintptr_t actor, uintptr_t pawn);   // pull.cpp
bool BodyIsBruticus();   // body.cpp
static Vec3 g_wallPush[2];        // how far the hand was moved out of the world (uu, world)
static int g_wallDbg;             // debug "walldbg 1"
void CameraWallDebug(int on) { g_wallDbg = on; Log("debug: walldbg %d", on); }

static struct PhysHandState {
    bool valid;
    uintptr_t pawn;
    Vec3 pos;             // persistent solved world position (uu)
    Vec3 pushOff;         // smoothed controller-relative wall separation (cur - target, strictly {0,0,0} in free air!)
    Vec3 wallN;           // smoothed outward contact surface normal (world, unit)
    float pressM;         // how deeply real hand presses into wall (metres, decays smoothly on liftoff)
    bool touching;
    uintptr_t hitActor;
    Vec3 lastSlideAt;
    DWORD lastTick;
    DWORD lastSlideTick;
    DWORD lastImpactTick;
    DWORD touchHoldUntil;
    Vec3 deflectDir;      // smoothed deflected forward direction for held 3D weapons (world, unit)
    float deflectAmt;     // 0..1 blend toward deflectDir
} g_physHand[2];
static Mat3 g_wallDeflectDelta = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static bool g_wallAimDeflected = false;

static float CDot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static Vec3 CCross(Vec3 a, Vec3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static float CLen(Vec3 a) { return sqrtf(CDot(a, a)); }
static Vec3 CNrm(Vec3 a) { float l = CLen(a); return l > 1e-6f ? CScl(a, 1.0f / l) : Vec3{ 1, 0, 0 }; }
static Mat3 CTr(const Mat3& a) { Mat3 r; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) r.m[i][j] = a.m[j][i]; return r; }

static Mat3 RotateVec(const Mat3& R, Vec3 axisUnit, float ang)
{
    const float c = cosf(ang), s = sinf(ang), ic = 1.0f - c;
    auto rotV = [&](Vec3 v) -> Vec3 {
        Vec3 kxv = CCross(axisUnit, v);
        float kdv = CDot(axisUnit, v);
        return CAdd(CScl(v, c), CAdd(CScl(kxv, s), CScl(axisUnit, kdv * ic)));
    };
    Vec3 x = CNrm(rotV(R.col(0)));
    Vec3 y0 = rotV(R.col(1));
    Vec3 y = CNrm(CSub(y0, CScl(x, CDot(y0, x))));
    Vec3 z = CCross(x, y);
    Mat3 out;
    out.m[0][0] = x.x; out.m[1][0] = x.y; out.m[2][0] = x.z;
    out.m[0][1] = y.x; out.m[1][1] = y.y; out.m[2][1] = y.z;
    out.m[0][2] = z.x; out.m[1][2] = z.y; out.m[2][2] = z.z;
    return out;
}

static Mat3 RotateBasisToward(const Mat3& R, Vec3 wantFwdUnit, float alpha)
{
    if (alpha <= 1e-4f) return R;
    Vec3 cur = CNrm(R.col(0));
    Vec3 dst = CNrm(wantFwdUnit);
    float d = fminf(fmaxf(CDot(cur, dst), -1.0f), 1.0f);
    float ang = acosf(d) * fminf(fmaxf(alpha, 0.0f), 1.0f);
    if (ang <= 1e-4f) return R;
    Vec3 k = CCross(cur, dst);
    float kl = CLen(k);
    if (kl < 1e-4f) {
        Vec3 hint = fabsf(cur.z) < 0.85f ? Vec3{ 0, 0, 1 } : Vec3{ 0, 1, 0 };
        k = CCross(cur, hint);
        kl = CLen(k);
        if (kl < 1e-4f) return R;
    }
    return RotateVec(R, CScl(k, 1.0f / kl), ang);
}

static Mat3 RotateAxisToward(const Mat3& R, Vec3 curAxisUnit, Vec3 wantAxisUnit, float alpha)
{
    if (alpha <= 1e-4f) return R;
    Vec3 cur = CNrm(curAxisUnit);
    Vec3 dst = CNrm(wantAxisUnit);
    float d = fminf(fmaxf(CDot(cur, dst), -1.0f), 1.0f);
    float ang = acosf(d) * fminf(fmaxf(alpha, 0.0f), 1.0f);
    if (ang <= 1e-4f) return R;
    Vec3 k = CCross(cur, dst);
    float kl = CLen(k);
    if (kl < 1e-4f) {
        Vec3 hint = fabsf(cur.z) < 0.85f ? Vec3{ 0, 0, 1 } : Vec3{ 0, 1, 0 };
        k = CCross(cur, hint);
        kl = CLen(k);
        if (kl < 1e-4f) return R;
    }
    return RotateVec(R, CScl(k, 1.0f / kl), ang);
}

static bool IsDestructibleWallActor(uintptr_t actor)
{
    if (!actor) return false;
    uintptr_t cls = ObjClass(actor);
    if (!cls) return false;
    static std::unordered_map<uintptr_t, bool> s_cache;
    auto it = s_cache.find(cls);
    if (it != s_cache.end()) return it->second;
    if (s_cache.size() > 4096) s_cache.clear();
    char cn[96] = {};
    bool ok = ObjName(cls, cn, sizeof cn) && (strstr(cn, "Destructible") != nullptr || strstr(cn, "Fractured") != nullptr);
    s_cache[cls] = ok;
    return ok;
}

static bool IsMovablePropActor(uintptr_t actor)
{
    if (!actor) return false;
    uintptr_t cls = ObjClass(actor);
    if (!cls) return false;
    static std::unordered_map<uintptr_t, bool> s_cache;
    auto it = s_cache.find(cls);
    if (it != s_cache.end()) return it->second;
    if (s_cache.size() > 4096) s_cache.clear();
    char cn[96] = {};
    bool ok = ObjName(cls, cn, sizeof cn) &&
              (strstr(cn, "KActor") != nullptr || strstr(cn, "SpawnedChunk") != nullptr ||
               strstr(cn, "FracturedStaticMeshPart") != nullptr || strstr(cn, "Pickup") != nullptr ||
               strstr(cn, "TnThrowable") != nullptr || strstr(cn, "RigidBody") != nullptr || strstr(cn, "RB_") != nullptr);
    s_cache[cls] = ok;
    return ok;
}

static bool IsPawnActor(uintptr_t actor)
{
    if (!actor || !IsLiveObject(actor)) return false;
    uintptr_t cls = ObjClass(actor);
    if (!cls) return false;
    static uintptr_t s_pawnCls = 0;
    if (!s_pawnCls && ObjCount() > 0) s_pawnCls = FindObject("Engine.Pawn");
    if (s_pawnCls && IsA(actor, s_pawnCls)) return true;
    char cn[96] = {};
    return ObjName(cls, cn, sizeof cn) && strstr(cn, "Pawn") != nullptr;
}

static void ResetPhysHand(int h)
{
    if (h < 0 || h > 1) return;
    g_physHand[h].valid = false;
    g_physHand[h].touching = false;
    g_physHand[h].pressM = 0.0f;
    g_physHand[h].deflectAmt = 0.0f;
    g_physHand[h].deflectDir = { 1, 0, 0 };
}

static struct SelfBodyState {
    bool  valid;
    uintptr_t pawn;
    Vec3  off[2];               // smoothed world separation applied to each hand (uu)
    Vec3  wallN[2];             // outward surface normal for palm conformation
    float pressM[2];            // surface press depth (m) for palm flattening & finger splay
    bool  touching[2];
    Vec3  prevRaw[2];           // previous frame raw hand world position (for closing speed)
    bool  hasPrevRaw[2];
    const char* kind[2];        // last contact target ("none","chest","head","hand","forearm","gun")
    DWORD torsoImpactTick[2];
    DWORD forearmImpactTick[2];
    DWORD handImpactTick;
    DWORD gunImpactTick;
    DWORD lastTick;
} g_selfCol;

static float g_stickCrouchM = 0.0f;

static void ResetSelfBody()
{
    g_selfCol.valid = false;
    for (int h = 0; h < 2; h++) {
        g_selfCol.off[h] = {};
        g_selfCol.wallN[h] = { 0, 0, 1 };
        g_selfCol.pressM[h] = 0.0f;
        g_selfCol.touching[h] = false;
        g_selfCol.hasPrevRaw[h] = false;
        g_selfCol.kind[h] = "none";
    }
}

bool CameraHandWallContact(int hand, float normalWorld[3], float& pressDepthM)
{
    if (hand < 0 || hand > 1) return false;
    const DWORD now = GetTickCount();
    const PhysHandState& st = g_physHand[hand];
    if (st.valid && st.pressM > 0.004f && now - st.lastTick <= 250) {
        normalWorld[0] = st.wallN.x; normalWorld[1] = st.wallN.y; normalWorld[2] = st.wallN.z;
        pressDepthM = st.pressM;
        return true;
    }
    if (g_selfCol.valid && g_selfCol.pressM[hand] > 0.004f && now - g_selfCol.lastTick <= 250) {
        normalWorld[0] = g_selfCol.wallN[hand].x;
        normalWorld[1] = g_selfCol.wallN[hand].y;
        normalWorld[2] = g_selfCol.wallN[hand].z;
        pressDepthM = g_selfCol.pressM[hand];
        return true;
    }
    return false;
}

// ---- Boneworks / Bonelab Physical Robot Locomotion State (shared between FirstPerson, UpdatePhysLocomotion & body.cpp) ----
static std::atomic<float> g_plLegTuck01{ 0.0f };
static std::atomic<float> g_plLandDipUU{ 0.0f };
static std::atomic<float> g_plCylCenterDeltaUU{ 0.0f };
static std::atomic<bool>  g_plClimbing{ false };

struct PhysClimbHand {
    bool  grabbed = false;
    bool  isTop = false;
    Vec3  anchorW = {};
    Vec3  anchorN = { 0, 0, 1 };
    DWORD grabbedAt = 0;
    DWORD releasedAt = 0;
};

static struct PhysLocState {
    PhysClimbHand hand[2];
    Vec3  wantHandW[2] = {};
    bool  wantHandValid[2] = {};
    Vec3  climbVel = {};
    bool  climbWas = false;
    bool  climbPhysActive = false;
    uintptr_t lastRbComp = 0;
    float lastRbR = 0.0f;
    float lastRbH = 0.0f;
    float crouchFrac01 = 0.0f;
    float crouchDropUU = 0.0f;
    float peakCrouchRecent = 0.0f;
    DWORD peakCrouchAt = 0;
    float peakFallSpeed = 0.0f;
    float landDip = 0.0f;
    float landVel = 0.0f;
    float legTuck = 0.0f;
    float cylDelta = 0.0f;
    uint8_t prevPhys = 1;
    uintptr_t pawn = 0;
    uintptr_t pawnCls = 0;
    uint32_t pawnNameIdx = 0, pawnNameNum = 0;
    float origGroundSpeed = 0.0f;
    float origAccelRate = 0.0f;
    float origJumpZ = 0.0f;
    float curCylR = 18.0f;
    float curCylH = 0.0f;
    float savedCylH = 0.0f;
    bool  cylResizing = false;
    float standFloorOff = 0.0f;
    float airCylLift = 0.0f;
    Vec3  jumpTakeoffVelXY = {};
    bool  jumpMomentumActive = false;
    float prevPhysHeadZ = 0.0f;
    float physHeadVelZ = 0.0f;
    float prevVelZ = 0.0f;
    float pushUpTuck = 0.0f;   // bare-hand push-up vault leg tuck (drives Section B telescopic capsule!)
    bool  pushUpPhysActive = false;   // true while bare-hand push-up holds PHYS_Flying weight support
    Vec3  pushUpLastSup = {};
    DWORD lastTick = 0;
    LARGE_INTEGER lastQpc = {};
    LARGE_INTEGER qpcFreq = {};
    DWORD footHapticAt = 0;
    int   footSide = 0;
    float meshTransZApplied = 0.0f;
    // Debug verification overrides (`physloc ...`)
    float dbgSprint01 = -1.0f;
    float dbgTuck01 = -1.0f;
    float dbgCrouchFrac = -1.0f;
    float dbgLandImpulse = 0.0f;
    int   dbgClimbTest = 0;   // 1 = trigger synthetic ledge grab/mantle probe on next tick
} g_pl;

static std::atomic<bool> g_plClimbHand[2]{ false, false };
static std::atomic<DWORD> g_plLastLandTick{ 0 };
static bool g_anyGrappleActive = false;
static bool g_grappleAirborne = false;
bool CameraPhysLandRecent(DWORD maxAgeMs)
{
    DWORD t = g_plLastLandTick.load(std::memory_order_relaxed);
    return t != 0 && (GetTickCount() - t) <= maxAgeMs;
}
bool CameraGrappleActive()
{
    if (g_anyGrappleActive) return true;
    return g_grappleMove != 0 && (GetTickCount() - g_grappleTick < 400);
}
bool CameraGrappleAirborne() { return g_grappleAirborne; }
float CameraLegTuck01() { return g_plLegTuck01.load(std::memory_order_relaxed); }
float CameraLandDipUU() { return g_plLandDipUU.load(std::memory_order_relaxed); }
float CameraCylCenterDeltaUU() { return g_plCylCenterDeltaUU.load(std::memory_order_relaxed); }
static std::atomic<bool> g_tightWallActive{ false };
bool CameraIsClimbing() { return g_plClimbing.load(std::memory_order_relaxed); }
bool CameraTightWallActive() { return g_tightWallActive.load(std::memory_order_relaxed); }
void  CameraKickThump(float strength)
{
    g_pl.landVel += 340.0f * fminf(fmaxf(strength, 0.2f), 1.8f);
}
bool  CameraClimbHandActive(int hand) { return (hand == 0 || hand == 1) && g_plClimbHand[hand].load(std::memory_order_relaxed); }

void CameraDebugPhysLoc(const char* arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) ++arg;
    char cmd[32] = {};
    float val = 0.0f;
    int n = arg ? sscanf_s(arg, "%31s %f", cmd, 32u, &val) : 0;
    if (n <= 0 || !_stricmp(cmd, "status")) {
        Log("physloc: enabled=%d climb=%d bonelabSprint=%d pushback=%d weight=%.2f | sprint01=%.2f(dbg=%.2f) crouch=%.2f(stick=%.3fm) tuck=%.2f landDip=%.1f cylR=%.1f cylH=%.1f/%.1f cylDelta=%.1f climbing=%d(%d,%d) selfCol=%s/%.1f,%s/%.1f origGS=%.0f origAcc=%.0f",
            g_cfg.physLocomotion, g_cfg.physClimb, g_cfg.bonelabSprint, g_cfg.physPushback, g_cfg.physWeight,
            VRBonelabSprint01(), g_pl.dbgSprint01, g_pl.crouchFrac01, g_stickCrouchM, g_pl.legTuck, g_pl.landDip,
            g_pl.curCylR, g_pl.curCylH, g_pl.savedCylH, g_pl.cylDelta, (int)g_plClimbing.load(),
            (int)g_pl.hand[0].grabbed, (int)g_pl.hand[1].grabbed,
            g_selfCol.kind[0] ? g_selfCol.kind[0] : "none", CLen(g_selfCol.off[0]),
            g_selfCol.kind[1] ? g_selfCol.kind[1] : "none", CLen(g_selfCol.off[1]),
            g_pl.origGroundSpeed, g_pl.origAccelRate);
    } else if (!_stricmp(cmd, "sprint")) {
        g_pl.dbgSprint01 = (n >= 2 && val >= 0.0f) ? fminf(val, 1.0f) : -1.0f;
        Log("physloc: debug sprint override = %.2f", g_pl.dbgSprint01);
    } else if (!_stricmp(cmd, "tuck")) {
        g_pl.dbgTuck01 = (n >= 2 && val >= 0.0f) ? fminf(val, 1.0f) : -1.0f;
        Log("physloc: debug air leg-tuck override = %.2f", g_pl.dbgTuck01);
    } else if (!_stricmp(cmd, "crouch")) {
        g_pl.dbgCrouchFrac = (n >= 2 && val >= 0.0f) ? fminf(val, 1.0f) : -1.0f;
        Log("physloc: debug crouch frac override = %.2f", g_pl.dbgCrouchFrac);
    } else if (!_stricmp(cmd, "land")) {
        g_pl.dbgLandImpulse = (n >= 2 && val > 50.0f) ? val : 720.0f;
        Log("physloc: debug landing impact = %.0f uu/s", g_pl.dbgLandImpulse);
    } else if (!_stricmp(cmd, "climb")) {
        g_pl.dbgClimbTest = (n >= 2) ? (int)val : 1;
        Log("physloc: debug climb test = %d", g_pl.dbgClimbTest);
    } else if (!_stricmp(cmd, "reset")) {
        g_pl.dbgSprint01 = g_pl.dbgTuck01 = g_pl.dbgCrouchFrac = -1.0f;
        g_pl.dbgLandImpulse = 0.0f;
        g_pl.dbgClimbTest = 0;
        Log("physloc: debug overrides cleared");
    }
}

static Vec3 WallStop(uintptr_t pawn, int h, const Vec3& head, const Vec3& target, const Mat3& handRot, float reach, bool gun, Mat3* outRot)
{
    PhysHandState& st = g_physHand[h];
    const DWORD now = GetTickCount();
    const float dt = (st.lastTick && now > st.lastTick) ? fminf((float)(now - st.lastTick) * 0.001f, 0.1f) : 0.016f;
    const float ws = kWorldScale;
    const float halfExt = (gun ? 0.062f : 0.048f) * ws;
    const float kSkin = fmaxf(0.008f * ws, 1.2f);
    const bool isGiant = BodyIsBruticus() || BodyIsGrimlock();
    const bool isGrimSword = false;
    const bool isPhysicalSword = gun && WeaponsSwordDuel();
    const uintptr_t held0 = PullHeldActor(0), held1 = PullHeldActor(1);

    // Reset collider cleanly on pawn change, stale gap, or large teleport/snap-turn
    bool needReset = !st.valid || st.pawn != pawn || (now - st.lastTick > 250);
    if (!needReset) {
        Vec3 j = CSub(target, st.pos);
        float jl = sqrtf(j.x * j.x + j.y * j.y + j.z * j.z);
        if (jl > 0.75f * ws) needReset = true;
    }

    auto sweepWorld = [&](const Vec3& from, const Vec3& to, float ext, Vec3& hitP, Vec3& hitN, float& hitT, uintptr_t& hitA) -> bool {
        float a[3] = { from.x, from.y, from.z }, b[3] = { to.x, to.y, to.z };
        float hp[3] = {}, hn[3] = {};
        if (!WorldHandSweep(pawn, a, b, ext, hp, hn, &hitT, &hitA)) return false;
        if (hitA && (hitA == held0 || hitA == held1)) return false;
        // Let Bruticus/Grimlock bare hands reach into destructible walls, and let hands touch/push/grab movable props or pawns;
        // physical swords still collide solidly with walls, floors, pillars, and destructible cover!
        if ((!isPhysicalSword && isGiant && IsDestructibleWallActor(hitA)) || IsMovablePropActor(hitA) || IsPawnActor(hitA)) return false;
        hitP = { hp[0], hp[1], hp[2] };
        hitN = { hn[0], hn[1], hn[2] };
        return true;
    };

    // Deterministic controller-relative MoveAndSlide from `head` toward `target` (eliminates seam-bounce jitter!)
    const Vec3 prevPos = needReset ? target : st.pos;
    if (needReset) {
        st.pushOff = {};
        st.wallN = { 0, 0, 1 };
        st.pressM = 0.0f;
        st.touching = false;
        st.deflectAmt = 0.0f;
        st.deflectDir = handRot.col(0);
        st.lastImpactTick = 0;
        st.touchHoldUntil = 0;
    }

    Vec3 cur = head;
    Vec3 rem = CSub(target, cur);
    bool inWall = false, tipWall = false;
    Vec3 bestN = {};
    bool haveN = false;
    uintptr_t what = 0, what2 = 0;
    for (int iter = 0; iter < 3; iter++) {
        float remLen = sqrtf(rem.x * rem.x + rem.y * rem.y + rem.z * rem.z);
        if (remLen < 0.25f) {
            cur = CAdd(cur, rem);
            break;
        }
        Vec3 dst = CAdd(cur, rem);
        Vec3 hp = {}, hn = {};
        float ht = 1.0f;
        uintptr_t ha = 0;
        if (!sweepWorld(cur, dst, halfExt, hp, hn, ht, ha)) {
            cur = dst;
            break;
        }
        inWall = true;
        what = ha;
        // Stop cleanly at surface minus skin thickness, then slide smoothly along wall tangent
        float safeT = fmaxf(ht - kSkin / remLen, 0.0f);
        cur = CAdd(cur, CScl(rem, safeT));
        if (ht < 0.01f) cur = CAdd(cur, CScl(hn, kSkin * 0.65f));
        rem = CScl(rem, 1.0f - safeT);
        float into = rem.x * hn.x + rem.y * hn.y + rem.z * hn.z;
        if (into < 0.0f) rem = CSub(rem, CScl(hn, into));
        if (!haveN || hn.z > bestN.z) { bestN = hn; haveN = true; }
    }

    // Boneworks / Alyx 3D weapon-model collision:
    // - Physical Swords (Grimlock Energon Sword / L09 Final Duel): sweep along the TRUE blade axis from hilt to tip so
    //   the blade physically stops, deflects, slides, and clangs against walls, floors, and pillars (never clips through!)
    // - Firearms: firm controller-locked slide with gentle capped deflection along barrel F.
    Mat3 curRot = handRot;
    float swordBladeCtrl[3] = { 0.26f, 0.20f, 0.94f };
    float swordBladeLen = 0.0f;
    if (isGrimSword) {
        if (!BodyGrimSwordBlade(swordBladeCtrl, &swordBladeLen)) {
            swordBladeCtrl[0] = 0.26f; swordBladeCtrl[1] = 0.20f; swordBladeCtrl[2] = 0.94f;
        }
        float bl = sqrtf(swordBladeCtrl[0] * swordBladeCtrl[0] + swordBladeCtrl[1] * swordBladeCtrl[1] + swordBladeCtrl[2] * swordBladeCtrl[2]);
        if (bl > 1e-4f) { swordBladeCtrl[0] /= bl; swordBladeCtrl[1] /= bl; swordBladeCtrl[2] /= bl; }
    } else if (isPhysicalSword) {
        swordBladeCtrl[0] = 1.0f; swordBladeCtrl[1] = 0.0f; swordBladeCtrl[2] = 0.0f;
    }
    auto swordAxisWorld = [&](const Mat3& R) -> Vec3 {
        Vec3 F = CNrm(R.col(0)), Rt = CNrm(R.col(1)), U = CNrm(R.col(2));
        return CNrm(CAdd(CAdd(CScl(F, swordBladeCtrl[0]), CScl(Rt, swordBladeCtrl[1])), CScl(U, swordBladeCtrl[2])));
    };
    if (isPhysicalSword) {
        const float wsc = fminf(fmaxf(g_cfg.weaponScale, 0.25f), 2.0f);
        const float bladeLen = fmaxf(swordBladeLen, (isGrimSword ? 1.12f : 0.88f) * ws * wsc);
        const float bladeExt = fmaxf(0.046f * ws * wsc, 4.0f);
        const float startOff = 0.08f * ws * wsc;
        for (int pass = 0; pass < 2; ++pass) {
            Vec3 B = swordAxisWorld(curRot);
            Vec3 sPt = CAdd(cur, CScl(B, startOff));
            Vec3 ePt = CAdd(cur, CScl(B, bladeLen));
            Vec3 tp = {}, tn = {};
            float tt = 1.0f;
            uintptr_t ta = 0;
            if (!sweepWorld(sPt, ePt, bladeExt, tp, tn, tt, ta) || tt >= 0.992f) break;

            tipWall = true;
            what2 = ta;
            if (!haveN || tn.z > bestN.z) { bestN = tn; haveN = true; }

            const float segLen = bladeLen - startOff;
            const float pen = segLen * (1.0f - tt) + kSkin;
            const float bDotN = CDot(B, tn);
            // Push hilt back along surface normal & blade axis so blade rests cleanly on wall/floor surface
            const float outDist = fminf(fmaxf(-bDotN * pen, 0.30f * pen), bladeLen * 0.72f);
            Vec3 slideOut = CAdd(CScl(tn, outDist * 0.78f), CScl(B, -pen * 0.24f));
            Vec3 wanted = CAdd(cur, slideOut);
            Vec3 chp = {}, chn = {};
            float cht = 1.0f;
            uintptr_t cha = 0;
            if (sweepWorld(cur, wanted, halfExt, chp, chn, cht, cha)) {
                Vec3 sd = CSub(wanted, cur);
                float sl = fmaxf(CLen(sd), 1.0f);
                cur = CAdd(cur, CScl(sd, fmaxf(cht - kSkin / sl, 0.0f)));
            } else {
                cur = wanted;
            }
            // Deflect blade axis along wall/floor tangent (up to ~60 deg) so the sword physically slides along surfaces!
            Vec3 bTan = CSub(B, CScl(tn, bDotN));
            if (CLen(bTan) > 0.12f) {
                Vec3 wantB = CNrm(CAdd(CNrm(bTan), CScl(tn, 0.14f)));
                float alpha = fminf(fmaxf(pen / fmaxf(bladeLen * 0.70f, 8.0f), 0.15f), 0.68f);
                curRot = RotateAxisToward(curRot, B, wantB, alpha);
            }
        }
    } else if (gun && reach > 1.0f) {
        WeaponCollider wc = {};
        const bool hasWC = BodyWeaponCollider(wc);
        const float fwd  = hasWC ? wc.maxX     : reach;
        const float back = hasWC ? -wc.minX    : fmaxf(0.05f * ws, 5.0f);
        const float minY = hasWC ? wc.minY     : -fmaxf(0.045f * ws, 4.5f);
        const float maxY = hasWC ? wc.maxY     :  fmaxf(0.045f * ws, 4.5f);
        const float minZ = hasWC ? wc.minZ     : -fmaxf(0.055f * ws, 5.5f);
        const float maxZ = hasWC ? wc.maxZ     :  fmaxf(0.055f * ws, 5.5f);
        const float cy   = 0.5f * (minY + maxY);
        const float cz   = 0.5f * (minZ + maxZ);
        const float side = 0.5f * (maxY - minY);
        const float up   = 0.5f * (maxZ - minZ);
        const float tipExt  = fmaxf(fminf(side, up) * 0.40f, 2.0f);
        const float rearExt = fmaxf(fminf(side, up) * 0.36f, 1.8f);

        for (int pass = 0; pass < 2; pass++) {
            Vec3 F = CNrm(curRot.col(0)), R = CNrm(curRot.col(1)), U = CNrm(curRot.col(2));
            Vec3 boxAnchor = CAdd(cur, CAdd(CScl(R, cy), CScl(U, cz)));
            Vec3 bp = {}, bn = {};
            float bt = 1.0f;
            uintptr_t ba = 0;

            if (back > 1.5f && sweepWorld(boxAnchor, CSub(boxAnchor, CScl(F, back)), rearExt, bp, bn, bt, ba)) {
                float rPen = back * (1.0f - bt) + kSkin * 0.7f;
                Vec3 rWanted = CAdd(cur, CScl(bn, fminf(rPen, back)));
                Vec3 rhp = {}, rhn = {};
                float rht = 1.0f;
                uintptr_t rha = 0;
                if (sweepWorld(cur, rWanted, halfExt, rhp, rhn, rht, rha)) {
                    Vec3 rd = CSub(rWanted, cur);
                    float rl = fmaxf(CLen(rd), 1.0f);
                    cur = CAdd(cur, CScl(rd, fmaxf(rht - kSkin / rl, 0.0f)));
                } else {
                    cur = rWanted;
                }
                boxAnchor = CAdd(cur, CAdd(CScl(R, cy), CScl(U, cz)));
            }

            Vec3 offs[5] = {
                { 0.0f, 0.0f, 0.0f },
                CScl(U, (maxZ - cz) * 0.68f),
                CScl(U, (minZ - cz) * 0.68f),
                CScl(R, (maxY - cy) * 0.68f),
                CScl(R, (minY - cy) * 0.68f)
            };
            float minT = 1.0f;
            Vec3 minN = {};
            uintptr_t minA = 0;
            bool hitFwd = false;
            const bool checkOuterRays = (now < st.touchHoldUntil + 120);
            const int maxRays = checkOuterRays ? 5 : 1;
            for (int k = 0; k < maxRays; k++) {
                Vec3 sPt = CAdd(boxAnchor, offs[k]);
                Vec3 ePt = CAdd(sPt, CScl(F, fwd));
                Vec3 tp = {}, tn = {};
                float tt = 1.0f;
                uintptr_t ta = 0;
                if (sweepWorld(sPt, ePt, tipExt, tp, tn, tt, ta) && tt < minT) {
                    minT = tt;
                    minN = tn;
                    minA = ta;
                    hitFwd = true;
                }
            }
            if (hitFwd && !checkOuterRays) {
                for (int k = 1; k < 5; k++) {
                    Vec3 sPt = CAdd(boxAnchor, offs[k]);
                    Vec3 ePt = CAdd(sPt, CScl(F, fwd));
                    Vec3 tp = {}, tn = {};
                    float tt = 1.0f;
                    uintptr_t ta = 0;
                    if (sweepWorld(sPt, ePt, tipExt, tp, tn, tt, ta) && tt < minT) {
                        minT = tt;
                        minN = tn;
                        minA = ta;
                    }
                }
            }
            if (!hitFwd || minT >= 0.992f) break;

            tipWall = true;
            what2 = minA;
            if (!haveN) { bestN = minN; haveN = true; }

            // Push weapon cleanly back along surface normal & barrel axis so it stays firmly anchored to your controller!
            float pen = fwd * (1.0f - minT) + kSkin;
            float dDotN = CDot(F, minN);
            float outDist = fminf(fmaxf(-dDotN * pen, 0.35f * pen), fwd * 0.95f);
            Vec3 slideOut = CAdd(CScl(minN, outDist * 0.72f), CScl(F, -pen * 0.30f));
            Vec3 wanted = CAdd(cur, slideOut);
            Vec3 chp = {}, chn = {};
            float cht = 1.0f;
            uintptr_t cha = 0;
            if (sweepWorld(cur, wanted, halfExt, chp, chn, cht, cha)) {
                Vec3 sd = CSub(wanted, cur);
                float sl = fmaxf(CLen(sd), 1.0f);
                cur = CAdd(cur, CScl(sd, fmaxf(cht - kSkin / sl, 0.0f)));
            } else {
                cur = wanted;
            }
            // Subtle capped barrel deflection (max ~32 deg) instead of violent 85% whipping
            Vec3 fTan = CSub(F, CScl(minN, dDotN));
            if (CLen(fTan) > 0.16f) {
                Vec3 wantDir = CNrm(CAdd(CNrm(fTan), CScl(minN, 0.25f)));
                float alpha = fminf(fmaxf(pen / fmaxf(fwd * 0.95f, 6.0f), 0.08f), 0.38f);
                curRot = RotateBasisToward(curRot, wantDir, alpha);
            }
        }
    }

    const bool rawTouch = inWall || tipWall;
    if (rawTouch) st.touchHoldUntil = now + 75;
    const bool touch = rawTouch || (now < st.touchHoldUntil);

    // Smooth ONLY the controller-relative wall separation (rawPush = cur - target), NEVER world-space `cur`!
    // In free air rawPush == {0,0,0}, so hands & weapons stay 100% locked to controllers during walking, jumping,
    // sprinting, and fast flicks (ZERO walking jitter, ZERO jump lag!), while surface contacts stay rock-steady!
    Vec3 rawPush = CSub(cur, target);
    if (!needReset) {
        Vec3 diff = CSub(rawPush, st.pushOff);
        float dLen = CLen(diff);
        if (touch) {
            const float deadUU = 0.0018f * ws;   // 1.8 mm resting deadzone on surface
            if (dLen >= deadUU) {
                float smP = 1.0f - expf(-dt / 0.018f);
                st.pushOff = CAdd(st.pushOff, CScl(diff, smP));
            }
        } else {
            if (CLen(st.pushOff) > 0.15f) {
                float smP = 1.0f - expf(-dt / 0.014f);
                st.pushOff = CAdd(st.pushOff, CScl(diff, smP));
                if (CLen(st.pushOff) < 0.15f) st.pushOff = {};
            } else {
                st.pushOff = {};
            }
        }
    } else {
        st.pushOff = rawPush;
    }
    cur = CAdd(target, st.pushOff);

    if (gun && tipWall) {
        Vec3 targetDir = isPhysicalSword ? swordAxisWorld(curRot) : CNrm(curRot.col(0));
        float sm = 1.0f - expf(-dt / (isPhysicalSword ? 0.032f : 0.055f));
        if (st.deflectAmt <= 0.01f) st.deflectDir = targetDir;
        else st.deflectDir = CNrm(CAdd(CScl(st.deflectDir, 1.0f - sm), CScl(targetDir, sm)));
        st.deflectAmt = fminf(1.0f, st.deflectAmt + dt / (isPhysicalSword ? 0.032f : 0.055f));
    } else {
        st.deflectAmt = fmaxf(0.0f, st.deflectAmt - dt / 0.085f);
    }
    if (outRot) {
        if (gun && st.deflectAmt > 0.005f) {
            *outRot = isPhysicalSword
                ? RotateAxisToward(handRot, swordAxisWorld(handRot), st.deflectDir, st.deflectAmt)
                : RotateBasisToward(handRot, st.deflectDir, st.deflectAmt);
        } else {
            *outRot = handRot;
        }
    }

    // Update persistent state + smoothed Alyx surface contact normal & press depth (for body.cpp palm conformation)
    st.valid = true;
    st.pawn = pawn;
    st.hitActor = inWall ? what : 0;
    st.pos = cur;
    st.lastTick = now;

    if (inWall && haveN && !gun) {
        float intoUU = -((target.x - cur.x) * bestN.x + (target.y - cur.y) * bestN.y + (target.z - cur.z) * bestN.z);
        float rawPressM = fminf(fmaxf(intoUU / fmaxf(ws, 1.0f), 0.016f), 0.16f);
        if (st.pressM <= 0.004f) {
            st.wallN = bestN;
        } else {
            float sn = 1.0f - expf(-dt / 0.050f);
            Vec3 bl = CAdd(CScl(st.wallN, 1.0f - sn), CScl(bestN, sn));
            float blLen = sqrtf(bl.x * bl.x + bl.y * bl.y + bl.z * bl.z);
            if (blLen > 1e-4f) st.wallN = CScl(bl, 1.0f / blLen);
        }
        st.pressM += (rawPressM - st.pressM) * (1.0f - expf(-dt / 0.045f));
    } else if (!touch) {
        st.pressM = fmaxf(0.0f, st.pressM - dt * 0.65f);
    }

    // Debounced tactile contact haptics: 1 crisp thump on real impact (240 ms cooldown, >= 0.45 m/s),
    // subtle smooth slide tick only on real movement (>= 3.5 cm / 85 ms) — ZERO trembling when resting on a wall!
    if (g_cfg.handCollision) {
        const int physH = VRHandsSwapped() ? (1 - h) : h;
        if (rawTouch && !st.touching) {
            Vec3 dApp = CSub(target, prevPos);
            float appSpd = sqrtf(dApp.x * dApp.x + dApp.y * dApp.y + dApp.z * dApp.z) / fmaxf(dt * ws, 0.01f);
            if (now - st.lastImpactTick >= (isPhysicalSword ? 190u : 240u) && appSpd >= (isPhysicalSword ? 0.35f : 0.45f)) {
                if (isPhysicalSword && tipWall) {
                    float amp = fminf(fmaxf(0.28f + appSpd * 0.22f, 0.28f), 0.85f);
                    VRHapticEx(physH, amp, 0.055f, 240.0f);
                    if (appSpd >= 1.15f) BodyTriggerSwordHitStop(0.045f, 0.22f);
                } else {
                    float amp = fminf(fmaxf(0.14f + (appSpd - 0.45f) * 0.14f, 0.14f), 0.36f);
                    VRBuzz(physH, amp, 0.022f);
                }
                st.lastImpactTick = now;
            }
            st.lastSlideAt = cur;
            st.lastSlideTick = now;
        } else if (rawTouch && now - st.lastSlideTick >= (isPhysicalSword ? 55u : 85u)) {
            Vec3 dv = CSub(cur, st.lastSlideAt);
            float movedM = sqrtf(dv.x * dv.x + dv.y * dv.y + dv.z * dv.z) / fmaxf(ws, 1.0f);
            if (movedM > (isPhysicalSword ? 0.015f : 0.035f)) {
                if (isPhysicalSword && tipWall) {
                    VRHapticEx(physH, fminf(0.12f + movedM * 2.2f, 0.34f), 0.022f, 235.0f);
                } else {
                    VRBuzz(physH, fminf(0.045f + movedM * 0.9f, 0.11f), 0.012f);
                }
                st.lastSlideAt = cur;
                st.lastSlideTick = now;
            }
        }
    }
    st.touching = touch;

    if (g_wallDbg) {
        static DWORD told[2];
        if (touch && now - told[h] > 400) {
            told[h] = now;
            Vec3 m = CSub(cur, target);
            char n1[96] = "-", n2[96] = "-";
            if (what) ObjName(what, n1, sizeof n1);
            if (what2) ObjName(what2, n2, sizeof n2);
            Log("walls: Alyx hand %d%s%s slide=%.0f uu N=(%.2f,%.2f,%.2f) press=%.3fm (%s / %s)",
                h, inWall ? " wall" : "", tipWall ? " barrel" : "",
                sqrtf(m.x * m.x + m.y * m.y + m.z * m.z),
                st.wallN.x, st.wallN.y, st.wallN.z, st.pressM, n1, n2);
        }
    }
    return CSub(cur, target);
}
static struct { bool valid; Vec3 rel; Mat3 rot; } g_hand[2];   // grip poses: world offset from the pawn, axes
static struct { bool valid; Vec3 rel; Mat3 rot; } g_rawHand[2]; // uncalibrated physical controller poses (forearm IK & melee)
static struct { bool valid; Vec3 rel; Mat3 rot; } g_head;      // the middle of the eyes: world offset from the pawn, axes (body IK)
static volatile DWORD g_handTick;

// Analytical zero-glitch Boneworks/Bonelab Self-Body & Hand-to-Hand Physical Collision:
// - Torso/chest/abdomen tapered ellipsoidal capsule aligned to the robot's actual torso yaw (BodyVRBodyYaw)
// - Head/helmet sphere (skipped during rifle ADS/sniper scope so aiming never fights your visor)
// - Bare hand <-> bare hand symmetric collision + clap haptics
// - Bare left hand <-> right held 3D weapon OBB collision (skipped when VRTwoHanded())
// - Bare hand <-> opposite forearm capsule collision (stops palm cleanly on forearm/watch without blocking taps)
// - Feeds outward surface normal & press depth into CameraHandWallContact() so palms flatten & fingers splay onto chest/hands!
// - Zero feedback into pawn velocity/position + wall-sweep safety clamp -> impossible to glitch or launch the player.
static void SolveSelfBodyCollision(uintptr_t pawn, const float loc[3], const Vec3& headW, const Mat3& bodyLevel)
{
    const DWORD now = GetTickCount();
    const float ws = fmaxf(kWorldScale, 50.0f);
    const float dt = (g_selfCol.lastTick && now > g_selfCol.lastTick)
        ? fminf((float)(now - g_selfCol.lastTick) * 0.001f, 0.08f) : 0.016f;
    if (!g_selfCol.valid || g_selfCol.pawn != pawn) {
        ResetSelfBody();
        g_selfCol.pawn = pawn;
    }

    // Determine exact torso yaw frame (matches robot chest/shoulders in body.cpp)
    Vec3 F = bodyLevel.col(0); F.z = 0.0f;
    float fL = CLen(F);
    F = fL > 1e-4f ? CScl(F, 1.0f / fL) : Vec3{ 1, 0, 0 };
    float vrYawUU = 0.0f;
    if (BodyVRBodyYaw(&vrYawUU)) {
        float rad = vrYawUU * kUURotToRad;
        F = { cosf(rad), sinf(rad), 0.0f };
    }
    Vec3 U = { 0.0f, 0.0f, 1.0f };
    Vec3 R = { -F.y, F.x, 0.0f };   // UE left-handed: X fwd, Y right, Z up

    // Anatomical anchor matching body.cpp ArmFit (neck -> upper sternum -> pelvis)
    Vec3 headFwd = g_head.valid ? g_head.rot.col(0) : F;
    Vec3 neckW   = CSub(headW, CAdd(CScl(headFwd, 0.08f * ws), CScl(U, 0.10f * ws)));
    Vec3 torsoTop = CSub(neckW, CAdd(CScl(F, 0.02f * ws), CScl(U, 0.09f * ws)));
    const float segLen = 0.44f * ws;
    Vec3 torsoBot = CSub(torsoTop, CScl(U, segLen));
    Vec3 headC    = CAdd(CSub(headW, CScl(F, 0.045f * ws)), CScl(U, 0.015f * ws));
    const float halfSh = 0.5f * fmaxf(g_cfg.shoulderWidth, 0.30f) * ws;
    const float shDrop = fmaxf(g_cfg.shoulderDrop - 0.10f, 0.0f) * ws;
    Vec3 shoulderW[2] = {
        CAdd(CSub(neckW, CScl(F, 0.02f * ws)), CAdd(CScl(R, -halfSh), Vec3{ 0, 0, -shDrop })),
        CAdd(CSub(neckW, CScl(F, 0.02f * ws)), CAdd(CScl(R,  halfSh), Vec3{ 0, 0, -shDrop }))
    };

    const bool isBrut   = BodyIsBruticus();
    const bool twoHand  = VRTwoHanded();
    const bool adsScope = VRSniperScopeActive() || VRIsRightAimingADS();
    const bool swapped  = VRHandsSwapped();

    bool active[2] = {};
    bool isGun[2]  = {};
    Vec3 preP[2]   = {};
    Vec3 p[2]      = {};
    Vec3 velW[2]   = {};
    for (int h = 0; h < 2; h++) {
        active[h] = g_hand[h].valid && !g_pl.hand[h].grabbed && !PullHoldingProp(h);
        isGun[h]  = (h == 1 && !VRRightEmpty() && !BodyRightHandFree() && !isBrut);
        preP[h]   = { loc[0] + g_hand[h].rel.x, loc[1] + g_hand[h].rel.y, loc[2] + g_hand[h].rel.z };
        p[h]      = preP[h];
        if (active[h]) {
            if (g_selfCol.hasPrevRaw[h] && dt > 0.002f) {
                Vec3 dv = CSub(preP[h], g_selfCol.prevRaw[h]);
                if (CLen(dv) < 0.65f * ws) velW[h] = CScl(dv, 1.0f / dt);
            }
            g_selfCol.prevRaw[h] = preP[h];
            g_selfCol.hasPrevRaw[h] = true;
        } else {
            g_selfCol.hasPrevRaw[h] = false;
        }
    }

    bool hitAny[2] = { false, false };
    Vec3 bestN[2]  = { { 0, 0, 1 }, { 0, 0, 1 } };
    float bestPen[2] = { 0.0f, 0.0f };
    const char* hitKind[2] = { "none", "none" };
    auto noteHit = [&](int h, const Vec3& n, float penUU, const char* kind) {
        hitAny[h] = true;
        if (penUU >= bestPen[h]) {
            bestPen[h] = penUU;
            bestN[h] = n;
            hitKind[h] = kind;
        }
    };

    // 1. Torso / Chest / Abdomen ellipsoidal capsule + Head / Helmet sphere
    const float chestRy = fmaxf(g_cfg.shoulderWidth * 0.44f, 0.165f) * ws;
    for (int h = 0; h < 2; h++) {
        if (!active[h]) continue;
        // Skip left hand during two-handed rifle hold so foregrip stays pinned cleanly on weapon
        if (twoHand && h == 0) continue;
        const float rHand = isGun[h] ? (0.036f * ws) : (0.044f * ws);
        // Closest point on vertical torso spine [torsoBot, torsoTop]
        float t = fminf(fmaxf((p[h].z - torsoBot.z) / fmaxf(segLen, 1.0f), 0.0f), 1.0f);
        Vec3 Q = { torsoBot.x, torsoBot.y, torsoBot.z + t * segLen };
        float rx = (0.112f + 0.026f * t) * ws;
        float ry = (0.128f * ws) + (chestRy - 0.128f * ws) * t;
        float rz = 0.105f * ws;
        if (isGun[h]) { rx *= 0.86f; ry *= 0.90f; }  // allow bracing rifle stock snug against chest/shoulder
        const float ax = rx + rHand, ay = ry + rHand, az = rz + rHand;
        Vec3 d = CSub(p[h], Q);
        float lx = CDot(d, F), ly = CDot(d, R), lz = d.z;
        float ux = lx / ax, uy = ly / ay, uz = lz / az;
        float k2 = ux * ux + uy * uy + uz * uz;
        if (k2 < 1.0f) {
            Vec3 surfP, nW;
            if (k2 < 1e-6f) {
                surfP = CAdd(Q, CScl(F, ax));
                nW = F;
            } else {
                float k = sqrtf(k2);
                float invK = 1.0f / k;
                surfP = CAdd(Q, CAdd(CScl(F, lx * invK), CAdd(CScl(R, ly * invK), CScl(U, lz * invK))));
                nW = CNrm(CAdd(CScl(F, ux / ax), CAdd(CScl(R, uy / ay), CScl(U, uz / az))));
            }
            float penUU = CLen(CSub(surfP, p[h]));
            p[h] = surfP;
            noteHit(h, nW, penUU, "chest");
            // Tactile chest-touch haptic on real contact approach
            if (!g_selfCol.touching[h] && now - g_selfCol.torsoImpactTick[h] >= 260) {
                float approachMps = -CDot(velW[h], nW) / ws;
                if (approachMps >= 0.22f) {
                    const int physH = swapped ? (1 - h) : h;
                    VRBuzz(physH, fminf(fmaxf(0.12f + (approachMps - 0.22f) * 0.14f, 0.12f), 0.30f), 0.020f);
                    g_selfCol.torsoImpactTick[h] = now;
                }
            }
        }

        // Head / Helmet sphere (bare hands only; never interferes with ADS / sniper scope or grenade near mouth)
        if (!isGun[h] && !adsScope && !GrenadeHeld()) {
            Vec3 dh = CSub(p[h], headC);
            float dist = CLen(dh);
            const float minD = 0.105f * ws + rHand;
            if (dist < minD) {
                Vec3 nW = dist > 1e-3f ? CScl(dh, 1.0f / dist) : F;
                float penUU = minD - dist;
                p[h] = CAdd(headC, CScl(nW, minD));
                noteHit(h, nW, penUU, "head");
                if (!g_selfCol.touching[h] && now - g_selfCol.torsoImpactTick[h] >= 260) {
                    float approachMps = -CDot(velW[h], nW) / ws;
                    if (approachMps >= 0.22f) {
                        const int physH = swapped ? (1 - h) : h;
                        VRBuzz(physH, fminf(fmaxf(0.14f + (approachMps - 0.22f) * 0.14f, 0.14f), 0.30f), 0.020f);
                        g_selfCol.torsoImpactTick[h] = now;
                    }
                }
            }
        }
    }

    // 2. Hand-to-Hand & Hand-to-Weapon collision (disabled while holding weapon two-handed!)
    if (active[0] && active[1] && !twoHand) {
        if (!isGun[1]) {
            // Bare Hand <-> Bare Hand symmetric collision
            Vec3 d = CSub(p[1], p[0]);
            float dist = CLen(d);
            const float minD = 0.088f * ws;   // 4.4 cm palm radius each
            if (dist < minD) {
                Vec3 n01 = dist > 1e-3f ? CScl(d, 1.0f / dist) : R;
                float penUU = minD - dist;
                p[0] = CSub(p[0], CScl(n01, 0.5f * penUU));
                p[1] = CAdd(p[1], CScl(n01, 0.5f * penUU));
                noteHit(0, CScl(n01, -1.0f), 0.5f * penUU, "hand");
                noteHit(1, n01, 0.5f * penUU, "hand");
                if (now - g_selfCol.handImpactTick >= 240 && (!g_selfCol.touching[0] || !g_selfCol.touching[1])) {
                    Vec3 relV = CSub(velW[0], velW[1]);
                    float closeMps = CDot(relV, n01) / ws;
                    if (closeMps >= 0.24f) {
                        float amp = fminf(fmaxf(0.15f + (closeMps - 0.24f) * 0.18f, 0.15f), 0.38f);
                        VRBuzz(0, amp, 0.022f);
                        VRBuzz(1, amp, 0.022f);
                        g_selfCol.handImpactTick = now;
                    }
                }
            }
        } else {
            // Bare Left Hand (0) <-> Right Held 3D Weapon OBB (1) — pushes ONLY bare left hand, never jerks aiming gun!
            WeaponCollider wc = {};
            const bool hasWC = BodyWeaponCollider(wc);
            const float minX = hasWC ? wc.minX : -0.06f * ws;
            const float maxX = hasWC ? wc.maxX :  0.26f * ws;
            const float minY = hasWC ? wc.minY : -0.048f * ws;
            const float maxY = hasWC ? wc.maxY :  0.048f * ws;
            const float minZ = hasWC ? wc.minZ : -0.055f * ws;
            const float maxZ = hasWC ? wc.maxZ :  0.070f * ws;
            const float rH   = 0.038f * ws;
            const Mat3& R1   = g_hand[1].rot;
            Vec3 wF = CNrm(R1.col(0)), wR = CNrm(R1.col(1)), wU = CNrm(R1.col(2));
            Vec3 d = CSub(p[0], p[1]);
            float lx = CDot(d, wF), ly = CDot(d, wR), lz = CDot(d, wU);
            float eMinX = minX - rH, eMaxX = maxX + rH;
            float eMinY = minY - rH, eMaxY = maxY + rH;
            float eMinZ = minZ - rH, eMaxZ = maxZ + rH;
            if (lx > eMinX && lx < eMaxX && ly > eMinY && ly < eMaxY && lz > eMinZ && lz < eMaxZ) {
                float pen[6] = { lx - eMinX, eMaxX - lx, ly - eMinY, eMaxY - ly, lz - eMinZ, eMaxZ - lz };
                int bestF = 0;
                for (int k = 1; k < 6; k++) if (pen[k] < pen[bestF]) bestF = k;
                Vec3 nW = {};
                if (bestF == 0) nW = CScl(wF, -1.0f);
                else if (bestF == 1) nW = wF;
                else if (bestF == 2) nW = CScl(wR, -1.0f);
                else if (bestF == 3) nW = wR;
                else if (bestF == 4) nW = CScl(wU, -1.0f);
                else nW = wU;
                p[0] = CAdd(p[0], CScl(nW, pen[bestF]));
                noteHit(0, nW, pen[bestF], "gun");
                if (!g_selfCol.touching[0] && now - g_selfCol.gunImpactTick >= 240) {
                    float closeMps = -CDot(CSub(velW[0], velW[1]), nW) / ws;
                    if (closeMps >= 0.24f) {
                        const int phys0 = swapped ? 1 : 0;
                        const int phys1 = 1 - phys0;
                        float amp = fminf(fmaxf(0.14f + (closeMps - 0.24f) * 0.16f, 0.14f), 0.34f);
                        VRBuzz(phys0, amp, 0.020f);
                        VRBuzz(phys1, amp * 0.55f, 0.016f);
                        g_selfCol.gunImpactTick = now;
                    }
                }
            }
        }

        // 3. Bare Hand <-> Opposite Forearm Capsule (stops palm cleanly on arm/watch surface without shifting opposite arm!)
        for (int h = 0; h < 2; h++) {
            if (isGun[h]) continue;
            const int o = 1 - h;
            const int physO = swapped ? (1 - o) : o;
            float axW[3] = {}, nmW[3] = {};
            Vec3 faDir;
            if (BodyWristWatchFrame(physO, axW, nmW)) {
                faDir = CNrm(Vec3{ axW[0], axW[1], axW[2] });   // elbow -> wrist
            } else {
                faDir = CNrm(CSub(p[o], shoulderW[o]));
            }
            Vec3 c0 = CSub(p[o], CScl(faDir, 0.055f * ws));
            Vec3 c1 = CSub(p[o], CScl(faDir, 0.280f * ws));
            Vec3 ab = CSub(c1, c0);
            float ab2 = CDot(ab, ab);
            if (ab2 > 1.0f) {
                float u = fminf(fmaxf(CDot(CSub(p[h], c0), ab) / ab2, 0.0f), 1.0f);
                Vec3 Q = CAdd(c0, CScl(ab, u));
                Vec3 df = CSub(p[h], Q);
                float dist = CLen(df);
                const float minD = 0.086f * ws;   // 4.4 cm forearm radius + 4.2 cm palm radius
                if (dist < minD) {
                    Vec3 nW = dist > 1e-3f ? CScl(df, 1.0f / dist) : U;
                    float penUU = minD - dist;
                    p[h] = CAdd(Q, CScl(nW, minD));
                    noteHit(h, nW, penUU, "forearm");
                    if (!g_selfCol.touching[h] && now - g_selfCol.forearmImpactTick[h] >= 260) {
                        float closeMps = -CDot(CSub(velW[h], velW[o]), nW) / ws;
                        if (closeMps >= 0.24f) {
                            const int physH = swapped ? (1 - h) : h;
                            float amp = fminf(fmaxf(0.13f + (closeMps - 0.24f) * 0.14f, 0.13f), 0.30f);
                            VRBuzz(physH, amp, 0.018f);
                            VRBuzz(physO, amp * 0.50f, 0.014f);
                            g_selfCol.forearmImpactTick[h] = now;
                        }
                    }
                }
            }
        }
    }

    // 4. Wall-priority safety clamp + critically-damped smoothing (zero jitter, zero wall clip, zero pawn velocity coupling)
    const float maxOffUU = 0.28f * ws;
    const float halfExt  = 0.044f * ws;
    for (int h = 0; h < 2; h++) {
        Vec3 rawOff = active[h] ? CSub(p[h], preP[h]) : Vec3{};
        float offLen = CLen(rawOff);
        if (offLen > maxOffUU) {
            rawOff = CScl(rawOff, maxOffUU / offLen);
            offLen = maxOffUU;
        }
        // Wall safety guard: self-body collision must NEVER push a hand through a solid world wall
        if (offLen > 1.0f && (g_cfg.handsStopAtWalls || g_cfg.handCollision)) {
            float a[3] = { preP[h].x, preP[h].y, preP[h].z };
            float b[3] = { preP[h].x + rawOff.x, preP[h].y + rawOff.y, preP[h].z + rawOff.z };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f;
            uintptr_t ha = 0;
            if (WorldHandSweep(pawn, a, b, halfExt, hp, hn, &ht, &ha) && ht < 0.99f && !IsMovablePropActor(ha)) {
                rawOff = CScl(rawOff, fmaxf(ht - 1.5f / offLen, 0.0f));
            }
        }
        Vec3 diff = CSub(rawOff, g_selfCol.off[h]);
        float dLen = CLen(diff);
        if (hitAny[h]) {
            const float deadUU = 0.0015f * ws;
            if (dLen >= deadUU) {
                float sm = 1.0f - expf(-dt / 0.016f);
                g_selfCol.off[h] = CAdd(g_selfCol.off[h], CScl(diff, sm));
            }
        } else {
            float sm = 1.0f - expf(-dt / 0.024f);
            g_selfCol.off[h] = CAdd(g_selfCol.off[h], CScl(diff, sm));
            if (CLen(g_selfCol.off[h]) < 0.15f) g_selfCol.off[h] = {};
        }

        // Smooth palm conformation normal & press depth for bare hands resting on chest / helmet / forearm / other hand
        if (hitAny[h] && !isGun[h]) {
            float rawPress = fminf(fmaxf(bestPen[h] / ws, 0.015f), 0.12f);
            if (g_selfCol.pressM[h] <= 0.004f) {
                g_selfCol.wallN[h] = bestN[h];
            } else {
                float sn = 1.0f - expf(-dt / 0.045f);
                g_selfCol.wallN[h] = CNrm(CAdd(CScl(g_selfCol.wallN[h], 1.0f - sn), CScl(bestN[h], sn)));
            }
            g_selfCol.pressM[h] += (rawPress - g_selfCol.pressM[h]) * (1.0f - expf(-dt / 0.040f));
        } else {
            g_selfCol.pressM[h] = fmaxf(0.0f, g_selfCol.pressM[h] - dt * 0.70f);
        }

        g_selfCol.touching[h] = hitAny[h];
        g_selfCol.kind[h] = hitKind[h];

        if (active[h] && CLen(g_selfCol.off[h]) > 0.05f) {
            g_hand[h].rel    = CAdd(g_hand[h].rel, g_selfCol.off[h]);
            g_rawHand[h].rel = CAdd(g_rawHand[h].rel, g_selfCol.off[h]);
        }

        if (g_wallDbg && hitAny[h]) {
            static DWORD s_selfLog[2];
            if (now - s_selfLog[h] > 400) {
                s_selfLog[h] = now;
                Log("selfcol: hand %d -> %s push=%.1f cm (%.1f uu) N=(%.2f,%.2f,%.2f)",
                    h, hitKind[h], CLen(g_selfCol.off[h]) * 100.0f / ws, CLen(g_selfCol.off[h]),
                    bestN[h].x, bestN[h].y, bestN[h].z);
            }
        }
    }
    g_selfCol.valid = true;
    g_selfCol.lastTick = now;
}

bool CameraHandPose(int hand, float rel[3], float axes[3][3])
{
    if (hand < 0 || hand > 1 || !g_hand[hand].valid || GetTickCount() - g_handTick > 250) return false;
    rel[0] = g_hand[hand].rel.x; rel[1] = g_hand[hand].rel.y; rel[2] = g_hand[hand].rel.z;
    for (int c = 0; c < 3; c++) for (int r = 0; r < 3; r++) axes[c][r] = g_hand[hand].rot.m[r][c];
    return true;
}

bool CameraRawHandPose(int hand, float rel[3], float axes[3][3])
{
    if (hand < 0 || hand > 1 || !g_rawHand[hand].valid || GetTickCount() - g_handTick > 250) return false;
    rel[0] = g_rawHand[hand].rel.x; rel[1] = g_rawHand[hand].rel.y; rel[2] = g_rawHand[hand].rel.z;
    for (int c = 0; c < 3; c++) for (int r = 0; r < 3; r++) axes[c][r] = g_rawHand[hand].rot.m[r][c];
    return true;
}

float CameraWorldScale() { return kWorldScale; }

// [VR] The vehicle view by hand (headset feedback 2026-11-15, item 7: "vehicle seat calibration: no numbers - move
// yourself relative to the vehicle with the grips, then save"): the driver's seat and the chase camera's place are kept
// per vehicle form ([Vehicle.<form>] Seat / Chase = forward up right, uu from the vehicle's origin along the body's yaw;
// <form> = the form's class with its archetype, weapons.cpp); a form with none set uses the global VehicleEyeForward /
// VehicleEyeHeight and ChaseDistance / ChaseHeight. vr.cpp's seat adjustment (Menu + B in vehicle form) moves the one
// in view live and saves it.
static std::mutex g_vvMutex;
static struct VehicleView {
    int version = -1;          // WeaponsVehicleFormName's
    char form[160] = "";
    int whoVersion = -1;       // BodyCharacterName's
    char who[48] = "";         // the player's character (item 19: the views are its own)
    bool own[2] = {};          // [0] the seat, [1] the chase camera: this form's own
    float v[2][3] = {};
    bool editing = false;
    int which = 0;             // the one being set
    float edit[3] = {};
} g_vv;
static volatile bool g_vvChaseNow;   // the chase camera in view (the last vehicle frame)

static std::wstring VehicleSection(const char* form)
{
    std::wstring s = L"Vehicle.";
    for (const char* c = form; *c; c++) s += (wchar_t)(unsigned char)*c;
    return s;
}

// [VR] Headset feedback 2026-11-17, item 19 (every calibration but the weapon's is the character's own): the seat and
// the chase camera are kept per character too - [Vehicle.<form>@<character>] (body.cpp's name, e.g.
// [Vehicle.TnPlaneForm@Vortex]); a character with none of its own there uses [Vehicle.<form>] (the ones set before,
// shared) unless it reset its own (Own=1: the global ones).
static std::wstring VehicleOwnSection(const char* form, const char* who)
{
    if (!who[0]) return L"";
    std::wstring s = VehicleSection(form) + L"@";
    for (const char* c = who; *c; c++) s += (wchar_t)(unsigned char)*c;
    return s;
}

// each frame: this form's own views read when the form (or the character) changes
static void VehicleViewRefresh()
{
    char f[160], who[48];
    int ver = WeaponsVehicleFormName(f, sizeof f), whoVer = BodyCharacterName(who, sizeof who);
    std::lock_guard<std::mutex> lock(g_vvMutex);
    if (ver == g_vv.version && whoVer == g_vv.whoVersion) return;
    g_vv.version = ver;
    g_vv.whoVersion = whoVer;
    strcpy_s(g_vv.form, f);
    strcpy_s(g_vv.who, who);
    g_vv.own[0] = g_vv.own[1] = false;
    if (g_vv.editing) { g_vv.editing = false; Log("camera: the vehicle view adjustment ended (the form changed) - nothing saved"); }
    if (!f[0]) return;
    std::wstring shared = VehicleSection(f), own = VehicleOwnSection(f, who), ini = ModDir() + L"tfocvr.ini";
    bool ownOnly = !own.empty() && GetPrivateProfileIntW(own.c_str(), L"Own", 0, ini.c_str()) != 0;
    static const wchar_t* const key[2] = { L"Seat", L"Chase" };
    static const char* const srcName[3] = { "the global one", "the shared [Vehicle.<form>]", "the character's own" };
    int src[2] = {};
    for (int i = 0; i < 2; i++) {
        for (int s = 2; s >= 1 && !g_vv.own[i]; s--) {
            if (s == 2 ? own.empty() : ownOnly) continue;
            wchar_t b[128] = {};
            GetPrivateProfileStringW((s == 2 ? own : shared).c_str(), key[i], L"", b, 128, ini.c_str());
            float x, y, z;
            if (swscanf_s(b, L"%f %f %f", &x, &y, &z) == 3 && isfinite(x) && isfinite(y) && isfinite(z)) {
                // Ignore Vortex's legacy helicopter [Vehicle.TnPlaneForm] Seat=460.. on fixed-wing jets (Starscream/Jetfire)!
                if (i == 0 && s == 1 && !strcmp(f, "TnPlaneForm") && (!who[0] || _stricmp(who, "Vortex") != 0) && x >= 380.0f) {
                    continue;
                }
                g_vv.v[i][0] = x; g_vv.v[i][1] = y; g_vv.v[i][2] = z;
                g_vv.own[i] = true;
                src[i] = s;
            }
        }
    }
    Log("camera: vehicle form %s, character %s - the seat %s, the chase camera %s", f, who[0] ? who : "-",
        srcName[src[0]], srcName[src[1]]);
}

// the view in use: [0] the seat, [1] the chase camera (forward, up, right uu)
static void VehicleViewNow(int which, float out[3])
{
    std::lock_guard<std::mutex> lock(g_vvMutex);
    if (g_vv.editing && g_vv.which == which) { memcpy(out, g_vv.edit, 3 * sizeof(float)); return; }
    if (g_vv.own[which]) { memcpy(out, g_vv.v[which], 3 * sizeof(float)); return; }
    if (!which && BodyVehicleSeatDefault(out)) return;   // (the vehicle's own seat: the Vortex helicopter's over its nose)
    if (which == 1 && WeaponsTRexForm()) {
        out[0] = -1050.0f;
        out[1] = 560.0f;
        out[2] = 0.0f;
        return;
    }
    out[0] = which ? -g_cfg.chaseDistance : g_cfg.vehicleEyeForward;
    out[1] = which ? g_cfg.chaseHeight : g_cfg.vehicleEyeHeight;
    out[2] = 0.0f;
}
static bool VehicleViewEditing() { std::lock_guard<std::mutex> lock(g_vvMutex); return g_vv.editing; }
bool CameraVehicleChase() { return g_vvChaseNow; }

bool CameraVehicleViewBegin(float v[3], int* chase, char* form, int n)
{
    if ((!WeaponsVehicleForm() && !WeaponsTRexForm()) || GetTickCount() - g_fpTick > 250) return false;
    VehicleViewRefresh();
    int which = g_vvChaseNow ? 1 : 0;
    VehicleViewNow(which, v);
    std::lock_guard<std::mutex> lock(g_vvMutex);
    if (!g_vv.form[0]) return false;
    g_vv.which = which;
    memcpy(g_vv.edit, v, sizeof g_vv.edit);
    g_vv.editing = true;
    *chase = which;
    strcpy_s(form, n, g_vv.form);
    return true;
}

void CameraVehicleViewSet(const float v[3])
{
    std::lock_guard<std::mutex> lock(g_vvMutex);
    if (g_vv.editing) memcpy(g_vv.edit, v, sizeof g_vv.edit);
}

void CameraVehicleViewEnd(bool save)
{
    float e[3];
    int which;
    char form[160], who[48];
    {
        std::lock_guard<std::mutex> lock(g_vvMutex);
        if (!g_vv.editing) return;
        g_vv.editing = false;
        memcpy(e, g_vv.edit, sizeof e);
        which = g_vv.which;
        strcpy_s(form, g_vv.form);
        strcpy_s(who, g_vv.who);
        if (save && form[0]) { memcpy(g_vv.v[which], e, sizeof e); g_vv.own[which] = true; }
    }
    if (!save || !form[0]) return;
    wchar_t b[96];
    swprintf_s(b, L"%.1f %.1f %.1f", e[0], e[1], e[2]);
    std::wstring sec = who[0] ? VehicleOwnSection(form, who) : VehicleSection(form);   // (item 19: the character's own)
    WritePrivateProfileStringW(sec.c_str(), which ? L"Chase" : L"Seat", b, (ModDir() + L"tfocvr.ini").c_str());
    Log("camera: the vehicle %s saved in [%ls]: %ls (forward up right uu)", which ? "chase camera" : "seat", sec.c_str(), b);
}

bool CameraVehicleViewReset()
{
    char form[160], who[48];
    {
        std::lock_guard<std::mutex> lock(g_vvMutex);
        if (!g_vv.form[0] || (!WeaponsVehicleForm() && !WeaponsTRexForm())) return false;
        strcpy_s(form, g_vv.form);
        strcpy_s(who, g_vv.who);
        g_vv.own[0] = g_vv.own[1] = false;
        g_vv.editing = false;
    }
    // the character's own emptied, Own=1: the global ones for it (not the shared [Vehicle.<form>] - another's)
    std::wstring sec = who[0] ? VehicleOwnSection(form, who) : VehicleSection(form), ini = ModDir() + L"tfocvr.ini";
    WritePrivateProfileStringW(sec.c_str(), nullptr, nullptr, ini.c_str());
    if (who[0]) WritePrivateProfileStringW(sec.c_str(), L"Own", L"1", ini.c_str());
    Log("camera: the vehicle view reset for [%ls] - the global seat and chase camera again", sec.c_str());
    return true;
}
// the head (the middle of the eyes) for the arms' shoulders (body.cpp): world offset from the pawn, axes[0..2] = fwd/right/up
bool CameraHeadPose(float rel[3], float axes[3][3])
{
    if (!g_head.valid || GetTickCount() - g_handTick > 250) return false;
    rel[0] = g_head.rel.x; rel[1] = g_head.rel.y; rel[2] = g_head.rel.z;
    for (int c = 0; c < 3; c++) for (int r = 0; r < 3; r++) axes[c][r] = g_head.rot.m[r][c];
    return true;
}

bool CameraRawHandVel(int hand, float linVelBodyM[3], float angVelBody[3])
{
    if (hand < 0 || hand > 1 || GetTickCount() - g_rawHandVelTick[hand] > 250 || !g_rawHandVelValid[hand]) return false;
    linVelBodyM[0] = g_rawHandVelBodyM[hand].x;
    linVelBodyM[1] = g_rawHandVelBodyM[hand].y;
    linVelBodyM[2] = g_rawHandVelBodyM[hand].z;
    if (angVelBody) {
        angVelBody[0] = g_rawHandAngVelBody[hand].x;
        angVelBody[1] = g_rawHandAngVelBody[hand].y;
        angVelBody[2] = g_rawHandAngVelBody[hand].z;
    }
    return true;
}

bool CameraPawnHorizVel(float velXY[2])
{
    velXY[0] = 0.0f; velXY[1] = 0.0f;
    uintptr_t pawn = CameraFirstPersonPawn();
    if (!pawn || !IsLiveObject(pawn)) return false;
    static int oVel = -2;
    if (oVel == -2) oVel = PropOffset("Engine.Actor.Velocity");
    if (oVel < 0) return false;
    float v[3] = {};
    if (!ReadVec(pawn + oVel, v) || !isfinite(v[0]) || !isfinite(v[1])) return false;
    velXY[0] = v[0];
    velXY[1] = v[1];
    return true;
}

bool CameraAimRotation(int& pitch, int& yaw)
{
    if (!g_aimValid) return false;
    pitch = g_aimPov.pitch; yaw = g_aimPov.yaw;
    return true;
}
bool CameraHeadYaw(float* uu)
{
    if (GetTickCount() - g_fpTick >= 250 || g_scene) return false;
    if (g_head.valid && GetTickCount() - g_handTick < 250) {
        // Singularity-free heading across full -90..+90 deg pitch (looking straight up at a ceiling or straight
        // down at feet while climbing/hanging NEVER gimbal-locks or flips legs back and forth!).
        const float fx = g_head.rot.m[0][0], fy = g_head.rot.m[1][0];
        const float rx = g_head.rot.m[0][1], ry = g_head.rot.m[1][1];
        const float fl = sqrtf(fx * fx + fy * fy);
        const float rl = sqrtf(rx * rx + ry * ry);
        const float wFwd = fminf(fl * fl * 2.0f, 1.0f);
        float hx = 0.0f, hy = 0.0f;
        if (fl > 1e-4f) { hx += (fx / fl) * wFwd; hy += (fy / fl) * wFwd; }
        if (rl > 1e-4f) { hx += (ry / rl) * (1.0f - wFwd); hy += (-rx / rl) * (1.0f - wFwd); }
        if (hx * hx + hy * hy > 1e-6f) {
            float yaw = atan2f(hy, hx) * (65536.0f / 6.28318530718f);
            if (yaw < 0.0f) yaw += 65536.0f;
            *uu = fmodf(yaw, 65536.0f);
            return true;
        }
    }
    *uu = (float)(g_headPov.yaw & 0xFFFF);
    return true;
}
float CameraHeadDrop() { return GetTickCount() - g_fpTick < 250 ? g_headDrop : 0.0f; }
// first person: the eyes' forward offset from the pawn (uu) and the world yaw it is laid along (the room's forward)
bool CameraEyeForward(float* yawUU, float* fwd)
{
    if (GetTickCount() - g_fpTick >= 250 || g_scene || !g_baseInit) return false;
    *yawUU = g_bodyYaw;
    *fwd = g_baseFwd;
    return true;
}
uintptr_t CameraFirstPersonPawn()
{
    return (g_fpPawn && (GetTickCount() - g_fpTick < 250 || g_held) && IsLiveObject(g_fpPawn)) ? g_fpPawn : 0;
}

// The pickup a squeeze of the grip would pull (pull.cpp): its place in the headset's LOCAL space for the dot (vr.cpp)
// - the inverse of the eyes' world = base + body x (XrToUE(local) x scale).
bool CameraWorldToVR(const float w[3], float local[3])
{
    if ((GetTickCount() - g_fpTick >= 250 && !g_held && !CustomCharActive()) || g_scene) return false;   // (held: the base as the pause left it)
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    Vec3 d = CSub(Vec3{ w[0], w[1], w[2] }, g_base), u;
    u.x = body.m[0][0] * d.x + body.m[1][0] * d.y + body.m[2][0] * d.z;   // (body transposed: world -> body axes)
    u.y = body.m[0][1] * d.x + body.m[1][1] * d.y + body.m[2][1] * d.z;
    u.z = body.m[0][2] * d.x + body.m[1][2] * d.y + body.m[2][2] * d.z;
    float s = 1.0f / (CustomCharActive() ? CustomCharCameraWorldScale() : kWorldScale);
    local[0] = u.y * s; local[1] = u.z * s; local[2] = -u.x * s;   // (UE x fwd, y right, z up -> OpenXR)
    return true;
}

bool CameraWorldDirToVR(const float wDir[3], float localDir[3])
{
    if ((GetTickCount() - g_fpTick >= 250 && !g_held && !CustomCharActive()) || g_scene) return false;
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    Vec3 u;
    u.x = body.m[0][0] * wDir[0] + body.m[1][0] * wDir[1] + body.m[2][0] * wDir[2];
    u.y = body.m[0][1] * wDir[0] + body.m[1][1] * wDir[1] + body.m[2][1] * wDir[2];
    u.z = body.m[0][2] * wDir[0] + body.m[1][2] * wDir[1] + body.m[2][2] * wDir[2];
    float lx = u.y, ly = u.z, lz = -u.x;
    float len = sqrtf(lx * lx + ly * ly + lz * lz);
    if (len < 1e-4f) return false;
    localDir[0] = lx / len; localDir[1] = ly / len; localDir[2] = lz / len;
    return true;
}

// The other way (plant.cpp: the det-pack shown by the player): a point of the headset's local space in the world, and
// with point = false a direction (no base, no scale)
bool CameraVRToWorld(const float local[3], float w[3], bool point)
{
    if ((GetTickCount() - g_fpTick >= 250 && !g_held && !CustomCharActive()) || g_scene) return false;
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    float s = point ? (CustomCharActive() ? CustomCharCameraWorldScale() : kWorldScale) : 1.0f;
    Vec3 u = { -local[2] * s, local[0] * s, local[1] * s };   // (OpenXR -> UE x fwd, y right, z up)
    Vec3 o = point ? g_base : Vec3{ 0, 0, 0 };
    w[0] = o.x + body.m[0][0] * u.x + body.m[0][1] * u.y + body.m[0][2] * u.z;
    w[1] = o.y + body.m[1][0] * u.x + body.m[1][1] * u.y + body.m[1][2] * u.z;
    w[2] = o.z + body.m[2][0] * u.x + body.m[2][1] * u.y + body.m[2][2] * u.z;
    return true;
}


static void PullMarkToVR()
{
    auto worldToLocalXR = [&](const float wPos[3], bool point, float outL[3]) {
        Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
        Vec3 d = point ? CSub(Vec3{ wPos[0], wPos[1], wPos[2] }, g_base) : Vec3{ wPos[0], wPos[1], wPos[2] };
        Vec3 u;
        u.x = body.m[0][0] * d.x + body.m[1][0] * d.y + body.m[2][0] * d.z;   // (body transposed: world -> body axes)
        u.y = body.m[0][1] * d.x + body.m[1][1] * d.y + body.m[2][1] * d.z;
        u.z = body.m[0][2] * d.x + body.m[1][2] * d.y + body.m[2][2] * d.z;
        float s = point ? (1.0f / kWorldScale) : 1.0f;
        outL[0] = u.y * s; outL[1] = u.z * s; outL[2] = -u.x * s;   // (UE x fwd, y right, z up -> OpenXR)
    };

    float c[3] = {}, r = 0;
    if (!PullMarkWorld(c, r)) {
        VRSetPullMark(false, c, 0);
    } else {
        float local[3] = {};
        worldToLocalXR(c, true, local);
        VRSetPullMark(true, local, r / kWorldScale);
    }

    for (int h = 0; h < 2; ++h) {
        VRGrabHint hint = {};
        int kind = 0;
        float hw[3] = {}, hn[3] = {}, hrad = 0.0f;
        if (PullHoverHintWorld(h, kind, hw, hn, hrad) && kind >= 1 && kind <= 3) {
            hint.active = true;
            hint.kind = kind;
            hint.radiusM = hrad / kWorldScale;
            worldToLocalXR(hw, true, hint.posLocal);
            worldToLocalXR(hn, false, hint.normLocal);
        }
        VRSetGrabHint(h, hint);
    }
}

// The game's camera is turned at the point the head looks at (kSceneLookDist ahead): it is metres away from the head,
// so the same angle would miss a near target (the drone of the opening). Per axis: an axis pushed 1.5 s without
// turning (the scene does not look around, or it is at its limit) is let go for 5 s.
static const float kSceneLookDist = 5000.0f;   // (nothing hit along the gaze)

// What the gun points at (TWFC-VR's aim hit): a trace along the controller's ray from the hand, ~30 times a second.
// The VR reticle is drawn at that distance, so it sits on the aimed-at thing near or far (nothing hit: kAimTraceDist).
static const float kAimTraceDist = 60000.0f;   // (300 m: a vehicle's or turret's target far off)
static volatile float g_aimHitMeters;
static volatile DWORD g_aimHitTick;
static void UpdateAimHit(uintptr_t pawn, const Vec3& o, const Vec3& dir)
{
    static DWORD at;
    DWORD now = GetTickCount();
    if (now - at < 33) return;
    at = now;
    float a[3] = { o.x + dir.x * 2.0f, o.y + dir.y * 2.0f, o.z + dir.z * 2.0f };
    float b[3] = { o.x + dir.x * kAimTraceDist, o.y + dir.y * kAimTraceDist, o.z + dir.z * kAimTraceDist }, h[3];
    float d = kAimTraceDist;
    // Match the collision filter observed on the game's player weapon traces.
    if (WorldLineHit(pawn, a, b, h, nullptr, 0x228bfu)) {
        float dx = h[0] - o.x, dy = h[1] - o.y, dz = h[2] - o.z;
        d = sqrtf(dx * dx + dy * dy + dz * dz);
    }
    g_aimHitMeters = d / kWorldScale;
    static float logged; static DWORD logAt;
    if (now - logAt > 2000 && fabsf(g_aimHitMeters - logged) > logged * 0.3f + 0.5f) { logAt = now; logged = g_aimHitMeters; Log("camera: aim hits %.1f m away", logged); }
    g_aimHitTick = now;
}
float CameraAimHitMeters() { return GetTickCount() - g_aimHitTick < 250 ? g_aimHitMeters : 0.0f; }

// the game's own FOV in first-person play (VR draws with the headset's): narrowed by its zoom under the sniper's LT.
// The normal one is taken while the lens is not wanted, the zoom once the FOV has settled (the game eases into it):
// how much it magnifies, the ratio of the two FOVs' tangents.
static volatile float g_gameFov, g_normalFov, g_gameZoom;
static volatile DWORD g_gameFovTick;
bool CameraGameZoom(float& magnification) { magnification = g_gameZoom; return GetTickCount() - g_gameFovTick < 250 && g_gameZoom > 1.15f; }

// The player's shots (debug "shotdbg 1" logs them): the game traces a hitscan shot with the world's line check
// (UWorld::SingleLineCheck, what Actor.Trace calls) by the pawn. A long trace of the player's pawn that starts near
// the pawn and runs along the aim starts at the gun hand's aim origin instead (TWFC-VR's turret shot start, for every
// hand weapon), so the shot leaves the controller, not the head. The mod's own traces call the original (pull.cpp).
typedef int(__fastcall* PFN_LineCheck)(void* world, void* edx, uint8_t* hit, void* source, void* unused, const float* end,
                                       const float* start, unsigned flags, const float* extent, void* a, void* b);
static PFN_LineCheck g_origLineCheck;
void* CameraLineCheckOrig() { return (void*)g_origLineCheck; }
static volatile DWORD g_gameTid;
static volatile DWORD g_shotAimTick;     // on foot: g_aimPov is the gun hand's aim (game thread)
static TPOV g_vehicleShot;
static bool g_vehicleShotValid;
bool CameraVehicleShotRotation(int& pitch, int& yaw)
{
    if (!g_vehicleShotValid || GetTickCount() - g_shotAimTick >= 250) return false;
    pitch = g_vehicleShot.pitch; yaw = g_vehicleShot.yaw;
    return true;
}
static inline float CamDot(const Vec3& u, const Vec3& v) { return u.x * v.x + u.y * v.y + u.z * v.z; }
static inline Vec3 CamAdd(const Vec3& u, const Vec3& v) { return { u.x + v.x, u.y + v.y, u.z + v.z }; }
static inline Vec3 CamSub(const Vec3& u, const Vec3& v) { return { u.x - v.x, u.y - v.y, u.z - v.z }; }
static inline Vec3 CamScl(const Vec3& u, float k) { return { u.x * k, u.y * k, u.z * k }; }
static inline float CamLen(const Vec3& u) { return sqrtf(CamDot(u, u)); }
static inline Vec3 CamNrm(const Vec3& u) { float l = CamLen(u); return l > 1e-6f ? CamScl(u, 1.0f / l) : Vec3{ 1.0f, 0.0f, 0.0f }; }

static bool IntersectSegCapsule(const Vec3& S, const Vec3& D, const BodyBossCapsule& cap,
                                float& outT, Vec3& outP, Vec3& outN)
{
    const Vec3 A = { cap.a[0], cap.a[1], cap.a[2] };
    const Vec3 B = { cap.b[0], cap.b[1], cap.b[2] };
    const float r = cap.r;
    const float r2 = r * r;
    const float dd = CamDot(D, D);
    if (dd < 1e-8f) return false;

    bool hitAny = false;
    float bestT = 2.0f;
    Vec3 bestN = { 0.0f, 0.0f, 1.0f };

    auto testSphere = [&](const Vec3& C) {
        Vec3 oc = CamSub(S, C);
        float c_q = CamDot(oc, oc) - r2;
        float b_q = CamDot(oc, D);
        if (c_q <= 0.0f) {
            if (0.0f < bestT) {
                bestT = 0.0f;
                bestN = (CamLen(oc) > 1e-4f) ? CamNrm(oc) : CamScl(CamNrm(D), -1.0f);
                hitAny = true;
            }
            return;
        }
        float disc = b_q * b_q - dd * c_q;
        if (disc < 0.0f) return;
        float t = (-b_q - sqrtf(disc)) / dd;
        if (t >= 0.0f && t <= 1.0f && t < bestT) {
            Vec3 hp = CamAdd(S, CamScl(D, t));
            Vec3 n = CamSub(hp, C);
            bestT = t;
            bestN = (CamLen(n) > 1e-4f) ? CamNrm(n) : CamScl(CamNrm(D), -1.0f);
            hitAny = true;
        }
    };

    testSphere(A);
    testSphere(B);

    Vec3 ab = CamSub(B, A);
    float ab2 = CamDot(ab, ab);
    if (ab2 > 1e-4f) {
        Vec3 m = CamSub(S, A);
        float nd = CamDot(ab, D);
        float mn = CamDot(m, ab);
        float md = CamDot(m, D);
        float mm = CamDot(m, m);
        float a_q = ab2 * dd - nd * nd;
        float b_q = ab2 * md - mn * nd;
        float c_q = ab2 * (mm - r2) - mn * mn;
        if (c_q <= 0.0f && mn >= 0.0f && mn <= ab2) {
            if (0.0f < bestT) {
                Vec3 axPt = CamAdd(A, CamScl(ab, mn / ab2));
                Vec3 n = CamSub(S, axPt);
                bestT = 0.0f;
                bestN = (CamLen(n) > 1e-4f) ? CamNrm(n) : CamScl(CamNrm(D), -1.0f);
                hitAny = true;
            }
        } else if (a_q > 1e-5f) {
            float disc = b_q * b_q - a_q * c_q;
            if (disc >= 0.0f) {
                float t = (-b_q - sqrtf(disc)) / a_q;
                if (t >= 0.0f && t <= 1.0f && t < bestT) {
                    float u = mn + t * nd;
                    if (u >= 0.0f && u <= ab2) {
                        Vec3 hp = CamAdd(S, CamScl(D, t));
                        Vec3 axPt = CamAdd(A, CamScl(ab, u / ab2));
                        Vec3 n = CamSub(hp, axPt);
                        bestT = t;
                        bestN = (CamLen(n) > 1e-4f) ? CamNrm(n) : CamScl(CamNrm(D), -1.0f);
                        hitAny = true;
                    }
                }
            }
        }
    }
    if (!hitAny) return false;
    outT = bestT;
    outP = CamAdd(S, CamScl(D, bestT));
    outN = bestN;
    return true;
}

int g_shotDbg;                           // debug "shotdbg <0|1>"
int g_shotMove = -1;                     // debug "shotmove <0|1>" (-1: ShotFromHand)
static int __fastcall HookLineCheck(void* world, void* edx, uint8_t* hit, void* source, void* unused, const float* end,
                                    const float* start, unsigned flags, const float* extent, void* a, void* b)
{
    uintptr_t pawn = g_playerPawn;
    const bool onTurret = pawn && WeaponsMountedTurret(pawn);
    if (!pawn || GetCurrentThreadId() != g_gameTid || g_fp.location <= 0)
        return g_origLineCheck(world, edx, hit, source, unused, end, start, flags, extent, a, b);
    static int oWepLc = -2;
    if (oWepLc == -2) oWepLc = PropOffset("Engine.Pawn.weapon");
    uintptr_t curWepLc = (oWepLc > 0) ? ReadU32(pawn + oWepLc) : 0;
    const bool isWepTrace = (flags == 0x228bfu || (flags & 0x20087u) == 0x20087u);
    const bool wepZeroExt = !extent || (fabsf(extent[0]) < 1.0f && fabsf(extent[1]) < 1.0f && fabsf(extent[2]) < 1.0f);
    const bool fromCurWep = curWepLc && (uintptr_t)source == curWepLc && isWepTrace && wepZeroExt;
    if (!onTurret && (uintptr_t)source != pawn && !fromCurWep)
        return g_origLineCheck(world, edx, hit, source, unused, end, start, flags, extent, a, b);
    float s2[3], e2[3], l[3], len = 0.0f, along = 0.0f, fromPawn = 1e9f;
    bool moved = false, fresh = GetTickCount() - g_shotAimTick < 250;
    __try {
        const float* p = (const float*)(pawn + g_fp.location);
        float d[3] = { start[0] - p[0], start[1] - p[1], start[2] - p[2] };
        fromPawn = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        for (int k = 0; k < 3; k++) l[k] = end[k] - start[k];
        len = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
        const TPOV& refPov = (fresh && g_vehicleShotValid && !onTurret) ? g_vehicleShot : g_aimPov;
        Vec3 steerDir = RotatorToMat(g_aimPov.pitch, g_aimPov.yaw, 0).col(0);
        float alongSteer = len > 0.0f ? (l[0] * steerDir.x + l[1] * steerDir.y + l[2] * steerDir.z) / len : 0.0f;
        Vec3 ad = RotatorToMat(refPov.pitch, refPov.yaw, 0).col(0);
        along = len > 0.0f ? (l[0] * ad.x + l[1] * ad.y + l[2] * ad.z) / len : 0.0f;
        float o[3] = { start[0] - refPov.x, start[1] - refPov.y, start[2] - refPov.z };
        float t = o[0] * ad.x + o[1] * ad.y + o[2] * ad.z;
        float q[3] = { o[0] - ad.x * t, o[1] - ad.y * t, o[2] - ad.z * t };
        bool offRay = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] > 25.0f || t < -1.0f;
        if (onTurret) {
            if (fresh && len > 1500.0f && along > 0.90f && fromPawn < 1500.0f && t < 0.0f) {
                s2[0] = g_aimPov.x; s2[1] = g_aimPov.y; s2[2] = g_aimPov.z;
                e2[0] = s2[0] + ad.x * len; e2[1] = s2[1] + ad.y * len; e2[2] = s2[2] + ad.z * len;
                moved = true;
            }
        } else {
            int on = g_shotMove >= 0 ? g_shotMove : g_cfg.shotFromHand;
            const float maxFromPawn = 400.0f * fmaxf(1.0f, kWorldScale / 200.0f);
            const bool isWepTrace = (flags == 0x228bfu || (flags & 0x20087u) == 0x20087u);
            const float minLen = (BodyIsBruticus() || WeaponsTRexForm()) ? 600.0f : isWepTrace ? 180.0f : 5000.0f;
            const float minAlong = isWepTrace ? 0.85f : 0.995f;
            bool aimed = on && fresh && len > minLen && along > minAlong && fromPawn < maxFromPawn;
            if (fresh && g_vehicleShotValid && flags == 0x228bf && len > minLen && fromPawn < maxFromPawn && alongSteer > 0.995f) {
                Vec3 shot = RotatorToMat(g_vehicleShot.pitch, g_vehicleShot.yaw, 0).col(0);
                s2[0] = g_vehicleShot.x; s2[1] = g_vehicleShot.y; s2[2] = g_vehicleShot.z;
                e2[0] = s2[0] + shot.x * len; e2[1] = s2[1] + shot.y * len; e2[2] = s2[2] + shot.z * len;
                moved = true;
                aimed = false;
            }
            // the game's own start a step ahead along the ray stays - unless a wall is in that step (the barrel at a
            // wall: the trace jumped past it and the shot went through)
            float ao[3] = { refPov.x, refPov.y, refPov.z }, wt;
            if (aimed && !offRay && !fromCurWep && t > 1.0f && WorldWallHit(pawn, ao, start, &wt)) offRay = true;
            if (aimed && offRay) {
                s2[0] = refPov.x; s2[1] = refPov.y; s2[2] = refPov.z;
                if (along > 0.99f) {
                    for (int k = 0; k < 3; k++) e2[k] = s2[k] + l[k];
                } else {
                    e2[0] = s2[0] + ad.x * len; e2[1] = s2[1] + ad.y * len; e2[2] = s2[2] + ad.z * len;
                }
                moved = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { moved = false; }
    const float* s0 = start;
    if (moved) { start = s2; end = e2; }
    int r = g_origLineCheck(world, edx, hit, source, unused, end, start, flags, extent, a, b);
    if (onTurret && r == 0 && hit && len > 1000.0f) {
        __try {
            if (!moved) {
                for (int k = 0; k < 3; k++) { s2[k] = start[k]; e2[k] = end[k]; }
            }
            float dir[3] = { l[0] / len, l[1] / len, l[2] / len };
            for (int step = 0; step < 3 && r == 0; ++step) {
                uintptr_t hitActor = *(uintptr_t*)(hit + 4);
                if (!WeaponsIsTurretPart(pawn, hitActor)) break;
                const float* hp = (const float*)(hit + 8);
                for (int k = 0; k < 3; k++) s2[k] = hp[k] + dir[k] * 140.0f;
                r = g_origLineCheck(world, edx, hit, source, unused, e2, s2, flags, extent, a, b);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    if ((flags & 0x0001u) && len > 60.0f && hit && BossModeIsMatchActive() && !BossModeLocalIsBoss()) {
        bool smallExtent = true;
        __try {
            if (extent) smallExtent = (fabsf(extent[0]) <= 8.0f && fabsf(extent[1]) <= 8.0f && fabsf(extent[2]) <= 8.0f);
        } __except (EXCEPTION_EXECUTE_HANDLER) { smallExtent = false; }
        if (smallExtent) {
            BodyBossCapsule caps[24];
            uintptr_t bossPawn = 0;
            const int capN = BodyGetBossHitCapsules(caps, 24, bossPawn);
            if (capN > 0 && bossPawn && bossPawn != pawn && IsLiveObject(bossPawn)) {
                __try {
                    const Vec3 S = { start[0], start[1], start[2] };
                    const Vec3 D = { end[0] - start[0], end[1] - start[1], end[2] - start[2] };
                    float bestT = 2.0f;
                    Vec3 bestP = {}, bestN = {};
                    bool capHit = false;
                    for (int ci = 0; ci < capN; ++ci) {
                        float ct = 2.0f;
                        Vec3 cp = {}, cn = {};
                        if (IntersectSegCapsule(S, D, caps[ci], ct, cp, cn) && ct < bestT) {
                            bestT = ct; bestP = cp; bestN = cn; capHit = true;
                        }
                    }
                    // If engine hit Bruticus's big 260-uu cylinder in empty air (between legs/beside head), step through
                    if (r == 0 && *(uintptr_t*)(hit + 4) == bossPawn && !capHit) {
                        float dLen = CamLen(D);
                        Vec3 dir = dLen > 1e-4f ? CamScl(D, 1.0f / dLen) : Vec3{ 1.0f, 0.0f, 0.0f };
                        float stepS[3] = {}, stepE[3] = { end[0], end[1], end[2] };
                        for (int step = 0; step < 3 && r == 0 && *(uintptr_t*)(hit + 4) == bossPawn; ++step) {
                            const float* hp = (const float*)(hit + 8);
                            for (int k = 0; k < 3; k++) stepS[k] = hp[k] + (&dir.x)[k] * 28.0f;
                            float rem2 = 0.0f;
                            for (int k = 0; k < 3; k++) { float df = stepE[k] - stepS[k]; rem2 += df * df; }
                            if (rem2 < 100.0f) {
                                r = 1;
                                *(uintptr_t*)(hit + 0x04) = 0;
                                *(int32_t*)(hit + 0x24) = -1;
                                *(uintptr_t*)(hit + 0x28) = 0;
                                *(uintptr_t*)(hit + 0x2C) = 0;
                                *(uintptr_t*)(hit + 0x30) = 0;
                                *(uint32_t*)(hit + 0x34) = 0;
                                *(uint32_t*)(hit + 0x38) = 0;
                                *(int32_t*)(hit + 0x3C) = -1;
                                *(uint32_t*)(hit + 0x40) = 0;
                                break;
                            }
                            r = g_origLineCheck(world, edx, hit, source, unused, stepE, stepS, flags, extent, a, b);
                        }
                    }
                    // Apply closer or outstretched-limb/head 3D capsule surface hit
                    if (capHit) {
                        const float origT = (r == 0) ? *(float*)(hit + 0x20) : 2.0f;
                        const bool hitBossCyl = (r == 0 && *(uintptr_t*)(hit + 4) == bossPawn);
                        if (hitBossCyl || r != 0 || bestT < origT) {
                            static int oColComp = -2;
                            if (oColComp == -2) oColComp = PropOffset("Engine.Actor.CollisionComponent");
                            uintptr_t colComp = (oColComp >= 0) ? ReadU32(bossPawn + oColComp) : 0;
                            *(uintptr_t*)(hit + 0x04) = bossPawn;
                            *(float*)(hit + 0x08) = bestP.x;
                            *(float*)(hit + 0x0C) = bestP.y;
                            *(float*)(hit + 0x10) = bestP.z;
                            *(float*)(hit + 0x14) = bestN.x;
                            *(float*)(hit + 0x18) = bestN.y;
                            *(float*)(hit + 0x1C) = bestN.z;
                            *(float*)(hit + 0x20) = bestT;
                            *(int32_t*)(hit + 0x24) = -1;        // Item = INDEX_NONE
                            *(uintptr_t*)(hit + 0x28) = 0;       // Material = nullptr
                            *(uintptr_t*)(hit + 0x2C) = 0;       // PhysMaterial = nullptr
                            *(uintptr_t*)(hit + 0x30) = colComp; // Component = CollisionComponent (or nullptr)
                            *(uint32_t*)(hit + 0x34) = 0;        // BoneName = NAME_None (never pair non-SkelMesh with BoneName!)
                            *(uint32_t*)(hit + 0x38) = 0;
                            *(int32_t*)(hit + 0x3C) = -1;        // LevelIndex = INDEX_NONE
                            *(uint32_t*)(hit + 0x40) = 0;
                            r = 0;
                        }
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
        }
    }
    if (!g_shotDbg || len < 1000.0f) return r;
    static struct { unsigned flags; DWORD at; int n; } kinds[8];
    DWORD now = GetTickCount();
    int ki = 0;
    while (ki < 7 && kinds[ki].flags && kinds[ki].flags != flags) ki++;
    kinds[ki].flags = flags;
    if (now - kinds[ki].at > 1000) { kinds[ki].at = now; kinds[ki].n = 0; }
    if (++kinds[ki].n > 3) return r;
    __try {
        char what[160] = "clear";
        if (!r && hit) {
            uint8_t* ha = *(uint8_t**)(hit + 4);
            const float* hl = (const float*)(hit + 8);
            char hn[80] = "-";
            if (ha) ObjName((uintptr_t)ha, hn, sizeof hn);
            float hd[3] = { hl[0] - start[0], hl[1] - start[1], hl[2] - start[2] };
            sprintf_s(what, "hit %s at %.0f", hn, sqrtf(hd[0] * hd[0] + hd[1] * hd[1] + hd[2] * hd[2]));
        } else if (!r) {
            strcpy_s(what, "hit");
        }
        Log("shotdbg: flags %x len %.0f from %.0f %.0f %.0f (%.0f from the pawn) along aim %.3f%s: %s | aim %.0f %.0f %.0f "
            "head %.0f %.0f %.0f%s", flags, len, s0[0], s0[1], s0[2], fromPawn, along, moved ? " -> moved to the hand" : "",
            what, g_aimPov.x, g_aimPov.y, g_aimPov.z, g_headPov.x, g_headPov.y, g_headPov.z, fresh ? "" : " (no aim)");
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}

static void UpdatePlayerProjectileRoll(uintptr_t pawn)
{
    struct TrackedProj { uintptr_t actor; uintptr_t cls; uint32_t name04; uint32_t idx18; int rollUU; DWORD bornTick; };
    static TrackedProj s_proj[24] = {};
    static uintptr_t s_lastPawn = 0;
    static DWORD s_scanUntil = 0;
    static DWORD s_lastScanAt = 0;
    static uintptr_t s_projCls = 0;
    static int oInst = -2, oRot = -2, oRotRate = -2, oComps = -2, oHidden = -2, oLoc = -2, oVel = -2;
    static uint32_t mHidden = 0;
    static DWORD s_loggedAt = 0;
    static char s_loggedCls[64] = {};
    static uintptr_t s_cidCls[0x2000] = {};
    static int8_t s_cidIsProj[0x2000] = {};

    const DWORD now = GetTickCount();
    if (!pawn || pawn != s_lastPawn) {
        memset(s_proj, 0, sizeof s_proj);
        s_lastPawn = pawn;
        s_scanUntil = 0;
        s_lastScanAt = 0;
        if (!pawn) return;
    }

    static bool s_trigWasDown = false;
    static unsigned s_lastProjShot = 0;
    XINPUT_GAMEPAD pad = {};
    const bool trigDown = VRGetPad(pad) && pad.bRightTrigger > 20;
    unsigned curProjShot = WeaponsShotCount();
    const bool shotFired = (curProjShot != s_lastProjShot);
    s_lastProjShot = curProjShot;
    if (trigDown || s_trigWasDown || WeaponsAnimActive() || shotFired)
        s_scanUntil = now + 1200u;
    s_trigWasDown = trigDown;

    for (int i = 0; i < 24; ++i) {
        if (!s_proj[i].actor) continue;
        if (!SameLiveObject(s_proj[i].actor, s_proj[i].cls, s_proj[i].name04, s_proj[i].idx18) || now - s_proj[i].bornTick > 8000u)
            s_proj[i] = {};
    }

    bool anyActive = false;
    for (int i = 0; i < 24; ++i) if (s_proj[i].actor) { anyActive = true; break; }
    if (!anyActive && now >= s_scanUntil) return;

    if (!s_projCls || !IsLiveObject(s_projCls)) s_projCls = FindObject("Engine.Projectile");
    if (oInst == -2) {
        oInst = PropOffset("Engine.Actor.Instigator");
        oRot = PropOffset("Engine.Actor.Rotation");
        oRotRate = PropOffset("Engine.Actor.RotationRate");
        oComps = PropOffset("Engine.Actor.Components");
        oHidden = PropOffset("Engine.Actor.bHidden", &mHidden);
        oLoc = PropOffset("Engine.Actor.Location");
        oVel = PropOffset("Engine.Actor.Velocity");
    }
    if (!s_projCls || oInst < 0 || oRot < 0) return;

    if (now < s_scanUntil && ((shotFired && (now - s_lastScanAt >= 50u)) || (now - s_lastScanAt >= 120u))) {
        s_lastScanAt = now;
        char wname[96] = {};
        WeaponsInHandName(wname, sizeof wname);
        if (!strstr(wname, "FlameThrower")) {
            static int oWep = -2, oSimProjs = -2;
            if (oWep == -2) {
                oWep = PropOffset("Engine.Pawn.weapon");
                oSimProjs = PropOffset("TransContent.TnWeaponSawblade._SimulationProjectiles");
            }
            uintptr_t simPtrs[8] = {};
            int simN = 0;
            uintptr_t curWep = (oWep > 0) ? ReadU32(pawn + oWep) : 0;
            if (curWep && IsLiveObject(curWep) && oSimProjs > 0 && strstr(wname, "Sawblade")) {
                uintptr_t sd = ReadU32(curWep + oSimProjs);
                uint32_t sn = ReadU32(curWep + oSimProjs + 4);
                for (uint32_t si = 0; sd >= 0x10000 && si < sn && simN < 8; ++si) {
                    uintptr_t sp = ReadU32(sd + si * 4);
                    if (sp) simPtrs[simN++] = sp;
                }
            }
            struct ScanCtx {
                uintptr_t pawn, projCls;
                int oInst, oHidden, oLoc, oRot, oVel, oComps;
                uint32_t mHidden;
                TrackedProj* proj;
                int rollUU;
                DWORD now;
                bool skipGrenade;
                bool hasMuzzle;
                float muzzleW[3];
                float aimTgtW[3];
                float pawnLoc[3];
                float maxDist2;
                uintptr_t* simPtrs;
                int simN;
                char* loggedCls;
                DWORD* loggedAt;
                uintptr_t* cidCls;
                int8_t* cidIsProj;
            };
            float muzW[3] = {}, pLoc[3] = {};
            bool hasMuz = BodyWeaponMuzzleWorld(muzW);
            if (oLoc > 0) ReadMem(pawn + oLoc, pLoc, 12);
            Vec3 aDir = RotatorToMat(g_aimPov.pitch, g_aimPov.yaw, 0).col(0);
            float hitDist = fminf(fmaxf(g_aimHitMeters * kWorldScale, 45.0f), 12000.0f);
            float tgtW[3] = { g_aimPov.x + aDir.x * hitDist, g_aimPov.y + aDir.y * hitDist, g_aimPov.z + aDir.z * hitDist };
            const float maxD = fmaxf(380.0f, 1.65f * kWorldScale);
            ScanCtx ctx = { pawn, s_projCls, oInst, oHidden, oLoc, oRot, oVel, oComps, mHidden, s_proj, g_aimPov.roll, now, GrenadeHeld(),
                      hasMuz, { muzW[0], muzW[1], muzW[2] }, { tgtW[0], tgtW[1], tgtW[2] }, { pLoc[0], pLoc[1], pLoc[2] }, maxD * maxD,
                      simPtrs, simN, s_loggedCls, &s_loggedAt, s_cidCls, s_cidIsProj };

            ForEachActor([](uintptr_t a, void* p) -> bool {
                ScanCtx& c = *(ScanCtx*)p;
                if (a < 0x10000 || (a & 3)) return true;
                for (int si = 0; si < c.simN; ++si) if (c.simPtrs[si] == a) return true;
                uint16_t cid = (uint16_t)(ReadU32(a + 0x14) & 0x1FFFu);
                uintptr_t cls = ClassByIdFast(cid);
                if (!cls) return true;
                if (c.cidCls[cid] != cls) {
                    c.cidIsProj[cid] = IsA(a, c.projCls) ? 1 : 0;
                    c.cidCls[cid] = cls;
                }
                if (c.cidIsProj[cid] != 1) return true;
                if (ReadU32(a + c.oInst) != c.pawn) return true;
                if (c.oHidden >= 0 && c.mHidden && (ReadU32(a + c.oHidden) & c.mHidden)) return true;
                for (int i = 0; i < 24; ++i) if (c.proj[i].actor == a) return true;
                if (c.skipGrenade) {
                    char cn[64] = {};
                    if (ObjName(cls, cn, sizeof cn) && (strstr(cn, "Grenade") || strstr(cn, "Detpack"))) return true;
                }
                int slot = -1;
                for (int i = 0; i < 24; ++i) if (!c.proj[i].actor) { slot = i; break; }
                if (slot < 0) {
                    DWORD oldest = c.now + 1u;
                    for (int i = 0; i < 24; ++i) if (c.proj[i].bornTick < oldest) { oldest = c.proj[i].bornTick; slot = i; }
                }
                if (slot >= 0) {
                    c.proj[slot] = { a, cls, ReadU32(a + 0x04), ReadU32(a + 0x18), c.rollUU, c.now };
                    char cn[64] = {};
                    ObjName(cls, cn, sizeof cn);
                    // Snap freshly spawned weapon projectiles directly onto the live 3D barrel muzzle tip!
                    if (c.hasMuzzle && c.oLoc > 0 && !strstr(cn, "Grenade") && !strstr(cn, "Detpack")) {
                        float pl[3] = {};
                        if (ReadMem(a + c.oLoc, pl, 12)) {
                            float dx = pl[0] - c.pawnLoc[0], dy = pl[1] - c.pawnLoc[1], dz = pl[2] - c.pawnLoc[2];
                            if (dx * dx + dy * dy + dz * dz < c.maxDist2) {
                                __try {
                                    float* locPtr = (float*)(a + c.oLoc);
                                    locPtr[0] = c.muzzleW[0]; locPtr[1] = c.muzzleW[1]; locPtr[2] = c.muzzleW[2];
                                    if (c.oVel > 0) {
                                        float* velPtr = (float*)(a + c.oVel);
                                        float spd = sqrtf(velPtr[0] * velPtr[0] + velPtr[1] * velPtr[1] + velPtr[2] * velPtr[2]);
                                        if (spd > 50.0f) {
                                            float tx = c.aimTgtW[0] - c.muzzleW[0];
                                            float ty = c.aimTgtW[1] - c.muzzleW[1];
                                            float tz = c.aimTgtW[2] - c.muzzleW[2];
                                            float tl = sqrtf(tx * tx + ty * ty + tz * tz);
                                            if (tl > 10.0f) {
                                                float vx = tx / tl, vy = ty / tl, vz = tz / tl;
                                                velPtr[0] = vx * spd;
                                                velPtr[1] = vy * spd;
                                                velPtr[2] = vz * spd;
                                                if (c.oRot >= 0) {
                                                    const float rad2uu = 65536.0f / 6.2831853f;
                                                    int* rPtr = (int*)(a + c.oRot);
                                                    rPtr[0] = (int)lrintf(atan2f(vz, sqrtf(vx * vx + vy * vy)) * rad2uu) & 0xFFFF;
                                                    rPtr[1] = (int)lrintf(atan2f(vy, vx) * rad2uu) & 0xFFFF;
                                                    rPtr[2] = c.rollUU;
                                                }
                                            }
                                        }
                                    }
                                    if (c.oComps >= 0) {
                                        uintptr_t cData = ReadU32(a + c.oComps);
                                        uint32_t cNum = ReadU32(a + c.oComps + 4);
                                        for (uint32_t ci = 0; cData >= 0x10000 && ci < cNum && ci < 32; ++ci) {
                                            uintptr_t comp = ReadU32(cData + ci * 4);
                                            if (comp && IsLiveObject(comp)) *(volatile uint32_t*)(comp + 0x38) |= 0x04u;
                                        }
                                    }
                                } __except (EXCEPTION_EXECUTE_HANDLER) {}
                            }
                        }
                    }
                    if (strcmp(c.loggedCls, cn) != 0 || c.now - *c.loggedAt > 3000u) {
                        strcpy_s(c.loggedCls, 64, cn);
                        *c.loggedAt = c.now;
                        Log("camera: projectile roll applied (%s: roll=%.1f deg)", cn,
                            (short)(uint16_t)(c.rollUU & 0xFFFF) * kUURotToRad * 57.2958f);
                    }
                }
                return true;
            }, &ctx);
        }
    }

    for (int i = 0; i < 24; ++i) {
        TrackedProj& tp = s_proj[i];
        if (!tp.actor || !SameLiveObject(tp.actor, tp.cls, tp.name04, tp.idx18)) { tp = {}; continue; }
        if (oRotRate >= 0) {
            int rr[3] = {};
            if (ReadMem(tp.actor + oRotRate, rr, sizeof rr)) {
                if (abs(rr[0]) >= 500 || abs(rr[1]) >= 500 || abs(rr[2]) >= 500) continue;
            }
        }
        int rot[3] = {};
        if (!ReadMem(tp.actor + oRot, rot, sizeof rot)) continue;
        if (rot[2] != tp.rollUU || now - tp.bornTick < 150u) {
            CamSafeWriteI32(tp.actor + oRot + 8, tp.rollUU);
            if (oComps >= 0) {
                uintptr_t cData = ReadU32(tp.actor + oComps);
                uint32_t cNum = ReadU32(tp.actor + oComps + 4);
                for (uint32_t ci = 0; cData >= 0x10000 && ci < cNum && ci < 32; ++ci) {
                    uintptr_t comp = ReadU32(cData + ci * 4);
                    if (!comp || !IsLiveObject(comp)) continue;
                    CamSafeWriteU32(comp + 0x38, ReadU32(comp + 0x38) | 0x04u);
                }
            }
        }
    }
}

static Vec3 g_lastHeadWorldOff = {};
static float g_lastHeadMidXr[3] = {};
static Mat3 g_immTiltWorld = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static float g_immTiltDeg = 0.0f;

// A world point in the headset's LOCAL space (the inverse of the eyes' world = base + body x (XrToUE(local) x scale))
static void WorldToVR(const Vec3& w, float out[3])
{
    Mat3 bodyLevel = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    const bool useImm = (g_cfg.immersiveHeadRot || g_cfg.immersiveVehicle) && g_immTiltDeg > 0.01f;
    Mat3 body = useImm ? Mul(g_immTiltWorld, bodyLevel) : bodyLevel;
    Vec3 orig = useImm ? CAdd(g_base, g_lastHeadWorldOff) : g_base;
    Vec3 d = CSub(w, orig), u;
    u.x = body.m[0][0] * d.x + body.m[1][0] * d.y + body.m[2][0] * d.z;   // (body transposed: world -> body axes)
    u.y = body.m[0][1] * d.x + body.m[1][1] * d.y + body.m[2][1] * d.z;
    u.z = body.m[0][2] * d.x + body.m[1][2] * d.y + body.m[2][2] * d.z;
    float s = 1.0f / kWorldScale;
    out[0] = u.y * s; out[1] = u.z * s; out[2] = -u.x * s;   // (UE x fwd, y right, z up -> OpenXR)
    if (useImm) {
        out[0] += g_lastHeadMidXr[0];
        out[1] += g_lastHeadMidXr[1];
        out[2] += g_lastHeadMidXr[2];
    }
}

// Where the shots really go in a vehicle (its aim ray, the gaze's with VehicleHeadAim) or on a turret (the barrels'
// line, not the controller's): the VR reticle sits on that point, at its depth (vr.cpp)
static std::mutex g_retMutex;
static float g_retLocal[3];
static DWORD g_retTick;
static void SetReticlePoint(const Vec3& o, const Vec3& dir)
{
    float hm = CameraAimHitMeters();
    float d = hm > 0.0f ? hm * kWorldScale : kAimTraceDist;
    float l[3];
    WorldToVR(CAdd(o, CScl(dir, d)), l);
    std::lock_guard<std::mutex> lock(g_retMutex);
    memcpy(g_retLocal, l, sizeof l);
    g_retTick = GetTickCount();
}
bool CameraReticlePoint(float local[3])
{
    std::lock_guard<std::mutex> lock(g_retMutex);
    if (GetTickCount() - g_retTick > 200) return false;
    memcpy(local, g_retLocal, sizeof g_retLocal);
    return true;
}
static uintptr_t g_sceneLookPawn;
static struct {
    bool on, loop, user;   // loop: the stick turned what the view follows - its yaw left alone for the rest of the scene
    bool dead[2];
    int last[2], stuck[2];
    float pushed[2], moved[2], run[2], frames[2], e0[2], base0;
    DWORD at[2];
} g_sceneLook;

// A scene's look-around camera (TnLookAroundCameraActor: the opening's "look at the light"): its view is its Rotation
// + InputRotation, the stick moves InputRotation within the Look*Constraint degrees. The head's aim is written there.
enum { kLacLoc = 0xE4, kLacRot = 0xF0, kLacUp = 0x2D4, kLacDown = 0x2D8, kLacLeft = 0x2DC, kLacRight = 0x2E0, kLacInput = 0x2EC };
static uintptr_t LookAroundCamera(uintptr_t cam)
{
    static uintptr_t cls, last;
    static DWORD clsTryAt;
    if (!cls) {
        DWORD now = GetTickCount();
        if (clsTryAt && now - clsTryAt < 10000) return 0;
        clsTryAt = now ? now : 1;
        cls = FindObject("TnLookAroundCameraActor", FindObject("Class"));
        if (!cls) return 0;
    }
    uintptr_t o = cam ? ReadU32(cam + 0x33C) : 0;   // (Camera.ViewTarget.Target)
    if (o && (!IsLiveObject(o) || ObjClass(o) != cls)) o = 0;
    if (o != last) {
        last = o;
        char p[256] = "-";
        if (o) ObjPath(o, p, sizeof p);
        Log("camera: the scene looks around with %s", p);
        if (o) {
            float lim[4] = {};
            if (ReadMem(o + kLacUp, lim, sizeof lim))
                Log("camera: (its limits: left %.0f right %.0f up %.0f down %.0f deg)", lim[2], lim[3], lim[0], lim[1]);
        }
    }
    return o;
}

// The scene's "look at it" targets (Trigger_LOS: its SeqEvent_LOS fires with the game's camera within a few degrees).
// They sit near the game's camera, far from the head: a gaze that passes near one (seen from the head) aims the
// game's camera right at it. The nearest to the gaze within kLosSnapDeg; false = none.
static const float kLosSnapDeg = 15.0f;
static bool LosTarget(const TPOV& game, const TPOV& head, const Vec3& d, float out[3])
{
    static uintptr_t cls;
    static uintptr_t list[16];
    static int n;
    static DWORD scanAt;
    DWORD now = GetTickCount();
    static DWORD clsTriedAt;
    if (!cls && (!clsTriedAt || now - clsTriedAt > 5000)) {   // (a by-name lookup: not every frame)
        clsTriedAt = now;
        cls = FindObject("Trigger_LOS", FindObject("Class"));
    }
    if (!cls) return false;
    // Rescanned every 3 s (levels stream in and out), a slice per frame: a full GObjects pass at once took ~390 ms
    // of the game thread (a hitch every 3 s). ObjRun reads the pointers in one go and one class id per object.
    static uint32_t cursor;
    static bool scanning;
    static uintptr_t next[16];
    static int nextN;
    static uint16_t losId = 0xFFFF;   // Trigger_LOS's class id (checked each round: ids are reused after loads)
    static uint8_t idChecked[0x2000];  // ids already compared with cls this round (while losId is unknown)
    if (!scanning && now - scanAt > 3000) {
        scanning = true;
        cursor = 0;
        nextN = 0;
        if (losId < 0x2000 && ClassById(losId) != cls) losId = 0xFFFF;
        memset(idChecked, 0, sizeof idChecked);
    }
    if (scanning) {
        static LARGE_INTEGER freq;
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        LARGE_INTEGER start, t;
        QueryPerformanceCounter(&start);
        static uintptr_t objs[512];
        static uint16_t ids[512];
        uint32_t total = ObjCount();
        for (;;) {
            uint32_t got = cursor < total ? ObjRun(cursor, 512, objs, ids) : 0;
            if (!got) {
                scanning = false;
                scanAt = now;
                memcpy(list, next, sizeof list);
                n = nextN;
                break;
            }
            for (uint32_t k = 0; k < got && nextN < 16; k++) {
                uint16_t id = ids[k];
                if (id >= 0x2000) continue;
                if (losId == 0xFFFF && !idChecked[id]) {
                    idChecked[id] = 1;
                    if (ClassById(id) == cls) losId = id;
                }
                if (id == losId) next[nextN++] = objs[k];
            }
            cursor += got;
            QueryPerformanceCounter(&t);
            if (t.QuadPart - start.QuadPart > freq.QuadPart / 1000) break;   // 1 ms per frame
        }
    }
    float best = kLosSnapDeg, nearA = 999.0f, nearLen = 0;
    uintptr_t nearO = 0;
    float nl3[3] = {};
    bool got = false;
    for (int i = 0; i < n; i++) {
        if (!list[i] || !IsLiveObject(list[i]) || ObjClass(list[i]) != cls) continue;
        float l[3] = {};
        if (!ReadMem(list[i] + kLacLoc, l, sizeof l)) continue;
        float gx = l[0] - game.x, gy = l[1] - game.y, gz = l[2] - game.z;
        if (l[0] == 0 && l[1] == 0 && l[2] == 0) continue;   // (the class default)
        if (gx * gx + gy * gy + gz * gz > 3000.0f * 3000.0f) continue;
        float hx = l[0] - head.x, hy = l[1] - head.y, hz = l[2] - head.z, len = sqrtf(hx * hx + hy * hy + hz * hz);
        if (len < 1.0f) continue;
        float c = (hx * d.x + hy * d.y + hz * d.z) / len;
        float a = acosf(c < -1.0f ? -1.0f : c > 1.0f ? 1.0f : c) * 57.2958f;
        if (a < nearA) { nearA = a; nearO = list[i]; nearLen = len; nl3[0] = hx; nl3[1] = hy; nl3[2] = hz; }
        if (a < best) { best = a; got = true; out[0] = l[0]; out[1] = l[1]; out[2] = l[2]; }
    }
    static DWORD logAt;
    if (nearO && now - logAt > 1000) {
        logAt = now;
        Log("camera: look target %08X %.0f deg off the gaze, %.0f from the head (towards it %.0f / %.0f, gaze %.0f / %.0f yaw / pitch; head %.0f %.0f %.0f, game camera %.0f %.0f %.0f)",
            (unsigned)nearO, nearA, nearLen, atan2f(nl3[1], nl3[0]) * 57.2958f, atan2f(nl3[2], sqrtf(nl3[0] * nl3[0] + nl3[1] * nl3[1])) * 57.2958f,
            atan2f(d.y, d.x) * 57.2958f, asinf(d.z) * 57.2958f, head.x, head.y, head.z, game.x, game.y, game.z);
    }
    return got;
}

static void SceneLook(uintptr_t cam, const TPOV& game, const TPOV& head)
{
    if (g_sceneShoot.load(std::memory_order_relaxed) || g_sceneHands.load(std::memory_order_relaxed)) {
        g_sceneStick[0] = 0.0f;
        g_sceneStick[1] = 0.0f;
        return;
    }
    DWORD now = GetTickCount();
    Vec3 d = RotatorToMat(head.pitch, head.yaw, 0).col(0);
    // the point looked at: the first thing along the gaze (a trace 10 times a second), else far ahead
    static float lookDist = kSceneLookDist;
    static DWORD traceAt;
    static uintptr_t lastHit;
    if (now - traceAt > 100) {
        traceAt = now;
        float a[3] = { head.x + d.x * 30.0f, head.y + d.y * 30.0f, head.z + d.z * 30.0f };
        float b[3] = { head.x + d.x * kSceneLookDist, head.y + d.y * kSceneLookDist, head.z + d.z * kSceneLookDist }, h[3];
        uintptr_t who = 0;
        if (WorldLineHit(g_sceneLookPawn, a, b, h, &who)) {
            float dx = h[0] - head.x, dy = h[1] - head.y, dz = h[2] - head.z;
            lookDist = fmaxf(sqrtf(dx * dx + dy * dy + dz * dz), 50.0f);
        } else {
            lookDist = kSceneLookDist;
        }
        if (who != lastHit) {
            lastHit = who;
            char n[96] = "-";
            if (who) ObjName(ObjClass(who), n, sizeof n);
            Log("camera: scene look at %s %08X, %.0f away", n, (unsigned)who, lookDist);
        }
    }
    Vec3 t = { head.x + d.x * lookDist - game.x, head.y + d.y * lookDist - game.y, head.z + d.z * lookDist - game.z };
    float los[3];
    static bool onLos;
    bool snap = LosTarget(game, head, d, los);
    if (snap) t = { los[0] - game.x, los[1] - game.y, los[2] - game.z };
    if (snap != onLos) { onLos = snap; Log("camera: scene look %s", snap ? "on the target - the game's camera aimed at it" : "off the target"); }
    int wantYaw = (int)(atan2f(t.y, t.x) / kUURotToRad) & 0xFFFF;
    int wantPitch = (int)(atan2f(t.z, sqrtf(t.x * t.x + t.y * t.y)) / kUURotToRad) & 0xFFFF;
    int cur[2] = { game.yaw, game.pitch }, want[2] = { wantYaw, wantPitch };
    auto deg = [](int r) { return (short)(uint16_t)(r & 0xFFFF) * kUURotToRad * 57.2958f; };
    if (uintptr_t lac = LookAroundCamera(cam)) {
        int32_t rot[3] = {};
        float lim[4] = {};
        if (!ReadMem(lac + kLacRot, rot, sizeof rot) || !ReadMem(lac + kLacUp, lim, sizeof lim)) return;
        auto clampTo = [](float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; };
        float p = clampTo(deg(wantPitch - rot[0]), -lim[1], lim[0]);
        float y = clampTo(deg(wantYaw - rot[1]), -lim[2], lim[3]);
        CamSafeWriteI32(lac + kLacInput, (int32_t)(p / 57.2958f / kUURotToRad));
        CamSafeWriteI32(lac + kLacInput + 4, (int32_t)(y / 57.2958f / kUURotToRad));
        static DWORD logAt2;
        if (now - logAt2 > 1000) {
            logAt2 = now;
            Log("camera: scene look - game camera %.0f / %.0f, wanted %.0f / %.0f, set %.0f / %.0f of the look-around (yaw / pitch, deg)",
                deg(cur[0]), deg(cur[1]), deg(want[0]), deg(want[1]), y, p);
        }
        g_sceneStick[0] = 0; g_sceneStick[1] = 0;   // (the stick would fight the head)
        g_sceneStickTick = now;
        return;
    }
    // The stick is watched in windows of 0.6 s. Headset 2026-11-17 (item 15, "touching the stick by accident, the
    // head starts turning right without end"): in some scenes the stick turns what the view itself follows (the
    // pawn's yaw, the robot's face looking where the game's camera looks) - the gaze, and the wanted direction with
    // it, ran ahead of the game's camera for ever (the player's own touch of the stick made the first gap). A window
    // in which the stick pushed, the game's camera turned and the view (the player's own turns taken off) turned the
    // same way at least half as much, the gap not closing: the stick is the cause - its yaw is left alone for the rest
    // of the scene. Two windows in a row of pushing with the gap not closing (the camera at its limit, creeping): that
    // axis is left alone 5 s, then tried again.
    if (!g_sceneLook.on) {
        g_sceneLook = {};
        g_sceneLook.on = true;
        for (int k = 0; k < 2; k++) { g_sceneLook.last[k] = cur[k]; g_sceneLook.at[k] = now; g_sceneLook.e0[k] = -1.0f; }
        g_sceneLook.base0 = g_bodyYaw - g_sceneUserTurn;
    }
    if (fabsf(g_turnInput) > 0.15f) g_sceneLook.user = true;
    auto restart = [&](int k) {
        g_sceneLook.pushed[k] = g_sceneLook.moved[k] = g_sceneLook.run[k] = g_sceneLook.frames[k] = 0;
        g_sceneLook.e0[k] = -1.0f;
        g_sceneLook.at[k] = now;
        if (k == 0) { g_sceneLook.base0 = g_bodyYaw - g_sceneUserTurn; g_sceneLook.user = false; }
    };
    float st[2];
    for (int k = 0; k < 2; k++) {
        float e = deg(want[k] - cur[k]), a = fabsf(e);
        // (the game ignores about a quarter of the stick: start past it, full at 15 degrees off)
        float v = a < 0.7f ? 0.0f : fminf(0.26f + (a - 0.7f) / 15.0f, 1.0f);
        st[k] = e < 0 ? -v : v;
        float step = deg(cur[k] - g_sceneLook.last[k]);
        g_sceneLook.moved[k] += fabsf(step);
        g_sceneLook.run[k] += step;
        g_sceneLook.last[k] = cur[k];
        g_sceneLook.frames[k] += 1;
        if (g_sceneLook.e0[k] < 0.0f) g_sceneLook.e0[k] = a;
        if (fabsf(st[k]) > 0.3f) g_sceneLook.pushed[k] += 1;
        if (k == 0 && g_sceneLook.loop) { st[k] = 0; continue; }
        if (g_sceneLook.dead[k]) {
            if (now - g_sceneLook.at[k] < 5000) { st[k] = 0; continue; }
            g_sceneLook.dead[k] = false;
            restart(k);
        } else if (now - g_sceneLook.at[k] > 600) {
            bool pushedMost = g_sceneLook.frames[k] >= 10 && g_sceneLook.pushed[k] > 0.6f * g_sceneLook.frames[k];
            bool closing = a < g_sceneLook.e0[k] - 3.0f;
            float run = g_sceneLook.run[k];
            float baseRun = remainderf(g_bodyYaw - g_sceneUserTurn - g_sceneLook.base0, 65536.0f) * 360.0f / 65536.0f;
            if (k == 0 && pushedMost && !closing && fabsf(run) > 6.0f && baseRun * run > 0.0f && fabsf(baseRun) > 0.5f * fabsf(run)) {
                g_sceneLook.loop = true; st[k] = 0;
                Log("camera: scene look - the game's camera turned %.0f deg in %.1f s and the view %.0f deg with it, %.0f deg still to go (the stick turns what the view follows) - its yaw left alone in this scene",
                    run, (now - g_sceneLook.at[k]) / 1000.0f, baseRun, e);
            } else if (pushedMost && (g_sceneLook.moved[k] < 1.0f || (!closing && a > 5.0f && !(k == 0 && g_sceneLook.user)))) {
                if (++g_sceneLook.stuck[k] >= 2) {
                    g_sceneLook.dead[k] = true; st[k] = 0; g_sceneLook.stuck[k] = 0;
                    Log("camera: scene look - the game's camera does not come nearer (%s %.0f deg off, it moved %.1f deg) - that stick off 5 s",
                        k ? "pitch" : "yaw", e, g_sceneLook.moved[k]);
                }
            } else {
                g_sceneLook.stuck[k] = 0;
            }
            restart(k);
            if (g_sceneLook.dead[k]) g_sceneLook.at[k] = now;
        }
    }
    static DWORD logAt;
    if (now - logAt > 1000) {
        logAt = now;
        Log("camera: scene look - game camera %.0f / %.0f, wanted %.0f / %.0f, head %.0f / %.0f (yaw / pitch, deg), stick %.2f %.2f%s%s%s",
            deg(cur[0]), deg(cur[1]), deg(want[0]), deg(want[1]), deg(head.yaw), deg(head.pitch), st[0], st[1],
            g_sceneLook.loop ? " (yaw left alone: it turned the view)" : "", g_sceneLook.dead[0] ? " (yaw off)" : "",
            g_sceneLook.dead[1] ? " (pitch off)" : "");
    }
    g_sceneStick[0] = st[0]; g_sceneStick[1] = st[1];
    g_sceneStickTick = now;
}

// The head bone of a scripted view: a frame without it (it drops out now and then) keeps the last for half a second.
// A cinematic far from the pawn: the head of the player's puppet (g_scenePuppet, body.cpp BodyPuppetHead).
static bool g_scenePuppet;
static float g_puppetHead[3], g_puppetYaw;   // the puppet's head, its pawn-like yaw (Unreal units)
static float g_meshYawOff;                   // the pawn's mesh yaw - its yaw, as last seen in play
static bool g_meshYawKnown;
static float g_puppetEye[3], g_puppetFace[3];   // the puppet's eyes and face (body.cpp; 0 0 0: unknown)
static bool SceneHeadWorld(float h[3])
{
    static float last[3];
    static DWORD at;
    if (g_scenePuppet) { memcpy(h, g_puppetHead, sizeof g_puppetHead); return true; }
    if (BodyHeadWorld(h)) { memcpy(last, h, sizeof last); at = GetTickCount(); return true; }
    if (!at || GetTickCount() - at > 500) return false;
    memcpy(h, last, sizeof last);
    return true;
}
// The face of a scripted view's robot (body.cpp: the eyelids' middle, the face's flat forward); a frame without it
// keeps the last for half a second. g_headFaceFlip: play showed the face looking backwards (another skeleton's names).
static bool g_headFaceFlip;
static bool SceneFace(float e[3], float f[3])
{
    static float le[3], lf[3];
    static DWORD at;
    if (g_scenePuppet) {
        if (g_puppetFace[0] * g_puppetFace[0] + g_puppetFace[1] * g_puppetFace[1] < 0.25f) return false;
        memcpy(e, g_puppetEye, sizeof g_puppetEye);
        memcpy(f, g_puppetFace, sizeof g_puppetFace);
        return true;
    }
    if (BodyHeadFace(e, f)) { memcpy(le, e, sizeof le); memcpy(lf, f, sizeof lf); at = GetTickCount(); return true; }
    if (!at || GetTickCount() - at > 500) return false;
    memcpy(e, le, sizeof le);
    memcpy(f, lf, sizeof lf);
    return true;
}
static bool FaceYawOf(const float f[3], float* yaw)
{
    if (f[0] * f[0] + f[1] * f[1] < 0.09f) return false;
    float y = atan2f(f[1], f[0]) * 65536.0f / 6.2831853f + (g_headFaceFlip ? 32768.0f : 0.0f);
    *yaw = fmodf(y + 131072.0f, 65536.0f);
    return true;
}
// the yaw the eyes' offset from the head bone is held in: the pawn's face (play), else the pawn's
static int HeadCalYaw(int pawnYaw)
{
    float e[3], f[3], y;
    return BodyHeadFace(e, f) && FaceYawOf(f, &y) ? (int)y & 0xFFFF : pawnYaw;
}

// [VR] CutsceneGameCamera: scripted views whose level (the pawn's package) or scene (the view target's package, e.g.
// a CameraActor of L04a_Canyon_IntroCine) starts with one of these names (a comma list, any case) stay the game's
// camera + the head - never from a robot's head. Default L04, the Combaticons: their cinematics are fly-bys cut every
// second or so; from the player's puppet (Vortex) the eyes were 9 m from the game's camera, lined up anew at every
// cut, turned another way (headset log 2026-11-16, the L04a opening: 20 cuts in 22 s).
static bool LiveObject(uintptr_t p)
{
    if (p < 0x10000 || (p & 3)) return false;
    bool ok = false;
    uint32_t idx = ReadU32(p + 0x18, &ok) & 0x3FFFF;   // index + 1 (as body.cpp IsObject)
    return ok && idx && idx <= ObjCount() && ObjAt(idx - 1) == p;
}
static uintptr_t PackageOf(uintptr_t o)
{
    for (int k = 0; o && k < 16; k++) {
        uintptr_t p = ObjOuter(o);
        if (!p) return o;
        o = p;
    }
    return o;
}
static bool NameInList(const char* list, const char* name)
{
    if (!name[0]) return false;
    for (const char* p = list; *p;) {
        while (*p == ',' || *p == ' ' || *p == ';') p++;
        const char* e = p;
        while (*e && *e != ',' && *e != ' ' && *e != ';') e++;
        if (e > p && !_strnicmp(name, p, e - p)) return true;
        p = e;
    }
    return false;
}
static SRWLOCK g_cutOverrideLock = SRWLOCK_INIT;
static char g_lastScenePkg[96] = "";
static volatile DWORD g_cutOverrideVer = 1;

static void RemoveFromCsv(char* list, size_t cap, const char* token)
{
    if (!token || !*token) return;
    std::string out;
    for (const char* p = list; *p;) {
        while (*p == ',' || *p == ' ' || *p == ';') p++;
        const char* e = p;
        while (*e && *e != ',' && *e != ' ' && *e != ';') e++;
        if (e > p) {
            size_t len = (size_t)(e - p);
            if (!(len == strlen(token) && !_strnicmp(p, token, len))) {
                if (!out.empty()) out += ",";
                out.append(p, len);
            }
        }
        p = e;
    }
    strncpy_s(list, cap, out.c_str(), _TRUNCATE);
}

static void AddToCsv(char* list, size_t cap, const char* token)
{
    if (!token || !*token) return;
    RemoveFromCsv(list, cap, token);
    std::string s = list;
    if (!s.empty()) s += ",";
    s += token;
    strncpy_s(list, cap, s.c_str(), _TRUNCATE);
}

static void SaveCsvIni(const wchar_t* key, const char* val)
{
    std::wstring wv;
    for (const char* p = val; *p; ++p) wv.push_back((wchar_t)(unsigned char)*p);
    WritePrivateProfileStringW(L"VR", key, wv.c_str(), (ModDir() + L"tfocvr.ini").c_str());
}

static bool ExactInList(const char* list, const char* name)
{
    if (!name || !name[0]) return false;
    size_t nlen = strlen(name);
    for (const char* p = list; *p;) {
        while (*p == ',' || *p == ' ' || *p == ';') p++;
        const char* e = p;
        while (*e && *e != ',' && *e != ' ' && *e != ';') e++;
        if ((size_t)(e - p) == nlen && !_strnicmp(name, p, nlen)) return true;
        p = e;
    }
    return false;
}

bool CameraCutsceneStatus(char* pkgOut, int n, int& modeOut)
{
    AcquireSRWLockShared(&g_cutOverrideLock);
    char pkg[96] = "";
    strcpy_s(pkg, g_lastScenePkg);
    int mode = 0;
    if (pkg[0]) {
        if (ExactInList(g_cfg.cutsceneForceFirstPerson, pkg)) mode = 1;
        else if (ExactInList(g_cfg.cutsceneGameCamera, pkg)) mode = 2;
    }
    ReleaseSRWLockShared(&g_cutOverrideLock);
    if (pkgOut && n > 0) strncpy_s(pkgOut, n, pkg, _TRUNCATE);
    modeOut = mode;
    return pkg[0] != 0;
}

int CameraCycleCutsceneMode()
{
    AcquireSRWLockExclusive(&g_cutOverrideLock);
    char pkg[96] = "";
    strcpy_s(pkg, g_lastScenePkg);
    if (!pkg[0]) {
        ReleaseSRWLockExclusive(&g_cutOverrideLock);
        return -1;
    }
    int cur = ExactInList(g_cfg.cutsceneForceFirstPerson, pkg) ? 1 : ExactInList(g_cfg.cutsceneGameCamera, pkg) ? 2 : 0;
    int next = (cur + 1) % 3;   // 0=Auto -> 1=Force 1st-Person -> 2=Force 3rd-Person
    RemoveFromCsv(g_cfg.cutsceneForceFirstPerson, sizeof g_cfg.cutsceneForceFirstPerson, pkg);
    RemoveFromCsv(g_cfg.cutsceneGameCamera, sizeof g_cfg.cutsceneGameCamera, pkg);
    if (next == 1) AddToCsv(g_cfg.cutsceneForceFirstPerson, sizeof g_cfg.cutsceneForceFirstPerson, pkg);
    else if (next == 2) AddToCsv(g_cfg.cutsceneGameCamera, sizeof g_cfg.cutsceneGameCamera, pkg);
    SaveCsvIni(L"CutsceneForceFirstPerson", g_cfg.cutsceneForceFirstPerson);
    SaveCsvIni(L"CutsceneGameCamera", g_cfg.cutsceneGameCamera);
    g_cutOverrideVer++;
    ReleaseSRWLockExclusive(&g_cutOverrideLock);
    Log("camera: cutscene override [%s] -> %s (saved to tfocvr.ini)", pkg,
        next == 1 ? "FORCE 1ST-PERSON" : next == 2 ? "FORCE 3RD-PERSON" : "AUTO");
    return next;
}

static bool HasCI(const char* h, const char* n)
{
    if (!h || !n || !*n) return false;
    size_t nl = strlen(n);
    for (const char* p = h; *p; p++) if (_strnicmp(p, n, nl) == 0) return true;
    return false;
}

static bool IsDuelFinisherOrStruggle(const char* vt, const char* pkg)
{
    if (HasCI(vt, "TransitionCam") || HasCI(pkg, "Bumblebee_VIG")) return false;
    return HasCI(vt, "Struggle") || HasCI(vt, "OvMTD") || HasCI(vt, "MvOTD") ||
           HasCI(vt, "Finisher") || HasCI(vt, "Execution") || HasCI(vt, "QTE");
}

enum CutsceneIntent {
    kCutUnknown = 0,
    kCutPersonal1P,     // LookAround, close dialogue, lever, turret, zipline -> 1P, comfortable free head
    kCutAction1P,       // QTE / struggle / duel finisher / execution -> 1P, tight head/gaze follow + tilt + lockHead
    kCutVignetteLos1P,  // Short single-camera gameplay insert with direct LOS from hero -> 1P, gentle align toward event
    kCutShowcase3P,     // Multi-cut Matinee, hero hidden/absent, blocked LOS / other room, showcase/transform -> 3P from frame 0
};

static const char* CutsceneIntentName(CutsceneIntent i)
{
    switch (i) {
    case kCutPersonal1P:    return "1P-PERSONAL";
    case kCutAction1P:      return "1P-ACTION";
    case kCutVignetteLos1P: return "1P-VIGNETTE-LOS";
    case kCutShowcase3P:    return "3P-GAME-CAM";
    default:                return "UNKNOWN";
    }
}

struct MatineeCutInfo {
    bool found;
    float interpLen;
    float curPos;
    int cutCount;
    int uniqueCams;
    int remainingCuts;
    int groupCount;
    char seqName[64];
    char pkgName[64];
};

static bool InspectActiveMatinee(uintptr_t viewTarget, MatineeCutInfo& out)
{
    out = {};
    static bool s_inited = false;
    static uintptr_t s_clsInterp = 0, s_clsDirGroup = 0, s_clsDirTrack = 0;
    static int s_playOff = -1, s_loopOff = -1, s_posOff = -1, s_dataOff = -1;
    static int s_lenOff = -1, s_groupsOff = -1, s_tracksOff = -1, s_cutTrackOff = -1;
    static int s_cutSz = 0, s_cutTimeOff = -1, s_cutCamOff = -1;
    static uint32_t s_playMask = 0, s_loopMask = 0;
    if (!s_inited) {
        s_inited = true;
        uintptr_t clsClass = FindObject("Class");
        s_clsInterp   = FindObject("SeqAct_Interp", clsClass);
        s_clsDirGroup = FindObject("InterpGroupDirector", clsClass);
        s_clsDirTrack = FindObject("InterpTrackDirector", clsClass);
        s_playOff     = PropOffset("Engine.SeqAct_Interp.bIsPlaying", &s_playMask);
        s_loopOff     = PropOffset("Engine.SeqAct_Interp.bLooping", &s_loopMask);
        s_posOff      = PropOffset("Engine.SeqAct_Interp.Position");
        s_dataOff     = PropOffset("Engine.SeqAct_Interp.InterpData");
        s_lenOff      = PropOffset("Engine.InterpData.InterpLength");
        s_groupsOff   = PropOffset("Engine.InterpData.InterpGroups");
        s_tracksOff   = PropOffset("Engine.InterpGroup.InterpTracks");
        s_cutTrackOff = PropOffset("Engine.InterpTrackDirector.CutTrack");
        uintptr_t cutStruct = FindObject("Engine.InterpTrackDirector.DirectorTrackCut");
        if (!cutStruct) cutStruct = FindObject("DirectorTrackCut");
        s_cutSz = cutStruct ? (int)(ReadU32(cutStruct + 0x34) & 0xFFFF) : 0;
        s_cutTimeOff = PropOffset("Engine.InterpTrackDirector.DirectorTrackCut.Time");
        if (s_cutTimeOff < 0) s_cutTimeOff = PropOffset("Engine.DirectorTrackCut.Time");
        s_cutCamOff = PropOffset("Engine.InterpTrackDirector.DirectorTrackCut.TargetCamGroup");
        if (s_cutCamOff < 0) s_cutCamOff = PropOffset("Engine.InterpTrackDirector.DirectorTrackCut.TargetCamGroupName");
        if (s_cutCamOff < 0) s_cutCamOff = PropOffset("Engine.DirectorTrackCut.TargetCamGroup");
        if (s_cutCamOff < 0) s_cutCamOff = PropOffset("Engine.DirectorTrackCut.TargetCamGroupName");
        Log("camera: matinee inspector offsets groups=+%X tracks=+%X cutTrack=+%X cutSz=%d time=+%X cam=+%X",
            s_groupsOff, s_tracksOff, s_cutTrackOff, s_cutSz, s_cutTimeOff, s_cutCamOff);
    }
    if (!s_clsInterp || s_playOff < 0 || !s_playMask || s_dataOff < 0 || s_lenOff < 0 ||
        s_groupsOff < 0 || s_tracksOff < 0 || s_cutTrackOff < 0) {
        return false;
    }

    uintptr_t vtPkg = LiveObject(viewTarget) ? PackageOf(viewTarget) : 0;
    static std::unordered_map<uintptr_t, bool> s_interpClsMap;
    static uintptr_t s_cidCls[0x2000] = {};
    static int8_t s_cidIsInterp[0x2000] = {};

    static std::vector<uintptr_t> s_interpCache;
    static uint32_t s_interpCacheObjN = 0;
    static uintptr_t s_interpCachePkg = 0;
    const uint32_t totalObjs = ObjCount();
    const bool needRebuild = s_interpCache.empty() || vtPkg != s_interpCachePkg ||
                             abs((int)totalObjs - (int)s_interpCacheObjN) > 8000;
    if (needRebuild) {
        s_interpCache.clear();
        s_interpCacheObjN = totalObjs;
        s_interpCachePkg = vtPkg;
        uintptr_t objs[256];
        uint16_t cids[256];
        for (uint32_t baseIdx = 0; baseIdx < totalObjs; baseIdx += 256) {
            uint32_t take = std::min<uint32_t>(256, totalObjs - baseIdx);
            uint32_t got = ObjRun(baseIdx, take, objs, cids);
            for (uint32_t k = 0; k < got; ++k) {
                uintptr_t o = objs[k];
                if (!o) continue;
                const uint16_t cid = cids[k];
                uintptr_t c = (cid < 0x2000) ? ClassByIdFast(cid) : 0;
                bool is = false;
                if (cid < 0x2000 && c && s_cidCls[cid] == c) {
                    if (s_cidIsInterp[cid] == 0) continue;
                    is = true;
                } else {
                    if (!IsLiveObject(o)) continue;
                    if (!c) c = ObjClass(o);
                    if (!c) continue;
                    auto it = s_interpClsMap.find(c);
                    if (it != s_interpClsMap.end()) is = it->second;
                    else {
                        char cn[96] = "";
                        is = (c == s_clsInterp) || (ObjName(c, cn, sizeof cn) && strstr(cn, "SeqAct_Interp") && IsA(o, s_clsInterp));
                        s_interpClsMap[c] = is;
                    }
                    if (cid < 0x2000) { s_cidCls[cid] = c; s_cidIsInterp[cid] = is ? 1 : 0; }
                    if (!is) continue;
                }
                s_interpCache.push_back(o);
            }
        }
    }
    int bestScore = -1;
    MatineeCutInfo best = {};

    for (size_t ci = 0; ci < s_interpCache.size(); ++ci) {
        uintptr_t o = s_interpCache[ci];
        if (!IsLiveObject(o)) continue;
        {
            if ((ReadU32(o + s_playOff) & s_playMask) == 0) continue;
            if (s_loopOff >= 0 && s_loopMask && (ReadU32(o + s_loopOff) & s_loopMask) != 0) continue;

            uintptr_t data = ReadU32(o + s_dataOff);
            if (!data || !IsLiveObject(data)) continue;
            float len = 0.0f, curPos = 0.0f;
            bool okLen = false;
            uint32_t lb = ReadU32(data + s_lenOff, &okLen);
            if (okLen) memcpy(&len, &lb, 4);
            if (!okLen || !isfinite(len) || len <= 0.5f || len >= 7200.0f) continue;
            if (s_posOff >= 0) {
                bool okP = false;
                uint32_t pb = ReadU32(o + s_posOff, &okP);
                if (okP) memcpy(&curPos, &pb, 4);
                if (!isfinite(curPos)) curPos = 0.0f;
            }

            uint32_t gArr[2] = {};
            if (!ReadMem(data + s_groupsOff, gArr, 8) || gArr[0] < 0x10000 || gArr[1] == 0 || gArr[1] > 128) continue;
            int cutCount = 0, uniqueCams = 0, remCuts = 0;
            bool hasDirector = false;

            for (uint32_t gi = 0; gi < gArr[1]; ++gi) {
                uintptr_t grp = ReadU32(gArr[0] + gi * 4);
                if (!grp || !IsLiveObject(grp)) continue;
                bool isDirGrp = s_clsDirGroup && IsA(grp, s_clsDirGroup);
                if (!isDirGrp) {
                    char gcn[64] = "";
                    if (ObjName(ObjClass(grp), gcn, sizeof gcn) && strstr(gcn, "InterpGroupDirector")) isDirGrp = true;
                }
                if (!isDirGrp) continue;
                uint32_t tArr[2] = {};
                if (!ReadMem(grp + s_tracksOff, tArr, 8) || tArr[0] < 0x10000 || tArr[1] == 0 || tArr[1] > 64) continue;
                for (uint32_t ti = 0; ti < tArr[1]; ++ti) {
                    uintptr_t tr = ReadU32(tArr[0] + ti * 4);
                    if (!tr || !IsLiveObject(tr)) continue;
                    bool isDirTr = s_clsDirTrack && IsA(tr, s_clsDirTrack);
                    if (!isDirTr) {
                        char tcn[64] = "";
                        if (ObjName(ObjClass(tr), tcn, sizeof tcn) && strstr(tcn, "InterpTrackDirector")) isDirTr = true;
                    }
                    if (!isDirTr) continue;
                    uint32_t cArr[2] = {};
                    if (!ReadMem(tr + s_cutTrackOff, cArr, 8) || cArr[0] < 0x10000 || cArr[1] == 0 || cArr[1] > 128) continue;
                    hasDirector = true;
                    cutCount = (int)cArr[1];
                    if (s_cutSz >= 12 && s_cutSz <= 64) {
                        uint32_t seenCams[64] = {};
                        int seenN = 0;
                        int rem = 0;
                        for (uint32_t ci = 0; ci < cArr[1]; ++ci) {
                            uintptr_t elem = cArr[0] + ci * (uint32_t)s_cutSz;
                            if (s_cutTimeOff >= 0 && s_cutTimeOff + 4 <= s_cutSz) {
                                float ct = 0.0f;
                                bool okT = false;
                                uint32_t tb = ReadU32(elem + s_cutTimeOff, &okT);
                                if (okT) { memcpy(&ct, &tb, 4); if (isfinite(ct) && ct >= curPos - 0.25f) rem++; }
                            }
                            if (s_cutCamOff >= 0 && s_cutCamOff + 4 <= s_cutSz) {
                                uint32_t fnIdx = ReadU32(elem + s_cutCamOff);
                                if (fnIdx != 0) {
                                    bool dup = false;
                                    for (int s = 0; s < seenN; ++s) if (seenCams[s] == fnIdx) { dup = true; break; }
                                    if (!dup && seenN < 64) seenCams[seenN++] = fnIdx;
                                }
                            }
                        }
                        uniqueCams = (s_cutCamOff >= 0 && seenN > 0) ? seenN : cutCount;
                        remCuts = (s_cutTimeOff >= 0) ? rem : cutCount;
                    } else {
                        uniqueCams = cutCount;
                        remCuts = cutCount;
                    }
                    break;
                }
                if (hasDirector) break;
            }
            if (!hasDirector) continue;

            const bool samePkg = vtPkg && (PackageOf(o) == vtPkg);
            int score = (samePkg ? 10000 : 0) + cutCount * 100 + (int)fminf(len, 90.0f);
            if (score > bestScore) {
                bestScore = score;
                best = {};
                best.found = true;
                best.interpLen = len;
                best.curPos = curPos;
                best.cutCount = cutCount;
                best.uniqueCams = uniqueCams;
                best.remainingCuts = remCuts;
                best.groupCount = (int)gArr[1];
                ObjName(o, best.seqName, sizeof best.seqName);
                ObjName(PackageOf(o), best.pkgName, sizeof best.pkgName);
            }
        }
    }
    if (best.found) {
        out = best;
        return true;
    }
    return false;
}

static std::atomic<bool> g_cutSkipBlocked{ false };
bool CameraCutsceneSkipBlocked() { return g_cutSkipBlocked.load(std::memory_order_relaxed); }

static bool IsSoundwaveChar()
{
    char ch[48] = "";
    BodyCharacterName(ch, sizeof ch);
    return HasCI(ch, "Soundwave") && !HasCI(ch, "Megatron");
}

// Returns: 0 = Auto (Frame-0 classifier), 1 = Force 1st-person, 2 = Force 3rd-person
static int SceneCameraPolicy(uintptr_t viewTarget, uintptr_t pawn, bool pawnShown)
{
    static uintptr_t vtWas, pawnWas;
    static DWORD verWas;
    static bool shownWas, dmgWas;
    static int policy;
    DWORD ver = g_cutOverrideVer;
    const bool dmgNow = BodyDamagedPlayerPuppetActive();
    if (viewTarget == vtWas && pawn == pawnWas && ver == verWas && pawnShown == shownWas && dmgNow == dmgWas) return policy;
    vtWas = viewTarget;
    pawnWas = pawn;
    verWas = ver;
    shownWas = pawnShown;
    dmgWas = dmgNow;
    char scene[96] = "", level[96] = "", vt[96] = "?";
    if (LiveObject(viewTarget)) { ObjName(PackageOf(viewTarget), scene, sizeof scene); ObjName(viewTarget, vt, sizeof vt); }
    if (LiveObject(pawn)) ObjName(PackageOf(pawn), level, sizeof level);
    if (scene[0]) {
        AcquireSRWLockExclusive(&g_cutOverrideLock);
        strcpy_s(g_lastScenePkg, scene);
        ReleaseSRWLockExclusive(&g_cutOverrideLock);
    }
    AcquireSRWLockShared(&g_cutOverrideLock);
    const bool forceFP = ExactInList(g_cfg.cutsceneForceFirstPerson, scene) || NameInList(g_cfg.cutsceneForceFirstPerson, scene);
    const bool explicit3P = ExactInList(g_cfg.cutsceneGameCamera, scene);
    const bool levelListed3P = NameInList(g_cfg.cutsceneGameCamera, level);
    ReleaseSRWLockShared(&g_cutOverrideLock);

    static uintptr_t s_lookAroundCls = 0;
    static uint32_t s_lookAroundCnt = 0;
    const bool checkVt = LiveObject(viewTarget) && viewTarget != pawn;
    if (checkVt && (!s_lookAroundCls || !IsLiveObject(s_lookAroundCls))) {
        uint32_t oc = ObjCount();
        if (oc != s_lookAroundCnt) { s_lookAroundCnt = oc; s_lookAroundCls = FindObject("TransGame.TnLookAroundCameraActor"); }
    }
    const bool isLookAround = checkVt && s_lookAroundCls && IsA(viewTarget, s_lookAroundCls);
    const bool isDuelFinisher = IsDuelFinisherOrStruggle(vt, scene);

    const bool isSoundwaveIntro = IsSoundwaveChar() && HasCI(scene, "L05_Soundwave_VIG") && (isLookAround || !pawnShown);
    // Minimal non-Matinee / special showcase exceptions (regular multi-cut & distant cinematics are handled by Frame-0 classifier).
    const bool knownShowcase = !isLookAround && !isDuelFinisher && (
        HasCI(scene, "IntroCine") || HasCI(scene, "Ending") || HasCI(scene, "Outro") ||
        HasCI(scene, "TansprtTrnform") || HasCI(scene, "TransExterior") || HasCI(scene, "BridgeCollapse") ||
        HasCI(scene, "Bruticus") || HasCI(vt, "TransitionCam"));
    const bool knownCloseFP =
        isLookAround || isDuelFinisher || HasCI(scene, "SwindleDoor") || HasCI(scene, "BrawlIntro") ||
        HasCI(scene, "FinalPlatform") || HasCI(scene, "ArkBridge") ||
        HasCI(scene, "CableRoom") || HasCI(scene, "TowCable") || HasCI(scene, "Zipline");

    if (forceFP) policy = 1;
    else if (HasCI(scene, "FinalPlatform")) policy = BodyDamagedPlayerPuppetActive() ? 2 : 1;
    else if (explicit3P || knownShowcase || isSoundwaveIntro) policy = 2;
    else if (isLookAround || isDuelFinisher) policy = 1;
    else if (!knownCloseFP && levelListed3P && (HasCI(scene, "CINE_") || HasCI(scene, "IntroCine"))) policy = 2;
    else policy = 0;

    static char logged[96];
    static int policyLogged = -1;
    if (strcmp(logged, scene) || policy != policyLogged) {
        strcpy_s(logged, scene);
        policyLogged = policy;
        Log("camera: cutscene package %s (%s, lookAround=%d, level %s): %s", scene, vt, isLookAround ? 1 : 0, level,
            policy == 1 ? (forceFP ? "FORCED 1ST-PERSON (user override)" : "1ST-PERSON (LookAround/QTE)") :
            policy == 2 ? (explicit3P ? "FORCED 3RD-PERSON (user override)" : "3RD-PERSON (showcase exception)") :
            "AUTO (Frame-0 Matinee + LOS classifier)");
    }
    return policy;
}

static struct {
    bool active;
    bool latchedThirdPerson;
    CutsceneIntent intent;
    bool classified;
    int frames;
    int noSubjectFrames;
    bool matineeChecked;
    MatineeCutInfo mat;
    bool hasEventYaw;
    float eventYaw;
    uintptr_t prevVt;
    uintptr_t startPawn;
    TPOV prevPov;
    bool havePrev;
    DWORD cutTicks[8];
    int cutCount;
    int totalCuts;
    DWORD wideSince;
    DWORD endedAt;
    DWORD startAt;
    Vec3 prevPuppetHead;
    bool hasPrevPuppetHead;
    Vec3 prevPuppetStep;
    bool hasPrevPuppetStep;
    char prevPkg[96];
    bool prevLookAround;
    bool prevPawnShown;
    bool finalPlatformShot3P;
} g_cutClass;

static struct {
    bool active;
    Vec3 startEye;
    float elapsed;
    float duration;
    DWORD lastTick;
    bool clearedPuppet;
} g_cutTo3PGlide;

static bool UpdateCutsceneAutoThirdPerson(uintptr_t viewTarget, uintptr_t pawn, uintptr_t pc, const TPOV& rawPov, bool pawnShown, bool isEye0, DWORD tick)
{
    const bool inScripted = pawn && viewTarget && viewTarget != pawn && viewTarget != pc;
    if (!inScripted) {
        if (g_cutClass.active) {
            if (viewTarget == pc || !g_cutClass.endedAt) g_cutClass.endedAt = tick;
            if (viewTarget == pc || tick - g_cutClass.endedAt > 450) {
                g_cutClass = {};
            }
        }
        return false;
    }
    g_cutClass.endedAt = 0;
    if (!g_cutClass.active) {
        g_cutClass = {};
        g_cutClass.active = true;
        g_cutClass.prevVt = viewTarget;
        g_cutClass.startPawn = pawn;
        g_cutClass.prevPov = rawPov;
        g_cutClass.havePrev = true;
        g_cutClass.startAt = tick;
    }
    if (!isEye0) return g_cutClass.latchedThirdPerson;
    g_cutClass.frames++;

    static uintptr_t s_lookAroundCls = 0;
    static uint32_t s_lookAroundCnt = 0;
    const bool checkVt = LiveObject(viewTarget) && viewTarget != pawn;
    if (checkVt && (!s_lookAroundCls || !IsLiveObject(s_lookAroundCls))) {
        uint32_t oc = ObjCount();
        if (oc != s_lookAroundCnt) { s_lookAroundCnt = oc; s_lookAroundCls = FindObject("TransGame.TnLookAroundCameraActor"); }
    }
    const bool isLookAround = checkVt && s_lookAroundCls && IsA(viewTarget, s_lookAroundCls);
    char pk[96] = "?", vn[64] = "?";
    if (LiveObject(viewTarget)) { ObjName(PackageOf(viewTarget), pk, sizeof pk); ObjName(viewTarget, vn, sizeof vn); }
    if (viewTarget != g_cutClass.prevVt &&
        ((g_cutClass.prevPkg[0] && _stricmp(pk, g_cutClass.prevPkg) != 0) ||
         isLookAround != g_cutClass.prevLookAround ||
         (!g_cutClass.prevPawnShown && pawnShown))) {
        g_cutClass = {};
        g_cutClass.active = true;
        g_cutClass.frames = 1;
        g_cutClass.prevVt = viewTarget;
        g_cutClass.startPawn = pawn;
        g_cutClass.prevPov = rawPov;
        g_cutClass.havePrev = true;
        g_cutClass.startAt = tick;
        g_sceneAlign = true;
        Log("camera: cutscene transition reset (%s / %s look=%d shown=%d)", vn, pk, isLookAround ? 1 : 0, pawnShown ? 1 : 0);
    }
    const bool isStruggleQte = IsDuelFinisherOrStruggle(vn, pk);
    const bool isFinalPlatform = HasCI(pk, "FinalPlatform");
    if (isFinalPlatform && !g_cutClass.finalPlatformShot3P && BodyDamagedPlayerPuppetActive()) {
        g_cutClass.finalPlatformShot3P = true;
        g_cutClass.intent = kCutShowcase3P;
        g_cutClass.latchedThirdPerson = true;
        g_cutClass.classified = true;
        AcquireSRWLockShared(&g_povLock);
        Vec3 curEye = { g_headPov.x, g_headPov.y, g_headPov.z };
        ReleaseSRWLockShared(&g_povLock);
        g_cutTo3PGlide.active = true;
        g_cutTo3PGlide.startEye = curEye;
        g_cutTo3PGlide.elapsed = 0.0f;
        g_cutTo3PGlide.duration = 0.60f;
        g_cutTo3PGlide.lastTick = tick;
        g_cutTo3PGlide.clearedPuppet = false;
        Log("camera: FinalPlatform Megatron shot hit (RB_BumblebeeDMG_MESHSET active) -> smooth 0.60 s 3P cinematic");
    }
    const bool keepClose1P = (isFinalPlatform && !g_cutClass.finalPlatformShot3P) || CameraPawnIsProne();
    const bool fastRideFP = isStruggleQte || HasCI(pk, "CableRoom") || HasCI(pk, "TowCable") || HasCI(pk, "Zipline") || keepClose1P;

    auto finishClassify = [&](CutsceneIntent intent, const char* reason, float camDist, bool losCam, bool losFocus) {
        g_cutClass.intent = intent;
        g_cutClass.latchedThirdPerson = (intent == kCutShowcase3P);
        g_cutClass.classified = true;
        Log("camera: cutscene classify -> %s (reason=%s, vt=%s pkg=%s, mat=%d len=%.1fs cuts=%d uniq=%d groups=%d, dist=%.0f losCam=%d losFocus=%d pawnShown=%d puppets=%d)",
            CutsceneIntentName(intent), reason, vn, pk,
            g_cutClass.mat.found ? 1 : 0, g_cutClass.mat.interpLen, g_cutClass.mat.cutCount,
            g_cutClass.mat.uniqueCams, g_cutClass.mat.groupCount,
            camDist, losCam ? 1 : 0, losFocus ? 1 : 0, pawnShown ? 1 : 0, BodyPlayerPuppetCount());
    };

    // Frame-0 (with up to 3-frame warm-up for Matinee bIsPlaying & BodyPuppetHead registration) classification:
    const bool needReevalMatinee = (!g_cutClass.matineeChecked && !g_cutClass.mat.found && g_cutClass.frames <= 3 && !isLookAround && !isStruggleQte);
    if (!g_cutClass.classified || needReevalMatinee) {
        // Level 1: Unambiguous engine signals
        if (IsSoundwaveChar() && HasCI(pk, "L05_Soundwave_VIG") && (isLookAround || !pawnShown)) {
            finishClassify(kCutShowcase3P, "Soundwave intro 3P until transform", 0.0f, false, false);
        } else if (isLookAround) {
            finishClassify(kCutPersonal1P, "TnLookAroundCameraActor", 0.0f, true, true);
        } else if (isStruggleQte) {
            finishClassify(kCutAction1P, "QTE/struggle/finisher", 0.0f, true, true);
        } else if (WeaponsTransforming()) {
            finishClassify(kCutShowcase3P, "scripted transform showcase", 0.0f, false, false);
        } else {
            // Level 2: Matinee Director-Track prediction (strict true-cinematic threshold; never 3P for short lever/door pans)
            if (!g_cutClass.matineeChecked) {
                if (InspectActiveMatinee(viewTarget, g_cutClass.mat) || g_cutClass.frames >= 3) {
                    g_cutClass.matineeChecked = true;
                }
            }
            const bool trueMultiCutCine = !keepClose1P && g_cutClass.mat.found && !pawnShown && CameraCinematic() &&
                (g_cutClass.mat.interpLen >= 12.0f && (g_cutClass.mat.cutCount >= 4 || g_cutClass.mat.uniqueCams >= 3));
            if (trueMultiCutCine) {
                finishClassify(kCutShowcase3P, "full story matinee cinematic", 0.0f, false, false);
            } else if (!g_cutClass.classified) {
                // Level 3: Hero presence & framing (default 1P whenever hero is present; 3P only when hero is absent or high flyover)
                const int pupCount = BodyPlayerPuppetCount();
                if (pupCount > 2) {
                    finishClassify(kCutShowcase3P, "multiple ambiguous player puppets", 0.0f, false, false);
                } else {
                    float camPos[3] = { rawPov.x, rawPov.y, rawPov.z };
                    float heroEye[3] = {};
                    bool haveHero = false;
                    float camDist = 1e9f;
                    if (pawnShown && !WeaponsVehicleForm() && !WeaponsTRexForm() && SceneHeadWorld(heroEye)) {
                        float dx = camPos[0] - heroEye[0], dy = camPos[1] - heroEye[1], dz = camPos[2] - heroEye[2];
                        camDist = sqrtf(dx * dx + dy * dy + dz * dz);
                        haveHero = true;
                    }
                    float ph[3] = {}, my = 0.0f;
                    if (BodyPuppetHead(camPos, 4500.0f, ph, &my)) {
                        float dx = camPos[0] - ph[0], dy = camPos[1] - ph[1], dz = camPos[2] - ph[2];
                        float pd = sqrtf(dx * dx + dy * dy + dz * dz);
                        if (!haveHero || pd < camDist) {
                            memcpy(heroEye, ph, sizeof heroEye);
                            camDist = pd;
                            haveHero = true;
                        }
                    }
                    if (!haveHero) {
                        g_cutClass.noSubjectFrames++;
                        if (g_cutClass.noSubjectFrames >= 6) {
                            finishClassify(kCutShowcase3P, "hero absent from scene", 1e9f, false, false);
                        } else {
                            // Hold off classification briefly while BodyWantPuppet registers a cinematic puppet
                            g_cutClass.prevVt = viewTarget;
                            g_cutClass.prevPov = rawPov;
                            g_cutClass.havePrev = true;
                            strncpy_s(g_cutClass.prevPkg, pk, sizeof(g_cutClass.prevPkg) - 1);
                            g_cutClass.prevLookAround = isLookAround;
                            g_cutClass.prevPawnShown = pawnShown;
                            return g_cutClass.latchedThirdPerson;
                        }
                    } else {
                        g_cutClass.noSubjectFrames = 0;
                        const float giantScale = fminf(fmaxf(kWorldScale / 200.0f, 1.0f), 2.5f);
                        const float dz = camPos[2] - heroEye[2];
                        const float camPitchDeg = (float)(short)(uint16_t)rawPov.pitch * (360.0f / 65536.0f);
                        const bool skyFlyover = (!pawnShown && dz > 1400.0f * giantScale && camPitchDeg < -25.0f);
                        if (skyFlyover) {
                            finishClassify(kCutShowcase3P, "aerial flyover", camDist, false, false);
                        } else if (camDist < 900.0f * giantScale && fabsf(dz) < 600.0f * giantScale) {
                            finishClassify(kCutPersonal1P, "personal 1P framing", camDist, true, true);
                        } else {
                            Vec3 camFwd = RotatorToMat(rawPov.pitch, rawPov.yaw, 0).col(0);
                            float rayEnd[3] = { camPos[0] + camFwd.x * 6000.0f, camPos[1] + camFwd.y * 6000.0f, camPos[2] + camFwd.z * 6000.0f };
                            float tHit = 1.0f;
                            bool hitW = WorldWallHit(pawn, camPos, rayEnd, &tHit);
                            float focusDist = (hitW && tHit > 0.02f) ? fmaxf(tHit * 6000.0f - 40.0f, 120.0f) : 1800.0f;
                            float focusPos[3] = { camPos[0] + camFwd.x * focusDist, camPos[1] + camFwd.y * focusDist, camPos[2] + camFwd.z * focusDist };
                            float fdx = focusPos[0] - heroEye[0], fdy = focusPos[1] - heroEye[1];
                            g_cutClass.eventYaw = fmodf(atan2f(fdy, fdx) / kUURotToRad + 65536.0f, 65536.0f);
                            g_cutClass.hasEventYaw = true;
                            finishClassify(kCutVignetteLos1P, "in-world 1P gameplay camera", camDist, true, true);
                        }
                    }
                }
            }
        }
    }

    // Level 4: Minimal hard-break safety net only (pawn swap or massive puppet teleport in hidden-pawn cinematic)
    if (keepClose1P && g_cutClass.latchedThirdPerson) {
        g_cutClass.latchedThirdPerson = false;
        g_cutClass.intent = kCutPersonal1P;
    }
    if (!g_cutClass.latchedThirdPerson && !isLookAround && !isStruggleQte && !keepClose1P) {
        auto latchRuntime = [&](const char* reason) {
            g_cutClass.intent = kCutShowcase3P;
            g_cutClass.latchedThirdPerson = true;
            Log("camera: cutscene safety-net -> 3P-GAME-CAM (%s, vt=%s pkg=%s)", reason, vn, pk);
        };
        if (g_cutClass.startPawn && pawn != g_cutClass.startPawn) {
            latchRuntime("pawn swapped mid-cutscene");
        } else if (!pawnShown && CameraCinematic() && !fastRideFP) {
            float at[3] = { rawPov.x, rawPov.y, rawPov.z }, ph[3] = {}, my = 0.0f;
            if (BodyPuppetHead(at, 4500.0f, ph, &my)) {
                if (g_cutClass.hasPrevPuppetHead) {
                    float jx = ph[0] - g_cutClass.prevPuppetHead.x, jy = ph[1] - g_cutClass.prevPuppetHead.y, jz = ph[2] - g_cutClass.prevPuppetHead.z;
                    float jLen = sqrtf(jx * jx + jy * jy + jz * jz);
                    if ((tick - g_cutClass.startAt >= 400u) && jLen > 900.0f) {
                        latchRuntime("puppet head teleported mid-cutscene");
                    }
                }
                g_cutClass.prevPuppetHead = { ph[0], ph[1], ph[2] };
                g_cutClass.hasPrevPuppetHead = true;
            }
        }
    }
    g_cutClass.prevVt = viewTarget;
    g_cutClass.prevPov = rawPov;
    g_cutClass.havePrev = true;
    strncpy_s(g_cutClass.prevPkg, pk, sizeof(g_cutClass.prevPkg) - 1);
    g_cutClass.prevLookAround = isLookAround;
    g_cutClass.prevPawnShown = pawnShown;
    return g_cutClass.latchedThirdPerson;
}

// ---- Immersive 3D head/body tilt & flips ([VR] ImmersiveHeadRot=1) ----
// Follows the character's true 3D pitch & roll (Jazz's 360-degree somersaults/flips, transforms, cutscene falls/nods,
// and vehicle hull dives/banks/barrel-rolls) using continuous Swing-Twist around world Z with frozen twist while
// inverted (zero 180-degree flip singularity and zero yaw leakage during normal walking/aiming).
struct ImmQuat { float x, y, z, w; };

static ImmQuat ImmMatToQuat(const Mat3& m)
{
    float tr = m.m[0][0] + m.m[1][1] + m.m[2][2];
    ImmQuat q;
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f) * 2.0f;
        q.w = 0.25f * s;
        q.x = (m.m[2][1] - m.m[1][2]) / s;
        q.y = (m.m[0][2] - m.m[2][0]) / s;
        q.z = (m.m[1][0] - m.m[0][1]) / s;
    } else if (m.m[0][0] > m.m[1][1] && m.m[0][0] > m.m[2][2]) {
        float s = sqrtf(1.0f + m.m[0][0] - m.m[1][1] - m.m[2][2]) * 2.0f;
        q.w = (m.m[2][1] - m.m[1][2]) / s;
        q.x = 0.25f * s;
        q.y = (m.m[0][1] + m.m[1][0]) / s;
        q.z = (m.m[0][2] + m.m[2][0]) / s;
    } else if (m.m[1][1] > m.m[2][2]) {
        float s = sqrtf(1.0f + m.m[1][1] - m.m[0][0] - m.m[2][2]) * 2.0f;
        q.w = (m.m[0][2] - m.m[2][0]) / s;
        q.x = (m.m[0][1] + m.m[1][0]) / s;
        q.y = 0.25f * s;
        q.z = (m.m[1][2] + m.m[2][1]) / s;
    } else {
        float s = sqrtf(1.0f + m.m[2][2] - m.m[0][0] - m.m[1][1]) * 2.0f;
        q.w = (m.m[1][0] - m.m[0][1]) / s;
        q.x = (m.m[0][2] + m.m[2][0]) / s;
        q.y = (m.m[1][2] + m.m[2][1]) / s;
        q.z = 0.25f * s;
    }
    float len = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len > 1e-6f) { float inv = 1.0f / len; q.x *= inv; q.y *= inv; q.z *= inv; q.w *= inv; }
    else q = { 0, 0, 0, 1 };
    return q;
}

static ImmQuat ImmQMul(const ImmQuat& a, const ImmQuat& b)
{
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

static ImmQuat ImmQConj(const ImmQuat& q) { return { -q.x, -q.y, -q.z, q.w }; }

static ImmQuat ImmQSlerp(ImmQuat a, ImmQuat b, float t)
{
    if (t <= 0.0f) return a;
    if (t >= 1.0f) return b;
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0.0f) { d = -d; b.x = -b.x; b.y = -b.y; b.z = -b.z; b.w = -b.w; }
    ImmQuat r;
    if (d > 0.9995f) {
        r = { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t };
    } else {
        float th = acosf(fminf(fmaxf(d, -1.0f), 1.0f));
        float s = sinf(th);
        float wa = sinf((1.0f - t) * th) / s;
        float wb = sinf(t * th) / s;
        r = { a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb };
    }
    float len = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
    if (len > 1e-6f) { float inv = 1.0f / len; r.x *= inv; r.y *= inv; r.z *= inv; r.w *= inv; }
    else r = { 0, 0, 0, 1 };
    return r;
}

static float ImmSmoothstep(float e0, float e1, float x)
{
    float t = (x - e0) / (e1 - e0);
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static void UpdateImmersiveTilt(bool scene, bool vehicle, bool chase, uintptr_t pawn, int pawnYaw, bool pawnYawOk, float dt)
{
    static int s_prevCfg = -1;
    static int s_prevVehCfg = -1;
    static ImmQuat s_cur = { 0, 0, 0, 1 };
    static ImmQuat s_twist = { 0, 0, 0, 1 };
    static bool s_twistValid = false;
    static float s_twistLock = 0.0f;
    static uintptr_t s_prevPawn = 0;
    static int s_prevSrc = -1;
    static DWORD s_logAt = 0;
    static float s_peakDeg = 0.0f;
    const ImmQuat kIdent = { 0, 0, 0, 1 };

    if (g_cfg.immersiveHeadRot != s_prevCfg) {
        s_prevCfg = g_cfg.immersiveHeadRot;
        Log("camera: immersive head rotation %s", g_cfg.immersiveHeadRot ? "ON (3D flips/somersaults/rolls)" : "OFF (level horizon)");
    }
    if (g_cfg.immersiveVehicle != s_prevVehCfg) {
        s_prevVehCfg = g_cfg.immersiveVehicle;
        Log("camera: immersive vehicle tilt %s", g_cfg.immersiveVehicle ? "ON (pitch & roll follow vehicle)" : "OFF (level horizon)");
    }
    const bool anyEnabled = (g_cfg.immersiveHeadRot != 0) || (g_cfg.immersiveVehicle != 0);
    if (!anyEnabled) {
        s_cur = kIdent;
        s_twist = kIdent;
        s_twistValid = false;
        s_twistLock = 0.0f;
        s_peakDeg = 0.0f;
        g_immTiltWorld = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
        g_immTiltDeg = 0.0f;
        return;
    }

    if (pawn != s_prevPawn) {
        s_prevPawn = pawn;
        s_twistValid = false;
        s_twistLock = 0.0f;
        s_prevSrc = -1;
    }

    const float pdt = fminf(fmaxf(dt, 0.001f), 0.1f);
    ImmQuat target = kIdent;
    float rawTiltDeg = 0.0f;
    float wUsed = 0.0f;
    float headUz = 1.0f;
    bool have = false;
    int src = 0;   // 0=none, 1=robotHead, 2=puppetHead, 3=vehicleHull
    const char* srcName = "none";
    bool isFlyer = false;

    const float tiltThresh = fminf(fmaxf(g_cfg.immersiveTiltAngle, 0.0f), 75.0f);
    const bool immVeh = (g_cfg.immersiveVehicle != 0) && vehicle && !WeaponsTRexForm();
    if (g_cfg.transformMode >= 1 && WeaponsTransforming()) {
        // Keep horizon steady during TransformMode 1/2/3 (cockpit arc / 3P orbit) for VR comfort.
    } else if (immVeh && pawnYawOk) {
        isFlyer = WeaponsFlyingForm();
        Mat3 t = {};
        bool gotVehRot = false;
        if (isFlyer) {
            // Flyers (jets, helicopter, Swoolock): use authoritative pawn Actor.Rotation directly so animated wing/torso flap never spikes tilt.
            static int s_rotOffF = -2;
            if (s_rotOffF == -2) s_rotOffF = PropOffset("Engine.Actor.Rotation");
            int arot[3] = {};
            if (s_rotOffF >= 0 && pawn && ReadMem(pawn + s_rotOffF, arot, sizeof arot)) {
                t = RotatorToMat(arot[0], 0, arot[2]);
                gotVehRot = true;
            }
        } else {
            float vrot[9];
            if (BodyVehicleSeatRot(vrot)) {
                for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) t.m[r][c] = vrot[r * 3 + c];
                gotVehRot = true;
            } else {
                static int s_rotOff = -2;
                if (s_rotOff == -2) s_rotOff = PropOffset("Engine.Actor.Rotation");
                int arot[3] = {};
                if (s_rotOff >= 0 && pawn && ReadMem(pawn + s_rotOff, arot, sizeof arot)) {
                    t = RotatorToMat(arot[0], 0, arot[2]);
                    gotVehRot = true;
                }
            }
        }
        if (gotVehRot) {
            // Extract signed pitch & roll independently and reconstruct zero-yaw tilt (eliminates bank+dive yaw leakage).
            int vp = 0, vy = 0, vr = 0;
            MatToRotator(t, vp, vy, vr);
            const float dpu = 360.0f / 65536.0f;
            float pDeg = (short)(uint16_t)vp * dpu;
            float rDeg = (short)(uint16_t)vr * dpu;
            float pGain = isFlyer ? (chase ? 0.42f : 0.65f) : (chase ? 0.35f : 0.72f);
            float rGain = isFlyer ? (chase ? 0.42f : 0.65f) : (chase ? 0.35f : 0.72f);
            float maxA  = isFlyer ? (chase ? 34.0f : 48.0f) : (chase ? 24.0f : 38.0f);
            float effPDeg = fminf(fmaxf(pDeg * pGain, -maxA), maxA);
            float effRDeg = fminf(fmaxf(rDeg * rGain, -maxA), maxA);
            int effPuu = (int)lroundf(effPDeg / dpu) & 0xFFFF;
            int effRuu = (int)lroundf(effRDeg / dpu) & 0xFFFF;
            Mat3 mPure = RotatorToMat(effPuu, 0, effRuu);
            headUz = mPure.m[2][2];
            Mat3 ry = RotatorToMat(0, pawnYaw, 0);
            Mat3 tWorld = Mul(ry, Mul(mPure, CTr(ry)));
            target = ImmMatToQuat(tWorld);
            rawTiltDeg = sqrtf(pDeg * pDeg + rDeg * rDeg);
            wUsed = pGain;
            have = true;
            src = 3;
            srcName = isFlyer ? "flyer" : "vehicle";
            s_twistValid = false;
            s_twistLock = 0.0f;
        }
    } else if (g_cfg.immersiveHeadRot && !vehicle && (scene || (!WeaponsMountedTurret(pawn) && !g_jumpPadFlight.load(std::memory_order_relaxed)))) {
        float hm[9];
        bool got = false;
        if (scene && g_scenePuppet) {
            got = BodyPuppetHeadRot(hm);
            if (got) { src = 2; srcName = "puppet"; }
        } else {
            got = BodyHeadRot(hm);
            if (got) { src = 1; srcName = scene ? "sceneHead" : "head"; }
        }
        if (got) {
            Mat3 Rw;
            for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) Rw.m[r][c] = hm[r * 3 + c];
            if (g_headFaceFlip) {
                for (int r = 0; r < 3; r++) { Rw.m[r][0] = -Rw.m[r][0]; Rw.m[r][1] = -Rw.m[r][1]; }
            }
            if (src != s_prevSrc) { s_twistValid = false; s_twistLock = 0.0f; }
            const float uz = Rw.m[2][2];
            headUz = uz;
            ImmQuat qw = ImmMatToQuat(Rw);
            const float lockTarget = ImmSmoothstep(0.30f, 0.10f, uz);
            float tl = sqrtf(qw.z * qw.z + qw.w * qw.w);
            ImmQuat twNow = tl > 1e-4f ? ImmQuat{ 0, 0, qw.z / tl, qw.w / tl } : kIdent;
            if (!s_twistValid) {
                s_twist = twNow;
                s_twistValid = true;
            } else if (lockTarget < 0.99f) {
                float kt = (1.0f - lockTarget) * (1.0f - expf(-pdt / 0.06f));
                s_twist = ImmQSlerp(s_twist, twNow, kt);
            }
            s_twistLock += (lockTarget - s_twistLock) * (1.0f - expf(-pdt / 0.08f));
            ImmQuat qTilt = ImmQMul(qw, ImmQConj(s_twist));
            rawTiltDeg = 2.0f * acosf(fminf(fabsf(qTilt.w), 1.0f)) * 57.29578f;
            const bool calmScene = scene;
            if (calmScene) {
                wUsed = CameraIsL01BridgeLookAround() ? 0.0f : ImmSmoothstep(0.30f, 0.05f, uz) * 0.65f;
                target = ImmQSlerp(kIdent, qTilt, wUsed);
            } else {
                const bool forceFull = WeaponsTransforming() || g_special;
                wUsed = forceFull ? 1.0f : ImmersiveDeadzoneScale(rawTiltDeg, tiltThresh);
                target = ImmQSlerp(kIdent, qTilt, wUsed);
            }
            have = true;
        }
    }
    s_prevSrc = src;

    const float tau = have ? (src == 3 ? (isFlyer ? 0.065f : 0.085f) : (rawTiltDeg > 20.0f ? 0.045f : 0.065f)) : 0.16f;
    const float k = 1.0f - expf(-pdt / tau);
    s_cur = ImmQSlerp(s_cur, target, k);
    g_immTiltDeg = 2.0f * acosf(fminf(fabsf(s_cur.w), 1.0f)) * 57.29578f;
    if (g_immTiltDeg < 0.08f && !have) {
        s_cur = kIdent;
        g_immTiltDeg = 0.0f;
    }
    g_immTiltWorld = QuatToMat(s_cur.x, s_cur.y, s_cur.z, s_cur.w);

    DWORD now = GetTickCount();
    if (g_immTiltDeg > s_peakDeg) s_peakDeg = g_immTiltDeg;
    const float logMin = (src == 3) ? 5.0f : 10.0f;
    const DWORD logGap = (src == 3) ? 600u : 350u;
    if ((g_immTiltDeg > logMin && now - s_logAt >= logGap) || (s_peakDeg > 12.0f && g_immTiltDeg < 3.0f)) {
        s_logAt = now;
        int ip = 0, iy = 0, ir = 0;
        MatToRotator(g_immTiltWorld, ip, iy, ir);
        const float dpu = 360.0f / 65536.0f;
        Log("camera: immersive tilt %.1f deg (raw %.1f, peak %.1f, uz=%.2f; world p=%.1f y=%.1f r=%.1f; src=%s w=%.2f flipLock=%.2f)",
            g_immTiltDeg, rawTiltDeg, s_peakDeg, headUz,
            (short)(uint16_t)ip * dpu, (short)(uint16_t)iy * dpu, (short)(uint16_t)ir * dpu,
            srcName, wUsed, s_twistLock);
        if (g_immTiltDeg < 3.0f) s_peakDeg = 0.0f;
    }
}

// ---- Smooth post-cutscene fly-in into character's head/body ([VR] CutsceneExitGlide=1) ----
// Eliminates the abrupt 1-frame teleport when a 3rd-person or 1st-person cutscene hands control back to gameplay:
// - Captures the exact final cutscene eye-center & yaw (from ApplyHead in 3P cutscenes or FirstPerson in 1P scenes).
// - Glides along a C2 smootherstep curve (zero velocity & zero acceleration at both ends) straight into the player's
//   live eyes, easing yaw along the shortest arc (for 3P exits) and falling back to a wall-safe rear swoop-in when a
//   montage/flyover ended > 3200 uu away or behind solid geometry.
// - While flying in from a 3P cutscene outside the head (dist > 65 uu), keeps the character's head & native body
//   intact (no headless robot!) and smoothly blends into VRIK hands over 0.24 s right as the camera enters the visor.
static struct {
    bool wasCutscene;
    bool was3P;
    Vec3 lastEyeCenter;
    int lastYaw;
    DWORD lastTick;
    int frames;
} g_cutTrack;

static struct {
    bool active;
    bool was3P;
    bool outsideWas;
    float elapsed;
    float duration;
    Vec3 startPos;
    float startYaw;
    float targetYaw;
    float curYaw;
    Vec3 curBase;
    float curDist;
    DWORD lastTick;
    DWORD bodyFadeStart;
} g_cutGlide;

static std::atomic<bool>  g_xform3POutside{ false };
static std::atomic<bool>  g_pawnIsProne{ false };
static std::atomic<float> g_sceneArmBlend{ 1.0f };
static std::atomic<float> g_liveEyeX{ 0.0f }, g_liveEyeY{ 0.0f }, g_liveEyeZ{ 0.0f };
static std::atomic<float> g_liveFwdX{ 1.0f }, g_liveFwdY{ 0.0f }, g_liveFwdZ{ 0.0f };
static std::atomic<DWORD> g_liveEyeTick{ 0 };

static struct {
    bool  active = false;
    float elapsed = 0.0f;
    float duration = 0.34f;
    Vec3  startEye = {};
    Vec3  startBase = {};
    float startYaw = 0.0f;
    DWORD lastTick = 0;
} g_cutEnterGlide;

static struct {
    bool  valid = false;
    Vec3  eye = {};
    Vec3  base = {};
    float yaw = 0.0f;
    DWORD tick = 0;
} g_lastPlayState;

bool CameraPawnIsProne()
{
    return g_pawnIsProne.load(std::memory_order_relaxed);
}

float CameraSceneArmBlend()
{
    return g_sceneArmBlend.load(std::memory_order_relaxed);
}

bool CameraTransform3POutside()
{
    return g_xform3POutside.load(std::memory_order_relaxed);
}

bool CameraLiveEyeWorld(float eyeW[3], float fwdW[3])
{
    DWORD t = g_liveEyeTick.load(std::memory_order_relaxed);
    if (!t || GetTickCount() - t > 250) return false;
    if (eyeW) {
        eyeW[0] = g_liveEyeX.load(std::memory_order_relaxed);
        eyeW[1] = g_liveEyeY.load(std::memory_order_relaxed);
        eyeW[2] = g_liveEyeZ.load(std::memory_order_relaxed);
    }
    if (fwdW) {
        fwdW[0] = g_liveFwdX.load(std::memory_order_relaxed);
        fwdW[1] = g_liveFwdY.load(std::memory_order_relaxed);
        fwdW[2] = g_liveFwdZ.load(std::memory_order_relaxed);
    }
    return true;
}

bool CameraCutsceneGlideOutside()
{
    return g_cutGlide.active && g_cutGlide.was3P && g_cutGlide.curDist > 65.0f && (GetTickCount() - g_cutGlide.lastTick < 250);
}

float CameraCutsceneGlideBodyWeight()
{
    if (CameraCutsceneGlideOutside()) return 0.0f;
    if (!g_cutGlide.bodyFadeStart) return 1.0f;
    float age = (GetTickCount() - g_cutGlide.bodyFadeStart) * 0.001f;
    if (age >= 0.24f) {
        g_cutGlide.bodyFadeStart = 0;
        return 1.0f;
    }
    float t = age / 0.24f;
    return t * t * (3.0f - 2.0f * t);
}

static void ResetCutsceneGlide()
{
    g_cutTrack = {};
    g_cutGlide = {};
    g_xform3POutside.store(false, std::memory_order_relaxed);
}

static void NoteCutscene3PFrame(const TPOV& rawPov, const VREyeView& eye, int baseYaw)
{
    Vec3 headMid = XrToUE({ eye.headX, eye.headY, eye.headZ });
    Vec3 wHead = Mul(RotatorToMat(0, baseYaw & 0xFFFF, 0), Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
    g_cutTrack.wasCutscene = true;
    g_cutTrack.was3P = true;
    g_cutTrack.lastEyeCenter = { rawPov.x + wHead.x, rawPov.y + wHead.y, rawPov.z + wHead.z };
    g_cutTrack.lastYaw = baseYaw & 0xFFFF;
    g_cutTrack.lastTick = GetTickCount();
    g_cutTrack.frames++;
    g_cutGlide.active = false;
    g_cutGlide.bodyFadeStart = 0;
}

static void NoteCutscene1PFrame(const Vec3& eyeCenter, int baseYaw)
{
    g_cutTrack.wasCutscene = true;
    g_cutTrack.was3P = false;
    g_cutTrack.lastEyeCenter = eyeCenter;
    g_cutTrack.lastYaw = baseYaw & 0xFFFF;
    g_cutTrack.lastTick = GetTickCount();
    g_cutTrack.frames++;
    g_cutGlide.active = false;
    g_cutGlide.bodyFadeStart = 0;
}

static void UpdateCutsceneExitGlide(uintptr_t pawn, const Vec3& targetBase, const Vec3& headMid, float targetBodyYaw, float dt, bool isEye0)
{
    if (!isEye0) return;
    DWORD now = GetTickCount();
    if (!g_cfg.cutsceneExitGlide) {
        g_cutTrack = {};
        g_cutGlide.active = false;
        g_cutGlide.bodyFadeStart = 0;
        return;
    }

    Mat3 targetYawMat = RotatorToMat(0, (int)targetBodyYaw & 0xFFFF, 0);
    Vec3 targetHeadOff = Mul(targetYawMat, Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
    Vec3 targetEye = CAdd(targetBase, targetHeadOff);

    if (g_cutTrack.wasCutscene) {
        bool fresh = g_cutTrack.frames >= 3 && (now - g_cutTrack.lastTick) < 1500;
        bool was3P = g_cutTrack.was3P;
        Vec3 fromPos = g_cutTrack.lastEyeCenter;
        int fromYaw = g_cutTrack.lastYaw;
        g_cutTrack = {};

        if (fresh) {
            Vec3 diff = CSub(targetEye, fromPos);
            float rawDist = sqrtf(diff.x * diff.x + diff.y * diff.y + diff.z * diff.z);
            bool usedFallback = false;
            auto makeRearSwoop = [&]() {
                Vec3 fwd = targetYawMat.col(0);
                Vec3 ideal = { targetEye.x - fwd.x * 420.0f, targetEye.y - fwd.y * 420.0f, targetEye.z + 110.0f };
                float pa[3] = { targetEye.x, targetEye.y, targetEye.z };
                float pb[3] = { ideal.x, ideal.y, ideal.z };
                float tHit = 1.0f;
                if (WorldWallHit(pawn, pa, pb, &tHit)) {
                    float safeT = fmaxf(tHit - 0.12f, 0.28f);
                    fromPos = CAdd(targetEye, CScl(CSub(ideal, targetEye), safeT));
                } else {
                    fromPos = ideal;
                }
                usedFallback = true;
            };

            if (rawDist > 3200.0f) {
                makeRearSwoop();
            } else if (was3P && rawDist > 180.0f) {
                float pa[3] = { targetEye.x, targetEye.y, targetEye.z };
                float pb[3] = { fromPos.x, fromPos.y, fromPos.z };
                float tHit = 1.0f;
                if (WorldWallHit(pawn, pa, pb, &tHit) && tHit < 0.88f) {
                    if (tHit > 0.28f) {
                        fromPos = CAdd(targetEye, CScl(CSub(fromPos, targetEye), fmaxf(tHit - 0.06f, 0.25f)));
                    } else {
                        makeRearSwoop();
                    }
                }
            }

            Vec3 effDiff = CSub(targetEye, fromPos);
            float dist = sqrtf(effDiff.x * effDiff.x + effDiff.y * effDiff.y + effDiff.z * effDiff.z);
            float dYawAbs = fabsf(remainderf(targetBodyYaw - (float)fromYaw, 65536.0f) * 360.0f / 65536.0f);
            if (dist >= 4.0f || (!usedFallback && dYawAbs >= 3.0f)) {
                g_cutGlide.active = true;
                g_cutGlide.was3P = was3P;
                g_cutGlide.elapsed = 0.0f;
                g_cutGlide.duration = was3P
                    ? fminf(fmaxf(0.32f + sqrtf(dist) * 0.012f, 0.32f), 0.65f)
                    : fminf(fmaxf(0.16f + sqrtf(dist) * 0.006f, 0.16f), 0.28f);
                g_cutGlide.startPos = fromPos;
                g_cutGlide.startYaw = (!usedFallback) ? (float)fromYaw : targetBodyYaw;
                g_cutGlide.targetYaw = targetBodyYaw;
                g_cutGlide.curYaw = g_cutGlide.startYaw;
                g_cutGlide.curDist = dist;
                g_cutGlide.outsideWas = was3P && dist > 65.0f;
                g_cutGlide.bodyFadeStart = 0;
                g_cutGlide.lastTick = now;
                float dYawDeg = remainderf(targetBodyYaw - g_cutGlide.startYaw, 65536.0f) * 360.0f / 65536.0f;
                Log("camera: cutscene exit glide started (%.0f uu over %.2f s, %s%s, rawDist %.0f uu, dYaw %.0f deg)",
                    dist, g_cutGlide.duration, was3P ? "3P" : "1P", usedFallback ? " rear-swoop" : "", rawDist, dYawDeg);
            }
        }
    }

    if (!g_cutGlide.active) return;
    g_cutGlide.targetYaw = targetBodyYaw;
    g_cutGlide.elapsed += fminf(fmaxf(dt, 0.0f), 0.1f);
    g_cutGlide.lastTick = now;

    float u = fminf(g_cutGlide.elapsed / fmaxf(g_cutGlide.duration, 0.05f), 1.0f);
    float ease = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);   // C2 smootherstep
    float dYaw = remainderf(g_cutGlide.targetYaw - g_cutGlide.startYaw, 65536.0f);
    g_cutGlide.curYaw = fmodf(g_cutGlide.startYaw + dYaw * ease + 65536.0f, 65536.0f);

    Vec3 curEye = CAdd(g_cutGlide.startPos, CScl(CSub(targetEye, g_cutGlide.startPos), ease));
    Vec3 curHeadOff = Mul(RotatorToMat(0, (int)g_cutGlide.curYaw & 0xFFFF, 0),
                          Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
    g_cutGlide.curBase = CSub(curEye, curHeadOff);
    Vec3 rem = CSub(targetEye, curEye);
    g_cutGlide.curDist = sqrtf(rem.x * rem.x + rem.y * rem.y + rem.z * rem.z);

    bool outsideNow = g_cutGlide.was3P && g_cutGlide.curDist > 65.0f;
    if (g_cutGlide.outsideWas && !outsideNow) {
        g_cutGlide.bodyFadeStart = now;
        Log("camera: cutscene exit glide entered visor (%.0f uu left, %.0f%%)", g_cutGlide.curDist, u * 100.0f);
    }
    g_cutGlide.outsideWas = outsideNow;

    if (u >= 1.0f) {
        g_cutGlide.active = false;
        g_cutGlide.curDist = 0.0f;
        Log("camera: cutscene exit glide complete");
    }
}

static std::atomic<uint32_t> g_floorSnapGen{ 0 };
static std::atomic<bool> g_resetStickCrouchReq{ false };

void CameraSnapFloorScale()
{
    g_floorSnapGen.fetch_add(1, std::memory_order_release);
    g_resetStickCrouchReq.store(true, std::memory_order_release);
}

static float ReadLivePawnStandingCollHeight(uintptr_t pawn, bool brutEye)
{
    if (pawn && !brutEye && g_pl.pawn == pawn && g_pl.savedCylH > 20.0f) return g_pl.savedCylH;
    if (brutEye && g_pl.pawn == pawn && g_pl.savedCylH >= 550.0f) return g_pl.savedCylH;
    if (pawn) {
        static int s_colOff = -2, s_cylOff = -2, s_hOff = -2;
        if (s_colOff == -2) {
            s_colOff = PropOffset("Engine.Actor.CollisionComponent");
            s_cylOff = PropOffset("Engine.Pawn.CylinderComponent");
            s_hOff = PropOffset("Engine.CylinderComponent.CollisionHeight");
        }
        if (s_hOff > 0) {
            uintptr_t comp = (s_colOff > 0) ? ReadU32(pawn + s_colOff) : 0;
            if (!comp && s_cylOff > 0) comp = ReadU32(pawn + s_cylOff);
            if (comp && IsLiveObject(comp)) {
                bool ok = false;
                uint32_t u = ReadU32(comp + s_hOff, &ok);
                float ch = 0.0f;
                if (ok) {
                    memcpy(&ch, &u, 4);
                    if (isfinite(ch) && ch >= 20.0f && ch <= 2000.0f && (!brutEye || ch >= 550.0f))
                        return ch;
                }
            }
        }
    }
    return brutEye ? (EngineIsMultiplayer(pawn) ? 620.0f : 1000.0f) : 225.0f;
}

// The player's own pawn is the view target: draw from its eyes, aim with the right controller. false = not the
// player's view (the caller applies the head only).
static bool FirstPerson(uintptr_t cam, TPOV* pov, const VREyeView& eye)
{
    g_aimValid = false;
    g_vehicleShotValid = false;
    if (!g_cfg.cameraMode) return false;
    if (!g_fp.ready || !g_pad.ready) return false;
    uintptr_t pc = ReadU32(cam + g_pad.pcOwner);
    uintptr_t pawn = pc ? ReadU32(pc + g_fp.pawn) : 0;
    if (pawn) { g_playerPawn = pawn; g_playerPawnTick = GetTickCount(); }
    float loc[3];
    if (pawn && !ReadVec(pawn + g_fp.location, loc)) return false;
    // A scripted view (the view target is not the pawn: a cinematic camera) with the player's robot shown and near the
    // game's camera (a walk-and-talk, a staged moment): seen from the robot's head, as it is animated (CutsceneFirstPerson).
    // A cutscene that hides the pawn or plays far from it stays the game's camera + the head (3D around you).
    bool scene = false;
    bool fake = g_fakeSceneUntil && GetTickCount() < g_fakeSceneUntil;
    static DWORD leftAt;
    // [VR] a lever pulled by hand (LeverByHand): the game's own camera on it (a scripted view ~1.5 s after it is taken)
    // is no scene - the player stays in their own eyes, the hands shown, the hand on the handle (user, 2026-11-15:
    // "the hand disappears, it is not on the handle": the scene hid the hands and the lever lost the hand).
    // The game's camera stays on the lever's a moment after its pull (0.5 - 1 s, MockXR OBJ06): no scene either (the
    // scene look turned the robot 7 - 10 deg after each pull - item 14: "nothing moves the player").
    const DWORD tick = GetTickCount();
    if (g_fakeLeverCam && pawn && eye.eye == 0) {
        uintptr_t want = tick < g_fakeLeverViewUntil ? (g_fakeLeverCam2 && tick >= g_fakeLeverCutAt ? g_fakeLeverCam2 : g_fakeLeverCam) : pawn;
        if (tick >= g_fakeLeverViewUntil) g_fakeLeverCam = 0;
        if (ReadU32(cam + g_fp.viewTarget) != want) *(volatile uint32_t*)(cam + g_fp.viewTarget) = (uint32_t)want;
    }
    const uintptr_t viewTarget = ReadU32(cam + g_fp.viewTarget);
    static uintptr_t leverCam;
    static DWORD leverCamAt, leverEndAt, leverFollowAt;
    static bool leverActWas, leverFollow;
    bool leverAct = pawn && !fake && g_cfg.leverByHand && (LeverInteractionActive() || tick < g_fakeLeverUntil);
    bool leverOn = leverAct && viewTarget != pawn;
    if (leverOn) { leverCam = viewTarget; leverCamAt = tick; }
    if (leverAct) leverFollow = false;
    else if (leverActWas) leverEndAt = tick;
    leverActWas = leverAct;
    // [VR] Headset 2026-11-17, item 23 ("in Vortex's scene, when he pulled the lever that drops the bridge's supports,
    // the camera must not fly away from Vortex's face"): the pull's end cuts to the game's camera on what it did -
    // CameraActor_8844 for 2.2 s after the ridge's lever (TnInteractLever_540), a 52 s cinematic after the bridge's
    // (TnInteractLever_1092) - and CutsceneGameCamera (L04) gave those to the game's camera. A scripted view that is on
    // when a by-hand lever's interaction ends, or comes within 1.5 s of it, is the lever's own scene: the player's own
    // eyes through all its cuts, until the view is the pawn's again (at most 2 min).
    if (!leverAct && pawn && !fake && viewTarget && viewTarget != pawn) {
        if (!leverFollow && leverEndAt && tick - leverEndAt < 4000) {
            leverFollow = true;
            leverFollowAt = tick;
            leverEndAt = 0;
        }
        if (leverFollow && tick - leverFollowAt > 120000) {
            leverFollow = false;
            Log("camera: the lever's scene goes on past 2 min - left to the scripted views' own rules");
        }
        if (leverFollow) {
            if (viewTarget != leverCam && leverCam && eye.eye == 0) {
                char vn[64] = "?";
                ObjName(viewTarget, vn, sizeof vn);
                Log("camera: the lever's scene cut to %s - still the player's own eyes", vn);
            }
            leverCam = viewTarget;
            leverCamAt = tick;
        }
    } else if (!leverAct) leverFollow = false;
    // When ALREADY mounted in 1P on a turret, clear lever/scene auto-3P immediately; also skip updating autoCut during lever/turret.
    if (WeaponsMountedTurret(pawn) || WeaponsTurretMounting(pawn)) {
        g_cutClass.latchedThirdPerson = false;
        g_cutClass.wideSince = 0;
    }
    static uintptr_t s_lookAroundCls = 0;
    static uint32_t s_lookAroundCnt = 0;
    const bool vtIsPawn = (viewTarget && viewTarget == pawn);
    if (!vtIsPawn && (!s_lookAroundCls || !IsLiveObject(s_lookAroundCls))) {
        uint32_t oc = ObjCount();
        if (oc != s_lookAroundCnt) { s_lookAroundCnt = oc; s_lookAroundCls = FindObject("TransGame.TnLookAroundCameraActor"); }
    }
    const bool isLookAroundVt = !vtIsPawn && s_lookAroundCls && IsLiveObject(viewTarget) && IsA(viewTarget, s_lookAroundCls);
    const bool isLookAroundActive = isLookAroundVt &&
        (fabsf(*(float*)(viewTarget + kLacLeft)) > 1.0f || fabsf(*(float*)(viewTarget + kLacRight)) > 1.0f ||
         fabsf(*(float*)(viewTarget + kLacUp)) > 1.0f || fabsf(*(float*)(viewTarget + kLacDown)) > 1.0f);
    // Update QTE eligibility & duel finisher 1P state for this frame's cutscene / view target.
    static bool s_inDuelFinisherCam = false;
    static int hidOff = -2;
    static uint32_t hidMask;
    if (hidOff == -2) { hidOff = PropOffset("Engine.Actor.bHidden", &hidMask); Log("camera: Actor.bHidden +%X mask %X", hidOff, hidMask); }
    const bool pawnShown = pawn && hidOff > 0 && hidMask && !(ReadU32(pawn + hidOff) & hidMask);
    bool isDuelFinisherCam = false;
    bool isBridgeLookAround = false;
    if (vtIsPawn) {
        s_inDuelFinisherCam = false;
        g_cutSkipBlocked.store(false, std::memory_order_relaxed);
        g_cutAllowsQTE.store(BodyIsGrimlock() || BodyIsBruticus(), std::memory_order_relaxed);
    } else {
        char pkQ[96] = "", vtQ[96] = "";
        if (IsLiveObject(viewTarget)) { ObjName(PackageOf(viewTarget), pkQ, sizeof pkQ); ObjName(viewTarget, vtQ, sizeof vtQ); }
        isBridgeLookAround = isLookAroundVt && StrContainsCI(pkQ, "ArkBridge");
        isDuelFinisherCam = IsDuelFinisherOrStruggle(vtQ, pkQ);
        s_inDuelFinisherCam = isDuelFinisherCam;
        const bool isVig = StrContainsCI(pkQ, "_VIG_") || StrContainsCI(pkQ, "_VIG");
        const bool isGrimCell = StrContainsCI(pkQ, "GrimlockCell") || StrContainsCI(pkQ, "Shockwave");
        const bool isInteractiveDesign1P = !isVig && pawnShown && (StrContainsCI(pkQ, "_DESIGN_") || StrContainsCI(pkQ, "_DSN_") || g_cutClass.intent == kCutPersonal1P);
        const bool isSwIntro = IsSoundwaveChar() && (viewTarget && viewTarget != pawn) && StrContainsCI(pkQ, "L05_Soundwave_VIG") && (isLookAroundVt || !pawnShown);
        g_cutSkipBlocked.store(isSwIntro, std::memory_order_relaxed);
        const bool allow = !isSwIntro && (isDuelFinisherCam || isLookAroundVt || isGrimCell || isInteractiveDesign1P ||
                           (StrContainsCI(pkQ, "OptiMegs") && !StrContainsCI(vtQ, "TransitionCam")) ||
                           ((BodyIsGrimlock() || BodyIsBruticus()) && !isVig));
        g_cutAllowsQTE.store(allow, std::memory_order_relaxed);
    }
    const bool turretCinBoarding = pawn && CameraCinematic() && !WeaponsTurretReady(pawn);
    const bool turretMountCam = pawn && !fake && !turretCinBoarding && (WeaponsMountedTurret(pawn) || WeaponsTurretMounting(pawn));
    if (turretMountCam) {
        g_cutClass.latchedThirdPerson = false;
        g_cutClass.wideSince = 0;
    }
    if (pawn && !fake && !turretMountCam && viewTarget && viewTarget != pawn && viewTarget != pc) {
        BodyWantPuppet();
    }
    const bool autoCutThirdPerson = !fake && !leverOn && !turretMountCam &&
                                    UpdateCutsceneAutoThirdPerson(viewTarget, pawn, pc, *pov, pawnShown, eye.eye == 0, tick);
    const bool isAction1P = isDuelFinisherCam || (g_cutClass.intent == kCutAction1P);
    if (leverFollow && !pawnShown && CameraCinematic() && g_cutClass.mat.found &&
        g_cutClass.mat.interpLen >= 15.0f && (g_cutClass.mat.cutCount >= 4 || g_cutClass.mat.uniqueCams >= 3)) {
        leverFollow = false;
        Log("camera: post-lever full story cinematic detected -> releasing to 3rd-person camera");
    }
    bool leverView = leverOn || (!autoCutThirdPerson && pawn && !fake && leverCam && viewTarget == leverCam && (leverFollow || tick - leverCamAt < 2500));
    if (!leverView) leverCam = 0;
    if (eye.eye == 0) g_leverViewActive.store(leverView, std::memory_order_relaxed);
    static bool leverViewWas, leverOnWas, leverFollowWas;
    if ((leverView != leverViewWas || leverOn != leverOnWas || leverFollow != leverFollowWas) && eye.eye == 0) {
        leverViewWas = leverView;
        leverOnWas = leverOn;
        leverFollowWas = leverFollow;
        char vn[64] = "?";
        ObjName(viewTarget, vn, sizeof vn);
        Log("camera: the lever's scripted view %s (view target %s)", leverOn ? "kept in first person (the player's own eyes)" :
            leverFollow ? "- the scene its pull set off: still the player's own eyes" :
            leverView ? "on after its pull - still the player's own eyes" : "over", vn);
    }
    static bool      s_hadCinInScene = false;
    static uintptr_t s_cutBlendVt = 0;
    if (CameraCinematic() && pawn && viewTarget != pawn && viewTarget != pc) {
        s_hadCinInScene = true;
        s_cutBlendVt = 0;
    }
    if (!pawn || viewTarget == pawn) {
        s_hadCinInScene = false;
        s_cutBlendVt = 0;
    }
    // If UE3 switches to a DIFFERENT camera actor while blending, release the old exit-blend latch
    if (s_cutBlendVt != 0 && viewTarget != s_cutBlendVt) {
        s_cutBlendVt = 0;
    }
    const bool cutBlendCandidate = pawn && !fake && viewTarget != pawn && viewTarget != pc && pawnShown &&
                                   !CameraCinematic() && !isLookAroundVt && !isDuelFinisherCam && !isBridgeLookAround &&
                                   !WeaponsVehicleForm() && !WeaponsTRexForm() && !CameraPawnIsProne() &&
                                   !WeaponsMountedTurret(pawn) && !WeaponsTurretMounting(pawn) &&
                                   !ScenePawnIsDowned(pawn) && ScenePawnHealthAlive(pawn) &&
                                   !ScenePcIgnoreMoveInput(pc) && !ScenePcIgnoreLookInput(pc);
    if (cutBlendCandidate && s_hadCinInScene && s_cutBlendVt == 0) {
        s_cutBlendVt = viewTarget;
        s_hadCinInScene = false;
        Log("camera: cinematic ended during ViewTarget blend -> locked 1P VR IK until ViewTarget==pawn");
    }
    const bool cutBlendPlay = cutBlendCandidate && s_cutBlendVt != 0 && s_cutBlendVt == viewTarget;
    if (!cutBlendCandidate) s_cutBlendVt = 0;

    // When UE3 blends back to gameplay after a bomb/cutscene (e.g. L04c post-bomb escape), ViewTarget briefly
    // becomes PlayerController (pc) for ~1.0 s while the player is ALREADY controlling their visible pawn!
    // Treat pcViewPlay directly as 1st-person gameplay so the player NEVER runs in 3rd-person for the first seconds!
    const bool pcViewPlay = pawn && !fake && viewTarget == pc && pawnShown;
    // Free-walk LookAround scenes (e.g. L02a_MapRoom Perceptor): player has full move + look control
    // while bCinematicMode=0. Treat directly as normal 1P VR gameplay (like pcViewPlay/cutBlendPlay)
    // so body IK follows VR head, hands stay 1:1 with controllers, and there are zero forced snaps!
    const bool freeWalkPlay = pawn && !fake && isLookAroundVt && !CameraCinematic() && !isBridgeLookAround &&
                              pawnShown && !WeaponsVehicleForm() && !WeaponsTRexForm() && !CameraPawnIsProne() &&
                              !ScenePawnIsDowned(pawn) && ScenePawnHealthAlive(pawn) &&
                              !ScenePcIgnoreMoveInput(pc) && !ScenePcIgnoreLookInput(pc);
    if (leverView || freeWalkPlay || cutBlendPlay) {
        g_cutAllowsQTE.store(false, std::memory_order_relaxed);
    }
    static DWORD s_sceneGraceUntil = 0;
    static bool  s_sceneGracePuppet = false;
    const bool prevScene = g_scene;
    if (pawn && !leverView && !pcViewPlay && !cutBlendPlay && !freeWalkPlay && !turretMountCam && (fake || ReadU32(cam + g_fp.viewTarget) != pawn)) {
        float dx = pov->x - loc[0], dy = pov->y - loc[1], dz = pov->z - loc[2];
        const float pawnCamDist = sqrtf(dx * dx + dy * dy + dz * dz);
        float head[3];
        // Tight proximity for regular CameraActor cutscenes (1300 enter / 1800 stay, scaled for giant characters like
        // Grimlock/Bruticus so close-ups remain 1st-person!), while LookAround, Action-1P, and direct-LOS vignettes use generous bounds.
        const float giantScale = fminf(fmaxf(kWorldScale / 200.0f, 1.0f), 2.5f);
        char pkLim[96] = "";
        if (IsLiveObject(viewTarget)) ObjName(PackageOf(viewTarget), pkLim, sizeof pkLim);
        const float camLim = (isLookAroundActive || isAction1P || g_cutClass.intent == kCutPersonal1P || HasCI(pkLim, "FinalPlatform")) ? (g_scene ? 6500.0f : 4500.0f)
                           : (g_cutClass.intent == kCutVignetteLos1P) ? (8000.0f * giantScale)
                           : ((g_scene ? 1800.0f : 1300.0f) * giantScale);
        bool nearCam = fake || turretMountCam || pawnCamDist < camLim;
        bool shown = pawnShown;
        g_scenePuppet = false;
        int scenePol = (fake || turretMountCam) ? 1 : SceneCameraPolicy(ReadU32(cam + g_fp.viewTarget), pawn, pawnShown);
        bool sceneFp = g_cfg.cutsceneFirstPerson && !g_cutClass.finalPlatformShot3P && (fake || turretMountCam || scenePol == 1 || (scenePol == 0 && !autoCutThirdPerson));
        bool okPawn = sceneFp && nearCam && (shown || turretMountCam) && SceneHeadWorld(head) && (turretMountCam || (!WeaponsVehicleForm() && !WeaponsTRexForm()));
        bool okPuppet = false;
        float puppetCamDist = 1e9f;
        float puppetHead[3] = {}, puppetEye[3] = {}, puppetFace[3] = {}, my = 0.0f;
        if (sceneFp && !fake && !turretMountCam) {
            BodyWantPuppet();
            float at[3] = { pov->x, pov->y, pov->z };
            const float maxZDiff = (isDuelFinisherCam || isLookAroundActive) ? 1600.0f : 800.0f;
            if (BodyPuppetHead(at, (isLookAroundActive || isDuelFinisherCam) ? 6500.0f : camLim, puppetHead, &my, puppetEye, puppetFace) &&
                fabsf(puppetHead[2] - pov->z) <= maxZDiff) {
                float pdx = pov->x - puppetHead[0], pdy = pov->y - puppetHead[1], pdz = pov->z - puppetHead[2];
                puppetCamDist = sqrtf(pdx * pdx + pdy * pdy + pdz * pdz);
                okPuppet = true;
            }
        }
        bool ok = false;
        if (okPuppet && (!okPawn || puppetCamDist < pawnCamDist * 1.15f || (s_sceneGracePuppet && tick < s_sceneGraceUntil))) {
            memcpy(g_puppetHead, puppetHead, sizeof g_puppetHead);
            memcpy(g_puppetEye, puppetEye, sizeof g_puppetEye);
            memcpy(g_puppetFace, puppetFace, sizeof g_puppetFace);
            g_puppetYaw = fmodf(my - (g_meshYawKnown ? g_meshYawOff : -16384.0f) + 131072.0f, 65536.0f);
            g_scenePuppet = true;
            ok = true;
        } else if (okPawn) {
            g_scenePuppet = false;
            ok = true;
        }
        // 800 ms handoff bridge across pawn <-> puppet swaps and skip/pause hitches (eliminates 1P<->3P strobe!).
        const bool sceneStillScripted = CameraCinematic() || ScenePcIgnoreMoveInput(pc) || ScenePcIgnoreLookInput(pc);
        if (ok) {
            s_sceneGraceUntil = tick + 800;
            s_sceneGracePuppet = g_scenePuppet;
        } else if (g_scene && sceneFp && sceneStillScripted && tick < s_sceneGraceUntil && !WeaponsVehicleForm() && !WeaponsTRexForm()) {
            ok = true;
            g_scenePuppet = s_sceneGracePuppet;
        } else if (!sceneStillScripted) {
            s_sceneGraceUntil = 0;
        }
        const bool instant1P = turretMountCam || isLookAroundActive || scenePol == 1 || (g_cutClass.classified && !g_cutClass.latchedThirdPerson);
        if (eye.eye == 0) g_sceneFrames = (ok && (instant1P || g_scene)) ? std::max(g_sceneFrames + 1, 2) : ok ? g_sceneFrames + 1 : 0;
        bool was = g_scene;
        g_scene = ok && (g_scene || instant1P || g_sceneFrames >= 2);
        if (g_scene && !was) {
            if (!leftAt || GetTickCount() - leftAt > 3000) g_sceneAlign = true;
            DWORD nowEnt = GetTickCount();
            if (g_lastPlayState.valid && (nowEnt - g_lastPlayState.tick) < 600) {
                g_cutEnterGlide.active = true;
                g_cutEnterGlide.elapsed = 0.0f;
                g_cutEnterGlide.duration = 0.22f;
                g_cutEnterGlide.startEye = g_lastPlayState.eye;
                g_cutEnterGlide.startBase = g_lastPlayState.base;
                g_cutEnterGlide.startYaw = g_lastPlayState.yaw;
                g_cutEnterGlide.lastTick = nowEnt;
            }
        }
        if (!g_scene) g_cutEnterGlide.active = false;
        if (!g_scene && was) leftAt = GetTickCount();
        if (g_scene != was)
            Log("camera: scripted view %s (the game's camera %.0f from the pawn, %s)", g_scene ? "seen from the robot's head" : "left to the game's camera",
                pawnCamDist, shown ? "shown" : "hidden");
        scene = g_scene;
    } else if (g_scene) {
        g_scene = false;
        g_sceneFrames = 0;
        s_sceneGraceUntil = 0;
        Log("camera: scripted view over");
    }
    if (eye.eye == 0) {
        static uintptr_t s_l01PawnCache = 0;
        static bool s_isL01Pkg = false;
        if (pawn && (pawn != s_l01PawnCache || !s_isL01Pkg)) {
            char pn[96] = "";
            if (IsLiveObject(pawn) && ObjName(PackageOf(pawn), pn, sizeof pn)) {
                s_l01PawnCache = pawn;
                const bool isL01 = !_strnicmp(pn, "L01_TheExodus", 13);
                if (isL01 && !s_isL01Pkg) {
                    Log("camera: L01 control-confirm context armed (%s)", pn);
                }
                s_isL01Pkg = isL01;
            }
            if (!s_isL01Pkg && cam && IsLiveObject(cam) && ObjName(PackageOf(cam), pn, sizeof pn) &&
                !_strnicmp(pn, "L01_TheExodus", 13)) {
                s_l01PawnCache = pawn;
                s_isL01Pkg = true;
                Log("camera: L01 control-confirm context armed (%s, cam)", pn);
            }
        } else if (!pawn) {
            s_l01PawnCache = 0;
            s_isL01Pkg = false;
        }
        const DWORD nowL01 = GetTickCount();
        const bool br = (scene && isBridgeLookAround) || (s_isL01Pkg && scene && isLookAroundVt && CameraPawnIsProne());
        g_l01BridgeLookAround.store(br, std::memory_order_relaxed);
        if (br) g_l01BridgeLookAroundUntil.store(nowL01 + 4000u, std::memory_order_relaxed);
        const bool bridgeGrace = br || ((int)(g_l01BridgeLookAroundUntil.load(std::memory_order_relaxed) - nowL01) > 0);
        if (s_isL01Pkg && (WeaponsVehicleForm() || WeaponsTransforming()))
            g_l01VehUntil.store(nowL01 + 15000u, std::memory_order_relaxed);
        const DWORD vu = g_l01VehUntil.load(std::memory_order_relaxed);
        const bool vehCtx = s_isL01Pkg && (WeaponsVehicleForm() || WeaponsTransforming() || (vu != 0 && (int)(vu - nowL01) > 0));
        const bool ctrlConfirm = bridgeGrace || vehCtx;
        g_l01ControlConfirm.store(ctrlConfirm, std::memory_order_relaxed);
    }
    static bool s_turMounted = false;
    static bool s_sceneTurAligned = false;
    struct TurretGlide {
        bool active;
        bool isExit;
        Vec3 startRelOffset;
        Vec3 startAnchor;
        Vec3 lastEyeMid;
        bool haveLastEyeMid;
        float startYaw;
        float startHeadYaw;
        float t, dur, stickOff;
        DWORD startTick;
    };
    static TurretGlide g_turGlide = {};
    static bool s_was3PCut = false;
    float trexExecEyeW[3] = {};
    float trexExecRotW[9] = {};
    const bool trexExecCam = !scene && WeaponsTRexForm() && BodyTRexExecutionJawCam(trexExecEyeW, trexExecRotW);
    Mat3 trexJawRotW = {};
    if (trexExecCam) {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                trexJawRotW.m[r][c] = trexExecRotW[r * 3 + c];
    }
    if (!pawn || (ReadU32(cam + g_fp.viewTarget) != pawn && !scene && !leverView && !pcViewPlay && !cutBlendPlay && !freeWalkPlay && !trexExecCam && !turretMountCam)) {
        g_scripted3PCutscene = (pawn != 0 && viewTarget != 0 && viewTarget != pawn && viewTarget != pc && !leverView && !pcViewPlay && !cutBlendPlay && !freeWalkPlay);
        if (!pawn) {
            g_leverViewActive.store(false, std::memory_order_relaxed);
            g_cutMoveLockActive.store(false, std::memory_order_relaxed);
            g_cutMoveLockUntil.store(0u, std::memory_order_relaxed);
            s_was3PCut = false;
        } else if (g_scripted3PCutscene) {
            s_was3PCut = true;
        }
        if (g_bodyInit) Log("camera: first person off (pawn %08X, view target %08X)", (unsigned)pawn, ReadU32(cam + g_fp.viewTarget));
        g_bodyInit = false;
        g_sceneShoot.store(false, std::memory_order_relaxed);
        g_sceneHands.store(false, std::memory_order_relaxed);
        s_turMounted = false;
        s_sceneTurAligned = false;
        g_turGlide = {};
        g_turretGlideOutside = false;
        return false;
    }
    g_scripted3PCutscene = false;

    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = g_lastFrame.QuadPart ? (float)((now.QuadPart - g_lastFrame.QuadPart) / (double)f.QuadPart) : 0.0f;
    g_lastFrame = now;
    if (dt > 0.1f) dt = 0.1f;
    g_turnDt += dt;
    // the body turns once per eye pair (on the left eye), so both eyes of a pair share it
    static float keptYaw;
    static DWORD keptYawAt;
    if (!g_bodyInit) {
        int hp0 = 0, hy0 = 0, hr0 = 0;
        MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hp0, hy0, hr0);
        const bool resumeFromPause = keptYawAt && (GetTickCount() - keptYawAt < 3000 || (scene && !g_cutClass.latchedThirdPerson));
        g_bodyYaw = (scene && resumeFromPause)
                  ? keptYaw
                  : fmodf((float)(((int)pov->yaw - hy0) & 0xFFFF) + 65536.0f, 65536.0f);
        g_bodyInit = true;
        g_turnDt = 0.0f;
        Log("camera: first person on, body yaw %.1f deg (headOff %.1f deg)",
            g_bodyYaw * 360.0f / 65536.0f, (float)(short)(uint16_t)hy0 * 360.0f / 65536.0f);
    }
    static int rotOff = -2;
    if (rotOff == -2) { rotOff = PropOffset("Engine.Actor.Rotation"); Log("camera: Actor.Rotation +%X", rotOff); }
    bool pawnYawOk = rotOff > 0;
    int pawnYaw = pawnYawOk ? (int)(ReadU32(pawn + rotOff + 4, &pawnYawOk) & 0xFFFF) : 0;
    const bool justExitedScene = (prevScene && !scene);
    if (justExitedScene && eye.eye == 0 && pawnYawOk && !WeaponsVehicleForm() && !WeaponsTRexForm() &&
        g_cutTrack.wasCutscene && g_cutTrack.frames >= 3) {
        int hpEx = 0, hyEx = 0, hrEx = 0;
        MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hpEx, hyEx, hrEx);
        int curViewYaw = ((int)g_bodyYaw + hyEx) & 0xFFFF;
        float exitErrDeg = remainderf((float)pawnYaw - (float)curViewYaw, 65536.0f) * 360.0f / 65536.0f;
        if (fabsf(exitErrDeg) > 35.0f) {
            g_bodyYaw = fmodf((float)((pawnYaw - hyEx) & 0xFFFF) + 65536.0f, 65536.0f);
            Log("camera: scripted view exit align toward pawn yaw (err %.0f deg -> glide to %.0f deg)",
                exitErrDeg, (float)(short)(uint16_t)pawnYaw * 360.0f / 65536.0f);
        }
    }
    if (!scene && pawnYawOk) {
        float my;
        if (BodyRobotMeshYaw(&my)) {
            float o = fmodf(my - (float)pawnYaw + 131072.0f, 65536.0f);
            if (!g_meshYawKnown) Log("camera: the robot mesh is turned %.0f deg from the pawn", o * 360.0f / 65536.0f);
            g_meshYawOff = o;
            g_meshYawKnown = true;
        }
    }
    if (scene && g_scenePuppet) { pawnYaw = (int)g_puppetYaw & 0xFFFF; pawnYawOk = true; }
    // VR comfort for 1st-person cutscenes:
    // NEVER spin the player's horizon for animated head/neck glances (e.g. Optimus bound on his knees looking back and
    // forth at Megatron/Starscream) or small pawn/body sway! Keep faceYaw only for eye placement & initial entry, and
    // anchor the view yaw on the torso/pelvis heading with a wide comfort deadzone (default 80 deg, held >= 0.45 s,
    // cooldown 1.5 s, max turn rate 75 deg/s). Switching pawn <-> puppet preserves the exact world yaw with zero jump.
    float pelvisD = 0.0f, faceE[3], faceF[3], faceYaw = 0.0f;
    bool faceOk = scene && SceneFace(faceE, faceF) && FaceYawOf(faceF, &faceYaw);
    bool pelvisOk = scene && BodyBoneYawDelta(g_scenePuppet, &pelvisD);
    const int bodyHeading = (pawnYaw + (pelvisOk ? (int)pelvisD : 0)) & 0xFFFF;
    static int s_sceneBodyAnchor = 0;
    static bool s_sceneAnchorValid = false;
    static float s_filtBodyHeading = 0.0f;
    static bool s_filtBodyValid = false;
    static DWORD s_turnHoldSince = 0;
    static int s_turnHoldSign = 0;
    static DWORD s_faceHoldSince = 0;
    static DWORD s_lastAutoTurnAt = 0;
    static bool lastPuppet = false;
    // SnapTurnDegrees > 0: a flick of the right stick past 0.7 turns by that much at once (again after it is back
    // under 0.3); else the smooth turn. (Round 3: in first-person scenes too - it was thrown away there.)
    auto stickTurn = [&]() -> float {
        static bool snapLatched;
        float turn = 0.0f;
        if (g_cfg.snapTurnDeg > 0) {
            if (fabsf(g_turnInput) > 0.7f && !snapLatched) {
                turn = g_cfg.snapTurnDeg * 65536.0f / 360.0f * (g_turnInput > 0 ? 1 : -1);
                snapLatched = true;
            } else if (fabsf(g_turnInput) < 0.3f) {
                snapLatched = false;
            }
        } else {
            turn = g_turnInput * kSmoothTurnDegPerSec * 65536.0f / 360.0f * g_turnDt;
        }
        return turn;
    };
    static float sceneTurn;   // the player's own turn in a scene (UU), on top of the line-up
    const bool freeWalkLookAround = scene && isLookAroundVt && !CameraCinematic() && !isBridgeLookAround && pawnShown &&
                                    !WeaponsVehicleForm() && !WeaponsTRexForm() && !CameraPawnIsProne() &&
                                    !ScenePawnIsDowned(pawn) && ScenePawnHealthAlive(pawn) && !ScenePcIgnoreMoveInput(pc);
    g_sceneFreeWalk.store(freeWalkLookAround, std::memory_order_relaxed);
    const int headYawTarget = faceOk ? ((int)faceYaw & 0xFFFF) : bodyHeading;
    if (!scene) {
        sceneTurn = 0.0f;
        s_sceneAnchorValid = false;
        s_filtBodyValid = false;
        s_sceneTurAligned = false;
        s_turnHoldSince = 0;
        s_turnHoldSign = 0;
        s_faceHoldSince = 0;
        lastPuppet = false;
    }
    if (scene && pawnYawOk) {
        s_turMounted = false;
        // If mounting a turret inside a scripted boarding scene (e.g. L04c Swindle dropship rocket turret),
        // immediately align the player's eyes straight along the turret barrels instead of facing 170 deg backwards!
        if (WeaponsMountedTurret(pawn)) {
            if (eye.eye == 0) {
                int tp = 0, ty = 0;
                bool haveTur = WeaponsTurretAim(pawn, tp, ty);
                if (!s_sceneTurAligned && (haveTur || faceOk)) {
                    int wantDir = haveTur ? ty : (int)faceYaw;
                    int hpT = 0, hyT = 0, hrT = 0;
                    MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hpT, hyT, hrT);
                    g_bodyYaw = fmodf((float)((wantDir - hyT) & 0xFFFF) + 65536.0f, 65536.0f);
                    s_sceneBodyAnchor = bodyHeading;
                    s_sceneAnchorValid = true;
                    s_filtBodyHeading = (float)bodyHeading;
                    s_filtBodyValid = true;
                    g_sceneYawOff = ((int)g_bodyYaw - bodyHeading) & 0xFFFF;
                    sceneTurn = 0.0f;
                    s_sceneTurAligned = true;
                    Log("camera: turret mount scene -> aligned eyes straight along barrels (turretYaw=%.1f deg, roomHead=%.1f deg)",
                        (float)(short)(uint16_t)wantDir * 360.0f / 65536.0f,
                        (float)(short)(uint16_t)hyT * 360.0f / 65536.0f);
                }
                float t = stickTurn();
                if (t != 0.0f) {
                    sceneTurn = fmodf(sceneTurn + t + 65536.0f, 65536.0f);
                    g_bodyYaw = fmodf(g_bodyYaw + t + 65536.0f, 65536.0f);
                    g_sceneUserTurn = fmodf(g_sceneUserTurn + t + 65536.0f, 65536.0f);
                }
                g_turnDt = 0.0f;
            }
        } else {
        if (eye.eye == 0 && g_scenePuppet != lastPuppet) {
            lastPuppet = g_scenePuppet;
            if (!g_sceneAlign && s_sceneAnchorValid) {
                g_sceneYawOff = ((int)g_bodyYaw - headYawTarget - (int)sceneTurn) & 0xFFFF;
                s_sceneBodyAnchor = headYawTarget;
                s_filtBodyHeading = (float)headYawTarget;
                s_filtBodyValid = true;
                s_turnHoldSince = 0;
                s_turnHoldSign = 0;
                s_faceHoldSince = 0;
                Log("camera: scene switched to %s - horizon yaw preserved (0 deg jump)", g_scenePuppet ? "puppet" : "pawn");
            }
        }
        if (g_sceneAlign && eye.eye == 0) {
            int hp, hy, hr;
            MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hp, hy, hr);
            int ref = (g_cutClass.intent == kCutVignetteLos1P && g_cutClass.hasEventYaw)
                    ? ((int)g_cutClass.eventYaw & 0xFFFF)
                    : (faceOk ? (int)faceYaw : (pelvisOk ? bodyHeading : pov->yaw));
            int curHeadWorld = ((int)g_bodyYaw + hy) & 0xFFFF;
            float alignSignedDeg = (float)(short)(uint16_t)((ref - curHeadWorld) & 0xFFFF) * 360.0f / 65536.0f;
            float alignErrDeg = fabsf(alignSignedDeg);
            const float entryDeadzone = (!freeWalkLookAround && !isBridgeLookAround) ? 25.0f : 45.0f;
            s_sceneBodyAnchor = headYawTarget;
            s_sceneAnchorValid = true;
            s_filtBodyHeading = (float)headYawTarget;
            s_filtBodyValid = true;
            s_turnHoldSince = 0;
            s_turnHoldSign = 0;
            s_faceHoldSince = 0;
            s_lastAutoTurnAt = GetTickCount();
            sceneTurn = 0.0f;
            if (alignErrDeg <= entryDeadzone) {
                // Already facing roughly toward the scene: keep current VR heading with zero forced spin!
                g_sceneYawOff = ((int)g_bodyYaw - s_sceneBodyAnchor) & 0xFFFF;
                Log("camera: scripted view kept heading (already within %.0f deg of %s)", alignErrDeg, faceOk ? "face" : "body");
            } else {
                // Clean Frame-0 snap: bring the scene inside the view cone immediately with zero drift
                float keepDeg = entryDeadzone * 0.40f;
                float minTurnDeg = alignSignedDeg - (alignSignedDeg > 0.0f ? keepDeg : -keepDeg);
                int wantBodyYaw = ((int)g_bodyYaw + (int)(minTurnDeg * 65536.0f / 360.0f)) & 0xFFFF;
                g_bodyYaw = (float)wantBodyYaw;
                g_sceneYawOff = (wantBodyYaw - s_sceneBodyAnchor) & 0xFFFF;
                Log("camera: scripted view Frame-0 align toward %s (err %.0f deg -> snap %.0f deg)",
                    faceOk ? "face" : "body", alignSignedDeg, minTurnDeg);
            }
            g_sceneAlign = false;
        }
        if (eye.eye == 0) {
            if (!s_sceneAnchorValid) {
                s_sceneBodyAnchor = headYawTarget;
                s_sceneAnchorValid = true;
                s_filtBodyHeading = (float)headYawTarget;
                s_filtBodyValid = true;
                g_sceneYawOff = ((int)g_bodyYaw - s_sceneBodyAnchor - (int)sceneTurn) & 0xFFFF;
            }
            if (!s_filtBodyValid) {
                s_filtBodyHeading = (float)headYawTarget;
                s_filtBodyValid = true;
            } else if (!freeWalkLookAround && !isBridgeLookAround && !g_sceneShoot.load(std::memory_order_relaxed) && !g_sceneHands.load(std::memory_order_relaxed) && g_cfg.cutsceneFollowBody != 0) {
                // Titanfall 2 VR-style continuous smooth tracking of animated character head yaw
                const float fdt = fminf(fmaxf(g_pairDraw ? dt : dt * 2.0f, 0.001f), 0.05f);
                const float rawErrDeg = remainderf((float)headYawTarget - s_filtBodyHeading, 65536.0f) * (360.0f / 65536.0f);
                const float absErr = fabsf(rawErrDeg);
                float gain = 0.0f;
                if (absErr > 2.5f) {
                    if (absErr >= 10.0f) gain = 1.0f;
                    else {
                        float u = (absErr - 2.5f) / 7.5f;
                        gain = u * u * (3.0f - 2.0f * u);
                    }
                }
                const float tauYaw = (absErr > 35.0f) ? 0.11f : 0.17f;
                float stepDeg = rawErrDeg * gain * (1.0f - expf(-fdt / tauYaw));
                const float maxRate = (absErr > 60.0f) ? 240.0f : 185.0f;
                const float maxStepDeg = maxRate * fdt;
                if (stepDeg > maxStepDeg) stepDeg = maxStepDeg;
                else if (stepDeg < -maxStepDeg) stepDeg = -maxStepDeg;
                s_filtBodyHeading = fmodf(s_filtBodyHeading + stepDeg * (65536.0f / 360.0f) + 65536.0f, 65536.0f);
                s_sceneBodyAnchor = (int)lrintf(s_filtBodyHeading) & 0xFFFF;
            }
            s_turnHoldSince = 0;
            s_turnHoldSign = 0;
            s_faceHoldSince = 0;
            float t = stickTurn();
            if (t != 0.0f) {
                sceneTurn = fmodf(sceneTurn + t + 65536.0f, 65536.0f);
                g_bodyYaw = fmodf(g_bodyYaw + t + 65536.0f, 65536.0f);
                g_sceneUserTurn = fmodf(g_sceneUserTurn + t + 65536.0f, 65536.0f);
            }
        }
        float target = fmodf((float)((s_sceneBodyAnchor + g_sceneYawOff) & 0xFFFF) + sceneTurn, 65536.0f);
        static DWORD yawLogAt;
        if (eye.eye == 0 && GetTickCount() - yawLogAt > 1500) {
            yawLogAt = GetTickCount();
            auto dg = [](float uu) { return remainderf(uu, 65536.0f) * 360.0f / 65536.0f; };
            Log("camera: scene yaw - anchor %.0f (body %.0f, face %.0f) + off %.0f + own %.0f = %.0f, view %.0f",
                dg((float)s_sceneBodyAnchor), dg((float)bodyHeading), faceOk ? dg(faceYaw) : 0.0f,
                dg((float)g_sceneYawOff), dg(sceneTurn), dg(target), dg(g_bodyYaw));
        }
        const float effTurnTime = fminf(fmaxf(g_cfg.cutsceneTurnTime * 0.25f, 0.10f), 0.22f);
        if (effTurnTime <= 0.01f) {
            g_bodyYaw = target;
            g_turnDt = 0.0f;
        } else if (eye.eye == 0) {
            float diff = (float)(short)(uint16_t)(((int)target - (int)g_bodyYaw) & 0xFFFF);
            float k = 1.0f - expf(-g_turnDt / (effTurnTime / 3.0f));
            float step = diff * k;
            float diffDeg = fabsf(diff) * 360.0f / 65536.0f;
            float maxDegPerS = (diffDeg > 45.0f) ? 280.0f : (120.0f + diffDeg * 3.0f);
            float maxStep = maxDegPerS * (65536.0f / 360.0f) * fminf(g_turnDt, 0.1f);
            if (step > maxStep) step = maxStep;
            if (step < -maxStep) step = -maxStep;
            g_bodyYaw = fabsf(diff) < 40.0f ? target : fmodf(g_bodyYaw + step + 65536.0f, 65536.0f);
            g_turnDt = 0.0f;
        }
        }
    } else if (eye.eye == 0) {
        static bool s_wasTrexExecCam = false;
        float turn = stickTurn();
        if (trexExecCam) {
            int jp = 0, jy = 0, jr = 0, hpE = 0, hyE = 0, hrE = 0;
            MatToRotator(trexJawRotW, jp, jy, jr);
            MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hpE, hyE, hrE);
            g_bodyYaw = fmodf((float)((jy - hyE) & 0xFFFF) + 65536.0f, 65536.0f);
            turn = 0.0f;
            static DWORD s_trexCamLogAt = 0;
            if (!s_wasTrexExecCam || GetTickCount() - s_trexCamLogAt >= 2000u) {
                s_trexCamLogAt = GetTickCount();
                s_wasTrexExecCam = true;
                Log("camera: T-Rex execution jaw cam ON (jaw p=%.1f y=%.1f r=%.1f deg, hmd y=%.1f deg, eye=%.0f,%.0f,%.0f)",
                    (float)(short)(uint16_t)jp * 360.0f / 65536.0f,
                    (float)(short)(uint16_t)jy * 360.0f / 65536.0f,
                    (float)(short)(uint16_t)jr * 360.0f / 65536.0f,
                    (float)(short)(uint16_t)hyE * 360.0f / 65536.0f,
                    trexExecEyeW[0], trexExecEyeW[1], trexExecEyeW[2]);
            }
        } else if (s_wasTrexExecCam) {
            s_wasTrexExecCam = false;
            Log("camera: T-Rex execution jaw cam OFF");
        }
        // The stick turns room-forward. Gaze and the boost arrow both steer toward a fixed world heading.
        LONG face = InterlockedExchange(&g_faceYaw, -1);
        if (face >= 0) { g_bodyYaw = (float)face; turn = 0.0f; Log("camera: body faces %.1f deg", face * 360.0f / 65536.0f); }
        const bool turretNow = WeaponsTurretMounting(pawn) && !(CameraCinematic() && !WeaponsTurretReady(pawn));
        if (turretNow) {
            int tp = 0, ty = pawnYaw;
            bool haveTur = WeaponsTurretAim(pawn, tp, ty);
            if (!s_turMounted) {
                s_turMounted = true;
                Vec3 startEye = g_lastEyeMidValid ? g_lastEyeMidWorld : Vec3{ loc[0], loc[1], loc[2] + g_eyeUp };
                float seatEyeA[3] = {};
                Vec3 curAnchor = WeaponsTurretSeat(pawn, seatEyeA, tp, ty)
                    ? Vec3{ seatEyeA[0], seatEyeA[1], seatEyeA[2] }
                    : Vec3{ loc[0], loc[1], loc[2] + g_eyeUp };
                Vec3 relOff = CSub(startEye, curAnchor);
                float relD = sqrtf(relOff.x * relOff.x + relOff.y * relOff.y + relOff.z * relOff.z);
                if (relD <= 180.0f) {
                    // Already aligned in 1P during the mount scene -> no outside-body glide jump!
                    g_turGlide.active = false;
                    g_turretGlideOutside = false;
                } else {
                    g_turGlide.active = true;
                    g_turGlide.isExit = false;
                    if (relD > 1200.0f && relD > 1e-3f) relOff = CScl(relOff, 260.0f / relD);
                    g_turGlide.startRelOffset = relOff;
                    g_turGlide.startAnchor = curAnchor;
                    g_turGlide.startYaw = g_bodyYaw;
                    int hpT = 0, hyT = 0, hrT = 0;
                    MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hpT, hyT, hrT);
                    g_turGlide.startHeadYaw = (float)hyT;
                    g_turGlide.t = 0.0f;
                    g_turGlide.dur = fminf(fmaxf(0.45f + sqrtf(fminf(relD, 1200.0f)) * 0.015f, 0.45f), 0.85f);
                    g_turGlide.stickOff = 0.0f;
                    g_turGlide.startTick = GetTickCount();
                    Log("camera: turret entry glide started (dur=%.2f s, dist=%.0f uu, ready=%d)",
                        g_turGlide.dur, relD, WeaponsTurretReady(pawn) ? 1 : 0);
                }
            }
            if (turn != 0.0f) {
                if (g_turGlide.active) g_turGlide.stickOff += turn;
                else {
                    static bool s_execYawActive = false;
        static float s_execFiltYaw = 0.0f;
        static int s_execYawOff = 0;
        if (g_specialExec && !trexExecCam && !turretNow && g_cfg.cutsceneFollowBody != 0) {
            float feE[3] = {}, ffE[3] = {}, hmE[9] = {};
            int execHeadYaw = pawnYaw;
            bool gotExecHeadYaw = false;
            if (BodyHeadFace(feE, ffE) && (ffE[0] * ffE[0] + ffE[1] * ffE[1]) > 0.04f) {
                execHeadYaw = (int)lrintf(atan2f(ffE[1], ffE[0]) * (65536.0f / 6.2831853f)) & 0xFFFF;
                gotExecHeadYaw = true;
            } else if (BodyHeadRot(hmE) && hmE[8] > 0.35f) {
                float fx = g_headFaceFlip ? -hmE[0] : hmE[0];
                float fy = g_headFaceFlip ? -hmE[3] : hmE[3];
                if (fx * fx + fy * fy > 0.04f) {
                    execHeadYaw = (int)lrintf(atan2f(fy, fx) * (65536.0f / 6.2831853f)) & 0xFFFF;
                    gotExecHeadYaw = true;
                }
            } else if (pawnYawOk) {
                gotExecHeadYaw = true;
            }
            if (gotExecHeadYaw) {
                if (!s_execYawActive) {
                    int hpE = 0, hyE = 0, hrE = 0;
                    MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hpE, hyE, hrE);
                    int curViewYaw = ((int)g_bodyYaw + hyE) & 0xFFFF;
                    float alignSignedDeg = remainderf((float)execHeadYaw - (float)curViewYaw, 65536.0f) * (360.0f / 65536.0f);
                    if (fabsf(alignSignedDeg) > 45.0f) {
                        float minTurnDeg = alignSignedDeg - (alignSignedDeg > 0.0f ? 20.0f : -20.0f);
                        g_bodyYaw = fmodf((float)(((int)g_bodyYaw + (int)lrintf(minTurnDeg * (65536.0f / 360.0f))) & 0xFFFF) + 65536.0f, 65536.0f);
                    }
                    s_execFiltYaw = (float)execHeadYaw;
                    s_execYawOff = ((int)g_bodyYaw - execHeadYaw) & 0xFFFF;
                    s_execYawActive = true;
                } else {
                    const float fdt = fminf(fmaxf(g_pairDraw ? dt : dt * 2.0f, 0.001f), 0.05f);
                    const float rawErrDeg = remainderf((float)execHeadYaw - s_execFiltYaw, 65536.0f) * (360.0f / 65536.0f);
                    const float absErr = fabsf(rawErrDeg);
                    float gain = 0.0f;
                    if (absErr > 2.5f) {
                        if (absErr >= 10.0f) gain = 1.0f;
                        else {
                            float u = (absErr - 2.5f) / 7.5f;
                            gain = u * u * (3.0f - 2.0f * u);
                        }
                    }
                    const float tauYaw = (absErr > 35.0f) ? 0.11f : 0.17f;
                    float stepDeg = rawErrDeg * gain * (1.0f - expf(-fdt / tauYaw));
                    const float maxRate = (absErr > 60.0f) ? 240.0f : 185.0f;
                    const float maxStepDeg = maxRate * fdt;
                    if (stepDeg > maxStepDeg) stepDeg = maxStepDeg;
                    else if (stepDeg < -maxStepDeg) stepDeg = -maxStepDeg;
                    s_execFiltYaw = fmodf(s_execFiltYaw + stepDeg * (65536.0f / 360.0f) + 65536.0f, 65536.0f);
                    if (turn != 0.0f) s_execYawOff = (s_execYawOff + (int)lrintf(turn)) & 0xFFFF;
                    g_bodyYaw = fmodf((float)(((int)lrintf(s_execFiltYaw) + s_execYawOff) & 0xFFFF) + 65536.0f, 65536.0f);
                }
            } else {
                g_bodyYaw = fmodf(g_bodyYaw + turn + 65536.0f, 65536.0f);
            }
        } else {
            s_execYawActive = false;
            g_bodyYaw = fmodf(g_bodyYaw + turn + 65536.0f, 65536.0f);
        }
                    VRTurretAddBodyYawTurn(turn);
                }
            }
            if (g_turGlide.active && !g_turGlide.isExit) {
                const bool ready = WeaponsTurretReady(pawn);
                const DWORD elapsed = GetTickCount() - g_turGlide.startTick;
                const float cap = (ready || elapsed >= 1200u) ? 1.0f : 0.78f;
                g_turGlide.t = fminf(g_turGlide.t + dt / fmaxf(g_turGlide.dur, 0.25f), cap);
                const float u = fminf(fmaxf(g_turGlide.t, 0.0f), 1.0f);
                const float s = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);
                if (haveTur) {
                    float targetYaw = fmodf((float)((ty - (int)g_turGlide.startHeadYaw) & 0xFFFF) + g_turGlide.stickOff + 65536.0f, 65536.0f);
                    float diff = remainderf(targetYaw - g_turGlide.startYaw, 65536.0f);
                    g_bodyYaw = fmodf(g_turGlide.startYaw + diff * s + 65536.0f, 65536.0f);
                }
            }
        } else {
            if (s_turMounted) {
                s_turMounted = false;
                g_turGlide.active = true;
                g_turGlide.isExit = true;
                g_turGlide.startRelOffset = g_turGlide.haveLastEyeMid ? g_turGlide.lastEyeMid : (g_lastEyeMidValid ? g_lastEyeMidWorld : Vec3{ loc[0], loc[1], loc[2] + g_eyeUp });
                g_turGlide.startYaw = g_bodyYaw;
                g_turGlide.t = 0.0f;
                g_turGlide.dur = 0.40f;
                g_turGlide.startTick = GetTickCount();
                Log("camera: turret exit glide started (dur=0.40 s)");
            }
            g_turGlide.stickOff = 0.0f;
            if (g_turGlide.active && g_turGlide.isExit) {
                g_turGlide.t = fminf(g_turGlide.t + dt / fmaxf(g_turGlide.dur, 0.20f), 1.0f);
            } else {
                g_turGlide = {};
            }
            static bool s_execYawActive = false;
        static float s_execFiltYaw = 0.0f;
        static int s_execYawOff = 0;
        if (g_specialExec && !trexExecCam && !turretNow && g_cfg.cutsceneFollowBody != 0) {
            float feE[3] = {}, ffE[3] = {}, hmE[9] = {};
            int execHeadYaw = pawnYaw;
            bool gotExecHeadYaw = false;
            if (BodyHeadFace(feE, ffE) && (ffE[0] * ffE[0] + ffE[1] * ffE[1]) > 0.04f) {
                execHeadYaw = (int)lrintf(atan2f(ffE[1], ffE[0]) * (65536.0f / 6.2831853f)) & 0xFFFF;
                gotExecHeadYaw = true;
            } else if (BodyHeadRot(hmE) && hmE[8] > 0.35f) {
                float fx = g_headFaceFlip ? -hmE[0] : hmE[0];
                float fy = g_headFaceFlip ? -hmE[3] : hmE[3];
                if (fx * fx + fy * fy > 0.04f) {
                    execHeadYaw = (int)lrintf(atan2f(fy, fx) * (65536.0f / 6.2831853f)) & 0xFFFF;
                    gotExecHeadYaw = true;
                }
            } else if (pawnYawOk) {
                gotExecHeadYaw = true;
            }
            if (gotExecHeadYaw) {
                if (!s_execYawActive) {
                    int hpE = 0, hyE = 0, hrE = 0;
                    MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hpE, hyE, hrE);
                    int curViewYaw = ((int)g_bodyYaw + hyE) & 0xFFFF;
                    float alignSignedDeg = remainderf((float)execHeadYaw - (float)curViewYaw, 65536.0f) * (360.0f / 65536.0f);
                    if (fabsf(alignSignedDeg) > 45.0f) {
                        float minTurnDeg = alignSignedDeg - (alignSignedDeg > 0.0f ? 20.0f : -20.0f);
                        g_bodyYaw = fmodf((float)(((int)g_bodyYaw + (int)lrintf(minTurnDeg * (65536.0f / 360.0f))) & 0xFFFF) + 65536.0f, 65536.0f);
                    }
                    s_execFiltYaw = (float)execHeadYaw;
                    s_execYawOff = ((int)g_bodyYaw - execHeadYaw) & 0xFFFF;
                    s_execYawActive = true;
                } else {
                    const float fdt = fminf(fmaxf(g_pairDraw ? dt : dt * 2.0f, 0.001f), 0.05f);
                    const float rawErrDeg = remainderf((float)execHeadYaw - s_execFiltYaw, 65536.0f) * (360.0f / 65536.0f);
                    const float absErr = fabsf(rawErrDeg);
                    float gain = 0.0f;
                    if (absErr > 2.5f) {
                        if (absErr >= 10.0f) gain = 1.0f;
                        else {
                            float u = (absErr - 2.5f) / 7.5f;
                            gain = u * u * (3.0f - 2.0f * u);
                        }
                    }
                    const float tauYaw = (absErr > 35.0f) ? 0.11f : 0.17f;
                    float stepDeg = rawErrDeg * gain * (1.0f - expf(-fdt / tauYaw));
                    const float maxRate = (absErr > 60.0f) ? 240.0f : 185.0f;
                    const float maxStepDeg = maxRate * fdt;
                    if (stepDeg > maxStepDeg) stepDeg = maxStepDeg;
                    else if (stepDeg < -maxStepDeg) stepDeg = -maxStepDeg;
                    s_execFiltYaw = fmodf(s_execFiltYaw + stepDeg * (65536.0f / 360.0f) + 65536.0f, 65536.0f);
                    if (turn != 0.0f) s_execYawOff = (s_execYawOff + (int)lrintf(turn)) & 0xFFFF;
                    g_bodyYaw = fmodf((float)(((int)lrintf(s_execFiltYaw) + s_execYawOff) & 0xFFFF) + 65536.0f, 65536.0f);
                }
            } else {
                g_bodyYaw = fmodf(g_bodyYaw + turn + 65536.0f, 65536.0f);
            }
        } else {
            s_execYawActive = false;
            g_bodyYaw = fmodf(g_bodyYaw + turn + 65536.0f, 65536.0f);
        }
        }
        g_turnDt = 0.0f;
    }
    keptYaw = g_bodyYaw;
    keptYawAt = GetTickCount();
    float yr = g_bodyYaw * kUURotToRad;
    // Unify Grimlock T-Rex with Tank vehicle camera & seat system (TRexFirstPerson=1 -> 1P brow seat locked to hull yaw,
    // TRexFirstPerson=0 -> 3P chase cam, adjustable live via Menu+B Seat Adjustment).
    const bool trex = !scene && WeaponsTRexForm();
    bool vehicle = !scene && (WeaponsVehicleForm() || WeaponsTRexForm());
    const bool flying = WeaponsVehicleForm() && WeaponsFlyingForm();
    if (eye.eye == 0) VehicleViewRefresh();
    float seatV[3], chaseV[3];   // (this vehicle's seat and chase camera: forward, up, right uu)
    VehicleViewNow(0, seatV);
    VehicleViewNow(1, chaseV);
    const bool viewEdit = vehicle && VehicleViewEditing();   // (being set by hand: no glide)
    Vec3 headMid = XrToUE({ eye.headX, eye.headY, eye.headZ });
    if (eye.eye == 0) {
        static bool leashWas;
        bool leash = vehicle && g_cfg.vehicleHeadLeash >= 0.0f;
        if (leash) {
            Vec3 flat = { headMid.x, headMid.y, 0.0f };
            if (!leashWas) g_vehRef = flat;
            Vec3 delta = CSub(flat, g_vehRef);
            float len = sqrtf(delta.x * delta.x + delta.y * delta.y);
            if (len > g_cfg.vehicleHeadLeash)
                g_vehRef = CAdd(g_vehRef, CScl(delta, 1.0f - g_cfg.vehicleHeadLeash / len));
        } else {
            g_vehRef = CScl(g_vehRef, expf(-dt / 0.1f));
            if (fabsf(g_vehRef.x) + fabsf(g_vehRef.y) < 0.002f) g_vehRef = {};
        }
        leashWas = leash;
    }
    static bool chaseBlocked;    // (ChaseAutoFirstPerson: the chase camera pulled in hard - the seat for now)
    static DWORD chaseTightSince, chaseClearSince;
    bool chaseWanted = vehicle && !trexExecCam && (g_cfg.vehicleCamera == 1 || (trex && !g_cfg.trexFirstPerson));
    const bool brutEye = !vehicle && !scene && BodyIsBruticus();
    const bool grimEye = !vehicle && !scene && BodyIsGrimlock();
    const float effEyeUp = (brutEye && g_eyeUp < 300.0f) ? 520.0f
                         : (grimEye && g_eyeUp < 250.0f) ? 335.0f
                         : g_eyeUp;
    const float effEyeFwd = (brutEye && g_eyeForward < 50.0f) ? g_eyeForward * 2.8f
                          : (grimEye && g_eyeForward < 40.0f) ? 45.0f
                          : g_eyeForward;
    static float g_lastEyeToFloorUU = 415.0f;
    float floorStandingEyeM = 1.65f, floorStageBiasM = 0.0f;
    const bool hasStageFloor = VRFloorCalibration(floorStandingEyeM, floorStageBiasM);
    if (eye.eye == 0) {
        static uintptr_t s_floorPawn = 0;
        static float s_floorDist = 0.0f;
        static DWORD s_floorProbeAt = 0;
        static uint32_t s_seenSnapGen = 0;
        static float s_lastCollH = 0.0f;
        static int s_physOff = -2;
        if (s_physOff == -2) s_physOff = PropOffset("Engine.Actor.physics");
        const uint32_t curSnapGen = g_floorSnapGen.load(std::memory_order_acquire);
        float collH = ReadLivePawnStandingCollHeight(pawn, brutEye);
        const bool snapNow = (pawn != s_floorPawn) || (s_seenSnapGen != curSnapGen) ||
                             (fabsf(collH - s_lastCollH) > 25.0f) || (s_floorDist < 20.0f) ||
                             (brutEye && s_floorDist < (EngineIsMultiplayer(pawn) ? 450.0f : 650.0f)) ||
                             (!brutEye && s_floorDist > 600.0f && collH < 500.0f);
        if (snapNow) {
            s_floorPawn = pawn;
            s_seenSnapGen = curSnapGen;
            s_lastCollH = collH;
            g_pawnCollHeight = collH;
            s_floorDist = collH;
            s_floorProbeAt = 0;
        }
        DWORD nowF = GetTickCount();
        if (!vehicle && !scene && (snapNow || nowF - s_floorProbeAt >= 200)) {
            s_floorProbeAt = nowF;
            uint8_t phys = (s_physOff >= 0) ? (uint8_t)(ReadU32(pawn + s_physOff) & 0xFF) : 1;
            const float curCylDelta = g_plCylCenterDeltaUU.load(std::memory_order_relaxed);
            const float curLegTuck = g_plLegTuck01.load(std::memory_order_relaxed);
            if (phys == 1 && curLegTuck < 0.05f) {
                float pA[3] = { loc[0], loc[1], loc[2] };
                float pB[3] = { loc[0], loc[1], loc[2] - collH * 1.45f - 80.0f };
                float hitP[3] = {}, hitN[3] = {}, ht = 1.0f;
                uintptr_t hitAct = 0;
                if (WorldWallSweep(pawn, pA, pB, 4.0f, hitP, hitN, &ht, &hitAct) &&
                    hitN[2] > 0.55f && !PullIsPawnAttachedOrHeld(hitAct, pawn) && !IsMovablePropActor(hitAct)) {
                    float d = (loc[2] - hitP[2]) - curCylDelta;
                    if (d >= collH * 0.65f && d <= collH * 1.25f) {
                        if (snapNow) s_floorDist = d;
                        else s_floorDist += (d - s_floorDist) * 0.50f;
                    }
                }
            }
        }
        float eyeToFloorUU = s_floorDist + effEyeUp;
        g_lastEyeToFloorUU = fmaxf(eyeToFloorUU, effEyeUp + 120.0f);
        float floorScale = fminf(fmaxf(eyeToFloorUU / fmaxf(floorStandingEyeM, 0.90f), 140.0f), 1400.0f);
        float want = (vehicle && trex) ? fmaxf(g_cfg.vehicleWorldScale, fminf(floorScale * 0.85f, 380.0f))
                   : (vehicle && g_cfg.vehicleWorldScale > 1.0f) ? g_cfg.vehicleWorldScale
                   : (!vehicle && g_cfg.floorMatchScale) ? floorScale
                   : (!vehicle && BodyIsBruticus() && g_cfg.worldScale < 350.0f) ? g_cfg.worldScale * 3.3f
                   : g_cfg.worldScale;
        if (g_curScale <= 0.0f || snapNow) g_curScale = want;
        g_curScale += (want - g_curScale) * (1.0f - expf(-(g_pairDraw ? dt : dt * 2.0f) / 0.25f));
        if (fabsf(want - g_curScale) < 0.5f) g_curScale = want;
        static float s_toldFloorScale = 0.0f;
        static uintptr_t s_toldFloorPawn = 0;
        if (!vehicle && !scene && g_cfg.floorMatchScale &&
            (s_toldFloorPawn != pawn || fabsf(floorScale - s_toldFloorScale) > 12.0f)) {
            s_toldFloorPawn = pawn;
            s_toldFloorScale = floorScale;
            Log("camera: floor-matched VR scale %.0f uu/m (eye %.0f + floor %.0f = %.0f uu / %.2f m real eye, STAGE=%d bias=%.2f m)",
                floorScale, effEyeUp, s_floorDist, eyeToFloorUU, floorStandingEyeM, hasStageFloor ? 1 : 0, floorStageBiasM);
        }
    }
    if (!chaseWanted) chaseBlocked = false;
    bool chase = chaseWanted && !(g_cfg.chaseAutoFirstPerson && chaseBlocked);
    if (eye.eye == 0 && vehicle) g_vvChaseNow = chase;
    // [VR] VehicleRoofClamp: the seat's eyes and the chase camera's pivot sit VehicleEyeHeight (1.5 m) over the
    // vehicle's middle - in a narrow car-sized tunnel that is in or above the roof: the chase trace started inside the
    // rock and missed it, the eyes outside the tunnel, the car hidden. Traced up from the vehicle's middle: on a hit
    // both come down under it (at once; up again gliding).
    static float roofUp = -1.0f;
    if (eye.eye == 0) {
        float full = seatV[1], up = full;
        if (vehicle && !flying && g_cfg.vehicleRoofClamp && full > 40.0f) {
            float ra[3] = { loc[0], loc[1], loc[2] + 10.0f }, rb[3] = { loc[0], loc[1], loc[2] + full + 30.0f }, rt = 1.0f;
            if (WorldWallHit(pawn, ra, rb, &rt)) up = fminf(full, fmaxf(10.0f + rt * (full + 20.0f) - 30.0f, 30.0f));
        }
        static bool low;
        if (up < full - 1.0f && !low) {
            static DWORD told;
            DWORD n = GetTickCount();
            if (n - told > 5000) { told = n; Log("camera: a low roof over the vehicle - the eyes down to %.0f uu (of %.0f)", up, full); }
        }
        low = up < full - 1.0f;
        if (roofUp < 0.0f || up < roofUp) {
            roofUp = up;
        } else {
            roofUp += (up - roofUp) * (1.0f - expf(-(g_pairDraw ? dt : dt * 2.0f) / 0.3f));
            if (fabsf(up - roofUp) < 0.5f) roofUp = up;
        }
    }
    float vehEye = roofUp >= 0.0f ? fminf(roofUp, seatV[1]) : seatV[1];
    // [VR] FollowSpecialMoves: a stealth kill (the use button behind an enemy) plays in the game's cinematic mode with
    // the pawn still the view target; its animation carries the robot's head away from the pawn's place - the eyes
    // stayed there, the arms on the controllers fought the animation. Now the eyes go with the animated head bone (+ the
    // eyes' calibrated offset from it), glided in and out, and the arms are the game's (g_hand not valid).
    auto pawnAssassinating = [](uintptr_t pw) -> bool {
        if (!pw || !IsLiveObject(pw)) return false;
        static int oAm = -2, oAss = -2, oAdj = -2;
        static uint32_t mAss = 0, mAdj = 0;
        if (oAm == -2) {
            oAm = PropOffset("TransGame.TnPawn._AssassinationManager");
            oAss = PropOffset("TransGame.TnAssassinationManager._IsAssassinating", &mAss);
            oAdj = PropOffset("TransGame.TnAssassinationManager._IsAdjustingIntoAssassination", &mAdj);
        }
        if (oAm < 0) return false;
        uintptr_t am = ReadU32(pw + oAm);
        if (!am || !IsLiveObject(am)) return false;
        bool a1 = (oAss >= 0 && mAss && (ReadU32(am + oAss) & mAss) != 0);
        bool a2 = (oAdj >= 0 && mAdj && (ReadU32(am + oAdj) & mAdj) != 0);
        return a1 || a2;
    };
    const bool executing = !scene && !vehicle && BodyExecutionAnimActive(pawn);
    const bool assassinating = !scene && !vehicle && (pawnAssassinating(pawn) || executing);
    const float pawnLiveAcc = PawnLiveAccelRate(pawn);
    if (eye.eye == 0) {
        if (pawn != g_proneLastPawn || vehicle) {
            g_proneLastPawn = pawn;
            g_pawnIsProne.store(false, std::memory_order_relaxed);
            g_comfortPitchDeg = 0.0f;
            g_lowHeadLatched = false;
        }
        const bool wasProne = g_pawnIsProne.load(std::memory_order_relaxed);
        static int s_pronePhysOff = -2, s_proneJpOff = -2;
        if (s_pronePhysOff == -2 && g_fp.ready) {
            s_pronePhysOff = PropOffset("Engine.Actor.Physics");
            s_proneJpOff = PropOffset("TransGame.TnPawn._JumpPadTime");
        }
        uint8_t pawnPhysNow = 1;
        if (s_pronePhysOff > 0) {
            bool okPh = false;
            uint32_t pb = ReadU32(pawn + s_pronePhysOff, &okPh);
            if (okPh) pawnPhysNow = (uint8_t)(pb & 0xFFu);
        }
        float pawnJpNow = 0.0f;
        if (s_proneJpOff > 0) ReadMem(pawn + s_proneJpOff, &pawnJpNow, 4);
        const bool pawnAirborne = (pawnPhysNow == 2) || (pawnJpNow > 0.01f) || g_jumpPadFlight.load(std::memory_order_relaxed);
        float hwChk[3] = {};
        const bool headLow = !g_scenePuppet && BodyHeadWorld(hwChk) && hwChk[2] < loc[2] + effEyeUp * (wasProne ? 0.78f : 0.72f);
        const bool rawProne = !vehicle && !pawnAirborne && headLow && pawnLiveAcc >= 0.0f && pawnLiveAcc < 1.0f;
        // Hysteresis: stay prone across bCinematicMode=1 lead-in and while head remains low until standup completes; NEVER airborne/jumppad!
        const bool proneNow = !vehicle && !pawnAirborne && (rawProne || (wasProne && (CameraCinematic() || headLow)));
        g_pawnIsProne.store(proneNow, std::memory_order_relaxed);
        const float pdtBlend = fminf(fmaxf(g_pairDraw ? dt : dt * 2.0f, 0.001f), 0.1f);
        const bool cineNow = CameraCinematic();
        bool shootAllowed = false, meleeAllowed = false;
        ScenePawnCanFight(pc, pawn, shootAllowed, meleeAllowed);
        const bool pcIgnMove = ScenePcIgnoreMoveInput(pc);
        const bool pcIgnLook = ScenePcIgnoreLookInput(pc);
        const bool pawnDowned = ScenePawnIsDowned(pawn);
        const bool pawnAlive = ScenePawnHealthAlive(pawn);
        char inHandNm[64] = "";
        WeaponsInHandName(inHandNm, sizeof inHandNm);
        const bool hasWeaponInHand = inHandNm[0] != '\0';
        // Downed/prone scripted combat (Bumblebee L01 TakingCoverCam1 after Ratchet flash,
        // Optimus L02a_LeaperBattle wounded vs Leaper): UE3 often sets Health=0 / bIsDowned=1
        // while bCinematicMode=0 and shooting is enabled. Enable VR hands + aim on frame 0!
        static uintptr_t s_downedCombatVt = 0;
        static bool s_downedCombatLatched = false;
        if (!scene || cineNow || !pawnShown || WeaponsVehicleForm() || WeaponsTRexForm() || isBridgeLookAround || viewTarget != s_downedCombatVt) {
            s_downedCombatLatched = false;
        }
        const bool rawDownedCombatOk = scene && !cineNow && pawnShown && !WeaponsVehicleForm() && !WeaponsTRexForm() &&
                                       hasWeaponInHand && shootAllowed && !pcIgnLook && !isBridgeLookAround &&
                                       (proneNow || pawnDowned || isLookAroundVt);
        if (rawDownedCombatOk) {
            s_downedCombatVt = viewTarget;
            s_downedCombatLatched = true;
        }
        const bool downedCombatOk = rawDownedCombatOk ||
                                    (s_downedCombatLatched && scene && !cineNow && pawnShown &&
                                     !WeaponsVehicleForm() && !WeaponsTRexForm() && !isBridgeLookAround &&
                                     hasWeaponInHand && !pcIgnLook);
        const bool proneCombatOk = (proneNow && !isBridgeLookAround && !pcIgnLook && shootAllowed && hasWeaponInHand) || downedCombatOk;
        const bool sceneCombatReady = (!proneNow && !pawnDowned && pawnAlive && !pcIgnLook && !isBridgeLookAround) || proneCombatOk;
        const bool freeWalkScene = scene && isLookAroundVt && !cineNow && pawnShown &&
                                   !WeaponsVehicleForm() && !WeaponsTRexForm() && sceneCombatReady && !pcIgnMove;
        const bool sceneShootRaw = scene && (isLookAroundVt || downedCombatOk) && !cineNow && pawnShown &&
                                   !WeaponsVehicleForm() && !WeaponsTRexForm() && !VRRightEmpty() &&
                                   sceneCombatReady && (shootAllowed || s_downedCombatLatched) && (meleeAllowed || !pcIgnMove || proneCombatOk);
        const bool sceneShootNow = sceneShootRaw;
        const bool sceneHandsNow = sceneShootNow || freeWalkScene || downedCombatOk ||
                                   (scene && isLookAroundVt && !cineNow && pawnShown && !WeaponsVehicleForm() && !WeaponsTRexForm() && proneCombatOk);
        static bool s_sceneShootWas = false;
        if (sceneShootNow != s_sceneShootWas) {
            s_sceneShootWas = sceneShootNow;
            Log("camera: interactive 1P scene shooting %s", sceneShootNow ? "ON (VR hands + controller aim)" : "OFF");
        }
        static bool s_sceneHandsWas = false;
        if (sceneHandsNow != s_sceneHandsWas) {
            s_sceneHandsWas = sceneHandsNow;
            if (scene && sceneHandsNow && !sceneShootNow)
                Log("camera: interactive 1P scene hands ON (free-walk/prone LookAround)");
        }
        g_sceneShoot.store(sceneShootNow, std::memory_order_relaxed);
        g_sceneHands.store(sceneHandsNow, std::memory_order_relaxed);
        float armW = g_sceneArmBlend.load(std::memory_order_relaxed);
        const bool cutArmsOff = (scene && !sceneHandsNow) || (cineNow && !LeverInteractionActive() && !leverView && !freeWalkPlay && !cutBlendPlay && !CameraGrappleActive());
        const float wantArmW = cutArmsOff ? 0.0f : 1.0f;
        const float stepW = cutArmsOff ? (pdtBlend / 0.20f) : (pdtBlend / 0.08f);
        if (!cutArmsOff && (!scene || sceneHandsNow) && (!cineNow || CameraGrappleActive())) armW = 1.0f;
        else if (armW < wantArmW) armW = fminf(wantArmW, armW + stepW);
        else if (armW > wantArmW) armW = fmaxf(wantArmW, armW - stepW);
        g_sceneArmBlend.store(armW, std::memory_order_relaxed);
    }
    if (eye.eye == 0) {
        if (!g_headCalValid && assassinating && g_cfg.followSpecialMoves && !scene && !vehicle &&
            pawnYawOk && !WeaponsMountedTurret(pawn)) {
            g_headCal = { 0.0f, 0.0f, 18.0f };
            g_headCalValid = true;
        }
        bool on = g_cfg.followSpecialMoves && !scene && !vehicle && g_headCalValid && pawnYawOk && !WeaponsMountedTurret(pawn) &&
                  (assassinating || (WeaponsTransforming() && g_cfg.transformMode == 0));
        if (on != g_special) Log("camera: a special move (%s, the pawn in view) %s",
            assassinating ? "assassination/execution" : "transform 0",
            on ? "- the eyes follow the robot's head" : "over");
        g_special = on;
        g_specialExec = on && assassinating;
        UpdateImmersiveTilt(scene, vehicle, chase, pawn, pawnYaw, pawnYawOk, g_pairDraw ? dt : dt * 2.0f);
    }
    // Boneworks / Bonelab right-stick virtual crouch + strict standing ceiling & minimum crouch height above floor:
    // - Right Stick Down smoothly lowers eyes, hands, and bends VRIK legs down to minEyeFrac (~38% of standing eye height,
    //   ~0.63 m in player scale — deep tactical crouch where hands reach the floor without ever clipping under it).
    // - Right Stick Up smoothly raises up to 100% standing eye height (0.0 m) and stops cleanly at the ceiling.
    // - Physically standing up IRL (e.g. standing up after playing seated or tiptoeing) is strictly capped at 100%
    //   standing eye height (clampedRelM <= 0.0f) and pulls back any positive seated stick offset with zero slack.
    static float g_crouchRelM = 0.0f;
    static float g_crouchBaseShiftUU = 0.0f;
    auto pawnGrappleActiveNow = [](uintptr_t pw) -> bool {
        if (!pw || !IsLiveObject(pw)) return false;
        static int oGr = -2, oAct = -2, oFlg = -2;
        static uint32_t mAct = 0;
        if (oGr == -2) {
            oGr = PropOffset("TransGame.TnPawn._Grappler");
            oAct = PropOffset("TransGame.TnGrappler._ActiveMove");
            oFlg = PropOffset("TransGame.TnGrappleMove._IsActive", &mAct);
        }
        if (oGr <= 0 || oAct <= 0 || oFlg <= 0 || !mAct) return false;
        uintptr_t svc = ReadU32(pw + oGr);
        uintptr_t mv = svc ? ReadU32(svc + oAct) : 0;
        return mv && IsLiveObject(mv) && ((ReadU32(mv + oFlg) & mAct) != 0);
    };
    const bool grappleNow = !scene && !vehicle && (CameraGrappleActive() || pawnGrappleActiveNow(pawn));
    if (grappleNow && eye.eye == 0) g_anyGrappleActive = true;
    const bool canCrouch = !vehicle && !scene && !g_special && !WeaponsMountedTurret(pawn) && !CameraPawnIsProne() && !(CameraCinematic() && !leverView && !grappleNow);
    if (eye.eye == 0) {
        const float pdtC = fminf(fmaxf(g_pairDraw ? dt : dt * 2.0f, 0.0f), 0.1f);
        if (canCrouch) {
            const float standHeightM = g_lastEyeToFloorUU / fmaxf(kWorldScale, 50.0f);
            // Boneworks/Bonelab floor limit: 28% standing eye height above ground (~0.46 m for 1.65 m player, 72% max drop)
            // so seated & crouching players can effortlessly touch the floor and pick up every object!
            const float minRelM = -standHeightM * 0.72f;
            const float stageBiasM = g_cfg.floorMatchScale ? floorStageBiasM : 0.0f;
            const float physRelM = headMid.z + stageBiasM;
            if (pdtC > 0.002f) {
                float instVz = (physRelM - g_pl.prevPhysHeadZ) / pdtC;
                if (fabsf(instVz) < 6.0f) g_pl.physHeadVelZ += (instVz - g_pl.physHeadVelZ) * fminf(pdtC / 0.06f, 1.0f);
            }
            g_pl.prevPhysHeadZ = physRelM;
            if (g_resetStickCrouchReq.exchange(false, std::memory_order_acq_rel)) {
                g_stickCrouchM = 0.0f;
            }
            if (g_cfg.stickCrouch) {
                const float axis = VRCrouchStickAxis();
                // Snappy Bonelab-grade crouch/stand speed: full 72% travel in ~0.34 s
                const float speedM = standHeightM * 2.10f;
                if (fabsf(axis) > 1e-4f) g_stickCrouchM += axis * speedM * pdtC;
                const float stickMax = fmaxf(0.0f, -physRelM);
                const float stickMin = fminf(0.0f, minRelM - physRelM);
                if (g_stickCrouchM > stickMax) g_stickCrouchM = stickMax;
                if (g_stickCrouchM < stickMin) g_stickCrouchM = stickMin;
            } else {
                g_stickCrouchM = 0.0f;
            }
            float clampedRelM = fminf(fmaxf(physRelM + g_stickCrouchM, minRelM), 0.0f);
            if (g_pl.dbgCrouchFrac >= 0.0f) clampedRelM = -g_pl.dbgCrouchFrac * standHeightM * 0.72f;
            g_crouchRelM = clampedRelM;
            g_crouchBaseShiftUU = (clampedRelM - headMid.z) * kWorldScale;
            g_pl.crouchDropUU = fmaxf(-clampedRelM * kWorldScale, 0.0f);
            g_pl.crouchFrac01 = fminf(fmaxf(-clampedRelM / fmaxf(standHeightM * 0.72f, 0.25f), 0.0f), 1.0f);

            static int s_crouchZone = 0;   // 0=standing, 1=crouching, 2=at min floor, 3=clamped at ceiling
            int zone = (clampedRelM <= minRelM + 0.015f) ? 2
                     : (physRelM > 0.03f && clampedRelM >= -0.005f) ? 3
                     : (clampedRelM < -0.06f) ? 1 : 0;
            if (zone != s_crouchZone) {
                s_crouchZone = zone;
                Log("camera: crouch %s (rel=%.2f m, stick=%.2f m, phys=%.2f m, min=%.2f m, eyeAboveFloor=%.0f/%.0f uu)",
                    zone == 2 ? "AT MIN FLOOR" : zone == 3 ? "CAPPED AT MAX STANDING" : zone == 1 ? "ACTIVE" : "STANDING MAX",
                    clampedRelM, g_stickCrouchM, physRelM, minRelM,
                    g_lastEyeToFloorUU + clampedRelM * kWorldScale, g_lastEyeToFloorUU);
            }
        } else {
            // Preserve g_stickCrouchM across cutscenes, interactions, turrets, vehicles, and checkpoints!
            // Never decay or wipe the player's chosen stick crouch/seated height offset.
            g_crouchRelM = 0.0f;
            g_crouchBaseShiftUU = 0.0f;
            g_pl.crouchDropUU = 0.0f;
            g_pl.crouchFrac01 = 0.0f;
        }
    }
    Vec3 base;
    float headW[3];
    if (scene && SceneHeadWorld(headW)) {
        // [VR] CutsceneEyes=1: from the robot's own eyes (its eyelids' middle); else (or no face) from the head bone +
        // the eyes' offset from it calibrated in play, turned with the face (else the pawn). The next ordinary frame
        // starts afresh.
        static int eyesWas = -1;
        int eyes = g_cfg.cutsceneEyes && faceOk ? 1 : 0;
        if (eyes != eyesWas && eye.eye == 0) {
            eyesWas = eyes;
            Log("camera: a scene's eyes %s", eyes ? "in the robot's own eyes" : "at the head bone + the play offset");
        }
        if (eyes) g_base = Vec3{ faceE[0], faceE[1], faceE[2] };
        else g_base = CAdd(Vec3{ headW[0], headW[1], headW[2] }, Mul(RotatorToMat(0, faceOk ? (int)faceYaw : pawnYaw, 0), g_headCal));
        g_baseInit = false;
        g_chaseValid = false;
    } else if (eye.eye == 0 || !g_baseInit) {
        float height = chase ? chaseV[1] : vehicle ? vehEye : effEyeUp;
        float forward = chase ? chaseV[0] : vehicle ? seatV[0] : effEyeFwd;
        float side = chase ? chaseV[2] : vehicle ? seatV[2] : 0.0f;
        const bool turretNow = !vehicle && !scene && WeaponsTurretMounting(pawn);
        const bool proneAnchor = !vehicle && !chase && !turretNow && CameraPawnIsProne();
        Vec3 proneEyeW = {};
        bool haveProneEye = false;
        if (proneAnchor) {
            float pfe[3] = {}, pff[3] = {}, hwProne[3] = {};
            if (g_cfg.cutsceneEyes && BodyHeadFace(pfe, pff)) {
                proneEyeW = { pfe[0], pfe[1], pfe[2] };
                haveProneEye = true;
            } else if (BodyHeadWorld(hwProne)) {
                proneEyeW = { hwProne[0], hwProne[1], hwProne[2] + 12.0f };
                haveProneEye = true;
            }
        }
        float sockEye[3] = {};
        int sockP = 0, sockY = pawnYaw;
        const bool haveSockSeat = turretNow && WeaponsTurretSeat(pawn, sockEye, sockP, sockY);
        if (turretNow && !haveSockSeat) {
            height += (fmaxf(g_cfg.turretEyeUp, 0.70f) + 0.65f) * kWorldScale;
            forward += 0.25f * kWorldScale;
        }
        float pdt = g_pairDraw ? dt : dt * 2.0f;
        if (!g_baseInit) { g_baseFwd = forward; g_baseUp = height; g_baseSide = side; }
        // (slower while the transform plays: a 0.12 s glide was a jump in the headset; none while set by hand)
        float kb = viewEdit ? 1.0f : 1.0f - expf(-pdt / (WeaponsTransforming() ? 0.3f : 0.12f));
        g_baseFwd += (forward - g_baseFwd) * kb;
        g_baseUp += (height - g_baseUp) * kb;
        g_baseSide += (side - g_baseSide) * kb;
        if (fabsf(forward - g_baseFwd) < 0.5f) g_baseFwd = forward;
        if (fabsf(height - g_baseUp) < 0.5f) g_baseUp = height;
        if (fabsf(side - g_baseSide) < 0.5f) g_baseSide = side;
        // On a mounted turret the robot sits on the gun's back end and turns with it (the pawn's yaw is the gun's):
        // the eyes' forward offset turns with the pawn, or the turned robot's shoulder came into the eyes.
        static float seat;   // 0..1, glides in and out
        bool seated = turretNow && pawnYawOk;
        seat += ((seated ? 1.0f : 0.0f) - seat) * (1.0f - expf(-pdt / 0.25f));
        if (seat < 0.002f) seat = 0.0f;
        float oy = yr, of = g_baseFwd, ou = g_baseUp;
        // Every vehicle's driver seat stays locked to the vehicle's hull yaw as the player turns their real head.
        static float vseat;
        bool inSeat = vehicle && !chase && pawnYawOk;
        vseat += ((inSeat ? 1.0f : 0.0f) - vseat) * (1.0f - expf(-pdt / 0.25f));
        if (vseat < 0.002f) vseat = 0.0f;
        if (vseat > 0.998f) vseat = 1.0f;
        if (vehicle && vseat > 0.0f && pawnYawOk) oy = yr + remainderf(pawnYaw * kUURotToRad - yr, 6.2831853f) * vseat;
        if (seat > 0.0f && pawnYawOk) {
            oy = yr + remainderf(pawnYaw * kUURotToRad - yr, 6.2831853f) * seat;
            bool ok = true;
            float pp = (float)(short)(uint16_t)(ReadU32(pawn + rotOff, &ok) & 0xFFFF) * kUURotToRad * seat;
            if (ok && fabsf(pp) < 1.2f) {
                of = g_baseFwd * cosf(pp) - g_baseUp * sinf(pp);
                ou = g_baseFwd * sinf(pp) + g_baseUp * cosf(pp);
            }
        }
        const bool allowCylDelta = canCrouch || (EngineIsMultiplayer(pawn) && !EngineIsNetworkClient(pawn) && BodyIsBruticus() && !vehicle && !scene);
        const float plCylDelta = allowCylDelta ? g_plCylCenterDeltaUU.load(std::memory_order_relaxed) : 0.0f;
        const float plTuck = canCrouch ? g_plLegTuck01.load(std::memory_order_relaxed) : 0.0f;
        const float plLandDip = canCrouch ? g_plLandDipUU.load(std::memory_order_relaxed) : 0.0f;
        const float effCrouchShift = canCrouch ? (g_crouchBaseShiftUU * (1.0f - plTuck) - headMid.z * kWorldScale * plTuck) : 0.0f;
        Vec3 want = { loc[0] + cosf(oy) * of - sinf(oy) * g_baseSide, loc[1] + sinf(oy) * of + cosf(oy) * g_baseSide,
                      (loc[2] - plCylDelta) + ou + effCrouchShift - plLandDip * 0.68f };
        if (haveProneEye) {
            Vec3 curHeadOff = Mul(RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0),
                                  Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
            want = CSub(proneEyeW, curHeadOff);
            g_base = want;
            g_baseInit = true;
        }
        if (haveSockSeat) {
            want = { sockEye[0], sockEye[1], sockEye[2] };
        }
        if (seated && g_turGlide.active && !g_turGlide.isExit) {
            Vec3 turTargetEye = want;
            if (!haveSockSeat) {
                float tOf = forward, tOu = height;
                int tpG = 0, tyG = pawnYaw;
                WeaponsTurretAim(pawn, tpG, tyG);
                float tOy = tyG * kUURotToRad;
                bool okP = true;
                float ppG = (float)(short)(uint16_t)(ReadU32(pawn + rotOff, &okP) & 0xFFFF) * kUURotToRad;
                if (okP && fabsf(ppG) < 1.2f) {
                    tOf = forward * cosf(ppG) - height * sinf(ppG);
                    tOu = forward * sinf(ppG) + height * cosf(ppG);
                }
                turTargetEye = { loc[0] + cosf(tOy) * tOf - sinf(tOy) * side, loc[1] + sinf(tOy) * tOf + cosf(tOy) * side, loc[2] + tOu };
            }
            const float u = fminf(fmaxf(g_turGlide.t, 0.0f), 1.0f);
            const float s = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);
            Vec3 curEye = CAdd(turTargetEye, CScl(g_turGlide.startRelOffset, 1.0f - s));
            Vec3 rem = CSub(turTargetEye, curEye);
            float remD = sqrtf(rem.x * rem.x + rem.y * rem.y + rem.z * rem.z);
            g_turretGlideOutside = (remD > 55.0f);
            g_turGlide.lastEyeMid = curEye;
            g_turGlide.haveLastEyeMid = true;
            Vec3 curHeadOff = Mul(RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0),
                                  Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
            want = CSub(curEye, curHeadOff);
            if (g_turGlide.t >= 0.999f) {
                seat = 1.0f;
                g_baseUp = height;
                g_baseFwd = forward;
                g_baseSide = side;
                g_turGlide.active = false;
                g_turretGlideOutside = false;
                Log("camera: turret entry glide complete (seat=1.00)");
            }
        } else if (!seated && g_turGlide.active && g_turGlide.isExit) {
            const float u = fminf(fmaxf(g_turGlide.t, 0.0f), 1.0f);
            const float s = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);
            Vec3 curHeadOff = Mul(RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0),
                                  Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
            Vec3 targetEye = CAdd(want, curHeadOff);
            Vec3 curEye = CAdd(g_turGlide.startRelOffset, CScl(CSub(targetEye, g_turGlide.startRelOffset), s));
            g_turretGlideOutside = false;
            want = CSub(curEye, curHeadOff);
            if (u >= 0.999f) {
                g_turGlide = {};
                Log("camera: turret exit glide complete");
            }
        } else if (haveSockSeat) {
            g_turretGlideOutside = false;
            g_turGlide.lastEyeMid = want;
            g_turGlide.haveLastEyeMid = true;
            Vec3 curHeadOff = Mul(RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0),
                                  Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
            want = CSub(want, curHeadOff);
        } else {
            g_turretGlideOutside = false;
        }
        // [VR] VehicleSeatOnMesh: the seat rides on the vehicle's body (body.cpp VehicleSeatCompose), glided in and out
        if (eye.eye == 0) {
            bool seatOn = vehicle && !chase && !viewEdit;
            if (seatOn) {
                g_seatPoint.rel[0] = want.x - loc[0]; g_seatPoint.rel[1] = want.y - loc[1]; g_seatPoint.rel[2] = want.z - loc[2];
                g_seatPoint.tick = GetTickCount();
            }
            float sh[3];
            bool have = seatOn && BodyVehicleSeatShift(sh);
            if (have) g_seatShiftLast = Vec3{ sh[0], sh[1], sh[2] };
            const float shiftTau = have ? 0.04f : 0.25f;
            g_seatShiftW += ((have ? 1.0f : 0.0f) - g_seatShiftW) * (1.0f - expf(-pdt / shiftTau));
            if (g_seatShiftW < 0.002f) g_seatShiftW = 0.0f;
            if (g_seatShiftW > 0.998f) g_seatShiftW = 1.0f;
            static bool toldSeat;
            if (seatOn && !toldSeat && g_baseFwd == forward && g_baseUp == height) {
                toldSeat = true;
                Log("camera: the seat base %.0f forward, %.0f right, %.0f up from the pawn; the head %.0f %.0f %.0f uu from the room's start",
                    g_baseFwd, g_baseSide, g_baseUp, headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale);
            }
            if (!seatOn) toldSeat = false;
        }
        want = CAdd(want, CScl(g_seatShiftLast, g_seatShiftW));
        // [VR] VehicleHeadLeash (round 3: walking in the room walked you off the vehicle): the head's flat room offset
        // past the leash is taken off the eye base (g_vehRef, body axes, m - made below from the head's middle)
        want = CSub(want, Mul(RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0), CScl(g_vehRef, kWorldScale)));
        {   // (the special move / immersive flip offset from the usual eyes to the animated head's, glided)
            static Vec3 spOff;
            static int s_prevSpinYaw = 0;
            static DWORD s_prevSpinTick = 0;
            static bool s_spinCalm = false;
            if (eye.eye == 0) {
                DWORD nowS = GetTickCount();
                float dtS = s_prevSpinTick ? fmaxf((nowS - s_prevSpinTick) / 1000.0f, 0.004f) : 0.016f;
                float yawRateDeg = pawnYawOk && s_prevSpinTick
                    ? fabsf(remainderf((float)(pawnYaw - s_prevSpinYaw), 65536.0f)) * (360.0f / 65536.0f) / dtS
                    : 0.0f;
                s_spinCalm = EngineIsMultiplayer(pawn) && !g_cfg.immersiveHeadRot && yawRateDeg > 150.0f;
                if (pawnYawOk) s_prevSpinYaw = pawnYaw;
                s_prevSpinTick = nowS;
            }
            Vec3 spWant = { 0, 0, 0 };
            float hw[3];
            bool immFollow = g_cfg.immersiveHeadRot && !scene && !vehicle && !WeaponsMountedTurret(pawn) && g_headCalValid &&
                             (g_immTiltDeg > 8.0f || (WeaponsTransforming() && g_cfg.transformMode == 0));
            const bool cinPawnHeadFollow = !scene && !vehicle && !WeaponsMountedTurret(pawn) &&
                                           CameraCinematic() && !LeverInteractionActive() && !leverView && !freeWalkPlay && !cutBlendPlay && !grappleNow;
            bool followHead = (g_special && !s_spinCalm) || immFollow || cinPawnHeadFollow;
            if (followHead && BodyHeadWorld(hw)) {
                Vec3 headTarget = { hw[0], hw[1], hw[2] };
                if (cinPawnHeadFollow || g_specialExec) {
                    float feC[3] = {}, ffC[3] = {};
                    if (g_cfg.cutsceneEyes && BodyHeadFace(feC, ffC)) {
                        headTarget = { feC[0], feC[1], feC[2] };
                    } else if (g_headCalValid) {
                        headTarget = CAdd(headTarget, Mul(RotatorToMat(0, HeadCalYaw(pawnYaw), 0), g_headCal));
                    } else {
                        headTarget.z += 12.0f;
                    }
                } else {
                    Vec3 calOff = Mul(RotatorToMat(0, HeadCalYaw(pawnYaw), 0), g_headCal);
                    if (immFollow) calOff = Mul(g_immTiltWorld, calOff);
                    headTarget = CAdd(headTarget, calOff);
                }
                Vec3 baseRef = { want.x, want.y, want.z - (canCrouch ? g_crouchBaseShiftUU : 0.0f) };
                spWant = CSub(headTarget, baseRef);
                float sl = sqrtf(spWant.x * spWant.x + spWant.y * spWant.y + spWant.z * spWant.z);
                if (immFollow && !g_special && !cinPawnHeadFollow && sl > 220.0f) spWant = CScl(spWant, 220.0f / sl);
            }
            float ks = 1.0f - expf(-pdt / (cinPawnHeadFollow ? 0.025f : immFollow ? 0.045f : (g_specialExec || (g_special && WeaponsSwordDuel())) ? 0.03f : g_special ? 0.1f : 0.06f));
            spOff = CAdd(spOff, CScl(CSub(spWant, spOff), ks));
            if (fabsf(spOff.x) + fabsf(spOff.y) + fabsf(spOff.z) < 0.3f && !followHead) spOff = { 0, 0, 0 };
            want = CAdd(want, spOff);
        }
        // [VR] TransformMode camera choreography (0=Classic, 1=1P Limbs [default], 2=3P Orbit):
        // - Mode 1 (1P Limbs): stays strictly in 1P (zero camera fly-out!) with a subtle ceiling-safe +0.16 m eye clearance
        //   while your arms & legs visibly fold/unfold around you and the vehicle chassis deploys beneath you!
        // - Mode 2 (3P Orbit): smooth level-horizon pull-back (~2.95 m strictly behind the player's LIVE facing direction,
        //   NOT calibration forward!) and smooth fly-forward back into the player's eyes.
        {
            static float s_xformOrbitW = 0.0f;
            static float s_xformOrbitYaw = 0.0f;
            static bool  s_xformOrbitHasYaw = false;
            static bool  s_xformLogged = false;
            const int xMode = g_cfg.transformMode;
            const bool xAct = WeaponsTransforming();
            const float xEnv = WeaponsTransformEnvelope();
            const float xProg = fminf(fmaxf(WeaponsTransformProgress(), 0.0f), 1.0f);
            const bool canXformCam = !scene && !chase && !viewEdit && !g_special;

            // Player's actual live horizontal world facing direction (bodyYaw + physical roomscale headset yaw)
            Mat3 headWorld = Mul(RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0), XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
            Vec3 hFwd = headWorld.col(0);
            float liveHeadYaw = (hFwd.x * hFwd.x + hFwd.y * hFwd.y > 0.04f)
                              ? atan2f(hFwd.y, hFwd.x)
                              : atan2f(-headWorld.col(1).x, headWorld.col(1).y);

            if (canXformCam && xMode == 1 && xEnv > 0.005f) {
                s_xformOrbitW = 0.0f;
                s_xformOrbitHasYaw = false;
                g_xform3POutside.store(false, std::memory_order_relaxed);
                float bell = sinf(xProg * 3.14159265f);
                float arcW = fminf(xEnv * (0.25f + 0.75f * bell), 1.0f);
                float upArc = 0.16f * kWorldScale * arcW;
                float fwdArc = 0.08f * kWorldScale * arcW;
                Vec3 arcDelta = { cosf(liveHeadYaw) * fwdArc, sinf(liveHeadYaw) * fwdArc, upArc };
                float pa[3] = { want.x, want.y, want.z };
                float pb[3] = { want.x + arcDelta.x, want.y + arcDelta.y, want.z + arcDelta.z };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                uintptr_t ha = 0;
                float safe = 1.0f;
                if (WorldWallSweep(pawn, pa, pb, 16.0f, hp, hn, &ht, &ha) && ht < 0.99f && !IsMovablePropActor(ha))
                    safe = fmaxf(ht - 0.08f, 0.0f);
                want = CAdd(want, CScl(arcDelta, safe));
                if (!s_xformLogged && xAct) {
                    s_xformLogged = true;
                    Log("camera: 1P limb-morph transform active (mode=1, toVeh=%d, dur=%.2fs)",
                        WeaponsTransformToVehicle() ? 1 : 0, WeaponsTransformDuration());
                }
            } else if (canXformCam && xMode == 2) {
                auto sm = [](float u) { u = fminf(fmaxf(u, 0.0f), 1.0f); return u * u * (3.0f - 2.0f * u); };
                float rawW = 0.0f;
                if (xAct) {
                    if (!s_xformOrbitHasYaw) {
                        s_xformOrbitYaw = liveHeadYaw;
                        s_xformOrbitHasYaw = true;
                    }
                    if (xProg < 0.26f) rawW = sm(xProg / 0.26f);
                    else if (xProg <= 0.74f) rawW = 1.0f;
                    else rawW = sm((1.0f - xProg) / 0.26f);
                }
                float ko = 1.0f - expf(-pdt / 0.055f);
                s_xformOrbitW += (rawW - s_xformOrbitW) * ko;
                if (s_xformOrbitW < 0.003f && rawW == 0.0f) {
                    s_xformOrbitW = 0.0f;
                    s_xformOrbitHasYaw = false;
                }

                if (s_xformOrbitW > 0.003f) {
                    const float oyaw = s_xformOrbitHasYaw ? s_xformOrbitYaw : liveHeadYaw;
                    const bool bigDino = BodyIsGrimlock() || WeaponsTRexForm();
                    const bool giantBrut = BodyIsBruticus();
                    const float backDist = (giantBrut ? 5.00f : bigDino ? 3.40f : 2.95f) * kWorldScale;
                    const float upDist   = (giantBrut ? 1.35f : bigDino ? 0.90f : 0.78f) * kWorldScale;
                    Vec3 goal = { want.x - cosf(oyaw) * backDist, want.y - sinf(oyaw) * backDist, want.z + upDist };
                    float pa[3] = { want.x, want.y, want.z };
                    float pb[3] = { goal.x, goal.y, goal.z };
                    float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                    uintptr_t ha = 0;
                    float safe = 1.0f;
                    if (WorldWallSweep(pawn, pa, pb, 18.0f, hp, hn, &ht, &ha) && ht < 0.99f && !IsMovablePropActor(ha))
                        safe = fmaxf(ht - 0.05f, 0.0f);
                    Vec3 delta = CScl(CSub(goal, want), safe * s_xformOrbitW);
                    want = CAdd(want, delta);
                    float distOut = sqrtf(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
                    bool outNow = distOut > 0.55f * kWorldScale;
                    g_xform3POutside.store(outNow, std::memory_order_relaxed);
                    if (!s_xformLogged && xAct) {
                        s_xformLogged = true;
                        Log("camera: 3P orbit transform active (orbitYaw=%.1f deg vs bodyYaw=%.1f deg, back=%.0f uu, up=%.0f uu, clear=%.0f%%, toVeh=%d)",
                            oyaw * 57.29578f, yr * 57.29578f, backDist, upDist, safe * 100.0f, WeaponsTransformToVehicle() ? 1 : 0);
                    }
                } else {
                    g_xform3POutside.store(false, std::memory_order_relaxed);
                    if (s_xformLogged && !xAct) {
                        s_xformLogged = false;
                        Log("camera: 3P orbit transform complete - back in 1P");
                    }
                }
            } else {
                s_xformOrbitW = 0.0f;
                s_xformOrbitHasYaw = false;
                g_xform3POutside.store(false, std::memory_order_relaxed);
                if (!xAct) s_xformLogged = false;
            }
        }
        // [VR] ChaseCollide: the chase eyes were placed blindly - in a low or curved tunnel above the ceiling or in a
        // wall, the vehicle hidden. Traced from the vehicle's top to them: on a hit they come in (at once; out again
        // with the glide). Mostly pulled in (under 40%) for 0.3 s: the driver's seat until 1.5 s clear (over 80%).
        bool pulled = false;
        if (chaseWanted && g_cfg.chaseCollide && eye.eye == 0) {
            Vec3 piv = { loc[0], loc[1], loc[2] + vehEye };
            float cy = yr, cf = chaseV[0], cu = chaseV[1], cs = chaseV[2];   // (the full chase point, even from the seat)
            Vec3 full = { loc[0] + cosf(cy) * cf - sinf(cy) * cs, loc[1] + sinf(cy) * cf + cosf(cy) * cs, loc[2] + cu };
            Vec3 dv = CSub(full, piv);
            float len = sqrtf(dv.x * dv.x + dv.y * dv.y + dv.z * dv.z), t = 1.0f;
            float pa[3] = { piv.x, piv.y, piv.z }, pb[3] = { full.x, full.y, full.z };
            float clear = 1.0f;
            if (len > 1.0f && WorldWallHit(pawn, pa, pb, &t)) clear = fmaxf(t - 30.0f / len, 0.0f);
            DWORD nowc = GetTickCount();
            if (clear < 0.4f) { if (!chaseTightSince) chaseTightSince = nowc; chaseClearSince = 0; }
            else { chaseTightSince = 0; if (clear > 0.8f) { if (!chaseClearSince) chaseClearSince = nowc; } else chaseClearSince = 0; }
            if (!chaseBlocked && chaseTightSince && nowc - chaseTightSince > 300) {
                chaseBlocked = true;
                if (g_cfg.chaseAutoFirstPerson) Log("camera: the chase camera has no room (%.0f%%) - the driver's seat", clear * 100.0f);
            } else if (chaseBlocked && chaseClearSince && nowc - chaseClearSince > 1500) {
                chaseBlocked = false;
                if (g_cfg.chaseAutoFirstPerson) Log("camera: room again - the chase camera");
            }
            if (chase && clear < 1.0f) {
                Vec3 wv = CSub(want, piv);
                float wl = sqrtf(wv.x * wv.x + wv.y * wv.y + wv.z * wv.z), cl = clear * len;
                if (wl > cl && wl > 1.0f) { want = CAdd(piv, CScl(wv, cl / wl)); pulled = true; }
                static DWORD told;
                if (nowc - told > 5000) { told = nowc; Log("camera: the chase camera pulled in to %.0f%% (a wall or ceiling)", clear * 100.0f); }
            }
        }
        if (chase && g_chaseValid && g_baseInit && !viewEdit) {
            float k = 1.0f - expf(-pdt / 0.15f);
            Vec3 piv = { loc[0], loc[1], loc[2] + vehEye };
            Vec3 gw = CSub(g_base, piv), ww = CSub(want, piv);
            if (pulled && ww.x * ww.x + ww.y * ww.y + ww.z * ww.z < gw.x * gw.x + gw.y * gw.y + gw.z * gw.z) g_base = want;   // (in at once)
            else g_base = CAdd(g_base, CScl(CSub(want, g_base), k));
        } else {
            g_base = want;
        }
        {
            BossModeUpdateLocalGrabPhysics();
            float grabPos[3];
            if (BossModeLocalIsGrabbedHunter(grabPos)) {
                g_base = { grabPos[0], grabPos[1], grabPos[2] };
            }
        }
        g_chaseValid = chase;
        g_baseInit = true;
    } else {
        g_base = CAdd(g_base, CSub(Vec3{ loc[0], loc[1], loc[2] }, g_basePawn));
    }
    if (scene) {
        // Lying-down / knocked-down 1P cutscenes (e.g. L01 Bumblebee or L09 Optimus): always keep eyes above floor!
        const float minFloor = fmaxf((g_cfg.nearClip > 0.0f ? g_cfg.nearClip : 30.0f) + 8.0f, 34.0f);
        float pa[3] = { g_base.x, g_base.y, g_base.z + 30.0f }, pb[3] = { g_base.x, g_base.y, g_base.z - 40.0f }, ft = 1.0f;
        if (WorldWallHit(pawn, pa, pb, &ft) && ft > 0.02f) {
            float floorZ = pa[2] + (pb[2] - pa[2]) * ft;
            if (g_base.z < floorZ + minFloor) g_base.z = floorZ + minFloor;
        }
        // Non-puppet 1P cutscenes: never allow head-bone drift or close Boneworks-hitbox stance to shove eyes into walls/consoles!
        if (!g_scenePuppet && !isBridgeLookAround && !CameraCinematic() && !g_cutClass.mat.found) {
            static DWORD s_cutWallLogAt = 0;
            float dx = g_base.x - loc[0], dy = g_base.y - loc[1];
            float span = sqrtf(dx * dx + dy * dy);
            if (span > 4.0f && span < 260.0f) {
                const float nearUU = (g_cfg.nearClip > 0.0f) ? g_cfg.nearClip : 30.0f;
                const float headSkin = fminf(fmaxf(0.14f * kWorldScale, nearUU + 8.0f), fmaxf(0.22f * kWorldScale, nearUU + 14.0f));
                float wa[3] = { loc[0], loc[1], g_base.z };
                float wb[3] = { g_base.x, g_base.y, g_base.z };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                uintptr_t ha = 0;
                if (WorldWallSweep(pawn, wa, wb, headSkin, hp, hn, &ht, &ha) && ht > 0.02f && ht < 0.99f &&
                    !IsMovablePropActor(ha) && !PullIsPawnAttachedOrHeld(ha, pawn)) {
                    float safe = fmaxf(ht - 2.0f / span, 0.0f);
                    g_base.x = loc[0] + dx * safe;
                    g_base.y = loc[1] + dy * safe;
                    DWORD nowCw = GetTickCount();
                    if (eye.eye == 0 && nowCw - s_cutWallLogAt > 1500u) {
                        s_cutWallLogAt = nowCw;
                        Log("camera: 1P cutscene wall-sweep clamped %.0f -> %.0f uu (ht=%.2f)", span, span * safe, ht);
                    }
                }
            }
        }
    }
    g_basePawn = { loc[0], loc[1], loc[2] };
    base = g_base;
    if (trexExecCam) {
        base = { trexExecEyeW[0], trexExecEyeW[1], trexExecEyeW[2] };
        g_base = base;
    }
    if (viewEdit && eye.eye == 0) {   // (the adjustment's log: the eyes' base from the vehicle, in the body's axes)
        static DWORD told;
        DWORD n = GetTickCount();
        if (n - told > 500) {
            told = n;
            float dx = base.x - loc[0], dy = base.y - loc[1];
            Log("camera: the vehicle %s being set: the eyes' base %.1f forward, %.1f right, %.1f up uu from the vehicle (scale %.0f uu/m)",
                chase ? "chase camera" : "seat", dx * cosf(yr) + dy * sinf(yr), -dx * sinf(yr) + dy * cosf(yr), base.z - loc[2], kWorldScale);
        }
    }
    // Follow the live move on this pawn. Map grapple templates also contain a pull object.
    static bool grapple, autoGrapple;
    if (eye.eye == 0) {
        static int grappler = PropOffset("TransGame.TnPawn._Grappler");
        static int active = PropOffset("TransGame.TnGrappler._ActiveMove");
        static int input = PropOffset("TransGame.TnEnvironmentGrappleMove._Input");
        static int target = PropOffset("TransGame.TnGrappleMove._TargetLocation");
        static int velOff = PropOffset("Engine.Actor.Velocity");
        static uint32_t activeMask, skipPawnsMask, hasLandedMask, takingOffMask;
        static int flags = PropOffset("TransGame.TnGrappleMove._IsActive", &activeMask);
        static int skipPawnsOff = PropOffset("TransGame.TnGrappler._GrappleTraceSkipsPawns", &skipPawnsMask);
        static int hasLandedOff = PropOffset("TransGame.TnLedgeGrappleMove._HasLanded", &hasLandedMask);
        static int takingOffOff = PropOffset("TransGame.TnLedgeGrappleMove._IsTakingOff", &takingOffMask);
        static uintptr_t trackedMove = 0;
        static float moveStartVelZ = 0.0f;
        static DWORD s_landedAt = 0, s_lastDeactAt = 0;
        static uintptr_t s_landedMove = 0;
        uintptr_t service = grappler > 0 ? ReadU32(pawn + grappler) : 0;
        if (service && skipPawnsOff > 0 && skipPawnsMask) {
            bool okS = false;
            uint32_t sv = ReadU32(service + skipPawnsOff, &okS);
            if (okS && !(sv & skipPawnsMask)) {
                uint32_t nv = sv | skipPawnsMask;
                WriteProcessMemory(GetCurrentProcess(), (void*)(service + skipPawnsOff), &nv, 4, nullptr);
                Log("camera: TnGrappler._GrappleTraceSkipsPawns = 1 (%08X)", (unsigned)service);
            }
        }
        uintptr_t move = service && active > 0 ? ReadU32(service + active) : 0;
        if (move != trackedMove) {
            trackedMove = move;
            s_landedMove = 0;
            s_landedAt = 0;
            s_lastDeactAt = 0;
            float pv[3] = {};
            moveStartVelZ = (move && velOff >= 0 && ReadVec(pawn + velOff, pv)) ? pv[2] : 0.0f;
        }
        float world[3];
        char cls[64] = {};
        bool moveActive = !scene && !vehicle && move && flags > 0 && activeMask && (ReadU32(move + flags) & activeMask);
        bool gotCls = moveActive && ObjName(ObjClass(move), cls, sizeof cls);
        bool isEnv = gotCls && !strcmp(cls, "TnEnvironmentGrappleMove");
        bool isLedge = gotCls && !strcmp(cls, "TnLedgeGrappleMove");
        static bool s_anyGrappleActive;
        s_anyGrappleActive = moveActive && (isLedge || isEnv);
        // Mirror to file-scope flag read by UpdateTightWallCollision (prevents mid-grapple 28->175 uu hitbox inflation!)
        g_anyGrappleActive = s_anyGrappleActive;
        g_grappleAirborne = moveActive && isLedge;
        bool hasInput = input > 0 && ReadU32(move + input) != 0;
        const bool grappleTargetOk = moveActive && (isEnv || isLedge) && target > 0 && ReadVec(move + target, world);
        grapple = grappleTargetOk && isEnv && hasInput;
        // All grapples (both TnEnvironmentGrappleMove and TnLedgeGrappleMove, including fall recovery) stay 1st-person.
        autoGrapple = false;
        static uintptr_t toldMove;
        static bool toldGrapple;
        if (move != toldMove || grapple != toldGrapple) {   // (each move, and whether the hand pulls it)
            toldMove = move; toldGrapple = grapple;
            char mc[64] = "?";
            if (move) {
                ObjName(ObjClass(move), mc, sizeof mc);
                Log("camera: grapple move %08X %s: active %d, input %08X, velZ %.0f, scene %d, vehicle %d, view target %s - %s",
                    (unsigned)move, mc, flags > 0 && activeMask ? (ReadU32(move + flags) & activeMask) != 0 : -1,
                    input > 0 ? ReadU32(move + input) : 0, moveStartVelZ, (int)scene, (int)vehicle,
                    ReadU32(cam + g_fp.viewTarget) == pawn ? "the pawn" : "another",
                    grapple ? "the hand pulls it (1st-person)" : isLedge ? "1st-person ledge" : "1st-person grapple");
            }
        }
        std::lock_guard<std::mutex> lock(g_grappleMutex);
        g_grappleMove = grappleTargetOk ? move : 0;
        g_grappleIsLedge = grappleTargetOk && isLedge;
        g_grappleIsPull = grapple;
        if (grappleTargetOk) {
            WorldToVR({ world[0], world[1], world[2] }, g_grappleLocal);
            g_grappleTick = GetTickCount();
        }
        // Remove the 0.5-1.0 s post-landing movement lock after a ledge/environment grapple: clear
        // PlayerController.bIgnoreMoveInput immediately on touchdown, deactivate lingering landing recovery
        // when the player moves or after 60 ms, and keep bIgnoreMoveInput = 0 for 500 ms post-land.
        static int ignoreMoveOff = -2;
        static uintptr_t fnDeactLedge = 0, fnDeactEnv = 0, fnDeactBase = 0;
        static bool deactLooked = false;
        if (ignoreMoveOff == -2) {
            ignoreMoveOff = PropOffset("Engine.PlayerController.bIgnoreMoveInput");
            if (ignoreMoveOff < 0) ignoreMoveOff = PropOffset("Engine.Controller.bIgnoreMoveInput");
            Log("camera: bIgnoreMoveInput +%X, _HasLanded +%X/%X, _IsTakingOff +%X/%X",
                ignoreMoveOff, hasLandedOff, hasLandedMask, takingOffOff, takingOffMask);
        }
        if (!deactLooked) {
            deactLooked = true;
            // Base class TnGrappleMove owns Deactivate directly (avoids 300+ ms failed scans on subclasses)
            fnDeactBase = FindObject("TransGame.TnGrappleMove.Deactivate");
            if (!fnDeactBase) fnDeactBase = FindObject("TransGame.TnMove.Deactivate");
            Log("camera: grapple Deactivate func base=%08X", (unsigned)fnDeactBase);
        }
        static LARGE_INTEGER s_gLastT, s_gFreq;
        if (!s_gFreq.QuadPart) QueryPerformanceFrequency(&s_gFreq);
        LARGE_INTEGER gNow;
        QueryPerformanceCounter(&gNow);
        float gDt = s_gLastT.QuadPart ? fminf((float)((gNow.QuadPart - s_gLastT.QuadPart) / (double)s_gFreq.QuadPart), 0.05f) : 0.016f;
        s_gLastT = gNow;
        const DWORD nowMs = GetTickCount();
        if (moveActive && (isLedge || isEnv) && !grapple && target > 0 && ReadVec(move + target, world)) {
            float pv[3] = {};
            bool hasVel = velOff >= 0 && ReadVec(pawn + velOff, pv);
            float d2 = (loc[0] - world[0]) * (loc[0] - world[0]) + (loc[1] - world[1]) * (loc[1] - world[1]);
            float dz = fabsf(loc[2] - world[2]);
            float spd = hasVel ? sqrtf(pv[0] * pv[0] + pv[1] * pv[1] + pv[2] * pv[2]) : 0.0f;
            bool takingOff = isLedge && takingOffOff > 0 && takingOffMask && (ReadU32(move + takingOffOff) & takingOffMask) != 0;
            bool landedFlag = isLedge && hasLandedOff > 0 && hasLandedMask && (ReadU32(move + hasLandedOff) & hasLandedMask) != 0;
            // CRITICAL: TnLedgeGrappleMove interpolates with Velocity==0 while flying! NEVER force-deactivate a ledge
            // grapple before _HasLanded==1, or it aborts mid-air short of the ledge and drops the player into the void!
            const bool readyToUnlock = isLedge ? landedFlag
                                               : (d2 < 65.0f * 65.0f && dz < 65.0f && spd < 120.0f);
            if (!takingOff && readyToUnlock) {
                if (s_landedMove != move) {
                    s_landedMove = move;
                    s_landedAt = nowMs;
                    if (isLedge) {
                        CameraKickThump(1.1f);
                        VRHapticEx(0, 0.65f, 0.06f, 160.0f);
                        VRHapticEx(1, 0.65f, 0.06f, 160.0f);
                    }
                    Log("camera: grapple landed (%s, d2=%.0f spd=%.0f landedFlag=%d) -> instant unlock",
                        cls, sqrtf(d2), spd, landedFlag ? 1 : 0);
                }
                if (ignoreMoveOff > 0 && pc && IsLiveObject(pc)) {
                    uint8_t im = 0;
                    if (ReadMem(pc + ignoreMoveOff, &im, 1) && im > 0) CamSafeWriteU8(pc + ignoreMoveOff, 0);
                }
                XINPUT_GAMEPAD pad = {};
                float lx = 0.0f, ly = 0.0f, mag = 0.0f;
                if (VRGetPad(pad)) {
                    lx = pad.sThumbLX / 32767.0f;
                    ly = pad.sThumbLY / 32767.0f;
                    mag = sqrtf(lx * lx + ly * ly);
                }
                if ((mag > 0.18f || (nowMs - s_landedAt >= 60)) && nowMs - s_lastDeactAt >= 120) {
                    uintptr_t fnDeact = (isLedge && fnDeactLedge) ? fnDeactLedge : (isEnv && fnDeactEnv) ? fnDeactEnv : fnDeactBase;
                    if (fnDeact) {
                        uint16_t psz = EngineFuncParmsSize(fnDeact);
                        if (psz <= 32) {
                            alignas(16) uint8_t pbuf[32] = {};
                            EngineProcessEvent(move, fnDeact, psz ? pbuf : nullptr);
                            s_lastDeactAt = nowMs;
                        }
                    }
                }
                if (mag > 0.18f) {
                    float yawRad = (int)g_bodyYaw * kUURotToRad;
                    float cy = cosf(yawRad), sy = sinf(yawRad);
                    float mx = ly * cy - lx * sy;
                    float my = ly * sy + lx * cy;
                    float step = 560.0f * gDt;
                    float next[3] = { loc[0] + mx * step, loc[1] + my * step, loc[2] };
                    float probe[3] = { loc[0] + mx * (step + 55.0f), loc[1] + my * (step + 55.0f), loc[2] + 20.0f };
                    float from[3] = { loc[0], loc[1], loc[2] + 20.0f };
                    if (WorldLineClear(pawn, from, probe, false)) {
                        if (ActorMoveTo(pawn, next)) { loc[0] = next[0]; loc[1] = next[1]; }
                    }
                }
            }
        }
        if (s_landedAt) {
            if (nowMs - s_landedAt <= 500) {
                if (ignoreMoveOff > 0 && pc && IsLiveObject(pc)) {
                    uint8_t im = 0;
                    if (ReadMem(pc + ignoreMoveOff, &im, 1) && im > 0) CamSafeWriteU8(pc + ignoreMoveOff, 0);
                }
            } else if (nowMs - s_landedAt > 600 && !moveActive) {
                s_landedAt = 0;
                s_landedMove = 0;
            }
        }
    }
    if (autoGrapple) return false;

    float enterYaw = g_bodyYaw;
    if (scene && g_cutEnterGlide.active) {
        if (eye.eye == 0) {
            g_cutEnterGlide.elapsed += fminf(fmaxf(g_pairDraw ? dt : dt * 2.0f, 0.001f), 0.1f);
        }
        float u = fminf(g_cutEnterGlide.elapsed / fmaxf(g_cutEnterGlide.duration, 0.05f), 1.0f);
        float ease = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);
        const bool willLockHead = g_cfg.cutsceneLockHead || (g_cutClass.intent == kCutAction1P);
        const Vec3 startP = willLockHead ? g_cutEnterGlide.startEye : g_cutEnterGlide.startBase;
        Vec3 diff = CSub(base, startP);
        float dist = sqrtf(diff.x * diff.x + diff.y * diff.y + diff.z * diff.z);
        if (dist > 1500.0f || u >= 1.0f) {
            g_cutEnterGlide.active = false;
        } else {
            base = CAdd(startP, CScl(diff, ease));
            float dYaw = remainderf(g_bodyYaw - g_cutEnterGlide.startYaw, 65536.0f);
            enterYaw = fmodf(g_cutEnterGlide.startYaw + dYaw * ease + 65536.0f, 65536.0f);
        }
    }

    if (scene || WeaponsMountedTurret(pawn) || trexExecCam) {
        g_cutGlide.active = false;
        g_cutGlide.bodyFadeStart = 0;
    } else if (!leverView) {
        UpdateCutsceneExitGlide(pawn, base, headMid, g_bodyYaw, g_pairDraw ? dt : dt * 2.0f, eye.eye == 0);
    }
    const bool glideOn = !scene && g_cutGlide.active;
    const bool glideOutside = CameraCutsceneGlideOutside();
    if (glideOn) base = g_cutGlide.curBase;

    if (eye.eye == 0) {
        static bool  s_wasNonFreeScene = false;
        static bool  s_wasFreeWalkScene = false;
        static bool  s_wasCinematic = false;
        static DWORD s_lockMinUntil = 0;
        static DWORD s_lockCapUntil = 0;
        static bool  s_lockLogged = false;
        const bool cinNow = CameraCinematic() && !grappleNow && !grapple;
        if (scene) {
            s_wasFreeWalkScene = freeWalkLookAround;
            const bool nonFree = !freeWalkLookAround && !WeaponsMountedTurret(pawn) &&
                                 !isBridgeLookAround && !g_sceneShoot.load(std::memory_order_relaxed);
            if (nonFree) s_wasNonFreeScene = true;
            // Transition tail: bCinematicMode already dropped to 0, but g_scene hasn't closed yet and VR IK is not active
            const bool exitTail = nonFree && !cinNow;
            g_cutMoveLockActive.store(exitTail, std::memory_order_relaxed);
            if (exitTail) {
                g_cutMoveLockUntil.store(tick + 150u, std::memory_order_relaxed);
                s_lockMinUntil = 0;
                if (!s_lockCapUntil) s_lockCapUntil = tick + 150u;
            } else {
                s_lockMinUntil = 0;
                s_lockCapUntil = 0;
            }
        } else {
            g_cutMoveLockActive.store(false, std::memory_order_relaxed);
            const bool exited1P  = justExitedScene && s_wasNonFreeScene && !s_wasFreeWalkScene && !leverView;
            const bool exited3P  = s_was3PCut && !g_scripted3PCutscene;
            const bool exitedCin = s_wasCinematic && !cinNow && !leverView && !WeaponsMountedTurret(pawn) && !isBridgeLookAround;
            if (exited1P || exited3P || exitedCin) {
                s_wasNonFreeScene = false;
                s_was3PCut = false;
                s_lockMinUntil = 0;
                if (BodyVrIkActive()) {
                    g_cutMoveLockUntil.store(0u, std::memory_order_relaxed);
                    s_lockCapUntil = 0;
                } else {
                    s_lockCapUntil = tick + 150u;
                    g_cutMoveLockUntil.store(tick + 150u, std::memory_order_relaxed);
                }
            } else if (s_lockCapUntil != 0) {
                if (BodyVrIkActive() || (int)(tick - s_lockCapUntil) >= 0) {
                    g_cutMoveLockUntil.store(0u, std::memory_order_relaxed);
                    s_lockCapUntil = 0;
                    s_lockMinUntil = 0;
                }
            }
        }
        s_wasCinematic = cinNow;
        const bool lockedNow = CameraCutsceneMoveLocked();
        if (lockedNow != s_lockLogged) {
            s_lockLogged = lockedNow;
            Log("camera: post-cutscene move lock %s (scene=%d cin=%d glide=%d ik=%d)",
                lockedNow ? "ON" : "OFF", (int)scene, (int)cinNow, (int)glideOn, (int)BodyVrIkActive());
        }
    }

    static float s_sceneCinPitchDeg = 0.0f;
    if (eye.eye == 0) {
        const float pdtC = fminf(fmaxf(g_pairDraw ? dt : dt * 2.0f, 0.001f), 0.1f);
        float wantComfort = 0.0f;
        float rawLookP = scene ? (float)(short)(uint16_t)pov->pitch * (360.0f / 65536.0f) : 0.0f;
        float hwC[3] = {};
        const bool haveHwC = !g_scenePuppet && BodyHeadWorld(hwC);
        if (!haveHwC) g_lowHeadLatched = false;
        else if (!g_lowHeadLatched && hwC[2] < loc[2] + effEyeUp * 0.65f) g_lowHeadLatched = true;
        else if (g_lowHeadLatched && hwC[2] > loc[2] + effEyeUp * 0.74f) g_lowHeadLatched = false;
        const bool lowHead = g_lowHeadLatched;
        if (scene && (isBridgeLookAround || (isLookAroundVt && rawLookP > 18.0f && lowHead))) {
            wantComfort = fminf(fmaxf(rawLookP + 10.0f, 32.0f), 38.0f);
        } else if (!scene && CameraPawnIsProne() && lowHead && g_comfortPitchDeg > 0.25f) {
            wantComfort = g_comfortPitchDeg;
        }
        const float tauC = (wantComfort < g_comfortPitchDeg) ? 0.45f : 0.22f;
        float kc = 1.0f - expf(-pdtC / tauC);
        g_comfortPitchDeg += (wantComfort - g_comfortPitchDeg) * kc;
        if (fabsf(g_comfortPitchDeg) < 0.05f && wantComfort <= 0.01f) g_comfortPitchDeg = 0.0f;

        float wantCinPitch = 0.0f;
        const bool doCinPitch = (g_cfg.cutsceneFollowBody != 0) &&
                                !WeaponsMountedTurret(pawn) &&
                                !CameraPawnIsProne() && fabsf(g_comfortPitchDeg) < 1.0f &&
                                !g_cfg.immersiveHeadRot &&
                                ((scene && !freeWalkLookAround && !g_sceneShoot.load(std::memory_order_relaxed) &&
                                  !g_sceneHands.load(std::memory_order_relaxed) && !isBridgeLookAround) ||
                                 g_specialExec);
        if (doCinPitch) {
            float hmC[9] = {};
            bool gotH = g_scenePuppet ? BodyPuppetHeadRot(hmC) : BodyHeadRot(hmC);
            if (gotH) {
                float fwdZ = g_headFaceFlip ? -hmC[6] : hmC[6];
                float uz   = hmC[8];
                if (uz > 0.45f) {
                    float rawP = asinf(fminf(fmaxf(fwdZ, -0.92f), 0.92f)) * 57.29578f;
                    float ap = fabsf(rawP);
                    if (ap > 3.5f) {
                        float pGain = (ap >= 10.0f) ? 1.0f : ((ap - 3.5f) / 6.5f);
                        pGain = pGain * pGain * (3.0f - 2.0f * pGain);
                        float sign = (rawP >= 0.0f) ? 1.0f : -1.0f;
                        wantCinPitch = fminf(fmaxf(sign * (ap - 3.5f) * pGain * 0.45f, -22.0f), 22.0f);
                    }
                }
            }
        }
        const float tauCinP = doCinPitch ? 0.18f : 0.24f;
        float dpCin = (wantCinPitch - s_sceneCinPitchDeg) * (1.0f - expf(-pdtC / tauCinP));
        const float maxCinStep = 85.0f * pdtC;
        if (dpCin > maxCinStep) dpCin = maxCinStep;
        else if (dpCin < -maxCinStep) dpCin = -maxCinStep;
        s_sceneCinPitchDeg += dpCin;
        if (!doCinPitch && fabsf(s_sceneCinPitchDeg) < 0.05f) s_sceneCinPitchDeg = 0.0f;
    }

    Mat3 bodyLevel = RotatorToMat(0, (int)(glideOn ? g_cutGlide.curYaw : enterYaw) & 0xFFFF, 0);
    const float totalScenePitchDeg = g_comfortPitchDeg + s_sceneCinPitchDeg;
    if (fabsf(totalScenePitchDeg) > 0.05f) {
        int cpUU = (int)lroundf(totalScenePitchDeg * (65536.0f / 360.0f));
        bodyLevel = Mul(bodyLevel, RotatorToMat(cpUU, 0, 0));
    }
    const bool useImmTilt = (g_cfg.immersiveHeadRot || g_cfg.immersiveVehicle) && g_immTiltDeg > 0.01f;
    Mat3 body = useImmTilt ? Mul(g_immTiltWorld, bodyLevel) : bodyLevel;
    TPOV gamePov = *pov;   // (the game's own camera)
    if (scene) { g_sceneGamePov = gamePov; g_scenePC = pc; g_sceneGameTick = GetTickCount(); }
    // the game zooms (the sniper's LT) by narrowing its FOV - VR keeps the headset's, so the zoom is noted here and
    // shown in the scope lens instead (vr.cpp)
    if (eye.eye == 0 && !scene && !vehicle) {
        static float fovWas;
        static int still;
        float fov = gamePov.fov;
        still = fabsf(fov - fovWas) < 0.05f ? still + 1 : 0;
        fovWas = fov;
        g_gameFov = fov;
        g_gameFovTick = GetTickCount();
        if (!VRSniperScopeActive()) { if (still >= 6) g_normalFov = fov; g_gameZoom = 0.0f; }   // (settled: a hitch can drop LT mid-zoom)
        else if (still >= 6 && fov > 0.5f && fov < g_normalFov && g_normalFov < 170.0f)
            g_gameZoom = tanf(g_normalFov * 0.5f * 0.0174533f) / tanf(fov * 0.5f * 0.0174533f);
        bool zoomed = g_gameZoom > 1.15f;
        static bool zoomedWas;
        if (zoomed != zoomedWas) {
            zoomedWas = zoomed;
            Log("camera: the game %s (its FOV %.1f, normal %.1f: x%.2f)", zoomed ? "zooms" : "zooms out", fov, g_normalFov, g_gameZoom);
        }
    }
    auto horizonStableYaw = [](const Mat3& m, int fallbackYaw) -> int {
        Vec3 fx = { m.m[0][0], m.m[1][0], m.m[2][0] };
        Vec3 fz = { m.m[0][2], m.m[1][2], m.m[2][2] };
        float h = sqrtf(fx.x * fx.x + fx.y * fx.y);
        if (h >= 0.35f) return fallbackYaw;
        Vec3 zDir = (fx.z < 0.0f) ? fz : Vec3{ -fz.x, -fz.y, -fz.z };
        float w = (0.35f - h) / 0.35f;
        float hx = fx.x + zDir.x * w;
        float hy = fx.y + zDir.y * w;
        if (hx * hx + hy * hy < 1e-5f) return fallbackYaw;
        return (int)lrintf(atan2f(hy, hx) * (65536.0f / 6.2831853f)) & 0xFFFF;
    };
    int headMoveYaw = pov->yaw;
    if (trexExecCam) {
        MatToRotator(trexJawRotW, pov->pitch, pov->yaw, pov->roll);
        headMoveYaw = pov->yaw;
    } else {
        Mat3 hRotUE = Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
        MatToRotator(hRotUE, pov->pitch, pov->yaw, pov->roll);
        headMoveYaw = horizonStableYaw(hRotUE, pov->yaw);
        if (!scene && !vehicle && headMoveYaw != pov->yaw) pov->yaw = headMoveYaw;
    }
    if (scene && !g_sceneShoot.load(std::memory_order_relaxed) && !g_sceneHands.load(std::memory_order_relaxed) && eye.eye == 0) { g_sceneLookPawn = pawn; TPOV h = *pov; h.x = base.x; h.y = base.y; h.z = base.z; SceneLook(cam, gamePov, h); }
    else if (!scene || g_sceneShoot.load(std::memory_order_relaxed) || g_sceneHands.load(std::memory_order_relaxed)) { g_sceneLook.on = false; g_sceneStickTick = 0; }
    Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
    // A first-person scene with CutsceneLockHead: the eyes stay in the character's head however the player walks
    // round the room - only each eye's own offset from the middle of the head (half the IPD) is kept.
    bool lockHead = (scene && (g_cfg.cutsceneLockHead || isAction1P)) ||
                    (!scene && CameraCinematic() && !vehicle && !WeaponsMountedTurret(pawn) && !LeverInteractionActive() && !leverView && !freeWalkPlay && !cutBlendPlay && !grappleNow && !grapple && g_cfg.cutsceneLockHead) ||
                    (g_specialExec && g_cfg.cutsceneLockHead) ||
                    trexExecCam;
    {
        static bool lockWas;
        if (lockHead != lockWas) { lockWas = lockHead; Log("camera: the head %s the character's head in the scene", lockHead ? "locked in" : "free in"); }
    }
    const bool xformOutside = CameraTransform3POutside();
    // Keep room-space head translation (including STAGE standing height) level while rotating eye IPD & hands around the head!
    Vec3 headWorldOff = Mul(bodyLevel, Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
    // Enlarged physical head collider (always > NearClip + half-IPD): prevents clipping head into walls, crates, and low beams!
    // Cached on eye 0 across the stereo pair so both eyes share the exact same clamped midpoint with half the sweeps.
    // Skip hard unsmooth depenetration during JumpPad / high-speed flight so JumpPad arches never shake the camera.
    if (g_cfg.physLocomotion && !scene && !g_specialExec && !(CameraCinematic() && !leverView && !grappleNow && !grapple) && !vehicle && !WeaponsMountedTurret(pawn) && !glideOn && !xformOutside) {
        static Vec3 s_clampedHeadOff = {};
        if (g_jumpPadFlight.load(std::memory_order_relaxed)) {
            if (eye.eye == 0 || !g_pairDraw) {
                float kDecay = expf(-fminf(fmaxf(g_pairDraw ? dt : dt * 2.0f, 0.001f), 0.1f) / 0.05f);
                s_clampedHeadOff.x = headWorldOff.x + (s_clampedHeadOff.x - headWorldOff.x) * kDecay;
                s_clampedHeadOff.y = headWorldOff.y + (s_clampedHeadOff.y - headWorldOff.y) * kDecay;
                s_clampedHeadOff.z = headWorldOff.z + (s_clampedHeadOff.z - headWorldOff.z) * kDecay;
            }
            headWorldOff = s_clampedHeadOff;
        } else {
        if (eye.eye == 0 || !g_pairDraw) {
            const float nearUU = fmaxf(g_cfg.nearClip, 15.0f);
            const float headSkin = fminf(fmaxf(0.13f * kWorldScale, nearUU + 8.0f), fmaxf(0.20f * kWorldScale, nearUU + 14.0f));
            float targetX = base.x + headWorldOff.x;
            float targetY = base.y + headWorldOff.y;
            float targetZ = base.z + headWorldOff.z;
            static DWORD s_lastHeadPushAt = 0;
            bool headHit = false;
            // 1) Vertical sweep from pawn center Z to head Z so head never clips low ceilings/beams/overhangs
            //    Require downward-facing ceiling normal (hn[2] < -0.35f) and skip pawn-attached/held actors (e.g. L08a flashlight)!
            if (fabsf(targetZ - loc[2]) > 4.0f) {
                float paZ[3] = { loc[0], loc[1], loc[2] };
                float pbZ[3] = { loc[0], loc[1], targetZ };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                uintptr_t ha = 0;
                if (WorldWallSweep(pawn, paZ, pbZ, headSkin * 0.75f, hp, hn, &ht, &ha) && ht < 0.99f &&
                    !IsMovablePropActor(ha) && !PullIsPawnAttachedOrHeld(ha, pawn) && hn[2] < -0.35f) {
                    headHit = true;
                    float dz = targetZ - loc[2];
                    float safe = fmaxf(ht - 2.0f / fabsf(dz), 0.0f);
                    float clampedZ = loc[2] + dz * safe;
                    float minFloorZ = loc[2] + 0.35f * (base.z - loc[2]);
                    targetZ = (targetZ > loc[2]) ? fmaxf(clampedZ, minFloorZ) : clampedZ;
                }
            }
            // 2) Horizontal sweep from guaranteed wall-free pawn XY center to head XY with full headSkin
            float dx = targetX - loc[0], dy = targetY - loc[1];
            float span = sqrtf(dx * dx + dy * dy);
            if (span > 2.0f) {
                float pa[3] = { loc[0], loc[1], targetZ };
                float pb[3] = { targetX, targetY, targetZ };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                uintptr_t ha = 0;
                if (WorldWallSweep(pawn, pa, pb, headSkin, hp, hn, &ht, &ha) && ht < 0.99f &&
                    !IsMovablePropActor(ha) && !PullIsPawnAttachedOrHeld(ha, pawn)) {
                    headHit = true;
                    float safe = fmaxf(ht - 2.0f / span, 0.0f);
                    targetX = loc[0] + dx * safe;
                    targetY = loc[1] + dy * safe;
                }
            }
            // 3) 5-way short depenetration push-out (±X, ±Y, +Z) only when leaning in roomscale, near walls, or recently pushed
            const DWORD nowHc = GetTickCount();
            const float roomSpan = hypotf(headWorldOff.x, headWorldOff.y);
            if (headHit || roomSpan > 0.12f * kWorldScale || (nowHc - s_lastHeadPushAt) < 200u) {
                static const float kDirs[5][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 } };
                const float probeR = 4.0f;
                const float probeLen = headSkin + probeR;
                for (int d = 0; d < 5; ++d) {
                    float pa[3] = { targetX, targetY, targetZ };
                    float pb[3] = { targetX + kDirs[d][0] * probeLen, targetY + kDirs[d][1] * probeLen, targetZ + kDirs[d][2] * probeLen };
                    float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                    uintptr_t ha = 0;
                    if (WorldWallSweep(pawn, pa, pb, probeR, hp, hn, &ht, &ha) && ht > 0.005f && ht < 1.0f &&
                        !IsMovablePropActor(ha) && !PullIsPawnAttachedOrHeld(ha, pawn)) {
                        float dist = ht * probeLen + probeR;
                        float pen = headSkin - dist;
                        if (pen > 0.5f && pen < headSkin) {
                            float nLen = sqrtf(hn[0] * hn[0] + hn[1] * hn[1] + hn[2] * hn[2]);
                            if (nLen > 0.5f) {
                                targetX += (hn[0] / nLen) * pen;
                                targetY += (hn[1] / nLen) * pen;
                                targetZ += (hn[2] / nLen) * pen;
                                s_lastHeadPushAt = nowHc;
                            }
                        }
                    }
                }
            }
            if (base.z + headWorldOff.z > loc[2]) {
                float minFloorZ = loc[2] + 0.35f * (base.z - loc[2]);
                if (targetZ < minFloorZ) targetZ = minFloorZ;
            }
            if (headHit) s_lastHeadPushAt = nowHc;
            s_clampedHeadOff = { targetX - base.x, targetY - base.y, targetZ - base.z };
        }
        headWorldOff = s_clampedHeadOff;
        }
    }
    if (scene && eye.eye == 0) NoteCutscene1PFrame(lockHead ? base : CAdd(base, headWorldOff), (int)enterYaw & 0xFFFF);
    if (!scene && eye.eye == 0 && !vehicle) {
        g_lastPlayState.valid = true;
        g_lastPlayState.base = base;
        g_lastPlayState.eye = lockHead ? base : CAdd(base, headWorldOff);
        g_lastPlayState.yaw = glideOn ? g_cutGlide.curYaw : g_bodyYaw;
        g_lastPlayState.tick = GetTickCount();
    }
    if (eye.eye == 0) {
        g_lastHeadWorldOff = lockHead ? Vec3{ 0, 0, 0 } : headWorldOff;
        g_lastHeadMidXr[0] = eye.headX;
        g_lastHeadMidXr[1] = eye.headY;
        g_lastHeadMidXr[2] = eye.headZ;
    }
    Vec3 eyeFromHead = CSub(off, headMid);
    if (trexExecCam) {
        Mat3 hmdRotUE = XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw));
        Vec3 localEye = Mul(Mat3Tr(hmdRotUE), eyeFromHead);
        const float jawScale = fminf(kWorldScale, 150.0f);
        Vec3 eyeWorldOff = Mul(trexJawRotW, Vec3{ localEye.x * jawScale, localEye.y * jawScale, localEye.z * jawScale });
        pov->x = base.x + eyeWorldOff.x;
        pov->y = base.y + eyeWorldOff.y;
        pov->z = base.z + eyeWorldOff.z;
    } else {
        Vec3 eyeWorldOff = Mul(body, Vec3{ eyeFromHead.x * kWorldScale, eyeFromHead.y * kWorldScale, eyeFromHead.z * kWorldScale });
        Vec3 w = lockHead ? eyeWorldOff : CAdd(headWorldOff, eyeWorldOff);
        pov->x = base.x + w.x; pov->y = base.y + w.y; pov->z = base.z + w.z;
    }
    pov->fov = eye.renderFovDeg;
    if (eye.eye == 0 || !g_pairDraw) {
        AcquireSRWLockExclusive(&g_povLock);
        g_headPov = *pov;
        ReleaseSRWLockExclusive(&g_povLock);
    }
    if (eye.eye == 0) {
        Vec3 liveMid = lockHead ? base : CAdd(base, headWorldOff);
        g_lastEyeMidWorld = liveMid;
        g_lastEyeMidValid = true;
        Vec3 liveFwd = trexExecCam ? trexJawRotW.col(0) : RotatorToMat(pov->pitch, pov->yaw, 0).col(0);
        g_liveEyeX.store(liveMid.x, std::memory_order_relaxed);
        g_liveEyeY.store(liveMid.y, std::memory_order_relaxed);
        g_liveEyeZ.store(liveMid.z, std::memory_order_relaxed);
        g_liveFwdX.store(liveFwd.x, std::memory_order_relaxed);
        g_liveFwdY.store(liveFwd.y, std::memory_order_relaxed);
        g_liveFwdZ.store(liveFwd.z, std::memory_order_relaxed);
        g_liveEyeTick.store(GetTickCount(), std::memory_order_relaxed);
    }
    if (eye.eye == 0) {
        float effOffZ = canCrouch ? g_crouchRelM : (off.z + (!scene && !vehicle && g_cfg.floorMatchScale ? floorStageBiasM : 0.0f));
        g_headDrop = (scene || vehicle) ? 0.0f : -effOffZ * kWorldScale;
    }
    // Reset head-bone eye offset calibration whenever the pawn or character changes (never leak Grimlock's g_headCal into others!).
    {
        static uintptr_t s_calPawn = 0;
        static int s_calCharVer = -1;
        char dummyCh[48] = "";
        int cv = BodyCharacterName(dummyCh, sizeof dummyCh);
        if (pawn != s_calPawn || cv != s_calCharVer) {
            s_calPawn = pawn;
            s_calCharVer = cv;
            if (!WeaponsSwordDuel()) g_headCalValid = false;
        }
    }
    // calibrate the eyes against the head bone: standing up straight in ordinary play, the robot form
    if (!scene && !vehicle && !g_special && !glideOn && g_immTiltDeg < 5.0f && eye.eye == 0 && pawnYawOk &&
        !(pawnLiveAcc >= 0.0f && pawnLiveAcc < 50.0f) && !BodyPawnNativeCrouching(pawn) &&
        fabsf(canCrouch ? g_crouchRelM : (g_headDrop / fmaxf(kWorldScale, 50.0f))) < 0.08f &&
        g_baseFwd == effEyeFwd && g_baseUp == effEyeUp &&
        !LeverInteractionActive()) {   // (not at a lever: its animation bends the robot)
        float hw[3];
        if (BodyHeadWorld(hw)) {
            Vec3 standBase = { base.x, base.y, base.z - (canCrouch ? g_crouchBaseShiftUU : 0.0f) - (canCrouch ? CameraCylCenterDeltaUU() : 0.0f) };
            Vec3 rel = Mul(RotatorToMat(0, (-HeadCalYaw(pawnYaw)) & 0xFFFF, 0), CSub(standBase, Vec3{ hw[0], hw[1], hw[2] }));
            if (fabsf(rel.x) <= 95.0f && fabsf(rel.y) <= 95.0f && rel.z >= -25.0f && rel.z <= 90.0f) {
                if (!g_headCalValid) { g_headCal = rel; g_headCalValid = true; Log("camera: eyes from the head bone %.1f %.1f %.1f", rel.x, rel.y, rel.z); }
                else g_headCal = CAdd(g_headCal, CScl(CSub(rel, g_headCal), 0.02f));
            }
        }
        // the face's forward against the pawn's in play (a check of the bind pose's face; looking backwards: flipped)
        float fe[3], ff[3], fy;
        if (BodyHeadFace(fe, ff) && FaceYawOf(ff, &fy)) {
            static float fc = 1.0f, fs = 0.0f;
            static int fk;
            float d = remainderf(fy - (float)pawnYaw, 65536.0f) * kUURotToRad;
            fc += (cosf(d) - fc) * 0.02f;
            fs += (sinf(d) - fs) * 0.02f;
            if (++fk == 300) {
                float mean = atan2f(fs, fc) * 57.2958f;
                Vec3 er = Mul(RotatorToMat(0, (-pawnYaw) & 0xFFFF, 0), CSub(base, Vec3{ fe[0], fe[1], fe[2] }));
                Log("camera: in play the robot's face looks %.0f deg from the pawn%s; the play eyes are %.0f forward %.0f right %.0f up from its own",
                    mean, fabsf(mean) > 120.0f ? " - backwards: turned round" : "", er.x, er.y, er.z);
                if (fabsf(mean) > 120.0f) g_headFaceFlip = !g_headFaceFlip;
            }
        }
    }
    g_fpTick = GetTickCount();
    g_fpPawn = pawn;

    // the hands for the body's IK (body.cpp): grip poses relative to the pawn, once per eye pair
    if (eye.eye == 0) {
        {
            g_head.rel = { base.x + headWorldOff.x - loc[0], base.y + headWorldOff.y - loc[1], base.z + headWorldOff.z - loc[2] };
            g_head.rot = Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
            g_head.valid = !scene && !g_special && !assassinating && !glideOutside && !xformOutside && !trexExecCam;
        }
        const float armBlendNow = g_sceneArmBlend.load(std::memory_order_relaxed);
        const bool cutHandsOff = (scene && !g_sceneHands.load(std::memory_order_relaxed)) || (CameraCinematic() && !LeverInteractionActive() && !leverView && !freeWalkPlay && !cutBlendPlay && !grappleNow && !grapple);
        for (int h = 0; h < 2; h++) {
            const VRHandPose& g = eye.grip[h];
            g_hand[h].valid = g.valid && (!cutHandsOff || armBlendNow > 0.001f) && !glideOutside && !xformOutside &&
                              ((!g_special && !assassinating) || LeverInteractionActive() || grapple);
            if (!g.valid) continue;
            if (g.velValid) {
                Vec3 lvUE = XrToUE({ g.linVel[0], g.linVel[1], g.linVel[2] });
                Vec3 avUE = XrToUE({ g.angVel[0], g.angVel[1], g.angVel[2] });
                g_rawHandVelBodyM[h] = lvUE;
                g_rawHandAngVelBody[h] = avUE;
                g_rawHandVelValid[h] = true;
                g_rawHandVelTick[h] = GetTickCount();
            } else {
                g_rawHandVelValid[h] = false;
            }
            float tension[3] = {}, cableDirXR[3] = {}, grappleAlignW = 0.0f;
            const bool hasGrappleFb = VRGrappleHandFeedback(h, tension, cableDirXR, grappleAlignW);
            Vec3 o = CSub(XrToUE({ g.px + tension[0], g.py + tension[1], g.pz + tension[2] }), headMid);
            const float* ho = g_cfg.handOffset;   // (cm, body frame)
            const float cm = 0.01f * kWorldScale;
            Vec3 hw = CAdd(headWorldOff, Mul(body, Vec3{ o.x * kWorldScale + ho[0] * cm, o.y * kWorldScale + ho[1] * cm, o.z * kWorldScale + ho[2] * cm }));
            g_hand[h].rel = { base.x + hw.x - loc[0], base.y + hw.y - loc[1], base.z + hw.z - loc[2] };
            g_pl.wantHandW[h] = { base.x + hw.x, base.y + hw.y, base.z + hw.z };
            g_pl.wantHandValid[h] = g_hand[h].valid;
            // The hand sits where the real hand holds the controller (the grip pose's place) and points along the aim
            // ray (the aim pose's orientation), as in TWFC-VR. It used the grip pose's orientation: on real
            // controllers that is the handle's axis, tens of degrees off the aim - the robot's hands and the gun were
            // tilted against the real controller and the gun did not point where it shot. (MockXR gives both poses
            // the same orientation, so tests never showed it.)
            const VRHandPose& r = eye.aim[h].valid ? eye.aim[h] : g;
            Mat3 origRot = Mul(body, XrRotToUE(QuatToMat(r.qx, r.qy, r.qz, r.qw)));
            if (hasGrappleFb && grappleAlignW > 0.01f) {
                Vec3 cableDirW = CNrm(Mul(body, XrToUE({ cableDirXR[0], cableDirXR[1], cableDirXR[2] })));
                origRot = RotateBasisToward(origRot, cableDirW, grappleAlignW);
            }
            g_hand[h].rot = origRot;
            g_wallPush[h] = {};
            if (h == 1) {
                g_wallAimDeflected = false;
                g_wallDeflectDelta = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
            }
            const float hDistM = (eye.grip[0].valid && eye.grip[1].valid)
                ? sqrtf((eye.grip[0].px - eye.grip[1].px) * (eye.grip[0].px - eye.grip[1].px) +
                        (eye.grip[0].py - eye.grip[1].py) * (eye.grip[0].py - eye.grip[1].py) +
                        (eye.grip[0].pz - eye.grip[1].pz) * (eye.grip[0].pz - eye.grip[1].pz))
                : 9.0f;
            const bool handsClose = (hDistM < 0.35f) && (VRTwoHanded() || h == 0 || VRRightEmpty());
            // While anchored on a climbable ledge/surface, plant the VRIK robot hand rigidly at the 3D world anchor!
            if (g_pl.hand[h].grabbed && g_cfg.physLocomotion && g_cfg.physClimb > 0 && !scene && !vehicle) {
                g_hand[h].rel = { g_pl.hand[h].anchorW.x - loc[0], g_pl.hand[h].anchorW.y - loc[1], g_pl.hand[h].anchorW.z - loc[2] };
            } else if ((g_cfg.handsStopAtWalls || g_cfg.handCollision) && !scene && !vehicle && !grapple &&
                       !handsClose && !WeaponsMountedTurret(pawn) && !LeverInteractionActive() && !BodyNoVrMelee() &&
                       !(h == 1 && BodyIsGrimlock() && !WeaponsTRexForm() && !VRRightEmpty())) {
                Vec3 at = { loc[0] + g_hand[h].rel.x, loc[1] + g_hand[h].rel.y, loc[2] + g_hand[h].rel.z };
                bool gun = h == 1 && !VRRightEmpty() && !BodyRightHandFree() && !BodyIsBruticus();   // (the aiming hand: pose 1, the gun's with SwapHands too)
                float reach = (gun ? g_cfg.wallGunLength : g_cfg.wallHandLength) * cm;
                Mat3 solvedRot = origRot;
                g_wallPush[h] = WallStop(pawn, h, Vec3{ pov->x, pov->y, pov->z }, at, origRot, reach, gun, &solvedRot);
                g_hand[h].rel = CAdd(g_hand[h].rel, g_wallPush[h]);
                if (gun) {
                    g_hand[h].rot = solvedRot;
                    g_wallDeflectDelta = Mul(solvedRot, CTr(origRot));
                    g_wallAimDeflected = true;
                }
            } else {
                ResetPhysHand(h);
            }
            const VRHandPose& rg = eye.rawGrip[h].valid ? eye.rawGrip[h] : g;
            const VRHandPose& ra = eye.rawAim[h].valid ? eye.rawAim[h] : rg;
            Vec3 ro = CSub(XrToUE({ rg.px + tension[0], rg.py + tension[1], rg.pz + tension[2] }), headMid);
            Vec3 rhw = CAdd(headWorldOff, Mul(body, Vec3{ ro.x * kWorldScale + ho[0] * cm, ro.y * kWorldScale + ho[1] * cm, ro.z * kWorldScale + ho[2] * cm }));
            g_rawHand[h].valid = g_hand[h].valid;
            g_rawHand[h].rel = g_pl.hand[h].grabbed
                ? g_hand[h].rel
                : CAdd({ base.x + rhw.x - loc[0], base.y + rhw.y - loc[1], base.z + rhw.z - loc[2] }, g_wallPush[h]);
            g_rawHand[h].rot = Mul(body, XrRotToUE(QuatToMat(ra.qx, ra.qy, ra.qz, ra.qw)));
        }
        // Self-body & hand-to-hand collision disabled (user preference: let hands pass freely through each other & body)
        ResetSelfBody();
        g_handTick = GetTickCount();
    }

    // the aim: the right controller's ray, starting at the hand (turned by the gun's AimTurn: where it shoots, apart
    // from where the gun model points - vr.cpp ShotPose)
    const VRHandPose& a = eye.shot;
    const bool sceneShootActive = scene && g_sceneShoot.load(std::memory_order_relaxed);
    if (scene && !sceneShootActive) {
        g_aimValid = false;
        g_dashMoveYawActive.store(false, std::memory_order_relaxed);
        g_moveYawDelta = 0.0f;
    } else if (vehicle) {
        // vehicle form: the vehicle drives where the head looks (the gaze; the right controller only shoots), under
        // boost (left trigger) where the arrow over the left controller points.
        // The aim ray starts at the hand (or the eyes) in the view; with the chase camera that is behind the vehicle,
        // so the shots start at the vehicle's top and go to the point 50 m along the ray.
        const int leftHand = VRHandsSwapped() ? 1 : 0; // physical left controller
        char vform[64] = {};
        WeaponsVehicleFormName(vform, sizeof vform);
        const bool isTank = WeaponsTankForm() || (strstr(vform, "Tank") != nullptr);
        static DWORD s_leftValidAt = 0;
        static VRHandPose s_leftCached = {};
        const DWORD nowVeh = GetTickCount();
        const VRHandPose& leftRaw = eye.rawAim[leftHand];
        if (leftRaw.valid) {
            s_leftValidAt = nowVeh;
            s_leftCached = leftRaw;
        }
        const bool leftTrackOk = leftRaw.valid || (s_leftValidAt && (nowVeh - s_leftValidAt) < 250u);
        const bool boostSteer = !isTank && VRVehicleBoostSteering() && leftTrackOk;
        const VRHandPose& leftPose = leftRaw.valid ? leftRaw : s_leftCached;
        const auto& steering = isTank ? a : (boostSteer ? leftPose : a);
        bool gaze = !boostSteer && (!isTank || !a.valid); // tanks follow right-hand weapon aim; T-Rex turns with head gaze

        const int shotHand = 1;
        bool independentShot = (boostSteer || gaze) && eye.aim[shotHand].valid;
        Vec3 rayO, dir;
        if (gaze) {
            // Compute steering ray in un-tilted bodyLevel frame so ImmersiveVehicle camera pitch/bank never feeds back into flight steering!
            rayO = { pov->x, pov->y, pov->z };
            dir = Mul(bodyLevel, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw))).col(0);
        } else {
            Vec3 h = CSub(XrToUE({ steering.px, steering.py, steering.pz }), headMid);
            Vec3 hw = CAdd(headWorldOff, Mul(bodyLevel, Vec3{ h.x * kWorldScale, h.y * kWorldScale, h.z * kWorldScale }));
            rayO = CAdd(base, hw);
            dir = Mul(bodyLevel, XrRotToUE(QuatToMat(steering.qx, steering.qy, steering.qz, steering.qw))).col(0);
        }
        Vec3 o = chase ? Vec3{ loc[0], loc[1], loc[2] + vehEye } : rayO;
        // the shots go to what the ray hits, near or far (TWFC-VR's), and the reticle sits there (50 m: nothing hit yet)
        if (!independentShot && eye.eye == 0) {
            UpdateAimHit(pawn, rayO, dir);
            SetReticlePoint(rayO, dir);
        }
        float hm = independentShot ? 0.0f : CameraAimHitMeters(), dd = hm > 0.0f ? hm * kWorldScale : 5000.0f;
        Vec3 ro = CSub(o, rayO);
        if (dd < sqrtf(ro.x * ro.x + ro.y * ro.y + ro.z * ro.z) + 200.0f) dd = 5000.0f;   // (a hit behind the vehicle: no aim back)
        Vec3 t = CSub(CAdd(rayO, CScl(dir, dd)), o);
        TPOV aim = *pov;
        aim.pitch = (int)(atan2f(t.z, sqrtf(t.x * t.x + t.y * t.y)) / kUURotToRad) & 0xFFFF;   // (the game limits it)
        aim.yaw = (int)(atan2f(t.y, t.x) / kUURotToRad) & 0xFFFF;
        aim.roll = 0;
        static float s_hoverYawUU = 0.0f;
        static bool s_wasNitro = false;
        static bool s_wasBoostSteer = false;
        static uintptr_t s_hoverPawn = 0;
        static DWORD s_hoverSlewAt = 0;
        const bool nitroNow = WeaponsNitro();
        if (!boostSteer || pawn != s_hoverPawn) {
            if (eye.eye == 0) {
                s_hoverYawUU = (float)(pawnYawOk ? pawnYaw : (int)g_bodyYaw);
                s_hoverSlewAt = nowVeh;
                s_hoverPawn = pawn;
            }
        }
        if (boostSteer) {
            if (!flying) aim.pitch = 0;
            if (nitroNow && !flying && !isTank) {
                aim.yaw = pawnYawOk ? pawnYaw : (int)g_bodyYaw;
                s_hoverYawUU = (float)aim.yaw;
                s_hoverSlewAt = nowVeh;
            } else if (!nitroNow && !flying && !isTank && pawnYawOk) {
                // Collision cooldown / boost entry (Driving <-> Hovering): responsive 480 deg/s slew so steering tracks the arrow without lag
                if (s_wasNitro || !s_wasBoostSteer) { s_hoverYawUU = (float)pawnYaw; s_hoverSlewAt = nowVeh; }
                if (eye.eye == 0) {
                    float hdt = s_hoverSlewAt ? fminf((float)(nowVeh - s_hoverSlewAt) * 0.001f, 0.1f) : 0.016f;
                    s_hoverSlewAt = nowVeh;
                    float diffH = remainderf((float)aim.yaw - s_hoverYawUU, 65536.0f);
                    float maxStep = (480.0f * (65536.0f / 360.0f)) * hdt;
                    if (diffH > maxStep) diffH = maxStep;
                    else if (diffH < -maxStep) diffH = -maxStep;
                    s_hoverYawUU = fmodf(s_hoverYawUU + diffH + 65536.0f, 65536.0f);
                }
                aim.yaw = (int)s_hoverYawUU & 0xFFFF;
            }
        }
        if (eye.eye == 0) {
            s_wasNitro = nitroNow;
            s_wasBoostSteer = boostSteer;
        }
        aim.x = o.x; aim.y = o.y; aim.z = o.z;
        g_aimPov = aim;
        g_shotAimTick = isTank ? GetTickCount() : 0;
        if (independentShot) {
            const auto& hand = eye.aim[shotHand];
            Vec3 handDir = Mul(body, XrRotToUE(QuatToMat(hand.qx, hand.qy, hand.qz, hand.qw))).col(0);
            Vec3 handO = CAdd(base, CAdd(headWorldOff, Mul(body, CScl(CSub(XrToUE({ hand.px, hand.py, hand.pz }), headMid), kWorldScale))));
            if (eye.eye == 0) {
                UpdateAimHit(pawn, handO, handDir);
                SetReticlePoint(handO, handDir);
            }
            Vec3 shotO = chase ? o : handO;
            float depth = CameraAimHitMeters() * kWorldScale;
            Vec3 shotDir = chase && depth > -chaseV[0] ? CSub(CAdd(handO, CScl(handDir, depth)), shotO) : handDir;
            g_vehicleShot = aim;
            g_vehicleShot.x = shotO.x; g_vehicleShot.y = shotO.y; g_vehicleShot.z = shotO.z;
            g_vehicleShot.pitch = (int)(atan2f(shotDir.z, sqrtf(shotDir.x * shotDir.x + shotDir.y * shotDir.y)) / kUURotToRad) & 0xFFFF;
            g_vehicleShot.yaw = (int)(atan2f(shotDir.y, shotDir.x) / kUURotToRad) & 0xFFFF;
            g_vehicleShot.roll = 0;
            g_vehicleShotValid = true;
            g_shotAimTick = GetTickCount();
        }
        g_aimPC = pc;
        g_aimValid = true;
        g_dashMoveYawActive.store(false, std::memory_order_relaxed);
        g_moveYawDelta = 0.0f;
        // a boosting vehicle ignores the aim and steers with the right stick only (xinput_proxy.cpp): steer towards
        // the aim, full stick at 25 degrees off
        static int rotOff = -2;
        if (rotOff == -2) { rotOff = PropOffset("Engine.Actor.Rotation"); Log("camera: Actor.Rotation +%X", rotOff); }
        bool ok = rotOff > 0;
        int vyaw = ok ? (int)ReadU32(pawn + rotOff + 4, &ok) : 0;
        if (ok) {
            int err = (short)(uint16_t)((aim.yaw - vyaw) & 0xFFFF);
            static LARGE_INTEGER rateAt = {};
            static int rateYaw = 0;
            static float rate = 0.0f;       // rad/s, + = turning right (yaw up)
            static float lastSide = 1.0f;
            static float cmdRate = 0.0f;    // rad/s, inertia-filtered target yaw rate
            static uintptr_t boostPawn = 0;
            static bool boostActivePrev = false;
            static uintptr_t s_vehRbPawn = 0;
            static uintptr_t s_vehRbForm = 0;
            static uintptr_t s_vehRbComp = 0;
            const bool boostDrivingNow = boostSteer && nitroNow && !flying && !isTank;
            const bool boostFilterActive = boostSteer && !isTank && (flying || nitroNow);
            if (eye.eye == 0) {
                if (!boostFilterActive || pawn != boostPawn) {
                    rate = 0.0f;
                    rateAt.QuadPart = 0;
                    lastSide = 1.0f;
                    cmdRate = 0.0f;
                    boostPawn = pawn;
                    boostActivePrev = false;
                }
            }
            if (boostSteer) {
                if (!leftRaw.valid) {
                    // Brief left-hand tracking dropout: decay steer smoothly to 0 instead of snapping to head gaze
                    if (eye.eye == 0) {
                        cmdRate *= 0.80f;
                        if (fabsf(cmdRate) < 0.01f) cmdRate = 0.0f;
                        g_vehicleSteer = fminf(fmaxf(cmdRate / 2.00f, -1.0f), 1.0f);
                    }
                } else if (eye.eye == 0) {
                    static LARGE_INTEGER freqQ = {};
                    if (!freqQ.QuadPart) QueryPerformanceFrequency(&freqQ);
                    LARGE_INTEGER nowQ;
                    QueryPerformanceCounter(&nowQ);
                    float rdt = rateAt.QuadPart ? (float)(nowQ.QuadPart - rateAt.QuadPart) / (float)freqQ.QuadPart : 0.016f;

                    Mat3 steerMat = Mul(bodyLevel, XrRotToUE(QuatToMat(steering.qx, steering.qy, steering.qz, steering.qw)));
                    Vec3 forward = steerMat.col(0);
                    float horiz = sqrtf(forward.x * forward.x + forward.y * forward.y);
                    float gain = (horiz < 0.15f) ? (horiz / 0.15f) : 1.0f;
                    int fallbackYawUU = (int)lrintf(atan2f(forward.y, forward.x) / kUURotToRad) & 0xFFFF;
                    int arrowYawUU = horizonStableYaw(steerMat, fallbackYawUU);
                    float arrowYawRad = (short)(uint16_t)(arrowYawUU & 0xFFFF) * kUURotToRad;
                    float vyawRad = (short)(uint16_t)(vyaw & 0xFFFF) * kUURotToRad;

                    if (rdt > 0.004f) {
                        if (rdt < 0.25f && boostActivePrev) {
                            float r = (short)(uint16_t)((vyaw - rateYaw) & 0xFFFF) * kUURotToRad / rdt;
                            if (r > 2.6f) r = 2.6f;
                            else if (r < -2.6f) r = -2.6f; // clamp collision yaw spikes to +/-150 deg/s
                            rate += (r - rate) * fminf(rdt / 0.06f, 1.0f);
                        } else {
                            rate = 0.0f;
                        }
                        rateAt = nowQ;
                        rateYaw = vyaw;
                    }
                    boostActivePrev = boostFilterActive;

                    // Compute shortest angular error with 165 deg rear hysteresis
                    float rawErr = remainderf(arrowYawRad - vyawRad, 6.2831853f);
                    if (fabsf(rawErr) < 2.87979f) lastSide = rawErr >= 0.0f ? 1.0f : -1.0f;
                    else rawErr = lastSide * fabsf(rawErr);

                    static int velOffB = -2, curFormOffB = -2, carSimOffB = -2, allWOff = -2, anyWOff = -2;
                    static int vehRbOff = -2, simRbOff = -2, colOff = -2, formMeshOff = -2, pawnMeshOff = -2;
                    static uint32_t allWMask = 0, anyWMask = 0;
                    static uintptr_t carFormCls = 0;
                    if (velOffB == -2) {
                        velOffB = PropOffset("Engine.Actor.Velocity");
                        curFormOffB = PropOffset("TransGame.TnPawn._CurrentForm");
                        carFormCls = FindObject("TransGame.TnCarForm");
                        carSimOffB = PropOffset("TransGame.TnCarForm._CarSimulation");
                        allWOff = PropOffset("TransGame.TnCarSimulation._AllWheelsOnTheGround", &allWMask);
                        anyWOff = PropOffset("TransGame.TnCarSimulation._AnyWheelOnTheGround", &anyWMask);
                        vehRbOff = PropOffset("TransGame.TnVehicleForm._RigidBody");
                        simRbOff = PropOffset("TransGame.TnCarSimulation._RigidBody");
                        colOff = PropOffset("Engine.Actor.CollisionComponent");
                        formMeshOff = PropOffset("TransGame.TnTransformerForm._MeshComponent");
                        pawnMeshOff = PropOffset("Engine.Pawn.Mesh");
                    }
                    int allW = 1, anyW = 1;
                    uintptr_t formB = (curFormOffB > 0) ? ReadU32(pawn + curFormOffB) : 0;
                    uintptr_t simB = (formB && IsLiveObject(formB) && (!carFormCls || IsA(formB, carFormCls)) && carSimOffB > 0)
                        ? ReadU32(formB + carSimOffB) : 0;
                    if (simB && IsLiveObject(simB)) {
                        if (allWOff > 0 && allWMask) allW = (ReadU32(simB + allWOff) & allWMask) ? 1 : 0;
                        if (anyWOff > 0 && anyWMask) anyW = (ReadU32(simB + anyWOff) & anyWMask) ? 1 : 0;
                    }
                    float fwdSpd = 0.0f;
                    if (velOffB > 0) {
                        int vp = (int)ReadU32(pawn + rotOff), vr = (int)ReadU32(pawn + rotOff + 8);
                        Vec3 vFwd = RotatorToMat(vp, vyaw, vr).col(0);
                        float pv[3] = {};
                        if (ReadVec(pawn + velOffB, pv))
                            fwdSpd = pv[0] * vFwd.x + pv[1] * vFwd.y + pv[2] * vFwd.z;
                    }

                    // Probe and cache dynamic chassis UPrimitiveComponent per (pawn, form)
                    if (boostDrivingNow) {
                        if (pawn != s_vehRbPawn || formB != s_vehRbForm || (s_vehRbComp && !IsLiveObject(s_vehRbComp))) {
                            s_vehRbPawn = pawn;
                            s_vehRbForm = formB;
                            s_vehRbComp = 0;
                        }
                        if (!s_vehRbComp) {
                            uintptr_t cands[5] = {
                                (formB && vehRbOff > 0) ? (uintptr_t)ReadU32(formB + vehRbOff) : 0,
                                (simB && simRbOff > 0) ? (uintptr_t)ReadU32(simB + simRbOff) : 0,
                                (colOff > 0) ? (uintptr_t)ReadU32(pawn + colOff) : 0,
                                (formB && formMeshOff > 0) ? (uintptr_t)ReadU32(formB + formMeshOff) : 0,
                                (pawnMeshOff > 0) ? (uintptr_t)ReadU32(pawn + pawnMeshOff) : 0
                            };
                            for (int ci = 0; ci < 5; ++ci) {
                                uintptr_t c = cands[ci];
                                if (c && IsLiveObject(c) && EngineRBIsDynamic(c)) {
                                    s_vehRbComp = c;
                                    char cName[96] = "?", clsName[64] = "?";
                                    ObjName(c, cName, sizeof cName);
                                    uintptr_t cCls = ObjClass(c);
                                    if (cCls) ObjName(cCls, clsName, sizeof clsName);
                                    float v0[3] = {}, w0[3] = {};
                                    EngineRBGetVelocities(c, v0, w0);
                                    Log("camera: boost RB found [%d] %s (%s) v=(%.0f,%.0f,%.0f) w=(%.2f,%.2f,%.2f)",
                                        ci, cName, clsName, v0[0], v0[1], v0[2], w0[0], w0[1], w0[2]);
                                    break;
                                }
                            }
                        }
                    }

                    // Critically-damped target yaw-rate controller with natural car steering inertia
                    const float kDeadRad = 0.8f * 0.0174533f;
                    const float kMaxRate = 2.00f; // rad/s (~115 deg/s)
                    const float kP = 3.0f;
                    float spdScale = 1.0f;
                    if (boostDrivingNow) {
                        spdScale = (fwdSpd < -80.0f) ? 0.0f : fminf(fmaxf((fwdSpd - 40.0f) / 360.0f, 0.25f), 1.0f);
                    }
                    float rawCmd = 0.0f;
                    float absErr = fabsf(rawErr);
                    if (absErr > kDeadRad) {
                        float eff = absErr - kDeadRad;
                        rawCmd = (rawErr > 0.0f ? 1.0f : -1.0f) * fminf(eff * kP, kMaxRate) * gain * spdScale;
                    }
                    float smDt = fminf(fmaxf(rdt, 0.004f), 0.1f);
                    cmdRate += (rawCmd - cmdRate) * (1.0f - expf(-smDt / 0.085f));

                    // Drive native sThumbRX (preserves visual wheel turn, chassis lean, tire FX/audio)
                    float normCmd = fminf(fmaxf(cmdRate / kMaxRate, -1.0f), 1.0f);
                    float stick = 0.0f;
                    float aw = fabsf(normCmd);
                    if (aw > 0.004f) {
                        float t0 = fminf(aw / 0.06f, 1.0f);
                        float ramp = t0 * t0 * (3.0f - 2.0f * t0);
                        float outMag = 0.25f * ramp + 0.75f * sqrtf(aw);
                        stick = (normCmd > 0.0f ? 1.0f : -1.0f) * fminf(outMag, 1.0f);
                    }
                    if (boostDrivingNow && fwdSpd < -80.0f) {
                        stick = 0.0f;
                    }
                    g_vehicleSteer = stick;

                    // Active Havok Yaw-Rate & Lateral-Traction ESP (eliminates bump spinouts while keeping native suspension/jumps)
                    float logWzDeg = 0.0f, logVLat = 0.0f;
                    int rbActive = 0;
                    if (boostDrivingNow && !EngineIsNetworkClient(pawn) && s_vehRbComp && fwdSpd > 60.0f) {
                        float rbVelUU[3] = {}, rbAngVel[3] = {};
                        if (EngineRBGetVelocities(s_vehRbComp, rbVelUU, rbAngVel)) {
                            rbActive = 1;
                            float targetWz = anyW ? cmdRate : (cmdRate * 0.55f);
                            float tauEsp = anyW ? 0.028f : 0.065f;
                            float alphaW = 1.0f - expf(-smDt / tauEsp);
                            rbAngVel[2] += (targetWz - rbAngVel[2]) * alphaW;
                            EngineRBSetAngularVelocity(s_vehRbComp, rbAngVel);
                            logWzDeg = rbAngVel[2] * 57.29578f;

                            float fx = cosf(vyawRad), fy = sinf(vyawRad);
                            float rx = -fy, ry = fx;
                            float vLong = rbVelUU[0] * fx + rbVelUU[1] * fy;
                            float vLat = rbVelUU[0] * rx + rbVelUU[1] * ry;
                            logVLat = vLat;
                            if (anyW && fwdSpd > 200.0f && vLong > 150.0f && fabsf(vLat) > 20.0f) {
                                float hSpd = sqrtf(vLong * vLong + vLat * vLat);
                                float newLat = vLat * expf(-smDt / 0.09f);
                                float newLong = sqrtf(fmaxf(hSpd * hSpd - newLat * newLat, 0.0f));
                                rbVelUU[0] = fx * newLong + rx * newLat;
                                rbVelUU[1] = fy * newLong + ry * newLat;
                                EngineRBSetLinearVelocity(s_vehRbComp, rbVelUU);
                                logVLat = newLat;
                            }
                        }
                    }

                    static DWORD told = 0;
                    if (boostDrivingNow && GetTickCount() - told > 400u) {
                        told = GetTickCount();
                        Log("camera: boost - arrow %.0f veh %.0f turn %.0f cmd %.0f wz %.0f deg/s: raw %.0f steer %.2f (w=%d/%d vFwd=%.0f vLat=%.0f rb=%d)",
                            arrowYawRad * 57.29578f, vyawRad * 57.29578f,
                            rate * 57.29578f, cmdRate * 57.29578f, logWzDeg, rawErr * 57.29578f, (float)g_vehicleSteer,
                            allW, anyW, fwdSpd, logVLat, rbActive);
                    }
                }
            } else g_vehicleSteer = fminf(fmaxf(err * kUURotToRad / (25.0f * 0.0174533f), -1.0f), 1.0f);
            g_vehicleTick = GetTickCount();
        }
    } else if (a.valid) {
        TPOV aim = *pov;
        int roll;
        Mat3 aimMat = Mul(body, XrRotToUE(QuatToMat(a.qx, a.qy, a.qz, a.qw)));
        if (g_wallAimDeflected && !WeaponsMountedTurret(pawn)) aimMat = Mul(g_wallDeflectDelta, aimMat);
        MatToRotator(aimMat, aim.pitch, aim.yaw, roll);
        const int aimMoveYaw = horizonStableYaw(aimMat, aim.yaw);
        aim.roll = roll;
        Vec3 h = CSub(XrToUE({ a.px, a.py, a.pz }), headMid);
        Vec3 hw = CAdd(headWorldOff, Mul(body, Vec3{ h.x * kWorldScale, h.y * kWorldScale, h.z * kWorldScale }));
        aim.x = base.x + hw.x + g_wallPush[1].x + g_selfCol.off[1].x;
        aim.y = base.y + hw.y + g_wallPush[1].y + g_selfCol.off[1].y;
        aim.z = base.z + hw.z + g_wallPush[1].z + g_selfCol.off[1].z;
        // Mounted weapons retain their native barrel origin in the view/trace hooks.
        const bool onTurretAim = WeaponsMountedTurret(pawn);
        if (!onTurretAim && WeaponsRobotForm()) {
            float relH[3] = {}, muzW[3] = {};
            bool haveLiveMuz = false;
            if (BodyWeaponMuzzleInHand(relH)) {
                // Single source of truth: eye.shot.p is at physical grip (0x muzzle offset in ShotPose),
                // so add validated muzzle-in-hand offset ONCE here (clamped to realistic 8..72 cm ahead of grip).
                const float minF = 0.08f * kWorldScale;
                const float maxF = 0.72f * kWorldScale;
                if (relH[0] < minF) relH[0] = minF;
                else if (relH[0] > maxF) relH[0] = maxF;
                Vec3 mw = CAdd({ aim.x, aim.y, aim.z }, Mul(aimMat, Vec3{ relH[0], relH[1], relH[2] }));
                muzW[0] = mw.x; muzW[1] = mw.y; muzW[2] = mw.z;
                Vec3 mf = aimMat.col(0), mr = aimMat.col(1), mu = aimMat.col(2);
                float axes[9] = { mf.x, mf.y, mf.z, mr.x, mr.y, mr.z, mu.x, mu.y, mu.z };
                BodySetPredictedMuzzleWorld(muzW, axes);
                haveLiveMuz = true;
            } else {
                haveLiveMuz = BodyWeaponMuzzleWorld(muzW);
            }
            if (haveLiveMuz) {
                float mdx = muzW[0] - aim.x, mdy = muzW[1] - aim.y, mdz = muzW[2] - aim.z;
                if (mdx * mdx + mdy * mdy + mdz * mdz < (1.0f * kWorldScale) * (1.0f * kWorldScale)) {
                    aim.x = muzW[0]; aim.y = muzW[1]; aim.z = muzW[2];
                }
            }
        }
        if (eye.eye == 0 && !onTurretAim) {
            Vec3 origin = {aim.x, aim.y, aim.z}, direction = RotatorToMat(aim.pitch, aim.yaw, 0).col(0);
            UpdateAimHit(pawn, origin, direction);
            SetReticlePoint(origin, direction);
        }
        // running / dashing: UE3's dash/dodge reads GetPlayerViewPoint, PC.Rotation, AND Pawn.Rotation, so align all
        // three to the actual VR movement heading (headMoveYaw for MoveByHead=1, aimMoveYaw for MoveByHead=0) during
        // the strictly-bounded 360 ms dash impulse window (even while firing or walking with pawnYaw != headYaw), and
        // zero g_moveYawDelta so MoveByHead=0 never double-rotates or turns forward stick into a sideways dodge.
        const DWORD nowDash = GetTickCount();
        const DWORD dashBtnT = g_dashBtnAt.load(std::memory_order_relaxed);
        const bool dashBtn = dashBtnT && (nowDash - dashBtnT < 320u);
        const bool vrSprint = VRSprinting();
        const bool sprint = (vrSprint || dashBtn) && !onTurretAim && WeaponsRobotForm() && !vehicle && !scene;
        static bool sprintWas = false;
        static bool vrSprintWas = false;
        static uint32_t seenDashGen = 0;
        static DWORD sprintStartAt = 0;
        const uint32_t curDashGen = g_dashEdgeGen.load(std::memory_order_relaxed);
        const bool freshDashEdge = (curDashGen != seenDashGen) || (vrSprint && !vrSprintWas);
        seenDashGen = curDashGen;
        vrSprintWas = vrSprint;
        if (sprint && freshDashEdge) {
            sprintStartAt = nowDash ? nowDash : 1;
        }
        XINPUT_GAMEPAD pad = {};
        const bool firing = VRGetPad(pad) && pad.bRightTrigger > 20;
        const int dashYaw = g_cfg.moveByHead ? headMoveYaw : aimMoveYaw;
        if (sprint != sprintWas) {
            sprintWas = sprint;
            if (sprint) {
                if (!sprintStartAt) sprintStartAt = nowDash ? nowDash : 1;
                Log("camera: run / dash - along %s (head=%.0f aim=%.0f pawn=%.0f dash=%.0f firing=%d moveByHead=%d delta=%.1f)",
                    g_cfg.moveByHead ? "head" : "aim",
                    (short)(uint16_t)headMoveYaw * kUURotToRad * 57.2958f,
                    (short)(uint16_t)aimMoveYaw * kUURotToRad * 57.2958f,
                    (short)(uint16_t)pawnYaw * kUURotToRad * 57.2958f,
                    (short)(uint16_t)dashYaw * kUURotToRad * 57.2958f,
                    firing ? 1 : 0, g_cfg.moveByHead,
                    (short)(uint16_t)((aimMoveYaw - headMoveYaw) & 0xFFFF) * kUURotToRad * 57.2958f);
            } else {
                sprintStartAt = 0;
                Log("camera: run / dash over");
            }
        }
        const bool dashImpulse = sprint && sprintStartAt && (nowDash - sprintStartAt < 360u);
        if (dashImpulse) {
            aim.yaw = dashYaw;
            g_dashMoveYaw.store(dashYaw & 0xFFFF, std::memory_order_relaxed);
            g_dashMoveYawActive.store(true, std::memory_order_relaxed);
            if (rotOff > 0 && pawn && IsLiveObject(pawn)) {
                int yw = dashYaw & 0xFFFF;
                SIZE_T written = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + rotOff + 4), &yw, 4, &written);
            }
        } else {
            if (sprint && !firing) aim.yaw = dashYaw;
            g_dashMoveYawActive.store(false, std::memory_order_relaxed);
        }
        g_aimPov = aim;
        g_aimPC = pc;
        g_aimValid = true;
        g_shotAimTick = GetTickCount();
        // On a mounted turret (TnMountableTurretBase) the game turns the turret with its look input, not with the aim:
        // the look stick is fed from the difference between the controller's aim and where the turret points, so the
        // turret follows the controller (its YawRange / PitchRange still limit it). vr.cpp adds it to the pad.
        int tp = 0, ty = 0;
        if (WeaponsTurretAim(pawn, tp, ty) && !WeaponsTurretEntering(pawn) && (!g_turGlide.active || g_turGlide.t >= 0.85f)) {
            // [VR] TurretGrips: vr.cpp's handles turn with the turret (its yaw from the body, its pitch); held, they give
            // the aim in place of the controller's
            VRSetTurret(true, -remainderf((ty - (int)g_bodyYaw) * kUURotToRad, 6.2831853f), (short)(uint16_t)(tp & 0xFFFF) * kUURotToRad, tp, ty);
            int gp, gy;
            const bool turretGripped = VRTurretGripAim(gp, gy);
            if (turretGripped) {
                aim.pitch = gp & 0xFFFF;
                aim.yaw = gy & 0xFFFF;
            } else if (g_cfg.turretGrips) {
                // Neither handle gripped: turret stays strictly parked where its barrels currently point (ZERO drift!)
                aim.pitch = tp;
                aim.yaw = ty;
            }
            float ey = (short)(uint16_t)((aim.yaw - ty) & 0xFFFF) * kUURotToRad;     // + = the aim is to the right (UE3 +yaw = right)
            float ep = (short)(uint16_t)((aim.pitch - tp) & 0xFFFF) * kUURotToRad;
            if (g_cfg.turretGrips && !turretGripped) {
                g_turretStickX = 0.0f;
                g_turretStickY = 0.0f;
            } else {
                // Tiny 0.4 deg angular deadzone prevents servo jitter once handles settle on target
                if (fabsf(ey) < 0.007f) ey = 0.0f;
                if (fabsf(ep) < 0.007f) ep = 0.0f;
                g_turretStickX = fminf(fmaxf(ey / 0.35f, -1.0f), 1.0f);
                g_turretStickY = fminf(fmaxf(ep / 0.35f, -1.0f), 1.0f);
            }
            static DWORD told;
            if (GetTickCount() - told > 3000) {
                told = GetTickCount();
                Log("camera: turret aim %.1f %.1f deg off -> look stick %.2f %.2f (aim %d/%d, turret %d/%d)", ey * 57.29578f,
                    ep * 57.29578f, g_turretStickX, g_turretStickY, aim.pitch, aim.yaw, tp, ty);
            }
            // The shots go where the barrels point, not where the controller does: the turret only turns so far (the
            // ion turret: 90 degrees to each side, 20 down), but the game fires at the aim's target - a controller
            // aimed past the turret's reach (or just resting, pointed at the floor) sent the shots sideways or back
            // out of the barrels, through the turret itself. The turret follows the game's aim (given its own
            // direction as the aim, it stood still), so the aim leads the turret by at most 3 degrees towards the
            // controller: within its reach the turret comes round to the controller, at its stops the aim stays on
            // the barrels.
            const int lead = 546;   // 3 degrees
            int dy = (short)(uint16_t)((aim.yaw - ty) & 0xFFFF), dp = (short)(uint16_t)((aim.pitch - tp) & 0xFFFF);
            g_aimPov.yaw = ty + (dy > lead ? lead : dy < -lead ? -lead : dy);
            g_aimPov.pitch = tp + (dp > lead ? lead : dp < -lead ? -lead : dp);
            // [VR] and the shots leave the barrels (user, 2026-11-15: "from the barrel, where the barrel points"): the
            // aim starts at the muzzle, a step out along the barrels - not at the hand (a hand below the barrels sent
            // the game's aim trace into the turret, and the shots at that hit, into the turret), nor at the eyes (the
            // shots went where the head looked). HookSetFromPOV gives it to the PC, the targeting view point too.
            Vec3 bd = RotatorToMat(g_aimPov.pitch, g_aimPov.yaw, 0).col(0);
            float eyeP[3] = { g_headPov.x, g_headPov.y, g_headPov.z + 30.0f };
            float mz[3];
            bool muzzle = WeaponsTurretMuzzle(pawn, mz);
            float mzFwd = muzzle ? ((mz[0] - eyeP[0]) * bd.x + (mz[1] - eyeP[1]) * bd.y + (mz[2] - eyeP[2]) * bd.z) : 0.0f;
            // Guard against low/base turret sockets (e.g. AP_TurretNoBase_SKEL on Swindle's ship where muzzle was
            // below the eyes), while preserving the sockets' forward distance along the barrels so g_aimPov never
            // starts behind the rocket pods inside the turret's collision box.
            if (muzzle && mz[2] < g_headPov.z - 120.0f) {
                float fwd = fmaxf(mzFwd, 0.0f);
                mz[0] = eyeP[0] + bd.x * fwd;
                mz[1] = eyeP[1] + bd.y * fwd;
                mz[2] = eyeP[2] + bd.z * fwd;
            } else if (!muzzle) {
                mz[0] = eyeP[0]; mz[1] = eyeP[1]; mz[2] = eyeP[2];
            }
            float out = fmaxf(2.2f * kWorldScale, 4.0f * kWorldScale - fmaxf(mzFwd, 0.0f));
            g_aimPov.x = mz[0] + bd.x * out; g_aimPov.y = mz[1] + bd.y * out; g_aimPov.z = mz[2] + bd.z * out;
            // Step g_aimPov past any turret actor collision (0x228bfu weapon trace flags) or deck wall along the barrels.
            float aimP[3] = { g_aimPov.x, g_aimPov.y, g_aimPov.z };
            float wt = 0.0f;
            if (WorldWallHit(pawn, eyeP, aimP, &wt)) {
                float farOut = 4.5f * kWorldScale;
                g_aimPov.x = eyeP[0] + bd.x * farOut; g_aimPov.y = eyeP[1] + bd.y * farOut; g_aimPov.z = eyeP[2] + bd.z * farOut;
            }
            for (int step = 0; step < 4; ++step) {
                float startP[3] = { g_aimPov.x, g_aimPov.y, g_aimPov.z };
                float farP[3] = { startP[0] + bd.x * 2500.0f, startP[1] + bd.y * 2500.0f, startP[2] + bd.z * 2500.0f };
                float hitPt[3] = {};
                uintptr_t hitActor = 0;
                if (WorldLineHit(pawn, startP, farP, hitPt, &hitActor, 0x228bfu)) {
                    float hd = sqrtf((hitPt[0] - startP[0]) * (hitPt[0] - startP[0]) +
                                     (hitPt[1] - startP[1]) * (hitPt[1] - startP[1]) +
                                     (hitPt[2] - startP[2]) * (hitPt[2] - startP[2]));
                    if (WeaponsIsTurretPart(pawn, hitActor) || hd < 160.0f) {
                        g_aimPov.x = hitPt[0] + bd.x * 160.0f;
                        g_aimPov.y = hitPt[1] + bd.y * 160.0f;
                        g_aimPov.z = hitPt[2] + bd.z * 160.0f;
                        continue;
                    }
                }
                break;
            }
            static DWORD mtold;
            if (eye.eye == 0 && GetTickCount() - mtold > 3000) {
                mtold = GetTickCount();
                Log("camera: turret shots from %s %.0f %.0f %.0f (the hand %.0f %.0f %.0f, the eyes %.0f %.0f %.0f), along %d/%d",
                    muzzle ? "the muzzle" : "ahead of the eyes (no muzzle found)", g_aimPov.x, g_aimPov.y, g_aimPov.z,
                    aim.x, aim.y, aim.z, g_headPov.x, g_headPov.y, g_headPov.z, g_aimPov.pitch, g_aimPov.yaw);
            }
        } else {
            g_turretStickX = g_turretStickY = 0.0f;
            VRSetTurret(false, 0.0f, 0.0f, 0, 0);
        }
        // on a turret the trace and the reticle follow where the shots go (the barrels' line), not the controller
        if (onTurretAim && eye.eye == 0) {
            Vec3 so = { g_aimPov.x, g_aimPov.y, g_aimPov.z }, sd = RotatorToMat(g_aimPov.pitch, g_aimPov.yaw, 0).col(0);
            UpdateAimHit(pawn, so, sd);
            SetReticlePoint(so, sd);
        }
        // Eliminate native TFOC 0.5x FineAim/ADS ground-speed slowdown directly on TnFineAimManager even if PhysLocomotion=0!
        if (!vehicle && !scene && !WeaponsMountedTurret(pawn) && pc && IsLiveObject(pc)) {
            static int oPcFam1 = -2, oFamMult1 = -1;
            if (oPcFam1 == -2) {
                oPcFam1   = PropOffset("TransGame.TnPlayerController._FineAimManager");
                oFamMult1 = PropOffset("TransGame.TnFineAimManager._GroundSpeedMultiplier");
            }
            uintptr_t fam = (oPcFam1 > 0) ? ReadU32(pc + oPcFam1) : 0;
            if (fam && IsLiveObject(fam) && oFamMult1 > 0) {
                uint32_t mb = ReadU32(fam + oFamMult1);
                float curM = 1.0f;
                memcpy(&curM, &mb, 4);
                if (fabsf(curM - 1.0f) > 0.01f) {
                    float one = 1.0f;
                    WriteProcessMemory(GetCurrentProcess(), (LPVOID)(fam + oFamMult1), &one, 4, nullptr);
                }
            }
        }
        // the game moves the pawn relative to the view (the head; MockXR: head -49, aim -49 -> walked at -49; head 31,
        // aim -9 -> at 31): MoveByHead=1 needs nothing, MoveByHead=0 turns the stick by (aim - head) yaw.
        // During a dash impulse, PC.Rotation & g_aimPov are aligned directly to dashYaw, so keep stick unrotated!
        g_moveYawDelta = (g_cfg.moveByHead || grapple || g_dashMoveYawActive.load(std::memory_order_relaxed))
            ? 0.0f
            : (short)(uint16_t)((aimMoveYaw - headMoveYaw) & 0xFFFF) * kUURotToRad;
    } else {
        g_dashMoveYawActive.store(false, std::memory_order_relaxed);
        g_moveYawDelta = 0.0f;
    }
    if (eye.eye == 0 && g_aimValid && WeaponsRobotForm() && !vehicle && !scene && !glideOutside && !WeaponsMountedTurret(pawn))
        UpdatePlayerProjectileRoll(pawn);
    if (eye.eye == 0 && g_dbgStallMs > 0) {   // debug `stall <ms>`
        LONG ms = InterlockedExchange(&g_dbgStallMs, 0);
        if (ms > 0 && ms < 5000) Sleep((DWORD)ms);
    }
    if (eye.eye == 0 && g_frameLogUntil && GetTickCount() < g_frameLogUntil) {   // debug `framelog <s>`: every frame
        static LARGE_INTEGER f, last;
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        if (!f.QuadPart) QueryPerformanceFrequency(&f);
        double ms = last.QuadPart ? (t.QuadPart - last.QuadPart) * 1000.0 / f.QuadPart : 0.0;
        last = t;
        Log("framelog: %.2f ms pawn %.1f %.1f %.1f view %.1f %.1f %.1f yaw %d", ms, loc[0], loc[1], loc[2], pov->x, pov->y,
            pov->z, pov->yaw & 0xFFFF);
    }
    if (eye.eye == 0 && g_posLogUntil && GetTickCount() < g_posLogUntil) {
        static DWORD at;
        if (GetTickCount() - at > 300) {
            at = GetTickCount();
            Log("poslog: pawn %.0f %.0f %.0f body %.0f head %.0f aim %.0f stick turn %.0f (deg)", loc[0], loc[1], loc[2],
                g_bodyYaw * kUURotToRad * 57.2958f, (short)(uint16_t)pov->yaw * kUURotToRad * 57.2958f,
                (short)(uint16_t)g_aimPov.yaw * kUURotToRad * 57.2958f, g_moveYawDelta * 57.2958f);
        }
    }
    static bool logged;
    if (!logged) {
        logged = true;
        Log("camera: first person (pawn %08X at %.0f %.0f %.0f, eyes %.0f up %.0f forward, aim %s)", (unsigned)pawn,
            loc[0], loc[1], loc[2], g_eyeUp, g_eyeForward, a.valid ? "right controller" : "none");
    }
    if (g_dbgVrik3P > 0 && !scene) {
        // Stage 7.1: External 3rd-person VRIK inspection camera (1 = 3/4 rear-right, 2 = 3/4 front-left, 3 = 3/4 front-left PURE VANILLA non-VR)
        const float dist = BodyIsBruticus() ? 1550.0f : (BodyIsGrimlock() || trex) ? 880.0f : 520.0f;
        const bool frontCam = (g_dbgVrik3P == 2 || g_dbgVrik3P == 3);
        const float sideOff = (frontCam ? -0.45f : 0.42f) * dist;
        const float upOff = 0.22f * dist;
        const float fwdSign = (frontCam ? 1.0f : -1.0f);
        Vec3 fwd = body.col(0), rgt = body.col(1);
        Vec3 target = { loc[0], loc[1], loc[2] + effEyeUp * 0.40f };
        pov->x = target.x + fwd.x * (fwdSign * dist) + rgt.x * sideOff;
        pov->y = target.y + fwd.y * (fwdSign * dist) + rgt.y * sideOff;
        pov->z = target.z + upOff;
        Vec3 look = CSub(target, Vec3{ pov->x, pov->y, pov->z });
        pov->pitch = (int)(atan2f(look.z, sqrtf(look.x * look.x + look.y * look.y)) / kUURotToRad) & 0xFFFF;
        pov->yaw = (int)(atan2f(look.y, look.x) / kUURotToRad) & 0xFFFF;
        pov->roll = 0;
    }
    return true;
}

static void UpdateNearClip();
static long g_fillsInDraw[3];          // debug: camera updates outside a pair's drawing / in the left / in the right one
static int g_drawingEye = -1;

// Slow mod steps on the game thread (a step over 30 ms is logged by name, at most every 2 s): to find hitches.
// Also feeds the lightweight QPC profiler when active (0 cost when off).
static LARGE_INTEGER g_stepFreq;
static void StepTimed(const char* name, LARGE_INTEGER& from, PerfPhase phase = kPerfCount)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    if (!g_stepFreq.QuadPart) QueryPerformanceFrequency(&g_stepFreq);
    double ms = (t.QuadPart - from.QuadPart) * 1000.0 / g_stepFreq.QuadPart;
    from = t;
    if (g_perfActive && phase < kPerfCount) PerfAddUs(phase, ms * 1000.0);
    static DWORD logAt;
    if (ms > 30.0 && GetTickCount() - logAt > 2000) { logAt = GetTickCount(); Log("frame: slow mod step %s %.0f ms", name, ms); }
}

// The scene skip (vr.cpp: B / Y held in cinematic mode). The game's B is SkipMatinee, which skips only the playing
// scenes (SeqAct_Interp) marked bIsSkippable - none of chapter II's is, and even marked ones were not skipped by it.
// [Input] ForceSkipScenes=1 (here, on the game thread) jumps the playing scenes to their end instead; 0 leaves the
// skip to the game's B (vr.cpp sends it).
static volatile LONG g_sceneSkipAsk;
void CameraAskSceneSkip() { InterlockedExchange(&g_sceneSkipAsk, 1); }
static bool SafeWriteFloat(uintptr_t addr, float v)
{
    __try {
        *(volatile float*)addr = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void SceneSkipStep()
{
    if (!InterlockedExchange(&g_sceneSkipAsk, 0)) return;
    if (!g_cfg.forceSkipScenes) return;
    if (CameraCutsceneSkipBlocked()) { Log("camera: scene skip blocked (L05_Soundwave_VIG_m intro)"); return; }
    if (!CameraCinematic() && !CameraInCutscene()) return;
    static DWORD s_lastSkipAt = 0;
    DWORD now = GetTickCount();
    if (s_lastSkipAt && now - s_lastSkipAt < 1200) {
        Log("camera: scene skip throttled (%.2f s since previous skip)", (now - s_lastSkipAt) * 0.001f);
        return;
    }
    static uintptr_t cls;
    static int playOff = -1, skipOff = -1, loopOff = -1, posOff = -1, dataOff = -1, lenOff = -1;
    static uint32_t playMask, skipMask, loopMask;
    if (!cls) {
        cls = FindObject("SeqAct_Interp", FindObject("Class"));
        playOff = PropOffset("Engine.SeqAct_Interp.bIsPlaying", &playMask);
        skipOff = PropOffset("Engine.SeqAct_Interp.bIsSkippable", &skipMask);
        loopOff = PropOffset("Engine.SeqAct_Interp.bLooping", &loopMask);
        posOff = PropOffset("Engine.SeqAct_Interp.Position");
        dataOff = PropOffset("Engine.SeqAct_Interp.InterpData");
        lenOff = PropOffset("Engine.InterpData.InterpLength");
        Log("camera: SeqAct_Interp play +%X skip +%X loop +%X pos +%X data +%X, InterpLength +%X", playOff, skipOff,
            loopOff, posOff, dataOff, lenOff);
    }
    float since = (now - g_cineOnTick) / 1000.0f;   // the cinematic's age
    if (!cls || playOff < 0 || skipOff < 0) { Log("camera: no SeqAct_Interp fields - the scene skip is the game's own only"); return; }
    int playing = 0, jumped = 0;
    char name[128];
    static std::unordered_map<uintptr_t, bool> interpClass;   // (IsA scans the objects: once per class)
    static uintptr_t s_interpCidCls[0x2000] = {};
    static int8_t s_interpByCid[0x2000] = {};
    const uint32_t totalObjs = ObjCount();
    uintptr_t objs[256];
    uint16_t cids[256];
    for (uint32_t baseIdx = 0; baseIdx < totalObjs; baseIdx += 256) {
        uint32_t take = std::min<uint32_t>(256, totalObjs - baseIdx);
        uint32_t got = ObjRun(baseIdx, take, objs, cids);
        for (uint32_t k = 0; k < got; ++k) {
            uintptr_t o = objs[k];
            if (!o) continue;
            const uint16_t cid = cids[k];
            uintptr_t c = (cid < 0x2000) ? ClassByIdFast(cid) : 0;
            bool is = false;
            if (cid < 0x2000 && c && s_interpCidCls[cid] == c) {
                if (s_interpByCid[cid] == 0) continue;
                is = true;
            } else {
                if (!IsLiveObject(o)) continue;
                if (!c) c = ObjClass(o);
                if (!c) continue;
                auto it = interpClass.find(c);
                if (it != interpClass.end()) is = it->second;
                else {
                    char cn[128] = "";
                    is = c == cls || (ObjName(c, cn, sizeof cn) && strstr(cn, "SeqAct_Interp") && IsA(o, cls));
                    interpClass[c] = is;
                }
                if (cid < 0x2000) {
                    s_interpCidCls[cid] = c;
                    s_interpByCid[cid] = is ? 1 : 0;
                }
                if (!is) continue;
            }
            if (!IsLiveObject(o) || !(ReadU32(o + playOff) & playMask)) continue;
            playing++;
        bool was = (ReadU32(o + skipOff) & skipMask) != 0;
        ObjName(o, name, sizeof name);
        // the jump: a playing scene that does not loop (a looping one is the level's ambience) goes to just before its
        // end - its next step ends it as if played out (the event keys between still fire, the Completed output too).
        // (Not by age: the level's first cinematic plays from the load, long before cinematic mode is seen.)
        bool okPos = false;
        float curPos = -1.0f;
        if (posOff >= 0) {
            uint32_t pb = ReadU32(o + posOff, &okPos);
            if (okPos) memcpy(&curPos, &pb, 4);
        }
        uintptr_t data = dataOff >= 0 ? ReadU32(o + dataOff) : 0;
        float len = 0.0f;
        if (data && IsLiveObject(data) && lenOff >= 0) {
            bool okLen = false;
            uint32_t lb = ReadU32(data + lenOff, &okLen);
            if (okLen) memcpy(&len, &lb, 4);
        }
        bool loop = loopOff >= 0 && (ReadU32(o + loopOff) & loopMask);
        bool jump = okPos && isfinite(curPos) && isfinite(len) && len > 0.5f && len < 7200.0f && !loop && curPos < len - 0.1f;
        Log("camera: scene skip - %s playing at %.2f of %.2f s%s%s%s", name, okPos ? curPos : -1.0f, len, loop ? " looping" : "",
            was ? " (skippable)" : "", jump ? ", jumped to its end" : "");
        if (jump && SafeWriteFloat(o + posOff, len - 0.02f)) jumped++;
        }
    }
    if (jumped > 0) s_lastSkipAt = now;
    Log("camera: scene skip - %d scenes playing, %d jumped (cinematic %.1f s old)", playing, jumped, since);
}

static uintptr_t g_pairMotionPawn;
static Vec3 g_pairMotionLocation;

// ---- Player health & damage feedback (eye-level red vignette + controller hit haptics) ----
static std::atomic<float> g_healthFrac{ 1.0f };
static std::atomic<DWORD> g_lastDamageTick{ 0 };
static std::atomic<float> g_lastDamageFrac{ 0.0f };
float CameraHealthFraction() { return g_healthFrac.load(); }
DWORD CameraLastDamageTick() { return g_lastDamageTick.load(); }
float CameraLastDamageFrac() { return g_lastDamageFrac.load(); }

static void UpdateHealth(uintptr_t pawn)
{
    static uintptr_t lastPawn;
    static float prevHealth = -1.0f;
    static float prevShield = -1.0f;
    static bool lowWas;
    if (!pawn) {
        g_healthFrac = 1.0f;
        lastPawn = 0; prevHealth = -1.0f; prevShield = -1.0f; lowWas = false;
        return;
    }
    static int healthOff = -2, maxHealthOff = -2, shCompOff = -2, curShOff = -2, hbOff = -2, hbShOff = -2;
    if (healthOff == -2) {
        healthOff = PropOffset("Engine.Pawn.health");
        maxHealthOff = PropOffset("Engine.Pawn.HealthMax");
        shCompOff = PropOffset("TransGame.TnPlayerPawn._ShieldHealth");
        curShOff = PropOffset("TransGame.TnShieldHealth.CurrentShieldHealth");
        hbOff = PropOffset("TransGame.TnShieldHealth.HealthBlueprint");
        hbShOff = PropOffset("TransGame.TnHealthBlueprint.ShieldHealth");
    }
    if (healthOff <= 0) return;
    bool ok = false;
    uint32_t hb = ReadU32(pawn + healthOff, &ok);
    if (!ok) return;
    float h = 0.0f;
    memcpy(&h, &hb, 4);
    if (!isfinite(h)) return;
    float maxH = 200.0f;
    if (maxHealthOff > 0) {
        uint32_t mb = ReadU32(pawn + maxHealthOff, &ok);
        if (ok) {
            float m = 0.0f;
            memcpy(&m, &mb, 4);
            if (isfinite(m) && m >= 50.0f && m <= 10000.0f) maxH = m;
        }
    }
    if (h > maxH && h <= 10000.0f) maxH = h;
    float sh = -1.0f, maxSh = 100.0f;
    if (shCompOff > 0 && curShOff > 0) {
        uintptr_t sc = ReadU32(pawn + shCompOff);
        if (sc && IsLiveObject(sc)) {
            bool sok = false;
            uint32_t sw = ReadU32(sc + curShOff, &sok);
            float sv = 0.0f;
            if (sok) memcpy(&sv, &sw, 4);
            if (sok && isfinite(sv)) sh = fmaxf(0.0f, sv);
            if (hbOff > 0 && hbShOff > 0) {
                uintptr_t bp = ReadU32(sc + hbOff);
                if (bp && IsLiveObject(bp)) {
                    uint32_t smw = ReadU32(bp + hbShOff, &sok);
                    float sm = 0.0f;
                    if (sok) memcpy(&sm, &smw, 4);
                    if (sok && isfinite(sm) && sm >= 20.0f && sm <= 10000.0f) maxSh = sm;
                }
            }
            if (sh > maxSh && sh <= 10000.0f) maxSh = sh;
        }
    }
    float frac = fminf(fmaxf(h / maxH, 0.0f), 1.0f);
    g_healthFrac = frac;
    bool hpDrop = (pawn == lastPawn && prevHealth > 0.0f && h < prevHealth - 1.0f);
    bool shDrop = (pawn == lastPawn && sh >= 0.0f && prevShield > 0.0f && sh < prevShield - 0.5f);
    if (hpDrop || shDrop) {
        float dh = hpDrop ? (prevHealth - h) / fmaxf(maxH, 1.0f) : 0.0f;
        float ds = shDrop ? (prevShield - sh) / fmaxf(maxSh, 1.0f) : 0.0f;
        float dmgFrac = fminf(fmaxf(dh + ds, 0.1f), 1.0f);
        g_lastDamageTick = GetTickCount();
        g_lastDamageFrac = dmgFrac;
        VRDamageHaptic(dmgFrac);
        static DWORD logAt;
        if (GetTickCount() - logAt > 1500) {
            logAt = GetTickCount();
            Log("camera: damage taken (health %.0f/%.0f, shield %.0f/%.0f)", h, maxH, sh >= 0.0f ? sh : 0.0f, maxSh);
        }
    }
    bool low = frac > 0.0f && frac < 0.40f;
    if (low != lowWas) {
        lowWas = low;
        Log("camera: low-health eye vignette %s (health %.0f / %.0f)", low ? "on" : "off", h, maxH);
    }
    lastPawn = pawn;
    prevHealth = h;
    prevShield = sh;
}

// Tighten the pawn's collision cylinder in robot form AND run Boneworks/Bonelab physical robot locomotion:
//   - Tight horizontal radius (18 / 110 / 220 uu) so you can walk chest-flush against walls & ledges
//   - Telescopic CollisionHeight (top-down ducking under beams on ground + bottom-up leg-tuck in air & climbing)
//   - Physical hand climbing, ledge grabbing & auto-mantling with momentum fling on release
//   - Bonelab progressive sprint (GroundSpeed + velocity assist), character mass/inertia, charge-jump & landing knee-spring
//   - Whole-body hand/weapon wall pushback & physical Havok body-shove on loose map props
// Preserves 100% of native movement abilities (R3 Dash, Double Jump, Hover, Grapple, Dodge, Stampede, Cloak, Transform).
static void SyncRemoteVRClients(uintptr_t localPawn)
{
    if (!localPawn || !g_fp.ready || EngineWorldNetMode(localPawn) != 2) return;
    static int oWi = -2, oPawnList = -2, oNextPawn = -2, oGS = -2, oPhys = -2, oBase = -2, oDel = -2;
    static uint32_t mDel = 0;
    if (oWi == -2) {
        oWi = PropOffset("Engine.Actor.WorldInfo");
        oPawnList = PropOffset("Engine.WorldInfo.PawnList");
        oNextPawn = PropOffset("Engine.Pawn.NextPawn");
        oGS = PropOffset("Engine.Pawn.GroundSpeed");
        oPhys = PropOffset("Engine.Actor.physics");
        oBase = PropOffset("Engine.Actor.Base");
        oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
    }
    if (oWi < 0 || oPawnList < 0 || oNextPawn < 0) return;
    uintptr_t wi = ReadU32(localPawn + oWi);
    if (!wi || !IsLiveObject(wi)) return;

    NetRemotePose rps[16] = {};
    int nRps = NetGetRemotePoses(rps, 16);
    if (nRps <= 0) return;

    struct RemoteTrack { uintptr_t pawn; uint32_t n0, n1; float origGS; bool wasClimb; };
    static RemoteTrack tracks[16] = {};
    const DWORD now = GetTickCount();

    int guard = 0;
    for (uintptr_t p = ReadU32(wi + oPawnList); p && guard < 128; p = ReadU32(p + oNextPawn), ++guard) {
        if (p == localPawn || !IsLiveObject(p)) continue;
        if (oDel >= 0 && mDel && (ReadU32(p + oDel) & mDel)) continue;
        uint32_t hash = EnginePawnPlayerNameHash(p);
        if (!hash) continue;
        const NetRemotePose* match = nullptr;
        for (int i = 0; i < nRps; ++i) {
            if (rps[i].curr.nameHash == hash) { match = &rps[i]; break; }
        }
        if (!match) continue;

        uint32_t n0 = ReadU32(p + 0x04), n1 = ReadU32(p + 0x18);
        RemoteTrack* tr = nullptr;
        for (auto& e : tracks) {
            if (e.pawn == p && e.n0 == n0 && e.n1 == n1) { tr = &e; break; }
        }
        if (!tr) {
            for (auto& e : tracks) { if (!e.pawn) { tr = &e; break; } }
            if (!tr) tr = &tracks[0];
            tr->pawn = p; tr->n0 = n0; tr->n1 = n1;
            tr->origGS = 0.0f;
            if (oGS > 0) {
                bool ok = false;
                uint32_t u = ReadU32(p + oGS, &ok);
                float f = 0.0f;
                if (ok) { memcpy(&f, &u, 4); if (isfinite(f) && f > 100.0f && f < 3000.0f) tr->origGS = f; }
            }
            tr->wasClimb = false;
        }
        const DWORD age = now - match->currTick;
        if (oGS > 0 && tr->origGS > 100.0f && age < 1000u) {
            float wantGS = tr->origGS * 1.42f;
            SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(p + oGS), &wantGS, 4, &w);
        }
        const bool climbing = ((match->curr.flags & kVrPoseClimbing) != 0) && age < 350u;
        if (climbing) {
            if (oPhys > 0) {
                uint8_t fl = 4; SIZE_T w = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(p + oPhys), &fl, 1, &w);
            }
            if (oBase > 0) {
                uint32_t zb = 0; SIZE_T w = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(p + oBase), &zb, 4, &w);
            }
            float curLoc[3] = {};
            if (ReadVec(p + g_fp.location, curLoc)) {
                float dx = match->curr.pawnLoc[0] - curLoc[0];
                float dy = match->curr.pawnLoc[1] - curLoc[1];
                float dz = match->curr.pawnLoc[2] - curLoc[2];
                float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 > 64.0f && d2 < 450.0f * 450.0f) {
                    ActorMoveChecked(p, match->curr.pawnLoc);
                }
            }
            tr->wasClimb = true;
        } else if (tr->wasClimb) {
            if (oPhys > 0) {
                uint8_t fl = 2; SIZE_T w = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(p + oPhys), &fl, 1, &w);
            }
            tr->wasClimb = false;
        }
    }
}

namespace {
struct RemoteCylOffsets {
    bool init = false;
    int colComp = -1, cylComp = -1, colCtrl = -1, ctrlCyl = -1;
    int rad = -1, h = -1, crouchRad = -1;
    int vel = -1, phys = -1, accel = -1;
    int forceNet = -1, netDirty = -1;
    uint32_t mForceNet = 0, mNetDirty = 0;

    void Ensure() {
        if (init || ObjCount() == 0) return;
        init = true;
        colComp   = PropOffset("Engine.Actor.CollisionComponent");
        cylComp   = PropOffset("Engine.Pawn.CylinderComponent");
        colCtrl   = PropOffset("TransGame.TnPawn._CollisionController");
        ctrlCyl   = PropOffset("TransGame.TnPawnCollisionController._PawnCylinderComponent");
        crouchRad = PropOffset("Engine.Pawn.CrouchRadius");
        rad       = PropOffset("Engine.CylinderComponent.CollisionRadius");
        h         = PropOffset("Engine.CylinderComponent.CollisionHeight");
        vel       = PropOffset("Engine.Actor.Velocity");
        phys      = PropOffset("Engine.Actor.physics");
        accel     = PropOffset("Engine.Actor.Acceleration");
        forceNet  = PropOffset("Engine.Actor.bForceNetUpdate", &mForceNet);
        netDirty  = PropOffset("Engine.Actor.bNetDirty", &mNetDirty);
    }
} g_remCylO;

inline bool SameLiveObjTfoc(uintptr_t obj, uintptr_t cls, uint32_t n0, uint32_t n1)
{
    if (!obj || !cls || !IsLiveObject(obj) || ObjClass(obj) != cls) return false;
    bool ok0 = false, ok1 = false;
    return ReadU32(obj + 0x04, &ok0) == n0 && ok0 && ReadU32(obj + 0x18, &ok1) == n1 && ok1;
}

inline float CylReadF(uintptr_t a, float fallback)
{
    bool ok = false;
    uint32_t u = ReadU32(a, &ok);
    float v = fallback;
    if (ok) memcpy(&v, &u, 4);
    return (ok && isfinite(v)) ? v : fallback;
}

inline void CylWriteF(uintptr_t a, float v)
{
    SIZE_T w = 0; WriteProcessMemory(GetCurrentProcess(), (LPVOID)a, &v, 4, &w);
}

inline void CylWriteVec(uintptr_t a, const Vec3& v)
{
    float f[3] = { v.x, v.y, v.z };
    SIZE_T w = 0; WriteProcessMemory(GetCurrentProcess(), (LPVOID)a, f, 12, &w);
}

inline void SetActorBit(uintptr_t actor, int off, uint32_t mask)
{
    if (!actor || off < 0 || !mask) return;
    bool ok = false;
    uint32_t v = ReadU32(actor + off, &ok);
    if (ok && !(v & mask)) {
        v |= mask;
        SIZE_T w = 0;
        WriteProcessMemory(GetCurrentProcess(), (LPVOID)(actor + off), &v, 4, &w);
    }
}

void ApplyRemoteCylSizeAll(uintptr_t targetPawn, uintptr_t comp, float r, float h)
{
    g_remCylO.Ensure();
    bool didPawn = false;
    if (targetPawn && IsLiveObject(targetPawn) && ObjClass(targetPawn)) {
        didPawn = EngineSetPawnCollisionSize(targetPawn, r, h);
    }
    if (!didPawn && comp && IsLiveObject(comp)) EngineSetCylinderSize(comp, r, h);
    if (targetPawn && IsLiveObject(targetPawn) && ObjClass(targetPawn)) {
        uintptr_t c2 = (g_remCylO.cylComp > 0) ? ReadU32(targetPawn + g_remCylO.cylComp) : 0;
        if (c2 && c2 != comp && IsLiveObject(c2)) EngineSetCylinderSize(c2, r, h);
        if (g_remCylO.colCtrl > 0 && g_remCylO.ctrlCyl > 0) {
            uintptr_t cc = ReadU32(targetPawn + g_remCylO.colCtrl);
            uintptr_t c3 = (cc && IsLiveObject(cc)) ? ReadU32(cc + g_remCylO.ctrlCyl) : 0;
            if (c3 && c3 != comp && c3 != c2 && IsLiveObject(c3)) EngineSetCylinderSize(c3, r, h);
        }
        if (g_remCylO.crouchRad > 0) CylWriteF(targetPawn + g_remCylO.crouchRad, r);
    }
}

struct RemotePawnSync {
    uintptr_t comp = 0, compCls = 0, pawnCls = 0;
    uint32_t compN0 = 0, compN1 = 0, pawnN0 = 0, pawnN1 = 0;
    float savedRadius = 0.0f, savedHeight = 0.0f;
    bool tightApplied = false;
    bool climbApplied = false;
    DWORD lastSeenTick = 0;
};
std::unordered_map<uintptr_t, RemotePawnSync> g_remotePawnSync;

void RestoreRemotePawnSync(uintptr_t remotePawn, RemotePawnSync& st)
{
    if (st.tightApplied && st.savedRadius > 0.0f && SameLiveObjTfoc(remotePawn, st.pawnCls, st.pawnN0, st.pawnN1)) {
        if (SameLiveObjTfoc(st.comp, st.compCls, st.compN0, st.compN1)) {
            ApplyRemoteCylSizeAll(remotePawn, st.comp, st.savedRadius, st.savedHeight > 10.0f ? st.savedHeight : st.savedRadius);
        }
    }
    if (st.climbApplied && g_remCylO.phys > 0 && SameLiveObjTfoc(remotePawn, st.pawnCls, st.pawnN0, st.pawnN1)) {
        uint8_t falling = 2;
        SIZE_T w = 0;
        WriteProcessMemory(GetCurrentProcess(), (LPVOID)(remotePawn + g_remCylO.phys), &falling, 1, &w);
    }
    st.tightApplied = false;
    st.climbApplied = false;
    st.comp = 0;
    st.savedRadius = st.savedHeight = 0.0f;
}
}   // namespace

void CameraSyncRemotePawnState(uintptr_t remotePawn, bool wantTightCol, bool climbing, bool inVehicle, const float remoteLoc[3])
{
    (void)remoteLoc;
    g_remCylO.Ensure();
    if (!g_remCylO.init || !remotePawn || !IsLiveObject(remotePawn)) return;
    if (CameraFirstPersonPawn() == remotePawn || CameraPlayerPawn() == remotePawn) return;
    if (g_remCylO.colComp < 0 || g_remCylO.rad < 0 || g_remCylO.h < 0) return;

    const DWORD now = GetTickCount();
    if (g_remotePawnSync.find(remotePawn) == g_remotePawnSync.end() && g_remotePawnSync.size() >= 32) return;
    RemotePawnSync& st = g_remotePawnSync[remotePawn];
    st.lastSeenTick = now;

    uintptr_t curComp = ReadU32(remotePawn + g_remCylO.colComp);
    if (!curComp && g_remCylO.cylComp > 0) curComp = ReadU32(remotePawn + g_remCylO.cylComp);

    const uint32_t pN0 = ReadU32(remotePawn + 0x04), pN1 = ReadU32(remotePawn + 0x18);
    const uintptr_t pCls = ObjClass(remotePawn);
    if (st.pawnCls && !SameLiveObjTfoc(remotePawn, st.pawnCls, st.pawnN0, st.pawnN1)) {
        st = RemotePawnSync{};
        st.lastSeenTick = now;
    }
    st.pawnCls = pCls;
    st.pawnN0 = pN0;
    st.pawnN1 = pN1;

    // 1) Never shrink remote MP pawns' collision cylinder: keep native MP hitboxes so every weapon hits reliably.
    (void)wantTightCol;
    if (st.tightApplied) {
        Log("physloc: remote %08X Boneworks hitbox OFF (restored %.1f uu)", (unsigned)remotePawn, st.savedRadius);
        bool keepClimb = st.climbApplied;
        RestoreRemotePawnSync(remotePawn, st);
        st.climbApplied = keepClimb;
    }

    // 2) Keep climbing SimulatedProxy pawns in PHYS_Flying with zero velocity so gravity never sags/jitters them
    if (climbing && !inVehicle) {
        if (g_remCylO.phys > 0) {
            uint8_t curPhys = 0;
            if (!ReadMem(remotePawn + g_remCylO.phys, &curPhys, 1) || curPhys != 4) {
                uint8_t flying = 4;
                SIZE_T w = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(remotePawn + g_remCylO.phys), &flying, 1, &w);
            }
        }
        if (g_remCylO.vel > 0) CylWriteVec(remotePawn + g_remCylO.vel, { 0.0f, 0.0f, 0.0f });
        if (g_remCylO.accel > 0) CylWriteVec(remotePawn + g_remCylO.accel, { 0.0f, 0.0f, 0.0f });
        st.climbApplied = true;
    } else if (st.climbApplied) {
        if (g_remCylO.phys > 0) {
            uint8_t falling = 2;
            SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(remotePawn + g_remCylO.phys), &falling, 1, &w);
        }
        st.climbApplied = false;
    }
}

void CameraPruneRemotePawnStates()
{
    if (g_remotePawnSync.empty()) return;
    const DWORD now = GetTickCount();
    for (auto it = g_remotePawnSync.begin(); it != g_remotePawnSync.end(); ) {
        if (now - it->second.lastSeenTick > 650u || !SameLiveObjTfoc(it->first, it->second.pawnCls, it->second.pawnN0, it->second.pawnN1)) {
            RestoreRemotePawnSync(it->first, it->second);
            it = g_remotePawnSync.erase(it);
        } else {
            ++it;
        }
    }
}

static void UpdateTightWallCollision(uintptr_t pawn)
{
    static uintptr_t savedComp = 0, savedPawn = 0, savedCompCls = 0, savedPawnCls = 0;
    static uint32_t savedCompName0 = 0, savedCompName1 = 0, savedPawnName0 = 0, savedPawnName1 = 0;
    static float savedRadius = 0.0f, savedHeight = 0.0f, savedTarget = 0.0f;
    auto sameObj = [](uintptr_t obj, uintptr_t cls, uint32_t n0, uint32_t n1) -> bool {
        if (!obj || !cls || !IsLiveObject(obj) || ObjClass(obj) != cls) return false;
        bool ok0 = false, ok1 = false;
        return ReadU32(obj + 0x04, &ok0) == n0 && ok0 && ReadU32(obj + 0x18, &ok1) == n1 && ok1;
    };
    static int colCompOff = -2, radOff = -2, hOff = -2, cylCompOff = -2, crouchRadOff = -2, colCtrlOff = -2, ctrlCylOff = -2;
    static int oVel = -2, oPhys = -2, oBase = -2, oAccel = -2, oGS = -2, oAcc = -2, oJumpZ = -2;
    const bool isBrut = BodyIsBruticus();
    const bool isGrim = BodyIsGrimlock() || WeaponsTRexForm();
    const bool inVehOrXform = WeaponsVehicleForm() || WeaponsTRexForm() || WeaponsTransforming();
    const bool mpNet = pawn && EngineIsMultiplayer(pawn);
    // Host-authoritative Bruticus in MP Boss Mode owns Pawn/Collision/Mesh on the listen server:
    // allow physical crouch cylinder height shrinking under bridges while keeping MP CollisionRadius=260 & GroundSpeed untouched!
    const bool mpHostBrutCrouch = pawn && mpNet && !EngineIsNetworkClient(pawn) && isBrut && !inVehOrXform &&
                                  !WeaponsMountedTurret(pawn) && !CameraSceneOn();
    const bool wantTight = pawn && !mpNet && g_bodyInit && g_cfg.tightWallApproach && WeaponsRobotForm() &&
                           !inVehOrXform && (!CameraSpecialMove() || g_anyGrappleActive);
    const bool wantCapsTrack = wantTight || mpHostBrutCrouch;
    if (pawn && g_fp.ready) {
        if (colCompOff < 0) colCompOff = PropOffset("Engine.Actor.CollisionComponent");
        if (cylCompOff < 0) cylCompOff = PropOffset("Engine.Pawn.CylinderComponent");
        if (crouchRadOff < 0) crouchRadOff = PropOffset("Engine.Pawn.CrouchRadius");
        if (colCtrlOff < 0) colCtrlOff = PropOffset("TransGame.TnPawn._CollisionController");
        if (ctrlCylOff < 0) ctrlCylOff = PropOffset("TransGame.TnPawnCollisionController._PawnCylinderComponent");
        if (hOff < 0) hOff = PropOffset("Engine.CylinderComponent.CollisionHeight");
        if (radOff < 0) radOff = PropOffset("Engine.CylinderComponent.CollisionRadius");
        if (oVel < 0) {
            oVel = PropOffset("Engine.Actor.Velocity");
            oPhys = PropOffset("Engine.Actor.physics");
            oBase = PropOffset("Engine.Actor.Base");
            oAccel = PropOffset("Engine.Actor.Acceleration");
            oGS = PropOffset("Engine.Pawn.GroundSpeed");
            oAcc = PropOffset("Engine.Pawn.AccelRate");
            oJumpZ = PropOffset("Engine.Pawn.JumpZ");
            if (oVel >= 0) {
                Log("physloc: offsets col +%X cyl +%X ctrl +%X(+%X) rad +%X h +%X Vel +%X Phys +%X Base +%X Accel +%X GroundSpeed +%X AccelRate +%X JumpZ +%X",
                    colCompOff, cylCompOff, colCtrlOff, ctrlCylOff, radOff, hOff, oVel, oPhys, oBase, oAccel, oGS, oAcc, oJumpZ);
            }
        }
    }

    auto readF = [](uintptr_t addr, float fallback) -> float {
        bool ok = false;
        uint32_t u = ReadU32(addr, &ok);
        float v = fallback;
        if (ok) memcpy(&v, &u, 4);
        return (ok && isfinite(v)) ? v : fallback;
    };
    auto writeF = [](uintptr_t addr, float v) {
        SIZE_T w = 0;
        WriteProcessMemory(GetCurrentProcess(), (LPVOID)addr, &v, 4, &w);
    };
    auto writeVec = [](uintptr_t addr, const Vec3& v) {
        float f[3] = { v.x, v.y, v.z };
        SIZE_T w = 0;
        WriteProcessMemory(GetCurrentProcess(), (LPVOID)addr, f, 12, &w);
    };
    auto readH = [&](uintptr_t comp, float fallback) -> float {
        float h = (hOff > 0) ? readF(comp + hOff, fallback) : fallback;
        return (h >= 10.0f && h <= 2000.0f) ? h : fallback;
    };
    auto setCylOne = [&](uintptr_t comp, float r, float h, bool /*forceRebuildRB*/) {
        if (!comp) return;
        if (!EngineSetCylinderSize(comp, r, h)) {
            if (radOff > 0) writeF(comp + radOff, r);
            if (hOff > 0) writeF(comp + hOff, h);
        }
    };
    auto setCylFor = [&](uintptr_t targetPawn, uintptr_t comp, float r, float h, bool forceRebuildRB = false) {
        // TRUE NATIVE UE3+HAVOK HITBOX RESIZE:
        // APawn::SetCollisionSize (vt+0x17C -> +0x7DF3F0 -> +0x523F80) updates pawn+0x220/+0x21C, calls
        // UTnCylinderComponent::SetCylinderSize (+0x5CBC60 -> native Havok shape update +0x5C18D0!), updates
        // octree bounds, and refreshes Touching (checkpoints/triggers) — NEVER call InitComponentRBPhys(1)!
        bool didPawn = false;
        if (targetPawn && IsLiveObject(targetPawn) && ObjClass(targetPawn)) {
            didPawn = EngineSetPawnCollisionSize(targetPawn, r, h);
        }
        if (!didPawn && comp && IsLiveObject(comp)) setCylOne(comp, r, h, forceRebuildRB);
        if (targetPawn && IsLiveObject(targetPawn) && ObjClass(targetPawn)) {
            if (cylCompOff > 0) {
                uintptr_t pc = ReadU32(targetPawn + cylCompOff);
                if (pc && pc != comp && IsLiveObject(pc)) setCylOne(pc, r, h, forceRebuildRB);
            }
            if (colCtrlOff > 0 && ctrlCylOff > 0) {
                uintptr_t cc = ReadU32(targetPawn + colCtrlOff);
                uintptr_t pc2 = (cc && IsLiveObject(cc)) ? ReadU32(cc + ctrlCylOff) : 0;
                if (pc2 && pc2 != comp && IsLiveObject(pc2)) setCylOne(pc2, r, h, forceRebuildRB);
            }
            if (crouchRadOff > 0) writeF(targetPawn + crouchRadOff, r);
        }
    };
    auto setCyl = [&](uintptr_t comp, float r, float h) { setCylFor(pawn, comp, r, h, false); };

    uintptr_t curComp = 0;
    if (pawn && colCompOff > 0) {
        bool okC = false;
        curComp = ReadU32(pawn + colCompOff, &okC);
        if (!okC) curComp = 0;
    }

    // 1) Maintain genuine Boneworks-like torso capsule radius (~11 cm in VR world scale):
    //    - Normal Cybertronians: 175 -> 28 uu (~11 cm radius! Chest-flush to every wall, crate, ledge, and floor pickup!)
    //    - Grimlock: ~55 uu (~12 cm radius)
    //    - Bruticus: 650 -> 95 uu (~10.4 cm radius — shaves off 555 uu of invisible barrier to walk flush to the Bridge!)
    if (wantCapsTrack && curComp && radOff > 0) {
        if (curComp != savedComp || pawn != savedPawn) {
            if (savedComp && savedRadius > 0.0f &&
                sameObj(savedComp, savedCompCls, savedCompName0, savedCompName1) &&
                sameObj(savedPawn, savedPawnCls, savedPawnName0, savedPawnName1)) {
                setCylFor(savedPawn, savedComp, savedRadius, savedHeight > 10.0f ? savedHeight : readH(savedComp, savedRadius), true);
            }
            float r = readF(curComp + radOff, 0.0f);
            float hNow = readH(curComp, 0.0f);
            if (r < 15.0f || r > 900.0f || hNow < 30.0f) {
                savedComp = 0; savedPawn = 0; savedCompCls = 0; savedPawnCls = 0; savedRadius = 0.0f; savedHeight = 0.0f; savedTarget = 0.0f;
            } else {
                // If capsule radius is already shrunk (15..50 uu) on re-entry after a cutscene/interact, keep tracking
                // its real standing height (never leave cylH=0.0!) and use a safe native fallback radius for restore.
                const bool alreadyShrunk = (r < (isBrut ? 200.0f : 110.0f));
                const float origR = alreadyShrunk ? (isBrut ? 650.0f : 200.0f) : r;
                float h = hNow;
                savedComp = curComp;
                savedPawn = pawn;
                savedCompCls = ObjClass(curComp);
                savedCompName0 = ReadU32(curComp + 0x04); savedCompName1 = ReadU32(curComp + 0x18);
                savedPawnCls = ObjClass(pawn);
                savedPawnName0 = ReadU32(pawn + 0x04); savedPawnName1 = ReadU32(pawn + 0x18);
                savedRadius = origR;
                savedHeight = h;
                g_pl.savedCylH = h;
                g_pl.curCylH = h;
                const bool brutCyl = isBrut || origR >= 240.0f;
                const float want = !wantTight ? origR
                                 : brutCyl ? fminf(origR, 140.0f)
                                 : isGrim ? fminf(origR, 95.0f)
                                 : fminf(origR, mpNet ? 28.0f : 78.0f);
                savedTarget = want;
                g_pl.curCylR = want;
                if (!alreadyShrunk && wantTight && r > want + 0.5f) {
                    setCylFor(pawn, curComp, want, h, true);
                    int32_t chkR = (int32_t)ReadU32(pawn + 0x220);
                    int32_t chkH = (int32_t)ReadU32(pawn + 0x21C);
                    Log("camera: Boneworks hitbox ON%s (CollisionRadius %.1f -> %.1f uu, pawn+220=%d +21C=%d, Havok RB rebuilt)",
                        brutCyl ? " [Bruticus]" : isGrim ? " [Grimlock]" : "", r, want, (int)chkR, (int)chkH);
                } else if (alreadyShrunk) {
                    Log("camera: Boneworks hitbox re-latched (curR=%.1f origR=%.1f cylH=%.1f uu)", r, origR, h);
                } else if (!wantTight) {
                    Log("camera: MP Boss Bruticus crouch hitbox tracking active (r=%.1f h=%.1f uu)", r, h);
                }
            }
        } else {
            // Never let Bruticus stay locked at a transient pre-combine 225.0 height: promote to his true 620/1000 height!
            float liveH = readH(curComp, savedHeight);
            const bool brutCyl = isBrut || savedRadius >= 240.0f;
            if (brutCyl && savedHeight < 500.0f && liveH >= 550.0f) {
                savedHeight = liveH;
                g_pl.savedCylH = liveH;
                g_pl.curCylH = liveH;
                Log("camera: Bruticus standing cylinder height promoted %.1f -> %.1f uu", 225.0f, liveH);
            }
            const float want = !wantTight ? savedRadius
                             : brutCyl ? fminf(savedRadius, 140.0f)
                             : isGrim ? fminf(savedRadius, 95.0f)
                             : fminf(savedRadius, mpNet ? 28.0f : 78.0f);
            g_pl.curCylR = want;
            g_pl.savedCylH = savedHeight;
            if (wantTight && savedRadius > want + 0.5f) {
                float cur = readF(curComp + radOff, 0.0f);
                int32_t pawnR = (int32_t)ReadU32(pawn + 0x220);
                if (cur > want + 1.0f || pawnR > (int32_t)want + 1 || fabsf(want - savedTarget) > 1.0f) {
                    if (fabsf(want - savedTarget) > 1.0f)
                        Log("camera: Boneworks hitbox updated (CollisionRadius %.1f -> %.1f uu, pawn+220 was %d)", cur, want, (int)pawnR);
                    savedTarget = want;
                    setCylFor(pawn, curComp, want, g_pl.curCylH > 10.0f ? g_pl.curCylH : savedHeight, true);
                }
            } else {
                savedTarget = want;
            }
        }
    } else if (savedComp && savedRadius > 0.0f && radOff > 0) {
        if (!WeaponsVehicleForm() && !WeaponsTRexForm() &&
            sameObj(savedComp, savedCompCls, savedCompName0, savedCompName1) &&
            sameObj(savedPawn, savedPawnCls, savedPawnName0, savedPawnName1)) {
            setCylFor(savedPawn, savedComp, savedRadius, savedHeight > 10.0f ? savedHeight : readH(savedComp, savedRadius), false);
            Log("camera: Boneworks hitbox restored (CollisionRadius -> %.1f uu, height -> %.1f)", savedRadius, savedHeight);
        } else {
            Log("camera: Boneworks hitbox released cleanly for vehicle/GC transition (no stale write)");
        }
        savedComp = 0;
        savedPawn = 0;
        savedCompCls = 0;
        savedPawnCls = 0;
        savedRadius = 0.0f;
        savedHeight = 0.0f;
        savedTarget = 0.0f;
        g_pl.curCylH = 0.0f;
        g_pl.savedCylH = 0.0f;
        g_pl.lastRbComp = 0;
    }
    g_tightWallActive.store(wantTight && savedComp != 0, std::memory_order_relaxed);

    // Keep standing height in g_pawnCollHeight so FloorMatchScale never drifts when crouching or tucking legs!
    if (isBrut) {
        float ch = curComp ? readH(curComp, mpNet ? 620.0f : 1000.0f) : (mpNet ? 620.0f : 1000.0f);
        float cand = (savedComp && savedComp == curComp && savedHeight >= 550.0f) ? savedHeight : ch;
        g_pawnCollHeight = (cand >= 550.0f) ? cand : (mpNet ? 620.0f : 1000.0f);
    } else if (savedComp && savedComp == curComp && savedHeight >= 20.0f) {
        g_pawnCollHeight = savedHeight;
    } else if (curComp) {
        float ch = readH(curComp, 0.0f);
        if (ch >= 20.0f) g_pawnCollHeight = ch;
    }

    const DWORD now = GetTickCount();
    if (!g_pl.qpcFreq.QuadPart) QueryPerformanceFrequency(&g_pl.qpcFreq);
    LARGE_INTEGER qpcNow;
    QueryPerformanceCounter(&qpcNow);
    const float dt = (g_pl.lastQpc.QuadPart && g_pl.qpcFreq.QuadPart && qpcNow.QuadPart > g_pl.lastQpc.QuadPart)
        ? fminf(fmaxf((float)((qpcNow.QuadPart - g_pl.lastQpc.QuadPart) / (double)g_pl.qpcFreq.QuadPart), 0.001f), 0.05f)
        : 0.016f;
    g_pl.lastQpc = qpcNow;
    g_pl.lastTick = now;

    if (pawn) SyncRemoteVRClients(pawn);

    const bool canPhysLoc = pawn && g_bodyInit && g_cfg.physLocomotion && WeaponsRobotForm() && !WeaponsVehicleForm() && !WeaponsTransforming() &&
                            !WeaponsTRexForm() && !CameraSceneOn() && !CameraCinematic() && !CameraSpecialMove() && !WeaponsMountedTurret(pawn) &&
                            !LeverInteractionActive() && !PlantBusy() && !g_grappleMove && !g_anyGrappleActive && g_fp.location > 0;
    const bool runCrouchOnly = !canPhysLoc && mpHostBrutCrouch && g_fp.location > 0;

    auto restorePawnMove = [&]() {
        if (g_pl.pawn && g_pl.pawnCls && IsLiveObject(g_pl.pawn) && ObjClass(g_pl.pawn) == g_pl.pawnCls &&
            ReadU32(g_pl.pawn + 0x04) == g_pl.pawnNameIdx && ReadU32(g_pl.pawn + 0x18) == g_pl.pawnNameNum) {
            if (oGS > 0 && g_pl.origGroundSpeed > 50.0f) writeF(g_pl.pawn + oGS, g_pl.origGroundSpeed);
            if (oAcc > 0 && g_pl.origAccelRate > 50.0f) writeF(g_pl.pawn + oAcc, g_pl.origAccelRate);
            if (fabsf(g_pl.meshTransZApplied) > 0.1f) {
                static int oRf = -2, oFm = -2, oTr = -2;
                if (oRf == -2) {
                    oRf = PropOffset("TransGame.TnPawn._RobotForm");
                    oFm = PropOffset("TransGame.TnTransformerForm._MeshComponent");
                    oTr = PropOffset("Engine.PrimitiveComponent.Translation");
                }
                uintptr_t rf = (oRf >= 0) ? ReadU32(g_pl.pawn + oRf) : 0;
                uintptr_t mc = (rf && IsLiveObject(rf) && oFm >= 0) ? ReadU32(rf + oFm) : 0;
                if (mc && IsLiveObject(mc) && oTr >= 0) {
                    float tz = readF(mc + oTr + 8, 0.0f);
                    writeF(mc + oTr + 8, tz - g_pl.meshTransZApplied);
                }
            }
            if ((g_pl.climbPhysActive || g_pl.pushUpPhysActive) && oPhys > 0) {
                uint8_t falling = 2;
                SIZE_T w = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(g_pl.pawn + oPhys), &falling, 1, &w);
            }
        }
        g_pl.meshTransZApplied = 0.0f;
        g_pl.climbPhysActive = false;
        g_pl.pushUpPhysActive = false;
        g_pl.hand[0].grabbed = g_pl.hand[1].grabbed = false;
        g_pl.wantHandValid[0] = g_pl.wantHandValid[1] = false;
        g_pl.climbWas = false;
        g_pl.climbVel = {};
        g_pl.legTuck = 0.0f;
        g_pl.pushUpTuck = 0.0f;
        g_pl.landDip = 0.0f;
        g_pl.landVel = 0.0f;
        g_pl.cylDelta = 0.0f;
        g_pl.standFloorOff = 0.0f;
        g_pl.airCylLift = 0.0f;
        g_pl.cylResizing = false;
        g_pl.lastQpc.QuadPart = 0;
        g_pl.jumpMomentumActive = false;
        g_pl.jumpTakeoffVelXY = {};
        g_pl.peakFallSpeed = 0.0f;
        g_pl.peakCrouchRecent = 0.0f;
        g_plLegTuck01.store(0.0f, std::memory_order_relaxed);
        g_plLandDipUU.store(0.0f, std::memory_order_relaxed);
        g_plCylCenterDeltaUU.store(0.0f, std::memory_order_relaxed);
        g_plClimbing.store(false, std::memory_order_relaxed);
        g_plClimbHand[0].store(false, std::memory_order_relaxed);
        g_plClimbHand[1].store(false, std::memory_order_relaxed);
    };

    static bool s_jpLatched = false;
    static DWORD s_jpLandUntil = 0;
    static uintptr_t s_jpPawn = 0;
    static bool s_jpLogged = false;
    if (!canPhysLoc && !runCrouchOnly) {
        g_jumpPadFlight.store(false, std::memory_order_relaxed);
        s_jpLatched = false;
        s_jpLandUntil = 0;
        s_jpPawn = 0;
        s_jpLogged = false;
        if (g_pl.pawn || g_plClimbing.load() || fabsf(g_pl.cylDelta) > 0.5f) {
            if (savedComp && savedHeight > 10.0f && fabsf(g_pl.curCylH - savedHeight) > 0.5f) {
                setCyl(savedComp, savedTarget > 5.0f ? savedTarget : savedRadius, savedHeight);
                g_pl.curCylH = savedHeight;
            }
            restorePawnMove();
            g_pl.pawn = 0;
            g_pl.origGroundSpeed = 0.0f;
            g_pl.origAccelRate = 0.0f;
            g_pl.origJumpZ = 0.0f;
        }
        return;
    }

    static int oBaseGS = -2;
    if (oBaseGS == -2) {
        oBaseGS = PropOffset("TransGame.TnPawn._BaseGroundSpeed");
        if (oBaseGS < 0) oBaseGS = PropOffset("TransGame.TnPawn.BaseGroundSpeed");
    }
    if (pawn != g_pl.pawn) {
        restorePawnMove();
        g_dashBtnAt.store(0, std::memory_order_relaxed);
        g_dashMoveYawActive.store(false, std::memory_order_relaxed);
        g_pl.pawn = pawn;
        g_pl.pawnCls = ObjClass(pawn);
        g_pl.pawnNameIdx = ReadU32(pawn + 0x04);
        g_pl.pawnNameNum = ReadU32(pawn + 0x18);
        if (canPhysLoc && !BodyPawnNativeCrouching(pawn)) {
            float baseGS = (oBaseGS > 0) ? readF(pawn + oBaseGS, 0.0f) : 0.0f;
            float liveGS = (oGS > 0) ? readF(pawn + oGS, 0.0f) : 0.0f;
            g_pl.origGroundSpeed = (baseGS >= 400.0f && baseGS <= 3000.0f) ? baseGS
                                 : (!VRIsRightAimingADS() ? liveGS : 0.0f);
            g_pl.origAccelRate = (oAcc > 0) ? readF(pawn + oAcc, 0.0f) : 0.0f;
        } else {
            g_pl.origGroundSpeed = 0.0f;
            g_pl.origAccelRate = 0.0f;
        }
        g_pl.origJumpZ = (oJumpZ > 0) ? readF(pawn + oJumpZ, 0.0f) : 0.0f;
        if (g_pl.origGroundSpeed < 100.0f || g_pl.origGroundSpeed > 3000.0f) g_pl.origGroundSpeed = 0.0f;
        if (g_pl.origAccelRate < 100.0f || g_pl.origAccelRate > 20000.0f) g_pl.origAccelRate = 0.0f;
        if (g_pl.origJumpZ < 100.0f || g_pl.origJumpZ > 4000.0f) g_pl.origJumpZ = 0.0f;
        g_pl.prevPhys = 1;
        Log("physloc: active on pawn %08X (GroundSpeed=%.0f AccelRate=%.0f JumpZ=%.0f cylH=%.1f mpBrutCrouch=%d)",
            (unsigned)pawn, g_pl.origGroundSpeed, g_pl.origAccelRate, g_pl.origJumpZ, savedHeight, runCrouchOnly ? 1 : 0);
    } else if (canPhysLoc && !BodyPawnNativeCrouching(pawn) && !VRIsRightAimingADS() && oGS > 0) {
        float baseGS = (oBaseGS > 0) ? readF(pawn + oBaseGS, 0.0f) : 0.0f;
        float liveGS = (baseGS >= 400.0f && baseGS <= 3000.0f) ? baseGS : readF(pawn + oGS, 0.0f);
        if (oAcc > 0 && g_pl.origAccelRate <= 100.0f) {
            float liveAcc = readF(pawn + oAcc, 0.0f);
            if (liveAcc > 100.0f && liveAcc <= 20000.0f) g_pl.origAccelRate = liveAcc;
        }
        if (liveGS > 500.0f && liveGS < 3000.0f && liveGS > g_pl.origGroundSpeed * 1.15f && !VRSprinting()) {
            // Re-latch true standing speed if pawn first spawned in stealth crouch (e.g. L08a Starscream 675 -> 1350)!
            if (g_pl.origGroundSpeed < 100.0f || g_pl.origGroundSpeed < 900.0f) {
                g_pl.origGroundSpeed = liveGS;
                Log("physloc: updated standing GroundSpeed -> %.0f", g_pl.origGroundSpeed);
            }
        }
    }

    float locF[3] = {}, velF[3] = {};
    if (!ReadVec(pawn + g_fp.location, locF)) return;
    if (oVel > 0) ReadVec(pawn + oVel, velF);
    uint8_t phys = 1;
    if (oPhys > 0) {
        bool okP = false;
        uint32_t pb = ReadU32(pawn + oPhys, &okP);
        if (okP) phys = (uint8_t)(pb & 0xFFu);
    }
    const bool onGround = (phys == 1);
    const bool inAir = (phys == 2);
    if (pawn != s_jpPawn) {
        s_jpPawn = pawn;
        s_jpLatched = false;
        s_jpLandUntil = 0;
    }
    static int oJumpPadTime = -2;
    if (oJumpPadTime == -2 && g_fp.ready) oJumpPadTime = PropOffset("TransGame.TnPawn._JumpPadTime");
    const float jpTime = (oJumpPadTime > 0) ? readF(pawn + oJumpPadTime, 0.0f) : 0.0f;
    const float speedSq3 = velF[0] * velF[0] + velF[1] * velF[1] + velF[2] * velF[2];
    const bool jpTrigger = (jpTime > 0.01f) || (inAir && (fabsf(velF[2]) > 680.0f || speedSq3 > 1200.0f * 1200.0f));
    if (jpTrigger) {
        s_jpLatched = true;
        s_jpLandUntil = 0;
    } else if (s_jpLatched) {
        if (onGround) {
            if (!s_jpLandUntil) s_jpLandUntil = now + 180u;
            if ((int)(now - s_jpLandUntil) >= 0) {
                s_jpLatched = false;
                s_jpLandUntil = 0;
            }
        } else {
            s_jpLandUntil = 0;
        }
    }
    const bool jumpPadFlight = jpTrigger || s_jpLatched;
    g_jumpPadFlight.store(jumpPadFlight, std::memory_order_relaxed);
    if (jumpPadFlight != s_jpLogged) {
        s_jpLogged = jumpPadFlight;
        Log("camera: jumppad flight %s (jpTime=%.2f phys=%u velZ=%.0f spd=%.0f)",
            jumpPadFlight ? "ON" : "OFF", jpTime, (unsigned)phys, velF[2], sqrtf(speedSq3));
    }
    const float ws = kWorldScale;

    // Weight class profile (Agile scouts vs Standard Cybertronians vs Colossal giants)
    float massW = 1.0f, sprintMult = 1.35f;
    if (isBrut || isGrim) {
        massW = 1.38f; sprintMult = 1.26f;
    } else {
        char who[64] = {};
        BodyCharacterName(who, sizeof who);
        if (strstr(who, "Bumblebee") || strstr(who, "Cliffjumper") || strstr(who, "Jazz") ||
            strstr(who, "Vortex") || strstr(who, "Swindle") || strstr(who, "Starscream")) {
            massW = 0.78f; sprintMult = 1.40f;
        }
    }

    const float effRad = g_pl.curCylR > 5.0f ? g_pl.curCylR : 18.0f;
    const float effH = (g_pl.curCylH > 10.0f) ? g_pl.curCylH : (savedHeight > 10.0f ? savedHeight : 180.0f);

    // Collision-checked pawn displacement helper (never clips into ceilings, floors, or walls!)
    auto movePawnSafe = [&](Vec3& ioLoc, const Vec3& delta, bool allowClimbLift) -> bool {
        Vec3 prevLoc = ioLoc;
        Vec3 cur = ioLoc;
        bool moved = false;
        const float skin = 3.0f;
        // 1) Vertical sweep first (span full capsule top..dest so ceilings never clip!)
        if (fabsf(delta.z) > 0.25f) {
            float dz = delta.z;
            float sign = dz > 0.0f ? 1.0f : -1.0f;
            float pa[3] = { cur.x, cur.y, cur.z };
            float pb[3] = { cur.x, cur.y, cur.z + dz + sign * (effH + skin) };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f;
            uintptr_t ha = 0;
            float rayLen = fabsf(pb[2] - pa[2]);
            if (WorldWallSweep(pawn, pa, pb, fminf(effRad * 0.85f, 20.0f), hp, hn, &ht, &ha) &&
                !IsMovablePropActor(ha) && !IsPawnActor(ha)) {
                float clearDist = fmaxf(ht * rayLen - effH - skin, 0.0f);
                dz = sign * fminf(fabsf(dz), clearDist);
            }
            if (fabsf(dz) > 0.2f) { cur.z += dz; moved = true; }
        }
        // 2) Horizontal sweep with smooth slide-along-wall
        float hLen = sqrtf(delta.x * delta.x + delta.y * delta.y);
        if (hLen > 0.25f) {
            Vec3 rem = { delta.x, delta.y, 0.0f };
            for (int iter = 0; iter < 2; ++iter) {
                float rl = sqrtf(rem.x * rem.x + rem.y * rem.y);
                if (rl < 0.25f) break;
                float pa[3] = { cur.x, cur.y, cur.z };
                float pb[3] = { cur.x + rem.x, cur.y + rem.y, cur.z };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                uintptr_t ha = 0;
                if (!WorldWallSweep(pawn, pa, pb, fmaxf(effRad, 14.0f), hp, hn, &ht, &ha) ||
                    IsMovablePropActor(ha) || IsPawnActor(ha)) {
                    cur.x += rem.x; cur.y += rem.y; moved = true;
                    break;
                }
                float safeT = fmaxf(ht - skin / rl, 0.0f);
                if (safeT > 0.001f) { cur.x += rem.x * safeT; cur.y += rem.y * safeT; moved = true; }
                rem.x *= (1.0f - safeT); rem.y *= (1.0f - safeT);
                float into = rem.x * hn[0] + rem.y * hn[1];
                if (into < 0.0f) { rem.x -= hn[0] * into; rem.y -= hn[1] * into; }
            }
        }
        if (!moved) return false;
        float dst[3] = { cur.x, cur.y, cur.z };
        if (ActorMoveChecked(pawn, dst) ||
            (allowClimbLift && fabsf(cur.z - prevLoc.z) <= 0.35f * ws && ActorMoveTo(pawn, dst))) {
            if (ReadVec(pawn + g_fp.location, locF)) {
                float dzActual = locF[2] - prevLoc.z;
                float dzWant = cur.z - prevLoc.z;
                float dhErr = sqrtf((locF[0] - cur.x) * (locF[0] - cur.x) + (locF[1] - cur.y) * (locF[1] - cur.y));
                if (dzActual > fmaxf(dzWant, 0.0f) + 20.0f || dhErr > 32.0f) {
                    float rev[3] = { prevLoc.x, prevLoc.y, prevLoc.z };
                    ActorMoveTo(pawn, rev);
                    return false;
                }
                ioLoc = { locF[0], locF[1], locF[2] };
            } else {
                ioLoc = cur;
            }
            return true;
        }
        return false;
    };

    // ---- A) Physical Hand Climbing, Ledge Grabbing & Auto-Mantling (Clean, Jitter-Free, Never Hijacks Interactives) ----
    Vec3 pawnLoc = { locF[0], locF[1], locF[2] };
    auto isForbiddenClimbActor = [](uintptr_t act) -> bool {
        if (!act) return false;
        uintptr_t cls = ObjClass(act);
        if (!cls) return false;
        char cn[96] = {};
        if (!ObjName(cls, cn, sizeof cn)) return false;
        // NEVER grab levers, det-packs, fuses, pickups, pawns, invisible blocking/trigger volumes, or props!
        return strstr(cn, "Interact") || strstr(cn, "Lever") || strstr(cn, "Detpack") || strstr(cn, "Fuse") ||
               strstr(cn, "Volume") || strstr(cn, "Trigger") || strstr(cn, "Pickup") || strstr(cn, "Pawn") ||
               strstr(cn, "Weapon") || strstr(cn, "Projectile") || IsMovablePropActor(act);
    };
    auto probeClimb = [&](int h, const Vec3& wantW, Vec3& outP, Vec3& outN, bool& outTop) -> bool {
        if (g_pl.dbgClimbTest == 1 && h == 0) {
            outP = { wantW.x, wantW.y, wantW.z + 0.10f * ws };
            outN = { 0.0f, 0.0f, 1.0f };
            outTop = true;
            return true;
        }
        const float floorRejectZ = pawnLoc.z - effH * 0.72f;
        auto isOwnFloor = [&](const float hp[3], const float hn[3]) -> bool {
            return onGround && hn[2] > 0.78f && hp[2] < floorRejectZ;
        };
        // Helper: given a vertical wall/crate-side hit, probe up to 38 cm above it for a top lip to snap onto!
        auto tryLipSnap = [&](const Vec3& hitPt, const Vec3& hitN, Vec3& lipP, Vec3& lipN) -> bool {
            Vec3 intoWall = { -hitN.x, -hitN.y, 0.0f };
            float il = sqrtf(intoWall.x * intoWall.x + intoWall.y * intoWall.y);
            if (il < 0.1f) return false;
            intoWall.x /= il; intoWall.y /= il;
            float pa[3] = { hitPt.x + intoWall.x * 0.14f * ws, hitPt.y + intoWall.y * 0.14f * ws, hitPt.z + 0.38f * ws };
            float pb[3] = { pa[0], pa[1], hitPt.z - 0.10f * ws };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f;
            uintptr_t ha = 0;
            if (WorldHandSweep(pawn, pa, pb, 0.050f * ws, hp, hn, &ht, &ha) && ht > 0.04f && hn[2] >= 0.45f &&
                !isForbiddenClimbActor(ha) && !isOwnFloor(hp, hn)) {
                lipP = { hitPt.x + intoWall.x * 0.05f * ws, hitPt.y + intoWall.y * 0.05f * ws, hp[2] };
                lipN = { hn[0], hn[1], hn[2] };
                return true;
            }
            return false;
        };

        // 1) Immediate physical contact from WallStop (hand actually pressing solid level geometry!)
        const PhysHandState& st = g_physHand[h];
        if (st.valid && st.touching && now - st.lastTick < 160 && !isForbiddenClimbActor(st.hitActor)) {
            float shp[3] = { st.pos.x, st.pos.y, st.pos.z }, shn[3] = { st.wallN.x, st.wallN.y, st.wallN.z };
            if (!isOwnFloor(shp, shn)) {
                if (st.wallN.z >= 0.45f) {
                    outP = st.pos; outN = st.wallN; outTop = true;
                    return true;
                }
                if (tryLipSnap(st.pos, st.wallN, outP, outN)) { outTop = true; return true; }
                outP = st.pos; outN = st.wallN; outTop = false;
                return true;
            }
        }
        // 2) Tight downward ledge-top probe (+14 cm .. -18 cm) for solid crates, pipes, railings & ledges
        {
            float pa[3] = { wantW.x, wantW.y, wantW.z + 0.14f * ws };
            float pb[3] = { wantW.x, wantW.y, wantW.z - 0.18f * ws };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f;
            uintptr_t ha = 0;
            if (WorldHandSweep(pawn, pa, pb, 0.060f * ws, hp, hn, &ht, &ha) && ht > 0.03f && hn[2] >= 0.48f &&
                !isForbiddenClimbActor(ha) && !isOwnFloor(hp, hn)) {
                outP = { hp[0], hp[1], hp[2] };
                outN = { hn[0], hn[1], hn[2] };
                outTop = true;
                return true;
            }
        }
        // 3) Tight close-contact surface probe (16 cm max — never grabs mid-air invisible textures or distant junk!)
        {
            Vec3 headFwd = RotatorToMat(0, g_headPov.yaw & 0xFFFF, 0).col(0);
            Vec3 headRgt = { -headFwd.y, headFwd.x, 0.0f };
            Vec3 palmFwd = CNrm(g_hand[h].rot.col(0));
            Vec3 dirs[5] = {
                palmFwd,
                headFwd,
                headRgt,
                { -headRgt.x, -headRgt.y, 0.0f },
                { 0.0f, 0.0f, 1.0f }
            };
            float bestT = 1.0f;
            Vec3 bestHit = {}, bestNrm = {};
            bool found = false;
            const float reachUU = 0.16f * ws;
            for (int di = 0; di < 5; ++di) {
                Vec3 d = dirs[di];
                float pa[3] = { wantW.x - d.x * 0.03f * ws, wantW.y - d.y * 0.03f * ws, wantW.z - d.z * 0.03f * ws };
                float pb[3] = { wantW.x + d.x * reachUU, wantW.y + d.y * reachUU, wantW.z + d.z * reachUU };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                uintptr_t ha = 0;
                if (WorldHandSweep(pawn, pa, pb, 0.050f * ws, hp, hn, &ht, &ha) && ht > 0.02f && ht < bestT &&
                    !isForbiddenClimbActor(ha) && !isOwnFloor(hp, hn)) {
                    bestT = ht;
                    bestHit = { hp[0], hp[1], hp[2] };
                    bestNrm = { hn[0], hn[1], hn[2] };
                    found = true;
                }
            }
            if (found) {
                if (bestNrm.z >= 0.45f) {
                    outP = bestHit; outN = bestNrm; outTop = true;
                    return true;
                }
                if (tryLipSnap(bestHit, bestNrm, outP, outN)) { outTop = true; return true; }
                outP = bestHit; outN = bestNrm; outTop = false;
                return true;
            }
        }
        return false;
    };

    const bool dashActive = VRSprinting();
    const bool plantBusy = PlantBusy();
    const bool interactNearby = LeverNearPlayer() || FuseNearby() || PullActive() || PullWantInteract();
    static bool s_prevClimbGrip[2] = {};
    static DWORD s_climbPressAt[2] = {};
    const bool scriptedJumpPad = (jpTime > 0.01f);
    if (!runCrouchOnly && g_cfg.physClimb > 0 && !dashActive && !scriptedJumpPad && !isBrut && !BodyNoVrMelee() && !plantBusy && !interactNearby) {
        for (int h = 0; h < 2; ++h) {
            const bool dbgClimb = (g_pl.dbgClimbTest == 1 && h == 0);
            const bool propPriority = !dbgClimb && (PullCanGrabProp(h) || PullHoldingProp(h));
            const bool wantGrab = VRClimbGripHeld(h) || dbgClimb;
            const bool justPressed = wantGrab && !s_prevClimbGrip[h];
            s_prevClimbGrip[h] = wantGrab;
            if (justPressed) s_climbPressAt[h] = now ? now : 1;
            if (!wantGrab) {
                s_climbPressAt[h] = 0;
                if (g_pl.hand[h].grabbed) {
                    g_pl.hand[h].grabbed = false;
                    g_pl.hand[h].releasedAt = now;
                }
            } else {
                // Edge-triggered climbing ONLY, yielding deterministically to any reachable breakable wall / prop / enemy:
                const bool freshEdge = dbgClimb || inAir || (s_climbPressAt[h] != 0 && (now - s_climbPressAt[h] <= 180));
                if (!propPriority && !g_pl.hand[h].grabbed && freshEdge && g_pl.wantHandValid[h] && now - g_pl.hand[h].releasedAt > 120) {
                    Vec3 aP = {}, aN = {};
                    bool isTop = false;
                    if (probeClimb(h, g_pl.wantHandW[h], aP, aN, isTop)) {
                        g_pl.hand[h].grabbed = true;
                        g_pl.hand[h].anchorW = aP;
                        g_pl.hand[h].anchorN = aN;
                        g_pl.hand[h].isTop = isTop;
                        g_pl.hand[h].grabbedAt = now;
                        s_climbPressAt[h] = 0;
                        s_jpLatched = false;
                        s_jpLandUntil = 0;
                        g_jumpPadFlight.store(false, std::memory_order_relaxed);
                        const int physH = VRHandsSwapped() ? (1 - h) : h;
                        VRBuzz(physH, 0.40f, 0.035f);
                        VRSound(kSndTake);
                        Log("physloc: hand %d grabbed %s at (%.0f %.0f %.0f) n=(%.2f %.2f %.2f)",
                            h, isTop ? "ledge/top" : "wall/object", aP.x, aP.y, aP.z, aN.x, aN.y, aN.z);
                    }
                }
            }
        }
    } else {
        s_prevClimbGrip[0] = s_prevClimbGrip[1] = false;
        s_climbPressAt[0] = s_climbPressAt[1] = 0;
        g_pl.hand[0].grabbed = g_pl.hand[1].grabbed = false;
    }

    int grabN = 0;
    Vec3 pullSum = {};
    bool anyTopAnchor = false;
    Vec3 topAnchorAvg = {};
    int topN = 0;
    for (int h = 0; h < 2; ++h) {
        g_plClimbHand[h].store(g_pl.hand[h].grabbed, std::memory_order_relaxed);
        if (!g_pl.hand[h].grabbed) continue;
        if (!g_pl.wantHandValid[h]) { g_pl.hand[h].grabbed = false; g_plClimbHand[h].store(false, std::memory_order_relaxed); continue; }
        Vec3 d = CSub(g_pl.hand[h].anchorW, g_pl.wantHandW[h]);
        float dl = CLen(d);
        if (dl > 1.05f * ws) {
            // Break away cleanly if pulled far from anchor (explosion / moving platform)
            g_pl.hand[h].grabbed = false;
            g_plClimbHand[h].store(false, std::memory_order_relaxed);
            g_pl.hand[h].releasedAt = now;
            continue;
        }
        pullSum = CAdd(pullSum, d);
        ++grabN;
        if (g_pl.hand[h].isTop) {
            anyTopAnchor = true;
            topAnchorAvg = CAdd(topAnchorAvg, g_pl.hand[h].anchorW);
            ++topN;
        }
    }

    const bool climbing = (grabN > 0);
    g_plClimbing.store(climbing, std::memory_order_relaxed);
    if (climbing) {
        Vec3 delta = CScl(pullSum, 1.0f / (float)grabN);
        float dMag = CLen(delta);
        // Smooth tremor-free climbing: ignore sub-1.2 cm hand micro-jitter and apply crisp exponential damping!
        const float deadUU = 0.012f * ws;
        if (dMag <= deadUU) {
            delta = {};
        } else {
            float effMag = fminf(dMag - deadUU, 0.36f * ws);
            float smooth = fminf(dt * 28.0f, 0.72f);
            delta = CScl(delta, (effMag / dMag) * smooth);
        }
        // Auto-mantle assist: once hands pull chest near/over a top crate/ledge lip, smoothly vault onto the platform!
        if (anyTopAnchor && topN > 0 && g_pl.dbgClimbTest == 0) {
            topAnchorAvg = CScl(topAnchorAvg, 1.0f / (float)topN);
            float lsX = 0.0f, lsY = 0.0f;
            VRGetLeftStick(lsX, lsY);
            if ((delta.z > 0.03f * ws || lsY > 0.25f) && (pawnLoc.z + effH * 0.45f >= topAnchorAvg.z)) {
                Vec3 toLedge = { topAnchorAvg.x - pawnLoc.x, topAnchorAvg.y - pawnLoc.y, 0.0f };
                float tl = sqrtf(toLedge.x * toLedge.x + toLedge.y * toLedge.y);
                if (tl > 4.0f && tl < 0.85f * ws) {
                    float glide = fminf(dt * 4.8f, 0.42f);
                    delta.x += (toLedge.x / tl) * fminf(tl, 0.34f * ws) * glide;
                    delta.y += (toLedge.y / tl) * fminf(tl, 0.34f * ws) * glide;
                }
            }
        }
        // Switch cleanly into PHYS_Flying (4) and clear Actor.Base while gripping a ledge/wall so UE3 NEVER runs
        // physWalking floor-snapping or -3200 uu/s^2 gravity between ticks (eliminates ground-teleport snapping!).
        if (oPhys > 0 && phys != 4) {
            uint8_t flying = 4;
            SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + oPhys), &flying, 1, &w);
            phys = 4;
        }
        if (oBase > 0) {
            uint32_t zeroBase = 0;
            SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + oBase), &zeroBase, 4, &w);
        }
        g_pl.climbPhysActive = true;
        Vec3 before = pawnLoc;
        const bool isMpClimb = EngineIsMultiplayer(pawn);
        if (CLen(delta) >= (isMpClimb ? 0.20f : 0.05f)) {
            movePawnSafe(pawnLoc, delta, true);
        }
        if (isMpClimb) {
            g_remCylO.Ensure();
            SetActorBit(pawn, g_remCylO.forceNet, g_remCylO.mForceNet);
            SetActorBit(pawn, g_remCylO.netDirty, g_remCylO.mNetDirty);
        }
        Vec3 actual = CSub(pawnLoc, before);
        if (dt > 0.002f) {
            Vec3 instV = CScl(actual, 1.0f / dt);
            float sm = fminf(dt / 0.055f, 1.0f);
            g_pl.climbVel = CAdd(g_pl.climbVel, CScl(CSub(instV, g_pl.climbVel), sm));
        }
        if (oVel > 0) writeVec(pawn + oVel, { 0.0f, 0.0f, 0.0f });
        if (oAccel > 0) writeVec(pawn + oAccel, { 0.0f, 0.0f, 0.0f });
        velF[0] = velF[1] = velF[2] = 0.0f;
        g_pl.jumpMomentumActive = false;
    } else {
        Vec3 fling = g_pl.climbVel;
        if (fling.z < 0.0f) fling.z = 0.0f;
        float fl = CLen(fling);
        const bool deliberateFling = g_pl.climbWas && (fl > 140.0f);
        // Watchdog: cleanly exit PHYS_Flying the exact frame climbing ends (use PHYS_Walking if already resting on floor & not flinging!)
        if (g_pl.climbPhysActive && oPhys > 0) {
            uint8_t nextPhys = 2;
            if (!deliberateFling) {
                float fpA[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z };
                float fpB[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z - (effH + 8.0f) };
                float fHit[3] = {};
                if (WorldLineHit(pawn, fpA, fpB, fHit, nullptr, 0x2286u)) nextPhys = 1;
            }
            SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + oPhys), &nextPhys, 1, &w);
            phys = nextPhys;
            g_pl.climbPhysActive = false;
        }
        if (g_pl.climbWas) {
            if (deliberateFling) {
                // Deliberate release momentum fling (crisp vault onto crates/ledges; NEVER pop on calm release!)
                const float maxFling = fmaxf(820.0f, 3.3f * ws);
                if (fl > maxFling) fling = CScl(fling, maxFling / fl);
                if (fling.z > 120.0f) fling.z = fminf(fling.z + 95.0f, fmaxf(740.0f, 3.0f * ws));
                if (oVel > 0) {
                    writeVec(pawn + oVel, fling);
                    velF[0] = fling.x; velF[1] = fling.y; velF[2] = fling.z;
                    Log("physloc: climb released (fling vel %.0f %.0f %.0f)", fling.x, fling.y, fling.z);
                }
            } else if (oVel > 0) {
                writeVec(pawn + oVel, { 0.0f, 0.0f, 0.0f });
                velF[0] = velF[1] = velF[2] = 0.0f;
            }
            g_pl.climbVel = {};
        }
    }
    g_pl.climbWas = climbing;

    // ---- B) Telescopic Spring Capsule (Ground Top-Down Ducking + Mid-Air / Climb / Push-Up Bottom-Up Leg-Tuck) ----
    // Disabled during JumpPad / high-speed flight so ActorMoveChecked never fights JumpPad trajectory or jitters camera!
    const bool pushingUpCapsule = !runCrouchOnly && !jumpPadFlight && (g_pl.pushUpTuck > 0.02f);
    const float airCrouchTuck = (inAir && !jumpPadFlight && g_pl.crouchFrac01 > 0.22f) ? ((g_pl.crouchFrac01 - 0.22f) / 0.78f) : 0.0f;
    bool climbNearFloor = false;
    if (climbing && !anyTopAnchor) {
        float cfA[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z };
        float cfB[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z - (savedHeight + 0.18f * ws) };
        float cfH[3] = {};
        climbNearFloor = WorldLineHit(pawn, cfA, cfB, cfH, nullptr, 0x2286u);
    }
    const float wantTuck = (runCrouchOnly || jumpPadFlight) ? 0.0f
                         : (climbing && !climbNearFloor) ? 0.72f
                         : (g_pl.dbgTuck01 >= 0.0f) ? g_pl.dbgTuck01
                         : fmaxf(airCrouchTuck, g_pl.pushUpTuck);
    g_pl.legTuck += (wantTuck - g_pl.legTuck) * fminf(dt / 0.10f, 1.0f);
    if (g_pl.legTuck < 0.004f && wantTuck == 0.0f) g_pl.legTuck = 0.0f;
    g_plLegTuck01.store(g_pl.legTuck, std::memory_order_relaxed);

    if (savedComp && savedComp == curComp && savedHeight > 30.0f && !jumpPadFlight) {
        const bool bottomUp = !runCrouchOnly && (climbing || inAir || pushingUpCapsule || g_pl.airCylLift > 0.5f) &&
                              (g_pl.legTuck > 0.02f || g_pl.airCylLift > 0.5f);
        float targetShrink = 0.0f;
        if (bottomUp) {
            targetShrink = savedHeight * 0.48f * fminf(g_pl.legTuck, 1.0f);
        } else if (onGround && isBrut && g_pl.crouchDropUU >= 0.15f * ws) {
            float rawShrink = fminf((g_pl.crouchDropUU - 0.15f * ws) * 0.85f, savedHeight * 0.56f);
            float minSafeH = fmaxf(effRad, 260.0f);
            targetShrink = fminf(rawShrink, fmaxf(savedHeight - minSafeH, 0.0f));
        } else if (onGround && !isBrut && g_pl.crouchDropUU >= 0.28f * ws) {
            // C0-continuous ground crouch shrink (no step jump at threshold; zero SetCollisionSize spam when standing!)
            targetShrink = fminf((g_pl.crouchDropUU - 0.28f * ws) * 0.65f, savedHeight * 0.44f);
        }
        float wantH = savedHeight - targetShrink;
        if (g_pl.curCylH < 10.0f) g_pl.curCylH = savedHeight;
        // Sample floor below pawn (freshness + feet proximity guard eliminates stale-floor upward teleports!)
        static float s_lastGroundZ = 0.0f;
        static Vec3 s_lastGroundXY = {};
        static uintptr_t s_lastGroundPawn = 0;
        static DWORD s_lastGroundAt = 0;
        float groundHitZ = s_lastGroundZ;
        bool hasGroundHit = (onGround && s_lastGroundPawn == pawn && s_lastGroundAt != 0 &&
                             (now - s_lastGroundAt) <= 180u &&
                             fabsf(pawnLoc.x - s_lastGroundXY.x) < 60.0f &&
                             fabsf(pawnLoc.y - s_lastGroundXY.y) < 60.0f &&
                             fabsf((pawnLoc.z - g_pl.curCylH) - s_lastGroundZ) <= 32.0f);
        const bool steadyFull = (fabsf(g_pl.curCylH - savedHeight) < 1.0f && fabsf(wantH - savedHeight) < 1.0f);
        if (onGround && !bottomUp && (!steadyFull || !hasGroundHit || (now - s_lastGroundAt) >= 120u)) {
            float pa[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z };
            float pb[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z - savedHeight - 60.0f };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f;
            uintptr_t ha = 0;
            if (WorldWallSweep(pawn, pa, pb, 8.0f, hp, hn, &ht, &ha) && ht > 0.02f && hn[2] >= 0.70f &&
                hp[2] <= pawnLoc.z - 10.0f) {
                groundHitZ = hp[2];
                hasGroundHit = true;
                s_lastGroundZ = groundHitZ;
                s_lastGroundXY = pawnLoc;
                s_lastGroundPawn = pawn;
                s_lastGroundAt = now;
                if (fabsf(g_pl.curCylH - savedHeight) < 1.0f) {
                    float obs = pawnLoc.z - groundHitZ;
                    if (obs >= savedHeight * 0.85f && obs <= savedHeight * 1.15f)
                        g_pl.standFloorOff = (g_pl.standFloorOff > 10.0f)
                            ? (g_pl.standFloorOff + (obs - g_pl.standFloorOff) * fminf(dt / 0.10f, 1.0f))
                            : obs;
                }
            }
        }
        // Ceiling clearance guard before expanding back toward standing height
        if (wantH > g_pl.curCylH + 1.0f && !bottomUp) {
            float floorZ = hasGroundHit ? groundHitZ : (pawnLoc.z - g_pl.curCylH);
            if (isBrut) {
                const float rOff = effRad * 0.65f;
                const float ox[5] = { 0.0f, rOff, -rOff, 0.0f, 0.0f };
                const float oy[5] = { 0.0f, 0.0f, 0.0f, rOff, -rOff };
                for (int pi = 0; pi < 5; ++pi) {
                    float pa[3] = { pawnLoc.x + ox[pi], pawnLoc.y + oy[pi], floorZ + g_pl.curCylH * 0.5f };
                    float pb[3] = { pawnLoc.x + ox[pi], pawnLoc.y + oy[pi], floorZ + savedHeight * 2.0f + 12.0f };
                    float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                    uintptr_t ha = 0;
                    if (WorldWallSweep(pawn, pa, pb, fmaxf(effRad * 0.30f, 24.0f), hp, hn, &ht, &ha) && !IsMovablePropActor(ha)) {
                        float availH = (hp[2] - floorZ - 8.0f) * 0.5f;
                        wantH = fminf(wantH, fmaxf(availH, fmaxf(effRad, 260.0f)));
                    }
                }
            } else {
                float pa[3] = { pawnLoc.x, pawnLoc.y, floorZ + g_pl.curCylH * 0.5f };
                float pb[3] = { pawnLoc.x, pawnLoc.y, floorZ + savedHeight * 2.0f + 12.0f };
                float hp[3] = {}, hn[3] = {}, ht = 1.0f;
                uintptr_t ha = 0;
                if (WorldWallSweep(pawn, pa, pb, fminf(effRad * 0.85f, 16.0f), hp, hn, &ht, &ha) && !IsMovablePropActor(ha)) {
                    float availH = (hp[2] - floorZ - 6.0f) * 0.5f;
                    wantH = fminf(wantH, fmaxf(availH, savedHeight * 0.50f));
                }
            }
        }
        const float totalErr = fabsf(wantH - g_pl.curCylH);
        const bool isMpNow = EngineIsMultiplayer(pawn);
        const float startThresh = (bottomUp && isMpNow && climbing) ? 5.0f : (bottomUp ? 3.0f : 14.0f);
        const bool snapStanding = (wantH >= savedHeight - 0.5f && fabsf(g_pl.curCylH - savedHeight) >= 0.5f);
        if (totalErr >= startThresh || snapStanding) g_pl.cylResizing = true;
        float newH = g_pl.curCylH;
        if (g_pl.cylResizing) {
            const float maxStepH = 900.0f * dt;
            newH = g_pl.curCylH + fminf(fmaxf(wantH - g_pl.curCylH, -maxStepH), maxStepH);
            if (fabsf(wantH - newH) < 1.5f) {
                newH = wantH;
                g_pl.cylResizing = false;
            }
        }
        // Smooth per-frame steps at 72/90/120 Hz once transition begins; zero calls while standing/steady crouch!
        if (fabsf(newH - g_pl.curCylH) >= ((isMpNow && climbing) ? 1.5f : 0.25f)) {
            float oldH = g_pl.curCylH;
            float oldZ = pawnLoc.z;
            Vec3 preResizeLoc = pawnLoc;
            auto safeCylMove = [&](float dstZ) {
                float dst[3] = { pawnLoc.x, pawnLoc.y, dstZ };
                if (!ActorMoveChecked(pawn, dst)) return false;
                if (ReadVec(pawn + g_fp.location, locF)) {
                    float maxAllowedZ = fmaxf(dstZ, preResizeLoc.z) + 12.0f;
                    float dhErr = sqrtf((locF[0] - dst[0]) * (locF[0] - dst[0]) + (locF[1] - dst[1]) * (locF[1] - dst[1]));
                    if (locF[2] > maxAllowedZ || dhErr > 24.0f) {
                        float rev[3] = { preResizeLoc.x, preResizeLoc.y, preResizeLoc.z };
                        ActorMoveTo(pawn, rev);
                        return false;
                    }
                    pawnLoc = { locF[0], locF[1], locF[2] };
                } else {
                    pawnLoc.z = dstZ;
                }
                return true;
            };
            float dH = oldH - newH;   // > 0 when shrinking, < 0 when expanding
            if (dH < 0.0f) {
                // EXPANDING (standing up / un-tucking): MOVE UP FIRST so the bottom of the cylinder NEVER pokes below the floor!
                float grow = -dH;
                float dstZ = pawnLoc.z + (bottomUp ? -grow : grow);
                if (!bottomUp && hasGroundHit) dstZ = fmaxf(dstZ, groundHitZ + newH + 2.0f);
                dstZ = fminf(dstZ, pawnLoc.z + 32.0f);
                if (dstZ > pawnLoc.z + 0.2f) safeCylMove(dstZ);
                setCyl(curComp, effRad, newH);
                g_pl.curCylH = newH;
                if (bottomUp && dstZ < pawnLoc.z - 0.2f) safeCylMove(dstZ);
            } else {
                // SHRINKING: shrink cylinder FIRST, then shift UP (air/climb tuck, ceiling-checked!) or down strictly ABOVE groundHitZ + newH + 2 uu!
                setCyl(curComp, effRad, newH);
                g_pl.curCylH = newH;
                if (bottomUp) {
                    float dstZ = fminf(pawnLoc.z + dH, pawnLoc.z + 32.0f);
                    float cpa[3] = { pawnLoc.x, pawnLoc.y, pawnLoc.z + oldH * 0.5f };
                    float cpb[3] = { pawnLoc.x, pawnLoc.y, dstZ + newH + 6.0f };
                    float chp[3] = {}, chn[3] = {}, cht = 1.0f;
                    uintptr_t cha = 0;
                    if (WorldWallSweep(pawn, cpa, cpb, fminf(effRad * 0.85f, 16.0f), chp, chn, &cht, &cha) && !IsMovablePropActor(cha)) {
                        dstZ = fminf(dstZ, chp[2] - newH - 4.0f);
                    }
                    if (dstZ > pawnLoc.z + 0.25f) safeCylMove(dstZ);
                } else if (hasGroundHit) {
                    float dstZ = fmaxf(pawnLoc.z - dH, groundHitZ + newH + 2.0f);
                    if (fabsf(dstZ - pawnLoc.z) > 0.5f) safeCylMove(dstZ);
                }
            }
            if (bottomUp) {
                float dzApplied = pawnLoc.z - oldZ;
                float nextLift = g_pl.airCylLift + dzApplied;
                if (dH < 0.0f && fabsf(dzApplied) < 0.5f) {
                    // Feet were already on floor while expanding upward: smoothly bleed residual lift instead of snapping!
                    nextLift = fmaxf(g_pl.airCylLift - dt * 160.0f, 0.0f);
                }
                g_pl.airCylLift = fminf(fmaxf(nextLift, 0.0f), fmaxf(savedHeight - g_pl.curCylH, 0.0f));
            }
        }
        float shrinkNow = fmaxf(savedHeight - g_pl.curCylH, 0.0f);
        float targetDelta = 0.0f;
        if (bottomUp) {
            if (shrinkNow <= 0.5f && g_pl.airCylLift > 0.0f) {
                g_pl.airCylLift = fmaxf(g_pl.airCylLift - dt * 160.0f, 0.0f);
            } else {
                g_pl.airCylLift = fminf(fmaxf(g_pl.airCylLift, 0.0f), shrinkNow);
            }
            targetDelta = g_pl.airCylLift;
        } else {
            g_pl.airCylLift = fmaxf(g_pl.airCylLift - dt * 160.0f, 0.0f);
            if (shrinkNow > 0.5f && hasGroundHit) {
                float refOff = (g_pl.standFloorOff > 10.0f) ? g_pl.standFloorOff : savedHeight;
                float actualShift = pawnLoc.z - (groundHitZ + refOff);
                targetDelta = fminf(fmaxf(actualShift, -shrinkNow), 0.0f);
            } else {
                targetDelta = g_pl.airCylLift;
            }
        }
        // Apply actual measured cylinder center shift IMMEDIATELY (zero filter lag! Filtering a discrete
        // ActorMoveChecked teleport created a 60 ms mismatch between pawn.Location.z and eyes/hands!).
        // Compensate _MeshComponent.Translation.Z in MP Bruticus crouch so remote players see him duck cleanly
        if (runCrouchOnly) {
            float wantMeshDelta = fmaxf(savedHeight - g_pl.curCylH, 0.0f);
            float stepMesh = wantMeshDelta - g_pl.meshTransZApplied;
            if (fabsf(stepMesh) > 0.25f) {
                static int oRf = -2, oFm = -2, oTr = -2;
                if (oRf == -2) {
                    oRf = PropOffset("TransGame.TnPawn._RobotForm");
                    oFm = PropOffset("TransGame.TnTransformerForm._MeshComponent");
                    oTr = PropOffset("Engine.PrimitiveComponent.Translation");
                }
                uintptr_t rf = (oRf >= 0) ? ReadU32(pawn + oRf) : 0;
                uintptr_t mc = (rf && IsLiveObject(rf) && oFm >= 0) ? ReadU32(rf + oFm) : 0;
                if (mc && IsLiveObject(mc) && oTr >= 0) {
                    float tz = readF(mc + oTr + 8, 0.0f);
                    writeF(mc + oTr + 8, tz + stepMesh);
                    g_pl.meshTransZApplied = wantMeshDelta;
                }
            }
            g_pl.cylDelta = targetDelta;
        } else {
            g_pl.cylDelta = targetDelta;
        }
        if (fabsf(g_pl.cylDelta) < 0.2f) g_pl.cylDelta = 0.0f;
        g_plCylCenterDeltaUU.store(g_pl.cylDelta, std::memory_order_relaxed);
    }

    if (runCrouchOnly) {
        g_pl.prevPhys = phys;
        return;
    }

    // ---- C) Native TFOC Jump Physics (zero artificial charge-jump boost, air-momentum lock, or camera land-dip) ----
    g_pl.jumpMomentumActive = false;
    g_pl.peakCrouchRecent = 0.0f;
    if (inAir && !climbing) {
        if (-velF[2] > g_pl.peakFallSpeed) g_pl.peakFallSpeed = -velF[2];
    }
    if ((g_pl.prevPhys == 2 && onGround && g_pl.peakFallSpeed > 280.0f) && g_cfg.physWeight > 0.05f) {
        float impSpd = g_pl.peakFallSpeed;
        g_pl.peakFallSpeed = 0.0f;
        float hAmp = fminf(fmaxf(0.14f + (impSpd - 280.0f) / 1400.0f * massW, 0.14f), 0.45f);
        VRBuzz(0, hAmp, 0.035f);
        VRBuzz(1, hAmp, 0.035f);
        g_plLastLandTick.store(GetTickCount(), std::memory_order_relaxed);
    } else if (onGround) {
        g_pl.peakFallSpeed = 0.0f;
    }
    g_pl.landDip = 0.0f;
    g_pl.landVel = 0.0f;
    g_plLandDipUU.store(0.0f, std::memory_order_relaxed);
    g_pl.prevVelZ = velF[2];
    g_pl.prevPhys = phys;

    // ---- D) Original-Game Movement & Automatic Sprint Speed (full walk speed when aiming/firing, sprint speed when moving forward freely) ----
    const float hSpd = sqrtf(velF[0] * velF[0] + velF[1] * velF[1]);
    const bool abilityBurst = dashActive || (g_pl.origGroundSpeed > 100.0f && hSpd > g_pl.origGroundSpeed * 1.48f);
    const bool nativeCrouching = BodyPawnNativeCrouching(pawn);
    if (!climbing && !nativeCrouching && g_pl.origGroundSpeed > 100.0f && oGS > 0) {
        const float liveGS = readF(pawn + oGS, g_pl.origGroundSpeed);
        static int oPcFam2 = -2, oFamOn2 = -1;
        static uint32_t mFamOn2 = 0;
        if (oPcFam2 == -2) {
            oPcFam2 = PropOffset("TransGame.TnPlayerController._FineAimManager");
            oFamOn2 = PropOffset("TransGame.TnFineAimManager._FineAiming", &mFamOn2);
        }
        uintptr_t famPc = CameraPlayerController();
        uintptr_t pcFam2 = (oPcFam2 > 0 && famPc && IsLiveObject(famPc)) ? ReadU32(famPc + oPcFam2) : 0;
        const bool fineAimingNow = VRIsRightAimingADS() ||
            (pcFam2 && IsLiveObject(pcFam2) && oFamOn2 > 0 && mFamOn2 && (ReadU32(pcFam2 + oFamOn2) & mFamOn2) != 0);
        // Never slow down movement while aiming (ADS / LT): keep full standing speed!
        const bool vanillaSlowActive = !fineAimingNow && (liveGS > 50.0f && liveGS < g_pl.origGroundSpeed * 0.94f);
        const float sp01 = (EngineIsNetworkClient(pawn) || !g_cfg.bonelabSprint) ? 0.0f : fmaxf(VRBonelabSprint01(), g_pl.dbgSprint01);
        const float briskMult = (1.0f + (sprintMult - 1.0f) * sp01);
        if (!abilityBurst && !vanillaSlowActive) {
            const float targetGS = g_pl.origGroundSpeed * briskMult;
            if (fabsf(liveGS - targetGS) > 0.5f) writeF(pawn + oGS, targetGS);
            if (onGround && hSpd > g_pl.origGroundSpeed * 1.06f && now - g_pl.footHapticAt >= 330) {
                g_pl.footHapticAt = now;
                g_pl.footSide ^= 1;
                VRBuzz(g_pl.footSide, 0.06f * fminf(massW, 1.25f), 0.015f);
            }
        }
    }
    if (oAcc > 0 && g_pl.origAccelRate > 100.0f) {
        // Keep full crisp native AccelRate so left-stick movement never feels sluggish or smeared,
        // without clobbering intentional UE3 AccelRate == 0 (e.g. prone / pinned scenes)
        float liveAcc = 0.0f;
        if (ReadMem(pawn + oAcc, &liveAcc, 4) && isfinite(liveAcc) && liveAcc > 1.0f &&
            fabsf(liveAcc - g_pl.origAccelRate) > 0.5f)
            writeF(pawn + oAcc, g_pl.origAccelRate);
    }

    // ---- E) Subtle Horizontal Wall Pushback & Havok Prop Body-Shove (Bare-Hand Push-Up Vault Removed; Never on Bruticus/Grimlock!) ----
    if (g_pl.pushUpPhysActive) {
        if (oPhys > 0 && !climbing) {
            uint8_t falling = 2;
            SIZE_T w = 0;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + oPhys), &falling, 1, &w);
        }
        g_pl.pushUpPhysActive = false;
    }
    g_pl.pushUpTuck = 0.0f;
    const bool handsNearOrTwoHand = VRTwoHanded() ||
        (g_pl.wantHandValid[0] && g_pl.wantHandValid[1] &&
         CLen(CSub(g_pl.wantHandW[0], g_pl.wantHandW[1])) < 0.38f * ws);
    if (g_cfg.physPushback && !climbing && !dashActive && !jumpPadFlight && !plantBusy && !BodyNoVrMelee() && !handsNearOrTwoHand) {
        if (!isBrut && !isGrim) {
            Vec3 pushXY = {};
            const float deadXY = 0.14f * ws;
            for (int h = 0; h < 2; ++h) {
                const bool isGunHand = (h == 1 && !VRRightEmpty());
                if (isGunHand || PullHoldingProp(h)) continue;
                const float hx = g_pl.wantHandValid[h] ? (g_pl.wantHandW[h].x - locF[0]) : 0.0f;
                const float hy = g_pl.wantHandValid[h] ? (g_pl.wantHandW[h].y - locF[1]) : 0.0f;
                if (hx * hx + hy * hy <= (0.32f * ws) * (0.32f * ws)) continue;
                Vec3 wp = g_wallPush[h];
                float pl = CLen(wp);
                if (g_physHand[h].valid && g_physHand[h].touching && !IsPawnActor(g_physHand[h].hitActor) &&
                    now - g_physHand[h].lastTick <= 160 && pl > deadXY) {
                    float excess = (pl - deadXY) / pl;
                    pushXY.x += wp.x * excess;
                    pushXY.y += wp.y * excess;
                }
            }
            float pLen = sqrtf(pushXY.x * pushXY.x + pushXY.y * pushXY.y);
            if (pLen > 2.0f) {
                const float maxStepXY = 1.00f * ws * dt;
                Vec3 step = { pushXY.x * fminf(dt * 4.0f, 0.20f), pushXY.y * fminf(dt * 4.0f, 0.20f), 0.0f };
                float sXY = sqrtf(step.x * step.x + step.y * step.y);
                if (sXY > maxStepXY) { step.x *= maxStepXY / sXY; step.y *= maxStepXY / sXY; }
                movePawnSafe(pawnLoc, step, false);
            }
        }
        PullBodyShoveProps(pawn, locF, velF, effRad, massW);
    }
}

// Minimum-rotation deadzone for 3rd-person scripted/cutscene cameras (CameraMode==1 && viewTarget != pawn):
// Hard camera cuts snap cleanly to the new shot's framing, while small continuous pans / shake inside a single shot
// stay within the deadzone without spinning the player's head, pulling only by the minimal excess past the threshold.
static int CalmCutscene3PYaw(uintptr_t cam, const TPOV* pov, int eyeIdx)
{
    static int s_anchorYaw = 0;
    static float s_prevPos[3] = {};
    static int s_prevRawYaw = 0;
    static DWORD s_prevTick = 0;
    static bool s_active = false;
    bool is3PScene = false;
    if (g_cfg.cameraMode == 1 && g_fp.ready && cam) {
        uintptr_t vt = ReadU32(cam + g_fp.viewTarget);
        uintptr_t pc = g_pad.ready ? ReadU32(cam + g_pad.pcOwner) : 0;
        uintptr_t pawn = pc ? ReadU32(pc + g_fp.pawn) : 0;
        is3PScene = (pawn && vt && vt != pawn);
    }
    if (!is3PScene) { s_active = false; return -1; }
    const float deadzoneDeg = (g_cfg.cutsceneFollowBody && g_cfg.cutsceneFollowAngle > 0.5f)
                            ? fminf(fmaxf(g_cfg.cutsceneFollowAngle * 0.45f, 15.0f), 45.0f)
                            : 30.0f;
    if (eyeIdx == 0) {
        DWORD now = GetTickCount();
        float dx = pov->x - s_prevPos[0], dy = pov->y - s_prevPos[1], dz = pov->z - s_prevPos[2];
        float posJump = sqrtf(dx * dx + dy * dy + dz * dz);
        float rawDeltaDeg = fabsf((float)(short)(uint16_t)((pov->yaw - s_prevRawYaw) & 0xFFFF) * 360.0f / 65536.0f);
        if (!s_active || (now - s_prevTick > 600) || posJump > 120.0f || rawDeltaDeg > 35.0f) {
            s_anchorYaw = pov->yaw & 0xFFFF;
            s_active = true;
        } else {
            float errDeg = (float)(short)(uint16_t)((pov->yaw - s_anchorYaw) & 0xFFFF) * 360.0f / 65536.0f;
            if (fabsf(errDeg) > deadzoneDeg) {
                float minPullDeg = errDeg - (errDeg > 0.0f ? deadzoneDeg : -deadzoneDeg);
                s_anchorYaw = (s_anchorYaw + (int)(minPullDeg * 65536.0f / 360.0f)) & 0xFFFF;
            }
        }
        s_prevPos[0] = pov->x; s_prevPos[1] = pov->y; s_prevPos[2] = pov->z;
        s_prevRawYaw = pov->yaw & 0xFFFF;
        s_prevTick = now;
    }
    return s_anchorYaw;
}

// 6-face 90-degree cubemap capture state for creating authentic 360-degree VR menu room textures
static struct PanoCapState {
    bool active = false;
    bool hasPos = false;
    float x = 0, y = 0, z = 0, yawDeg = 0;
    int face = 0;
    int warmup = 0;
    char prefix[64] = {};
    TPOV drawPov = {};
    bool captureDraw = false;
} g_panoCap;

void CameraQueuePanoCap(const char* prefix, bool hasPos, float x, float y, float z, float yawDeg)
{
    if (!prefix || !*prefix) return;
    strncpy_s(g_panoCap.prefix, prefix, sizeof(g_panoCap.prefix) - 1);
    g_panoCap.hasPos = hasPos;
    g_panoCap.x = x; g_panoCap.y = y; g_panoCap.z = z;
    g_panoCap.yawDeg = yawDeg;
    g_panoCap.face = 0;
    g_panoCap.warmup = 3;
    g_panoCap.captureDraw = false;
    g_panoCap.active = true;
    Log("camera: panocap started '%s' (hasPos=%d %.0f %.0f %.0f yaw %.1f)",
        g_panoCap.prefix, hasPos ? 1 : 0, x, y, z, yawDeg);
}

static bool StepPanoCap(TPOV* pov)
{
    if (!g_panoCap.active || !pov) return false;
    if (!g_panoCap.hasPos) {
        g_panoCap.x = pov->x;
        g_panoCap.y = pov->y;
        g_panoCap.z = pov->z;
        g_panoCap.yawDeg = (float)(pov->yaw & 0xFFFF) * 360.0f / 65536.0f;
        g_panoCap.hasPos = true;
    }
    const int baseYaw = (int)lroundf(g_panoCap.yawDeg * 65536.0f / 360.0f);
    // Exact D3D11 cubemap faces matching menuroom.cpp sampleDir = float3(rd.x, rd.y, -rd.z):
    // 0: +X (Right), 1: -X (Left), 2: +Y (Up), 3: -Y (Down), 4: +Z_cube (Forward), 5: -Z_cube (Back)
    int pitch = 0, yaw = baseYaw;
    switch (g_panoCap.face) {
    case 0: yaw = (baseYaw + 16384) & 0xFFFF; break;
    case 1: yaw = (baseYaw - 16384) & 0xFFFF; break;
    case 2: pitch = 16350; break;
    case 3: pitch = -16350; break;
    case 4: break;
    case 5: yaw = (baseYaw + 32768) & 0xFFFF; break;
    default:
        g_panoCap.active = false;
        g_panoCap.captureDraw = false;
        return false;
    }
    TPOV p = { g_panoCap.x, g_panoCap.y, g_panoCap.z, pitch, yaw, 0, 90.0f };
    *pov = p;
    g_panoCap.drawPov = p;
    g_panoCap.captureDraw = (g_panoCap.warmup <= 0);
    if (g_panoCap.warmup > 0) {
        g_panoCap.warmup--;
    } else {
        char tag[80];
        sprintf_s(tag, "%s#%d", g_panoCap.prefix, g_panoCap.face);
        VRStartPanoCap(tag);
        if (++g_panoCap.face >= 6) {
            g_panoCap.warmup = 0;
        } else {
            g_panoCap.warmup = 2;
        }
    }
    return true;
}

static void HeldPov(const VREyeView& eye, TPOV& pov);

static void HeldPovScaled(const VREyeView& eye, TPOV& pov, float worldScale)
{
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    MatToRotator(Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw))), pov.pitch, pov.yaw, pov.roll);
    Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
    Vec3 w = Mul(body, Vec3{ off.x * worldScale, off.y * worldScale, off.z * worldScale });
    pov.x = g_base.x + w.x; pov.y = g_base.y + w.y; pov.z = g_base.z + w.z;
    pov.fov = eye.renderFovDeg;
}

bool PullEnsureLevelArrays(uintptr_t anyLevelActor);

static bool TryLiveFrontEndHangar(void* self, uintptr_t cam, TPOV* pov)
{
    static bool s_tried = false, s_failed = false, s_found = false;
    static int s_lastMapMode = 0, s_retries = 0;
    static uintptr_t s_lastCam = 0;
    static DWORD s_streamAt = 0, s_scanAt = 0;
    static float s_hangarPos[3] = { 260.0f, 0.0f, 300.0f };

    // Live 3D UI_CustomCharacter_m rotunda hangar on Main Menu (UI_FrontEnd_m) AND MP/Escalation lobbies (UI_Lobby_m / UI_Lobby_ESC_m).
    const bool ccForced = CustomCharActive() || GfxIsCustomCharMovieDrawn();
    const int mapMode = (!pov || !cam) ? 0 : (g_isLobbyOrCustomMap ? 2 : (g_isFrontEndMap ? 1 : 0));
    if ((g_cfg.menuRoomMode != 1 && !ccForced) || mapMode == 0 || !g_cfg.vrEnabled || !g_cfg.vrMode || MovieAnyPlaying() || g_panoCap.active) {
        if (mapMode == 0 || (g_cfg.menuRoomMode != 1 && !ccForced)) { s_tried = false; s_failed = false; s_found = false; s_lastMapMode = 0; s_lastCam = 0; s_retries = 0; s_streamAt = 0; s_scanAt = 0; }
        g_liveHangarActive = false;
        return false;
    }
    if (mapMode != s_lastMapMode || cam != s_lastCam) {
        s_lastMapMode = mapMode;
        s_lastCam = cam;
        s_tried = false; s_failed = false; s_found = false; s_streamAt = 0; s_scanAt = 0; s_retries = 0;
    }
    DWORD now = GetTickCount();
    if (s_failed) { g_liveHangarActive = false; return false; }

    auto scanHangar = [&]() -> bool {
        struct HangarScan { bool ok; } hs = { false };
        ForEachActor([](uintptr_t a, void* ctx) -> bool {
            auto& h = *(HangarScan*)ctx;
            char path[256] = "";
            if (!ObjPath(a, path, sizeof path)) return true;
            if (!strstr(path, "UI_CustomCharacter_m.")) return true;
            h.ok = true;
            return false;
        }, &hs);
        if (hs.ok) {
            s_hangarPos[0] = 260.0f; s_hangarPos[1] = 0.0f; s_hangarPos[2] = 300.0f;
            s_found = true;
            Log("camera: live 3D UI_CustomCharacter_m lobby hangar active at %.0f %.0f %.0f",
                s_hangarPos[0], s_hangarPos[1], s_hangarPos[2]);
        }
        return hs.ok;
    };

    PullEnsureLevelArrays(cam);
    if (!s_found) {
        if (!s_tried || now - s_scanAt >= 200) {
            s_scanAt = now;
            if (!scanHangar()) {
                const bool wantTry = !s_tried || (s_retries < 5 && (now - s_streamAt >= 1500));
                if (wantTry) {
                    static int oPcOwnFallback = -2;
                    if (oPcOwnFallback == -2) oPcOwnFallback = PropOffset("Engine.Camera.PCOwner");
                    int pcOwnOff = (g_pad.ready && g_pad.pcOwner >= 0) ? g_pad.pcOwner : oPcOwnFallback;
                    uintptr_t pc = (pcOwnOff > 0) ? ReadU32(cam + pcOwnOff) : 0;
                    if (pc && IsLiveObject(pc)) {
                        if (s_tried) s_retries++;
                        s_tried = true;
                        s_streamAt = now;
                        static int oWi = -2;
                        if (oWi == -2) oWi = PropOffset("Engine.Actor.WorldInfo");
                        uintptr_t wi = (oWi > 0) ? ReadU32(pc + oWi) : 0;
                        if (!wi && oWi > 0) wi = ReadU32(cam + oWi);
                        if (wi && IsLiveObject(wi)) {
                            EngineInjectStreamingLevel(wi, L"UI_CustomCharacter_m");
                        }
                        Log("camera: lobby live hangar - requesting streamlevel in UI_CustomCharacter_m (mapMode=%d, try=%d)", mapMode, s_retries + 1);
                        EngineConsoleCommand(pc, "streamlevel in UI_CustomCharacter_m");
                        PullEnsureLevelArrays(cam);
                        scanHangar();
                    }
                } else if (s_tried && (now - s_streamAt > 12000) && s_retries >= 5) {
                    s_failed = true;
                    Log("camera: live UI_CustomCharacter_m unavailable on this lobby -> D3D11 VR rotunda room active");
                }
            }
        }
        if (!s_found) { g_liveHangarActive = false; return false; }
    }

    if (!g_pairDraw || !GameSingleThreadRender()) { g_liveHangarActive = false; return false; }
    VREyeView eye, eye2;
    if (!VRBeginStereoPair(eye, eye2)) { g_liveHangarActive = false; return false; }
    float rawPos[3] = { pov ? pov->x : s_hangarPos[0], pov ? pov->y : s_hangarPos[1], pov ? pov->z : s_hangarPos[2] };
    float ccBase[3] = {}, ccYaw = 32768.0f, ccWs = 200.0f;
    TPOV l = *pov, r = *pov;
    if ((mapMode == 1 || mapMode == 2) && pov && CustomCharUpdateStereoCamera(rawPos, pov->pitch, pov->yaw, pov->roll, ccBase, ccYaw, ccWs)) {
        g_base.x = ccBase[0]; g_base.y = ccBase[1]; g_base.z = ccBase[2];
        g_bodyYaw = ccYaw;
        HeldPovScaled(eye, l, ccWs);
        HeldPovScaled(eye2, r, ccWs);
    } else {
        if (mapMode == 0 && CustomCharActive()) CustomCharDeactivate("left menu map");
        g_base.x = s_hangarPos[0]; g_base.y = s_hangarPos[1]; g_base.z = s_hangarPos[2];
        g_bodyYaw = 32768.0f;
        HeldPov(eye, l);
        HeldPov(eye2, r);
    }
    *pov = l;
    AcquireSRWLockExclusive(&g_povLock);
    g_headPov = l;
    ReleaseSRWLockExclusive(&g_povLock);
    g_pairPov[0] = l;
    g_pairPov[1] = r;
    g_pairCam = self;
    g_pairReady = true;
    g_liveHangarActive = true;
    return true;
}

static bool TryLiveFrontEndFromViewport()
{
    const bool ccForced = CustomCharActive() || GfxIsCustomCharMovieDrawn();
    if ((g_cfg.menuRoomMode != 1 && !ccForced) || !g_cfg.vrEnabled || !g_cfg.vrMode || MovieAnyPlaying() || g_panoCap.active) return false;
    if (CameraInGameplay()) return false;
    static uintptr_t s_vpCam = 0;
    static DWORD s_lastScanAt = 0;
    static int oPcCam = -2, oPcOwn = -2;
    if (oPcCam == -2) {
        oPcCam = PropOffset("Engine.PlayerController.PlayerCamera");
        oPcOwn = PropOffset("Engine.Camera.PCOwner");
    }
    uintptr_t cam = 0;
    if (g_curCam && IsLiveObject(g_curCam) && IsMenuCamera(g_curCam)) {
        cam = g_curCam;
    } else if (s_vpCam && IsLiveObject(s_vpCam) && IsMenuCamera(s_vpCam)) {
        cam = s_vpCam;
    } else {
        DWORD now = GetTickCount();
        if (now - s_lastScanAt >= 250) {
            s_lastScanAt = now;
            uintptr_t seed = (g_curCam && IsLiveObject(g_curCam)) ? g_curCam
                           : ((g_menuPC && IsLiveObject(g_menuPC)) ? g_menuPC
                           : ((g_lastSeenCam && IsLiveObject(g_lastSeenCam)) ? g_lastSeenCam : CameraPlayerController()));
            if (seed) PullEnsureLevelArrays(seed);
            struct Scan { uintptr_t cam; int pcCamOff; } sc = { 0, oPcCam };
            ForEachActor([](uintptr_t a, void* ctx) -> bool {
                auto& s = *(Scan*)ctx;
                char path[256] = "";
                if (!ObjPath(a, path, sizeof path)) return true;
                if (_strnicmp(path, "UI_FrontEnd", 11) && _strnicmp(path, "UI_Lobby", 8) && _strnicmp(path, "UI_CustomCharacter", 18)) return true;
                char cls[64] = "";
                ObjName(ObjClass(a), cls, sizeof cls);
                if (strstr(cls, "Camera")) {
                    s.cam = a;
                    return false;
                }
                if (s.pcCamOff > 0 && strstr(cls, "PlayerController")) {
                    uintptr_t c = ReadU32(a + s.pcCamOff);
                    if (c && IsLiveObject(c)) {
                        s.cam = c;
                        return false;
                    }
                }
                return true;
            }, &sc);
            if (sc.cam && IsMenuCamera(sc.cam)) {
                cam = sc.cam;
                s_vpCam = cam;
                Log("camera: viewport-driven menu hangar found camera %08X (fe=%d lobby=%d)",
                    (unsigned)cam, g_isFrontEndMap ? 1 : 0, g_isLobbyOrCustomMap ? 1 : 0);
            }
        }
    }
    if (!cam) return false;
    if (!g_isFrontEndMap && !g_isLobbyOrCustomMap) return false;
    if (oPcOwn > 0) {
        uintptr_t mpc = ReadU32(cam + oPcOwn);
        if (mpc && IsLiveObject(mpc)) g_menuPC = mpc;
    }
    TPOV dummyPov = { 260.0f, 0.0f, 300.0f, 0, 32768, 0, 90.0f };
    return TryLiveFrontEndHangar((void*)(cam + 0x10), cam, &dummyPov);
}

static bool IsLocalPlayerController(uintptr_t pc)
{
    if (!pc || !g_pad.ready) return true;
    static int playerOff = -2;
    static uintptr_t localCls = 0;
    if (playerOff == -2) playerOff = PropOffset("Engine.PlayerController.Player");
    if (!localCls) localCls = FindObject("Engine.LocalPlayer");
    if (playerOff < 0 || !localCls) return true;
    uintptr_t pl = ReadU32(pc + playerOff);
    if (!pl || !IsLiveObject(pl)) return false;
    return IsA(pl, localCls);
}

static void LogDeepStack(const char* tag, const void* spv);

// L09_FinalFight faction-switch vignettes stage TR_CharacterLogo_p.RB_Logo_STAT directly in front of the
// Matinee lens; collapse stereo disparity while visible so the insignia never causes double vision.
static bool CutsceneFactionLogoActive(const TPOV& rawPov)
{
    if (BossModeIsMatchActive()) return false;
    static uintptr_t s_logoMesh = 0, s_smCls = 0, s_logoWorld = 0;
    static uint32_t s_logoObjs = 0;
    static int s_compsOff = -2, s_smOff = -2, s_bHidOff = -2, s_cHidOff = -2;
    static uint32_t s_bHidMask = 0, s_cHidMask = 0;
    static DWORD s_meshTryAt = 0, s_scanAt = 0;
    static uintptr_t s_logoActors[4] = {}, s_logoComps[4] = {};
    static int s_logoN = 0;
    static bool s_wasActive = false;

    const DWORD now = GetTickCount();
    if (s_compsOff == -2) {
        s_compsOff = PropOffset("Engine.Actor.Components");
        s_smOff = PropOffset("Engine.StaticMeshComponent.StaticMesh");
        s_bHidOff = PropOffset("Engine.Actor.bHidden", &s_bHidMask);
        s_cHidOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &s_cHidMask);
        s_smCls = FindObject("Engine.StaticMeshComponent");
    }
    if (s_logoMesh && !IsLiveObject(s_logoMesh)) { s_logoMesh = 0; s_logoN = 0; }
    if (!s_logoMesh) {
        const uintptr_t curWorld = PullWorld();
        const uint32_t curObjs = ObjCount();
        if (curWorld != s_logoWorld || (curObjs != s_logoObjs && now - s_meshTryAt >= 4000u)) {
            s_logoWorld = curWorld;
            s_logoObjs = curObjs;
            s_meshTryAt = now;
            s_logoMesh = FindObject("TR_CharacterLogo_p.RB_Logo_STAT");
            s_logoN = 0;
        }
    }
    if (!s_logoMesh || !s_smCls || s_compsOff < 0 || s_smOff <= 0) {
        s_wasActive = false;
        return false;
    }
    if (now - s_scanAt >= 1500u) {
        s_scanAt = now;
        s_logoN = 0;
        struct LogoCtx {
            uintptr_t mesh, smCls;
            int compsOff, smOff;
            uintptr_t* actors;
            uintptr_t* comps;
            int* n;
        } ctx = { s_logoMesh, s_smCls, s_compsOff, s_smOff, s_logoActors, s_logoComps, &s_logoN };
        ForEachActor([](uintptr_t a, void* p) -> bool {
            LogoCtx& c = *(LogoCtx*)p;
            if (*c.n >= 4 || !a || !IsLiveObject(a)) return *c.n < 4;
            uint32_t arr[2] = {};
            if (!ReadMem(a + c.compsOff, arr, 8) || !arr[0] || arr[1] == 0 || arr[1] > 32) return true;
            uint32_t comps[32];
            if (!ReadMem(arr[0], comps, arr[1] * 4)) return true;
            for (uint32_t i = 0; i < arr[1]; ++i) {
                uintptr_t comp = comps[i];
                if (!comp || !IsLiveObject(comp) || !IsA(comp, c.smCls)) continue;
                if (ReadU32(comp + c.smOff) == c.mesh) {
                    c.actors[*c.n] = a;
                    c.comps[*c.n] = comp;
                    (*c.n)++;
                    break;
                }
            }
            return *c.n < 4;
        }, &ctx);
    }

    bool active = false;
    for (int i = 0; i < s_logoN; ++i) {
        uintptr_t a = s_logoActors[i], comp = s_logoComps[i];
        if (!a || !comp || !IsLiveObject(a) || !IsLiveObject(comp)) continue;
        if (s_bHidOff >= 0 && s_bHidMask && (ReadU32(a + s_bHidOff) & s_bHidMask)) continue;
        if (s_cHidOff > 0 && s_cHidMask && (ReadU32(comp + s_cHidOff) & s_cHidMask)) continue;
        float pos[3] = {};
        if (!ActorPos(a, pos)) continue;
        float dx = pos[0] - rawPov.x, dy = pos[1] - rawPov.y, dz = pos[2] - rawPov.z;
        if (dx * dx + dy * dy + dz * dz < 900.0f * 900.0f) {
            active = true;
            break;
        }
    }
    if (active != s_wasActive) {
        s_wasActive = active;
        Log("camera: L09 faction logo wipe %s", active ? "active -> mono convergence" : "finished");
    }
    return active;
}

static void __fastcall HookFillCameraCache(void* self, void* edx, TPOV* pov)
{
    uintptr_t cam = (uintptr_t)self - 0x10;
    if (cam && IsLiveObject(cam)) g_lastSeenCam = cam;
    if (g_pad.ready) {
        uintptr_t pcOwner = ReadU32(cam + g_pad.pcOwner);
        if (pcOwner && !IsLocalPlayerController(pcOwner)) {
            static uintptr_t s_loggedReject = 0;
            if (pcOwner != s_loggedReject) {
                s_loggedReject = pcOwner;
                char path[192] = "";
                ObjPath(cam, path, sizeof path);
                Log("camera: FillCameraCache skipped non-local pcOwner=%08X cam=%08X (%s)", (unsigned)pcOwner, (unsigned)cam, path);
            }
            g_origFill(self, edx, pov);
            return;
        }
    }
    g_curCam = cam;
    LARGE_INTEGER st;
    QueryPerformanceCounter(&st);
    g_gameTid = GetCurrentThreadId();
    UpdateNearClip();   // (follows the settings)
    g_fillsInDraw[g_drawingEye + 1]++;
    {
        static int stacks;
        if (stacks < 2 && g_drawingEye >= 0) { stacks++; LogDeepStack("camera update in a pair drawing", _AddressOfReturnAddress()); }
    }
    PreferGamepad(cam);
    if (StepPanoCap(pov)) {
        CustomCharDeactivate("pano cap");
        TryLiveFrontEndHangar(nullptr, 0, nullptr);
        g_pairCam = nullptr;
        g_pairReady = false;
        g_liveHangarActive = false;
        VRSetDrawEye(-1);
        g_origFill(self, edx, pov);
        return;
    }
    const bool gameplayCam = (pov && !IsMenuCamera(cam));
    if (gameplayCam) SceneSkipStep();
    // Run physical capsule resize/locomotion BEFORE FirstPerson() so any ActorMoveChecked Z-shift (crouch/stand/tuck)
    // is already applied to pawn.Location AND g_plCylCenterDeltaUU before eyes, hands, and g_pairMotionLocation sample it!
    uintptr_t prePawn = gameplayCam ? CameraFirstPersonPawn() : 0;
    if (prePawn) UpdateTightWallCollision(prePawn);
    if (gameplayCam) {
        CustomCharDeactivate("entered gameplay");
        TryLiveFrontEndHangar(nullptr, 0, nullptr);
        g_liveHangarActive = false;
        g_gameplayTick = GetTickCount();
        // Compensate UE3 LOD distance for wide VR FOV (~105 deg vs 70 deg flatscreen) so meshes don't pop to low-poly LODs up close
        if (g_pad.ready) {
            static int oLodDist = -2, oWi = -2, oAggLod = -1, oDropDet = -1;
            static uint32_t mAggLod = 0, mDropDet = 0;
            static uintptr_t s_lodPc = 0;
            if (oLodDist == -2) {
                oLodDist = PropOffset("Engine.PlayerController.LODDistanceFactor");
                oWi = PropOffset("Engine.Actor.WorldInfo");
                oAggLod = PropOffset("Engine.WorldInfo.bAggressiveLOD", &mAggLod);
                oDropDet = PropOffset("Engine.WorldInfo.bDropDetail", &mDropDet);
            }
            uintptr_t pc = ReadU32(cam + g_pad.pcOwner);
            if (pc && IsLiveObject(pc) && pc != s_lodPc) {
                s_lodPc = pc;
                if (oLodDist > 0) CamSafeWriteF(pc + oLodDist, 0.70f);
                uintptr_t wi = (oWi > 0) ? ReadU32(pc + oWi) : 0;
                if (wi && IsLiveObject(wi)) {
                    if (oAggLod > 0 && mAggLod) CamSafeWriteU32(wi + oAggLod, ReadU32(wi + oAggLod) & ~mAggLod);
                    if (oDropDet > 0 && mDropDet) CamSafeWriteU32(wi + oDropDet, ReadU32(wi + oDropDet) & ~mDropDet);
                }
                Log("camera: VR LOD compensation active (LODDistanceFactor=%.2f off=+%X, bAggressiveLOD=0, bDropDetail=0)",
                    oLodDist > 0 ? 0.70f : -1.0f, oLodDist);
            }
        }
        // Feed live 3D head position, right-axis, team, and lobby flag to proximity voice chat
        {
            float hp[3] = { pov->x, pov->y, pov->z };
            float yr = (float)(pov->yaw & 0xFFFF) * (6.2831853f / 65536.0f);
            float hr[3] = { -sinf(yr), cosf(yr), 0.0f };
            int team = NetTeamPref();
            if (team < 0) team = 255;
            NetSetLocalVoiceContext(hp, hr, team, CameraIsLobbyOrCustomMap());
        }
        if (g_fp.ready && g_pad.ready) {
            uintptr_t pc = ReadU32(cam + g_pad.pcOwner);
            if (pc && IsLiveObject(pc)) {
                g_aimPC = pc;
                uintptr_t pawn = ReadU32(pc + g_fp.pawn);
                if (pawn && IsLiveObject(pawn)) {
                    g_playerPawn = pawn;
                    g_playerPawnTick = GetTickCount();
                }
            }
        }
        VREyeView eye, eye2;
        if (g_pairDraw && GameSingleThreadRender()) {
            // both eyes this tick: the viewport is drawn twice (HookViewportDraw); the game itself sees the left eye
            if (VRBeginStereoPair(eye, eye2)) {
                TPOV l = *pov, r = *pov;
                bool first = FirstPerson(cam, &l, eye);
                if (first) {
                    FirstPerson(cam, &r, eye2);
                    g_cutTo3PGlide.active = false;
                } else {
                    TPOV rawL = l;
                    int calmYaw = CalmCutscene3PYaw(cam, &l, 0);
                    const bool logoWipe = CutsceneFactionLogoActive(rawL);
                    ApplyHead(&l, eye, calmYaw, logoWipe);
                    ApplyHead(&r, eye2, calmYaw, logoWipe);
                    if (g_cutTo3PGlide.active) {
                        DWORD nowG = GetTickCount();
                        float gdt = fminf(fmaxf((float)(nowG - g_cutTo3PGlide.lastTick) * 0.001f, 0.001f), 0.1f);
                        g_cutTo3PGlide.lastTick = nowG;
                        g_cutTo3PGlide.elapsed += gdt;
                        float u = fminf(g_cutTo3PGlide.elapsed / fmaxf(g_cutTo3PGlide.duration, 0.05f), 1.0f);
                        float s = u * u * (3.0f - 2.0f * u);
                        Vec3 tgtL = { l.x, l.y, l.z };
                        Vec3 blendL = CAdd(g_cutTo3PGlide.startEye, CScl(CSub(tgtL, g_cutTo3PGlide.startEye), s));
                        Vec3 deltaL = CSub(blendL, tgtL);
                        l.x += deltaL.x; l.y += deltaL.y; l.z += deltaL.z;
                        r.x += deltaL.x; r.y += deltaL.y; r.z += deltaL.z;
                        Vec3 dClear = CSub(blendL, g_cutTo3PGlide.startEye);
                        if (!g_cutTo3PGlide.clearedPuppet && (sqrtf(dClear.x*dClear.x + dClear.y*dClear.y + dClear.z*dClear.z) > 65.0f || u >= 0.35f)) {
                            g_cutTo3PGlide.clearedPuppet = true;
                            BodyClearPuppetUsed();
                        }
                        if (u >= 1.0f) {
                            g_cutTo3PGlide.active = false;
                            BodyClearPuppetUsed();
                        }
                    }
                    if (calmYaw >= 0) NoteCutscene3PFrame(rawL, eye, calmYaw);
                    // Store 3P pause anchor separately instead of clobbering g_bodyYaw/g_base on brief 1P dropouts
                    g_pauseYaw = (float)(l.yaw & 0xFFFF);
                    Mat3 bm = RotatorToMat(0, (int)g_pauseYaw & 0xFFFF, 0);
                    Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
                    Vec3 w = Mul(bm, Vec3{ off.x * kWorldScale, off.y * kWorldScale, off.z * kWorldScale });
                    g_pauseBase = { l.x - w.x, l.y - w.y, l.z - w.z };
                    g_hasPauseAnchor = true;
                }
                AcquireSRWLockExclusive(&g_povLock);
                g_headPov = l;
                ReleaseSRWLockExclusive(&g_povLock);
                *pov = l;
                g_pairPov[0] = l;
                g_pairPov[1] = r;
                g_pairCam = self;
                g_pairReady = true;
                g_lastPairTick = GetTickCount();
                g_lastPairFirst = first && !g_scene && !g_special;
                g_pairMotionPawn = first && !g_scene && !g_special && WeaponsRobotForm() && !WeaponsMountedTurret(g_fpPawn) ? g_fpPawn : 0;
                g_pairMotionLocation = g_basePawn;
            }
        } else if (VRBeginGameFrame(eye)) {
            g_singleEye = eye.eye;   // (StereoPerFrame=0: one eye this frame)
            VRSetDrawEye(g_singleEye);   // kept for the whole frame: the HUD is drawn outside the viewport draw here
            if (!FirstPerson(cam, pov, eye)) {
                TPOV rawP = *pov;
                int calmYaw = CalmCutscene3PYaw(cam, pov, eye.eye);
                const bool logoWipe = CutsceneFactionLogoActive(rawP);
                ApplyHead(pov, eye, calmYaw, logoWipe);
                if (eye.eye == 0 && calmYaw >= 0) NoteCutscene3PFrame(rawP, eye, calmYaw);
            }
            AcquireSRWLockExclusive(&g_povLock);
            g_headPov = *pov;   // (HookSetFromPOV: the robot faces the head)
            ReleaseSRWLockExclusive(&g_povLock);
        }
        if (!g_cfg.vrEnabled && pov) {
            BossModeUpdateLocalGrabPhysics();
            AcquireSRWLockExclusive(&g_povLock);
            g_headPov = *pov;
            ReleaseSRWLockExclusive(&g_povLock);
        }
    } else {
        InterlockedExchange(&g_sceneSkipAsk, 0);
        ResetCutsceneGlide();
        g_fpPawn = 0;
        g_playerPawn = 0;
        g_sceneShoot.store(false, std::memory_order_relaxed);
        g_sceneHands.store(false, std::memory_order_relaxed);
        g_pawnIsProne.store(false, std::memory_order_relaxed);
        g_comfortPitchDeg = 0.0f;
        g_lowHeadLatched = false;
        g_proneLastPawn = 0;
        g_fpTick = 0;
        g_aimValid = false;
        g_aimPC = 0;
        if (g_pad.ready && g_pad.pcOwner >= 0) {
            uintptr_t mpc = ReadU32(cam + g_pad.pcOwner);
            if (mpc && IsLiveObject(mpc)) g_menuPC = mpc;
        }
        g_pairMotionPawn = 0;
        g_singleEye = -1;
        VRSetDrawEye(-1);   // (menus, cutscenes: no eye drawing unless hybrid live hangar is active)
        if (!TryLiveFrontEndHangar(self, cam, pov)) {
            g_pairCam = nullptr;
            g_pairReady = false;
        }
    }
    StepTimed("view", st, kPerfView);
    if (uintptr_t pawn = CameraFirstPersonPawn()) {
        WeaponsUpdate(pawn);
        UpdateHealth(pawn);
        if (pawn != prePawn) UpdateTightWallCollision(pawn);
    } else {
        WeaponsUpdate(CameraPlayerPawn());
        UpdateHealth(0);
        UpdateTightWallCollision(0);
    }
    StepTimed("weapons", st, kPerfWeapons);
    {
        static bool s_netCdoTuned = false;
        const bool engReady = ObjCount() > 0 && !EngineInServerTravel();
        if (!s_netCdoTuned && engReady) {
            s_netCdoTuned = true;
            NetTuneEngineRates(true);
        }
        uintptr_t pPawn = CameraFirstPersonPawn();
        PullUpdate(pPawn);
        PullApplyRemoteProps();
        if (engReady) NetTuneEngineRates(false);
        PlantUpdate(pPawn);
        LeverUpdate(pPawn);
        DesignatorUpdate(pPawn);
        PullMarkToVR();
    }
    StepTimed("pull / grenades", st, kPerfPullGren);
    UIScanStep();
    StepTimed("ui scan", st, kPerfUi);
    if (!g_cfg.vrEnabled) {
        GfxBeginFrame();
        EngineFlushPendingCylinderRB();
    }
    GfxTick();
    StepTimed("gfx", st, kPerfGfx);
    g_origFill(self, edx, pov);
    StepTimed("the game's camera update", st);
}

// PC.Location/Rotation from the camera's POV: the aim instead of the head view.
typedef void(__fastcall* PFN_SetFromPOV)(void* self, void* edx, const TPOV* pov);
static PFN_SetFromPOV g_origSetFromPOV;
static void __fastcall HookSetFromPOV(void* self, void* edx, const TPOV* pov)
{
    TPOV controller;
    const bool cinNativeLeadIn = CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive() && !WeaponsMountedTurret(g_playerPawn);
    if (g_aimValid && !g_scene && !cinNativeLeadIn && !g_sceneShoot.load(std::memory_order_relaxed) && pov && (uintptr_t)self - 0x10 == g_aimPC) {
        if (WeaponsMountedTurret(g_playerPawn)) {
            controller = g_aimPov;
        } else if (WeaponsRobotForm() && !CameraSceneOn() && !CameraCinematic() && !CameraSpecialMove()) {
            controller = g_headPov; // native body/animation follows the head, never the gun hand
            if (g_dashMoveYawActive.load(std::memory_order_relaxed)) {
                controller.yaw = g_dashMoveYaw.load(std::memory_order_relaxed) & 0xFFFF;
            } else {
                float pv[2] = {}, lsx = 0.0f, lsy = 0.0f;
                CameraPawnHorizVel(pv);
                VRGetLeftStick(lsx, lsy);
                if ((pv[0] * pv[0] + pv[1] * pv[1] < 35.0f * 35.0f) && (lsx * lsx + lsy * lsy < 0.12f * 0.12f)) {
                    controller.yaw = (int)BodyCurrentVRBodyYaw() & 0xFFFF;
                }
            }
        } else {
            controller = g_aimPov;
        }
        controller.roll = 0;
        pov = &controller;
    } else if (pov && g_scene && (uintptr_t)self - 0x10 == g_scenePC && GetTickCount() - g_sceneGameTick < 250) {
        // Headset 2026-11-17, item 15 ("touching the stick by accident, the head starts turning right without end"):
        // in a first-person scene the PC got the head's view, and a pawn the player still drives faces the PC - but
        // the scene's view yaw is the pawn's (+ the face's turn, the line-up, the player's own stick turn): the pawn
        // turned after the view, the view after the pawn, for ever, as fast as the gap (a touch of the stick) made it.
        // The PC gets the game's own camera there (as without the mod; SceneLook turns that one to the gaze).
        static bool told;
        if (!told) { told = true; Log("camera: a first-person scene - the PC takes the game's own camera, not the head's view"); }
        pov = &g_sceneGamePov;
    }
    g_origSetFromPOV(self, edx, pov);
}

// GetCameraViewPoint: who asks (render or gameplay traces), logged by call stack signature.
typedef void(__fastcall* PFN_GetViewPoint)(void* self, void* edx, float* loc, int* rot);
static PFN_GetViewPoint g_origGetViewPoint;
static uintptr_t g_exeLo, g_exeHi;
struct Caller { uint32_t sig[4]; long n; DWORD tid; };
struct CallerTable { const char* name; Caller c[24]; volatile long n; };
static CallerTable g_cvpCallers = { "GetCameraViewPoint" }, g_pvpCallers = { "GetPlayerViewPoint" },
    g_cvpDraw = { "GetCameraViewPoint in the pair draw" }, g_pvpDraw = { "GetPlayerViewPoint in the pair draw" };
static SRWLOCK g_callerLock = SRWLOCK_INIT;

static bool LooksLikeReturn(uint32_t v)
{
    if (v < g_exeLo + 0x1000 || v >= g_exeHi) return false;
    __try {
        const uint8_t* p = (const uint8_t*)v;
        return p[-5] == 0xE8 || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) ||
               (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// debug: the exe return addresses on a stack (the first 24), to find who calls what
static void LogDeepStack(const char* tag, const void* spv)
{
    const uint32_t* sp = (const uint32_t*)spv;
    char buf[640];
    int len = sprintf_s(buf, "stack %s (thread %lu):", tag, GetCurrentThreadId());
    int k = 0;
    __try {
        for (int i = 0; i < 3000 && k < 24 && len < 600; i++)
            if (LooksLikeReturn(sp[i])) { len += sprintf_s(buf + len, sizeof buf - len, " +%X", sp[i] - (uint32_t)g_exeLo); k++; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    Log("%s", buf);
}

static void ScanStack(const uint32_t* sp, uint32_t sig[4])
{
    sig[0] = sp[0] - (uint32_t)g_exeLo;
    int k = 1;
    __try {
        for (int i = 3; i < 160 && k < 4; i++)
            if (LooksLikeReturn(sp[i])) sig[k++] = sp[i] - (uint32_t)g_exeLo;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static volatile bool g_callerTraceEnabled = false;
static void NoteCaller(CallerTable& t, const uint32_t* sp)
{
    if (!g_cfg.probeCamera && !g_callerTraceEnabled) return;
    uint32_t sig[4] = {};
    ScanStack(sp, sig);
    AcquireSRWLockExclusive(&g_callerLock);
    long n = t.n;
    int i = 0;
    for (; i < n; i++) if (!memcmp(t.c[i].sig, sig, sizeof sig)) break;
    if (i < n) t.c[i].n++;
    else if (n < 24) { memcpy(t.c[n].sig, sig, sizeof sig); t.c[n].n = 1; t.c[n].tid = GetCurrentThreadId(); t.n = n + 1; }
    ReleaseSRWLockExclusive(&g_callerLock);
}

static volatile uint32_t g_vpSub;   // debug: this caller (return address rva) gets the aim
void CameraDebugViewPointSub(uint32_t rva) { g_vpSub = rva; Log("camera: GetCameraViewPoint from +%X gets the aim", rva); }
// GetPlayerViewPoint from this return rva gets the steering aim (g_aimPov) in vehicle form, not the right hand's shot:
// +376A6A is the PC function exe+376A30, which writes the view point back into PC.Rotation - the car drives along
// it (user, 2026-11-15: "the head must steer, not the right controller"; MockXR: the car went where the right hand
// pointed and ignored the head). `vpsteer <rva>` changes it (debug).
static volatile uint32_t g_pvpSteer = 0x376A6A;
void CameraDebugSteerCaller(uint32_t rva) { g_pvpSteer = rva; Log("camera: GetPlayerViewPoint from +%X gets the steering aim", rva); }
// debug: the view point callers so far (reset: forget them, to see who asks from now on)
void CameraDebugCallers(bool reset)
{
    g_callerTraceEnabled = true;
    AcquireSRWLockExclusive(&g_callerLock);
    for (CallerTable* t : { &g_cvpCallers, &g_pvpCallers }) {
        if (reset) { t->n = 0; continue; }
        Log("camera: %s callers (%ld):", t->name, t->n);
        for (long i = 0; i < t->n; i++) {
            const Caller& c = t->c[i];
            Log("  ret +%X  <- +%X <- +%X <- +%X  x%ld  thread %lu", c.sig[0], c.sig[1], c.sig[2], c.sig[3], c.n, c.tid);
        }
    }
    ReleaseSRWLockExclusive(&g_callerLock);
    if (reset) Log("camera: view point callers forgotten");
}

static void __fastcall HookGetViewPoint(void* self, void* edx, float* loc, int* rot)
{
    g_origGetViewPoint(self, edx, loc, rot);
    if (g_drawPovOn) NoteCaller(g_cvpDraw, (const uint32_t*)_AddressOfReturnAddress());
    uint32_t from = (uint32_t)(uintptr_t)_ReturnAddress() - (uint32_t)g_exeLo;
    // (on a turret always: the aim is the barrels' line from the muzzle there, whatever ShotFromHand says)
    bool sub = g_vpSub && from == g_vpSub;
    // +2B4FC5 = main targeting trace (abilities / LOS checks follow head gaze; only grapple uses HookFindBestGrappleTarget)
    bool targeting = !sub && (from == kTargetingViewPointRet) &&
                     (WeaponsMountedTurret(g_playerPawn) || (g_shotMove >= 0 ? g_shotMove : g_cfg.shotFromHand)) &&
                     GetTickCount() - g_shotAimTick < 250 && (!g_scene || g_sceneShoot.load(std::memory_order_relaxed));
    if (sub && g_aimValid && loc && rot) {
        const TPOV& aim = g_vehicleShotValid ? g_vehicleShot : g_aimPov;
        loc[0] = aim.x; loc[1] = aim.y; loc[2] = aim.z;
        rot[0] = aim.pitch; rot[1] = aim.yaw; rot[2] = 0;
    } else if (targeting && g_aimValid && loc && rot) {
        const bool useHeadRot = !WeaponsTankForm() && !WeaponsTRexForm() &&
                                (VRRightEmpty() || (BodyRightHandFree() && !VRDesignatorOn())) &&
                                !WeaponsMountedTurret(g_playerPawn) && !g_vehicleShotValid;
        const TPOV& aim = useHeadRot ? g_headPov : (g_vehicleShotValid ? g_vehicleShot : g_aimPov);
        loc[0] = aim.x; loc[1] = aim.y; loc[2] = aim.z;
        rot[0] = aim.pitch; rot[1] = aim.yaw; rot[2] = 0;
    }
    if (CameraOwnsTurning()) NoteCaller(g_cvpCallers, (const uint32_t*)_AddressOfReturnAddress());
}

// PlayerController GetPlayerViewPoint (vtable +0x2C4): __thiscall, this = PC + 0x10, (FVector*, FRotator*), ret 8 -
// returns PC.Location/Rotation (= the aim, see HookSetFromPOV) while the PC has a camera, else asks the base class.
// The render asks it too, from script, once per frame: the stacks in g_headStacks (return rvas, 0 = any) get the
// head view instead. Weapons ask it from script as well (other stacks), so only the full stack is matched.
typedef void(__fastcall* PFN_PlayerViewPoint)(void* self, void* edx, float* loc, int* rot);
static PFN_PlayerViewPoint g_origPlayerViewPoint;
static uint32_t g_headStacks[4][4] = { { 0x59CE3E, 0x697168, 0x1DC2FC, 0x3C5A32 } };
void CameraDebugHeadStack(int i, const uint32_t sig[4])
{
    if (i < 0 || i >= 4) return;
    memcpy(g_headStacks[i], sig, sizeof g_headStacks[i]);
    Log("camera: GetPlayerViewPoint from +%X <- +%X <- +%X <- +%X gets the head view (slot %d)", sig[0], sig[1], sig[2], sig[3], i);
}

static bool IsHeadStack(const void* retAddr, int maxSig = 8)
{
    const uint32_t* sp = (const uint32_t*)retAddr;
    const uint32_t first = sp[0] - (uint32_t)g_exeLo;
    bool anyFirst = false;
    for (const uint32_t* h : g_headStacks) {
        if (h[0] && h[0] == first) { anyFirst = true; break; }
    }
    if (!anyFirst) return false;
    uint32_t sig[32] = {};
    if (maxSig > 32) maxSig = 32;
    int n = 1;
    sig[0] = first;
    __try {
        for (int i = 3; i < 400 && n < maxSig; i++)
            if (LooksLikeReturn(sp[i])) sig[n++] = sp[i] - (uint32_t)g_exeLo;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    for (const uint32_t* h : g_headStacks) {
        if (!h[0] || h[0] != sig[0]) continue;
        int k = 1;
        for (int j = 1; j < n && k < 4; j++)
            if (!h[k] || h[k] == sig[j]) k++;
        while (k < 4 && !h[k]) k++;
        if (k == 4) return true;
    }
    return false;
}

static PFN_PlayerViewPoint g_origSurvivalPlayerViewPoint = nullptr;
static const uint32_t kSurvivalPlayerViewPointRva = 0x3066B0;
static thread_local bool g_inSurvivalPvp = false;

static void ApplyPlayerViewPointOverride(void* self, float* loc, int* rot, const void* retAddrPtr)
{
    const uint32_t* sp = (const uint32_t*)retAddrPtr;
    if (g_drawPovOn) NoteCaller(g_pvpDraw, sp);
    if (g_drawPovOn) {
        if (loc && rot && IsHeadStack(retAddrPtr, 32)) {
            static int logged;
            if (logged < 6) {
                logged++;
                Log("camera: pair view point: was %.1f %.1f %.1f rot %d %d %d -> %.1f %.1f %.1f rot %d %d %d", loc[0], loc[1], loc[2],
                    rot[0], rot[1], rot[2], g_drawPov.x, g_drawPov.y, g_drawPov.z, g_drawPov.pitch, g_drawPov.yaw, g_drawPov.roll);
            }
            g_drawPovCalls++;
            loc[0] = g_drawPov.x; loc[1] = g_drawPov.y; loc[2] = g_drawPov.z;
            rot[0] = g_drawPov.pitch; rot[1] = g_drawPov.yaw; rot[2] = g_drawPov.roll;
        }
        return; // Never fall through to weapon-aim g_aimPov during a stereo eye draw!
    }
    if (!CameraOwnsTurning()) return;
    NoteCaller(g_pvpCallers, sp);
    if (!g_aimValid || (uintptr_t)self - 0x10 != g_aimPC || !loc || !rot) return;
    if (IsHeadStack(retAddrPtr)) {
        loc[0] = g_headPov.x; loc[1] = g_headPov.y; loc[2] = g_headPov.z;
        rot[0] = g_headPov.pitch; rot[1] = g_headPov.yaw; rot[2] = g_headPov.roll;
    } else if ((!g_scene || g_sceneShoot.load(std::memory_order_relaxed)) && !g_special) {
        const uint32_t pvpFrom = sp[0] - (uint32_t)g_exeLo;
        const bool steer = g_pvpSteer && pvpFrom == g_pvpSteer;
        // Abilities/LOS checks (including L05 Soundwave Laserbeak SeqEvent_LOS +3D1DFC / +25E07D) follow head gaze;
        // ONLY grapple (HookFindBestGrappleTarget), DesignatorOn(), mounted turrets, tanks/T-Rex, and weapons follow hand aim.
        const bool losCaller = (pvpFrom == 0x3D1DFCu || pvpFrom == 0x25E07Du);
        const bool handFree = VRRightEmpty() || (BodyRightHandFree() && !VRDesignatorOn());
        const bool robotSteerHead = steer && WeaponsRobotForm() && !WeaponsMountedTurret(g_playerPawn) && !g_vehicleShotValid;
        const bool useHeadRot = losCaller || robotSteerHead ||
                                (!steer && !WeaponsTankForm() && !WeaponsTRexForm() && handFree && !WeaponsMountedTurret(g_playerPawn) && !g_vehicleShotValid);
        const TPOV& shot = useHeadRot ? g_headPov : (g_vehicleShotValid && !steer && !WeaponsTRexForm() && !WeaponsMountedTurret(g_playerPawn) ? g_vehicleShot : g_aimPov);
        loc[0] = shot.x; loc[1] = shot.y; loc[2] = shot.z;
        rot[0] = shot.pitch; rot[1] = shot.yaw; rot[2] = 0;
    }
}

static void __fastcall HookPlayerViewPoint(void* self, void* edx, float* loc, int* rot)
{
    g_origPlayerViewPoint(self, edx, loc, rot);
    if (g_inSurvivalPvp) return;
    ApplyPlayerViewPointOverride(self, loc, rot, _AddressOfReturnAddress());
}

static void __fastcall HookSurvivalPlayerViewPoint(void* self, void* edx, float* loc, int* rot)
{
    g_inSurvivalPvp = true;
    g_origSurvivalPlayerViewPoint(self, edx, loc, rot);
    g_inSurvivalPvp = false;
    ApplyPlayerViewPointOverride(self, loc, rot, _AddressOfReturnAddress());
}

// UTnGrappler::FindBestGrappleTarget (exe+0x208C50) directly reads PC->Location (+0xE4) & PC->Rotation (+0xF0),
// which HookSetFromPOV keeps on head gaze so the robot body faces where you look. Temporarily substitute the
// weapon/hand aim ray (g_aimPov) for the duration of this call so grapple hook lock-on & marker strictly follow
// weapon direction (never requiring head gaze!).
typedef void*(__fastcall* PFN_FindBestGrapple)(void* self, void* edx);
static PFN_FindBestGrapple g_origFindBestGrapple;
static void* __fastcall HookFindBestGrappleTarget(void* self, void* edx)
{
    uintptr_t pc = 0;
    float savedLoc[3] = {};
    int savedRot[3] = {};
    bool swapped = false;
    bool usedHeadRot = true;
    if (self && g_aimValid && !g_scene && !WeaponsMountedTurret(g_playerPawn) && g_aimPC && g_playerPawn) {
        uintptr_t ownerPawn = ReadU32((uintptr_t)self + 0x20);
        if (ownerPawn == g_playerPawn) {
            uintptr_t ctrl = ReadU32(ownerPawn + 0x1DC);
            if (ctrl == g_aimPC) {
                pc = ctrl;
                usedHeadRot = !WeaponsTankForm() && !WeaponsTRexForm() &&
                              (VRRightEmpty() || (BodyRightHandFree() && !VRDesignatorOn())) &&
                              !g_vehicleShotValid;
                const TPOV& aim = usedHeadRot ? g_headPov : (g_vehicleShotValid ? g_vehicleShot : g_aimPov);
                __try {
                    float* loc = (float*)(pc + 0xE4);
                    int* rot = (int*)(pc + 0xF0);
                    savedLoc[0] = loc[0]; savedLoc[1] = loc[1]; savedLoc[2] = loc[2];
                    savedRot[0] = rot[0]; savedRot[1] = rot[1]; savedRot[2] = rot[2];
                    loc[0] = aim.x; loc[1] = aim.y; loc[2] = aim.z;
                    rot[0] = aim.pitch; rot[1] = aim.yaw; rot[2] = 0;
                    swapped = true;
                } __except (EXCEPTION_EXECUTE_HANDLER) { swapped = false; }
            }
        }
    }
    void* res = g_origFindBestGrapple(self, edx);
    int passUsed = 1;
    if ((uintptr_t)res <= 0x10u && swapped && !usedHeadRot) {
        __try {
            float* loc = (float*)(pc + 0xE4);
            int* rot = (int*)(pc + 0xF0);
            loc[0] = g_headPov.x; loc[1] = g_headPov.y; loc[2] = g_headPov.z;
            rot[0] = g_headPov.pitch; rot[1] = g_headPov.yaw; rot[2] = 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        res = g_origFindBestGrapple(self, edx);
        passUsed = 2;
    }
    if (swapped) {
        uintptr_t lockedTgt = ((uintptr_t)res > 0x10u) ? ((uintptr_t)res - 0x10u) : 0;
        static uintptr_t s_lastGrappleTgt = 0;
        if (lockedTgt != s_lastGrappleTgt) {
            s_lastGrappleTgt = lockedTgt;
            if (lockedTgt) {
                char gn[96] = "?";
                ObjName(lockedTgt, gn, sizeof gn);
                Log("camera: grapple lock target -> %08X %s (pass=%d head=%d)", (unsigned)lockedTgt, gn, passUsed, usedHeadRot ? 1 : 0);
            } else {
                Log("camera: grapple lock target -> none");
            }
        }
        __try {
            float* loc = (float*)(pc + 0xE4);
            int* rot = (int*)(pc + 0xF0);
            loc[0] = savedLoc[0]; loc[1] = savedLoc[1]; loc[2] = savedLoc[2];
            rot[0] = savedRot[0]; rot[1] = savedRot[1]; rot[2] = savedRot[2];
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return res;
}

// Both eyes per game tick. At the end of the engine tick, RedrawViewports (exe+0x8FFDA0) tail-calls FViewport::Draw
// (exe+0x169C90, __thiscall, no arguments): begin drawing, ViewportClient->Draw (the scene, its view point from
// GetPlayerViewPoint above), end drawing + Present (with SingleThreadRender all of it right here on the game thread).
// With a stereo pair it runs twice from the exact same game state: the left-eye view, then the right-eye view;
// each Present hands its image to that eye (vr.cpp), the second one submits the pair to the headset.
static const uint32_t kViewportDrawRva = 0x169C90;
typedef void(__fastcall* PFN_ViewportDraw)(void* viewport, void* edx);
static PFN_ViewportDraw g_origViewportDraw;
// The right eye gets its own FSceneViewState (like TWFC-VR): with one shared state the second draw of the tick sees the
// first eye's view as "last frame" - motion blur and temporal effects smear the picture, occlusion queries flicker.
// LocalPlayer.ViewState is swapped for the right eye's draw; LastViewLocation is saved and restored around it.
static const uintptr_t kAppMallocRva = 0x59E490;        // appMalloc(size, align), cdecl
static const uintptr_t kViewStateCtorRva = 0x5F8C70;    // FSceneViewState::FSceneViewState(), thiscall
static void* g_rightViewState;
static uint8_t g_rightLastLoc[12];
static uintptr_t RightEyeLocalPlayer()
{
    static int pcPlayer = -2, viewState = -2, lastLoc = -2;
    if (pcPlayer == -2) {
        if (ObjCount() < 1000) return 0;   // wait for GObjects scan before caching offsets
        pcPlayer = PropOffset("Engine.PlayerController.Player");
        viewState = PropOffset("Engine.LocalPlayer.ViewState");
        lastLoc = PropOffset("Engine.LocalPlayer.LastViewLocation");
        Log("camera: PlayerController.Player +%X, LocalPlayer.ViewState +%X, LastViewLocation +%X", pcPlayer, viewState, lastLoc);
        if (viewState != 0x7C || lastLoc != 0x88) { Log("camera: unexpected LocalPlayer layout - one view state for both eyes"); pcPlayer = -1; }
    }
    uintptr_t camObj = g_pairCam ? ((uintptr_t)g_pairCam - 0x10) : 0;
    if (pcPlayer < 0 || !camObj || !IsLiveObject(camObj) || g_pad.pcOwner < 0) return 0;
    uintptr_t pc = ReadU32(camObj + g_pad.pcOwner);   // FillCameraCache's this is the camera + 0x10
    if (!pc || !IsLiveObject(pc)) return 0;
    uintptr_t lp = ReadU32(pc + pcPlayer);
    return (lp && IsLiveObject(lp)) ? lp : 0;
}
static void* RightViewState()
{
    if (g_rightViewState) return g_rightViewState;
    static bool failed;
    if (failed) return nullptr;
    uint8_t* exe = (uint8_t*)GetModuleHandleW(nullptr);
    static const uint8_t ctorStart[] = { 0x6A, 0xFF, 0x68 };
    static const uint8_t mallocStart[] = { 0x8B, 0x0D };
    if (memcmp(exe + kViewStateCtorRva, ctorStart, 3) || memcmp(exe + kAppMallocRva, mallocStart, 2)) {
        failed = true; Log("camera: FSceneViewState constructor not found - one view state for both eyes"); return nullptr;
    }
    auto appMalloc = (void*(__cdecl*)(uint32_t, uint32_t))(exe + kAppMallocRva);
    auto ctor = (void*(__fastcall*)(void*, void*))(exe + kViewStateCtorRva);
    void* mem = appMalloc(0x220, 0x40);
    if (!mem) { failed = true; return nullptr; }
    g_rightViewState = ctor(mem, nullptr);
    Log("camera: right eye view state %p", g_rightViewState);
    return g_rightViewState;
}

// [VR] MenuInWorld (the user, 2026-11-16: "the world of the game not disappearing" at the Teletraan, "the game's menu
// working"): a menu that pauses the game (the Teletraan-1 store, the pause menu) stops the camera updates, and with
// them the stereo pairs - the whole back buffer went to the flat theater screen. Now the frozen world goes on being
// drawn in stereo from the moving head: the eye base and the body's turn as the last pair left them, the head live
// (the first-person formula, FirstPerson's end). The menu goes on the HUD panel (vr.cpp: at the store's console, before
// the eyes for the other menus). Only straight from first-person play (a pair less than 3 s before: the UI scan may
// take that long to see a new menu), and never in a scene.
bool CameraHeldPair() { return g_held; }

// The menus' own look of the paused world, made for the flat screen behind the menu: while the store's or the pause
// menu's movie is open the game overrides the local player's post-process settings (LocalPlayer.
// bOverridePostProcessSettings: a depth of field with a 64 kernel and focus 0 - everything blurred; found in MockXR,
// 2026-11-16) and puts its chain's material (UI_GFxStore_p.StorePostProcess / UI_GFxPause_p.PauseMenuPostProcess
// MaterialEffect_3407: dark outlines) first into the player's chain. In the held world both are off: the world stays as
// it is (the user: "at most let the game dim the background a little" - the player chain's SceneMultiplier did not dim
// it, MockXR). The material is put back when the hold ends; the override is the game's to clear (it does when the menu
// closes - putting it back then would blur the world for good).
struct MenuLookSaved { uintptr_t effect; uintptr_t cls; uint32_t name04; uint32_t idx18; int field; uint32_t mask; uint32_t was; };
static std::vector<MenuLookSaved> g_menuLook;
static uintptr_t g_menuLookWorld = 0;
static int g_lpOverride = -2;
static uint32_t g_lpOverrideMask;
static void MenuOverrideOff()   // (every held frame: the menu may set it again)
{
    if (g_lpOverride == -2) {
        g_lpOverride = PropOffset("Engine.LocalPlayer.bOverridePostProcessSettings", &g_lpOverrideMask);
        Log("camera: LocalPlayer.bOverridePostProcessSettings +%X/%X", g_lpOverride, g_lpOverrideMask);
    }
    uintptr_t lp = RightEyeLocalPlayer();
    bool ok = false;
    uint32_t v = (lp && g_lpOverride >= 0 && g_lpOverrideMask) ? ReadU32(lp + g_lpOverride, &ok) : 0;
    if (!ok || !(v & g_lpOverrideMask)) return;
    *(volatile uint32_t*)(lp + g_lpOverride) = v & ~g_lpOverrideMask;
    static DWORD said;
    if (GetTickCount() - said > 2000) { said = GetTickCount(); Log("camera: the menu's post-process override (its blur) off"); }
}
static void MenuLookOff(bool off)
{
    static int effectsOff = -2, showOff;
    static uint32_t showMask;
    uintptr_t curWorld = CameraPlayerController();
    if (curWorld == g_menuLookWorld) {
        for (auto& m : g_menuLook) {   // (back as it was, also before turning it off again)
            if (!SameLiveObject(m.effect, m.cls, m.name04, m.idx18)) continue;
            bool ok = false;
            uint32_t cur = ReadU32(m.effect + m.field, &ok);
            if (ok) *(volatile uint32_t*)(m.effect + m.field) = (cur & ~m.mask) | (m.was & m.mask);
        }
    }
    g_menuLook.clear();
    g_menuLookWorld = curWorld;
    if (!off) return;
    if (effectsOff == -2) {
        effectsOff = PropOffset("Engine.PostProcessChain.Effects");
        showOff = PropOffset("Engine.PostProcessEffect.bShowInGame", &showMask);
        Log("camera: post-process Effects +%X, bShowInGame +%X/%X", effectsOff, showOff, showMask);
    }
    MenuOverrideOff();
    if (effectsOff < 0 || showOff < 0 || !showMask) return;
    static const char* const kChains[] = { "UI_GFxStore_p.StorePostProcess", "UI_GFxPause_p.PauseMenuPostProcess" };
    // (kept from the last hold, checked by its path: each lookup is a scan of all objects, 125 ms - a hitch of 250 ms
    // at every menu's start; one not found is looked for again a minute later)
    static uintptr_t s_chain[2];
    static DWORD s_missAt[2];
    for (int ci = 0; ci < 2; ci++) {
        const char* path = kChains[ci];
        char at[128];
        uintptr_t chain = s_chain[ci];
        if (chain && (!ObjPath(chain, at, sizeof at) || strcmp(at, path))) chain = s_chain[ci] = 0;
        if (!chain && (!s_missAt[ci] || GetTickCount() - s_missAt[ci] > 300000)) {
            chain = s_chain[ci] = FindObject(path);
            s_missAt[ci] = chain ? 0 : (GetTickCount() | 1);
        }
        bool ok = false;
        uint32_t data = chain ? ReadU32(chain + effectsOff, &ok) : 0, n = ok ? ReadU32(chain + effectsOff + 4, &ok) : 0;
        if (!ok || !data || n > 16) continue;
        for (uint32_t i = 0; i < n; i++) {
            uintptr_t e = ReadU32(data + i * 4, &ok);
            char cls[64] = "";
            if (!ok || !e || !ObjName(ObjClass(e), cls, sizeof cls)) continue;
            auto set = [&](int field, uint32_t mask, uint32_t v) {
                bool rd = false;
                uint32_t was = field >= 0 ? ReadU32(e + field, &rd) : 0;
                if (!rd) return;
                g_menuLook.push_back({ e, ObjClass(e), ReadU32(e + 0x04), ReadU32(e + 0x18), field, mask, was });
                CamSafeWriteU32(e + field, v);
            };
            if (!strcmp(cls, "MaterialEffect")) set(showOff, showMask, ReadU32(e + showOff) & ~showMask);
        }
    }
    Log("camera: the menus' look of the world off (%d materials)", (int)g_menuLook.size());
}

// The Teletraan-1 store's screen (vr.cpp, [VR] StoreScreen): on the first surface the eyes meet going to the store at
// eye height (its console), StoreScreenAt's first value before it (UU), the second to the right, the third up from
// the eyes. Placed once a hold starts (the world does not move under it).
static bool g_storeScreenOn;
static float g_storeScreenW[3];
bool CameraStoreScreen(float w[3])
{
    if (!g_held || !g_storeScreenOn) return false;
    memcpy(w, g_storeScreenW, sizeof g_storeScreenW);
    return true;
}
static void PlaceStoreScreen()
{
    g_storeScreenOn = false;
    float at[3];
    int yaw;
    if (!g_cfg.storeScreen || !StoreInUseAt(at, yaw)) return;
    const float* o = g_cfg.storeScreenAt;
    float dx = at[0] - g_base.x, dy = at[1] - g_base.y, len = sqrtf(dx * dx + dy * dy);
    if (len < 1.0f) return;
    dx /= len; dy /= len;
    float z = g_base.z + o[2];
    float a[3] = { g_base.x, g_base.y, z }, b[3] = { at[0] + dx * 200.0f, at[1] + dy * 200.0f, z }, h[3];
    float dist = len;   // (nothing in the way: over the store's origin)
    bool hit = WorldLineHit(CameraFirstPersonPawn(), a, b, h, nullptr, 0x228bfu);
    if (hit) dist = sqrtf((h[0] - a[0]) * (h[0] - a[0]) + (h[1] - a[1]) * (h[1] - a[1]));
    float surface = dist;
    dist = std::max(dist - o[0], 60.0f);
    g_storeScreenW[0] = g_base.x + dx * dist - dy * o[1];
    g_storeScreenW[1] = g_base.y + dy * dist + dx * o[1];
    g_storeScreenW[2] = z;
    g_storeScreenOn = true;
    Log("camera: the store's screen %.0f UU from the eyes (%s %.0f away; the store %.0f)", dist, hit ? "a surface" : "nothing hit, the store",
        surface, len);
}

// The game paused (WorldInfo.Pauser set: the pause menu, the store). The pause menu's movie is new each time and the
// UI scan (ui.cpp) found it only 1.1-1.3 s after Menu (the user's headset log of 2026-11-17): until then the paused
// frame went to the flat screen - the user's item 5, "first it shows full screen, the world and the menu only 1-2 s
// later". The pause itself is set with the menu: the hold starts on it at once.
static bool GamePaused()
{
    static int offWI = -1, offPauser = -1;
    static DWORD triedAt;
    if ((offWI < 0 || offPauser < 0) && (!triedAt || GetTickCount() - triedAt > 5000)) {
        triedAt = GetTickCount() | 1;
        offWI = PropOffset("Engine.Actor.WorldInfo");
        offPauser = PropOffset("Engine.WorldInfo.Pauser");
        Log("camera: Actor.WorldInfo +%X, WorldInfo.Pauser +%X", offWI, offPauser);
    }
    if (offPauser < 0) return false;
    uintptr_t pc = CameraPlayerController();
    if (offWI < 0 || !pc) return false;
    bool ok = false;
    uintptr_t wi = ReadU32(pc + offWI, &ok);
    return ok && wi && IsLiveObject(wi) && ReadU32(wi + offPauser, &ok) && ok;
}

static bool g_mpMenuLookOff = false;

static bool HeldPairWanted(bool playPair = false)
{
    bool want = g_cfg.menuInWorld && g_pairDraw && g_pairCam && !CameraInGameplay() && !g_liveHangarActive &&
                !MovieAnyPlaying() && GameSingleThreadRender() && GetCurrentThreadId() == g_gameTid &&
                (g_held || GetTickCount() - g_lastPairTick < 3000);
    if (want) {
        UIScanStep();   // (it runs in the camera update: stopped too - a menu opened in the pause is found here)
        bool menu = StoreInUse() || UIMenuCapturesInput();
        want = menu || GamePaused();
        if (want && !menu && !g_held) Log("camera: the game paused - held before its menu is found");
    }
    if (want != g_held) {
        g_held = want;
        g_mpMenuLookOff = false;
        Log("camera: %s", want ? "a menu paused the game: the world held in stereo around the head" :
                          playPair ? "the held world let go (a pair of play came)" : "the held world let go");
        MenuLookOff(want);
        if (want) PlaceStoreScreen();
        else g_storeScreenOn = false;
    }
    if (want) MenuOverrideOff();
    if (want && !g_storeScreenOn && g_cfg.storeScreen && StoreInUse()) {   // (the store's users filled a moment after its menu took the pad)
        static DWORD tryAt;
        if (GetTickCount() - tryAt > 250) { tryAt = GetTickCount(); PlaceStoreScreen(); }
    }
    return want;
}

static void HeldPov(const VREyeView& eye, TPOV& pov)
{
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    MatToRotator(Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw))), pov.pitch, pov.yaw, pov.roll);
    Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
    Vec3 w = Mul(body, Vec3{ off.x * kWorldScale, off.y * kWorldScale, off.z * kWorldScale });
    pov.x = g_base.x + w.x; pov.y = g_base.y + w.y; pov.z = g_base.z + w.z;
    pov.fov = eye.renderFovDeg;
}

static void UpdateHeldHands(const VREyeView& l, const VREyeView& r)
{
    if (!g_fpPawn || !IsLiveObject(g_fpPawn) || !g_fp.ready) return;
    float loc[3] = {};
    if (!ReadVec(g_fpPawn + g_fp.location, loc)) return;
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    Vec3 headMid = XrToUE({ 0.5f * (l.px + r.px), 0.5f * (l.py + r.py), 0.5f * (l.pz + r.pz) });
    Vec3 headWorldOff = Mul(body, Vec3{ headMid.x * kWorldScale, headMid.y * kWorldScale, headMid.z * kWorldScale });
    g_head.rel = { g_base.x + headWorldOff.x - loc[0], g_base.y + headWorldOff.y - loc[1], g_base.z + headWorldOff.z - loc[2] };
    g_head.rot = Mul(body, XrRotToUE(QuatToMat(l.qx, l.qy, l.qz, l.qw)));
    g_head.valid = true;
    const float* ho = g_cfg.handOffset;
    const float cm = 0.01f * kWorldScale;
    for (int h = 0; h < 2; h++) {
        const VRHandPose& g = l.grip[h];
        const VRHandPose& rAim = l.aim[h].valid ? l.aim[h] : g;
        g_hand[h].valid = g.valid;
        g_rawHand[h].valid = g.valid;
        if (!g.valid) continue;
        Vec3 o = CSub(XrToUE({ g.px, g.py, g.pz }), headMid);
        Vec3 hw = CAdd(headWorldOff, Mul(body, Vec3{ o.x * kWorldScale + ho[0] * cm, o.y * kWorldScale + ho[1] * cm, o.z * kWorldScale + ho[2] * cm }));
        g_hand[h].rel = { g_base.x + hw.x - loc[0], g_base.y + hw.y - loc[1], g_base.z + hw.z - loc[2] };
        g_hand[h].rot = Mul(body, XrRotToUE(QuatToMat(rAim.qx, rAim.qy, rAim.qz, rAim.qw)));
        const VRHandPose& rg = l.rawGrip[h].valid ? l.rawGrip[h] : g;
        const VRHandPose& ra = l.rawAim[h].valid ? l.rawAim[h] : rg;
        Vec3 ro = CSub(XrToUE({ rg.px, rg.py, rg.pz }), headMid);
        Vec3 rhw = CAdd(headWorldOff, Mul(body, Vec3{ ro.x * kWorldScale + ho[0] * cm, ro.y * kWorldScale + ho[1] * cm, ro.z * kWorldScale + ho[2] * cm }));
        g_rawHand[h].rel = { g_base.x + rhw.x - loc[0], g_base.y + rhw.y - loc[1], g_base.z + rhw.z - loc[2] };
        g_rawHand[h].rot = Mul(body, XrRotToUE(QuatToMat(ra.qx, ra.qy, ra.qz, ra.qw)));
    }
    DWORD nowH = GetTickCount();
    g_handTick = nowH;
    g_fpTick = nowH;
}

volatile long g_viewportDraws;   // the game's frames (one Draw of the viewport per tick): vr.cpp's fps log
// Eliminate VR stereo smoke shimmering & binocular doubling:
// 1) GSystemSettings: disable stereo-mismatched AmbientOcclusion and drop particle distortion.
//    Preserve bAllowDistortion so cloaked/stealth characters keep their transparent refractive silhouette.
// 2) Align ParticleModuleRequired.ScreenAlignment from PSA_FacingCameraPosition (4) to PSA_Square (0) once per level.
static void UpdateStereoSystemSettings(bool vrOn)
{
    static int s_init = 0;
    static bool s_aoOk = false, s_distOk = false, s_dropOk = false;
    static uintptr_t s_aoAddr = 0, s_distAddr = 0, s_dropAddr = 0;
    static uint32_t s_origAo = 1, s_origDist = 1, s_origDrop = 0;
    static int s_lastMode = -1;
    if (!s_init) {
        s_init = 1;
        uintptr_t exe = (uintptr_t)GetModuleHandleW(nullptr);
        if (exe) {
            s_aoAddr = exe + 0x15F7628u;
            s_distAddr = exe + 0x15F7644u;
            s_dropAddr = exe + 0x15F7648u;
            s_aoOk = (ReadU32(exe + 0x4E8820u) == (uint32_t)s_aoAddr);
            s_distOk = (ReadU32(exe + 0x250849u) == (uint32_t)s_distAddr);
            s_dropOk = (ReadU32(exe + 0x26A9E4u) == (uint32_t)s_dropAddr);
            if (s_aoOk) s_origAo = ReadU32(s_aoAddr);
            if (s_distOk) s_origDist = ReadU32(s_distAddr);
            if (s_dropOk) s_origDrop = ReadU32(s_dropAddr);
        }
    }
    const int mode = vrOn ? 1 : 0;
    if (mode != s_lastMode) {
        s_lastMode = mode;
        if (vrOn) {
            if (s_aoOk) *(volatile uint32_t*)s_aoAddr = 0u;
            if (s_distOk) *(volatile uint32_t*)s_distAddr = s_origDist;
            if (s_dropOk) *(volatile uint32_t*)s_dropAddr = 1u;
            Log("camera: stereo VR smoke/PP fix applied (AO=0[%d] Distortion=kept(%u)[%d] DropParticleDistortion=1[%d])",
                s_aoOk ? 1 : 0, (unsigned)s_origDist, s_distOk ? 1 : 0, s_dropOk ? 1 : 0);
        } else {
            if (s_aoOk) *(volatile uint32_t*)s_aoAddr = s_origAo;
            if (s_distOk) *(volatile uint32_t*)s_distAddr = s_origDist;
            if (s_dropOk) *(volatile uint32_t*)s_dropAddr = s_origDrop;
        }
    } else if (vrOn) {
        if (s_aoOk && *(volatile uint32_t*)s_aoAddr != 0u) *(volatile uint32_t*)s_aoAddr = 0u;
        if (s_dropOk && *(volatile uint32_t*)s_dropAddr != 1u) *(volatile uint32_t*)s_dropAddr = 1u;
    }
}

static void FixStereoSmokeBillboards()
{
    if (!g_cfg.vrEnabled || !VRIsRunning()) return;
    static int oAlign = -2;
    static uintptr_t clsReq = 0;
    static uintptr_t s_lastWorld = 0;
    static uint32_t s_scanCursor = 0;
    static unsigned s_worldChanged = 0;
    static unsigned s_worldHist[8] = {};
    static bool s_worldLogged = false;
    static uintptr_t s_cidCls[0x2000] = {};
    static int8_t s_cidIsReq[0x2000] = {};
    static LARGE_INTEGER s_qpcFreq = {};
    uint32_t curCnt = ObjCount();
    if (curCnt < 5000) return;
    uintptr_t curWorld = PullWorld();
    if (curWorld != s_lastWorld) {
        s_lastWorld = curWorld;
        s_scanCursor = 0;
        s_worldChanged = 0;
        memset(s_worldHist, 0, sizeof s_worldHist);
        memset(s_cidCls, 0, sizeof s_cidCls);
        memset(s_cidIsReq, 0, sizeof s_cidIsReq);
        s_worldLogged = false;
    }
    if (s_scanCursor >= curCnt) return;
    if (oAlign == -2) {
        clsReq = FindObject("Engine.ParticleModuleRequired");
        oAlign = PropOffset("Engine.ParticleModuleRequired.ScreenAlignment");
    }
    if (!clsReq || oAlign < 0) return;
    if (!s_qpcFreq.QuadPart) QueryPerformanceFrequency(&s_qpcFreq);
    LARGE_INTEGER t0 = {};
    QueryPerformanceCounter(&t0);
    const LONGLONG budgetTicks = (s_qpcFreq.QuadPart * 35) / 100000; // <= 0.35 ms per frame
    uintptr_t objs[256];
    uint16_t cids[256];
    uint32_t processed = 0;
    unsigned stepChanged = 0;
    while (s_scanCursor < curCnt && processed < 512u) {
        uint32_t take = std::min<uint32_t>(256u, curCnt - s_scanCursor);
        uint32_t got = ObjRun(s_scanCursor, take, objs, cids);
        if (!got) { s_scanCursor += take; break; }
        for (uint32_t k = 0; k < got; ++k) {
            uintptr_t o = objs[k];
            if (!o) continue;
            const uint16_t cid = cids[k];
            uintptr_t c = (cid < 0x2000) ? ClassByIdFast(cid) : 0;
            bool isReq = false;
            if (cid < 0x2000 && c && s_cidCls[cid] == c) {
                if (s_cidIsReq[cid] == 0) continue;
                isReq = true;
            } else {
                if (!IsLiveObject(o)) continue;
                if (!c) c = ObjClass(o);
                if (!c) continue;
                isReq = (c == clsReq) || IsA(o, clsReq);
                if (cid < 0x2000) {
                    s_cidCls[cid] = c;
                    s_cidIsReq[cid] = isReq ? 1 : 0;
                }
                if (!isReq) continue;
            }
            if (!IsLiveObject(o)) continue;
            uint8_t al = 0;
            if (!ReadMem(o + oAlign, &al, 1)) continue;
            if (al < 8) s_worldHist[al]++;
            if (al == 4) {
                CamSafeWriteU8(o + oAlign, 0); // PSA_FacingCameraPosition -> PSA_Square
                s_worldChanged++;
                stepChanged++;
            }
        }
        s_scanCursor += got;
        processed += got;
        LARGE_INTEGER tNow = {};
        QueryPerformanceCounter(&tNow);
        if (tNow.QuadPart - t0.QuadPart >= budgetTicks) break;
    }
    if (s_scanCursor >= curCnt && (!s_worldLogged || stepChanged > 0)) {
        s_worldLogged = true;
        Log("camera: stereo VR smoke billboards aligned (PSA_FacingCameraPosition -> PSA_Square on %u modules; align hist=%u,%u,%u,%u,%u,%u)",
            s_worldChanged, s_worldHist[0], s_worldHist[1], s_worldHist[2], s_worldHist[3], s_worldHist[4], s_worldHist[5]);
    }
}

// Stereo cleanliness ([VR] MotionBlur=0) & VR Cutscene Close-DOF Elimination:
// 1) Disables UE3's MotionBlurEffect & stereo-mismatched AmbientOcclusionEffect in LocalPlayer.PlayerPostProcess.
// 2) Eliminates close-range near-field Depth-of-Field blur (DOF_MaxNearBlurAmount / bEnableDOF on LocalPlayer.CurrentPPInfo
//    and DOFEffect.MaxNearBlurAmount in PlayerPostProcess) so foreground geometry right near the eyes in 1P cutscenes
//    (such as Megatron's tank hull when firing at Starscream in L05) NEVER turns into uncomfortable close-up VR blur!
static void UpdateStereoPostProcess()
{
    static int ppChainOff = -2, effOff = -1, showOff = -1, nearBlurEffOff = -1;
    static int curPPOff = -1, dofNearOff = -1, dofFarOff = -1, dofKernOff = -1, dofEnOff = -1;
    static uint32_t showMask = 0, dofEnMask = 0;
    static uintptr_t s_lastChain = 0;
    static int s_lastCfg = -1;
    static uintptr_t s_dofLoggedLP = 0;
    static bool s_dofLoggedNear = false, s_dofLoggedScene = false;
    if (ppChainOff == -2) {
        if (ObjCount() < 1000) return;   // wait for GObjects scan before caching offsets
        ppChainOff = PropOffset("Engine.LocalPlayer.PlayerPostProcess");
        effOff = PropOffset("Engine.PostProcessChain.Effects");
        showOff = PropOffset("Engine.PostProcessEffect.bShowInGame", &showMask);
        nearBlurEffOff = PropOffset("Engine.DOFEffect.MaxNearBlurAmount");
        curPPOff = PropOffset("Engine.LocalPlayer.CurrentPPInfo");
        dofNearOff = PropOffset("Engine.Camera.PostProcessSettings.DOF_MaxNearBlurAmount");
        dofFarOff  = PropOffset("Engine.Camera.PostProcessSettings.DOF_MaxFarBlurAmount");
        dofKernOff = PropOffset("Engine.Camera.PostProcessSettings.DOF_BlurKernelSize");
        dofEnOff   = PropOffset("Engine.Camera.PostProcessSettings.bEnableDOF", &dofEnMask);
        Log("camera: stereo PP offsets chain+%X curPP+%X dofEn+%X/%X near+%X far+%X kern+%X effNear+%X",
            ppChainOff, curPPOff, dofEnOff, dofEnMask, dofNearOff, dofFarOff, dofKernOff, nearBlurEffOff);
    }
    const bool vrStereoOn = g_cfg.vrEnabled && VRIsRunning();
    UpdateStereoSystemSettings(vrStereoOn);
    FixStereoSmokeBillboards();
    uintptr_t lp = RightEyeLocalPlayer();
    if (!lp || !IsLiveObject(lp)) return;
    bool ok = false;
    if (lp != s_dofLoggedLP) { s_dofLoggedLP = lp; s_dofLoggedNear = false; s_dofLoggedScene = false; }

    // Neutralize close near-field DOF blur every frame in VR (and full cutscene DOF blur so 1P scenes stay razor-sharp!)
    if (curPPOff >= 0) {
        const bool inScene = g_scene || (g_fp.ready && g_pairCam && !CameraInGameplay());
        if (!inScene) s_dofLoggedScene = false;
        if (dofNearOff >= 0) {
            uint32_t u = ReadU32(lp + curPPOff + dofNearOff, &ok);
            float nv = 0.0f;
            if (ok) memcpy(&nv, &u, 4);
            if (ok && isfinite(nv) && nv > 0.001f) {
                CamSafeWriteF(lp + curPPOff + dofNearOff, 0.0f);
                if (!s_dofLoggedNear) {
                    s_dofLoggedNear = true;
                    Log("camera: stereo PP: clamped near-field DOF blur %.2f -> 0.00 (scene=%d)", nv, inScene ? 1 : 0);
                }
            }
        }
        if (inScene && dofEnOff >= 0 && dofEnMask) {
            uint32_t ev = ReadU32(lp + curPPOff + dofEnOff, &ok);
            if (ok && (ev & dofEnMask)) {
                CamSafeWriteU32(lp + curPPOff + dofEnOff, ev & ~dofEnMask);
                if (dofKernOff >= 0) CamSafeWriteF(lp + curPPOff + dofKernOff, 0.0f);
                if (dofFarOff >= 0)  CamSafeWriteF(lp + curPPOff + dofFarOff, 0.0f);
                if (!s_dofLoggedScene) {
                    s_dofLoggedScene = true;
                    Log("camera: stereo PP: cutscene close DOF disabled (crisp 1P stereo)");
                }
            }
        }
    }

    if (ppChainOff < 0 || effOff < 0 || showOff < 0 || !showMask) return;
    uintptr_t chain = ReadU32(lp + ppChainOff, &ok);
    if (!ok || !chain || !IsLiveObject(chain)) return;
    const int wantShow = g_cfg.motionBlur ? 1 : 0;
    const int cfgKey = wantShow | (vrStereoOn ? 2 : 0);
    if (chain == s_lastChain && cfgKey == s_lastCfg) return;
    uint32_t data = ReadU32(chain + effOff, &ok);
    uint32_t cnt  = ok ? ReadU32(chain + effOff + 4, &ok) : 0;
    if (!ok || !data || cnt > 24) return;
    int changed = 0, aoChanged = 0, dofClamped = 0;
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t e = ReadU32(data + i * 4, &ok);
        if (!ok || !e || !IsLiveObject(e)) continue;
        char cls[64] = "";
        if (!ObjName(ObjClass(e), cls, sizeof cls)) continue;
        if (!strcmp(cls, "MotionBlurEffect")) {
            uint32_t v = ReadU32(e + showOff, &ok);
            if (!ok) continue;
            uint32_t nv = wantShow ? (v | showMask) : (v & ~showMask);
            if (nv != v) {
                CamSafeWriteU32(e + showOff, nv);
                changed++;
            }
        } else if (!strcmp(cls, "AmbientOcclusionEffect")) {
            uint32_t v = ReadU32(e + showOff, &ok);
            if (!ok) continue;
            uint32_t nv = vrStereoOn ? (v & ~showMask) : (v | showMask);
            if (nv != v) {
                CamSafeWriteU32(e + showOff, nv);
                aoChanged++;
            }
        } else if (nearBlurEffOff >= 0 && (strstr(cls, "DOF") || !strcmp(cls, "UberPostProcessEffect"))) {
            uint32_t u = ReadU32(e + nearBlurEffOff, &ok);
            float nb = 0.0f;
            if (ok) memcpy(&nb, &u, 4);
            if (ok && isfinite(nb) && nb > 0.001f) {
                CamSafeWriteF(e + nearBlurEffOff, 0.0f);
                dofClamped++;
            }
        }
    }
    s_lastChain = chain;
    s_lastCfg = cfgKey;
    if (changed > 0 || aoChanged > 0 || dofClamped > 0)
        Log("camera: stereo PP: MotionBlurEffect %s (%d), AmbientOcclusionEffect %s (%d), DOFEffect near-blur zeroed (%d)",
            wantShow ? "ON (game default)" : "OFF (crisp VR stereo)", changed,
            vrStereoOn ? "OFF (crisp VR stereo)" : "ON", aoChanged, dofClamped);
}

static void __fastcall HookViewportDraw(void* viewport, void* edx)
{
    InterlockedIncrement(&g_viewportDraws);
    GfxBeginFrame();
    EngineFlushPendingCylinderRB();   // Havok is 100% idle after UWorld::Tick/FinishPhysics!
    if (g_panoCap.captureDraw) {
        AcquireSRWLockExclusive(&g_povLock);
        g_drawPov = g_panoCap.drawPov;
        g_drawPovOn = true;
        ReleaseSRWLockExclusive(&g_povLock);
        VRSetDrawEye(-1);
        g_origViewportDraw(viewport, edx);
        AcquireSRWLockExclusive(&g_povLock);
    g_drawPovOn = false;
    ReleaseSRWLockExclusive(&g_povLock);
        g_panoCap.captureDraw = false;
        return;
    }
    bool held = false;
    // A pair of play ready while the world is held: the menu has closed - let go now. The hold used to be looked at only
    // on frames with no pair, and after the store such a frame does not always come: the hold stayed on in play (28 s
    // in the user's headset log of 2026-11-17, until the pause menu gave one) - the HUD drawn on the store's screen at
    // the console behind the player and no reticle (the user's item 12: "after the store sometimes no HUD").
    if (g_held && g_pairReady && CameraInGameplay()) HeldPairWanted(true);
    if (!g_pairReady && HeldPairWanted()) {
        VREyeView l, r;
        if (VRBeginStereoPair(l, r)) {
            HeldPov(l, g_pairPov[0]);
            HeldPov(r, g_pairPov[1]);
            UpdateHeldHands(l, r);
            AcquireSRWLockExclusive(&g_povLock);
            g_headPov = g_pairPov[0];
            ReleaseSRWLockExclusive(&g_povLock);
            g_pairMotionPawn = 0;
            held = true;
        }
    }
    if (!held) {
        const bool wantMpMenuLook = g_cfg.vrEnabled && VRIsRunning() && CameraInGameplay() && UIMenuCapturesInput() && !StoreInUse();
        if (wantMpMenuLook != g_mpMenuLookOff) {
            g_mpMenuLookOff = wantMpMenuLook;
            MenuLookOff(wantMpMenuLook);
        }
        if (wantMpMenuLook) MenuOverrideOff();
    }
    if (!held && !g_pairReady && !CameraInGameplay()) {
        TryLiveFrontEndFromViewport();
    }
    if (held || !CameraInGameplay()) {
        UIScanStep();
        GfxTick();
    }
    const bool liveMenu = g_liveHangarActive && g_pairReady && !held;
    if (!held && (!g_pairReady || (!CameraInGameplay() && !liveMenu))) {
        if (g_pairCam) UpdateStereoPostProcess();
        if (CameraInGameplay()) {   // (the frame the robot is drawn with, here too: body.cpp's walking lag)
            void BodyNoteDrawn(uintptr_t pawn);
            BodyNoteDrawn(g_fpPawn);
        }
        g_origViewportDraw(viewport, edx);   // AFR: the frame eye stays set for the HUD split (see the camera update)
        return;
    }
    g_pairReady = false;
    static long pairs;
    if (++pairs == 1) Log("camera: first stereo pair drawn (viewport %p)", viewport);
    // Physics may advance the pawn after UpdateCamera but before drawing its mesh.
    // Translate both eyes together; IK targets are already pawn-relative.
    float latch[3] = {};
    bool latched = false;
    if (!held && !liveMenu && g_pairMotionPawn && g_pairMotionPawn == g_fpPawn) {
        float location[3];
        if (ReadVec(g_pairMotionPawn + g_fp.location, location)) {
            Vec3 delta = {location[0] - g_pairMotionLocation.x, location[1] - g_pairMotionLocation.y, location[2] - g_pairMotionLocation.z};
            const float maxLatch = (g_jumpPadFlight.load(std::memory_order_relaxed) ? 14.0f : 6.0f) * kWorldScale;
            if (isfinite(delta.x) && isfinite(delta.y) && isfinite(delta.z) &&
                delta.x * delta.x + delta.y * delta.y + delta.z * delta.z < maxLatch * maxLatch) {
                for (auto& view : g_pairPov) { view.x += delta.x; view.y += delta.y; view.z += delta.z; }
                AcquireSRWLockExclusive(&g_povLock);
                g_headPov = g_pairPov[0];
                ReleaseSRWLockExclusive(&g_povLock);
                latch[0] = delta.x; latch[1] = delta.y; latch[2] = delta.z;
                latched = true;
            }
        }
    }
    if (!liveMenu) {   // Re-pose FULL robot skeleton against final Frame N eyes/capsule & flush GPU skinning before draw (including held Teletraan/Pause menu)!
        BodyRefreshDrawnPose(g_fpPawn);
    }
    if (!held && !liveMenu) {   // the hands as drawn against the controllers while walking (body.cpp: a few log lines; debug drawlog: each 2nd frame)
        void BodyDrawLog(const float eye[3], const float latch[3], bool latched, bool debug);
        float mid[3] = { (g_pairPov[0].x + g_pairPov[1].x) * 0.5f, (g_pairPov[0].y + g_pairPov[1].y) * 0.5f,
                         (g_pairPov[0].z + g_pairPov[1].z) * 0.5f };
        BodyDrawLog(mid, latch, latched, g_drawLogUntil && GetTickCount() < g_drawLogUntil);
    }
    if (!held && !liveMenu) {   // the frame the robot is drawn with: the next pose foresees it from this one (body.cpp, the walking lag)
        void BodyNoteDrawn(uintptr_t pawn);
        BodyNoteDrawn(g_fpPawn);
    }
    UpdateStereoPostProcess();
    g_pairMotionPawn = 0;
    long calls[2];
    for (int eye = 0; eye < 2; eye++) {
        PerfScope eyeScope(eye == 0 ? kPerfEye0 : kPerfEye1);
        AcquireSRWLockExclusive(&g_povLock);
        g_drawPov = g_pairPov[g_debugPairSame ? 0 : eye];
        g_drawPovOn = true;
        ReleaseSRWLockExclusive(&g_povLock);
        // the scene is drawn from the camera's cached POV (CameraCache.POV, read via GetCameraViewPoint): this eye's
        // (FillCameraCache only stores the time stamp and the POV)
        if (g_pairCam && IsLiveObject((uintptr_t)g_pairCam - 0x10)) g_origFill(g_pairCam, nullptr, &g_drawPov);
        g_drawPovCalls = 0;
        VRSetDrawEye(eye);
        g_drawingEye = eye;
        uintptr_t lp = 0;
        uint32_t savedState = 0;
        uint8_t savedLoc[12];
        if (eye == 1 && !g_debugPairSame && g_cfg.rightViewState) {
            lp = RightEyeLocalPlayer();
            void* vs = lp && ReadU32(lp + 0x7C) ? RightViewState() : nullptr;
            static int logged;
            if (logged < 3) {
                logged++;
                Log("camera: right eye: camera %p, local player %X, its view state %X, right eye's %p", g_pairCam,
                    (unsigned)lp, lp ? ReadU32(lp + 0x7C) : 0, vs);
            }
            if (vs) {
                savedState = *(uint32_t*)(lp + 0x7C);
                memcpy(savedLoc, (void*)(lp + 0x88), 12);
                *(uint32_t*)(lp + 0x7C) = (uint32_t)(uintptr_t)vs;
                static uintptr_t s_rightWorld = 0;
                uintptr_t curRWorld = PullWorld();
                if (curRWorld != s_rightWorld) {
                    s_rightWorld = curRWorld;
                    float seed[3] = { g_drawPov.x, g_drawPov.y, g_drawPov.z };
                    memcpy(g_rightLastLoc, seed, 12);
                }
                memcpy((void*)(lp + 0x88), g_rightLastLoc, 12);
            } else lp = 0;
        }
        g_origViewportDraw(viewport, edx);
        if (lp) {
            memcpy(g_rightLastLoc, (void*)(lp + 0x88), 12);
            *(uint32_t*)(lp + 0x7C) = savedState;
            memcpy((void*)(lp + 0x88), savedLoc, 12);
        }
        g_drawingEye = -1;
        calls[eye] = g_drawPovCalls;
    }
    if (pairs <= 3 || (pairs % 600) == 0)
        Log("camera: pair %ld: camera updates outside/left/right %ld/%ld/%ld; view point substituted %ld / %ld times; left %.1f %.1f %.1f yaw %d, right %.1f %.1f %.1f yaw %d",
            pairs, g_fillsInDraw[0], g_fillsInDraw[1], g_fillsInDraw[2], calls[0], calls[1], g_pairPov[0].x, g_pairPov[0].y, g_pairPov[0].z, g_pairPov[0].yaw,
            g_pairPov[1].x, g_pairPov[1].y, g_pairPov[1].z, g_pairPov[1].yaw);
    VRSetDrawEye(-1);
    AcquireSRWLockExclusive(&g_povLock);
    g_drawPovOn = false;
    ReleaseSRWLockExclusive(&g_povLock);
    if (g_pairCam && IsLiveObject((uintptr_t)g_pairCam - 0x10)) g_origFill(g_pairCam, nullptr, &g_pairPov[0]);   // the game goes on with the left eye's view
    PerfEndFrame();
}

static DWORD WINAPI LogViewPointCallers(LPVOID)
{
    for (int round = 0; round < 3; ) {
        Sleep(10000);
        if (!g_cvpCallers.n && !g_pvpCallers.n) continue;
        round++;
        AcquireSRWLockShared(&g_callerLock);
        for (CallerTable* t : { &g_cvpCallers, &g_pvpCallers, &g_cvpDraw, &g_pvpDraw }) {
            Log("camera: %s callers (%ld):", t->name, t->n);
            for (long i = 0; i < t->n; i++) {
                const Caller& c = t->c[i];
                Log("  ret +%X  <- +%X <- +%X <- +%X  x%ld  thread %lu", c.sig[0], c.sig[1], c.sig[2], c.sig[3], c.n, c.tid);
            }
        }
        ReleaseSRWLockShared(&g_callerLock);
    }
    return 0;
}

// Near clipping plane. The game builds its perspective projections inline: m22 = 0.999, m32 = near * -0.999
// (far 100000), near 100 for the scene views - half a metre at VR scale, so hands and the body near the eyes were
// cut. Each such multiply's constant operand is pointed at our own value instead: -0.999 * NearClip / 100 (the
// game's constant itself is shared with other code). Projections with a near plane other than 100 get theirs
// scaled the same way.
static float g_m32Scale = -0.999f;
static void UpdateNearClip()
{
    float cfgN = g_cfg.nearClip > 0.0f ? g_cfg.nearClip : 100.0f;
    // Preserve 24-bit D3D9 Z-buffer precision for distant skyboxes & haze domes (e.g. L03a Sea of Rust):
    // cruise at >= 28 uu (7x precision vs 4 uu) when hands are away from the face, and smoothly lower
    // toward 10 uu ONLY when a live hand approaches within 0.36 m of the eyes (e.g. sniper scope / close inspect).
    float targetFloor = 28.0f;
    if (g_cfg.vrEnabled && !g_scene && g_head.valid && (GetTickCount() - g_handTick) < 250u) {
        const float ws = fmaxf(CameraWorldScale(), 100.0f);
        float minHandM = 1.0f;
        for (int h = 0; h < 2; ++h) {
            if (!g_hand[h].valid) continue;
            const float dx = g_hand[h].rel.x - g_head.rel.x;
            const float dy = g_hand[h].rel.y - g_head.rel.y;
            const float dz = g_hand[h].rel.z - g_head.rel.z;
            const float dm = sqrtf(dx * dx + dy * dy + dz * dz) / ws;
            if (dm < minHandM) minHandM = dm;
        }
        if (minHandM < 0.36f) {
            float u = fminf(fmaxf((minHandM - 0.18f) / (0.36f - 0.18f), 0.0f), 1.0f);
            u = u * u * (3.0f - 2.0f * u);
            targetFloor = 10.0f + (28.0f - 10.0f) * u;
        }
    }
    static float s_dynFloor = 28.0f;
    static DWORD s_dynTick = 0;
    const DWORD now = GetTickCount();
    const float dt = s_dynTick ? fminf(fmaxf((now - s_dynTick) / 1000.0f, 0.001f), 0.1f) : 0.016f;
    s_dynTick = now;
    const float tau = (targetFloor < s_dynFloor) ? 0.02f : 0.08f; // fast shrink so hands never clip; smooth restore
    s_dynFloor += (targetFloor - s_dynFloor) * (1.0f - expf(-dt / tau));
    float n = fmaxf(cfgN, s_dynFloor);
    if (BodyIsBruticus() && n < 12.0f) n = 12.0f;
    // Gentle NearClip clearance in Mode 1 (1P Limbs): keeps stray neck/collar edges out of the lenses while keeping arms & legs crisp!
    if (g_cfg.transformMode == 1 && !g_scene && !g_vvChaseNow) {
        const float xEnv = WeaponsTransformEnvelope();
        if (xEnv > 0.01f) {
            const float xProg = fminf(fmaxf(WeaponsTransformProgress(), 0.0f), 1.0f);
            const float bell = sinf(xProg * 3.14159265f);
            const float w = fminf(xEnv * (WeaponsTransforming() ? fmaxf(bell, 0.35f) : 0.35f), 1.0f);
            const float xNear = fminf(fmaxf(0.24f * CameraWorldScale(), 48.0f), 90.0f);
            if (xNear > n) n += (xNear - n) * w;
        }
    }
    g_effNearClip.store(n, std::memory_order_relaxed);
    g_m32Scale = -0.999f * n / 100.0f;
}

static void InstallNearClip(uint8_t* exe)
{
    // mulss xmmN, [-0.999] in each projection builder (rva of the instruction)
    static const uint32_t sites[] = { 0x6EB7, 0x2A363, 0x2A7A3, 0x11DBCB, 0x1B40E1, 0x33DDCD, 0x59D5B9, 0x59D756, 0x5E952A,
                                      0x614A18, 0x7CEC36 };
    const uint32_t constRva = 0x12DF02C;
    if (*(const float*)(exe + constRva) != -0.999f) { Log("camera: near clip: constant not found"); return; }
    UpdateNearClip();
    int patched = 0;
    for (uint32_t rva : sites) {
        uint8_t* ins = exe + rva;
        if (ins[0] != 0xF3 || ins[1] != 0x0F || ins[2] != 0x59 || (ins[3] & 0xC7) != 0x05 ||
            *(uint32_t*)(ins + 4) != (uint32_t)(uintptr_t)(exe + constRva)) {
            Log("camera: near clip: unexpected code at exe+%X", rva);
            continue;
        }
        DWORD old;
        VirtualProtect(ins + 4, 4, PAGE_EXECUTE_READWRITE, &old);
        *(float**)(ins + 4) = &g_m32Scale;
        VirtualProtect(ins + 4, 4, old, &old);
        patched++;
    }
    Log("camera: near clip plane cfg=%.1f eff=%.1f (%d of %d projection builders)", g_cfg.nearClip, g_effNearClip.load(std::memory_order_relaxed), patched, (int)(sizeof sites / sizeof sites[0]));
}

typedef void(__fastcall* PFN_HkCleanupLoadedObject)(void* self, void* edx, void* obj);
static PFN_HkCleanupLoadedObject g_origHkCleanupLoadedObject = nullptr;
static void __fastcall HookHkCleanupLoadedObject(void* self, void* edx, void* obj)
{
    if (!self) return;
    bool ok = false;
    uintptr_t fn = ReadU32((uintptr_t)self + 0x0C, &ok);
    if (!ok || (fn != 0 && (fn < g_exeLo + 0x1000u || fn >= g_exeHi))) {
        static DWORD s_logAt = 0;
        DWORD now = GetTickCount();
        if (now - s_logAt > 1000u) {
            s_logAt = now;
            Log("havok: blocked corrupted hkTypeInfo::cleanupLoadedObject fn=%08X self=%08X obj=%08X",
                (unsigned)fn, (unsigned)(uintptr_t)self, (unsigned)(uintptr_t)obj);
        }
        return;
    }
    g_origHkCleanupLoadedObject(self, edx, obj);
}

void CameraStart()
{
    void* target = (uint8_t*)GetModuleHandleW(nullptr) + kFillCameraCacheRva;
    // the code there must be FillCameraCache of this build: mov eax, [ecx+0x94]; test eax, eax
    static const uint8_t expect[] = { 0x8B, 0x81, 0x94, 0x00, 0x00, 0x00, 0x85, 0xC0 };
    if (memcmp(target, expect, sizeof expect)) { Log("camera: FillCameraCache not found - no head tracking"); return; }
    MH_Initialize();
    if (MH_CreateHook(target, (void*)HookFillCameraCache, (void**)&g_origFill) != MH_OK || MH_EnableHook(target) != MH_OK) {
        Log("camera: hook failed");
        return;
    }
    Log("camera: FillCameraCache hooked");
    {
        uint8_t* exe = (uint8_t*)GetModuleHandleW(nullptr);
        auto nt = (IMAGE_NT_HEADERS*)(exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
        g_exeLo = (uintptr_t)exe;
        g_exeHi = g_exeLo + nt->OptionalHeader.SizeOfImage;
        if (g_cfg.vrEnabled) InstallNearClip(exe);
        // SetLocationRotationFromPOV: push esi; mov esi, ecx; call ...; test eax, eax; jne +0x39; mov eax, [esp+8]
        static const uint8_t setPov[] = { 0x56, 0x8B, 0xF1, 0xE8 }, setPov2[] = { 0x85, 0xC0, 0x75, 0x39, 0x8B, 0x44, 0x24, 0x08 };
        void* sp = exe + kSetFromPOVRva;
        if (!memcmp(sp, setPov, sizeof setPov) && !memcmp(exe + kSetFromPOVRva + 8, setPov2, sizeof setPov2) &&
            MH_CreateHook(sp, (void*)HookSetFromPOV, (void**)&g_origSetFromPOV) == MH_OK && MH_EnableHook(sp) == MH_OK)
            Log("camera: SetLocationRotationFromPOV hooked (controller aim)");
        else
            Log("camera: SetLocationRotationFromPOV not found - no controller aim");
        // GetPlayerViewPoint: push esi; push edi; mov esi, ecx; mov edi, [esi+0x1C0]; add edi, 0x10
        static const uint8_t pvp[] = { 0x56, 0x57, 0x8B, 0xF1, 0x8B, 0xBE, 0xC0, 0x01, 0x00, 0x00, 0x83, 0xC7, 0x10 };
        void* pv = exe + kPlayerViewPointRva;
        if (!memcmp(pv, pvp, sizeof pvp) && MH_CreateHook(pv, (void*)HookPlayerViewPoint, (void**)&g_origPlayerViewPoint) == MH_OK &&
            MH_EnableHook(pv) == MH_OK)
            Log("camera: GetPlayerViewPoint hooked");
        else
            Log("camera: GetPlayerViewPoint not found");
        // ATnPlayerControllerSurvival::GetPlayerViewPoint (Escalation) at RVA +0x3066B0
        static const uint8_t survPvp[] = {
            0x8B, 0x44, 0x24, 0x08, 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C,
            0x50, 0x57, 0x8B, 0xF1, 0xE8, 0x1D, 0x9E, 0x0A, 0x00
        };
        void* spv = exe + kSurvivalPlayerViewPointRva;
        if (!memcmp(spv, survPvp, sizeof survPvp) &&
            MH_CreateHook(spv, (void*)HookSurvivalPlayerViewPoint, (void**)&g_origSurvivalPlayerViewPoint) == MH_OK &&
            MH_EnableHook(spv) == MH_OK)
            Log("camera: ATnPlayerControllerSurvival::GetPlayerViewPoint hooked (Escalation VR)");
        else
            Log("camera: ATnPlayerControllerSurvival::GetPlayerViewPoint signature mismatch/not found");
        // FViewport::Draw: push ebp; mov ebp, esp; and esp, -16; push -1; push <seh>
        static const uint8_t vpd[] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x6A, 0xFF, 0x68 };
        void* vd = exe + kViewportDrawRva;
        if (!g_cfg.stereoPerFrame || !g_cfg.singleThreadRender)
            Log("camera: one eye per frame (StereoPerFrame %d, SingleThreadRender %d)", g_cfg.stereoPerFrame,
                g_cfg.singleThreadRender);
        else if (!memcmp(vd, vpd, sizeof vpd) && MH_CreateHook(vd, (void*)HookViewportDraw, (void**)&g_origViewportDraw) == MH_OK &&
            MH_EnableHook(vd) == MH_OK) {
            g_pairDraw = true;
            Log("camera: FViewport::Draw hooked (both eyes per frame)");
        }
        else
            Log("camera: FViewport::Draw not found - one eye per frame");
        void* gv = exe + kGetViewPointRva;
        if (MH_CreateHook(gv, (void*)HookGetViewPoint, (void**)&g_origGetViewPoint) == MH_OK && MH_EnableHook(gv) == MH_OK) {
            Log("camera: GetCameraViewPoint hooked (callers logged)");
            CloseHandle(CreateThread(nullptr, 0, LogViewPointCallers, nullptr, 0, nullptr));
        }
        void* lc = exe + kLineCheckRva;
        if (MH_CreateHook(lc, (void*)HookLineCheck, (void**)&g_origLineCheck) == MH_OK && MH_EnableHook(lc) == MH_OK)
            Log("camera: world line check hooked (the player's shots start at the gun hand: ShotFromHand %d)", g_cfg.shotFromHand);
        else
            g_origLineCheck = nullptr;
        static const uint8_t fbg[] = { 0x83, 0xEC, 0x68, 0xF3, 0x0F, 0x10, 0x05 };
        void* gr = exe + kFindBestGrappleRva;
        if (!memcmp(gr, fbg, sizeof fbg) && MH_CreateHook(gr, (void*)HookFindBestGrappleTarget, (void**)&g_origFindBestGrapple) == MH_OK &&
            MH_EnableHook(gr) == MH_OK)
            Log("camera: UTnGrappler::FindBestGrappleTarget hooked (weapon-aim grapple lock-on)");
        else
            Log("camera: UTnGrappler::FindBestGrappleTarget not found");
        // hkTypeInfo::cleanupLoadedObject (RVA +0xCEE190): push ebp; mov ebp, esp; mov eax, [ecx+0Ch]
        static const uint8_t hkClean[] = { 0x55, 0x8B, 0xEC, 0x8B, 0x41, 0x0C };
        void* hk = exe + 0xCEE190;
        if (!memcmp(hk, hkClean, sizeof hkClean) &&
            MH_CreateHook(hk, (void*)HookHkCleanupLoadedObject, (void**)&g_origHkCleanupLoadedObject) == MH_OK &&
            MH_EnableHook(hk) == MH_OK)
            Log("havok: hkTypeInfo::cleanupLoadedObject guard hooked (+CEE190)");
        else
            Log("havok: hkTypeInfo::cleanupLoadedObject signature mismatch/not found");
    }
    // the binding routines must be those of this build (their first bytes; the push imm of the second is relocated)
    uint8_t* exe = (uint8_t*)GetModuleHandleW(nullptr);
    static const uint8_t setMode[] = { 0x51, 0x53, 0x8A, 0x5C, 0x24, 0x0C, 0x89, 0x4C, 0x24, 0x04, 0x80, 0xFB };
    static const uint8_t rebuild1[] = { 0x6A, 0xFF, 0x68 }, rebuild2[] = { 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x50 };
    if (!memcmp(exe + kSetControlModeRva, setMode, sizeof setMode) &&
        !memcmp(exe + kRebuildBindingsRva, rebuild1, sizeof rebuild1) &&
        !memcmp(exe + kRebuildBindingsRva + 7, rebuild2, sizeof rebuild2)) {
        g_setControlMode = (PFN_SetControlMode)(exe + kSetControlModeRva);
        g_rebuildBindings = (PFN_RebuildBindings)(exe + kRebuildBindingsRva);
    } else {
        Log("camera: binding routines not found - the keyboard/mouse profile option keeps keyboard bindings");
    }
    CloseHandle(CreateThread(nullptr, 0, ResolvePadFields, nullptr, 0, nullptr));
}
