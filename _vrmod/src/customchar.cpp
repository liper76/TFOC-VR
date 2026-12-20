#include "customchar.h"
#include "common.h"
#include "MinHook.h"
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
    float unscaledFeetOffZ = 170.0f;
    float unscaledHeightUU = 345.0f;
    float robotFeetOffZ = 170.0f;
    float robotHeightUU = 345.0f;
    bool hasRobotBounds = false;
    float vehFeetOffZ = 92.0f;
    float vehHeightUU = 104.0f;
    bool hasVehBounds = false;
    bool isVehicleForm = false;
    bool loggedVehDiv = false;
    int justAdoptedFrames = 0;
    uintptr_t lastFormPtr = 0;
    uint8_t origPhysics = 1;
    bool hasOrigPhysics = false;
    uintptr_t animFrozenMesh = 0;
    float origAnimRate = 1.0f;
    bool hasOrigAnimState = false;
    bool animFrozenApplied = false;
    DWORD unfreezeAnimUntil = 0;
    bool origHidden = false;
    bool compHiddenApplied = false;
    bool hasRenderHideState = false;
    uintptr_t turnObj = 0;
    uint32_t origTurnWord = 0;
    bool hasOrigTurn = false;
    uint32_t origFaceRotWord = 0;
    bool hasOrigFaceRot = false;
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
    int actorPhysics = -1;
    int pawnAccel = -1;
    int pawnMesh = -1;
    int actorComps = -1;
    int primHiddenGame = -1;
    uint32_t mPrimHiddenGame = 0;
    int primBounds = -1;
    int primTrans = -1;
    int cylComp = -1;
    int cylH = -1;
    int curForm = -1;
    int robotForm = -1;
    int altForm = -1;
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
    int disableFaceRot = -1;
    uint32_t mDisableFaceRot = 0;
    int tipInitPawnRot = -1;
    int tipInitDesRot = -1;
    int planeSimEnabled = -1;
    uint32_t mPlaneSimEnabled = 0;
    int skelCtrlTickArr = -1;
    int skelCtrlStrength = -1;
    int lookAtAlpha = -1;
    int lookAtAlphaTarget = -1;
    int aimNodeAim = -1;
    int aimNodeAngleOff = -1;
    int animTipYawOff = -1;
    int animTipTurnAmt = -1;
    int animTipPrevYaw = -1;
    int turretDesRot = -1;
    int skelAnims = -1;
    int animChildren = -1;
    int animChildOff = -1;
    int animChildSz = 0;
    int animSeqName = -1;
    int animCurTime = -1;
    int animBlendTime = -1;
    int animSlotPlaying = -1;
    uint32_t mAnimSlotPlaying = 0;
    int formAnimator = -1;
    int animPlayers = -1;
    int playerNodeName = -1;
    int playerSlot = -1;
    int slotCustomIdx = -1;
    int skelAnimRate = -1;
    int skelPauseAnims = -1;
    uint32_t mSkelPauseAnims = 0;
    uintptr_t clsPrimComp = 0;
    uintptr_t clsSkelComp = 0;
    uintptr_t clsTnPawn = 0;
    uintptr_t clsSkelActor = 0;
    uintptr_t clsKActor = 0;
    uintptr_t clsAnimSeq = 0;
    uintptr_t clsAnimBlend = 0;
    uintptr_t clsAnimBlendList = 0;
    uintptr_t clsAnimSlot = 0;
    uintptr_t clsSkelLookAt = 0;
    uintptr_t clsSkelTurret = 0;
    uintptr_t clsAnimAimOffset = 0;
    uintptr_t clsAnimTurnInPlace = 0;
    uintptr_t clsPlaneForm = 0;
    void Init();
} g_off;

using FnCamTargetVec = float* (__fastcall*)(void* self, void*, float* outVec3, const void* cfg);
static FnCamTargetVec g_origFn8E42A0 = nullptr;
static FnCamTargetVec g_origFn8E0C60 = nullptr;

static bool IsCamTargetChainValid(void* self)
{
    uintptr_t s = (uintptr_t)self;
    if (s < 0x10000) return false;
    uintptr_t p0 = ReadU32(s + 0x3C);
    if (p0 < 0x10000) return false;
    uintptr_t p1 = ReadU32(p0 + 0x1D0);
    if (p1 < 0x10000) return false;
    uintptr_t p2 = ReadU32(p1 + 0x2C8);
    if (p2 < 0x10000) return false;
    return true;
}

static float* __fastcall HookFn8E42A0(void* self, void*, float* outVec3, const void* cfg)
{
    if (!CustomCharActive() && !CameraIsMenuMap()) return g_origFn8E42A0(self, nullptr, outVec3, cfg);
    uint8_t mode = 0;
    if (cfg && (uintptr_t)cfg >= 0x10000) ReadMem((uintptr_t)cfg + 0x0C, &mode, 1);
    if (mode == 1 && !IsCamTargetChainValid(self)) {
        static DWORD s_lastLog = 0;
        DWORD now = GetTickCount();
        if (!s_lastLog || now - s_lastLog > 5000u) {
            s_lastLog = now;
            Log("customchar: guarded NULL camera-target chain at +8E42A0 (self=%08X)", (unsigned)(uintptr_t)self);
        }
        if (outVec3 && (uintptr_t)outVec3 >= 0x10000) {
            __try { outVec3[0] = 0.0f; outVec3[1] = 0.0f; outVec3[2] = 0.0f; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return outVec3;
    }
    return g_origFn8E42A0(self, nullptr, outVec3, cfg);
}

static float* __fastcall HookFn8E0C60(void* self, void*, float* outVec3, const void* cfg)
{
    if (!CustomCharActive() && !CameraIsMenuMap()) return g_origFn8E0C60(self, nullptr, outVec3, cfg);
    if (!IsCamTargetChainValid(self)) {
        static DWORD s_lastLog = 0;
        DWORD now = GetTickCount();
        if (!s_lastLog || now - s_lastLog > 5000u) {
            s_lastLog = now;
            Log("customchar: guarded NULL camera-target chain at +8E0C60 (self=%08X)", (unsigned)(uintptr_t)self);
        }
        if (outVec3 && (uintptr_t)outVec3 >= 0x10000) {
            __try { outVec3[0] = 0.0f; outVec3[1] = 0.0f; outVec3[2] = 0.0f; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return outVec3;
    }
    return g_origFn8E0C60(self, nullptr, outVec3, cfg);
}

static void InstallCustomCharCrashGuards()
{
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    static const uint8_t kSig8E42A0[16] = {
        0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x68, 0x56, 0x57, 0x8B, 0x7D, 0x0C, 0x8A, 0x47
    };
    static const uint8_t kSig8E0C60[16] = {
        0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x58, 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x3C, 0x8B
    };
    uint8_t got[16] = {};
    bool ok1 = false, ok2 = false;
    if (ReadMem((uintptr_t)(base + 0x8E42A0u), got, sizeof got) && memcmp(got, kSig8E42A0, sizeof kSig8E42A0) == 0) {
        MH_STATUS s = MH_CreateHook(base + 0x8E42A0u, (void*)HookFn8E42A0, (void**)&g_origFn8E42A0);
        if (s == MH_OK) s = MH_EnableHook(base + 0x8E42A0u);
        ok1 = (s == MH_OK);
    }
    if (ReadMem((uintptr_t)(base + 0x8E0C60u), got, sizeof got) && memcmp(got, kSig8E0C60, sizeof kSig8E0C60) == 0) {
        MH_STATUS s = MH_CreateHook(base + 0x8E0C60u, (void*)HookFn8E0C60, (void**)&g_origFn8E0C60);
        if (s == MH_OK) s = MH_EnableHook(base + 0x8E0C60u);
        ok2 = (s == MH_OK);
    }
    Log("customchar: vehicle camera crash guards (+0x8E42A0=%s, +0x8E0C60=%s)",
        ok1 ? "ok" : "skip", ok2 ? "ok" : "skip");
}

void Offsets::Init() {
    if (ready) return;
    movieInfo = PropOffset("GFxUI.GFxMoviePlayer.MovieInfo");
    bMovieIsOpen = PropOffset("GFxUI.GFxMoviePlayer.bMovieIsOpen");
    actorLoc = PropOffset("Engine.Actor.Location");
    actorRot = PropOffset("Engine.Actor.Rotation");
    actorDrawScale = PropOffset("Engine.Actor.DrawScale");
    actorHidden = PropOffset("Engine.Actor.bHidden", &mHidden);
    actorVel = PropOffset("Engine.Actor.Velocity");
    actorPhysics = PropOffset("Engine.Actor.Physics");
    pawnAccel = PropOffset("Engine.Pawn.Acceleration");
    pawnMesh = PropOffset("Engine.Pawn.Mesh");
    actorComps = PropOffset("Engine.Actor.Components");
    primHiddenGame = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mPrimHiddenGame);
    primBounds = PropOffset("Engine.PrimitiveComponent.Bounds");
    primTrans = PropOffset("Engine.PrimitiveComponent.Translation");
    if (primTrans <= 0) primTrans = 0x190;
    cylComp = PropOffset("Engine.Pawn.CylinderComponent");
    cylH = PropOffset("Engine.CylinderComponent.CollisionHeight");
    curForm = PropOffset("TransGame.TnPawn._CurrentForm");
    robotForm = PropOffset("TransGame.TnPawn._RobotForm");
    altForm = PropOffset("TransGame.TnPawn._AltForm");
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
    disableFaceRot = PropOffset("TransGame.TnPawn._DisableFaceRotation", &mDisableFaceRot);
    tipInitPawnRot = PropOffset("TransGame.TnLocomotionTurnInPlace._InitialPawnRotation");
    tipInitDesRot = PropOffset("TransGame.TnLocomotionTurnInPlace._InitialDesiredRotation");
    planeSimEnabled = PropOffset("TransGame.TnPlaneForm._SimulationEnabled", &mPlaneSimEnabled);
    skelCtrlTickArr = PropOffset("Engine.SkeletalMeshComponent.SkelControlTickArray");
    skelCtrlStrength = PropOffset("Engine.SkelControlBase.ControlStrength");
    lookAtAlpha = PropOffset("Engine.SkelControlLookAt.LookAtAlpha");
    lookAtAlphaTarget = PropOffset("Engine.SkelControlLookAt.LookAtAlphaTarget");
    aimNodeAim = PropOffset("Engine.AnimNodeAimOffset.aim");
    aimNodeAngleOff = PropOffset("Engine.AnimNodeAimOffset.AngleOffset");
    animTipYawOff = PropOffset("TransGame.TnAnimTurnInPlace._YawOffset");
    animTipTurnAmt = PropOffset("TransGame.TnAnimTurnInPlace._TurnAmount");
    animTipPrevYaw = PropOffset("TransGame.TnAnimTurnInPlace._PreviousYaw");
    turretDesRot = PropOffset("HM_Engine.HmSkelControl_TurretConstrained.DesiredBoneRotation");
    skelAnims = PropOffset("Engine.SkeletalMeshComponent.Animations");
    animChildren = PropOffset("Engine.AnimNodeBlendBase.Children");
    animChildOff = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
    uintptr_t abcSt = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
    animChildSz = abcSt ? (int)(ReadU32(abcSt + 0x34) & 0xFFFF) : 0;
    animSeqName = PropOffset("Engine.AnimNodeSequence.AnimSeqName");
    animCurTime = PropOffset("Engine.AnimNodeSequence.CurrentTime");
    animBlendTime = PropOffset("Engine.AnimNodeBlendList.BlendTimeToGo");
    animSlotPlaying = PropOffset("Engine.AnimNodeSlot.bIsPlayingCustomAnim", &mAnimSlotPlaying);
    formAnimator = PropOffset("TransGame.TnRobotForm._Animator");
    animPlayers = PropOffset("TransGame.TnRobotAnimator.Players");
    playerNodeName = PropOffset("TransGame.TnCustomAnimationPlayer.AnimNodeName");
    playerSlot = PropOffset("TransGame.TnCustomAnimationPlayer.Slot");
    slotCustomIdx = PropOffset("Engine.AnimNodeSlot.CustomChildIdx");
    skelAnimRate = PropOffset("Engine.SkeletalMeshComponent.GlobalAnimRateScale");
    skelPauseAnims = PropOffset("Engine.SkeletalMeshComponent.bPauseAnims", &mSkelPauseAnims);
    clsPrimComp = FindObject("Engine.PrimitiveComponent");
    clsSkelComp = FindObject("Engine.SkeletalMeshComponent");
    clsTnPawn = FindObject("TransGame.TnPawn");
    if (!clsTnPawn) clsTnPawn = FindObject("TnPawn", FindObject("Class"));
    clsSkelActor = FindObject("Engine.SkeletalMeshActor");
    if (!clsSkelActor) clsSkelActor = FindObject("SkeletalMeshActor", FindObject("Class"));
    clsKActor = FindObject("Engine.KActor");
    clsAnimSeq = FindObject("AnimNodeSequence", FindObject("Class"));
    if (!clsAnimSeq) clsAnimSeq = FindObject("Engine.AnimNodeSequence");
    clsAnimBlend = FindObject("Engine.AnimNodeBlendBase");
    clsAnimBlendList = FindObject("Engine.AnimNodeBlendList");
    clsAnimSlot = FindObject("Engine.AnimNodeSlot");
    clsSkelLookAt = FindObject("Engine.SkelControlLookAt");
    clsSkelTurret = FindObject("HM_Engine.HmSkelControl_TurretConstrained");
    clsAnimAimOffset = FindObject("Engine.AnimNodeAimOffset");
    clsAnimTurnInPlace = FindObject("TransGame.TnAnimTurnInPlace");
    clsPlaneForm = FindObject("TransGame.TnPlaneForm");
    InstallCustomCharCrashGuards();
    ready = (movieInfo > 0 && bMovieIsOpen > 0 && actorLoc > 0 && actorRot > 0);
    Log("customchar: offsets ready=%d skelAnimRate=%d skelPauseAnims=%d/0x%X",
        ready ? 1 : 0, skelAnimRate, skelPauseAnims, mSkelPauseAnims);
}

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
bool  g_isFigurine = false;
float g_targetScale = kMaxScale;
float g_curScale = kMaxScale;
float g_worldScaleUU = kBaseWorldScale;
float g_camHeightOffsetM = 0.0f;
float g_smoothFocusZ = 200.0f;
bool  g_hasSmoothFocusZ = false;
int   g_displayedSlot = 0;
int   g_pendingSlot = 0;
int   g_swapPhase = 0;     // 0=idle, 1=spin-out/shrink, 2=spin-in/expand
float g_swapT = 0.0f;
int   g_swapDir = 1;
float g_userYawDeg = 0.0f;
float g_spinRemDeg = 0.0f;
float g_yawVelDeg = 0.0f;
bool  g_stickSpinActive = false;
int   g_lastDetentStep = 0;
int   g_lastSpinHand = 1;
bool  g_rayOnRightWing = false;
bool  g_rayOnWing = false;
int   g_factionId = 0; // 0 = Autobot, 1 = Decepticon
float g_recenterYawRad = 0.0f;
float g_recenterHeadPos[3] = {};
bool  g_hasRecenterHeadPos = false;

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
        const int minVis = g_active.load(std::memory_order_relaxed) ? 1 : 2;
        if (visPawns >= minVis) {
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
    if (g_off.disableFaceRot > 0 && g_off.mDisableFaceRot) {
        uint32_t cur = ReadU32(sp.ptr + g_off.disableFaceRot);
        if (!sp.hasOrigFaceRot) {
            sp.origFaceRotWord = cur;
            sp.hasOrigFaceRot = true;
        }
        uint32_t want = disable ? (cur | g_off.mDisableFaceRot)
                                : ((cur & ~g_off.mDisableFaceRot) | (sp.origFaceRotWord & g_off.mDisableFaceRot));
        if (want != cur) SafeWriteU32(sp.ptr + g_off.disableFaceRot, want);
    }
    if (disable) {
        const float zero[3] = { 0.0f, 0.0f, 0.0f };
        if (g_off.actorVel > 0) SafeWriteVec3(sp.ptr + g_off.actorVel, zero);
        if (g_off.pawnAccel > 0) SafeWriteVec3(sp.ptr + g_off.pawnAccel, zero);
    }
}

static void SyncPawnTurnInPlaceRot(SavedPawn& sp, const int rot[3])
{
    if (!sp.turnObj || !IsLiveObject(sp.turnObj)) return;
    if (g_off.tipInitPawnRot > 0) SafeWriteRot(sp.turnObj + g_off.tipInitPawnRot, rot);
    if (g_off.tipInitDesRot > 0) SafeWriteRot(sp.turnObj + g_off.tipInitDesRot, rot);
}

static uintptr_t g_suppressCachedComp = 0;
static std::vector<uintptr_t> g_suppressAimNodes;
static std::vector<uintptr_t> g_suppressTipNodes;

static void CollectSuppressAnimNodes(uintptr_t node, int depth, int& visited)
{
    if (!node || depth > 24 || visited >= 512 || !IsLiveObject(node)) return;
    visited++;
    if (g_off.clsAnimAimOffset && IsA(node, g_off.clsAnimAimOffset)) {
        g_suppressAimNodes.push_back(node);
    }
    if (g_off.clsAnimTurnInPlace && IsA(node, g_off.clsAnimTurnInPlace)) {
        g_suppressTipNodes.push_back(node);
    }
    if (g_off.clsAnimBlend && IsA(node, g_off.clsAnimBlend) &&
        g_off.animChildren > 0 && g_off.animChildOff >= 0 && g_off.animChildSz > 0) {
        uintptr_t cData = ReadU32(node + g_off.animChildren);
        uint32_t cNum = ReadU32(node + g_off.animChildren + 4);
        for (uint32_t i = 0; cData >= 0x10000 && i < cNum && i < 64; ++i) {
            uintptr_t ch = ReadU32(cData + i * (uint32_t)g_off.animChildSz + (uint32_t)g_off.animChildOff);
            if (ch && IsLiveObject(ch)) CollectSuppressAnimNodes(ch, depth + 1, visited);
        }
    }
}

static void SuppressPawnLookAtAndAim(uintptr_t skelComp, int targetYawUU)
{
    if (!skelComp || !IsLiveObject(skelComp)) return;
    if (g_off.skelCtrlTickArr > 0 && (g_off.clsSkelLookAt || g_off.clsSkelTurret)) {
        uintptr_t sData = ReadU32(skelComp + g_off.skelCtrlTickArr);
        uint32_t sNum = ReadU32(skelComp + g_off.skelCtrlTickArr + 4);
        for (uint32_t i = 0; sData >= 0x10000 && i < sNum && i < 64; ++i) {
            uintptr_t sc = ReadU32(sData + i * 4);
            if (!sc || !IsLiveObject(sc)) continue;
            if (g_off.clsSkelLookAt && IsA(sc, g_off.clsSkelLookAt)) {
                if (g_off.skelCtrlStrength > 0) SafeWriteFloat(sc + g_off.skelCtrlStrength, 0.0f);
                if (g_off.lookAtAlpha > 0) SafeWriteFloat(sc + g_off.lookAtAlpha, 0.0f);
                if (g_off.lookAtAlphaTarget > 0) SafeWriteFloat(sc + g_off.lookAtAlphaTarget, 0.0f);
            } else if (g_off.clsSkelTurret && IsA(sc, g_off.clsSkelTurret)) {
                if (g_off.skelCtrlStrength > 0) SafeWriteFloat(sc + g_off.skelCtrlStrength, 0.0f);
                if (g_off.turretDesRot > 0) {
                    const int zeroRot[3] = { 0, 0, 0 };
                    SafeWriteRot(sc + g_off.turretDesRot, zeroRot);
                }
            }
        }
    }
    if (g_suppressCachedComp != skelComp) {
        g_suppressCachedComp = skelComp;
        g_suppressAimNodes.clear();
        g_suppressTipNodes.clear();
        if (g_off.skelAnims > 0) {
            uintptr_t root = ReadU32(skelComp + g_off.skelAnims);
            int visited = 0;
            if (root && IsLiveObject(root)) CollectSuppressAnimNodes(root, 0, visited);
        }
    }
    for (uintptr_t n : g_suppressAimNodes) {
        if (!n || !IsLiveObject(n)) continue;
        if (g_off.aimNodeAim > 0) {
            SafeWriteFloat(n + g_off.aimNodeAim, 0.0f);
            SafeWriteFloat(n + g_off.aimNodeAim + 4, 0.0f);
        }
        if (g_off.aimNodeAngleOff > 0) {
            SafeWriteFloat(n + g_off.aimNodeAngleOff, 0.0f);
            SafeWriteFloat(n + g_off.aimNodeAngleOff + 4, 0.0f);
        }
    }
    for (uintptr_t n : g_suppressTipNodes) {
        if (!n || !IsLiveObject(n)) continue;
        if (g_off.animTipYawOff > 0) SafeWriteU32(n + g_off.animTipYawOff, 0);
        if (g_off.animTipTurnAmt > 0) SafeWriteU32(n + g_off.animTipTurnAmt, 0);
        if (g_off.animTipPrevYaw > 0) SafeWriteU32(n + g_off.animTipPrevYaw, (uint32_t)targetYawUU);
    }
}

struct RetiredPawn {
    uintptr_t ptr = 0;
    uint32_t name04 = 0;
};
static RetiredPawn g_retiredPawns[32] = {};
static int g_retiredHead = 0;

static void ClearRetiredPawns()
{
    memset(g_retiredPawns, 0, sizeof g_retiredPawns);
    g_retiredHead = 0;
}

static bool IsRetiredPawn(uintptr_t ptr, uint32_t name04)
{
    for (int i = 0; i < 32; ++i) {
        if (g_retiredPawns[i].ptr == ptr && g_retiredPawns[i].name04 == name04) return true;
    }
    return false;
}

static void SetPawnRenderHidden(SavedPawn& sp, bool hide)
{
    // Never mutate PrimitiveComponent.HiddenGame / bNeedsReattach on TnCustomizationPawn forms:
    // doing so fights UE3 TnTransformation (_RobotForm <-> _VehicleForm) and crashes at +8E42E4.
    // Inactive pawns are safely hidden via DrawScale=0.0001f + parked at z - 2000 in CustomCharTickGame.
    sp.compHiddenApplied = hide;
    sp.hasRenderHideState = true;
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

static uintptr_t GetCCUpdateTransformAddr()
{
    static int checked = 0;
    static uintptr_t addr = 0;
    if (!checked) {
        checked = 1;
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        uintptr_t ut = base ? (base + 0x337770u) : 0;
        const uint8_t kUtSig[6] = { 0x83, 0xEC, 0x1C, 0x56, 0x8B, 0xF1 };
        uint8_t got[6] = {};
        if (ut && ReadMem(ut, got, sizeof got) && memcmp(got, kUtSig, sizeof kUtSig) == 0) addr = ut;
    }
    return addr;
}

static void CallCCUpdateTransformSafe(uintptr_t utAddr, uintptr_t primComp)
{
    if (!utAddr || !primComp || !IsLiveObject(primComp)) return;
    if (g_off.clsPrimComp && !IsA(primComp, g_off.clsPrimComp)) return;
    if ((ReadU32(primComp + 0x38) & 1u) == 0) return;
    if (ReadU32(primComp + 0x30) < 0x10000) return;
    __try {
        typedef void(__thiscall* PFN_UpdateTransform)(void* primComp);
        ((PFN_UpdateTransform)utAddr)((void*)primComp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void SyncPawnTransformsImmediate(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    MarkPawnTransformsDirty(pawn);
    const uintptr_t utAddr = GetCCUpdateTransformAddr();
    if (!utAddr) return;
    if (g_off.curForm > 0) {
        uintptr_t cf = ReadU32(pawn + g_off.curForm);
        if (cf && IsLiveObject(cf)) {
            if (g_off.formMesh > 0) CallCCUpdateTransformSafe(utAddr, ReadU32(cf + g_off.formMesh));
            if (g_off.formAtts > 0) {
                uintptr_t fData = ReadU32(cf + g_off.formAtts);
                uint32_t fNum = ReadU32(cf + g_off.formAtts + 4);
                for (uint32_t fi = 0; fData >= 0x10000 && fi < fNum && fi < 64; ++fi)
                    CallCCUpdateTransformSafe(utAddr, ReadU32(fData + fi * 4));
            }
        }
    }
    if (g_off.pawnMesh > 0) CallCCUpdateTransformSafe(utAddr, ReadU32(pawn + g_off.pawnMesh));
    if (g_off.actorComps > 0) {
        uintptr_t cData = ReadU32(pawn + g_off.actorComps);
        uint32_t cNum = ReadU32(pawn + g_off.actorComps + 4);
        for (uint32_t ci = 0; cData >= 0x10000 && ci < cNum && ci < 48; ++ci)
            CallCCUpdateTransformSafe(utAddr, ReadU32(cData + ci * 4));
    }
}

struct CachedAnimTime {
    uint32_t seqName0;
    float curTime;
};
static CachedAnimTime g_cachedAnimTimes[64] = {};
static int g_cachedAnimCount = 0;
static int g_cachedAnimSlotIdx = -1;
static DWORD g_lastXformAt = 0;

struct AnimWalkCtx {
    bool restore;
    int visited;
    int synced;
    int blendZero;
    int slotsStopped;
    char seqSummary[160];
};

static void RecordAnimSeqTime(uint32_t nm0, float ct)
{
    if (!nm0 || !isfinite(ct)) return;
    for (int i = 0; i < g_cachedAnimCount; ++i) {
        if (g_cachedAnimTimes[i].seqName0 == nm0) {
            g_cachedAnimTimes[i].curTime = ct;
            return;
        }
    }
    if (g_cachedAnimCount < 64) {
        g_cachedAnimTimes[g_cachedAnimCount++] = { nm0, ct };
    }
}

static bool LookupAnimSeqTime(uint32_t nm0, float& outCt)
{
    for (int i = 0; i < g_cachedAnimCount; ++i) {
        if (g_cachedAnimTimes[i].seqName0 == nm0) {
            outCt = g_cachedAnimTimes[i].curTime;
            return true;
        }
    }
    return false;
}

static void WalkAnimTree(uintptr_t node, int depth, AnimWalkCtx& ctx)
{
    if (!node || depth > 24 || ctx.visited >= 512 || !IsLiveObject(node)) return;
    ctx.visited++;
    if (g_off.clsAnimSeq && IsA(node, g_off.clsAnimSeq) && g_off.animSeqName > 0 && g_off.animCurTime > 0) {
        uint32_t nm0 = ReadU32(node + g_off.animSeqName);
        float ct = 0.0f;
        if (nm0 != 0 && ReadMem(node + g_off.animCurTime, &ct, 4) && isfinite(ct)) {
            if (!ctx.restore) {
                RecordAnimSeqTime(nm0, ct);
            } else {
                float cachedCt = 0.0f;
                if (LookupAnimSeqTime(nm0, cachedCt)) {
                    SafeWriteFloat(node + g_off.animCurTime, cachedCt);
                    ctx.synced++;
                }
                char sn[48] = "";
                if (FNameStr(nm0, sn, sizeof sn) && sn[0]) {
                    size_t len = strlen(ctx.seqSummary);
                    if (len + 48 < sizeof ctx.seqSummary) {
                        snprintf(ctx.seqSummary + len, sizeof(ctx.seqSummary) - len, "%s%s(%.2f)",
                            len ? "," : "", sn, ct);
                    }
                }
            }
        }
    }
    if (ctx.restore && g_off.clsAnimBlendList && IsA(node, g_off.clsAnimBlendList) && g_off.animBlendTime > 0) {
        float bt = 0.0f;
        if (ReadMem(node + g_off.animBlendTime, &bt, 4) && isfinite(bt) && bt > 0.0f && bt < 5.0f) {
            SafeWriteFloat(node + g_off.animBlendTime, 0.0f);
            ctx.blendZero++;
        }
    }
    if (g_off.clsAnimBlend && IsA(node, g_off.clsAnimBlend) &&
        g_off.animChildren > 0 && g_off.animChildOff >= 0 && g_off.animChildSz > 0) {
        uintptr_t cData = ReadU32(node + g_off.animChildren);
        uint32_t cNum = ReadU32(node + g_off.animChildren + 4);
        for (uint32_t i = 0; cData >= 0x10000 && i < cNum && i < 64; ++i) {
            uintptr_t ch = ReadU32(cData + i * (uint32_t)g_off.animChildSz + (uint32_t)g_off.animChildOff);
            if (ch && IsLiveObject(ch)) WalkAnimTree(ch, depth + 1, ctx);
        }
    }
}

static void InspectAndSyncAnimatorSlots(uintptr_t pawn, bool restore, AnimWalkCtx& ctx, char* slotSummary, size_t cap)
{
    if (slotSummary && cap) slotSummary[0] = '\0';
    if (!pawn || !IsLiveObject(pawn) || g_off.curForm <= 0 || g_off.formAnimator <= 0 ||
        g_off.animPlayers <= 0 || g_off.playerSlot < 0 || g_off.animSlotPlaying <= 0 || !g_off.mAnimSlotPlaying) {
        return;
    }
    uintptr_t cf = ReadU32(pawn + g_off.curForm);
    if (!cf || !IsLiveObject(cf)) return;
    uintptr_t anim = ReadU32(cf + g_off.formAnimator);
    if (!anim || !IsLiveObject(anim)) return;
    uintptr_t pData = ReadU32(anim + g_off.animPlayers);
    uint32_t pNum = ReadU32(anim + g_off.animPlayers + 4);
    const bool allowStopFlourish = (GetTickCount() - g_lastXformAt > 1500u);
    for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 24; ++pi) {
        uintptr_t pl = ReadU32(pData + pi * 4);
        if (!pl || !IsLiveObject(pl)) continue;
        uintptr_t sl = ReadU32(pl + g_off.playerSlot);
        if (!sl || !IsLiveObject(sl)) continue;
        if ((ReadU32(sl + g_off.animSlotPlaying) & g_off.mAnimSlotPlaying) == 0) continue;

        char slotNm[48] = "";
        if (g_off.playerNodeName >= 0) FNameStr(ReadU32(pl + g_off.playerNodeName), slotNm, sizeof slotNm);
        if (!slotNm[0]) snprintf(slotNm, sizeof slotNm, "slot%u", pi);

        uint32_t nm0 = 0;
        float ct = 0.0f;
        uintptr_t ch = 0;
        if (g_off.animChildren > 0 && g_off.animChildOff >= 0 && g_off.animChildSz > 0) {
            uintptr_t cData = ReadU32(sl + g_off.animChildren);
            uint32_t cNum = ReadU32(sl + g_off.animChildren + 4);
            int idx = (g_off.slotCustomIdx > 0) ? (int)ReadU32(sl + g_off.slotCustomIdx) : 1;
            if (idx < 0 || (uint32_t)idx >= cNum) idx = (cNum > 1) ? 1 : 0;
            if (cData >= 0x10000 && (uint32_t)idx < cNum && cNum <= 16) {
                ch = ReadU32(cData + (uint32_t)idx * (uint32_t)g_off.animChildSz + (uint32_t)g_off.animChildOff);
                if (ch && IsLiveObject(ch) && g_off.clsAnimSeq && IsA(ch, g_off.clsAnimSeq) &&
                    g_off.animSeqName > 0 && g_off.animCurTime > 0) {
                    nm0 = ReadU32(ch + g_off.animSeqName);
                    ReadMem(ch + g_off.animCurTime, &ct, 4);
                }
            }
        }
        if (!restore) {
            if (nm0) RecordAnimSeqTime(nm0, ct);
        } else {
            char seqNm[48] = "";
            if (nm0) FNameStr(nm0, seqNm, sizeof seqNm);
            float cachedCt = 0.0f;
            if (nm0 && LookupAnimSeqTime(nm0, cachedCt)) {
                SafeWriteFloat(ch + g_off.animCurTime, cachedCt);
                ctx.synced++;
            } else if (allowStopFlourish) {
                EngineStopSlotAnim(sl, 0.0f);
                ctx.slotsStopped++;
            }
            if (slotSummary && cap) {
                size_t len = strlen(slotSummary);
                if (len + 64 < cap) {
                    snprintf(slotSummary + len, cap - len, "%s%s:%s(%.2f)",
                        len ? "," : "", slotNm, seqNm[0] ? seqNm : "?", ct);
                }
            }
        }
    }
}

static void RecordAnimTreeState(uintptr_t pawn, uintptr_t skelComp, int slotIdx)
{
    if (!skelComp || !IsLiveObject(skelComp) || g_off.skelAnims <= 0) return;
    uintptr_t root = ReadU32(skelComp + g_off.skelAnims);
    if (!root || !IsLiveObject(root)) return;
    g_cachedAnimCount = 0;
    g_cachedAnimSlotIdx = slotIdx;
    AnimWalkCtx ctx = {};
    ctx.restore = false;
    WalkAnimTree(root, 0, ctx);
    InspectAndSyncAnimatorSlots(pawn, false, ctx, nullptr, 0);
}

static void RestoreAnimTreeState(uintptr_t pawn, uintptr_t skelComp, int slotIdx, bool quiet = false)
{
    if (!skelComp || !IsLiveObject(skelComp) || g_off.skelAnims <= 0) return;
    if (slotIdx != g_cachedAnimSlotIdx || g_cachedAnimCount <= 0) return;
    uintptr_t root = ReadU32(skelComp + g_off.skelAnims);
    if (!root || !IsLiveObject(root)) return;
    AnimWalkCtx ctx = {};
    ctx.restore = true;
    WalkAnimTree(root, 0, ctx);
    char slotSummary[160] = "";
    InspectAndSyncAnimatorSlots(pawn, true, ctx, slotSummary, sizeof slotSummary);
    if (!quiet || ctx.slotsStopped > 0 || ctx.blendZero > 0) {
        Log("customchar: part-swap anim sync slot[%d] visited=%d synced=%d blendZero=%d slotsStopped=%d seqs=[%s] slots=[%s]",
            slotIdx, ctx.visited, ctx.synced, ctx.blendZero, ctx.slotsStopped, ctx.seqSummary, slotSummary);
    }
}

static void RetireAndHidePawn(uintptr_t ptr, uint32_t name04)
{
    if (!ptr) return;
    g_retiredPawns[g_retiredHead] = { ptr, name04 };
    g_retiredHead = (g_retiredHead + 1) & 31;
    if (!IsLiveObject(ptr)) return;
    SetActorHidden(ptr, true);
    if (g_off.actorDrawScale > 0) SafeWriteFloat(ptr + g_off.actorDrawScale, 0.0001f);
    float parkPos[3] = {
        g_hasCenterAnchor ? g_centerAnchorPos[0] : -45.0f,
        g_hasCenterAnchor ? g_centerAnchorPos[1] : -216.0f,
        g_stageFloorZ - 1200.0f
    };
    SafeWriteVec3(ptr + g_off.actorLoc, parkPos);
    SyncPawnTransformsImmediate(ptr);
}

static bool IsPawnFormVehicle(uintptr_t pawn, uintptr_t cf)
{
    if (!pawn || !cf || !IsLiveObject(cf)) return false;
    if (g_off.altForm > 0) {
        uintptr_t af = ReadU32(pawn + g_off.altForm);
        if (af && cf == af) return true;
    }
    if (g_off.robotForm > 0) {
        uintptr_t rf = ReadU32(pawn + g_off.robotForm);
        if (rf && cf != rf) return true;
    }
    uintptr_t cfCls = ObjClass(cf);
    if (cfCls) {
        char fn[64] = "";
        if (ObjName(cfCls, fn, sizeof fn) && fn[0]) {
            if (!strstr(fn, "Robot")) return true;
        }
    }
    return false;
}

static void FreezeVehicleFormLocked(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    EngineSetActorPhysics(pawn, 0);
    const float zero[3] = { 0.0f, 0.0f, 0.0f };
    if (g_off.actorVel > 0) SafeWriteVec3(pawn + g_off.actorVel, zero);
    if (g_off.pawnAccel > 0) SafeWriteVec3(pawn + g_off.pawnAccel, zero);
    if (g_off.curForm > 0 && g_off.clsPlaneForm && g_off.planeSimEnabled > 0 && g_off.mPlaneSimEnabled) {
        uintptr_t cf = ReadU32(pawn + g_off.curForm);
        if (cf && IsLiveObject(cf) && IsA(cf, g_off.clsPlaneForm)) {
            uint32_t cur = ReadU32(cf + g_off.planeSimEnabled);
            if ((cur & g_off.mPlaneSimEnabled) != 0) {
                SafeWriteU32(cf + g_off.planeSimEnabled, cur & ~g_off.mPlaneSimEnabled);
            }
        }
    }
}

static void FreezePawnPhysicsLocked(SavedPawn& sp)
{
    if (!sp.ptr || !IsLiveObject(sp.ptr)) return;
    if (!sp.hasOrigPhysics && g_off.actorPhysics > 0) {
        uint8_t ph = 1;
        ReadMem(sp.ptr + g_off.actorPhysics, &ph, 1);
        sp.origPhysics = ph;
        sp.hasOrigPhysics = true;
    }
    EngineSetActorPhysics(sp.ptr, 0);
    const float zero[3] = { 0.0f, 0.0f, 0.0f };
    if (g_off.actorVel > 0) SafeWriteVec3(sp.ptr + g_off.actorVel, zero);
    if (g_off.pawnAccel > 0) SafeWriteVec3(sp.ptr + g_off.pawnAccel, zero);
    if (sp.isVehicleForm) FreezeVehicleFormLocked(sp.ptr);
}

static void SetPawnAnimFrozenLocked(SavedPawn& sp, uintptr_t fm, bool freeze)
{
    if (!fm || !IsLiveObject(fm)) return;
    if (freeze) {
        if (sp.animFrozenMesh != fm) {
            float rate = 1.0f;
            if (g_off.skelAnimRate > 0) ReadMem(fm + g_off.skelAnimRate, &rate, sizeof rate);
            if (!isfinite(rate) || rate <= 0.01f) rate = 1.0f;
            sp.origAnimRate = rate;
            sp.animFrozenMesh = fm;
            sp.hasOrigAnimState = true;
            sp.animFrozenApplied = false;
        }
        if (g_off.skelAnimRate > 0) SafeWriteFloat(fm + g_off.skelAnimRate, 0.0f);
        if (g_off.skelPauseAnims > 0 && g_off.mSkelPauseAnims) {
            uint32_t cur = ReadU32(fm + g_off.skelPauseAnims);
            if ((cur & g_off.mSkelPauseAnims) == 0) {
                SafeWriteU32(fm + g_off.skelPauseAnims, cur | g_off.mSkelPauseAnims);
            }
        }
        if (!sp.animFrozenApplied) {
            sp.animFrozenApplied = true;
            Log("customchar: froze showcase anim on %s (mesh=%08X, phys=None)", sp.name, (unsigned)fm);
        }
    } else {
        if (g_off.skelAnimRate > 0) {
            float restoreRate = (sp.hasOrigAnimState && sp.origAnimRate > 0.01f) ? sp.origAnimRate : 1.0f;
            SafeWriteFloat(fm + g_off.skelAnimRate, restoreRate);
        }
        if (g_off.skelPauseAnims > 0 && g_off.mSkelPauseAnims) {
            uint32_t cur = ReadU32(fm + g_off.skelPauseAnims);
            if ((cur & g_off.mSkelPauseAnims) != 0) {
                SafeWriteU32(fm + g_off.skelPauseAnims, cur & ~g_off.mSkelPauseAnims);
            }
        }
        sp.animFrozenApplied = false;
    }
}

static uintptr_t GetActiveFormMesh(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return 0;
    uintptr_t pm = 0;
    if (g_off.curForm > 0 && g_off.formMesh > 0) {
        uintptr_t cf = ReadU32(pawn + g_off.curForm);
        if (cf && IsLiveObject(cf)) pm = ReadU32(cf + g_off.formMesh);
    }
    if ((!pm || !IsLiveObject(pm)) && g_off.pawnMesh > 0) {
        pm = ReadU32(pawn + g_off.pawnMesh);
    }
    return (pm && IsLiveObject(pm)) ? pm : 0;
}

static void MeasurePawnUnscaledBounds(SavedPawn& sp, const float actorPos[3], bool force = false)
{
    if (!sp.ptr || !IsLiveObject(sp.ptr)) return;
    float curDs = 1.0f;
    if (g_off.actorDrawScale > 0) {
        float ds = 1.0f;
        if (ReadMem(sp.ptr + g_off.actorDrawScale, &ds, 4) && isfinite(ds) && ds >= 0.05f && ds <= 10.0f)
            curDs = ds;
    }
    uintptr_t cf = 0;
    if (g_off.curForm > 0) {
        cf = ReadU32(sp.ptr + g_off.curForm);
        if (cf && IsLiveObject(cf)) sp.lastFormPtr = cf;
    }
    const bool isVeh = IsPawnFormVehicle(sp.ptr, cf);
    sp.isVehicleForm = isVeh;

    // Preserve cached Robot bounds across part swaps unless force==true (placeholder->real upgrade);
    // reuse cached Vehicle bounds unless forced.
    if (!isVeh && sp.hasRobotBounds && !force) {
        sp.unscaledFeetOffZ = sp.robotFeetOffZ;
        sp.unscaledHeightUU = sp.robotHeightUU;
        sp.feetOffZ = sp.unscaledFeetOffZ * sp.origDrawScale;
        return;
    }
    if (isVeh && sp.hasVehBounds && !force) {
        sp.unscaledFeetOffZ = sp.vehFeetOffZ;
        sp.unscaledHeightUU = sp.vehHeightUU;
        sp.feetOffZ = sp.unscaledFeetOffZ * sp.origDrawScale;
        return;
    }

    uintptr_t pm = GetActiveFormMesh(sp.ptr);
    float feetOff = 0.0f;
    float heightUU = 0.0f;
    bool gotValidBounds = false;
    if (pm && g_off.primBounds > 0) {
        float b[7] = {};
        if (ReadMem(pm + g_off.primBounds, b, sizeof b) &&
            isfinite(b[0]) && isfinite(b[1]) && isfinite(b[2]) && isfinite(b[5]) &&
            b[5] > 5.0f && b[5] < 450.0f) {
            if (!isVeh) {
                if (fabsf(b[0] - actorPos[0]) < 150.0f && fabsf(b[1] - actorPos[1]) < 150.0f) {
                    float candFeet = (actorPos[2] - (b[2] - b[5])) / curDs;
                    float candH = (b[5] * 2.0f) / curDs;
                    if (candFeet >= 15.0f && candFeet <= 360.0f) {
                        feetOff = candFeet;
                        heightUU = candH;
                        gotValidBounds = true;
                    }
                }
            } else {
                float compTrans[3] = {};
                ReadMem(pm + g_off.primTrans, compTrans, sizeof compTrans);
                // Skip mid-transform animation transients (e.g. compTrans.z = -144)
                if (isfinite(compTrans[2]) && compTrans[2] > -90.0f) {
                    float transDrop = (compTrans[2] < 0.0f) ? (-compTrans[2] / curDs) : 0.0f;
                    float halfZ = b[5] / curDs;
                    float candVeh = halfZ + transDrop;
                    bool isPlane = (cf && g_off.clsPlaneForm && IsA(cf, g_off.clsPlaneForm));
                    if (isPlane && candVeh < 115.0f) candVeh = 115.0f;
                    if (candVeh >= 45.0f && candVeh <= 180.0f) {
                        feetOff = candVeh;
                        heightUU = std::max(halfZ * 2.0f, 60.0f);
                        gotValidBounds = true;
                    }
                }
            }
        }
    }

    if (!isVeh) {
        if (!gotValidBounds && g_off.cylComp > 0 && g_off.cylH > 0) {
            uintptr_t cyl = ReadU32(sp.ptr + g_off.cylComp);
            float ch = 0.0f;
            if (cyl && IsLiveObject(cyl) && ReadMem(cyl + g_off.cylH, &ch, 4) && isfinite(ch) && ch >= 15.0f && ch <= 360.0f) {
                feetOff = ch;
                heightUU = ch * 2.0f;
                gotValidBounds = true;
            }
        }
        if (gotValidBounds && (!sp.hasRobotBounds || force)) {
            sp.robotFeetOffZ = feetOff;
            sp.robotHeightUU = (heightUU >= 30.0f && heightUU <= 720.0f) ? heightUU : (feetOff * 2.0f);
            if (!sp.origHidden) sp.hasRobotBounds = true;
        }
        sp.unscaledFeetOffZ = sp.robotFeetOffZ;
        sp.unscaledHeightUU = sp.robotHeightUU;
        sp.feetOffZ = sp.unscaledFeetOffZ * sp.origDrawScale;
        sp.origFloorZ = sp.origPos[2] - sp.feetOffZ;
    } else {
        if (gotValidBounds) {
            sp.vehFeetOffZ = feetOff;
            sp.vehHeightUU = (heightUU >= 20.0f && heightUU <= 300.0f) ? heightUU : (feetOff * 2.0f);
            sp.hasVehBounds = true;
        }
        sp.unscaledFeetOffZ = sp.vehFeetOffZ;
        sp.unscaledHeightUU = sp.vehHeightUU;
        sp.feetOffZ = sp.unscaledFeetOffZ * sp.origDrawScale;
    }
}

static void RestoreMeshRot(SavedPawn& sp)
{
    if (sp.hasOrigMeshRot && sp.meshRotComp && IsLiveObject(sp.meshRotComp) && g_off.primRot > 0 &&
        (ReadU32(sp.meshRotComp + 0x38) & 1u) != 0) {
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
        if (sp.animFrozenMesh) {
            SetPawnAnimFrozenLocked(sp, sp.animFrozenMesh, false);
        }
        if (sp.hasOrigPhysics) {
            EngineSetActorPhysics(sp.ptr, sp.origPhysics);
        }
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
    // Anchor on slot[2]'s flat circular brass pedestal ((-45, -216)) instead of the y=-11 midpoint
    // where the central hangar red/orange console pod (x=+114, y=+13) obstructs the figurine's feet!
    if (g_pawns.size() >= 3) {
        g_centerAnchorPos[0] = g_pawns[2].origPos[0];
        g_centerAnchorPos[1] = g_pawns[2].origPos[1];
        g_centerAnchorPos[2] = g_pawns[2].origPos[2];
    } else {
        const float invN = 1.0f / (float)g_pawns.size();
        g_centerAnchorPos[0] = sx * invN;
        g_centerAnchorPos[1] = sy * invN;
        g_centerAnchorPos[2] = minOrigZ;
    }
    // Face straight down the clear +X deck aisle (frontYaw = 0 deg)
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
    g_displayedSlot = 0;
    g_pendingSlot = 0;
    g_swapPhase = 0;
    g_swapT = 0.0f;
    g_smoothFocusZ = g_stageFloorZ + 178.0f;
    g_hasSmoothFocusZ = true;
    g_camFocusPos[0] = g_centerAnchorPos[0];
    g_camFocusPos[1] = g_centerAnchorPos[1];
    g_camFocusPos[2] = g_smoothFocusZ;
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

static void StartSlotSwapLocked(int targetSlot, int dirHint)
{
    if (g_pawns.empty()) return;
    int n = (int)g_pawns.size();
    targetSlot = std::max(0, std::min(n - 1, targetSlot));
    g_activeSlot = targetSlot;
    g_pendingSlot = targetSlot;
    if (g_subMode.load(std::memory_order_relaxed) == kCCModeEdit) {
        g_displayedSlot = targetSlot;
        g_swapPhase = 0;
        g_swapT = 0.0f;
        return;
    }
    if (targetSlot == g_displayedSlot) {
        if (g_swapPhase == 1) {
            g_swapPhase = 2;
            g_swapT = Clampf(1.0f - g_swapT, 0.0f, 1.0f);
        }
        return;
    }
    g_swapDir = (dirHint != 0) ? ((dirHint > 0) ? 1 : -1) : ((targetSlot > g_displayedSlot) ? 1 : -1);
    if (g_swapPhase == 0) {
        g_swapPhase = 1;
        g_swapT = 0.0f;
    } else if (g_swapPhase == 2) {
        g_swapPhase = 1;
        g_swapT = Clampf(1.0f - g_swapT, 0.0f, 1.0f);
    }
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
        uint32_t aName04 = ReadU32(a + 0x04);
        if (IsRetiredPawn(a, aName04)) continue;
        bool already = false;
        for (const auto& sp : g_pawns) {
            if (sp.ptr == a && aName04 == sp.name04) { already = true; break; }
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
        const uintptr_t oldPtr = sp.ptr;
        const uint32_t oldName04 = sp.name04;
        const bool wasHiddenPlaceholder = sp.origHidden;
        const float prevOrigZ = sp.origPos[2];
        SavedPawn np = sp;
        np.ptr = a;
        np.name04 = aName04;
        np.origHidden = false;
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
        np.hasOrigFaceRot = false;
        np.lastFormPtr = 0;
        np.loggedVehDiv = false;
        const bool needForceBounds = wasHiddenPlaceholder || !sp.hasRobotBounds ||
                                     (bestDy < 140.0f && fabsf(pos[2] - prevOrigZ) > 20.0f);
        MeasurePawnUnscaledBounds(np, pos, needForceBounds);
        float pedFeet = 0.0f;
        if (!np.isVehicleForm && bestDy < 140.0f) {
            pedFeet = (pos[2] - g_stageFloorZ) / std::max(0.1f, np.origDrawScale);
            if (pedFeet >= 100.0f && pedFeet <= 360.0f &&
                (needForceBounds || fabsf(np.robotFeetOffZ - pedFeet) > 25.0f)) {
                np.robotFeetOffZ = pedFeet;
                if (np.robotHeightUU < pedFeet * 1.85f || np.robotHeightUU > pedFeet * 2.4f)
                    np.robotHeightUU = pedFeet * 2.0f;
                np.hasRobotBounds = true;
                np.unscaledFeetOffZ = np.robotFeetOffZ;
                np.unscaledHeightUU = np.robotHeightUU;
                np.feetOffZ = np.unscaledFeetOffZ * np.origDrawScale;
                np.origFloorZ = pos[2] - np.feetOffZ;
            }
        }
        ObjName(a, np.name, sizeof np.name);
        sp = np;
        sp.justAdoptedFrames = 4;
        sp.unfreezeAnimUntil = GetTickCount() + 300u;
        sp.animFrozenMesh = 0;
        sp.animFrozenApplied = false;
        sp.hasOrigPhysics = false;
        if (oldPtr && oldPtr != a) {
            RetireAndHidePawn(oldPtr, oldName04);
        }
        // Immediately snap active respawned pawn in-place on frame 0 (zero flicker at old pedestal!)
        SetPawnTurnDisabled(sp, true);
        const bool inEditNow = (g_subMode.load(std::memory_order_relaxed) == kCCModeEdit);
        const int curDispSlot = inEditNow ? g_activeSlot : g_displayedSlot;
        if (slot == curDispSlot && g_hasCenterAnchor) {
            FreezePawnPhysicsLocked(sp);
            const float tFull = Clampf((g_curScale - kFigurineScale) / (1.0f - kFigurineScale), 0.0f, 1.0f);
            const float standEyeZ = g_stageFloorZ + 178.0f;
            const float groundedZ = g_stageFloorZ + sp.unscaledFeetOffZ * g_curScale;
            const float floatingZ = (standEyeZ - 14.0f) - (sp.unscaledHeightUU * 0.5f - sp.unscaledFeetOffZ) * g_curScale;
            float snapPos[3] = { g_centerAnchorPos[0], g_centerAnchorPos[1], groundedZ * tFull + floatingZ * (1.0f - tFull) };
            const int spinYawUU = (int)lroundf((g_userYawDeg + g_spinRemDeg) * (65536.0f / 360.0f));
            int targetActorRot[3] = {
                g_centerAnchorRot[0],
                (g_centerAnchorRot[1] - spinYawUU) & 0xFFFF,
                g_centerAnchorRot[2]
            };
            SafeWriteVec3(sp.ptr + g_off.actorLoc, snapPos);
            SafeWriteRot(sp.ptr + g_off.actorRot, targetActorRot);
            SyncPawnTurnInPlaceRot(sp, targetActorRot);
            if (g_off.actorDrawScale > 0) SafeWriteFloat(sp.ptr + g_off.actorDrawScale, sp.origDrawScale * g_curScale);
            uintptr_t fm = GetActiveFormMesh(sp.ptr);
            if (fm) SuppressPawnLookAtAndAim(fm, targetActorRot[1]);
            if (inEditNow && !sp.isVehicleForm) {
                RestoreAnimTreeState(sp.ptr, fm, slot);
            }
            SyncPawnTransformsImmediate(sp.ptr);
        } else if (g_hasCenterAnchor) {
            if (g_off.actorDrawScale > 0) SafeWriteFloat(sp.ptr + g_off.actorDrawScale, 0.0001f);
            float parkPos[3] = { g_centerAnchorPos[0], g_centerAnchorPos[1], g_stageFloorZ - 1200.0f };
            SafeWriteVec3(sp.ptr + g_off.actorLoc, parkPos);
            SyncPawnTransformsImmediate(sp.ptr);
        }
        Log("customchar: adopted respawned pawn slot[%d] ptr=%08X name=%s pos=(%.0f,%.0f,%.0f) feet=%.0f h=%.0f (pedFeet=%.0f)",
            slot, (unsigned)a, np.name, pos[0], pos[1], pos[2], np.unscaledFeetOffZ, np.unscaledHeightUU, pedFeet);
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

    // Execute queued Flash class-focus sync (property sets only — AS2 invokes run safely in CustomCharTickGfx outside Display()!)
    int focusReq = -1;
    {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        focusReq = g_pendingFocusSlot;
        g_pendingFocusSlot = -1;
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
    {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        if (flashSlot >= 0 && flashSlot < (int)g_pawns.size()) {
            g_nativeSlot = flashSlot;
            const bool syncProtected = (g_focusSyncUntil != 0 && (int)(g_focusSyncUntil - now) > 0);
            if (!syncProtected && g_pendingFocusSlot < 0 && g_curPulseMask == 0 && g_pulseQueue.empty() && g_activeSlot != flashSlot) {
                StartSlotSwapLocked(flashSlot, flashSlot - g_activeSlot);
                snprintf(g_classLabel, sizeof g_classLabel, "%s", g_pawns[flashSlot].label);
                Log("customchar: flash synced active slot -> %d (%s)", flashSlot, g_classLabel);
            }
        }
        if (g_pendingEditAfterFocus) {
            if (g_nativeSlot == g_activeSlot || (int)(now - g_pendingEditDeadline) >= 0) {
                g_pendingEditAfterFocus = false;
                g_invokeQueue.push_back({ "_global.currentMenu.modifyCharacter", XINPUT_GAMEPAD_A });
            }
        }
    }

    char txt[96] = "";
    if (GfxMovieText(view, "_root.className_txt.text", txt, sizeof txt) ||
        GfxMovieText(view, "_root.m_classText.text", txt, sizeof txt) ||
        GfxMovieText(view, "_global.currentMenu.className_txt.text", txt, sizeof txt)) {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        if (txt[0]) snprintf(g_classLabel, sizeof g_classLabel, "%s", txt);
    }
    char lvl[64] = "";
    if (GfxMovieText(view, "_root.level_txt.text", lvl, sizeof lvl) ||
        GfxMovieText(view, "_root.m_levelText.text", lvl, sizeof lvl) ||
        GfxMovieText(view, "_global.currentMenu.level_txt.text", lvl, sizeof lvl) ||
        GfxMovieText(view, "_global.hms.data.CharacterData.SelectedCharacter.level", lvl, sizeof lvl)) {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        if (lvl[0]) snprintf(g_levelLabel, sizeof g_levelLabel, "%s", lvl);
    }
    char fac[64] = "";
    int detectedFaction = -1;
    if (GfxMovieText(view, "_global.hms.data.CharacterData.SelectedCharacter.faction", fac, sizeof fac) ||
        GfxMovieText(view, "_global.currentMenu.faction", fac, sizeof fac) ||
        GfxMovieText(view, "_global.factionPreview", fac, sizeof fac)) {
        if (strstr(fac, "Decept") || strstr(fac, "decept") || strcmp(fac, "1") == 0) detectedFaction = 1;
        else if (strstr(fac, "Auto") || strstr(fac, "auto") || strcmp(fac, "0") == 0) detectedFaction = 0;
    } else {
        bool bAuto = false;
        if (GfxMovieBool(view, "_global.hms.data.CharacterData.SelectedCharacter.isAutobot", bAuto)) {
            detectedFaction = bAuto ? 0 : 1;
        }
    }
    if (detectedFaction >= 0) {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        g_factionId = detectedFaction;
    }
}

// Game-thread AS2 invoke runner (called from GfxTick() OUTSIDE GFxMovieView::Display(), safe for UE3 actor/form mutations!)
void CustomCharTickGfx()
{
    if (!CustomCharActive()) return;
    void* view = g_ccView.load(std::memory_order_acquire);
    if (!view) return;
    std::vector<QueuedInvoke> pending;
    {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        if (g_invokeQueue.empty()) return;
        pending.swap(g_invokeQueue);
    }
    for (const auto& item : pending) {
        bool ok = GfxMovieInvoke(view, item.method.c_str());
        Log("customchar: gfx-tick invoke %s -> %s", item.method.c_str(), ok ? "OK" : "FAIL");
        if (!ok && item.fallbackMask != 0) {
            std::lock_guard<std::mutex> lock(g_ccMtx);
            QueuePulseLocked(item.fallbackMask);
            Log("customchar: gfx-tick invoke fallback pulse 0x%04X", item.fallbackMask);
        }
    }
}

void CustomCharDeactivate(const char* reason)
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    const bool wasActive = g_active.exchange(false, std::memory_order_release);
    g_subMode.store(kCCModeOff, std::memory_order_release);
    g_ccView.store(nullptr, std::memory_order_release);
    RestoreAllPawnsLocked();
    ClearRetiredPawns();
    g_suppressCachedComp = 0;
    g_suppressAimNodes.clear();
    g_suppressTipNodes.clear();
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
    g_rayOnWing = false;
    g_recenterYawRad = 0.0f;
    g_recenterHeadPos[0] = g_recenterHeadPos[1] = g_recenterHeadPos[2] = 0.0f;
    g_hasRecenterHeadPos = false;
    g_lastSpinHand = 1;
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
        ClearRetiredPawns();
        g_suppressCachedComp = 0;
        g_suppressAimNodes.clear();
        g_suppressTipNodes.clear();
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
        g_isFigurine = false;
        g_targetScale = kMaxScale;
        g_curScale = kMaxScale;
        g_worldScaleUU = kBaseWorldScale;
        g_camHeightOffsetM = 0.0f;
        g_hasSmoothFocusZ = false;
        g_displayedSlot = 0;
        g_pendingSlot = 0;
        g_swapPhase = 0;
        g_swapT = 0.0f;
        g_swapDir = 1;
        g_userYawDeg = 0.0f;
        g_spinRemDeg = 0.0f;
        g_yawVelDeg = 0.0f;
        g_stickSpinActive = false;
        g_lastDetentStep = 0;
        g_lastSpinHand = 1;
        g_factionId = 0;
        g_recenterYawRad = 0.0f;
        g_recenterHeadPos[0] = g_recenterHeadPos[1] = g_recenterHeadPos[2] = 0.0f;
        g_hasRecenterHeadPos = false;
        g_camFocusValid = false;
        g_pulseQueue.clear();
        g_curPulseMask = 0;
        g_levelLabel[0] = '\0';
        g_factionLabel[0] = '\0';
        memcpy(g_lastRawCamPos, rawCamPos, sizeof g_lastRawCamPos);
        g_lastRawCamYaw = rawYaw;
        g_haveRawCam = true;
        ScanHangarPawnsLocked(rawCamPos, rawPitch, rawYaw);
        Log("customchar: ACTIVE (mov=%08X view=%p pawns=%d activeSlot=%d full1to1=1)",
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

    const bool inEditMode = (g_subMode.load(std::memory_order_relaxed) == kCCModeEdit);
    bool anyPawnDead = false;
    for (const auto& sp : g_pawns) {
        if (!sp.ptr || !IsLiveObject(sp.ptr) || ReadU32(sp.ptr + 0x04) != sp.name04) { anyPawnDead = true; break; }
    }
    bool activeHiddenNow = false;
    if (!anyPawnDead && g_off.actorHidden > 0 && g_off.mHidden &&
        g_activeSlot >= 0 && g_activeSlot < (int)g_pawns.size() && g_pawns[g_activeSlot].ptr) {
        activeHiddenNow = ((ReadU32(g_pawns[g_activeSlot].ptr + g_off.actorHidden) & g_off.mHidden) != 0);
    }
    const DWORD respawnInterval = inEditMode ? 0u : 120u;
    if (anyPawnDead || activeHiddenNow || now - g_lastRespawnScanAt >= respawnInterval) {
        g_lastRespawnScanAt = now;
        RefreshRespawnedPawnsLocked();
    }

    // Clear unused Overview form toggle flag (Transform always uses safe GfxTick _global.togglePreviewForm)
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
        TriggerDetentHapticLocked(g_lastSpinHand);
    } else if (!g_prevGripL && !g_prevGripR && !g_stickSpinActive) {
        g_yawVelDeg = 0.0f;
    }

    // 2-phase smooth Cybertronian turntable swap animation in Overview
    float swapScaleMul = 1.0f;
    float swapSpinDeg = 0.0f;
    if (inEditMode) {
        g_swapPhase = 0;
        g_swapT = 0.0f;
        g_displayedSlot = g_activeSlot;
        g_pendingSlot = g_activeSlot;
    } else {
        if (g_swapPhase == 0 && g_displayedSlot != g_activeSlot) {
            StartSlotSwapLocked(g_activeSlot, g_activeSlot - g_displayedSlot);
        }
        if (g_swapPhase == 1) {
            g_swapT += dt / 0.18f;
            if (g_swapT >= 1.0f) {
                g_displayedSlot = g_pendingSlot;
                g_swapPhase = 2;
                g_swapT = 0.0f;
                swapScaleMul = 0.06f;
                swapSpinDeg = -g_swapDir * 115.0f;
                QueueHapticLocked(1, 0.22f, 0.018f);
                Log("customchar: swap midpoint -> slot %d", g_displayedSlot);
            } else {
                float e = g_swapT * g_swapT * g_swapT;
                swapScaleMul = 1.0f - 0.94f * e;
                swapSpinDeg = g_swapDir * 115.0f * e;
            }
        } else if (g_swapPhase == 2) {
            g_swapT += dt / 0.28f;
            if (g_swapT >= 1.0f) {
                g_swapPhase = 0;
                g_swapT = 0.0f;
                swapScaleMul = 1.0f;
                swapSpinDeg = 0.0f;
            } else {
                float inv = 1.0f - g_swapT;
                float e = 1.0f - inv * inv * inv;
                // Subtle settle peak (+3.5% around t=0.72) -> 1.00
                float settle = sinf(g_swapT * 3.14159265f) * 0.035f * (1.0f - inv * inv);
                swapScaleMul = 0.06f + 0.94f * e + settle;
                swapSpinDeg = -g_swapDir * 115.0f * (1.0f - e);
            }
        }
    }

    const bool canDrawScale = (g_off.actorDrawScale > 0);
    g_worldScaleUU = canDrawScale ? kBaseWorldScale : (kBaseWorldScale / Clampf(g_curScale, 0.25f, 1.0f));

    // Show ONLY the active character rotating on the stationary turntable while hiding the other 3 pawns
    // and any overhead hangar pistons (StaticInterpActor in UI_CustomCharacter_m).
    const float tFull = Clampf((g_curScale - kFigurineScale) / (1.0f - kFigurineScale), 0.0f, 1.0f);
    const float effScale = Clampf(g_curScale * swapScaleMul, 0.02f, 1.15f);
    const float spinDeg = g_userYawDeg + g_spinRemDeg + swapSpinDeg;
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
    int displaySlot = inEditMode ? g_activeSlot : g_displayedSlot;
    const float standEyeZ = g_stageFloorZ + 178.0f;
    uintptr_t activePawnPtr = 0;
    for (int i = 0; i < (int)g_pawns.size(); ++i) {
        auto& sp = g_pawns[i];
        if (!sp.ptr || !IsLiveObject(sp.ptr) || ReadU32(sp.ptr + 0x04) != sp.name04) continue;
        const bool isActive = (i == displaySlot);
        if (isActive) activePawnPtr = sp.ptr;
        bool formChanged = false;
        if (g_off.curForm > 0) {
            uintptr_t cf = ReadU32(sp.ptr + g_off.curForm);
            if (cf && cf != sp.lastFormPtr && IsLiveObject(cf)) {
                uintptr_t cfCls = ObjClass(cf);
                char fn[64] = "";
                if (cfCls) ObjName(cfCls, fn, sizeof fn);
                if (sp.lastFormPtr != 0) {
                    formChanged = true;
                    sp.unfreezeAnimUntil = now + 1800u;
                    sp.animFrozenMesh = 0;
                    sp.animFrozenApplied = false;
                    Log("customchar: slot[%d] form changed %08X -> %08X (%s)", i, (unsigned)sp.lastFormPtr, (unsigned)cf, fn);
                }
                sp.loggedVehDiv = false;
                float curPos[3] = {};
                if (ActorPos(sp.ptr, curPos)) MeasurePawnUnscaledBounds(sp, curPos, false);
                if (isActive) FreezePawnPhysicsLocked(sp);
            }
        }
        SetPawnTurnDisabled(sp, true);
        SetPawnRenderHidden(sp, !isActive);
        if (isActive && g_hasCenterAnchor) {
            const bool pawnHidden = (g_off.actorHidden > 0 && g_off.mHidden) &&
                                    ((ReadU32(sp.ptr + g_off.actorHidden) & g_off.mHidden) != 0);
            FreezePawnPhysicsLocked(sp);
            // Grounded on pedestal at 1:1, smoothly levitating at chest/eye level when scaled down to ~1 m
            const float groundedZ = g_stageFloorZ + sp.unscaledFeetOffZ * effScale;
            const float floatingZ = (standEyeZ - 14.0f) - (sp.unscaledHeightUU * 0.5f - sp.unscaledFeetOffZ) * effScale;
            float pos[3] = {
                g_centerAnchorPos[0],
                g_centerAnchorPos[1],
                groundedZ * tFull + floatingZ * (1.0f - tFull)
            };
            int targetActorRot[3] = {
                g_centerAnchorRot[0],
                (g_centerAnchorRot[1] - spinYawUU) & 0xFFFF,
                g_centerAnchorRot[2]
            };
            SafeWriteVec3(sp.ptr + g_off.actorLoc, pos);
            // Rotate Actor.Rotation directly (with TurnInPlace & AimOffset/LookAt suppressed) so
            // legs, torso, head, and tank turret all rotate rigidly together without turning back toward the user!
            SafeWriteRot(sp.ptr + g_off.actorRot, targetActorRot);
            SyncPawnTurnInPlaceRot(sp, targetActorRot);
            if (canDrawScale) {
                float targetDs = sp.origDrawScale * effScale;
                SafeWriteFloat(sp.ptr + g_off.actorDrawScale, targetDs);
            }
            if (!pawnHidden) {
                uintptr_t fm = GetActiveFormMesh(sp.ptr);
                if (sp.isVehicleForm && fm && (ReadU32(fm + 0x38) & 1u) != 0) {
                    uint32_t absFlags = ReadU32(fm + 0x120);
                    if ((absFlags & 0x4000u) != 0) {
                        SafeWriteU32(fm + 0x120, absFlags & ~0x4000u);
                    }
                    if (!sp.hasVehBounds || sp.justAdoptedFrames > 0) {
                        float compTrans[3] = {};
                        ReadMem(fm + g_off.primTrans, compTrans, sizeof compTrans);
                        if (isfinite(compTrans[2]) && compTrans[2] > -90.0f) {
                            MeasurePawnUnscaledBounds(sp, pos, false);
                        }
                    }
                }
                if (fm) SuppressPawnLookAtAndAim(fm, targetActorRot[1]);
                const bool shouldFreezeAnim = (!formChanged && sp.justAdoptedFrames == 0 &&
                                               (sp.unfreezeAnimUntil == 0 || (int)(now - sp.unfreezeAnimUntil) >= 0));
                if (fm) SetPawnAnimFrozenLocked(sp, fm, shouldFreezeAnim);
                if (sp.justAdoptedFrames > 0) {
                    if (inEditMode && !sp.isVehicleForm && sp.justAdoptedFrames == 3 && fm) {
                        RestoreAnimTreeState(sp.ptr, fm, i, true);
                    }
                    sp.justAdoptedFrames--;
                }
                SyncPawnTransformsImmediate(sp.ptr);
                if (inEditMode && !sp.isVehicleForm && fm && sp.justAdoptedFrames == 0 && !shouldFreezeAnim) {
                    RecordAnimTreeState(sp.ptr, fm, i);
                }
            }
        } else {
            if (sp.animFrozenMesh) SetPawnAnimFrozenLocked(sp, sp.animFrozenMesh, false);
            if (canDrawScale) SafeWriteFloat(sp.ptr + g_off.actorDrawScale, 0.0001f);
            float parkPos[3] = {
                g_hasCenterAnchor ? g_centerAnchorPos[0] : sp.origPos[0],
                g_hasCenterAnchor ? g_centerAnchorPos[1] : sp.origPos[1],
                g_stageFloorZ - 1200.0f
            };
            SafeWriteVec3(sp.ptr + g_off.actorLoc, parkPos);
        }
    }

    // Hard guarantee: hide/park EVERY other TnCustomizationPawn in the hangar (including dying/stray part-swap duplicates)
    if (g_hasCenterAnchor && activePawnPtr) {
        struct SweepCtx {
            uintptr_t activePtr;
            float parkPos[3];
            float minZ;
        } sctx = {
            activePawnPtr,
            { g_centerAnchorPos[0], g_centerAnchorPos[1], g_stageFloorZ - 1200.0f },
            g_stageFloorZ - 500.0f
        };
        ForEachActor([](uintptr_t a, void* raw) -> bool {
            auto& sc = *(SweepCtx*)raw;
            if (!a || a == sc.activePtr || !IsLiveObject(a)) return true;
            char cn[64] = "";
            uintptr_t cls = ObjClass(a);
            if (!cls || !ObjName(cls, cn, sizeof cn) || strcmp(cn, "TnCustomizationPawn") != 0) return true;
            char path[192] = "";
            if (!ObjPath(a, path, sizeof path) || strstr(path, "Default__")) return true;
            if (!strstr(path, "UI_CustomCharacter_m.") && !strstr(path, "UI_Lobby") && !strstr(path, "UI_FrontEnd")) return true;
            bool inTracked = false;
            uint32_t aName = ReadU32(a + 0x04);
            for (const auto& sp : g_pawns) {
                if (sp.ptr == a && sp.name04 == aName) { inTracked = true; break; }
            }
            float curPos[3] = {};
            bool hadPos = ActorPos(a, curPos);
            if (g_off.actorDrawScale > 0) SafeWriteFloat(a + g_off.actorDrawScale, 0.0001f);
            SafeWriteVec3(a + g_off.actorLoc, sc.parkPos);
            if (!inTracked) SetActorHidden(a, true);
            if (!hadPos || curPos[2] > sc.minZ) {
                SyncPawnTransformsImmediate(a);
            }
            return true;
        }, &sctx);
    }

    if (g_hasCenterAnchor) {
        float activeH = 345.0f;
        if (displaySlot >= 0 && displaySlot < (int)g_pawns.size()) activeH = g_pawns[displaySlot].unscaledHeightUU;
        // Keep standing camera eye height comfortable & smooth (never drops to the floor in ~1m mode, never teleports between classes!)
        const float classBias = Clampf((activeH - 345.0f) * 0.12f, -18.0f, 18.0f) * tFull;
        const float targetFocusZ = standEyeZ + classBias;
        if (!g_hasSmoothFocusZ) {
            g_smoothFocusZ = targetFocusZ;
            g_hasSmoothFocusZ = true;
        } else {
            g_smoothFocusZ += (targetFocusZ - g_smoothFocusZ) * (1.0f - expf(-6.0f * dt));
        }
        float wantPos[3] = {
            g_centerAnchorPos[0],
            g_centerAnchorPos[1],
            g_smoothFocusZ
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
    const float distUU = 290.0f + tFull * 200.0f;   // 1.45 m floating figurine -> 2.45 m 1:1 full size
    // Stationary camera facing the turntable: only the character rotates relative to the Cybertron hangar
    const float camPosAngleRad = g_camFrontYawDeg * (3.14159265f / 180.0f);
    const float recenterYawDeg = g_recenterYawRad * (180.0f / 3.14159265f);
    const float lookYawDeg = g_camFrontYawDeg + 180.0f + recenterYawDeg;
    float wantX = g_camFocusPos[0] + cosf(camPosAngleRad) * distUU;
    float wantY = g_camFocusPos[1] + sinf(camPosAngleRad) * distUU;
    float wantZ = g_camFocusPos[2] + g_camHeightOffsetM * kBaseWorldScale;
    outBodyYaw = fmodf(lookYawDeg * (65536.0f / 360.0f) + 131072.0f, 65536.0f);
    if (g_hasRecenterHeadPos) {
        // Compensate OpenXR head position so the recentered viewpoint places the character dead-center ahead
        const float bodyRad = outBodyYaw * (6.2831853f / 65536.0f);
        const float cb = cosf(bodyRad), sb = sinf(bodyRad);
        const float ux = -g_recenterHeadPos[2] * g_worldScaleUU;
        const float uy =  g_recenterHeadPos[0] * g_worldScaleUU;
        const float uz =  g_recenterHeadPos[1] * g_worldScaleUU;
        wantX -= (cb * ux - sb * uy);
        wantY -= (sb * ux + cb * uy);
        wantZ -= uz;
    }
    outBase[0] = wantX;
    outBase[1] = wantY;
    outBase[2] = wantZ;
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
    out.factionId = g_factionId;
    out.isFigurine = g_isFigurine;
    out.scaleFactor = g_curScale;
    out.worldScaleUU = g_worldScaleUU;
    out.camHeightOffsetM = g_camHeightOffsetM;
    out.yawDeg = g_userYawDeg;
    out.rayOnRightWing = g_rayOnRightWing;
    out.rayOnWing = g_rayOnWing;
    const bool en = (g_cfg.english != 0);
    for (int i = 0; i < 4; ++i) {
        if (i < (int)g_pawns.size()) {
            DeriveClassLabel(g_pawns[i].name, i, out.slotLabels[i]);
        } else {
            DeriveClassLabel(nullptr, i, out.slotLabels[i]);
        }
    }
    int safeSlot = std::max(0, std::min(3, g_activeSlot));
    snprintf(out.classLabel, sizeof out.classLabel, "%s", out.slotLabels[safeSlot]);
    snprintf(out.levelLabel, sizeof out.levelLabel, "%s", g_levelLabel);
    if (g_factionId == 1) {
        snprintf(out.factionLabel, sizeof out.factionLabel, "%s",
                 en ? "DECEPTICONS" : "\xD0\x94\xD0\x95\xD0\xA1\xD0\x95\xD0\x9F\xD0\xA2\xD0\x98\xD0\x9A\xD0\x9E\xD0\x9D\xD0\xAB");
    } else {
        snprintf(out.factionLabel, sizeof out.factionLabel, "%s",
                 en ? "AUTOBOTS" : "\xD0\x90\xD0\x92\xD0\xA2\xD0\x9E\xD0\x91\xD0\x9E\xD0\xA2\xD0\xAB");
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
                g_lastSpinHand = activeHand;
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

void CustomCharAdjustCamera(float stickRx, float stickRy, bool rayOnWing, float dt)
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
        g_lastSpinHand = 1;
        float rate = stickRx * 145.0f;
        g_userYawDeg += rate * dt;
        g_yawVelDeg = g_yawVelDeg * 0.65f + rate * 0.35f;
        TriggerDetentHapticLocked(1);
    }
    if (!rayOnWing && fabsf(stickRy) > 0.22f) {
        g_camHeightOffsetM = Clampf(g_camHeightOffsetM + stickRy * 0.72f * dt, -0.45f, 0.65f);
    }
}

void CustomCharSetLaserRightWing(bool onRightWing)
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_rayOnRightWing = onRightWing;
}

void CustomCharSetLaserOnWing(bool onWing)
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_rayOnWing = onWing;
    g_rayOnRightWing = onWing;
}

void CustomCharSetInitialAnchor(float headYawRad, const float headPosLocal[3])
{
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_recenterYawRad = headYawRad;
    if (headPosLocal) {
        memcpy(g_recenterHeadPos, headPosLocal, 12);
        g_hasRecenterHeadPos = true;
    } else {
        g_hasRecenterHeadPos = false;
    }
}

void CustomCharRecenter(float headYawRad, const float headPosLocal[3])
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_recenterYawRad = headYawRad;
    if (headPosLocal) {
        memcpy(g_recenterHeadPos, headPosLocal, 12);
        g_hasRecenterHeadPos = true;
    } else {
        g_hasRecenterHeadPos = false;
    }
    g_userYawDeg = 0.0f;
    g_yawVelDeg = 0.0f;
    g_spinRemDeg = 0.0f;
    g_camHeightOffsetM = 0.0f;
    // Preserve g_isFigurine / g_targetScale per design spec
    QueueHapticLocked(1, 0.30f, 0.025f);
    Log("customchar: recentered (yaw=%.1f deg, scale=%.2f preserved)", headYawRad * (180.0f / 3.14159265f), g_targetScale);
}

void CustomCharTriggerPrevNext(int dir)
{
    if (!CustomCharActive() || dir == 0) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if (g_pawns.empty()) return;
    int n = (int)g_pawns.size();
    int targetSlot = (g_activeSlot + (dir > 0 ? 1 : -1) + n) % n;
    StartSlotSwapLocked(targetSlot, dir);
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
    StartSlotSwapLocked(slot, slot - g_activeSlot);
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
    g_factionId = (g_factionId == 1) ? 0 : 1;
    g_spinRemDeg += 18.0f;
    QueueHapticLocked(1, 0.32f, 0.026f);
    Log("customchar: Faction (_global.toggleFactionPreview) triggered -> faction=%d", g_factionId);
}

void CustomCharToggleScale()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_isFigurine = !g_isFigurine;
    g_targetScale = g_isFigurine ? kFigurineScale : kMaxScale;
    QueueHapticLocked(1, 0.38f, 0.032f);
    Log("customchar: scale toggle -> %s (%.2f, camH=%.2f preserved)", g_isFigurine ? "FIGURINE ~1m" : "FULL 1:1", g_targetScale, g_camHeightOffsetM);
}

void CustomCharTriggerTransform()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    if (g_subMode.load(std::memory_order_relaxed) != kCCModeEdit) {
        Log("customchar: Transform ignored in Overview (enter Edit first)");
        return;
    }
    // Executed safely in CustomCharTickGfx() (game thread, OUTSIDE GFxMovieView::Display()!)
    g_lastXformAt = GetTickCount();
    if (g_activeSlot >= 0 && g_activeSlot < (int)g_pawns.size()) {
        auto& sp = g_pawns[g_activeSlot];
        sp.unfreezeAnimUntil = g_lastXformAt + 1800u;
        if (sp.animFrozenMesh) SetPawnAnimFrozenLocked(sp, sp.animFrozenMesh, false);
    }
    if (g_ccView.load(std::memory_order_acquire)) {
        g_invokeQueue.push_back({ "_global.togglePreviewForm", XINPUT_GAMEPAD_LEFT_THUMB });
    } else {
        QueuePulseLocked(XINPUT_GAMEPAD_LEFT_THUMB);
    }
    // Teletraan transform hum across both controllers
    QueueHapticLocked(0, 0.42f, 0.22f);
    QueueHapticLocked(1, 0.42f, 0.22f);
    Log("customchar: Transform (_global.togglePreviewForm via GfxTick) triggered in Edit");
}

void CustomCharTriggerPrevTab()
{
    if (!CustomCharActive()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    QueuePulseLocked(XINPUT_GAMEPAD_LEFT_SHOULDER);
    QueueHapticLocked(1, 0.26f, 0.020f);
    Log("customchar: PrevTab (LB pulse) triggered");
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

void CustomCharNotifyPhysicalX()
{
    if (!CustomCharActive() || CustomCharIsModal()) return;
    std::lock_guard<std::mutex> lock(g_ccMtx);
    g_factionId = (g_factionId == 1) ? 0 : 1;
    g_spinRemDeg += 18.0f;
    QueueHapticLocked(1, 0.30f, 0.024f);
    Log("customchar: physical X -> faction=%d", g_factionId);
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
    struct VisCountCtx { float minZ; int count; } vctx = { g_stageFloorZ - 500.0f, 0 };
    ForEachActor([](uintptr_t a, void* raw) -> bool {
        auto& vc = *(VisCountCtx*)raw;
        if (!a || !IsLiveObject(a)) return true;
        char cn[64] = "";
        uintptr_t cls = ObjClass(a);
        if (!cls || !ObjName(cls, cn, sizeof cn) || strcmp(cn, "TnCustomizationPawn") != 0) return true;
        char path[192] = "";
        if (!ObjPath(a, path, sizeof path) || strstr(path, "Default__")) return true;
        if (!strstr(path, "UI_CustomCharacter_m.") && !strstr(path, "UI_Lobby") && !strstr(path, "UI_FrontEnd")) return true;
        bool bHid = (g_off.actorHidden > 0 && g_off.mHidden) ? ((ReadU32(a + g_off.actorHidden) & g_off.mHidden) != 0) : false;
        float ds = 1.0f;
        if (g_off.actorDrawScale > 0) ReadMem(a + g_off.actorDrawScale, &ds, 4);
        float p[3] = {};
        if (!bHid && ds > 0.01f && ActorPos(a, p) && p[2] > vc.minZ) vc.count++;
        return true;
    }, &vctx);
    Log("customchar: dump active=%d mode=%d pawns=%d visNearPedestal=%d slot=%d scale=%.2f (%s) camH=%.2f yaw=%.1f vel=%.1f modal=%d view=%p",
        g_active.load() ? 1 : 0, g_subMode.load(), (int)g_pawns.size(), vctx.count, g_activeSlot,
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
        uintptr_t pm = GetActiveFormMesh(sp.ptr);
        bool mHid = (pm && g_off.primHiddenGame >= 0 && g_off.mPrimHiddenGame)
            ? ((ReadU32(pm + g_off.primHiddenGame) & g_off.mPrimHiddenGame) != 0) : false;
        if (pm && g_off.primBounds > 0) {
            float b[7] = {};
            if (ReadMem(pm + g_off.primBounds, b, sizeof b)) {
                memcpy(bo, b, 12); memcpy(be, b + 3, 12);
            }
        }
        float compTrans[3] = {}, l2wZ = 0.0f;
        uint8_t phys = 0;
        if (g_off.actorPhysics > 0) ReadMem(sp.ptr + g_off.actorPhysics, &phys, 1);
        if (pm) {
            ReadMem(pm + g_off.primTrans, compTrans, sizeof compTrans);
            ReadMem(pm + 0xA8, &l2wZ, 4);
        }
        Log("customchar:   dump[%d] %s veh=%d phys=%u feet=%.0f bHid=%d mHid=%d ds=%.4f pos=(%.0f,%.0f,%.0f) cTrans=(%.0f,%.0f,%.0f) l2wZ=%.0f rotY=%.1f bndO=(%.0f,%.0f,%.0f) bndE=(%.0f,%.0f,%.0f)",
            i, sp.name, sp.isVehicleForm ? 1 : 0, (unsigned)phys, sp.unscaledFeetOffZ, bHid ? 1 : 0, mHid ? 1 : 0, ds, pos[0], pos[1], pos[2],
            compTrans[0], compTrans[1], compTrans[2], l2wZ,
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
    if (!_stricmp(cmd, "cc prevtab")) { CustomCharTriggerPrevTab(); return true; }
    if (!_stricmp(cmd, "cc tab")) { CustomCharTriggerNextTab(); return true; }
    if (!_stricmp(cmd, "cc recenter")) { CustomCharRecenter(0.0f); return true; }
    if (!_strnicmp(cmd, "cc yaw ", 7)) {
        std::lock_guard<std::mutex> lock(g_ccMtx);
        g_userYawDeg = (float)atof(cmd + 7);
        g_yawVelDeg = 0.0f;
        g_spinRemDeg = 0.0f;
        Log("customchar: debug yaw -> %.1f", g_userYawDeg);
        return true;
    }
    return false;
}


// ============================================================================
// Native TFOC-styled VR panel renderer & pixel-exact hit-testing
// Matches native Scaleform menus & serverbrowser.cpp (petrol-teal holo +
// luminous ice-white -> pale-aqua sweep beam on hover/active selection).
// ============================================================================
namespace ccui {

struct RectI { int x0, y0, x1, y1; };

static inline void BlendPx(uint32_t& dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa)
{
    if (sa == 0) return;
    uint32_t da = dst >> 24;
    if (sa == 255 || da == 0) {
        uint32_t r = (sr * sa + 127) / 255;
        uint32_t g = (sg * sa + 127) / 255;
        uint32_t b = (sb * sa + 127) / 255;
        dst = b | (g << 8) | (r << 16) | ((uint32_t)sa << 24);
        return;
    }
    uint32_t inv = 255 - sa;
    uint32_t db = dst & 0xFF;
    uint32_t dg = (dst >> 8) & 0xFF;
    uint32_t dr = (dst >> 16) & 0xFF;
    uint32_t ob = (sb * sa + db * inv + 127) / 255;
    uint32_t og = (sg * sa + dg * inv + 127) / 255;
    uint32_t or_ = (sr * sa + dr * inv + 127) / 255;
    uint32_t oa = sa + (da * inv + 127) / 255;
    if (ob > 255) ob = 255;
    if (og > 255) og = 255;
    if (or_ > 255) or_ = 255;
    if (oa > 255) oa = 255;
    dst = ob | (og << 8) | (or_ << 16) | (oa << 24);
}

static void FillRectGrad(uint32_t* buf, int W, int H, int x0, int y0, int x1, int y1,
                         uint8_t r0, uint8_t g0, uint8_t b0,
                         uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a, int chamfer = 0)
{
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    int h = std::max(1, y1 - y0 - 1);
    for (int y = cy0; y < cy1; ++y) {
        float t = (float)(y - y0) / (float)h;
        uint8_t r = (uint8_t)(r0 + (r1 - r0) * t);
        uint8_t g = (uint8_t)(g0 + (g1 - g0) * t);
        uint8_t b = (uint8_t)(b0 + (b1 - b0) * t);
        int cut = 0;
        if (chamfer > 0) {
            if (y - y0 < chamfer) cut = chamfer - (y - y0);
            else if (y1 - 1 - y < chamfer) cut = chamfer - (y1 - 1 - y);
        }
        int rx0 = std::max(cx0, x0 + cut);
        int rx1 = std::min(cx1, x1 - cut);
        uint32_t* row = buf + (size_t)y * W;
        for (int x = rx0; x < rx1; ++x) BlendPx(row[x], r, g, b, a);
    }
}

static void FillRectGradH(uint32_t* buf, int W, int H, int x0, int y0, int x1, int y1,
                          uint8_t r0, uint8_t g0, uint8_t b0, uint8_t a0,
                          uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a1, int chamfer = 0)
{
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    int w = std::max(1, x1 - x0 - 1);
    for (int y = cy0; y < cy1; ++y) {
        int cut = 0;
        if (chamfer > 0) {
            if (y - y0 < chamfer) cut = chamfer - (y - y0);
            else if (y1 - 1 - y < chamfer) cut = chamfer - (y1 - 1 - y);
        }
        int rx0 = std::max(cx0, x0 + cut);
        int rx1 = std::min(cx1, x1 - cut);
        uint32_t* row = buf + (size_t)y * W;
        for (int x = rx0; x < rx1; ++x) {
            float t = (float)(x - x0) / (float)w;
            uint8_t r = (uint8_t)(r0 + (r1 - r0) * t);
            uint8_t g = (uint8_t)(g0 + (g1 - g0) * t);
            uint8_t b = (uint8_t)(b0 + (b1 - b0) * t);
            uint8_t a = (uint8_t)(a0 + (a1 - a0) * t);
            BlendPx(row[x], r, g, b, a);
        }
    }
}

static void DrawRectBorder(uint32_t* buf, int W, int H, int x0, int y0, int x1, int y1,
                           uint8_t r, uint8_t g, uint8_t b, uint8_t a, int chamfer = 0)
{
    auto px = [&](int x, int y) {
        if (x >= 0 && x < W && y >= 0 && y < H) BlendPx(buf[(size_t)y * W + x], r, g, b, a);
    };
    for (int x = x0 + chamfer; x < x1 - chamfer; ++x) { px(x, y0); px(x, y1 - 1); }
    for (int y = y0 + chamfer; y < y1 - chamfer; ++y) { px(x0, y); px(x1 - 1, y); }
    for (int i = 0; i <= chamfer; ++i) {
        px(x0 + chamfer - i, y0 + i);
        px(x1 - 1 - chamfer + i, y0 + i);
        px(x0 + chamfer - i, y1 - 1 - i);
        px(x1 - 1 - chamfer + i, y1 - 1 - i);
    }
}

static void DrawHexMesh(uint32_t* buf, int W, int H, int x0, int y0, int x1, int y1,
                        int cx, int cy, float maxRad, uint8_t r, uint8_t g, uint8_t b, uint8_t maxA)
{
    int ix0 = std::max(0, x0), iy0 = std::max(0, y0), ix1 = std::min(W, x1), iy1 = std::min(H, y1);
    const float rad = 11.0f, rowH = 16.5f, colW = 19.0f;
    for (int y = iy0; y < iy1; ++y) {
        float dyc = (float)(y - cy);
        if (fabsf(dyc) > maxRad) continue;
        int ri = (int)floorf((float)y / rowH);
        float fy = (float)y - ri * rowH;
        uint32_t* row = buf + (size_t)y * W;
        for (int x = ix0; x < ix1; ++x) {
            float dxc = (float)(x - cx);
            float dist = sqrtf(dxc * dxc + dyc * dyc);
            if (dist >= maxRad) continue;
            float ox = (ri & 1) ? (colW * 0.5f) : 0.0f;
            float fx = fmodf((float)x + ox, colW);
            if (fx < 0.0f) fx += colW;
            float lx = fabsf(fx - colW * 0.5f);
            float ly = fabsf(fy - rowH * 0.5f);
            float dHex = std::max(lx * 1.1547f, lx * 0.57735f + ly);
            if (fabsf(dHex - rad * 0.86f) < 0.85f) {
                float fall = 1.0f - (dist / maxRad);
                uint8_t a = (uint8_t)(maxA * fall * fall);
                if (a > 1) BlendPx(row[x], r, g, b, a);
            }
        }
    }
}

static void DrawDiamond(uint32_t* buf, int W, int H, int cx, int cy, int rad,
                        uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    for (int dy = -rad; dy <= rad; ++dy) {
        int span = rad - abs(dy);
        int py = cy + dy;
        if (py < 0 || py >= H) continue;
        uint32_t* row = buf + (size_t)py * W;
        for (int dx = -span; dx <= span; ++dx) {
            int px = cx + dx;
            if (px >= 0 && px < W) BlendPx(row[px], r, g, b, a);
        }
    }
}

static void DrawChassis(uint32_t* buf, int W, int H, int chamfer = 10)
{
    FillRectGrad(buf, W, H, 0, 0, W, H, 16, 40, 44, 9, 22, 26, 236, chamfer);
    DrawHexMesh(buf, W, H, 4, 4, std::min(W - 4, 340), H - 4, 110, H / 2, 220.0f, 48, 222, 212, 26);
    for (int y = 2; y < H - 2; y += 2) {
        uint32_t* row = buf + (size_t)y * W;
        for (int x = chamfer; x < W - chamfer; ++x) {
            uint32_t p = row[x];
            if (!(p >> 24)) continue;
            uint32_t b = ((p & 0xFF) * 246) >> 8;
            uint32_t g = (((p >> 8) & 0xFF) * 246) >> 8;
            uint32_t r = (((p >> 16) & 0xFF) * 246) >> 8;
            row[x] = b | (g << 8) | (r << 16) | (p & 0xFF000000u);
        }
    }
    DrawRectBorder(buf, W, H, 0, 0, W, H, 46, 114, 122, 235, chamfer);
    if (chamfer >= 4) DrawRectBorder(buf, W, H, 2, 2, W - 2, H - 2, 78, 226, 218, 95, chamfer - 1);
    // TFOC signature tiny structural mint-aqua tick dashes
    FillRectGrad(buf, W, H, 6, H / 2 - 1, 14, H / 2 + 1, 68, 242, 228, 68, 242, 228, 225);
    FillRectGrad(buf, W, H, W - 14, H / 2 - 1, W - 6, H / 2 + 1, 68, 242, 228, 68, 242, 228, 225);
}

static void DrawTextMasked(HDC dc, uint32_t* maskBits, uint32_t* dst, int W, int H, HFONT font, const wchar_t* txt,
                           int x0, int y0, int x1, int y1, UINT fmt, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255)
{
    if (!txt || !*txt || x1 <= x0 || y1 <= y0) return;
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    for (int y = cy0; y < cy1; ++y)
        memset(maskBits + (size_t)y * W + cx0, 0, (size_t)(cx1 - cx0) * 4);
    HGDIOBJ of = SelectObject(dc, font);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT rc = { x0, y0, x1, y1 };
    DrawTextW(dc, txt, -1, &rc, fmt | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, of);
    GdiFlush();
    for (int y = cy0; y < cy1; ++y) {
        const uint32_t* m = maskBits + (size_t)y * W;
        uint32_t* d = dst + (size_t)y * W;
        for (int x = cx0; x < cx1; ++x) {
            uint32_t v = m[x];
            if (!(v & 0x00FFFFFFu)) continue;
            uint32_t lum = (v & 0xFFu);
            uint8_t ea = (uint8_t)((lum * a + 127) / 255);
            if (ea > 2) BlendPx(d[x], r, g, b, ea);
        }
    }
}

static void DrawTextGlow(HDC dc, uint32_t* maskBits, uint32_t* dst, int W, int H, HFONT font, const wchar_t* txt,
                         int x0, int y0, int x1, int y1, UINT fmt,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t gr, uint8_t gg, uint8_t gb, uint8_t ga)
{
    static const int kOff[8][2] = { {-2,0},{2,0},{0,-2},{0,2},{-1,-1},{1,-1},{-1,1},{1,1} };
    uint8_t subA = (uint8_t)std::max(10, (int)ga / 3);
    for (int i = 0; i < 8; ++i)
        DrawTextMasked(dc, maskBits, dst, W, H, font, txt, x0 + kOff[i][0], y0 + kOff[i][1], x1 + kOff[i][0], y1 + kOff[i][1], fmt, gr, gg, gb, subA);
    DrawTextMasked(dc, maskBits, dst, W, H, font, txt, x0, y0, x1, y1, fmt, r, g, b, 255);
}

static std::wstring Utf8ToWide(const char* s)
{
    if (!s || !s[0]) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

static void ConvertToRgbaIfNeeded(std::vector<uint32_t>& px, bool rgbaFormat)
{
    if (!rgbaFormat) return;
    for (uint32_t& p : px) {
        p = (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16);
    }
}

struct MaskSurface {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    uint32_t* bits = nullptr;
    bool Init(int W, int H) {
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
        dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        if (!bmp || !bits) { DeleteDC(dc); dc = nullptr; return false; }
        oldBmp = SelectObject(dc, bmp);
        SetBkMode(dc, TRANSPARENT);
        return true;
    }
    ~MaskSurface() {
        if (dc) {
            if (oldBmp) SelectObject(dc, oldBmp);
            if (bmp) DeleteObject(bmp);
            DeleteDC(dc);
        }
    }
};

// Native TFOC button: sharp micro-chamfer (2px), petrol-teal idle, luminous ice-white -> pale-aqua
// horizontal sweep beam with crisp white left stripe and dark text on hover/selected!
static void DrawNativeButton(uint32_t* buf, int W, int H, HDC dc, uint32_t* mask, HFONT font,
                             const RectI& rc, const wchar_t* label,
                             bool luminousBeam, bool activeTint,
                             bool hasAccent, uint8_t accR, uint8_t accG, uint8_t accB,
                             bool drawFactionDiamond = false)
{
    if (luminousBeam) {
        FillRectGradH(buf, W, H, rc.x0, rc.y0, rc.x1, rc.y1,
                      236, 255, 252, 248, 132, 234, 226, 238, 2);
        if (hasAccent) {
            FillRectGrad(buf, W, H, rc.x0, rc.y0 + 2, rc.x0 + 5, rc.y1 - 2, accR, accG, accB, accR, accG, accB, 255);
        } else {
            FillRectGrad(buf, W, H, rc.x0, rc.y0 + 2, rc.x0 + 3, rc.y1 - 2, 255, 255, 255, 255, 255, 255, 255);
        }
        DrawRectBorder(buf, W, H, rc.x0, rc.y0, rc.x1, rc.y1, 160, 252, 246, 242, 2);
    } else if (activeTint) {
        FillRectGrad(buf, W, H, rc.x0, rc.y0, rc.x1, rc.y1, 24, 62, 70, 16, 42, 48, 240, 2);
        if (hasAccent) {
            FillRectGrad(buf, W, H, rc.x0, rc.y0 + 2, rc.x0 + 4, rc.y1 - 2, accR, accG, accB, accR, accG, accB, 250);
        } else {
            FillRectGrad(buf, W, H, rc.x0, rc.y0 + 2, rc.x0 + 3, rc.y1 - 2, 88, 242, 232, 88, 242, 232, 245);
        }
        DrawRectBorder(buf, W, H, rc.x0, rc.y0, rc.x1, rc.y1, 78, 208, 204, 230, 2);
    } else {
        FillRectGrad(buf, W, H, rc.x0, rc.y0, rc.x1, rc.y1, 18, 44, 50, 13, 32, 38, 238, 2);
        if (hasAccent) {
            FillRectGrad(buf, W, H, rc.x0, rc.y0 + 2, rc.x0 + 4, rc.y1 - 2, accR, accG, accB, accR, accG, accB, 240);
        }
        DrawRectBorder(buf, W, H, rc.x0, rc.y0, rc.x1, rc.y1, 46, 106, 114, 225, 2);
    }

    int textX0 = rc.x0 + 10;
    if (drawFactionDiamond && hasAccent) {
        int cy = (rc.y0 + rc.y1) / 2;
        int cx = rc.x0 + 22;
        DrawDiamond(buf, W, H, cx, cy, 7, accR, accG, accB, 255);
        DrawDiamond(buf, W, H, cx, cy, 3, 255, 255, 255, 210);
        textX0 = rc.x0 + 34;
    }

    uint8_t tr = luminousBeam ? 10 : (activeTint ? 236 : 186);
    uint8_t tg = luminousBeam ? 26 : (activeTint ? 255 : 240);
    uint8_t tb = luminousBeam ? 30 : (activeTint ? 252 : 236);
    DrawTextMasked(dc, mask, buf, W, H, font, label, textX0, rc.y0 + 1, rc.x1 - 10, rc.y1, DT_CENTER | DT_VCENTER, tr, tg, tb, 255);
}

static inline void FactionColor(int factionId, uint8_t& r, uint8_t& g, uint8_t& b)
{
    if (factionId == 1) { r = 168; g = 92; b = 242; } // Decepticon cyber-violet
    else                { r = 236; g = 78; b = 52;  } // Autobot crimson-amber
}

// Shared exact button rectangles (normalized to panel pixel dimensions)
static constexpr int kHdrOverW = 1080, kHdrOverH = 148;
static RectI RcClassSlot(int idx)
{
    int x0 = 16 + idx * 265;
    return { x0, 12, x0 + 253, 84 };
}

static constexpr int kOverDeckW = 1140, kOverDeckH = 154;
static RectI RcOverBtn(int idx)
{
    int x0 = 16 + idx * 280;
    return { x0, 12, x0 + 268, 104 };
}

static constexpr int kEditDeckW = 1220, kEditDeckH = 154;
static RectI RcEditBtn(int idx)
{
    int x0 = 15 + idx * 240;
    return { x0, 12, x0 + 230, 104 };
}

static bool InRect(const RectI& r, int px, int py)
{
    return px >= r.x0 && px < r.x1 && py >= r.y0 && py < r.y1;
}

}  // namespace ccui

int CustomCharHitTestClassBar(float u, float v, bool overview)
{
    if (!overview) return -1;
    int px = (int)floorf(u * (float)ccui::kHdrOverW);
    int py = (int)floorf(v * (float)ccui::kHdrOverH);
    for (int i = 0; i < 4; ++i) {
        if (ccui::InRect(ccui::RcClassSlot(i), px, py)) return i;
    }
    return -1;
}

int CustomCharHitTestOverviewDeck(float u, float v)
{
    int px = (int)floorf(u * (float)ccui::kOverDeckW);
    int py = (int)floorf(v * (float)ccui::kOverDeckH);
    for (int i = 0; i < 4; ++i) {
        if (ccui::InRect(ccui::RcOverBtn(i), px, py)) return i;
    }
    return -1;
}

int CustomCharHitTestEditDeck(float u, float v)
{
    int px = (int)floorf(u * (float)ccui::kEditDeckW);
    int py = (int)floorf(v * (float)ccui::kEditDeckH);
    for (int i = 0; i < 5; ++i) {
        if (ccui::InRect(ccui::RcEditBtn(i), px, py)) return i;
    }
    return -1;
}

void CustomCharRenderArrow(std::vector<uint32_t>& outPx, int w, int h, bool rightArrow, bool hovered, bool rgbaFormat)
{
    outPx.assign((size_t)w * h, 0);
    uint32_t* buf = outPx.data();
    ccui::DrawChassis(buf, w, h, 8);
    ccui::MaskSurface ms;
    if (!ms.Init(w, h)) { ccui::ConvertToRgbaIfNeeded(outPx, rgbaFormat); return; }
    HFONT fArrow = CreateFontW(-64, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    ccui::RectI rc = { 10, 10, w - 10, h - 10 };
    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fArrow, rc, rightArrow ? L"\x25B6" : L"\x25C0", hovered, false, false, 0, 0, 0);
    DeleteObject(fArrow);
    ccui::ConvertToRgbaIfNeeded(outPx, rgbaFormat);
}

void CustomCharRenderHeader(std::vector<uint32_t>& outPx, int w, int h, const CustomCharVRState& st,
                            int hoveredSlot, bool english, bool rgbaFormat)
{
    outPx.assign((size_t)w * h, 0);
    uint32_t* buf = outPx.data();
    ccui::DrawChassis(buf, w, h, 10);
    ccui::MaskSurface ms;
    if (!ms.Init(w, h)) { ccui::ConvertToRgbaIfNeeded(outPx, rgbaFormat); return; }

    uint8_t fr = 236, fg = 78, fb = 52;
    ccui::FactionColor(st.factionId, fr, fg, fb);
    std::wstring facW = ccui::Utf8ToWide(st.factionLabel);
    if (facW.empty()) {
        facW = (st.factionId == 1)
            ? (english ? L"DECEPTICONS" : L"\x0414\x0415\x0421\x0415\x041F\x0422\x0418\x041A\x041E\x041D\x042B")
            : (english ? L"AUTOBOTS"    : L"\x0410\x0412\x0422\x041E\x0411\x041E\x0422\x042B");
    }
    std::wstring lvlW = ccui::Utf8ToWide(st.levelLabel);

    if (st.overview) {
        HFONT fSlot = CreateFontW(-27, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT fStat = CreateFontW(-20, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        for (int c = 0; c < 4; ++c) {
            ccui::RectI rc = ccui::RcClassSlot(c);
            bool act = (c == st.activeSlot);
            bool hov = (c == hoveredSlot);
            std::wstring lbl = ccui::Utf8ToWide(st.slotLabels[c]);
            ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fSlot, rc, lbl.c_str(), act || hov, false, false, 0, 0, 0);
        }
        // Bottom telemetry strip: faction-colored hairline + level + faction badge
        ccui::FillRectGrad(buf, w, h, 16, 94, w - 16, 136, 12, 30, 35, 9, 22, 26, 232, 2);
        ccui::DrawRectBorder(buf, w, h, 16, 94, w - 16, 136, 40, 96, 104, 190, 2);
        ccui::FillRectGradH(buf, w, h, 18, 134, w - 18, 136, fr, fg, fb, 215, 44, 132, 138, 70);

        std::wstring clsW = ccui::Utf8ToWide(st.classLabel);
        std::wstring leftInfo = clsW;
        if (!lvlW.empty()) {
            leftInfo += english ? (L"   -   LVL " + lvlW) : (L"   -   \x0423\x0420. " + lvlW);
        }
        ccui::DrawTextMasked(ms.dc, ms.bits, buf, w, h, fStat, leftInfo.c_str(), 32, 96, w / 2 + 60, 134, DT_LEFT | DT_VCENTER, 212, 248, 244, 245);

        ccui::DrawDiamond(buf, w, h, w - 216, 115, 7, fr, fg, fb, 255);
        ccui::DrawDiamond(buf, w, h, w - 216, 115, 3, 255, 255, 255, 210);
        ccui::DrawTextMasked(ms.dc, ms.bits, buf, w, h, fStat, facW.c_str(), w - 200, 96, w - 28, 134, DT_LEFT | DT_VCENTER, 235, 252, 250, 250);

        DeleteObject(fSlot);
        DeleteObject(fStat);
    } else {
        // Edit mode: clean single telemetric banner (Active Class · Level · Faction), no misleading class slots
        HFONT fTitle = CreateFontW(-34, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
        HFONT fMeta  = CreateFontW(-22, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");

        ccui::FillRectGrad(buf, w, h, 10, 10, w - 10, h - 10, 16, 42, 48, 11, 28, 33, 232, 6);
        ccui::FillRectGradH(buf, w, h, 18, h - 13, w - 18, h - 10, fr, fg, fb, 225, 64, 218, 212, 90);

        std::wstring clsW = ccui::Utf8ToWide(st.classLabel);
        ccui::DrawTextGlow(ms.dc, ms.bits, buf, w, h, fTitle, clsW.c_str(),
                           32, 14, w / 2, h - 14, DT_LEFT | DT_VCENTER, 255, 255, 255, 48, 226, 214, 90);

        if (!lvlW.empty()) {
            std::wstring lvlFull = english ? (L"LVL " + lvlW) : (L"\x0423\x0420. " + lvlW);
            ccui::DrawTextMasked(ms.dc, ms.bits, buf, w, h, fMeta, lvlFull.c_str(),
                                 w / 2 - 40, 16, w - 260, h - 14, DT_CENTER | DT_VCENTER, 166, 238, 232, 240);
        }

        ccui::DrawDiamond(buf, w, h, w - 224, h / 2, 8, fr, fg, fb, 255);
        ccui::DrawDiamond(buf, w, h, w - 224, h / 2, 3, 255, 255, 255, 215);
        ccui::DrawTextMasked(ms.dc, ms.bits, buf, w, h, fMeta, facW.c_str(),
                             w - 206, 16, w - 28, h - 14, DT_LEFT | DT_VCENTER, 236, 252, 250, 250);

        DeleteObject(fTitle);
        DeleteObject(fMeta);
    }
    ccui::ConvertToRgbaIfNeeded(outPx, rgbaFormat);
}

void CustomCharRenderOverviewDeck(std::vector<uint32_t>& outPx, int w, int h, const CustomCharVRState& st,
                                  int hoveredBtn, bool english, bool rgbaFormat)
{
    outPx.assign((size_t)w * h, 0);
    uint32_t* buf = outPx.data();
    ccui::DrawChassis(buf, w, h, 10);
    ccui::MaskSurface ms;
    if (!ms.Init(w, h)) { ccui::ConvertToRgbaIfNeeded(outPx, rgbaFormat); return; }

    HFONT fBtn  = CreateFontW(-25, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT fHint = CreateFontW(-17, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");

    uint8_t fr = 236, fg = 78, fb = 52;
    ccui::FactionColor(st.factionId, fr, fg, fb);
    std::wstring facW = ccui::Utf8ToWide(st.factionLabel);
    if (facW.empty()) {
        facW = (st.factionId == 1)
            ? (english ? L"DECEPTICONS" : L"\x0414\x0415\x0421\x0415\x041F\x0422\x0418\x041A\x041E\x041D\x042B")
            : (english ? L"AUTOBOTS"    : L"\x0410\x0412\x0422\x041E\x0411\x041E\x0422\x042B");
    }

    const wchar_t* b0 = english ? L"EDIT" : L"\x0420\x0415\x0414\x0410\x041A\x0422\x0418\x0420\x041E\x0412\x0410\x0422\x042C";
    const wchar_t* b2 = st.isFigurine
        ? (english ? L"SCALE: 1:1" : L"\x041C\x0410\x0421\x0428\x0422\x0410\x0411 1:1")
        : (english ? L"SCALE: ~1m" : L"\x041C\x0410\x0421\x0428\x0422\x0410\x0411 ~1\x043C");
    const wchar_t* b3 = english ? L"BACK" : L"\x041D\x0410\x0417\x0410\x0414";

    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcOverBtn(0), b0,          hoveredBtn == 0, true,           true,  88, 242, 232, false);
    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcOverBtn(1), facW.c_str(),hoveredBtn == 1, false,          true,  fr, fg,  fb,  true);
    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcOverBtn(2), b2,          hoveredBtn == 2, !st.isFigurine, false, 0,  0,   0,   false);
    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcOverBtn(3), b3,          hoveredBtn == 3, false,          true,  218, 96, 68,  false);

    // Subtle gesture hint strip
    ccui::FillRectGradH(buf, w, h, 24, 111, w - 24, 112, 64, 192, 188, 120, 32, 92, 98, 40);
    const wchar_t* hint = english
        ? L"Grip: Rotate   -   2x Grip: Scale   -   R3: Recenter"
        : L"Grip: \x0432\x0440\x0430\x0449\x0435\x043D\x0438\x0435   -   2\x00D7Grip: \x043C\x0430\x0441\x0448\x0442\x0430\x0431   -   R3: \x0446\x0435\x043D\x0442\x0440";
    ccui::DrawTextMasked(ms.dc, ms.bits, buf, w, h, fHint, hint, 16, 114, w - 16, h - 6, DT_CENTER | DT_VCENTER, 124, 202, 198, 220);

    DeleteObject(fBtn);
    DeleteObject(fHint);
    ccui::ConvertToRgbaIfNeeded(outPx, rgbaFormat);
}

void CustomCharRenderEditDeck(std::vector<uint32_t>& outPx, int w, int h, const CustomCharVRState& st,
                              int hoveredBtn, bool english, bool rgbaFormat)
{
    outPx.assign((size_t)w * h, 0);
    uint32_t* buf = outPx.data();
    ccui::DrawChassis(buf, w, h, 10);
    ccui::MaskSurface ms;
    if (!ms.Init(w, h)) { ccui::ConvertToRgbaIfNeeded(outPx, rgbaFormat); return; }

    HFONT fBtn  = CreateFontW(-23, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT fHint = CreateFontW(-17, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");

    const wchar_t* b0 = english ? L"\x25C0 PREV TAB"  : L"\x25C0 \x0412\x041A\x041B\x0410\x0414\x041A\x0410";
    const wchar_t* b1 = english ? L"NEXT TAB \x25B6"  : L"\x0412\x041A\x041B\x0410\x0414\x041A\x0410 \x25B6";
    const wchar_t* b2 = english ? L"TRANSFORM"        : L"\x0422\x0420\x0410\x041D\x0421\x0424\x041E\x0420\x041C\x0410\x0426\x0418\x042F";
    const wchar_t* b3 = st.isFigurine
        ? (english ? L"SCALE: 1:1" : L"\x041C\x0410\x0421\x0428\x0422\x0410\x0411 1:1")
        : (english ? L"SCALE: ~1m" : L"\x041C\x0410\x0421\x0428\x0422\x0410\x0411 ~1\x043C");
    const wchar_t* b4 = english ? L"BACK [B]"         : L"\x041D\x0410\x0417\x0410\x0414 [B]";

    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcEditBtn(0), b0, hoveredBtn == 0, false,          false, 0,  0,   0,   false);
    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcEditBtn(1), b1, hoveredBtn == 1, false,          false, 0,  0,   0,   false);
    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcEditBtn(2), b2, hoveredBtn == 2, false,          true,  88, 242, 232, false);
    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcEditBtn(3), b3, hoveredBtn == 3, !st.isFigurine, false, 0,  0,   0,   false);
    ccui::DrawNativeButton(buf, w, h, ms.dc, ms.bits, fBtn, ccui::RcEditBtn(4), b4, hoveredBtn == 4, false,          true,  218, 96, 68,  false);

    ccui::FillRectGradH(buf, w, h, 24, 111, w - 24, 112, 64, 192, 188, 120, 32, 92, 98, 40);
    const wchar_t* hint = english
        ? L"Grip: Rotate   -   2x Grip: Scale   -   R3: Recenter"
        : L"Grip: \x0432\x0440\x0430\x0449\x0435\x043D\x0438\x0435   -   2\x00D7Grip: \x043C\x0430\x0441\x0448\x0442\x0430\x0431   -   R3: \x0446\x0435\x043D\x0442\x0440";
    ccui::DrawTextMasked(ms.dc, ms.bits, buf, w, h, fHint, hint, 16, 114, w - 16, h - 6, DT_CENTER | DT_VCENTER, 124, 202, 198, 220);

    DeleteObject(fBtn);
    DeleteObject(fHint);
    ccui::ConvertToRgbaIfNeeded(outPx, rgbaFormat);
}
