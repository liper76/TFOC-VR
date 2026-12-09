// Original 1x XP MP Character Progression & Local Profile Persistence (TransGame\SaveData\tfocvr_mp_profile.ini).
// Restores TFOC's native class leveling (1..25), Energon currency, slot/weapon unlocks, and in-match/post-match XP
// without Demonware cloud storage and without modifying LIP.transprofile or LIP.checkpoint0.sav.
#pragma once
#include <stdint.h>

void ProgressionInit();
void ProgressionTick(bool inLobby, bool inMpMatch);
void ProgressionOnMatchEnd(int specialtyIdx, bool won, bool isDeathmatch);
void ProgressionAddXp(int specialtyIdx, int amount, const char* reason = nullptr);
int  ProgressionGetXp(int specialtyIdx);
int  ProgressionGetLevel(int specialtyIdx);
int  ProgressionGetCurrency();

// Debug command: "xp status" | "xp add <spec 0..3> <amount>"
void ProgressionDebugCmd(const char* args);
