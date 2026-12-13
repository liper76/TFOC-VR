// Original 1x XP MP Character Progression & Local Profile Persistence.
#include "common.h"
#include "progression.h"
#include "net.h"
#include "textchat.h"
#include <windows.h>
#include <mutex>
#include <string>
#include <algorithm>
#include <stdio.h>

void GfxQueueConsoleCommand(const char* cmd);
void NetCallOrigProcessEvent(void* obj, void* func, void* parms, void* result);

namespace {

// Exact original PC-TransGame.ini [TransGame.TnXpManager] 1x XP LevelTable (25 levels)
constexpr int kMaxLevel = 25;
constexpr int kLevelTable[kMaxLevel] = {
    500, 1500, 3000, 5000, 7500, 11000, 15500, 21000, 27500, 35000,
    44000, 54500, 66500, 80000, 95000, 112000, 131000, 152000, 175000, 200000,
    227000, 256000, 287000, 320000, 355000
};

struct MpProfile {
    int xp[4] = { 0, 0, 0, 0 }; // 0=Scout, 1=Destroyer(Soldier), 2=Scientist, 3=Titan(Leader)
    int currency = 0;
    int primeMode = 0;
};

std::mutex g_progMu;
MpProfile g_prof;
bool g_loaded = false;
bool g_syncedToEngine = false;
bool g_xpEnabledInMatch = false;

std::wstring ProfilePath()
{
    std::wstring dir = ModDir();
    // ModDir() is "...\BinariesVR\" -> go up to game root + "TransGame\SaveData\tfocvr_mp_profile.ini"
    size_t pos = dir.find_last_of(L"\\/", dir.size() >= 2 ? dir.size() - 2 : 0);
    if (pos != std::wstring::npos) dir.resize(pos + 1);
    return dir + L"TransGame\\SaveData\\tfocvr_mp_profile.ini";
}

int LevelForXp(int xp)
{
    int lvl = 0;
    for (int i = 0; i < kMaxLevel; ++i) {
        if (xp >= kLevelTable[i]) lvl = i + 1;
        else break;
    }
    return lvl;
}

void LoadLocked()
{
    std::wstring path = ProfilePath();
    g_prof.xp[0] = (int)GetPrivateProfileIntW(L"Progression", L"XpScout", 0, path.c_str());
    g_prof.xp[1] = (int)GetPrivateProfileIntW(L"Progression", L"XpSoldier", 0, path.c_str());
    g_prof.xp[2] = (int)GetPrivateProfileIntW(L"Progression", L"XpScientist", 0, path.c_str());
    g_prof.xp[3] = (int)GetPrivateProfileIntW(L"Progression", L"XpLeader", 0, path.c_str());
    g_prof.currency = (int)GetPrivateProfileIntW(L"Progression", L"Currency", 0, path.c_str());
    g_prof.primeMode = (int)GetPrivateProfileIntW(L"Progression", L"PrimeMode", 0, path.c_str());
    g_loaded = true;
}

void SaveLocked()
{
    std::wstring path = ProfilePath();
    size_t sl = path.find_last_of(L"\\/");
    if (sl != std::wstring::npos) {
        std::wstring saveDir = path.substr(0, sl);
        size_t sl2 = saveDir.find_last_of(L"\\/");
        if (sl2 != std::wstring::npos) CreateDirectoryW(saveDir.substr(0, sl2).c_str(), nullptr);
        CreateDirectoryW(saveDir.c_str(), nullptr);
    }
    WritePrivateProfileStringW(L"Progression", L"XpScout",     std::to_wstring(g_prof.xp[0]).c_str(), path.c_str());
    WritePrivateProfileStringW(L"Progression", L"XpSoldier",   std::to_wstring(g_prof.xp[1]).c_str(), path.c_str());
    WritePrivateProfileStringW(L"Progression", L"XpScientist", std::to_wstring(g_prof.xp[2]).c_str(), path.c_str());
    WritePrivateProfileStringW(L"Progression", L"XpLeader",    std::to_wstring(g_prof.xp[3]).c_str(), path.c_str());
    WritePrivateProfileStringW(L"Progression", L"Currency",    std::to_wstring(g_prof.currency).c_str(), path.c_str());
    WritePrivateProfileStringW(L"Progression", L"PrimeMode",   std::to_wstring(g_prof.primeMode).c_str(), path.c_str());
}

void PushProfileToEngineLocked()
{
    // Sync all 4 class XPs and Energon currency into TFOC's live TnXpManager via native DXP_* execs
    for (int i = 0; i < 4; ++i) {
        char cmd[96];
        _snprintf_s(cmd, _TRUNCATE, "DXP_SetXpForSpecialty %d %d", i, g_prof.xp[i]);
        GfxQueueConsoleCommand(cmd);
    }
    char ccmd[96];
    _snprintf_s(ccmd, _TRUNCATE, "DXP_SetCurrency %d", g_prof.currency);
    GfxQueueConsoleCommand(ccmd);
    Log("prog: synced local 1x XP profile to TnXpManager (xp=[%d,%d,%d,%d] lvl=[%d,%d,%d,%d] energon=%d)",
        g_prof.xp[0], g_prof.xp[1], g_prof.xp[2], g_prof.xp[3],
        LevelForXp(g_prof.xp[0]), LevelForXp(g_prof.xp[1]), LevelForXp(g_prof.xp[2]), LevelForXp(g_prof.xp[3]),
        g_prof.currency);
}

void EnableNativeXpEvents()
{
    uintptr_t xpCls = FindObject("TransGame.TnXpManager");
    uintptr_t fn = FindObject("TransGame.TnXpManager.EnableXpEvents");
    if (!xpCls || !fn) return;
    int n = ObjCount();
    for (int i = 0; i < n; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsLiveObject(o) || ObjClass(o) != xpCls) continue;
        char p[160] = "";
        if (ObjPath(o, p, sizeof p) && strstr(p, "TnLocalPlayer")) {
            alignas(16) uint8_t parms[64] = {};
            const int ps = EngineFuncParmsSize(fn);
            if (ps > (int)sizeof(parms)) return;
            *(uint32_t*)parms = 1; // bEnable = true
            NetCallOrigProcessEvent((void*)o, (void*)fn, parms, nullptr);
            Log("prog: TnXpManager.EnableXpEvents(true) invoked on %08X (parms=%d)", (unsigned)o, ps);
            return;
        }
    }
}

} // namespace

void ProgressionInit()
{
    std::lock_guard<std::mutex> lk(g_progMu);
    if (!g_loaded) LoadLocked();
    Log("prog: loaded 1x XP profile (xp=[%d,%d,%d,%d] energon=%d)",
        g_prof.xp[0], g_prof.xp[1], g_prof.xp[2], g_prof.xp[3], g_prof.currency);
}

void ProgressionTick(bool inLobby, bool inMpMatch)
{
    bool needEnableXp = false;
    {
        std::lock_guard<std::mutex> lk(g_progMu);
        if (!g_loaded) LoadLocked();
        if (inLobby && !g_syncedToEngine) {
            g_syncedToEngine = true;
            g_xpEnabledInMatch = false;
            PushProfileToEngineLocked();
        } else if (!inLobby && !inMpMatch) {
            g_syncedToEngine = false;
            g_xpEnabledInMatch = false;
        }
        if (inMpMatch && !g_xpEnabledInMatch) {
            g_xpEnabledInMatch = true;
            needEnableXp = true;
        }
    }
    if (needEnableXp) {
        EnableNativeXpEvents();
    }
}

void ProgressionAddXp(int specialtyIdx, int amount, const char* reason)
{
    if (specialtyIdx < 0 || specialtyIdx > 3 || amount <= 0) return;
    int oldLvl = 0, newLvl = 0, newXp = 0, newCur = 0;
    {
        std::lock_guard<std::mutex> lk(g_progMu);
        if (!g_loaded) LoadLocked();
        oldLvl = LevelForXp(g_prof.xp[specialtyIdx]);
        g_prof.xp[specialtyIdx] = std::min(g_prof.xp[specialtyIdx] + amount, kLevelTable[kMaxLevel - 1]);
        newXp = g_prof.xp[specialtyIdx];
        newLvl = LevelForXp(newXp);
        // Award exact original Energon currency on each level up (2000 at Lv1, 1000 at Lv2..25)
        for (int lv = oldLvl + 1; lv <= newLvl; ++lv) {
            g_prof.currency += (lv == 1) ? 2000 : 1000;
        }
        newCur = g_prof.currency;
        SaveLocked();
        char cmd[96];
        _snprintf_s(cmd, _TRUNCATE, "DXP_SetXpForSpecialty %d %d", specialtyIdx, newXp);
        GfxQueueConsoleCommand(cmd);
        _snprintf_s(cmd, _TRUNCATE, "DXP_SetCurrency %d", newCur);
        GfxQueueConsoleCommand(cmd);
    }
    Log("prog: +%d XP (1x, %s) spec=%d -> xp=%d lvl=%d->%d energon=%d",
        amount, reason ? reason : "event", specialtyIdx, newXp, oldLvl, newLvl, newCur);
    if (newLvl > oldLvl) {
        char msg[128];
        _snprintf_s(msg, _TRUNCATE, "LEVEL UP! Class %d -> Lv %d (+%d Energon)", specialtyIdx + 1, newLvl, (newLvl == 1 ? 2000 : 1000));
        TextChatPushSystem(msg);
    }
}

void ProgressionOnMatchEnd(int specialtyIdx, bool won, bool isDeathmatch)
{
    // Exact original Coalesced.ini 1x XP end-of-match awards: Win=300 (DM 150), Lose=150 (DM 75)
    int amt = won ? (isDeathmatch ? 150 : 300) : (isDeathmatch ? 75 : 150);
    ProgressionAddXp(std::max(0, std::min(3, specialtyIdx)), amt, won ? "GameWin" : "GameLose");
}

int ProgressionGetXp(int specialtyIdx)
{
    if (specialtyIdx < 0 || specialtyIdx > 3) return 0;
    std::lock_guard<std::mutex> lk(g_progMu);
    if (!g_loaded) LoadLocked();
    return g_prof.xp[specialtyIdx];
}

int ProgressionGetLevel(int specialtyIdx)
{
    return LevelForXp(ProgressionGetXp(specialtyIdx));
}

int ProgressionGetCurrency()
{
    std::lock_guard<std::mutex> lk(g_progMu);
    if (!g_loaded) LoadLocked();
    return g_prof.currency;
}

void ProgressionDebugCmd(const char* args)
{
    if (!args || !*args || !_stricmp(args, "status")) {
        Log("prog: xp=[%d,%d,%d,%d] lvl=[%d,%d,%d,%d] energon=%d",
            ProgressionGetXp(0), ProgressionGetXp(1), ProgressionGetXp(2), ProgressionGetXp(3),
            ProgressionGetLevel(0), ProgressionGetLevel(1), ProgressionGetLevel(2), ProgressionGetLevel(3),
            ProgressionGetCurrency());
        return;
    }
    int spec = 0, amt = 0;
    if (sscanf_s(args, "add %d %d", &spec, &amt) == 2) {
        ProgressionAddXp(spec, amt, "debug");
    }
}
