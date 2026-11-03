// Shared declarations of the Fall of Cybertron VR mod (xinput1_3.dll proxy).
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xinput.h>
#include <stdint.h>
#include <string>

void Log(const char* fmt, ...);
std::wstring ModDir();            // folder of this DLL (BinariesVR\), with a trailing backslash

// engine.cpp: finds the engine's global tables (the exe is ASLR-relocated, so nothing is at a fixed address)
void EngineScanStart();
uint32_t ObjCount();
uintptr_t ObjAt(uint32_t index);
uintptr_t ObjClass(uintptr_t obj);
uintptr_t ObjOuter(uintptr_t obj);
uintptr_t ObjArchetype(uintptr_t obj);
bool ObjName(uintptr_t obj, char* out, int n);
bool ObjPath(uintptr_t obj, char* out, int n);          // "Package.Outer.Name"
uintptr_t FindObject(const char* pathOrName, uintptr_t cls = 0);
bool IsA(uintptr_t obj, uintptr_t cls);
int PropOffset(const char* path, uint32_t* boolMask = nullptr);   // "Engine.Camera.PCOwner" -> byte offset, -1 if absent
uint32_t ReadU32(uintptr_t addr, bool* ok = nullptr);             // safe read (false / 0 for a bad pointer)
bool FNameStr(uint32_t fname, char* out, int n);                   // an FName value (index << 14 | number) as text

#pragma pack(push, 4)
struct TPOV {
    float x, y, z;              // Location (Unreal units, +X forward, +Y right, +Z up)
    int pitch, yaw, roll;       // Rotation (65536 = 360 degrees)
    float fov;                  // horizontal FOV in degrees
};
#pragma pack(pop)

// vr.cpp: OpenXR output from a hook on the D3D11 Present that dgVoodoo calls: theater screen, or stereo
void VRStart();
struct VRHandPose {
    bool valid;
    float px, py, pz;            // LOCAL space (OpenXR, metres)
    float qx, qy, qz, qw;
};
struct VREyeView {
    int eye;                     // 0 = left, 1 = right
    float px, py, pz;            // eye position in LOCAL space (OpenXR, metres)
    float qx, qy, qz, qw;        // eye orientation (OpenXR)
    float renderFovDeg;          // horizontal FOV the game must render with
    VRHandPose aim[2], grip[2];  // the controllers at the same time (0 = left, 1 = right)
};
bool VRBeginGameFrame(VREyeView& out);   // game thread: locates the eye this game frame is drawn for (alternating)
bool VRGetPad(XINPUT_GAMEPAD& out);      // the VR controllers as an Xbox pad; false while their input is not running
void VRSetRumble(float left, float right);   // the game's pad rumble (0..1) -> controller haptics

// camera.cpp: the head pose applied to the game's final view
void CameraStart();
long CameraUpdates();
bool CameraInGameplay();                 // a level's camera was updated just now (not the menus' theater screen)
void CameraSetTurnInput(float x);        // the right stick's x (-1..1): turns the VR body in first person
bool CameraOwnsTurning();                // first person: the game must not turn with the right stick
float CameraMoveYawDelta();              // radians to turn the left stick by (walk where the head looks)
void CameraSetEyes(float up, float forward);   // debug: first-person eye base above / ahead of the pawn
uintptr_t CameraFirstPersonPawn();       // the pawn first person is drawn for (0: none just now)

// body.cpp
void BodyInstallHooks();                 // after MH_Initialize, once the engine scan is done
void BodyStart();                        // keeps the own body solid in first person
void BodyDebugSkel();
void BodyDebugComposeLog();
void BodyDebugRefs(uintptr_t obj, int bytes, int depth);   // obj 0: the first-person pawn
void BodyDebugRefTable(int index, int count);
void BodyDebugBones(uintptr_t skelMesh, int off, int stride);

// registry.cpp: the game reads Fullscreen:0 (windowed); its writes of ScreenResolution are dropped
void RegistryInstallHooks();

// debug.cpp: tfocvr_cmd.txt script commands (virtual pad, watchpoints, object lookup) and crash logging
void DebugStart();
void FocusStart();
bool DebugGetPad(XINPUT_GAMEPAD& out);   // true while a script drives the pad
void LogMemory(const char* when);
