// Host-authoritative 1 vs 4 Bruticus Boss Mode on standard TFOC multiplayer maps (TnVersusGame)
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <vector>

void ForEachActor(bool (*fn)(uintptr_t, void*), void*);

namespace {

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
    uint8_t  phase = kBossOff;
    int      durationSec = 360;
    DWORD    matchStartTick = 0;
    DWORD    lastTick = 0;
    DWORD    lastPubTick = 0;
    DWORD    lastSpawnAttemptTick = 0;
    DWORD    endGameTick = 0;
    int      spawnAttempts = 0;
    uint32_t seq = 0;
    uintptr_t bossPC = 0;
    uintptr_t lastGame = 0;
    bool     bossSpawnedAsBruticus = false;
    bool     bossPlacedSafe = false;
    uintptr_t pendingBrutPawn = 0;
    DWORD    pendingBrutAt = 0;
    bool     endGameSent = false;
    bool     autoTravelSent = false;
    bool     dbgForceKill = false;
    bool     dbgForceTimeout = false;
    uintptr_t lastBossPawn = 0;
    uintptr_t cachedSpawnWi = 0;
    float    cachedSpawnPos[3] = {};
    bool     cachedSpawnOk = false;
};

static BossState g_boss;

static uintptr_t OutermostPkg(uintptr_t o)
{
    for (int i = 0; o && i < 16; ++i) {
        uintptr_t p = ObjOuter(o);
        if (!p) return o;
        o = p;
    }
    return o;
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
    if (!fnSrvChgTeam || !IsLiveObject(fnSrvChgTeam)) {
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnSrvChgTeam = FindObject("Engine.PlayerController.ServerChangeTeam", fnCls);
        if (fnSrvChgTeam) {
            parmsSz = EngineFuncParmsSize(fnSrvChgTeam);
            oN = EngineFuncParamOffset(fnSrvChgTeam, "N");
            if (oN < 0) oN = 0;
        }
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
    if (!brutDef || !IsLiveObject(brutDef)) brutDef = FindObject("TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
    if (!brutSkel || !IsLiveObject(brutSkel)) brutSkel = FindObject("TR_Bruticus_ROBO_p.SkelMesh.RB_Bruticus_SKEL");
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

static void EnsureBruticusVisible(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oActHidden = -2, oPrimHidden = -2, oOwnerNoSee = -2, oOnlyOwner = -2;
    static int oNeedsReatt = -2, oCompScale = -2, oSkelMesh = -2;
    static int oRf = -2, oMesh = -2, oFormMesh = -2, oFormAtt = -2;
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

static bool FindOpenBossSpawnSpot(uintptr_t newPawn, uintptr_t worldInfo, float origR, float origH, float outPos[3])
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
    uintptr_t clsCls = FindObject("Class");
    auto refreshCls = [&](uintptr_t& c, const char* name) {
        if (!c || !IsLiveObject(c)) c = clsCls ? FindObject(name, clsCls) : FindObject(name);
    };
    refreshCls(clsDom, "TransContent.TnDominationPoint");
    refreshCls(clsFlag, "TransContent.TnFlagPoint");
    refreshCls(clsHH, "TransContent.TnHeadHunterReturnPoint");
    refreshCls(clsStart, "TransGame.TnTeamPlayerStart");
    refreshCls(clsPick, "TransGame.TnPickupFactory");

    if (worldInfo && worldInfo == g_boss.cachedSpawnWi && g_boss.cachedSpawnOk) {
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
        if (a < 0x10000 || (a & 3)) return true;
        uint16_t cid = (uint16_t)(*(const uint32_t*)(a + 0x14) & 0x1FFFu);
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
        defMpPawn = FindObject("TransContent.Default__TnPlayerPawnMultiplayer");
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnDestroy = FindObject("Engine.Actor.DestroyActor", fnCls);
        if (fnDestroy) szDestroy = EngineFuncParmsSize(fnDestroy);
    }
    if (!fnDestroy || !IsLiveObject(fnDestroy)) {
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        fnDestroy = FindObject("Engine.Actor.DestroyActor", fnCls);
        if (fnDestroy) szDestroy = EngineFuncParmsSize(fnDestroy);
    }
    if (!defMpPawn || !IsLiveObject(defMpPawn)) {
        defMpPawn = FindObject("TransContent.Default__TnPlayerPawnMultiplayer");
    }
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
    if (!brutDef || !IsLiveObject(brutDef)) brutDef = FindObject("TR_Bruticus_ROBODEF_p.Bruticus_ROBODEF");
    if (!flameCls || !IsLiveObject(flameCls)) flameCls = FindObject("TransContent.TnWeaponBruticusFlameThrower");
    if (!abilCls || !IsLiveObject(abilCls)) abilCls = FindObject("TransContent.TnAbilityExplosionPathBruticus");
    if (!brutDef || !flameCls || !abilCls) { logWait(pri, curChassis, curPawn); return 0; }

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
    hp = 0.0f; hpMax = 5800.0f; sh = 0.0f; shMax = 800.0f;
    if (!pawn || !IsLiveObject(pawn)) return false;
    static int oHp = -2, oHpMax = -2, oShComp = -2, oCurSh = -2, oHb = -2, oHbSh = -2;
    if (oHp == -2) {
        oHp = PropOffset("Engine.Pawn.health");
        if (oHp < 0) oHp = PropOffset("Engine.Pawn.Health");
        oHpMax = PropOffset("Engine.Pawn.HealthMax");
        oShComp = PropOffset("TransGame.TnPlayerPawn._ShieldHealth");
        oCurSh = PropOffset("TransGame.TnShieldHealth.CurrentShieldHealth");
        oHb = PropOffset("TransGame.TnShieldHealth.HealthBlueprint");
        oHbSh = PropOffset("TransGame.TnHealthBlueprint.ShieldHealth");
    }
    bool hpValid = false;
    if (oHp >= 0) {
        float hpf = ReadF32Local(pawn + oHp, -1.0f);
        if (isfinite(hpf)) {
            hp = std::max(0.0f, hpf);
            hpValid = true;
        }
    }
    if (oHpMax >= 0) {
        float hpm = ReadF32Local(pawn + oHpMax, 0.0f);
        if (isfinite(hpm) && hpm > 0.0f) hpMax = hpm;
    }
    if (oShComp >= 0 && oCurSh >= 0) {
        uintptr_t sc = ReadU32Local(pawn + oShComp);
        if (sc && IsLiveObject(sc)) {
            sh = std::max(0.0f, ReadF32Local(sc + oCurSh, 0.0f));
            if (oHb >= 0 && oHbSh >= 0) {
                uintptr_t hb = ReadU32Local(sc + oHb);
                if (hb && IsLiveObject(hb)) {
                    float m = ReadF32Local(hb + oHbSh, 800.0f);
                    if (m > 0.0f) shMax = m;
                }
            }
        }
    }
    return hpValid;
}

}  // namespace

void BossModeSetHostActive(bool active, int durationSec)
{
    g_boss = BossState{};
    g_boss.hostActive = active;
    g_boss.phase = active ? kBossWaiting : kBossOff;
    g_boss.durationSec = (durationSec > 30 && durationSec <= 3600) ? durationSec : 360;
    Log("boss: host mode %s (duration=%d s)", active ? "ENABLED" : "DISABLED", g_boss.durationSec);
    if (!active) NetClearBossState();
}

bool BossModeIsActiveHost()
{
    return g_boss.hostActive;
}

void BossModeDebugCommand(const char* sub)
{
    if (!sub || !*sub) sub = "status";
    while (*sub == ' ') ++sub;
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
    VrNetBossPkt cur = {};
    bool has = NetGetBossState(cur);
    Log("boss: status host=%d phase=%u spawned=%d endSent=%d bossPC=%08X pawn=%08X hp=%.0f/%.0f sh=%.0f/%.0f hunters=%u/%u time=%u/%u hasPkt=%d",
        g_boss.hostActive ? 1 : 0, (unsigned)g_boss.phase, g_boss.bossSpawnedAsBruticus ? 1 : 0,
        g_boss.endGameSent ? 1 : 0, (unsigned)g_boss.bossPC, (unsigned)g_boss.lastBossPawn,
        cur.bossHp, cur.bossHpMax, cur.bossShield, cur.bossShieldMax,
        (unsigned)cur.huntersAlive, (unsigned)cur.huntersTotal,
        (unsigned)cur.timeLeftSec, (unsigned)cur.timeTotalSec, has ? 1 : 0);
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

// Client side of "Bruticus sometimes spawns invisible" (MP, 2026-11-27): the host's fix-up (EnsureBruticusVisible at
// spawn and for 3 s after match start) only ever touched the host's own copy of the pawn - nothing on a client
// re-applied it. While the host's boss packet says a boss match is on, once a second find the boss pawn (the host's
// player name hash, or a Bruticus blueprint / mesh) and clear its hidden / cloak / owner-see flags. Never the local
// pawn (body.cpp owns the player's own body). Logs once per pawn what mesh it has, so a client's log shows its view.
static void BossModeClientTick(uintptr_t pc, DWORD now)
{
    static DWORD s_last = 0;
    if (now - s_last < 1000u) return;
    s_last = now;
    VrNetBossPkt bp = {};
    if (!NetGetBossState(bp) || bp.phase < kBossWaiting || bp.phase > kBossBruticusWin) return;
    if (!EngineBruticusLoaded()) return;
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
    // A Bruticus pawn wins; the boss player's name hash alone (e.g. his normal pawn while waiting) is only logged:
    // EnsureBruticusVisible clears cloak and every component's hidden flag, which on a normal transformer would also
    // show its hidden vehicle form.
    uintptr_t boss = 0;
    bool isBrut = false;
    int guard = 0;
    for (uintptr_t p = ReadU32Local(wi + oPawnList); p && guard < 256; p = ReadU32Local(p + oNextPawn), ++guard) {
        if (!IsLiveObject(p)) break;
        if (p == local) continue;
        if (oDel >= 0 && mDel && (ReadU32Local(p + oDel) & mDel)) continue;
        if (PawnIsBruticus(p)) { boss = p; isBrut = true; break; }
        if (!boss && bp.bossNameHash && EnginePawnPlayerNameHash(p) == bp.bossNameHash) boss = p;
    }
    if (!boss) return;
    if (isBrut) EnsureBruticusVisible(boss);
    static uintptr_t s_logged = 0;
    if (s_logged != boss) {
        s_logged = boss;
        uintptr_t rf = (oRf >= 0) ? ReadU32Local(boss + oRf) : 0;
        uintptr_t fm = (rf && IsLiveObject(rf) && oFormMesh >= 0) ? ReadU32Local(rf + oFormMesh) : 0;
        uintptr_t sk = (fm && IsLiveObject(fm) && oSkel >= 0) ? ReadU32Local(fm + oSkel) : 0;
        char skName[96] = "none";
        if (sk && IsLiveObject(sk)) ObjName(sk, skName, sizeof skName);
        Log("boss: client sees the boss pawn %08X (phase %u, Bruticus=%d, robot mesh %08X %s)", (unsigned)boss,
            (unsigned)bp.phase, isBrut ? 1 : 0, (unsigned)fm, skName);
    }
}

void BossModeTick()
{
    DWORD now = GetTickCount();
    if (!g_boss.hostActive) {
        uintptr_t cpc = CameraPlayerController();
        if (cpc && IsLiveObject(cpc) && EngineIsNetworkClient(cpc)) BossModeClientTick(cpc, now);
        return;
    }
    if (now - g_boss.lastTick < 100) return;
    g_boss.lastTick = now;

    uintptr_t pc = CameraPlayerController();
    if (!pc || !IsLiveObject(pc)) return;
    if (EngineIsNetworkClient(pc)) return;

    // Must be on an MP_* map (never FrontEnd)
    static int oWorldInfo = -2, oGame = -2, oGri = -2, oRemTime = -2, oRemMin = -2, oStopCd = -2;
    static int oCurCd = -2, oTeams = -2, oPriArr = -2, oTeamScore = -2, oTeamIdx = -2, oAllowResp = -2;
    static int oPcPawn = -2, oPri = -2, oBot = -2, oDel = -2, oActorOwner = -2;
    static uint32_t mStopCd = 0, mAllowResp = 0, mBot = 0, mDel = 0;
    static uintptr_t vsCls = 0, pcCls = 0;
    if (oWorldInfo == -2) {
        oWorldInfo = PropOffset("Engine.Actor.WorldInfo");
        oGame = PropOffset("Engine.WorldInfo.Game");
        oGri = PropOffset("Engine.WorldInfo.GRI");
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
        uintptr_t clsCls = FindObject("Class");
        vsCls = clsCls ? FindObject("TransContent.TnVersusGame", clsCls) : FindObject("TransContent.TnVersusGame");
        pcCls = clsCls ? FindObject("Engine.PlayerController", clsCls) : FindObject("Engine.PlayerController");
    }
    if (!vsCls || !IsLiveObject(vsCls) || !pcCls || !IsLiveObject(pcCls)) {
        uintptr_t clsCls = FindObject("Class");
        if (!vsCls || !IsLiveObject(vsCls)) vsCls = clsCls ? FindObject("TransContent.TnVersusGame", clsCls) : FindObject("TransContent.TnVersusGame");
        if (!pcCls || !IsLiveObject(pcCls)) pcCls = clsCls ? FindObject("Engine.PlayerController", clsCls) : FindObject("Engine.PlayerController");
    }
    if (oWorldInfo < 0 || oGame < 0 || oGri < 0) return;
    uintptr_t wi = ReadU32Local(pc + oWorldInfo);
    if (!wi || !IsLiveObject(wi)) return;
    uintptr_t worldOuter = OutermostPkg(wi);
    char lvlName[96] = "";
    if (worldOuter) ObjName(worldOuter, lvlName, sizeof(lvlName));
    if (!_stricmp(lvlName, "UI_FrontEnd_m") || _strnicmp(lvlName, "MP_", 3) != 0) return;

    uintptr_t game = ReadU32Local(wi + oGame);
    uintptr_t gri = ReadU32Local(wi + oGri);
    if (!game || !IsLiveObject(game) || !gri || !IsLiveObject(gri)) return;
    if (vsCls && !IsA(game, vsCls)) return;

    if (game != g_boss.lastGame) {
        g_boss.lastGame = game;
        g_boss.phase = kBossWaiting;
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
        g_boss.lastBossPawn = 0;
        g_boss.dbgForceKill = false;
        g_boss.dbgForceTimeout = false;
        Log("boss: new match instance %08X on %s", (unsigned)game, lvlName);
    }

    if (!EngineBruticusLoaded()) {
        if (!EnginePreloadBruticus(true)) return;
    }

    // Collect live human PlayerControllers O(players) via GRI.PRIArray (never scan ObjCount() on the game thread!)
    std::vector<uintptr_t> humanPCs;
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
                humanPCs.push_back(hpc);
            }
        }
    }
    if (humanPCs.empty()) humanPCs.push_back(pc);

    // Choose Boss PC (host by default if unset/missing)
    bool bossPresent = false;
    for (uintptr_t hpc : humanPCs) if (hpc == g_boss.bossPC) { bossPresent = true; break; }
    if (!bossPresent) g_boss.bossPC = pc;

    // 1 vs 4 Team Assignment: Boss -> Team 1 (Decepticons), Hunters -> Team 0 (Autobots)
    bool bossTeamSettled = true;
    for (uintptr_t hpc : humanPCs) {
        int wantTeam = (hpc == g_boss.bossPC) ? 1 : 0;
        int curT = ForceTeam(hpc, wantTeam);
        if (hpc == g_boss.bossPC && curT != 1) bossTeamSettled = false;
    }

    // Team respawn & PrivateMatch forfeit protection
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
    if (oAllowResp >= 0 && mAllowResp) {
        if (teamObjs[1]) {
            uint32_t v = ReadU32Local(teamObjs[1] + oAllowResp);
            // Keep Team 1 respawn enabled until Bruticus finishes his initial spawn; lock to 1 life afterward.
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

    // Fast-forward countdown once Boss selected character, and spawn Boss as Bruticus
    if (g_boss.phase == kBossWaiting && !g_boss.bossSpawnedAsBruticus) {
        if (oCurCd >= 0) {
            int32_t cd = 0;
            if (ReadMem(gri + oCurCd, &cd, 4) && cd > 2 && cd < 60) {
                int32_t fastCd = 1;
                memcpy((void*)(gri + oCurCd), &fastCd, 4);
            }
        }
        if (bossTeamSettled && g_boss.spawnAttempts < 12 &&
            (g_boss.lastSpawnAttemptTick == 0 || now - g_boss.lastSpawnAttemptTick >= 1000)) {
            int sp = TrySpawnBossAsBruticus(game, wi, g_boss.bossPC);
            if (sp == 1) {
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
                Log("boss: match ACTIVE (duration=%d s, humans=%zu)", g_boss.durationSec, humanPCs.size());
            } else if (sp < 0) {
                g_boss.lastSpawnAttemptTick = now;
                ++g_boss.spawnAttempts;
            }
        }
    }

    uintptr_t bossPawn = (g_boss.bossPC && oPcPawn >= 0) ? ReadU32Local(g_boss.bossPC + oPcPawn) : 0;
    if (bossPawn && !IsLiveObject(bossPawn)) bossPawn = 0;
    g_boss.lastBossPawn = bossPawn;
    if (g_boss.bossSpawnedAsBruticus && bossPawn && now - g_boss.matchStartTick < 3000u) {
        EnsureBruticusVisible(bossPawn);
    }
    if (g_boss.bossSpawnedAsBruticus && bossPawn && g_boss.bossPlacedSafe) BossJumpPadLaunch(bossPawn, wi);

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
    for (uintptr_t hpc : humanPCs) {
        if (hpc == g_boss.bossPC) continue;
        ++huntersTotal;
        uintptr_t hpawn = (oPcPawn >= 0) ? ReadU32Local(hpc + oPcPawn) : 0;
        float hHp = 0.0f, hHpMax = 0.0f, hSh = 0.0f, hShMax = 0.0f;
        if (hpawn && ReadBossHealth(hpawn, hHp, hHpMax, hSh, hShMax) && hHp > 0.0f) {
            ++huntersAlive;
        }
    }

    if (g_boss.phase == kBossActive) {
        bool bossDead = false;
        if (g_boss.dbgForceKill) {
            bossDead = true;
            hp = 0.0f;
            sh = 0.0f;
        } else if (g_boss.bossSpawnedAsBruticus) {
            bool del = (bossPawn && oDel >= 0 && mDel && (ReadU32Local(bossPawn + oDel) & mDel) != 0);
            if (!bossPawn || del || (bossHpValid && hp <= 0.0f)) bossDead = true;
        }

        if (bossDead) {
            g_boss.phase = kBossHuntersWin;
            if (teamObjs[0] && oTeamScore >= 0) { float sc = 999.0f; memcpy((void*)(teamObjs[0] + oTeamScore), &sc, 4); }
            if (teamObjs[1] && oTeamScore >= 0) { float sc = 0.0f; memcpy((void*)(teamObjs[1] + oTeamScore), &sc, 4); }
            if (!g_boss.endGameSent) {
                g_boss.endGameSent = true;
                g_boss.endGameTick = now;
                uintptr_t winPri = 0;
                if (oPri >= 0) {
                    for (uintptr_t hpc : humanPCs) if (hpc != g_boss.bossPC) { winPri = ReadU32Local(hpc + oPri); break; }
                }
                CallNativeEndGame(game, winPri, "BossKilled");
            }
            Log("boss: HUNTERS WIN — Bruticus defeated!");
        } else if (g_boss.dbgForceTimeout || timeLeft == 0) {
            g_boss.phase = kBossBruticusWin;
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

    // Automatically cycle into next round via ServerTravel before MatchOver (~17s) enters Demonware UI_Lobby_m
    if (g_boss.endGameSent && !g_boss.autoTravelSent && g_boss.endGameTick && (now - g_boss.endGameTick >= 12000)) {
        if (NetIsHostingServer()) {
            std::string url = NetGetCurrentHostUrl();
            if (!url.empty()) {
                g_boss.autoTravelSent = true;
                Log("boss: MatchOver auto-ServerTravel -> %s", url.c_str());
                GfxQueueServerTravel(url.c_str());
            }
        }
    }

    if (now - g_boss.lastPubTick >= 150 || g_boss.phase >= kBossHuntersWin) {
        g_boss.lastPubTick = now;
        VrNetBossPkt pkt = {};
        pkt.magic = kVrBossMagic;
        pkt.version = 1;
        pkt.seq = ++g_boss.seq;
        pkt.phase = g_boss.phase;
        pkt.timeLeftSec = (uint16_t)std::max(0, std::min(timeLeft, 3600));
        pkt.timeTotalSec = (uint16_t)g_boss.durationSec;
        pkt.bossHp = hp;
        pkt.bossHpMax = hpMax;
        pkt.bossShield = sh;
        pkt.bossShieldMax = shMax;
        pkt.huntersAlive = (uint8_t)std::min(huntersAlive, 16);
        pkt.huntersTotal = (uint8_t)std::min(huntersTotal, 16);
        uintptr_t bossPri = (g_boss.bossPC && oPri >= 0) ? ReadU32Local(g_boss.bossPC + oPri) : 0;
        ReadPriNameAscii(bossPri, pkt.bossName, sizeof(pkt.bossName));
        if (!pkt.bossName[0]) strcpy_s(pkt.bossName, "Bruticus");
        pkt.bossNameHash = bossPawn ? EnginePawnPlayerNameHash(bossPawn) : 0;
        NetPublishBossState(pkt);
    }
}
