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
#include "vrmath.h"
#include <atomic>
#include "MinHook.h"
#include <string.h>
#include <intrin.h>
#include <mutex>
#include <unordered_map>

static const uint32_t kFillCameraCacheRva = 0x28CEA0;
// Unreal units per metre: [VR] WorldScale, in vehicle form VehicleWorldScale (glided over ~0.3 s on a transform)
static float g_curScale;
#define kWorldScale (g_curScale > 0.0f ? g_curScale : g_cfg.worldScale)
static const uint32_t kSetFromPOVRva = 0x7E1530, kGetViewPointRva = 0x64F400, kPlayerViewPointRva = 0x3B04E0;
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
static volatile long g_updates;

// Only a camera placed in a level (Map.TheWorld.PersistentLevel.TnCamera_N) is the gameplay camera; the main menu's
// camera (UI_FrontEnd_m..., or a transient one without a level) stays on the theater screen.
// The verdict is checked again every second even for the same address: a level's camera can take the freed menu
// camera's memory (or be asked about while still being set up), and a verdict cached by address alone kept a level
// on the theater screen in third person.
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
    bool menu = !_strnicmp(path, "UI_FrontEnd", 11) || !strstr(path, ".PersistentLevel.");
    if (cam != lastCam || menu != lastMenu) Log("camera: %s camera %08X %s", menu ? "menu" : "game", (unsigned)cam, path);
    lastCam = cam;
    lastMenu = menu;
    return lastMenu;
}

static void ApplyHead(TPOV* pov, const VREyeView& eye)
{
    // KeepStickPitch=1: the game camera's own pitch stays under the head's (the classic view: cutscenes, menus)
    Mat3 body = RotatorToMat(g_cfg.keepStickPitch ? pov->pitch : 0, pov->yaw, 0);
    Mat3 view = Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
    MatToRotator(view, pov->pitch, pov->yaw, pov->roll);
    Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
    Vec3 w = Mul(body, Vec3{ off.x * kWorldScale, off.y * kWorldScale, off.z * kWorldScale });
    pov->x += w.x; pov->y += w.y; pov->z += w.z;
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
    for (int tries = 0; tries < 180; tries++, Sleep(1000)) {
        auto& p = g_pad;
        p.tnPlayerInput = FindObject("TransGame.TnPlayerInput");
        p.pcOwner = PropOffset("Engine.Camera.PCOwner");
        p.playerInput = PropOffset("Engine.PlayerController.PlayerInput");
        p.usingPad = PropOffset("Engine.PlayerInput.bUsingGamepad", &p.usingMask);
        p.prefersPad = PropOffset("TransGame.TnPlayerInput.PrefersGamepad", &p.prefersMask);
        p.connected = PropOffset("Engine.PlayerController._IsControllerConnected", &p.connectedMask);
        p.controlMode = PropOffset("TransGame.TnPlayerInput.PrimaryControlMode");
        if (!p.tnPlayerInput || p.pcOwner < 0 || p.playerInput < 0 || p.usingPad < 0 || p.prefersPad < 0 ||
            p.connected < 0)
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

static void PreferGamepad(uintptr_t cam)
{
    auto& p = g_pad;
    if (!p.ready) return;
    HookPreferGamepadRead();
    uintptr_t pc = ReadU32(cam + p.pcOwner);
    uintptr_t pi = pc ? ReadU32(pc + p.playerInput) : 0;
    if (!pi || ObjClass(pi) != p.tnPlayerInput) return;
    g_playerInput = pi;
    uint32_t* using_ = (uint32_t*)(pi + p.usingPad);
    uint32_t* prefers = (uint32_t*)(pi + p.prefersPad);
    uint32_t* connected = (uint32_t*)(pc + p.connected);
    if ((*using_ & p.usingMask) && (*prefers & p.prefersMask) && (*connected & p.connectedMask)) return;
    static uintptr_t logged;
    if (logged != pi) {
        logged = pi;
        char path[256] = "";
        ObjPath(pi, path, sizeof path);
        Log("camera: gamepad prompts on for %s (were %s/%s/%s)", path, (*using_ & p.usingMask) ? "using" : "-",
            (*prefers & p.prefersMask) ? "prefers" : "-", (*connected & p.connectedMask) ? "connected" : "-");
    }
    bool rebuild = !(*prefers & p.prefersMask);
    *using_ |= p.usingMask;
    *prefers |= p.prefersMask;
    *connected |= p.connectedMask;
    if (rebuild && g_setControlMode && g_rebuildBindings && p.controlMode >= 0) {
        uint8_t mode = *(uint8_t*)(pi + p.controlMode);
        g_setControlMode((void*)(pi + 0x10), nullptr, mode);
        g_rebuildBindings((void*)(pi + 0x10), nullptr);
        Log("camera: pad bindings built (control mode %u)", mode);
    }
}

// ---- first person ----
static float g_turnInput;             // right stick x, from the XInput proxy
static float g_bodyYaw;               // our own body yaw (rotator units)
static float g_sceneUserTurn;         // the player's own stick turns in scenes, summed (UU; SceneLook takes them off the view's)
static float g_vehLook;               // vehicle form: the right stick's look aside on top of the vehicle's heading (UU)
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
static volatile DWORD g_fpTick;       // last first-person view
static TPOV g_aimPov;                 // the aim for this frame (game thread)
volatile float g_turretStickX, g_turretStickY;   // a mounted turret: the look stick computed from the aim (vr.cpp)
static TPOV g_headPov;                // the view drawn this frame
static TPOV g_pairPov[2];             // stereo pair: both eyes' views for this tick's double drawing
static volatile bool g_pairReady;     // a pair was located this tick (the viewport draw takes it)
static bool g_held;                   // a menu paused the game: the frozen world drawn in stereo (HookViewportDraw)
static DWORD g_lastPairTick;          // the last pair the camera update made, and whether it was the first-person view
static bool g_lastPairFirst;
static volatile int g_singleEye = -1;   // AFR: the eye of this frame (the viewport draw and the HUD split need it)
static volatile bool g_drawPovOn;     // the viewport drawing under way: the render's view point is g_drawPov
static TPOV g_drawPov;
float CameraDrawRollDegrees()
{
    return (short)(uint16_t)(g_drawPovOn ? g_drawPov.roll : g_headPov.roll) * (360.0f / 65536.0f);
}
static int g_debugPairSame;           // debug "pairsame 1": both drawings get the left eye's view
void CameraDebugPairSame(int on) { g_debugPairSame = on; Log("camera: pairsame %d", on); }
static void* g_pairCam;               // the camera (FillCameraCache's this) of the pair: its cache is the view drawn
static long g_drawPovCalls;           // debug: view point substitutions in the drawing under way
static bool g_pairDraw;             // FViewport::Draw is hooked: both eyes per tick
static volatile bool g_aimValid;
static uintptr_t g_aimPC;
static volatile float g_moveYawDelta;
static volatile uintptr_t g_playerPawn;  // the controller's pawn, any view
static volatile DWORD g_playerPawnTick;
static Vec3 g_headCal = { 0, 0, 0 };    // the eyes relative to the head bone, in the pawn's yaw frame (calibrated in play)
static bool g_headCalValid;
static bool g_scene;                   // a scripted view, seen from the robot's head
static bool g_sceneAlign;              // just entered: line the head's forward up with the game's camera
static int g_sceneYawOff;              // the scene's body yaw - the pawn's (a lying robot's yaw means nothing)
static int g_sceneFrames;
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
// A first-person scene: the game's own camera (HookSetFromPOV gives it to the PC, not the head's view - item 15)
static TPOV g_sceneGamePov;
static uintptr_t g_scenePC;
static DWORD g_sceneGameTick;
static bool g_special;                 // a special move plays (FirstPerson)
static std::mutex g_grappleMutex;
static uintptr_t g_grappleMove;
static DWORD g_grappleTick;
static float g_grappleLocal[3];

bool CameraGrappleTarget(float local[3], uintptr_t& move)
{
    std::lock_guard<std::mutex> lock(g_grappleMutex);
    if (!g_grappleMove || GetTickCount() - g_grappleTick > 250) return false;
    move = g_grappleMove;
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
uintptr_t CameraPlayerController() { return g_aimPC; }
// the game's cinematic mode (a Matinee scene: PlayerController.bCinematicMode) - the scenes the game's B
// (SkipMatinee) skips; not the levers' scripted views
static DWORD g_cineOnTick;   // cinematic mode came on then (the scene skip picks the scene started with it)
bool CameraCinematic()
{
    static int off = -2;
    static uint32_t mask;
    if (off == -2) {
        off = PropOffset("Engine.PlayerController.bCinematicMode", &mask);
        Log("camera: PlayerController.bCinematicMode +%X/%X", off, mask);
    }
    uintptr_t pc = g_aimPC;
    if (off < 0 || !pc) return false;
    bool on = (ReadU32(pc + off) & mask) != 0;
    static bool was;
    if (on != was) { was = on; if (on) g_cineOnTick = GetTickCount(); Log("camera: cinematic mode %s", on ? "on" : "off"); }
    return on;
}
uintptr_t CameraPlayerPawn() { return GetTickCount() - g_playerPawnTick < 500 ? g_playerPawn : 0; }
float CameraVehicleSteer() { return GetTickCount() - g_vehicleTick < 250 ? g_vehicleSteer : 0.0f; }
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

static volatile uintptr_t g_fpPawn;

// Hands and the gun stop at walls (Titanfall 2 VR's): the hand is where the line from the head to it first meets the
// world, and the hand goes back along its aim until the gun's barrel (WallGunLength; a free hand WallHandLength) is
// out of the wall too. The body's arms reach the stopped hand, and the gun hand's aim (the shots' start) moves with it:
// a barrel at a wall shoots the wall.
bool WorldWallHit(uintptr_t source, const float a[3], const float b[3], float* t, uintptr_t* actor = nullptr);   // pull.cpp
static Vec3 g_wallPush[2];        // how far the hand was moved out of the world (uu, world)
static int g_wallDbg;             // debug "walldbg 1"
void CameraWallDebug(int on) { g_wallDbg = on; Log("debug: walldbg %d", on); }
static Vec3 WallStop(uintptr_t pawn, int h, const Vec3& head, const Vec3& hand, const Vec3& dir, float reach)
{
    const float kMargin = 4.0f;
    Vec3 p = hand;
    float a[3] = { head.x, head.y, head.z }, b[3] = { p.x, p.y, p.z }, t;
    Vec3 hd = CSub(p, head);
    float hl = sqrtf(hd.x * hd.x + hd.y * hd.y + hd.z * hd.z);
    bool inWall = false, tipWall = false;
    uintptr_t what = 0, what2 = 0;
    if (hl > 1.0f && WorldWallHit(pawn, a, b, &t, &what)) {
        p = CAdd(head, CScl(hd, fmaxf(t - kMargin / hl, 0.0f)));
        inWall = true;
    }
    // the barrel: from the hand along the aim
    float c[3] = { p.x, p.y, p.z }, e[3] = { p.x + dir.x * reach, p.y + dir.y * reach, p.z + dir.z * reach };
    if (reach > 1.0f && WorldWallHit(pawn, c, e, &t, &what2)) {
        p = CSub(p, CScl(dir, reach * (1.0f - t) + kMargin));
        tipWall = true;
        // backing off along the aim must not put the hand into another wall (behind it, a corner)
        float f[3] = { p.x, p.y, p.z };
        Vec3 bd = CSub(p, head);
        float bl = sqrtf(bd.x * bd.x + bd.y * bd.y + bd.z * bd.z);
        if (bl > 1.0f && WorldWallHit(pawn, a, f, &t)) p = CAdd(head, CScl(bd, fmaxf(t - kMargin / bl, 0.0f)));
    }
    if (g_wallDbg) {
        static DWORD told[2];
        if ((inWall || tipWall) && GetTickCount() - told[h] > 500) {
            told[h] = GetTickCount();
            Vec3 m = CSub(p, hand);
            char n1[96] = "-", n2[96] = "-";
            if (what) ObjName(what, n1, sizeof n1);
            if (what2) ObjName(what2, n2, sizeof n2);
            Log("walls: hand %d%s%s, moved %.0f uu (head %.0f uu from it; %s / %s)", h, inWall ? " in the wall" : "",
                tipWall ? " barrel in the wall" : "", sqrtf(m.x * m.x + m.y * m.y + m.z * m.z), hl, n1, n2);
        }
    }
    return CSub(p, hand);
}
static struct { bool valid; Vec3 rel; Mat3 rot; } g_hand[2];   // grip poses: world offset from the pawn, axes
static struct { bool valid; Vec3 rel; Mat3 rot; } g_head;      // the middle of the eyes: world offset from the pawn, axes (body IK)
static volatile DWORD g_handTick;

bool CameraHandPose(int hand, float rel[3], float axes[3][3])
{
    if (hand < 0 || hand > 1 || !g_hand[hand].valid || GetTickCount() - g_handTick > 250) return false;
    rel[0] = g_hand[hand].rel.x; rel[1] = g_hand[hand].rel.y; rel[2] = g_hand[hand].rel.z;
    for (int c = 0; c < 3; c++) for (int r = 0; r < 3; r++) axes[c][r] = g_hand[hand].rot.m[r][c];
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
    out[0] = which ? -g_cfg.chaseDistance : g_cfg.vehicleEyeForward;
    out[1] = which ? g_cfg.chaseHeight : g_cfg.vehicleEyeHeight;
    out[2] = 0.0f;
}
static bool VehicleViewEditing() { std::lock_guard<std::mutex> lock(g_vvMutex); return g_vv.editing; }

bool CameraVehicleViewBegin(float v[3], int* chase, char* form, int n)
{
    if (!WeaponsVehicleForm() || GetTickCount() - g_fpTick > 250) return false;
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
        if (!g_vv.form[0] || !WeaponsVehicleForm()) return false;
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

bool CameraAimRotation(int& pitch, int& yaw)
{
    if (!g_aimValid) return false;
    pitch = g_aimPov.pitch; yaw = g_aimPov.yaw;
    return true;
}
bool CameraHeadYaw(float* uu)
{
    if (GetTickCount() - g_fpTick >= 250 || g_scene) return false;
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
uintptr_t CameraFirstPersonPawn() { return GetTickCount() - g_fpTick < 250 ? g_fpPawn : 0; }

// The pickup a squeeze of the grip would pull (pull.cpp): its place in the headset's LOCAL space for the dot (vr.cpp)
// - the inverse of the eyes' world = base + body x (XrToUE(local) x scale).
bool CameraWorldToVR(const float w[3], float local[3])
{
    if ((GetTickCount() - g_fpTick >= 250 && !g_held) || g_scene) return false;   // (held: the base as the pause left it)
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    Vec3 d = CSub(Vec3{ w[0], w[1], w[2] }, g_base), u;
    u.x = body.m[0][0] * d.x + body.m[1][0] * d.y + body.m[2][0] * d.z;   // (body transposed: world -> body axes)
    u.y = body.m[0][1] * d.x + body.m[1][1] * d.y + body.m[2][1] * d.z;
    u.z = body.m[0][2] * d.x + body.m[1][2] * d.y + body.m[2][2] * d.z;
    float s = 1.0f / kWorldScale;
    local[0] = u.y * s; local[1] = u.z * s; local[2] = -u.x * s;   // (UE x fwd, y right, z up -> OpenXR)
    return true;
}

// The other way (plant.cpp: the det-pack shown by the player): a point of the headset's local space in the world, and
// with point = false a direction (no base, no scale)
bool CameraVRToWorld(const float local[3], float w[3], bool point)
{
    if ((GetTickCount() - g_fpTick >= 250 && !g_held) || g_scene) return false;
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    float s = point ? kWorldScale : 1.0f;
    Vec3 u = { -local[2] * s, local[0] * s, local[1] * s };   // (OpenXR -> UE x fwd, y right, z up)
    Vec3 o = point ? g_base : Vec3{ 0, 0, 0 };
    w[0] = o.x + body.m[0][0] * u.x + body.m[0][1] * u.y + body.m[0][2] * u.z;
    w[1] = o.y + body.m[1][0] * u.x + body.m[1][1] * u.y + body.m[1][2] * u.z;
    w[2] = o.z + body.m[2][0] * u.x + body.m[2][1] * u.y + body.m[2][2] * u.z;
    return true;
}


static void PullMarkToVR()
{
    float c[3] = {}, r = 0;
    if (!PullMarkWorld(c, r)) { VRSetPullMark(false, c, 0); return; }
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    Vec3 d = CSub(Vec3{ c[0], c[1], c[2] }, g_base), u;
    u.x = body.m[0][0] * d.x + body.m[1][0] * d.y + body.m[2][0] * d.z;   // (body transposed: world -> body axes)
    u.y = body.m[0][1] * d.x + body.m[1][1] * d.y + body.m[2][1] * d.z;
    u.z = body.m[0][2] * d.x + body.m[1][2] * d.y + body.m[2][2] * d.z;
    float s = 1.0f / kWorldScale, local[3] = { u.y * s, u.z * s, -u.x * s };   // (UE x fwd, y right, z up -> OpenXR)
    VRSetPullMark(true, local, r * s);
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
int g_shotDbg;                           // debug "shotdbg <0|1>"
int g_shotMove = -1;                     // debug "shotmove <0|1>" (-1: ShotFromHand)
static int __fastcall HookLineCheck(void* world, void* edx, uint8_t* hit, void* source, void* unused, const float* end,
                                    const float* start, unsigned flags, const float* extent, void* a, void* b)
{
    uintptr_t pawn = g_playerPawn;
    if (!pawn || WeaponsMountedTurret(pawn) || (uintptr_t)source != pawn || GetCurrentThreadId() != g_gameTid || g_fp.location <= 0)
        return g_origLineCheck(world, edx, hit, source, unused, end, start, flags, extent, a, b);
    float s2[3], e2[3], l[3], len = 0.0f, along = 0.0f, fromPawn = 1e9f;
    bool moved = false, fresh = GetTickCount() - g_shotAimTick < 250;
    __try {
        const float* p = (const float*)(pawn + g_fp.location);
        float d[3] = { start[0] - p[0], start[1] - p[1], start[2] - p[2] };
        fromPawn = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        for (int k = 0; k < 3; k++) l[k] = end[k] - start[k];
        len = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
        Vec3 ad = RotatorToMat(g_aimPov.pitch, g_aimPov.yaw, 0).col(0);
        along = len > 0.0f ? (l[0] * ad.x + l[1] * ad.y + l[2] * ad.z) / len : 0.0f;
        float o[3] = { start[0] - g_aimPov.x, start[1] - g_aimPov.y, start[2] - g_aimPov.z };
        float t = o[0] * ad.x + o[1] * ad.y + o[2] * ad.z;
        float q[3] = { o[0] - ad.x * t, o[1] - ad.y * t, o[2] - ad.z * t };
        bool offRay = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] > 25.0f || t < -1.0f;
        int on = g_shotMove >= 0 ? g_shotMove : g_cfg.shotFromHand;
        bool aimed = on && fresh && len > 5000.0f && along > 0.995f && fromPawn < 400.0f;
        if (fresh && g_vehicleShotValid && flags == 0x228bf && len > 5000.0f && fromPawn < 400.0f && along > 0.995f) {
            Vec3 shot = RotatorToMat(g_vehicleShot.pitch, g_vehicleShot.yaw, 0).col(0);
            s2[0] = g_vehicleShot.x; s2[1] = g_vehicleShot.y; s2[2] = g_vehicleShot.z;
            e2[0] = s2[0] + shot.x * len; e2[1] = s2[1] + shot.y * len; e2[2] = s2[2] + shot.z * len;
            moved = true;
            aimed = false;
        }
        // the game's own start a step ahead along the ray stays - unless a wall is in that step (the barrel at a
        // wall: the trace jumped past it and the shot went through)
        float ao[3] = { g_aimPov.x, g_aimPov.y, g_aimPov.z }, wt;
        if (aimed && !offRay && t > 1.0f && WorldWallHit(pawn, ao, start, &wt)) offRay = true;
        if (aimed && offRay) {
            s2[0] = g_aimPov.x; s2[1] = g_aimPov.y; s2[2] = g_aimPov.z;
            for (int k = 0; k < 3; k++) e2[k] = s2[k] + l[k];
            moved = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { moved = false; }
    const float* s0 = start;
    if (moved) { start = s2; end = e2; }
    int r = g_origLineCheck(world, edx, hit, source, unused, end, start, flags, extent, a, b);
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

// A world point in the headset's LOCAL space (the inverse of the eyes' world = base + body x (XrToUE(local) x scale))
static void WorldToVR(const Vec3& w, float out[3])
{
    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
    Vec3 d = CSub(w, g_base), u;
    u.x = body.m[0][0] * d.x + body.m[1][0] * d.y + body.m[2][0] * d.z;   // (body transposed: world -> body axes)
    u.y = body.m[0][1] * d.x + body.m[1][1] * d.y + body.m[2][1] * d.z;
    u.z = body.m[0][2] * d.x + body.m[1][2] * d.y + body.m[2][2] * d.z;
    float s = 1.0f / kWorldScale;
    out[0] = u.y * s; out[1] = u.z * s; out[2] = -u.x * s;   // (UE x fwd, y right, z up -> OpenXR)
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
    if (!cls) cls = FindObject("TnLookAroundCameraActor", FindObject("Class"));
    uintptr_t o = cam ? ReadU32(cam + 0x33C) : 0;   // (Camera.ViewTarget.Target)
    if (o && ObjClass(o) != cls) o = 0;
    if (o != last) {
        last = o;
        char p[256] = "-";
        if (o) ObjPath(o, p, sizeof p);
        Log("camera: the scene looks around with %s", p);
        if (o)
            Log("camera: (its limits: left %.0f right %.0f up %.0f down %.0f deg)", *(float*)(o + kLacLeft),
                *(float*)(o + kLacRight), *(float*)(o + kLacUp), *(float*)(o + kLacDown));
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
        LARGE_INTEGER freq, start, t;
        QueryPerformanceFrequency(&freq);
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
        bool ok = false;
        ReadU32(list[i] + kLacLoc, &ok);
        if (!ok || ObjClass(list[i]) != cls) continue;
        float* l = (float*)(list[i] + kLacLoc);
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
        int32_t* rot = (int32_t*)(lac + kLacRot);
        int32_t* in = (int32_t*)(lac + kLacInput);
        auto clampTo = [](float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; };
        float p = clampTo(deg(wantPitch - rot[0]), -*(float*)(lac + kLacDown), *(float*)(lac + kLacUp));
        float y = clampTo(deg(wantYaw - rot[1]), -*(float*)(lac + kLacLeft), *(float*)(lac + kLacRight));
        in[0] = (int32_t)(p / 57.2958f / kUURotToRad);
        in[1] = (int32_t)(y / 57.2958f / kUURotToRad);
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
static bool SceneKeepsGameCamera(uintptr_t viewTarget, uintptr_t pawn)
{
    static uintptr_t vtWas, pawnWas;
    static bool keep;
    if (viewTarget == vtWas && pawn == pawnWas) return keep;
    vtWas = viewTarget;
    pawnWas = pawn;
    char scene[96] = "", level[96] = "", vt[96] = "?";
    if (LiveObject(viewTarget)) { ObjName(PackageOf(viewTarget), scene, sizeof scene); ObjName(viewTarget, vt, sizeof vt); }
    if (LiveObject(pawn)) ObjName(PackageOf(pawn), level, sizeof level);
    keep = NameInList(g_cfg.cutsceneGameCamera, scene) || NameInList(g_cfg.cutsceneGameCamera, level);
    static char logged[96];
    static bool keepLogged;
    if (strcmp(logged, scene) || keep != keepLogged) {
        strcpy_s(logged, scene);
        keepLogged = keep;
        Log("camera: scripted views in %s (%s, the level %s): %s", scene, vt, level,
            keep ? "the game's camera (CutsceneGameCamera)" : "from the robot's head when it is near");
    }
    return keep;
}

// The player's own pawn is the view target: draw from its eyes, aim with the right controller. false = not the
// player's view (the caller applies the head only).
static bool FirstPerson(uintptr_t cam, TPOV* pov, const VREyeView& eye)
{
    g_aimValid = false;
    g_vehicleShotValid = false;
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
        if (!leverFollow && leverEndAt && tick - leverEndAt < 1500) {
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
    bool leverView = leverOn || (pawn && !fake && leverCam && viewTarget == leverCam && (leverFollow || tick - leverCamAt < 2500));
    if (!leverView) leverCam = 0;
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
    if (pawn && !leverView && (fake || ReadU32(cam + g_fp.viewTarget) != pawn)) {
        static int hidOff = -2;
        static uint32_t hidMask;
        if (hidOff == -2) { hidOff = PropOffset("Engine.Actor.bHidden", &hidMask); Log("camera: Actor.bHidden +%X mask %X", hidOff, hidMask); }
        float dx = pov->x - loc[0], dy = pov->y - loc[1], dz = pov->z - loc[2];
        float head[3];
        bool nearCam = fake || dx * dx + dy * dy + dz * dz < 2500.0f * 2500.0f;
        bool shown = hidOff > 0 && hidMask && !(ReadU32(pawn + hidOff) & hidMask);
        g_scenePuppet = false;
        bool sceneFp = g_cfg.cutsceneFirstPerson && (fake || !SceneKeepsGameCamera(ReadU32(cam + g_fp.viewTarget), pawn));
        bool ok = sceneFp && nearCam && shown && SceneHeadWorld(head) && !WeaponsVehicleForm();
        // a cinematic with the player's character as a puppet (the pawn far away or hidden): from the puppet's head
        if (!ok && sceneFp && !fake) {
            BodyWantPuppet();
            float at[3] = { pov->x, pov->y, pov->z }, my;
            if (BodyPuppetHead(at, 2500.0f, g_puppetHead, &my, g_puppetEye, g_puppetFace)) {
                g_puppetYaw = fmodf(my - (g_meshYawKnown ? g_meshYawOff : -16384.0f) + 131072.0f, 65536.0f);
                g_scenePuppet = ok = true;
            }
        }
        if (eye.eye == 0) g_sceneFrames = ok ? g_sceneFrames + 1 : 0;
        bool was = g_scene;
        g_scene = ok && (g_scene || g_sceneFrames >= 3);
        // (lined up on entering; back within 3 s it keeps the line - no jump of the view)
        if (g_scene && !was && (!leftAt || GetTickCount() - leftAt > 3000)) g_sceneAlign = true;
        if (!g_scene && was) leftAt = GetTickCount();
        if (g_scene != was)
            Log("camera: scripted view %s (the game's camera %.0f from the pawn, %s)", g_scene ? "seen from the robot's head" : "left to the game's camera",
                sqrtf(dx * dx + dy * dy + dz * dz), shown ? "shown" : "hidden");
        scene = g_scene;
    } else if (g_scene) {
        g_scene = false;
        g_sceneFrames = 0;
        Log("camera: scripted view over");
    }
    if (!pawn || (ReadU32(cam + g_fp.viewTarget) != pawn && !scene && !leverView)) {
        if (g_bodyInit) Log("camera: first person off (pawn %08X, view target %08X)", (unsigned)pawn, ReadU32(cam + g_fp.viewTarget));
        g_bodyInit = false;
        return false;
    }

    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    float dt = g_lastFrame.QuadPart ? (float)((now.QuadPart - g_lastFrame.QuadPart) / (double)f.QuadPart) : 0.0f;
    g_lastFrame = now;
    if (dt > 0.1f) dt = 0.1f;
    g_turnDt += dt;
    // the body turns once per eye pair (on the left eye), so both eyes of a pair share it
    // (the body's yaw as first person last had it: a scripted view starting within 1.5 s goes on from there)
    static float keptYaw;
    static DWORD keptYawAt;
    if (!g_bodyInit) {
        g_bodyYaw = scene && keptYawAt && GetTickCount() - keptYawAt < 1500 ? keptYaw : (float)pov->yaw;
        g_bodyInit = true;
        g_turnDt = 0.0f;
        Log("camera: first person on, body yaw %.1f deg", g_bodyYaw * 360.0f / 65536.0f);
    }
    static int rotOff = -2;
    if (rotOff == -2) { rotOff = PropOffset("Engine.Actor.Rotation"); Log("camera: Actor.Rotation +%X", rotOff); }
    bool pawnYawOk = rotOff > 0;
    int pawnYaw = pawnYawOk ? (int)(ReadU32(pawn + rotOff + 4, &pawnYawOk) & 0xFFFF) : 0;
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
    // a switch between the pawn and a puppet changes what the yaw is measured on: lined up again
    static bool lastPuppet;
    if (scene && eye.eye == 0 && g_scenePuppet != lastPuppet) g_sceneAlign = true;
    lastPuppet = g_scenePuppet;
    // [VR] CutsceneFollowBody: a turn the animation makes inside the mesh (the actor does not turn) - the 180 deg turn
    // of a cinematic, the head turning to whom it speaks to - joins the yaw: the robot's face (body.cpp, its yaw from
    // the pawn's), else the pelvis. Followed once it is CutsceneFollowAngle (35 deg; the pelvis 45: it sways 20-25 deg
    // in chapter II's first scene) away from the last followed one, then until it is calm; the turn glide
    // (CutsceneTurnTime) smooths it.
    static float boneFollow;
    static bool boneFollowing, followFace;
    static int boneCalm;
    float boneD = 0.0f, faceE[3], faceF[3], faceYaw = 0.0f;
    bool faceOk = scene && SceneFace(faceE, faceF) && FaceYawOf(faceF, &faceYaw);
    bool boneOk = scene && g_cfg.cutsceneFollowBody && (faceOk || BodyBoneYawDelta(g_scenePuppet, &boneD));
    if (boneOk && faceOk) boneD = remainderf(faceYaw - (float)pawnYaw, 65536.0f);
    if (boneOk && eye.eye == 0) {
        if (faceOk != followFace && !g_sceneAlign) {
            // the turn measured another way (the face <-> the pelvis): the view stays where it is
            g_sceneYawOff = (g_sceneYawOff + (int)boneFollow - (int)boneD) & 0xFFFF;
            boneFollow = boneD;
            boneFollowing = false;
            Log("camera: the scene's turn now from %s", faceOk ? "the robot's face" : "its pelvis (no face)");
        }
        followFace = faceOk;
        float e = remainderf(boneD - boneFollow, 65536.0f);
        if (g_sceneAlign) { boneFollow = boneD; boneFollowing = false; e = 0.0f; }
        float limit = (faceOk ? fmaxf(g_cfg.cutsceneFollowAngle, 5.0f) : 45.0f) * 65536.0f / 360.0f;
        if (fabsf(e) > limit && !boneFollowing) {
            boneFollowing = true;
            Log("camera: the scene turns the %s %.0f deg - the view follows", faceOk ? "robot's face" : "body", e * 360.0f / 65536.0f);
        }
        if (boneFollowing) {
            boneFollow = boneD;
            boneCalm = fabsf(e) < 90.0f ? boneCalm + 1 : 0;
            if (boneCalm > 30) boneFollowing = false;
        }
    }
    int pawnYawRaw = pawnYaw;
    if (boneOk) pawnYaw = (pawnYaw + (int)boneFollow) & 0xFFFF;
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
    if (!scene) sceneTurn = 0.0f;
    if (scene && pawnYawOk) {
        if (g_sceneAlign && eye.eye == 0) {
            int hp, hy, hr;
            MatToRotator(XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)), hp, hy, hr);
            // the head's forward lined up with where the robot's face looks (else the game's camera): lined up with the
            // game's camera, a shot of the robot from the front turned the view round - the head looked another way
            int ref = faceOk ? (int)faceYaw : pov->yaw;
            g_sceneYawOff = (ref - hy - pawnYaw) & 0xFFFF;
            g_sceneAlign = false;
            sceneTurn = 0.0f;
            Log("camera: scripted view lined up with %s (pawn yaw + %.0f deg; the game's camera looks %.0f deg from it)",
                faceOk ? "the robot's face" : "the game's camera", (short)(uint16_t)((ref - pawnYaw) & 0xFFFF) * kUURotToRad * 57.2958f,
                (short)(uint16_t)((pov->yaw - ref) & 0xFFFF) * kUURotToRad * 57.2958f);
        }
        // The scene's yaw is glided to ([VR] CutsceneTurnTime, seconds; 0 = at once): entering a scripted view used to
        // turn the world to the game's camera in one frame - a sudden turn in the headset.
        if (eye.eye == 0) {
            float t = stickTurn();
            if (t != 0.0f) {
                sceneTurn = fmodf(sceneTurn + t + 65536.0f, 65536.0f);
                g_bodyYaw = fmodf(g_bodyYaw + t + 65536.0f, 65536.0f);
                g_sceneUserTurn = fmodf(g_sceneUserTurn + t + 65536.0f, 65536.0f);
            }
        }
        float target = fmodf((float)((pawnYaw + g_sceneYawOff) & 0xFFFF) + sceneTurn, 65536.0f);
        static DWORD yawLogAt;
        if (eye.eye == 0 && GetTickCount() - yawLogAt > 1000) {   // what the scene's view yaw is made of
            yawLogAt = GetTickCount();
            auto dg = [](float uu) { return remainderf(uu, 65536.0f) * 360.0f / 65536.0f; };
            Log("camera: scene yaw - %s %.0f + %s %.0f%s + line-up %.0f + own turn %.0f = %.0f, the body %.0f",
                g_scenePuppet ? "puppet" : "pawn", dg((float)pawnYawRaw), faceOk ? "face" : "pelvis", boneOk ? dg(boneFollow) : 0.0f,
                boneFollowing ? " (following)" : "", dg((float)g_sceneYawOff), dg(sceneTurn), dg(target), dg(g_bodyYaw));
        }
        if (g_cfg.cutsceneTurnTime <= 0.01f) {
            g_bodyYaw = target;
            g_turnDt = 0.0f;
        } else if (eye.eye == 0) {
            float diff = (float)(short)(uint16_t)(((int)target - (int)g_bodyYaw) & 0xFFFF);
            float k = 1.0f - expf(-g_turnDt / (g_cfg.cutsceneTurnTime / 3.0f));
            g_bodyYaw = fabsf(diff) < 40.0f ? target : fmodf(g_bodyYaw + diff * k + 65536.0f, 65536.0f);
            g_turnDt = 0.0f;
        }
    } else if (eye.eye == 0) {
        float turn = stickTurn();
        static DWORD vehicleLookAt;
        static bool following;
        if (fabsf(turn) > 0.01f) vehicleLookAt = GetTickCount();
        LONG face = InterlockedExchange(&g_faceYaw, -1);
        if (face >= 0) { g_bodyYaw = (float)face; turn = 0.0f; g_vehLook = 0.0f; Log("camera: body faces %.1f deg", face * 360.0f / 65536.0f); }
        // [VR] VehicleViewFollow / VehicleViewReturn (user, 2026-11-17: "I did not ask to remove the follow of the
        // vehicle's heading ... as in GTA"): in vehicle form the view eases to the vehicle's heading (VehicleViewFollow
        // s; the chase camera too); the right stick looks aside on top of it (g_vehLook), and VehicleViewReturn s after
        // the stick was last used that look eases back to the heading. The steering (the gaze's, the arrow's) takes
        // the stick's look off, so a look aside never steers; the follow makes the arrow / the gaze a held turn: off
        // the vehicle's heading it keeps turning, ahead it goes straight.
        bool follow = WeaponsVehicleForm() && pawnYawOk && g_cfg.vehicleViewFollow > 0.01f && face < 0;
        if (follow) {
            if (!following) Log("camera: the view follows the vehicle's heading (%.2f s; the stick's look back after %.1f s)",
                g_cfg.vehicleViewFollow, g_cfg.vehicleViewReturn);
            float head = g_bodyYaw - g_vehLook;
            head += remainderf((float)pawnYaw - head, 65536.0f) * (1.0f - expf(-g_turnDt / g_cfg.vehicleViewFollow));
            g_vehLook = remainderf(g_vehLook + turn, 65536.0f);
            if (g_vehLook != 0.0f && GetTickCount() - vehicleLookAt > (DWORD)(fmaxf(g_cfg.vehicleViewReturn, 0.0f) * 1000.0f)) {
                g_vehLook *= expf(-g_turnDt / 0.4f);
                if (fabsf(g_vehLook) < 15.0f) g_vehLook = 0.0f;
            }
            g_bodyYaw = fmodf(head + g_vehLook + 131072.0f, 65536.0f);
        } else {
            g_vehLook = 0.0f;
            g_bodyYaw = fmodf(g_bodyYaw + turn + 65536.0f, 65536.0f);
        }
        following = follow;
        g_turnDt = 0.0f;
    }
    keptYaw = g_bodyYaw;
    keptYawAt = GetTickCount();
    float yr = g_bodyYaw * kUURotToRad;
    // The eye base: the robot's eyes; in vehicle form the driver's seat (VehicleEyeHeight/Forward) or the chase camera
    // (VehicleCamera=1: ChaseDistance behind, ChaseHeight up, along the body's yaw - which follows the vehicle's heading,
    // VehicleViewFollow). The seat is along the vehicle's own heading. Transforming glides the eyes there (about half a second); the chase camera
    // catches up with the vehicle smoothly. Made on the left eye; the right eye of the pair follows any pawn motion.
    bool vehicle = !scene && WeaponsVehicleForm();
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
    bool chaseWanted = vehicle && g_cfg.vehicleCamera == 1;
    // [VR] VehicleWorldScale: the vehicle at 1500 uu/s was 27 km/h at WorldScale 200 - slow in the headset. A smaller
    // scale makes the player smaller in the world (the eyes closer, the head's motion shorter): the same drive reads
    // faster (140: 39 km/h). Glided, the transform does not jump.
    if (eye.eye == 0) {
        float want = vehicle && g_cfg.vehicleWorldScale > 1.0f ? g_cfg.vehicleWorldScale : g_cfg.worldScale;
        if (g_curScale <= 0.0f) g_curScale = want;
        g_curScale += (want - g_curScale) * (1.0f - expf(-(g_pairDraw ? dt : dt * 2.0f) / 0.3f));
        if (fabsf(want - g_curScale) < 0.5f) g_curScale = want;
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
        if (vehicle && g_cfg.vehicleRoofClamp && full > 40.0f) {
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
    if (eye.eye == 0) {
        bool on = g_cfg.followSpecialMoves && !scene && !vehicle && g_headCalValid && pawnYawOk && !WeaponsMountedTurret(pawn) && CameraCinematic();
        if (on != g_special) Log("camera: a special move (the game's cinematic mode, the pawn in view) %s", on ? "- the eyes follow the robot's head" : "over");
        g_special = on;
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
        float height = chase ? chaseV[1] : vehicle ? vehEye : g_eyeUp;
        // on a mounted turret the eyes go up ([VR] TurretEyeUp, metres) to see over it: at the robot's eye height the
        // turret's body filled the view (the game's own turret camera sits above and behind)
        if (!vehicle && !scene && WeaponsMountedTurret(pawn)) height += g_cfg.turretEyeUp * kWorldScale;
        float forward = chase ? chaseV[0] : vehicle ? seatV[0] : g_eyeForward;
        float side = chase ? chaseV[2] : vehicle ? seatV[2] : 0.0f;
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
        bool seated = !vehicle && !scene && pawnYawOk && WeaponsMountedTurret(pawn);
        seat += ((seated ? 1.0f : 0.0f) - seat) * (1.0f - expf(-pdt / 0.25f));
        if (seat < 0.002f) seat = 0.0f;
        float oy = yr, of = g_baseFwd, ou = g_baseUp;
        // [VR] the driver's seat is the vehicle's own (user, 2026-11-17: "the camera at the nose, the cockpit ... turning
        // right the nose comes into my face"): set along the vehicle's heading, not the view's - the view turned
        // (the stick's look, the follow's lag) swung a seat 300 uu forward round the vehicle's middle. (body.cpp
        // VehicleSeatCompose reads it in the vehicle's frame too.) The chase camera stays behind along the view.
        static float vseat;
        bool inSeat = vehicle && !chase && pawnYawOk;
        vseat += ((inSeat ? 1.0f : 0.0f) - vseat) * (1.0f - expf(-pdt / 0.25f));
        if (vseat < 0.002f) vseat = 0.0f;
        if (vseat > 0.998f) vseat = 1.0f;
        if (vseat > 0.0f && pawnYawOk) oy = yr + remainderf(pawnYaw * kUURotToRad - yr, 6.2831853f) * vseat;
        if (seat > 0.0f && pawnYawOk) {
            oy = yr + remainderf(pawnYaw * kUURotToRad - yr, 6.2831853f) * seat;
            // ... and pitches with it (the pawn's pitch is the gun's too): the robot leans over the gun as it aims
            // down, the eyes go with its head
            bool ok = true;
            float pp = (float)(short)(uint16_t)(ReadU32(pawn + rotOff, &ok) & 0xFFFF) * kUURotToRad * seat;
            if (ok && fabsf(pp) < 1.2f) {
                of = g_baseFwd * cosf(pp) - g_baseUp * sinf(pp);
                ou = g_baseFwd * sinf(pp) + g_baseUp * cosf(pp);
            }
        }
        Vec3 want = { loc[0] + cosf(oy) * of - sinf(oy) * g_baseSide, loc[1] + sinf(oy) * of + cosf(oy) * g_baseSide, loc[2] + ou };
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
            g_seatShiftW += ((have ? 1.0f : 0.0f) - g_seatShiftW) * (1.0f - expf(-pdt / 0.3f));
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
        {   // (the special move's offset from the usual eyes to the animated head's, glided)
            static Vec3 spOff;
            Vec3 spWant = { 0, 0, 0 };
            float hw[3];
            if (g_special && BodyHeadWorld(hw))
                spWant = CSub(CAdd(Vec3{ hw[0], hw[1], hw[2] }, Mul(RotatorToMat(0, HeadCalYaw(pawnYaw), 0), g_headCal)), want);
            float ks = 1.0f - expf(-pdt / (g_special ? 0.1f : 0.25f));
            spOff = CAdd(spOff, CScl(CSub(spWant, spOff), ks));
            if (fabsf(spOff.x) + fabsf(spOff.y) + fabsf(spOff.z) < 0.3f && !g_special) spOff = { 0, 0, 0 };
            want = CAdd(want, spOff);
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
        g_chaseValid = chase;
        g_baseInit = true;
    } else {
        g_base = CAdd(g_base, CSub(Vec3{ loc[0], loc[1], loc[2] }, g_basePawn));
    }
    g_basePawn = { loc[0], loc[1], loc[2] };
    base = g_base;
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
    static bool grapple;
    if (eye.eye == 0) {
        static int grappler = PropOffset("TransGame.TnPawn._Grappler");
        static int active = PropOffset("TransGame.TnGrappler._ActiveMove");
        static int input = PropOffset("TransGame.TnEnvironmentGrappleMove._Input");
        static int target = PropOffset("TransGame.TnGrappleMove._TargetLocation");
        static uint32_t activeMask;
        static int flags = PropOffset("TransGame.TnGrappleMove._IsActive", &activeMask);
        uintptr_t service = grappler > 0 ? ReadU32(pawn + grappler) : 0;
        uintptr_t move = service && active > 0 ? ReadU32(service + active) : 0;
        float world[3];
        char cls[64];
        grapple = !scene && !vehicle && move && input > 0 && target > 0 && flags > 0 && activeMask &&
                  (ReadU32(move + flags) & activeMask) && ObjName(ObjClass(move), cls, sizeof cls) &&
                  !strcmp(cls, "TnEnvironmentGrappleMove") && ReadU32(move + input) && ReadVec(move + target, world);
        static uintptr_t toldMove;
        static bool toldGrapple;
        if (move != toldMove || grapple != toldGrapple) {   // (each move, and whether the hand pulls it)
            toldMove = move; toldGrapple = grapple;
            char mc[64] = "?";
            if (move) {
                ObjName(ObjClass(move), mc, sizeof mc);
                Log("camera: grapple move %08X %s: active %d, input %08X, scene %d, vehicle %d, view target %s - %s",
                    (unsigned)move, mc, flags > 0 && activeMask ? (ReadU32(move + flags) & activeMask) != 0 : -1,
                    input > 0 ? ReadU32(move + input) : 0, (int)scene, (int)vehicle,
                    ReadU32(cam + g_fp.viewTarget) == pawn ? "the pawn" : "another", grapple ? "the hand pulls it" : "not the hand's");
            }
        }
        std::lock_guard<std::mutex> lock(g_grappleMutex);
        g_grappleMove = grapple ? move : 0;
        if (grapple) {
            WorldToVR({ world[0], world[1], world[2] }, g_grappleLocal);
            g_grappleTick = GetTickCount();
        }
    }

    Mat3 body = RotatorToMat(0, (int)g_bodyYaw & 0xFFFF, 0);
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
    MatToRotator(Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw))), pov->pitch, pov->yaw, pov->roll);
    if (scene && eye.eye == 0) { g_sceneLookPawn = pawn; TPOV h = *pov; h.x = base.x; h.y = base.y; h.z = base.z; SceneLook(cam, gamePov, h); }
    else if (!scene) g_sceneLook.on = false;
    Vec3 off = XrToUE({ eye.px, eye.py, eye.pz });
    // A first-person scene with CutsceneLockHead: the eyes stay in the character's head however the player walks
    // round the room - only each eye's own offset from the middle of the head (half the IPD) is kept.
    {
        static bool lockWas;
        bool lock = scene && g_cfg.cutsceneLockHead;
        if (lock != lockWas) { lockWas = lock; Log("camera: the head %s the character's head in the scene", lock ? "locked in" : "free in"); }
        if (lock) off = CSub(off, headMid);
    }
    Vec3 w = Mul(body, Vec3{ off.x * kWorldScale, off.y * kWorldScale, off.z * kWorldScale });
    pov->x = base.x + w.x; pov->y = base.y + w.y; pov->z = base.z + w.z;
    pov->fov = eye.renderFovDeg;
    g_headPov = *pov;
    if (eye.eye == 0) g_headDrop = scene ? 0.0f : -off.z * kWorldScale;   // (LOCAL space: 0 = the head at the start)
    // calibrate the eyes against the head bone: standing up straight in ordinary play, the robot form
    if (!scene && !vehicle && !g_special && eye.eye == 0 && pawnYawOk && fabsf(g_headDrop) < 10.0f && g_baseFwd == g_eyeForward && g_baseUp == g_eyeUp &&
        !LeverInteractionActive()) {   // (not at a lever: its animation bends the robot)
        float hw[3];
        if (BodyHeadWorld(hw)) {
            Vec3 rel = Mul(RotatorToMat(0, (-HeadCalYaw(pawnYaw)) & 0xFFFF, 0), CSub(base, Vec3{ hw[0], hw[1], hw[2] }));
            if (!g_headCalValid) { g_headCal = rel; g_headCalValid = true; Log("camera: eyes from the head bone %.1f %.1f %.1f", rel.x, rel.y, rel.z); }
            else g_headCal = CAdd(g_headCal, CScl(CSub(rel, g_headCal), 0.02f));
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
            Vec3 mid = headMid;
            Vec3 hw = Mul(body, Vec3{ mid.x * kWorldScale, mid.y * kWorldScale, mid.z * kWorldScale });
            g_head.rel = { base.x + hw.x - loc[0], base.y + hw.y - loc[1], base.z + hw.z - loc[2] };
            g_head.rot = Mul(body, XrRotToUE(QuatToMat(eye.qx, eye.qy, eye.qz, eye.qw)));
            g_head.valid = !scene && !g_special;
        }
        for (int h = 0; h < 2; h++) {
            const VRHandPose& g = eye.grip[h];
            g_hand[h].valid = g.valid && !scene && (!g_special || LeverInteractionActive() || (grapple && h == 1));
            if (!g.valid) continue;
            float tension[3] = {};
            if (grapple) VRGrappleHandOffset(h, tension);
            Vec3 o = XrToUE({ g.px + tension[0], g.py + tension[1], g.pz + tension[2] });
            const float* ho = g_cfg.handOffset;   // (cm, body frame)
            const float cm = 0.01f * kWorldScale;
            Vec3 hw = Mul(body, Vec3{ o.x * kWorldScale + ho[0] * cm, o.y * kWorldScale + ho[1] * cm, o.z * kWorldScale + ho[2] * cm });
            g_hand[h].rel = { base.x + hw.x - loc[0], base.y + hw.y - loc[1], base.z + hw.z - loc[2] };
            // The hand sits where the real hand holds the controller (the grip pose's place) and points along the aim
            // ray (the aim pose's orientation), as in TWFC-VR. It used the grip pose's orientation: on real
            // controllers that is the handle's axis, tens of degrees off the aim - the robot's hands and the gun were
            // tilted against the real controller and the gun did not point where it shot. (MockXR gives both poses
            // the same orientation, so tests never showed it.)
            const VRHandPose& r = eye.aim[h].valid ? eye.aim[h] : g;
            g_hand[h].rot = Mul(body, XrRotToUE(QuatToMat(r.qx, r.qy, r.qz, r.qw)));
            g_wallPush[h] = {};
            // (not at a lever: the hand reaches into its frame for the crossbar)
            if (g_cfg.handsStopAtWalls && !scene && !vehicle && !grapple && !WeaponsMountedTurret(pawn) && !LeverInteractionActive()) {
                Vec3 at = { loc[0] + g_hand[h].rel.x, loc[1] + g_hand[h].rel.y, loc[2] + g_hand[h].rel.z };
                bool gun = h == 1 && !VRRightEmpty();   // (the aiming hand: pose 1, the gun's with SwapHands too)
                float reach = (gun ? g_cfg.wallGunLength : g_cfg.wallHandLength) * cm;
                g_wallPush[h] = WallStop(pawn, h, Vec3{ pov->x, pov->y, pov->z }, at, g_hand[h].rot.col(0), reach);
                g_hand[h].rel = CAdd(g_hand[h].rel, g_wallPush[h]);
            }
        }
        g_handTick = GetTickCount();
    }

    // the aim: the right controller's ray, starting at the hand (turned by the gun's AimTurn: where it shoots, apart
    // from where the gun model points - vr.cpp ShotPose)
    const VRHandPose& a = eye.shot;
    if (scene) {
        g_moveYawDelta = 0.0f;
    } else if (vehicle) {
        // vehicle form: the vehicle drives where the head looks (the gaze; the right controller only shoots), under
        // boost (left trigger) where the arrow over the left controller points.
        // The aim ray starts at the hand (or the eyes) in the view; with the chase camera that is behind the vehicle,
        // so the shots start at the vehicle's top and go to the point 50 m along the ray.
        const int leftHand = VRHandsSwapped() ? 1 : 0; // physical left controller
        const bool boostSteer = VRVehicleBoostSteering() && eye.aim[leftHand].valid;
        const auto& steering = boostSteer ? eye.aim[leftHand] : a;
        bool gaze = !boostSteer; // without boost, steer towards the headset gaze

        const int shotHand = 1;
        bool independentShot = (boostSteer || gaze) && eye.aim[shotHand].valid;
        Vec3 rayO, dir;
        if (gaze) {
            rayO = { pov->x, pov->y, pov->z };
            dir = RotatorToMat(pov->pitch, pov->yaw, 0).col(0);
        } else {
            Vec3 h = XrToUE({ steering.px, steering.py, steering.pz });
            Vec3 hw = Mul(body, Vec3{ h.x * kWorldScale, h.y * kWorldScale, h.z * kWorldScale });
            rayO = CAdd(base, hw);
            dir = Mul(body, XrRotToUE(QuatToMat(steering.qx, steering.qy, steering.qz, steering.qw))).col(0);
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
        // the stick's look aside (VehicleViewReturn) is not a steer: the aim (only the steering's while the right hand
        // shoots) goes where it would without it
        if (independentShot) aim.yaw = (aim.yaw - (int)g_vehLook) & 0xFFFF;
        if (boostSteer) {
            // A car under boost turns only through the synthetic stick (xinput_proxy.cpp), no hand pitch.
            // [VR] a flying vehicle (user, 2026-11-17: "steered by the left hand too ... pitch cannot be done") goes
            // where the arrow points, its pitch too, as it goes where the gaze points without the trigger: the game
            // steers it to the aim (the synthetic stick is for cars only - WeaponsNitro).
            if (!WeaponsFlyingForm()) aim.pitch = 0;
            // [VR] the nitro over (or not on yet) with the trigger held: the car steers itself to its aim - the
            // arrow's way (pinned to its own heading it did not turn at all: "sometimes a very big delay")
            if (WeaponsNitro()) aim.yaw = pawnYawOk ? pawnYaw : (int)g_bodyYaw;
        }
        aim.x = o.x; aim.y = o.y; aim.z = o.z;
        g_aimPov = aim;
        g_shotAimTick = 0;
        if (independentShot) {
            const auto& hand = eye.aim[shotHand];
            Vec3 handDir = Mul(body, XrRotToUE(QuatToMat(hand.qx, hand.qy, hand.qz, hand.qw))).col(0);
            Vec3 handO = CAdd(base, Mul(body, CScl(XrToUE({ hand.px, hand.py, hand.pz }), kWorldScale)));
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
        g_moveYawDelta = 0.0f;
        // a boosting vehicle ignores the aim and steers with the right stick only (xinput_proxy.cpp): steer towards
        // the aim, full stick at 25 degrees off
        static int rotOff = -2;
        if (rotOff == -2) { rotOff = PropOffset("Engine.Actor.Rotation"); Log("camera: Actor.Rotation +%X", rotOff); }
        bool ok = rotOff > 0;
        int vyaw = ok ? (int)ReadU32(pawn + rotOff + 4, &ok) : 0;
        if (ok) {
            int err = (short)(uint16_t)((aim.yaw - vyaw) & 0xFFFF);
            if (boostSteer) {
                // [VR] boost (user, 2026-11-15: "it goes the wrong way"): the vehicle drives where the blue arrow over
                // the left controller points - a world direction (the arrow's, through the body's yaw), not a turn
                // rate from the controller's angle in the room (that kept turning while the arrow pointed ahead of
                // the player but not along the room's forward axis). Turns until its heading is the arrow's, then
                // goes straight; full stick at 25 degrees off, as the gaze steering.
                Vec3 forward = Mul(body, XrRotToUE(QuatToMat(steering.qx, steering.qy, steering.qz, steering.qw))).col(0);
                // [VR] boost lag (user, 2026-11-15: "sometimes a very big delay"): the car answers a steer change
                // ~0.5 s late (its yaw inertia, the tyres) - steering until the heading met the arrow, it turned on
                // past it and swung back and forth. The steer aims at where the heading will be BoostSteerLead s on at
                // the vehicle's own yaw rate (filtered over ~80 ms), so it counter-steers before the overshoot.
                static LARGE_INTEGER rateAt;
                static int rateYaw;
                static float rate;   // rad/s, + = turning right (yaw up)
                LARGE_INTEGER nowQ, freqQ;
                QueryPerformanceCounter(&nowQ); QueryPerformanceFrequency(&freqQ);
                float rdt = rateAt.QuadPart ? (float)(nowQ.QuadPart - rateAt.QuadPart) / (float)freqQ.QuadPart : 1.0f;
                if (rdt > 0.005f) {
                    if (rdt < 0.25f) {
                        float r = (short)(uint16_t)((vyaw - rateYaw) & 0xFFFF) * kUURotToRad / rdt;
                        rate += (r - rate) * fminf(rdt / 0.08f, 1.0f);
                    } else rate = 0.0f;
                    rateAt = nowQ; rateYaw = vyaw;
                }
                float ahead = rate * fminf(fmaxf(g_cfg.boostSteerLead, 0.0f), 1.5f);
                float off = remainderf(atan2f(forward.y, forward.x) - g_vehLook * kUURotToRad - vyaw * kUURotToRad - ahead, 6.2831853f);
                static float lastSide = 1.0f;
                // straight back is ambiguous: keep the side the turn began on, never flip across 180 degrees
                if (fabsf(off) < 2.9670597f) lastSide = off > 0 ? 1.0f : -1.0f;
                else off = lastSide * fabsf(off);
                float flat = forward.x * forward.x + forward.y * forward.y;
                g_vehicleSteer = flat < 0.01f ? 0.0f : fminf(fmaxf(off / (25.0f * 0.0174533f), -1.0f), 1.0f);
                static DWORD told;
                if (GetTickCount() - told > 500) {
                    told = GetTickCount();
                    Log("camera: boost - the arrow %.0f deg, the vehicle %.0f deg turning %.0f deg/s (%.0f deg ahead): %.0f deg off, steer %.2f",
                        atan2f(forward.y, forward.x) * 57.29578f, (short)(uint16_t)(vyaw & 0xFFFF) * kUURotToRad * 57.29578f,
                        rate * 57.29578f, ahead * 57.29578f, off * 57.29578f, (float)g_vehicleSteer);
                }
            } else g_vehicleSteer = fminf(fmaxf(err * kUURotToRad / (25.0f * 0.0174533f), -1.0f), 1.0f);
            g_vehicleTick = GetTickCount();
        }
    } else if (a.valid) {
        TPOV aim = *pov;
        int roll;
        MatToRotator(Mul(body, XrRotToUE(QuatToMat(a.qx, a.qy, a.qz, a.qw))), aim.pitch, aim.yaw, roll);
        aim.roll = 0;
        Vec3 h = XrToUE({ a.px, a.py, a.pz });
        Vec3 hw = Mul(body, Vec3{ h.x * kWorldScale, h.y * kWorldScale, h.z * kWorldScale });
        aim.x = base.x + hw.x + g_wallPush[1].x; aim.y = base.y + hw.y + g_wallPush[1].y; aim.z = base.z + hw.z + g_wallPush[1].z;
        // Mounted weapons retain their native barrel origin in the view/trace hooks.
        const bool onTurretAim = WeaponsMountedTurret(pawn);
        if (eye.eye == 0 && !onTurretAim) {
            Vec3 origin = {aim.x, aim.y, aim.z}, direction = RotatorToMat(aim.pitch, aim.yaw, 0).col(0);
            UpdateAimHit(pawn, origin, direction);
            SetReticlePoint(origin, direction);
        }
        // running / dashing: the game turns the robot to the controller's rotation and runs that way - it goes where
        // the head looks instead
        bool sprint = VRSprinting();
        static bool sprintWas;
        if (sprint != sprintWas) { sprintWas = sprint; Log("camera: run / dash %s", sprint ? "- along the head" : "over"); }
        if (sprint) aim.yaw = pov->yaw;
        g_aimPov = aim;
        g_aimPC = pc;
        g_aimValid = true;
        g_shotAimTick = GetTickCount();
        // On a mounted turret (TnMountableTurretBase) the game turns the turret with its look input, not with the aim:
        // the look stick is fed from the difference between the controller's aim and where the turret points, so the
        // turret follows the controller (its YawRange / PitchRange still limit it). vr.cpp adds it to the pad.
        int tp = 0, ty = 0;
        if (WeaponsTurretAim(pawn, tp, ty)) {
            // [VR] TurretGrips: vr.cpp's handles turn with the turret (its yaw from the body, its pitch); held, they give
            // the aim in place of the controller's
            VRSetTurret(true, -remainderf((ty - (int)g_bodyYaw) * kUURotToRad, 6.2831853f), (short)(uint16_t)(tp & 0xFFFF) * kUURotToRad, tp, ty);
            int gp, gy;
            if (VRTurretGripAim(gp, gy)) { aim.pitch = gp & 0xFFFF; aim.yaw = gy & 0xFFFF; }
            float ey = (short)(uint16_t)((aim.yaw - ty) & 0xFFFF) * kUURotToRad;     // + = the aim is to the left
            float ep = (short)(uint16_t)((aim.pitch - tp) & 0xFFFF) * kUURotToRad;
            g_turretStickX = fminf(fmaxf(-ey / 8.0f, -1.0f), 1.0f);
            g_turretStickY = fminf(fmaxf(ep / 8.0f, -1.0f), 1.0f);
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
            float mz[3];
            bool muzzle = WeaponsTurretMuzzle(pawn, mz);
            float out = (muzzle ? 0.2f : 1.5f) * kWorldScale;
            if (!muzzle) { mz[0] = g_headPov.x; mz[1] = g_headPov.y; mz[2] = g_headPov.z; }   // (none found: ahead of the eyes)
            g_aimPov.x = mz[0] + bd.x * out; g_aimPov.y = mz[1] + bd.y * out; g_aimPov.z = mz[2] + bd.z * out;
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
        // the game moves the pawn relative to the view (the head; MockXR: head -49, aim -49 -> walked at -49; head 31,
        // aim -9 -> at 31): MoveByHead=1 needs nothing, MoveByHead=0 turns the stick by (aim - head) yaw
        g_moveYawDelta = g_cfg.moveByHead || grapple ? 0.0f : (short)(uint16_t)((aim.yaw - pov->yaw) & 0xFFFF) * kUURotToRad;
    } else {
        g_moveYawDelta = 0.0f;
    }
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
    return true;
}

static void UpdateNearClip();
static long g_fillsInDraw[3];          // debug: camera updates outside a pair's drawing / in the left / in the right one
static int g_drawingEye = -1;

// Slow mod steps on the game thread (a step over 30 ms is logged by name, at most every 2 s): to find hitches.
static LARGE_INTEGER g_stepFreq;
static void StepTimed(const char* name, LARGE_INTEGER& from)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    if (!g_stepFreq.QuadPart) QueryPerformanceFrequency(&g_stepFreq);
    double ms = (t.QuadPart - from.QuadPart) * 1000.0 / g_stepFreq.QuadPart;
    from = t;
    static DWORD logAt;
    if (ms > 30.0 && GetTickCount() - logAt > 2000) { logAt = GetTickCount(); Log("frame: slow mod step %s %.0f ms", name, ms); }
}

// The scene skip (vr.cpp: B / Y held in cinematic mode). The game's B is SkipMatinee, which skips only the playing
// scenes (SeqAct_Interp) marked bIsSkippable - none of chapter II's is, and even marked ones were not skipped by it.
// [Input] ForceSkipScenes=1 (here, on the game thread) jumps the playing scenes to their end instead; 0 leaves the
// skip to the game's B (vr.cpp sends it).
static volatile LONG g_sceneSkipAsk;
void CameraAskSceneSkip() { InterlockedExchange(&g_sceneSkipAsk, 1); }
static void SceneSkipStep()
{
    if (!InterlockedExchange(&g_sceneSkipAsk, 0)) return;
    if (!g_cfg.forceSkipScenes) return;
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
    float since = (GetTickCount() - g_cineOnTick) / 1000.0f;   // the cinematic's age
    if (!cls || playOff < 0 || skipOff < 0) { Log("camera: no SeqAct_Interp fields - the scene skip is the game's own only"); return; }
    int playing = 0, jumped = 0;
    char name[128];
    static std::unordered_map<uintptr_t, bool> interpClass;   // (IsA scans the objects: once per class)
    for (uint32_t i = 0, n = ObjCount(); i < n; i++) {
        uintptr_t o = ObjAt(i);
        if (!o) continue;
        uintptr_t c = ObjClass(o);
        auto it = interpClass.find(c);
        bool is;
        if (it != interpClass.end()) is = it->second;
        else {
            // (a subclass is named so - IsA, slow, only for those)
            char cn[128] = "";
            is = c == cls || (c && ObjName(c, cn, sizeof cn) && strstr(cn, "SeqAct_Interp") && IsA(o, cls));
            interpClass[c] = is;
        }
        if (!is || !(ReadU32(o + playOff) & playMask)) continue;
        playing++;
        bool was = (ReadU32(o + skipOff) & skipMask) != 0;
        ObjName(o, name, sizeof name);
        // the jump: a playing scene that does not loop (a looping one is the level's ambience) goes to just before its
        // end - its next step ends it as if played out (the event keys between still fire, the Completed output too).
        // (Not by age: the level's first cinematic plays from the load, long before cinematic mode is seen.)
        float* pos = posOff >= 0 ? (float*)(o + posOff) : nullptr;
        uintptr_t data = dataOff >= 0 ? ReadU32(o + dataOff) : 0;
        float len = 0.0f;
        if (data && lenOff >= 0) { uint32_t lb = ReadU32(data + lenOff); memcpy(&len, &lb, 4); }
        bool loop = loopOff >= 0 && (ReadU32(o + loopOff) & loopMask);
        bool jump = pos && len > 0.5f && !loop && *pos < len - 0.1f;
        Log("camera: scene skip - %s playing at %.2f of %.2f s%s%s%s", name, pos ? *pos : -1.0f, len, loop ? " looping" : "",
            was ? " (skippable)" : "", jump ? ", jumped to its end" : "");
        if (jump) { *pos = len - 0.02f; jumped++; }
    }
    Log("camera: scene skip - %d scenes playing, %d jumped (cinematic %.1f s old)", playing, jumped, since);
}

static uintptr_t g_pairMotionPawn;
static Vec3 g_pairMotionLocation;

static void __fastcall HookFillCameraCache(void* self, void* edx, TPOV* pov)
{
    SceneSkipStep();
    LARGE_INTEGER st;
    QueryPerformanceCounter(&st);
    g_updates++;
    g_gameTid = GetCurrentThreadId();
    UpdateNearClip();   // (follows the settings)
    g_fillsInDraw[g_drawingEye + 1]++;
    {
        static int stacks;
        if (stacks < 2 && g_drawingEye >= 0) { stacks++; LogDeepStack("camera update in a pair drawing", _AddressOfReturnAddress()); }
    }
    uintptr_t cam = (uintptr_t)self - 0x10;
    PreferGamepad(cam);
    if (pov && !IsMenuCamera(cam)) {
        g_gameplayTick = GetTickCount();
        VREyeView eye, eye2;
        if (g_pairDraw && GameSingleThreadRender()) {
            // both eyes this tick: the viewport is drawn twice (HookViewportDraw); the game itself sees the left eye
            if (VRBeginStereoPair(eye, eye2)) {
                TPOV l = *pov, r = *pov;
                bool first = FirstPerson(cam, &l, eye);
                if (first) FirstPerson(cam, &r, eye2);
                else { ApplyHead(&l, eye); ApplyHead(&r, eye2); }
                g_headPov = l;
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
            if (!FirstPerson(cam, pov, eye)) ApplyHead(pov, eye);
            g_headPov = *pov;   // (HookSetFromPOV: the robot faces the head)
        }
    } else {
        g_aimValid = false;
        g_singleEye = -1;
        VRSetDrawEye(-1);   // (menus, cutscenes: no eye drawing)
    }
    StepTimed("view", st);
    if (uintptr_t pawn = CameraFirstPersonPawn()) WeaponsUpdate(pawn);
    StepTimed("weapons", st);
    PullUpdate(CameraFirstPersonPawn());
    GrenadesUpdate(CameraFirstPersonPawn());
    PlantUpdate(CameraFirstPersonPawn());
    LeverUpdate(CameraFirstPersonPawn());
    DesignatorUpdate(CameraFirstPersonPawn());   // (the artillery ability by hand: the beam from the designator)
    PullMarkToVR();
    StepTimed("pull / grenades", st);
    UIScanStep();
    StepTimed("ui scan", st);
    GfxTick();
    StepTimed("gfx", st);
    g_origFill(self, edx, pov);
    StepTimed("the game's camera update", st);
}

// PC.Location/Rotation from the camera's POV: the aim instead of the head view.
typedef void(__fastcall* PFN_SetFromPOV)(void* self, void* edx, const TPOV* pov);
static PFN_SetFromPOV g_origSetFromPOV;
static void __fastcall HookSetFromPOV(void* self, void* edx, const TPOV* pov)
{
    TPOV controller;
    if (g_aimValid && pov && (uintptr_t)self - 0x10 == g_aimPC) {
        if (WeaponsMountedTurret(g_playerPawn)) {
            // on a turret: the barrels' line from the muzzle (camera.cpp's turret branch) - the turret follows the
            // PC's rotation, and the game's shots start from the PC's place
            pov = &g_aimPov;
        } else if (WeaponsRobotForm() && !CameraSceneOn() && !CameraSpecialMove()) {
            controller = g_headPov; // native body/animation follows the head, never the gun hand
            pov = &controller;
        } else pov = &g_aimPov;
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
void LogDeepStack(const char* tag, const void* spv)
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

static void NoteCaller(CallerTable& t, const uint32_t* sp)
{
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
    bool targeting = from == kTargetingViewPointRet &&
                     (WeaponsMountedTurret(g_playerPawn) || (g_shotMove >= 0 ? g_shotMove : g_cfg.shotFromHand)) &&
                     GetTickCount() - g_shotAimTick < 250 && !g_scene;
    if (((g_vpSub && from == g_vpSub) || targeting) && g_aimValid && loc && rot) {
        const TPOV& aim = g_vehicleShotValid ? g_vehicleShot : g_aimPov;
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
    // the first return must match; the later ones must appear in order, with other return-like values between them
    // allowed (stale stack slots that look like return addresses, e.g. +C447BC in the single-thread render).
    // In the pair draw the left eye's call comes through more script frames (some 20 returns before +1DC2FC), so there
    // the window is wider; outside it stays narrow (weapon traces must keep the aim).
    const uint32_t* sp = (const uint32_t*)retAddr;
    uint32_t sig[32] = {};
    if (maxSig > 32) maxSig = 32;
    int n = 1;
    sig[0] = sp[0] - (uint32_t)g_exeLo;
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

static void __fastcall HookPlayerViewPoint(void* self, void* edx, float* loc, int* rot)
{
    g_origPlayerViewPoint(self, edx, loc, rot);
    if (g_drawPovOn) NoteCaller(g_pvpDraw, (const uint32_t*)_AddressOfReturnAddress());
    if (g_drawPovOn && loc && rot && IsHeadStack(_AddressOfReturnAddress(), 32)) {
        // a stereo pair's drawing: this eye's view (first or third person)
        static int logged;
        if (logged < 6) {
            logged++;
            Log("camera: pair view point: was %.1f %.1f %.1f rot %d %d %d -> %.1f %.1f %.1f rot %d %d %d", loc[0], loc[1], loc[2],
                rot[0], rot[1], rot[2], g_drawPov.x, g_drawPov.y, g_drawPov.z, g_drawPov.pitch, g_drawPov.yaw, g_drawPov.roll);
        }
        g_drawPovCalls++;
        loc[0] = g_drawPov.x; loc[1] = g_drawPov.y; loc[2] = g_drawPov.z;
        rot[0] = g_drawPov.pitch; rot[1] = g_drawPov.yaw; rot[2] = g_drawPov.roll;
        return;
    }
    if (!CameraOwnsTurning()) return;
    NoteCaller(g_pvpCallers, (const uint32_t*)_AddressOfReturnAddress());
    if (!g_aimValid || (uintptr_t)self - 0x10 != g_aimPC || !loc || !rot) return;
    if (IsHeadStack(_AddressOfReturnAddress())) {
        loc[0] = g_headPov.x; loc[1] = g_headPov.y; loc[2] = g_headPov.z;
        rot[0] = g_headPov.pitch; rot[1] = g_headPov.yaw; rot[2] = g_headPov.roll;
    } else if (!WeaponsMountedTurret(g_playerPawn) && !g_scene && !g_special) {
        bool steer = g_pvpSteer && (uint32_t)(uintptr_t)_ReturnAddress() - (uint32_t)g_exeLo == g_pvpSteer;
        const TPOV& shot = g_vehicleShotValid && !steer ? g_vehicleShot : g_aimPov;
        loc[0] = shot.x; loc[1] = shot.y; loc[2] = shot.z;
        rot[0] = shot.pitch; rot[1] = shot.yaw; rot[2] = 0;
    }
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
        pcPlayer = PropOffset("Engine.PlayerController.Player");
        viewState = PropOffset("Engine.LocalPlayer.ViewState");
        lastLoc = PropOffset("Engine.LocalPlayer.LastViewLocation");
        Log("camera: PlayerController.Player +%X, LocalPlayer.ViewState +%X, LastViewLocation +%X", pcPlayer, viewState, lastLoc);
        if (viewState != 0x7C || lastLoc != 0x88) { Log("camera: unexpected LocalPlayer layout - one view state for both eyes"); pcPlayer = -1; }
    }
    if (pcPlayer < 0 || !g_pairCam || g_pad.pcOwner < 0) return 0;
    uintptr_t pc = ReadU32((uintptr_t)g_pairCam - 0x10 + g_pad.pcOwner);   // FillCameraCache's this is the camera + 0x10
    return pc ? ReadU32(pc + pcPlayer) : 0;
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
struct MenuLookSaved { uintptr_t effect; int field; uint32_t was; };
static std::vector<MenuLookSaved> g_menuLook;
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
    for (auto& m : g_menuLook) {   // (back as it was, also before turning it off again)
        bool ok = false;
        ReadU32(m.effect + m.field, &ok);
        if (ok) *(volatile uint32_t*)(m.effect + m.field) = m.was;
    }
    g_menuLook.clear();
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
        if (!chain && (!s_missAt[ci] || GetTickCount() - s_missAt[ci] > 60000)) {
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
            auto set = [&](int field, uint32_t v) {
                bool rd = false;
                uint32_t was = field >= 0 ? ReadU32(e + field, &rd) : 0;
                if (!rd) return;
                g_menuLook.push_back({ e, field, was });
                *(volatile uint32_t*)(e + field) = v;
            };
            if (!strcmp(cls, "MaterialEffect")) set(showOff, ReadU32(e + showOff) & ~showMask);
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
    bool hit = WorldLineHit(g_fpPawn, a, b, h, nullptr, 0x228bfu);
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
    if (offWI < 0 || !g_aimPC) return false;
    bool ok = false;
    uintptr_t wi = ReadU32(g_aimPC + offWI, &ok);
    return ok && wi && ReadU32(wi + offPauser, &ok) && ok;
}

static bool HeldPairWanted(bool playPair = false)
{
    bool want = g_cfg.menuInWorld && g_pairDraw && g_pairCam && !g_scene && !CameraInGameplay() && GameSingleThreadRender() &&
                GetCurrentThreadId() == g_gameTid && (g_held || (g_lastPairFirst && GetTickCount() - g_lastPairTick < 3000));
    if (want) {
        UIScanStep();   // (it runs in the camera update: stopped too - a menu opened in the pause is found here)
        bool menu = StoreInUse() || UIMenuCapturesInput();
        want = menu || GamePaused();
        if (want && !menu && !g_held) Log("camera: the game paused - held before its menu is found");
    }
    if (want != g_held) {
        g_held = want;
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

volatile long g_viewportDraws;   // the game's frames (one Draw of the viewport per tick): vr.cpp's fps log
static void __fastcall HookViewportDraw(void* viewport, void* edx)
{
    InterlockedIncrement(&g_viewportDraws);
    bool held = false;
    // A pair of play ready while the world is held: the menu has closed - let go now. The hold used to be looked at only
    // on frames with no pair, and after the store such a frame does not always come: the hold stayed on in play (28 s
    // in the user's headset log of 2026-11-17, until the pause menu gave one) - the HUD drawn on the store's screen at
    // the console behind the player and no reticle (the user's item 12: "after the store sometimes no HUD").
    if (g_held && g_pairReady) HeldPairWanted(true);
    if (!g_pairReady && HeldPairWanted()) {
        VREyeView l, r;
        if (VRBeginStereoPair(l, r)) {
            HeldPov(l, g_pairPov[0]);
            HeldPov(r, g_pairPov[1]);
            g_headPov = g_pairPov[0];
            g_pairMotionPawn = 0;
            held = true;
        }
    }
    if (!held && (!g_pairReady || !CameraInGameplay())) {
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
    if (!held && g_pairMotionPawn && g_pairMotionPawn == g_fpPawn) {
        float location[3];
        if (ReadVec(g_pairMotionPawn + g_fp.location, location)) {
            Vec3 delta = {location[0] - g_pairMotionLocation.x, location[1] - g_pairMotionLocation.y, location[2] - g_pairMotionLocation.z};
            if (isfinite(delta.x) && isfinite(delta.y) && isfinite(delta.z) &&
                delta.x * delta.x + delta.y * delta.y + delta.z * delta.z < kWorldScale * kWorldScale) {
                for (auto& view : g_pairPov) { view.x += delta.x; view.y += delta.y; view.z += delta.z; }
                g_headPov = g_pairPov[0];
                latch[0] = delta.x; latch[1] = delta.y; latch[2] = delta.z;
                latched = true;
            }
        }
    }
    if (!held) {   // the hands as drawn against the controllers while walking (body.cpp: a few log lines; debug drawlog: each 2nd frame)
        void BodyDrawLog(const float eye[3], const float latch[3], bool latched, bool debug);
        float mid[3] = { (g_pairPov[0].x + g_pairPov[1].x) * 0.5f, (g_pairPov[0].y + g_pairPov[1].y) * 0.5f,
                         (g_pairPov[0].z + g_pairPov[1].z) * 0.5f };
        BodyDrawLog(mid, latch, latched, g_drawLogUntil && GetTickCount() < g_drawLogUntil);
    }
    if (!held) {   // the frame the robot is drawn with: the next pose foresees it from this one (body.cpp, the walking lag)
        void BodyNoteDrawn(uintptr_t pawn);
        BodyNoteDrawn(g_fpPawn);
    }
    g_pairMotionPawn = 0;
    long calls[2];
    for (int eye = 0; eye < 2; eye++) {
        g_drawPov = g_pairPov[g_debugPairSame ? 0 : eye];
        g_drawPovOn = true;
        // the scene is drawn from the camera's cached POV (CameraCache.POV, read via GetCameraViewPoint): this eye's
        // (FillCameraCache only stores the time stamp and the POV)
        if (g_pairCam) g_origFill(g_pairCam, nullptr, &g_drawPov);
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
    g_drawPovOn = false;
    if (g_pairCam) g_origFill(g_pairCam, nullptr, &g_pairPov[0]);   // the game goes on with the left eye's view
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

long CameraUpdates() { return g_updates; }

// Near clipping plane. The game builds its perspective projections inline: m22 = 0.999, m32 = near * -0.999
// (far 100000), near 100 for the scene views - half a metre at VR scale, so hands and the body near the eyes were
// cut. Each such multiply's constant operand is pointed at our own value instead: -0.999 * NearClip / 100 (the
// game's constant itself is shared with other code). Projections with a near plane other than 100 get theirs
// scaled the same way.
static float g_m32Scale = -0.999f;
static void UpdateNearClip()
{
    float n = g_cfg.nearClip > 0.0f ? g_cfg.nearClip : 100.0f;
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
    Log("camera: near clip plane %.1f (%d of %d projection builders)", g_cfg.nearClip, patched, (int)(sizeof sites / sizeof sites[0]));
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
        InstallNearClip(exe);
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
