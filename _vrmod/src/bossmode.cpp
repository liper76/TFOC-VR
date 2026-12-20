// Host-authoritative 1 vs 4 Bruticus Boss Mode on standard TFOC multiplayer maps (TnVersusGame)
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include "MinHook.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <unordered_map>
#include <vector>

void ForEachActor(bool (*fn)(uintptr_t, void*), void*);

namespace {

constexpr float kPi         = 3.14159265f;
constexpr float kUURotToRad = (2.0f * kPi) / 65536.0f;
constexpr int     kArmorPlateCount = 7;
constexpr uint8_t kArmorFullMask   = 0x7Fu;
constexpr float   kPlateMaxHp      = 360.0f;

static const char* const kPlateNames[kArmorPlateCount] = {
    "Onslaught(Center)", "Onslaught(L.Chest)", "Onslaught(R.Chest)",
    "BlastOff(R.Shld)", "Vortex(L.Shld)", "Swindle(L.Leg)", "Brawl(R.Leg)"
};

struct BossScaleSpec {
    float hpMax;
    float shieldMax;
    float plateMax;
    float regenRate;
};

static BossScaleSpec ComputeBossScaleForHunters(int hunters)
{
    const int n = std::max(1, hunters);
    if (n == 1) return { 1750.0f, 300.0f, 240.0f, 4.0f };
    if (n == 2) return { 2750.0f, 450.0f, 300.0f, 7.0f };
    if (n == 3) return { 3900.0f, 620.0f, 360.0f, 10.0f };
    if (n == 4) return { 5000.0f, 800.0f, 420.0f, 12.0f };
    const int extra = n - 4;
    return {
        5000.0f + (float)extra * 1100.0f,
        800.0f  + (float)extra * 175.0f,
        420.0f  + (float)extra * 75.0f,
        12.0f   + (float)extra * 2.0f
    };
}

static uint16_t ComputeArmorStageMask(const float hp[kArmorPlateCount], uint8_t intactMask, float plateMax = kPlateMaxHp)
{
    const float denom = (plateMax > 1.0f) ? plateMax : kPlateMaxHp;
    uint16_t stages = 0;
    for (int i = 0; i < kArmorPlateCount; ++i) {
        uint16_t st = 0;
        if (!(intactMask & (1u << i)) || hp[i] <= 0.0f) st = 3u;
        else if (hp[i] <= denom * (1.0f / 3.0f)) st = 2u;
        else if (hp[i] <= denom * (2.0f / 3.0f)) st = 1u;
        stages |= (uint16_t)(st << (2 * i));
    }
    return stages;
}

struct TArrRaw {
    uint32_t data;
    uint32_t num;
    uint32_t max;
};

struct FStrRaw {
    wchar_t* data;
    int32_t  num;
    int32_t  max;
};

struct BossState {
    bool     hostActive = false;
    bool     clientActive = false;
    bool     clientIsBoss = false;
    bool     rotationMode = false;
    bool     bossLockedForRound = false;
    uint8_t  phase = kBossOff;
    uint8_t  clientPhase = kBossOff;
    uint8_t  armorIntactMask = kArmorFullMask;
    uint16_t armorStageMask = 0;
    uint32_t spawnedChunkMask = 0;
    uint8_t  lastClientRound = 0;
    float    plateHp[kArmorPlateCount] = { kPlateMaxHp, kPlateMaxHp, kPlateMaxHp, kPlateMaxHp, kPlateMaxHp, kPlateMaxHp, kPlateMaxHp };
    float    curPlateMaxHp = kPlateMaxHp;
    int      scaledHunters = 0;
    uintptr_t scaledPawn = 0;
    int      durationSec = 360;
    DWORD    waitStartTick = 0;
    DWORD    matchStartTick = 0;
    DWORD    lastTick = 0;
    DWORD    lastClientTick = 0;
    DWORD    lastPubTick = 0;
    DWORD    lastSpawnAttemptTick = 0;
    DWORD    endGameTick = 0;
    int      spawnAttempts = 0;
    uint32_t seq = 0;
    uintptr_t bossPC = 0;
    uint32_t bossNameHash = 0;
    uintptr_t lastGame = 0;
    uintptr_t lastGri = 0;
    uintptr_t lastWi = 0;
    char      lastGameName[64] = {};
    uintptr_t lastLocalPc = 0;
    char      lastPcName[64] = {};
    bool     bossSpawnedAsBruticus = false;
    bool     bossPlacedSafe = false;
    uintptr_t pendingBrutPawn = 0;
    DWORD    pendingBrutAt = 0;
    bool     endGameSent = false;
    bool     autoTravelSent = false;
    bool     dbgForceKill = false;
    bool     dbgForceTimeout = false;
    bool     dbgForceUnstuck = false;
    uintptr_t lastBossPawn = 0;
    uintptr_t cachedSpawnWi = 0;
    float    cachedSpawnPos[3] = {};
    bool     cachedSpawnOk = false;

    // Auto-unstuck tracking
    float    cdUnstuck = 0.0f;
    float    stuckAccumSec = 0.0f;
    float    unstuckRefPos[3] = {};
    DWORD    lastUnstuckStepTick = 0;

    // MP Hunter Grab state (authoritative on Boss machine; streamed on Host)
    uintptr_t heldHunterPawn = 0;
    uint32_t  grabVictimHash = 0;
    float     grabHoldSec = 0.0f;
    DWORD     lastGrabStepTick = 0;
    float     grabStaggerDmg = 0.0f;
    float     grabPos[3] = {};
    float     grabVictimMaxHp = 150.0f;
    float     cdGrab = 0.0f;
    DWORD     lastCdTick = 0;
    bool      forceReleaseGrab = false;
    bool      dbgGrabOverride = false;
    uint32_t  dbgGrabHash = 0;
    float     dbgGrabPos[3] = {};

    // Local Hunter Escape QTE state (randomized 5-key sequence when grabbed by Bruticus)
    bool      qteActive = false;
    float     qteProgress = 0.0f;
    int       qteTargetKey = 0;        // 0=W/Up, 1=A/Left, 2=S/Down, 3=D/Right, 4=Space/A
    uint32_t  qteRng = 0;
    uint32_t  qteGrabSeq = 0;
    bool      qtePrevDown[5] = {};
    bool      qteStickActive[4] = {};
    float     qtePromptRemain = 1.35f;
    float     qtePromptMax = 1.35f;
    float     qteWrongFlashSec = 0.0f;
    int       qteWrongKey = -1;
    float     qteIdleSec = 0.0f;
    float     qteMsgSec = 0.0f;
    DWORD     qteEscapeCooldownUntil = 0;
    DWORD     lastQteTick = 0;
    int       padLx = 0;
    int       padLy = 0;
    unsigned  padButtons = 0;
    DWORD     padTick = 0;

    uintptr_t clientGrabbedPawn = 0;
    uint8_t   clientGrabOrigPhys = 1;
    uint8_t   clientLastValidVehPhys = 10;
    bool      clientGrabHadPhys = false;
    bool      clientGrabWasVehicle = false;
    bool      clientGrabStaleUntilClear = false;
    DWORD     clientGrabRestoreUntil = 0;
    bool      clientGrabIgnMoveSaved = false;
    uint8_t   clientGrabOrigIgnMove = 0;
    bool      clientGrabSmoothValid = false;
    float     clientGrabSmoothPos[3] = {};
    DWORD     clientGrabSmoothTick = 0;
    uintptr_t clientMatchOverWi = 0;
    DWORD     clientMatchOverAt = 0;
    uint8_t   clientMatchOverRound = 0;
    DWORD     clientRejoinSentAt = 0;

    // Client-side native UE3 Bruticus FX emitters (game thread only)
    uintptr_t clientFlameEmitter = 0;
    uintptr_t clientFlamePsc = 0;
    bool      clientFlameActive = false;
    bool      clientFlameReatt = false;
    uintptr_t clientShieldEmitter = 0;
    uintptr_t clientShieldPsc = 0;
    bool      clientShieldActive = false;
    bool      clientShieldReatt = false;
    uint8_t   clientLastKickSeq = 0;
};

static BossState g_boss;
static std::vector<uint32_t> g_servedBossHashes;
static std::vector<uint32_t> g_prevRoundPlayerHashes;
static uint32_t g_lastRoundBossHash = 0;
static uint8_t  g_roundCount = 0;

static uintptr_t OutermostPkg(uintptr_t o)
{
    for (int i = 0; o && i < 16; ++i) {
        uintptr_t p = ObjOuter(o);
        if (!p) return o;
        o = p;
    }
    return o;
}

static SRWLOCK g_bossFindMissLock = SRWLOCK_INIT;
struct BossFindMissEntry {
    char name[160] = "";
    uintptr_t world = 0;
    uint32_t objCnt = 0;
    DWORD lastTryAt = 0;
};
static BossFindMissEntry g_bossFindMiss[32] = {};
static uint32_t g_bossFindMissCursor = 0;

static uintptr_t BossCachedClassCls()
{
    static uintptr_t s_clsCls = 0;
    if (!s_clsCls || !IsLiveObject(s_clsCls)) s_clsCls = FindObject("Class");
    return s_clsCls;
}

static uintptr_t BossCachedFuncCls()
{
    static uintptr_t s_fnCls = 0;
    if (!s_fnCls || !IsLiveObject(s_fnCls)) {
        uintptr_t clsCls = BossCachedClassCls();
        s_fnCls = clsCls ? FindObject("Function", clsCls) : FindObject("Function");
    }
    return s_fnCls;
}

static bool BossSkipMissingFind(const char* fullName, uintptr_t world, uint32_t objs, DWORD now)
{
    if (!fullName || !*fullName) return true;
    AcquireSRWLockShared(&g_bossFindMissLock);
    for (int i = 0; i < 32; ++i) {
        const auto& e = g_bossFindMiss[i];
        if (e.name[0] && _stricmp(e.name, fullName) == 0) {
            bool skip = (e.world == world) && (objs == e.objCnt || (now - e.lastTryAt) < 2500u);
            ReleaseSRWLockShared(&g_bossFindMissLock);
            return skip;
        }
    }
    ReleaseSRWLockShared(&g_bossFindMissLock);
    return false;
}

static void BossNoteMissingFindResult(const char* fullName, uintptr_t found, uintptr_t world, uint32_t objs, DWORD now)
{
    if (!fullName || !*fullName) return;
    AcquireSRWLockExclusive(&g_bossFindMissLock);
    int slot = -1;
    for (int i = 0; i < 32; ++i) {
        if (g_bossFindMiss[i].name[0] && _stricmp(g_bossFindMiss[i].name, fullName) == 0) {
            slot = i;
            break;
        }
        if (slot < 0 && !g_bossFindMiss[i].name[0]) slot = i;
    }
    if (found) {
        if (slot >= 0 && g_bossFindMiss[slot].name[0]) g_bossFindMiss[slot] = {};
        ReleaseSRWLockExclusive(&g_bossFindMissLock);
        return;
    }
    if (slot < 0) slot = (int)(g_bossFindMissCursor++ & 31u);
    auto& e = g_bossFindMiss[slot];
    snprintf(e.name, sizeof(e.name), "%s", fullName);
    e.world = world;
    e.objCnt = objs;
    e.lastTryAt = now;
    ReleaseSRWLockExclusive(&g_bossFindMissLock);
}

static uintptr_t CachedClassByName(uintptr_t& cache, const char* fullName, uintptr_t clsCls = 0)
{
    if (!clsCls || !IsLiveObject(clsCls)) clsCls = BossCachedClassCls();
    char path[160] = "";
    if (!cache || !IsLiveObject(cache) || ObjClass(cache) != clsCls ||
        !ObjPath(cache, path, sizeof path) || _stricmp(path, fullName) != 0) {
        const uintptr_t w = PullWorld();
        const uint32_t objs = ObjCount();
        const DWORD now = GetTickCount();
        if (BossSkipMissingFind(fullName, w, objs, now)) { cache = 0; return 0; }
        cache = clsCls ? FindObject(fullName, clsCls) : FindObject(fullName);
        BossNoteMissingFindResult(fullName, cache, w, objs, now);
    }
    return cache;
}

static uintptr_t CachedObjByName(uintptr_t& cache, const char* fullName, uintptr_t expectedClass = 0)
{
    char path[160] = "";
    if (!cache || !IsLiveObject(cache) || (expectedClass && ObjClass(cache) != expectedClass) ||
        !ObjPath(cache, path, sizeof path) || _stricmp(path, fullName) != 0) {
        const uintptr_t w = PullWorld();
        const uint32_t objs = ObjCount();
        const DWORD now = GetTickCount();
        if (BossSkipMissingFind(fullName, w, objs, now)) { cache = 0; return 0; }
        cache = expectedClass ? FindObject(fullName, expectedClass) : FindObject(fullName);
        BossNoteMissingFindResult(fullName, cache, w, objs, now);
    }
    return cache;
}

static uint32_t ReadU32Local(uintptr_t a, bool* ok = nullptr)
{
    uint32_t v = 0;
    bool r = a >= 0x10000 && ReadMem(a, &v, 4);
    if (ok) *ok = r;
    return r ? v : 0;
}

static float ReadF32Local(uintptr_t a, float def = 0.0f)
{
    float v = def;
    if (a >= 0x10000) ReadMem(a, &v, 4);
    return v;
}

static uint32_t HashPriName(uintptr_t pri)
{
    static int oName = -2;
    if (oName == -2) oName = PropOffset("Engine.PlayerReplicationInfo.PlayerName");
    if (!pri || !IsLiveObject(pri) || oName < 0) return 0;
    struct { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!ReadMem(pri + oName, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 1 || fs.num > 128) return 0;
    wchar_t wbuf[64] = {};
    int take = std::min((int)fs.num, 63);
    if (!ReadMem(fs.ptr, wbuf, (size_t)take * 2)) return 0;
    uint32_t h = 2166136261u;
    for (int i = 0; i < take && wbuf[i]; ++i) {
        uint32_t ch = (uint32_t)wbuf[i];
        if (ch >= 'A' && ch <= 'Z') ch += 32;
        h ^= (ch & 0xFFu); h *= 16777619u;
        if (ch >> 8) { h ^= ((ch >> 8) & 0xFFu); h *= 16777619u; }
    }
    return h ? h : 1u;
}

static uint32_t LocalPlayerNameHash()
{
    uintptr_t lp = CameraFirstPersonPawn();
    if (!lp) lp = CameraPlayerPawn();
    if (lp) {
        uint32_t h = EnginePawnPlayerNameHash(lp);
        if (h) return h;
    }
    uintptr_t pc = CameraPlayerController();
    static int oPri = -2;
    if (oPri == -2) oPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
    if (pc && IsLiveObject(pc) && oPri >= 0) return HashPriName(ReadU32Local(pc + oPri));
    return 0;
}

static int ParseUrlInt(const std::string& url, const char* key, int defVal)
{
    if (url.empty() || !key || !*key) return defVal;
    std::string needle = std::string("?") + key + "=";
    size_t p = url.find(needle);
    if (p == std::string::npos) return defVal;
    return atoi(url.c_str() + p + needle.size());
}

static bool ParseUrlFlag(const std::string& url, const char* key)
{
    return ParseUrlInt(url, key, 0) != 0;
}

static void ReadPriNameAscii(uintptr_t pri, char* out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    static int oName = -2;
    if (oName == -2) oName = PropOffset("Engine.PlayerReplicationInfo.PlayerName");
    if (!pri || oName < 0) return;
    struct { uint32_t ptr; int32_t num; int32_t max; } fs = {};
    if (!ReadMem(pri + oName, &fs, sizeof(fs)) || !fs.ptr || fs.num <= 0 || fs.num > 128) return;
    wchar_t wbuf[64] = {};
    int take = std::min((int)fs.num, 63);
    if (!ReadMem(fs.ptr, wbuf, (size_t)take * 2)) return;
    int o = 0;
    for (int i = 0; i < take && wbuf[i] && o < cap - 1; ++i) {
        wchar_t c = wbuf[i];
        out[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    out[o] = 0;
}

static int ForceTeam(uintptr_t pc, int wantTeam)
{
    static int oPri = -2, oTeam = -2, oTeamIdx = -2;
    static uintptr_t fnSrvChgTeam = 0;
    static uint16_t parmsSz = 0;
    static int oN = -1;
    if (!ObjCount()) return -1;
    if (oPri == -2) {
        oPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
        oTeam = PropOffset("Engine.PlayerReplicationInfo.Team");
        oTeamIdx = PropOffset("Engine.TeamInfo.TeamIndex");
    }
    uintptr_t prevFn = fnSrvChgTeam;
    uintptr_t fnCls = BossCachedFuncCls();
    if (CachedObjByName(fnSrvChgTeam, "Engine.PlayerController.ServerChangeTeam", fnCls) && fnSrvChgTeam != prevFn) {
        parmsSz = EngineFuncParmsSize(fnSrvChgTeam);
        oN = EngineFuncParamOffset(fnSrvChgTeam, "N");
        if (oN < 0) oN = 0;
    }
    if (!pc || oPri < 0 || oTeam < 0 || oTeamIdx < 0 || !fnSrvChgTeam) return -1;
    uintptr_t pri = ReadU32Local(pc + oPri);
    if (!pri || !IsLiveObject(pri)) return -1;
    uintptr_t team = ReadU32Local(pri + oTeam);
    int curIdx = -1;
    if (team && IsLiveObject(team)) {
        int32_t v = -1;
        if (ReadMem(team + oTeamIdx, &v, 4)) curIdx = (int)v;
    }
    if (curIdx == wantTeam) return curIdx;
    alignas(16) uint8_t buf[32] = {};
    uint16_t sz = parmsSz ? parmsSz : 4;
    if (sz <= sizeof(buf) && oN >= 0 && (size_t)(oN + 4) <= sizeof(buf)) {
        int32_t nVal = wantTeam;
        memcpy(buf + oN, &nVal, 4);
        EngineProcessEvent(pc, fnSrvChgTeam, buf);
        Log("boss: ChangeTeam PC=%08X -> team %d (was %d)", (unsigned)pc, wantTeam, curIdx);
    }
    return curIdx;
}

static bool PawnIsBruticus(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return false;
    static int oRf = -2, oBp = -2, oMesh = -2, oFormMesh = -2, oSkel = -2;
    static uintptr_t brutDef = 0, brutSkel = 0;
    if (oRf == -2) {
        oRf = PropOffset("TransGame.TnPawn._RobotForm");
        oBp = PropOffset("TransGame.TnPawn._Blueprint");
        oMesh = PropOffset("Engine.Pawn.Mesh");
        oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oSkel = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    }
    CachedObjByName(brutDef, "TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
    CachedObjByName(brutSkel, "TR_Bruticus_ROBO_p.SkelMesh.RB_Bruticus_SKEL");
    if (brutDef && oBp >= 0 && ReadU32Local(pawn + oBp) == brutDef) return true;
    if (brutSkel && oMesh >= 0 && oSkel >= 0) {
        uintptr_t m = ReadU32Local(pawn + oMesh);
        if (m && IsLiveObject(m) && ReadU32Local(m + oSkel) == brutSkel) return true;
    }
    if (brutSkel && oRf >= 0 && oSkel >= 0) {
        uintptr_t rf = ReadU32Local(pawn + oRf);
        if (rf && IsLiveObject(rf)) {
            int fmo = (oFormMesh >= 0) ? oFormMesh : oMesh;
            uintptr_t m = (fmo >= 0) ? ReadU32Local(rf + fmo) : 0;
            if (m && IsLiveObject(m) && ReadU32Local(m + oSkel) == brutSkel) return true;
        }
    }
    return false;
}

typedef int(__cdecl* ValidateActorBlueprintsFn)(TArrRaw* arr);
static ValidateActorBlueprintsFn g_origValidateBlueprints = nullptr;
typedef int(__fastcall* CanSerializeObjectFn)(void* self, void* edx, uintptr_t obj);
static CanSerializeObjectFn g_origCanSerializeObject = nullptr;
static bool g_validateBpHookInstalled = false;
static int g_validateBpPatchLogs = 0;
static int g_canSerAllowLogs = 0;

static int __fastcall HookCanSerializeObject(void* self, void* edx, uintptr_t obj)
{
    int ok = g_origCanSerializeObject ? g_origCanSerializeObject(self, edx, obj) : 0;
    if (ok) return ok;
    if (g_boss.hostActive && obj && IsLiveObject(obj) && EngineBruticusLoaded()) {
        char path[256] = {};
        if (ObjPath(obj, path, sizeof path) &&
            (strstr(path, "Bruticus") || strstr(path, "L09_FinalFight") || strstr(path, "WEP_Shield_p") ||
             strstr(path, "WEP_ExplosivePath_p") || strstr(path, "FX_WPN_") || strstr(path, "FX_OS_Misc_p"))) {
            if (g_canSerAllowLogs < 16) {
                ++g_canSerAllowLogs;
                Log("boss: CanSerializeObject allowed Bruticus obj %08X (%s)", (unsigned)obj, path);
            }
            return 1;
        }
    }
    return 0;
}

static int __cdecl HookValidateActorBlueprints(TArrRaw* arr)
{
    int ok = g_origValidateBlueprints ? g_origValidateBlueprints(arr) : 0;
    if (ok) return ok;
    if (!(g_boss.hostActive || g_boss.clientActive)) return ok;
    if (uintptr_t pc = CameraPlayerController()) {
        char ppath[160] = {};
        if (ObjPath(pc, ppath, sizeof ppath) && !_strnicmp(ppath, "UI_", 3)) return ok;
    }
    if (arr && arr->data >= 0x10000u && arr->num > 0 && arr->num <= 16 && EngineBruticusLoaded()) {
        static uintptr_t s_brutDef = 0;
        uintptr_t brutDef = CachedObjByName(s_brutDef, "TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
        if (brutDef && IsLiveObject(brutDef)) {
            int patched = 0;
            uintptr_t* slots = (uintptr_t*)arr->data;
            for (uint32_t i = 0; i < arr->num; ++i) {
                if (slots[i] == 0) {
                    slots[i] = brutDef;
                    ++patched;
                }
            }
            if (patched > 0) {
                if (g_validateBpPatchLogs < 8) {
                    ++g_validateBpPatchLogs;
                    Log("boss: ValidateActorBlueprints patched %d/%u NULL slot(s) -> Bruticus_ROBODEF (%08X)",
                        patched, arr->num, (unsigned)brutDef);
                    for (uint32_t i = 0; i < arr->num; ++i) {
                        char p[192] = {};
                        if (slots[i] && IsLiveObject(slots[i])) ObjPath(slots[i], p, sizeof p);
                        Log("boss:   bp[%u] = %08X (%s)", i, (unsigned)slots[i], p);
                    }
                }
                return 1;
            }
        }
    }
    return ok;
}

static void EnsureValidateBlueprintsHook()
{
    if (g_validateBpHookInstalled) return;
    g_validateBpHookInstalled = true;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 1347326875u) return;
    static const uint8_t kSig[16] = {
        0x8B, 0x54, 0x24, 0x04, 0x8B, 0x4A, 0x04, 0x33,
        0xC0, 0x85, 0xC9, 0x74, 0x16, 0x7E, 0x0F, 0x8B
    };
    uint8_t* fn = base + 0x526BB0u;
    if (memcmp(fn, kSig, sizeof kSig) != 0) {
        Log("boss: ValidateActorBlueprints prologue mismatch at +0x526BB0");
    } else if (MH_CreateHook(fn, (void*)HookValidateActorBlueprints, (void**)&g_origValidateBlueprints) == MH_OK &&
               MH_EnableHook(fn) == MH_OK) {
        Log("boss: hooked ValidateActorBlueprints (+0x526BB0)");
    }
    static const uint8_t kCanSerSig[16] = {
        0x8B, 0x01, 0x8B, 0x54, 0x24, 0x04, 0x8B, 0x80,
        0x3C, 0x01, 0x00, 0x00, 0x52, 0xFF, 0xD0, 0x33
    };
    uint8_t* fnCanSer = base + 0x45EA20u;
    if (memcmp(fnCanSer, kCanSerSig, sizeof kCanSerSig) != 0) {
        Log("boss: CanSerializeObject prologue mismatch at +0x45EA20");
    } else if (MH_CreateHook(fnCanSer, (void*)HookCanSerializeObject, (void**)&g_origCanSerializeObject) == MH_OK &&
               MH_EnableHook(fnCanSer) == MH_OK) {
        Log("boss: hooked UPackageMap::CanSerializeObject (+0x45EA20)");
    }
}

static void EnsureBruticusVisible(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oActHidden = -2, oPrimHidden = -2, oOwnerNoSee = -2, oOnlyOwner = -2;
    static int oNeedsReatt = -2, oCompScale = -2, oSkelMesh = -2;
    static int oRf = -2, oMesh = -2, oFormMesh = -2, oFormAtt = -2, oSemiOpac = -2;
    static int oCloak = -2, oStealthMgr = -2, oStealthing = -2;
    static uint32_t mActHidden = 0, mPrimHidden = 0, mOwnerNoSee = 0, mOnlyOwner = 0;
    static uint32_t mNeedsReatt = 0, mCloak = 0, mStealthing = 0;
    if (oActHidden == -2) {
        oActHidden = PropOffset("Engine.Actor.bHidden", &mActHidden);
        oPrimHidden = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mPrimHidden);
        oOwnerNoSee = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &mOwnerNoSee);
        oOnlyOwner = PropOffset("Engine.PrimitiveComponent.bOnlyOwnerSee", &mOnlyOwner);
        oNeedsReatt = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
        oCompScale = PropOffset("Engine.ActorComponent.Scale");
        if (oCompScale < 0) oCompScale = PropOffset("Engine.PrimitiveComponent.Scale");
        oSkelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oRf = PropOffset("TransGame.TnPawn._RobotForm");
        oMesh = PropOffset("Engine.Pawn.Mesh");
        oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oFormAtt = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
        oSemiOpac = PropOffset("TransGame.TnPawn.SemiTransparentRenderingOpacity");
        oCloak = PropOffset("TransGame.TnPawn._IsCloaking", &mCloak);
        oStealthMgr = PropOffset("TransGame.TnPawn._StealthManager");
        oStealthing = PropOffset("TransGame.TnStealthManager._IsStealthing", &mStealthing);
    }
    auto clearActorHidden = [&](uintptr_t act) {
        if (!act || !IsLiveObject(act) || oActHidden < 0 || !mActHidden) return;
        uint32_t v = ReadU32Local(act + oActHidden);
        if (v & mActHidden) {
            uint32_t nv = v & ~mActHidden;
            memcpy((void*)(act + oActHidden), &nv, 4);
        }
    };
    clearActorHidden(pawn);
    if (oSemiOpac >= 0) {
        float op = 1.0f;
        if (ReadMem(pawn + oSemiOpac, &op, 4) && (!isfinite(op) || op < 0.99f)) {
            float one = 1.0f;
            memcpy((void*)(pawn + oSemiOpac), &one, 4);
        }
    }
    if (oCloak >= 0 && mCloak) {
        uint32_t cv = ReadU32Local(pawn + oCloak);
        if (cv & mCloak) { uint32_t nv = cv & ~mCloak; memcpy((void*)(pawn + oCloak), &nv, 4); }
    }
    if (oStealthMgr >= 0 && oStealthing >= 0 && mStealthing) {
        uintptr_t sm = ReadU32Local(pawn + oStealthMgr);
        if (sm && IsLiveObject(sm)) {
            uint32_t sv = ReadU32Local(sm + oStealthing);
            if (sv & mStealthing) { uint32_t nv = sv & ~mStealthing; memcpy((void*)(sm + oStealthing), &nv, 4); }
        }
    }
    auto unhidePrim = [&](uintptr_t comp) {
        if (!comp || !IsLiveObject(comp)) return;
        bool changed = false;
        auto clearBit = [&](int off, uint32_t mask) {
            if (off < 0 || !mask) return;
            uint32_t v = ReadU32Local(comp + off);
            if (v & mask) { uint32_t nv = v & ~mask; memcpy((void*)(comp + off), &nv, 4); changed = true; }
        };
        clearBit(oPrimHidden, mPrimHidden);
        clearBit(oOwnerNoSee, mOwnerNoSee);
        clearBit(oOnlyOwner, mOnlyOwner);
        if (oCompScale >= 0) {
            float sc = ReadF32Local(comp + oCompScale, 1.0f);
            if (!isfinite(sc) || sc < 0.1f) {
                float one = 1.0f;
                memcpy((void*)(comp + oCompScale), &one, 4);
                changed = true;
            }
        }
        if (changed && oNeedsReatt >= 0 && mNeedsReatt) {
            uint32_t nv = ReadU32Local(comp + oNeedsReatt) | mNeedsReatt;
            memcpy((void*)(comp + oNeedsReatt), &nv, 4);
        }
    };
    if (oMesh >= 0) unhidePrim(ReadU32Local(pawn + oMesh));
    if (oRf >= 0) {
        uintptr_t rf = ReadU32Local(pawn + oRf);
        if (rf && IsLiveObject(rf)) {
            clearActorHidden(rf);
            if (oFormMesh >= 0) {
                uintptr_t fm = ReadU32Local(rf + oFormMesh);
                unhidePrim(fm);
                if (fm && IsLiveObject(fm) && oSkelMesh >= 0 && ReadU32Local(fm + oSkelMesh) == 0) {
                    static uintptr_t s_loggedNull = 0;
                    if (s_loggedNull != fm) {
                        s_loggedNull = fm;
                        Log("boss: WARNING Bruticus _MeshComponent %08X has NULL SkeletalMesh", (unsigned)fm);
                    }
                }
            }
            if (oFormAtt >= 0) {
                TArrRaw att = {};
                if (ReadMem(rf + oFormAtt, &att, sizeof att) && att.data >= 0x10000 && att.num <= 32) {
                    for (uint32_t i = 0; i < att.num; ++i) unhidePrim(ReadU32Local(att.data + i * 4));
                }
            }
        }
    }
}

static void PatchCharacterDataInPlace(uintptr_t cdPtr, uintptr_t chassis, uintptr_t flameCls, uintptr_t abilCls, uint8_t forceTeamByte)
{
    static int oChassis = -2, oStartForm = -2, oParts = -2, oWepTypes = -2, oAbilities = -2, oFactions = -2;
    static int oEnOpac = -2, oOpac = -2;
    static uint32_t mEnOpac = 0;
    if (oChassis == -2) {
        oChassis = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataConvertedBase.ChassisType");
        oStartForm = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataConvertedBase.StartingForm");
        oParts = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataConvertedBase.Parts");
        oWepTypes = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataConvertedBase.WeaponTypes");
        oAbilities = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataConvertedBase.Abilities");
        oFactions = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.Factions");
        oEnOpac = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.bEnableOpacity", &mEnOpac);
        oOpac = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.Opacity");
    }
    if (oEnOpac >= 0 && mEnOpac) {
        uint32_t ov = ReadU32Local(cdPtr + oEnOpac) & ~mEnOpac;
        memcpy((void*)(cdPtr + oEnOpac), &ov, 4);
    }
    if (oOpac >= 0) {
        float one = 1.0f;
        memcpy((void*)(cdPtr + oOpac), &one, 4);
    }
    if (oChassis >= 0 && chassis) {
        uint32_t v = (uint32_t)chassis;
        memcpy((void*)(cdPtr + oChassis), &v, 4);
    }
    if (oStartForm >= 0) *(uint8_t*)(cdPtr + oStartForm) = 0;   // Robot form
    if (oParts >= 0) {
        TArrRaw parts = {};
        if (ReadMem(cdPtr + oParts, &parts, sizeof(parts))) {
            parts.num = 0;
            memcpy((void*)(cdPtr + oParts), &parts, sizeof(parts));
        }
    }
    if (oWepTypes >= 0 && flameCls) {
        TArrRaw wt = {};
        if (ReadMem(cdPtr + oWepTypes, &wt, sizeof(wt)) && wt.data >= 0x10000 && wt.max >= 1) {
            uint32_t fc = (uint32_t)flameCls;
            memcpy((void*)wt.data, &fc, 4);
            wt.num = 1;
            memcpy((void*)(cdPtr + oWepTypes), &wt, sizeof(wt));
        }
    }
    if (oAbilities >= 0 && abilCls) {
        TArrRaw ab = {};
        if (ReadMem(cdPtr + oAbilities, &ab, sizeof(ab)) && ab.data >= 0x10000 && ab.max >= 1) {
            uint32_t ac = (uint32_t)abilCls;
            memcpy((void*)ab.data, &ac, 4);
            ab.num = 1;
            memcpy((void*)(cdPtr + oAbilities), &ab, sizeof(ab));
        }
    }
    if (oFactions >= 0) {
        TArrRaw fa = {};
        if (ReadMem(cdPtr + oFactions, &fa, sizeof(fa)) && fa.data >= 0x10000 && fa.max >= 1) {
            bool has = false;
            for (uint32_t i = 0; i < fa.num && i < 8; ++i) {
                if (*(uint8_t*)(fa.data + i) == forceTeamByte) { has = true; break; }
            }
            if (!has) {
                *(uint8_t*)fa.data = forceTeamByte;
                if (fa.num == 0) {
                    fa.num = 1;
                    memcpy((void*)(cdPtr + oFactions), &fa, sizeof(fa));
                }
            }
        }
    }
}

static bool GetTfocImageRange(uintptr_t& lo, uintptr_t& hi)
{
    static bool s_inited = false, s_ok = false;
    static uintptr_t s_lo = 0, s_hi = 0;
    if (!s_inited) {
        s_inited = true;
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        if (base) {
            auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
            if (nt->FileHeader.TimeDateStamp == 1347326875u) {
                s_lo = base;
                s_hi = base + nt->OptionalHeader.SizeOfImage;
                s_ok = true;
            }
        }
    }
    lo = s_lo;
    hi = s_hi;
    return s_ok;
}

typedef void(__thiscall* GameRestartPlayerFn)(void* gameVfs, void* controllerVfs);
typedef void(__thiscall* GameEndGameFn)(void* gameVfs, void* winnerPriVfs, const FStrRaw* reason);
typedef int(__thiscall* FindSpotFn)(void* world, const float extent[3], float inOutLoc[3],
                                    int bCheckComplex, int bAssumeFit, int bIgnoreActors);

static bool SehCallVfsRestartPlayer(uintptr_t fnAddr, uintptr_t gameVfs, uintptr_t pcVfs)
{
    __try {
        ((GameRestartPlayerFn)fnAddr)((void*)gameVfs, (void*)pcVfs);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SehCallVfsEndGame(uintptr_t fnAddr, uintptr_t gameVfs, void* winnerVfs, const FStrRaw* reason)
{
    __try {
        ((GameEndGameFn)fnAddr)((void*)gameVfs, winnerVfs, reason);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SehFindSpot(uintptr_t imgLo, uintptr_t imgHi, const float extent[3], float inOutLoc[3])
{
    __try {
        uintptr_t worldPtr = *(volatile uintptr_t*)(imgLo + 0x15FDBD0u);
        uintptr_t fnAddr = imgLo + 0x1BCE10u;
        if (worldPtr < 0x10000 || fnAddr < imgLo || fnAddr >= imgHi) return false;
        return ((FindSpotFn)fnAddr)((void*)worldPtr, extent, inOutLoc, 0, 0, 0) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool FindOpenBossSpawnSpot(uintptr_t newPawn, uintptr_t worldInfo, float origR, float origH, float outPos[3], bool useCache = true)
{
    if (!newPawn || !IsLiveObject(newPawn)) return false;
    uintptr_t imgLo = 0, imgHi = 0;
    if (!GetTfocImageRange(imgLo, imgHi)) return false;

    static int oLoc = -2, oKillZ = -2, oDel = -2;
    static uint32_t mDel = 0;
    static uintptr_t clsDom = 0, clsFlag = 0, clsHH = 0, clsStart = 0, clsPick = 0;
    if (oLoc == -2) {
        oLoc = PropOffset("Engine.Actor.Location");
        oKillZ = PropOffset("Engine.WorldInfo.KillZ");
        oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
    }
    if (oLoc < 0) return false;
    uintptr_t clsCls = BossCachedClassCls();
    CachedClassByName(clsDom, "TransContent.TnDominationPoint", clsCls);
    CachedClassByName(clsFlag, "TransContent.TnFlagPoint", clsCls);
    CachedClassByName(clsHH, "TransContent.TnHeadHunterReturnPoint", clsCls);
    CachedClassByName(clsStart, "TransGame.TnTeamPlayerStart", clsCls);
    CachedClassByName(clsPick, "TransGame.TnPickupFactory", clsCls);

    if (useCache && worldInfo && worldInfo == g_boss.cachedSpawnWi && g_boss.cachedSpawnOk) {
        outPos[0] = g_boss.cachedSpawnPos[0]; outPos[1] = g_boss.cachedSpawnPos[1]; outPos[2] = g_boss.cachedSpawnPos[2];
        return true;
    }

    float killZ = -1000.0f;
    if (worldInfo && IsLiveObject(worldInfo) && oKillZ >= 0) {
        float kz = ReadF32Local(worldInfo + oKillZ, -1000.0f);
        if (isfinite(kz)) killZ = kz;
    }

    struct Cand { float x, y, z; bool isObj; char tag[48]; };
    std::vector<Cand> cands;
    cands.reserve(96);

    float spawnLoc[3] = {};
    bool spawnLocValid = ReadMem(newPawn + oLoc, spawnLoc, 12) &&
                         isfinite(spawnLoc[0]) && isfinite(spawnLoc[1]) && isfinite(spawnLoc[2]);
    if (spawnLocValid) {
        cands.push_back({ spawnLoc[0], spawnLoc[1], spawnLoc[2], false, "SpawnSpot" });
    }
    const float effKillZ = (spawnLocValid && spawnLoc[2] <= killZ + 300.0f) ? (spawnLoc[2] - 2500.0f) : killZ;

    static uintptr_t s_cidCls[0x2000] = {};
    static uint8_t   s_cidTag[0x2000] = {};
    static uintptr_t s_lastTargets[5] = {};
    if (s_lastTargets[0] != clsDom || s_lastTargets[1] != clsFlag || s_lastTargets[2] != clsHH ||
        s_lastTargets[3] != clsStart || s_lastTargets[4] != clsPick) {
        memset(s_cidCls, 0, sizeof s_cidCls);
        s_lastTargets[0] = clsDom; s_lastTargets[1] = clsFlag; s_lastTargets[2] = clsHH;
        s_lastTargets[3] = clsStart; s_lastTargets[4] = clsPick;
    }

    std::vector<Cand> fallbackCands;
    fallbackCands.reserve(48);

    struct SpawnSpotScanCtx {
        uintptr_t clsDom, clsFlag, clsHH, clsStart, clsPick;
        int oLoc, oDel;
        uint32_t mDel;
        std::vector<Cand>* cands;
        std::vector<Cand>* fallbackCands;
        uintptr_t* cidCls;
        uint8_t* cidTag;
    } ctx = { clsDom, clsFlag, clsHH, clsStart, clsPick, oLoc, oDel, mDel,
              &cands, &fallbackCands, s_cidCls, s_cidTag };

    ForEachActor([](uintptr_t a, void* p) -> bool {
        SpawnSpotScanCtx& ctx = *(SpawnSpotScanCtx*)p;
        if (a < 0x10000 || (a & 3) || !IsLiveObject(a)) return true;
        uint16_t cid = (uint16_t)(ReadU32Local(a + 0x14) & 0x1FFFu);
        uintptr_t cls = ClassByIdFast(cid);
        if (!cls) return true;
        if (ctx.cidCls[cid] != cls) {
            bool isObj = (ctx.clsDom && IsA(a, ctx.clsDom)) || (ctx.clsFlag && IsA(a, ctx.clsFlag)) ||
                         (ctx.clsHH && IsA(a, ctx.clsHH));
            bool isFb = !isObj && ((ctx.clsStart && IsA(a, ctx.clsStart)) || (ctx.clsPick && IsA(a, ctx.clsPick)));
            ctx.cidTag[cid] = isObj ? 1u : (isFb ? 2u : 0u);
            ctx.cidCls[cid] = cls;
        }
        uint8_t tag = ctx.cidTag[cid];
        if (!tag) return true;
        if (!IsLiveObject(a)) return true;
        if (ctx.oDel >= 0 && ctx.mDel && (ReadU32Local(a + ctx.oDel) & ctx.mDel)) return true;
        float pt[3] = {};
        if (!ReadMem(a + ctx.oLoc, pt, 12)) return true;
        if (!isfinite(pt[0]) || !isfinite(pt[1]) || !isfinite(pt[2])) return true;
        Cand c = { pt[0], pt[1], pt[2], tag == 1u, "" };
        ObjName(a, c.tag, sizeof(c.tag));
        if (tag == 1u) ctx.cands->push_back(c);
        else if (ctx.fallbackCands->size() < 48) ctx.fallbackCands->push_back(c);
        return ctx.cands->size() < 32;
    }, &ctx);
    for (const Cand& fc : fallbackCands) {
        if (cands.size() >= 36) break;
        cands.push_back(fc);
    }

    float bestScore = -1e9f;
    bool haveBest = false;
    Cand bestCand = {};
    float bestCeil = 0.0f, bestMinH = 0.0f;

    const float extent[3] = { origR, origR, origH };
    static const float kCos8[8] = { 1.0f, 0.70710678f, 0.0f, -0.70710678f, -1.0f, -0.70710678f, 0.0f, 0.70710678f };
    static const float kSin8[8] = { 0.0f, 0.70710678f, 1.0f, 0.70710678f, 0.0f, -0.70710678f, -1.0f, -0.70710678f };

    for (const Cand& c : cands) {
        float flA[3] = { c.x, c.y, c.z + 200.0f };
        float flB[3] = { c.x, c.y, c.z - 800.0f };
        float flHit[3] = {};
        if (!WorldLineHit(newPawn, flA, flB, flHit, nullptr, 0x2286u)) continue;
        float floorZ = flHit[2];
        if (floorZ <= effKillZ + 300.0f) continue;

        float skyA[3] = { c.x, c.y, floorZ + 80.0f };
        float skyB[3] = { c.x, c.y, floorZ + 3000.0f };
        float tUp = 1.0f;
        bool skyHit = WorldWallHit(newPawn, skyA, skyB, &tUp, nullptr);
        float ceilClear = skyHit ? (tUp * 2920.0f) : 3000.0f;
        if (ceilClear < 2.0f * origH + 250.0f) continue;

        bool cornersOk = true;
        const float co = origR * 0.70f;
        const float dx[4] = { co, -co, co, -co };
        const float dy[4] = { co, co, -co, -co };
        for (int k = 0; k < 4; ++k) {
            float ca[3] = { c.x + dx[k], c.y + dy[k], floorZ + 250.0f };
            float cb[3] = { c.x + dx[k], c.y + dy[k], floorZ - 350.0f };
            float ch[3] = {};
            if (!WorldLineHit(newPawn, ca, cb, ch, nullptr, 0x2286u) || ch[2] < floorZ - 250.0f) {
                cornersOk = false;
                break;
            }
        }
        if (!cornersOk) continue;

        float minHoriz = 1200.0f, sumHoriz = 0.0f;
        int nHoriz = 0;
        const float heights[2] = { floorZ + 220.0f, floorZ + 2.0f * origH - 120.0f };
        for (int hi = 0; hi < 2; ++hi) {
            for (int d = 0; d < 8; ++d) {
                float ha[3] = { c.x, c.y, heights[hi] };
                float hb[3] = { c.x + kCos8[d] * 1200.0f, c.y + kSin8[d] * 1200.0f, heights[hi] };
                float th = 1.0f;
                bool wHit = WorldWallHit(newPawn, ha, hb, &th, nullptr);
                float dist = wHit ? (th * 1200.0f) : 1200.0f;
                if (dist < minHoriz) minHoriz = dist;
                sumHoriz += dist;
                ++nHoriz;
            }
        }
        if (minHoriz < origR + 140.0f) continue;

        float testLoc[3] = { c.x, c.y, floorZ + origH + 24.0f };
        if (!SehFindSpot(imgLo, imgHi, extent, testLoc)) continue;
        float dxy = hypotf(testLoc[0] - c.x, testLoc[1] - c.y);
        if (testLoc[2] < floorZ + origH - 60.0f || dxy > 300.0f) continue;

        float avgHoriz = nHoriz ? (sumHoriz / (float)nHoriz) : 0.0f;
        float score = fminf(ceilClear, 3000.0f) * 1.5f + fminf(minHoriz, 1000.0f) * 3.0f +
                      avgHoriz + (c.isObj ? 500.0f : 0.0f);
        if (!haveBest || score > bestScore) {
            haveBest = true;
            bestScore = score;
            bestCand = c;
            bestCeil = ceilClear;
            bestMinH = minHoriz;
            outPos[0] = testLoc[0];
            outPos[1] = testLoc[1];
            outPos[2] = testLoc[2];
            if (c.isObj && bestScore >= 8500.0f) break;
        }
    }

    if (haveBest) {
        g_boss.cachedSpawnWi = worldInfo;
        g_boss.cachedSpawnPos[0] = outPos[0]; g_boss.cachedSpawnPos[1] = outPos[1]; g_boss.cachedSpawnPos[2] = outPos[2];
        g_boss.cachedSpawnOk = true;
        Log("boss: open spawn spot %s -> (%.1f, %.1f, %.1f) ceil=%.0f minH=%.0f score=%.0f (from %zu cands)",
            bestCand.tag, outPos[0], outPos[1], outPos[2], bestCeil, bestMinH, bestScore, cands.size());
    } else {
        Log("boss: no open spawn spot found across %zu cands (killZ=%.0f eff=%.0f)", cands.size(), killZ, effKillZ);
    }
    return haveBest;
}

static int TrySpawnBossAsBruticus(uintptr_t gameInfo, uintptr_t worldInfo, uintptr_t bossPC)
{
    static int oPri = -2, oSelChar = -2, oRepData = -2, oRepCd = -2, oRepFlag = -2, oPcPawn = -2;
    static int oChType = -2, oActorLoc = -2, oActorVel = -2, oActorBase = -2, oActorPhys = -2;
    static int oColActors = -2, oColWorld = -2, oColPlacing = -2;
    static int oTfCol = -2, oTfColR = -2, oTfColH = -2;
    static uint32_t mColActors = 0, mColWorld = 0, mColPlacing = 0;
    static uintptr_t fnDestroy = 0, defMpPawn = 0;
    static uint16_t szDestroy = 0;
    if (oPri == -2) {
        oPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
        oSelChar = PropOffset("TransGame.TnPlayerReplicationInfo._SelectedCharacter");
        oRepData = PropOffset("TransGame.TnPlayerReplicationInfo.ReplicatedCharacterData");
        oRepCd = PropOffset("TransGame.TnPlayerReplicationInfo.CharacterDataReplication.CD");
        oRepFlag = PropOffset("TransGame.TnPlayerReplicationInfo.CharacterDataReplication.ForceReplicationFlag");
        oPcPawn = PropOffset("Engine.Controller.Pawn");
        oChType = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataConvertedBase.ChassisType");
        oActorLoc = PropOffset("Engine.Actor.Location");
        oActorVel = PropOffset("Engine.Actor.Velocity");
        oActorBase = PropOffset("Engine.Actor.Base");
        oActorPhys = PropOffset("Engine.Actor.physics");
        oColActors = PropOffset("Engine.Actor.bCollideActors", &mColActors);
        oColWorld = PropOffset("Engine.Actor.bCollideWorld", &mColWorld);
        oColPlacing = PropOffset("Engine.Actor.bCollideWhenPlacing", &mColPlacing);
        oTfCol = PropOffset("TransGame.TnTransformer.collision");
        oTfColR = PropOffset("TransGame.TnTransformer.CollisionParams.CollisionRadius");
        oTfColH = PropOffset("TransGame.TnTransformer.CollisionParams.CollisionHeight");
        defMpPawn = CachedObjByName(defMpPawn, "TransContent.Default__TnPlayerPawnMultiplayer");
        uintptr_t fnCls = BossCachedFuncCls();
        CachedObjByName(fnDestroy, "Engine.Actor.DestroyActor", fnCls);
        if (fnDestroy) szDestroy = EngineFuncParmsSize(fnDestroy);
    }
    {
        uintptr_t prevFn = fnDestroy;
        uintptr_t fnCls = BossCachedFuncCls();
        if (CachedObjByName(fnDestroy, "Engine.Actor.DestroyActor", fnCls) && fnDestroy != prevFn) {
            szDestroy = EngineFuncParmsSize(fnDestroy);
        }
    }
    CachedObjByName(defMpPawn, "TransContent.Default__TnPlayerPawnMultiplayer");
    static DWORD s_waitLogAt = 0;
    auto logWait = [&](uintptr_t priV, uintptr_t chV, uintptr_t pwV) {
        DWORD t = GetTickCount();
        if (t - s_waitLogAt > 2000) {
            s_waitLogAt = t;
            Log("boss: waiting spawn (pri=%08X curChassis=%08X curPawn=%08X oSel=%d oCh=%d)",
                (unsigned)priV, (unsigned)chV, (unsigned)pwV, oSelChar, oChType);
        }
    };
    if (!gameInfo || !bossPC || oPri < 0 || oSelChar < 0 || oChType < 0) { logWait(0, 0, 0); return 0; }
    uintptr_t pri = ReadU32Local(bossPC + oPri);
    if (!pri || !IsLiveObject(pri)) { logWait(pri, 0, 0); return 0; }

    // Wait until UE3 has initialized _SelectedCharacter (or Boss spawned initial pawn) so TArray buffers belong to GMalloc.
    uintptr_t curChassis = ReadU32Local(pri + oSelChar + oChType);
    uintptr_t curPawn = (oPcPawn >= 0) ? ReadU32Local(bossPC + oPcPawn) : 0;
    if (!curChassis && (!curPawn || !IsLiveObject(curPawn))) { logWait(pri, curChassis, curPawn); return 0; }

    static uintptr_t brutDef = 0, flameCls = 0, abilCls = 0;
    uintptr_t clsCls = BossCachedClassCls();
    CachedObjByName(brutDef, "TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
    CachedClassByName(flameCls, "TransContent.TnWeaponBruticusFlameThrower", clsCls);
    CachedClassByName(abilCls, "TransContent.TnAbilityExplosionPathBruticus", clsCls);
    if (!brutDef || !flameCls || !abilCls) { logWait(pri, curChassis, curPawn); return 0; }
    EnsureValidateBlueprintsHook();

    bool hasTfCol = (oTfCol >= 0 && oTfColR >= 0 && oTfColH >= 0);
    float origR = hasTfCol ? ReadF32Local(brutDef + oTfCol + oTfColR, 260.0f) : 260.0f;
    float origH = hasTfCol ? ReadF32Local(brutDef + oTfCol + oTfColH, 620.0f) : 620.0f;

    auto restorePawnColAndPhys = [&](uintptr_t pw) {
        if (!pw || !IsLiveObject(pw)) return;
        if (oColWorld >= 0 && mColWorld) {
            uint32_t nw = ReadU32Local(pw + oColWorld) | mColWorld;
            memcpy((void*)(pw + oColWorld), &nw, 4);
        }
        if (oColPlacing >= 0 && mColPlacing) {
            uint32_t np = ReadU32Local(pw + oColPlacing) | mColPlacing;
            memcpy((void*)(pw + oColPlacing), &np, 4);
        }
        if (oActorVel >= 0) {
            float zv[3] = { 0.0f, 0.0f, 0.0f };
            memcpy((void*)(pw + oActorVel), zv, 12);
        }
        if (oActorBase >= 0) {
            uint32_t zb = 0;
            memcpy((void*)(pw + oActorBase), &zb, 4);
        }
        if (oActorPhys >= 0) {
            *(volatile uint8_t*)(pw + oActorPhys) = 2;   // PHYS_Falling -> clean FindFloor on tick 1
        }
    };

    auto finalizeBruticusPlacement = [&](uintptr_t pw) -> int {
        restorePawnColAndPhys(pw);
        // Ensure Bruticus is always net-relevant to all hunters regardless of distance.
        {
            static int oAlwaysRel = -2, oOnlyOwnerRel = -2;
            static uint32_t mAlwaysRel = 0, mOnlyOwnerRel = 0;
            if (oAlwaysRel == -2) {
                oAlwaysRel = PropOffset("Engine.Actor.bAlwaysRelevant", &mAlwaysRel);
                oOnlyOwnerRel = PropOffset("Engine.Actor.bOnlyRelevantToOwner", &mOnlyOwnerRel);
            }
            if (oAlwaysRel >= 0 && mAlwaysRel) {
                uint32_t v = ReadU32Local(pw + oAlwaysRel) | mAlwaysRel;
                memcpy((void*)(pw + oAlwaysRel), &v, 4);
            }
            if (oOnlyOwnerRel >= 0 && mOnlyOwnerRel) {
                uint32_t v = ReadU32Local(pw + oOnlyOwnerRel) & ~mOnlyOwnerRel;
                memcpy((void*)(pw + oOnlyOwnerRel), &v, 4);
            }
        }
        EnsureBruticusVisible(pw);
        EngineSetPawnCollisionSize(pw, origR, origH);
        float targetPos[3] = {};
        if (!FindOpenBossSpawnSpot(pw, worldInfo, origR, origH, targetPos)) {
            if (oActorLoc >= 0) ReadMem(pw + oActorLoc, targetPos, 12);
            targetPos[2] += fmaxf(origH - 100.0f, 120.0f);
        }
        bool moved = ActorMoveChecked(pw, targetPos);
        if (!moved) moved = ActorMoveTo(pw, targetPos);
        EnsureBruticusVisible(pw);
        float finalZ = (oActorLoc >= 0) ? ReadF32Local(pw + oActorLoc + 8, targetPos[2]) : targetPos[2];
        g_boss.bossPlacedSafe = true;
        g_boss.pendingBrutPawn = 0;
        Log("boss: spawned Bruticus for host/boss PC=%08X pawn=%08X ok=1 (col=%.0fx%.0f pos=%.1f,%.1f,%.1f moved=%d)",
            (unsigned)bossPC, (unsigned)pw, origR, origH, targetPos[0], targetPos[1], finalZ, moved ? 1 : 0);
        {
            TArrRaw bpArr = {};
            if (ReadMem(pw + 0x40u, &bpArr, sizeof bpArr) && bpArr.data >= 0x10000u && bpArr.num <= 16) {
                Log("boss: host pawn ActorBlueprints num=%u", bpArr.num);
                for (uint32_t bi = 0; bi < bpArr.num; ++bi) {
                    uintptr_t bo = ReadU32Local(bpArr.data + bi * 4);
                    char bp[192] = {};
                    if (bo && IsLiveObject(bo)) ObjPath(bo, bp, sizeof bp);
                    Log("boss:   host bp[%u] = %08X (%s)", bi, (unsigned)bo, bp);
                }
            }
        }
        return 1;
    };

    if (curPawn && IsLiveObject(curPawn) && PawnIsBruticus(curPawn)) {
        if (!g_boss.bossPlacedSafe) return finalizeBruticusPlacement(curPawn);
        return 1;
    }
    if (curPawn && curPawn == g_boss.pendingBrutPawn && IsLiveObject(curPawn) &&
        (GetTickCount() - g_boss.pendingBrutAt) < 2000u) {
        // RestartPlayer's asynchronous character setup completes within ~30 ms; keep world collision restored meanwhile!
        restorePawnColAndPhys(curPawn);
        return 0;
    }

    PatchCharacterDataInPlace(pri + oSelChar, brutDef, flameCls, abilCls, 1);
    if (oRepData >= 0 && oRepCd >= 0) {
        PatchCharacterDataInPlace(pri + oRepData + oRepCd, brutDef, flameCls, abilCls, 1);
        if (oRepFlag >= 0) {
            int32_t fl = (int32_t)ReadU32Local(pri + oRepData + oRepFlag) + 1;
            memcpy((void*)(pri + oRepData + oRepFlag), &fl, 4);
        }
    }

    if (curPawn && IsLiveObject(curPawn)) {
        // Prevent CheckEncroachment from hitting the pending-destroy old pawn on the same tick.
        if (oColActors >= 0 && mColActors) {
            uint32_t cv = ReadU32Local(curPawn + oColActors) & ~mColActors;
            memcpy((void*)(curPawn + oColActors), &cv, 4);
        }
        if (oActorLoc >= 0) {
            float pz = ReadF32Local(curPawn + oActorLoc + 8, 0.0f) - 50000.0f;
            memcpy((void*)(curPawn + oActorLoc + 8), &pz, 4);
        }
        if (fnDestroy && szDestroy <= 16) {
            alignas(16) uint8_t dbuf[16] = {};
            EngineProcessEvent(curPawn, fnDestroy, dbuf);
        }
        uint32_t zero = 0;
        if (oPcPawn >= 0) memcpy((void*)(bossPC + oPcPawn), &zero, 4);
    }

    // Temporarily shrink Bruticus_ROBODEF spawn collision & bypass FindSpot placement checks ONLY across RestartPlayer.
    if (hasTfCol) {
        float tmpR = 150.0f, tmpH = 200.0f;
        memcpy((void*)(brutDef + oTfCol + oTfColR), &tmpR, 4);
        memcpy((void*)(brutDef + oTfCol + oTfColH), &tmpH, 4);
    }

    bool savedPlacing = false, savedWorld = false;
    uint32_t origPlacingWord = 0, origWorldWord = 0;
    if (defMpPawn && IsLiveObject(defMpPawn)) {
        // Save BOTH words BEFORE mutating either bit, because bCollideWhenPlacing and bCollideWorld share +0x88.
        if (oColPlacing >= 0 && mColPlacing) {
            origPlacingWord = ReadU32Local(defMpPawn + oColPlacing);
            savedPlacing = true;
        }
        if (oColWorld >= 0 && mColWorld) {
            origWorldWord = ReadU32Local(defMpPawn + oColWorld);
            savedWorld = true;
        }
        if (savedPlacing) {
            uint32_t v = ReadU32Local(defMpPawn + oColPlacing) & ~mColPlacing;
            memcpy((void*)(defMpPawn + oColPlacing), &v, 4);
        }
        if (savedWorld) {
            uint32_t v = ReadU32Local(defMpPawn + oColWorld) & ~mColWorld;
            memcpy((void*)(defMpPawn + oColWorld), &v, 4);
        }
    }

    uintptr_t imgLo = 0, imgHi = 0;
    bool restartCalled = false;
    if (GetTfocImageRange(imgLo, imgHi)) {
        uintptr_t gameVfs = gameInfo + 0x10;
        uintptr_t vt = ReadU32Local(gameVfs);
        uintptr_t fnAddr = (vt >= imgLo && vt < imgHi) ? ReadU32Local(vt + 0x2B0) : 0;
        if (fnAddr >= imgLo && fnAddr < imgHi) {
            static uintptr_t s_loggedRestartFn = 0;
            if (s_loggedRestartFn != fnAddr) {
                s_loggedRestartFn = fnAddr;
                Log("boss: VFS RestartPlayer fn=+0x%X (vt=%08X)", (unsigned)(fnAddr - imgLo), (unsigned)vt);
            }
            restartCalled = SehCallVfsRestartPlayer(fnAddr, gameVfs, bossPC + 0x10);
            if (!restartCalled) {
                Log("boss: VFS RestartPlayer SEH exception at +0x%X", (unsigned)(fnAddr - imgLo));
            }
        } else {
            Log("boss: VFS RestartPlayer invalid vtable/fn (vt=%08X fn=%08X)", (unsigned)vt, (unsigned)fnAddr);
        }
    }

    // Immediately restore Bruticus_ROBODEF collision and Default__TnPlayerPawnMultiplayer flags!
    if (hasTfCol) {
        memcpy((void*)(brutDef + oTfCol + oTfColR), &origR, 4);
        memcpy((void*)(brutDef + oTfCol + oTfColH), &origH, 4);
    }
    if (defMpPawn && IsLiveObject(defMpPawn)) {
        if (savedWorld && savedPlacing && oColWorld == oColPlacing) {
            memcpy((void*)(defMpPawn + oColPlacing), &origPlacingWord, 4);
        } else {
            if (savedWorld) memcpy((void*)(defMpPawn + oColWorld), &origWorldWord, 4);
            if (savedPlacing) memcpy((void*)(defMpPawn + oColPlacing), &origPlacingWord, 4);
        }
    }

    uintptr_t newPawn = (oPcPawn >= 0) ? ReadU32Local(bossPC + oPcPawn) : 0;
    if (newPawn && IsLiveObject(newPawn)) {
        restorePawnColAndPhys(newPawn);
        if (PawnIsBruticus(newPawn)) return finalizeBruticusPlacement(newPawn);
        g_boss.pendingBrutPawn = newPawn;
        g_boss.pendingBrutAt = GetTickCount();
        Log("boss: RestartPlayer spawned pending pawn %08X — waiting async Bruticus setup", (unsigned)newPawn);
        return 0;
    }

    Log("boss: spawned Bruticus for host/boss PC=%08X pawn=%08X ok=0 (called=%d def=%08X curChassis=%08X oTfCol=%d oColPl=%d)",
        (unsigned)bossPC, (unsigned)newPawn, restartCalled ? 1 : 0, (unsigned)defMpPawn, (unsigned)curChassis, oTfCol, oColPlacing);
    return -1;
}

static void CallNativeEndGame(uintptr_t gameInfo, uintptr_t winnerPri, const char* reasonAscii)
{
    if (!gameInfo || !IsLiveObject(gameInfo)) return;
    uintptr_t imgLo = 0, imgHi = 0;
    if (!GetTfocImageRange(imgLo, imgHi)) return;
    uintptr_t gameVfs = gameInfo + 0x10;
    uintptr_t vt = ReadU32Local(gameVfs);
    uintptr_t fnAddr = (vt >= imgLo && vt < imgHi) ? ReadU32Local(vt + 0x2F4) : 0;
    if (fnAddr < imgLo || fnAddr >= imgHi) {
        Log("boss: VFS EndGame invalid vtable/fn (vt=%08X fn=%08X)", (unsigned)vt, (unsigned)fnAddr);
        return;
    }
    wchar_t wReason[32] = {};
    int n = 0;
    if (reasonAscii) {
        for (; reasonAscii[n] && n < 30; ++n) wReason[n] = (wchar_t)(unsigned char)reasonAscii[n];
    }
    FStrRaw fs = { wReason, n + 1, n + 1 };
    // TFOC translated-script ABI: NULL UObject MUST be (void*)0x10, never 0x0!
    void* winnerVfs = (void*)((winnerPri && IsLiveObject(winnerPri)) ? (winnerPri + 0x10) : (uintptr_t)0x10);
    Log("boss: VFS EndGame fn=+0x%X winner=%08X reason=\"%s\"",
        (unsigned)(fnAddr - imgLo), (unsigned)winnerPri, reasonAscii ? reasonAscii : "");
    if (!SehCallVfsEndGame(fnAddr, gameVfs, winnerVfs, &fs)) {
        Log("boss: VFS EndGame SEH exception at +0x%X", (unsigned)(fnAddr - imgLo));
    }
}

static bool ReadBossHealth(uintptr_t pawn, float& hp, float& hpMax, float& sh, float& shMax)
{
    const BossScaleSpec curSpec = ComputeBossScaleForHunters(g_boss.scaledHunters > 0 ? g_boss.scaledHunters : 4);
    hp = 0.0f; hpMax = curSpec.hpMax; sh = 0.0f; shMax = curSpec.shieldMax;
    if (!pawn || !IsLiveObject(pawn)) return false;
    static int oHp = -2, oHpMax = -2, oShComp = -2, oCurSh = -2, oHb = -2, oHbSh = -2;
    static bool hpIsFloat = false, hpMaxIsFloat = false;
    if (oHp == -2) {
        uintptr_t p = FindObject("Engine.Pawn.health");
        if (!p) p = FindObject("Engine.Pawn.Health");
        oHp = p ? (int)(ReadU32Local(p + 0x30) >> 20) : -1;
        if (p) {
            char tc[64] = "";
            ObjName(ObjClass(p), tc, sizeof tc);
            hpIsFloat = !strcmp(tc, "FloatProperty");
        }
        uintptr_t pm = FindObject("Engine.Pawn.HealthMax");
        oHpMax = pm ? (int)(ReadU32Local(pm + 0x30) >> 20) : -1;
        if (pm) {
            char tc[64] = "";
            ObjName(ObjClass(pm), tc, sizeof tc);
            hpMaxIsFloat = !strcmp(tc, "FloatProperty");
        }
        oShComp = PropOffset("TransGame.TnPlayerPawn._ShieldHealth");
        oCurSh = PropOffset("TransGame.TnShieldHealth.CurrentShieldHealth");
        oHb = PropOffset("TransGame.TnShieldHealth.HealthBlueprint");
        oHbSh = PropOffset("TransGame.TnHealthBlueprint.ShieldHealth");
    }
    auto decodeNum = [](uint32_t raw, bool isFlt, float& out) -> bool {
        if (isFlt) {
            float fv = 0.0f;
            memcpy(&fv, &raw, 4);
            if (isfinite(fv) && fabsf(fv) <= 200000.0f) { out = fv; return true; }
        }
        int32_t iv = 0;
        memcpy(&iv, &raw, 4);
        if (iv >= -10000 && iv <= 200000) { out = (float)iv; return true; }
        float fv = 0.0f;
        memcpy(&fv, &raw, 4);
        if (isfinite(fv) && fabsf(fv) <= 200000.0f) { out = fv; return true; }
        return false;
    };
    bool hpValid = false;
    if (oHp >= 0) {
        uint32_t rawHp = 0;
        float hpf = 0.0f;
        if (ReadMem(pawn + oHp, &rawHp, 4) && decodeNum(rawHp, hpIsFloat, hpf)) {
            hp = std::max(0.0f, hpf);
            hpValid = true;
        }
    }
    if (oHpMax >= 0) {
        uint32_t rawHm = 0;
        float hpm = 0.0f;
        if (ReadMem(pawn + oHpMax, &rawHm, 4) && decodeNum(rawHm, hpMaxIsFloat, hpm) && hpm > 0.0f) {
            hpMax = hpm;
        }
    }
    if (oShComp >= 0 && oCurSh >= 0) {
        uintptr_t sc = ReadU32Local(pawn + oShComp);
        if (sc && IsLiveObject(sc)) {
            sh = std::max(0.0f, ReadF32Local(sc + oCurSh, 0.0f));
            if (oHb >= 0 && oHbSh >= 0) {
                uintptr_t hb = ReadU32Local(sc + oHb);
                if (hb && IsLiveObject(hb)) {
                    float m = ReadF32Local(hb + oHbSh, curSpec.shieldMax);
                    if (m > 0.0f) shMax = m;
                }
            }
        }
    }
    return hpValid;
}

static void ApplyBossHunterScaling(uintptr_t bossPawn, int huntersTotal)
{
    const int effHunters = std::max(1, huntersTotal);
    const BossScaleSpec spec = ComputeBossScaleForHunters(effHunters);

    if (effHunters != g_boss.scaledHunters) {
        const float oldPlateMax = (g_boss.curPlateMaxHp > 1.0f) ? g_boss.curPlateMaxHp : kPlateMaxHp;
        const float plateRatio = spec.plateMax / oldPlateMax;
        for (int i = 0; i < kArmorPlateCount; ++i) {
            if (!(g_boss.armorIntactMask & (1u << i))) g_boss.plateHp[i] = 0.0f;
            else g_boss.plateHp[i] = std::max(1.0f, std::min(spec.plateMax, g_boss.plateHp[i] * plateRatio));
        }
        g_boss.curPlateMaxHp = spec.plateMax;
        g_boss.armorStageMask = ComputeArmorStageMask(g_boss.plateHp, g_boss.armorIntactMask, g_boss.curPlateMaxHp);
    }

    auto wrF = [](uintptr_t addr, float v) {
        if (addr >= 0x10000) memcpy((void*)addr, &v, 4);
    };
    static int oBase = -2, oHbSh = -2, oRegen = -2, oRegRate = -2;
    static int oHp = -2, oHpMax = -2, oShComp = -2, oCurSh = -2;
    static bool hpIsFloat = false, hpMaxIsFloat = false;
    if (oBase == -2) {
        oBase = PropOffset("TransGame.TnHealthBlueprint.BaseHealth");
        oHbSh = PropOffset("TransGame.TnHealthBlueprint.ShieldHealth");
        oRegen = PropOffset("TransGame.TnTransformer.HealthRegenParameters");
        oRegRate = PropOffset("TransGame.TnHealthRegener.TnHealthRegenParameters.RegenRate");
        uintptr_t p = FindObject("Engine.Pawn.health");
        if (!p) p = FindObject("Engine.Pawn.Health");
        oHp = p ? (int)(ReadU32Local(p + 0x30) >> 20) : -1;
        if (p) { char tc[64] = ""; ObjName(ObjClass(p), tc, sizeof tc); hpIsFloat = !strcmp(tc, "FloatProperty"); }
        uintptr_t pm = FindObject("Engine.Pawn.HealthMax");
        oHpMax = pm ? (int)(ReadU32Local(pm + 0x30) >> 20) : -1;
        if (pm) { char tc[64] = ""; ObjName(ObjClass(pm), tc, sizeof tc); hpMaxIsFloat = !strcmp(tc, "FloatProperty"); }
        oShComp = PropOffset("TransGame.TnPlayerPawn._ShieldHealth");
        oCurSh = PropOffset("TransGame.TnShieldHealth.CurrentShieldHealth");
    }
    static uintptr_t s_hb = 0, s_robodef = 0;
    if (uintptr_t hb = CachedObjByName(s_hb, "TR_Health_p.Bruticus_Health_ES")) {
        if (oBase >= 0) wrF(hb + oBase, spec.hpMax);
        if (oHbSh >= 0) wrF(hb + oHbSh, spec.shieldMax);
    }
    if (uintptr_t robodef = CachedObjByName(s_robodef, "TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF")) {
        if (oRegen >= 0 && oRegRate >= 0) wrF(robodef + oRegen + oRegRate, spec.regenRate);
    }

    if (bossPawn && IsLiveObject(bossPawn)) {
        const float prevShMax = (g_boss.scaledHunters > 0)
            ? ComputeBossScaleForHunters(g_boss.scaledHunters).shieldMax
            : 800.0f;
        float curHp = 0.0f, curHpMax = 0.0f, curSh = 0.0f, curShMax = prevShMax;
        ReadBossHealth(bossPawn, curHp, curHpMax, curSh, curShMax);
        const float hpRatio = (curHpMax > 1.0f && curHp > 0.0f) ? std::min(1.0f, curHp / curHpMax) : 1.0f;
        const float newHp = std::max(1.0f, std::min(spec.hpMax, spec.hpMax * hpRatio));
        auto writeNum = [](uintptr_t addr, bool isFlt, float val) {
            if (isFlt) memcpy((void*)addr, &val, 4);
            else { int32_t iv = (int32_t)lroundf(val); memcpy((void*)addr, &iv, 4); }
        };
        if (oHpMax >= 0) writeNum(bossPawn + oHpMax, hpMaxIsFloat, spec.hpMax);
        if (oHp >= 0 && curHp > 0.0f) writeNum(bossPawn + oHp, hpIsFloat, newHp);
        if (oShComp >= 0 && oCurSh >= 0) {
            uintptr_t sc = ReadU32Local(bossPawn + oShComp);
            if (sc && IsLiveObject(sc)) {
                const float shRatio = (prevShMax > 1.0f) ? std::min(1.0f, std::max(0.0f, curSh / prevShMax)) : 1.0f;
                wrF(sc + oCurSh, std::min(spec.shieldMax, spec.shieldMax * shRatio));
            }
        }
        g_boss.scaledPawn = bossPawn;
    }
    g_boss.scaledHunters = effHunters;
    Log("boss: scaled Bruticus for %d hunter(s): HP=%.0f Shield=%.0f Plate=%.0f Regen=%.1f/s (pawn=%08X)",
        effHunters, spec.hpMax, spec.shieldMax, spec.plateMax, spec.regenRate, (unsigned)bossPawn);
}

typedef void(__thiscall* BossTakeDamageFn)(
    void* targetVfs, float damage, void* instigatorVfs,
    const float* hitLocation, const float* momentum,
    void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs);

struct HookedTdSlot {
    uintptr_t fnAddr = 0;
    BossTakeDamageFn orig = nullptr;
};
static HookedTdSlot g_tdSlots[4] = {};
static BossTakeDamageFn g_origBossTakeDamage = nullptr;

static int ClassifyArmorZone(uintptr_t bossPawn, const float* hitLocation)
{
    if (!bossPawn || !hitLocation) return 0;
    if (!isfinite(hitLocation[0]) || !isfinite(hitLocation[1]) || !isfinite(hitLocation[2])) return 0;
    if (hitLocation[0] == 0.0f && hitLocation[1] == 0.0f && hitLocation[2] == 0.0f) return 0;
    float capDist = 1e9f;
    const int capZone = BodyClassifyBossHitZone(bossPawn, hitLocation, capDist);
    if (capZone == -1 || capZone == -2 || (capZone >= 0 && capZone < kArmorPlateCount)) return capZone;
    static int oLoc = -2, oRot = -2;
    if (oLoc == -2) {
        oLoc = PropOffset("Engine.Actor.Location");
        oRot = PropOffset("Engine.Actor.Rotation");
    }
    if (oLoc < 0 || oRot < 0) return 0;
    float bp[3] = {};
    int rot[3] = {};
    if (!ReadMem(bossPawn + oLoc, bp, 12) || !ReadMem(bossPawn + oRot, rot, 12)) return 0;
    const float dx = hitLocation[0] - bp[0];
    const float dy = hitLocation[1] - bp[1];
    const float dz = hitLocation[2] - bp[2];
    const float yaw = (float)rot[1] * kUURotToRad;
    const float localFwd = dx * cosf(yaw) + dy * sinf(yaw);
    const float localRight = -dx * sinf(yaw) + dy * cosf(yaw);
    if (dz >= 135.0f && fabsf(localRight) < 60.0f) return -1;   // unarmored Head / Neck fallback
    if (dz < -40.0f) return (localRight <= 0.0f) ? 5 : 6;        // 5=L.Leg Swindle, 6=R.Leg Brawl
    if (localFwd < -40.0f && dz >= -30.0f) return -2;            // unarmored back of torso
    if (dz >= 20.0f && localRight > 95.0f) return 3;             // 3=R.Shld Blast Off
    if (dz >= 20.0f && localRight < -95.0f) return 4;            // 4=L.Shld Vortex
    if (localRight < -38.0f) return 1;                           // 1=L.Chest Onslaught
    if (localRight > 38.0f) return 2;                            // 2=R.Chest Onslaught
    return 0;                                                    // 0=Center Chest Onslaught
}

static float ApplyArmorPlateDamage(int plateIdx, float rawDmg)
{
    if (rawDmg <= 0.0f) return rawDmg;
    if (plateIdx == -1) {
        const float headDmg = rawDmg * 1.35f;
        static DWORD s_headLogAt = 0;
        DWORD t = GetTickCount();
        if (t - s_headLogAt >= 200u) {
            s_headLogAt = t;
            Log("boss: unarmored HEADSHOT 1.35x CRIT (raw=%.0f -> final=%.0f)", rawDmg, headDmg);
        }
        return headDmg;
    }
    if (plateIdx == -2) {
        static DWORD s_unarmLogAt = 0;
        DWORD t = GetTickCount();
        if (t - s_unarmLogAt >= 200u) {
            s_unarmLogAt = t;
            Log("boss: unarmored limb/back direct HIT (raw=%.0f -> final=%.0f)", rawDmg, rawDmg);
        }
        return rawDmg;
    }
    if (plateIdx < 0 || plateIdx >= kArmorPlateCount) return rawDmg;
    const uint8_t bit = (uint8_t)(1u << plateIdx);
    const bool localBoss = BossModeLocalIsBoss();
    if (g_boss.armorIntactMask & bit) {
        const uint16_t prevStage = (g_boss.armorStageMask >> (2 * plateIdx)) & 3u;
        g_boss.plateHp[plateIdx] -= rawDmg;
        const float finalDmg = rawDmg * 0.25f;
        if (g_boss.plateHp[plateIdx] <= 0.0f) {
            g_boss.plateHp[plateIdx] = 0.0f;
            g_boss.armorIntactMask &= ~bit;
        }
        g_boss.armorStageMask = ComputeArmorStageMask(g_boss.plateHp, g_boss.armorIntactMask, g_boss.curPlateMaxHp);
        const uint16_t newStage = (g_boss.armorStageMask >> (2 * plateIdx)) & 3u;
        if (newStage == 3u) {
            if (localBoss) {
                if (VRIsRunning()) { VRBuzz(0, 0.85f, 0.16f); VRBuzz(1, 0.85f, 0.16f); }
                VRSound(kSndPop);
            }
            Log("boss: armor plate %d (%s) DESTROYED (mask=0x%02X stages=0x%04X)",
                plateIdx, kPlateNames[plateIdx], g_boss.armorIntactMask, g_boss.armorStageMask);
        } else if (newStage > prevStage) {
            if (localBoss) {
                if (VRIsRunning()) { VRBuzz(0, 0.45f, 0.08f); VRBuzz(1, 0.45f, 0.08f); }
                VRSound(kSndPop);
            }
            Log("boss: armor plate %d (%s) stage %u/3 peeled (plateHp=%.0f, stages=0x%04X)",
                plateIdx, kPlateNames[plateIdx], (unsigned)newStage, g_boss.plateHp[plateIdx], g_boss.armorStageMask);
        } else {
            static DWORD s_absLogAt = 0;
            DWORD t = GetTickCount();
            if (t - s_absLogAt >= 200u) {
                s_absLogAt = t;
                Log("boss: armor plate %d (%s) absorbed 75%% (raw=%.0f -> final=%.0f, plateHp=%.0f)",
                    plateIdx, kPlateNames[plateIdx], rawDmg, finalDmg, g_boss.plateHp[plateIdx]);
            }
        }
        return finalDmg;
    }
    if (plateIdx == 0) {
        const float critDmg = rawDmg * 1.25f;
        static DWORD s_critLogAt = 0;
        DWORD t = GetTickCount();
        if (t - s_critLogAt >= 200u) {
            s_critLogAt = t;
            Log("boss: exposed core plate 0 HIT 1.25x CRIT (raw=%.0f -> final=%.0f)", rawDmg, critDmg);
        }
        return critDmg;
    }
    return rawDmg;
}

static void HookBossTakeDamageImpl(
    BossTakeDamageFn orig,
    void* targetVfs,
    float damage, void* instigatorVfs, const float* hitLocation, const float* momentum,
    void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs)
{
    if (!orig) return;

    float finalDmg = damage;
    uintptr_t targetActor = ((uintptr_t)targetVfs >= 0x10000) ? ((uintptr_t)targetVfs - 0x10) : 0;
    if (g_boss.hostActive && g_boss.phase == kBossActive && targetActor &&
        targetActor == g_boss.lastBossPawn && damage > 0.0f && isfinite(damage)) {
        static int oPcPawnTd = -2, oActInstTd = -2;
        static uintptr_t s_ctrlCls = 0, s_pawnCls = 0;
        if (oPcPawnTd == -2) {
            oPcPawnTd = PropOffset("Engine.Controller.Pawn");
            oActInstTd = PropOffset("Engine.Actor.Instigator");
            s_ctrlCls = FindObject("Engine.Controller");
            s_pawnCls = FindObject("Engine.Pawn");
        }
        uintptr_t instObj = ((uintptr_t)instigatorVfs >= 0x10000) ? ((uintptr_t)instigatorVfs - 0x10) : 0;
        uintptr_t causerObj = ((uintptr_t)damageCauserVfs >= 0x10000) ? ((uintptr_t)damageCauserVfs - 0x10) : 0;
        uintptr_t attackerPawn = 0;
        if (instObj && IsLiveObject(instObj)) {
            if (s_ctrlCls && IsA(instObj, s_ctrlCls) && oPcPawnTd >= 0) {
                attackerPawn = ReadU32Local(instObj + oPcPawnTd);
            } else if (!s_pawnCls || IsA(instObj, s_pawnCls)) {
                attackerPawn = instObj;
            }
        }
        if (!attackerPawn && causerObj && IsLiveObject(causerObj) && oActInstTd >= 0) {
            attackerPawn = ReadU32Local(causerObj + oActInstTd);
        }
        if (attackerPawn && !IsLiveObject(attackerPawn)) attackerPawn = 0;

        // Exclude self/fall/environmental damage from armor plate stripping and grab stagger
        const bool isSelfOrEnv = (!attackerPawn || attackerPawn == targetActor);
        if (!isSelfOrEnv) {
            const uint32_t attackerHash = EnginePawnPlayerNameHash(attackerPawn);
            const bool isGrabbedVictim = (g_boss.grabVictimHash != 0) &&
                ((g_boss.heldHunterPawn && attackerPawn == g_boss.heldHunterPawn) ||
                 (attackerHash != 0 && attackerHash == g_boss.grabVictimHash));
            if (isGrabbedVictim) {
                finalDmg = 0.0f;
                static DWORD s_lastGrabShotLog = 0;
                DWORD nowLog = GetTickCount();
                if (nowLog - s_lastGrabShotLog >= 1000u) {
                    s_lastGrabShotLog = nowLog;
                    Log("boss: suppressed grabbed victim damage (raw=%.1f, hash=%08X)", damage, attackerHash);
                }
            } else {
                int plateIdx = ClassifyArmorZone(targetActor, hitLocation);
                finalDmg = ApplyArmorPlateDamage(plateIdx, damage);
                if (g_boss.grabVictimHash != 0 && finalDmg > 0.0f) {
                    g_boss.grabStaggerDmg += finalDmg;
                    if (g_boss.grabStaggerDmg >= 220.0f) {
                        Log("boss: VR grab broken by teammate %.0f post-armor stagger damage!", g_boss.grabStaggerDmg);
                        g_boss.grabVictimHash = 0;
                        g_boss.grabStaggerDmg = 0.0f;
                        g_boss.grabHoldSec = 0.0f;
                        g_boss.cdGrab = 5.0f;
                        g_boss.forceReleaseGrab = true;
                        if (g_boss.heldHunterPawn) {
                            BossModeUpdateHeldHunter(g_boss.grabPos, nullptr, false);
                        }
                    }
                }
            }
        }
    }
    orig(targetVfs, finalDmg, instigatorVfs, hitLocation, momentum, damageTypeClassVfs, traceHitInfo, damageCauserVfs);
}

template <int Slot>
static void __fastcall HookBossTakeDamageSlot(
    void* targetVfs, void* /*edx*/,
    float damage, void* instigatorVfs, const float* hitLocation, const float* momentum,
    void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs)
{
    HookBossTakeDamageImpl(g_tdSlots[Slot].orig, targetVfs, damage, instigatorVfs, hitLocation, momentum,
                           damageTypeClassVfs, traceHitInfo, damageCauserVfs);
}

static void* const kTdDetours[4] = {
    (void*)&HookBossTakeDamageSlot<0>,
    (void*)&HookBossTakeDamageSlot<1>,
    (void*)&HookBossTakeDamageSlot<2>,
    (void*)&HookBossTakeDamageSlot<3>
};

static void EnsureBossTakeDamageHook(uintptr_t bossPawn)
{
    if (!bossPawn || !IsLiveObject(bossPawn)) return;
    uintptr_t imgLo = 0, imgHi = 0;
    if (!GetTfocImageRange(imgLo, imgHi)) return;
    uintptr_t vt = ReadU32Local(bossPawn + 0x10);
    if (vt < imgLo || vt >= imgHi) return;
    uintptr_t fnAddr = ReadU32Local(vt + 0x14C);
    if (fnAddr < imgLo || fnAddr >= imgHi) return;
    for (int i = 0; i < 4; ++i) {
        if (fnAddr == (uintptr_t)kTdDetours[i] || g_tdSlots[i].fnAddr == fnAddr) return;
    }
    for (int i = 0; i < 4; ++i) {
        if (g_tdSlots[i].fnAddr == 0) {
            BossTakeDamageFn orig = nullptr;
            if (MH_CreateHook((LPVOID)fnAddr, kTdDetours[i], (LPVOID*)&orig) == MH_OK &&
                MH_EnableHook((LPVOID)fnAddr) == MH_OK) {
                g_tdSlots[i].fnAddr = fnAddr;
                g_tdSlots[i].orig = orig;
                g_origBossTakeDamage = orig;
                Log("boss: hooked AActor::TakeDamage slot[%d] vtable+0x14C at +0x%X (vt=%08X)",
                    i, (unsigned)(fnAddr - imgLo), (unsigned)vt);
            } else {
                Log("boss: FAILED to hook TakeDamage at +0x%X", (unsigned)(fnAddr - imgLo));
            }
            return;
        }
    }
}

static void UpdateAutoUnstuck(uintptr_t bossPawn, uintptr_t wi, float dt, bool wantMove, bool forceNow = false)
{
    if (!bossPawn || !IsLiveObject(bossPawn)) return;
    static int oLoc = -2;
    if (oLoc == -2) oLoc = PropOffset("Engine.Actor.Location");
    if (oLoc < 0) return;

    g_boss.cdUnstuck = std::max(0.0f, g_boss.cdUnstuck - dt);
    float cur[3] = {};
    if (!ReadMem(bossPawn + oLoc, cur, 12)) return;

    if (!forceNow) {
        if (!wantMove || g_boss.cdUnstuck > 0.0f) {
            g_boss.stuckAccumSec = 0.0f;
            memcpy(g_boss.unstuckRefPos, cur, 12);
            return;
        }
        float dxy = hypotf(cur[0] - g_boss.unstuckRefPos[0], cur[1] - g_boss.unstuckRefPos[1]);
        if (dxy >= 20.0f) {
            memcpy(g_boss.unstuckRefPos, cur, 12);
            g_boss.stuckAccumSec = 0.0f;
            return;
        }
        g_boss.stuckAccumSec += dt;
        if (g_boss.stuckAccumSec < 2.5f) return;
    }

    g_boss.stuckAccumSec = 0.0f;
    g_boss.cdUnstuck = 8.0f;

    uintptr_t imgLo = 0, imgHi = 0;
    if (!GetTfocImageRange(imgLo, imgHi)) return;
    const float colR = 120.0f, colH = 200.0f;
    const float extent[3] = { colR, colR, colH };
    static const float kRadii[2] = { 160.0f, 260.0f };
    for (float rad : kRadii) {
        for (int a = 0; a < 8; ++a) {
            float ang = (float)a * (kPi * 0.25f);
            float cand[3] = { cur[0] + cosf(ang) * rad, cur[1] + sinf(ang) * rad, cur[2] + 32.0f };
            float hp[3] = {}, hn[3] = {}, ht = 1.0f;
            if (WorldWallSweep(bossPawn, cur, cand, colR * 0.85f, hp, hn, &ht) && ht < 0.90f) continue;
            float testLoc[3] = { cand[0], cand[1], cand[2] };
            if (!SehFindSpot(imgLo, imgHi, extent, testLoc)) continue;
            if (hypotf(testLoc[0] - cand[0], testLoc[1] - cand[1]) > 48.0f) continue;
            if (ActorMoveChecked(bossPawn, testLoc) || ActorMoveTo(bossPawn, testLoc)) {
                memcpy(g_boss.unstuckRefPos, testLoc, 12);
                Log("boss: auto-unstuck nudged Bruticus r=%.0f ang=%d -> (%.0f,%.0f,%.0f)",
                    rad, a * 45, testLoc[0], testLoc[1], testLoc[2]);
                return;
            }
        }
    }

    float fb[3] = {};
    if (wi && FindOpenBossSpawnSpot(bossPawn, wi, 260.0f, 620.0f, fb, false)) {
        if (ActorMoveChecked(bossPawn, fb) || ActorMoveTo(bossPawn, fb)) {
            memcpy(g_boss.unstuckRefPos, fb, 12);
            Log("boss: auto-unstuck fallback to open spawn -> (%.0f,%.0f,%.0f)", fb[0], fb[1], fb[2]);
            return;
        }
    }
    Log("boss: auto-unstuck found no clear destination from (%.0f,%.0f,%.0f)", cur[0], cur[1], cur[2]);
}

}  // namespace

void BossModeInstallClientHooks()
{
    EnsureValidateBlueprintsHook();
}

void BossModeSetHostActive(bool active, int durationSec)
{
    // Preserve old world pointers when updating settings during active host (avoid spurious round-2 spawn on outgoing world)
    const bool preserveWorld = active && g_boss.hostActive && g_boss.lastWi != 0;
    const uintptr_t prevGame = g_boss.lastGame, prevGri = g_boss.lastGri,
                    prevWi = g_boss.lastWi, prevPc = g_boss.lastLocalPc;
    char prevGameNm[64] = {}, prevPcNm[64] = {};
    if (preserveWorld) {
        snprintf(prevGameNm, sizeof(prevGameNm), "%s", g_boss.lastGameName);
        snprintf(prevPcNm, sizeof(prevPcNm), "%s", g_boss.lastPcName);
    }
    g_boss = BossState{};
    g_boss.hostActive = active;
    g_boss.phase = preserveWorld ? kBossOff : (active ? kBossWaiting : kBossOff);
    if (preserveWorld) {
        g_boss.lastGame = prevGame;
        g_boss.lastGri = prevGri;
        g_boss.lastWi = prevWi;
        g_boss.lastLocalPc = prevPc;
        snprintf(g_boss.lastGameName, sizeof(g_boss.lastGameName), "%s", prevGameNm);
        snprintf(g_boss.lastPcName, sizeof(g_boss.lastPcName), "%s", prevPcNm);
    }
    g_boss.durationSec = (durationSec > 30 && durationSec <= 14400) ? durationSec : 360;
    Log("boss: host mode %s (duration=%d s)", active ? "ENABLED" : "DISABLED", g_boss.durationSec);
    if (!active) {
        g_servedBossHashes.clear();
        g_prevRoundPlayerHashes.clear();
        g_lastRoundBossHash = 0;
        g_roundCount = 0;
        NetClearBossState();
        NetClearClientBossGrab();
    }
}

bool BossModeIsActiveHost()
{
    return g_boss.hostActive;
}

static void DumpBruticusVisibilityDiag()
{
    uintptr_t pc = CameraPlayerController();
    uintptr_t fp = CameraFirstPersonPawn();
    uintptr_t pawn = fp ? fp : g_boss.lastBossPawn;
    int oCam = PropOffset("Engine.PlayerController.PlayerCamera");
    int oLoc = PropOffset("Engine.Actor.Location");
    int oFade = PropOffset("TransGame.TnCamera.PawnFadeStartDistance");
    int oRPad = PropOffset("TransGame.TnCamera.PawnCylinderRadiusPadding");
    int oHPad = PropOffset("TransGame.TnCamera.PawnCylinderHeightPadding");
    int oSemiOp = PropOffset("Engine.PrimitiveComponent.SemiTransparentRenderingOpacity");
    int oHidG = -1, oOwnNoSee = -1, oOnlyOwn = -1, oActHid = -1, oDbgDis = -1;
    uint32_t mHidG = 0, mOwnNoSee = 0, mOnlyOwn = 0, mActHid = 0, mDbgDis = 0;
    oHidG = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mHidG);
    oOwnNoSee = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &mOwnNoSee);
    oOnlyOwn = PropOffset("Engine.PrimitiveComponent.bOnlyOwnerSee", &mOnlyOwn);
    oActHid = PropOffset("Engine.Actor.bHidden", &mActHid);
    oDbgDis = PropOffset("TransGame.TnDebugManager.DisablePawnTransparency", &mDbgDis);
    int oRf = PropOffset("TransGame.TnPawn._RobotForm");
    int oMesh = PropOffset("Engine.Pawn.Mesh");
    int oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
    int oFormAtt = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
    int oCharMats = PropOffset("TransGame.TnPawn._CharacterMaterials");
    int oActOv = PropOffset("TransGame.TnCharacterMaterialManager.ActiveOverrides");
    int oPri = PropOffset("Engine.Pawn.PlayerReplicationInfo");
    int oRepData = PropOffset("TransGame.TnPlayerReplicationInfo.ReplicatedCharacterData");
    int oRepCd = PropOffset("TransGame.TnPlayerReplicationInfo.CharacterDataReplication.CD");
    int oEnOp = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.bEnableOpacity", nullptr);
    uint32_t mEnOp = 0; oEnOp = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.bEnableOpacity", &mEnOp);
    int oOp = PropOffset("TransGame.TnCharacterDataHelpers.CharacterDataReplicated.Opacity");

    float camLoc[3] = {}, pawnLoc[3] = {};
    uintptr_t cam = (pc && oCam >= 0) ? ReadU32Local(pc + oCam) : 0;
    if (cam && oLoc >= 0) ReadMem(cam + oLoc, camLoc, 12);
    if (pawn && oLoc >= 0) ReadMem(pawn + oLoc, pawnLoc, 12);
    float dist2D = sqrtf((camLoc[0] - pawnLoc[0]) * (camLoc[0] - pawnLoc[0]) + (camLoc[1] - pawnLoc[1]) * (camLoc[1] - pawnLoc[1]));
    float dist3D = sqrtf(dist2D * dist2D + (camLoc[2] - pawnLoc[2]) * (camLoc[2] - pawnLoc[2]));
    float fadeDist = (cam && oFade >= 0) ? ReadF32Local(cam + oFade, -1.0f) : -1.0f;
    float rPad = (cam && oRPad >= 0) ? ReadF32Local(cam + oRPad, -1.0f) : -1.0f;
    float hPad = (cam && oHPad >= 0) ? ReadF32Local(cam + oHPad, -1.0f) : -1.0f;
    Log("boss-vis: pawn=%08X fp=%08X cam=%08X cam=(%.1f,%.1f,%.1f) pawn=(%.1f,%.1f,%.1f) d2D=%.1f d3D=%.1f | fadeDist=%.1f rPad=%.1f hPad=%.1f",
        (unsigned)pawn, (unsigned)fp, (unsigned)cam, camLoc[0], camLoc[1], camLoc[2], pawnLoc[0], pawnLoc[1], pawnLoc[2],
        dist2D, dist3D, fadeDist, rPad, hPad);

    if (pawn && IsLiveObject(pawn)) {
        uint32_t ph = (oActHid >= 0) ? ((ReadU32Local(pawn + oActHid) & mActHid) != 0) : 0;
        uintptr_t cm = (oCharMats >= 0) ? ReadU32Local(pawn + oCharMats) : 0;
        uint32_t actOv = (cm && IsLiveObject(cm) && oActOv >= 0) ? ReadU32Local(cm + oActOv + 4) : 0;
        uintptr_t pri = (oPri >= 0) ? ReadU32Local(pawn + oPri) : 0;
        int enOp = -1; float opVal = -1.0f;
        if (pri && IsLiveObject(pri) && oRepData >= 0 && oRepCd >= 0) {
            uintptr_t cd = pri + oRepData + oRepCd;
            if (oEnOp >= 0 && mEnOp) enOp = (ReadU32Local(cd + oEnOp) & mEnOp) ? 1 : 0;
            if (oOp >= 0) opVal = ReadF32Local(cd + oOp, -1.0f);
        }
        Log("boss-vis: pawn.bHid=%u charMats=%08X activeOverrides=%u pri=%08X bEnableOpacity=%d opacity=%.3f",
            ph, (unsigned)cm, actOv, (unsigned)pri, enOp, opVal);

        auto logPrim = [&](const char* tag, uintptr_t c) {
            if (!c || !IsLiveObject(c)) return;
            uint32_t hg = (oHidG >= 0 && mHidG) ? ((ReadU32Local(c + oHidG) & mHidG) != 0) : 0;
            uint32_t ons = (oOwnNoSee >= 0 && mOwnNoSee) ? ((ReadU32Local(c + oOwnNoSee) & mOwnNoSee) != 0) : 0;
            uint32_t oos = (oOnlyOwn >= 0 && mOnlyOwn) ? ((ReadU32Local(c + oOnlyOwn) & mOnlyOwn) != 0) : 0;
            float so = (oSemiOp >= 0) ? ReadF32Local(c + oSemiOp, -1.0f) : -1.0f;
            Log("boss-vis:   comp[%s] %08X hg=%u ons=%u oos=%u semiOp=%.3f", tag, (unsigned)c, hg, ons, oos, so);
        };
        if (oMesh >= 0) logPrim("pawnMesh", ReadU32Local(pawn + oMesh));
        uintptr_t rf = (oRf >= 0) ? ReadU32Local(pawn + oRf) : 0;
        if (rf && IsLiveObject(rf)) {
            uint32_t rfh = (oActHid >= 0 && mActHid) ? ((ReadU32Local(rf + oActHid) & mActHid) != 0) : 0;
            Log("boss-vis:   robotForm=%08X bHidden=%u", (unsigned)rf, rfh);
            if (oFormMesh >= 0) logPrim("rfMesh", ReadU32Local(rf + oFormMesh));
            if (oFormAtt >= 0) {
                TArrRaw att = {};
                if (ReadMem(rf + oFormAtt, &att, sizeof att) && att.data >= 0x10000 && att.num <= 32) {
                    for (uint32_t i = 0; i < att.num; ++i) logPrim("att", ReadU32Local(att.data + i * 4));
                }
            }
        }
    }
    static uintptr_t s_dbgCls = 0;
    uintptr_t dbgCls = CachedClassByName(s_dbgCls, "TransGame.TnDebugManager");
    int oActWi = PropOffset("Engine.Actor.WorldInfo");
    int oWiDbg = PropOffset("Engine.WorldInfo.DebugManager");
    if (oWiDbg < 0) oWiDbg = PropOffset("TransGame.TnWorldInfo.DebugManager");
    if (oWiDbg < 0) {
        uintptr_t lo = 0, hi = 0;
        if (GetTfocImageRange(lo, hi)) oWiDbg = 0x588;
    }
    uintptr_t wiAct = (pc && IsLiveObject(pc)) ? pc : (pawn && IsLiveObject(pawn) ? pawn : 0);
    uintptr_t wi = (wiAct && oActWi >= 0) ? ReadU32Local(wiAct + oActWi) : 0;
    uintptr_t wiDbg = (wi && IsLiveObject(wi) && oWiDbg >= 0) ? ReadU32Local(wi + oWiDbg) : 0;
    if (wi) {
        char dnm[64] = "-";
        if (wiDbg && IsLiveObject(wiDbg)) ObjName(wiDbg, dnm, sizeof dnm);
        int wdis = (wiDbg && IsLiveObject(wiDbg) && oDbgDis >= 0 && mDbgDis) ? ((ReadU32Local(wiDbg + oDbgDis) & mDbgDis) != 0) : -1;
        Log("boss-vis: WorldInfo=%08X wiDebugMgr=%08X (%s) DisablePawnTransparency=%d", (unsigned)wi, (unsigned)wiDbg, dnm, wdis);
    }
    for (uint32_t i = 0, n = ObjCount(); dbgCls && i < n; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsLiveObject(o) || ObjClass(o) != dbgCls) continue;
        char nm[64] = {};
        ObjName(o, nm, sizeof nm);
        int dis = (oDbgDis >= 0 && mDbgDis) ? ((ReadU32Local(o + oDbgDis) & mDbgDis) != 0) : -1;
        Log("boss-vis: TnDebugManager %08X (%s) DisablePawnTransparency=%d", (unsigned)o, nm, dis);
    }
}

static void SyncDroppedArmorChunks(uintptr_t bossPawn, uint8_t roundCount, uint16_t curStages);

void BossModeDebugCommand(const char* sub)
{
    if (!sub || !*sub) sub = "status";
    while (*sub == ' ') ++sub;
    if (!_stricmp(sub, "vis")) {
        DumpBruticusVisibilityDiag();
        return;
    }
    if (!_stricmp(sub, "testfx")) {
        uintptr_t p = CameraFirstPersonPawn();
        if (!p) p = CameraPlayerPawn();
        if (!p || !IsLiveObject(p)) { Log("boss: testfx: no local pawn"); return; }
        int oLoc = PropOffset("Engine.Actor.Location");
        int oRot = PropOffset("Engine.Actor.Rotation");
        float pl[3] = {}; int pr[3] = {};
        if (oLoc >= 0) ReadMem(p + oLoc, pl, 12);
        if (oRot >= 0) ReadMem(p + oRot, pr, 12);
        float yaw = (float)(pr[1] & 0xFFFF) * kUURotToRad;
        float fx = cosf(yaw), fy = sinf(yaw);
        float pos[3] = { pl[0] + fx * 350.0f, pl[1] + fy * 350.0f, pl[2] + 60.0f };
        uintptr_t flamePs = EngineFindParticleSystem("FlamethrowerTorch_FX");
        uintptr_t shieldPs = EngineFindParticleSystem("Heliblade_Shield_FX");
        uintptr_t psc1 = 0, psc2 = 0;
        uintptr_t e1 = flamePs ? EngineSpawnNativeEmitter(p, flamePs, pos, pr, true, psc1) : 0;
        float pos2[3] = { pl[0] + fx * 350.0f - fy * 160.0f, pl[1] + fy * 350.0f + fx * 160.0f, pl[2] + 60.0f };
        uintptr_t e2 = shieldPs ? EngineSpawnNativeEmitter(p, shieldPs, pos2, pr, true, psc2) : 0;
        int oAct = PropOffset("Engine.ParticleSystemComponent.bIsActive");
        uint32_t act1 = (psc1 && oAct >= 0) ? ReadU32Local(psc1 + oAct) : 0;
        uint32_t act2 = (psc2 && oAct >= 0) ? ReadU32Local(psc2 + oAct) : 0;
        Log("boss: testfx flamePs=%08X e1=%08X psc1=%08X act1=%08X | shieldPs=%08X e2=%08X psc2=%08X act2=%08X",
            (unsigned)flamePs, (unsigned)e1, (unsigned)psc1, act1,
            (unsigned)shieldPs, (unsigned)e2, (unsigned)psc2, act2);
        return;
    }
    if (!_stricmp(sub, "testplate")) {
        uintptr_t bp = g_boss.lastBossPawn ? g_boss.lastBossPawn : CameraFirstPersonPawn();
        if (!bp) bp = CameraPlayerPawn();
        if (!bp || !IsLiveObject(bp)) { Log("boss: testplate: no boss pawn"); return; }
        ApplyArmorPlateDamage(0, 100.0f);
        SyncDroppedArmorChunks(bp, g_roundCount ? g_roundCount : 1, g_boss.armorStageMask);
        Log("boss: testplate damaged plate 0 (hp=%.0f/%.0f stageMask=%04X spawnedMask=%08X)",
            g_boss.plateHp[0], g_boss.curPlateMaxHp, (unsigned)g_boss.armorStageMask, g_boss.spawnedChunkMask);
        return;
    }
    if (!_strnicmp(sub, "bringhunters", 12)) {
        float dist = 650.0f;
        if (sub[12] == ' ') sscanf_s(sub + 13, "%f", &dist);
        if (!isfinite(dist) || dist < 120.0f) dist = 650.0f;
        if (dist > 3000.0f) dist = 3000.0f;
        uintptr_t pc = CameraPlayerController();
        if (!pc || !IsLiveObject(pc) || EngineIsNetworkClient(pc)) {
            Log("boss: bringhunters requires host");
            return;
        }
        int oWi = PropOffset("Engine.Actor.WorldInfo");
        int oCL = PropOffset("Engine.WorldInfo.ControllerList");
        int oNC = PropOffset("Engine.Controller.NextController");
        int oPP = PropOffset("Engine.Controller.Pawn");
        int oLoc = PropOffset("Engine.Actor.Location");
        int oRot = PropOffset("Engine.Actor.Rotation");
        static uintptr_t s_pcCls = 0;
        uintptr_t pcCls = CachedClassByName(s_pcCls, "Engine.PlayerController");
        uintptr_t bossPawn = g_boss.lastBossPawn ? g_boss.lastBossPawn : (oPP >= 0 ? ReadU32Local(pc + oPP) : 0);
        if (!bossPawn || !IsLiveObject(bossPawn) || oWi < 0 || oCL < 0 || oNC < 0 || oPP < 0 || oLoc < 0) return;
        float bp[3] = {};
        int brot[3] = {};
        if (!ReadMem(bossPawn + oLoc, bp, 12)) return;
        if (oRot >= 0) ReadMem(bossPawn + oRot, brot, 12);
        const float yawRad = (float)(brot[1] & 0xFFFF) * (6.28318530718f / 65536.0f);
        const float fx = cosf(yawRad), fy = sinf(yawRad);
        uintptr_t wi = ReadU32Local(pc + oWi);
        int moved = 0, guard = 0;
        for (uintptr_t c = (wi && IsLiveObject(wi)) ? ReadU32Local(wi + oCL) : 0; c && guard < 64; c = ReadU32Local(c + oNC), ++guard) {
            if (!IsLiveObject(c) || c == g_boss.bossPC || c == pc) continue;
            if (pcCls && !IsA(c, pcCls)) continue;
            uintptr_t hp = ReadU32Local(c + oPP);
            if (!hp || !IsLiveObject(hp) || hp == bossPawn) continue;
            float dst[3] = { bp[0] + fx * dist, bp[1] + fy * dist, bp[2] - 200.0f };
            bool ok = ActorMoveChecked(hp, dst);
            if (!ok) ok = ActorMoveTo(hp, dst);
            Log("boss: bringhunters moved %08X -> (%.0f %.0f %.0f) ok=%d", (unsigned)hp, dst[0], dst[1], dst[2], ok ? 1 : 0);
            ++moved;
        }
        if (!moved) Log("boss: bringhunters found 0 hunter pawns");
        return;
    }
    if (!_stricmp(sub, "killtest")) {
        g_boss.dbgForceKill = true;
        Log("boss: killtest armed");
        return;
    }
    if (!_stricmp(sub, "timeout")) {
        g_boss.dbgForceTimeout = true;
        Log("boss: timeout armed");
        return;
    }
    if (!_stricmp(sub, "unstuck")) {
        g_boss.dbgForceUnstuck = true;
        Log("boss: unstuck test armed");
        return;
    }
    if (!_strnicmp(sub, "plates ", 7)) {
        unsigned m = kArmorFullMask;
        if (sscanf_s(sub + 7, "%x", &m) == 1) {
            g_boss.armorIntactMask = (uint8_t)(m & kArmorFullMask);
            for (int i = 0; i < kArmorPlateCount; ++i) {
                g_boss.plateHp[i] = (g_boss.armorIntactMask & (1u << i)) ? kPlateMaxHp : 0.0f;
            }
            g_boss.armorStageMask = ComputeArmorStageMask(g_boss.plateHp, g_boss.armorIntactMask);
            if ((g_boss.armorIntactMask & kArmorFullMask) == kArmorFullMask) {
                BodyClearArmorChunks(true);
                g_boss.spawnedChunkMask = 0;
            }
            Log("boss: armor mask -> 0x%02X (stages=0x%04X)", g_boss.armorIntactMask, g_boss.armorStageMask);
        }
        return;
    }
    if (!_strnicmp(sub, "platehit ", 9)) {
        int idx = 0;
        float dmg = 130.0f;
        sscanf_s(sub + 9, "%d %f", &idx, &dmg);
        if (idx < 0 || idx >= kArmorPlateCount) idx = 0;
        if (dmg <= 0.0f) dmg = 130.0f;
        if (g_boss.hostActive && g_boss.lastBossPawn && IsLiveObject(g_boss.lastBossPawn)) {
            EnsureBossTakeDamageHook(g_boss.lastBossPawn);
            int oLoc = PropOffset("Engine.Actor.Location"), oRot = PropOffset("Engine.Actor.Rotation");
            float bp[3] = {}; int rot[3] = {};
            if (oLoc >= 0 && oRot >= 0 && ReadMem(g_boss.lastBossPawn + oLoc, bp, 12) &&
                ReadMem(g_boss.lastBossPawn + oRot, rot, 12)) {
                static const float kROff[kArmorPlateCount] = { 0.0f, -60.0f, 60.0f, 140.0f, -140.0f, -50.0f, 50.0f };
                static const float kZOff[kArmorPlateCount] = { 35.0f, 35.0f, 35.0f, 60.0f, 60.0f, -120.0f, -120.0f };
                const float yaw = (float)rot[1] * kUURotToRad;
                const float rOff = kROff[idx];
                const float zOff = kZOff[idx];
                float hitPos[3] = { bp[0] - sinf(yaw) * rOff, bp[1] + cosf(yaw) * rOff, bp[2] + zOff };
                float mom[3] = {};
                static uintptr_t s_dtBullet = 0, s_dtDmg = 0;
                uintptr_t dt = CachedClassByName(s_dtBullet, "TransGame.TnDamageTypeBullet");
                if (!dt) dt = CachedClassByName(s_dtDmg, "Engine.DamageType");
                EngineTakeDamage(g_boss.lastBossPawn, g_boss.bossPC, g_boss.lastBossPawn, 0, hitPos, mom, dmg, dt);
                return;
            }
        }
        float fin = ApplyArmorPlateDamage(idx, dmg);
        Log("boss: simulated platehit idx=%d raw=%.0f -> final=%.0f (mask=0x%02X stages=0x%04X)",
            idx, dmg, fin, g_boss.armorIntactMask, g_boss.armorStageMask);
        return;
    }
    if (!_strnicmp(sub, "grabtest ", 9)) {
        uint32_t vh = 0;
        float gx = 0.0f, gy = 0.0f, gz = 0.0f;
        if (sscanf_s(sub + 9, "%x %f %f %f", &vh, &gx, &gy, &gz) >= 1) {
            if (!vh) vh = LocalPlayerNameHash();
            g_boss.dbgGrabOverride = true;
            g_boss.dbgGrabHash = vh;
            g_boss.dbgGrabPos[0] = gx; g_boss.dbgGrabPos[1] = gy; g_boss.dbgGrabPos[2] = gz;
            Log("boss: grabtest armed hash=%08X pos=(%.1f,%.1f,%.1f)", vh, gx, gy, gz);
        }
        return;
    }
    if (!_stricmp(sub, "grabclear")) {
        g_boss.dbgGrabOverride = false;
        g_boss.dbgGrabHash = 0;
        g_boss.grabVictimHash = 0;
        g_boss.heldHunterPawn = 0;
        Log("boss: grabtest cleared");
        return;
    }
    if (!_stricmp(sub, "diag")) {
        auto readFStrAscii = [](uintptr_t base, int off, char* out, int cap) {
            if (!out || cap <= 0) return;
            out[0] = 0;
            if (!base || off < 0) { snprintf(out, cap, "-"); return; }
            FStrRaw fs = {};
            if (!ReadMem(base + off, &fs, sizeof(fs)) || !fs.data || fs.num <= 0 || fs.num > 256) {
                snprintf(out, cap, "\"\"");
                return;
            }
            wchar_t wbuf[128] = {};
            int take = std::min((int)fs.num, 127);
            if (!ReadMem((uintptr_t)fs.data, wbuf, (size_t)take * 2)) { snprintf(out, cap, "?"); return; }
            int o = 0;
            for (int i = 0; i < take && wbuf[i] && o < cap - 1; ++i) {
                wchar_t c = wbuf[i];
                out[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
            }
            out[o] = 0;
        };
        auto readBool = [](uintptr_t obj, int off, uint32_t mask) -> int {
            if (!obj || off < 0 || !mask) return -1;
            uint32_t v = 0;
            if (!ReadMem(obj + off, &v, 4)) return -1;
            return (v & mask) ? 1 : 0;
        };
        auto readU8Prop = [](uintptr_t obj, int off) -> int {
            if (!obj || off < 0) return -1;
            uint8_t v = 0;
            if (!ReadMem(obj + off, &v, 1)) return -1;
            return (int)v;
        };
        auto readI32Prop = [](uintptr_t obj, int off) -> int {
            if (!obj || off < 0) return -1;
            int32_t v = 0;
            if (!ReadMem(obj + off, &v, 4)) return -1;
            return (int)v;
        };

        uintptr_t pc = CameraPlayerController();
        bool livePc = pc && IsLiveObject(pc);
        int nm = livePc ? EngineWorldNetMode(pc) : -1;
        int role = livePc ? EngineActorRole(pc) : -1;
        int isCli = livePc ? (EngineIsNetworkClient(pc) ? 1 : 0) : -1;

        int oWi = PropOffset("Engine.Actor.WorldInfo");
        uintptr_t wi = (livePc && oWi >= 0) ? ReadU32Local(pc + oWi) : 0;
        bool liveWi = wi && IsLiveObject(wi);
        char lvlName[96] = "-";
        if (liveWi) {
            uintptr_t wo = OutermostPkg(wi);
            if (wo && IsLiveObject(wo)) ObjName(wo, lvlName, sizeof(lvlName));
        }

        int oNextUrl = PropOffset("Engine.WorldInfo.NextURL");
        int oNextCd = PropOffset("Engine.WorldInfo.NextSwitchCountdown");
        int oPauser = PropOffset("Engine.WorldInfo.Pauser");
        int oTimeDil = PropOffset("Engine.WorldInfo.TimeDilation");
        int oGame = PropOffset("Engine.WorldInfo.Game");
        int oGri = PropOffset("Engine.WorldInfo.GRI");

        char nextUrl[96] = "-";
        readFStrAscii(liveWi ? wi : 0, oNextUrl, nextUrl, sizeof(nextUrl));
        float nextCd = (liveWi && oNextCd >= 0) ? ReadF32Local(wi + oNextCd, -1.0f) : -1.0f;
        uintptr_t pauser = (liveWi && oPauser >= 0) ? ReadU32Local(wi + oPauser) : 0;
        float timeDil = (liveWi && oTimeDil >= 0) ? ReadF32Local(wi + oTimeDil, -1.0f) : -1.0f;

        uintptr_t game = (liveWi && oGame >= 0) ? ReadU32Local(wi + oGame) : 0;
        bool liveGame = game && IsLiveObject(game);
        char gameClsName[96] = "-";
        if (liveGame && ObjClass(game)) ObjName(ObjClass(game), gameClsName, sizeof(gameClsName));
        static uintptr_t s_vsCls = 0;
        uintptr_t clsCls = BossCachedClassCls();
        uintptr_t vsCls = CachedClassByName(s_vsCls, "TransContent.TnVersusGame", clsCls);
        bool vsClsLive = vsCls && IsLiveObject(vsCls);
        int isVs = (liveGame && vsClsLive) ? (IsA(game, vsCls) ? 1 : 0) : -1;

        uintptr_t gri = (liveWi && oGri >= 0) ? ReadU32Local(wi + oGri) : 0;
        bool liveGri = gri && IsLiveObject(gri);
        char griClsName[96] = "-", griGameClsName[96] = "-";
        if (liveGri && ObjClass(gri)) ObjName(ObjClass(gri), griClsName, sizeof(griClsName));
        int oGriGameCls = PropOffset("Engine.GameReplicationInfo.GameClass");
        uintptr_t griGameCls = (liveGri && oGriGameCls >= 0) ? ReadU32Local(gri + oGriGameCls) : 0;
        if (griGameCls && IsLiveObject(griGameCls)) ObjName(griGameCls, griGameClsName, sizeof(griGameClsName));

        int oCurCd = PropOffset("TransGame.TnGameReplicationInfo.CurrentCountdown");
        int oRemTime = PropOffset("Engine.GameReplicationInfo.RemainingTime");
        uint32_t mBegun = 0, mOver = 0, mStopCd = 0;
        int oBegun = PropOffset("Engine.GameReplicationInfo.bMatchHasBegun", &mBegun);
        int oOver = PropOffset("Engine.GameReplicationInfo.bMatchIsOver", &mOver);
        int oStopCd = PropOffset("Engine.GameReplicationInfo.bStopCountDown", &mStopCd);

        Log("mpdiag: gate host=%d phase=%u inTravel=%d pc=%08X(live=%d nm=%d role=%d cli=%d) wi=%08X(live=%d lvl=%s nextUrl=\"%s\" nextCd=%.2f pauser=%08X timeDil=%.2f)",
            g_boss.hostActive ? 1 : 0, (unsigned)g_boss.phase, EngineInServerTravel() ? 1 : 0,
            (unsigned)pc, livePc ? 1 : 0, nm, role, isCli,
            (unsigned)wi, liveWi ? 1 : 0, lvlName, nextUrl, nextCd, (unsigned)pauser, timeDil);
        Log("mpdiag: world game=%08X(live=%d cls=%s vsClsLive=%d isVs=%d brutLoaded=%d) gri=%08X(live=%d cls=%s gameCls=%s curCd=%d rem=%d begun=%d over=%d stopCd=%d)",
            (unsigned)game, liveGame ? 1 : 0, gameClsName, vsClsLive ? 1 : 0, isVs, EngineBruticusLoaded() ? 1 : 0,
            (unsigned)gri, liveGri ? 1 : 0, griClsName, griGameClsName,
            readI32Prop(liveGri ? gri : 0, oCurCd),
            readI32Prop(liveGri ? gri : 0, oRemTime),
            readBool(liveGri ? gri : 0, oBegun, mBegun),
            readBool(liveGri ? gri : 0, oOver, mOver),
            readBool(liveGri ? gri : 0, oStopCd, mStopCd));

        int oIgnMove = PropOffset("Engine.PlayerController.bIgnoreMoveInput");
        if (oIgnMove < 0) oIgnMove = PropOffset("Engine.Controller.bIgnoreMoveInput");
        int oIgnLook = PropOffset("Engine.PlayerController.bIgnoreLookInput");
        if (oIgnLook < 0) oIgnLook = PropOffset("Engine.Controller.bIgnoreLookInput");
        uint32_t mCine = 0, mFroz = 0;
        int oCine = PropOffset("Engine.PlayerController.bCinematicMode", &mCine);
        int oFroz = PropOffset("Engine.PlayerController.bFrozen", &mFroz);
        if (oFroz < 0) oFroz = PropOffset("Engine.Controller.bFrozen", &mFroz);
        int oPlIn = PropOffset("Engine.PlayerController.PlayerInput");
        uintptr_t plIn = (livePc && oPlIn >= 0) ? ReadU32Local(pc + oPlIn) : 0;
        bool livePlIn = plIn && IsLiveObject(plIn);
        int oAFwd = PropOffset("Engine.PlayerInput.aForward");
        int oAStr = PropOffset("Engine.PlayerInput.aStrafe");
        int oBFire = PropOffset("Engine.PlayerInput.bFire");
        if (oBFire < 0) oBFire = PropOffset("Engine.PlayerController.bFire");

        int oPcPawn = PropOffset("Engine.Controller.Pawn");
        uintptr_t pcPawn = (livePc && oPcPawn >= 0) ? ReadU32Local(pc + oPcPawn) : 0;
        uintptr_t fpPawn = CameraFirstPersonPawn();
        uintptr_t pawn = (pcPawn && IsLiveObject(pcPawn)) ? pcPawn : fpPawn;
        bool livePawn = pawn && IsLiveObject(pawn);
        int oLoc = PropOffset("Engine.Actor.Location");
        int oVel = PropOffset("Engine.Actor.Velocity");
        int oAccel = PropOffset("Engine.Actor.Acceleration");
        int oPhys = PropOffset("Engine.Actor.physics");
        int oGS = PropOffset("Engine.Pawn.GroundSpeed");
        int oAccRate = PropOffset("Engine.Pawn.AccelRate");
        int oPawnCtrl = PropOffset("Engine.Pawn.Controller");
        float loc[3] = {}, vel[3] = {}, acc[3] = {};
        if (livePawn && oLoc >= 0) ReadMem(pawn + oLoc, loc, 12);
        if (livePawn && oVel >= 0) ReadMem(pawn + oVel, vel, 12);
        if (livePawn && oAccel >= 0) ReadMem(pawn + oAccel, acc, 12);
        int phys = livePawn ? readU8Prop(pawn, oPhys) : -1;
        float gs = (livePawn && oGS >= 0) ? ReadF32Local(pawn + oGS, -1.0f) : -1.0f;
        float ar = (livePawn && oAccRate >= 0) ? ReadF32Local(pawn + oAccRate, -1.0f) : -1.0f;
        uintptr_t pCtrl = (livePawn && oPawnCtrl >= 0) ? ReadU32Local(pawn + oPawnCtrl) : 0;
        int bFireVal = (oBFire >= 0)
            ? readU8Prop(livePlIn ? plIn : (livePc ? pc : 0), oBFire)
            : -1;

        uint32_t mWait = 0, mRestart = 0, mEnded = 0, mNetErr = 0;
        int oWait = PropOffset("Engine.GameInfo.bWaitingToStartMatch", &mWait);
        int oRestart = PropOffset("Engine.GameInfo.bRestartLevel", &mRestart);
        int oEnded = PropOffset("Engine.GameInfo.bGameEnded", &mEnded);
        int oNetErr = PropOffset("Engine.GameInfo.bHasNetworkError", &mNetErr);
        int oNumPl = PropOffset("Engine.GameInfo.NumPlayers");

        Log("mpdiag: input ignMove=%d ignLook=%d cine=%d frozen=%d uiCap=%d plIn=%08X(fwd=%.2f str=%.2f fire=%d) gameWait=%d restart=%d ended=%d netErr=%d numPl=%d",
            readU8Prop(livePc ? pc : 0, oIgnMove),
            readU8Prop(livePc ? pc : 0, oIgnLook),
            readBool(livePc ? pc : 0, oCine, mCine),
            readBool(livePc ? pc : 0, oFroz, mFroz),
            UIMenuCapturesInput() ? 1 : 0,
            (unsigned)plIn,
            (livePlIn && oAFwd >= 0) ? ReadF32Local(plIn + oAFwd, 0.0f) : -1.0f,
            (livePlIn && oAStr >= 0) ? ReadF32Local(plIn + oAStr, 0.0f) : -1.0f,
            bFireVal,
            readBool(liveGame ? game : 0, oWait, mWait),
            readBool(liveGame ? game : 0, oRestart, mRestart),
            readBool(liveGame ? game : 0, oEnded, mEnded),
            readBool(liveGame ? game : 0, oNetErr, mNetErr),
            readI32Prop(liveGame ? game : 0, oNumPl));
        Log("mpdiag: pawn pcPawn=%08X fpPawn=%08X live=%d loc=(%.1f,%.1f,%.1f) vel=(%.1f,%.1f,%.1f) acc=(%.1f,%.1f,%.1f) phys=%d GS=%.0f AR=%.0f ctrl=%08X",
            (unsigned)pcPawn, (unsigned)fpPawn, livePawn ? 1 : 0,
            loc[0], loc[1], loc[2], vel[0], vel[1], vel[2], acc[0], acc[1], acc[2],
            phys, gs, ar, (unsigned)pCtrl);
        return;
    }
    VrNetBossPkt cur = {};
    bool has = NetGetBossState(cur);
    Log("boss: status host=%d rot=%d round=%u phase=%u spawned=%d endSent=%d bossPC=%08X pawn=%08X hp=%.0f/%.0f sh=%.0f/%.0f hunters=%u/%u time=%u/%u plates=0x%02X stages=0x%04X grab=%08X hasPkt=%d",
        g_boss.hostActive ? 1 : 0, g_boss.rotationMode ? 1 : 0, (unsigned)cur.roundCount,
        (unsigned)g_boss.phase, g_boss.bossSpawnedAsBruticus ? 1 : 0,
        g_boss.endGameSent ? 1 : 0, (unsigned)g_boss.bossPC, (unsigned)g_boss.lastBossPawn,
        cur.bossHp, cur.bossHpMax, cur.bossShield, cur.bossShieldMax,
        (unsigned)cur.huntersAlive, (unsigned)cur.huntersTotal,
        (unsigned)cur.timeLeftSec, (unsigned)cur.timeTotalSec,
        (unsigned)g_boss.armorIntactMask, (unsigned)g_boss.armorStageMask, cur.grabVictimHash, has ? 1 : 0);
}

// Jump pads (2026-11-27): TnJumpPad.HandleTouch does reach Bruticus - it stores the pad's target and flight time on the
// pawn (TnPawn._JumpPadTargetLocation / _JumpPadTime, MockXR: Desolation pad -> 1.49 s) - but the launch itself goes
// through TnAcrobaticsManager.Jump, which returns at once because Bruticus cannot jump (CanJump false). So the host
// launches its boss pawn itself: a ballistic arc to the target in that time under the world's gravity. The stored time
// is consumed (set to 0), so the next touch of a pad sets it again; only from the ground (PHYS_Walking).
static void BossJumpPadLaunch(uintptr_t pawn, uintptr_t wi)
{
    static int oPadTime = -2, oPadTarget = -2, oLoc = -2, oVel = -2, oPhys = -2, oBase = -2, oCyl = -2, oCylH = -2;
    static int oGrav = -2, oGravScale = -2;
    if (oPadTime == -2) {
        oPadTime = PropOffset("TransGame.TnPawn._JumpPadTime");
        oPadTarget = PropOffset("TransGame.TnPawn._JumpPadTargetLocation");
        oLoc = PropOffset("Engine.Actor.Location");
        oVel = PropOffset("Engine.Actor.Velocity");
        oPhys = PropOffset("Engine.Actor.physics");
        oBase = PropOffset("Engine.Actor.Base");
        oCyl = PropOffset("Engine.Pawn.CylinderComponent");
        oCylH = PropOffset("Engine.CylinderComponent.CollisionHeight");
        oGrav = PropOffset("Engine.WorldInfo.WorldGravityZ");
        oGravScale = PropOffset("TransGame.TnPawnNative.GravityScale");
    }
    if (oPadTime < 0 || oPadTarget < 0 || oLoc < 0 || oVel < 0 || oPhys < 0) return;
    float t = ReadF32Local(pawn + oPadTime, 0.0f);
    if (!(t > 0.0f)) return;
    float zero = 0.0f;
    memcpy((void*)(pawn + oPadTime), &zero, 4);
    uint8_t phys = *(volatile uint8_t*)(pawn + oPhys);
    if (phys != 1) return;   // PHYS_Walking only: not again in the air
    t = std::min(t, 5.0f);
    if (t < 0.2f) return;
    float s[3] = {}, tg[3] = {};
    if (!ReadMem(pawn + oLoc, s, 12) || !ReadMem(pawn + oPadTarget, tg, 12)) return;
    for (int i = 0; i < 3; ++i) if (!isfinite(s[i]) || !isfinite(tg[i])) return;
    if (tg[0] == 0.0f && tg[1] == 0.0f && tg[2] == 0.0f) return;
    float halfH = 620.0f;
    uintptr_t cyl = (oCyl >= 0) ? ReadU32Local(pawn + oCyl) : 0;
    if (cyl && IsLiveObject(cyl) && oCylH >= 0) {
        float h = ReadF32Local(cyl + oCylH, halfH);
        if (isfinite(h) && h > 10.0f && h < 3000.0f) halfH = h;
    }
    // Pads and their target nodes sit ~100 uu above the floor (a normal pawn's centre); Bruticus's centre stands halfH up.
    float aimZ = tg[2] + std::max(0.0f, halfH - 100.0f);
    float g = (oGrav >= 0 && wi) ? ReadF32Local(wi + oGrav, -2940.0f) : -2940.0f;
    if (oGravScale >= 0) {
        float gs = ReadF32Local(pawn + oGravScale, 1.0f);
        if (isfinite(gs) && gs > 0.05f && gs < 20.0f) g *= gs;
    }
    if (!isfinite(g) || g > -100.0f) g = -2940.0f;
    float v[3] = { (tg[0] - s[0]) / t, (tg[1] - s[1]) / t, (aimZ - s[2]) / t - 0.5f * g * t };
    float sp = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!isfinite(sp) || sp > 20000.0f) return;
    if (oBase >= 0) { uint32_t zb = 0; memcpy((void*)(pawn + oBase), &zb, 4); }
    memcpy((void*)(pawn + oVel), v, 12);
    *(volatile uint8_t*)(pawn + oPhys) = 2;   // PHYS_Falling
    Log("boss: jump pad - Bruticus launched from %.0f %.0f %.0f to %.0f %.0f %.0f in %.2f s (v %.0f %.0f %.0f, g %.0f)",
        s[0], s[1], s[2], tg[0], tg[1], aimZ, t, v[0], v[1], v[2], g);
}

static void SyncDroppedArmorChunks(uintptr_t bossPawn, uint8_t roundCount, uint16_t curStages)
{
    if (!bossPawn || !IsLiveObject(bossPawn) || EngineInServerTravel() || curStages == 0) return;
    static int oLoc = -2, oRot = -2;
    if (oLoc == -2) {
        oLoc = PropOffset("Engine.Actor.Location");
        oRot = PropOffset("Engine.Actor.Rotation");
    }
    if (oLoc < 0 || oRot < 0) return;
    float bp[3] = {};
    int rot[3] = {};
    if (!ReadMem(bossPawn + oLoc, bp, 12) || !ReadMem(bossPawn + oRot, rot, 12)) return;
    const float yaw = (float)rot[1] * kUURotToRad;
    const float cosY = cosf(yaw), sinY = sinf(yaw);
    static const float kROff[kArmorPlateCount] = { 0.0f, -55.0f, 55.0f, 130.0f, -130.0f, -50.0f, 50.0f };
    static const float kZOff[kArmorPlateCount] = { 35.0f, 35.0f, 35.0f, 70.0f, 70.0f, -120.0f, -120.0f };

    static int oRfCh = -2, oFormMeshCh = -2, oSkelCh = -2;
    if (oRfCh == -2) {
        oRfCh = PropOffset("TransGame.TnPawn._RobotForm");
        oFormMeshCh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oSkelCh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    }
    uintptr_t bossComp = 0;
    uintptr_t bossSkelMesh = 0;
    if (oRfCh >= 0 && oFormMeshCh >= 0) {
        uintptr_t rf = ReadU32Local(bossPawn + oRfCh);
        if (rf && IsLiveObject(rf)) {
            bossComp = ReadU32Local(rf + oFormMeshCh);
            if (bossComp && IsLiveObject(bossComp) && oSkelCh >= 0) {
                bossSkelMesh = ReadU32Local(bossComp + oSkelCh);
            }
        }
    }
    float chunkScale = 2.05f;
    if (bossComp && IsLiveObject(bossComp)) {
        float l2w[16] = {};
        if (EngineCompLocalToWorld(bossComp, l2w)) {
            float sc = sqrtf(l2w[0] * l2w[0] + l2w[1] * l2w[1] + l2w[2] * l2w[2]);
            if (isfinite(sc) && sc >= 1.0f && sc <= 4.0f) chunkScale = sc;
        }
    }

    for (int plateIdx = 0; plateIdx < kArmorPlateCount; ++plateIdx) {
        const int st = (int)((curStages >> (2 * plateIdx)) & 3u);
        if (st <= 0) continue;
        for (int tier = 1; tier <= st; ++tier) {
            const uint32_t bit = 1u << (plateIdx * 3 + (tier - 1));
            if (g_boss.spawnedChunkMask & bit) continue;

            float spawnPos[3] = {};
            uintptr_t cachedSkel = 0;
            bool gotWorld = BodyGetBruticusPlateWorldPos(plateIdx, tier, spawnPos, cachedSkel);
            uintptr_t skelMesh = (bossSkelMesh && IsLiveObject(bossSkelMesh)) ? bossSkelMesh
                               : ((cachedSkel && IsLiveObject(cachedSkel)) ? cachedSkel : 0);
            if (!skelMesh) continue;

            if (!gotWorld) {
                const float fwdOff = 55.0f;
                spawnPos[0] = bp[0] + cosY * fwdOff - sinY * kROff[plateIdx];
                spawnPos[1] = bp[1] + sinY * fwdOff + cosY * kROff[plateIdx];
                spawnPos[2] = bp[2] + kZOff[plateIdx];
            }

            float ox = spawnPos[0] - bp[0];
            float oy = spawnPos[1] - bp[1];
            float oLen = hypotf(ox, oy);
            if (oLen < 12.0f) {
                ox = cosY; oy = sinY;
            } else {
                ox /= oLen; oy /= oLen;
            }
            const float jitter = (float)(tier - 2) * 0.35f + (float)(plateIdx - 3) * 0.08f;
            const float cj = cosf(jitter), sj = sinf(jitter);
            const float dirX = ox * cj - oy * sj;
            const float dirY = ox * sj + oy * cj;
            const float popVel[3] = { dirX * 330.0f, dirY * 330.0f, 250.0f + (float)tier * 35.0f };
            const float popAng[3] = { 4.2f, -3.6f + (float)plateIdx * 0.7f, 2.8f };
            const uint32_t propId = 0xB7000000u | (((uint32_t)roundCount & 0xFFu) << 8) |
                                    ((uint32_t)plateIdx << 2) | (uint32_t)tier;

            uintptr_t smc = 0;
            uintptr_t act = EngineSpawnSkeletalMeshActor(bossPawn, skelMesh, spawnPos, rot, chunkScale, smc, true);
            if (act && smc) {
                g_boss.spawnedChunkMask |= bit;
                BodyRegisterArmorChunk(act, smc, plateIdx, tier, propId);
                PullLaunchArmorChunk(act, bossPawn, spawnPos, popVel, popAng, g_boss.hostActive);
                static uintptr_t s_breakPs = 0;
                if (!s_breakPs || !IsLiveObject(s_breakPs)) {
                    s_breakPs = EngineFindParticleSystem("Explosion");
                    if (!s_breakPs) s_breakPs = EngineFindParticleSystem("Sparks");
                }
                if (s_breakPs) {
                    uintptr_t dummyPsc = 0;
                    EngineSpawnNativeEmitter(bossPawn, s_breakPs, spawnPos, rot, false, dummyPsc);
                }
                Log("boss: dropped skeletal armor plate %08X (smc=%08X scale=%.2f) plate=%d(%s) tier=%d propId=%08X at %.0f %.0f %.0f",
                    (unsigned)act, (unsigned)smc, chunkScale, plateIdx, kPlateNames[plateIdx], tier, propId,
                    spawnPos[0], spawnPos[1], spawnPos[2]);
            }
        }
    }
}

static bool IsEquipmentPickupActor(uintptr_t obj)
{
    if (!obj || !IsLiveObject(obj)) return false;
    static int oInvType = -2, oInvCls = -2, oInvObj = -2, oLootCls = -2;
    if (oInvType == -2) {
        oInvType = PropOffset("Engine.PickupFactory.InventoryType");
        oInvCls  = PropOffset("Engine.DroppedPickup.InventoryClass");
        oInvObj  = PropOffset("Engine.DroppedPickup.Inventory");
        oLootCls = PropOffset("TransGame.TnLootClassificationPickupFactory.LootClassification");
    }
    auto hasCI = [](const char* h, const char* n) {
        if (!h || !n || !*n) return false;
        size_t nl = strlen(n);
        for (const char* p = h; *p; ++p) {
            size_t k = 0;
            while (k < nl && p[k] && tolower((unsigned char)p[k]) == tolower((unsigned char)n[k])) ++k;
            if (k == nl) return true;
        }
        return false;
    };
    auto matchEquip = [&](const char* nm) -> bool {
        return nm && nm[0] && (hasCI(nm, "Equipment") || hasCI(nm, "KillStreak"));
    };
    char cn[128] = {};
    if (ObjName(ObjClass(obj), cn, sizeof cn) && matchEquip(cn)) return true;
    auto checkRef = [&](uintptr_t r) -> bool {
        if (!r || !IsLiveObject(r)) return false;
        char nm[128] = {};
        if (ObjName(r, nm, sizeof nm) && matchEquip(nm)) return true;
        if (ObjName(ObjClass(r), nm, sizeof nm) && matchEquip(nm)) return true;
        return false;
    };
    if (oInvType >= 0 && checkRef(ReadU32Local(obj + oInvType))) return true;
    if (oInvCls  >= 0 && checkRef(ReadU32Local(obj + oInvCls))) return true;
    if (oInvObj  >= 0 && checkRef(ReadU32Local(obj + oInvObj))) return true;
    if (oLootCls >= 0 && strstr(cn, "LootClassification")) {
        char ln[64] = {};
        if (FNameStr(ReadU32Local(obj + oLootCls), ln, sizeof ln) && matchEquip(ln)) return true;
    }
    return false;
}

static void BlockBruticusEquipmentPickup(uintptr_t pc)
{
    if (!pc || !IsLiveObject(pc)) return;
    static int oPickupMgr = -2, oPickupInfo = -2, oPickupObj = -2, oPickupState = -2, oCurCmd = -2;
    if (oPickupMgr == -2) {
        oPickupMgr   = PropOffset("TransGame.TnPlayerController._PickupManager");
        oPickupInfo  = PropOffset("TransGame.TnPickupManager.PickupInfo");
        oPickupObj   = PropOffset("TransGame.TnPickupManager.PickupData.PickupObject");
        oPickupState = PropOffset("TransGame.TnPickupManager.PickupData.PickupState");
        oCurCmd      = PropOffset("TransGame.TnPickupManager.CurrentCommand");
    }
    if (oPickupMgr < 0 || oPickupInfo < 0 || oPickupObj < 0) return;
    uintptr_t pm = ReadU32Local(pc + oPickupMgr);
    if (!pm || !IsLiveObject(pm)) return;
    uintptr_t po = ReadU32Local(pm + oPickupInfo + oPickupObj);
    if (!po || !IsLiveObject(po) || !IsEquipmentPickupActor(po)) return;
    uint32_t zero32 = 0;
    uint8_t zero8 = 0;
    WriteProcessMemory(GetCurrentProcess(), (void*)(pm + oPickupInfo + oPickupObj), &zero32, 4, nullptr);
    if (oPickupState >= 0) WriteProcessMemory(GetCurrentProcess(), (void*)(pm + oPickupInfo + oPickupState), &zero8, 1, nullptr);
    if (oCurCmd >= 0) WriteProcessMemory(GetCurrentProcess(), (void*)(pm + oCurCmd), &zero8, 1, nullptr);
}

static void StripBruticusActiveItems(uintptr_t bossPawn, DWORD now)
{
    static DWORD s_lastStripAt = 0;
    if (!bossPawn || !IsLiveObject(bossPawn) || (now - s_lastStripAt) < 250u) return;
    s_lastStripAt = now;
    static int oInvMgr = -2, oChain = -2, oNext = -2, oAbMgr = -2, oAbilities = -2, oCurRes = -2;
    if (oInvMgr == -2) {
        oInvMgr    = PropOffset("Engine.Pawn.InvManager");
        oChain     = PropOffset("Engine.InventoryManager.InventoryChain");
        oNext      = PropOffset("Engine.Inventory.Inventory");
        oAbMgr     = PropOffset("TransGame.TnPawn.AbilityManager");
        oAbilities = PropOffset("TransGame.TnAbilityManager.Abilities");
        oCurRes    = PropOffset("TransGame.TnAbility.CurrentResource");
    }
    auto hasCI = [](const char* h, const char* n) {
        if (!h || !n || !*n) return false;
        size_t nl = strlen(n);
        for (const char* p = h; *p; ++p) {
            size_t k = 0;
            while (k < nl && p[k] && tolower((unsigned char)p[k]) == tolower((unsigned char)n[k])) ++k;
            if (k == nl) return true;
        }
        return false;
    };
    if (oInvMgr >= 0 && oChain >= 0 && oNext >= 0) {
        uintptr_t mgr = ReadU32Local(bossPawn + oInvMgr);
        if (mgr && IsLiveObject(mgr)) {
            uintptr_t prev = 0;
            uintptr_t cur = ReadU32Local(mgr + oChain);
            for (int guard = 0; cur && IsLiveObject(cur) && guard < 64; ++guard) {
                uintptr_t nxt = ReadU32Local(cur + oNext);
                char cn[128] = {};
                if (ObjName(ObjClass(cur), cn, sizeof cn) && (hasCI(cn, "Equipment") || hasCI(cn, "KillStreak"))) {
                    uintptr_t linkAddr = prev ? (prev + oNext) : (mgr + oChain);
                    uint32_t nxt32 = (uint32_t)nxt;
                    WriteProcessMemory(GetCurrentProcess(), (void*)linkAddr, &nxt32, 4, nullptr);
                    EngineDestroyActor(cur);
                    Log("boss: stripped active item %08X (%s) from Bruticus", (unsigned)cur, cn);
                    cur = nxt;
                    continue;
                }
                prev = cur;
                cur = nxt;
            }
        }
    }
    if (oAbMgr >= 0 && oAbilities >= 0) {
        uintptr_t am = ReadU32Local(bossPawn + oAbMgr);
        if (am && IsLiveObject(am)) {
            uint32_t abData = ReadU32Local(am + oAbilities);
            uint32_t abNum  = ReadU32Local(am + oAbilities + 4);
            if (abData >= 0x10000 && abNum > 4 && abNum <= 16) {
                for (uint32_t i = 4; i < abNum; ++i) {
                    uintptr_t ab = ReadU32Local(abData + i * 4);
                    if (!ab || !IsLiveObject(ab)) continue;
                    if (oCurRes >= 0) {
                        float zf = 0.0f;
                        WriteProcessMemory(GetCurrentProcess(), (void*)(ab + oCurRes), &zf, 4, nullptr);
                    }
                    uint32_t z32 = 0;
                    WriteProcessMemory(GetCurrentProcess(), (void*)(abData + i * 4), &z32, 4, nullptr);
                }
            }
        }
    }
}

static bool CallOnRepCharacterDataSafe(uintptr_t fnAddr, uintptr_t pri)
{
    if (!fnAddr || !pri) return false;
    __try {
        typedef void(__thiscall* OnRepCdFn)(void* priVfs);
        ((OnRepCdFn)fnAddr)((void*)(pri + 0x10));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Client-side reconstruction of Bruticus when UConnectionPackageMap serialized ChassisType/_Blueprint as NULL.
static int g_clientBrutRepairTries = 0;
static void RepairClientBruticusPawn(uintptr_t boss, DWORD now)
{
    static uintptr_t s_lastPawn = 0;
    static DWORD s_lastTryAt = 0;
    if (boss != s_lastPawn) { s_lastPawn = boss; s_lastTryAt = 0; g_clientBrutRepairTries = 0; }
    if (s_lastTryAt && (now - s_lastTryAt) < 1500u) return;
    s_lastTryAt = now;
    ++g_clientBrutRepairTries;
    const int s_tries = g_clientBrutRepairTries;

    static int oPawnPri = -2, oSelChar = -2, oRepData = -2, oRepCd = -2, oBp = -2, oSemiOpac = -2;
    static int oRf = -2, oFormMesh = -2, oPawnMesh = -2, oSkel = -2, oScale3D = -2, oNeedsReatt = -2;
    static int oTfAt = -2;
    static uint32_t mNeedsReatt = 0;
    static uintptr_t s_onRepFn = 0, fnSetSkelMesh = 0, fnSetAnimTree = 0;
    static int oSetMeshParam = -1, oSetAtParam = -1;
    static uint16_t szSetMesh = 0, szSetAt = 0;
    static int s_onRepChecked = 0;
    if (oPawnPri == -2) {
        oPawnPri  = PropOffset("Engine.Pawn.PlayerReplicationInfo");
        oSelChar  = PropOffset("TransGame.TnPlayerReplicationInfo._SelectedCharacter");
        oRepData  = PropOffset("TransGame.TnPlayerReplicationInfo.ReplicatedCharacterData");
        oRepCd    = PropOffset("TransGame.TnPlayerReplicationInfo.CharacterDataReplication.CD");
        if (oRepCd < 0 && oRepData >= 0) oRepCd = 0;
        oBp       = PropOffset("TransGame.TnPawn._Blueprint");
        oSemiOpac = PropOffset("TransGame.TnPawn.SemiTransparentRenderingOpacity");
        oRf       = PropOffset("TransGame.TnPawn._RobotForm");
        oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oPawnMesh = PropOffset("Engine.Pawn.Mesh");
        oSkel     = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oScale3D  = PropOffset("Engine.PrimitiveComponent.Scale3D");
        oNeedsReatt = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedsReatt);
        oTfAt     = PropOffset("TransGame.TnTransformer.AnimTree");
        Log("boss: client repair offsets oRepData=%d oRepCd=%d oSelChar=%d oBp=%d oRf=%d",
            oRepData, oRepCd, oSelChar, oBp, oRf);
    }
    if (!s_onRepChecked) {
        s_onRepChecked = 1;
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        uintptr_t fn = base + 0x17E4E0u;
        const uint8_t kSig[12] = { 0x83, 0xEC, 0x10, 0x53, 0x56, 0x8B, 0xF1, 0x57, 0x8D, 0x9E, 0x70, 0x02 };
        if (base && memcmp((const void*)fn, kSig, sizeof kSig) == 0) {
            s_onRepFn = fn;
            Log("boss: client OnRepReplicatedCharacterData verified at %08X", (unsigned)s_onRepFn);
        } else {
            Log("boss: client OnRepReplicatedCharacterData prologue MISMATCH at %08X", (unsigned)fn);
        }
        uintptr_t fnCls = BossCachedFuncCls();
        fnSetSkelMesh = FindObject("Engine.SkeletalMeshComponent.SetSkeletalMesh", fnCls);
        if (fnSetSkelMesh) {
            szSetMesh = EngineFuncParmsSize(fnSetSkelMesh);
            oSetMeshParam = EngineFuncParamOffset(fnSetSkelMesh, "NewMesh");
            if (oSetMeshParam < 0) oSetMeshParam = 0;
        }
        fnSetAnimTree = FindObject("Engine.SkeletalMeshComponent.SetAnimTreeTemplate", fnCls);
        if (fnSetAnimTree) {
            szSetAt = EngineFuncParmsSize(fnSetAnimTree);
            oSetAtParam = EngineFuncParamOffset(fnSetAnimTree, "NewTemplate");
            if (oSetAtParam < 0) oSetAtParam = 0;
        }
    }

    if (!EngineBruticusLoaded() && !EnginePreloadBruticus(true)) return;
    static uintptr_t s_brutDef = 0, s_brutSkel = 0, s_flameCls = 0, s_abilCls = 0;
    uintptr_t clsCls = BossCachedClassCls();
    uintptr_t brutDef = CachedObjByName(s_brutDef, "TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
    uintptr_t brutSkel = CachedObjByName(s_brutSkel, "TR_Bruticus_ROBO_p.SkelMesh.RB_Bruticus_SKEL");
    uintptr_t flameCls = CachedClassByName(s_flameCls, "TransContent.TnWeaponBruticusFlameThrower", clsCls);
    uintptr_t abilCls = CachedClassByName(s_abilCls, "TransContent.TnAbilityExplosionPathBruticus", clsCls);
    if (!brutDef || !IsLiveObject(brutDef)) return;

    uintptr_t bpBefore = (oBp >= 0) ? ReadU32Local(boss + oBp) : 0;
    uintptr_t rfBefore = (oRf >= 0) ? ReadU32Local(boss + oRf) : 0;

    if (oBp >= 0 && bpBefore != brutDef) {
        uint32_t v = (uint32_t)brutDef;
        memcpy((void*)(boss + oBp), &v, 4);
    }
    if (oSemiOpac >= 0) {
        float op = 1.0f;
        if (ReadMem(boss + oSemiOpac, &op, 4) && op < 0.99f) {
            float one = 1.0f;
            memcpy((void*)(boss + oSemiOpac), &one, 4);
        }
    }

    uintptr_t bossPri = (oPawnPri >= 0) ? ReadU32Local(boss + oPawnPri) : 0;
    bool calledRep = false;
    if (bossPri && IsLiveObject(bossPri)) {
        if (oSelChar >= 0) PatchCharacterDataInPlace(bossPri + oSelChar, brutDef, flameCls, abilCls, 1);
        if (oRepData >= 0 && oRepCd >= 0) PatchCharacterDataInPlace(bossPri + oRepData + oRepCd, brutDef, flameCls, abilCls, 1);
        if (s_onRepFn) calledRep = CallOnRepCharacterDataSafe(s_onRepFn, bossPri);
    }
    EnsureBruticusVisible(boss);
    EngineSetPawnCollisionSize(boss, 260.0f, 620.0f);

    uintptr_t rfAfter = (oRf >= 0) ? ReadU32Local(boss + oRf) : 0;
    uintptr_t fmAfter = (rfAfter && IsLiveObject(rfAfter) && oFormMesh >= 0) ? ReadU32Local(rfAfter + oFormMesh) : 0;
    uintptr_t skAfter = (fmAfter && IsLiveObject(fmAfter) && oSkel >= 0) ? ReadU32Local(fmAfter + oSkel) : 0;

    // Tier-2 direct SkeletalMeshComponent fallback if OnRepReplicatedCharacterData did not attach RB_Bruticus_SKEL.
    if (s_tries >= 2 && brutSkel && IsLiveObject(brutSkel) && skAfter != brutSkel) {
        uintptr_t targetComp = (fmAfter && IsLiveObject(fmAfter)) ? fmAfter
                             : (oPawnMesh >= 0 ? ReadU32Local(boss + oPawnMesh) : 0);
        if (targetComp && IsLiveObject(targetComp) && fnSetSkelMesh && IsLiveObject(fnSetSkelMesh) && szSetMesh <= 32) {
            alignas(16) uint8_t pbuf[32] = {};
            uint32_t sk32 = (uint32_t)brutSkel;
            memcpy(pbuf + oSetMeshParam, &sk32, 4);
            EngineProcessEvent(targetComp, fnSetSkelMesh, pbuf);
            if (oTfAt >= 0 && fnSetAnimTree && IsLiveObject(fnSetAnimTree) && szSetAt <= 32) {
                uintptr_t brutAt = ReadU32Local(brutDef + oTfAt);
                if (brutAt && IsLiveObject(brutAt)) {
                    alignas(16) uint8_t abuf[32] = {};
                    uint32_t at32 = (uint32_t)brutAt;
                    memcpy(abuf + oSetAtParam, &at32, 4);
                    EngineProcessEvent(targetComp, fnSetAnimTree, abuf);
                }
            }
            if (oScale3D >= 0) {
                float sc3[3] = { 1.0f, 1.0f, 1.0f };
                if (ReadMem(targetComp + oScale3D, sc3, 12) && sc3[0] > 0.5f && sc3[0] < 1.5f) {
                    float s205[3] = { 2.05f, 2.05f, 2.05f };
                    memcpy((void*)(targetComp + oScale3D), s205, 12);
                }
            }
            if (oNeedsReatt >= 0 && mNeedsReatt) {
                uint32_t nv = ReadU32Local(targetComp + oNeedsReatt) | mNeedsReatt;
                memcpy((void*)(targetComp + oNeedsReatt), &nv, 4);
            }
            EnsureBruticusVisible(boss);
            skAfter = (oSkel >= 0) ? ReadU32Local(targetComp + oSkel) : skAfter;
            Log("boss: client Tier-2 direct SetSkeletalMesh applied on %08X (comp=%08X skel=%08X)",
                (unsigned)boss, (unsigned)targetComp, (unsigned)skAfter);
        }
    }

    if (s_tries <= 5 || (s_tries % 10) == 0) {
        char skNm[64] = "none";
        if (skAfter && IsLiveObject(skAfter)) ObjName(skAfter, skNm, sizeof skNm);
        Log("boss: client repaired boss pawn %08X (try %d, pri=%08X onRep=%d bp=%08X->%08X rf=%08X->%08X mesh=%s)",
            (unsigned)boss, s_tries, (unsigned)bossPri, calledRep ? 1 : 0,
            (unsigned)bpBefore, (unsigned)brutDef, (unsigned)rfBefore, (unsigned)rfAfter, skNm);
    }
}

// Client side of "Bruticus sometimes spawns invisible" (MP, 2026-11-27): the host's fix-up (EnsureBruticusVisible at
// spawn and for 3 s after match start) only ever touched the host's own copy of the pawn - nothing on a client
// re-applied it. While the host's boss packet says a boss match is on, once a second find the boss pawn (the host's
// player name hash, or a Bruticus blueprint / mesh) and clear its hidden / cloak / owner-see flags. Never the local
// pawn (body.cpp owns the player's own body). Logs once per pawn what mesh it has, so a client's log shows its view.
static void BossModeClientTick(uintptr_t pc, DWORD now)
{
    char pcPath[160] = "";
    const bool inUiMap = (pc && ObjPath(pc, pcPath, sizeof pcPath) && !_strnicmp(pcPath, "UI_", 3));
    VrNetBossPkt bp = {};
    if (inUiMap || !NetGetBossState(bp) || bp.phase < kBossWaiting || bp.phase > kBossBruticusWin) {
        if (g_boss.clientActive) {
            BodyClearArmorChunks(false);
            g_boss.spawnedChunkMask = 0;
            g_boss.lastClientRound = 0;
        }
        if (g_boss.clientFlameEmitter || g_boss.clientShieldEmitter) {
            EngineDestroyNativeEmitter(g_boss.clientFlameEmitter, g_boss.clientFlamePsc);
            EngineDestroyNativeEmitter(g_boss.clientShieldEmitter, g_boss.clientShieldPsc);
            g_boss.clientFlameActive = false; g_boss.clientFlameReatt = false;
            g_boss.clientShieldActive = false; g_boss.clientShieldReatt = false;
        }
        g_boss.clientActive = false;
        g_boss.clientIsBoss = false;
        g_boss.clientPhase = kBossOff;
        g_boss.lastBossPawn = 0;
        g_boss.clientMatchOverAt = 0;
        g_boss.clientMatchOverWi = 0;
        g_boss.clientGrabbedPawn = 0;
        g_boss.clientGrabStaleUntilClear = false;
        g_boss.grabVictimHash = 0;
        BossModeUpdateLocalGrabPhysics();
        return;
    }

    if (bp.roundCount && bp.roundCount != g_boss.lastClientRound) {
        g_boss.lastClientRound = bp.roundCount;
        g_boss.spawnedChunkMask = 0;
        BodyClearArmorChunks(true);
    }
    BodyPruneArmorChunks();

    const float cdDt = g_boss.lastCdTick ? std::min(std::max((float)(now - g_boss.lastCdTick) * 0.001f, 0.0f), 0.1f) : 0.0f;
    g_boss.lastCdTick = now;
    g_boss.cdGrab = std::max(0.0f, g_boss.cdGrab - cdDt);
    if (BodyIsBruticus()) BlockBruticusEquipmentPickup(CameraPlayerController());

    g_boss.clientActive = true;
    g_boss.clientPhase = bp.phase;
    g_boss.phase = bp.phase;
    g_boss.rotationMode = (bp.flags & kVrBossRotation) != 0;
    g_boss.armorIntactMask = (bp.armorIntactMask & kArmorFullMask);
    g_boss.armorStageMask = (bp.armorStageMask & 0x3FFFu);
    g_boss.bossNameHash = bp.bossNameHash;
    const uint32_t myHash = LocalPlayerNameHash();
    g_boss.clientIsBoss = (myHash != 0 && bp.bossNameHash != 0 && myHash == bp.bossNameHash);

    // If Host broke our client-boss grab via stagger damage (>=120 dmg), clear our local hold cleanly.
    if (g_boss.clientIsBoss && g_boss.heldHunterPawn && !(bp.flags & kVrBossGrabbing)) {
        g_boss.forceReleaseGrab = true;
    }

    if (!g_boss.dbgGrabOverride) {
        g_boss.grabVictimHash = (bp.flags & kVrBossGrabbing) ? bp.grabVictimHash : 0;
        if (bp.flags & kVrBossGrabbing) memcpy(g_boss.grabPos, bp.grabPos, 12);
    }
    BossModeUpdateLocalGrabPhysics();

    static int oWiMt = -2;
    if (oWiMt == -2) oWiMt = PropOffset("Engine.Actor.WorldInfo");
    uintptr_t curWi = (oWiMt >= 0) ? ReadU32Local(pc + oWiMt) : 0;
    if (bp.phase >= kBossHuntersWin) {
        if (curWi && (!g_boss.clientMatchOverAt || g_boss.clientMatchOverWi != curWi)) {
            g_boss.clientMatchOverWi = curWi;
            g_boss.clientMatchOverAt = now;
            g_boss.clientMatchOverRound = bp.roundCount;
        }
    } else if (g_boss.clientMatchOverAt) {
        if (curWi != g_boss.clientMatchOverWi) {
            g_boss.clientMatchOverAt = 0;
            g_boss.clientMatchOverWi = 0;
        } else if (curWi && (now - g_boss.clientMatchOverAt) >= 18000u &&
                   bp.roundCount != g_boss.clientMatchOverRound &&
                   !EngineInServerTravel() && (now - g_boss.clientRejoinSentAt) >= 10000u) {
            std::string rejoin = NetLastJoinTravelUrl();
            if (!rejoin.empty()) {
                g_boss.clientRejoinSentAt = now;
                g_boss.clientMatchOverAt = 0;
                Log("boss: missed ServerTravel recovery -> rejoining %s", rejoin.c_str());
                GfxQueueClientTravel(rejoin.c_str());
            }
        }
    }
    if (g_boss.lastBossPawn && IsLiveObject(g_boss.lastBossPawn) &&
        g_boss.phase == kBossActive && g_boss.armorStageMask != 0) {
        SyncDroppedArmorChunks(g_boss.lastBossPawn, bp.roundCount, g_boss.armorStageMask);
    }

    // Drive real native UE3 ParticleSystem emitters on MP clients (FlamethrowerTorch_FX & Heliblade_Shield_FX)
    if (g_boss.clientActive && !g_boss.clientIsBoss && g_boss.phase == kBossActive &&
        g_boss.lastBossPawn && IsLiveObject(g_boss.lastBossPawn) && EngineBruticusLoaded()) {
        auto dirToRot = [](const float d[3], int outRot[3]) {
            float xy = hypotf(d[0], d[1]);
            float yaw = atan2f(d[1], d[0]);
            float pitch = atan2f(d[2], xy);
            outRot[0] = (int)lroundf(pitch * (65536.0f / (2.0f * kPi)));
            outRot[1] = (int)lroundf(yaw   * (65536.0f / (2.0f * kPi)));
            outRot[2] = 0;
        };
        float fOrg[3] = {}, fDir[3] = { 1, 0, 0 };
        const bool wantFlame = BodyGetRemoteBruticusFlamePose(fOrg, fDir);
        if (wantFlame) {
            int fRot[3] = {};
            dirToRot(fDir, fRot);
            if (!g_boss.clientFlameEmitter || !IsLiveObject(g_boss.clientFlameEmitter) || !IsLiveObject(g_boss.clientFlamePsc)) {
                g_boss.clientFlameEmitter = 0; g_boss.clientFlamePsc = 0;
                g_boss.clientFlameActive = false; g_boss.clientFlameReatt = false;
                static uintptr_t s_flamePs = 0;
                if (!s_flamePs || !IsLiveObject(s_flamePs)) s_flamePs = EngineFindParticleSystem("FlamethrowerTorch_FX");
                if (s_flamePs) {
                    g_boss.clientFlameEmitter = EngineSpawnNativeEmitter(g_boss.lastBossPawn, s_flamePs, fOrg, fRot, true, g_boss.clientFlamePsc);
                    if (g_boss.clientFlameEmitter && g_boss.clientFlamePsc) g_boss.clientFlameActive = true;
                }
            }
            if (g_boss.clientFlameEmitter && g_boss.clientFlamePsc) {
                EngineUpdateNativeEmitter(g_boss.clientFlameEmitter, g_boss.clientFlamePsc, fOrg, fRot, true,
                                          g_boss.clientFlameActive, g_boss.clientFlameReatt);
            }
        } else if (g_boss.clientFlameActive && g_boss.clientFlameEmitter && g_boss.clientFlamePsc) {
            int zRot[3] = {};
            EngineUpdateNativeEmitter(g_boss.clientFlameEmitter, g_boss.clientFlamePsc, fOrg, zRot, false,
                                      g_boss.clientFlameActive, g_boss.clientFlameReatt);
        }

        float sOrg[3] = {}, sDir[3] = { 1, 0, 0 };
        const bool wantShield = BodyGetRemoteBruticusShieldPose(sOrg, sDir);
        if (wantShield) {
            int sRot[3] = {};
            dirToRot(sDir, sRot);
            if (!g_boss.clientShieldEmitter || !IsLiveObject(g_boss.clientShieldEmitter) || !IsLiveObject(g_boss.clientShieldPsc)) {
                g_boss.clientShieldEmitter = 0; g_boss.clientShieldPsc = 0;
                g_boss.clientShieldActive = false; g_boss.clientShieldReatt = false;
                static uintptr_t s_shieldPs = 0;
                if (!s_shieldPs || !IsLiveObject(s_shieldPs)) s_shieldPs = EngineFindParticleSystem("Heliblade_Shield_FX");
                if (s_shieldPs) {
                    g_boss.clientShieldEmitter = EngineSpawnNativeEmitter(g_boss.lastBossPawn, s_shieldPs, sOrg, sRot, true, g_boss.clientShieldPsc);
                    if (g_boss.clientShieldEmitter && g_boss.clientShieldPsc) g_boss.clientShieldActive = true;
                }
            }
            if (g_boss.clientShieldEmitter && g_boss.clientShieldPsc) {
                EngineUpdateNativeEmitter(g_boss.clientShieldEmitter, g_boss.clientShieldPsc, sOrg, sRot, true,
                                          g_boss.clientShieldActive, g_boss.clientShieldReatt);
            }
        } else if (g_boss.clientShieldActive && g_boss.clientShieldEmitter && g_boss.clientShieldPsc) {
            int zRot[3] = {};
            EngineUpdateNativeEmitter(g_boss.clientShieldEmitter, g_boss.clientShieldPsc, sOrg, zRot, false,
                                      g_boss.clientShieldActive, g_boss.clientShieldReatt);
        }

        if (bp.kickSeq != g_boss.clientLastKickSeq) {
            const bool hadPrev = (g_boss.clientLastKickSeq != 0);
            g_boss.clientLastKickSeq = bp.kickSeq;
            if (hadPrev && bp.kickSeq != 0) {
                BodyTriggerRemoteBruticusKickFX(g_boss.lastBossPawn);
            }
        }
    } else if (g_boss.clientFlameEmitter || g_boss.clientShieldEmitter || g_boss.clientFlameActive || g_boss.clientShieldActive) {
        EngineDestroyNativeEmitter(g_boss.clientFlameEmitter, g_boss.clientFlamePsc);
        EngineDestroyNativeEmitter(g_boss.clientShieldEmitter, g_boss.clientShieldPsc);
        g_boss.clientFlameActive = false; g_boss.clientFlameReatt = false;
        g_boss.clientShieldActive = false; g_boss.clientShieldReatt = false;
    }

    if (now - g_boss.lastClientTick < 500u) return;
    g_boss.lastClientTick = now;
    if (!EngineBruticusLoaded()) {
        if (!EnginePreloadBruticus(true)) return;
    }

    static int oPcPawn = -2, oPawnList = -2, oNextPawn = -2, oWorldInfo = -2, oRf = -2, oFormMesh = -2, oSkel = -2;
    static int oDel = -2;
    static uint32_t mDel = 0;
    if (oPcPawn == -2) {
        oPcPawn = PropOffset("Engine.Controller.Pawn");
        oPawnList = PropOffset("Engine.WorldInfo.PawnList");
        oNextPawn = PropOffset("Engine.Pawn.NextPawn");
        oWorldInfo = PropOffset("Engine.Actor.WorldInfo");
        oRf = PropOffset("TransGame.TnPawn._RobotForm");
        oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oSkel = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
    }
    if (oPcPawn < 0 || oPawnList < 0 || oNextPawn < 0 || oWorldInfo < 0) return;
    uintptr_t local = ReadU32Local(pc + oPcPawn);
    uintptr_t wi = ReadU32Local(pc + oWorldInfo);
    if (!wi || !IsLiveObject(wi)) return;
    uintptr_t boss = 0;
    bool isBrut = false;
    int guard = 0;
    for (uintptr_t p = ReadU32Local(wi + oPawnList); p && guard < 256; p = ReadU32Local(p + oNextPawn), ++guard) {
        if (!IsLiveObject(p)) break;
        if (oDel >= 0 && mDel && (ReadU32Local(p + oDel) & mDel)) continue;
        if (PawnIsBruticus(p)) { boss = p; isBrut = true; break; }
        if (p != local && !boss && bp.bossNameHash && EnginePawnPlayerNameHash(p) == bp.bossNameHash) boss = p;
    }
    if (!boss && PullEnsureLevelArrays(pc)) {
        static uintptr_t s_pawnCls = 0;
        CachedClassByName(s_pawnCls, "Engine.Pawn");
        struct BossScanCtx {
            uintptr_t pawnCls;
            uintptr_t local;
            uint32_t bossNameHash;
            int oDel;
            uint32_t mDel;
            uintptr_t boss;
            bool isBrut;
        } ctx = { s_pawnCls, local, bp.bossNameHash, oDel, mDel, 0, false };
        if (ctx.pawnCls) {
            ForEachActor([](uintptr_t a, void* ud) -> bool {
                auto* c = (BossScanCtx*)ud;
                if (!a || !IsLiveObject(a) || !IsA(a, c->pawnCls)) return true;
                if (c->oDel >= 0 && c->mDel && (ReadU32Local(a + c->oDel) & c->mDel)) return true;
                if (PawnIsBruticus(a)) { c->boss = a; c->isBrut = true; return false; }
                if (a != c->local && !c->boss && c->bossNameHash && EnginePawnPlayerNameHash(a) == c->bossNameHash) {
                    c->boss = a;
                }
                return true;
            }, &ctx);
            boss = ctx.boss;
            isBrut = ctx.isBrut;
        }
    }
    if (!boss) return;
    g_boss.lastBossPawn = boss;
    if (boss != local) {
        uintptr_t rf = (oRf >= 0) ? ReadU32Local(boss + oRf) : 0;
        uintptr_t fm = (rf && IsLiveObject(rf) && oFormMesh >= 0) ? ReadU32Local(rf + oFormMesh) : 0;
        uintptr_t sk = (fm && IsLiveObject(fm) && oSkel >= 0) ? ReadU32Local(fm + oSkel) : 0;
        static uintptr_t s_brutSkel = 0;
        uintptr_t brutSkel = CachedObjByName(s_brutSkel, "TR_Bruticus_ROBO_p.SkelMesh.RB_Bruticus_SKEL");
        bool hasBrutMesh = (sk && brutSkel && sk == brutSkel);
        if (!isBrut || !hasBrutMesh) {
            RepairClientBruticusPawn(boss, now);
        } else {
            g_clientBrutRepairTries = 0;
            EnsureBruticusVisible(boss);
        }
    }
    static uintptr_t s_logged = 0;
    if (s_logged != boss) {
        s_logged = boss;
        uintptr_t rf = (oRf >= 0) ? ReadU32Local(boss + oRf) : 0;
        uintptr_t fm = (rf && IsLiveObject(rf) && oFormMesh >= 0) ? ReadU32Local(rf + oFormMesh) : 0;
        uintptr_t sk = (fm && IsLiveObject(fm) && oSkel >= 0) ? ReadU32Local(fm + oSkel) : 0;
        char skName[96] = "none";
        if (sk && IsLiveObject(sk)) ObjName(sk, skName, sizeof skName);
        Log("boss: client sees the boss pawn %08X (phase %u, Bruticus=%d, isLocal=%d, robot mesh %08X %s)",
            (unsigned)boss, (unsigned)bp.phase, isBrut ? 1 : 0, (boss == local) ? 1 : 0, (unsigned)fm, skName);
    }
}

static uint32_t QteNextRand(uint32_t& s)
{
    if (!s) s = 0x6D2B79F5u;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

static void QteRollNextPrompt(BossState& b, int avoidKey)
{
    int k = (int)(QteNextRand(b.qteRng) % 5u);
    if (k == avoidKey) {
        k = (k + 1 + (int)(QteNextRand(b.qteRng) % 4u)) % 5;
    }
    b.qteTargetKey = k;
    b.qtePromptMax = 2.40f + (float)(QteNextRand(b.qteRng) % 61u) * 0.01f;
    b.qtePromptRemain = b.qtePromptMax;
}

static void UpdateLocalGrabEscapeQte(DWORD now)
{
    const float dt = g_boss.lastQteTick
        ? std::min(std::max((float)(now - g_boss.lastQteTick) * 0.001f, 0.0f), 0.1f)
        : 0.016f;
    g_boss.lastQteTick = now;

    if (g_boss.qteMsgSec > 0.0f) g_boss.qteMsgSec = std::max(0.0f, g_boss.qteMsgSec - dt);
    if (g_boss.qteWrongFlashSec > 0.0f) g_boss.qteWrongFlashSec = std::max(0.0f, g_boss.qteWrongFlashSec - dt);

    const bool cooldown = (now < g_boss.qteEscapeCooldownUntil);
    const bool grabbed = !cooldown && BossModeLocalIsGrabbedHunter(nullptr);
    if (!grabbed) {
        g_boss.qteActive = false;
        g_boss.qteProgress = 0.0f;
        g_boss.qteWrongFlashSec = 0.0f;
        g_boss.qteWrongKey = -1;
        g_boss.qteIdleSec = 0.0f;
        for (int i = 0; i < 5; ++i) g_boss.qtePrevDown[i] = false;
        for (int i = 0; i < 4; ++i) g_boss.qteStickActive[i] = false;
        return;
    }

    int effLx = 0, effLy = 0;
    unsigned effBtns = 0;
    XINPUT_GAMEPAD gp = {};
    if (VRGetPad(gp)) {
        effLx = gp.sThumbLX;
        effLy = gp.sThumbLY;
        effBtns |= gp.wButtons;
    }
    if ((now - g_boss.padTick) <= 250u) {
        if (abs(g_boss.padLx) > abs(effLx)) effLx = g_boss.padLx;
        if (abs(g_boss.padLy) > abs(effLy)) effLy = g_boss.padLy;
        effBtns |= g_boss.padButtons;
    }

    if (effLy > 17000 && abs(effLy) * 4 > abs(effLx) * 5) g_boss.qteStickActive[0] = true;
    else if (effLy < 9000) g_boss.qteStickActive[0] = false;

    if (effLx < -17000 && abs(effLx) * 4 > abs(effLy) * 5) g_boss.qteStickActive[1] = true;
    else if (effLx > -9000) g_boss.qteStickActive[1] = false;

    if (effLy < -17000 && abs(effLy) * 4 > abs(effLx) * 5) g_boss.qteStickActive[2] = true;
    else if (effLy > -9000) g_boss.qteStickActive[2] = false;

    if (effLx > 17000 && abs(effLx) * 4 > abs(effLy) * 5) g_boss.qteStickActive[3] = true;
    else if (effLx < 9000) g_boss.qteStickActive[3] = false;

    bool down[5] = {};
    down[0] = ((GetAsyncKeyState('W') & 0x8000) != 0) || ((GetAsyncKeyState(VK_UP) & 0x8000) != 0) ||
              ((effBtns & XINPUT_GAMEPAD_DPAD_UP) != 0) || g_boss.qteStickActive[0];
    down[1] = ((GetAsyncKeyState('A') & 0x8000) != 0) || ((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0) ||
              ((effBtns & XINPUT_GAMEPAD_DPAD_LEFT) != 0) || g_boss.qteStickActive[1];
    down[2] = ((GetAsyncKeyState('S') & 0x8000) != 0) || ((GetAsyncKeyState(VK_DOWN) & 0x8000) != 0) ||
              ((effBtns & XINPUT_GAMEPAD_DPAD_DOWN) != 0) || g_boss.qteStickActive[2];
    down[3] = ((GetAsyncKeyState('D') & 0x8000) != 0) || ((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0) ||
              ((effBtns & XINPUT_GAMEPAD_DPAD_RIGHT) != 0) || g_boss.qteStickActive[3];
    down[4] = ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0) || ((effBtns & XINPUT_GAMEPAD_A) != 0);

    if (!g_boss.qteActive) {
        g_boss.qteActive = true;
        g_boss.qteProgress = 0.0f;
        g_boss.qteWrongFlashSec = 0.0f;
        g_boss.qteWrongKey = -1;
        g_boss.qteIdleSec = 0.0f;
        g_boss.qteRng = now ^ (GetCurrentProcessId() * 2654435761u) ^ (++g_boss.qteGrabSeq * 0x9E3779B9u) ^
                        (uint32_t)g_boss.grabVictimHash;
        QteRollNextPrompt(g_boss, -1);
        for (int i = 0; i < 5; ++i) g_boss.qtePrevDown[i] = down[i];
        return;
    }

    int edgeCount = 0;
    int firstEdgeKey = -1;
    for (int i = 0; i < 5; ++i) {
        const bool edge = down[i] && !g_boss.qtePrevDown[i];
        g_boss.qtePrevDown[i] = down[i];
        if (edge) {
            if (firstEdgeKey < 0) firstEdgeKey = i;
            ++edgeCount;
        }
    }

    if (edgeCount == 1 && firstEdgeKey == g_boss.qteTargetKey) {
        g_boss.qteProgress = std::min(1.0f, g_boss.qteProgress + 0.135f);
        g_boss.qteIdleSec = 0.0f;
        g_boss.qteWrongFlashSec = 0.0f;
        g_boss.qteWrongKey = -1;
        QteRollNextPrompt(g_boss, g_boss.qteTargetKey);
        if (VRIsRunning()) { VRBuzz(0, 0.35f, 0.04f); VRBuzz(1, 0.35f, 0.04f); }
        VRSound(kSndBeep);
    } else if (edgeCount >= 1) {
        g_boss.qteProgress = std::max(0.0f, g_boss.qteProgress - 0.055f);
        g_boss.qteWrongFlashSec = 0.25f;
        g_boss.qteWrongKey = (edgeCount == 1) ? firstEdgeKey : -1;
        g_boss.qteIdleSec = 0.0f;
        QteRollNextPrompt(g_boss, g_boss.qteTargetKey);
        if (VRIsRunning()) { VRBuzz(0, 0.60f, 0.07f); VRBuzz(1, 0.60f, 0.07f); }
        VRSound(kSndBack);
    } else {
        g_boss.qteIdleSec += dt;
        if (g_boss.qteIdleSec > 1.00f) {
            g_boss.qteProgress = std::max(0.0f, g_boss.qteProgress - 0.045f * dt);
        }
        g_boss.qtePromptRemain -= dt;
        if (g_boss.qtePromptRemain <= 0.0f) {
            g_boss.qteProgress = std::max(0.0f, g_boss.qteProgress - 0.02f);
            QteRollNextPrompt(g_boss, g_boss.qteTargetKey);
        }
    }

    if (g_boss.qteProgress >= 1.0f) {
        const uint32_t selfHash = LocalPlayerNameHash();
        Log("boss: local Hunter QTE break free! (hash=%08X host=%d)", selfHash, g_boss.hostActive ? 1 : 0);
        g_boss.qteActive = false;
        g_boss.qteProgress = 0.0f;
        g_boss.qteWrongFlashSec = 0.0f;
        g_boss.qteWrongKey = -1;
        g_boss.qteMsgSec = 1.6f;
        g_boss.qteEscapeCooldownUntil = now + 2000u;
        if (VRIsRunning()) { VRBuzz(0, 0.90f, 0.15f); VRBuzz(1, 0.90f, 0.15f); }
        VRSound(kSndPop);
        if (g_boss.hostActive) {
            if (g_boss.grabVictimHash == selfHash || g_boss.dbgGrabOverride) {
                g_boss.grabVictimHash = 0;
                g_boss.grabStaggerDmg = 0.0f;
                g_boss.forceReleaseGrab = true;
                g_boss.cdGrab = 5.0f;
            }
        } else {
            NetPublishClientBossEscape(selfHash);
        }
    }
}

void BossModeTick()
{
    if (!g_boss.hostActive && !NetIsMultiplayerSession() && !g_boss.clientActive &&
        !g_boss.clientGrabIgnMoveSaved && !g_boss.dbgGrabOverride) {
        return;
    }
    DWORD now = GetTickCount();
    UpdateLocalGrabEscapeQte(now);
    if (!g_boss.hostActive) {
        uintptr_t cpc = CameraPlayerController();
        if (cpc && IsLiveObject(cpc) && EngineIsNetworkClient(cpc)) {
            BossModeClientTick(cpc, now);
        } else if (g_boss.clientGrabIgnMoveSaved) {
            static int oIgnMoveDisc = -2;
            if (oIgnMoveDisc == -2) oIgnMoveDisc = PropOffset("Engine.PlayerController.bIgnoreMoveInput");
            if (cpc && IsLiveObject(cpc) && oIgnMoveDisc >= 0)
                *(volatile uint8_t*)(cpc + oIgnMoveDisc) = g_boss.clientGrabOrigIgnMove;
            g_boss.clientGrabIgnMoveSaved = false;
            g_boss.clientGrabbedPawn = 0;
        }
        return;
    }
    const DWORD tickMs = (g_boss.grabVictimHash != 0) ? 24u : 80u;
    if (now - g_boss.lastTick < tickMs) return;
    g_boss.lastTick = now;

    const float cdDt = g_boss.lastCdTick ? std::min(std::max((float)(now - g_boss.lastCdTick) * 0.001f, 0.0f), 0.1f) : 0.0f;
    g_boss.lastCdTick = now;
    g_boss.cdGrab = std::max(0.0f, g_boss.cdGrab - cdDt);
    if (BodyIsBruticus()) BlockBruticusEquipmentPickup(CameraPlayerController());

    uintptr_t pc = CameraPlayerController();
    if (!pc || !IsLiveObject(pc) || EngineIsNetworkClient(pc)) return;

    // Must be on an MP_* map (never FrontEnd)
    static int oWorldInfo = -2, oGame = -2, oGri = -2, oNextUrl = -2, oRemTime = -2, oRemMin = -2, oStopCd = -2;
    static int oCurCd = -2, oTeams = -2, oPriArr = -2, oTeamScore = -2, oTeamIdx = -2, oAllowResp = -2;
    static int oPcPawn = -2, oPri = -2, oBot = -2, oDel = -2, oActorOwner = -2, oAccel = -2;
    static int oCtrlList = -2, oNextCtrl = -2, oRepAllPawns = -2;
    static uint32_t mStopCd = 0, mAllowResp = 0, mBot = 0, mDel = 0, mRepAllPawns = 0;
    static uintptr_t vsCls = 0, pcCls = 0;
    if (oWorldInfo == -2) {
        oWorldInfo = PropOffset("Engine.Actor.WorldInfo");
        oGame = PropOffset("Engine.WorldInfo.Game");
        oGri = PropOffset("Engine.WorldInfo.GRI");
        oNextUrl = PropOffset("Engine.WorldInfo.NextURL");
        oRemTime = PropOffset("Engine.GameReplicationInfo.RemainingTime");
        oRemMin = PropOffset("Engine.GameReplicationInfo.RemainingMinute");
        oStopCd = PropOffset("Engine.GameReplicationInfo.bStopCountDown", &mStopCd);
        oCurCd = PropOffset("TransGame.TnGameReplicationInfo.CurrentCountdown");
        oTeams = PropOffset("Engine.GameReplicationInfo.Teams");
        oPriArr = PropOffset("Engine.GameReplicationInfo.PRIArray");
        oTeamScore = PropOffset("Engine.TeamInfo.Score");
        oTeamIdx = PropOffset("Engine.TeamInfo.TeamIndex");
        oAllowResp = PropOffset("TransGame.TnTeamInfo._AllowRespawn", &mAllowResp);
        oPcPawn = PropOffset("Engine.Controller.Pawn");
        oPri = PropOffset("Engine.Controller.PlayerReplicationInfo");
        oBot = PropOffset("Engine.PlayerReplicationInfo.bBot", &mBot);
        oDel = PropOffset("Engine.Actor.bDeleteMe", &mDel);
        oActorOwner = PropOffset("Engine.Actor.Owner");
        oAccel = PropOffset("Engine.Actor.Acceleration");
        oCtrlList = PropOffset("Engine.WorldInfo.ControllerList");
        oNextCtrl = PropOffset("Engine.Controller.NextController");
        oRepAllPawns = PropOffset("Engine.PlayerController.bReplicateAllPawns", &mRepAllPawns);
    }
    uintptr_t clsCls = BossCachedClassCls();
    CachedClassByName(vsCls, "TransContent.TnVersusGame", clsCls);
    CachedClassByName(pcCls, "Engine.PlayerController", clsCls);
    if (oWorldInfo < 0 || oGame < 0 || oGri < 0) return;
    if (EngineInServerTravel()) return;
    uintptr_t wi = ReadU32Local(pc + oWorldInfo);
    if (!wi || !IsLiveObject(wi)) return;
    if (oNextUrl >= 0) {
        FStrRaw nu = {};
        if (ReadMem(wi + oNextUrl, &nu, sizeof(nu)) && nu.data && nu.num > 1) return;
    }
    uintptr_t worldOuter = OutermostPkg(wi);
    char lvlName[96] = "";
    if (worldOuter) ObjName(worldOuter, lvlName, sizeof(lvlName));
    if (!_stricmp(lvlName, "UI_FrontEnd_m") || _strnicmp(lvlName, "MP_", 3) != 0) {
        if (g_boss.phase != kBossOff || g_boss.endGameSent || g_boss.autoTravelSent) {
            g_boss.phase = kBossOff;
            g_boss.endGameSent = false;
            g_boss.autoTravelSent = false;
            g_boss.endGameTick = 0;
            g_boss.armorIntactMask = kArmorFullMask;
            g_boss.armorStageMask = 0;
            g_boss.spawnedChunkMask = 0;
            BodyClearArmorChunks(false);
            VrNetBossPkt offPkt = {};
            offPkt.magic = kVrBossMagic;
            offPkt.version = 2;
            offPkt.seq = ++g_boss.seq;
            offPkt.phase = kBossOff;
            NetPublishBossState(offPkt);
            NetClearBossState();
        }
        return;
    }

    uintptr_t game = ReadU32Local(wi + oGame);
    uintptr_t gri = ReadU32Local(wi + oGri);
    if (!game || !IsLiveObject(game) || !gri || !IsLiveObject(gri)) return;
    if (!vsCls || !IsA(game, vsCls)) return;

    char gameNm[64] = "";
    char pcNm[64] = "";
    ObjName(game, gameNm, sizeof(gameNm));
    ObjName(pc, pcNm, sizeof(pcNm));
    if (game != g_boss.lastGame || gri != g_boss.lastGri || wi != g_boss.lastWi ||
        pc != g_boss.lastLocalPc ||
        _stricmp(gameNm, g_boss.lastGameName) != 0 ||
        _stricmp(pcNm, g_boss.lastPcName) != 0) {
        g_boss.lastGame = game;
        g_boss.lastGri = gri;
        g_boss.lastWi = wi;
        g_boss.lastLocalPc = pc;
        snprintf(g_boss.lastGameName, sizeof(g_boss.lastGameName), "%s", gameNm);
        snprintf(g_boss.lastPcName, sizeof(g_boss.lastPcName), "%s", pcNm);
        g_boss.phase = kBossWaiting;
        g_boss.bossLockedForRound = false;
        g_boss.waitStartTick = now;
        g_boss.bossSpawnedAsBruticus = false;
        g_boss.bossPlacedSafe = false;
        g_boss.pendingBrutPawn = 0;
        g_boss.pendingBrutAt = 0;
        g_boss.endGameSent = false;
        g_boss.autoTravelSent = false;
        g_boss.endGameTick = 0;
        g_boss.spawnAttempts = 0;
        g_boss.lastSpawnAttemptTick = 0;
        g_boss.bossPC = 0;
        g_boss.bossNameHash = 0;
        g_boss.lastBossPawn = 0;
        g_validateBpPatchLogs = 0;
        g_canSerAllowLogs = 0;
        g_boss.armorIntactMask = kArmorFullMask;
        g_boss.armorStageMask = 0;
        g_boss.spawnedChunkMask = 0;
        BodyClearArmorChunks(false);
        g_boss.curPlateMaxHp = kPlateMaxHp;
        g_boss.scaledHunters = 0;
        g_boss.scaledPawn = 0;
        for (int i = 0; i < kArmorPlateCount; ++i) g_boss.plateHp[i] = kPlateMaxHp;
        g_boss.heldHunterPawn = 0;
        g_boss.grabVictimHash = 0;
        g_boss.grabHoldSec = 0.0f;
        g_boss.grabStaggerDmg = 0.0f;
        g_boss.cdGrab = 0.0f;
        g_boss.forceReleaseGrab = false;
        g_boss.cdUnstuck = 0.0f;
        g_boss.stuckAccumSec = 0.0f;
        g_boss.dbgForceKill = false;
        g_boss.dbgForceTimeout = false;
        g_boss.dbgForceUnstuck = false;
        g_roundCount = (g_roundCount < 255) ? (uint8_t)(g_roundCount + 1) : 1;
        const std::string hostUrl = NetGetCurrentHostUrl();
        g_boss.rotationMode = (NetGetHostOptions().bossSelection != 0) || ParseUrlFlag(hostUrl, "BossRot");
        const int urlSec = ParseUrlInt(hostUrl, "TimeLimit", 0);
        if (urlSec >= 60 && urlSec <= 14400) g_boss.durationSec = urlSec;
        NetClearClientBossGrab();
        Log("boss: new match instance %08X on %s (round=%u rot=%d dur=%ds)",
            (unsigned)game, lvlName, (unsigned)g_roundCount, g_boss.rotationMode ? 1 : 0, g_boss.durationSec);
    }
    if (g_boss.phase == kBossOff) return;

    if (!EngineBruticusLoaded()) {
        if (!EnginePreloadBruticus(true)) return;
    }

    // Collect live human PlayerControllers O(players) via WorldInfo.ControllerList -> NextController
    // (reliable for both local Host and remote Clients; PRI.Owner is often 0 on remote Clients in TFOC).
    struct HumanEntry { uintptr_t pc; uint32_t hash; char name[24]; };
    std::vector<HumanEntry> humans;
    auto hasHumanPc = [&](uintptr_t cand) -> bool {
        for (const auto& e : humans) if (e.pc == cand) return true;
        return false;
    };
    if (oCtrlList >= 0 && oNextCtrl >= 0) {
        int cGuard = 0;
        for (uintptr_t c = ReadU32Local(wi + oCtrlList); c && cGuard < 64; c = ReadU32Local(c + oNextCtrl), ++cGuard) {
            if (!IsLiveObject(c)) break;
            if (oDel >= 0 && mDel && (ReadU32Local(c + oDel) & mDel)) continue;
            if (pcCls && !IsA(c, pcCls)) continue;
            uintptr_t pri = (oPri >= 0) ? ReadU32Local(c + oPri) : 0;
            if (pri && IsLiveObject(pri) && oBot >= 0 && mBot && (ReadU32Local(pri + oBot) & mBot)) continue;
            if (hasHumanPc(c)) continue;
            HumanEntry he = { c, HashPriName(pri), "" };
            ReadPriNameAscii(pri, he.name, sizeof(he.name));
            humans.push_back(he);
        }
    }
    if (oPriArr >= 0 && oActorOwner >= 0) {
        TArrRaw pArr = {};
        if (ReadMem(gri + oPriArr, &pArr, sizeof(pArr)) && pArr.data >= 0x10000 && pArr.num <= 32) {
            for (uint32_t i = 0; i < pArr.num; ++i) {
                uintptr_t pri = ReadU32Local(pArr.data + i * 4);
                if (!pri || !IsLiveObject(pri)) continue;
                if (oBot >= 0 && mBot && (ReadU32Local(pri + oBot) & mBot)) continue;
                uintptr_t hpc = ReadU32Local(pri + oActorOwner);
                if (!hpc || !IsLiveObject(hpc)) continue;
                if (pcCls && !IsA(hpc, pcCls)) continue;
                if (hasHumanPc(hpc)) continue;
                HumanEntry he = { hpc, HashPriName(pri), "" };
                ReadPriNameAscii(pri, he.name, sizeof(he.name));
                humans.push_back(he);
            }
        }
    }
    if (humans.empty()) {
        uintptr_t selfPri = (oPri >= 0) ? ReadU32Local(pc + oPri) : 0;
        HumanEntry he = { pc, HashPriName(selfPri), "" };
        ReadPriNameAscii(selfPri, he.name, sizeof(he.name));
        humans.push_back(he);
    }
    // Ensure UE3 ServerReplicateActors always replicates Bruticus and all Hunters to every connected client.
    if (oRepAllPawns >= 0 && mRepAllPawns) {
        for (const auto& h : humans) {
            if (!h.pc || !IsLiveObject(h.pc)) continue;
            uint32_t rv = ReadU32Local(h.pc + oRepAllPawns);
            if (!(rv & mRepAllPawns)) {
                rv |= mRepAllPawns;
                memcpy((void*)(h.pc + oRepAllPawns), &rv, 4);
            }
        }
    }

    // Lock Boss PC during Waiting (wait up to 6s in Boss Rotation for clients to finish ServerTravel)
    bool waitingForRotationPeers = false;
    if (g_boss.phase == kBossWaiting && !g_boss.bossLockedForRound) {
        if (!g_boss.rotationMode) {
            g_boss.bossPC = pc;
            g_boss.bossNameHash = humans[0].hash;
            for (const auto& h : humans) if (h.pc == pc) { g_boss.bossNameHash = h.hash; break; }
            g_boss.bossLockedForRound = true;
        } else {
            bool allReturned = !g_prevRoundPlayerHashes.empty();
            for (uint32_t ph : g_prevRoundPlayerHashes) {
                if (!ph) continue;
                bool found = false;
                for (const auto& h : humans) if (h.hash == ph) { found = true; break; }
                if (!found) { allReturned = false; break; }
            }
            const bool timedOut = (now - g_boss.waitStartTick >= 6000u);
            if (!allReturned && !timedOut && !g_prevRoundPlayerHashes.empty()) {
                waitingForRotationPeers = true;
            } else {
                std::vector<HumanEntry> sorted = humans;
                std::sort(sorted.begin(), sorted.end(), [](const HumanEntry& a, const HumanEntry& b) {
                    if (a.hash != b.hash) return a.hash < b.hash;
                    return a.pc < b.pc;
                });
                auto alreadyServed = [&](uint32_t h) {
                    return h && std::find(g_servedBossHashes.begin(), g_servedBossHashes.end(), h) != g_servedBossHashes.end();
                };
                int pick = -1;
                for (int i = 0; i < (int)sorted.size(); ++i) {
                    if (!alreadyServed(sorted[i].hash) && (sorted.size() <= 1 || sorted[i].hash != g_lastRoundBossHash)) {
                        pick = i; break;
                    }
                }
                if (pick < 0) {
                    g_servedBossHashes.clear();
                    for (int i = 0; i < (int)sorted.size(); ++i) {
                        if (sorted.size() <= 1 || sorted[i].hash != g_lastRoundBossHash) { pick = i; break; }
                    }
                }
                if (pick < 0) pick = 0;
                const HumanEntry& chosen = sorted[pick];
                g_boss.bossPC = chosen.pc;
                g_boss.bossNameHash = chosen.hash;
                if (chosen.hash) {
                    g_servedBossHashes.push_back(chosen.hash);
                    g_lastRoundBossHash = chosen.hash;
                }
                g_boss.bossLockedForRound = true;
                Log("boss: rotation round %u selected boss '%s' (hash=%08X, humans=%zu, allReturned=%d)",
                    (unsigned)g_roundCount, chosen.name[0] ? chosen.name : "?",
                    chosen.hash, humans.size(), allReturned ? 1 : 0);
            }
        }
    }

    // Check if the chosen Boss is still connected
    bool bossPresent = false;
    for (const auto& h : humans) {
        if (h.pc == g_boss.bossPC) {
            bossPresent = true;
            if (!g_boss.bossNameHash && h.hash) g_boss.bossNameHash = h.hash;
            break;
        }
    }

    // Keep track of participants for early-return detection next round
    if (g_boss.phase == kBossActive) {
        g_prevRoundPlayerHashes.clear();
        for (const auto& h : humans) if (h.hash) g_prevRoundPlayerHashes.push_back(h.hash);
    }

    // Team objs needed both for spawn rules and boss-disconnect forfeit
    uintptr_t teamObjs[2] = {};
    if (oTeams >= 0 && oTeamIdx >= 0) {
        TArrRaw tArr = {};
        if (ReadMem(gri + oTeams, &tArr, sizeof(tArr)) && tArr.data >= 0x10000 && tArr.num <= 8) {
            for (uint32_t i = 0; i < tArr.num; ++i) {
                uintptr_t ti = ReadU32Local(tArr.data + i * 4);
                if (!ti || !IsLiveObject(ti)) continue;
                int32_t idx = -1;
                if (ReadMem(ti + oTeamIdx, &idx, 4) && (idx == 0 || idx == 1)) teamObjs[idx] = ti;
            }
        }
    }

    bool bossDisconnectedMidRound = false;
    if (!bossPresent) {
        if (g_boss.phase == kBossActive && g_boss.bossLockedForRound) {
            bossDisconnectedMidRound = true;
        } else if (!waitingForRotationPeers) {
            g_boss.bossPC = pc;
            for (const auto& h : humans) if (h.pc == pc) { g_boss.bossNameHash = h.hash; break; }
        }
    }

    // 1 vs 4 Team Assignment: Boss -> Team 1 (Decepticons), Hunters -> Team 0 (Autobots)
    bool bossTeamSettled = !waitingForRotationPeers && bossPresent;
    if (!waitingForRotationPeers && !bossDisconnectedMidRound) {
        for (const auto& h : humans) {
            int wantTeam = (h.pc == g_boss.bossPC) ? 1 : 0;
            int curT = ForceTeam(h.pc, wantTeam);
            if (h.pc == g_boss.bossPC && curT != 1) bossTeamSettled = false;
        }
    }

    if (oAllowResp >= 0 && mAllowResp) {
        if (teamObjs[1]) {
            uint32_t v = ReadU32Local(teamObjs[1] + oAllowResp);
            bool wantBossRespawn = (g_boss.phase == kBossWaiting && !g_boss.bossSpawnedAsBruticus);
            if (wantBossRespawn && !(v & mAllowResp)) {
                uint32_t nv = v | mAllowResp;
                memcpy((void*)(teamObjs[1] + oAllowResp), &nv, 4);
            } else if (!wantBossRespawn && (v & mAllowResp)) {
                uint32_t nv = v & ~mAllowResp;
                memcpy((void*)(teamObjs[1] + oAllowResp), &nv, 4);
            }
        }
        if (teamObjs[0]) {
            uint32_t v = ReadU32Local(teamObjs[0] + oAllowResp);
            if (!(v & mAllowResp)) { uint32_t nv = v | mAllowResp; memcpy((void*)(teamObjs[0] + oAllowResp), &nv, 4); }
        }
    }

    // Fast-forward countdown once Boss selected & teams settled, and spawn Boss as Bruticus
    if (g_boss.phase == kBossWaiting && !g_boss.bossSpawnedAsBruticus) {
        if (waitingForRotationPeers) {
            if (oCurCd >= 0) {
                int32_t cd = 0;
                if (ReadMem(gri + oCurCd, &cd, 4) && cd <= 2) {
                    int32_t holdCd = 6;
                    memcpy((void*)(gri + oCurCd), &holdCd, 4);
                }
            }
        } else {
            if (oCurCd >= 0) {
                int32_t cd = 0;
                if (ReadMem(gri + oCurCd, &cd, 4) && cd > 2 && cd < 60) {
                    int32_t fastCd = 1;
                    memcpy((void*)(gri + oCurCd), &fastCd, 4);
                }
            }
            if (bossTeamSettled && g_boss.spawnAttempts < 12 &&
                (g_boss.lastSpawnAttemptTick == 0 || now - g_boss.lastSpawnAttemptTick >= 1000)) {
                int initHunters = 0;
                for (const auto& h : humans) if (h.pc != g_boss.bossPC) ++initHunters;
                const int effInit = std::max(1, initHunters);
                if (effInit != g_boss.scaledHunters) ApplyBossHunterScaling(0, effInit);
                int sp = TrySpawnBossAsBruticus(game, wi, g_boss.bossPC);
                if (sp == 1) {
                    uintptr_t spPawn = (oPcPawn >= 0) ? ReadU32Local(g_boss.bossPC + oPcPawn) : 0;
                    ApplyBossHunterScaling(spPawn, std::max(1, initHunters));
                    g_boss.bossSpawnedAsBruticus = true;
                    g_boss.phase = kBossActive;
                    g_boss.matchStartTick = now;
                    if (oAllowResp >= 0 && mAllowResp && teamObjs[1]) {
                        uint32_t nv = ReadU32Local(teamObjs[1] + oAllowResp) & ~mAllowResp;
                        memcpy((void*)(teamObjs[1] + oAllowResp), &nv, 4);
                    }
                    if (oRemTime >= 0) {
                        int32_t rt = g_boss.durationSec;
                        memcpy((void*)(gri + oRemTime), &rt, 4);
                        if (oRemMin >= 0) memcpy((void*)(gri + oRemMin), &rt, 4);
                    }
                    if (oStopCd >= 0 && mStopCd) {
                        uint32_t sv = ReadU32Local(gri + oStopCd) & ~mStopCd;
                        memcpy((void*)(gri + oStopCd), &sv, 4);
                    }
                    Log("boss: match ACTIVE (duration=%d s, humans=%zu, round=%u)",
                        g_boss.durationSec, humans.size(), (unsigned)g_roundCount);
                } else if (sp < 0) {
                    g_boss.lastSpawnAttemptTick = now;
                    ++g_boss.spawnAttempts;
                }
            }
        }
    }

    uintptr_t bossPawn = (bossPresent && g_boss.bossPC && oPcPawn >= 0) ? ReadU32Local(g_boss.bossPC + oPcPawn) : 0;
    if (bossPawn && !IsLiveObject(bossPawn)) bossPawn = 0;
    g_boss.lastBossPawn = bossPawn;
    if (g_boss.bossSpawnedAsBruticus && bossPawn) {
        EnsureBossTakeDamageHook(bossPawn);
        if (now - g_boss.matchStartTick < 3000u) EnsureBruticusVisible(bossPawn);
        if (g_boss.bossPlacedSafe) BossJumpPadLaunch(bossPawn, wi);
        if (g_boss.phase == kBossActive) {
            float acc[3] = {};
            bool wantMove = (oAccel >= 0 && ReadMem(bossPawn + oAccel, acc, 12)) &&
                            ((acc[0] * acc[0] + acc[1] * acc[1]) > 2500.0f);
            if (!wantMove && g_boss.bossPC == pc) {
                wantMove = (GetAsyncKeyState('W') & 0x8000) || (GetAsyncKeyState('A') & 0x8000) ||
                           (GetAsyncKeyState('S') & 0x8000) || (GetAsyncKeyState('D') & 0x8000);
            }
            const float uDt = g_boss.lastUnstuckStepTick
                ? std::min(std::max((float)(now - g_boss.lastUnstuckStepTick) * 0.001f, 0.0f), 0.25f)
                : 0.08f;
            g_boss.lastUnstuckStepTick = now;
            const bool doForce = g_boss.dbgForceUnstuck;
            g_boss.dbgForceUnstuck = false;
            UpdateAutoUnstuck(bossPawn, wi, uDt, wantMove, doForce);
            SyncDroppedArmorChunks(bossPawn, g_roundCount, g_boss.armorStageMask);
        }
    }
    BodyPruneArmorChunks();
    if (g_boss.bossSpawnedAsBruticus) {
        if (g_boss.bossPC) BlockBruticusEquipmentPickup(g_boss.bossPC);
        if (bossPawn) {
            StripBruticusActiveItems(bossPawn, now);
            // Host Bruticus MP hitbox watchdog: never let CollisionRadius drop below 250 uu.
            static DWORD s_lastColChkAt = 0;
            if (now - s_lastColChkAt >= 500u) {
                s_lastColChkAt = now;
                static int oColCompW = -2, oCylRW = -2, oCylHW = -2;
                if (oColCompW == -2) {
                    oColCompW = PropOffset("Engine.Actor.CollisionComponent");
                    oCylRW = PropOffset("Engine.CylinderComponent.CollisionRadius");
                    oCylHW = PropOffset("Engine.CylinderComponent.CollisionHeight");
                }
                if (oColCompW >= 0 && oCylRW >= 0) {
                    uintptr_t cc = ReadU32Local(bossPawn + oColCompW);
                    if (cc && IsLiveObject(cc)) {
                        float curR = ReadF32Local(cc + oCylRW, 260.0f);
                        float curH = (oCylHW >= 0) ? ReadF32Local(cc + oCylHW, 620.0f) : 620.0f;
                        if (isfinite(curR) && curR > 1.0f && curR < 250.0f) {
                            EngineSetPawnCollisionSize(bossPawn, 260.0f, (isfinite(curH) && curH >= 200.0f) ? curH : 620.0f);
                            Log("boss: restored Bruticus MP CollisionRadius %.1f -> 260.0 uu", curR);
                        }
                    }
                }
            }
        }
        // Host-authoritative Bruticus flamethrower cone burn vs MP Hunters (TnWeaponBruticusFlameThrower is SP-only)
        static DWORD s_lastBurnAt = 0;
        float fOrig[3] = {}, fDir[3] = {};
        if (g_boss.phase == kBossActive && bossPawn && (now - s_lastBurnAt >= 200u) &&
            BodyIsBruticusFiringFlame(fOrig, fDir)) {
            s_lastBurnAt = now;
            static int oLocBurn = -2;
            if (oLocBurn == -2) oLocBurn = PropOffset("Engine.Actor.Location");
            if (oLocBurn >= 0) {
                for (const auto& h : humans) {
                    if (h.pc == g_boss.bossPC) continue;
                    uintptr_t hpawn = (oPcPawn >= 0) ? ReadU32Local(h.pc + oPcPawn) : 0;
                    if (!hpawn || !IsLiveObject(hpawn) || hpawn == bossPawn) continue;
                    float hl[3] = {};
                    if (!ReadMem(hpawn + oLocBurn, hl, 12)) continue;
                    float dx = hl[0] - fOrig[0], dy = hl[1] - fOrig[1], dz = hl[2] - fOrig[2];
                    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
                    if (dist < 10.0f || dist > 1100.0f) continue;
                    float dot = (dx * fDir[0] + dy * fDir[1] + dz * fDir[2]) / dist;
                    if (dot < 0.88f) continue; // ~28 deg half-cone
                    float mom[3] = { fDir[0] * 120.0f, fDir[1] * 120.0f, 40.0f };
                    EngineTakeDamage(hpawn, g_boss.bossPC, bossPawn, 0, hl, mom, 15.0f, 0);
                }
            }
        }
    }

    // If a Client is Bruticus (Boss Rotation), relay their authenticated grab state into Host state
    if (g_boss.phase == kBossActive && g_boss.bossPC != pc && !g_boss.dbgGrabOverride) {
        uint32_t cgBoss = 0, cgVic = 0;
        float cgPos[3] = {};
        bool cgAct = false;
        if (NetGetClientBossGrab(cgBoss, cgVic, cgPos, cgAct) && cgBoss && cgBoss == g_boss.bossNameHash) {
            if (cgAct && !g_boss.forceReleaseGrab) {
                if (g_boss.grabVictimHash != cgVic) g_boss.grabStaggerDmg = 0.0f;
                g_boss.grabVictimHash = cgVic;
                memcpy(g_boss.grabPos, cgPos, 12);
            } else if (!cgAct) {
                g_boss.grabVictimHash = 0;
                g_boss.grabStaggerDmg = 0.0f;
                g_boss.forceReleaseGrab = false;
            }
        } else if (g_boss.grabVictimHash != 0) {
            g_boss.grabVictimHash = 0;
            g_boss.grabStaggerDmg = 0.0f;
            g_boss.forceReleaseGrab = false;
        }
    }

    float hp = 0.0f, hpMax = 5800.0f, sh = 0.0f, shMax = 800.0f;
    bool bossHpValid = false;
    if (g_boss.bossSpawnedAsBruticus && bossPawn) {
        bossHpValid = ReadBossHealth(bossPawn, hp, hpMax, sh, shMax);
    }

    int timeLeft = g_boss.durationSec;
    if (g_boss.phase == kBossActive) {
        int elapsed = (int)((now - g_boss.matchStartTick) / 1000u);
        timeLeft = std::max(0, g_boss.durationSec - elapsed);
        if (oRemTime >= 0) {
            int32_t griRt = -1;
            if (ReadMem(gri + oRemTime, &griRt, 4) && griRt > 0 && griRt <= g_boss.durationSec) {
                timeLeft = griRt;
            }
        }
    } else if (g_boss.phase == kBossHuntersWin || g_boss.phase == kBossBruticusWin) {
        timeLeft = 0;
    }

    int huntersAlive = 0, huntersTotal = 0;
    for (const auto& h : humans) {
        if (h.pc == g_boss.bossPC) continue;
        ++huntersTotal;
        uintptr_t hpawn = (oPcPawn >= 0) ? ReadU32Local(h.pc + oPcPawn) : 0;
        float hHp = 0.0f, hHpMax = 0.0f, hSh = 0.0f, hShMax = 0.0f;
        if (hpawn && ReadBossHealth(hpawn, hHp, hHpMax, hSh, hShMax) && hHp > 0.0f) {
            ++huntersAlive;
        }
    }

    if (g_boss.phase == kBossActive && g_boss.bossSpawnedAsBruticus && bossPawn) {
        const int effH = std::max(1, huntersTotal);
        if (effH != g_boss.scaledHunters || bossPawn != g_boss.scaledPawn) {
            ApplyBossHunterScaling(bossPawn, effH);
            ReadBossHealth(bossPawn, hp, hpMax, sh, shMax);
        }
    }

    // Consume Hunter QTE break-free packet on Host (local Host-Bruticus or relayed Boss-Rotation)
    if (g_boss.phase == kBossActive && (g_boss.grabVictimHash != 0 || g_boss.heldHunterPawn != 0)) {
        uint32_t escHash = 0;
        const uint32_t heldHash = (g_boss.heldHunterPawn && IsLiveObject(g_boss.heldHunterPawn))
            ? EnginePawnPlayerNameHash(g_boss.heldHunterPawn) : 0;
        if (NetConsumeClientBossEscape(escHash) &&
            (escHash == g_boss.grabVictimHash || (heldHash && escHash == heldHash))) {
            Log("boss: Hunter %08X broke free via QTE!", escHash);
            g_boss.grabVictimHash = 0;
            g_boss.grabStaggerDmg = 0.0f;
            g_boss.grabHoldSec = 0.0f;
            g_boss.cdGrab = 5.0f;
            g_boss.forceReleaseGrab = true;
            if (g_boss.heldHunterPawn) {
                BossModeUpdateHeldHunter(g_boss.grabPos, nullptr, false);
            } else {
                VrNetBossPkt clr = {};
                if (NetGetBossState(clr)) {
                    clr.flags &= ~kVrBossGrabbing;
                    clr.grabVictimHash = 0;
                    NetPublishBossState(clr);
                }
            }
            if (g_boss.bossPC == pc) {
                if (VRIsRunning()) { VRBuzz(0, 0.90f, 0.20f); VRBuzz(1, 0.90f, 0.20f); }
                VRSound(kSndPop);
            }
        }
    }
    // Host watchdog: never allow stale/dead heldHunterPawn or grabVictimHash to outlive the actual hold
    if (g_boss.phase != kBossActive && (g_boss.grabVictimHash != 0 || g_boss.heldHunterPawn != 0)) {
        g_boss.grabVictimHash = 0;
        g_boss.forceReleaseGrab = true;
        if (g_boss.heldHunterPawn) BossModeUpdateHeldHunter(g_boss.grabPos, nullptr, false);
        else g_boss.forceReleaseGrab = false;
    } else if (g_boss.phase == kBossActive && g_boss.heldHunterPawn != 0) {
        float hCur = 0.0f;
        const bool aliveHeld = IsLiveObject(g_boss.heldHunterPawn) &&
                               (!EngineReadPawnHealth(g_boss.heldHunterPawn, hCur) || hCur > 0.0f);
        const bool holdTimedOut = (g_boss.lastGrabStepTick && (now - g_boss.lastGrabStepTick) > 450u);
        if (!aliveHeld || holdTimedOut) {
            Log("boss: Host watchdog cleared stale grab (pawn=%08X alive=%d timeout=%d)",
                (unsigned)g_boss.heldHunterPawn, aliveHeld ? 1 : 0, holdTimedOut ? 1 : 0);
            g_boss.forceReleaseGrab = true;
            BossModeUpdateHeldHunter(g_boss.grabPos, nullptr, false);
        }
    }

    if (g_boss.phase == kBossActive) {
        bool bossDead = false;
        if (g_boss.dbgForceKill) {
            bossDead = true;
            hp = 0.0f;
            sh = 0.0f;
        } else if (bossDisconnectedMidRound) {
            bossDead = true;
            hp = 0.0f;
            sh = 0.0f;
        } else if (g_boss.bossSpawnedAsBruticus) {
            bool del = (bossPawn && oDel >= 0 && mDel && (ReadU32Local(bossPawn + oDel) & mDel) != 0);
            if (!bossPawn || del || (bossHpValid && hp <= 0.0f)) bossDead = true;
        }

        if (bossDead) {
            if (g_boss.heldHunterPawn) BossModeUpdateHeldHunter(g_boss.grabPos, nullptr, false);
            g_boss.phase = kBossHuntersWin;
            g_boss.heldHunterPawn = 0;
            g_boss.grabVictimHash = 0;
            if (teamObjs[0] && oTeamScore >= 0) { float sc = 999.0f; memcpy((void*)(teamObjs[0] + oTeamScore), &sc, 4); }
            if (teamObjs[1] && oTeamScore >= 0) { float sc = 0.0f; memcpy((void*)(teamObjs[1] + oTeamScore), &sc, 4); }
            if (!g_boss.endGameSent) {
                g_boss.endGameSent = true;
                g_boss.endGameTick = now;
                uintptr_t winPri = 0;
                if (oPri >= 0) {
                    for (const auto& h : humans) if (h.pc != g_boss.bossPC) { winPri = ReadU32Local(h.pc + oPri); break; }
                }
                CallNativeEndGame(game, winPri, bossDisconnectedMidRound ? "BossDisconnected" : "BossKilled");
            }
            Log("boss: HUNTERS WIN — %s!", bossDisconnectedMidRound ? "Boss player disconnected" : "Bruticus defeated");
        } else if (g_boss.dbgForceTimeout || timeLeft == 0) {
            if (g_boss.heldHunterPawn) BossModeUpdateHeldHunter(g_boss.grabPos, nullptr, false);
            g_boss.phase = kBossBruticusWin;
            g_boss.heldHunterPawn = 0;
            g_boss.grabVictimHash = 0;
            timeLeft = 0;
            if (teamObjs[1] && oTeamScore >= 0) { float sc = 999.0f; memcpy((void*)(teamObjs[1] + oTeamScore), &sc, 4); }
            if (teamObjs[0] && oTeamScore >= 0) { float sc = 0.0f; memcpy((void*)(teamObjs[0] + oTeamScore), &sc, 4); }
            if (!g_boss.endGameSent) {
                g_boss.endGameSent = true;
                g_boss.endGameTick = now;
                uintptr_t bossPri = (g_boss.bossPC && oPri >= 0) ? ReadU32Local(g_boss.bossPC + oPri) : 0;
                CallNativeEndGame(game, bossPri, "TimeLimit");
            }
            Log("boss: BRUTICUS WINS — survived the timer!");
        }
    }

    // Return ALL players (host + clients) to the shared Game Lobby (UI_Lobby_m) after MatchOver scoreboard (~12s)
    if (g_boss.endGameSent && !g_boss.autoTravelSent && g_boss.endGameTick && (now - g_boss.endGameTick >= 12000)) {
        if (NetIsHostingServer()) {
            BodyClearArmorChunks(true);
            g_boss.spawnedChunkMask = 0;
            g_boss.autoTravelSent = true;
            const char* lobbyUrl = "UI_Lobby_m?game=TransContent.TnLobbyGame?GameTeamStatus=3?listen";
            Log("boss: MatchOver -> returning all players to Game Lobby (%s)", lobbyUrl);
            GfxQueueServerTravel(lobbyUrl);
        }
    }

    const uint32_t effGrabHash = g_boss.dbgGrabOverride ? g_boss.dbgGrabHash : g_boss.grabVictimHash;
    float fOrig[3] = {}, fDir[3] = {};
    const bool firingFlame = BodyIsBruticusFiringFlame(fOrig, fDir);
    const DWORD pubInterval = (effGrabHash != 0) ? 24u : (firingFlame ? 32u : 150u);
    if (now - g_boss.lastPubTick >= pubInterval || g_boss.phase >= kBossHuntersWin) {
        g_boss.lastPubTick = now;
        VrNetBossPkt pkt = {};
        pkt.magic = kVrBossMagic;
        pkt.version = 2;
        pkt.seq = ++g_boss.seq;
        pkt.phase = g_boss.phase;
        pkt.flags = (uint8_t)((g_boss.rotationMode ? kVrBossRotation : 0) |
                              (effGrabHash != 0 ? kVrBossGrabbing : 0) |
                              (firingFlame ? kVrBossFiringFlame : 0) |
                              (VRBruticusShieldActive() ? kVrBossShieldActive : 0));
        pkt.kickSeq = BodyBruticusKickSeq();
        pkt.timeLeftSec = (uint16_t)std::max(0, std::min(timeLeft, 14400));
        pkt.timeTotalSec = (uint16_t)g_boss.durationSec;
        pkt.bossHp = hp;
        pkt.bossHpMax = hpMax;
        pkt.bossShield = sh;
        pkt.bossShieldMax = shMax;
        pkt.huntersAlive = (uint8_t)std::min(huntersAlive, 16);
        pkt.huntersTotal = (uint8_t)std::min(huntersTotal, 16);
        pkt.armorIntactMask = g_boss.armorIntactMask & kArmorFullMask;
        pkt.armorStageMask = g_boss.armorStageMask & 0x3FFFu;
        pkt.roundCount = g_roundCount;
        uintptr_t bossPri = (bossPresent && g_boss.bossPC && oPri >= 0) ? ReadU32Local(g_boss.bossPC + oPri) : 0;
        ReadPriNameAscii(bossPri, pkt.bossName, sizeof(pkt.bossName));
        if (!pkt.bossName[0]) strcpy_s(pkt.bossName, "Bruticus");
        pkt.bossNameHash = g_boss.bossNameHash ? g_boss.bossNameHash : (bossPawn ? EnginePawnPlayerNameHash(bossPawn) : 0);
        pkt.grabVictimHash = effGrabHash;
        if (effGrabHash != 0) {
            memcpy(pkt.grabPos, g_boss.dbgGrabOverride ? g_boss.dbgGrabPos : g_boss.grabPos, 12);
        } else if (firingFlame) {
            memcpy(pkt.grabPos, fOrig, 12);
            float dlen = sqrtf(fDir[0] * fDir[0] + fDir[1] * fDir[1] + fDir[2] * fDir[2]);
            float nx = dlen > 1e-4f ? (fDir[0] / dlen) : 1.0f;
            float ny = dlen > 1e-4f ? (fDir[1] / dlen) : 0.0f;
            float nz = dlen > 1e-4f ? (fDir[2] / dlen) : 0.0f;
            auto enc = [](float v) -> uint8_t {
                int q = (int)lroundf(v * 127.0f);
                if (q < -127) q = -127;
                if (q > 127) q = 127;
                return (uint8_t)(int8_t)q;
            };
            pkt.reserved[0] = enc(nx);
            pkt.reserved[1] = enc(ny);
            pkt.reserved[2] = enc(nz);
            pkt.reserved[3] = 0xF1u;
        }
        NetPublishBossState(pkt);
    }
}

bool BossModeIsMatchActive()
{
    if (g_boss.hostActive) return (g_boss.phase == kBossWaiting || g_boss.phase == kBossActive);
    VrNetBossPkt bp = {};
    return NetGetBossState(bp) && (bp.phase == kBossWaiting || bp.phase == kBossActive);
}

bool BossModeLocalIsBoss()
{
    if (g_boss.hostActive) {
        uintptr_t pc = CameraPlayerController();
        return g_boss.bossPC != 0 && pc != 0 && g_boss.bossPC == pc;
    }
    VrNetBossPkt bp = {};
    if (!NetGetBossState(bp) || !bp.bossNameHash) return false;
    uint32_t lh = LocalPlayerNameHash();
    return lh != 0 && lh == bp.bossNameHash;
}

uint8_t BossModeArmorIntactMask()
{
    if (!BossModeIsMatchActive()) return kArmorFullMask;
    if (g_boss.hostActive) return g_boss.armorIntactMask & kArmorFullMask;
    VrNetBossPkt bp = {};
    if (NetGetBossState(bp)) return bp.armorIntactMask & kArmorFullMask;
    return kArmorFullMask;
}

uint16_t BossModeArmorStageMask()
{
    if (!BossModeIsMatchActive()) return 0;
    if (g_boss.hostActive) return g_boss.armorStageMask & 0x3FFFu;
    VrNetBossPkt bp = {};
    if (NetGetBossState(bp)) return bp.armorStageMask & 0x3FFFu;
    return 0;
}

bool BossModeCanGrabHunters()
{
    return BossModeIsMatchActive() && BossModeLocalIsBoss() &&
           g_boss.phase == kBossActive && g_boss.cdGrab <= 0.0f && g_boss.heldHunterPawn == 0;
}

bool BossModeTryGrabHunter(uintptr_t hunterPawn, const float grabPos[3])
{
    if (!BossModeCanGrabHunters() || !hunterPawn || !IsLiveObject(hunterPawn)) return false;
    uint32_t vh = EnginePawnPlayerNameHash(hunterPawn);
    if (!vh) return false;
    g_boss.heldHunterPawn = hunterPawn;
    g_boss.grabVictimHash = vh;
    g_boss.grabHoldSec = 0.0f;
    g_boss.lastGrabStepTick = GetTickCount();
    g_boss.grabStaggerDmg = 0.0f;
    g_boss.forceReleaseGrab = false;
    if (grabPos) memcpy(g_boss.grabPos, grabPos, 12);
    float hp = 0.0f;
    g_boss.grabVictimMaxHp = (EngineReadPawnHealth(hunterPawn, hp) && hp > 10.0f) ? hp : 150.0f;
    if (!g_boss.hostActive) {
        NetPublishClientBossGrab(LocalPlayerNameHash(), g_boss.grabVictimHash, g_boss.grabPos, true);
    }
    Log("boss: VR grabbed Hunter %08X (hash=%08X maxHp=%.0f)",
        (unsigned)hunterPawn, g_boss.grabVictimHash, g_boss.grabVictimMaxHp);
    return true;
}

void BossModeUpdateHeldHunter(const float holdPos[3], const float vel[3], bool stillHeld)
{
    if (!g_boss.heldHunterPawn) {
        if (!stillHeld && g_boss.grabVictimHash != 0) {
            g_boss.grabVictimHash = 0;
            g_boss.grabHoldSec = 0.0f;
            g_boss.grabStaggerDmg = 0.0f;
            g_boss.forceReleaseGrab = false;
            if (g_boss.hostActive) {
                VrNetBossPkt clr = {};
                if (NetGetBossState(clr)) {
                    clr.flags &= ~kVrBossGrabbing;
                    clr.grabVictimHash = 0;
                    NetPublishBossState(clr);
                }
            } else {
                float z[3] = {};
                NetPublishClientBossGrab(LocalPlayerNameHash(), 0, z, false);
            }
        }
        return;
    }
    DWORD now = GetTickCount();
    const float dt = g_boss.lastGrabStepTick
        ? std::min(std::max((float)(now - g_boss.lastGrabStepTick) * 0.001f, 0.0f), 0.1f)
        : 0.016f;
    g_boss.lastGrabStepTick = now;
    g_boss.grabHoldSec += dt;

    uintptr_t hp = g_boss.heldHunterPawn;
    bool valid = IsLiveObject(hp);
    float curHp = 0.0f;
    if (valid && EngineReadPawnHealth(hp, curHp) && curHp <= 0.0f) stillHeld = false;

    if (!valid || !stillHeld || g_boss.forceReleaseGrab) {
        if (valid && vel && !g_boss.forceReleaseGrab) {
            float spd = sqrtf(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]);
            if (spd > 280.0f) {
                float cap = g_boss.grabVictimMaxHp * 0.65f;
                float dmg = std::min(std::max(spd * 0.08f, 35.0f), cap);
                float mom[3] = { vel[0] * 35.0f, vel[1] * 35.0f, vel[2] * 35.0f };
                uintptr_t bossCtrl = CameraPlayerController();
                uintptr_t bossPawn = CameraFirstPersonPawn();
                static uintptr_t s_dtMelee = 0, s_dtDmg = 0;
                uintptr_t dtCls = CachedClassByName(s_dtMelee, "TransGame.TnDamageTypeMelee");
                if (!dtCls) dtCls = CachedClassByName(s_dtDmg, "Engine.DamageType");
                EngineTakeDamage(hp, bossCtrl, bossPawn, 0, g_boss.grabPos, mom, dmg, dtCls);
                Log("boss: VR threw Hunter %08X (spd=%.0f dmg=%.0f cap=%.0f)", (unsigned)hp, spd, dmg, cap);
            }
        } else {
            Log("boss: VR released Hunter %08X (hold=%.2fs forced=%d)",
                (unsigned)hp, g_boss.grabHoldSec, g_boss.forceReleaseGrab ? 1 : 0);
        }
        g_boss.heldHunterPawn = 0;
        g_boss.grabVictimHash = 0;
        g_boss.grabHoldSec = 0.0f;
        g_boss.grabStaggerDmg = 0.0f;
        g_boss.forceReleaseGrab = false;
        g_boss.cdGrab = 5.0f;
        if (g_boss.hostActive) {
            VrNetBossPkt clr = {};
            if (NetGetBossState(clr)) {
                clr.flags &= ~kVrBossGrabbing;
                clr.grabVictimHash = 0;
                NetPublishBossState(clr);
            }
        } else {
            float z[3] = {};
            NetPublishClientBossGrab(LocalPlayerNameHash(), 0, z, false);
        }
        return;
    }

    if (holdPos) {
        memcpy(g_boss.grabPos, holdPos, 12);
        if (!g_boss.hostActive) {
            NetPublishClientBossGrab(LocalPlayerNameHash(), g_boss.grabVictimHash, g_boss.grabPos, true);
        }
    }
}

bool BossModeLocalIsGrabbedHunter(float outPos[3])
{
    if (g_boss.dbgGrabOverride && g_boss.dbgGrabHash) {
        uint32_t lh = LocalPlayerNameHash();
        if (!lh || lh == g_boss.dbgGrabHash) {
            if (outPos) memcpy(outPos, g_boss.dbgGrabPos, 12);
            return true;
        }
    }
    if (BossModeLocalIsBoss()) {
        g_boss.clientGrabbedPawn = 0;
        g_boss.clientGrabStaleUntilClear = false;
        g_boss.clientGrabSmoothValid = false;
        return false;
    }
    VrNetBossPkt bp = {};
    if (!NetGetBossState(bp) || bp.phase != kBossActive || !(bp.flags & kVrBossGrabbing) || !bp.grabVictimHash) {
        g_boss.clientGrabbedPawn = 0;
        g_boss.clientGrabStaleUntilClear = false;
        g_boss.clientGrabSmoothValid = false;
        return false;
    }
    uint32_t lh = LocalPlayerNameHash();
    if (!lh || lh != bp.grabVictimHash) {
        g_boss.clientGrabbedPawn = 0;
        g_boss.clientGrabStaleUntilClear = false;
        g_boss.clientGrabSmoothValid = false;
        return false;
    }
    if (GetTickCount() < g_boss.qteEscapeCooldownUntil) {
        g_boss.clientGrabSmoothValid = false;
        return false;
    }
    uintptr_t lp = CameraFirstPersonPawn();
    if (!lp) lp = CameraPlayerPawn();
    if (!lp || !IsLiveObject(lp)) {
        g_boss.clientGrabSmoothValid = false;
        return false;
    }
    float curHp = 0.0f;
    if (EngineReadPawnHealth(lp, curHp) && curHp <= 0.0f) {
        g_boss.clientGrabStaleUntilClear = true;
        g_boss.clientGrabSmoothValid = false;
        return false;
    }
    if (g_boss.clientGrabbedPawn == 0) {
        g_boss.clientGrabbedPawn = lp;
    } else if (g_boss.clientGrabbedPawn != lp) {
        g_boss.clientGrabStaleUntilClear = true;
        g_boss.clientGrabSmoothValid = false;
        return false;
    }
    if (g_boss.clientGrabStaleUntilClear) {
        g_boss.clientGrabSmoothValid = false;
        return false;
    }
    if (isfinite(bp.grabPos[0]) && isfinite(bp.grabPos[1]) && isfinite(bp.grabPos[2])) {
        const DWORD now = GetTickCount();
        if (!g_boss.clientGrabSmoothValid) {
            memcpy(g_boss.clientGrabSmoothPos, bp.grabPos, 12);
            g_boss.clientGrabSmoothValid = true;
            g_boss.clientGrabSmoothTick = now;
        } else if (now > g_boss.clientGrabSmoothTick) {
            const float dt = std::min((float)(now - g_boss.clientGrabSmoothTick) * 0.001f, 0.1f);
            g_boss.clientGrabSmoothTick = now;
            const float dx = bp.grabPos[0] - g_boss.clientGrabSmoothPos[0];
            const float dy = bp.grabPos[1] - g_boss.clientGrabSmoothPos[1];
            const float dz = bp.grabPos[2] - g_boss.clientGrabSmoothPos[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > 240.0f * 240.0f) {
                memcpy(g_boss.clientGrabSmoothPos, bp.grabPos, 12);
            } else {
                const float alpha = std::min(1.0f, dt / 0.028f);
                g_boss.clientGrabSmoothPos[0] += dx * alpha;
                g_boss.clientGrabSmoothPos[1] += dy * alpha;
                g_boss.clientGrabSmoothPos[2] += dz * alpha;
            }
        }
        if (outPos) memcpy(outPos, g_boss.clientGrabSmoothPos, 12);
    } else if (outPos) {
        memcpy(outPos, bp.grabPos, 12);
    }
    return true;
}

uintptr_t BossModeClientBossPawn()
{
    return (g_boss.lastBossPawn && IsLiveObject(g_boss.lastBossPawn)) ? g_boss.lastBossPawn : 0;
}

void BossModeUpdateLocalGrabPhysics()
{
    if (!g_boss.hostActive && !g_boss.clientActive && !g_boss.clientGrabHadPhys &&
        !g_boss.clientGrabIgnMoveSaved && !g_boss.qteActive && g_boss.qteMsgSec <= 0.0f && !g_boss.dbgGrabOverride) {
        return;
    }
    static int oLoc = -2, oVel = -2, oAccel = -2, oPhys = -2;
    static int oIgnMove = -2, oPlIn = -2, oAFwd = -2, oAStr = -2;
    if (oLoc == -2) {
        oLoc = PropOffset("Engine.Actor.Location");
        oVel = PropOffset("Engine.Actor.Velocity");
        oAccel = PropOffset("Engine.Actor.Acceleration");
        oPhys = PropOffset("Engine.Actor.physics");
        oIgnMove = PropOffset("Engine.PlayerController.bIgnoreMoveInput");
        if (oIgnMove < 0) oIgnMove = PropOffset("Engine.Controller.bIgnoreMoveInput");
        oPlIn = PropOffset("Engine.PlayerController.PlayerInput");
        oAFwd = PropOffset("Engine.PlayerInput.aForward");
        oAStr = PropOffset("Engine.PlayerInput.aStrafe");
    }
    float grabPos[3] = {};
    const bool grabbed = BossModeLocalIsGrabbedHunter(grabPos);
    uintptr_t lp = CameraFirstPersonPawn();
    if (!lp) lp = CameraPlayerPawn();
    const DWORD now = GetTickCount();
    auto restoreIgnMove = [&]() {
        if (!g_boss.clientGrabIgnMoveSaved) return;
        uintptr_t pc = CameraPlayerController();
        if (pc && IsLiveObject(pc) && oIgnMove >= 0) {
            *(volatile uint8_t*)(pc + oIgnMove) = g_boss.clientGrabOrigIgnMove;
        }
        g_boss.clientGrabIgnMoveSaved = false;
    };
    if (g_boss.clientGrabbedPawn && lp != g_boss.clientGrabbedPawn && !grabbed) {
        g_boss.clientGrabHadPhys = false;
        g_boss.clientGrabWasVehicle = false;
        g_boss.clientGrabRestoreUntil = 0;
        restoreIgnMove();
    }
    if (grabbed && lp && IsLiveObject(lp)) {
        const bool isVeh = EngineIsPawnInVehicleForm(lp);
        g_boss.clientGrabRestoreUntil = 0;
        if (!g_boss.clientGrabHadPhys) {
            g_boss.clientGrabbedPawn = lp;
            g_boss.clientGrabWasVehicle = isVeh;
            uint8_t curPhys = (oPhys >= 0) ? *(volatile uint8_t*)(lp + oPhys) : 0;
            g_boss.clientGrabOrigPhys = isVeh
                ? ((g_boss.clientLastValidVehPhys != 0 && g_boss.clientLastValidVehPhys != 2) ? g_boss.clientLastValidVehPhys : 10)
                : ((curPhys == 0) ? 1 : curPhys);
            g_boss.clientGrabHadPhys = true;
        } else if (isVeh) {
            g_boss.clientGrabWasVehicle = true;
        }
        uintptr_t pc = CameraPlayerController();
        if (pc && IsLiveObject(pc)) {
            if (oIgnMove >= 0) {
                if (!g_boss.clientGrabIgnMoveSaved) {
                    g_boss.clientGrabOrigIgnMove = *(volatile uint8_t*)(pc + oIgnMove);
                    g_boss.clientGrabIgnMoveSaved = true;
                }
                *(volatile uint8_t*)(pc + oIgnMove) = 1;
            }
            static int oPcFire = -2;
            if (oPcFire == -2) oPcFire = PropOffset("Engine.PlayerController.bFire");
            if (oPcFire >= 0) *(volatile uint8_t*)(pc + oPcFire) = 0;
            if (oPlIn >= 0) {
                uintptr_t plIn = ReadU32Local(pc + oPlIn);
                if (plIn && IsLiveObject(plIn)) {
                    if (oAFwd >= 0) *(volatile float*)(plIn + oAFwd) = 0.0f;
                    if (oAStr >= 0) *(volatile float*)(plIn + oAStr) = 0.0f;
                }
            }
        }
        if (oPhys >= 0 && *(volatile uint8_t*)(lp + oPhys) != 0) {
            EngineSetActorPhysics(lp, 0); // PHYS_None while held
        }
        float z[3] = { 0.0f, 0.0f, 0.0f };
        if (oVel >= 0) memcpy((void*)(lp + oVel), z, 12);
        if (oAccel >= 0) memcpy((void*)(lp + oAccel), z, 12);
        if (oLoc >= 0 && isfinite(grabPos[0]) && isfinite(grabPos[1]) && isfinite(grabPos[2])) {
            memcpy((void*)(lp + oLoc), grabPos, 12);
        }
    } else if (g_boss.clientGrabHadPhys || (g_boss.clientGrabRestoreUntil != 0 && (int32_t)(now - g_boss.clientGrabRestoreUntil) < 0)) {
        const bool justReleased = g_boss.clientGrabHadPhys;
        if (justReleased) {
            g_boss.clientGrabHadPhys = false;
            g_boss.clientGrabRestoreUntil = now + 500u;
            restoreIgnMove();
        }
        if (lp && IsLiveObject(lp) && (!g_boss.clientGrabbedPawn || lp == g_boss.clientGrabbedPawn)) {
            const bool isVehNow = EngineIsPawnInVehicleForm(lp);
            if (isVehNow) {
                uint8_t curPhys = (oPhys >= 0) ? *(volatile uint8_t*)(lp + oPhys) : 0;
                uint8_t wantVehPhys = (g_boss.clientLastValidVehPhys != 0 && g_boss.clientLastValidVehPhys != 2)
                                          ? g_boss.clientLastValidVehPhys : 10;
                if (justReleased || curPhys == 0 || curPhys == 2) {
                    EngineSetActorPhysics(lp, wantVehPhys);
                    EngineWakePawnVehicle(lp);
                }
            } else if (oPhys >= 0) {
                uint8_t curPhys = *(volatile uint8_t*)(lp + oPhys);
                if (curPhys == 0 || (justReleased && curPhys == 10)) {
                    uint8_t robotPhys = (g_boss.clientGrabOrigPhys == 0 || g_boss.clientGrabOrigPhys == 10)
                                            ? 2 : g_boss.clientGrabOrigPhys;
                    EngineSetActorPhysics(lp, robotPhys);
                }
            }
        }
    } else {
        g_boss.clientGrabRestoreUntil = 0;
        g_boss.clientGrabWasVehicle = false;
        g_boss.clientGrabbedPawn = 0;
        restoreIgnMove();
        if (lp && IsLiveObject(lp) && oPhys >= 0) {
            if (EngineIsPawnInVehicleForm(lp)) {
                uint8_t curP = *(volatile uint8_t*)(lp + oPhys);
                if (curP != 0 && curP != 2) g_boss.clientLastValidVehPhys = curP;
            }
        }
    }
}

bool BossModeIsGrabbingHunterNow()
{
    return BossModeLocalIsBoss() && g_boss.heldHunterPawn != 0 && g_boss.grabVictimHash != 0 && !g_boss.forceReleaseGrab;
}

bool BossModeConsumeForceReleaseGrab()
{
    if (!g_boss.forceReleaseGrab) return false;
    g_boss.forceReleaseGrab = false;
    return true;
}

bool BossModeGetRemoteAttackState(bool& firingFlame, bool& shieldActive, uint8_t& kickSeq)
{
    VrNetBossPkt bp = {};
    if (!NetGetBossState(bp) || bp.phase < kBossWaiting || bp.phase > kBossBruticusWin) {
        firingFlame = false;
        shieldActive = false;
        kickSeq = 0;
        return false;
    }
    firingFlame = (bp.flags & kVrBossFiringFlame) != 0;
    shieldActive = (bp.flags & kVrBossShieldActive) != 0;
    kickSeq = bp.kickSeq;
    return true;
}

bool BossModeGetRemoteFlameRay(float outOrigin[3], float outDir[3])
{
    VrNetBossPkt bp = {};
    if (!NetGetBossState(bp) || bp.phase != kBossActive || !(bp.flags & kVrBossFiringFlame) ||
        (bp.flags & kVrBossGrabbing) || bp.reserved[3] != 0xF1u) {
        return false;
    }
    if (!isfinite(bp.grabPos[0]) || !isfinite(bp.grabPos[1]) || !isfinite(bp.grabPos[2])) return false;
    float dx = (float)(int8_t)bp.reserved[0] / 127.0f;
    float dy = (float)(int8_t)bp.reserved[1] / 127.0f;
    float dz = (float)(int8_t)bp.reserved[2] / 127.0f;
    float dlen = sqrtf(dx * dx + dy * dy + dz * dz);
    if (dlen < 0.1f) return false;
    if (outOrigin) memcpy(outOrigin, bp.grabPos, 12);
    if (outDir) {
        outDir[0] = dx / dlen;
        outDir[1] = dy / dlen;
        outDir[2] = dz / dlen;
    }
    return true;
}

bool BossModeShouldSuppressServerMove(uintptr_t controllerObj, uintptr_t funcObj)
{
    if (!controllerObj || !funcObj) return false;
    const bool hostHolding = (g_boss.hostActive && g_boss.heldHunterPawn && !g_boss.forceReleaseGrab);
    const bool localGrabbed = (g_boss.grabVictimHash != 0) && BossModeLocalIsGrabbedHunter(nullptr);
    if (!hostHolding && !localGrabbed) return false;

    static int oPcPawn = -2, oActInst = -2;
    if (oPcPawn == -2) {
        oPcPawn = PropOffset("Engine.Controller.Pawn");
        oActInst = PropOffset("Engine.Actor.Instigator");
    }

    if (hostHolding && oPcPawn >= 0) {
        static uintptr_t s_fnSM1 = 0, s_fnSM2 = 0, s_fnSM3 = 0, s_fnSDrive = 0;
        uintptr_t fnCls = BossCachedFuncCls();
        CachedObjByName(s_fnSM1, "Engine.PlayerController.ServerMove1", fnCls);
        CachedObjByName(s_fnSM2, "Engine.PlayerController.ServerMove2", fnCls);
        CachedObjByName(s_fnSM3, "Engine.PlayerController.ServerMove3", fnCls);
        CachedObjByName(s_fnSDrive, "Engine.PlayerController.ServerDrive", fnCls);
        if (funcObj == s_fnSM1 || funcObj == s_fnSM2 || funcObj == s_fnSM3 || funcObj == s_fnSDrive) {
            if (ReadU32Local(controllerObj + oPcPawn) == g_boss.heldHunterPawn) return true;
        }
    }

    static std::unordered_map<uint32_t, uint8_t> s_combatFnCache;
    const uint32_t fnId = ReadU32Local(funcObj + 0x20) >> 14;
    if (!fnId) return false;
    bool isBlockedCombatFn = false;
    auto itFn = s_combatFnCache.find(fnId);
    if (itFn != s_combatFnCache.end()) {
        isBlockedCombatFn = (itFn->second != 0);
    } else {
        char fnName[64] = "";
        if (ObjName(funcObj, fnName, sizeof fnName)) {
            isBlockedCombatFn =
                _stricmp(fnName, "StartFire") == 0 ||
                _stricmp(fnName, "ServerStartFire") == 0 ||
                _stricmp(fnName, "StartAltFire") == 0 ||
                _stricmp(fnName, "ServerStartAltFire") == 0 ||
                _stricmp(fnName, "BeginFire") == 0 ||
                _stricmp(fnName, "TnWeaponEventStartFire") == 0 ||
                _stricmp(fnName, "StartMelee") == 0 ||
                _stricmp(fnName, "MeleeAttack") == 0 ||
                _stricmp(fnName, "ThrowGrenade") == 0 ||
                _stricmp(fnName, "ServerThrowGrenade") == 0 ||
                _stricmp(fnName, "StartAbility") == 0 ||
                _stricmp(fnName, "ActivateAbility") == 0 ||
                _stricmp(fnName, "ServerTransform") == 0 ||
                _stricmp(fnName, "ToggleForm") == 0 ||
                _stricmp(fnName, "RequestTransform") == 0;
            if (s_combatFnCache.size() > 1024) s_combatFnCache.clear();
            s_combatFnCache[fnId] = isBlockedCombatFn ? 1 : 0;
        }
    }
    if (!isBlockedCombatFn) return false;

    if (localGrabbed) {
        uintptr_t lpc = CameraPlayerController();
        uintptr_t lp = CameraFirstPersonPawn();
        if (!lp) lp = CameraPlayerPawn();
        if (controllerObj == lpc || (lp && controllerObj == lp)) return true;
        if (lp && oActInst >= 0 && ReadU32Local(controllerObj + oActInst) == lp) return true;
    }
    if (hostHolding) {
        if (controllerObj == g_boss.heldHunterPawn) return true;
        if (oPcPawn >= 0 && ReadU32Local(controllerObj + oPcPawn) == g_boss.heldHunterPawn) return true;
        if (oActInst >= 0 && ReadU32Local(controllerObj + oActInst) == g_boss.heldHunterPawn) return true;
    }
    return false;
}

bool BossModeIsPawnGrabbedHunter(uintptr_t pawn)
{
    if (!pawn || !BossModeIsMatchActive()) return false;
    if (g_boss.heldHunterPawn && pawn == g_boss.heldHunterPawn && !g_boss.forceReleaseGrab) return true;
    uint32_t effHash = 0;
    if (g_boss.hostActive) {
        effHash = g_boss.dbgGrabOverride ? g_boss.dbgGrabHash : g_boss.grabVictimHash;
    } else {
        VrNetBossPkt bp = {};
        if (NetGetBossState(bp) && bp.phase == kBossActive && (bp.flags & kVrBossGrabbing)) {
            effHash = bp.grabVictimHash;
        }
    }
    if (!effHash) return false;
    const uint32_t ph = EnginePawnPlayerNameHash(pawn);
    return ph != 0 && ph == effHash;
}

bool BossModeGetEscapeQteState(bool& outActive, float& outProgress01, int& outTargetKey,
                               float& outPromptTime01, float& outWrongFlashSec, int& outWrongKey, float& outMsgSec)
{
    outActive = g_boss.qteActive;
    outProgress01 = g_boss.qteProgress;
    outTargetKey = g_boss.qteTargetKey;
    outPromptTime01 = (g_boss.qtePromptMax > 0.01f)
        ? std::min(std::max(g_boss.qtePromptRemain / g_boss.qtePromptMax, 0.0f), 1.0f) : 0.0f;
    outWrongFlashSec = g_boss.qteWrongFlashSec;
    outWrongKey = g_boss.qteWrongKey;
    outMsgSec = g_boss.qteMsgSec;
    return g_boss.qteActive || g_boss.qteMsgSec > 0.0f;
}

void BossModeReportGrabPad(int lx, int ly, unsigned buttons)
{
    g_boss.padLx = lx;
    g_boss.padLy = ly;
    g_boss.padButtons = buttons;
    g_boss.padTick = GetTickCount();
}

void BossModeOnWorldUnload()
{
    g_boss.clientFlameEmitter = 0;
    g_boss.clientFlamePsc = 0;
    g_boss.clientFlameActive = false;
    g_boss.clientFlameReatt = false;
    g_boss.clientShieldEmitter = 0;
    g_boss.clientShieldPsc = 0;
    g_boss.clientShieldActive = false;
    g_boss.clientShieldReatt = false;
    g_boss.lastBossPawn = 0;
    g_boss.heldHunterPawn = 0;
    g_boss.clientGrabbedPawn = 0;
    g_boss.pendingBrutPawn = 0;
    g_boss.scaledPawn = 0;
    g_boss.bossPC = 0;
    g_boss.lastGame = 0;
    g_boss.lastGri = 0;
    g_boss.lastWi = 0;
    g_boss.lastLocalPc = 0;
    g_boss.cachedSpawnWi = 0;
    g_boss.clientMatchOverWi = 0;
    g_boss.qteActive = false;
    g_boss.qteProgress = 0.0f;
    g_boss.grabVictimHash = 0;
    g_boss.grabStaggerDmg = 0.0f;
    g_boss.clientGrabHadPhys = false;
    g_boss.clientGrabSmoothValid = false;
    g_boss.clientGrabIgnMoveSaved = false;
    g_boss.spawnedChunkMask = 0;
    g_boss.bossSpawnedAsBruticus = false;
    g_boss.bossPlacedSafe = false;
    g_boss.bossLockedForRound = false;
    g_boss.endGameSent = false;
    g_boss.autoTravelSent = false;
    g_boss.clientGrabStaleUntilClear = false;
    g_boss.clientMatchOverAt = 0;
    g_boss.clientMatchOverRound = 0;
    g_boss.clientLastKickSeq = 0;
    g_boss.forceReleaseGrab = false;
    g_boss.lastGameName[0] = 0;
    g_boss.lastPcName[0] = 0;
    NetClearRemoteProps();
}
