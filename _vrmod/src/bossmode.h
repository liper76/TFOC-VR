#pragma once
#include <stdint.h>

// Host-authoritative 1v4 Bruticus Boss Mode controller (runs on game thread via GfxTick)
void BossModeSetHostActive(bool active, int durationSec);
void BossModeInstallClientHooks();
void BossModeTick();
void BossModeDebugCommand(const char* sub);
bool BossModeIsActiveHost();
bool BossModeIsMatchActive();
bool BossModeLocalIsBoss();
uint8_t BossModeArmorIntactMask();
uint16_t BossModeArmorStageMask();
bool BossModeCanGrabHunters();
bool BossModeTryGrabHunter(uintptr_t hunterPawn, const float grabPos[3]);
void BossModeUpdateHeldHunter(const float holdPos[3], const float vel[3], bool stillHeld);
bool BossModeLocalIsGrabbedHunter(float outPos[3]);
bool BossModeIsGrabbingHunterNow();
bool BossModeConsumeForceReleaseGrab();
bool BossModeGetRemoteAttackState(bool& firingFlame, bool& shieldActive, uint8_t& kickSeq);
bool BossModeGetRemoteFlameRay(float outOrigin[3], float outDir[3]);
bool BossModeIsPawnGrabbedHunter(uintptr_t pawn);
bool BossModeShouldSuppressServerMove(uintptr_t controllerObj, uintptr_t funcObj);
bool BossModeGetEscapeQteState(bool& outActive, float& outProgress01, int& outTargetKey,
                               float& outPromptTime01, float& outWrongFlashSec, int& outWrongKey, float& outMsgSec);
void BossModeReportGrabPad(int lx, int ly, unsigned buttons);
uintptr_t BossModeClientBossPawn();
void BossModeUpdateLocalGrabPhysics();
