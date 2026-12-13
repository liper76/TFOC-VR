// Immersive VR Character Creator Hangar (UI_CustomCharacter_m / CustomCharacter_GFX).
#pragma once
#include <stdint.h>

// Thread-safe state queries (callable from game thread or OpenXR render thread).
bool      CustomCharIsActive();
bool      CustomCharIsOverview();
bool      CustomCharIsTryOn1P();
bool      CustomCharIsFocusOn();
bool      CustomCharIsFigurine();
float     CustomCharWorldScale();
uintptr_t CustomCharTryOnPawn();
uintptr_t CustomCharTryOnMeshComp();
bool      CustomCharTryOnInVehicle();

// Pixel-exact UI mode & selected class panel bounds fed from vr.cpp CopyHud
void      CustomCharSetUiLayout(bool isEditMode, int selClassIdx, float selU0, float selU1);
int       CustomCharSelectedClass();
void      CustomCharGetSelectedPanelUV(float& u0, float& u1);
void      CustomCharQueueNavDir(int dir);   // -1 = Left, +1 = Right
int       CustomCharTakeNavDir();
void      CustomCharQueueSlotOpen(int slotIdx); // 0..2
int       CustomCharTakeSlotOpen();             // -1 when idle
void      CustomCharQueueFactionToggle();
bool      CustomCharTakeFactionToggle();
void      CustomCharQueueBack();
bool      CustomCharTakeBack();

// Called from ui.cpp / gfx.cpp on game thread when CustomCharacter_GFX or another menu is open & active.
void CustomCharSetMovieActive(bool active);
void CustomCharSetMovieState(bool customCharOpen, bool otherMenuOpen);
void CustomCharDeactivate(const char* reason);

// Called from camera.cpp (game thread, menu camera path) every tick.
// Returns true when stereo hangar rendering should be active for UI_CustomCharacter_m.
bool CustomCharUpdateCamera(const float rawPos[3], int rawPitch, int rawYaw, int rawRoll,
                            float outBase[3], float& outBodyYaw, float& outWorldScale);

// Called from vr.cpp (render thread, UpdateInput) when CustomCharIsActive() && !CustomCharIsTryOn1P().
// Handles open-air 1-hand Grip turntable (with inertia + 15 deg haptic detents) and 2-hand Grip pinch-to-zoom.
void CustomCharUpdateGestures(float dt, const float headPos[3], const float headQuat[4],
                              const float gripPos[2][3], const bool gripValid[2],
                              const float gripVal[2], bool consoleGrabbed, bool onConsoleRay);

// Optional right-stick horizontal rotation & vertical camera elevation.
void CustomCharAddStickYaw(float rightStickX, float dt);
void CustomCharAddStickHeight(float rightStickY, float dt);
// Focused character's torso anchor in OpenXR localSpace (fixed-size UI follows character's direction & height).
bool CustomCharGetAnchorLocal(float outLocal[3]);

// Toolbar actions (safe to call from VR render thread or debug command).
void CustomCharToggleFigurine();
void CustomCharToggleFocus();
void CustomCharTriggerTransform();
void CustomCharToggleTryOn1P();
void CustomCharResetView();

// Returns true once on every fresh customizer entry or Reset click (vr.cpp resets console pose).
bool CustomCharConsumeConsoleReset();

// Debug console command: "cc status|pawns|scale <f>|figurine|focus|yaw <deg>|transform|tryon [0|1]|reset"
void CustomCharDebugCmd(const char* args);

// Implemented in body.cpp: reads active customization pawn's head bone world pos + forward + feet Z.
bool BodyGetCustomCharHeadWorld(uintptr_t pawn, float outEyePos[3], float outFwd[3], float& outFeetZ);
