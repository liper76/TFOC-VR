// VR camera (first stage): the headset's eye pose on top of the game's own camera ("head only", like TWFC's classic
// mode): the game camera keeps its position and yaw, the head turns and moves the view from there.
// Stereo is alternate-eye (AFR): every game frame is drawn for one eye; vr.cpp pairs the frames up.
//
// Hook: exe+0x28CEA0 FillCameraCache(const FTPOV& NewPOV), __thiscall with this = camera + 0x10, ret 4 - called at
// the end of ACamera::UpdateCamera with the final view, which the engine then renders from (CameraCache.POV).
#include "common.h"
#include "vrmath.h"
#include "MinHook.h"
#include <string.h>

static const uint32_t kFillCameraCacheRva = 0x28CEA0;
static const float kWorldScale = 200.0f;   // Unreal units per metre (TWFC: WorldScale=200)

typedef void(__fastcall* PFN_FillCameraCache)(void* self, void* edx, TPOV* pov);
static PFN_FillCameraCache g_origFill;
static volatile long g_updates;

// Only a camera placed in a level (Map.TheWorld.PersistentLevel.TnCamera_N) is the gameplay camera; the main menu's
// camera (UI_FrontEnd_m..., or a transient one without a level) stays on the theater screen.
static bool IsMenuCamera(uintptr_t cam)
{
    static uintptr_t lastCam;
    static bool lastMenu;
    if (cam == lastCam) return lastMenu;
    char path[512] = "";
    ObjPath(cam, path, sizeof path);
    lastCam = cam;
    lastMenu = !_strnicmp(path, "UI_FrontEnd", 11) || !strstr(path, ".PersistentLevel.");
    Log("camera: %s camera %08X %s", lastMenu ? "menu" : "game", (unsigned)cam, path);
    return lastMenu;
}

static void ApplyHead(TPOV* pov, const VREyeView& eye)
{
    Mat3 body = RotatorToMat(0, pov->yaw, 0);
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
        Log("camera: gamepad prompts - PCOwner +%X, PlayerInput +%X, bUsingGamepad +%X/%X, PrefersGamepad +%X/%X, "
            "_IsControllerConnected +%X/%X", p.pcOwner, p.playerInput, p.usingPad, p.usingMask, p.prefersPad,
            p.prefersMask, p.connected, p.connectedMask);
        p.ready = true;
        return 0;
    }
    Log("camera: gamepad prompt fields not found");
    return 0;
}

static void PreferGamepad(uintptr_t cam)
{
    auto& p = g_pad;
    if (!p.ready) return;
    uintptr_t pc = ReadU32(cam + p.pcOwner);
    uintptr_t pi = pc ? ReadU32(pc + p.playerInput) : 0;
    if (!pi || ObjClass(pi) != p.tnPlayerInput) return;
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

static void __fastcall HookFillCameraCache(void* self, void* edx, TPOV* pov)
{
    g_updates++;
    uintptr_t cam = (uintptr_t)self - 0x10;
    PreferGamepad(cam);
    if (pov && !IsMenuCamera(cam)) {
        g_gameplayTick = GetTickCount();
        VREyeView eye;
        if (VRBeginGameFrame(eye)) ApplyHead(pov, eye);
    }
    g_origFill(self, edx, pov);
}

long CameraUpdates() { return g_updates; }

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
