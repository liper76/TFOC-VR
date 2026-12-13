#include "customchar.h"
#include "common.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <Windows.h>
#include <XInput.h>

namespace {

constexpr float kFigurineScale = 0.26f;
constexpr float kMinScale      = 0.16f;
constexpr float kMaxScale      = 1.00f;
constexpr float kBaseWorldScale = 200.0f;

struct SavedPawn {
    uintptr_t ptr = 0;
    uint32_t name04 = 0;
    float origPos[3] = {};
    int origRot[3] = {};
    float origDrawScale = 1.0f;
    float origFloorZ = 0.0f;
    float feetOffZ = 60.0f;
    float unscaledFeetOffZ = 80.0f;
    float unscaledHeightUU = 160.0f;
    uintptr_t lastFormPtr = 0;
    bool origHidden = false;
    bool compHiddenApplied = false;
    bool hasRenderHideState = false;
    uintptr_t turnObj = 0;
    uint32_t origTurnWord = 0;
    bool hasOrigTurn = false;
    uintptr_t meshRotComp = 0;
    int origMeshRot[3] = {};
    bool hasOrigMeshRot = false;
    char name[64] = {};
    char label[64] = {};
};

struct QueuedPulse {
    uint16_t mask;
};

struct QueuedInvoke {
    std::string method;
    uint16_t fallbackMask;
};

struct HapticReq {
    int hand;
    float amp;
    float sec;
};

struct Offsets {
    bool ready = false;
    int movieInfo = -1;
    int bMovieIsOpen = -1;
    int actorLoc = -1;
    int actorRot = -1;
    int actorDrawScale = -1;
    int actorHidden = -1;
    uint32_t mHidden = 0;
    int actorVel = -1;
    int pawnAccel = -1;
    int pawnMesh = -1;
    int actorComps = -1;
    int primHiddenGame = -1;
    uint32_t mPrimHiddenGame = 0;
    int primBounds = -1;
    int cylComp = -1;
    int cylH = -1;
    int curForm = -1;
    int robotForm = -1;
    int vehForm = -1;
    int formMesh = -1;
    int formAtts = -1;
    int skelAtts = -1;
    int attCompOff = -1;
    int attSz = 0;
    int compReattach = -1;
    uint32_t mCompReattach = 0;
    int primRot = -1;
    int customTargetForm = -1;
    int turnInPlace = -1;
    int turnEnabled = -1;
    uint32_t mTurnEnabled = 0;
    uintptr_t clsPrimComp = 0;
    uintptr_t clsSkelComp = 0;
    uintptr_t clsTnPawn = 0;
    uintptr_t clsSkelActor = 0;
    uintptr_t clsKActor = 0;
    void Init() {
        if (ready) return;
        movieInfo = PropOffset("GFxUI.GFxMoviePlayer.MovieInfo");
        bMovieIsOpen = PropOffset("GFxUI.GFxMoviePlayer.bMovieIsOpen");
        actorLoc = PropOffset("Engine.Actor.Location");
        actorRot = PropOffset("Engine.Actor.Rotation");
        actorDrawScale = PropOffset("Engine.Actor.DrawScale");
        actorHidden = PropOffset("Engine.Actor.bHidden", &mHidden);
        actorVel = PropOffset("Engine.Actor.Velocity");
        pawnAccel = PropOffset("Engine.Pawn.Acceleration");
        pawnMesh = PropOffset("Engine.Pawn.Mesh");
        actorComps = PropOffset("Engine.Actor.Components");
        primHiddenGame = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mPrimHiddenGame);
        primBounds = PropOffset("Engine.PrimitiveComponent.Bounds");
        cylComp = PropOffset("Engine.Pawn.CylinderComponent");
        cylH = PropOffset("Engine.CylinderComponent.CollisionHeight");
        curForm = PropOffset("TransGame.TnPawn._CurrentForm");
        robotForm = PropOffset("TransGame.TnPawn._RobotForm");
        vehForm = PropOffset("TransGame.TnPawn._VehicleForm");
        formMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        formAtts = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
        skelAtts = PropOffset("Engine.SkeletalMeshComponent.Attachments");
        attCompOff = PropOffset("Engine.SkeletalMeshComponent.Attachment.Component");
        uintptr_t attSt = FindObject("Engine.SkeletalMeshComponent.Attachment");
        attSz = attSt ? (int)(ReadU32(attSt + 0x34) & 0xFFFF) : 0;
        compReattach = PropOffset("Engine.ActorComponent.bNeedsReattach", &mCompReattach);
        primRot = PropOffset("Engine.PrimitiveComponent.Rotation");
        if (primRot <= 0) primRot = 0x19C;
        customTargetForm = PropOffset("TransGame.TnCustomizationPawnBase._CustomizationTargetForm");
        if (customTargetForm <= 0) customTargetForm = 0x9C8;
        turnInPlace = PropOffset("TransGame.TnPawn._LocomotionTurnInPlace");
        turnEnabled = PropOffset("TransGame.TnLocomotionTurnInPlace._Enabled", &mTurnEnabled);
        clsPrimComp = FindObject("Engine.PrimitiveComponent");
        clsSkelComp = FindObject("Engine.SkeletalMeshComponent");
        clsTnPawn = FindObject("TransGame.TnPawn");
        if (!clsTnPawn) clsTnPawn = FindObject("TnPawn", FindObject("Class"));
        clsSkelActor = FindObject("Engine.SkeletalMeshActor");
        if (!clsSkelActor) clsSkelActor = FindObject("SkeletalMeshActor", FindObject("Class"));
        clsKActor = FindObject("Engine.KActor");
        ready = (movieInfo > 0 && bMovieIsOpen > 0 && actorLoc > 0 && actorRot > 0);
    }
} g_off;

std::mutex g_ccMtx;

std::atomic<bool> g_active{ false };
std::atomic<int>  g_subMode{ kCCModeOff };
std::atomic<void*> g_ccView{ nullptr };
std::atomic<void*> g_lastCcView{ nullptr };

std::vector<SavedPawn> g_pawns;
struct SavedHangarProp {
    uintptr_t ptr = 0;
    uint32_t name04 = 0;
    std::vector<uintptr_t> hiddenComps;
};
std::vector<SavedHangarProp> g_hangarProps;
std::atomic<DWORD> g_backExitAt{ 0 };
std::atomic<bool>  g_dumpActorsReq{ false };
std::atomic<bool>  g_restoreHintsReq{ false };
bool  g_waitExitReopen = false;
bool  g_sawAnyInterpVisAfterExit = false;
float g_stageFloorZ = 100.0f;
DWORD g_focusSyncUntil = 0;
bool  g_pendingEditAfterFocus = false;
DWORD g_pendingEditDeadline = 0;
int   g_activeSlot = 0;
int   g_nativeSlot = 0;
float g_centerAnchorPos[3] = {};
int   g_centerAnchorRot[3] = {};
bool  g_hasCenterAnchor = false;
bool  g_isFigurine = true;
float g_targetScale = kFigurineScale;
float g_curScale = kFigurineScale;
float g_worldScaleUU = kBaseWorldScale;
float g_camHeightOffsetM = 0.0f;
float g_userYawDeg = 0.0f;
float g_spinRemDeg = 0.0f;
float g_yawVelDeg = 0.0f;
bool  g_stickSpinActive = false;
int   g_lastDetentStep = 0;
bool  g_rayOnRightWing = false;

float g_camFocusPos[3] = {};
bool  g_camFocusValid = false;
float g_camFrontYawDeg = 0.0f;

uintptr_t g_activeMovie = 0;
double g_entryFrame = -1.0;
bool   g_editFrameSeen = false;
float  g_lastRawCamPos[3] = {};
int    g_lastRawCamYaw = 0;
bool   g_haveRawCam = false;
DWORD  g_activatedAt = 0;
DWORD  g_lastTickAt = 0;
DWORD  g_lastScanAt = 0;
DWORD  g_lastRawSyncAt = 0;

char g_classLabel[96] = "ПЕРСОНАЖ";
char g_levelLabel[64] = "";
char g_factionLabel[48] = "";

// Turntable & pinch-zoom tracking (VR thread -> protected by g_ccMtx)
bool  g_prevGripL = false, g_prevGripR = false;
float g_prevHandPos[2][3] = {};
float g_prevPinchDist = 0.0f;
bool  g_pinchActive = false;

std::vector<QueuedPulse> g_pulseQueue;
std::vector<QueuedInvoke> g_invokeQueue;
int      g_pendingFocusSlot = -1;
bool     g_toggleOverviewFormReq = false;
DWORD    g_lastRespawnScanAt = 0;
uint16_t g_curPulseMask = 0;
DWORD    g_curPulseUntil = 0;
DWORD    g_nextPulseAfter = 0;
std::vector<HapticReq> g_haptics;

static float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void QueueHapticLocked(int hand, float amp, float sec)
{
    if (g_haptics.size() < 16) g_haptics.push_back({ hand, amp, sec });
}

static void QueuePulseLocked(uint16_t mask)
{
    if (g_pulseQueue.size() < 12) g_pulseQueue.push_back({ mask });
}

static void TriggerDetentHapticLocked(int hand)
{
    int step = (int)floorf((g_userYawDeg + g_spinRemDeg) / 15.0f);
    if (step != g_lastDetentStep) {
        g_lastDetentStep = step;
        QueueHapticLocked(hand, 0.24f, 0.016f);
    }
}

static bool IsCustomCharMovieName(const char* name)
{
    if (!name || !name[0]) return false;
    return strstr(name, "CustomTransformers") != nullptr ||
           strstr(name, "CustomChar") != nullptr;
}

static std::atomic<DWORD> s_pawnCountCachedAt{ 0 };

static void InvalidatePawnCountCache()
{
    s_pawnCountCachedAt.store(0, std::memory_order_release);
}

static int CountVisibleCustomizationPawns(int* outTotal = nullptr)
{
    static int s_cachedCount = 0;
    static int s_cachedTotal = 0;
    const DWORD now = GetTickCount();
    const DWORD cachedAt = s_pawnCountCachedAt.load(std::memory_order_acquire);
    if (cachedAt && now - cachedAt < 100u) {
        if (outTotal) *outTotal = s_cachedTotal;
        return s_cachedCount;
    }
    s_pawnCountCachedAt.store(now ? now : 1u, std::memory_order_release);
    if (!g_off.ready || g_off.actorHidden <= 0 || !g_off.mHidden) {
        s_cachedCount = 0;
        s_cachedTotal = 0;
        if (outTotal) *outTotal = 0;
        return 0;
    }
    struct Ctx { int hiddenOff; uint32_t hiddenMask; int count; int total; } ctx = { g_off.actorHidden, g_off.mHidden, 0, 0 };
    ForEachActor([](uintptr_t a, void* p) -> bool {
        auto& c = *(Ctx*)p;
        if (!a || !IsLiveObject(a)) return true;
        char cn[64] = "";
        uintptr_t cls = ObjClass(a);
        if (!cls || !ObjName(cls, cn, sizeof cn) || strcmp(cn, "TnCustomizationPawn") != 0) return true;
        char path[192] = "";
        if (!ObjPath(a, path, sizeof path) || strstr(path, "Default__")) return true;
        c.total++;
        if ((ReadU32(a + c.hiddenOff) & c.hiddenMask) == 0) c.count++;
        return true;
    }, &ctx);
    s_cachedCount = ctx.count;
    s_cachedTotal = ctx.total;
    if (outTotal) *outTotal = ctx.total;
    return s_cachedCount;
}

static bool IsKnownLobbyMenuName(const char* name)
{
    if (!name || !name[0]) return false;
    return strcmp(name, "gameMainMenu_mc") == 0 ||
           strcmp(name, "menuMultiplayerPlaylists_mc") == 0 ||
           strcmp(name, "partyMainMenu_mc") == 0 ||
           strcmp(name, "findMatch_mc") == 0 ||
           strcmp(name, "leaderboards_mc") == 0 ||
           strcmp(name, "challenges_mc") == 0 ||
           strcmp(name, "escalationMainMenu_mc") == 0 ||
           strcmp(name, "lobbyMainMenu_mc") == 0 ||
           strcmp(name, "privateMatch_mc") == 0 ||
           strcmp(name, "barracks_mc") == 0 ||
           strcmp(name, "options_mc") == 0 ||
           strcmp(name, "mainMenu_mc") == 0;
}

static uintptr_t FindOpenCustomCharMovie(void** outView = nullptr)
{
    if (outView) *outView = nullptr;
    g_off.Init();
    if (!g_off.ready) return 0;
    uintptr_t mpLobby = 0;
    void* mpLobbyView = nullptr;
    for (uintptr_t m : UIMoviePlayers()) {
        if (!m || !IsLiveObject(m)) continue;
        uint32_t flags = ReadU32(m + g_off.bMovieIsOpen);
        if ((flags & 0xFFFF0000u) != 0) continue;
        uintptr_t info = ReadU32(m + g_off.movieInfo);
        if (!info || !IsLiveObject(info)) continue;
        char n[128] = "";
        if (!ObjName(info, n, sizeof n)) continue;
        if (IsCustomCharMovieName(n) && (flags & 0x401u) == 0x401u) {
            if (outView) *outView = GfxMovieView(m);
            return m;
        }
        if (!mpLobby && (flags & 0x1u) != 0 && strstr(n, "MPLobby") != nullptr) {
            mpLobby = m;
            mpLobbyView = GfxMovieView(m);
        }
    }
    bool anyLobbyMenu = false;
    bool positiveFlashCC = false;
    static DWORD s_lastPositiveFlashAt = 0;
    const DWORD nowMs = GetTickCount();
    if (mpLobby && mpLobbyView) {
        char curMenu[64] = "";
        if (GfxMovieText(mpLobbyView, "_global.currentMenu._name", curMenu, sizeof curMenu) && curMenu[0]) {
            if (IsKnownLobbyMenuName(curMenu)) {
                anyLobbyMenu = true;
            } else if (strcmp(curMenu, "selectCharacterMenu_mc") == 0 ||
                       strcmp(curMenu, "modifyCharacterMenu_mc") == 0 ||
                       strcmp(curMenu, "subMenu_mc") == 0 ||
                       strstr(curMenu, "Character") != nullptr ||
                       strstr(curMenu, "Loadout") != nullptr ||
                       strstr(curMenu, "Armor") != nullptr ||
                       strstr(curMenu, "Appearance") != nullptr ||
                       strstr(curMenu, "Custom") != nullptr ||
                       g_active.load(std::memory_order_relaxed)) {
                positiveFlashCC = true;
                s_lastPositiveFlashAt = nowMs;
            }
        } else if (g_active.load(std::memory_order_relaxed) && s_lastPositiveFlashAt != 0 && (nowMs - s_lastPositiveFlashAt) < 700u) {
            // Brief 1-2 frame Flash transition (e.g. selectCharacterMenu_mc -> edit menu): keep active
            positiveFlashCC = true;
        }
    }
    if (positiveFlashCC && mpLobby && mpLobbyView) {
        g_backExitAt.store(0, std::memory_order_release);
        g_waitExitReopen = false;
        g_sawAnyInterpVisAfterExit = false;
        if (outView) *outView = mpLobbyView;
        return mpLobby;
    }
    if (anyLobbyMenu) {
        s_lastPositiveFlashAt = 0;
        g_backExitAt.store(0, std::memory_order_release);
        g_waitExitReopen = false;
        g_sawAnyInterpVisAfterExit = false;
        return 0;
    }
    DWORD exitAt = g_backExitAt.load(std::memory_order_acquire);
    if (exitAt != 0) {
        DWORD elapsed = GetTickCount() - exitAt;
        if (elapsed > 2000u) {
            g_backExitAt.store(0, std::memory_order_release);
        } else if (elapsed >= 160u) {
            g_waitExitReopen = true;
            g_sawAnyInterpVisAfterExit = true;
            g_backExitAt.store(0, std::memory_order_release);
        }
    }
    if (g_waitExitReopen) {
        InvalidatePawnCountCache();
        int totPawns = 0;
        int visPawns = CountVisibleCustomizationPawns(&totPawns);
        struct InterpCheck { int hidOff; uint32_t mHid; bool anyVis; } ic = { g_off.actorHidden, g_off.mHidden, false };
        if (ic.hidOff > 0 && ic.mHid) {
            ForEachActor([](uintptr_t a, void* raw) -> bool {
                auto& c = *(InterpCheck*)raw;
                if (!a || !IsLiveObject(a)) return true;
                char cn[64] = "", path[192] = "";
                uintptr_t cls = ObjClass(a);
                if (!cls || !ObjName(cls, cn, sizeof cn) || !strstr(cn, "InterpActor")) return true;
                if (!ObjPath(a, path, sizeof path) || !strstr(path, "UI_CustomCharacter_m.")) return true;
                if ((ReadU32(a + c.hidOff) & c.mHid) == 0) { c.anyVis = true; return false; }
                return true;
            }, &ic);
        }
        bool reEntered = positiveFlashCC || (visPawns >= 2 && ic.anyVis && !g_sawAnyInterpVisAfterExit);
        if (!ic.anyVis) g_sawAnyInterpVisAfterExit = false;
        if (visPawns < 2) {
            g_waitExitReopen = false;
        } else if (reEntered) {
            g_waitExitReopen = false;
        } else {
            return 0;
        }
    }
    if (GfxIsCustomCharMovieDrawn()) {
        if (outView) *outView = GfxCustomCharView();
        return (uintptr_t)1;
    }
    if (mpLobby && mpLobbyView) {
        if (positiveFlashCC) {
            if (outView) *outView = mpLobbyView;
            return mpLobby;
        }
        int totPawns = 0;
        int visPawns = CountVisibleCustomizationPawns(&totPawns);
        if (visPawns >= 2) {
            if (outView) *outView = mpLobbyView;
            return mpLobby;
        }
    }
    return 0;
}

static void SafeWriteU8(uintptr_t addr, uint8_t val)
{
    __try { *(volatile uint8_t*)addr = val; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void SafeWriteU32(uintptr_t addr, uint32_t val)
{
    __try { *(volatile uint32_t*)addr = val; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void SafeWriteFloat(uintptr_t addr, float val)
{
    __try { *(volatile float*)addr = val; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void SafeWriteVec3(uintptr_t addr, const float v[3])
{
    __try {
        volatile float* p = (volatile float*)addr;
        p[0] = v[0]; p[1] = v[1]; p[2] = v[2];
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void SafeWriteRot(uintptr_t addr, const int r[3])
{
    __try {
        volatile int* p = (volatile int*)addr;
        p[0] = r[0]; p[1] = r[1]; p[2] = r[2];
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void SetActorHidden(uintptr_t a, bool hidden)
{
    if (!a || g_off.actorHidden <= 0 || !g_off.mHidden) return;
    uint32_t cur = ReadU32(a + g_off.actorHidden);
    uint32_t nxt = hidden ? (cur | g_off.mHidden) : (cur & ~g_off.mHidden);
    if (nxt != cur) SafeWriteU32(a + g_off.actorHidden, nxt);
}

static void DeriveClassLabel(const char* actorName, int slotIdx, char out[64])
{
    const bool en = (g_cfg.english != 0);
    if (actorName && actorName[0]) {
        if (strstr(actorName, "Scout") || strstr(actorName, "Infiltrator") || strstr(actorName, "Bumblebee") || strstr(actorName, "Jazz")) {
            snprintf(out, 64, en ? "Infiltrator" : "\xD0\xA0\xD0\xB0\xD0\xB7\xD0\xB2\xD0\xB5\xD0\xB4\xD1\x87\xD0\xB8\xD0\xBA");
            return;
        }
        if (strstr(actorName, "Destroyer") || strstr(actorName, "Leader") || strstr(actorName, "Optimus") || strstr(actorName, "Megatron")) {
            snprintf(out, 64, en ? "Destroyer" : "\xD0\xA0\xD0\xB0\xD0\xB7\xD1\x80\xD1\x83\xD1\x88\xD0\xB8\xD1\x82\xD0\xB5\xD0\xBB\xD1\x8C");
            return;
        }
        if (strstr(actorName, "Titan") || strstr(actorName, "Soldier") || strstr(actorName, "Grimlock") || strstr(actorName, "Demolisher")) {
            snprintf(out, 64, en ? "Titan" : "\xD0\xA2\xD0\xB8\xD1\x82\xD0\xB0\xD0\xBD");
            return;
        }
        if (strstr(actorName, "Scientist") || strstr(actorName, "Starscream") || strstr(actorName, "Shockwave")) {
            snprintf(out, 64, en ? "Scientist" : "\xD0\xA3\xD1\x87\xD1\x91\xD0\xBD\xD1\x8B\xD0\xB9");
            return;
        }
    }
    static const char* const kDefRu[4] = {
        "\xD0\xA0\xD0\xB0\xD0\xB7\xD0\xB2\xD0\xB5\xD0\xB4\xD1\x87\xD0\xB8\xD0\xBA",
        "\xD0\xA0\xD0\xB0\xD0\xB7\xD1\x80\xD1\x83\xD1\x88\xD0\xB8\xD1\x82\xD0\xB5\xD0\xBB\xD1\x8C",
        "\xD0\xA2\xD0\xB8\xD1\x82\xD0\xB0\xD0\xBD",
        "\xD0\xA3\xD1\x87\xD1\x91\xD0\xBD\xD1\x8B\xD0\xB9"
    };
    static const char* const kDefEn[4] = { "Infiltrator", "Destroyer", "Titan", "Scientist" };
    int idx = std::max(0, std::min(3, slotIdx));
    snprintf(out, 64, "%s", en ? kDefEn[idx] : kDefRu[idx]);
}

static void SetPawnTurnDisabled(SavedPawn& sp, bool disable)
{
    if (!sp.ptr || !IsLiveObject(sp.ptr) || ReadU32(sp.ptr + 0x04) != sp.name04) return;
    if (g_off.turnInPlace > 0 && g_off.turnEnabled >= 0 && g_off.mTurnEnabled) {
        uintptr_t tip = ReadU32(sp.ptr + g_off.turnInPlace);
        if (tip && IsLiveObject(tip)) {
            if (!sp.hasOrigTurn) {
                sp.turnObj = tip;
                sp.origTurnWord = ReadU32(tip + g_off.turnEnabled);
                sp.hasOrigTurn = true;
            }
            uint32_t cur = ReadU32(tip + g_off.turnEnabled);
            uint32_t want = disable ? (cur & ~g_off.mTurnEnabled)
                                    : ((cur & ~g_off.mTurnEnabled) | (sp.origTurnWord & g_off.mTurnEnabled));
            if (want != cur) SafeWriteU32(tip + g_off.turnEnabled, want);
        }
    }
    if (disable) {
        const float zero[3] = { 0.0f, 0.0f, 0.0f };
        if (g_off.actorVel > 0) SafeWriteVec3(sp.ptr + g_off.actorVel, zero);
        if (g_off.pawnAccel > 0) SafeWriteVec3(sp.ptr + g_off.pawnAccel, zero);
    }
}

static void SetPawnRenderHidden(SavedPawn& sp, bool hide)
{
    if (!sp.ptr || !IsLiveObject(sp.ptr) || ReadU32(sp.ptr + 0x04) != sp.name04) return;
    const bool changed = !sp.hasRenderHideState || (sp.compHiddenApplied != hide);
    auto applyPrim = [&](uintptr_t comp) {
        if (!comp || !IsLiveObject(comp)) return;
        if (g_off.clsPrimComp && !IsA(comp, g_off.clsPrimComp)) return;
        if (g_off.primHiddenGame >= 0 && g_off.mPrimHiddenGame) {
            uint32_t cur = ReadU32(comp + g_off.primHiddenGame);
            uint32_t nxt = hide ? (cur | g_off.mPrimHiddenGame) : (cur & ~g_off.mPrimHiddenGame);
            if (nxt != cur) {
                SafeWriteU32(comp + g_off.primHiddenGame, nxt);
                if (g_off.compReattach >= 0 && g_off.mCompReattach && (ReadU32(comp + 0x38) & 1u) != 0) {
                    uint32_t ra = ReadU32(comp + g_off.compReattach);
                    SafeWriteU32(comp + g_off.compReattach, ra | g_off.mCompReattach);
                }
            }
        }
    };
    auto applySkel = [&](uintptr_t comp) {
        applyPrim(comp);
        if (!comp || !IsLiveObject(comp) || !g_off.clsSkelComp || !IsA(comp, g_off.clsSkelComp)) return;
        if (g_off.skelAtts > 0 && g_off.attCompOff >= 0 && g_off.attSz >= 4) {
            uintptr_t aData = ReadU32(comp + g_off.skelAtts);
            uint32_t aNum = ReadU32(comp + g_off.skelAtts + 4);
            for (uint32_t ai = 0; aData >= 0x10000 && ai < aNum && ai < 48; ++ai) {
                applyPrim(ReadU32(aData + ai * g_off.attSz + g_off.attCompOff));
            }
        }
    };
    auto applyForm = [&](uintptr_t form) {
        if (!form || !IsLiveObject(form)) return;
        if (g_off.formMesh > 0) applySkel(ReadU32(form + g_off.formMesh));
        if (g_off.formAtts > 0) {
            uintptr_t fData = ReadU32(form + g_off.formAtts);
            uint32_t fNum = ReadU32(form + g_off.formAtts + 4);
            for (uint32_t fi = 0; fData >= 0x10000 && fi < fNum && fi < 64; ++fi) {
                applySkel(ReadU32(fData + fi * 4));
            }
        }
    };
    // Always inspect components when unhiding too (checking nxt != cur avoids redundant reattach while ensuring freshly swapped vehicle/robot meshes unhide!)
    // CRITICAL: when unhiding, ONLY touch active _CurrentForm (never unhide/reattach inactive _RobotForm/_VehicleForm)!
    if (changed || hide || !hide) {
        if (g_off.pawnMesh > 0) applySkel(ReadU32(sp.ptr + g_off.pawnMesh));
        if (g_off.actorComps > 0) {
            uintptr_t cData = ReadU32(sp.ptr + g_off.actorComps);
            uint32_t cNum = ReadU32(sp.ptr + g_off.actorComps + 4);
            for (uint32_t ci = 0; cData >= 0x10000 && ci < cNum && ci < 48; ++ci) {
                applySkel(ReadU32(cData + ci * 4));
            }
        }
        if (g_off.curForm > 0) applyForm(ReadU32(sp.ptr + g_off.curForm));
        if (hide) {
            if (g_off.robotForm > 0) applyForm(ReadU32(sp.ptr + g_off.robotForm));
            if (g_off.vehForm > 0) applyForm(ReadU32(sp.ptr + g_off.vehForm));
        }
        sp.compHiddenApplied = hide;
        sp.hasRenderHideState = true;
    }
}

static void MarkCompTransformDirty(uintptr_t comp)
{
    if (!comp || !IsLiveObject(comp)) return;
    if (g_off.clsPrimComp && !IsA(comp, g_off.clsPrimComp)) return;
    uint32_t fl = ReadU32(comp + 0x38);
    if ((fl & 1u) == 0) return; // never mark detached components dirty (Scene == nullptr)
    if ((fl & 0x04u) == 0) SafeWriteU32(comp + 0x38, fl | 0x04u);
}

static void MarkPawnTransformsDirty(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    if (g_off.pawnMesh > 0) MarkCompTransformDirty(ReadU32(pawn + g_off.pawnMesh));
    if (g_off.actorComps > 0) {
        uintptr_t cData = ReadU32(pawn + g_off.actorComps);
        uint32_t cNum = ReadU32(pawn + g_off.actorComps + 4);
        for (uint32_t ci = 0; cData >= 0x10000 && ci < cNum && ci < 48; ++ci)
            MarkCompTransformDirty(ReadU32(cData + ci * 4));
    }
    if (g_off.curForm > 0) {
        uintptr_t cf = ReadU32(pawn + g_off.curForm);
        if (cf && IsLiveObject(cf)) {
            if (g_off.formMesh > 0) MarkCompTransformDirty(ReadU32(cf + g_off.formMesh));
            if (g_off.formAtts > 0) {
                uintptr_t fData = ReadU32(cf + g_off.formAtts);
                uint32_t fNum = ReadU32(cf + g_off.formAtts + 4);
                for (uint32_t fi = 0; fData >= 0x10000 && fi < fNum && fi < 64; ++fi)
                    MarkCompTransformDirty(ReadU32(fData + fi * 4));
            }
        }
    }
}

static void MeasurePawnUnscaledBounds(SavedPawn& sp, const float actorPos[3])
{
    if (!sp.ptr || !IsLiveObject(sp.ptr)) return;
    float curDs = 1.0f;
    if (g_off.actorDrawScale > 0) {
        float ds = 1.0f;
        if (ReadMem(sp.ptr + g_off.actorDrawScale, &ds, 4) && isfinite(ds) && ds >= 0.05f && ds <= 10.0f)
            curDs = ds;
    }
    uintptr_t pm = 0;
    if (g_off.curForm > 0 && g_off.formMesh > 0) {
        uintptr_t cf = ReadU32(sp.ptr + g_off.curForm);
        if (cf && IsLiveObject(cf)) {
            sp.lastFormPtr = cf;
            pm = ReadU32(cf + g_off.formMesh);
        }
    }
    if ((!pm || !IsLiveObject(pm)) && g_off.pawnMesh > 0) pm = ReadU32(sp.ptr + g_off.pawnMesh);
    float feetOff = 0.0f;
    float heightUU = 0.0f;
    if (pm && IsLiveObject(pm) && g_off.primBounds > 0) {
        float b[7] = {};
        if (ReadMem(pm + g_off.primBounds, b, sizeof b) && isfinite(b[2]) && isfinite(b[5]) && b[5] > 5.0f && b[5] < 400.0f) {
            feetOff = (actorPos[2] - (b[2] - b[5])) / curDs;
            heightUU = (b[5] * 2.0f) / curDs;
        }
    }
    if ((feetOff < 15.0f || feetOff > 350.0f) && g_off.cylComp > 0 && g_off.cylH > 0) {
        uintptr_t cyl = ReadU32(sp.ptr + g_off.cylComp);
        float ch = 0.0f;
        if (cyl && IsLiveObject(cyl) && ReadMem(cyl + g_off.cylH, &ch, 4) && isfinite(ch) && ch > 15.0f && ch < 350.0f) {
            feetOff = ch;
            if (heightUU < 30.0f || heightUU > 600.0f) heightUU = ch * 2.0f;
        }
    }
    if (feetOff >= 15.0f && feetOff <= 350.0f) sp.unscaledFeetOffZ = feetOff;
    if (heightUU >= 30.0f && heightUU <= 600.0f) sp.unscaledHeightUU = heightUU;
    else sp.unscaledHeightUU = sp.unscaledFeetOffZ * 2.0f;
    sp.feetOffZ = sp.unscaledFeetOffZ * sp.origDrawScale;
    sp.origFloorZ = sp.origPos[2] - sp.feetOffZ;
}

static void RestoreMeshRot(SavedPawn& sp)
{
    if (sp.hasOrigMeshRot && sp.meshRotComp && IsLiveObject(sp.meshRotComp) && g_off.primRot > 0) {
        SafeWriteRot(sp.meshRotComp + g_off.primRot, sp.origMeshRot);
        MarkCompTransformDirty(sp.meshRotComp);
    }
    sp.hasOrigMeshRot = false;
    sp.meshRotComp = 0;
}

static void ApplyPawnMeshSpin(SavedPawn& sp, int spinYawUU)
{
    if (!sp.ptr || !IsLiveObject(sp.ptr) || ReadU32(sp.ptr + 0x04) != sp.name04 || g_off.primRot <= 0) return;
    uintptr_t pm = 0;
    if (g_off.curForm > 0 && g_off.formMesh > 0) {
        uintptr_t cf = ReadU32(sp.ptr + g_off.curForm);
        if (cf && IsLiveObject(cf)) pm = ReadU32(cf + g_off.formMesh);
    }
    if ((!pm || !IsLiveObject(pm)) && g_off.pawnMesh > 0) {
        pm = ReadU32(sp.ptr + g_off.pawnMesh);
    }
    if (!pm || !IsLiveObject(pm) || (ReadU32(pm + 0x38) & 1u) == 0) return;
    if (!sp.hasOrigMeshRot || sp.meshRotComp != pm) {
        if (sp.hasOrigMeshRot && sp.meshRotComp && sp.meshRotComp != pm) RestoreMeshRot(sp);
        sp.meshRotComp = pm;
        ReadMem(pm + g_off.primRot, sp.origMeshRot, sizeof sp.origMeshRot);
        sp.hasOrigMeshRot = true;
    }
    // Rotate PrimitiveComponent.Rotation.Yaw (NOT Actor.Rotation.Yaw) so TnLocomotionTurnInPlace never plays walk anims!
    int mr[3] = {
        sp.origMeshRot[0],
        (sp.origMeshRot[1] - spinYawUU) & 0xFFFF,
        sp.origMeshRot[2]
    };
    SafeWriteRot(pm + g_off.primRot, mr);
    MarkCompTransformDirty(pm);
}

static void RestoreAllPawnsLocked()
{
    for (auto& sp : g_pawns) {
        if (!sp.ptr || !IsLiveObject(sp.ptr)) continue;
        if (ReadU32(sp.ptr + 0x04) != sp.name04) continue;
        RestoreMeshRot(sp);
        SetPawnRenderHidden(sp, false);
        SetPawnTurnDisabled(sp, false);
        SafeWriteVec3(sp.ptr + g_off.actorLoc, sp.origPos);
        SafeWriteRot(sp.ptr + g_off.actorRot, sp.origRot);
        if (g_off.actorDrawScale > 0) SafeWriteFloat(sp.ptr + g_off.actorDrawScale, sp.origDrawScale);
        MarkPawnTransformsDirty(sp.ptr);
    }
    for (auto& hp : g_hangarProps) {
        if (!hp.ptr || !IsLiveObject(hp.ptr) || ReadU32(hp.ptr + 0x04) != hp.name04) continue;
        if (g_off.primHiddenGame >= 0 && g_off.mPrimHiddenGame) {
            for (uintptr_t comp : hp.hiddenComps) {
                if (!comp || !IsLiveObject(comp)) continue;
                if (g_off.clsPrimComp && !IsA(comp, g_off.clsPrimComp)) continue;
                uint32_t cur = ReadU32(comp + g_off.primHiddenGame);
                uint32_t nxt = cur & ~g_off.mPrimHiddenGame;
                if (nxt != cur) {
                    SafeWriteU32(comp + g_off.primHiddenGame, nxt);
                    if (g_off.compReattach >= 0 && g_off.mCompReattach && (ReadU32(comp + 0x38) & 1u) != 0)
                        SafeWriteU32(comp + g_off.compReattach, ReadU32(comp + g_off.compReattach) | g_off.mCompReattach);
                }
            }
        }
    }
    g_hangarProps.clear();
    g_pawns.clear();
    g_hasCenterAnchor = false;
}

static void ScanHangarPawnsLocked(const float camPos[3], int camPitch, int camYaw)
{
    g_off.Init();
    if (!g_off.ready) return;
    struct ScanCtx {
        uintptr_t skipPawn;
        std::vector<SavedPawn> pawns;
        std::vector<SavedPawn> skels;
    } ctx = { CameraFirstPersonPawn(), {}, {} };

    ForEachActor([](uintptr_t a, void* raw) -> bool {
        auto& c = *(ScanCtx*)raw;
        if (!a || a == c.skipPawn || !IsLiveObject(a)) return true;
        bool isPawn = g_off.clsTnPawn && IsA(a, g_off.clsTnPawn);
        bool isSkel = !isPawn && g_off.clsSkelActor && IsA(a, g_off.clsSkelActor);
        if (!isPawn && !isSkel) return true;
        char path[256] = "";
        if (!ObjPath(a, path, sizeof path)) return true;
        if (!strstr(path, "UI_CustomCharacter_m.") &&
            !strstr(path, "UI_Lobby") &&
            !strstr(path, "UI_FrontEnd")) return true;
        if (strstr(path, "Pedestal")) return true;
        float pos[3] = {};
        if (!ActorPos(a, pos)) return true;
        if (fabsf(pos[0]) > 2500.0f || fabsf(pos[1]) > 2500.0f || pos[2] < -200.0f || pos[2] > 1200.0f) return true;

        SavedPawn sp = {};
        sp.ptr = a;
        sp.name04 = ReadU32(a + 0x04);
        memcpy(sp.origPos, pos, sizeof pos);
        ReadMem(a + g_off.actorRot, sp.origRot, sizeof sp.origRot);
        if (g_off.actorDrawScale > 0) {
            ReadMem(a + g_off.actorDrawScale, &sp.origDrawScale, 4);
            if (!isfinite(sp.origDrawScale) || sp.origDrawScale < 0.05f || sp.origDrawScale > 10.0f)
                sp.origDrawScale = 1.0f;
        }
        if (g_off.actorHidden > 0 && g_off.mHidden) {
            sp.origHidden = (ReadU32(a + g_off.actorHidden) & g_off.mHidden) != 0;
        }
        MeasurePawnUnscaledBounds(sp, pos);
        ObjName(a, sp.name, sizeof sp.name);
        if (isPawn) c.pawns.push_back(sp);
        else c.skels.push_back(sp);
        return true;
    }, &ctx);

    std::vector<SavedPawn>& found = !ctx.pawns.empty() ? ctx.pawns : ctx.skels;
    if (found.empty()) return;
    // Sort strictly by descending Y so slot[0..3] ALWAYS matches native Flash UI order [Scout, Destroyer, Titan, Scientist]
    std::sort(found.begin(), found.end(), [](const SavedPawn& a, const SavedPawn& b) {
        return a.origPos[1] > b.origPos[1];
    });
    if (found.size() > 4) found.resize(4);

    for (size_t i = 0; i < found.size(); ++i) {
        DeriveClassLabel(found[i].name, (int)i, found[i].label);
        Log("customchar: slot[%d] ptr=%08X name=%s hid=%d pos=(%.0f,%.0f,%.0f) floorZ=%.0f feet=%.0f h=%.0f rotY=%.0f scale=%.2f",
            (int)i, (unsigned)found[i].ptr, found[i].name,
            found[i].origHidden ? 1 : 0,
            found[i].origPos[0], found[i].origPos[1], found[i].origPos[2],
            found[i].origFloorZ, found[i].unscaledFeetOffZ, found[i].unscaledHeightUU,
            (float)(short)(uint16_t)found[i].origRot[1] * 360.0f / 65536.0f,
            found[i].origDrawScale);
    }
    g_pawns = std::move(found);

    // Common stage floor Z (median of pedestal floor heights) + XY midpoint
    float sx = 0.0f, sy = 0.0f, minOrigZ = g_pawns[0].origPos[2];
    std::vector<float> floorZs;
    floorZs.reserve(g_pawns.size());
    for (const auto& p : g_pawns) {
        sx += p.origPos[0];
        sy += p.origPos[1];
        minOrigZ = fminf(minOrigZ, p.origPos[2]);
        floorZs.push_back(p.origFloorZ);
    }
    std::sort(floorZs.begin(), floorZs.end());
    g_stageFloorZ = floorZs[floorZs.size() / 2];
    const float invN = 1.0f / (float)g_pawns.size();
    g_centerAnchorPos[0] = sx * invN;
    g_centerAnchorPos[1] = sy * invN;
    g_centerAnchorPos[2] = minOrigZ;
    // Face straight down the clear +X center aisle (frontYaw = 0 deg) so seated 1:1 head never sits inside side barrel KActor_3880
    g_centerAnchorRot[0] = 0;
    g_centerAnchorRot[1] = 0;
    g_centerAnchorRot[2] = 0;
    g_hasCenterAnchor = true;

    // Hide BOTH overhead hangar pistons (InterpActor) AND floor barrel/crate KActors within 900 uu of center anchor
    g_hangarProps.clear();
    struct PropScanCtx { float cx, cy, cz; } pctx = { g_centerAnchorPos[0], g_centerAnchorPos[1], g_centerAnchorPos[2] };
    ForEachActor([](uintptr_t a, void* raw) -> bool {
        auto& pc = *(PropScanCtx*)raw;
        if (!a || !IsLiveObject(a) || g_hangarProps.size() >= 256) return true;
        char cn[64] = "", path[192] = "";
        uintptr_t cls = ObjClass(a);
        if (!cls || !ObjName(cls, cn, sizeof cn)) return true;
        bool isProp = (strstr(cn, "InterpActor") != nullptr) || (strcmp(cn, "KActor") == 0) ||
                      (g_off.clsKActor && IsA(a, g_off.clsKActor));
        if (!isProp) return true;
        if (!ObjPath(a, path, sizeof path) || !strstr(path, "UI_CustomCharacter_m.")) return true;
        float pos[3] = {};
        if (ActorPos(a, pos)) {
            float dx = pos[0] - pc.cx, dy = pos[1] - pc.cy, dz = pos[2] - pc.cz;
            if (dx * dx + dy * dy + dz * dz > 900.0f * 900.0f) return true;
        }
        SavedHangarProp hp = {};
        hp.ptr = a;
        hp.name04 = ReadU32(a + 0x04);
        g_hangarProps.push_back(std::move(hp));
        return true;
    }, &pctx);

    // Deterministic entry cursor sync: g_activeSlot = g_nativeSlot = 0 (Scout) matching 3x DPAD_LEFT homing
    g_activeSlot = 0;
    g_nativeSlot = 0;
    g_camFocusPos[0] = g_centerAnchorPos[0];
    g_camFocusPos[1] = g_centerAnchorPos[1];
    g_camFocusPos[2] = g_centerAnchorPos[2] + 32.0f;
    g_camFrontYawDeg = (float)(short)(uint16_t)g_centerAnchorRot[1] * (360.0f / 65536.0f);
    g_camFocusValid = true;
    snprintf(g_classLabel, sizeof g_classLabel, "%s", g_pawns[0].label);
    Log("customchar: fixed center anchor=(%.0f,%.0f,%.0f) frontYaw=%.1f",
        g_centerAnchorPos[0], g_centerAnchorPos[1], g_centerAnchorPos[2], g_camFrontYawDeg);
    (void)camPos; (void)camPitch; (void)camYaw;
}

static void SyncActiveSlotFromNativeCamLocked(const float camPos[3], int camPitch, int camYaw, DWORD now)
{
    if (g_pawns.size() <= 1) return;
    if (now - g_lastRawSyncAt < 350) return;
    if (g_curPulseMask != 0 || !g_pulseQueue.empty()) return;
    float dpos = fabsf(camPos[0] - g_lastRawCamPos[0]) + fabsf(camPos[1] - g_lastRawCamPos[1]) + fabsf(camPos[2] - g_lastRawCamPos[2]);
    int dyaw = abs(((camYaw - g_lastRawCamYaw + 32768) & 0xFFFF) - 32768);
    if (dpos < 18.0f && dyaw < 1200) return;

    memcpy(g_lastRawCamPos, camPos, sizeof g_lastRawCamPos);
    g_lastRawCamYaw = camYaw;
    float yr = (float)(camYaw & 0xFFFF) * (6.2831853f / 65536.0f);
    float pr = (float)(camPitch & 0xFFFF) * (6.2831853f / 65536.0f);
    float fx = cosf(pr) * cosf(yr), fy = cosf(pr) * sinf(yr), fz = sinf(pr);
    int best = -1;
    float bestDot = 0.82f;
    for (int i = 0; i < (int)g_pawns.size(); ++i) {
        float dx = g_pawns[i].origPos[0] - camPos[0];
        float dy = g_pawns[i].origPos[1] - camPos[1];
        float dz = g_pawns[i].origPos[2] - camPos[2];
        float len = sqrtf(dx * dx + dy * dy + dz * dz);
        if (len > 1.0f) {
            float d = (dx * fx + dy * fy + dz * fz) / len;
            if (d > bestDot) { bestDot = d; best = i; }
        }
    }
    if (best >= 0 && best != g_activeSlot) {
        g_activeSlot = best;
        g_spinRemDeg = 18.0f;
        g_lastRawSyncAt = now;
        snprintf(g_classLabel, sizeof g_classLabel, "%s", g_pawns[best].label);
        Log("customchar: synced active slot -> %d (%s) from native cam", g_activeSlot, g_classLabel);
    }
}

static int SlotFromFlashName(const char* s)
{
    if (!s || !s[0]) return -1;
    if (strstr(s, "scout") || strstr(s, "Scout") || strstr(s, "Infiltrator")) return 0;
    if (strstr(s, "leader") || strstr(s, "Leader") || strstr(s, "Destroyer")) return 1;
    if (strstr(s, "soldier") || strstr(s, "Soldier") || strstr(s, "Titan")) return 2;
    if (strstr(s, "scientist") || strstr(s, "Scientist")) return 3;
    return -1;
}

static void RefreshRespawnedPawnsLocked()
{
    if (!g_off.ready || g_pawns.empty()) return;
    static const float kPedestalY[4] = { 568.0f, 203.0f, -216.0f, -600.0f };
    struct LiveScan {
        std::vector<uintptr_t> live;
    } ls;
    ForEachActor([](uintptr_t a, void* raw) -> bool {
        auto& s = *(LiveScan*)raw;
        if (!a || !IsLiveObject(a)) return true;
        char cn[64] = "";
        uintptr_t cls = ObjClass(a);
        if (!cls || !ObjName(cls, cn, sizeof cn) || strcmp(cn, "TnCustomizationPawn") != 0) return true;
        char path[192] = "";
        if (!ObjPath(a, path, sizeof path) || strstr(path, "Default__")) return true;
        if (!strstr(path, "UI_CustomCharacter_m.") && !strstr(path, "UI_Lobby") && !strstr(path, "UI_FrontEnd")) return true;
        if (g_off.actorHidden > 0 && g_off.mHidden && (ReadU32(a + g_off.actorHidden) & g_off.mHidden) != 0) return true;
        s.live.push_back(a);
        return true;
    }, &ls);

    for (uintptr_t a : ls.live) {
        bool already = false;
        for (const auto& sp : g_pawns) {
            if (sp.ptr == a && ReadU32(a + 0x04) == sp.name04) { already = true; break; }
        }
        if (already) continue;
        float pos[3] = {};
        if (!ActorPos(a, pos)) continue;
        // Classify respawned pawn by closest pedestal Y; if spawned near center anchor (bestDy >= 140),
        // prefer any slot whose tracked pointer is dead/stale, otherwise keep g_activeSlot!
        int slot = g_activeSlot;
        float bestDy = 1e9f;
        int nearestPed = -1;
        for (int k = 0; k < (int)g_pawns.size() && k < 4; ++k) {
            float dy = fabsf(pos[1] - kPedestalY[k]);
            if (dy < bestDy) { bestDy = dy; nearestPed = k; }
        }
        if (bestDy < 140.0f && nearestPed >= 0) {
            slot = nearestPed;
        } else {
            int deadSlot = -1;
            for (int k = 0; k < (int)g_pawns.size(); ++k) {
                if (!g_pawns[k].ptr || !IsLiveObject(g_pawns[k].ptr) || ReadU32(g_pawns[k].ptr + 0x04) != g_pawns[k].name04) {
                    deadSlot = k;
                    break;
                }
            }
            slot = (deadSlot >= 0) ? deadSlot : g_activeSlot;
        }
        if (slot < 0 || slot >= (int)g_pawns.size()) continue;
        auto& sp = g_pawns[slot];
        SavedPawn np = sp;
        np.ptr = a;
        np.name04 = ReadU32(a + 0x04);
        if (bestDy < 140.0f) {
            memcpy(np.origPos, pos, sizeof pos);
            ReadMem(a + g_off.actorRot, np.origRot, sizeof np.origRot);
        }
        np.origDrawScale = 1.0f;
        if (g_off.actorDrawScale > 0) {
            float ds = 1.0f;
            if (ReadMem(a + g_off.actorDrawScale, &ds, 4) && isfinite(ds) && ds >= 0.5f && ds <= 5.0f)
                np.origDrawScale = ds;
        }
        np.compHiddenApplied = false;
        np.hasRenderHideState = false;
        np.hasOrigMeshRot = false;
        np.meshRotComp = 0;
        np.hasOrigTurn = false;
        np.turnObj = 0;
        np.lastFormPtr = 0;
        MeasurePawnUnscaledBounds(np, pos);
        ObjName(a, np.name, sizeof np.name);
        sp = np;
        Log("customchar: adopted respawned pawn slot[%d] ptr=%08X name=%s pos=(%.0f,%.0f,%.0f) feet=%.0f",
            slot, (unsigned)a, np.name, pos[0], pos[1], pos[2], np.unscaledFeetOffZ);
    }
}

}  // namespace

bool CustomCharActive()
{
    return g_active.load(std::memory_order_acquire);
}

bool CustomCharIsOverview()
{
    return CustomCharActive() && g_subMode.load(std::memory_order_acquire) == kCCModeOverview;
}

bool CustomCharIsEdit()
{
    return CustomCharActive() && g_subMode.load(std::memory_order_acquire) == kCCModeEdit;
}

bool CustomCharIsModal()
{
    return CustomCharActive() && GfxIsModalPromptDrawn();
}

bool CustomCharViewMatches(void* view)
{
    return view && view == g_ccView.load(std::memory_order_acquire);
}

bool CustomCharSuppressMovie(void* view)
{
    if (!CustomCharActive()) return false;
    if (!CustomCharViewMatches(view)) return false;
    if (GfxIsModalPromptDrawn()) return false;
    return g_subMode.load(std::memory_order_acquire) == kCCModeOverview;
}

void CustomCharInspectFlash(void* view)
{
    if (!view) return;
    if (!CustomCharActive()) {
        if (g_restoreHintsReq.load(std::memory_order_acquire) && view == g_lastCcView.load(std::memory_order_acquire)) {
            g_restoreHintsReq.store(false, std::memory_order_release);
            GfxMovieSetBool(view, "_root.staticButtonHints_mc._visible", true);
            GfxMovieSetBool(view, "_global.currentMenu.buttonHints_mc._visible", true);
            GfxMovieSetBool(view, "_root.lobby_mc.staticButtonHints_mc._visible", true);
        }
        return;
    }
    if (!CustomCharViewMatches(view)) return;

    // Hide residual native bottom button hints inside Flash
    GfxMovieSetBool(view, "_root.staticButtonHints_mc._visible", false);
    GfxMovieSetBool(view, "_global.currentMenu.buttonHints_mc._visible", false);
    GfxMovieSetBool(view, "_root.lobby_mc.staticButtonHints_mc._visible", false);

    // Execute queued Flash class-focus sync and AS2 invokes on the safe GFx thread
    int focusReq = -1;
    std::vector<QueuedInvoke> pending;
    {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        focusReq = g_pendingFocusSlot;
        g_pendingFocusSlot = -1;
        pending.swap(g_invokeQueue);
    }
    if (focusReq >= 0 && focusReq < 4) {
        static const char* const kFocusPaths[4] = {
            "_global.currentMenu.scout_mc.buildList_mc.focused",
            "_global.currentMenu.leader_mc.buildList_mc.focused",
            "_global.currentMenu.soldier_mc.buildList_mc.focused",
            "_global.currentMenu.scientist_mc.buildList_mc.focused"
        };
        for (int k = 0; k < 4; ++k) GfxMovieSetBool(view, kFocusPaths[k], k == focusReq);
        // Also drive DPAD delta if Flash's real currentFocus disagrees with focusReq
        char curFocus[64] = "";
        int curFlashSlot = -1;
        if (GfxMovieText(view, "_global.currentMenu.currentFocus._parent._name", curFocus, sizeof curFocus))
            curFlashSlot = SlotFromFlashName(curFocus);
        if (curFlashSlot >= 0 && curFlashSlot != focusReq) {
            int diff = focusReq - curFlashSlot;
            uint16_t dpad = (diff > 0) ? XINPUT_GAMEPAD_DPAD_RIGHT : XINPUT_GAMEPAD_DPAD_LEFT;
            int steps = abs(diff);
            std::lock_guard<std::mutex> lock(g_ccMtx);
            for (int s = 0; s < steps && s < 4; ++s) QueuePulseLocked(dpad);
        }
        Log("customchar: flash focus -> slot %d (was %d)", focusReq, curFlashSlot);
    }
    for (const auto& item : pending) {
        bool ok = GfxMovieInvoke(view, item.method.c_str());
        Log("customchar: flash invoke %s -> %s", item.method.c_str(), ok ? "OK" : "FAIL");
        if (!ok && item.fallbackMask != 0) {
            std::lock_guard<std::mutex> lock(g_ccMtx);
            QueuePulseLocked(item.fallbackMask);
            Log("customchar: flash invoke fallback pulse 0x%04X", item.fallbackMask);
        }
    }

    // Read real Flash menu state (_global.currentMenu._name)
    char curMenu[64] = "";
    if (GfxMovieText(view, "_global.currentMenu._name", curMenu, sizeof curMenu) && curMenu[0]) {
        static char s_lastLoggedMenu[64] = "";
        if (strcmp(curMenu, s_lastLoggedMenu) != 0) {
            snprintf(s_lastLoggedMenu, sizeof s_lastLoggedMenu, "%s", curMenu);
            Log("customchar: flash currentMenu='%s'", curMenu);
        }
        int wantMode = -1;
        if (strcmp(curMenu, "selectCharacterMenu_mc") == 0) wantMode = kCCModeOverview;
        else if (!IsKnownLobbyMenuName(curMenu)) wantMode = kCCModeEdit;
        if (wantMode >= 0) {
            int prev = g_subMode.load(std::memory_order_relaxed);
            if (prev != wantMode) {
                g_subMode.store(wantMode, std::memory_order_release);
                Log("customchar: flash menu '%s' -> %s", curMenu, wantMode == kCCModeEdit ? "EDIT" : "OVERVIEW");
            }
        }
    }

    // Sync real Flash selected class slot (so VR selection and native Flash NEVER desync!)
    char focusName[64] = "", previewPawn[64] = "";
    int flashSlot = -1;
    if (GfxMovieText(view, "_global.currentMenu.currentFocus._parent._name", focusName, sizeof focusName))
        flashSlot = SlotFromFlashName(focusName);
    if (flashSlot < 0 && GfxMovieText(view, "_global.hms.data.CharacterData.SelectedCharacter.previewPawn", previewPawn, sizeof previewPawn))
        flashSlot = SlotFromFlashName(previewPawn);

    DWORD now = GetTickCount();
    bool fireEditNow = false;
    {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        if (flashSlot >= 0 && flashSlot < (int)g_pawns.size()) {
            g_nativeSlot = flashSlot;
            const bool syncProtected = (g_focusSyncUntil != 0 && (int)(g_focusSyncUntil - now) > 0);
            if (!syncProtected && g_pendingFocusSlot < 0 && g_curPulseMask == 0 && g_pulseQueue.empty() && g_activeSlot != flashSlot) {
                g_activeSlot = flashSlot;
                snprintf(g_classLabel, sizeof g_classLabel, "%s", g_pawns[flashSlot].label);
                Log("customchar: flash synced active slot -> %d (%s)", flashSlot, g_classLabel);
            }
        }
        if (g_pendingEditAfterFocus) {
            if (g_nativeSlot == g_activeSlot || (int)(now - g_pendingEditDeadline) >= 0) {
                g_pendingEditAfterFocus = false;
                fireEditNow = true;
            }
        }
    }
    if (fireEditNow) {
        bool ok = GfxMovieInvoke(view, "_global.currentMenu.modifyCharacter");
        Log("customchar: deferred Edit invoke -> %s", ok ? "OK" : "FAIL");
        if (!ok) {
            std::lock_guard<std::mutex> lock(g_ccMtx);
            QueuePulseLocked(XINPUT_GAMEPAD_A);
        }
    }

    char txt[96] = "";
    if (GfxMovieText(view, "_root.className_txt.text", txt, sizeof txt) ||
        GfxMovieText(view, "_root.m_classText.text", txt, sizeof txt)) {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        if (txt[0]) snprintf(g_classLabel, sizeof g_classLabel, "%s", txt);
    }
    char lvl[64] = "";
    if (GfxMovieText(view, "_root.level_txt.text", lvl, sizeof lvl) ||
        GfxMovieText(view, "_root.m_levelText.text", lvl, sizeof lvl)) {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        if (lvl[0]) snprintf(g_levelLabel, sizeof g_levelLabel, "%s", lvl);
    }
}

void CustomCharDeactivate(const char* reason)
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    const bool wasActive = g_active.exchange(false, std::memory_order_release);
    g_subMode.store(kCCModeOff, std::memory_order_release);
    g_ccView.store(nullptr, std::memory_order_release);
    RestoreAllPawnsLocked();
    g_activeMovie = 0;
    g_entryFrame = -1.0;
    g_editFrameSeen = false;
    g_haveRawCam = false;
    g_camFocusValid = false;
    g_prevGripL = g_prevGripR = false;
    g_pinchActive = false;
    g_stickSpinActive = false;
    g_waitExitReopen = false;
    g_sawAnyInterpVisAfterExit = false;
    g_focusSyncUntil = 0;
    g_pendingEditAfterFocus = false;
    g_pendingEditDeadline = 0;
    if (!reason || strstr(reason, "closed") == nullptr) {
        g_backExitAt.store(0, std::memory_order_release);
    }
    g_restoreHintsReq.store(true, std::memory_order_release);
    g_pulseQueue.clear();
    g_invokeQueue.clear();
    g_pendingFocusSlot = -1;
    g_toggleOverviewFormReq = false;
    g_curPulseMask = 0;
    g_haptics.clear();
    g_rayOnRightWing = false;
    if (wasActive) {
        Log("customchar: deactivated (%s)", reason ? reason : "unknown");
    }
}

static void CustomCharDumpNearbyActors();

void CustomCharTickGame(uintptr_t cam, const float rawCamPos[3], int rawPitch, int rawYaw, int rawRoll)
{
    (void)cam;
    (void)rawRoll;
    if (g_dumpActorsReq.exchange(false, std::memory_order_acq_rel)) {
        CustomCharDumpNearbyActors();
    }
    if (!CameraIsMenuMap() || !g_cfg.vrEnabled || !g_cfg.vrMode || MovieAnyPlaying()) {
        if (g_active.load(std::memory_order_acquire)) CustomCharDeactivate("left menu/VR off");
        return;
    }

    void* view = nullptr;
    uintptr_t mov = FindOpenCustomCharMovie(&view);
    if (!mov) {
        if (g_active.load(std::memory_order_acquire)) CustomCharDeactivate("CustomTransformers_GFX closed");
        return;
    }

    DWORD now = GetTickCount();
    std::lock_guard<std::mutex> lock(g_ccMtx);
    const bool wasActive = g_active.load(std::memory_order_relaxed);
    // In-place upgrade whenever already active (sentinel 1 -> movie ptr OR mpLobby -> CustomTransformers_GFX)
    // so we NEVER reset mode/slot/scale/yaw mid-session!
    if (wasActive && mov != g_activeMovie) {
        g_activeMovie = mov;
        if (view) {
            g_ccView.store(view, std::memory_order_release);
            g_lastCcView.store(view, std::memory_order_release);
        }
    } else if (!wasActive) {
        RestoreAllPawnsLocked();
        g_activeMovie = mov;
        g_ccView.store(view, std::memory_order_release);
        if (view) g_lastCcView.store(view, std::memory_order_release);
        g_active.store(true, std::memory_order_release);
        g_subMode.store(kCCModeOverview, std::memory_order_release);
        g_entryFrame = -1.0;
        g_editFrameSeen = false;
        g_activatedAt = now;
        g_lastTickAt = now;
        g_lastScanAt = 0;
        g_isFigurine = true;
        g_targetScale = kFigurineScale;
        g_curScale = kFigurineScale;
        g_worldScaleUU = kBaseWorldScale;
        g_camHeightOffsetM = 0.0f;
        g_userYawDeg = 0.0f;
        g_spinRemDeg = 0.0f;
        g_yawVelDeg = 0.0f;
        g_stickSpinActive = false;
        g_lastDetentStep = 0;
        g_camFocusValid = false;
        g_pulseQueue.clear();
        g_curPulseMask = 0;
        g_levelLabel[0] = '\0';
        g_factionLabel[0] = '\0';
        memcpy(g_lastRawCamPos, rawCamPos, sizeof g_lastRawCamPos);
        g_lastRawCamYaw = rawYaw;
        g_haveRawCam = true;
        ScanHangarPawnsLocked(rawCamPos, rawPitch, rawYaw);
        Log("customchar: ACTIVE (mov=%08X view=%p pawns=%d activeSlot=%d figurine=1)",
            (unsigned)mov, view, (int)g_pawns.size(), g_activeSlot);
    } else if (view) {
        g_ccView.store(view, std::memory_order_release);
        g_lastCcView.store(view, std::memory_order_release);
    }

    float dt = (float)(now - g_lastTickAt) * 0.001f;
    g_lastTickAt = now;
    dt = Clampf(dt, 0.001f, 0.05f);

    if (g_pawns.empty() && now - g_lastScanAt >= 250) {
        g_lastScanAt = now;
        ScanHangarPawnsLocked(rawCamPos, rawPitch, rawYaw);
    }

    if (g_pawns.empty()) return;

    bool anyPawnDead = false;
    for (const auto& sp : g_pawns) {
        if (!sp.ptr || !IsLiveObject(sp.ptr) || ReadU32(sp.ptr + 0x04) != sp.name04) { anyPawnDead = true; break; }
    }
    if (anyPawnDead || now - g_lastRespawnScanAt >= 120) {
        g_lastRespawnScanAt = now;
        RefreshRespawnedPawnsLocked();
    }

    // Clear unused Overview form toggle flag (Transform always uses safe Flash _global.togglePreviewForm)
    g_toggleOverviewFormReq = false;

    // Smooth scale, spin-in, and turntable inertia
    g_curScale += (g_targetScale - g_curScale) * (1.0f - expf(-12.0f * dt));
    if (fabsf(g_targetScale - g_curScale) < 0.002f) g_curScale = g_targetScale;

    if (fabsf(g_spinRemDeg) > 0.05f) {
        g_spinRemDeg *= expf(-9.0f * dt);
    } else {
        g_spinRemDeg = 0.0f;
    }

    if (fabsf(g_yawVelDeg) > 0.4f && !g_prevGripL && !g_prevGripR && !g_stickSpinActive) {
        g_userYawDeg += g_yawVelDeg * dt;
        g_yawVelDeg *= expf(-2.8f * dt);
        TriggerDetentHapticLocked(1);
    } else if (!g_prevGripL && !g_prevGripR && !g_stickSpinActive) {
        g_yawVelDeg = 0.0f;
    }

    const bool canDrawScale = (g_off.actorDrawScale > 0);
    g_worldScaleUU = canDrawScale ? kBaseWorldScale : (kBaseWorldScale / Clampf(g_curScale, 0.25f, 1.0f));

    // Show ONLY the active character rotating on the stationary turntable while hiding the other 3 pawns
    // and any overhead hangar pistons (StaticInterpActor in UI_CustomCharacter_m).
    const float tFull = Clampf((g_curScale - kFigurineScale) / (1.0f - kFigurineScale), 0.0f, 1.0f);
    const float spinDeg = g_userYawDeg + g_spinRemDeg;
    const int spinYawUU = (int)lroundf(spinDeg * (65536.0f / 360.0f));
    for (auto& hp : g_hangarProps) {
        if (!hp.ptr || !IsLiveObject(hp.ptr) || ReadU32(hp.ptr + 0x04) != hp.name04) continue;
        if (g_off.actorComps > 0 && g_off.primHiddenGame >= 0 && g_off.mPrimHiddenGame) {
            uintptr_t cData = ReadU32(hp.ptr + g_off.actorComps);
            uint32_t cNum = ReadU32(hp.ptr + g_off.actorComps + 4);
            for (uint32_t ci = 0; cData >= 0x10000 && ci < cNum && ci < 24; ++ci) {
                uintptr_t comp = ReadU32(cData + ci * 4);
                if (!comp || !IsLiveObject(comp)) continue;
                if (g_off.clsPrimComp && !IsA(comp, g_off.clsPrimComp)) continue;
                uint32_t cur = ReadU32(comp + g_off.primHiddenGame);
                uint32_t nxt = cur | g_off.mPrimHiddenGame;
                if (nxt != cur) {
                    SafeWriteU32(comp + g_off.primHiddenGame, nxt);
                    if (g_off.compReattach >= 0 && g_off.mCompReattach && (ReadU32(comp + 0x38) & 1u) != 0)
                        SafeWriteU32(comp + g_off.compReattach, ReadU32(comp + g_off.compReattach) | g_off.mCompReattach);
                    if (std::find(hp.hiddenComps.begin(), hp.hiddenComps.end(), comp) == hp.hiddenComps.end())
                        hp.hiddenComps.push_back(comp);
                }
            }
        }
    }
    const bool inEditMode = (g_subMode.load(std::memory_order_relaxed) == kCCModeEdit);
    int displaySlot = g_activeSlot;
    if (inEditMode && g_off.actorHidden > 0 && g_off.mHidden) {
        // In Edit mode, only override displaySlot if Kismet left EXACTLY ONE pawn visible (and activeSlot is hidden).
        bool activeValid = (displaySlot >= 0 && displaySlot < (int)g_pawns.size() && g_pawns[displaySlot].ptr &&
                            IsLiveObject(g_pawns[displaySlot].ptr) &&
                            ReadU32(g_pawns[displaySlot].ptr + 0x04) == g_pawns[displaySlot].name04);
        bool activeHidden = !activeValid || ((ReadU32(g_pawns[displaySlot].ptr + g_off.actorHidden) & g_off.mHidden) != 0);
        if (activeHidden) {
            int visCount = 0, visSlot = -1;
            for (int k = 0; k < (int)g_pawns.size(); ++k) {
                if (g_pawns[k].ptr && IsLiveObject(g_pawns[k].ptr) &&
                    ReadU32(g_pawns[k].ptr + 0x04) == g_pawns[k].name04 &&
                    (ReadU32(g_pawns[k].ptr + g_off.actorHidden) & g_off.mHidden) == 0) {
                    visCount++;
                    visSlot = k;
                }
            }
            if (visCount == 1 && visSlot >= 0) {
                displaySlot = visSlot;
                g_activeSlot = visSlot;
            }
        }
    }
    for (int i = 0; i < (int)g_pawns.size(); ++i) {
        auto& sp = g_pawns[i];
        if (!sp.ptr || !IsLiveObject(sp.ptr) || ReadU32(sp.ptr + 0x04) != sp.name04) continue;
        const bool isActive = (i == displaySlot);
        if (g_off.curForm > 0) {
            uintptr_t cf = ReadU32(sp.ptr + g_off.curForm);
            if (cf && cf != sp.lastFormPtr && IsLiveObject(cf)) {
                float curPos[3] = {};
                if (ActorPos(sp.ptr, curPos)) MeasurePawnUnscaledBounds(sp, curPos);
            }
        }
        SetPawnTurnDisabled(sp, true);
        SetPawnRenderHidden(sp, !isActive);
        if (isActive && g_hasCenterAnchor) {
            const bool pawnHidden = (g_off.actorHidden > 0 && g_off.mHidden) &&
                                    ((ReadU32(sp.ptr + g_off.actorHidden) & g_off.mHidden) != 0);
            float pos[3] = {
                g_centerAnchorPos[0],
                g_centerAnchorPos[1],
                g_stageFloorZ + sp.unscaledFeetOffZ * g_curScale
            };
            SafeWriteVec3(sp.ptr + g_off.actorLoc, pos);
            // Keep Actor.Rotation fixed and spin PrimitiveComponent.Rotation.Yaw so TnLocomotionTurnInPlace never walks!
            SafeWriteRot(sp.ptr + g_off.actorRot, g_centerAnchorRot);
            if (canDrawScale) {
                float targetDs = sp.origDrawScale * g_curScale;
                SafeWriteFloat(sp.ptr + g_off.actorDrawScale, targetDs);
            }
            if (!pawnHidden) {
                ApplyPawnMeshSpin(sp, spinYawUU);
                MarkPawnTransformsDirty(sp.ptr);
            }
        } else if (canDrawScale) {
            SafeWriteFloat(sp.ptr + g_off.actorDrawScale, 0.0001f);
        }
    }

    if (g_hasCenterAnchor) {
        float activeH = 160.0f;
        if (displaySlot >= 0 && displaySlot < (int)g_pawns.size()) activeH = g_pawns[displaySlot].unscaledHeightUU;
        float wantPos[3] = {
            g_centerAnchorPos[0],
            g_centerAnchorPos[1],
            g_stageFloorZ + activeH * g_curScale * 0.55f
        };
        float frontYaw = (float)(short)(uint16_t)g_centerAnchorRot[1] * (360.0f / 65536.0f);
        memcpy(g_camFocusPos, wantPos, 12);
        g_camFrontYawDeg = frontYaw;
        g_camFocusValid = true;
    }
}

bool CustomCharUpdateStereoCamera(const float rawCamPos[3], int rawPitch, int rawYaw, int rawRoll,
                                  float outBase[3], float& outBodyYaw, float& outWorldScale)
{
    CustomCharTickGame(0, rawCamPos, rawPitch, rawYaw, rawRoll);
    if (!CustomCharActive()) return false;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if (!g_camFocusValid || g_pawns.empty()) {
        outBase[0] = rawCamPos[0];
        outBase[1] = rawCamPos[1];
        outBase[2] = rawCamPos[2] + g_camHeightOffsetM * kBaseWorldScale;
        outBodyYaw = (float)(rawYaw & 0xFFFF);
        outWorldScale = g_worldScaleUU;
        return true;
    }
    const float tFull = Clampf((g_curScale - kFigurineScale) / (1.0f - kFigurineScale), 0.0f, 1.0f);
    const float distUU = 260.0f + tFull * 220.0f;   // 1.30 m figurine -> 2.40 m 1:1 full size
    // Stationary camera facing the turntable: only the character rotates relative to the Cybertron hangar
    const float camPosAngleRad = g_camFrontYawDeg * (3.14159265f / 180.0f);
    const float lookYawDeg = g_camFrontYawDeg + 180.0f;
    outBase[0] = g_camFocusPos[0] + cosf(camPosAngleRad) * distUU;
    outBase[1] = g_camFocusPos[1] + sinf(camPosAngleRad) * distUU;
    outBase[2] = g_camFocusPos[2] + g_camHeightOffsetM * kBaseWorldScale;
    outBodyYaw = fmodf(lookYawDeg * (65536.0f / 360.0f) + 131072.0f, 65536.0f);
    outWorldScale = g_worldScaleUU;
    return true;
}

float CustomCharCameraWorldScale()
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    return g_worldScaleUU;
}

void CustomCharGetVRState(CustomCharVRState& out)
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    out = {};
    out.active = g_active.load(std::memory_order_acquire);
    int m = g_subMode.load(std::memory_order_acquire);
    out.overview = out.active && (m == kCCModeOverview);
    out.edit = out.active && (m == kCCModeEdit);
    out.modal = out.active && GfxIsModalPromptDrawn();
    out.activeSlot = g_activeSlot;
    out.slotCount = std::max(1, (int)g_pawns.size());
    out.isFigurine = g_isFigurine;
    out.scaleFactor = g_curScale;
    out.worldScaleUU = g_worldScaleUU;
    out.camHeightOffsetM = g_camHeightOffsetM;
    out.yawDeg = g_userYawDeg;
    out.rayOnRightWing = g_rayOnRightWing;
    snprintf(out.classLabel, sizeof out.classLabel, "%s", g_classLabel);
    snprintf(out.levelLabel, sizeof out.levelLabel, "%s", g_levelLabel);
    snprintf(out.factionLabel, sizeof out.factionLabel, "%s", g_factionLabel);
    for (int i = 0; i < 4; ++i) {
        if (i < (int)g_pawns.size()) {
            snprintf(out.slotLabels[i], sizeof out.slotLabels[i], "%s", g_pawns[i].label);
        } else {
            DeriveClassLabel(nullptr, i, out.slotLabels[i]);
        }
    }
}

void CustomCharApplyTurntable(bool gripL, bool gripR, const float posL[3], const float posR[3], float dt, const float headRight[3])
{
    if (!CustomCharActive() || CustomCharIsModal()) {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        g_prevGripL = g_prevGripR = g_pinchActive = false;
        return;
    }
    std::lock_guard<std::mutex> lock(g_ccMtx);
    dt = Clampf(dt, 0.001f, 0.05f);

    if (gripL && gripR) {
        float dx = posR[0] - posL[0], dy = posR[1] - posL[1], dz = posR[2] - posL[2];
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        if (g_pinchActive && g_prevPinchDist > 0.08f && dist > 0.08f) {
            float ratio = dist / g_prevPinchDist;
            float nextScale = Clampf(g_targetScale * ratio, kMinScale, kMaxScale);
            if (fabsf(nextScale - g_targetScale) > 0.001f) {
                bool prevFig = g_isFigurine;
                g_targetScale = nextScale;
                g_isFigurine = (g_targetScale < 0.65f);
                if (g_isFigurine != prevFig) QueueHapticLocked(1, 0.35f, 0.03f);
            }
        }
        g_prevPinchDist = dist;
        g_pinchActive = true;
        g_yawVelDeg = 0.0f;
    } else {
        g_pinchActive = false;
        int activeHand = gripR ? 1 : (gripL ? 0 : -1);
        bool wasGrip = (activeHand == 1) ? g_prevGripR : (activeHand == 0 ? g_prevGripL : false);
        const float* p = (activeHand >= 0) ? (activeHand == 1 ? posR : posL) : nullptr;
        if (activeHand >= 0 && wasGrip && p) {
            float rx = headRight ? headRight[0] : 1.0f;
            float ry = headRight ? headRight[1] : 0.0f;
            float rz = headRight ? headRight[2] : 0.0f;
            float dx = (p[0] - g_prevHandPos[activeHand][0]) * rx +
                       (p[1] - g_prevHandPos[activeHand][1]) * ry +
                       (p[2] - g_prevHandPos[activeHand][2]) * rz;
            if (fabsf(dx) > 0.0004f) {
                float dYaw = dx * 280.0f;
                g_userYawDeg += dYaw;
                float instVel = Clampf(dYaw / dt, -420.0f, 420.0f);
                g_yawVelDeg = g_yawVelDeg * 0.65f + instVel * 0.35f;
                TriggerDetentHapticLocked(activeHand);
            } else {
                g_yawVelDeg *= expf(-6.0f * dt);
            }
        }
    }

    g_prevGripL = gripL;
    g_prevGripR = gripR;
    if (gripL) memcpy(g_prevHandPos[0], posL, 12);
    if (gripR) memcpy(g_prevHandPos[1], posR, 12);
}

void CustomCharAdjustCamera(float stickRx, float stickRy, bool rayOnRightWing, float dt)
{
    if (!CustomCharActive() || CustomCharIsModal()) {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        g_stickSpinActive = false;
        return;
    }
    std::lock_guard<std::mutex> lock(g_ccMtx);
    dt = Clampf(dt, 0.001f, 0.05f);
    g_stickSpinActive = (fabsf(stickRx) > 0.18f);
    if (g_stickSpinActive) {
        float rate = stickRx * 145.0f;
        g_userYawDeg += rate * dt;
        g_yawVelDeg = g_yawVelDeg * 0.65f + rate * 0.35f;
        TriggerDetentHapticLocked(1);
    }
    if (!rayOnRightWing && fabsf(stickRy) > 0.22f) {
        g_camHeightOffsetM = Clampf(g_camHeightOffsetM + stickRy * 0.72f * dt, -0.45f, 0.65f);
    }
}

void CustomCharSetLaserRightWing(bool onRightWing)
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_rayOnRightWing = onRightWing;
}

void CustomCharTriggerPrevNext(int dir)
{
    if (!CustomCharActive() || dir == 0) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if (g_pawns.empty()) return;
    int n = (int)g_pawns.size();
    int targetSlot = (g_activeSlot + (dir > 0 ? 1 : -1) + n) % n;
    g_activeSlot = targetSlot;
    g_pendingFocusSlot = targetSlot;
    g_focusSyncUntil = GetTickCount() + 900u;
    snprintf(g_classLabel, sizeof g_classLabel, "%s", g_pawns[g_activeSlot].label);
    QueueHapticLocked(1, 0.30f, 0.024f);
    Log("customchar: switch %s -> slot %d (%s)", dir > 0 ? "NEXT" : "PREV", g_activeSlot, g_classLabel);
}

void CustomCharSelectSlot(int slot)
{
    if (!CustomCharActive() || slot < 0 || slot >= 4) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if (g_pawns.empty()) return;
    int n = (int)g_pawns.size();
    if (slot >= n) slot = n - 1;
    if (slot == g_activeSlot) {
        g_pendingFocusSlot = slot;
        g_focusSyncUntil = GetTickCount() + 900u;
        if (g_nativeSlot != slot && g_ccView.load(std::memory_order_acquire)) {
            g_pendingEditAfterFocus = true;
            g_pendingEditDeadline = GetTickCount() + 900u;
        } else if (g_ccView.load(std::memory_order_acquire)) {
            g_invokeQueue.push_back({ "_global.currentMenu.modifyCharacter", XINPUT_GAMEPAD_A });
        } else {
            QueuePulseLocked(XINPUT_GAMEPAD_A);
        }
        QueueHapticLocked(1, 0.35f, 0.025f);
        Log("customchar: slot %d clicked again -> entering Edit (_global.currentMenu.modifyCharacter)", slot);
        return;
    }
    g_activeSlot = slot;
    g_pendingFocusSlot = slot;
    g_focusSyncUntil = GetTickCount() + 900u;
    snprintf(g_classLabel, sizeof g_classLabel, "%s", g_pawns[g_activeSlot].label);
    QueueHapticLocked(1, 0.30f, 0.024f);
    Log("customchar: select slot -> %d (%s)", g_activeSlot, g_classLabel);
}

void CustomCharTriggerEdit()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_pendingFocusSlot = g_activeSlot;
    g_focusSyncUntil = GetTickCount() + 900u;
    if (g_ccView.load(std::memory_order_acquire)) {
        if (g_nativeSlot != g_activeSlot) {
            g_pendingEditAfterFocus = true;
            g_pendingEditDeadline = GetTickCount() + 900u;
        } else {
            g_invokeQueue.push_back({ "_global.currentMenu.modifyCharacter", XINPUT_GAMEPAD_A });
        }
    } else {
        QueuePulseLocked(XINPUT_GAMEPAD_A);
    }
    QueueHapticLocked(1, 0.36f, 0.028f);
    Log("customchar: Edit triggered (slot=%d native=%d)", g_activeSlot, g_nativeSlot);
}

void CustomCharTriggerBack()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    QueuePulseLocked(XINPUT_GAMEPAD_B);
    InvalidatePawnCountCache();
    // In Edit mode, B may step back from subMenu_mc -> modifyCharacterMenu_mc; let CustomCharInspectFlash drive mode!
    if (g_subMode.load(std::memory_order_relaxed) != kCCModeEdit) {
        g_backExitAt.store(GetTickCount() ? GetTickCount() : 1u, std::memory_order_release);
    }
    QueueHapticLocked(1, 0.28f, 0.022f);
    Log("customchar: Back (B) triggered");
}

void CustomCharTriggerFaction()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if (g_ccView.load(std::memory_order_acquire)) {
        g_invokeQueue.push_back({ "_global.toggleFactionPreview", XINPUT_GAMEPAD_X });
    } else {
        QueuePulseLocked(XINPUT_GAMEPAD_X);
    }
    g_spinRemDeg += 18.0f;
    QueueHapticLocked(1, 0.32f, 0.026f);
    Log("customchar: Faction (_global.toggleFactionPreview) triggered");
}

void CustomCharToggleScale()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_isFigurine = !g_isFigurine;
    g_targetScale = g_isFigurine ? kFigurineScale : kMaxScale;
    g_camHeightOffsetM = g_isFigurine ? 0.0f : -0.10f;
    QueueHapticLocked(1, 0.38f, 0.032f);
    Log("customchar: scale toggle -> %s (%.2f)", g_isFigurine ? "FIGURINE ~1m" : "FULL 1:1", g_targetScale);
}

void CustomCharTriggerTransform()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if (g_subMode.load(std::memory_order_relaxed) != kCCModeEdit) {
        Log("customchar: Transform ignored in Overview (enter Edit first)");
        return;
    }
    // Pulse native L3 gamepad button so Transform executes during Scaleform Advance()/Tick (never synchronously inside Display()!)
    QueuePulseLocked(XINPUT_GAMEPAD_LEFT_THUMB);
    // Teletraan transform hum across both controllers
    QueueHapticLocked(0, 0.42f, 0.22f);
    QueueHapticLocked(1, 0.42f, 0.22f);
    Log("customchar: Transform (L3 pulse) triggered in Edit");
}

void CustomCharTriggerNextTab()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if (g_ccView.load(std::memory_order_acquire)) {
        g_invokeQueue.push_back({ "_global.modifyCharacterNavRight", XINPUT_GAMEPAD_RIGHT_SHOULDER });
    } else {
        QueuePulseLocked(XINPUT_GAMEPAD_RIGHT_SHOULDER);
    }
    QueueHapticLocked(1, 0.26f, 0.020f);
    Log("customchar: NextTab (_global.modifyCharacterNavRight) triggered");
}

void CustomCharNotifyPhysicalA()
{
    if (!CustomCharActive() || CustomCharIsModal()) return;
    // Flash _global.currentMenu._name drives kCCModeOverview -> kCCModeEdit reliably
}

void CustomCharNotifyPhysicalB()
{
    if (!CustomCharActive() || CustomCharIsModal()) return;
    InvalidatePawnCountCache();
    // Never blindly flip Edit -> Overview on physical B (nested subMenu_mc -> modifyCharacterMenu_mc is still Edit!)
    if (g_subMode.load(std::memory_order_relaxed) != kCCModeEdit) {
        g_backExitAt.store(GetTickCount() ? GetTickCount() : 1u, std::memory_order_release);
    }
}

void CustomCharNotifyPhysicalY()
{
    if (!CustomCharActive() || CustomCharIsModal()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_spinRemDeg += 18.0f;
    QueueHapticLocked(1, 0.28f, 0.022f);
}

void CustomCharPollGamePad(uint16_t& wButtons)
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if ((g_curPulseMask != 0 || !g_pulseQueue.empty()) && (wButtons & XINPUT_GAMEPAD_A)) {
        wButtons &= ~XINPUT_GAMEPAD_A;
        bool hasA = (g_curPulseMask == XINPUT_GAMEPAD_A);
        for (const auto& qp : g_pulseQueue) if (qp.mask == XINPUT_GAMEPAD_A) { hasA = true; break; }
        if (!hasA) QueuePulseLocked(XINPUT_GAMEPAD_A);
    }
    DWORD now = GetTickCount();
    if (g_curPulseMask) {
        if ((int)(g_curPulseUntil - now) > 0) {
            wButtons |= g_curPulseMask;
            return;
        }
        g_curPulseMask = 0;
        g_nextPulseAfter = now + 65;
    }
    if (!g_pulseQueue.empty() && (int)(now - g_nextPulseAfter) >= 0) {
        g_curPulseMask = g_pulseQueue.front().mask;
        g_pulseQueue.erase(g_pulseQueue.begin());
        g_curPulseUntil = now + 180;
        wButtons |= g_curPulseMask;
    }
}

bool CustomCharTakeHaptic(int hand, float& outAmp, float& outSec)
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    for (size_t i = 0; i < g_haptics.size(); ++i) {
        if (g_haptics[i].hand == hand) {
            outAmp = g_haptics[i].amp;
            outSec = g_haptics[i].sec;
            g_haptics.erase(g_haptics.begin() + i);
            return true;
        }
    }
    return false;
}

void CustomCharDebugDump()
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_off.Init();
    Log("customchar: dump active=%d mode=%d pawns=%d slot=%d scale=%.2f (%s) camH=%.2f yaw=%.1f vel=%.1f modal=%d view=%p",
        g_active.load() ? 1 : 0, g_subMode.load(), (int)g_pawns.size(), g_activeSlot,
        g_curScale, g_isFigurine ? "1m" : "1:1", g_camHeightOffsetM, g_userYawDeg, g_yawVelDeg,
        CustomCharIsModal() ? 1 : 0, g_ccView.load());
    for (int i = 0; i < (int)g_pawns.size(); ++i) {
        const auto& sp = g_pawns[i];
        if (!sp.ptr || !IsLiveObject(sp.ptr)) continue;
        float pos[3] = {}, ds = 1.0f, bo[3] = {}, be[3] = {};
        int rot[3] = {};
        ActorPos(sp.ptr, pos);
        ReadMem(sp.ptr + g_off.actorRot, rot, sizeof rot);
        if (g_off.actorDrawScale > 0) ReadMem(sp.ptr + g_off.actorDrawScale, &ds, 4);
        bool bHid = (g_off.actorHidden > 0 && g_off.mHidden) ? ((ReadU32(sp.ptr + g_off.actorHidden) & g_off.mHidden) != 0) : false;
        uintptr_t pm = (g_off.pawnMesh > 0) ? ReadU32(sp.ptr + g_off.pawnMesh) : 0;
        bool mHid = (pm && IsLiveObject(pm) && g_off.primHiddenGame >= 0 && g_off.mPrimHiddenGame)
            ? ((ReadU32(pm + g_off.primHiddenGame) & g_off.mPrimHiddenGame) != 0) : false;
        if (pm && IsLiveObject(pm) && g_off.primBounds > 0) {
            float b[7] = {};
            if (ReadMem(pm + g_off.primBounds, b, sizeof b)) {
                memcpy(bo, b, 12); memcpy(be, b + 3, 12);
            }
        }
        Log("customchar:   dump[%d] %s bHid=%d mHid=%d ds=%.4f pos=(%.0f,%.0f,%.0f) rotY=%.1f bndO=(%.0f,%.0f,%.0f) bndE=(%.0f,%.0f,%.0f)",
            i, sp.name, bHid ? 1 : 0, mHid ? 1 : 0, ds, pos[0], pos[1], pos[2],
            (float)(short)(uint16_t)rot[1] * (360.0f / 65536.0f),
            bo[0], bo[1], bo[2], be[0], be[1], be[2]);
    }
}

static void CustomCharDumpNearbyActors()
{
    g_off.Init();
    float cx = g_hasCenterAnchor ? g_centerAnchorPos[0] : -57.0f;
    float cy = g_hasCenterAnchor ? g_centerAnchorPos[1] : -11.0f;
    float cz = g_hasCenterAnchor ? g_centerAnchorPos[2] : 150.0f;
    Log("customchar: cc actors near (%.0f,%.0f,%.0f):", cx, cy, cz);
    for (uintptr_t m : UIMoviePlayers()) {
        if (!m || !IsLiveObject(m)) continue;
        uint32_t fl = (g_off.bMovieIsOpen > 0) ? ReadU32(m + g_off.bMovieIsOpen) : 0;
        uintptr_t info = (g_off.movieInfo > 0) ? ReadU32(m + g_off.movieInfo) : 0;
        char mn[96] = "-";
        if (info && IsLiveObject(info)) ObjName(info, mn, sizeof mn);
        void* vw = GfxMovieView(m);
        Log("customchar:   movie=%08X '%s' flags=%04X view=%p", (unsigned)m, mn, fl, vw);
        if (vw && strstr(mn, "MPLobby")) {
            static const char* const kClips[] = {
                "gameMainMenu_mc", "menuMultiplayerPlaylists_mc", "partyMainMenu_mc",
                "escalationMainMenu_mc", "lobbyMainMenu_mc", "privateMatch_mc",
                "barracks_mc", "options_mc"
            };
            for (const char* cl : kClips) {
                char path[128];
                snprintf(path, sizeof path, "_root.lobby_mc.menuAnchor_mc.%s._visible", cl);
                bool v = false;
                bool ok = GfxMovieBool(vw, path, v);
                if (ok) Log("customchar:     %s._visible=%d", cl, v ? 1 : 0);
            }
        }
    }
    struct NearCtx { float cx, cy, cz; int hiddenOff; uint32_t mHidden; int dsOff; int meshOff; int primHid; uint32_t mPrimHid; int count; } nctx = {
        cx, cy, cz, g_off.actorHidden, g_off.mHidden, g_off.actorDrawScale, g_off.pawnMesh, g_off.primHiddenGame, g_off.mPrimHiddenGame, 0
    };
    ForEachActor([](uintptr_t a, void* raw) -> bool {
        auto& nc = *(NearCtx*)raw;
        if (!a || !IsLiveObject(a) || nc.count >= 80) return true;
        float p[3] = {};
        if (!ActorPos(a, p)) return true;
        float dx = p[0] - nc.cx, dy = p[1] - nc.cy, dz = p[2] - nc.cz;
        if (dx * dx + dy * dy + dz * dz > 900.0f * 900.0f) return true;
        char cn[64] = "", an[64] = "", path[192] = "";
        uintptr_t cls = ObjClass(a);
        if (cls) ObjName(cls, cn, sizeof cn);
        ObjName(a, an, sizeof an);
        ObjPath(a, path, sizeof path);
        if (strstr(path, "Default__")) return true;
        bool bHid = (nc.hiddenOff > 0 && nc.mHidden) ? ((ReadU32(a + nc.hiddenOff) & nc.mHidden) != 0) : false;
        float ds = 1.0f;
        if (nc.dsOff > 0) ReadMem(a + nc.dsOff, &ds, 4);
        nc.count++;
        Log("customchar:   actor[%02d] %08X cls=%s name=%s hid=%d ds=%.3f pos=(%.0f,%.0f,%.0f) path=%s",
            nc.count, (unsigned)a, cn, an, bHid ? 1 : 0, ds, p[0], p[1], p[2], path);
        return true;
    }, &nctx);
}

bool CustomCharDebugCommand(const char* cmd)
{
    if (!cmd) return false;
    if (!_stricmp(cmd, "cc") || !_stricmp(cmd, "customchar")) {
        CustomCharDebugDump();
        return true;
    }
    if (!_stricmp(cmd, "cc actors")) { g_dumpActorsReq.store(true, std::memory_order_release); return true; }
    if (!_stricmp(cmd, "cc next")) { CustomCharTriggerPrevNext(+1); return true; }
    if (!_stricmp(cmd, "cc prev")) { CustomCharTriggerPrevNext(-1); return true; }
    if (!_stricmp(cmd, "cc scale")) { CustomCharToggleScale(); return true; }
    if (!_stricmp(cmd, "cc edit")) { CustomCharTriggerEdit(); return true; }
    if (!_stricmp(cmd, "cc back")) { CustomCharTriggerBack(); return true; }
    if (!_stricmp(cmd, "cc xform")) { CustomCharTriggerTransform(); return true; }
    if (!_stricmp(cmd, "cc faction")) { CustomCharTriggerFaction(); return true; }
    if (!_stricmp(cmd, "cc tab")) { CustomCharTriggerNextTab(); return true; }
    return false;
}
