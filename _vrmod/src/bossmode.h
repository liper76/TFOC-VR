#pragma once
#include <stdint.h>

// Host-authoritative 1v4 Bruticus Boss Mode controller (runs on game thread via GfxTick)
void BossModeSetHostActive(bool active, int durationSec);
void BossModeTick();
void BossModeDebugCommand(const char* sub);
bool BossModeIsActiveHost();
