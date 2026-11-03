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

static void __fastcall HookFillCameraCache(void* self, void* edx, TPOV* pov)
{
    g_updates++;
    uintptr_t cam = (uintptr_t)self - 0x10;
    if (pov && !IsMenuCamera(cam)) {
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
}
