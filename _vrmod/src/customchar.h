#pragma once
#include <cstdint>
#include <vector>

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
    int factionId;         // 0 = Autobot, 1 = Decepticon, -1 = unknown
    bool isFigurine;       // true when target scale < 0.65 (~1 m tabletop/chest height)
    float scaleFactor;     // 0.16 .. 1.00
    float worldScaleUU;    // 200.0f when DrawScale works (1:1 hangar)
    float camHeightOffsetM;
    float yawDeg;
    bool rayOnRightWing;
    bool rayOnWing;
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
void CustomCharTickGfx();

void CustomCharDeactivate(const char* reason);
void CustomCharTickGame(uintptr_t cam, const float rawCamPos[3], int rawPitch, int rawYaw, int rawRoll);
bool CustomCharUpdateStereoCamera(const float rawCamPos[3], int rawPitch, int rawYaw, int rawRoll,
                                  float outBase[3], float& outBodyYaw, float& outWorldScale);
float CustomCharCameraWorldScale();

void CustomCharGetVRState(CustomCharVRState& out);
void CustomCharApplyTurntable(bool gripL, bool gripR, const float posL[3], const float posR[3], float dt, const float headRight[3] = nullptr);
void CustomCharAdjustCamera(float stickRx, float stickRy, bool rayOnWing, float dt);
void CustomCharSetLaserRightWing(bool onRightWing);
void CustomCharSetLaserOnWing(bool onWing);
void CustomCharRecenter(float headYawRad, const float headPosLocal[3] = nullptr);
void CustomCharSetInitialAnchor(float headYawRad, const float headPosLocal[3] = nullptr);

void CustomCharTriggerPrevNext(int dir);
void CustomCharSelectSlot(int slot);
void CustomCharTriggerEdit();
void CustomCharTriggerBack();
void CustomCharTriggerFaction();
void CustomCharToggleScale();
void CustomCharTriggerTransform();
void CustomCharTriggerPrevTab();
void CustomCharTriggerNextTab();

void CustomCharNotifyPhysicalA();
void CustomCharNotifyPhysicalB();
void CustomCharNotifyPhysicalX();
void CustomCharNotifyPhysicalY();

void CustomCharPollGamePad(uint16_t& wButtons);
bool CustomCharTakeHaptic(int hand, float& outAmp, float& outSec);

// Native TFOC-styled VR panel hit-testing (returns button index or -1 in gaps/margins)
int CustomCharHitTestClassBar(float u, float v, bool overview);
int CustomCharHitTestOverviewDeck(float u, float v);
int CustomCharHitTestEditDeck(float u, float v);

// Native TFOC-styled premultiplied pixel renderers (matching native Scaleform & serverbrowser.cpp)
void CustomCharRenderArrow(std::vector<uint32_t>& outPx, int w, int h, bool rightArrow, bool hovered, bool rgbaFormat);
void CustomCharRenderHeader(std::vector<uint32_t>& outPx, int w, int h, const CustomCharVRState& st, int hoveredSlot, bool english, bool rgbaFormat);
void CustomCharRenderOverviewDeck(std::vector<uint32_t>& outPx, int w, int h, const CustomCharVRState& st, int hoveredBtn, bool english, bool rgbaFormat);
void CustomCharRenderEditDeck(std::vector<uint32_t>& outPx, int w, int h, const CustomCharVRState& st, int hoveredBtn, bool english, bool rgbaFormat);

void CustomCharDebugDump();
bool CustomCharDebugCommand(const char* cmd);
