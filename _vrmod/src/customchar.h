#pragma once
#include <cstdint>

enum CustomCharSubMode {
    kCCModeOff = 0,
    kCCModeOverview = 1,
    kCCModeEdit = 2,
};

struct CustomCharVRState {
    bool active;
    bool overview;
    bool edit;
    bool modal;
    int activeSlot;        // 0..3
    int slotCount;         // usually 4
    bool isFigurine;       // true when target scale < 0.65 (~1 m tabletop/chest height)
    float scaleFactor;     // 0.15 .. 1.00
    float worldScaleUU;    // 200.0f when DrawScale works (1:1 hangar)
    float camHeightOffsetM;
    float yawDeg;
    bool rayOnRightWing;
    char slotLabels[4][64];
    char classLabel[96];
    char levelLabel[64];
    char factionLabel[48];
};

bool CustomCharActive();
bool CustomCharIsOverview();
bool CustomCharIsEdit();
bool CustomCharIsModal();
bool CustomCharViewMatches(void* view);
bool CustomCharSuppressMovie(void* view);
void CustomCharInspectFlash(void* view);

void CustomCharDeactivate(const char* reason);
void CustomCharTickGame(uintptr_t cam, const float rawCamPos[3], int rawPitch, int rawYaw, int rawRoll);
bool CustomCharUpdateStereoCamera(const float rawCamPos[3], int rawPitch, int rawYaw, int rawRoll,
                                  float outBase[3], float& outBodyYaw, float& outWorldScale);
float CustomCharCameraWorldScale();

void CustomCharGetVRState(CustomCharVRState& out);
void CustomCharApplyTurntable(bool gripL, bool gripR, const float posL[3], const float posR[3], float dt, const float headRight[3] = nullptr);
void CustomCharAdjustCamera(float stickRx, float stickRy, bool rayOnRightWing, float dt);
void CustomCharSetLaserRightWing(bool onRightWing);

void CustomCharTriggerPrevNext(int dir);
void CustomCharSelectSlot(int slot);
void CustomCharTriggerEdit();
void CustomCharTriggerBack();
void CustomCharTriggerFaction();
void CustomCharToggleScale();
void CustomCharTriggerTransform();
void CustomCharTriggerNextTab();

void CustomCharNotifyPhysicalA();
void CustomCharNotifyPhysicalB();
void CustomCharNotifyPhysicalY();

void CustomCharPollGamePad(uint16_t& wButtons);
bool CustomCharTakeHaptic(int hand, float& outAmp, float& outSec);

void CustomCharDebugDump();
bool CustomCharDebugCommand(const char* cmd);
