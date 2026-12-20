// Pulling pickups from a distance (TWFC-VR's, like the gravity gloves of Half-Life: Alyx / Boneworks): point a free
// hand at a pickup (a tick in the controller and a blue dot on it), squeeze the grip (or jerk the hand back, PullSpeed)
// - the pickup flies into the hand and the game picks it up as if you had walked over it.
//
// Pickups: actors of the world's levels (GWorld -> Levels -> Actors) whose class is a pickup factory (ammo crates,
// health, weapons) or a dropped pickup (weapons, health of beaten enemies); audio logs are left alone. They are moved
// with UWorld::FarMoveActor - what the script's SetLocation uses - so their collision moves with them and the pawn
// touches them. A factory goes back home afterwards (it respawns there); a dropped item stays where it landed.
//
// Memory is read with ReadU32 / ReadProcessMemory (no __try: dgVoodoo's exception handler hung on faults). The level
// arrays' offsets are found at run time: the world's level list holds the pawn's level, the level's actor list the pawn.
#include "common.h"
#include "net.h"
#include "bossmode.h"
#include "vrmath.h"
#include <math.h>
#include <ctype.h>
#include <ctype.h>
#include <atomic>
#include <mutex>
#include <unordered_map>

bool VRHandFree(int hand);
bool VRBruticusGrip(int hand);                         // vr.cpp: Bruticus free hand grip held for NPC/debris grab
bool VRBruticusShieldActive();                         // vr.cpp: Bruticus Vortex rotor shield (LT)
void* CameraLineCheckOrig();                           // camera.cpp: the unhooked line check

static LONGLONG PullQpf()
{
    static LARGE_INTEGER s_freq = {};
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    return s_freq.QuadPart;
}
static void PullComputeThrowVel(int h, float ox, float oy, float oz, float outLin[3], float outAng[3], float gravUU = 0.0f);
static bool IsMpBossHunter(uintptr_t playerPawn, uintptr_t targetActor)
{
    return playerPawn && targetActor && EngineIsMultiplayer(playerPawn) &&
           BossModeIsMatchActive() && EnginePawnPlayerNameHash(targetActor) != 0;
}

static bool IsTrackedMpBossHunter(uintptr_t playerPawn, uintptr_t targetActor)
{
    return targetActor && (BossModeIsPawnGrabbedHunter(targetActor) || IsMpBossHunter(playerPawn, targetActor));
}

static float MpHunterDmgCap(uintptr_t hunterPawn)
{
    float cur = 0.0f;
    float base = (EngineReadPawnHealth(hunterPawn, cur) && cur > 10.0f) ? cur : 150.0f;
    return fmaxf(base, 150.0f) * 0.65f;
}

// Unified free-flight gravity & max speed for thrown enemies, props, ragdolls, and pickups (faster, punchier arcs).
static float ThrowFlightGravity(float ws, bool isRB = false)
{
    if (isRB) return BodyIsBruticus() ? 2100.0f : BodyIsGrimlock() ? 1550.0f : 1250.0f;
    return BodyIsBruticus() ? 3800.0f : BodyIsGrimlock() ? 2150.0f : fminf(9.2f * fmaxf(ws, 80.0f), 1500.0f);
}
static float MaxThrowSpeed()
{
    return BodyIsBruticus() ? 7200.0f : BodyIsGrimlock() ? 4800.0f : 3600.0f;
}
static float PickupFlightGravity(float ws)
{
    return ThrowFlightGravity(ws, false);
}
static bool WorldProjectileSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                                 float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor = nullptr,
                                 bool includePawns = false);
static bool IsInvisibleWallHit(uintptr_t actor, uintptr_t comp, uintptr_t source = 0);
static uintptr_t FindActorRBComp(uintptr_t actor);
static void PickupCheckBrutNear(uintptr_t skipActor, uintptr_t pawn, const float pbC[3], float propR,
                                float& minDynT, bool& gotHit, float& hitT, uintptr_t& hitA, float hitN[3], float hitP[3]);

struct Vec3f { float x, y, z; };
static bool PawnIsDead(uintptr_t actor);
static uintptr_t PawnController(uintptr_t pawn);
static bool IsActorAttachedToPawn(uintptr_t actor, uintptr_t pawn);
static bool IsExplosiveGrabCanister(uintptr_t actor);

static bool BruticusApplySmash(uintptr_t pawn, uintptr_t primaryTarget, const float pos[3], float radius, float damage,
                               float momentum, const Vec3f* pushDir, float pushSpeed, bool isTitan = true,
                               uintptr_t overrideDamageType = 0, bool allowKnockback = false, bool allowSplash = false,
                               int maxDestructComps = 16);

bool PullIsPawnAttachedOrHeld(uintptr_t actor, uintptr_t pawn);

namespace {

// (rvas: exe base relative)
const uintptr_t kRvaGWorld = 0x15FDBD0;
const uintptr_t kRvaFarMoveActor = 0x4671C0;   // UWorld::FarMoveActor(actor, &dest, bTest, bNoCheck, bAttachedMove)
const uintptr_t kRvaLineCheck = 0x5C7B0;       // UWorld::SingleLineCheck (what AActor::FastTrace calls)

typedef int(__thiscall* FarMoveFn)(void* world, void* actor, const Vec3f* dest, int test, int noCheck, int attached);
// __thiscall(world, hit, source actor, ?, end, start, trace flags, extent, ?, ?); non-zero when nothing is hit
typedef int(__fastcall* LineCheckFn)(void* world, void* edx, void* hit, void* actor, void* unused, const Vec3f* end,
                                     const Vec3f* start, unsigned flags, const Vec3f* extent, void* a, void* b);

uintptr_t g_exe;
struct {
    bool ready, failed;
    int location, rotation, deleteMe, bHidden, comps, allComps, bounds, l2w, hidden, pickupHidden;
    int pickupMesh, baseMesh, pickupEffect, customPickupEffect, absT, absR, absS, translation, compRot, compScale, compScale3D, reattach, needsUpdXform;
    uint32_t deleteMeMask, bHiddenMask, hiddenMask, pickupHiddenMask, absTMask, absRMask, absSMask, reattachMask, needsUpdXformMask;
    int worldLevels = -1, levelActors = -1;   // found at run time
} g_off;
// the line check itself: camera.cpp hooks it for the player's shots; the mod's traces go round that hook
LineCheckFn LineCheck()
{
    void* o = CameraLineCheckOrig();
    return o ? (LineCheckFn)o : (LineCheckFn)(g_exe + kRvaLineCheck);
}

bool Read(uintptr_t a, void* out, size_t n)
{
    SIZE_T got = 0;
    return a > 0x10000 && ReadProcessMemory(GetCurrentProcess(), (const void*)a, out, n, &got) && got == n;
}

bool ReadVec(uintptr_t a, Vec3f& v) { return Read(a, &v, sizeof v); }
uintptr_t World()
{
    if (!g_exe) g_exe = (uintptr_t)GetModuleHandleW(nullptr);   // (WorldLineHit may be called before InitOffsets)
    return ReadU32(g_exe + kRvaGWorld);
}

bool InitOffsets()
{
    if (g_off.ready) {
        if (g_off.baseMesh < 0 || g_off.pickupEffect < 0 || g_off.customPickupEffect < 0 || g_off.reattach < 0) {
            static DWORD s_lastLazyTry = 0;
            DWORD now = GetTickCount();
            if (!s_lastLazyTry || now - s_lastLazyTry >= 500u) {
                s_lastLazyTry = now ? now : 1u;
                if (g_off.baseMesh < 0) g_off.baseMesh = PropOffset("TransGame.TnPickupFactory.OptionalBaseMesh");
                if (g_off.baseMesh < 0) g_off.baseMesh = PropOffset("Engine.PickupFactory.BaseMesh");
                if (g_off.pickupEffect < 0) g_off.pickupEffect = PropOffset("TransGame.TnPickupFactory.PickupEffect");
                if (g_off.customPickupEffect < 0) g_off.customPickupEffect = PropOffset("TransGame.TnPickupFactory.CustomPickupEffect");
                if (g_off.reattach < 0) g_off.reattach = PropOffset("Engine.ActorComponent.bNeedsReattach", &g_off.reattachMask);
            }
        }
        return true;
    }
    if (g_off.failed) return false;
    g_exe = (uintptr_t)GetModuleHandleW(nullptr);
    g_off.location = PropOffset("Engine.Actor.Location");
    g_off.rotation = PropOffset("Engine.Actor.Rotation");
    g_off.deleteMe = PropOffset("Engine.Actor.bDeleteMe", &g_off.deleteMeMask);
    g_off.bHidden = PropOffset("Engine.Actor.bHidden", &g_off.bHiddenMask);
    g_off.comps = PropOffset("Engine.Actor.Components");
    g_off.allComps = PropOffset("Engine.Actor.AllComponents");
    g_off.bounds = PropOffset("Engine.PrimitiveComponent.Bounds");
    g_off.l2w = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    g_off.hidden = PropOffset("Engine.PrimitiveComponent.HiddenGame", &g_off.hiddenMask);
    g_off.pickupHidden = PropOffset("Engine.PickupFactory.bPickupHidden", &g_off.pickupHiddenMask);
    g_off.pickupMesh = PropOffset("Engine.PickupFactory.PickupMesh");
    g_off.baseMesh = PropOffset("TransGame.TnPickupFactory.OptionalBaseMesh");
    if (g_off.baseMesh < 0) g_off.baseMesh = PropOffset("Engine.PickupFactory.BaseMesh");
    g_off.pickupEffect = PropOffset("TransGame.TnPickupFactory.PickupEffect");
    g_off.customPickupEffect = PropOffset("TransGame.TnPickupFactory.CustomPickupEffect");
    g_off.absT = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &g_off.absTMask);
    g_off.absR = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &g_off.absRMask);
    g_off.absS = PropOffset("Engine.PrimitiveComponent.AbsoluteScale", &g_off.absSMask);
    g_off.translation = PropOffset("Engine.PrimitiveComponent.Translation");
    g_off.compRot = PropOffset("Engine.PrimitiveComponent.Rotation");
    g_off.compScale = PropOffset("Engine.PrimitiveComponent.Scale");
    g_off.compScale3D = PropOffset("Engine.PrimitiveComponent.Scale3D");
    g_off.reattach = PropOffset("Engine.ActorComponent.bNeedsReattach", &g_off.reattachMask);
    g_off.needsUpdXform = PropOffset("Engine.ActorComponent.bNeedsUpdateTransform", &g_off.needsUpdXformMask);
    if (g_off.location < 0 || g_off.comps < 0 || g_off.bounds < 0) {
        g_off.failed = true;
        Log("pull: actor offsets not found - no pulling");
        return false;
    }
    g_off.ready = true;
    Log("pull: Location +0x%X, Components +0x%X, Bounds +0x%X, bPickupHidden +0x%X/%X, PickupMesh +0x%X, OptionalBaseMesh +0x%X, CustomPickupEffect +0x%X",
        g_off.location, g_off.comps, g_off.bounds, g_off.pickupHidden, g_off.pickupHiddenMask, g_off.pickupMesh, g_off.baseMesh, g_off.customPickupEffect);
    return true;
}

static inline bool PullCompAttached(uintptr_t comp)
{
    if (!comp || !IsLiveObject(comp)) return false;
    return (ReadU32(comp + 0x38) & 1u) != 0 && ReadU32(comp + 0x30) >= 0x10000u;
}

// an offset in obj (0x20..0x200) of a TArray (data, count, max) whose items include item
int FindArrayHolding(uintptr_t obj, uintptr_t item, int maxCount)
{
    uint8_t raw[0x200];
    if (!Read(obj, raw, sizeof raw)) return -1;
    for (int o = 0x20; o + 12 <= (int)sizeof raw; o += 4) {
        uintptr_t data = *(uint32_t*)(raw + o);
        int n = *(int*)(raw + o + 4), max = *(int*)(raw + o + 8);
        if (!data || n <= 0 || n > maxCount || max < n || max > maxCount * 2) continue;
        std::vector<uint32_t> v(n);
        if (!Read(data, v.data(), n * 4)) continue;
        for (uint32_t p : v)
            if (p == item) return o;
    }
    return -1;
}

bool FindLevelArrays(uintptr_t pawn)
{
    if (g_off.worldLevels >= 0 && g_off.levelActors >= 0) return true;
    static DWORD triedAt;
    if (triedAt && GetTickCount() - triedAt < 5000) return false;
    triedAt = GetTickCount();
    uintptr_t level = ObjOuter(pawn), world = World();
    if (!level || !world) return false;
    g_off.levelActors = FindArrayHolding(level, pawn, 200000);
    g_off.worldLevels = FindArrayHolding(world, level, 1000);
    Log("pull: level actors +0x%X, world levels +0x%X", g_off.levelActors, g_off.worldLevels);
    return g_off.worldLevels >= 0 && g_off.levelActors >= 0;
}

bool ClassName(uintptr_t obj, char* out, int n)
{
    uintptr_t c = ObjClass(obj);
    return c && ObjName(c, out, n);
}

static std::atomic<bool> g_inEscalation{ false };

static bool IsEscalation(uintptr_t pawn)
{
    static uintptr_t s_world = 0, s_pawn = 0;
    static DWORD s_checkedAt = 0;
    static bool s_cached = false;
    uintptr_t w = World();
    DWORD now = GetTickCount();
    if (w == s_world && pawn == s_pawn && now - s_checkedAt < 500u) return s_cached;

    auto rootPkgHas = [](uintptr_t obj) -> bool {
        uintptr_t cur = obj;
        for (int i = 0; i < 8 && cur; ++i) {
            uintptr_t p = ObjOuter(cur);
            if (!p) break;
            cur = p;
        }
        char nm[128] = "";
        return cur && ObjName(cur, nm, sizeof nm) &&
               (_strnicmp(nm, "ESC_", 4) == 0 || strstr(nm, "Survival") != nullptr);
    };
    auto clsHasSurvival = [](uintptr_t obj) -> bool {
        char cn[128] = "";
        return obj && ClassName(obj, cn, sizeof cn) && strstr(cn, "Survival") != nullptr;
    };

    bool esc = false;
    if (pawn && (rootPkgHas(pawn) || clsHasSurvival(pawn))) esc = true;
    if (!esc && w && rootPkgHas(w)) esc = true;
    if (!esc && pawn) {
        uintptr_t pc = PawnController(pawn);
        if (clsHasSurvival(pc)) esc = true;
    }
    if (!esc && w) {
        static int oGame = -2, oGri = -2;
        if (oGame == -2) {
            oGame = PropOffset("Engine.WorldInfo.Game");
            oGri = PropOffset("Engine.WorldInfo.GRI");
        }
        if (oGame >= 0 && clsHasSurvival(ReadU32(w + oGame))) esc = true;
        if (!esc && oGri >= 0 && clsHasSurvival(ReadU32(w + oGri))) esc = true;
    }

    if (w != s_world || pawn != s_pawn || esc != s_cached) {
        if (esc) Log("pull: Escalation/Survival detected — remote pickup pull & displacement disabled");
    }
    s_world = w;
    s_pawn = pawn;
    s_checkedAt = now;
    s_cached = esc;
    return esc;
}

// what a class is for the pull (cached): 0 no, 1 factory, 2 dropped item; | 4 weapon; 8 store; 16 detpack; 32 lever; 64 fusebox
std::unordered_map<uintptr_t, int> g_classKind;
int KindOfClass(uintptr_t c)
{
    if (!c) return 0;
    auto it = g_classKind.find(c);
    if (it != g_classKind.end()) return it->second;
    char name[128] = {};
    int kind = 0;
    if (ObjName(c, name, sizeof name)) {
        if (strstr(name, "TnInteractStore")) kind = 8;
        else if (strstr(name, "TnInteractDetpack")) kind = 16;
        else if (strstr(name, "InteractLever")) kind = 32;
        else if (strstr(name, "TnInteractFuseBox")) kind = 64;
        else if (!strstr(name, "AudioLog") && !strstr(name, "Purchasable")) {
            if (strstr(name, "PickupFactory")) kind = 1;
            else if (strstr(name, "DroppedPickup")) kind = 2;
            if (kind && (strstr(name, "Weapon") || strstr(name, "LootClassification"))) kind |= 4;
        }
    }
    g_classKind[c] = kind;
    return kind;
}

static bool NameIsConsumableOnly(const char* nm)
{
    if (!nm || !*nm) return false;
    auto hasCI = [](const char* h, const char* n) {
        size_t nl = strlen(n);
        for (const char* p = h; *p; ++p) if (_strnicmp(p, n, nl) == 0) return true;
        return false;
    };
    if (hasCI(nm, "Weapon") || hasCI(nm, "Equipment") || hasCI(nm, "Ability") ||
        hasCI(nm, "Blueprint") || hasCI(nm, "Carry") || hasCI(nm, "Objective"))
        return false;
    return hasCI(nm, "Health") || hasCI(nm, "Ammo") || hasCI(nm, "OverShield") ||
           hasCI(nm, "Resource") || hasCI(nm, "Shard") || hasCI(nm, "Buff") ||
           hasCI(nm, "XpMultiplier") || hasCI(nm, "Disguise") || hasCI(nm, "Energon");
}

static bool PickupRequiresInteract(uintptr_t actor)
{
    static int oInvType = -2, oInvCls = -2, oInvObj = -2, oLootType = -2;
    if (oInvType == -2) {
        oInvType = PropOffset("Engine.PickupFactory.InventoryType");
        oInvCls  = PropOffset("Engine.DroppedPickup.InventoryClass");
        oInvObj  = PropOffset("Engine.DroppedPickup.Inventory");
        oLootType = PropOffset("TransGame.TnLootClassificationPickupFactory.LootClassification");
    }
    char cn[128] = {};
    ClassName(actor, cn, sizeof cn);
    auto checkObjName = [&](uintptr_t obj) -> int {
        if (!obj || !IsLiveObject(obj)) return 0;
        char nm[128] = {};
        if (!ObjName(obj, nm, sizeof nm)) return 0;
        return NameIsConsumableOnly(nm) ? 1 : 2;
    };
    if (oInvType >= 0) {
        int r = checkObjName(ReadU32(actor + oInvType));
        if (r == 1) return false;
        if (r == 2) return true;
    }
    if (oInvCls >= 0) {
        int r = checkObjName(ReadU32(actor + oInvCls));
        if (r == 1) return false;
        if (r == 2) return true;
    }
    if (oInvObj >= 0) {
        uintptr_t inv = ReadU32(actor + oInvObj);
        if (inv && IsLiveObject(inv)) {
            char ic[128] = {};
            if (ClassName(inv, ic, sizeof ic)) {
                if (NameIsConsumableOnly(ic)) return false;
                return true;
            }
        }
    }
    if (oLootType >= 0 && strstr(cn, "LootClassification")) {
        // LootClassification factories spawn weapons/equipment requiring Hold-X interact.
        return true;
    }
    return !NameIsConsumableOnly(cn);
}

static bool PickupIsEquipment(uintptr_t actor)
{
    if (!actor || !IsLiveObject(actor)) return false;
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
        return nm && nm[0] && (hasCI(nm, "Equipment") || hasCI(nm, "KillStreak") || hasCI(nm, "Ability"));
    };
    char cn[128] = {};
    if (ClassName(actor, cn, sizeof cn) && matchEquip(cn)) return true;
    auto checkObj = [&](uintptr_t obj) -> bool {
        if (!obj || !IsLiveObject(obj)) return false;
        char nm[128] = {};
        if (ObjName(obj, nm, sizeof nm) && matchEquip(nm)) return true;
        char cnm[128] = {};
        if (ClassName(obj, cnm, sizeof cnm) && matchEquip(cnm)) return true;
        return false;
    };
    if (oInvType >= 0 && checkObj(ReadU32(actor + oInvType))) return true;
    if (oInvCls  >= 0 && checkObj(ReadU32(actor + oInvCls))) return true;
    if (oInvObj  >= 0 && checkObj(ReadU32(actor + oInvObj))) return true;
    if (oLootCls >= 0 && strstr(cn, "LootClassification")) {
        char ln[64] = {};
        if (FNameStr(ReadU32(actor + oLootCls), ln, sizeof ln) && matchEquip(ln)) return true;
    }
    return false;
}

static int CountPawnInvChain(uintptr_t pawn)
{
    static int oMgr = -2, oChain = -2, oNext = -2;
    if (oMgr == -2) {
        oMgr   = PropOffset("Engine.Pawn.InvManager");
        oChain = PropOffset("Engine.InventoryManager.InventoryChain");
        oNext  = PropOffset("Engine.Inventory.Inventory");
    }
    if (!pawn || oMgr < 0 || oChain < 0 || oNext < 0) return -1;
    uintptr_t mgr = ReadU32(pawn + oMgr);
    if (!mgr || !IsLiveObject(mgr)) return -1;
    uintptr_t cur = ReadU32(mgr + oChain);
    int cnt = 0;
    while (cur && IsLiveObject(cur) && cnt < 32) {
        cnt++;
        cur = ReadU32(cur + oNext);
    }
    return cnt;
}

// Lookup via zero-syscall ClassByIdFast (engine.cpp) when actor class id fits.
uintptr_t g_kindClsById[0x2000];
int8_t g_kindById[0x2000];
uintptr_t g_brutClsById[0x2000];
int8_t g_brutKindById[0x2000];
enum { kBrutEnemy = 1, kBrutDestruct = 2, kBrutChunk = 4 };
int KindOf(uintptr_t actor)
{
    if (!actor) return 0;
    bool ok = false;
    uint32_t hdr = ReadU32(actor + 0x14, &ok);
    if (!ok) return 0;
    uint32_t id = hdr & 0x1FFF;
    uintptr_t c = ClassByIdFast((uint16_t)id);
    if (!c) c = ObjClass(actor);
    if (!c) return 0;
    if (g_kindClsById[id] != c) {
        g_kindClsById[id] = c;
        g_kindById[id] = (int8_t)KindOfClass(c);
    }
    return g_kindById[id];
}

int BrutKindOf(uintptr_t actor)
{
    if (!actor) return 0;
    if (BodyIsArmorChunkActor(actor)) return kBrutChunk;
    bool ok = false;
    uint32_t hdr = ReadU32(actor + 0x14, &ok);
    if (!ok) return 0;
    uint32_t id = hdr & 0x1FFF;
    uintptr_t c = ClassByIdFast((uint16_t)id);
    if (!c) c = ObjClass(actor);
    if (!c) return 0;
    if (g_brutClsById[id] != c) {
        char cn[128] = {};
        int k = 0;
        if (ObjName(c, cn, sizeof cn)) {
            if (strstr(cn, "Pickup") || strstr(cn, "Purchasable") || strstr(cn, "TnInteract")) k = 0;
            else if (strstr(cn, "Pawn")) k = kBrutEnemy;
            else if (strstr(cn, "DestructibleSpawnedChunk") || strstr(cn, "SpawnedChunk") || strstr(cn, "KActor") ||
                     strstr(cn, "PhysicsActor") || strstr(cn, "FracturedStaticMeshPart") ||
                     strstr(cn, "TnThrowable") || strstr(cn, "RigidBody") || strstr(cn, "RB_") ||
                     strstr(cn, "Ragdoll") || strstr(cn, "KAsset")) k = kBrutChunk;
            else if (strstr(cn, "DestructibleActor") || strstr(cn, "FracturedStaticMeshActor") ||
                     (strstr(cn, "Objective") && !strstr(cn, "Pickup") && !strstr(cn, "Marker"))) k = kBrutDestruct;
        }
        g_brutClsById[id] = c;
        g_brutKindById[id] = (int8_t)k;
    }
    return g_brutKindById[id];
}

bool Alive(uintptr_t a)
{
    if (!a || !IsLiveObject(a)) return false;
    if (g_off.deleteMe >= 0) {
        bool ok = false;
        uint32_t v = ReadU32(a + g_off.deleteMe, &ok);
        if (!ok || (v & g_off.deleteMeMask)) return false;
    }
    return ObjClass(a) != 0;
}

bool ActorLocation(uintptr_t a, Vec3f& v) { return ReadVec(a + g_off.location, v); }
static inline bool ActorLocationLive(uintptr_t a, Vec3f& v)
{
    if (!a || g_off.location < 0) return false;
    v = *(const Vec3f*)(a + g_off.location);
    return isfinite(v.x) && isfinite(v.y) && isfinite(v.z);
}

// a factory whose item was taken hides it (bPickupHidden)
bool FactoryEmpty(uintptr_t a)
{
    if (g_off.pickupHidden < 0) return false;
    bool ok = false;
    uint32_t v = ReadU32(a + g_off.pickupHidden, &ok);
    return ok && (v & g_off.pickupHiddenMask);
}

struct PickupProp;
static PickupProp* FindPickupProp(uintptr_t actor);
static bool PickupWorldCenter(uintptr_t actor, const Vec3f& loc, Vec3f& outCenter, float* outRadius = nullptr);

static bool ExtractCompWorldTransform(uintptr_t comp, Vec3f& outPos, int outRot[3], Vec3f& outScale)
{
    if (!comp || g_off.l2w <= 0) return false;
    float m[16] = {};
    if (!Read(comp + g_off.l2w, m, sizeof m)) return false;
    float sx = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
    float sy = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
    float sz = sqrtf(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
    if (!(sx > 1e-4f && sy > 1e-4f && sz > 1e-4f)) return false;
    outPos = { m[12], m[13], m[14] };
    outScale = { sx, sy, sz };
    Mat3 r = {};
    r.m[0][0] = m[0] / sx; r.m[1][0] = m[1] / sx; r.m[2][0] = m[2] / sx;
    r.m[0][1] = m[4] / sy; r.m[1][1] = m[5] / sy; r.m[2][1] = m[6] / sy;
    r.m[0][2] = m[8] / sz; r.m[1][2] = m[9] / sz; r.m[2][2] = m[10] / sz;
    MatToRotator(r, outRot[0], outRot[1], outRot[2]);
    return true;
}

// Where the item is drawn, relative to the actor: a factory's mesh floats above its base (the actor's place), so the
// actor goes to the hand minus this to put the item itself in the hand. Centre of a shown mesh's bounds (radius: of
// those bounds, Unreal units).
Vec3f DrawnOffset(uintptr_t a, float* radius = nullptr)
{
    if (radius) *radius = 30.0f;
    Vec3f loc;
    uint32_t arr[2];
    if (!ActorLocation(a, loc) || !Read(a + g_off.comps, arr, 8) || !arr[0] || arr[1] > 64) return { 0, 0, 0 };
    uint32_t comps[32];
    int n = std::min((int)arr[1], 32);
    if (!Read(arr[0], comps, n * 4)) return { 0, 0, 0 };
    uintptr_t bm = (g_off.baseMesh >= 0) ? ReadU32(a + g_off.baseMesh) : 0;
    Vec3f bestOff = { 0, 0, 0 };
    float bestRad = 30.0f, bestScore = -1e9f;
    bool found = false;
    for (int i = 0; i < n; i++) {
        char cn[96];
        if (!comps[i] || (bm && comps[i] == bm) || !ClassName(comps[i], cn, sizeof cn) || !strstr(cn, "MeshComponent")) continue;
        bool ok = false;
        if (g_off.hidden >= 0 && (ReadU32(comps[i] + g_off.hidden, &ok) & g_off.hiddenMask)) continue;
        float b[7];   // FBoxSphereBounds (world): origin, extent, radius
        if (!Read(comps[i] + g_off.bounds, b, sizeof b)) continue;
        if (b[6] > 1.0f && isfinite(b[0]) && isfinite(b[1]) && isfinite(b[2])) {
            const bool isSkel = strstr(cn, "SkeletalMeshComponent") != nullptr;
            const float score = (isSkel ? 1000.0f : 0.0f) + (b[2] - loc.z) - fminf(b[6], 150.0f) * 0.25f;
            if (!found || score > bestScore) {
                found = true;
                bestScore = score;
                bestOff = { b[0] - loc.x, b[1] - loc.y, b[2] - loc.z };
                bestRad = fminf(b[6], 150.0f);
            }
        }
    }
    if (found) {
        if (radius) *radius = bestRad;
        return bestOff;
    }
    return { 0, 0, 0 };
}

bool MoveActor(uintptr_t actor, const Vec3f& dest, bool noCheck)
{
    uintptr_t world = World();
    if (!world || !actor || !Alive(actor)) return false;
    // pickup factories are placed in the level (bStatic, not bMovable): let them move for this call
    bool ok1 = false, ok2 = false;
    uint32_t f1 = ReadU32(actor + 0x84, &ok1), f2 = ReadU32(actor + 0x88, &ok2);
    if (!ok1 || !ok2) return false;
    volatile uint32_t* p1 = (uint32_t*)(actor + 0x84), * p2 = (uint32_t*)(actor + 0x88);
    *p1 = f1 & ~1u;
    *p2 = f2 | 0x8000u;
    int ok = ((FarMoveFn)(g_exe + kRvaFarMoveActor))((void*)world, (void*)actor, &dest, 0, noCheck ? 1 : 0, 0);
    *p1 = (*p1 & ~1u) | (f1 & 1u);
    *p2 = (*p2 & ~0x8000u) | (f2 & 0x8000u);
    return ok != 0;
}

bool LineClear(uintptr_t source, const Vec3f& from, const Vec3f& to, uintptr_t ignoreActor = 0)
{
    uintptr_t world = World();
    if (!world || !g_cfg.pullTrace) return true;
    Vec3f extent = { 0, 0, 0 };
    Vec3f d = { to.x - from.x, to.y - from.y, to.z - from.z };
    float len = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len < 1e-3f) return true;
    Vec3f dir = { d.x / len, d.y / len, d.z / len };
    Vec3f curFrom = from;
    for (int step = 0; step < 6; ++step) {
        alignas(16) uint8_t res[512] = {};
        if (LineCheck()((void*)world, nullptr, res, (void*)source, nullptr, &to, &curFrom, 0x2286,
                        &extent, nullptr, nullptr) != 0)
            return true;
        uintptr_t hitA = 0, hitC = 0;
        float hitP[3] = {};
        memcpy(&hitA, res + 4, 4);
        memcpy(hitP, res + 8, 12);
        memcpy(&hitC, res + 0x30, 4);
        if (ignoreActor && (hitA == ignoreActor || IsActorAttachedToPawn(hitA, ignoreActor))) return true;
        if (!IsInvisibleWallHit(hitA, hitC) && !(source && PullIsPawnAttachedOrHeld(hitA, source))) return false;
        Vec3f nextFrom = { hitP[0] + dir.x * 4.0f, hitP[1] + dir.y * 4.0f, hitP[2] + dir.z * 4.0f };
        float remDot = (to.x - nextFrom.x) * dir.x + (to.y - nextFrom.y) * dir.y + (to.z - nextFrom.z) * dir.z;
        if (remDot <= 4.0f) return true;
        curFrom = nextFrom;
    }
    return false;
}

struct Pickup { uintptr_t actor; Vec3f loc, aim; bool factory, weapon, requiresInteract; };   // aim: the drawn item
volatile long g_grabNow;         // vr.cpp: the pointing hand's grip was squeezed - pull now
volatile long g_grabHand = -1;   // the hand whose grip that was
volatile bool g_points[2];       // each free hand points at a pickup now
DWORD g_interactStartAt;           // delayed start so Touch & prompt settle before X rising edge
DWORD g_interactUntil;           // a pulled pickup arrived: the interact button is held until then
static DWORD g_interactGapStart = 0;
static DWORD g_interactGapEnd = 0;
Pickup g_list[128];
int g_count;

uintptr_t g_target;          // pickup the pointing hand (g_hand) points at
DWORD g_targetAt;            // last time it was pointed at (the flick may turn the hand away)
float g_prevRel[3];
bool g_prevValid;
int g_hand = -1;             // the hand that points (0 left, 1 right; -1: none is free)
LARGE_INTEGER g_prevT;
float g_vel[3];              // hand velocity relative to the pawn (world axes, Unreal units/s), smoothed
bool g_debugAim, g_debugFlick;

struct Flight {
    uintptr_t actor, wepBefore;
    int invCountBefore;
    Vec3f from, home, landing, drawn;
    bool factory, weapon, requiresInteract, meshHidden0;
    int hand;
    float t, duration;
    DWORD landedAt, retryAt;
    bool landed;
    uintptr_t pickupMesh, pickupEffect, rbComp;
    uint32_t absT0, absR0, absS0;
    Vec3f meshFrom, meshTrans0, meshBoundsOff, worldScale0;
    float compScale0;
    Vec3f compScale3D0;
    int meshRot0[3], worldRot0[3];
    uint32_t peAbsT0, peAbsR0, peAbsS0;
    Vec3f peTrans0, peOffset, peWorldScale0;
    float peCompScale0;
    Vec3f peCompScale3D0;
    int peRot0[3], peWorldRot0[3];
    bool peMoved;
    uintptr_t baseMeshes[8];
    int nBase;
    bool meshDetached, rbWasDyn;
    bool wasHoldingFuse = false;
    bool retryTouchDone = false;
    Vec3f lastTouchPawn = {};
    DWORD lastTouchAt = 0;
    Vec3f meshLocalBoundsOff = {}, peLocalOffset = {}, localDrawn = {};
    Mat3 localGrabRot = {};
    bool hasLocalGrabRot = false;
    int liveRot[3] = {};
} g_fly;

// The scan of all levels' actors for pickups goes in tiny time-sliced steps (<= 0.8 ms/frame) across ~25000 actors;
// a round done, its list replaces the last one. log: the whole round at once, listed.
const uint32_t kScanSlice = 350;
struct { uint32_t level, actor; Pickup list[128]; int n; } g_round;

// The Teletraan-1 stores (TnInteractStore) the scan came across: one in use (TnInteractBase.Users not empty: the
// player stands at it, in its menu) makes the controllers the plain pad (vr.cpp: B = back, A = buy).
volatile uintptr_t g_stores[4];
const int g_storeUsers = 0x308;   // TnInteractBase.Users (TFOC's; a PropOffset lookup of it fails: ~1.7 s stall)

static int g_storeRotOff = -2;   // Engine.Actor.Rotation (looked up here, on the game thread)
void NoteStore(uintptr_t a)
{
    if (g_storeRotOff == -2) g_storeRotOff = PropOffset("Engine.Actor.Rotation");
    for (auto& s : g_stores) if (s == a) return;
    for (auto& s : g_stores) if (!s) { s = a; Log("pull: store %08X", (unsigned)a); return; }
}

void Scan(uintptr_t pawn, bool log)
{
    static DWORD s_scanDoneAt = 0;
    if (!log && g_round.level == 0 && g_round.actor == 0 && s_scanDoneAt && (GetTickCount() - s_scanDoneAt) < 300u) return;
    uintptr_t world = World();
    uint32_t lv[2] = {};
    if (!world || !Read(world + g_off.worldLevels, lv, 8) || !lv[0] || lv[1] > 256) { g_count = 0; g_round = {}; return; }
    static std::vector<uint32_t> levels;
    levels.resize(lv[1]);
    if (!Read(lv[0], levels.data(), lv[1] * 4)) { g_count = 0; g_round = {}; return; }
    // Hash level pointers (not just count) so swapped streaming sublevels also invalidate cached class IDs.
    uint32_t lvlHash = lv[1] * 2654435761u;
    for (uint32_t l : levels) lvlHash = (lvlHash ^ l) * 16777619u;
    static uint32_t lastLvlHash;
    if (lvlHash != lastLvlHash) {
        lastLvlHash = lvlHash;
        s_scanDoneAt = 0;
        memset(g_kindClsById, 0, sizeof g_kindClsById);
        memset(g_brutClsById, 0, sizeof g_brutClsById);
        g_classKind.clear();
        for (auto& s : g_stores) s = 0;
        PlantResetSites(false);
    }
    Vec3f pawnPos = {};
    const bool hasPawnPos = pawn && ActorLocation(pawn, pawnPos);
    const float scanWs = fmaxf(CameraWorldScale(), 80.0f);
    const float maxScanR = fmaxf(g_cfg.pullRange * 3.0f, 45.0f) * scanWs;
    const float maxScanR2 = maxScanR * maxScanR;
    if (log) g_round = {};
    uint32_t budget = log ? 0xFFFFFFFF : kScanSlice;
    LARGE_INTEGER qStart = {}, qNow = {};
    LONGLONG qFreq = 0;
    if (!log) { qFreq = PullQpf(); QueryPerformanceCounter(&qStart); }
    const LONGLONG qLimit = (!log && qFreq) ? (qFreq / 3333) : 0;   // 0.30 ms max/frame
    static std::vector<uint32_t> actors;
    int& n = g_round.n;
    while (g_round.level < lv[1] && budget) {
        if (qLimit) {
            QueryPerformanceCounter(&qNow);
            if (qNow.QuadPart - qStart.QuadPart >= qLimit) break;
        }
        uint32_t level = levels[g_round.level], ar[2];
        if (!level || !Read(level + g_off.levelActors, ar, 8) || !ar[0] || ar[1] > 200000 || g_round.actor >= ar[1]) {
            g_round.level++;
            g_round.actor = 0;
            continue;
        }
        uint32_t take = std::min(ar[1] - g_round.actor, budget);
        actors.resize(take);
        if (!Read(ar[0] + g_round.actor * 4, actors.data(), take * 4)) {
            g_round.level++;
            g_round.actor = 0;
            continue;
        }
        budget -= take;
        g_round.actor += take;
        for (uint32_t a : actors) {
            if (!a) continue;
            int kind = KindOf(a);
            if (!kind) continue;
            if (kind & 8) { NoteStore(a); continue; }
            if (kind & 16) { PlantNoteActor(a); continue; }
            if (kind & 32) { LeverNoteActor(a); continue; }
            if (kind & 64) { FuseNoteActor(a); continue; }
            if (n >= 128) continue;
            if (g_inEscalation.load(std::memory_order_relaxed)) continue;
            bool factory = (kind & 3) == 1;
            if (factory && FactoryEmpty(a) && g_fly.actor != a) continue;   // taken (empty)
            if (!Alive(a)) continue;
            if (BodyIsBruticus() && PickupIsEquipment(a)) continue;
            Pickup& p = g_round.list[n];
            p.actor = a;
            if (!ActorLocation(a, p.loc)) continue;
            Vec3f liveAim = p.loc;
            if (!PickupWorldCenter(a, p.loc, liveAim, nullptr)) liveAim = p.loc;
            if (hasPawnPos && !log && g_fly.actor != a) {
                float dx = liveAim.x - pawnPos.x, dy = liveAim.y - pawnPos.y, dz = liveAim.z - pawnPos.z;
                if (dx * dx + dy * dy + dz * dz > maxScanR2) continue;
            }
            p.aim = liveAim;
            p.factory = factory;
            p.requiresInteract = PickupRequiresInteract(a);
            p.weapon = (kind & 4) != 0 || p.requiresInteract;
            n++;
            if (log) {
                char cn[96] = "?";
                ClassName(a, cn, sizeof cn);
                Log("pull: %s %08X at %.0f %.0f %.0f", cn, a, p.loc.x, p.loc.y, p.loc.z);
            }
        }
        if (g_round.actor >= ar[1]) {
            g_round.level++;
            g_round.actor = 0;
        }
    }
    if (g_round.level < lv[1]) return;   // (the round goes on)
    memcpy(g_list, g_round.list, sizeof g_list);
    g_count = n;
    if (log) Log("pull: %d pickups in %u levels", n, lv[1]);
    g_round = {};
    s_scanDoneAt = GetTickCount() | 1u;
}

bool Listed(uintptr_t a)
{
    for (int i = 0; i < g_count; i++) if (g_list[i].actor == a) return true;
    return false;
}

static void RefreshDetachedMeshTransform(uintptr_t actor, const Vec3f& home)
{
    static uint32_t s_flip = 0;
    s_flip ^= 1u;
    // UWorld::FarMoveActor skips UpdateComponentsInternal when bNoCheck!=0 and dest==Location;
    // an exact binary 0.0625 uu toggle keeps pedestals stationary with zero FP drift while forcing updates!
    Vec3f p = { home.x + (s_flip ? 0.0625f : 0.0f), home.y, home.z };
    MoveActor(actor, p, true);
}

void WritePickupMeshPos(uintptr_t comp, const Vec3f& p, const int rot[3] = nullptr, const Vec3f* worldScale = nullptr)
{
    if (!comp || !ObjClass(comp) || g_off.absT < 0 || !g_off.absTMask || g_off.translation < 0) return;
    uint32_t curAbsT = ReadU32(comp + g_off.absT);
    if (!(curAbsT & g_off.absTMask)) *(volatile uint32_t*)(comp + g_off.absT) = curAbsT | g_off.absTMask;
    memcpy((void*)(comp + g_off.translation), &p, sizeof p);
    if (rot && g_off.absR >= 0 && g_off.absRMask && g_off.compRot >= 0) {
        uint32_t curAbsR = ReadU32(comp + g_off.absR);
        if (!(curAbsR & g_off.absRMask)) *(volatile uint32_t*)(comp + g_off.absR) = curAbsR | g_off.absRMask;
        memcpy((void*)(comp + g_off.compRot), rot, 12);
    }
    if (worldScale && worldScale->x > 1e-4f && worldScale->y > 1e-4f && worldScale->z > 1e-4f) {
        if (g_off.absS >= 0 && g_off.absSMask) {
            uint32_t curAbsS = ReadU32(comp + g_off.absS);
            if (!(curAbsS & g_off.absSMask)) *(volatile uint32_t*)(comp + g_off.absS) = curAbsS | g_off.absSMask;
        }
        if (g_off.compScale >= 0) {
            float one = 1.0f;
            memcpy((void*)(comp + g_off.compScale), &one, sizeof one);
        }
        if (g_off.compScale3D >= 0) {
            memcpy((void*)(comp + g_off.compScale3D), worldScale, sizeof(Vec3f));
        }
    }
    if (g_off.needsUpdXform >= 0 && g_off.needsUpdXformMask)
        *(volatile uint32_t*)(comp + g_off.needsUpdXform) = ReadU32(comp + g_off.needsUpdXform) | g_off.needsUpdXformMask;
}

static void RestoreDetachedCompState(uintptr_t comp, uint32_t absT0, uint32_t absR0, uint32_t absS0,
                                     const Vec3f& trans0, const int rot0[3], float compScale0, const Vec3f& compScale3D0)
{
    if (!comp || !IsLiveObject(comp) || !ObjClass(comp) || g_off.absT < 0 || !g_off.absTMask || g_off.translation < 0) return;
    *(volatile uint32_t*)(comp + g_off.absT) = (ReadU32(comp + g_off.absT) & ~g_off.absTMask) | (absT0 & g_off.absTMask);
    memcpy((void*)(comp + g_off.translation), &trans0, sizeof trans0);
    if (g_off.absR >= 0 && g_off.absRMask && g_off.compRot >= 0) {
        *(volatile uint32_t*)(comp + g_off.absR) = (ReadU32(comp + g_off.absR) & ~g_off.absRMask) | (absR0 & g_off.absRMask);
        memcpy((void*)(comp + g_off.compRot), rot0, 12);
    }
    if (g_off.absS >= 0 && g_off.absSMask) {
        *(volatile uint32_t*)(comp + g_off.absS) = (ReadU32(comp + g_off.absS) & ~g_off.absSMask) | (absS0 & g_off.absSMask);
        if (g_off.compScale >= 0) memcpy((void*)(comp + g_off.compScale), &compScale0, sizeof compScale0);
        if (g_off.compScale3D >= 0) memcpy((void*)(comp + g_off.compScale3D), &compScale3D0, sizeof compScale3D0);
    }
    if (PullCompAttached(comp)) {
        if (g_off.needsUpdXform >= 0 && g_off.needsUpdXformMask)
            *(volatile uint32_t*)(comp + g_off.needsUpdXform) = ReadU32(comp + g_off.needsUpdXform) | g_off.needsUpdXformMask;
        if (g_off.reattach >= 0 && g_off.reattachMask)
            *(volatile uint32_t*)(comp + g_off.reattach) = ReadU32(comp + g_off.reattach) | g_off.reattachMask;
    }
}

static void SetCompHiddenReattach(uintptr_t comp, bool hide)
{
    if (!comp || !IsLiveObject(comp) || !ObjClass(comp) || g_off.hidden < 0 || !g_off.hiddenMask) return;
    if (hide) *(volatile uint32_t*)(comp + g_off.hidden) |= g_off.hiddenMask;
    else      *(volatile uint32_t*)(comp + g_off.hidden) &= ~g_off.hiddenMask;
    if (g_off.reattach >= 0 && g_off.reattachMask)
        *(volatile uint32_t*)(comp + g_off.reattach) |= g_off.reattachMask;
}

void RestorePickupMeshState(uintptr_t actor, uintptr_t pm, bool detached, const Vec3f& home,
                            uint32_t absT0, uint32_t absR0, uint32_t absS0,
                            const Vec3f& meshTrans0, const int meshRot0[3], float compScale0, const Vec3f& compScale3D0,
                            const uintptr_t baseMeshes[8], int nBase)
{
    if (nBase > 0 && g_off.hidden >= 0 && g_off.hiddenMask) {
        for (int i = 0; i < nBase; i++) SetCompHiddenReattach(baseMeshes[i], false);
    }
    if (!detached) return;
    if (actor && Alive(actor)) {
        RestoreDetachedCompState(pm, absT0, absR0, absS0, meshTrans0, meshRot0, compScale0, compScale3D0);
        MoveActor(actor, home, true);
    }
}

void RestorePickupMesh(Flight& f)
{
    SetCompHiddenReattach(f.pickupEffect, false);
    if (f.meshDetached && f.peMoved && f.pickupEffect) {
        RestoreDetachedCompState(f.pickupEffect, f.peAbsT0, f.peAbsR0, f.peAbsS0,
                                 f.peTrans0, f.peRot0, f.peCompScale0, f.peCompScale3D0);
    }
    RestorePickupMeshState(f.actor, f.pickupMesh, f.meshDetached, f.home, f.absT0, f.absR0, f.absS0,
                           f.meshTrans0, f.meshRot0, f.compScale0, f.compScale3D0, f.baseMeshes, f.nBase);
    f.nBase = 0;
    f.meshDetached = false;
    f.peMoved = false;
}

static void TriggerPickupTouch(uintptr_t actor, uintptr_t pawn, const Vec3f& to,
                               bool isFactory, bool hasDynRb, uintptr_t rbComp, const Vec3f& drawn)
{
    Vec3f touchPos = to;
    float hy = 0.0f;
    if (CameraHeadYaw(&hy)) {
        float rad = hy * (6.2831853f / 65536.0f);
        touchPos = { to.x + cosf(rad) * 28.0f, to.y + sinf(rad) * 28.0f, to.z };
    }
    if (hasDynRb && rbComp && IsLiveObject(rbComp) && EngineRBIsDynamic(rbComp)) {
        EngineRBWake(rbComp);
        Vec3f rbP = { touchPos.x + drawn.x, touchPos.y + drawn.y, touchPos.z + drawn.z };
        EngineRBSetPosition(rbComp, &rbP.x);
        float zv[3] = { 0, 0, 0 };
        EngineRBSetLinearVelocity(rbComp, zv);
        EngineRBSetAngularVelocity(rbComp, zv);
    }
    MoveActor(actor, touchPos, true);
    Vec3f nudge = { to.x, to.y, to.z + 0.5f };
    MoveActor(pawn, nudge, false);
    MoveActor(pawn, to, false);
    Vec3f pawnAfter;
    if (ActorLocation(pawn, pawnAfter)) {
        float dx = pawnAfter.x - to.x, dy = pawnAfter.y - to.y, dz = pawnAfter.z - to.z;
        if (dx * dx + dy * dy + dz * dz > 4.0f) MoveActor(pawn, to, true);
    }
    static uintptr_t s_fnFactoryCheckTouch = 0, s_fnDroppedCheckTouch = 0;
    static bool s_checkTouchLooked = false;
    if (!s_checkTouchLooked) {
        s_checkTouchLooked = true;
        s_fnFactoryCheckTouch = FindObject("Engine.PickupFactory.CheckTouching");
        s_fnDroppedCheckTouch = FindObject("Engine.DroppedPickup.CheckTouching");
    }
    uintptr_t fnCheck = isFactory ? s_fnFactoryCheckTouch : s_fnDroppedCheckTouch;
    if (fnCheck && Alive(actor) && EngineFuncParmsSize(fnCheck) == 0) {
        EngineProcessEvent(actor, fnCheck, nullptr);
    }
}

void TouchFactoryAt(Flight& f, uintptr_t pawn, const Vec3f& to)
{
    for (int i = 0; i < f.nBase; i++) SetCompHiddenReattach(f.baseMeshes[i], true);
    SetCompHiddenReattach(f.pickupEffect, true);
    TriggerPickupTouch(f.actor, pawn, to, true, false, 0, f.drawn);
    MoveActor(f.actor, f.home, true);
    SetCompHiddenReattach(f.pickupEffect, false);
    for (int i = 0; i < f.nBase; i++) SetCompHiddenReattach(f.baseMeshes[i], false);
}

// a hand in the world: position and pointing direction; rel = offset from the pawn (world axes)
bool HandWorld(uintptr_t pawn, int h, float pos[3], float fwd[3], float rel[3])
{
    float axes[3][3];
    Vec3f loc;
    if (!CameraHandPose(h, rel, axes) || !ActorLocation(pawn, loc)) return false;
    pos[0] = loc.x + rel[0]; pos[1] = loc.y + rel[1]; pos[2] = loc.z + rel[2];
    fwd[0] = axes[0][0]; fwd[1] = axes[0][1]; fwd[2] = axes[0][2];
    return true;
}

bool HandWorldMat(uintptr_t pawn, int h, Vec3f& pos, Mat3& rot)
{
    float rel[3], axes[3][3];
    Vec3f loc;
    if (h < 0 || !CameraHandPose(h, rel, axes) || !ActorLocation(pawn, loc)) return false;
    pos = { loc.x + rel[0], loc.y + rel[1], loc.z + rel[2] };
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) rot.m[r][c] = axes[c][r];
    return true;
}

// where the pulled item goes: just in front of the palm, the drawn item (not the actor's base) in it
bool PalmTarget(uintptr_t pawn, int h, Vec3f& out, bool meshOnly = false)
{
    float hp[3], hf[3], hr[3];
    if (h < 0 || !HandWorld(pawn, h, hp, hf, hr)) return false;
    const float fwdOff = 0.020f * fmaxf(CameraWorldScale(), 80.0f);
    if (meshOnly) out = { hp[0] + hf[0] * fwdOff, hp[1] + hf[1] * fwdOff, hp[2] + hf[2] * fwdOff };
    else out = { hp[0] + hf[0] * fwdOff - g_fly.drawn.x, hp[1] + hf[1] * fwdOff - g_fly.drawn.y, hp[2] + hf[2] * fwdOff - g_fly.drawn.z };
    return true;
}

// Physical dropped/held ammo & health pickups (when player is full HP/ammo):
// Unified with map debris throwing physics (same ComputeThrowVel release window, real wrist spin, same
// 3.6*ws Cybertronian gravity, volume-free swept bounce, and floor-settle freeze with no premature mid-air freeze!).
struct PickupProp {
    uintptr_t actor;
    uintptr_t cls;
    uint32_t name0, name1;
    bool factory;
    Vec3f home;
    bool meshMode;
    uintptr_t pickupMesh, pickupEffect;
    uint32_t absT0, absR0, absS0;
    Vec3f meshTrans0, meshBoundsOff, meshLocalBoundsOff, peLocalOffset, localDrawn, compScale3D0, worldScale0;
    float compScale0;
    int meshRot0[3];
    uint32_t peAbsT0, peAbsR0, peAbsS0;
    Vec3f peTrans0, peOffset, peCompScale3D0, peWorldScale0;
    float peCompScale0;
    int peRot0[3];
    bool peMoved;
    uintptr_t baseMeshes[8];
    int nBase;
    Vec3f drawn;
    Vec3f halfExt;
    bool held;
    int hand;
    bool frozen;
    bool grounded;
    float stationarySec;
    Vec3f pos, vel;
    Vec3f prevHand, holdVel;
    bool prevValid;
    int rot[3];
    Vec3f angVel;
    int bounces;
    DWORD stateAt;
    DWORD retryAt;
    bool uprighting;
    float uprightT;
    int uprightPitch0, uprightRoll0;
    float uprightStartZ, uprightTargetZ;
    uintptr_t rbComp;
    bool rbWasDyn;
    bool requiresInteract;
    Vec3f localGrabOff;
    bool hasLocalGrab;
    Mat3 localGrabRot;
    bool hasLocalGrabRot;
};
static const int kMaxPickupProps = 16;
static PickupProp g_pickupProps[kMaxPickupProps];

static PickupProp* FindPickupProp(uintptr_t actor)
{
    if (!actor) return nullptr;
    for (int i = 0; i < kMaxPickupProps; i++) {
        if (g_pickupProps[i].actor == actor) return &g_pickupProps[i];
    }
    return nullptr;
}

static bool PickupWorldCenter(uintptr_t actor, const Vec3f& loc, Vec3f& outCenter, float* outRadius)
{
    if (outRadius) *outRadius = 30.0f;
    if (PickupProp* pp = FindPickupProp(actor)) {
        outCenter = { pp->pos.x + pp->drawn.x, pp->pos.y + pp->drawn.y, pp->pos.z + pp->drawn.z };
        if (outRadius) *outRadius = fmaxf(pp->halfExt.z * 1.4f, 24.0f);
        return true;
    }
    if (g_off.pickupMesh >= 0 && (KindOf(actor) & 3) == 1) {
        uintptr_t pm = ReadU32(actor + g_off.pickupMesh);
        if (pm && IsLiveObject(pm)) {
            float b[7];
            if (Read(pm + g_off.bounds, b, sizeof b) && b[6] > 1.0f && isfinite(b[0]) && isfinite(b[1]) && isfinite(b[2])) {
                outCenter = { b[0], b[1], b[2] };
                if (outRadius) *outRadius = fminf(b[6], 150.0f);
                return true;
            }
        }
        uintptr_t pe = (g_off.pickupEffect >= 0) ? ReadU32(actor + g_off.pickupEffect) : 0;
        if (pe && IsLiveObject(pe) && ObjClass(pe)) {
            float b[7];
            if (Read(pe + g_off.bounds, b, sizeof b) && b[6] > 1.0f && isfinite(b[0]) && isfinite(b[1]) && isfinite(b[2])) {
                outCenter = { b[0], b[1], b[2] };
                if (outRadius) *outRadius = fminf(b[6], 150.0f);
                return true;
            }
            Vec3f wp = {}, ws0 = {};
            int wr0[3] = {};
            if (ExtractCompWorldTransform(pe, wp, wr0, ws0) && (wp.x * wp.x + wp.y * wp.y + wp.z * wp.z) > 1.0f) {
                outCenter = wp;
                if (outRadius) *outRadius = 30.0f;
                return true;
            }
        }
    }
    Vec3f off = DrawnOffset(actor, outRadius);
    outCenter = { loc.x + off.x, loc.y + off.y, loc.z + off.z };
    return true;
}

static bool PickupPropValid(const PickupProp& pp)
{
    if (!pp.actor || !IsLiveObject(pp.actor) || !Alive(pp.actor)) return false;
    if (pp.cls && ObjClass(pp.actor) != pp.cls) return false;
    if (pp.cls && (ReadU32(pp.actor + 0x04) != pp.name0 || ReadU32(pp.actor + 0x18) != pp.name1)) return false;
    return true;
}

static uint32_t Fnv1aAscii(const char* s)
{
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        h ^= (uint32_t)tolower(*p);
        h *= 16777619u;
    }
    return h;
}

static void ComputePropIds(uintptr_t actor, uint32_t& outPropId, uint32_t& outClassHash)
{
    outPropId = 0;
    outClassHash = 0;
    if (!actor || !IsLiveObject(actor)) return;
    if (uint32_t chunkPid = BodyArmorChunkPropId(actor)) {
        outPropId = chunkPid;
        outClassHash = 0xB7A8C123u;
        return;
    }
    char an[160] = "", cn[128] = "";
    if (!ObjName(actor, an, sizeof an)) return;
    uintptr_t cls = ObjClass(actor);
    if (cls) ObjName(cls, cn, sizeof cn);
    outClassHash = Fnv1aAscii(cn);
    outPropId = (Fnv1aAscii(an) ^ (outClassHash * 16777619u)) | 1u;
}

static void PublishPropState(uintptr_t actor, uint8_t state, const Vec3f& home, const Vec3f& pos,
                             const Vec3f& vel, const int* rotOpt, uint8_t flags, bool important)
{
    if (ObjCount() == 0 || EngineInServerTravel() || !actor || !EngineIsMultiplayer(actor)) return;
    uint32_t pid = 0, chash = 0;
    ComputePropIds(actor, pid, chash);
    if (!pid) return;

    struct MeshCacheEnt {
        uintptr_t actor = 0;
        uint32_t pid = 0;
        uint32_t meshHash = 0;
        uint8_t meshKind = 0;
        float scale3D[3] = { 1.0f, 1.0f, 1.0f };
        float boundsRad = 32.0f;
        DWORD tick = 0;
    };
    static MeshCacheEnt s_mc[32] = {};
    static int s_mcNext = 0;
    DWORD nowMc = GetTickCount();
    MeshCacheEnt* mc = nullptr;
    for (int i = 0; i < 32; ++i) {
        if (s_mc[i].actor == actor && s_mc[i].pid == pid && (nowMc - s_mc[i].tick) < 10000u) {
            mc = &s_mc[i];
            break;
        }
    }
    if (!mc) {
        mc = &s_mc[s_mcNext++ & 31];
        mc->actor = actor;
        mc->pid = pid;
        mc->meshHash = 0;
        mc->meshKind = 0;
        mc->scale3D[0] = mc->scale3D[1] = mc->scale3D[2] = 1.0f;
        mc->boundsRad = 32.0f;
        mc->tick = nowMc;
        EngineGetActorVisualMesh(actor, mc->meshHash, mc->meshKind, mc->scale3D);
        float maxSc = fmaxf(mc->scale3D[0], fmaxf(mc->scale3D[1], mc->scale3D[2]));
        mc->boundsRad = fminf(fmaxf(32.0f * maxSc, 8.0f), 2000.0f);
    }

    VrNetPropPkt pkt = {};
    pkt.magic = kVrPropMagic;
    pkt.version = 2;
    pkt.state = state;
    pkt.propId = pid;
    pkt.classHash = chash;
    pkt.home[0] = home.x; pkt.home[1] = home.y; pkt.home[2] = home.z;
    pkt.pos[0] = pos.x; pkt.pos[1] = pos.y; pkt.pos[2] = pos.z;
    pkt.vel[0] = vel.x; pkt.vel[1] = vel.y; pkt.vel[2] = vel.z;
    int rotTmp[3] = {};
    const int* rp = rotOpt;
    if (!rp) {
        if (g_off.rotation >= 0 && Read(actor + g_off.rotation, rotTmp, 12)) rp = rotTmp;
        else rp = rotTmp;
    }
    for (int k = 0; k < 3; ++k) pkt.rot[k] = (int16_t)(rp[k] & 0xFFFF);
    pkt.flags = flags;
    pkt.meshKind = mc->meshKind;
    pkt.meshPathHash = mc->meshHash;
    pkt.scale3D[0] = mc->scale3D[0];
    pkt.scale3D[1] = mc->scale3D[1];
    pkt.scale3D[2] = mc->scale3D[2];
    pkt.boundsRad = mc->boundsRad;
    NetPublishLocalProp(pkt, important);
}

static void ReleasePickupPropSlot(PickupProp& pp, bool moveFactoryHome)
{
    if (!pp.actor) return;
    if (PickupPropValid(pp)) {
        SetCompHiddenReattach(pp.pickupEffect, false);
        if (pp.meshMode && pp.peMoved && pp.pickupEffect) {
            RestoreDetachedCompState(pp.pickupEffect, pp.peAbsT0, pp.peAbsR0, pp.peAbsS0,
                                     pp.peTrans0, pp.peRot0, pp.peCompScale0, pp.peCompScale3D0);
        }
        RestorePickupMeshState(pp.actor, pp.pickupMesh, pp.meshMode, pp.home, pp.absT0, pp.absR0, pp.absS0,
                               pp.meshTrans0, pp.meshRot0, pp.compScale0, pp.compScale3D0, pp.baseMeshes, pp.nBase);
        if (moveFactoryHome && pp.factory && !pp.meshMode) MoveActor(pp.actor, pp.home, true);
        PublishPropState(pp.actor, kVrPropReset, pp.home, pp.factory ? pp.home : pp.pos, {}, pp.meshRot0,
                         pp.factory ? kVrPropFactory : 0, true);
    }
    pp = {};
}

static void MarkActorMeshesDirty(uintptr_t actor)
{
    if (!actor || !IsLiveObject(actor) || g_off.comps < 0 || g_off.needsUpdXform < 0 || !g_off.needsUpdXformMask) return;
    uint32_t arr[2] = {};
    if (!Read(actor + g_off.comps, arr, 8) || !arr[0] || arr[1] == 0 || arr[1] > 64) return;
    uint32_t comps[24];
    int nc = std::min((int)arr[1], 24);
    if (!Read(arr[0], comps, nc * 4)) return;
    for (int i = 0; i < nc; ++i) {
        if (PullCompAttached(comps[i])) {
            *(volatile uint32_t*)(comps[i] + g_off.needsUpdXform) =
                ReadU32(comps[i] + g_off.needsUpdXform) | g_off.needsUpdXformMask;
        }
    }
}

static void WritePickupPairPos(uintptr_t pm, uintptr_t pe, bool peMoved, const Vec3f& pos,
                               const Vec3f& meshLocalBoundsOff, const Vec3f& peLocalOffset,
                               const int rot[3], const Vec3f& worldScale, const Vec3f& peWorldScale)
{
    Mat3 curR = RotatorToMat(rot[0], rot[1], rot[2]);
    Vec3 boW = Mul(curR, Vec3{ meshLocalBoundsOff.x, meshLocalBoundsOff.y, meshLocalBoundsOff.z });
    WritePickupMeshPos(pm, { pos.x - boW.x, pos.y - boW.y, pos.z - boW.z }, rot, &worldScale);
    if (peMoved && pe && pe != pm) {
        Vec3 peW = Mul(curR, Vec3{ peLocalOffset.x, peLocalOffset.y, peLocalOffset.z });
        WritePickupMeshPos(pe, { pos.x - peW.x, pos.y - peW.y, pos.z - peW.z }, rot, &peWorldScale);
    }
}

void StartFlight(int i)
{
    if (EngineIsNetworkClient(CameraPlayerPawn()) || g_inEscalation.load(std::memory_order_relaxed)) return;
    const Pickup& p = g_list[i];
    if (BodyIsBruticus() && PickupIsEquipment(p.actor)) return;
    PickupProp* existing = FindPickupProp(p.actor);
    if (existing && !Alive(existing->actor)) existing = nullptr;
    if (g_fly.actor != p.actor) RestorePickupMesh(g_fly);
    g_fly = {};
    if (!ActorLocation(p.actor, g_fly.from)) return;
    g_fly.actor = p.actor;
    {
        static int s_pawnWepOff = -2;
        if (s_pawnWepOff == -2) s_pawnWepOff = PropOffset("Engine.Pawn.weapon");
        uintptr_t fp = CameraPlayerPawn();
        g_fly.wepBefore = (fp && s_pawnWepOff > 0) ? ReadU32(fp + s_pawnWepOff) : 0;
        g_fly.invCountBefore = CountPawnInvChain(fp);
        g_fly.wasHoldingFuse = WeaponsHoldingFuse();
        g_fly.retryTouchDone = false;
    }
    g_fly.home = g_fly.from;
    g_fly.factory = p.factory;
    g_fly.weapon = p.weapon;
    g_fly.requiresInteract = p.requiresInteract;
    g_fly.hand = g_hand;
    g_fly.drawn = { p.aim.x - g_fly.from.x, p.aim.y - g_fly.from.y, p.aim.z - g_fly.from.z };
    if (existing) {
        // Re-pulling a pickup already resting on the floor via PickupProp: keep its original pedestal state & start from floor!
        g_fly.home = existing->home;
        g_fly.drawn = existing->drawn;
        g_fly.pickupEffect = existing->pickupEffect;
        g_fly.absT0 = existing->absT0;
        g_fly.absR0 = existing->absR0;
        g_fly.absS0 = existing->absS0;
        g_fly.meshTrans0 = existing->meshTrans0;
        Mat3 exR = RotatorToMat(existing->rot[0], existing->rot[1], existing->rot[2]);
        Vec3 exBoW = Mul(exR, Vec3{ existing->meshLocalBoundsOff.x, existing->meshLocalBoundsOff.y, existing->meshLocalBoundsOff.z });
        g_fly.meshBoundsOff = { exBoW.x, exBoW.y, exBoW.z };
        g_fly.compScale0 = existing->compScale0;
        g_fly.compScale3D0 = existing->compScale3D0;
        g_fly.worldScale0 = existing->worldScale0;
        memcpy(g_fly.meshRot0, existing->meshRot0, sizeof g_fly.meshRot0);
        memcpy(g_fly.worldRot0, existing->rot, sizeof g_fly.worldRot0);
        g_fly.peAbsT0 = existing->peAbsT0;
        g_fly.peAbsR0 = existing->peAbsR0;
        g_fly.peAbsS0 = existing->peAbsS0;
        g_fly.peTrans0 = existing->peTrans0;
        Vec3 exPeW = Mul(exR, Vec3{ existing->peLocalOffset.x, existing->peLocalOffset.y, existing->peLocalOffset.z });
        g_fly.peOffset = { exPeW.x, exPeW.y, exPeW.z };
        g_fly.peCompScale0 = existing->peCompScale0;
        g_fly.peCompScale3D0 = existing->peCompScale3D0;
        g_fly.peWorldScale0 = existing->peWorldScale0;
        memcpy(g_fly.peRot0, existing->peRot0, sizeof g_fly.peRot0);
        memcpy(g_fly.peWorldRot0, existing->rot, sizeof g_fly.peWorldRot0);
        g_fly.peMoved = existing->peMoved;
        g_fly.nBase = existing->nBase;
        for (int k = 0; k < existing->nBase && k < 8; k++) g_fly.baseMeshes[k] = existing->baseMeshes[k];
        if (existing->meshMode && existing->pickupMesh && IsLiveObject(existing->pickupMesh)) {
            g_fly.pickupMesh = existing->pickupMesh;
            g_fly.meshFrom = existing->pos;
            g_fly.meshDetached = true;
        } else {
            g_fly.from = existing->pos;
        }
        *existing = {};   // ownership returned cleanly to g_fly without restoring back to pedestal!
    } else if (p.factory && g_off.pickupMesh >= 0 && g_off.absT >= 0 && g_off.absTMask && g_off.translation >= 0) {
        // For PickupFactory actors with a dedicated PickupMesh (health cubes / ammo crates / weapons on pedestals),
        // detach ONLY PickupMesh (+ PickupEffect when present) so the pedestal platform stays 100% anchored at home!
        uintptr_t pm = ReadU32(p.actor + g_off.pickupMesh);
        uintptr_t bm = (g_off.baseMesh >= 0) ? ReadU32(p.actor + g_off.baseMesh) : 0;
        if (bm && (!IsLiveObject(bm) || !ObjClass(bm))) bm = 0;
        uintptr_t pe = (g_off.pickupEffect >= 0) ? ReadU32(p.actor + g_off.pickupEffect) : 0;
        if (pe && (!IsLiveObject(pe) || !ObjClass(pe))) pe = 0;
        uint32_t comps[64] = {};
        int nc = 0;
        auto appendCompsFrom = [&](int off) {
            if (off < 0) return;
            uint32_t a2[2] = {};
            if (Read(p.actor + off, a2, 8) && a2[0] && a2[1] <= 256) {
                uint32_t tmp[256] = {};
                int n2 = std::min((int)a2[1], 256);
                if (Read(a2[0], tmp, n2 * 4)) {
                    for (int k = 0; k < n2 && nc < 64; ++k) {
                        if (!tmp[k]) continue;
                        bool dup = false;
                        for (int j = 0; j < nc; ++j) if (comps[j] == tmp[k]) { dup = true; break; }
                        if (!dup) comps[nc++] = tmp[k];
                    }
                }
            }
        };
        appendCompsFrom(g_off.comps);
        if (g_off.allComps < 0 && nc > 0) {
            // Auto-discover native AActor::AllComponents TArray (right beside Actor.Components +0x4C)
            for (int probe = 0x34; probe <= 0x78; probe += 4) {
                if (probe == g_off.comps) continue;
                uint32_t a3[3] = {};
                if (Read(p.actor + probe, a3, 12) && a3[0] >= 0x10000 && a3[1] >= (uint32_t)nc && a3[1] <= a3[2] && a3[2] <= 256) {
                    uint32_t tmp[256] = {};
                    if (Read(a3[0], tmp, a3[1] * 4)) {
                        bool hasFirst = false;
                        for (uint32_t k = 0; k < a3[1]; ++k) if (tmp[k] == comps[0]) { hasFirst = true; break; }
                        if (hasFirst) {
                            g_off.allComps = probe;
                            Log("pull: discovered native Actor.AllComponents at +0x%X (n=%u)", probe, a3[1]);
                            break;
                        }
                    }
                }
            }
        }
        appendCompsFrom(g_off.allComps);
        if (bm) {
            bool dup = false;
            for (int j = 0; j < nc; ++j) if (comps[j] == bm) { dup = true; break; }
            if (!dup && nc < 64) comps[nc++] = (uint32_t)bm;
        }
        if (pe) {
            bool dup = false;
            for (int j = 0; j < nc; ++j) if (comps[j] == pe) { dup = true; break; }
            if (!dup && nc < 64) comps[nc++] = (uint32_t)pe;
        }
        auto pmHidden = [&](uintptr_t c) -> bool {
            return g_off.hidden >= 0 && g_off.hiddenMask && (ReadU32(c + g_off.hidden) & g_off.hiddenMask);
        };
        auto pmHasWorldPos = [&](uintptr_t c) -> bool {
            Vec3f wp = {}, ws0 = {};
            int wr0[3] = {};
            if (!ExtractCompWorldTransform(c, wp, wr0, ws0)) return false;
            float dx = wp.x - p.aim.x, dy = wp.y - p.aim.y, dz = wp.z - p.aim.z;
            return (wp.x * wp.x + wp.y * wp.y + wp.z * wp.z) > 1.0f && (dx * dx + dy * dy + dz * dz) < 600.0f * 600.0f;
        };
        bool pmAttached = false;
        if (pm && IsLiveObject(pm) && ObjClass(pm) && !pmHidden(pm)) {
            float pb[7] = {};
            bool vb = Read(pm + g_off.bounds, pb, sizeof pb) && pb[6] > 1.0f && isfinite(pb[0]);
            bool inC = false;
            for (int k = 0; k < nc; k++) if (comps[k] == pm) { inC = true; break; }
            pmAttached = vb || inC || pmHasWorldPos(pm);
        }
        if (!pmAttached && nc > 0) {
            uintptr_t bestMesh = 0;
            int visMeshes = 0;
            float bestZ = -1e9f;
            char mcn[96] = "";
            for (int k = 0; k < nc; k++) {
                uintptr_t c = comps[k];
                if (!c || !IsLiveObject(c) || !ClassName(c, mcn, sizeof mcn) || pmHidden(c)) continue;
                bool isMesh = strstr(mcn, "MeshComponent") != nullptr;
                bool isPsc = strstr(mcn, "ParticleSystemComponent") != nullptr;
                if (!isMesh && !isPsc) continue;
                if (isMesh) visMeshes++;
                if (bm && c == bm) continue;
                float mb[7] = {};
                if (Read(c + g_off.bounds, mb, sizeof mb) && mb[6] > 1.0f && isfinite(mb[2])) {
                    if (!bestMesh || mb[2] > bestZ) { bestMesh = c; bestZ = mb[2]; }
                } else if (!bestMesh && pmHasWorldPos(c)) {
                    bestMesh = c;
                }
            }
            if ((visMeshes >= 2 || bm) && bestMesh) pm = bestMesh;
        }
        if ((!pm || !IsLiveObject(pm) || !ObjClass(pm)) && pe && !pmHidden(pe)) {
            pm = pe;
        }
        if (pm && IsLiveObject(pm) && ObjClass(pm)) {
            bool hiddenPm = pmHidden(pm);
            float b[7] = {};
            bool validBounds = Read(pm + g_off.bounds, b, sizeof b) && b[6] > 1.0f && isfinite(b[0]) && isfinite(b[1]) && isfinite(b[2]);
            bool inComps = false;
            for (int k = 0; k < nc; k++) if (comps[k] == pm) { inComps = true; break; }
            bool hasL2W = pmHasWorldPos(pm);
            // Count visible non-pm pedestal meshes FIRST: only use meshOnly when a pedestal exists!
            // Ground weapon pickup factories (nBase == 0) must move the whole actor so the weapon flies straight into the palm.
            uintptr_t tmpBase[8] = {};
            int tmpNBase = 0;
            char cn[96] = {};
            if (bm && bm != pm && !pmHidden(bm)) tmpBase[tmpNBase++] = bm;
            if (g_off.hidden >= 0 && g_off.hiddenMask && nc > 0) {
                for (int k = 0; k < nc && tmpNBase < 8; k++) {
                    uintptr_t c = comps[k];
                    if (!c || c == pm || c == bm || (pe && c == pe) || !ClassName(c, cn, sizeof cn) || !strstr(cn, "MeshComponent")) continue;
                    if (ReadU32(c + g_off.hidden) & g_off.hiddenMask) continue;
                    tmpBase[tmpNBase++] = c;
                }
            }
            char factCls[96] = {};
            ClassName(g_fly.actor, factCls, sizeof factCls);
            const bool isWeaponFactory = (strstr(factCls, "Weapon") != nullptr);
            if (!hiddenPm && (tmpNBase > 0 || !isWeaponFactory) && (validBounds || inComps || hasL2W || bm != 0)) {
                g_fly.pickupMesh = pm;
                g_fly.absT0 = ReadU32(pm + g_off.absT);
                ReadVec(pm + g_off.translation, g_fly.meshTrans0);
                if (g_off.absR >= 0 && g_off.compRot >= 0) {
                    g_fly.absR0 = ReadU32(pm + g_off.absR);
                    Read(pm + g_off.compRot, g_fly.meshRot0, sizeof g_fly.meshRot0);
                }
                g_fly.compScale0 = (g_off.compScale >= 0) ? *(float*)(pm + g_off.compScale) : 1.0f;
                if (!(g_fly.compScale0 > 1e-4f && g_fly.compScale0 < 1000.0f)) g_fly.compScale0 = 1.0f;
                if (g_off.absS >= 0) g_fly.absS0 = ReadU32(pm + g_off.absS);
                if (g_off.compScale3D >= 0) ReadVec(pm + g_off.compScale3D, g_fly.compScale3D0);
                else g_fly.compScale3D0 = { 1, 1, 1 };
                if (!(g_fly.compScale3D0.x > 1e-4f && g_fly.compScale3D0.y > 1e-4f && g_fly.compScale3D0.z > 1e-4f))
                    g_fly.compScale3D0 = { 1, 1, 1 };
                Vec3f wPos = {};
                if (!ExtractCompWorldTransform(pm, wPos, g_fly.worldRot0, g_fly.worldScale0)) {
                    memcpy(g_fly.worldRot0, g_fly.meshRot0, sizeof g_fly.worldRot0);
                    g_fly.worldScale0 = { g_fly.compScale0 * g_fly.compScale3D0.x,
                                          g_fly.compScale0 * g_fly.compScale3D0.y,
                                          g_fly.compScale0 * g_fly.compScale3D0.z };
                }
                const bool wOk = (wPos.x * wPos.x + wPos.y * wPos.y + wPos.z * wPos.z) > 1.0f;
                g_fly.meshFrom = validBounds ? Vec3f{ b[0], b[1], b[2] } : (wOk ? wPos : p.aim);
                g_fly.meshBoundsOff = { 0, 0, 0 };
                if (g_off.l2w > 0) {
                    Vec3f piv = {};
                    if (ReadVec(pm + g_off.l2w + 48, piv)) {
                        Vec3f bo = { g_fly.meshFrom.x - piv.x, g_fly.meshFrom.y - piv.y, g_fly.meshFrom.z - piv.z };
                        if (bo.x * bo.x + bo.y * bo.y + bo.z * bo.z < 600.0f * 600.0f) g_fly.meshBoundsOff = bo;
                    }
                }
                if (pe && pe != pm) {
                    g_fly.pickupEffect = pe;
                    g_fly.peMoved = true;
                    g_fly.peAbsT0 = ReadU32(pe + g_off.absT);
                    ReadVec(pe + g_off.translation, g_fly.peTrans0);
                    if (g_off.absR >= 0 && g_off.compRot >= 0) {
                        g_fly.peAbsR0 = ReadU32(pe + g_off.absR);
                        Read(pe + g_off.compRot, g_fly.peRot0, sizeof g_fly.peRot0);
                    }
                    g_fly.peCompScale0 = (g_off.compScale >= 0) ? *(float*)(pe + g_off.compScale) : 1.0f;
                    if (!(g_fly.peCompScale0 > 1e-4f && g_fly.peCompScale0 < 1000.0f)) g_fly.peCompScale0 = 1.0f;
                    if (g_off.absS >= 0) g_fly.peAbsS0 = ReadU32(pe + g_off.absS);
                    if (g_off.compScale3D >= 0) ReadVec(pe + g_off.compScale3D, g_fly.peCompScale3D0);
                    else g_fly.peCompScale3D0 = { 1, 1, 1 };
                    if (!(g_fly.peCompScale3D0.x > 1e-4f && g_fly.peCompScale3D0.y > 1e-4f && g_fly.peCompScale3D0.z > 1e-4f))
                        g_fly.peCompScale3D0 = { 1, 1, 1 };
                    Vec3f peWPos = {};
                    if (!ExtractCompWorldTransform(pe, peWPos, g_fly.peWorldRot0, g_fly.peWorldScale0)) {
                        memcpy(g_fly.peWorldRot0, g_fly.peRot0, sizeof g_fly.peWorldRot0);
                        g_fly.peWorldScale0 = { g_fly.peCompScale0 * g_fly.peCompScale3D0.x,
                                                g_fly.peCompScale0 * g_fly.peCompScale3D0.y,
                                                g_fly.peCompScale0 * g_fly.peCompScale3D0.z };
                    }
                    Vec3f pmPiv = { g_fly.meshFrom.x - g_fly.meshBoundsOff.x, g_fly.meshFrom.y - g_fly.meshBoundsOff.y, g_fly.meshFrom.z - g_fly.meshBoundsOff.z };
                    Vec3f peDelta = { peWPos.x - pmPiv.x, peWPos.y - pmPiv.y, peWPos.z - pmPiv.z };
                    if ((peWPos.x * peWPos.x + peWPos.y * peWPos.y + peWPos.z * peWPos.z) > 1.0f &&
                        peDelta.x * peDelta.x + peDelta.y * peDelta.y + peDelta.z * peDelta.z < 120.0f * 120.0f) {
                        g_fly.peOffset = { g_fly.meshBoundsOff.x - peDelta.x, g_fly.meshBoundsOff.y - peDelta.y, g_fly.meshBoundsOff.z - peDelta.z };
                    } else {
                        g_fly.peOffset = g_fly.meshBoundsOff;
                    }
                }
                if (g_off.customPickupEffect >= 0) {
                    uintptr_t cpe = ReadU32(p.actor + g_off.customPickupEffect);
                    if (cpe && IsLiveObject(cpe) && cpe != pm && cpe != g_fly.pickupEffect && tmpNBase < 8)
                        tmpBase[tmpNBase++] = cpe;
                }
                for (int k = 0; k < tmpNBase; k++) g_fly.baseMeshes[g_fly.nBase++] = tmpBase[k];
            } else if (p.factory) {
                Log("pull: factory %08X wholeActor diag: pm=%08X (hid=%d, vb=%d, inC=%d) bm=%08X nc=%d nBase=%d",
                    (unsigned)p.actor, (unsigned)pm, hiddenPm ? 1 : 0, validBounds ? 1 : 0, inComps ? 1 : 0,
                    (unsigned)bm, nc, tmpNBase);
            }
        }
    }
    if (!p.factory) {
        g_fly.rbComp = FindActorRBComp(p.actor);
        g_fly.rbWasDyn = g_fly.rbComp && EngineRBIsDynamic(g_fly.rbComp);
    }
    {
        Mat3 w0M = RotatorToMat(g_fly.worldRot0[0], g_fly.worldRot0[1], g_fly.worldRot0[2]);
        Mat3 w0Inv;
        for (int r = 0; r < 3; r++) for (int cc = 0; cc < 3; cc++) w0Inv.m[r][cc] = w0M.m[cc][r];
        Vec3 locBo = Mul(w0Inv, Vec3{ g_fly.meshBoundsOff.x, g_fly.meshBoundsOff.y, g_fly.meshBoundsOff.z });
        g_fly.meshLocalBoundsOff = { locBo.x, locBo.y, locBo.z };
        Vec3 locPe = Mul(w0Inv, Vec3{ g_fly.peOffset.x, g_fly.peOffset.y, g_fly.peOffset.z });
        g_fly.peLocalOffset = { locPe.x, locPe.y, locPe.z };
        memcpy(g_fly.liveRot, g_fly.worldRot0, sizeof g_fly.liveRot);
        if (!g_fly.pickupMesh) {
            static int s_sfRotOff = -2;
            if (s_sfRotOff == -2) s_sfRotOff = PropOffset("Engine.Actor.Rotation");
            if (s_sfRotOff >= 0) Read(p.actor + s_sfRotOff, g_fly.liveRot, 12);
            Mat3 a0M = RotatorToMat(g_fly.liveRot[0], g_fly.liveRot[1], g_fly.liveRot[2]);
            Mat3 a0Inv;
            for (int r = 0; r < 3; r++) for (int cc = 0; cc < 3; cc++) a0Inv.m[r][cc] = a0M.m[cc][r];
            Vec3 ld = Mul(a0Inv, Vec3{ g_fly.drawn.x, g_fly.drawn.y, g_fly.drawn.z });
            g_fly.localDrawn = { ld.x, ld.y, ld.z };
        } else {
            g_fly.localDrawn = { 0, 0, 0 };
        }
        g_fly.hasLocalGrabRot = false;
    }
    g_target = 0;
    VRBuzz(g_hand < 0 ? 0 : g_hand, 0.6f, 0.08f);
    Log("pull: pulling %08X (%s, %s, %d pedestal meshes anchored) to hand %d", p.actor,
        p.factory ? "factory" : "dropped", g_fly.pickupMesh ? "meshOnly" : "wholeActor", g_fly.nBase, g_hand);
}

static bool IsHoldingPickupProp(int hand)
{
    if (hand < 0 || hand > 1) return false;
    for (const auto& pp : g_pickupProps)
        if (pp.actor && pp.held && pp.hand == hand) return true;
    return false;
}

static void PromoteFlightToPickupProp(const Flight& f, uintptr_t pawn, DWORD now)
{
    int slot = -1;
    for (int i = 0; i < kMaxPickupProps; i++) {
        if (g_pickupProps[i].actor == f.actor) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < kMaxPickupProps; i++) {
            if (!g_pickupProps[i].actor) { slot = i; break; }
        }
    }
    if (slot < 0) {
        // Evict oldest frozen (or oldest active) slot cleanly
        slot = 0;
        for (int i = 1; i < kMaxPickupProps; i++) {
            if (g_pickupProps[i].frozen && !g_pickupProps[slot].frozen) { slot = i; break; }
            if (g_pickupProps[i].stateAt < g_pickupProps[slot].stateAt) slot = i;
        }
        ReleasePickupPropSlot(g_pickupProps[slot], true);
    }
    PickupProp& pp = g_pickupProps[slot];
    pp = {};
    pp.actor = f.actor;
    pp.cls = ObjClass(f.actor);
    pp.name0 = ReadU32(f.actor + 0x04);
    pp.name1 = ReadU32(f.actor + 0x18);
    pp.factory = f.factory;
    pp.home = f.home;
    pp.meshMode = (f.pickupMesh != 0);
    pp.pickupMesh = f.pickupMesh;
    pp.pickupEffect = f.pickupEffect;
    pp.absT0 = f.absT0;
    pp.absR0 = f.absR0;
    pp.absS0 = f.absS0;
    pp.meshTrans0 = f.meshTrans0;
    pp.meshBoundsOff = f.meshBoundsOff;
    pp.meshLocalBoundsOff = f.meshLocalBoundsOff;
    pp.peLocalOffset = f.peLocalOffset;
    pp.localDrawn = f.localDrawn;
    pp.compScale0 = f.compScale0;
    pp.compScale3D0 = f.compScale3D0;
    pp.worldScale0 = f.worldScale0;
    memcpy(pp.meshRot0, f.meshRot0, sizeof pp.meshRot0);
    pp.peAbsT0 = f.peAbsT0;
    pp.peAbsR0 = f.peAbsR0;
    pp.peAbsS0 = f.peAbsS0;
    pp.peTrans0 = f.peTrans0;
    pp.peOffset = f.peOffset;
    pp.peCompScale0 = f.peCompScale0;
    pp.peCompScale3D0 = f.peCompScale3D0;
    pp.peWorldScale0 = f.peWorldScale0;
    memcpy(pp.peRot0, f.peRot0, sizeof pp.peRot0);
    pp.peMoved = f.peMoved;
    pp.nBase = f.nBase;
    for (int i = 0; i < f.nBase && i < 8; i++) pp.baseMeshes[i] = f.baseMeshes[i];
    pp.rbComp = f.rbComp;
    pp.rbWasDyn = f.rbWasDyn;
    pp.requiresInteract = f.requiresInteract;
    pp.drawn = pp.meshMode ? Vec3f{ 0, 0, 0 } : f.drawn;
    // Measure actual mesh half-extents (use ONLY PickupMesh bounds in meshMode so pedestal doesn't inflate radius!)
    if (pp.meshMode && pp.pickupMesh && IsLiveObject(pp.pickupMesh)) {
        float b[7] = {};
        if (Read(pp.pickupMesh + g_off.bounds, b, sizeof b) && isfinite(b[3]) && b[6] > 2.0f && b[6] < 240.0f) {
            pp.halfExt = {
                fminf(fmaxf(fabsf(b[3]), 6.0f), 32.0f),
                fminf(fmaxf(fabsf(b[4]), 6.0f), 32.0f),
                fminf(fmaxf(fabsf(b[5]), 8.0f), 32.0f)
            };
        } else {
            pp.halfExt = { 14.0f, 14.0f, 14.0f };
        }
    } else {
        float r = 16.0f;
        DrawnOffset(f.actor, &r);
        float hz = fminf(fmaxf(r * 0.65f, 8.0f), 32.0f);
        pp.halfExt = { hz, hz, hz };
        uint32_t arr[2] = {};
        if (Read(f.actor + g_off.comps, arr, 8) && arr[0] && arr[1] > 0 && arr[1] <= 64) {
            uint32_t comps[32];
            int nc = std::min((int)arr[1], 32);
            float bestRad = 1e9f;
            if (Read(arr[0], comps, nc * 4)) {
                for (int i = 0; i < nc; i++) {
                    char cn[96];
                    if (!comps[i] || !ClassName(comps[i], cn, sizeof cn) || !strstr(cn, "MeshComponent")) continue;
                    bool ok = false;
                    if (g_off.hidden >= 0 && (ReadU32(comps[i] + g_off.hidden, &ok) & g_off.hiddenMask)) continue;
                    float b[7];
                    if (Read(comps[i] + g_off.bounds, b, sizeof b) && isfinite(b[3]) && b[6] > 2.0f && b[6] < 120.0f && b[6] < bestRad) {
                        bestRad = b[6];
                        pp.halfExt = {
                            fminf(fmaxf(fabsf(b[3]), 6.0f), 32.0f),
                            fminf(fmaxf(fabsf(b[4]), 6.0f), 32.0f),
                            fminf(fmaxf(fabsf(b[5]), 8.0f), 32.0f)
                        };
                    }
                }
            }
        }
    }
    const float wsP = fmaxf(CameraWorldScale(), 80.0f);
    const float grabPush = fminf(fminf(pp.halfExt.x, pp.halfExt.y) * 0.45f, 0.030f * wsP);
    pp.localGrabOff = { grabPush, 0.0f, 0.0f };
    pp.hasLocalGrab = true;
    pp.hasLocalGrabRot = false;
    pp.hand = (f.hand == 0 || f.hand == 1) ? f.hand : 0;
    pp.held = VRAnyGripHeld(pp.hand);
    pp.frozen = false;
    pp.grounded = false;
    pp.stationarySec = 0.0f;
    Vec3f palm = {};
    if (!PalmTarget(pawn, pp.hand, palm, pp.meshMode)) ActorLocation(f.actor, palm);
    pp.pos = palm;
    pp.vel = { 0.0f, 0.0f, -40.0f };
    pp.angVel = { 1.4f, 2.2f, 1.0f };
    if (pp.meshMode) {
        memcpy(pp.rot, f.hasLocalGrabRot ? f.liveRot : f.worldRot0, sizeof pp.rot);
        WritePickupPairPos(pp.pickupMesh, pp.pickupEffect, pp.peMoved, pp.pos, pp.meshLocalBoundsOff, pp.peLocalOffset, pp.rot, pp.worldScale0, pp.peWorldScale0);
        RefreshDetachedMeshTransform(pp.actor, pp.home);
    } else {
        if (f.hasLocalGrabRot) {
            memcpy(pp.rot, f.liveRot, sizeof pp.rot);
        } else {
            static int s_rotOff = -2;
            if (s_rotOff == -2) s_rotOff = PropOffset("Engine.Actor.Rotation");
            if (s_rotOff >= 0) Read(f.actor + s_rotOff, pp.rot, 12);
        }
        MoveActor(pp.actor, pp.pos, true);
    }
    if (f.hasLocalGrabRot) {
        pp.localGrabRot = f.localGrabRot;
        pp.hasLocalGrabRot = true;
    } else if (pp.held) {
        Vec3f hpW = {};
        Mat3 hRotW = {};
        if (HandWorldMat(pawn, pp.hand, hpW, hRotW)) {
            Mat3 hInvW;
            for (int r = 0; r < 3; r++) for (int cc = 0; cc < 3; cc++) hInvW.m[r][cc] = hRotW.m[cc][r];
            Mat3 pRotM = RotatorToMat(pp.rot[0], pp.rot[1], pp.rot[2]);
            pp.localGrabRot = Mul(hInvW, pRotM);
            pp.hasLocalGrabRot = true;
        }
    }
    for (int gi = 0; gi < g_count; gi++) {
        if (g_list[gi].actor == pp.actor) {
            g_list[gi].aim = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z };
            break;
        }
    }
    pp.stateAt = now;
    pp.retryAt = now;
    Log("pull: full HP/ammo -> pickup %08X became physical prop (%s, %s in hand %d, ext %.0f %.0f %.0f)",
        (unsigned)pp.actor, pp.meshMode ? "meshOnly" : "wholeActor", pp.held ? "held" : "dropping", pp.hand,
        pp.halfExt.x, pp.halfExt.y, pp.halfExt.z);
}

static void UpdatePickupProps(uintptr_t pawn, float dt, DWORD now)
{
    static int s_rotOff = -2;
    if (s_rotOff == -2) s_rotOff = PropOffset("Engine.Actor.Rotation");
    static bool s_prevGrip[2] = {};
    bool gripNow[2] = { VRAnyGripHeld(0), VRAnyGripHeld(1) };
    bool gripEdge[2] = { gripNow[0] && !s_prevGrip[0], gripNow[1] && !s_prevGrip[1] };
    s_prevGrip[0] = gripNow[0];
    s_prevGrip[1] = gripNow[1];
    const float ws = CameraWorldScale();

    // Direct close-range hand grab on dropped pickups AND hand-to-hand transfer (Left <-> Right)!
    for (int h = 0; h < 2; ++h) {
        if (!gripEdge[h] || PullHoldingProp(h)) continue;
        if (h == 1 && !VRRightEmpty()) continue;
        Vec3f hpV = {};
        Mat3 hRot = {};
        if (!HandWorldMat(pawn, h, hpV, hRot)) continue;
        int best = -1;
        float bestD = 0.11f * ws;
        Vec3f bestSurf = {};
        auto clampToBox = [](const Vec3f& pt, const Vec3f& orig, const Vec3f& ext, Vec3f* out) -> float {
            float cx = fminf(fmaxf(pt.x, orig.x - ext.x), orig.x + ext.x);
            float cy = fminf(fmaxf(pt.y, orig.y - ext.y), orig.y + ext.y);
            float cz = fminf(fmaxf(pt.z, orig.z - ext.z), orig.z + ext.z);
            if (out) *out = { cx, cy, cz };
            float dx = pt.x - cx, dy = pt.y - cy, dz = pt.z - cz;
            return sqrtf(dx * dx + dy * dy + dz * dz);
        };
        for (int i = 0; i < kMaxPickupProps; ++i) {
            const PickupProp& pp = g_pickupProps[i];
            if (!pp.actor || (pp.held && pp.hand == h) || !Alive(pp.actor) || (pp.factory && FactoryEmpty(pp.actor))) continue;
            Vec3f c = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z };
            Vec3f sp = c;
            float d = clampToBox(hpV, c, pp.halfExt, &sp);
            if (d < bestD) { bestD = d; best = i; bestSurf = sp; }
        }
        if (best >= 0) {
            PickupProp& pp = g_pickupProps[best];
            bool wasTransfer = pp.held && pp.hand != h;
            int oldHand = pp.hand;
            pp.held = true;
            pp.frozen = false;
            pp.grounded = false;
            pp.stationarySec = 0.0f;
            pp.hand = h;
            pp.prevValid = false;
            pp.holdVel = {};
            pp.stateAt = now;
            pp.retryAt = 0;
            Vec3f c = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z };
            Vec3f toCenter = { c.x - bestSurf.x, c.y - bestSurf.y, c.z - bestSurf.z };
            float tcLen = sqrtf(toCenter.x * toCenter.x + toCenter.y * toCenter.y + toCenter.z * toCenter.z);
            Vec3 hfw = hRot.col(0);
            const float palmPad = 0.0f;
            Vec3f offW = {};
            if (tcLen < 2.0f) {
                const float edgePush = fminf(fmaxf(fmaxf(pp.halfExt.x, pp.halfExt.y) * 0.45f, 0.02f * ws), 0.035f * ws);
                offW = { hfw.x * (palmPad + edgePush), hfw.y * (palmPad + edgePush), hfw.z * (palmPad + edgePush) };
            } else {
                offW = { hfw.x * palmPad + toCenter.x, hfw.y * palmPad + toCenter.y, hfw.z * palmPad + toCenter.z };
                float ol = sqrtf(offW.x * offW.x + offW.y * offW.y + offW.z * offW.z);
                float maxO = fminf(fmaxf(pp.halfExt.x, fmaxf(pp.halfExt.y, pp.halfExt.z)) * 0.65f, 0.08f * ws);
                if (ol > maxO && ol > 1e-3f) { float s = maxO / ol; offW = { offW.x * s, offW.y * s, offW.z * s }; }
            }
            Mat3 hInv;
            for (int r = 0; r < 3; r++) for (int cc = 0; cc < 3; cc++) hInv.m[r][cc] = hRot.m[cc][r];
            Vec3 locOff = Mul(hInv, Vec3{ offW.x, offW.y, offW.z });
            pp.localGrabOff = { locOff.x, locOff.y, locOff.z };
            pp.hasLocalGrab = true;
            Mat3 pRotM = RotatorToMat(pp.rot[0], pp.rot[1], pp.rot[2]);
            pp.localGrabRot = Mul(hInv, pRotM);
            pp.hasLocalGrabRot = true;
            VRBuzz(h, 0.34f, 0.035f);
            if (wasTransfer) VRBuzz(oldHand, 0.20f, 0.025f);
            Log("pull: %s physical pickup %08X to hand %d (edge off %.1f %.1f %.1f)",
                wasTransfer ? "transferred" : "picked up", (unsigned)pp.actor, h, locOff.x, locOff.y, locOff.z);
        }
    }

    auto syncPropRB = [](const PickupProp& pp) {
        if (!pp.meshMode && pp.rbWasDyn && pp.rbComp && IsLiveObject(pp.rbComp) && EngineRBIsDynamic(pp.rbComp)) {
            EngineRBWake(pp.rbComp);
            Vec3f rbP = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z };
            EngineRBSetPosition(pp.rbComp, &rbP.x);
            if (pp.hasLocalGrabRot) {
                Mat3 m = RotatorToMat(pp.rot[0], pp.rot[1], pp.rot[2]);
                float tr = m.m[0][0] + m.m[1][1] + m.m[2][2];
                float qWant[4] = { 0, 0, 0, 1 };
                if (tr > 0.0f) {
                    float s = sqrtf(tr + 1.0f) * 2.0f;
                    qWant[3] = 0.25f * s;
                    qWant[0] = (m.m[2][1] - m.m[1][2]) / s;
                    qWant[1] = (m.m[0][2] - m.m[2][0]) / s;
                    qWant[2] = (m.m[1][0] - m.m[0][1]) / s;
                } else if (m.m[0][0] > m.m[1][1] && m.m[0][0] > m.m[2][2]) {
                    float s = sqrtf(1.0f + m.m[0][0] - m.m[1][1] - m.m[2][2]) * 2.0f;
                    qWant[3] = (m.m[2][1] - m.m[1][2]) / s;
                    qWant[0] = 0.25f * s;
                    qWant[1] = (m.m[0][1] + m.m[1][0]) / s;
                    qWant[2] = (m.m[0][2] + m.m[2][0]) / s;
                } else if (m.m[1][1] > m.m[2][2]) {
                    float s = sqrtf(1.0f + m.m[1][1] - m.m[0][0] - m.m[2][2]) * 2.0f;
                    qWant[3] = (m.m[0][2] - m.m[2][0]) / s;
                    qWant[0] = (m.m[0][1] + m.m[1][0]) / s;
                    qWant[1] = 0.25f * s;
                    qWant[2] = (m.m[1][2] + m.m[2][1]) / s;
                } else {
                    float s = sqrtf(1.0f + m.m[2][2] - m.m[0][0] - m.m[1][1]) * 2.0f;
                    qWant[3] = (m.m[1][0] - m.m[0][1]) / s;
                    qWant[0] = (m.m[0][2] + m.m[2][0]) / s;
                    qWant[1] = (m.m[1][2] + m.m[2][1]) / s;
                    qWant[2] = 0.25f * s;
                }
                EngineRBSetRotation(pp.rbComp, qWant);
            }
            float zv[3] = { 0, 0, 0 };
            EngineRBSetLinearVelocity(pp.rbComp, zv);
            EngineRBSetAngularVelocity(pp.rbComp, zv);
        }
    };

    auto touchPropFactory = [&](PickupProp& pp, const Vec3f& to) {
        for (int i = 0; i < pp.nBase; i++) SetCompHiddenReattach(pp.baseMeshes[i], true);
        SetCompHiddenReattach(pp.pickupEffect, true);
        MoveActor(pp.actor, to, true);
        MoveActor(pawn, to, false);
        Vec3f pawnAfter;
        if (ActorLocation(pawn, pawnAfter)) {
            float dx = pawnAfter.x - to.x, dy = pawnAfter.y - to.y, dz = pawnAfter.z - to.z;
            if (dx * dx + dy * dy + dz * dz > 4.0f) MoveActor(pawn, to, true);
        }
        MoveActor(pp.actor, pp.home, true);
        SetCompHiddenReattach(pp.pickupEffect, false);
        for (int i = 0; i < pp.nBase; i++) SetCompHiddenReattach(pp.baseMeshes[i], false);
    };

    for (int pi = 0; pi < kMaxPickupProps; ++pi) {
        PickupProp& pp = g_pickupProps[pi];
        if (!pp.actor) continue;
        if (!PickupPropValid(pp) || (pp.factory && FactoryEmpty(pp.actor))) {
            if (pp.factory && PickupPropValid(pp) && FactoryEmpty(pp.actor))
                Log("pull: physical pickup %08X consumed -> returning empty factory home", (unsigned)pp.actor);
            ReleasePickupPropSlot(pp, true);
            continue;
        }
        // Check walk-into touch on settled/free meshMode props every 200 ms (since factory stays anchored at home!)
        if (!pp.held && pp.meshMode && !pp.requiresInteract && (now - pp.retryAt >= 200)) {
            pp.retryAt = now;
            Vec3f pawnLoc = {};
            if (ActorLocation(pawn, pawnLoc)) {
                float dx = pp.pos.x - pawnLoc.x, dy = pp.pos.y - pawnLoc.y, dz = pp.pos.z - pawnLoc.z;
                if (dx * dx + dy * dy < (0.70f * ws) * (0.70f * ws) && fabsf(dz) < 0.95f * ws) {
                    touchPropFactory(pp, pawnLoc);
                    if (!PickupPropValid(pp) || FactoryEmpty(pp.actor)) {
                        ReleasePickupPropSlot(pp, true);
                        continue;
                    }
                    WritePickupPairPos(pp.pickupMesh, pp.pickupEffect, pp.peMoved, pp.pos, pp.meshLocalBoundsOff, pp.peLocalOffset, pp.rot, pp.worldScale0, pp.peWorldScale0);
                    RefreshDetachedMeshTransform(pp.actor, pp.home);
                }
            }
        }
        if (pp.frozen) continue;   // Settled on floor >= 1.75 s: ZERO heavy per-frame simulation!

        const float propR = fminf(fmaxf(pp.halfExt.z, 10.0f), fminf(42.0f, 0.22f * ws));
        if (pp.held) {
            if (!VRAnyGripHeld(pp.hand)) {
                pp.held = false;
                pp.grounded = false;
                pp.stationarySec = 0.0f;
                // Sweep from hand outward to pp.pos before releasing so flight never begins inside a floor/wall!
                float rhp[3], rhf[3], rhr[3];
                if (HandWorld(pawn, pp.hand, rhp, rhf, rhr)) {
                    float hb[3] = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z };
                    float shP[3] = {}, shN[3] = {}, shT = 1.0f;
                    uintptr_t shA = 0;
                    if (WorldProjectileSweep(pawn, rhp, hb, propR, shP, shN, &shT, &shA) && shA != pp.actor && shA != pawn) {
                        float nl = sqrtf(shN[0] * shN[0] + shN[1] * shN[1] + shN[2] * shN[2]);
                        if (nl > 0.1f) { shN[0] /= nl; shN[1] /= nl; shN[2] /= nl; }
                        else { shN[0] = 0; shN[1] = 0; shN[2] = 1; }
                        pp.pos = { shP[0] + shN[0] * 1.5f - pp.drawn.x,
                                   shP[1] + shN[1] * 1.5f - pp.drawn.y,
                                   shP[2] + shN[2] * 1.5f - pp.drawn.z };
                        if (pp.meshMode) {
                            WritePickupPairPos(pp.pickupMesh, pp.pickupEffect, pp.peMoved, pp.pos, pp.meshLocalBoundsOff, pp.peLocalOffset, pp.rot, pp.worldScale0, pp.peWorldScale0);
                            RefreshDetachedMeshTransform(pp.actor, pp.home);
                        } else {
                            MoveActor(pp.actor, pp.pos, true);
                        }
                    }
                }
                // Unified throw physics (QPC pre-release velocity + wrist whip + character calibration)
                float linA[3] = {}, angA[3] = {};
                PullComputeThrowVel(pp.hand, 0.0f, 0.0f, 0.0f, linA, angA, PickupFlightGravity(ws));
                Vec3f linV = { linA[0], linA[1], linA[2] };
                Vec3f angV = { angA[0], angA[1], angA[2] };
                const bool isBrutP = BodyIsBruticus();
                const bool isGrimP = BodyIsGrimlock();
                const float maxSp = isBrutP ? 5200.0f : isGrimP ? 3400.0f : 2600.0f;
                pp.vel = linV;
                float sp = sqrtf(pp.vel.x * pp.vel.x + pp.vel.y * pp.vel.y + pp.vel.z * pp.vel.z);
                if (sp > maxSp && sp > 1.0f) { float s = maxSp / sp; pp.vel = { pp.vel.x * s, pp.vel.y * s, pp.vel.z * s }; sp = maxSp; }
                float aSpd = sqrtf(angV.x * angV.x + angV.y * angV.y + angV.z * angV.z);
                if (aSpd > 5.0f) { float s = 5.0f / aSpd; angV = { angV.x * s, angV.y * s, angV.z * s }; }
                else if (sp > 1.2f * ws && aSpd < 0.8f) { angV.x += 0.9f; angV.y += 1.4f; angV.z += 0.6f; }
                pp.angVel = angV;
                pp.bounces = 0;
                pp.stateAt = now;
                VRBuzz(pp.hand, 0.28f, 0.035f);
                Log("pull: threw physical pickup %08X (vel %.0f %.0f %.0f, |v|=%.0f)",
                    (unsigned)pp.actor, pp.vel.x, pp.vel.y, pp.vel.z, sp);
                PublishPropState(pp.actor, kVrPropThrown, pp.home, pp.pos, pp.vel, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
                continue;
            }
            Vec3f hpV = {};
            Mat3 hRot = {};
            if (HandWorldMat(pawn, pp.hand, hpV, hRot)) {
                if (pp.hasLocalGrabRot) {
                    Mat3 curRotM = Mul(hRot, pp.localGrabRot);
                    MatToRotator(curRotM, pp.rot[0], pp.rot[1], pp.rot[2]);
                    if (!pp.meshMode) {
                        Vec3 rd = Mul(curRotM, Vec3{ pp.localDrawn.x, pp.localDrawn.y, pp.localDrawn.z });
                        pp.drawn = { rd.x, rd.y, rd.z };
                    }
                }
                const float fwdOff = 0.042f * fmaxf(ws, 80.0f);
                Vec3 offW = pp.hasLocalGrab
                    ? Mul(hRot, Vec3{ pp.localGrabOff.x, pp.localGrabOff.y, pp.localGrabOff.z })
                    : Mul(hRot, Vec3{ fwdOff, 0.0f, 0.0f });
                Vec3f palm = { hpV.x + offW.x - pp.drawn.x, hpV.y + offW.y - pp.drawn.y, hpV.z + offW.z - pp.drawn.z };
                float trTop[3] = { palm.x + pp.drawn.x, palm.y + pp.drawn.y, hpV.z + 0.25f * ws };
                float trBot[3] = { palm.x + pp.drawn.x, palm.y + pp.drawn.y, hpV.z - 1.50f * ws };
                float hitF[3] = {};
                if (WorldLineHit(pawn, trTop, trBot, hitF, nullptr, 0x2286u)) {
                    float minZ = hitF[2] + propR + 2.0f - pp.drawn.z;
                    if (palm.z < minZ) palm.z = minZ;
                }
                if (pp.prevValid && dt > 0.001f) {
                    Vec3f inst = { (palm.x - pp.prevHand.x) / dt, (palm.y - pp.prevHand.y) / dt, (palm.z - pp.prevHand.z) / dt };
                    float a = fminf(dt / 0.040f, 1.0f);
                    pp.holdVel.x += (inst.x - pp.holdVel.x) * a;
                    pp.holdVel.y += (inst.y - pp.holdVel.y) * a;
                    pp.holdVel.z += (inst.z - pp.holdVel.z) * a;
                }
                pp.prevHand = palm;
                pp.prevValid = true;
                pp.pos = palm;
                if (pp.meshMode) {
                    WritePickupPairPos(pp.pickupMesh, pp.pickupEffect, pp.peMoved, pp.pos, pp.meshLocalBoundsOff, pp.peLocalOffset, pp.rot, pp.worldScale0, pp.peWorldScale0);
                    RefreshDetachedMeshTransform(pp.actor, pp.home);
                } else {
                    static int s_heldRotOff = -2;
                    if (s_heldRotOff == -2) s_heldRotOff = PropOffset("Engine.Actor.Rotation");
                    if (s_heldRotOff >= 0) memcpy((void*)(pp.actor + s_heldRotOff), pp.rot, 12);
                    syncPropRB(pp);
                    MoveActor(pp.actor, pp.pos, true);
                    MarkActorMeshesDirty(pp.actor);
                }
                PublishPropState(pp.actor, kVrPropHeld, pp.home, pp.pos, {}, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, false);
                // Re-try consume every 280 ms while holding in case player fired or took damage
                if (!pp.requiresInteract && (now - pp.retryAt >= 280)) {
                    pp.retryAt = now;
                    Vec3f pawnLoc = {};
                    if (ActorLocation(pawn, pawnLoc)) {
                        if (pp.meshMode) touchPropFactory(pp, pawnLoc);
                        else { MoveActor(pp.actor, pawnLoc, true); MoveActor(pawn, pawnLoc, false); MoveActor(pawn, pawnLoc, true); }
                        if (PickupPropValid(pp) && (!pp.factory || !FactoryEmpty(pp.actor))) {
                            if (pp.meshMode) {
                                WritePickupPairPos(pp.pickupMesh, pp.pickupEffect, pp.peMoved, pp.pos, pp.meshLocalBoundsOff, pp.peLocalOffset, pp.rot, pp.worldScale0, pp.peWorldScale0);
                                RefreshDetachedMeshTransform(pp.actor, pp.home);
                            } else {
                                MoveActor(pp.actor, pp.pos, true);
                            }
                        }
                    }
                }
            }
            continue;
        }

        // Physical free flight: true world-space gravity + multi-iteration slide+bounce + 1.75s grounded stationary freeze
        if (dt <= 0.0005f) continue;
        const bool isBrutP = BodyIsBruticus();
        const float pickGrav = PickupFlightGravity(ws);
        if (!pp.grounded || pp.vel.z > 5.0f) pp.vel.z -= pickGrav * dt;

        float rem = 1.0f;
        bool stepHitFloor = false;
        for (int iter = 0; iter < 3 && rem > 1e-4f; ++iter) {
            float subDt = dt * rem;
            Vec3f prev = pp.pos;
            Vec3f next = { prev.x + pp.vel.x * subDt, prev.y + pp.vel.y * subDt, prev.z + pp.vel.z * subDt };
            float pa[3] = { prev.x + pp.drawn.x, prev.y + pp.drawn.y, prev.z + pp.drawn.z };
            float pb[3] = { next.x + pp.drawn.x, next.y + pp.drawn.y, next.z + pp.drawn.z };
            float hitP[3] = {}, hitN[3] = {}, hitT = 1.0f;
            uintptr_t hitA = 0;
            bool gotHit = WorldProjectileSweep(pawn, pa, pb, propR, hitP, hitN, &hitT, &hitA) && hitA != pp.actor && hitA != pawn;

            // Check collisions against dynamic nearby actors (pawns, destructibles, props) & other dropped pickups
            float pbC[3] = { pb[0], pb[1], pb[2] };
            float minDynT = gotHit ? hitT : 1.01f;
            PickupCheckBrutNear(pp.actor, pawn, pbC, propR, minDynT, gotHit, hitT, hitA, hitN, hitP);
            for (int oi = 0; oi < kMaxPickupProps; ++oi) {
                if (oi == pi || !g_pickupProps[oi].actor || g_pickupProps[oi].held) continue;
                const auto& op = g_pickupProps[oi];
                Vec3f oc = { op.pos.x + op.drawn.x, op.pos.y + op.drawn.y, op.pos.z + op.drawn.z };
                float sumR = propR + fminf(fmaxf(op.halfExt.z, 10.0f), 42.0f);
                Vec3f mid = { pbC[0] - oc.x, pbC[1] - oc.y, pbC[2] - oc.z };
                float d2 = mid.x * mid.x + mid.y * mid.y + mid.z * mid.z;
                if (d2 < sumR * sumR && d2 > 1e-3f) {
                    float d = sqrtf(d2);
                    float nt = fminf(fmaxf((d > 1e-3f) ? 0.5f : 0.0f, 0.0f), minDynT);
                    if (nt < minDynT) {
                        minDynT = nt; gotHit = true; hitT = nt; hitA = op.actor;
                        hitN[0] = mid.x / d; hitN[1] = mid.y / d; hitN[2] = mid.z / d;
                        hitP[0] = oc.x + hitN[0] * sumR; hitP[1] = oc.y + hitN[1] * sumR; hitP[2] = oc.z + hitN[2] * sumR;
                    }
                }
            }
            if (!gotHit) {
                pp.pos = next;
                break;
            }
            float preSpd = sqrtf(pp.vel.x * pp.vel.x + pp.vel.y * pp.vel.y + pp.vel.z * pp.vel.z);
            float nl = sqrtf(hitN[0] * hitN[0] + hitN[1] * hitN[1] + hitN[2] * hitN[2]);
            if (nl < 0.1f) { hitN[0] = 0; hitN[1] = 0; hitN[2] = 1; nl = 1.0f; }
            hitN[0] /= nl; hitN[1] /= nl; hitN[2] /= nl;
            float cx = pa[0] + (pb[0] - pa[0]) * hitT + hitN[0] * 0.5f;
            float cy = pa[1] + (pb[1] - pa[1]) * hitT + hitN[1] * 0.5f;
            float cz = pa[2] + (pb[2] - pa[2]) * hitT + hitN[2] * 0.5f;
            pp.pos = { cx - pp.drawn.x, cy - pp.drawn.y, cz - pp.drawn.z };

            if (pp.bounces == 0 && preSpd > 450.0f && hitA) {
                int hk = BrutKindOf(hitA);
                if (hk == kBrutDestruct || (hk == kBrutEnemy && !PawnIsDead(hitA))) {
                    Vec3f impDir = { pp.vel.x / preSpd, pp.vel.y / preSpd, pp.vel.z / preSpd };
                    float impDmg = isBrutP ? 2500.0f
                                 : (hk == kBrutDestruct) ? fminf(fmaxf(preSpd * 0.35f, 200.0f), 550.0f)
                                 : BodyIsGrimlock() ? fminf(fmaxf(preSpd * 0.13f, 110.0f), 420.0f)   // same as his chunk throws
                                 : 110.0f;
                    BruticusApplySmash(pawn, hitA, hitP, isBrutP ? 1.25f * ws : 0.45f * ws, impDmg, 45000.0f, &impDir,
                                       isBrutP ? 1100.0f : 380.0f, isBrutP);
                }
            }
            if (hitN[2] > 0.65f) stepHitFloor = true;
            float vn = pp.vel.x * hitN[0] + pp.vel.y * hitN[1] + pp.vel.z * hitN[2];
            if (vn < 0.0f) {
                Vec3f vt = { pp.vel.x - vn * hitN[0], pp.vel.y - vn * hitN[1], pp.vel.z - vn * hitN[2] };
                // Low-speed inelastic floor cutoff eliminates endless micro-bouncing on landing!
                const float e = (hitN[2] > 0.65f && -vn < fmaxf(1.2f * ws, 160.0f)) ? 0.0f : 0.28f;
                const float fric = (e == 0.0f) ? fmaxf(0.0f, 1.0f - 6.0f * subDt) : 0.72f;
                pp.vel = {
                    vt.x * fric - vn * e * hitN[0],
                    vt.y * fric - vn * e * hitN[1],
                    vt.z * fric - vn * e * hitN[2]
                };
                float angDamp = (e == 0.0f) ? 0.25f : 0.60f;
                pp.angVel = { pp.angVel.x * angDamp, pp.angVel.y * angDamp, pp.angVel.z * angDamp };
            }
            pp.bounces++;
            rem *= (1.0f - hitT);
        }

        // Explicit 5 uu downward floor probe for grounded detection & surface friction
        {
            float fa[3] = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z };
            float fb[3] = { fa[0], fa[1], fa[2] - 5.0f };
            float fp[3] = {}, fn[3] = {}, ft = 1.0f;
            uintptr_t fA = 0;
            bool probeHit = WorldProjectileSweep(pawn, fa, fb, propR, fp, fn, &ft, &fA) && fA != pp.actor && fA != pawn && fn[2] > 0.65f;
            pp.grounded = stepHitFloor || probeHit;
            if (pp.grounded && pp.vel.z <= 0.0f && pp.vel.z > -fmaxf(1.2f * ws, 160.0f)) {
                pp.vel.z = 0.0f;
                float slideDamp = fmaxf(0.0f, 1.0f - 6.5f * dt);
                pp.vel.x *= slideDamp;
                pp.vel.y *= slideDamp;
                pp.angVel = { pp.angVel.x * 0.2f, pp.angVel.y * 0.2f, pp.angVel.z * 0.2f };
            }
        }

        // Rescue pickups that fell underground out of reach below the player
        {
            Vec3f pawnLocR = {};
            if (ActorLocation(pawn, pawnLocR) && (pp.pos.z + pp.drawn.z) < (pawnLocR.z - 3.5f * ws)) {
                if (pp.factory) {
                    ReleasePickupPropSlot(pp, true);
                    continue;
                }
                pp.pos = { pawnLocR.x - pp.drawn.x, pawnLocR.y - pp.drawn.y, pawnLocR.z + fmaxf(pp.halfExt.z, propR) + 4.0f - pp.drawn.z };
                pp.vel = {};
                pp.angVel = {};
                pp.grounded = true;
                pp.uprighting = false;
            }
        }

        float linSpd = sqrtf(pp.vel.x * pp.vel.x + pp.vel.y * pp.vel.y + pp.vel.z * pp.vel.z);
        float angSpd = sqrtf(pp.angVel.x * pp.angVel.x + pp.angVel.y * pp.angVel.y + pp.angVel.z * pp.angVel.z);

        // Auto-upright settled pickups (like vanilla Transformers pickups): smoothly rotate pitch/roll -> 0
        // (preserving yaw) and lift Z cleanly above floorZ so health-pack platforms never clip half-underground.
        if (pp.grounded && linSpd < 18.0f && angSpd < 0.35f) {
            if (pp.stationarySec >= 0.35f && !pp.uprighting) {
                pp.uprightPitch0 = (int)(int16_t)(pp.rot[0] & 0xFFFF);
                pp.uprightRoll0  = (int)(int16_t)(pp.rot[2] & 0xFFFF);
                pp.uprightStartZ = pp.pos.z;
                pp.uprightTargetZ = pp.pos.z;
                Vec3f pawnLocU = {};
                bool havePawnU = ActorLocation(pawn, pawnLocU);
                float topZ = pp.pos.z + pp.drawn.z + fmaxf(pp.halfExt.z, 32.0f);
                float botZ = pp.pos.z + pp.drawn.z - 220.0f;
                if (havePawnU) {
                    topZ = fmaxf(topZ, pawnLocU.z + 40.0f);
                    botZ = fminf(pp.pos.z + pp.drawn.z, pawnLocU.z) - 220.0f;
                }
                float fTop[3] = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, topZ };
                float fBot[3] = { fTop[0], fTop[1], botZ };
                float fHit[3] = {};
                if (WorldLineHit(pawn, fTop, fBot, fHit, nullptr, 0x2286u)) {
                    float needHalfZ = fmaxf(pp.halfExt.z, propR);
                    pp.uprightTargetZ = fHit[2] + needHalfZ + 4.0f - pp.drawn.z;
                }
                pp.uprightT = 0.0f;
                pp.uprighting = true;
            }
            if (pp.uprighting && pp.uprightT < 1.0f) {
                pp.uprightT = fminf(pp.uprightT + dt / 0.75f, 1.0f);
                float u = pp.uprightT;
                float e = u * u * (3.0f - 2.0f * u);
                pp.rot[0] = (u >= 1.0f) ? 0 : (((int)lroundf((float)pp.uprightPitch0 * (1.0f - e))) & 0xFFFF);
                pp.rot[2] = (u >= 1.0f) ? 0 : (((int)lroundf((float)pp.uprightRoll0  * (1.0f - e))) & 0xFFFF);
                if (!pp.meshMode) {
                    Vec3 rd = Mul(RotatorToMat(pp.rot[0], pp.rot[1], pp.rot[2]), Vec3{ pp.localDrawn.x, pp.localDrawn.y, pp.localDrawn.z });
                    pp.drawn = { rd.x, rd.y, rd.z };
                }
                pp.pos.z  = pp.uprightStartZ + (pp.uprightTargetZ - pp.uprightStartZ) * e;
                pp.vel = {};
                pp.angVel = {};
            }
        } else {
            pp.uprighting = false;
            pp.uprightT = 0.0f;
            if (pp.vel.x * pp.vel.x + pp.vel.y * pp.vel.y + pp.vel.z * pp.vel.z > 1.0f) {
                float radToUU = 65536.0f / 6.2831853f;
                pp.rot[0] = (pp.rot[0] + (int)(pp.angVel.y * dt * radToUU)) & 0xFFFF;
                pp.rot[1] = (pp.rot[1] + (int)(pp.angVel.z * dt * radToUU)) & 0xFFFF;
                pp.rot[2] = (pp.rot[2] + (int)(pp.angVel.x * dt * radToUU)) & 0xFFFF;
                if (!pp.meshMode) {
                    Vec3 rd = Mul(RotatorToMat(pp.rot[0], pp.rot[1], pp.rot[2]), Vec3{ pp.localDrawn.x, pp.localDrawn.y, pp.localDrawn.z });
                    pp.drawn = { rd.x, rd.y, rd.z };
                }
            }
        }
        if (pp.meshMode) {
            WritePickupPairPos(pp.pickupMesh, pp.pickupEffect, pp.peMoved, pp.pos, pp.meshLocalBoundsOff, pp.peLocalOffset, pp.rot, pp.worldScale0, pp.peWorldScale0);
            RefreshDetachedMeshTransform(pp.actor, pp.home);
        } else {
            if (s_rotOff >= 0) memcpy((void*)(pp.actor + s_rotOff), pp.rot, 12);
            syncPropRB(pp);
            MoveActor(pp.actor, pp.pos, true);
            MarkActorMeshesDirty(pp.actor);
        }
        for (int gi = 0; gi < g_count; gi++) {
            if (g_list[gi].actor == pp.actor) {
                g_list[gi].aim = { pp.pos.x + pp.drawn.x, pp.pos.y + pp.drawn.y, pp.pos.z + pp.drawn.z };
                break;
            }
        }

        // Freeze ONLY after resting grounded, stationary >= 1.75 s, and uprighting completed (zero midair freezes!)
        if (pp.grounded && linSpd < 18.0f && angSpd < 0.35f) {
            pp.stationarySec += dt;
            if (pp.stationarySec >= 1.75f && (!pp.uprighting || pp.uprightT >= 1.0f)) {
                pp.frozen = true;
                pp.vel = {};
                pp.angVel = {};
                Log("pull: physical pickup %08X grounded & upright 1.75s -> settled at %.0f %.0f %.0f",
                    (unsigned)pp.actor, pp.pos.x, pp.pos.y, pp.pos.z);
                PublishPropState(pp.actor, kVrPropSettled, pp.home, pp.pos, {}, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
            } else {
                PublishPropState(pp.actor, kVrPropThrown, pp.home, pp.pos, pp.vel, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, false);
            }
        } else {
            pp.stationarySec = 0.0f;
            if (!pp.grounded && now - pp.stateAt >= 12000) {
                pp.frozen = true;
                pp.vel = {};
                pp.angVel = {};
                Log("pull: physical pickup %08X airborne timeout (12s) -> settled at %.0f %.0f %.0f",
                    (unsigned)pp.actor, pp.pos.x, pp.pos.y, pp.pos.z);
                PublishPropState(pp.actor, kVrPropSettled, pp.home, pp.pos, {}, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
            } else {
                PublishPropState(pp.actor, kVrPropThrown, pp.home, pp.pos, pp.vel, pp.rot,
                                 (pp.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, false);
            }
        }
    }
}

void Fly(uintptr_t pawn, float dt, DWORD now)
{
    if (!g_fly.actor) return;
    static int s_pawnWepOff = -2;
    if (s_pawnWepOff == -2) s_pawnWepOff = PropOffset("Engine.Pawn.weapon");
    auto readPawnWeapon = [&](uintptr_t pw) -> uintptr_t {
        return (pw && s_pawnWepOff > 0) ? ReadU32(pw + s_pawnWepOff) : 0;
    };
    // the actor may be gone (a dropped item picked up and destroyed)
    if (!Alive(g_fly.actor)) {
        g_fly.actor = 0;
        g_fly.meshDetached = false;
        g_interactStartAt = 0;
        g_interactUntil = 0;
        g_interactGapStart = 0;
        g_interactGapEnd = 0;
        return;
    }
    Vec3f to;
    if (!ActorLocation(pawn, to)) return;
    const bool meshMode = g_fly.pickupMesh != 0;
    if (!g_fly.landed) {
        Vec3f aim = to;
        PalmTarget(pawn, g_fly.hand, aim, meshMode);
        const Vec3f& startP = meshMode ? g_fly.meshFrom : g_fly.from;
        float dist = sqrtf((aim.x - startP.x) * (aim.x - startP.x) + (aim.y - startP.y) * (aim.y - startP.y) +
                           (aim.z - startP.z) * (aim.z - startP.z));
        const float ws = fmaxf(CameraWorldScale(), 80.0f);
        if (g_fly.t == 0.0f) {
            g_fly.duration = (dist < 0.55f * ws) ? 0.08f : fmaxf(0.24f, 0.20f + fminf(dist / 3600.0f, 0.34f));
        }
        g_fly.t = fminf(g_fly.t + dt / g_fly.duration, 1.0f);
        float t = g_fly.t, s = t * t * t * (t * (t * 6 - 15) + 10);
        float arc = t < 0.7f ? sinf(t / 0.7f * 3.14159265f) : 0.0f;
        Vec3f p = { startP.x + (aim.x - startP.x) * s, startP.y + (aim.y - startP.y) * s,
                    startP.z + (aim.z - startP.z) * s + arc * fminf(dist * 0.05f, 0.14f * ws) };
        if (t < 1.0f) {
            if (meshMode) {
                g_fly.meshDetached = true;
                WritePickupMeshPos(g_fly.pickupMesh, { p.x - g_fly.meshBoundsOff.x, p.y - g_fly.meshBoundsOff.y, p.z - g_fly.meshBoundsOff.z },
                                   g_fly.worldRot0, &g_fly.worldScale0);
                if (g_fly.peMoved && g_fly.pickupEffect && g_fly.pickupEffect != g_fly.pickupMesh) {
                    WritePickupMeshPos(g_fly.pickupEffect, { p.x - g_fly.peOffset.x, p.y - g_fly.peOffset.y, p.z - g_fly.peOffset.z },
                                       g_fly.peWorldRot0, &g_fly.peWorldScale0);
                }
                RefreshDetachedMeshTransform(g_fly.actor, g_fly.home);
            } else {
                if (g_fly.rbWasDyn && g_fly.rbComp && IsLiveObject(g_fly.rbComp) && EngineRBIsDynamic(g_fly.rbComp)) {
                    EngineRBWake(g_fly.rbComp);
                    Vec3f rbP = { p.x + g_fly.drawn.x, p.y + g_fly.drawn.y, p.z + g_fly.drawn.z };
                    EngineRBSetPosition(g_fly.rbComp, &rbP.x);
                    float zv[3] = { 0, 0, 0 };
                    EngineRBSetLinearVelocity(g_fly.rbComp, zv);
                    EngineRBSetAngularVelocity(g_fly.rbComp, zv);
                }
                MoveActor(g_fly.actor, p, true);
            }
            PublishPropState(g_fly.actor, kVrPropFly, g_fly.home, p, {}, nullptr,
                             (g_fly.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, false);
        } else {
            if (g_fly.requiresInteract) {
                // Weapons & T.E.C.H./fuse active pickups: place once cleanly in front of player for Touch + Hold-X without jittering FarMoveActor!
                if (meshMode) {
                    for (int i = 0; i < g_fly.nBase; i++) SetCompHiddenReattach(g_fly.baseMeshes[i], true);
                    SetCompHiddenReattach(g_fly.pickupEffect, true);
                }
                TriggerPickupTouch(g_fly.actor, pawn, to, g_fly.factory, g_fly.rbWasDyn, g_fly.rbComp, g_fly.drawn);
            } else if (meshMode) {
                TouchFactoryAt(g_fly, pawn, to);
            } else {
                TriggerPickupTouch(g_fly.actor, pawn, to, g_fly.factory, g_fly.rbWasDyn, g_fly.rbComp, g_fly.drawn);
            }
            g_fly.landing = to;
            g_fly.lastTouchPawn = to;
            g_fly.lastTouchAt = now;
            g_fly.landed = true;
            g_fly.landedAt = now;
            VRBuzz(g_fly.hand < 0 ? 0 : g_fly.hand, 0.4f, 0.05f);
            PublishPropState(g_fly.actor, kVrPropFly, g_fly.home, to, {}, nullptr,
                             (g_fly.factory ? kVrPropFactory : 0) | kVrPropZeroRotRate, true);
            // Hold X automatically in two clean waves (60..950 ms + gap + 1080..1950 ms) after Touch settles
            if (g_cfg.pullAutoTake && g_fly.requiresInteract) {
                g_interactStartAt = now + 60;
                g_interactGapStart = now + 950;
                g_interactGapEnd = now + 1080;
                g_interactUntil = now + 1950;
            }
        }
    } else {
        const bool wepSwapped = g_fly.weapon && g_fly.wepBefore && (readPawnWeapon(pawn) != g_fly.wepBefore);
        const int curInvCnt = CountPawnInvChain(pawn);
        const bool invChanged = (g_fly.invCountBefore >= 0 && curInvCnt >= 0 && curInvCnt != g_fly.invCountBefore);
        const bool fusePicked = (!g_fly.wasHoldingFuse && WeaponsHoldingFuse());
        bool taken = (g_fly.factory ? FactoryEmpty(g_fly.actor) : !Alive(g_fly.actor)) || wepSwapped || invChanged || fusePicked;
        if (taken) {
            g_interactStartAt = 0;
            g_interactUntil = 0;
            g_interactGapStart = 0;
            g_interactGapEnd = 0;
            if (g_fly.weapon && !fusePicked && VRRightEmpty()) {
                VRClearRightEmpty();
            }
        }
        DWORD wait = g_fly.requiresInteract ? 2150 : 240;
        if (!taken && now - g_fly.landedAt < wait) {
            Vec3f palm;
            if (PalmTarget(pawn, g_fly.hand, palm, meshMode)) {
                if (g_fly.requiresInteract) {
                    const float wsM = fmaxf(CameraWorldScale(), 80.0f);
                    float mdx = to.x - g_fly.lastTouchPawn.x, mdy = to.y - g_fly.lastTouchPawn.y;
                    const bool walkedFar = (mdx * mdx + mdy * mdy > (0.35f * wsM) * (0.35f * wsM)) && (now - g_fly.lastTouchAt >= 260u);
                    const bool midRetry = !g_fly.retryTouchDone && (now - g_fly.landedAt >= 960u);
                    if (walkedFar || midRetry) {
                        if (midRetry) g_fly.retryTouchDone = true;
                        g_fly.lastTouchPawn = to;
                        g_fly.lastTouchAt = now;
                        g_fly.landing = to;
                        TriggerPickupTouch(g_fly.actor, pawn, to, g_fly.factory, g_fly.rbWasDyn, g_fly.rbComp, g_fly.drawn);
                    }
                    if (VRAnyGripHeld(g_fly.hand)) g_fly.landing = to;
                } else if (now - g_fly.retryAt > 110) {
                    g_fly.retryAt = now;
                    if (meshMode) TouchFactoryAt(g_fly, pawn, to);
                    else TriggerPickupTouch(g_fly.actor, pawn, to, g_fly.factory, g_fly.rbWasDyn, g_fly.rbComp, g_fly.drawn);
                }
                if (Alive(g_fly.actor) && (!g_fly.factory || !FactoryEmpty(g_fly.actor))) {
                    Vec3f hpF = {};
                    Mat3 hRotF = {};
                    const bool haveHandF = VRAnyGripHeld(g_fly.hand) && HandWorldMat(pawn, g_fly.hand, hpF, hRotF);
                    if (haveHandF) {
                        if (!g_fly.hasLocalGrabRot) {
                            Mat3 hInvF;
                            for (int r = 0; r < 3; r++) for (int cc = 0; cc < 3; cc++) hInvF.m[r][cc] = hRotF.m[cc][r];
                            g_fly.localGrabRot = Mul(hInvF, RotatorToMat(g_fly.liveRot[0], g_fly.liveRot[1], g_fly.liveRot[2]));
                            g_fly.hasLocalGrabRot = true;
                        }
                        Mat3 curRotM = Mul(hRotF, g_fly.localGrabRot);
                        MatToRotator(curRotM, g_fly.liveRot[0], g_fly.liveRot[1], g_fly.liveRot[2]);
                        if (!meshMode) {
                            Vec3 rd = Mul(curRotM, Vec3{ g_fly.localDrawn.x, g_fly.localDrawn.y, g_fly.localDrawn.z });
                            g_fly.drawn = { rd.x, rd.y, rd.z };
                            PalmTarget(pawn, g_fly.hand, palm, false);
                        }
                    }
                    if (meshMode) {
                        g_fly.meshDetached = true;
                        WritePickupPairPos(g_fly.pickupMesh, g_fly.pickupEffect, g_fly.peMoved, palm,
                                           g_fly.meshLocalBoundsOff, g_fly.peLocalOffset, g_fly.liveRot,
                                           g_fly.worldScale0, g_fly.peWorldScale0);
                        if (!g_fly.requiresInteract) {
                            RefreshDetachedMeshTransform(g_fly.actor, g_fly.home);
                        }
                    } else if (!g_fly.requiresInteract) {
                        static int s_flyRotOff = -2;
                        if (s_flyRotOff == -2) s_flyRotOff = PropOffset("Engine.Actor.Rotation");
                        if (s_flyRotOff >= 0) memcpy((void*)(g_fly.actor + s_flyRotOff), g_fly.liveRot, 12);
                        if (g_fly.rbWasDyn && g_fly.rbComp && IsLiveObject(g_fly.rbComp) && EngineRBIsDynamic(g_fly.rbComp)) {
                            EngineRBWake(g_fly.rbComp);
                            Vec3f rbP = { palm.x + g_fly.drawn.x, palm.y + g_fly.drawn.y, palm.z + g_fly.drawn.z };
                            EngineRBSetPosition(g_fly.rbComp, &rbP.x);
                            float zv[3] = { 0, 0, 0 };
                            EngineRBSetLinearVelocity(g_fly.rbComp, zv);
                        }
                        MoveActor(g_fly.actor, palm, true);
                        MarkActorMeshesDirty(g_fly.actor);
                    }
                }
            }
            const float ws = fmaxf(CameraWorldScale(), 80.0f);
            float dx = g_fly.landing.x - to.x, dy = g_fly.landing.y - to.y;
            float cancelR = 1.85f * ws;
            if (dx * dx + dy * dy < cancelR * cancelR &&
                !(g_fly.requiresInteract && !VRAnyGripHeld(g_fly.hand) && now - g_fly.landedAt >= 850u)) return;
        }
        g_interactStartAt = 0;
        g_interactUntil = 0;
        g_interactGapStart = 0;
        g_interactGapEnd = 0;
        if (taken && g_fly.factory && now - g_fly.landedAt < 300) return;
        if (!taken) {
            // Player is full HP/ammo: turn this consumable pickup (or detached PickupMesh) into a physical prop!
            PromoteFlightToPickupProp(g_fly, pawn, now);
            g_fly.nBase = 0;   // ownership transferred to g_pickupProps
            g_fly.meshDetached = false;
            g_fly.actor = 0;
            return;
        }
        RestorePickupMesh(g_fly);
        if (g_fly.factory) MoveActor(g_fly.actor, g_fly.home, true);
        Log("pull: landed, %s%s", taken ? "taken" : "not taken", g_fly.factory ? ", factory moved back" : "");
        PublishPropState(g_fly.actor, kVrPropReset, g_fly.home, g_fly.home, {}, nullptr,
                         g_fly.factory ? kVrPropFactory : 0, true);
        g_fly.actor = 0;
    }
}

// the pickup closest to a hand's pointing ray (or right inside the hand for direct grab), not through walls (-1: none)
int PointedPickup(uintptr_t pawn, const float pos[3], const float fwd[3])
{
    const float ws = fmaxf(CameraWorldScale(), 80.0f);
    const bool isBrut = BodyIsBruticus();
    const float directR = 0.40f * ws;
    const float range = (isBrut ? g_cfg.pullRange : fmaxf(g_cfg.pullRange, 16.0f)) * ws;
    const float coneDeg = fmaxf(g_cfg.pullConeDeg, 22.0f);
    const float cone = cosf(coneDeg * 0.0174533f);
    int best = -1;
    float bestCos = cone;
    float bestDirectDist = directR;
    int bestDirect = -1;
    Vec3f from = { pos[0], pos[1], pos[2] };
    for (int i = 0; i < g_count; i++) {
        if (BodyIsBruticus() && PickupIsEquipment(g_list[i].actor)) continue;
        PickupProp* pp = FindPickupProp(g_list[i].actor);
        if (pp && pp->held) continue;
        Vec3f l = g_list[i].aim;
        float d[3] = { l.x - pos[0], l.y - pos[1], l.z - pos[2] };
        float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len > range + 150.0f) continue;
        if (len > directR + 150.0f && len > 1.0f) {
            float coarseC = (d[0] * fwd[0] + d[1] * fwd[1] + d[2] * fwd[2]) / len;
            if (coarseC < bestCos - 0.15f) continue;
        }
        if (pp || !g_list[i].factory) {
            PickupWorldCenter(g_list[i].actor, g_list[i].loc, l, nullptr);
            d[0] = l.x - pos[0]; d[1] = l.y - pos[1]; d[2] = l.z - pos[2];
            len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        }
        if (len > range) continue;
        if (len <= directR && len < bestDirectDist && LineClear(pawn, from, l)) {
            bestDirectDist = len;
            bestDirect = i;
        }
        if (len < 1.0f) continue;
        float c = (d[0] * fwd[0] + d[1] * fwd[1] + d[2] * fwd[2]) / len;
        if (c <= bestCos) continue;
        // Check line of sight per candidate so an occluded pickup behind a wall never steals focus from a visible one!
        float k = fmaxf(len - 0.28f * ws, 0.0f) / fmaxf(len, 1.0f);
        Vec3f to = { pos[0] + d[0] * k, pos[1] + d[1] * k, pos[2] + d[2] * k + 0.08f * ws };
        if (!LineClear(pawn, from, to)) continue;
        bestCos = c;
        best = i;
    }
    return best >= 0 ? best : bestDirect;
}

void Aim(uintptr_t pawn, float dt, DWORD now)
{
    // every free hand points; the one in use keeps it while it has a pickup, else a free hand that points at one
    bool free[2] = { VRHandFree(0), VRHandFree(1) };
    float hp[2][3], hf[2][3], hr[2][3];
    int found[2] = { -1, -1 };
    for (int h = 0; h < 2; h++) {
        if (free[h] && !HandWorld(pawn, h, hp[h], hf[h], hr[h])) free[h] = false;
        if (free[h]) found[h] = PointedPickup(pawn, hp[h], hf[h]);
        g_points[h] = found[h] >= 0;
    }
    int want = InterlockedExchange(&g_grabHand, -1);   // a grip was squeezed (PullGrab)
    bool kept = g_hand >= 0 && free[g_hand] && (found[g_hand] >= 0 || (g_target && now - g_targetAt <= 600));
    int hand = kept ? g_hand : free[0] && found[0] >= 0 ? 0 : free[1] && found[1] >= 0 ? 1
             : g_hand >= 0 && free[g_hand] ? g_hand : free[0] ? 0 : free[1] ? 1 : -1;
    if (want >= 0 && want != hand && free[want] && found[want] >= 0) hand = want;
    if (want >= 0 && want != hand) g_grabNow = 0;   // that hand points at nothing
    if (hand != g_hand) { g_prevValid = false; g_target = 0; g_hand = hand; }
    if (hand < 0) { g_prevValid = false; g_target = 0; return; }
    float* pos = hp[hand], * fwd = hf[hand], * rel = hr[hand];

    const float ws = fmaxf(CameraWorldScale(), 80.0f);
    // hand velocity relative to the pawn (walking does not count)
    if (g_prevValid && dt > 0) {
        float d[3], len2 = 0;
        for (int k = 0; k < 3; k++) { d[k] = (rel[k] - g_prevRel[k]) / dt; len2 += (rel[k] - g_prevRel[k]) * (rel[k] - g_prevRel[k]); }
        const float maxStep = 0.45f * ws;
        if (len2 < maxStep * maxStep) {   // (a snap turn jumps)
            float a = fminf(dt / 0.04f, 1.0f);
            for (int k = 0; k < 3; k++) g_vel[k] += (d[k] - g_vel[k]) * a;
        }
    }
    memcpy(g_prevRel, rel, sizeof(g_prevRel));
    g_prevValid = true;

    int best = found[hand];
    if (g_debugAim) {
        g_debugAim = false;
        Log("pull: hand %d at %.0f %.0f %.0f points %.2f %.2f %.2f", hand, pos[0], pos[1], pos[2], fwd[0], fwd[1], fwd[2]);
        for (int i = 0; i < g_count; i++) {
            Vec3f l = g_list[i].aim;
        PickupWorldCenter(g_list[i].actor, g_list[i].loc, l, nullptr);
            float d[3] = { l.x - pos[0], l.y - pos[1], l.z - pos[2] };
            float yaw = remainderf((atan2f(d[1], d[0]) - atan2f(fwd[1], fwd[0])) * 57.29578f, 360.0f);
            Vec3f from = { pos[0], pos[1], pos[2] };
            Log("pull:   %08X %.1f m, %.0f deg to the right, line %s", g_list[i].actor,
                sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) / ws, yaw, LineClear(pawn, from, l) ? "clear" : "blocked");
        }
    }
    if (best >= 0) {
        if (g_list[best].actor != g_target) {
            VRBuzz(g_hand, 0.25f, 0.03f);
            if (g_cfg.logFps) Log("pull: pointing at %08X", g_list[best].actor);
        }
        g_target = g_list[best].actor;
        g_targetAt = now;
    } else if (g_target && now - g_targetAt > 600) {
        g_target = 0;
    }
    if (!g_target || g_fly.actor) { g_grabNow = 0; return; }

    // the flick (or a squeeze of the grip: PullGrab): the hand jerks back, away from the pickup
    for (int i = 0; i < g_count; i++) {
        if (g_list[i].actor != g_target) continue;
        Vec3f l = g_list[i].aim;
        PickupWorldCenter(g_list[i].actor, g_list[i].loc, l, nullptr);
        float d[3] = { l.x - pos[0], l.y - pos[1], l.z - pos[2] };
        float len = fmaxf(sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), 1.0f);
        float away = -(g_vel[0] * d[0] + g_vel[1] * d[1] + g_vel[2] * d[2]) / len / ws;
        if ((g_cfg.pullSpeed > 0 && away > g_cfg.pullSpeed) || g_debugFlick || InterlockedExchange(&g_grabNow, 0)) StartFlight(i);
        g_debugFlick = false;
        break;
    }
}

volatile long g_debugPull;
static struct { volatile LONG pending; float x, y, z; uintptr_t face; } g_dbgMove;   // debug: move the player
// The player onto the floor under (x y z): a trace down from 1.5 m above it; the pawn keeps its height above the floor.
void DebugMove(uintptr_t pawn)
{
    Vec3f p, d = { g_dbgMove.x, g_dbgMove.y, g_dbgMove.z };
    if (!pawn || !InitOffsets() || !ReadVec(pawn + g_off.location, p)) { Log("pull: move: no player pawn"); return; }
    float half = 100.0f, a[3] = { p.x, p.y, p.z }, b[3] = { p.x, p.y, p.z - 1000.0f }, h[3];
    if (WorldLineHit(pawn, a, b, h, nullptr) && p.z - h[2] > 30.0f && p.z - h[2] < 400.0f) half = p.z - h[2];
    float a2[3] = { d.x, d.y, d.z + 150.0f }, b2[3] = { d.x, d.y, d.z - 3000.0f };
    if (!WorldLineHit(pawn, a2, b2, h, nullptr)) { Log("pull: move to %.0f %.0f %.0f: no floor there", d.x, d.y, d.z); return; }
    bool ok = false;
    for (int up = 5; up <= 365 && !ok; up += 60) { Vec3f t = { d.x, d.y, h[2] + half + up }; ok = MoveActor(pawn, t, false); }
    static int vel = PropOffset("Engine.Actor.Velocity");
    if (ok && vel >= 0) { volatile float* v = (float*)(pawn + vel); v[0] = v[1] = v[2] = 0.0f; }
    Vec3f now = {};
    ReadVec(pawn + g_off.location, now);
    Log("pull: move to %.0f %.0f %.0f (floor %.0f): %s, at %.0f %.0f %.0f", d.x, d.y, d.z, h[2], ok ? "done" : "FAILED (blocked)",
        now.x, now.y, now.z);
    Vec3f f;
    if (ok && g_dbgMove.face && ReadVec(g_dbgMove.face + g_off.location, f))
        CameraFaceYaw((int)(atan2f(f.y - now.y, f.x - now.x) * 32768.0f / 3.14159265f));
}

}   // namespace

// ---- Bruticus full VR physicality (Boneworks / Bonelab / Blade & Sorcery style) ----
// 1) Contact-based hand smashing (both hands, NO canned melee animation): moving hands sweep & overlap real
//    destructibles (TnStaticDestructibleActor / TnDynamicDestructibleActor / bridges / pillars / cover) & enemy
//    TnPawns, dealing native UE3 radial damage (Engine.Actor.HurtRadius + TnDamageTypeBruticusMelee) at contact.
// 2) Rotor shield chopping (LT): spinning left forearm rotor blades continuously slice destructibles & enemies.
// 3) Physical grab & throw: grab enemies, debris chunks (HmDestructibleSpawnedChunk), or small/medium destructibles
//    and hurl them; thrown objects track ballistics and trigger impact HurtRadius when smashing into targets/walls.
// 4) Under-foot stomp-kick (R3/L3): shatters small destructibles and launches enemies directly underfoot.
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx);

static uintptr_t BruticusMeleeDamageType(bool preferBruticus = true, bool preferStandardMelee = false)
{
    static uintptr_t clsBrut, clsLeap, clsMelee, triedWorld;
    static DWORD retryAt;
    static uint32_t triedObjs;
    const DWORD now = GetTickCount();
    const uintptr_t curWorld = World();
    const uint32_t curObjs = ObjCount();
    const uint32_t diff = curObjs > triedObjs ? (curObjs - triedObjs) : (triedObjs - curObjs);
    if ((!clsBrut || !clsLeap || !clsMelee) &&
        (curWorld != triedWorld || (!retryAt || (diff > 15000 && now - retryAt > 15000)))) {
        triedWorld = curWorld;
        retryAt = now ? now : 1;
        triedObjs = curObjs;
        static uintptr_t clsClass = 0;
        if (!clsClass || !IsLiveObject(clsClass)) clsClass = FindObject("Class");
        if (!clsBrut) clsBrut = FindObject("TransGame.TnDamageTypeBruticusMelee");
        if (!clsBrut && clsClass) clsBrut = FindObject("TnDamageTypeBruticusMelee", clsClass);
        if (!clsLeap) clsLeap = FindObject("TransGame.TnDamageTypeLeapSmash");
        if (!clsLeap && clsClass) clsLeap = FindObject("TnDamageTypeLeapSmash", clsClass);
        if (!clsMelee) clsMelee = FindObject("TransGame.TnDamageTypeMelee");
        if (!clsMelee && clsClass) clsMelee = FindObject("TnDamageTypeMelee", clsClass);
        Log("pull: DamageTypes BruticusMelee=%08X LeapSmash=%08X Melee=%08X",
            (unsigned)clsBrut, (unsigned)clsLeap, (unsigned)clsMelee);
    }
    if (preferStandardMelee && clsMelee) return clsMelee;
    if (preferBruticus && clsBrut) return clsBrut;
    if (clsLeap) return clsLeap;
    if (clsBrut) return clsBrut;
    return clsMelee;
}

static uintptr_t PawnController(uintptr_t pawn)
{
    static int ctrlOff = -2;
    if (ctrlOff == -2) ctrlOff = PropOffset("Engine.Pawn.Controller");
    return (pawn && ctrlOff > 0) ? ReadU32(pawn + ctrlOff) : 0;
}

static bool PawnReadHealth(uintptr_t actor, int& outHp, int& outMax)
{
    static int oHealth = -2, oMax = -2;
    if (oHealth == -2) {
        oHealth = PropOffset("Engine.Pawn.Health");
        if (oHealth < 0) oHealth = PropOffset("Engine.Pawn.health");
        oMax = PropOffset("Engine.Pawn.HealthMax");
        if (oMax < 0) oMax = PropOffset("Engine.Pawn.healthMax");
    }
    outHp = 0; outMax = 0;
    if (oHealth < 0 || !actor) return false;
    bool ok = false;
    uint32_t u = ReadU32(actor + oHealth, &ok);
    if (!ok) return false;
    // Engine.Pawn.Health is IntProperty in UE3; guard against float bit-pattern just in case.
    int32_t iv = (int32_t)u;
    if (iv >= -10000 && iv <= 50000) {
        outHp = iv;
    } else {
        float fv = 0.0f; memcpy(&fv, &u, 4);
        if (!isfinite(fv)) return false;
        outHp = (int)fv;
    }
    if (oMax >= 0) {
        bool okM = false;
        uint32_t um = ReadU32(actor + oMax, &okM);
        if (okM) {
            int32_t im = (int32_t)um;
            if (im >= 1 && im <= 50000) outMax = im;
            else { float fm = 0.0f; memcpy(&fm, &um, 4); if (isfinite(fm) && fm >= 1.0f && fm <= 50000.0f) outMax = (int)fm; }
        }
    }
    return true;
}

static bool PawnIsDead(uintptr_t actor)
{
    int hp = 0, hpMax = 0;
    return PawnReadHealth(actor, hp, hpMax) && hp <= 0;
}

static int PawnTeamIndex(uintptr_t actor)
{
    static int oPRI = -2, oCtrlPRI = -2, oTeam = -2, oTeamIdx = -2;
    if (oPRI == -2) {
        oPRI     = PropOffset("Engine.Pawn.PlayerReplicationInfo");
        oCtrlPRI = PropOffset("Engine.Controller.PlayerReplicationInfo");
        oTeam    = PropOffset("Engine.PlayerReplicationInfo.Team");
        oTeamIdx = PropOffset("Engine.TeamInfo.TeamIndex");
        Log("pull: team offsets PRI+%X ctrlPRI+%X team+%X idx+%X", oPRI, oCtrlPRI, oTeam, oTeamIdx);
    }
    if (!actor || oTeam < 0) return -1;
    uintptr_t pri = (oPRI >= 0) ? ReadU32(actor + oPRI) : 0;
    if (!pri && oCtrlPRI >= 0) {
        uintptr_t ctrl = PawnController(actor);
        if (ctrl) pri = ReadU32(ctrl + oCtrlPRI);
    }
    if (!pri) return -1;
    uintptr_t team = ReadU32(pri + oTeam);
    if (!team) return -1;
    if (oTeamIdx >= 0) {
        bool ok = false;
        int idx = (int)ReadU32(team + oTeamIdx, &ok);
        if (ok && idx >= 0 && idx < 32) return idx;
    }
    return (int)(team & 0x7FFFFFFF);
}

static bool IsFriendlyPawn(uintptr_t playerPawn, uintptr_t targetPawn)
{
    if (!playerPawn || !targetPawn) return false;
    if (playerPawn == targetPawn) return true;
    if (!EngineIsMultiplayer(playerPawn)) {
        uintptr_t c = ObjClass(targetPawn);
        char cn[96] = {};
        if (c && ObjName(c, cn, sizeof cn) && strstr(cn, "PlayerPawn")) return true;
    } else if (EngineIsPvpFreeForAll(playerPawn)) {
        return false;
    }
    int t1 = PawnTeamIndex(playerPawn);
    int t2 = PawnTeamIndex(targetPawn);
    return t1 >= 0 && t2 >= 0 && t1 == t2;
}

static bool HandWorldMat(uintptr_t pawn, int h, Vec3f& pos, Mat3& rot, Vec3f& rel)
{
    float r[3], ax[3][3];
    Vec3f loc;
    if (!CameraHandPose(h, r, ax) || !ActorLocation(pawn, loc)) return false;
    rel = { r[0], r[1], r[2] };
    pos = { loc.x + r[0], loc.y + r[1], loc.z + r[2] };
    for (int c = 0; c < 3; c++)
        for (int row = 0; row < 3; row++)
            rot.m[row][c] = ax[c][row];
    return true;
}

static Mat3 Transpose3(const Mat3& m)
{
    Mat3 r;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            r.m[i][j] = m.m[j][i];
    return r;
}

static bool ReadActorRot(uintptr_t a, int rot[3])
{
    static int rotOff = -2;
    if (rotOff == -2) rotOff = PropOffset("Engine.Actor.Rotation");
    return rotOff >= 0 && Read(a + rotOff, rot, 12);
}

static void WriteActorRot(uintptr_t a, const int rot[3])
{
    static int rotOff = -2;
    if (rotOff == -2) rotOff = PropOffset("Engine.Actor.Rotation");
    if (rotOff >= 0 && a && Alive(a)) memcpy((void*)(a + rotOff), rot, 12);
}

// World-space AABB & bounding sphere radius across all visible PrimitiveComponents (including HmDestructibleComponent).
static bool ActorWorldBounds(uintptr_t a, Vec3f& orig, Vec3f& ext, float& rad, bool& anyVisible)
{
    anyVisible = false;
    Vec3f loc = {};
    if (!ActorLocation(a, loc)) return false;
    if (BodyIsArmorChunkActor(a)) {
        orig = loc;
        ext = { 95.0f, 95.0f, 65.0f };
        rad = 115.0f;
        anyVisible = true;
        return true;
    }
    orig = loc; ext = { 40.0f, 40.0f, 40.0f }; rad = 55.0f;
    static uintptr_t primCls = 0, meshCls = 0, smcCls = 0;
    static int smOffset = -2;
    static bool primTried = false;
    if (!primTried) {
        primTried = true;
        primCls = FindObject("Engine.PrimitiveComponent");
        meshCls = FindObject("Engine.MeshComponent");
        smcCls = FindObject("Engine.StaticMeshComponent");
        smOffset = PropOffset("Engine.StaticMeshComponent.StaticMesh");
    }
    uint32_t arr[2] = {};
    if (!Read(a + g_off.comps, arr, 8) || !arr[0] || arr[1] == 0 || arr[1] > 128) return true;
    uint32_t comps[64];
    int n = std::min((int)arr[1], 64);
    if (!Read(arr[0], comps, n * 4)) return true;
    float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
    float maxR = 0.0f;
    for (int i = 0; i < n; i++) {
        uintptr_t c = comps[i];
        if (!c || !ObjClass(c)) continue;
        if (primCls && !IsA(c, primCls)) continue;
        if (meshCls && !IsA(c, meshCls)) continue;
        if (smcCls && smOffset > 0 && IsA(c, smcCls) && !ReadU32(c + smOffset)) continue;
        bool ok = false;
        if (g_off.hidden >= 0 && (ReadU32(c + g_off.hidden, &ok) & g_off.hiddenMask)) continue;
        float b[7];   // FBoxSphereBounds: Origin[3], BoxExtent[3], SphereRadius
        if (!Read(c + g_off.bounds, b, sizeof b)) continue;
        if (!isfinite(b[0]) || !isfinite(b[3]) || !isfinite(b[6]) || b[6] < 1.0f || b[6] > 25000.0f) continue;
        anyVisible = true;
        for (int k = 0; k < 3; k++) {
            float lo = b[k] - fabsf(b[3 + k]), hi = b[k] + fabsf(b[3 + k]);
            if (lo < mn[k]) mn[k] = lo;
            if (hi > mx[k]) mx[k] = hi;
        }
        if (b[6] > maxR) maxR = b[6];
    }
    if (anyVisible && mn[0] < mx[0]) {
        orig = { 0.5f * (mn[0] + mx[0]), 0.5f * (mn[1] + mx[1]), 0.5f * (mn[2] + mx[2]) };
        ext = { 0.5f * (mx[0] - mn[0]), 0.5f * (mx[1] - mn[1]), 0.5f * (mx[2] - mn[2]) };
        rad = fmaxf(maxR, sqrtf(ext.x * ext.x + ext.y * ext.y + ext.z * ext.z));
    }
    return true;
}

static bool WorldSweepHit(uintptr_t source, const Vec3f& a, const Vec3f& b, float halfExtent,
                          float hit[3], uintptr_t* actor, unsigned flags = 0x2287u, float outNorm[3] = nullptr)
{
    uintptr_t world = World();
    if (!world) return false;
    Vec3f curA = a;
    Vec3f ext = { halfExtent, halfExtent, halfExtent };
    Vec3f d = { b.x - a.x, b.y - a.y, b.z - a.z };
    float len = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    Vec3f dir = len > 1e-4f ? Vec3f{ d.x / len, d.y / len, d.z / len } : Vec3f{ 1, 0, 0 };
    for (int step = 0; step < 5; ++step) {
        alignas(16) uint8_t res[512] = {};
        if (LineCheck()((void*)world, nullptr, res, (void*)source, nullptr, &b, &curA, flags, &ext, nullptr, nullptr) != 0)
            return false;
        uintptr_t hitA = 0, hitC = 0;
        float hp[3] = {};
        memcpy(&hitA, res + 4, 4);
        memcpy(hp, res + 8, 12);
        memcpy(&hitC, res + 0x30, 4);
        if ((flags & 0x0008u) == 0 && IsInvisibleWallHit(hitA, hitC, source)) {
            Vec3f nextA = { hp[0] + dir.x * 4.0f, hp[1] + dir.y * 4.0f, hp[2] + dir.z * 4.0f };
            float rem = (b.x - nextA.x) * dir.x + (b.y - nextA.y) * dir.y + (b.z - nextA.z) * dir.z;
            if (rem <= 2.0f) return false;
            curA = nextA;
            continue;
        }
        memcpy(hit, hp, 12);
        if (outNorm) memcpy(outNorm, res + 20, 12);
        if (actor) *actor = hitA;
        return true;
    }
    return false;
}

static uintptr_t FindActorRBComp(uintptr_t actor)
{
    if (!actor || !Alive(actor)) return 0;
    static int ccOff = -2;
    if (ccOff == -2) ccOff = PropOffset("Engine.Actor.CollisionComponent");
    if (ccOff > 0) {
        uintptr_t cc = ReadU32(actor + ccOff);
        if (cc && EngineRBIsDynamic(cc)) return cc;
    }
    uint32_t arr[2] = {};
    if (Read(actor + g_off.comps, arr, 8) && arr[0] && arr[1] > 0 && arr[1] <= 64) {
        uint32_t comps[32];
        int nc = std::min((int)arr[1], 32);
        if (Read(arr[0], comps, nc * 4)) {
            for (int i = 0; i < nc; i++) {
                if (comps[i] && EngineRBIsDynamic(comps[i])) return comps[i];
            }
        }
    }
    return 0;
}

static bool LaunchActor(uintptr_t a, const Vec3f& vel, const Vec3f* angVel = nullptr)
{
    if (uintptr_t rb = FindActorRBComp(a)) {
        EngineRBWake(rb);
        float lv[3] = { vel.x, vel.y, vel.z };
        bool ok = EngineRBSetLinearVelocity(rb, lv);
        if (angVel) {
            float av[3] = { angVel->x, angVel->y, angVel->z };
            EngineRBSetAngularVelocity(rb, av);
        }
        return ok;
    }
    static int velOff = PropOffset("Engine.Actor.Velocity");
    static int physOff = PropOffset("Engine.Actor.physics");
    if (physOff >= 0) *(volatile uint8_t*)(a + physOff) = 2; // PHYS_Falling (pawns / non-Havok actors)
    if (velOff >= 0) {
        volatile float* v = (float*)(a + velOff);
        v[0] = vel.x; v[1] = vel.y; v[2] = vel.z;
    }
    return true;
}

struct BrutTarget {
    uintptr_t actor;
    int kind;
    bool isRagdoll;
    Vec3f loc, bOrig, bExt;
    float bRad;
};
static BrutTarget g_brutNear[160];
static int g_brutNearN;
static BrutTarget g_brutNearBuild[160];
static int g_brutNearBuildN;
static uint32_t g_brutScanLvl, g_brutScanAct;
static bool g_brutScanInProg;
static DWORD g_brutNearAt;
static bool g_brutNearDirty = true;

// Stage 1 zero-hitch time-sliced actor scanner for Bruticus / Grimlock / physical prop grabbing:
// Incremental double-buffered scan capped at <= 1.0 ms/frame (eliminates 32-45 ms periodic stalls!).
// `force=true` (used once at stomp-kick impact) finishes synchronously in a single pass.
static void RefreshBrutNear(uintptr_t pawn, float ws, bool force, bool fullRange)
{
    DWORD now = GetTickCount();
    static bool s_wasHoldingThrow = false;
    const bool holdingThrow = g_cfg.throwAssist && (PullHoldingProp(0) || PullHoldingProp(1));
    if (holdingThrow != s_wasHoldingThrow) {
        s_wasHoldingThrow = holdingThrow;
        g_brutNearDirty = true;
    }
    const bool throwScan = fullRange || holdingThrow;
    DWORD period = throwScan ? 240u : 300u;
    if (!force && !g_brutScanInProg && !g_brutNearDirty && now - g_brutNearAt < period) return;
    Vec3f p = {};
    uintptr_t world = World();
    uint32_t lv[2] = {};
    if (!pawn || !world || !ActorLocation(pawn, p) || !Read(world + g_off.worldLevels, lv, 8) || !lv[0] || lv[1] > 256)
        return;
    static std::vector<uint32_t> levels;
    levels.resize(lv[1]);
    if (!Read(lv[0], levels.data(), lv[1] * 4)) return;
    if (force || !g_brutScanInProg) {
        g_brutScanLvl = 0;
        g_brutScanAct = 0;
        g_brutNearBuildN = 0;
        g_brutScanInProg = true;
        g_brutNearDirty = false;
    }
    LARGE_INTEGER qStart = {}, qNow = {};
    LONGLONG qFreq = 0;
    if (!force) { qFreq = PullQpf(); QueryPerformanceCounter(&qStart); }
    const LONGLONG qLimit = (!force && qFreq) ? (qFreq / 1400) : 0;   // ~0.71 ms max/frame
    const float maxR = fullRange ? fmaxf(14.0f * ws, 2600.0f) : fmaxf(10.0f * ws, 1800.0f);
    const float maxR2 = maxR * maxR;
    const float throwR = fmaxf(32.0f * ws, 4500.0f);
    const float throwR2 = throwR * throwR;
    static std::vector<uint32_t> actors;
    const uint32_t chunkMax = force ? 200000u : 512u;
    int chunkCount = 0;
    for (int ci = 0; ci < g_brutNearBuildN; ++ci) if (g_brutNearBuild[ci].kind == kBrutChunk) chunkCount++;
    int checked = 0;
    for (; g_brutScanLvl < lv[1]; g_brutScanLvl++, g_brutScanAct = 0) {
        uint32_t level = levels[g_brutScanLvl], ar[2] = {};
        if (!level || !Read(level + g_off.levelActors, ar, 8) || !ar[0] || ar[1] > 200000) continue;
        while (g_brutScanAct < ar[1]) {
            uint32_t take = std::min(ar[1] - g_brutScanAct, chunkMax);
            actors.resize(take);
            if (!Read(ar[0] + g_brutScanAct * 4, actors.data(), take * 4)) { g_brutScanAct = ar[1]; break; }
            for (uint32_t ai = 0; ai < take; ++ai) {
                if (qLimit && ((++checked & 31) == 0)) {
                    QueryPerformanceCounter(&qNow);
                    if (qNow.QuadPart - qStart.QuadPart >= qLimit) {
                        g_brutScanAct += ai;
                        return;
                    }
                }
                uint32_t a = actors[ai];
                if (!a || a == pawn || g_brutNearBuildN >= 160) continue;
                int k = BrutKindOf(a);
                if (!k) continue;
                if (k == kBrutChunk && chunkCount >= 80) continue;
                if (!Alive(a)) continue;
                bool isRag = false;
                if (k == kBrutEnemy) {
                    if (PawnIsDead(a)) {
                        if (!FindActorRBComp(a)) continue;
                        isRag = true;
                    } else if (IsFriendlyPawn(pawn, a)) {
                        continue;
                    }
                }
                if (g_off.bHidden >= 0 && g_off.bHiddenMask && (ReadU32(a + g_off.bHidden) & g_off.bHiddenMask)) continue;
                Vec3f loc = {};
                if (!ActorLocationLive(a, loc)) continue;
                float dx = loc.x - p.x, dy = loc.y - p.y, dz = loc.z - p.z;
                float lim2 = (throwScan && (k == kBrutEnemy || k == kBrutDestruct)) ? throwR2 : maxR2;
                if (dx * dx + dy * dy + dz * dz > lim2) continue;
                Vec3f bo, be; float br; bool vis = false;
                ActorWorldBounds(a, bo, be, br, vis);
                if ((k == kBrutDestruct || k == kBrutChunk) && !vis) continue;
                if (k == kBrutChunk) chunkCount++;
                BrutTarget& t = g_brutNearBuild[g_brutNearBuildN++];
                t = { a, k, isRag, loc, bo, be, br };
            }
            g_brutScanAct += take;
            if (qLimit) {
                QueryPerformanceCounter(&qNow);
                if (qNow.QuadPart - qStart.QuadPart >= qLimit) return;
            }
        }
    }
    memcpy(g_brutNear, g_brutNearBuild, sizeof(BrutTarget) * g_brutNearBuildN);
    g_brutNearN = g_brutNearBuildN;
    g_brutScanInProg = false;
    g_brutNearAt = now;
}

// Per-poly 3D mesh surface point closest to handPos on a specific actor (handles rotated crates & hollow gears/rings).
static bool FindPropSurfacePoint(uintptr_t pawn, uintptr_t act, const Vec3f& handPos, const Vec3f& handFwd,
                                 const Vec3f& bOrig, float bRad, Vec3f& outHit)
{
    if (!act || bRad < 1.0f) return false;
    Vec3f toC = { bOrig.x - handPos.x, bOrig.y - handPos.y, bOrig.z - handPos.z };
    float lenC = sqrtf(toC.x * toC.x + toC.y * toC.y + toC.z * toC.z);
    Vec3f dir = (lenC > 1.0f)
        ? Vec3f{ toC.x / lenC, toC.y / lenC, toC.z / lenC }
        : handFwd;
    float dl = sqrtf(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (dl < 1e-4f) return false;
    dir = { dir.x / dl, dir.y / dl, dir.z / dl };

    Vec3f refUp = (fabsf(dir.z) < 0.9f) ? Vec3f{ 0.0f, 0.0f, 1.0f } : Vec3f{ 1.0f, 0.0f, 0.0f };
    Vec3f u = { dir.y * refUp.z - dir.z * refUp.y, dir.z * refUp.x - dir.x * refUp.z, dir.x * refUp.y - dir.y * refUp.x };
    float ul = sqrtf(u.x * u.x + u.y * u.y + u.z * u.z);
    if (ul < 1e-4f) return false;
    u = { u.x / ul, u.y / ul, u.z / ul };
    Vec3f v = { dir.y * u.z - dir.z * u.y, dir.z * u.x - dir.x * u.z, dir.x * u.y - dir.y * u.x };

    const float backOff = 18.0f;
    const float pastC = bRad + 22.0f;
    const float sPt[3] = { handPos.x - dir.x * backOff, handPos.y - dir.y * backOff, handPos.z - dir.z * backOff };
    bool found = false;
    float bestD2 = 1e30f;
    Vec3f bestP = {};

    auto testRay = [&](const float a[3], const float b[3]) {
        float hit[3] = {};
        uintptr_t hAct = 0;
        if (WorldLineHit(pawn, a, b, hit, &hAct, 0x2286u) && hAct == act) {
            float dx = hit[0] - handPos.x, dy = hit[1] - handPos.y, dz = hit[2] - handPos.z;
            float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < bestD2) {
                bestD2 = d2;
                bestP = { hit[0], hit[1], hit[2] };
                found = true;
            }
        }
    };

    // Ray 0: direct to bounds center
    {
        float e[3] = { bOrig.x + dir.x * pastC, bOrig.y + dir.y * pastC, bOrig.z + dir.z * pastC };
        testRay(sPt, e);
    }
    // Ray 1: along hand forward
    {
        float reachF = bRad * 2.0f + 28.0f;
        float sF[3] = { handPos.x - handFwd.x * backOff, handPos.y - handFwd.y * backOff, handPos.z - handFwd.z * backOff };
        float eF[3] = { handPos.x + handFwd.x * reachF, handPos.y + handFwd.y * reachF, handPos.z + handFwd.z * reachF };
        testRay(sF, eF);
    }
    if (found && bestD2 <= (bRad * 0.55f) * (bRad * 0.55f)) {
        outHit = bestP;
        return true;
    }
    // Rays 2..9: 8-spoke outer ring (catches hollow gears/rings & rotated crate edges)
    const float rOuter = bRad * 0.58f;
    static const float kCos8[8] = { 1.0f, 0.707107f, 0.0f, -0.707107f, -1.0f, -0.707107f, 0.0f, 0.707107f };
    static const float kSin8[8] = { 0.0f, 0.707107f, 1.0f, 0.707107f, 0.0f, -0.707107f, -1.0f, -0.707107f };
    for (int i = 0; i < 8; ++i) {
        float ox = (u.x * kCos8[i] + v.x * kSin8[i]) * rOuter;
        float oy = (u.y * kCos8[i] + v.y * kSin8[i]) * rOuter;
        float oz = (u.z * kCos8[i] + v.z * kSin8[i]) * rOuter;
        float e[3] = { bOrig.x + ox + dir.x * pastC, bOrig.y + oy + dir.y * pastC, bOrig.z + oz + dir.z * pastC };
        testRay(sPt, e);
    }
    // Rays 10..13: 4-spoke inner ring (catches slender props)
    const float rInner = bRad * 0.30f;
    for (int i = 0; i < 4; ++i) {
        int idx = i * 2;
        float ox = (u.x * kCos8[idx] + v.x * kSin8[idx]) * rInner;
        float oy = (u.y * kCos8[idx] + v.y * kSin8[idx]) * rInner;
        float oz = (u.z * kCos8[idx] + v.z * kSin8[idx]) * rInner;
        float e[3] = { bOrig.x + ox + dir.x * pastC, bOrig.y + oy + dir.y * pastC, bOrig.z + oz + dir.z * pastC };
        testRay(sPt, e);
    }
    if (found) outHit = bestP;
    return found;
}

static float PointToAABB(const Vec3f& pt, const Vec3f& orig, const Vec3f& ext, Vec3f* closestOut = nullptr)
{
    Vec3f c = {
        fminf(fmaxf(pt.x, orig.x - ext.x), orig.x + ext.x),
        fminf(fmaxf(pt.y, orig.y - ext.y), orig.y + ext.y),
        fminf(fmaxf(pt.z, orig.z - ext.z), orig.z + ext.z)
    };
    if (closestOut) *closestOut = c;
    float dx = pt.x - c.x, dy = pt.y - c.y, dz = pt.z - c.z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

static void PickupCheckBrutNear(uintptr_t skipActor, uintptr_t pawn, const float pbC[3], float propR,
                                float& minDynT, bool& gotHit, float& hitT, uintptr_t& hitA, float hitN[3], float hitP[3])
{
    for (int bi = 0; bi < g_brutNearN; ++bi) {
        const BrutTarget& bt = g_brutNear[bi];
        if (bt.actor == skipActor || bt.actor == pawn || bt.kind == kBrutChunk || !Alive(bt.actor)) continue;
        if (bt.kind == kBrutEnemy && PawnIsDead(bt.actor)) continue;
        Vec3f cp = {};
        float d = PointToAABB(Vec3f{ pbC[0], pbC[1], pbC[2] }, bt.bOrig, bt.bExt, &cp);
        if (d < propR) {
            float dx = pbC[0] - cp.x, dy = pbC[1] - cp.y, dz = pbC[2] - cp.z;
            float len = sqrtf(dx * dx + dy * dy + dz * dz);
            float nt = fminf(fmaxf(d / fmaxf(propR, 1.0f), 0.0f), minDynT);
            if (nt < minDynT) {
                minDynT = nt; gotHit = true; hitT = nt; hitA = bt.actor;
                if (len > 1e-3f) { hitN[0] = dx / len; hitN[1] = dy / len; hitN[2] = dz / len; }
                else { hitN[0] = 0; hitN[1] = 0; hitN[2] = 1; }
                hitP[0] = cp.x; hitP[1] = cp.y; hitP[2] = cp.z;
            }
        }
    }
}

// Find all visible MeshComponents of a destructible actor near hitPos (HmDestructibleComponent::ApplyDamage
// matches HitInfo.HitComponent against each piece's StaticMeshComponent/MeshComponent — NOT HmDestructibleComponent!).
static int CollectDestructibleMeshComps(uintptr_t actor, const float hitPos[3], float radius,
                                        uintptr_t outComps[16], float outPos[16][3])
{
    uint32_t arr[2] = {};
    if (!Read(actor + g_off.comps, arr, 8) || !arr[0] || arr[1] == 0 || arr[1] > 128) return 0;
    uint32_t comps[64];
    int nc = std::min((int)arr[1], 64);
    if (!Read(arr[0], comps, nc * 4)) return 0;

    int found = 0;
    uintptr_t bestComp = 0;
    float bestD = 1e30f;
    float bestP[3] = { hitPos[0], hitPos[1], hitPos[2] };
    Vec3f hp = { hitPos[0], hitPos[1], hitPos[2] };

    for (int i = 0; i < nc; i++) {
        uintptr_t c = comps[i];
        if (!c || !ObjClass(c)) continue;
        char cn[96] = {};
        if (!ClassName(c, cn, sizeof cn)) continue;
        if (!strstr(cn, "MeshComponent")) continue;   // StaticMeshComponent / SkeletalMeshComponent / HmStaticMeshComponent
        bool ok = false;
        if (g_off.hidden >= 0 && (ReadU32(c + g_off.hidden, &ok) & g_off.hiddenMask)) continue;
        float b[7] = {};
        float cp[3] = { hitPos[0], hitPos[1], hitPos[2] };
        float d = 0.0f;
        if (Read(c + g_off.bounds, b, sizeof b) && isfinite(b[0]) && isfinite(b[3]) && b[6] > 0.5f && b[6] < 25000.0f) {
            Vec3f cl;
            d = PointToAABB(hp, { b[0], b[1], b[2] }, { fabsf(b[3]), fabsf(b[4]), fabsf(b[5]) }, &cl);
            cp[0] = cl.x; cp[1] = cl.y; cp[2] = cl.z;
        }
        if (d < bestD) { bestD = d; bestComp = c; memcpy(bestP, cp, 12); }
        if (d <= radius && found < 16) {
            outComps[found] = c;
            memcpy(outPos[found], cp, 12);
            found++;
        }
    }
    if (found == 0 && bestComp) {
        outComps[0] = bestComp;
        memcpy(outPos[0], bestP, 12);
        found = 1;
    }
    return found;
}

static uintptr_t TargetHitComponent(uintptr_t actor, int kind)
{
    static int pawnMeshOff = -2;
    if (pawnMeshOff == -2) pawnMeshOff = PropOffset("Engine.Pawn.Mesh");
    if ((kind & kBrutEnemy) && pawnMeshOff > 0) {
        uintptr_t c = ReadU32(actor + pawnMeshOff);
        if (c && ObjClass(c)) return c;
    }
    uint32_t arr[2] = {};
    if (Read(actor + g_off.comps, arr, 8) && arr[0] && arr[1] > 0 && arr[1] <= 64) {
        uint32_t comps[32];
        int nc = std::min((int)arr[1], 32);
        if (Read(arr[0], comps, nc * 4)) {
            for (int i = 0; i < nc; i++) {
                char cn[96] = {};
                if (comps[i] && ClassName(comps[i], cn, sizeof cn) && strstr(cn, "MeshComponent")) return comps[i];
            }
            if (comps[0] && ObjClass(comps[0])) return comps[0];
        }
    }
    return 0;
}

static bool IsActorAttachedToPawn(uintptr_t actor, uintptr_t pawn);
static bool IsExplosiveGrabCanister(uintptr_t actor);

static uintptr_t g_smashSkip = 0;   // an actor the next smash leaves alone (a thrown NPC's own landing splash)

static bool BruticusApplySmash(uintptr_t pawn, uintptr_t primaryTarget, const float pos[3], float radius, float damage,
                               float momentum, const Vec3f* pushDir, float pushSpeed, bool isTitan,
                               uintptr_t overrideDamageType, bool allowKnockback, bool allowSplash,
                               int maxDestructComps)
{
    if (BodyNoVrMelee()) return false;
    uintptr_t ctrl = PawnController(pawn);
    // CRITICAL PARITY FIX: Standard Cybertronians MUST use their exact TnMeleeSet DamageType / TransGame.TnDamageTypeMelee
    // (never TnDamageTypeBruticusMelee, which carries an insta-kill Titan multiplier against regular troopers!) and
    // route enemy hits through TnMeleeManager._MeleeDamageSweeper.OnHitActor so NPCs play their authentic TFOC
    // melee hit reactions (stagger back, stumble, flip, knock over) identically to vanilla scripted melee!
    uintptr_t dtCls = overrideDamageType ? overrideDamageType
        : isTitan
            ? (BruticusMeleeDamageType(true, false) ? BruticusMeleeDamageType(true, false) : BruticusMeleeDamageType(false, false))
            : BruticusMeleeDamageType(false, true);
    float dir[3] = { pushDir ? pushDir->x : 1.0f, pushDir ? pushDir->y : 0.0f, pushDir ? pushDir->z : 0.2f };
    float dl = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    if (dl > 1e-4f) { dir[0] /= dl; dir[1] /= dl; dir[2] /= dl; }
    float momVec[3] = { dir[0] * momentum, dir[1] * momentum, dir[2] * momentum };

    int hitCount = 0;
    uintptr_t hitSet[16] = {};
    auto hitOne = [&](uintptr_t target, int kind, const float hpos[3]) {
        if (!target || target == pawn || target == g_smashSkip || !Alive(target) || hitCount >= 16) return;
        if (IsActorAttachedToPawn(target, pawn) || (BodyIsGrimlock() && IsExplosiveGrabCanister(target))) return;
        if ((kind & kBrutEnemy) && IsFriendlyPawn(pawn, target)) return;
        for (int k = 0; k < hitCount; k++) if (hitSet[k] == target) return;
        hitSet[hitCount++] = target;
        if (EngineIsNetworkClient(pawn) && !BossModeLocalIsBoss()) {
            if (kind & kBrutEnemy) {
                static int meleeMgrOff = -2;
                if (meleeMgrOff == -2) meleeMgrOff = PropOffset("TransGame.TnPawn._MeleeManager");
                uintptr_t mm = meleeMgrOff > 0 ? ReadU32(pawn + meleeMgrOff) : 0;
                if (mm && IsLiveObject(mm)) {
                    EngineStartMeleeAttack(mm, target, 0);
                    Log("pull: MP client melee RPC on %08X (mm=%08X)", (unsigned)target, (unsigned)mm);
                }
            }
            return;
        }
        if (kind & kBrutDestruct) {
            uintptr_t mComps[16] = {};
            float mPos[16][3] = {};
            int nm = CollectDestructibleMeshComps(target, hpos, radius, mComps, mPos);
            int lim = maxDestructComps > 0 ? std::min(nm, maxDestructComps) : nm;
            if (lim > 0) {
                for (int m = 0; m < lim; m++) {
                    EngineTakeDamage(target, ctrl, pawn, mComps[m], mPos[m], momVec, damage, dtCls);
                }
            } else {
                EngineTakeDamage(target, ctrl, pawn, TargetHitComponent(target, kind), hpos, momVec, damage, dtCls);
            }
            Vec3f dLoc = { hpos[0], hpos[1], hpos[2] };
            ActorLocation(target, dLoc);
            PublishPropState(target, kVrPropBreak, dLoc, { hpos[0], hpos[1], hpos[2] }, {}, nullptr, 0, true);
        } else {
            uintptr_t hcomp = TargetHitComponent(target, kind);
            int hpBefore = 0, shBefore = 0, hpMax = 0;
            float hpBeforeF = 0.0f, shBeforeF = 0.0f;
            bool haveHp = (kind & kBrutEnemy) && EngineReadPawnHealth(target, hpBeforeF, &shBeforeF);
            if (haveHp) {
                hpBefore = (int)(hpBeforeF + 0.5f);
                shBefore = (int)(shBeforeF + 0.5f);
            } else if (kind & kBrutEnemy) {
                haveHp = PawnReadHealth(target, hpBefore, hpMax);
            }
            if (haveHp && hpMax <= 0) {
                int tmpHp = 0, tmpMax = 0;
                if (PawnReadHealth(target, tmpHp, tmpMax) && tmpMax > 0) hpMax = tmpMax;
                else hpMax = hpBefore > 0 ? hpBefore : 100;
            }
            float sendDmg = damage;
            if (isTitan && (kind & kBrutEnemy) && IsMpBossHunter(pawn, target)) {
                sendDmg = fminf(sendDmg, MpHunterDmgCap(target));
            }
            if (!isTitan && (kind & kBrutEnemy)) {
                // Ensure the AI pawn can play its native hit reaction (stagger / step-back / flip / knockdown)
                // when ATnPawn::TakeDamage runs with vanilla TnMeleeSet damage, TnDamageTypeMelee, and ~106k momentum!
                static int oCanReact = -2;
                static uint32_t mCanReact = 0;
                if (oCanReact == -2) oCanReact = PropOffset("TransGame.TnPawn._CanPlayHitReaction", &mCanReact);
                if (oCanReact > 0 && mCanReact) {
                    bool okR = false;
                    uint32_t rv = ReadU32(target + oCanReact, &okR);
                    if (okR && !(rv & mCanReact)) *(volatile uint32_t*)(target + oCanReact) = rv | mCanReact;
                }
                // Authentic vanilla TFOC 2-hit melee pacing: Hit #1 deals ~58% HP (above heavy hit-reaction threshold!)
                // triggering authentic knockdown/stagger via TnDamageSweeper.OnHitActor, and Hit #2 finishes!
                // Grimlock uses raw vanilla 165 TnDamageTypeEnergoSword damage uncapped, and MP PvP is uncapped!
                if (!EngineIsMultiplayer(pawn) && !BodyIsGrimlock() &&
                    haveHp && hpMax >= 40 && hpBefore > (int)(hpMax * 0.58f)) {
                    float cap1 = fmaxf((float)hpMax * 0.58f, 45.0f);
                    if (sendDmg > cap1) sendDmg = cap1;
                }
            }
            // Exact vanilla TFOC ServerProcessMeleeHit parity (verified in TFOC.exe 0x4BF200..0x4BF484):
            // 1) Build horizontal-away + upward HitMomentum (75000 horiz + 75000 Z = 106066 magnitude, never pushing into floor!)
            // 2) Apply native EngineTakeDamage with TnDamageTypeMelee & vanilla TnMeleeSet damage (2-hit pacing)
            // 3) If target survived (hpAfter > 0), trigger victim's native TnMeleeManager::PlayMeleeReaction (TFOC.exe+0x8BD8E0),
            //    which transitions victim into State Reacting and plays the game's OWN authentic stagger / knockdown / get-up anim!
            float hitMom[3] = { momVec[0], momVec[1], momVec[2] };
            if (!isTitan && (kind & kBrutEnemy)) {
                Vec3f pLoc = {}, tLoc = {};
                float hx = dir[0], hy = dir[1];
                if (ActorLocation(pawn, pLoc) && ActorLocation(target, tLoc)) {
                    float dx = tLoc.x - pLoc.x, dy = tLoc.y - pLoc.y;
                    float hl = sqrtf(dx * dx + dy * dy);
                    if (hl > 1.0f) { hx = dx / hl; hy = dy / hl; }
                } else {
                    float hl = sqrtf(hx * hx + hy * hy);
                    if (hl > 1e-4f) { hx /= hl; hy /= hl; }
                }
                const bool isPlayerTarget = EngineIsMultiplayer(pawn) && (EnginePawnPlayerNameHash(target) != 0);
                if (isPlayerTarget) {
                    hitMom[0] = hx * 16000.0f;
                    hitMom[1] = hy * 16000.0f;
                    hitMom[2] = 5000.0f;
                } else {
                    const float hMag = fmaxf(momentum * 0.7071f, 75000.0f);
                    hitMom[0] = hx * hMag;
                    hitMom[1] = hy * hMag;
                    hitMom[2] = hMag;
                }
            }
            EngineTakeDamage(target, ctrl, pawn, hcomp, hpos, hitMom, sendDmg, dtCls);
            int hpAfter = hpBefore, shAfter = shBefore;
            if (haveHp) {
                float hpAfterF = (float)hpBefore, shAfterF = (float)shBefore;
                if (EngineReadPawnHealth(target, hpAfterF, &shAfterF)) {
                    hpAfter = (int)(hpAfterF + 0.5f);
                    shAfter = (int)(shAfterF + 0.5f);
                } else {
                    int hpMax2 = 0;
                    PawnReadHealth(target, hpAfter, hpMax2);
                }
            }
            bool reactOk = false;
            if (!isTitan && (kind & kBrutEnemy) && (!haveHp || hpAfter > 0 || shAfter > 0) && Alive(target)) {
                reactOk = EngineTriggerMeleeReaction(target, pawn, dtCls);
                if (!reactOk && !EngineIsMultiplayer(pawn)) {
                    LaunchActor(target, { dir[0] * 320.0f, dir[1] * 320.0f, 95.0f });
                }
            }
            if (!isTitan && (kind & kBrutEnemy) && haveHp) {
                float sentMomMag = sqrtf(hitMom[0] * hitMom[0] + hitMom[1] * hitMom[1] + hitMom[2] * hitMom[2]);
                Log("pull: melee impact on %08X (react=%d): hp=%d->%d sh=%d->%d (sent=%.0f, mom=%.0f)",
                    (unsigned)target, reactOk ? 1 : 0, hpBefore, hpAfter, shBefore, shAfter, sendDmg, sentMomMag);
            }
        }
        // Apply airborne LaunchActor for Titan strikes (Bruticus), explicit heavy knockback (Grimlock sword/shield bash), or loose debris chunks
        if ((((isTitan || allowKnockback) && (kind & kBrutEnemy)) || (kind & kBrutChunk)) && pushSpeed > 1.0f) {
            LaunchActor(target, {
                dir[0] * pushSpeed,
                dir[1] * pushSpeed,
                fmaxf(dir[2] * pushSpeed * 0.85f + (isTitan ? 420.0f : allowKnockback ? 240.0f : 165.0f),
                      isTitan ? 360.0f : allowKnockback ? 185.0f : 115.0f)
            });
        }
    };

    if (primaryTarget) hitOne(primaryTarget, BrutKindOf(primaryTarget), pos);

    // Titan / Grimlock shield-bash AoE splash: standard Cybertronian punches stay single-target!
    if (isTitan || allowSplash || !primaryTarget) {
        Vec3f pVec = { pos[0], pos[1], pos[2] };
        for (int i = 0; i < g_brutNearN; i++) {
            const BrutTarget& t = g_brutNear[i];
            if (!Alive(t.actor)) continue;
            if (IsActorAttachedToPawn(t.actor, pawn) || (BodyIsGrimlock() && IsExplosiveGrabCanister(t.actor))) continue;
            Vec3f cp;
            if (PointToAABB(pVec, t.bOrig, t.bExt, &cp) <= radius) {
                float hp[3] = { cp.x, cp.y, cp.z };
                hitOne(t.actor, t.kind, hp);
            }
        }
    }
    g_brutNearDirty = true;
    return hitCount > 0;
}

// A giant's throw that lands on the floor (or a wall) next to an enemy still hurts it: the landing splashes enemies
// within Bruticus 1.0 ws / Grimlock 0.45 ws of the point at 3/4 of the throw's direct-hit damage (a direct hit stays
// better). Without it Bruticus' soldiers (0.25 ws wide) took 1 throw in 5 at 5 ws (tools/throwsim.py --mc).
// Logs only with an enemy within 3 ws of the landing.
static void ThrowGroundSplash(uintptr_t pawn, float ws, bool bruticus, uintptr_t thrown, const float pos[3], float dmg,
                              const Vec3f& throwDir, const char* what)
{
    const float r = bruticus ? 1.0f * ws : BodyIsGrimlock() ? 0.45f * ws : 0.0f;
    if (r <= 0.0f || dmg <= 0.0f) return;
    const Vec3f p = { pos[0], pos[1], pos[2] };
    float nearest = 1e9f;
    for (int i = 0; i < g_brutNearN; i++) {
        const BrutTarget& t = g_brutNear[i];
        if (t.actor == thrown || t.kind != kBrutEnemy || t.isRagdoll || !Alive(t.actor) || PawnIsDead(t.actor)) continue;
        if (IsFriendlyPawn(pawn, t.actor)) continue;
        nearest = fminf(nearest, PointToAABB(p, t.bOrig, t.bExt));
    }
    if (nearest > 3.0f * ws) return;
    bool hit = false;
    if (nearest <= r) {
        const Vec3f push = { throwDir.x, throwDir.y, 0.35f };   // out along the throw, a little up (not into the floor)
        g_smashSkip = thrown;
        hit = BruticusApplySmash(pawn, 0, pos, r, 0.75f * dmg, bruticus ? 65000.0f : 40000.0f, &push,
                                 bruticus ? 900.0f : 300.0f, bruticus);
        g_smashSkip = 0;
    }
    Log("pull: thrown %s %08X landed %.2f ws from the nearest enemy -> splash (r %.2f ws, dmg %.0f) %s",
        what, (unsigned)thrown, nearest / ws, r / ws, 0.75f * dmg, hit ? "hit" : "missed");
}

static void Mat3ToQuat(const Mat3& m, float q[4])
{
    float tr = m.m[0][0] + m.m[1][1] + m.m[2][2], x, y, z, w;
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f) * 2.0f;
        w = 0.25f * s; x = (m.m[2][1] - m.m[1][2]) / s; y = (m.m[0][2] - m.m[2][0]) / s; z = (m.m[1][0] - m.m[0][1]) / s;
    } else if (m.m[0][0] > m.m[1][1] && m.m[0][0] > m.m[2][2]) {
        float s = sqrtf(1.0f + m.m[0][0] - m.m[1][1] - m.m[2][2]) * 2.0f;
        w = (m.m[2][1] - m.m[1][2]) / s; x = 0.25f * s; y = (m.m[0][1] + m.m[1][0]) / s; z = (m.m[0][2] + m.m[2][0]) / s;
    } else if (m.m[1][1] > m.m[2][2]) {
        float s = sqrtf(1.0f + m.m[1][1] - m.m[0][0] - m.m[2][2]) * 2.0f;
        w = (m.m[0][2] - m.m[2][0]) / s; x = (m.m[0][1] + m.m[1][0]) / s; y = 0.25f * s; z = (m.m[1][2] + m.m[2][1]) / s;
    } else {
        float s = sqrtf(1.0f + m.m[2][2] - m.m[0][0] - m.m[1][1]) * 2.0f;
        w = (m.m[1][0] - m.m[0][1]) / s; x = (m.m[0][2] + m.m[2][0]) / s; y = (m.m[1][2] + m.m[2][1]) / s; z = 0.25f * s;
    }
    float l = sqrtf(x * x + y * y + z * z + w * w);
    if (l > 1e-6f) { q[0] = x / l; q[1] = y / l; q[2] = z / l; q[3] = w / l; }
    else { q[0] = 0; q[1] = 0; q[2] = 0; q[3] = 1; }
}

// Keep HmDestructibleSpawnedChunk alive while held AND for 16 s after drop/throw so chunks NEVER vanish
// mid-grab or evaporate when dropped (clears bDestroyOnImpact, CanBeDeleted, CurrentDeresTime, and extends LifeSpan).
static void ProtectChunk(uintptr_t actor, bool holding)
{
    if (!actor || !Alive(actor)) return;
    static int oLife = -2, oDestImp = -2, oCanDel = -2, oDeres = -2;
    static uint32_t mDestImp = 0, mCanDel = 0;
    static uintptr_t chunkCls = 0;
    if (oLife == -2) {
        oLife    = PropOffset("Engine.Actor.LifeSpan");
        oDestImp = PropOffset("HM_Engine.HmDestructibleSpawnedChunk.bDestroyOnImpact", &mDestImp);
        oCanDel  = PropOffset("HM_Engine.HmDestructibleSpawnedChunk.CanBeDeleted", &mCanDel);
        oDeres   = PropOffset("HM_Engine.HmDestructibleSpawnedChunk.CurrentDeresTime");
        chunkCls = FindObject("HM_Engine.HmDestructibleSpawnedChunk");
        Log("pull: chunk protect offsets LifeSpan+%X bDestroyOnImpact+%X/%X CanBeDeleted+%X/%X Deres+%X",
            oLife, oDestImp, mDestImp, oCanDel, mCanDel, oDeres);
    }
    if (!chunkCls || !IsA(actor, chunkCls)) return;
    if (oLife >= 0) {
        float ls = holding ? 0.0f : 16.0f;
        memcpy((void*)(actor + oLife), &ls, 4);
    }
    if (oDestImp >= 0 && mDestImp) {
        bool ok = false;
        uint32_t v = ReadU32(actor + oDestImp, &ok);
        if (ok && (v & mDestImp)) *(volatile uint32_t*)(actor + oDestImp) = v & ~mDestImp;
    }
    if (oCanDel >= 0 && mCanDel) {
        bool ok = false;
        uint32_t v = ReadU32(actor + oCanDel, &ok);
        if (ok && (v & mCanDel)) *(volatile uint32_t*)(actor + oCanDel) = v & ~mCanDel;
    }
    if (oDeres >= 0) {
        float z = 0.0f;
        memcpy((void*)(actor + oDeres), &z, 4);
    }
}

static Mat3 QuatToMat3(const float q[4])
{
    float x = q[0], y = q[1], z = q[2], w = q[3];
    float xx = x * x, yy = y * y, zz = z * z;
    float xy = x * y, xz = x * z, yz = y * z;
    float wx = w * x, wy = w * y, wz = w * z;
    Mat3 m;
    m.m[0][0] = 1.0f - 2.0f * (yy + zz); m.m[0][1] = 2.0f * (xy - wz);        m.m[0][2] = 2.0f * (xz + wy);
    m.m[1][0] = 2.0f * (xy + wz);        m.m[1][1] = 1.0f - 2.0f * (xx + zz); m.m[1][2] = 2.0f * (yz - wx);
    m.m[2][0] = 2.0f * (xz - wy);        m.m[2][1] = 2.0f * (yz + wx);        m.m[2][2] = 1.0f - 2.0f * (xx + yy);
    return m;
}

static bool ContainsCIPull(const char* hay, const char* needle)
{
    if (!hay || !needle || !needle[0]) return false;
    size_t nl = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t k = 0;
        while (k < nl && p[k] && tolower((unsigned char)p[k]) == tolower((unsigned char)needle[k])) ++k;
        if (k == nl) return true;
    }
    return false;
}

static bool IsThrowableCanisterActor(uintptr_t actor);

static bool IsActorAttachedToPawn(uintptr_t actor, uintptr_t pawn)
{
    if (!actor || !pawn || !Alive(actor)) return false;
    static int oAtt = -2, oBase = -2, oOwner = -2, oWep = -2, oCtrl = -2, oGrabber = -2;
    if (oAtt == -2) {
        oAtt = PropOffset("TransGame.TnDestructibleActor._AttachedPawn");
        oBase = PropOffset("Engine.Actor.Base");
        oOwner = PropOffset("Engine.Actor.Owner");
        oWep = PropOffset("Engine.Pawn.weapon");
        oCtrl = PropOffset("Engine.Pawn.Controller");
        oGrabber = PropOffset("TransGame.TnThrowableDestructibleActor._Grabber");
        if (oGrabber < 0) oGrabber = PropOffset("TransGame.TnExplodeAfterGrabSpawnedChunk._Grabber");
    }
    static uintptr_t s_destCls = 0, s_destWorld = 0;
    static uint32_t s_destCnt = 0;
    static DWORD s_destTry = 0;
    if (!s_destCls || !IsLiveObject(s_destCls)) {
        uintptr_t w = World();
        uint32_t oc = ObjCount();
        DWORD now = GetTickCount();
        if (w != s_destWorld || (oc > s_destCnt + 5000u && (!s_destTry || now - s_destTry >= 5000u))) {
            s_destWorld = w; s_destCnt = oc; s_destTry = now;
            s_destCls = FindObject("TransGame.TnDestructibleActor");
        }
    }
    bool ok = false;
    uintptr_t wep = (oWep > 0) ? ReadU32(pawn + oWep) : 0;
    uintptr_t ctrl = (oCtrl > 0) ? ReadU32(pawn + oCtrl) : 0;
    auto matchesSelf = [&](uintptr_t p) {
        return p != 0 && (p == pawn || (wep && p == wep) || (ctrl && p == ctrl));
    };
    uintptr_t curB = actor, curO = actor;
    for (int hop = 0; hop < 3; ++hop) {
        uintptr_t b = (oBase > 0 && curB) ? ReadU32(curB + oBase, &ok) : 0;
        if (!ok) b = 0;
        uintptr_t o = (oOwner > 0 && curO) ? ReadU32(curO + oOwner, &ok) : 0;
        if (!ok) o = 0;
        if (matchesSelf(b) || matchesSelf(o)) return true;
        curB = (b && IsLiveObject(b)) ? b : 0;
        curO = (o && IsLiveObject(o)) ? o : 0;
        if (!curB && !curO) break;
    }
    if (oAtt > 0 && s_destCls && IsA(actor, s_destCls) && ReadU32(actor + oAtt, &ok) == pawn && ok) return true;
    if (oGrabber > 0 && IsThrowableCanisterActor(actor) && ReadU32(actor + oGrabber, &ok) == pawn && ok) return true;
    return false;
}

static bool IsThrowableCanisterActor(uintptr_t actor)
{
    if (!actor || !Alive(actor)) return false;
    static uintptr_t s_throwCls = 0, s_throwWorld = 0;
    static uint32_t s_throwCnt = 0;
    static DWORD s_throwTry = 0;
    if (!s_throwCls || !IsLiveObject(s_throwCls)) {
        uintptr_t w = World();
        uint32_t oc = ObjCount();
        DWORD now = GetTickCount();
        if (w != s_throwWorld || (oc > s_throwCnt + 5000u && (!s_throwTry || now - s_throwTry >= 5000u))) {
            s_throwWorld = w; s_throwCnt = oc; s_throwTry = now;
            s_throwCls = FindObject("TransGame.TnThrowableDestructibleActor");
        }
    }
    static uintptr_t s_cidCls[0x2000] = {};
    static int8_t s_cidThrow[0x2000] = {};
    bool ok = false;
    uint32_t hdr = ReadU32(actor + 0x14, &ok);
    if (!ok) return false;
    uint16_t cid = (uint16_t)(hdr & 0x1FFFu);
    uintptr_t c = ClassByIdFast(cid);
    if (!c) c = ObjClass(actor);
    if (!c) return false;
    if (s_cidCls[cid] != c) {
        bool isT = (s_throwCls && IsA(actor, s_throwCls));
        if (!isT) {
            char cn[96] = "";
            isT = ObjName(c, cn, sizeof cn) &&
                  (strstr(cn, "TnThrowable") != nullptr ||
                   strstr(cn, "ExplodeAfterGrab") != nullptr ||
                   strstr(cn, "DelayedGrabDestructible") != nullptr);
        }
        s_cidThrow[cid] = isT ? 1 : 0;
        s_cidCls[cid] = c;
    }
    return s_cidThrow[cid] == 1;
}

static bool IsExplosiveGrabCanister(uintptr_t actor)
{
    if (!actor || !Alive(actor)) return false;
    if (IsThrowableCanisterActor(actor)) return true;
    struct CacheEntry { uintptr_t cls; int8_t res; };
    static std::unordered_map<uintptr_t, CacheEntry> s_cache;
    static std::unordered_map<uintptr_t, int> s_bpDirOff, s_dcOff, s_bpCompOff;
    uintptr_t cls = ObjClass(actor);
    auto hit = s_cache.find(actor);
    if (hit != s_cache.end() && hit->second.cls == cls) return hit->second.res == 1;
    if (s_cache.size() > 4096) s_cache.clear();
    // NOTE: DestructibleComponent on HM_Engine.HmDestructibleActorBase is a ComponentProperty (NOT ObjectProperty)!
    auto classOff = [](std::unordered_map<uintptr_t, int>& m, uintptr_t c, const char* prop) -> int {
        if (!c) return -1;
        auto it = m.find(c);
        if (it != m.end()) return it->second;
        if (m.size() > 1024) m.clear();
        int off = EngineFindPropOnClass(c, prop, nullptr);
        m[c] = off;
        return off;
    };
    bool res = false;
    char matchedBp[160] = "";
    static int oBpDirect = -2, oDc = -2, oBpComp = -2;
    if (oBpDirect == -2) {
        oBpDirect = PropOffset("HM_Engine.HmDestructibleActorBase._DestructibleBlueprint");
        oDc = PropOffset("HM_Engine.HmDestructibleActorBase.DestructibleComponent");
        if (oDc < 0) oDc = PropOffset("HM_Engine.HmDestructibleActor._DestructibleComponent");
        if (oDc < 0) oDc = PropOffset("TransGame.TnDestructibleActor.DestructibleComponent");
        oBpComp = PropOffset("HM_Engine.HmDestructibleComponent.Blueprint");
        Log("pull: canister prop offsets: _DestructibleBlueprint +%X, DestructibleComponent +%X, Blueprint +%X",
            oBpDirect, oDc, oBpComp);
    }
    auto matchName = [](const char* s) -> bool {
        return ContainsCIPull(s, "Canister") || ContainsCIPull(s, "Barrel") ||
               ContainsCIPull(s, "Energon") || ContainsCIPull(s, "Grab_DSYS") ||
               ContainsCIPull(s, "Explod") || ContainsCIPull(s, "Bomb");
    };
    uintptr_t bp = (oBpDirect > 0) ? ReadU32(actor + oBpDirect) : 0;
    if (!bp && cls) {
        int off = classOff(s_bpDirOff, cls, "DestructibleBlueprint");
        if (off > 0) bp = ReadU32(actor + off);
    }
    if (!bp) {
        uintptr_t dc = (oDc > 0) ? ReadU32(actor + oDc) : 0;
        if (!dc && cls) {
            int off = classOff(s_dcOff, cls, "DestructibleComponent");
            if (off > 0) dc = ReadU32(actor + off);
        }
        if (dc && IsLiveObject(dc)) {
            bp = (oBpComp > 0) ? ReadU32(dc + oBpComp) : 0;
            if (!bp) {
                int bo = classOff(s_bpCompOff, ObjClass(dc), "Blueprint");
                if (bo > 0) bp = ReadU32(dc + bo);
            }
        }
    }
    if (bp && IsLiveObject(bp)) {
        ObjPath(bp, matchedBp, sizeof matchedBp);
        if (matchName(matchedBp)) res = true;
    }
    if (!res) {
        char nm[160] = "";
        ObjPath(actor, nm, sizeof nm);
        if (matchName(nm)) { res = true; strcpy_s(matchedBp, nm); }
    }
    if (res) {
        static std::unordered_map<uintptr_t, bool> s_loggedBp;
        uintptr_t key = bp ? bp : cls;
        if (s_loggedBp.find(key) == s_loggedBp.end()) {
            s_loggedBp[key] = true;
            char cn[96] = "?"; ClassName(actor, cn, sizeof cn);
            Log("pull: detected explosive grab canister %s %08X (bp=%s)", cn, (unsigned)actor, matchedBp[0] ? matchedBp : "-");
        }
    }
    s_cache[actor] = { cls, res ? (int8_t)1 : (int8_t)0 };
    return res;
}

static void SetThrowableArmed(uintptr_t actor, bool canDamageAndNotify, bool markThrown)
{
    if (!actor || !Alive(actor)) return;
    static int oThrown = -2, oCanExp = -2, oCanDmg = -2, oNotifyRB = -2, oColComp = -2, oComps = -2;
    static uint32_t mThrown = 0, mCanExp = 0, mCanDmg = 0, mNotifyRB = 0;
    if (oThrown == -2) {
        oThrown = PropOffset("TransGame.TnThrowableDestructibleActor._Thrown", &mThrown);
        if (oThrown < 0) {
            uintptr_t tc = FindObject("TransGame.TnThrowableDestructibleActor");
            if (tc) oThrown = EngineFindPropOnClass(tc, "Thrown", "BoolProperty");
            if (!mThrown) mThrown = 1;
        }
        oCanExp = PropOffset("TransGame.TnExplodeAfterGrabSpawnedChunk._CanExplode", &mCanExp);
        if (oCanExp < 0) oCanExp = PropOffset("TransGame.TnThrowableDestructibleActor._CanExplode", &mCanExp);
        oCanDmg = PropOffset("Engine.Actor.bCanBeDamaged", &mCanDmg);
        oNotifyRB = PropOffset("Engine.PrimitiveComponent.bNotifyRigidBodyCollision", &mNotifyRB);
        oColComp = PropOffset("Engine.Actor.CollisionComponent");
        oComps = PropOffset("Engine.Actor.Components");
        Log("pull: canister arming offsets _Thrown+%X/%X _CanExplode+%X/%X bCanBeDamaged+%X/%X bNotifyRB+%X/%X col+%X comps+%X",
            oThrown, mThrown, oCanExp, mCanExp, oCanDmg, mCanDmg, oNotifyRB, mNotifyRB, oColComp, oComps);
    }
    if (oThrown > 0 && mThrown) {
        bool ok = false;
        uint32_t v = ReadU32(actor + oThrown, &ok);
        if (ok) *(volatile uint32_t*)(actor + oThrown) = markThrown ? (v | mThrown) : (v & ~mThrown);
    }
    if (oCanExp > 0 && mCanExp) {
        bool ok = false;
        uint32_t v = ReadU32(actor + oCanExp, &ok);
        if (ok) *(volatile uint32_t*)(actor + oCanExp) = markThrown ? (v | mCanExp) : (v & ~mCanExp);
    }
    if (oCanDmg > 0 && mCanDmg) {
        bool ok = false;
        uint32_t v = ReadU32(actor + oCanDmg, &ok);
        if (ok) *(volatile uint32_t*)(actor + oCanDmg) = canDamageAndNotify ? (v | mCanDmg) : (v & ~mCanDmg);
    }
    if (oNotifyRB > 0 && mNotifyRB) {
        static uintptr_t s_primCls = 0;
        if (!s_primCls || !IsLiveObject(s_primCls)) s_primCls = FindObject("Engine.PrimitiveComponent");
        uintptr_t seen[16] = {};
        int seenN = 0;
        auto setCompNotify = [&](uintptr_t c) {
            if (!c || !IsLiveObject(c) || !s_primCls || !IsA(c, s_primCls)) return;
            for (int i = 0; i < seenN; ++i) if (seen[i] == c) return;
            if (seenN < 16) seen[seenN++] = c;
            bool ok = false;
            uint32_t v = ReadU32(c + oNotifyRB, &ok);
            if (ok) *(volatile uint32_t*)(c + oNotifyRB) = canDamageAndNotify ? (v | mNotifyRB) : (v & ~mNotifyRB);
        };
        if (oColComp > 0) setCompNotify(ReadU32(actor + oColComp));
        if (uintptr_t rbc = FindActorRBComp(actor)) setCompNotify(rbc);
        if (oComps > 0) {
            uint32_t cArr[3] = {};
            if (Read(actor + oComps, cArr, 12) && cArr[0] >= 0x10000 && cArr[1] > 0) {
                uint32_t take = cArr[1] < 32u ? cArr[1] : 32u;
                for (uint32_t i = 0; i < take; ++i) setCompNotify(ReadU32(cArr[0] + (size_t)i * 4));
            }
        }
    }
}

static void MarkThrowableThrown(uintptr_t actor)
{
    SetThrowableArmed(actor, true, true);
}

// Thread-safe HIGGS/VRIK held-hand surface alignment + finger wrap exported to body.cpp
struct SharedHeldPose {
    bool active = false;
    float surfNW[3] = { 0, 0, 0 };
    float curl[4] = { 0.72f, 0.72f, 0.72f, 0.50f };
    float palmPadUU = 0.0f;
};
static std::mutex g_heldPoseMutex;
static SharedHeldPose g_heldPoseShared[2];

static void SetSharedHeldPose(int h, bool active, const float surfNW[3], const float curl[4], float palmPadUU)
{
    if (h != 0 && h != 1) return;
    std::lock_guard<std::mutex> lock(g_heldPoseMutex);
    auto& s = g_heldPoseShared[h];
    s.active = active;
    if (active) {
        if (surfNW) { s.surfNW[0] = surfNW[0]; s.surfNW[1] = surfNW[1]; s.surfNW[2] = surfNW[2]; }
        else { s.surfNW[0] = s.surfNW[1] = s.surfNW[2] = 0.0f; }
        if (curl) { for (int k = 0; k < 4; ++k) s.curl[k] = curl[k]; }
        s.palmPadUU = palmPadUU;
    }
}

bool PullHeldHandPose(int hand, float outSurfNWorld[3], float outCurl[4], float& outPalmPadUU)
{
    if (hand != 0 && hand != 1) return false;
    std::lock_guard<std::mutex> lock(g_heldPoseMutex);
    const auto& s = g_heldPoseShared[hand];
    if (!s.active) return false;
    if (outSurfNWorld) { outSurfNWorld[0] = s.surfNW[0]; outSurfNWorld[1] = s.surfNW[1]; outSurfNWorld[2] = s.surfNW[2]; }
    if (outCurl) { for (int k = 0; k < 4; ++k) outCurl[k] = s.curl[k]; }
    outPalmPadUU = s.palmPadUU;
    return true;
}

// Thread-safe per-hand grab vs rip-off hover highlight exported to camera.cpp -> vr.cpp
struct SharedHoverHint {
    bool active = false;
    int kind = kHintNone;
    float posW[3] = {};
    float normW[3] = {};
    float radUU = 18.0f;
    DWORD tick = 0;
};
static std::mutex g_hoverHintMutex;
static SharedHoverHint g_hoverHintShared[2];

static void SetSharedHoverHint(int h, int kind, const Vec3f& posW, const Vec3f& normW, float radUU)
{
    if (h != 0 && h != 1) return;
    std::lock_guard<std::mutex> lock(g_hoverHintMutex);
    auto& s = g_hoverHintShared[h];
    if (kind == kHintNone) { s.active = false; s.kind = kHintNone; return; }
    s.active = true;
    s.kind = kind;
    s.posW[0] = posW.x; s.posW[1] = posW.y; s.posW[2] = posW.z;
    s.normW[0] = normW.x; s.normW[1] = normW.y; s.normW[2] = normW.z;
    s.radUU = radUU;
    s.tick = GetTickCount();
}

bool PullHoverHintWorld(int hand, int& outKind, float outPosW[3], float outNormW[3], float& outRadUU)
{
    if (hand != 0 && hand != 1) return false;
    std::lock_guard<std::mutex> lock(g_hoverHintMutex);
    const auto& s = g_hoverHintShared[hand];
    if (!s.active || GetTickCount() - s.tick > 250u) return false;
    outKind = s.kind;
    if (outPosW) { outPosW[0] = s.posW[0]; outPosW[1] = s.posW[1]; outPosW[2] = s.posW[2]; }
    if (outNormW) { outNormW[0] = s.normW[0]; outNormW[1] = s.normW[1]; outNormW[2] = s.normW[2]; }
    outRadUU = s.radUU;
    return true;
}

// Deferred pawn-collision restoration queue (prevents thrown objects from bumping player capsule at release frame,
// while immediately allowing full impact with enemies & world geometry!)
struct DeferredColRestore {
    SavedActorCollision col;
    DWORD at = 0;
    DWORD minDelayMs = 160;
    float safeR = 140.0f;
};
static DeferredColRestore g_colRestore[12];

static void ClearDeferredColRestoreAll()
{
    for (auto& d : g_colRestore) d = {};
}

static Vec3f ClampHeldMpHunterSafePos(uintptr_t bossPawn, uintptr_t hunterPawn, const Vec3f& wantPos, const Vec3f& palmPos, float safeRad = 44.0f)
{
    Vec3f p = wantPos;
    Vec3f anchor = palmPos;
    Vec3f bossLoc = {};
    if (bossPawn && ActorLocation(bossPawn, bossLoc)) {
        anchor = { bossLoc.x, bossLoc.y, fminf(fmaxf(wantPos.z, bossLoc.z - 80.0f), bossLoc.z + 240.0f) };
    }
    float sa[3] = { anchor.x, anchor.y, anchor.z };
    float sb[3] = { p.x, p.y, p.z };
    float hitP[3] = {}, hitN[3] = {};
    float ht = 1.0f;
    uintptr_t hitA = 0;
    auto isIgnorableHit = [&](uintptr_t ha) -> bool {
        return ha && (ha == bossPawn || ha == hunterPawn || BrutKindOf(ha) != 0 || BodyIsArmorChunkActor(ha));
    };
    if (WorldWallSweep(bossPawn ? bossPawn : hunterPawn, sa, sb, safeRad, hitP, hitN, &ht, &hitA) &&
        !isIgnorableHit(hitA)) {
        p = { hitP[0] + hitN[0] * 10.0f, hitP[1] + hitN[1] * 10.0f, hitP[2] + hitN[2] * 10.0f };
    }
    // Keep away from floor and ceiling geometry
    float floorTop[3] = { p.x, p.y, p.z + 40.0f }, floorBot[3] = { p.x, p.y, p.z - 85.0f };
    if (WorldLineHit(hunterPawn ? hunterPawn : bossPawn, floorTop, floorBot, hitP, &hitA, 0x2286u) &&
        !isIgnorableHit(hitA)) {
        p.z = fmaxf(p.z, hitP[2] + 54.0f);
    }
    float ceilTop[3] = { p.x, p.y, p.z + 85.0f };
    if (WorldLineHit(hunterPawn ? hunterPawn : bossPawn, floorTop, ceilTop, hitP, &hitA, 0x2286u) &&
        !isIgnorableHit(hitA)) {
        p.z = fminf(p.z, hitP[2] - 60.0f);
    }
    return p;
}

struct MpVehiclePhysEntry {
    uintptr_t pawn = 0;
    uint8_t lastValidPhys = 10;
    bool wasVehicle = false;
};
static MpVehiclePhysEntry g_mpVehPhys[8] = {};

static void RememberMpVehiclePhys(uintptr_t pawn, uint8_t phys, bool isVeh)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    if (phys == 0 && !isVeh) return;
    const uint8_t savePhys = (phys != 0) ? phys : (isVeh ? 10 : 1);
    int freeIdx = -1;
    for (int i = 0; i < 8; ++i) {
        if (g_mpVehPhys[i].pawn == pawn) {
            if (isVeh || savePhys == 10 || g_mpVehPhys[i].lastValidPhys == 0) {
                g_mpVehPhys[i].lastValidPhys = savePhys;
            }
            g_mpVehPhys[i].wasVehicle = g_mpVehPhys[i].wasVehicle || isVeh || (savePhys == 10);
            return;
        }
        if (freeIdx < 0 && (!g_mpVehPhys[i].pawn || !IsLiveObject(g_mpVehPhys[i].pawn))) freeIdx = i;
    }
    int idx = (freeIdx >= 0) ? freeIdx : 0;
    g_mpVehPhys[idx] = { pawn, savePhys, isVeh || (savePhys == 10) };
}

static void LookupMpVehiclePhys(uintptr_t pawn, uint8_t& outPhys, bool& outVeh)
{
    for (int i = 0; i < 8; ++i) {
        if (g_mpVehPhys[i].pawn == pawn) {
            outPhys = g_mpVehPhys[i].lastValidPhys;
            outVeh = g_mpVehPhys[i].wasVehicle;
            return;
        }
    }
    outPhys = 0;
    outVeh = false;
}

static void FinalizeReleaseMpHunterSafe(uintptr_t bossPawn, SavedActorCollision& savedCol,
                                        uintptr_t hunterPawn, const Vec3f& hintPos, const Vec3f& pushVel,
                                        uint8_t savedOrigPhys = 0, bool savedWasVehicle = false)
{
    Vec3f safeP = ClampHeldMpHunterSafePos(bossPawn, hunterPawn, hintPos, hintPos, 46.0f);
    float spot[3] = { safeP.x, safeP.y, safeP.z };
    const float ext[3] = { 44.0f, 44.0f, 54.0f };
    if (EngineFindOpenSpot(ext, spot)) {
        safeP = { spot[0], spot[1], spot[2] };
    }
    MoveActor(hunterPawn, safeP, true);
    EngineRestoreActorPawnCollision(savedCol);
    savedCol = {};
    LaunchActor(hunterPawn, pushVel, nullptr);
    uint8_t cachedPhys = 0;
    bool cachedVeh = false;
    LookupMpVehiclePhys(hunterPawn, cachedPhys, cachedVeh);
    const uint8_t origPhys = savedOrigPhys ? savedOrigPhys : cachedPhys;
    const bool isVehNow = EngineIsPawnInVehicleForm(hunterPawn);
    const uint8_t targetPhys = isVehNow ? 10 : ((origPhys == 0 || origPhys == 2 || origPhys == 10) ? 2 : origPhys);
    EngineSetActorPhysics(hunterPawn, targetPhys);
    if (isVehNow) {
        EngineWakePawnVehicle(hunterPawn);
    }
}

static void DeferRestoreCollision(SavedActorCollision& col, DWORD now, DWORD minDelayMs = 160, float safeR = 140.0f)
{
    if (!col.saved || !col.actor) { col = {}; return; }
    // Replace any existing slot for same actor or take oldest/free slot
    int slot = -1;
    for (int i = 0; i < 12; ++i) {
        if (g_colRestore[i].col.actor == col.actor) { slot = i; break; }
        if (!g_colRestore[i].col.saved && slot < 0) slot = i;
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < 12; ++i) if (g_colRestore[i].at < g_colRestore[slot].at) slot = i;
        EngineRestoreActorPawnCollision(g_colRestore[slot].col);
    }
    g_colRestore[slot].col = col;
    g_colRestore[slot].at = now;
    g_colRestore[slot].minDelayMs = minDelayMs;
    g_colRestore[slot].safeR = safeR;
    col = {};
}

static bool StealDeferredColRestore(uintptr_t actor, SavedActorCollision& outCol)
{
    if (!actor) return false;
    for (int i = 0; i < 12; ++i) {
        if (g_colRestore[i].col.saved && g_colRestore[i].col.actor == actor) {
            outCol = g_colRestore[i].col;
            g_colRestore[i] = {};
            return true;
        }
    }
    return false;
}

static void TickDeferredColRestore(uintptr_t pawn, float ws, DWORD now)
{
    Vec3f pawnPos = {};
    bool haveP = pawn && ActorLocation(pawn, pawnPos);
    for (int i = 0; i < 12; ++i) {
        auto& d = g_colRestore[i];
        if (!d.col.saved) continue;
        if (!Alive(d.col.actor)) { d = {}; continue; }
        DWORD el = now - d.at;
        if (el < d.minDelayMs) continue;
        bool farEnough = (el >= 650u);
        if (!farEnough && haveP) {
            Vec3f aLoc = {};
            if (ActorLocation(d.col.actor, aLoc)) {
                float dx = aLoc.x - pawnPos.x, dy = aLoc.y - pawnPos.y;
                if (dx * dx + dy * dy >= d.safeR * d.safeR) farEnough = true;
            }
        }
        if (farEnough) {
            EngineRestoreActorPawnCollision(d.col);
            d = {};
        }
    }
}

struct HandPropGrab {
    uintptr_t actor = 0;
    uintptr_t rbComp = 0;
    int kind = 0;
    bool isRigidBody = false;
    bool isRagdoll = false;    // dead multi-body Havok ragdoll held by exact limb bone (Boneworks-style!)
    uint8_t origPhys = 0;
    bool hasOrigPhys = false;
    bool origWasVehicle = false;
    uint32_t grabBoneName = 0; // packed FName of exact grabbed ragdoll bone
    bool isStrainRip = false;
    bool isRipCatch = false;   // waiting up to 500 ms for newly ripped HmDestructibleSpawnedChunk to appear
    bool ripCatchCanister = false;
    bool isExplosive = false;
    uintptr_t sourcePedestal = 0;
    bool isDualSecondHand = false;
    float dualStartDist = 0.0f;
    bool dualOrigScaleSaved = false;
    Vec3f dualOrigScale3D = { 1.0f, 1.0f, 1.0f };
    bool dualRotSaved = false;
    Mat3 dualStartActorRot = {};
    Vec3f dualStartDir = { 0.0f, 1.0f, 0.0f };
    int dualStretchAxis = 2;
    int enemyGrabPart = 0;
    uintptr_t grabAnimSlot = 0;
    uint32_t grabAnimFN = 0;
    uint32_t grabIntroFN = 0;
    uint32_t throwAnimFN = 0;
    DWORD grabAnimNextAt = 0;
    DWORD grabAnimCheckAt = 0;
    SavedActorCollision savedCol;
    bool hasSurfPose = false;
    Vec3f localSurfN = { 0.0f, 0.0f, 0.0f };
    float fingerCurl[4] = { 0.72f, 0.72f, 0.72f, 0.50f };
    float palmPadUU = 0.0f;
    Vec3f halfExt = { 24.0f, 24.0f, 24.0f };
    Vec3f boundsOff = {};
    Vec3f prevHand = {};
    Vec3f vel = {};
    Vec3f localPos = {};       // grabbed actor/bone offset in hand space
    Mat3 localRot = {};        // grabbed actor/bone rotation in hand space
    bool hasRot = false;
    bool prevValid = false;
    Vec3f ripAnchor = {};      // world hand anchor where Strain-to-Rip-Off began
    Vec3f ripHitPos = {};
    uintptr_t ripPreExisting[64] = {};
    int ripPreN = 0;
    DWORD ripCatchUntil = 0;
    DWORD ripStartAt = 0;
    DWORD ripBuzzAt = 0;
    DWORD strainBuzzAt = 0;
    DWORD grabAt = 0;
    // Live enemy held by Grimlock / Bruticus: one torso/head/limb bone is kept in the fist (the rest of the body follows the
    // victim's held animation) instead of keeping the actor wherever it was relative to the hand.
    uintptr_t gripMesh = 0;    // the victim's SkeletalMeshComponent
    int gripBone = -1;         // ref-skeleton index of the bone held in the fist
    float gripBoneComp[3] = {}; // initial component-space bone pos captured at grab (prevents struggle feedback jitter)
    bool hasGripBoneComp = false;
    Mat3 meshRelM = {};        // mesh component axes (rotation * scale) in actor space, taken at grab time
    Vec3f meshRelT = {};       // mesh component origin in actor space
    float palmFwd = 0.0f;      // fist centre along the hand's forward axis (UU)
    Vec3f snapFrom = {};       // actor location when grabbed (blends into the fist over kGripSnapMs)
    float snapFromQ[4] = { 0, 0, 0, 1 };
    bool isPullIn = false;     // true when rigid prop/canister uses HIGGS 140 ms pull-to-palm blend
    Vec3f netHome = {};        // initial location at grab for MP prop replication
};
static const DWORD kGripSnapMs = 140;
static HandPropGrab g_handGrab[2];

// The skeletal mesh an enemy is drawn with (its current form's mesh, else Pawn.Mesh).
static uintptr_t PawnSkelMesh(uintptr_t pawn)
{
    uintptr_t comp = 0, slot = 0;
    if (EngineFindPawnAnimSlot(pawn, comp, slot) && comp && EngineSkelBoneCount(comp) > 0) return comp;
    static int oMesh = -2;
    if (oMesh == -2) oMesh = PropOffset("Engine.Pawn.Mesh");
    if (oMesh > 0) {
        uintptr_t m = ReadU32(pawn + oMesh);
        if (m && IsLiveObject(m) && EngineSkelBoneCount(m) > 0) return m;
    }
    return 0;
}

static bool PawnReadHealth(uintptr_t actor, int& outHp, int& outMax);

static bool IsHeavyUnliftableEnemy(uintptr_t actor, float bRad = 0.0f, const Vec3f* bExt = nullptr)
{
    if (!actor || !IsLiveObject(actor)) return false;
    if (bRad > 520.0f) return true;
    if (bExt && (bExt->x > 340.0f || bExt->y > 340.0f || bExt->z > 380.0f)) return true;
    auto hasHeavyTag = [](const char* h) -> bool {
        if (!h || !h[0]) return false;
        static const char* const kTags[] = {
            "Bruiser", "Leaper", "Hardshell", "Charger", "Brute", "Spider", "Walker",
            "Titan", "Guardian", "Destroyer", "Turret", "Boss", "Tank", "Insecticon",
            "Kickback", "Sharpshot", "Heavy", "Jugger", "Goliath", "Artillery",
            "Grimlock", "Bruticus", "Metroplex"
        };
        for (const char* tag : kTags) {
            size_t tl = strlen(tag);
            for (const char* p = h; *p; ++p) {
                if (_strnicmp(p, tag, tl) == 0) return true;
            }
        }
        return false;
    };
    char nm[128] = "";
    if (ObjName(actor, nm, sizeof nm) && hasHeavyTag(nm)) return true;
    if (ClassName(actor, nm, sizeof nm) && hasHeavyTag(nm)) return true;
    static int oSkel = -2;
    if (oSkel == -2) oSkel = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    if (oSkel > 0) {
        uintptr_t comp = PawnSkelMesh(actor);
        uintptr_t sk = comp ? ReadU32(comp + oSkel) : 0;
        if (sk && IsLiveObject(sk)) {
            char sn[128] = "";
            if (ObjName(sk, sn, sizeof sn) && hasHeavyTag(sn)) return true;
        }
    }
    int hp = 0, hpMax = 0;
    if (PawnReadHealth(actor, hp, hpMax) && hpMax >= 1500) return true;
    return false;
}

static bool SkelBoneWorld(const float l2w[16], const float c[3], Vec3f& out)
{
    out.x = l2w[12] + c[0] * l2w[0] + c[1] * l2w[4] + c[2] * l2w[8];
    out.y = l2w[13] + c[0] * l2w[1] + c[1] * l2w[5] + c[2] * l2w[9];
    out.z = l2w[14] + c[0] * l2w[2] + c[1] * l2w[6] + c[2] * l2w[10];
    return isfinite(out.x) && isfinite(out.y) && isfinite(out.z);
}

// Lower-case bone class for the grab tests: -1 a decorative / helper bone (horn and toe tips '*Robo*_XT', weapon, IK,
// camera, socket, root, effects), 0 the body core (spine, chest, hips, neck, head), 1 a limb.
static int GrabBoneClass(uintptr_t mesh, int i, char* lo, int cap)
{
    char nm[64] = "";
    if (!EngineSkelBoneFName(mesh, i, nm, sizeof nm) || !nm[0]) return -1;
    int k = 0;
    for (; nm[k] && k < cap - 1; ++k) lo[k] = (char)tolower((unsigned char)nm[k]);
    lo[k] = 0;
    if (strstr(lo, "robo") || strstr(lo, "cloud") || strstr(lo, "weapon") || strstr(lo, "wpn") || strstr(lo, "gun") ||
        strstr(lo, "ik") || strstr(lo, "cam") || strstr(lo, "attach") || strstr(lo, "socket") || strstr(lo, "root") ||
        strstr(lo, "fx") || (k >= 3 && strcmp(lo + k - 3, "_xt") == 0))
        return -1;
    if (strstr(lo, "thorac") || strstr(lo, "chest") || strstr(lo, "torso") || strstr(lo, "spine") ||
        strstr(lo, "lumbar") || strstr(lo, "pelvis") || strstr(lo, "hip") || strstr(lo, "body") ||
        strstr(lo, "abdomen") || strstr(lo, "neck") || strstr(lo, "head"))
        return 0;
    return 1;
}

static float PointSegDist2(const Vec3f& p, const Vec3f& a, const Vec3f& b, Vec3f* q = nullptr)
{
    float abx = b.x - a.x, aby = b.y - a.y, abz = b.z - a.z;
    float apx = p.x - a.x, apy = p.y - a.y, apz = p.z - a.z;
    float l2 = abx * abx + aby * aby + abz * abz;
    float t = l2 > 1e-6f ? (apx * abx + apy * aby + apz * abz) / l2 : 0.0f;
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    float dx = apx - abx * t, dy = apy - aby * t, dz = apz - abz * t;
    if (q) *q = { a.x + abx * t, a.y + aby * t, a.z + abz * t };
    return dx * dx + dy * dy + dz * dz;
}

// How far (UU) the nearer of two points (fingertips / palm) is from the surface of an enemy's animated body: each
// body bone is a capsule from its parent joint to its own joint, coreT thick round the spine / chest / hips / head
// and limbT round the legs and arms; decorative tips and helper bones are not part of the body. Negative inside.
// Returns -1e30 when the skeleton can't be read. outPt: the nearest point on that bone's axis; outCls: its class.
static float NearestSkelBoneDist(uintptr_t mesh, const Vec3f& a, const Vec3f& b, float coreT, float limbT,
                                 char* outName = nullptr, int cap = 0, Vec3f* outPt = nullptr, int* outCls = nullptr)
{
    if (outName && cap > 0) outName[0] = 0;
    float l2w[16];
    int n = EngineSkelBoneCount(mesh);
    if (n <= 0 || !EngineCompLocalToWorld(mesh, l2w)) return -1e30f;
    if (n > 256) n = 256;
    static Vec3f w[256];
    static signed char cls[256];
    float best = 1e30f;
    int bestI = -1;
    for (int i = 0; i < n; ++i) {
        char lo[64];
        float c[3];
        cls[i] = (signed char)GrabBoneClass(mesh, i, lo, sizeof lo);
        if (!EngineSkelBoneComp(mesh, i, c) || !SkelBoneWorld(l2w, c, w[i])) { cls[i] = -1; continue; }
        if (cls[i] < 0) continue;
        int p = EngineSkelBoneParent(mesh, i);
        const Vec3f& pa = (p >= 0 && cls[p] >= 0) ? w[p] : w[i];   // a lone joint is a sphere
        Vec3f qa, qb;
        float da = PointSegDist2(a, pa, w[i], &qa), db = PointSegDist2(b, pa, w[i], &qb);
        float s = sqrtf(da < db ? da : db) - (cls[i] == 0 ? coreT : limbT);
        if (s < best) { best = s; bestI = i; if (outPt) *outPt = da < db ? qa : qb; if (outCls) *outCls = cls[i]; }
    }
    if (bestI < 0) return -1e30f;
    if (outName && cap > 0) EngineSkelBoneFName(mesh, bestI, outName, cap);
    return best;
}

// The bone a giant's fist closes around: the torso (spine / chest / thorax) bone nearest the body's centre, else the
// neck, else the pelvis, else any core bone nearest the centre. Weapon, IK, camera and armour helper bones are skipped.
static int PickGripBone(uintptr_t mesh, const Vec3f& center, char* outName, int cap)
{
    if (outName && cap > 0) outName[0] = 0;
    float l2w[16];
    int n = EngineSkelBoneCount(mesh);
    if (n <= 0 || !EngineCompLocalToWorld(mesh, l2w)) return -1;
    int bestI[5] = { -1, -1, -1, -1, -1 };
    float bestD2[5] = { 1e30f, 1e30f, 1e30f, 1e30f, 1e30f };
    for (int i = 0; i < n; ++i) {
        char nm[64] = "";
        if (!EngineSkelBoneFName(mesh, i, nm, sizeof nm) || !nm[0]) continue;
        char lo[64];
        int k = 0;
        for (; nm[k] && k < 63; ++k) lo[k] = (char)tolower((unsigned char)nm[k]);
        lo[k] = 0;
        if (strstr(lo, "robo") || strstr(lo, "cloud") || strstr(lo, "weapon") || strstr(lo, "gun") ||
            strstr(lo, "ik") || strstr(lo, "cam") || strstr(lo, "attach") || strstr(lo, "socket") ||
            strstr(lo, "root") || strstr(lo, "fx") || strstr(lo, "jet") || strstr(lo, "wing"))
            continue;
        // chest first (Swarmer: C_Spine02_Thoracic01_XB), then the other spine / belly bones, then the hips, then
        // the neck / head (a 'Spine03_Head' bone is a head, not a torso), then anything else
        int cls = 4;
        if (strstr(lo, "thorac") || strstr(lo, "chest") || strstr(lo, "torso"))
            cls = 0;
        else if (strstr(lo, "head") || strstr(lo, "neck"))
            cls = 3;
        else if (strstr(lo, "pelvis") || strstr(lo, "hip"))
            cls = 2;
        else if (strstr(lo, "spine") || strstr(lo, "lumbar") || strstr(lo, "body") || strstr(lo, "abdomen"))
            cls = 1;
        float c[3];
        Vec3f w;
        if (!EngineSkelBoneComp(mesh, i, c) || !SkelBoneWorld(l2w, c, w)) continue;
        float d2 = (w.x - center.x) * (w.x - center.x) + (w.y - center.y) * (w.y - center.y) +
                   (w.z - center.z) * (w.z - center.z);
        if (d2 < bestD2[cls]) { bestD2[cls] = d2; bestI[cls] = i; }
    }
    for (int cls = 0; cls < 5; ++cls) {
        if (bestI[cls] >= 0) {
            if (outName && cap > 0) EngineSkelBoneFName(mesh, bestI[cls], outName, cap);
            return bestI[cls];
        }
    }
    return -1;
}

enum EnemyGrabPart { kPartTorso = 0, kPartHead = 1, kPartLeftArm = 2, kPartRightArm = 3, kPartLeg = 4 };
static const char* EnemyPartLabel(int part)
{
    switch (part) {
    case kPartHead: return "HEAD";
    case kPartLeftArm: return "L_ARM";
    case kPartRightArm: return "R_ARM";
    case kPartLeg: return "LEG";
    default: return "TORSO";
    }
}

// Anatomical part-specific bone targeting for live enemies: selects the exact bone (Head, Left/Right Arm, Leg, or
// Torso) closest to the player's palm or forward reach ray so VR players can intentionally snatch heads, limbs, or torsos!
static int PickTargetedEnemyBone(uintptr_t mesh, const Vec3f& handPt, const Vec3f& hp, const Vec3f& handFwd,
                                 float ws, EnemyGrabPart& outPart, Vec3f& outBoneW, char* outName, int cap)
{
    outPart = kPartTorso;
    outBoneW = handPt;
    if (outName && cap > 0) outName[0] = 0;
    float l2w[16] = {};
    int n = EngineSkelBoneCount(mesh);
    if (n <= 0 || !EngineCompLocalToWorld(mesh, l2w)) return -1;
    if (n > 256) n = 256;
    const Vec3f rayEnd = { hp.x + handFwd.x * (1.35f * ws), hp.y + handFwd.y * (1.35f * ws), hp.z + handFwd.z * (1.35f * ws) };
    int bestI = -1;
    EnemyGrabPart bestP = kPartTorso;
    Vec3f bestW = handPt;
    float bestScore = 1e30f;
    for (int i = 0; i < n; ++i) {
        char lo[64] = "";
        int cls = GrabBoneClass(mesh, i, lo, sizeof lo);
        if (cls < 0) continue;
        float c[3] = {};
        Vec3f w = {};
        if (!EngineSkelBoneComp(mesh, i, c) || !SkelBoneWorld(l2w, c, w)) continue;
        EnemyGrabPart pt = kPartTorso;
        float bonus = 0.0f;
        if (strstr(lo, "head") || strstr(lo, "neck") || strstr(lo, "jaw")) {
            pt = kPartHead; bonus = 0.05f * ws;
        } else if (strstr(lo, "l_arm") || strstr(lo, "l_shoul") || strstr(lo, "l_elb") || strstr(lo, "l_hand") || strstr(lo, "l_clav")) {
            pt = kPartLeftArm;
        } else if (strstr(lo, "r_arm") || strstr(lo, "r_shoul") || strstr(lo, "r_elb") || strstr(lo, "r_hand") || strstr(lo, "r_clav")) {
            pt = kPartRightArm;
        } else if (strstr(lo, "leg") || strstr(lo, "thigh") || strstr(lo, "knee") || strstr(lo, "ankle") || strstr(lo, "foot") || strstr(lo, "tail")) {
            pt = kPartLeg;
        } else if (cls == 0) {
            pt = kPartTorso; bonus = 0.04f * ws;
        }
        float dPalm = sqrtf((w.x - handPt.x) * (w.x - handPt.x) + (w.y - handPt.y) * (w.y - handPt.y) + (w.z - handPt.z) * (w.z - handPt.z));
        float dRay = sqrtf(PointSegDist2(w, hp, rayEnd));
        float score = fminf(dPalm, dRay * 0.85f + dPalm * 0.30f) - bonus;
        if (score < bestScore) {
            bestScore = score;
            bestI = i;
            bestP = pt;
            bestW = w;
        }
    }
    if (bestI >= 0) {
        outPart = bestP;
        outBoneW = bestW;
        if (outName && cap > 0) EngineSkelBoneFName(mesh, bestI, outName, cap);
    }
    return bestI;
}

// Logs a skeleton's bone names once per SkeletalMesh (to tune the grip-bone choice per enemy type).
static void LogSkelBonesOnce(uintptr_t mesh)
{
    static uintptr_t seen[24];
    static int seenN;
    static int oSkelMesh = -2;
    if (oSkelMesh == -2) oSkelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    uintptr_t sm = oSkelMesh > 0 ? ReadU32(mesh + oSkelMesh) : 0;
    if (!sm) return;
    for (int i = 0; i < seenN; ++i)
        if (seen[i] == sm) return;
    if (seenN < 24) seen[seenN++] = sm;
    char smn[96] = "?";
    ObjName(sm, smn, sizeof smn);
    int n = EngineSkelBoneCount(mesh);
    char line[900];
    int len = 0;
    line[0] = 0;
    for (int i = 0; i < n; ++i) {
        char nm[64] = "";
        EngineSkelBoneFName(mesh, i, nm, sizeof nm);
        int w = _snprintf_s(line + len, sizeof line - len, _TRUNCATE, "%s%d:%s", len ? " " : "", i, nm);
        if (w < 0 || len + w > 760 || i == n - 1) {
            if (w >= 0) len += w;
            Log("pull: skeleton %s (%d bones): %s", smn, n, line);
            len = 0;
            line[0] = 0;
            continue;
        }
        len += w;
    }
}
static void ComputeGripPoseHints(uintptr_t act, int kind, bool isRag, bool isExplosive, const Vec3f& bOrig,
                                 const Vec3f& bExt, const Vec3f& contactPt, const Vec3f& handPos, const Mat3& handRot,
                                 bool& outHasSurf, Vec3f& outLocalSurfN, float outCurl[4], float& outPadUU)
{
    outHasSurf = false;
    outLocalSurfN = { 0.0f, 0.0f, 1.0f };
    outPadUU = 0.0f;
    for (int k = 0; k < 4; ++k) outCurl[k] = k < 3 ? 0.72f : 0.50f;
    if (kind == kBrutEnemy && !isRag) return;

    Vec3f nW = {};
    if (isExplosive || isRag) {
        // Cylindrical canister or limb: radial vector from bone/center toward hand palm
        nW = { handPos.x - contactPt.x, handPos.y - contactPt.y, handPos.z - contactPt.z };
    } else {
        // Debris chunk or prop: nearest AABB face normal (or clamped-point-to-hand normal if hand sits just outside)
        nW = { handPos.x - contactPt.x, handPos.y - contactPt.y, handPos.z - contactPt.z };
        const float n2 = nW.x * nW.x + nW.y * nW.y + nW.z * nW.z;
        if (n2 < 1e-2f) {
            const float dx = bExt.x - fabsf(handPos.x - bOrig.x);
            const float dy = bExt.y - fabsf(handPos.y - bOrig.y);
            const float dz = bExt.z - fabsf(handPos.z - bOrig.z);
            if (dx <= dy && dx <= dz) nW = { (handPos.x >= bOrig.x) ? 1.0f : -1.0f, 0.0f, 0.0f };
            else if (dy <= dz)        nW = { 0.0f, (handPos.y >= bOrig.y) ? 1.0f : -1.0f, 0.0f };
            else                      nW = { 0.0f, 0.0f, (handPos.z >= bOrig.z) ? 1.0f : -1.0f };
        }
    }
    float nl = sqrtf(nW.x * nW.x + nW.y * nW.y + nW.z * nW.z);
    if (nl < 1e-3f) return;
    nW = { nW.x / nl, nW.y / nl, nW.z / nl };
    Mat3 hInv = Transpose3(handRot);
    Vec3 locN = Mul(hInv, Vec3{ nW.x, nW.y, nW.z });
    outHasSurf = true;
    outLocalSurfN = { locN.x, locN.y, locN.z };

    // Thickness-adaptive finger wrap (HIGGS / VRIK style): thick beams & blocks open the fingers slightly wider,
    // cylindrical canisters and limbs wrap tighter with thumb opposing index.
    float minE = fminf(bExt.x, fminf(bExt.y, bExt.z));
    if (isExplosive) {
        outCurl[0] = 0.78f; outCurl[1] = 0.80f; outCurl[2] = 0.78f; outCurl[3] = 0.56f;
        outPadUU = 8.0f;
    } else if (isRag) {
        outCurl[0] = 0.84f; outCurl[1] = 0.86f; outCurl[2] = 0.82f; outCurl[3] = 0.62f;
        outPadUU = 5.0f;
    } else {
        float tight = 1.0f - fminf(fmaxf((minE - 12.0f) / 48.0f, 0.0f), 1.0f) * 0.36f;
        outCurl[0] = 0.82f * tight;
        outCurl[1] = 0.80f * tight;
        outCurl[2] = 0.76f * tight;
        outCurl[3] = 0.56f * tight;
        outPadUU = 6.0f;
    }
}

static volatile bool g_canGrabProp[2];

struct ThrownObj {
    uintptr_t actor;
    uintptr_t rbComp;
    int kind;
    bool bruticus;
    bool isRigidBody;
    bool isRagdoll;
    bool isExplosive;
    bool armed;
    int bounces;
    float gravity;
    Vec3f halfExt, boundsOff;
    Vec3f pos, vel, angVel;
    Vec3f lastVel;
    float lastSpd;
    DWORD at;
    DWORD lowMoveAt;
    float launchSpd;   // |vel| at release: a plain drop (0) must not hit as hard as a throw
    Vec3f releasePos;
    uintptr_t sourcePedestal;
    bool netSync;
};
static ThrownObj g_thrown[8];

// Ends a thrown entry. RB objects get their normal gravity back. A live NPC that flew the swept arc with PHYS_None
// gets PHYS_Falling, no leftover velocity and an upright rotation (the arc spins pitch/roll), so it never stays frozen
// in mid-air (the 6.5 s timeout and a full slot table used to drop it with PHYS_None) or lands tilted.
struct ThrownEnemyWatch {
    uintptr_t actor;
    bool bruticus;
    DWORD landedAt;
    DWORD lastMovedAt;
    DWORD backInCombatSince;
    Vec3f releasePos;
    Vec3f lastPos;
};
static ThrownEnemyWatch g_thrownWatch[16] = {};

static bool ReadWorldKillZ(uintptr_t pawn, float& outKillZ)
{
    static int s_wiOff = -2, s_kzOff = -2;
    if (s_wiOff == -2) {
        s_wiOff = PropOffset("Engine.Actor.WorldInfo");
        s_kzOff = PropOffset("Engine.WorldInfo.KillZ");
    }
    if (s_wiOff < 0 || s_kzOff < 0 || !pawn) return false;
    uintptr_t wi = ReadU32(pawn + s_wiOff);
    if (!wi || !IsLiveObject(wi)) return false;
    float kz = 0.0f;
    if (!ReadMem(wi + s_kzOff, &kz, 4) || !isfinite(kz)) return false;
    outKillZ = kz;
    return true;
}

static void KillOobThrownEnemy(uintptr_t pawn, uintptr_t target, const Vec3f& pos, const char* why)
{
    if (!pawn || !target || EngineIsMultiplayer(pawn)) return;
    if (!Alive(target) || PawnIsDead(target) || IsFriendlyPawn(pawn, target) || IsMpBossHunter(pawn, target)) return;
    float hitLoc[3] = { pos.x, pos.y, pos.z };
    float zeroMom[3] = { 0.0f, 0.0f, 0.0f };
    EngineTakeDamage(target, PawnController(pawn), pawn, TargetHitComponent(target, kBrutEnemy),
                     hitLoc, zeroMom, 50000.0f, BruticusMeleeDamageType(true, false));
    if (Alive(target) && !PawnIsDead(target)) {
        static uintptr_t s_fnSuicide = 0;
        if (!s_fnSuicide || !IsLiveObject(s_fnSuicide)) s_fnSuicide = FindObject("Engine.Pawn.Suicide");
        if (s_fnSuicide) EngineProcessEvent(target, s_fnSuicide, nullptr);
    }
    if (Alive(target) && !PawnIsDead(target)) {
        static uintptr_t s_fnFell = 0, s_dmgFell = 0;
        if (!s_fnFell || !IsLiveObject(s_fnFell)) s_fnFell = FindObject("Engine.Actor.FellOutOfWorld");
        if (!s_dmgFell || !IsLiveObject(s_dmgFell)) s_dmgFell = FindObject("Engine.DmgType_Fell");
        if (s_fnFell) {
            uint32_t parm = (uint32_t)s_dmgFell;
            EngineProcessEvent(target, s_fnFell, &parm);
        }
    }
    Log("pull: killed OOB/stuck thrown enemy %08X (%s) to prevent softlock", (unsigned)target, why ? why : "oob");
}

static void WatchThrownEnemy(uintptr_t actor, bool bruticus, const Vec3f& releasePos, const Vec3f& curPos, DWORD now)
{
    if (!actor) return;
    int slot = -1;
    DWORD oldestAt = 0xFFFFFFFFu;
    int oldestIdx = 0;
    for (int i = 0; i < 16; ++i) {
        if (g_thrownWatch[i].actor == actor) { slot = i; break; }
        if (!g_thrownWatch[i].actor && slot < 0) slot = i;
        if (g_thrownWatch[i].landedAt < oldestAt) { oldestAt = g_thrownWatch[i].landedAt; oldestIdx = i; }
    }
    if (slot < 0) slot = oldestIdx;
    g_thrownWatch[slot] = { actor, bruticus, now, now, 0, releasePos, curPos };
}

static void ClearThrownWatchFor(uintptr_t actor)
{
    if (!actor) return;
    for (auto& w : g_thrownWatch) if (w.actor == actor) w.actor = 0;
}

static void EndThrown(ThrownObj& th)
{
    static int velOff = -2, physOff = -2;
    if (velOff == -2) velOff = PropOffset("Engine.Actor.Velocity");
    if (physOff == -2) physOff = PropOffset("Engine.Actor.physics");
    if (th.isExplosive && !th.armed && th.actor && Alive(th.actor)) {
        SetThrowableArmed(th.actor, true, false);
    }
    if (th.isRigidBody) {
        if (th.rbComp && IsLiveObject(th.rbComp)) EngineRBSetGravityFactor(th.rbComp, 1.0f, th.isRagdoll);
    } else if (th.actor && Alive(th.actor)) {
        if (velOff >= 0) {
            volatile float* v = (float*)(th.actor + velOff);
            v[0] = 0.0f; v[1] = 0.0f; v[2] = 0.0f;
        }
        if (th.kind == kBrutEnemy && !PawnIsDead(th.actor)) {
            if (physOff >= 0) *(volatile uint8_t*)(th.actor + physOff) = 2;   // PHYS_Falling
            int r[3] = {};
            if (ReadActorRot(th.actor, r) && (r[0] || r[2])) {
                r[0] = 0; r[2] = 0;
                WriteActorRot(th.actor, r);
            }
        }
        if (th.netSync) {
            Vec3f cPos = th.pos;
            ActorLocation(th.actor, cPos);
            PublishPropState(th.actor, kVrPropSettled, th.releasePos, cPos, {}, nullptr, 0, true);
        }
    }
    if (th.actor && th.kind == kBrutEnemy && !th.isRagdoll && Alive(th.actor) && !PawnIsDead(th.actor)) {
        Vec3f cPos = th.pos;
        ActorLocation(th.actor, cPos);
        WatchThrownEnemy(th.actor, th.bruticus, th.releasePos, cPos, GetTickCount());
    }
    th.actor = 0;
}

static void ClearThrownFor(uintptr_t actor)
{
    if (!actor) return;
    for (auto& th : g_thrown)
        if (th.actor == actor) th.actor = 0;
    ClearThrownWatchFor(actor);
}

static bool IsRecentlyThrown(uintptr_t actor, DWORD windowMs = 600)
{
    if (!actor) return false;
    DWORD now = GetTickCount();
    for (const auto& th : g_thrown)
        if (th.actor == actor && now - th.at < windowMs) return true;
    return false;
}

// Bruticus remote force-pull state for loose debris chunks / ragdolls (0.55..5.5 * ws)
struct BrutChunkPull {
    uintptr_t actor = 0;
    uintptr_t rbComp = 0;
    int kind = 0;
    bool isRagdoll = false;
    int hand = -1;
    Vec3f startPos = {};
    Vec3f halfExt = {};
    float bRad = 32.0f;
    float t = 0.0f;
    float duration = 0.28f;
    DWORD startAt = 0;
};
static BrutChunkPull g_brutChunkPull;
static uintptr_t g_brutChunkMarkActor = 0;
static Vec3f g_brutChunkMarkCenter = {};
static float g_brutChunkMarkRad = 32.0f;
static DWORD g_brutChunkMarkAt = 0;

static const int kVelRingN = 32;
struct HandVelSample {
    Vec3f linVelM;
    Vec3f angVelRad;
    double tSec;
    float gripVal;
};
static struct {
    Vec3f prevWorld[2];
    Vec3f prevLocal[2];
    Mat3 prevRot[2];
    Vec3f relVel[2];
    HandVelSample ring[2][kVelRingN];
    int ringHead[2];
    bool valid[2];
    float peakGrip[2];
    double releaseOnsetSec[2];
    LARGE_INTEGER qpcFreq;
    DWORD smashAt[2];
    DWORD pushAt[2];
    DWORD shieldChopAt;
    Vec3f prevBladePts[4];
    bool prevBladeValid;
    DWORD whooshAt;
} g_brutHands;

static double PullNowSec()
{
    LONGLONG fq = PullQpf();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return fq ? ((double)t.QuadPart / (double)fq) : (GetTickCount() * 0.001);
}

static struct {
    volatile LONG pending;
    int hand;
    float dir[3];
} g_brutSwing;

static volatile LONG g_kickPending;
static std::atomic<DWORD> g_meleeCdStart[2]{ {0}, {0} };
static std::atomic<DWORD> g_meleeCdDur[2]{ {0}, {0} };
static std::atomic<DWORD> g_meleeEarlyAt[2]{ {0}, {0} };

bool PullMeleeCooldown(int hand, float& progress01, bool& earlySwing)
{
    progress01 = 1.0f;
    earlySwing = false;
    if (hand < 0 || hand > 1) return false;
    const DWORD start = g_meleeCdStart[hand].load(std::memory_order_relaxed);
    const DWORD dur = g_meleeCdDur[hand].load(std::memory_order_relaxed);
    if (!start || !dur) return false;
    const DWORD now = GetTickCount();
    const DWORD el = now - start;
    if (el >= dur) return false;
    progress01 = (float)el / (float)dur;
    const DWORD ea = g_meleeEarlyAt[hand].load(std::memory_order_relaxed);
    earlySwing = ea && (now - ea < 190);
    return true;
}

// Calibrated Half-Life: Alyx / Boneworks release-window throw physics:
// Samples true QPC-timed OpenXR wrist velocity in an 85 ms window ending at grip release onset (before fingers opening
// slows the hand), adds capped wrist whip + 35% pawn locomotion momentum, subtle overhand lift & <30% throw-cone
// ballistic precision assist (100% pure physics parabola — zero mid-air homing!), and maps smoothly per character.
// gravOverride > 0: the gravity the thrown thing really flies with (pickups), for the ballistic target assist.
static void ComputeThrowVel(int h, const Vec3f& offW, Vec3f& outLin, Vec3f& outAng, float gravOverride = 0.0f, bool isRB = false)
{
    const float ws = fmaxf(CameraWorldScale(), 50.0f);
    const double nowSec = PullNowSec();
    const double onset = g_brutHands.releaseOnsetSec[h];
    const double tEnd = (onset > 0.0 && nowSec - onset < 0.25) ? onset : (nowSec - 0.015);
    const double tStart = tEnd - 0.085;

    struct WinSample { Vec3f v; Vec3f a; float spd; float recency; };
    WinSample win[kVelRingN] = {};
    int wN = 0;
    for (int k = 0; k < kVelRingN; ++k) {
        int idx = ((g_brutHands.ringHead[h] - kVelRingN + k) % kVelRingN + kVelRingN) % kVelRingN;
        const HandVelSample& s = g_brutHands.ring[h][idx];
        if (s.tSec <= 0.0 || s.tSec < tStart || s.tSec > tEnd + 0.010) continue;
        float spd = sqrtf(s.linVelM.x * s.linVelM.x + s.linVelM.y * s.linVelM.y + s.linVelM.z * s.linVelM.z);
        float rec = fminf(fmaxf((float)((s.tSec - tStart) / fmax(tEnd - tStart, 0.01)), 0.15f), 1.0f);
        win[wN++] = { s.linVelM, s.angVelRad, spd, rec };
    }

    const float bodyYawRad = CameraBodyYawDeg() * 0.0174532925f;
    const float bodyCY = cosf(bodyYawRad), bodySY = sinf(bodyYawRad);
    auto rotLocalToWorld = [&](const Vec3f& v) -> Vec3f {
        return { v.x * bodyCY - v.y * bodySY, v.x * bodySY + v.y * bodyCY, v.z };
    };
    auto rotWorldToLocal = [&](const Vec3f& v) -> Vec3f {
        return { v.x * bodyCY + v.y * bodySY, -v.x * bodySY + v.y * bodyCY, v.z };
    };

    Vec3f avgLocM = {}, avgAngLoc = {};
    if (wN > 0) {
        float vPeakM = 0.0f;
        for (int i = 0; i < wN; ++i) {
            float smSpd = win[i].spd;
            if (i + 1 < wN) smSpd = 0.5f * (win[i].spd + win[i + 1].spd);
            if (smSpd > vPeakM) vPeakM = smSpd;
        }
        if (vPeakM < 0.05f) vPeakM = win[wN - 1].spd;
        const float minKeep = vPeakM * 0.65f;
        Vec3f sumV = {}, sumA = {};
        float wSum = 0.0f;
        for (int i = 0; i < wN; ++i) {
            if (win[i].spd < minKeep) continue;
            float r = win[i].spd / fmaxf(vPeakM, 0.05f);
            float w = (r * r) * win[i].recency;
            sumV.x += win[i].v.x * w; sumV.y += win[i].v.y * w; sumV.z += win[i].v.z * w;
            sumA.x += win[i].a.x * w; sumA.y += win[i].a.y * w; sumA.z += win[i].a.z * w;
            wSum += w;
        }
        if (wSum > 1e-4f) {
            avgLocM = { sumV.x / wSum, sumV.y / wSum, sumV.z / wSum };
            avgAngLoc = { sumA.x / wSum, sumA.y / wSum, sumA.z / wSum };
        } else {
            avgLocM = win[wN - 1].v;
            avgAngLoc = win[wN - 1].a;
        }
        // Subtle capped wrist whip (<= 0.12 m lever arm, <= 6 rad/s, 35% contribution)
        Vec3f offLocM = rotWorldToLocal({ offW.x / ws, offW.y / ws, offW.z / ws });
        float oLen = sqrtf(offLocM.x * offLocM.x + offLocM.y * offLocM.y + offLocM.z * offLocM.z);
        if (oLen > 0.12f && oLen > 1e-4f) {
            float s = 0.12f / oLen;
            offLocM.x *= s; offLocM.y *= s; offLocM.z *= s;
        }
        Vec3f wClamped = avgAngLoc;
        float wLen = sqrtf(wClamped.x * wClamped.x + wClamped.y * wClamped.y + wClamped.z * wClamped.z);
        if (wLen > 6.0f && wLen > 1e-4f) {
            float s = 6.0f / wLen;
            wClamped.x *= s; wClamped.y *= s; wClamped.z *= s;
        }
        Vec3f whipM = {
            (wClamped.y * offLocM.z - wClamped.z * offLocM.y) * 0.35f,
            (wClamped.z * offLocM.x - wClamped.x * offLocM.z) * 0.35f,
            (wClamped.x * offLocM.y - wClamped.y * offLocM.x) * 0.35f
        };
        avgLocM.x += whipM.x; avgLocM.y += whipM.y; avgLocM.z += whipM.z;
    } else {
        Vec3f fbLoc = rotWorldToLocal(g_brutHands.relVel[h]);
        avgLocM = { fbLoc.x / ws, fbLoc.y / ws, fbLoc.z / ws };
    }

    Vec3f worldDirV = rotLocalToWorld(avgLocM);
    outAng = rotLocalToWorld(avgAngLoc);
    float vRealM = sqrtf(worldDirV.x * worldDirV.x + worldDirV.y * worldDirV.y + worldDirV.z * worldDirV.z);
    if (vRealM < 0.08f) {
        outLin = { worldDirV.x * ws, worldDirV.y * ws, worldDirV.z * ws };
        return;
    }
    Vec3f dir = { worldDirV.x / vRealM, worldDirV.y / vRealM, worldDirV.z / vRealM };

    // Subtle natural overhand pitch lift (+6..9 deg) + gentle horizontal throw-cone & ballistic target assist (<30%)
    float hr[3] = {}, hax[3][3] = {};
    const bool haveHead = CameraHeadPose(hr, hax);
    Vec3f headFwd = haveHead ? Vec3f{ hax[0][0], hax[0][1], hax[0][2] } : dir;
    if (vRealM >= 1.3f && headFwd.z > -0.55f && dir.z > -0.70f && dir.z < 0.55f) {
        const float liftRad = (vRealM >= 2.8f ? 4.5f : 3.5f) * 0.0174533f;
        float hXY = sqrtf(dir.x * dir.x + dir.y * dir.y);
        if (hXY > 0.25f) {
            float pitch = atan2f(dir.z, hXY) + liftRad;
            if (dir.z < 0.0f && headFwd.z > -0.15f) pitch = fmaxf(pitch, 0.06f);
            float cp = cosf(pitch), sp = sinf(pitch);
            dir = { (dir.x / hXY) * cp, (dir.y / hXY) * cp, sp };
        }
    }

    const bool isBrut = BodyIsBruticus();
    const bool isGrim = BodyIsGrimlock();
    const float maxSpd = MaxThrowSpeed();
    float outSpd = isBrut ? ((isRB ? 1380.0f : 1200.0f) * vRealM)
                 : isGrim ? ((isRB ? 960.0f : 860.0f) * vRealM)
                 : (1.85f * ws * vRealM);
    if (outSpd > maxSpd) outSpd = maxSpd;
    const float gravUU = gravOverride > 0.0f ? gravOverride : ThrowFlightGravity(ws, isRB);   // RegisterThrown's flight gravity

    // Throw assist (menu "Throw aim assist" = [Input] ThrowAssist): a throw at an enemy or destructible objective
    // you look at nudges gently toward the ballistic arc that hits it (<55% heading, elevation, and landing speed).
    bool assistLocked = false;
    if (g_cfg.throwAssist && haveHead && vRealM >= 1.10f) {
        const float D2R = 0.0174533f;
        const float dXY = sqrtf(dir.x * dir.x + dir.y * dir.y);
        const float hXY = sqrtf(headFwd.x * headFwd.x + headFwd.y * headFwd.y);
        if (dXY > 0.2f && hXY > 0.2f) {
            float dot2 = (dir.x * headFwd.x + dir.y * headFwd.y) / (dXY * hXY);
            if (dot2 > cosf(28.0f * D2R)) {
                float nx = dir.x * 0.82f + (headFwd.x / hXY * dXY) * 0.18f;
                float ny = dir.y * 0.82f + (headFwd.y / hXY * dXY) * 0.18f;
                float nl = sqrtf(nx * nx + ny * ny);
                if (nl > 1e-4f) { dir.x = (nx / nl) * dXY; dir.y = (ny / nl) * dXY; }
            }
            uintptr_t pawn = CameraFirstPersonPawn();
            float hp[3] = {}, hf[3] = {}, hrH[3] = {};
            if (pawn && HandWorld(pawn, h, hp, hf, hrH)) {
                const Vec3f handW = { hp[0] + offW.x, hp[1] + offW.y, hp[2] + offW.z };
                const float gazePitch = atan2f(headFwd.z, hXY);
                const float throwPitch = atan2f(dir.z, dXY);
                const float cos26 = cosf(26.0f * D2R);
                float bestCosOf[2] = { cos26, cos26 };          // [0] enemies, [1] destructibles/objectives
                const BrutTarget* bestOf[2] = { nullptr, nullptr };
                Vec3f bestAimOf[2] = {};
                int seen = 0, badArc = 0, offLine = 0, blocked = 0, pastHand = 0;
                char eDbg[400] = "";
                size_t eDbgLen = 0;
                int eDbgN = 0;
                const float vReach = fminf(1.35f * outSpd, maxSpd), vReach2 = vReach * vReach;
                for (int i = 0; i < g_brutNearN; ++i) {
                    const BrutTarget& bt = g_brutNear[i];
                    if ((bt.kind != kBrutEnemy && bt.kind != kBrutDestruct) || bt.isRagdoll || !Alive(bt.actor)) continue;
                    if (bt.kind == kBrutEnemy && (PawnIsDead(bt.actor) || IsFriendlyPawn(pawn, bt.actor))) continue;
                    if (g_handGrab[0].actor == bt.actor || g_handGrab[1].actor == bt.actor) continue;
                    const Vec3f toT = { bt.bOrig.x - handW.x, bt.bOrig.y - handW.y, bt.bOrig.z - handW.z };
                    const float tH = sqrtf(toT.x * toT.x + toT.y * toT.y);
                    if (tH < 1.0f) continue;
                    const float cGaze = (toT.x * headFwd.x + toT.y * headFwd.y) / (tH * hXY);
                    const float tPitch = atan2f(toT.z, tH);
                    const float rel = throwPitch - tPitch;
                    const float cH = (toT.x * dir.x + toT.y * dir.y) / (tH * dXY);
                    auto note = [&](const char* why) {
                        if (bt.kind != kBrutEnemy || eDbgN >= 5 || cGaze < 0.82f) return;
                        const int w = _snprintf_s(eDbg + eDbgLen, sizeof eDbg - eDbgLen, _TRUNCATE,
                            " %08X %.1fws gaze %.0f/%+.0f arc %+.0f throw %.0f %s;", (unsigned)bt.actor, tH / ws,
                            acosf(fminf(cGaze, 1.0f)) / D2R, (tPitch - gazePitch) / D2R, rel / D2R,
                            acosf(fmaxf(fminf(cH, 1.0f), -1.0f)) / D2R, why);
                        if (w > 0) { eDbgLen += (size_t)w; eDbgN++; }
                    };
                    if (tH < 1.2f * ws || tH * tH + toT.z * toT.z > 45.0f * 45.0f * ws * ws) { note("range"); continue; }
                    if (cGaze < cosf(20.0f * D2R)) { note("gaze"); continue; }
                    if (fabsf(gazePitch - tPitch) > 38.0f * D2R) { note("gaze pitch"); continue; }
                    seen++;
                    if (rel < -25.0f * D2R || rel > 65.0f * D2R) { badArc++; note("arc"); continue; }
                    if (vReach2 * vReach2 - gravUU * (gravUU * tH * tH + 2.0f * toT.z * vReach2) < 0.0f) {
                        badArc++; note("out of reach"); continue;
                    }
                    if (cH <= cos26) { offLine++; note("heading"); continue; }
                    const int k = bt.kind == kBrutEnemy ? 0 : 1;
                    if (cH <= bestCosOf[k]) { note("another is nearer the heading"); continue; }
                    Vec3f aimPt = bt.bOrig;
                    bool clear = LineClear(pawn, handW, bt.bOrig, bt.actor);
                    if (!clear && bt.bExt.z > 10.0f) {
                        const Vec3f topAim = { bt.bOrig.x, bt.bOrig.y, bt.bOrig.z + bt.bExt.z * 0.45f };
                        if (LineClear(pawn, handW, topAim, bt.actor)) {
                            clear = true;
                            aimPt = topAim;
                        }
                    }
                    if (!clear) {
                        const float s = 1.2f * ws / sqrtf(tH * tH + toT.z * toT.z);
                        const Vec3f from2 = { handW.x + toT.x * s, handW.y + toT.y * s, handW.z + toT.z * s };
                        clear = LineClear(pawn, from2, bt.bOrig, bt.actor);
                        if (clear) pastHand++;
                    }
                    if (!clear) { blocked++; note("blocked"); continue; }
                    note("ok");
                    bestCosOf[k] = cH; bestOf[k] = &bt; bestAimOf[k] = aimPt;
                }
                const int bk = (bestOf[0] && (!bestOf[1] || bestCosOf[0] + 0.025f >= bestCosOf[1])) ? 0 : 1;
                const BrutTarget* best = bestOf[bk];
                const float bestCos = bestCosOf[bk];
                if (best) {
                    assistLocked = true;
                    const Vec3f tgt = bestAimOf[bk];
                    const Vec3f toT = { tgt.x - handW.x, tgt.y - handW.y, tgt.z - handW.z };
                    const float tH = sqrtf(toT.x * toT.x + toT.y * toT.y);
                    const float g = gravUU;
                    const float spd0 = outSpd;
                    // heading: subtle 48% toward target center
                    float hx = (dir.x / dXY) * 0.52f + (toT.x / tH) * 0.48f;
                    float hy = (dir.y / dXY) * 0.52f + (toT.y / tH) * 0.48f;
                    const float hl = sqrtf(hx * hx + hy * hy);
                    if (hl > 1e-4f) { hx /= hl; hy /= hl; } else { hx = toT.x / tH; hy = toT.y / tH; }
                    // elevation: subtle 48% toward the ballistic arc that lands on the target
                    float e = throwPitch, eArc = throwPitch;
                    float arcSpd = spd0;
                    float V2 = arcSpd * arcSpd;
                    float disc = V2 * V2 - g * (g * tH * tH + 2.0f * toT.z * V2);
                    if (disc < 0.0f && arcSpd < vReach) {
                        arcSpd = vReach;
                        V2 = arcSpd * arcSpd;
                        disc = V2 * V2 - g * (g * tH * tH + 2.0f * toT.z * V2);
                    }
                    if (disc >= 0.0f) {
                        const float sq = sqrtf(disc);
                        const float eLo = atanf((V2 - sq) / (g * tH)), eHi = atanf((V2 + sq) / (g * tH));
                        eArc = fabsf(eLo - throwPitch) <= fabsf(eHi - throwPitch) ? eLo : eHi;
                        e = throwPitch + 0.48f * (eArc - throwPitch);
                    }
                    // speed: 55% toward exact landing speed along that elevation (never an unblended 100% jump to vReach)
                    const float ce = cosf(e), se = sinf(e);
                    const float den = 2.0f * ce * ce * (tH * (se / fmaxf(ce, 1e-3f)) - toT.z);
                    const float need = den > 1e-3f ? sqrtf(g * tH * tH / den) : 0.0f;
                    if (need > 0.55f * spd0 && need < 1.60f * spd0)
                        outSpd = fminf(spd0 + 0.55f * (need - spd0), maxSpd);
                    else if (arcSpd > spd0)
                        outSpd = fminf(spd0 + 0.55f * (arcSpd - spd0), maxSpd);
                    dir = { hx * ce, hy * ce, se };
                    Log("pull: throw assist -> %s %08X %.1f ws out, %.1f ws up: heading %.1f deg off, elevation %.1f -> %.1f "
                        "deg (its arc %s%.1f), speed %.0f -> %.0f uu/s (lands at %.0f; g %.0f; %d in view, %d traced past the hand)",
                        best->kind == kBrutEnemy ? "enemy" : "destructible", (unsigned)best->actor, tH / ws, toT.z / ws,
                        acosf(fminf(bestCos, 1.0f)) / D2R, throwPitch / D2R, e / D2R,
                        disc >= 0.0f ? "" : "out of reach, ", eArc / D2R, spd0, outSpd, need, g, seen, pastHand);
                } else {
                    Log("pull: throw assist: no target (%d in view: %d off the throw's arc or reach, %d off its heading, "
                        "%d blocked; the throw %.0f deg up)", seen, badArc, offLine, blocked, throwPitch / D2R);
                }
                if (eDbgN) Log("pull: throw assist: enemies by the gaze (ws, gaze deg/pitch, arc, off the throw):%s", eDbg);
            }
        }
    }

    float pVelXY[2] = {};
    CameraPawnHorizVel(pVelXY);
    const float carry = assistLocked ? 0.25f : 0.35f;
    outLin = {
        dir.x * outSpd + pVelXY[0] * carry,
        dir.y * outSpd + pVelXY[1] * carry,
        dir.z * outSpd
    };
}

static void RegisterThrown(uintptr_t actor, uintptr_t rbComp, int kind, bool isBrut, bool isRB, bool isRagdoll,
                           const Vec3f& halfExt, const Vec3f& boundsOff,
                           const Vec3f& pos, const Vec3f& vel, const Vec3f& angVel, float ws,
                           bool isExplosive = false, uintptr_t sourcePedestal = 0, bool netSync = false)
{
    ClearThrownFor(actor);
    DWORD now = GetTickCount();
    int slot = 0;
    for (int i = 0; i < 8; i++) {
        if (!g_thrown[i].actor) { slot = i; break; }
        if (g_thrown[i].at < g_thrown[slot].at) slot = i;
    }
    if (g_thrown[slot].actor) EndThrown(g_thrown[slot]);   // evicting the oldest in-flight entry: land it properly
    const bool isNpcOrRag = (kind == kBrutEnemy || isRagdoll);
    float grav = ThrowFlightGravity(ws, isRB && !isNpcOrRag);
    if (isRB && rbComp) {
        EngineRBSetGravityFactor(rbComp, grav / 2940.0f, isRagdoll);
    }
    Vec3f clampedAng = angVel;
    float aLen = sqrtf(clampedAng.x * clampedAng.x + clampedAng.y * clampedAng.y + clampedAng.z * clampedAng.z);
    if (aLen > 5.0f) {
        float sc = 5.0f / aLen;
        clampedAng = { clampedAng.x * sc, clampedAng.y * sc, clampedAng.z * sc };
    }
    float initSpd = sqrtf(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z);
    g_thrown[slot] = { actor, rbComp, kind, isBrut, isRB, isRagdoll, isExplosive, false, 0, grav, halfExt, boundsOff, pos, vel, clampedAng, vel, initSpd, now, 0, initSpd, pos, sourcePedestal, netSync };
}

static void PullComputeThrowVel(int h, float ox, float oy, float oz, float outLin[3], float outAng[3], float gravUU)
{
    Vec3f lv = {}, av = {};
    ComputeThrowVel(h, { ox, oy, oz }, lv, av, gravUU);
    outLin[0] = lv.x; outLin[1] = lv.y; outLin[2] = lv.z;
    outAng[0] = av.x; outAng[1] = av.y; outAng[2] = av.z;
}

static void UpdateThrownObjects(uintptr_t pawn, float ws, float dt)
{
    static int velOff = -2, physOff = -2;
    if (velOff == -2) velOff = PropOffset("Engine.Actor.Velocity");
    if (physOff == -2) physOff = PropOffset("Engine.Actor.physics");
    DWORD now = GetTickCount();
    const bool isSp = !EngineIsMultiplayer(pawn);
    Vec3f pawnPos = {};
    const bool havePawnPos = pawn && ActorLocation(pawn, pawnPos);
    float killZ = -1e9f;
    const bool hasKillZ = isSp && ReadWorldKillZ(pawn, killZ);
    for (auto& th : g_thrown) {
        if (!th.actor) continue;
        if (!Alive(th.actor) || now - th.at > 6500) {
            if (isSp && Alive(th.actor) && th.kind == kBrutEnemy && !th.isRagdoll && !PawnIsDead(th.actor)) {
                Vec3f cPos = th.pos;
                ActorLocation(th.actor, cPos);
                const bool atKillZ = hasKillZ && cPos.z <= killZ + 250.0f;
                const bool deepAbyss = (cPos.z < th.releasePos.z - (th.bruticus ? 3000.0f : 2200.0f)) &&
                                       (!havePawnPos || cPos.z < pawnPos.z - (th.bruticus ? 2600.0f : 1800.0f));
                if (atKillZ || deepAbyss) {
                    KillOobThrownEnemy(pawn, th.actor, cPos, "flight timeout OOB");
                }
            }
            EndThrown(th);
            continue;
        }
        if (isSp && th.kind == kBrutEnemy && !th.isRagdoll && !PawnIsDead(th.actor)) {
            Vec3f cPos = th.pos;
            ActorLocation(th.actor, cPos);
            const bool atKillZ = hasKillZ && cPos.z <= killZ + 250.0f;
            const bool deepAbyss = (th.vel.z < -100.0f) &&
                                   (cPos.z < th.releasePos.z - (th.bruticus ? 3000.0f : 2200.0f)) &&
                                   (!havePawnPos || cPos.z < pawnPos.z - (th.bruticus ? 2600.0f : 1800.0f));
            if (atKillZ || deepAbyss) {
                KillOobThrownEnemy(pawn, th.actor, cPos, atKillZ ? "fell to KillZ" : "fell into deep abyss");
                EndThrown(th);
                continue;
            }
        }
        // A thrown live NPC that died (impact damage) ragdolls on its own: stop steering it, or the swept arc would
        // keep forcing PHYS_None / MoveActor on the corpse and the settle step would put PHYS_Falling on a ragdoll.
        if (th.kind == kBrutEnemy && !th.isRigidBody && PawnIsDead(th.actor)) {
            th.actor = 0;
            continue;
        }
        // If either hand re-grabbed this object mid-flight, stop thrown tracking immediately
        if (g_handGrab[0].actor == th.actor || g_handGrab[1].actor == th.actor) {
            if (th.isRigidBody && th.rbComp && IsLiveObject(th.rbComp))
                EngineRBSetGravityFactor(th.rbComp, 1.0f, th.isRagdoll);
            th.actor = 0;
            continue;
        }
        Vec3f prev = th.pos;
        Vec3f cur = prev;
        bool impacted = false;
        float hitPos[3] = { cur.x, cur.y, cur.z };
        float hitN[3] = { 0.0f, 0.0f, 1.0f };
        uintptr_t hitActor = 0;

        if (th.isRigidBody) {
            // Native Havok PHYS_RigidBody flight:
            // Gravity is handled natively inside Havok via m_gravityFactor (set once in RegisterThrown and NEVER reset
            // on bounce/timeout -> NO 0.11g moon-float and NO per-frame velocity overwrite mid-air freezes!).
            if (!ActorLocation(th.actor, cur)) { th.actor = 0; continue; }
            const DWORD flightMs = now - th.at;
            const float fdx = cur.x - th.releasePos.x, fdy = cur.y - th.releasePos.y, fdz = cur.z - th.releasePos.z;
            const float flightDist = sqrtf(fdx * fdx + fdy * fdy + fdz * fdz);
            if (th.isExplosive && !th.armed && th.launchSpd >= 450.0f &&
                flightMs >= 50u && flightDist >= 0.25f * ws) {
                th.armed = true;
                SetThrowableArmed(th.actor, true, true);
                Log("pull: explosive canister %08X armed in flight (t=%ums, dist=%.2f ws, launchSpd=%.0f)",
                    (unsigned)th.actor, (unsigned)flightMs, flightDist / fmaxf(ws, 1.0f), th.launchSpd);
            }
            uintptr_t rbc = (th.rbComp && IsLiveObject(th.rbComp) && ObjClass(th.rbComp)) ? th.rbComp : FindActorRBComp(th.actor);
            float dx = cur.x - prev.x, dy = cur.y - prev.y, dz = cur.z - prev.z;
            float moveD = sqrtf(dx * dx + dy * dy + dz * dz);
            float estSpd = dt > 0.001f ? (moveD / dt) : 0.0f;
            const float objR = fminf(fmaxf(fmaxf(th.halfExt.x, th.halfExt.y), th.halfExt.z), 0.45f * ws);
            const float objSweepR = fminf(fmaxf(objR * 0.55f, 12.0f), 0.25f * ws);
            // The chunk's first contact with the floor / a wall splashes enemies next to it (ThrowGroundSplash), once;
            // a plain drop (launch speed ~0) is too slow for it.
            auto rbLandSplash = [&](const float at[3], const Vec3f& v) {
                if (th.bounces || th.isRagdoll || th.isExplosive) return;
                th.bounces = 1;
                const float vs = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
                const float dmgSpd = fminf(vs, th.launchSpd * 1.15f + 150.0f);
                if (vs < 1.0f || dmgSpd <= (th.bruticus ? 500.0f : 360.0f)) return;
                const float dmg = th.bruticus ? 2500.0f : fminf(fmaxf(dmgSpd * 0.13f, 110.0f), 420.0f);
                ThrowGroundSplash(pawn, ws, th.bruticus, th.actor, at, dmg, { v.x / vs, v.y / vs, v.z / vs }, "chunk");
            };
            auto detonateCanister = [&](const float at[3], const Vec3f& d, uintptr_t hitAct, const char* reason, float spdNow) {
                SetThrowableArmed(th.actor, true, true);
                float mom[3] = { d.x * 65000.0f, d.y * 65000.0f, d.z * 65000.0f };
                EngineTakeDamage(th.actor, PawnController(pawn), pawn, TargetHitComponent(th.actor, kBrutChunk),
                    at, mom, 1500.0f, BruticusMeleeDamageType(false, false));
                Log("pull: explosive canister %08X detonated (%s %08X, flight=%ums dist=%.2f ws spd=%.0f)",
                    (unsigned)th.actor, reason ? reason : "impact", (unsigned)hitAct,
                    (unsigned)flightMs, flightDist / fmaxf(ws, 1.0f), spdNow);
            };

            // Software-CCD floor/wall tunnel guard: only trigger on fast airborne throws (never during settled rest!)
            if (!th.isRagdoll && rbc && (estSpd > 650.0f || th.isExplosive) && moveD > 6.0f) {
                float pa[3] = { prev.x + th.boundsOff.x, prev.y + th.boundsOff.y, prev.z + th.boundsOff.z };
                float pb[3] = { cur.x + th.boundsOff.x, cur.y + th.boundsOff.y, cur.z + th.boundsOff.z };
                float wHitP[3] = {}, wHitN[3] = {}, wHitT = 1.0f;
                uintptr_t wHitA = 0;
                if (WorldProjectileSweep(th.actor, pa, pb, objSweepR, wHitP, wHitN, &wHitT, &wHitA, true) &&
                    wHitT > 0.01f && wHitT < 0.96f && wHitA && wHitA != pawn && wHitA != th.actor &&
                    !IsActorAttachedToPawn(wHitA, pawn) && (!th.sourcePedestal || wHitA != th.sourcePedestal)) {
                    const int wKind = BrutKindOf(wHitA);
                    if (wKind == kBrutDestruct || (wKind == kBrutEnemy && !PawnIsDead(wHitA) && !IsFriendlyPawn(pawn, wHitA))) {
                        if (now - th.at > 20 && fmaxf(estSpd, th.lastSpd) > (th.bruticus ? 450.0f : 280.0f)) {
                            memcpy(hitPos, wHitP, 12);
                            hitActor = wHitA;
                            impacted = true;
                        }
                    } else if (th.isExplosive && th.launchSpd >= 450.0f && flightMs >= 45u && flightDist >= 0.25f * ws && fmaxf(estSpd, th.lastSpd) > 350.0f) {
                        float invD = 1.0f / fmaxf(moveD, 1.0f);
                        detonateCanister(wHitP, Vec3f{ dx * invD, dy * invD, dz * invD }, wHitA, "world", fmaxf(estSpd, th.lastSpd));
                        if (rbc && IsLiveObject(rbc)) EngineRBSetGravityFactor(rbc, 1.0f, th.isRagdoll);
                        th.actor = 0;
                        continue;
                    } else if (wKind == 0) {
                        float nl = sqrtf(wHitN[0] * wHitN[0] + wHitN[1] * wHitN[1] + wHitN[2] * wHitN[2]);
                        if (nl > 0.1f) { wHitN[0] /= nl; wHitN[1] /= nl; wHitN[2] /= nl; }
                        else { wHitN[0] = 0; wHitN[1] = 0; wHitN[2] = 1; }
                        Vec3f vRef = th.lastVel;
                        float vn = vRef.x * wHitN[0] + vRef.y * wHitN[1] + vRef.z * wHitN[2];
                        if (vn < -350.0f) {
                            rbLandSplash(wHitP, vRef);
                            Vec3f safeP = {
                                wHitP[0] + wHitN[0] * (objSweepR + 2.0f) - th.boundsOff.x,
                                wHitP[1] + wHitN[1] * (objSweepR + 2.0f) - th.boundsOff.y,
                                wHitP[2] + wHitN[2] * (objSweepR + 2.0f) - th.boundsOff.z
                            };
                            EngineRBWake(rbc);
                            EngineRBSetPosition(rbc, &safeP.x);
                            Vec3f vt = { vRef.x - vn * wHitN[0], vRef.y - vn * wHitN[1], vRef.z - vn * wHitN[2] };
                            Vec3f bounceV = {
                                vt.x * 0.62f - vn * 0.25f * wHitN[0],
                                vt.y * 0.62f - vn * 0.25f * wHitN[1],
                                vt.z * 0.62f - vn * 0.25f * wHitN[2]
                            };
                            EngineRBSetLinearVelocity(rbc, &bounceV.x);
                            th.lastVel = bounceV;
                            th.lastSpd = sqrtf(bounceV.x * bounceV.x + bounceV.y * bounceV.y + bounceV.z * bounceV.z);
                            cur = safeP;
                            dx = cur.x - prev.x; dy = cur.y - prev.y; dz = cur.z - prev.z;
                            moveD = sqrtf(dx * dx + dy * dy + dz * dz);
                        }
                    }
                }
            }

            Vec3f curVel = (moveD > 0.5f && dt > 0.001f) ? Vec3f{ dx / dt, dy / dt, dz / dt } : th.lastVel;
            const float checkSpd = fmaxf(estSpd, th.lastSpd);
            // Frame-rate independent speed settle check -> reset Havok gravity factor to 1.0f cleanly!
            if (now - th.at > 300) {
                if (estSpd < 0.35f * ws) {
                    if (!th.lowMoveAt) th.lowMoveAt = now;
                    else if (now - th.lowMoveAt >= 350) {
                        if (th.isExplosive && !th.armed && Alive(th.actor)) SetThrowableArmed(th.actor, true, false);
                        if (rbc && IsLiveObject(rbc)) EngineRBSetGravityFactor(rbc, 1.0f, th.isRagdoll);
                        PublishPropState(th.actor, kVrPropSettled, th.releasePos, cur, {}, nullptr, kVrPropPhysX, true);
                        th.actor = 0;
                        continue;
                    }
                } else if (estSpd >= 0.35f * ws) {
                    th.lowMoveAt = 0;
                }
            }
            // Impact damage check against live enemies/destructibles (bridges!):
            // Combines swept trace (for ANY distance/thin bridge slab) + chunk-radius AABB check + post-bounce probe!
            if (!impacted && !th.isRagdoll && now - th.at > 20 && checkSpd > (th.bruticus ? 450.0f : 300.0f)) {
                Vec3f dirVec = (moveD > 1.0f) ? Vec3f{ dx / moveD, dy / moveD, dz / moveD }
                    : (th.lastSpd > 1.0f ? Vec3f{ th.lastVel.x / th.lastSpd, th.lastVel.y / th.lastSpd, th.lastVel.z / th.lastSpd } : Vec3f{ 1, 0, 0 });
                Vec3f look = { cur.x + dirVec.x * (objR + 32.0f), cur.y + dirVec.y * (objR + 32.0f), cur.z + dirVec.z * (objR + 32.0f) };
                float sweepHit[3] = {};
                uintptr_t sweepAct = 0;
                const float sweepR = fminf(fmaxf(objR * 0.65f, 14.0f), 0.25f * ws);
                if (WorldSweepHit(th.actor, prev, look, sweepR, sweepHit, &sweepAct, 0x228B7u) &&
                    sweepAct && sweepAct != pawn && sweepAct != th.actor) {
                    int sk = BrutKindOf(sweepAct);
                    if (sk == kBrutDestruct || (sk == kBrutEnemy && !PawnIsDead(sweepAct))) {
                        memcpy(hitPos, sweepHit, 12);
                        hitActor = sweepAct;
                        impacted = true;
                    }
                }
                if (!impacted) {
                    Vec3f mid = { 0.5f * (prev.x + cur.x), 0.5f * (prev.y + cur.y), 0.5f * (prev.z + cur.z) };
                    const float thresh = objR + (th.bruticus ? 0.16f : 0.12f) * ws;
                    for (int i = 0; i < g_brutNearN; i++) {
                        const BrutTarget& t = g_brutNear[i];
                        if (t.actor == th.actor || t.kind == kBrutChunk || t.isRagdoll || !Alive(t.actor)) continue;
                        if (t.kind == kBrutEnemy && PawnIsDead(t.actor)) continue;
                        Vec3f cp;
                        if (PointToAABB(cur, t.bOrig, t.bExt, &cp) < thresh ||
                            PointToAABB(mid, t.bOrig, t.bExt, &cp) < thresh) {
                            hitPos[0] = cp.x; hitPos[1] = cp.y; hitPos[2] = cp.z;
                            hitActor = t.actor;
                            impacted = true;
                            break;
                        }
                    }
                }
                if (!impacted && th.lastSpd > (th.bruticus ? 700.0f : 420.0f) && moveD > 0.5f && dt > 0.001f) {
                    float dotVel = curVel.x * th.lastVel.x + curVel.y * th.lastVel.y + curVel.z * th.lastVel.z;
                    if (dotVel < 0.35f * th.lastSpd * th.lastSpd) {
                        float ldInv = 1.0f / fmaxf(th.lastSpd, 1.0f);
                        Vec3f ld = { th.lastVel.x * ldInv, th.lastVel.y * ldInv, th.lastVel.z * ldInv };
                        Vec3f probeEnd = { prev.x + ld.x * (objR + 0.25f * ws), prev.y + ld.y * (objR + 0.25f * ws), prev.z + ld.z * (objR + 0.25f * ws) };
                        if (WorldSweepHit(th.actor, prev, probeEnd, sweepR, sweepHit, &sweepAct, 0x228B7u) &&
                            sweepAct && sweepAct != pawn && sweepAct != th.actor) {
                            int sk = BrutKindOf(sweepAct);
                            if (sk == kBrutDestruct || (sk == kBrutEnemy && !PawnIsDead(sweepAct))) {
                                memcpy(hitPos, sweepHit, 12);
                                hitActor = sweepAct;
                                impacted = true;
                            }
                        }
                    }
                }
            }
            if (impacted && hitActor) {
                float inv = th.lastSpd > 1.0f ? (1.0f / th.lastSpd) : (1.0f / fmaxf(moveD, 1.0f));
                Vec3f dir = th.lastSpd > 1.0f ? Vec3f{ th.lastVel.x * inv, th.lastVel.y * inv, th.lastVel.z * inv }
                                              : Vec3f{ dx * inv, dy * inv, dz * inv };
                if (th.isExplosive) {
                    if (th.launchSpd >= 450.0f && (th.armed || (flightMs >= 25u && flightDist >= 0.22f * ws))) {
                        detonateCanister(hitPos, dir, hitActor, "hit", checkSpd);
                    } else {
                        SetThrowableArmed(th.actor, true, false);
                    }
                }
                const int hk = BrutKindOf(hitActor);
                if (th.bruticus) {
                    BruticusApplySmash(pawn, hitActor, hitPos, 1.50f * ws, 2500.0f, 95000.0f, &dir, 1450.0f);
                    if (hk == kBrutDestruct) {
                        EngineHurtRadius(pawn, PawnController(pawn), 1500.0f, 1.35f * ws,
                                         BruticusMeleeDamageType(true, false), 85000.0f, hitPos, pawn, true);
                    }
                    Log("pull: Bruticus thrown RB %08X impacted %08X at %.0f %.0f %.0f",
                        (unsigned)th.actor, (unsigned)hitActor, hitPos[0], hitPos[1], hitPos[2]);
                } else {
                    // Grimlock's chunk throws hurt enemies by speed (a hard 3000 uu/s throw ~390, a lob stays 110),
                    // in line with his thrown-NPC slam (min(spd*0.45, 450)); other characters keep the flat 110.
                    float dmg = (hk == kBrutDestruct) ? fminf(fmaxf(checkSpd * 0.35f, 220.0f), 650.0f)
                              : BodyIsGrimlock() ? fminf(fmaxf(checkSpd * 0.13f, 110.0f), 420.0f)
                              : 110.0f;
                    BruticusApplySmash(pawn, hitActor, hitPos, 0.55f * ws, dmg, 26000.0f, &dir, 450.0f, false);
                    Log("pull: thrown RB %08X impacted %08X (dmg=%.0f) at %.0f %.0f %.0f",
                        (unsigned)th.actor, (unsigned)hitActor, dmg, hitPos[0], hitPos[1], hitPos[2]);
                }
                if (rbc && IsLiveObject(rbc)) EngineRBSetGravityFactor(rbc, 1.0f, th.isRagdoll);
                PublishPropState(th.actor, kVrPropSettled, th.releasePos, cur, {}, nullptr, kVrPropPhysX, true);
                th.actor = 0;
            } else {
                // Havok bounce detection: genuine velocity deflection or vertical floor rebound (NEVER speed-drop / release inertia!).
                const float dotVel = curVel.x * th.lastVel.x + curVel.y * th.lastVel.y + curVel.z * th.lastVel.z;
                const bool deflected = (moveD > 0.5f && dotVel < 0.35f * th.lastSpd * th.lastSpd);
                const bool floorRebound = (moveD > 0.5f && th.lastVel.z < -200.0f && curVel.z > -40.0f);
                const bool hitSurface = flightMs >= 35u && th.lastSpd > (th.bruticus ? 700.0f : 420.0f) && dt > 0.001f &&
                    (deflected || floorRebound);
                if (hitSurface && th.isExplosive && th.launchSpd >= 450.0f && flightMs >= 55u && flightDist >= 0.30f * ws && th.lastSpd > 380.0f) {
                    float inv = th.lastSpd > 1.0f ? (1.0f / th.lastSpd) : 1.0f;
                    Vec3f dir = { th.lastVel.x * inv, th.lastVel.y * inv, th.lastVel.z * inv };
                    const float probeStart[3] = { cur.x + th.boundsOff.x, cur.y + th.boundsOff.y, cur.z + th.boundsOff.z };
                    const float probeLen = objR + 38.0f;
                    const float probeFwd[3] = { probeStart[0] + dir.x * probeLen, probeStart[1] + dir.y * probeLen, probeStart[2] + dir.z * probeLen };
                    const float probeDn[3]  = { probeStart[0], probeStart[1], probeStart[2] - probeLen };
                    float sHitP[3] = {}, sHitN[3] = {}, sHitT = 1.0f;
                    uintptr_t sHitA = 0;
                    auto validSurfHit = [&](uintptr_t a) {
                        return !a || (a != pawn && a != th.actor && !IsActorAttachedToPawn(a, pawn) && (!th.sourcePedestal || a != th.sourcePedestal));
                    };
                    bool surfConfirmed = WorldProjectileSweep(th.actor, probeStart, probeFwd, objSweepR, sHitP, sHitN, &sHitT, &sHitA, true) && validSurfHit(sHitA);
                    if (!surfConfirmed) {
                        sHitT = 1.0f; sHitA = 0;
                        surfConfirmed = WorldProjectileSweep(th.actor, probeStart, probeDn, objSweepR, sHitP, sHitN, &sHitT, &sHitA, true) && validSurfHit(sHitA);
                    }
                    if (surfConfirmed) {
                        detonateCanister(sHitP, dir, sHitA, "floor/wall impact", th.lastSpd);
                        if (rbc && IsLiveObject(rbc)) EngineRBSetGravityFactor(rbc, 1.0f, th.isRagdoll);
                        th.actor = 0;
                        continue;
                    }
                }
                if (hitSurface && !th.bounces && deflected) {
                    const float at[3] = { cur.x + th.boundsOff.x, cur.y + th.boundsOff.y, cur.z + th.boundsOff.z };
                    rbLandSplash(at, th.lastVel);
                }
                th.pos = cur;
                if (flightMs >= 35u && moveD > 1.0f && dt > 0.001f) {
                    const float maxTrackSpd = fmaxf(th.launchSpd * 1.25f + 450.0f, 1200.0f);
                    float vx = dx / dt, vy = dy / dt, vz = dz / dt;
                    float spdNow = estSpd;
                    if (spdNow > maxTrackSpd && spdNow > 1e-3f) {
                        const float k = maxTrackSpd / spdNow;
                        vx *= k; vy *= k; vz *= k;
                        spdNow = maxTrackSpd;
                    }
                    th.lastVel = { vx, vy, vz };
                    th.lastSpd = spdNow;
                }
            }
            PublishPropState(th.actor, kVrPropThrown, th.releasePos, cur, th.lastVel, nullptr, kVrPropPhysX, false);
            continue;
        }

        // True swept 3D ballistic flight + tumbling + realistic surface bouncing (live thrown NPCs & non-RB props):
        // Uses volume-free WorldProjectileSweep (strips TRACE_Volumes so invisible sky BlockingVolumes NEVER act as mid-air walls!).
        th.vel.z -= th.gravity * dt;
        Vec3f next = { prev.x + th.vel.x * dt, prev.y + th.vel.y * dt, prev.z + th.vel.z * dt };
        float spd = sqrtf(th.vel.x * th.vel.x + th.vel.y * th.vel.y + th.vel.z * th.vel.z);
        float sweepR = (th.kind == kBrutEnemy) ? 32.0f : fminf(fmaxf(th.halfExt.z, 12.0f), 0.22f * ws);
        float pa[3] = { prev.x + th.boundsOff.x, prev.y + th.boundsOff.y, prev.z + th.boundsOff.z };
        float pb[3] = { next.x + th.boundsOff.x, next.y + th.boundsOff.y, next.z + th.boundsOff.z };
        float hitT = 1.0f;

        if (WorldProjectileSweep(th.actor, pa, pb, sweepR, hitPos, hitN, &hitT, &hitActor, true) &&
            hitActor != pawn && hitActor != th.actor && (!th.sourcePedestal || hitActor != th.sourcePedestal)) {
            impacted = true;
        } else if (now - th.at > 45) {
            for (int i = 0; i < g_brutNearN; i++) {
                const BrutTarget& t = g_brutNear[i];
                if (t.actor == th.actor || t.kind == kBrutChunk || t.isRagdoll || !Alive(t.actor)) continue;
                if (t.kind == kBrutEnemy && PawnIsDead(t.actor)) continue;
                Vec3f cp;
                if (PointToAABB(next, t.bOrig, t.bExt, &cp) < (th.bruticus ? 0.16f : 0.14f) * ws) {
                    hitPos[0] = cp.x; hitPos[1] = cp.y; hitPos[2] = cp.z;
                    float nx = prev.x - cp.x, ny = prev.y - cp.y, nz = prev.z - cp.z;
                    float nl = sqrtf(nx * nx + ny * ny + nz * nz);
                    if (nl > 1.0f) { hitN[0] = nx / nl; hitN[1] = ny / nl; hitN[2] = nz / nl; }
                    hitT = 0.5f;
                    hitActor = t.actor;
                    impacted = true;
                    break;
                }
            }
        }

        if (!impacted) {
            MoveActor(th.actor, next, true);
            cur = next;
            int aRot[3] = {};
            if (ReadActorRot(th.actor, aRot)) {
                float radToUU = 65536.0f / 6.2831853f;
                aRot[0] = (aRot[0] + (int)(th.angVel.y * dt * radToUU)) & 0xFFFF;
                aRot[1] = (aRot[1] + (int)(th.angVel.z * dt * radToUU)) & 0xFFFF;
                aRot[2] = (aRot[2] + (int)(th.angVel.x * dt * radToUU)) & 0xFFFF;
                WriteActorRot(th.actor, aRot);
            }
            if (th.kind == kBrutEnemy && physOff >= 0) *(volatile uint8_t*)(th.actor + physOff) = 0; // PHYS_None during swept arc (prevents UE3 double-gravity!)
            if (velOff >= 0) {
                volatile float* v = (float*)(th.actor + velOff);
                v[0] = th.vel.x; v[1] = th.vel.y; v[2] = th.vel.z;
            }
            th.pos = cur;
            if (th.netSync) {
                PublishPropState(th.actor, kVrPropThrown, th.releasePos, cur, th.vel, nullptr, 0, false);
            }
        } else {
            float nl = sqrtf(hitN[0] * hitN[0] + hitN[1] * hitN[1] + hitN[2] * hitN[2]);
            if (nl < 0.1f) { hitN[0] = 0; hitN[1] = 0; hitN[2] = 1; nl = 1.0f; }
            hitN[0] /= nl; hitN[1] /= nl; hitN[2] /= nl;
            // Exact parametric hitT center placement so object rests FLUSH on top of floors/walls (never sinks halfway!)
            float cx = pa[0] + (pb[0] - pa[0]) * hitT + hitN[0] * 1.5f;
            float cy = pa[1] + (pb[1] - pa[1]) * hitT + hitN[1] * 1.5f;
            float cz = pa[2] + (pb[2] - pa[2]) * hitT + hitN[2] * 1.5f;
            cur = { cx - th.boundsOff.x, cy - th.boundsOff.y, cz - th.boundsOff.z };
            MoveActor(th.actor, cur, true);

            Vec3f dir = { th.vel.x / fmaxf(spd, 1.0f), th.vel.y / fmaxf(spd, 1.0f), th.vel.z / fmaxf(spd, 1.0f) };
            const DWORD nrMs = now - th.at;
            const float nrDx = cur.x - th.releasePos.x, nrDy = cur.y - th.releasePos.y, nrDz = cur.z - th.releasePos.z;
            const float nrDist = sqrtf(nrDx * nrDx + nrDy * nrDy + nrDz * nrDz);
            if (th.isExplosive && !th.armed && th.launchSpd >= 450.0f && nrMs >= 90u && nrDist >= 0.45f * ws) {
                th.armed = true;
            }
            if (th.isExplosive && th.armed && spd > 380.0f) {
                SetThrowableArmed(th.actor, true, true);
                float mom[3] = { dir.x * 65000.0f, dir.y * 65000.0f, dir.z * 65000.0f };
                EngineTakeDamage(th.actor, PawnController(pawn), pawn, TargetHitComponent(th.actor, kBrutChunk), hitPos, mom, 1500.0f, BruticusMeleeDamageType(false, false));
                Log("pull: explosive canister %08X detonated on %08X (flight=%ums dist=%.2f ws spd=%.0f)",
                    (unsigned)th.actor, (unsigned)hitActor, (unsigned)nrMs, nrDist / fmaxf(ws, 1.0f), spd);
                if (hitActor && BrutKindOf(hitActor) != 0) {
                    BruticusApplySmash(pawn, hitActor, hitPos, 0.75f * ws, 450.0f, 65000.0f, &dir, 600.0f, th.bruticus);
                }
                PublishPropState(th.actor, kVrPropReset, th.releasePos, cur, {}, nullptr, 0, true);
                th.actor = 0;
                continue;
            }
            // Damage follows the throw, not the fall: a released-but-not-thrown NPC dropped from hand height reached
            // ~1100 uu/s and took the full 450 (one-shot a 345 HP insecticon). Fall speed beyond the launch speed counts
            // only up to +150 uu/s.
            const float dmgSpd = fminf(spd, th.launchSpd * 1.15f + 150.0f);
            if (th.bounces == 0 && dmgSpd > (th.bruticus ? 500.0f : 360.0f)) {
                float impDmg = th.bruticus ? fminf(dmgSpd * 1.4f, 2500.0f) : fminf(dmgSpd * 0.45f, 450.0f);
                if (th.kind == kBrutEnemy && IsMpBossHunter(pawn, th.actor)) impDmg = fminf(impDmg, 25.0f);
                if (hitActor && BrutKindOf(hitActor) != 0) {
                    BruticusApplySmash(pawn, hitActor, hitPos, th.bruticus ? 1.4f * ws : 0.45f * ws, impDmg, 65000.0f, &dir, th.bruticus ? 1200.0f : 420.0f, th.bruticus);
                } else {
                    ThrowGroundSplash(pawn, ws, th.bruticus, th.actor, hitPos, impDmg, dir, th.kind == kBrutEnemy ? "NPC" : "obj");
                }
                if (th.kind == kBrutEnemy && dmgSpd > (th.bruticus ? 700.0f : 550.0f) && !IsMpBossHunter(pawn, th.actor)) {
                    BruticusApplySmash(pawn, th.actor, hitPos, 0.35f * ws, impDmg, 55000.0f, &dir, 0.0f, th.bruticus);
                }
                Log("pull: thrown %s %08X slammed %08X at %.0f %.0f %.0f (%.0f uu/s, dmg speed %.0f, bounce %d)",
                    th.kind == kBrutEnemy ? "NPC" : "obj", (unsigned)th.actor, (unsigned)hitActor,
                    hitPos[0], hitPos[1], hitPos[2], spd, dmgSpd, th.bounces);
            }

            float vn = th.vel.x * hitN[0] + th.vel.y * hitN[1] + th.vel.z * hitN[2];
            if (vn < 0.0f) {
                Vec3f vt = { th.vel.x - vn * hitN[0], th.vel.y - vn * hitN[1], th.vel.z - vn * hitN[2] };
                const float e = 0.32f, fric = 0.65f;
                th.vel = {
                    vt.x * fric - vn * e * hitN[0],
                    vt.y * fric - vn * e * hitN[1],
                    vt.z * fric - vn * e * hitN[2]
                };
                th.angVel = { th.angVel.x * 0.45f, th.angVel.y * 0.45f, th.angVel.z * 0.45f };
            }
            th.bounces++;
            th.pos = cur;
            float newSpd = sqrtf(th.vel.x * th.vel.x + th.vel.y * th.vel.y + th.vel.z * th.vel.z);
            if (th.bounces >= 3 || (hitN[2] > 0.65f && newSpd < 0.90f * ws) || !Alive(th.actor)) {
                th.vel = {};
                th.angVel = {};
                EndThrown(th);   // PHYS_Falling + zero velocity + upright for a live NPC
            }
        }
    }

    // Post-landing OOB / stuck unreachable thrown-enemy watchdog (prevents Bruticus/Grimlock arena softlocks)
    static DWORD s_watchPollAt = 0;
    if (isSp && havePawnPos && (!s_watchPollAt || now - s_watchPollAt >= 200u)) {
        s_watchPollAt = now;
        for (auto& w : g_thrownWatch) {
            if (!w.actor) continue;
            if (!Alive(w.actor) || PawnIsDead(w.actor) || now - w.landedAt > 30000u) {
                w.actor = 0;
                continue;
            }
            Vec3f cur = w.lastPos;
            if (!ActorLocation(w.actor, cur)) { w.actor = 0; continue; }
            float mdx = cur.x - w.lastPos.x, mdy = cur.y - w.lastPos.y, mdz = cur.z - w.lastPos.z;
            if (mdx * mdx + mdy * mdy + mdz * mdz > 120.0f * 120.0f) {
                w.lastPos = cur;
                w.lastMovedAt = now;
            }
            float dx = cur.x - pawnPos.x, dy = cur.y - pawnPos.y, dz = cur.z - pawnPos.z;
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            float pa[3] = { pawnPos.x, pawnPos.y, pawnPos.z + 120.0f };
            float pb[3] = { cur.x, cur.y, cur.z + 60.0f };
            float dummyHit[3] = {};
            bool vis = !WorldLineHit(pawn, pa, pb, dummyHit, nullptr, 0x2286u);
            if (dist < (w.bruticus ? 2200.0f : 1200.0f) && fabsf(dz) < 350.0f && vis) {
                if (!w.backInCombatSince) w.backInCombatSince = now;
                else if (now - w.backInCombatSince > 3000u) { w.actor = 0; continue; }
            } else {
                w.backInCombatSince = 0;
            }
            bool fellBelow = (hasKillZ && cur.z <= killZ + 250.0f) ||
                             (cur.z < w.releasePos.z - (w.bruticus ? 2400.0f : 1600.0f) && cur.z < pawnPos.z - (w.bruticus ? 2000.0f : 1400.0f));
            bool farOob = (now - w.landedAt > 3000u) && !vis && dist > (w.bruticus ? 9500.0f : 6500.0f);
            bool hiddenFar = (now - w.landedAt > 5000u) && (now - w.lastMovedAt > 3000u) && !vis && dist > (w.bruticus ? 5500.0f : 3800.0f);
            bool stuckUnreach = (now - w.landedAt > 7000u) && (now - w.lastMovedAt > 6000u) &&
                                (!vis || fabsf(dz) > (w.bruticus ? 950.0f : 550.0f) || dist > (w.bruticus ? 4500.0f : 2800.0f));
            if (fellBelow || farOob || hiddenFar || stuckUnreach) {
                KillOobThrownEnemy(pawn, w.actor, cur,
                    fellBelow ? "landed below arena" : farOob ? "landed far OOB" : hiddenFar ? "landed hidden OOB" : "stuck unreachable");
                w.actor = 0;
            }
        }
    }
}

// Grimlock's sword blade axis in the world: the blade hangs on the hand's weapon bone, not along the aim (a level aim
// holds it up out of the fist), so body.cpp measures it from the sword's bones; the aim axis without that.
static Vec3 GrimBladeAxis(const Mat3& hrot)
{
    float d[3];
    if (BodyGrimSwordBlade(d, nullptr)) {
        const Vec3 a = hrot.col(0), b = hrot.col(1), c = hrot.col(2);
        Vec3 v = { a.x * d[0] + b.x * d[1] + c.x * d[2], a.y * d[0] + b.y * d[1] + c.y * d[2], a.z * d[0] + b.z * d[1] + c.z * d[2] };
        const float l = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
        if (l > 0.5f) return { v.x / l, v.y / l, v.z / l };
    }
    return hrot.col(0);
}

// Builds an orthonormal blade basis {bAxis, bEdge, bFlat} matching HandWorldMat's hand axes so skewered actors lock rigidly.
static Mat3 BuildBladeFrame(const Vec3& bAxis, const Mat3& hrot)
{
    Vec3 hf = hrot.col(0);
    float df = hf.x * bAxis.x + hf.y * bAxis.y + hf.z * bAxis.z;
    Vec3 er = { hf.x - bAxis.x * df, hf.y - bAxis.y * df, hf.z - bAxis.z * df };
    float el = sqrtf(er.x * er.x + er.y * er.y + er.z * er.z);
    if (el < 0.25f) {
        Vec3 hu = hrot.col(2);
        float du = hu.x * bAxis.x + hu.y * bAxis.y + hu.z * bAxis.z;
        er = { hu.x - bAxis.x * du, hu.y - bAxis.y * du, hu.z - bAxis.z * du };
        el = sqrtf(er.x * er.x + er.y * er.y + er.z * er.z);
    }
    Vec3 edge = el > 1e-3f ? Vec3{ er.x / el, er.y / el, er.z / el } : Vec3{ 0.0f, 0.0f, 1.0f };
    Vec3 flat = { bAxis.y * edge.z - bAxis.z * edge.y,
                  bAxis.z * edge.x - bAxis.x * edge.z,
                  bAxis.x * edge.y - bAxis.y * edge.x };
    float fl = sqrtf(flat.x * flat.x + flat.y * flat.y + flat.z * flat.z);
    if (fl > 1e-3f) flat = { flat.x / fl, flat.y / fl, flat.z / fl };
    Mat3 m = {};
    m.m[0][0] = bAxis.x; m.m[1][0] = bAxis.y; m.m[2][0] = bAxis.z;
    m.m[0][1] = edge.x;  m.m[1][1] = edge.y;  m.m[2][1] = edge.z;
    m.m[0][2] = flat.x;  m.m[1][2] = flat.y;  m.m[2][2] = flat.z;
    return m;
}

// Grimlock sword impale: Blade & Sorcery dynamic penetration depth along the blade (sliding deeper/pulling out),
// works on small live enemies AND dead ragdolls/debris chunks!
struct SwordImpale {
    uintptr_t actor = 0;
    uintptr_t pawn = 0;
    int kind = 0;
    bool isRagdoll = false;
    uintptr_t rbComp = 0;
    uint32_t boneFN = 0;
    bool hiltDeepHit = false;
    SavedActorCollision savedCol;
    float depth = 0.0f;            // bounds / bone centre distance from the hand along the blade (uu)
    Vec3f halfExt = {}, boundsOff = {};
    Vec3f prevCenter = {};
    Mat3 localRot = {};
    bool hasRot = false;
    uintptr_t animSlot = 0;
    uint32_t heldFN = 0, throwFN = 0;
    DWORD animNextAt = 0;
    DWORD animCheckAt = 0;
    uintptr_t dmgType = 0;
    DWORD at = 0, tickAt = 0, buzzAt = 0, bashAt = 0;
};
static SwordImpale g_impale;

// Lets the skewered enemy/ragdoll/chunk go cleanly and queues deferred pawn-collision restore.
static void SwordImpaleRelease(float ws, const Vec3f& vel, const char* why)
{
    SwordImpale im = g_impale;
    g_impale = {};
    DWORD now = GetTickCount();
    if (im.savedCol.saved) DeferRestoreCollision(im.savedCol, now, 120u, fmaxf(140.0f, 0.7f * ws));
    if (im.rbComp && IsLiveObject(im.rbComp)) EngineRBSetGravityFactor(im.rbComp, 1.0f, im.isRagdoll);
    if (!im.actor || !Alive(im.actor)) return;
    if (im.kind == kBrutEnemy && !im.isRagdoll && PawnIsDead(im.actor)) {
        Log("pull: Grimlock sword impale ended (%s): %08X is dead", why, (unsigned)im.actor);
        return;
    }
    const float spd = sqrtf(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z);
    if (im.animSlot) {
        if (spd > 1.4f * ws && im.throwFN) EnginePlaySlotAnim(im.animSlot, im.throwFN, 1.0f, 0.08f, 0.15f, false, true, true);
        else if (im.heldFN) EngineStopSlotAnim(im.animSlot, 0.15f);
    }
    Vec3f pos = {};
    if (!ActorLocation(im.actor, pos)) return;
    Vec3f angV = {};
    if (spd > 1.2f * ws) angV = { 1.6f, 3.0f, 1.2f };
    if (im.isRagdoll && im.rbComp && IsLiveObject(im.rbComp)) {
        EngineRBSetGravityFactor(im.rbComp, 1.0f, true);
        EngineRBWakeAll(im.rbComp);
        float tv[3] = { vel.x, vel.y, vel.z };
        if (!EngineRBSetAllBodiesVel(im.rbComp, tv, false)) EngineRBSetLinearVelocity(im.rbComp, tv, im.boneFN);
        RegisterThrown(im.actor, im.rbComp, im.kind, false, true, true, im.halfExt, im.boundsOff, pos, vel, angV, ws);
    } else if (im.rbComp && IsLiveObject(im.rbComp) && EngineRBIsDynamic(im.rbComp)) {
        EngineRBWake(im.rbComp);
        float tv[3] = { vel.x, vel.y, vel.z };
        float av[3] = { angV.x, angV.y, angV.z };
        EngineRBSetLinearVelocity(im.rbComp, tv);
        EngineRBSetAngularVelocity(im.rbComp, av);
        RegisterThrown(im.actor, im.rbComp, im.kind, false, true, false, im.halfExt, im.boundsOff, pos, vel, angV, ws);
    } else {
        LaunchActor(im.actor, vel);
        static int physOff = -2;
        if (physOff == -2) physOff = PropOffset("Engine.Actor.physics");
        if (im.kind == kBrutEnemy && physOff >= 0) *(volatile uint8_t*)(im.actor + physOff) = 0;   // PHYS_None during the swept arc
        RegisterThrown(im.actor, 0, im.kind ? im.kind : kBrutEnemy, false, false, false, im.halfExt, im.boundsOff, pos, vel, angV, ws);
    }
    Log("pull: Grimlock sword impale ended (%s): %08X released at %.0f uu/s after %u ms",
        why, (unsigned)im.actor, spd, (unsigned)(now - im.at));
}

// Suppresses held/impaled AI controllers so enemies cannot shoot, melee, or override Grapple_Held_Loop.
struct SuppressedGrabAI {
    uintptr_t pawn = 0;
    uintptr_t ctrl = 0;
    bool hadFrozen = false, origFrozen = false;
    bool hadNoTick = false, origNoTick = false;
    DWORD stopFireAt = 0;
};
static SuppressedGrabAI g_suppAi[4] = {};

static void SuppressHeldEnemyAI(uintptr_t enemyPawn, uintptr_t playerPawn, DWORD now)
{
    if (!enemyPawn || !Alive(enemyPawn) || PawnIsDead(enemyPawn) || IsTrackedMpBossHunter(playerPawn, enemyPawn)) return;
    uintptr_t ctrl = PawnController(enemyPawn);
    if (!ctrl || !IsLiveObject(ctrl)) return;
    static int s_init = 0;
    static uintptr_t s_pcCls = 0, s_fnPawnStop = 0, s_fnWepStop = 0;
    static uint32_t s_szPawnStop = 0, s_szWepStop = 0;
    static int s_oFire = -1, s_oAltFire = -1, s_oFrozen = -1, s_oNoTick = -1, s_oPawnWep = -1;
    static uint32_t s_mFrozen = 0, s_mNoTick = 0;
    if (!s_init) {
        s_init = 1;
        uintptr_t fnCls = FindObject("Function", FindObject("Class"));
        s_pcCls = FindObject("Engine.PlayerController");
        s_oFire = PropOffset("Engine.Controller.bFire");
        s_oAltFire = PropOffset("Engine.Controller.bAltFire");
        s_oFrozen = PropOffset("Engine.Controller.bFrozen", &s_mFrozen);
        s_oNoTick = PropOffset("Engine.Actor.bTickIsDisabled", &s_mNoTick);
        s_oPawnWep = PropOffset("Engine.Pawn.Weapon");
        s_fnPawnStop = FindObject("Engine.Pawn.StopFiring", fnCls);
        s_szPawnStop = s_fnPawnStop ? EngineFuncParmsSize(s_fnPawnStop) : 0;
        s_fnWepStop = FindObject("Engine.Weapon.StopFire", fnCls);
        s_szWepStop = s_fnWepStop ? EngineFuncParmsSize(s_fnWepStop) : 0;
    }
    if (s_pcCls && IsA(ctrl, s_pcCls)) return;

    SuppressedGrabAI* slot = nullptr;
    for (auto& e : g_suppAi) {
        if (e.pawn == enemyPawn) { slot = &e; break; }
    }
    if (!slot) {
        for (auto& e : g_suppAi) {
            if (!e.pawn) { slot = &e; break; }
        }
    }
    if (!slot) return;

    bool fresh = (slot->pawn != enemyPawn || slot->ctrl != ctrl);
    if (fresh) {
        slot->pawn = enemyPawn;
        slot->ctrl = ctrl;
        slot->stopFireAt = 0;
        slot->hadFrozen = (s_oFrozen > 0 && s_mFrozen);
        slot->origFrozen = slot->hadFrozen ? ((ReadU32(ctrl + s_oFrozen) & s_mFrozen) != 0) : false;
        slot->hadNoTick = (s_oNoTick > 0 && s_mNoTick);
        slot->origNoTick = slot->hadNoTick ? ((ReadU32(ctrl + s_oNoTick) & s_mNoTick) != 0) : false;
    }

    if (s_oFire > 0) *(volatile uint8_t*)(ctrl + s_oFire) = 0;
    if (s_oAltFire > 0) *(volatile uint8_t*)(ctrl + s_oAltFire) = 0;
    if (s_oFrozen > 0 && s_mFrozen) {
        bool okF = false;
        uint32_t fv = ReadU32(ctrl + s_oFrozen, &okF);
        if (okF && !(fv & s_mFrozen)) *(volatile uint32_t*)(ctrl + s_oFrozen) = fv | s_mFrozen;
    }
    if (s_oNoTick > 0 && s_mNoTick) {
        bool okT = false;
        uint32_t tv = ReadU32(ctrl + s_oNoTick, &okT);
        if (okT && !(tv & s_mNoTick)) *(volatile uint32_t*)(ctrl + s_oNoTick) = tv | s_mNoTick;
    }

    if (fresh || (now - slot->stopFireAt) >= 180u) {
        slot->stopFireAt = now;
        if (s_fnPawnStop && s_szPawnStop <= 16) {
            alignas(16) uint8_t buf[16] = {};
            EngineProcessEvent(enemyPawn, s_fnPawnStop, buf);
        }
        if (s_oPawnWep > 0 && s_fnWepStop && s_szWepStop <= 16) {
            uintptr_t wep = ReadU32(enemyPawn + s_oPawnWep);
            if (wep && IsLiveObject(wep)) {
                alignas(16) uint8_t buf0[16] = {};
                buf0[0] = 0;
                EngineProcessEvent(wep, s_fnWepStop, buf0);
                alignas(16) uint8_t buf1[16] = {};
                buf1[0] = 1;
                EngineProcessEvent(wep, s_fnWepStop, buf1);
            }
        }
    }
}

static void ReconcileSuppressedGrabAI()
{
    static int s_init = 0, s_oFrozen = -1, s_oNoTick = -1;
    static uint32_t s_mFrozen = 0, s_mNoTick = 0;
    if (!s_init) {
        s_init = 1;
        s_oFrozen = PropOffset("Engine.Controller.bFrozen", &s_mFrozen);
        s_oNoTick = PropOffset("Engine.Actor.bTickIsDisabled", &s_mNoTick);
    }
    for (auto& e : g_suppAi) {
        if (!e.pawn) continue;
        bool stillHeld = false;
        for (int h = 0; h < 2; ++h) {
            if (g_handGrab[h].actor == e.pawn && g_handGrab[h].kind == kBrutEnemy &&
                !g_handGrab[h].isRagdoll && Alive(e.pawn) && !PawnIsDead(e.pawn)) {
                stillHeld = true;
                break;
            }
        }
        if (!stillHeld && g_impale.actor == e.pawn && g_impale.kind == kBrutEnemy &&
            !g_impale.isRagdoll && Alive(e.pawn) && !PawnIsDead(e.pawn)) {
            stillHeld = true;
        }
        if (stillHeld) continue;
        if (e.ctrl && IsLiveObject(e.ctrl)) {
            if (e.hadFrozen && s_oFrozen > 0 && s_mFrozen) {
                bool okF = false;
                uint32_t fv = ReadU32(e.ctrl + s_oFrozen, &okF);
                if (okF) *(volatile uint32_t*)(e.ctrl + s_oFrozen) = e.origFrozen ? (fv | s_mFrozen) : (fv & ~s_mFrozen);
            }
            if (e.hadNoTick && s_oNoTick > 0 && s_mNoTick) {
                bool okT = false;
                uint32_t tv = ReadU32(e.ctrl + s_oNoTick, &okT);
                if (okT) *(volatile uint32_t*)(e.ctrl + s_oNoTick) = e.origNoTick ? (tv | s_mNoTick) : (tv & ~s_mNoTick);
            }
        }
        e = {};
    }
}

static void MaintainHeldEnemyAnim(uintptr_t enemyPawn, uintptr_t animSlot, uint32_t heldFN, uint32_t introFN,
                                  DWORD& nextAt, DWORD& checkAt, DWORD now)
{
    if (!enemyPawn || !animSlot || !heldFN || !IsLiveObject(enemyPawn) || !IsLiveObject(animSlot)) return;
    static int s_init = 0, s_oCurForm = -1, s_oRobForm = -1, s_oAnimator = -1, s_oPlayers = -1;
    static int s_oSlot = -1, s_oPlaying = -1, s_oChildren = -1, s_oCustomIdx = -1;
    static int s_oAbcAnim = -1, s_abcSz = 0, s_oSeqName = -1;
    static uint32_t s_mPlaying = 0;
    static uintptr_t s_seqCls = 0;
    if (!s_init) {
        s_init = 1;
        s_oCurForm = PropOffset("TransGame.TnPawn._CurrentForm");
        s_oRobForm = PropOffset("TransGame.TnPawn._RobotForm");
        s_oAnimator = PropOffset("TransGame.TnRobotForm._Animator");
        s_oPlayers = PropOffset("TransGame.TnRobotAnimator.Players");
        s_oSlot = PropOffset("TransGame.TnCustomAnimationPlayer.Slot");
        s_oPlaying = PropOffset("Engine.AnimNodeSlot.bIsPlayingCustomAnim", &s_mPlaying);
        s_oChildren = PropOffset("Engine.AnimNodeBlendBase.Children");
        s_oCustomIdx = PropOffset("Engine.AnimNodeSlot.CustomChildIdx");
        s_oAbcAnim = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
        uintptr_t abcStruct = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        s_abcSz = abcStruct ? (int)(ReadU32(abcStruct + 0x34) & 0xFFFF) : 0;
        s_oSeqName = PropOffset("Engine.AnimNodeSequence.AnimSeqName");
        s_seqCls = FindObject("Engine.AnimNodeSequence");
    }

    // Stop any competing custom slots (UpperBodyCustom / WeaponCustom / Additive) so attacks cannot overlay Grapple_Held_Loop.
    uintptr_t form = (s_oCurForm >= 0) ? ReadU32(enemyPawn + s_oCurForm) : 0;
    if (!form || !IsLiveObject(form)) form = (s_oRobForm >= 0) ? ReadU32(enemyPawn + s_oRobForm) : 0;
    if (form && IsLiveObject(form) && s_oAnimator > 0 && s_oPlayers > 0 && s_oSlot >= 0 && s_oPlaying > 0 && s_mPlaying) {
        uintptr_t anim = ReadU32(form + s_oAnimator);
        if (anim && IsLiveObject(anim)) {
            uintptr_t pData = ReadU32(anim + s_oPlayers);
            uint32_t pNum = ReadU32(anim + s_oPlayers + 4);
            for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 16; ++pi) {
                uintptr_t pl = ReadU32(pData + pi * 4);
                if (!pl || !IsLiveObject(pl)) continue;
                uintptr_t sl = ReadU32(pl + s_oSlot);
                if (!sl || sl == animSlot || !IsLiveObject(sl)) continue;
                if ((ReadU32(sl + s_oPlaying) & s_mPlaying) != 0)
                    EngineStopSlotAnim(sl, 0.04f);
            }
        }
    }

    bool valid = false;
    if (s_oPlaying > 0 && s_mPlaying && (ReadU32(animSlot + s_oPlaying) & s_mPlaying) != 0) {
        valid = true;
        if (s_oChildren > 0 && s_oAbcAnim >= 0 && s_abcSz >= 12 && s_abcSz <= 64 && s_oSeqName > 0 && s_seqCls) {
            uintptr_t cData = ReadU32(animSlot + s_oChildren);
            uint32_t cNum = ReadU32(animSlot + s_oChildren + 4);
            int idx = (s_oCustomIdx > 0) ? (int)ReadU32(animSlot + s_oCustomIdx) : 1;
            if (idx < 0 || (uint32_t)idx >= cNum) idx = (cNum > 1) ? 1 : 0;
            if (cData >= 0x10000 && (uint32_t)idx < cNum && cNum <= 16) {
                uintptr_t ch = ReadU32(cData + idx * s_abcSz + s_oAbcAnim);
                if (ch && IsLiveObject(ch) && IsA(ch, s_seqCls)) {
                    uint32_t seqFN = ReadU32(ch + s_oSeqName);
                    valid = (seqFN == heldFN) || (introFN && seqFN == introFN && now < nextAt);
                }
            }
        }
    }

    if (now >= nextAt || (!valid && (now - checkAt) >= 120u)) {
        float dur = EnginePlaySlotAnim(animSlot, heldFN, 1.0f, 0.08f, 0.15f, true, true, false);
        checkAt = now;
        nextAt = now + (DWORD)(fmaxf(dur * 0.90f, 0.50f) * 1000.0f);
    }
}

static void BruticusAndKickUpdate(uintptr_t pawn, float dt)
{
    ReconcileSuppressedGrabAI();
    if (!pawn || !WeaponsRobotForm()) {
        if (g_impale.actor) SwordImpaleRelease(fmaxf(CameraWorldScale(), 50.0f), {}, "robot form off");
        for (int h = 0; h < 2; h++) {
            if (g_handGrab[h].actor && BossModeIsPawnGrabbedHunter(g_handGrab[h].actor)) {
                BossModeUpdateHeldHunter(nullptr, nullptr, false);
            }
            if (g_handGrab[h].rbComp && IsLiveObject(g_handGrab[h].rbComp)) {
                EngineRBSetGravityFactor(g_handGrab[h].rbComp, 1.0f, false);
            }
            if (g_handGrab[h].savedCol.saved) DeferRestoreCollision(g_handGrab[h].savedCol, GetTickCount(), 80u, 100.0f);
            g_handGrab[h] = {};
            g_canGrabProp[h] = false;
            g_brutHands.valid[h] = false;
            SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
            SetSharedHoverHint(h, kHintNone, {}, {}, 0.0f);
        }
        ReconcileSuppressedGrabAI();
        return;
    }
    const float ws = CameraWorldScale();
    const bool isBrut = BodyIsBruticus();
    const bool isGrim = BodyIsGrimlock();
    const bool isGiant = isBrut || isGrim;
    const DWORD now = GetTickCount();

    TickDeferredColRestore(pawn, ws, now);
    RefreshBrutNear(pawn, ws, false, isGiant);

    // 1) Under-foot Stomp-Kick (R3 / L3 on Bruticus & Grimlock): seismic stomp audio + deck hit sparks + crushes & launches underfoot!
    static DWORD s_lastKickAt = 0;
    if (InterlockedExchange(&g_kickPending, 0)) {
        // The same per-character cooldown as the input side (vr.cpp kick: Bruticus 4000 / MP 6500, Grimlock 4500) minus
        // 400 ms of slack, so a kick the HUD shows as ready is never dropped here (Grimlock MP had 5500 > 4500).
        const DWORD kickCdMin = (isBrut ? (EngineIsMultiplayer(pawn) ? 6500u : 4000u) : 4500u) - 400u;
        if (!s_lastKickAt || now - s_lastKickAt >= kickCdMin) {
            s_lastKickAt = now;
            Vec3f p = {};
            float hr[3], hax[3][3];
            if (ActorLocation(pawn, p) && CameraHeadPose(hr, hax)) {
                if (isGiant) g_brutNearDirty = true;   // keep fresh incrementally (zero sync scan hitch!)
                float fx = hax[0][0], fy = hax[0][1];
                float fl = fmaxf(sqrtf(fx * fx + fy * fy), 1e-4f);
                fx /= fl; fy /= fl;
                float footPos[3] = { p.x + fx * 0.65f * ws, p.y + fy * 0.65f * ws, p.z - 0.50f * ws };
                float trA[3] = { footPos[0], footPos[1], p.z + 0.10f * ws };
                float trB[3] = { footPos[0], footPos[1], p.z - 2.20f * ws };
                float floorHit[3] = {};
                uintptr_t floorActor = 0;
                if (WorldLineHit(pawn, trA, trB, floorHit, &floorActor, 0x2286u)) footPos[2] = floorHit[2] + 15.0f;

                if (isBrut) {
                    const bool mp = EngineIsMultiplayer(pawn);
                    BodyTriggerKickNotify(true);
                    Vec3f stompDir = { fx, fy, 0.35f };
                    BruticusApplySmash(pawn, 0, footPos, mp ? (2.8f * ws) : (4.2f * ws),
                                       mp ? 220.0f : 2500.0f, 98000.0f, &stompDir, 1950.0f, true);
                    if (uintptr_t dtCls = BruticusMeleeDamageType(true, false)) {
                        EngineHurtRadius(pawn, PawnController(pawn), mp ? 120.0f : 350.0f,
                                         mp ? (2.4f * ws) : (3.2f * ws), dtCls, 85000.0f, footPos, pawn, true);
                    }
                    CameraKickThump(1.85f);
                } else if (isGrim) {
                    const float slamPt[3] = { p.x + fx * 1.15f * ws, p.y + fy * 1.15f * ws, footPos[2] };
                    footPos[0] = slamPt[0];
                    footPos[1] = slamPt[1];
                    BodyTriggerKickNotify(true);
                    Vec3f stompDir = { fx, fy, 0.38f };
                    uintptr_t slamDt = BruticusMeleeDamageType(false, true);
                    BruticusApplySmash(pawn, 0, footPos, 3.6f * ws, 320.0f, 88000.0f, &stompDir, 1550.0f, false, slamDt, true, true);
                    if (slamDt) {
                        EngineHurtRadius(pawn, PawnController(pawn), 240.0f, 3.2f * ws, slamDt, 75000.0f, footPos, pawn, true);
                    }
                    CameraKickThump(1.45f);
                }
                int hits = 0;
                const float underR2 = (2.4f * ws) * (2.4f * ws);
                const float frontR2 = ((isBrut ? 4.4f : 3.6f) * ws) * ((isBrut ? 4.4f : 3.6f) * ws);
                const float launchHoriz = isBrut ? 1950.0f : 1350.0f;
                const float launchZ = isBrut ? 720.0f : 580.0f;
                for (int i = 0; i < g_brutNearN; i++) {
                    const BrutTarget& t = g_brutNear[i];
                    if (!(t.kind & (kBrutEnemy | kBrutChunk)) || !Alive(t.actor)) continue;
                    if (t.kind == kBrutEnemy && (IsFriendlyPawn(pawn, t.actor) || PawnIsDead(t.actor))) continue;
                    Vec3f ap = {};
                    if (!ActorLocation(t.actor, ap)) continue;
                    float dx = ap.x - footPos[0], dy = ap.y - footPos[1], dz = ap.z - footPos[2];
                    float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 > frontR2) continue;
                    float d = fmaxf(sqrtf(d2), 1.0f);
                    float fwdDot = (dx * fx + dy * fy) / d;
                    if (d2 > underR2 && fwdDot < 0.15f) continue;
                    float rx = dx / d, ry = dy / d;
                    LaunchActor(t.actor, { (fx * 0.70f + rx * 0.30f) * launchHoriz, (fy * 0.70f + ry * 0.30f) * launchHoriz, launchZ });
                    hits++;
                }
                VRBuzz(0, isBrut ? 1.0f : 0.90f, isBrut ? 0.22f : 0.18f);
                VRBuzz(1, isBrut ? 1.0f : 0.90f, isBrut ? 0.22f : 0.18f);
                Log("pull: %s heavy stomp-kick at %.0f %.0f %.0f (launched %d targets)",
                    isBrut ? "Bruticus" : "Grimlock", footPos[0], footPos[1], footPos[2], hits);
            }
        }
    }

    // Update thrown objects in flight (both Bruticus and regular character physics props)
    if (dt > 0.0f) UpdateThrownObjects(pawn, ws, dt);

    // 2) Update both hands' body-local velocities, 80 ms rolling buffer + physical pushing + Bruticus contact smash
    Vec3f pawnPos = {};
    ActorLocation(pawn, pawnPos);
    // Giant heavy jump/fall landing haptics (Bruticus & Grimlock — strictly requires airborne PHYS_Falling, never crouch!)
    if (isGiant && dt > 0.001f) {
        static int s_landPhysOff = -2;
        if (s_landPhysOff == -2) s_landPhysOff = PropOffset("Engine.Actor.physics");
        static uintptr_t s_landPawn = 0;
        static float s_prevZ = 0.0f, s_peakFallZ = 0.0f;
        static bool s_wasAir = false;
        static DWORD s_lastLandAt = 0;
        uint8_t curPhys = (s_landPhysOff > 0) ? (uint8_t)(ReadU32(pawn + s_landPhysOff) & 0xFFu) : 1;
        bool inAirNow = (curPhys == 2);
        if (s_landPawn != pawn) {
            s_landPawn = pawn;
            s_prevZ = pawnPos.z;
            s_peakFallZ = 0.0f;
            s_wasAir = false;
        } else {
            float vz = (pawnPos.z - s_prevZ) / dt;
            s_prevZ = pawnPos.z;
            if (inAirNow) {
                s_wasAir = true;
                if (vz < -160.0f && vz > -5000.0f && vz < s_peakFallZ) s_peakFallZ = vz;
            } else if (s_wasAir && s_peakFallZ < -320.0f && now - s_lastLandAt > 650) {
                float amp = fminf(fmaxf((-s_peakFallZ - 260.0f) / 650.0f, 0.45f), 1.0f);
                VRBuzz(0, amp, 0.14f);
                VRBuzz(1, amp, 0.14f);
                Log("pull: Giant heavy landing thump (fall=%.0f uu/s, amp=%.2f)", -s_peakFallZ, amp);
                s_lastLandAt = now;
                s_peakFallZ = 0.0f;
                s_wasAir = false;
            } else {
                s_peakFallZ = 0.0f;
                s_wasAir = false;
            }
        }
    }
    const bool shieldOn = isBrut && VRBruticusShieldActive();
    const bool grimBlock = isGrim && VRGrimlockBlocking();
    const bool rightEmpty = VRRightEmpty();
    const bool noMeleeChar = BodyNoVrMelee();
    const float bodyYawRad = CameraBodyYawDeg() * 0.0174532925f;
    const float bodyCY = cosf(bodyYawRad), bodySY = sinf(bodyYawRad);
    const double nowSec = PullNowSec();
    static uintptr_t s_velPawn = 0;
    static Vec3f s_prevPawnPos = {};
    static float s_prevBodyYaw = 0.0f;
    static DWORD s_turnTeleGuardUntil = 0;
    if (s_velPawn != pawn) {
        s_velPawn = pawn;
        s_prevPawnPos = pawnPos;
        s_prevBodyYaw = bodyYawRad;
        s_turnTeleGuardUntil = now + 220;
        g_brutHands.valid[0] = g_brutHands.valid[1] = false;
        g_brutHands.relVel[0] = g_brutHands.relVel[1] = {};
    } else {
        float pdx = pawnPos.x - s_prevPawnPos.x, pdy = pawnPos.y - s_prevPawnPos.y, pdz = pawnPos.z - s_prevPawnPos.z;
        float pJump = sqrtf(pdx * pdx + pdy * pdy + pdz * pdz);
        float yJump = fabsf(remainderf(bodyYawRad - s_prevBodyYaw, 6.2831853f));
        s_prevPawnPos = pawnPos;
        s_prevBodyYaw = bodyYawRad;
        if (pJump > 0.65f * ws || yJump > 0.28f) {
            // Teleport, checkpoint load, or snap-turn: never let coordinate jump create a phantom melee strike!
            g_brutHands.relVel[0] = g_brutHands.relVel[1] = {};
            g_brutHands.valid[0] = g_brutHands.valid[1] = false;
            s_turnTeleGuardUntil = now + 180;
        }
    }
    const bool turnTeleGuarded = (s_turnTeleGuardUntil != 0 && now < s_turnTeleGuardUntil);

    // Per-target hit-reaction lock for non-Bruticus Cybertronians (450 ms): prevents left+right hands or follow-through
    // from double-striking the same enemy within one swing (guarantees authentic multi-hit vanilla balance + full reactions!)
    static struct { uintptr_t actor; DWORD at; } s_targetHitLock[8];
    auto targetRecentlyHit = [&](uintptr_t act) -> bool {
        const DWORD lockMs = WeaponsSwordDuel() ? 750u : 450u;
        for (const auto& e : s_targetHitLock)
            if (e.actor == act && now - e.at < lockMs) return true;
        return false;
    };
    auto markTargetHit = [&](uintptr_t act) {
        int slot = 0;
        for (int i = 0; i < 8; i++) {
            if (s_targetHitLock[i].actor == act || !s_targetHitLock[i].actor) { slot = i; break; }
            if (s_targetHitLock[i].at < s_targetHitLock[slot].at) slot = i;
        }
        s_targetHitLock[slot] = { act, now };
    };

    for (int h = 0; h < 2; h++) {
        Vec3f hp = {}, hr = {};
        Mat3 hrot = {};
        if (!HandWorldMat(pawn, h, hp, hrot, hr)) {
            g_brutHands.valid[h] = false;
            g_canGrabProp[h] = false;
            continue;
        }
        Vec3 hf = hrot.col(0);
        const Vec3 hb = (h == 1 && isGrim) ? GrimBladeAxis(hrot) : hf;   // Grimlock's sword: the real blade axis
        Vec3f curW = { hp.x + hf.x * (0.16f * ws), hp.y + hf.y * (0.16f * ws), hp.z + hf.z * (0.16f * ws) };
        Vec3f curRel = { curW.x - pawnPos.x, curW.y - pawnPos.y, curW.z - pawnPos.z };
        // Body-local coordinates so smooth/snap turning and walking contribute 0 m/s to hand velocity
        Vec3f curLocal = {
            curRel.x * bodyCY + curRel.y * bodySY,
            -curRel.x * bodySY + curRel.y * bodyCY,
            curRel.z
        };
        if (g_brutHands.valid[h] && dt > 0.001f) {
            float ldx = curLocal.x - g_brutHands.prevLocal[h].x;
            float ldy = curLocal.y - g_brutHands.prevLocal[h].y;
            float ldz = curLocal.z - g_brutHands.prevLocal[h].z;
            float stepLocal = sqrtf(ldx * ldx + ldy * ldy + ldz * ldz);
            if (stepLocal > 0.45f * ws) {
                g_brutHands.relVel[h] = {};
                g_brutHands.prevWorld[h] = curW;
                g_brutHands.prevLocal[h] = curLocal;
                g_brutHands.prevRot[h] = hrot;
                continue;
            }
            Vec3f dvLoc = { ldx / dt, ldy / dt, ldz / dt };
            Vec3f inst = {
                dvLoc.x * bodyCY - dvLoc.y * bodySY,
                dvLoc.x * bodySY + dvLoc.y * bodyCY,
                dvLoc.z
            };
            float alpha = fminf(dt / 0.035f, 1.0f);
            g_brutHands.relVel[h].x += (inst.x - g_brutHands.relVel[h].x) * alpha;
            g_brutHands.relVel[h].y += (inst.y - g_brutHands.relVel[h].y) * alpha;
            g_brutHands.relVel[h].z += (inst.z - g_brutHands.relVel[h].z) * alpha;

            // True QPC wall-push-free OpenXR wrist velocity + angular velocity in body-local space
            float rawLinM[3] = {}, rawAngRad[3] = {};
            Vec3f sampleLinM = { dvLoc.x / fmaxf(ws, 1.0f), dvLoc.y / fmaxf(ws, 1.0f), dvLoc.z / fmaxf(ws, 1.0f) };
            Vec3f sampleAngRad = {};
            if (CameraRawHandVel(h, rawLinM, rawAngRad)) {
                sampleLinM = { rawLinM[0], rawLinM[1], rawLinM[2] };
                sampleAngRad = { rawAngRad[0], rawAngRad[1], rawAngRad[2] };
            } else {
                Mat3 dR = Mul(hrot, Transpose3(g_brutHands.prevRot[h]));
                float tr = fminf(fmaxf(dR.m[0][0] + dR.m[1][1] + dR.m[2][2], -1.0f), 3.0f);
                float ang = acosf(fminf(fmaxf(0.5f * (tr - 1.0f), -1.0f), 1.0f));
                if (ang > 1e-3f) {
                    float sA = ang / (2.0f * fmaxf(sinf(ang), 1e-4f) * dt);
                    Vec3f wW = { (dR.m[2][1] - dR.m[1][2]) * sA, (dR.m[0][2] - dR.m[2][0]) * sA, (dR.m[1][0] - dR.m[0][1]) * sA };
                    sampleAngRad = { wW.x * bodyCY + wW.y * bodySY, -wW.x * bodySY + wW.y * bodyCY, wW.z };
                }
            }
            float gv = VRGripValue(h);
            bool holdingHere = (g_handGrab[h].actor != 0 || IsHoldingPickupProp(h));
            if (holdingHere) {
                if (gv > g_brutHands.peakGrip[h]) g_brutHands.peakGrip[h] = gv;
                if (g_brutHands.peakGrip[h] > 0.72f && gv < 0.78f && g_brutHands.releaseOnsetSec[h] == 0.0)
                    g_brutHands.releaseOnsetSec[h] = nowSec;
                else if (gv >= 0.85f)
                    g_brutHands.releaseOnsetSec[h] = 0.0;
            } else {
                g_brutHands.peakGrip[h] = gv;
                g_brutHands.releaseOnsetSec[h] = 0.0;
            }
            int idx = g_brutHands.ringHead[h]++ % kVelRingN;
            g_brutHands.ring[h][idx] = { sampleLinM, sampleAngRad, nowSec, gv };

            if (noMeleeChar) {
                g_brutHands.prevWorld[h] = curW;
                g_brutHands.prevLocal[h] = curLocal;
                g_brutHands.prevRot[h] = hrot;
                continue;
            }

            const Vec3f& rv = g_brutHands.relVel[h];
            float spdUU = sqrtf(rv.x * rv.x + rv.y * rv.y + rv.z * rv.z);
            float spdM = ws > 1.0f ? (spdUU / ws) : 0.0f;
            bool handBusyGrab = (g_handGrab[h].actor != 0);
            bool handBusyExec = BodyExecutionAnimActive(pawn);
            bool handBusyShield = (h == 0 && shieldOn);   // Grimlock LT block still allows full shield bashing!
            bool brutFlameRight = (isBrut && h == 1 && !rightEmpty);
            bool freeHand = (h == 0) || rightEmpty;

            // (a) Universal gentle hand pushing (NO button required, ZERO damage/breakage on light touch!):
            //     Gently shoves BOTH debris chunks/props AND live enemies horizontally when hand moves at gentle speed.
            char ihName[64] = {};
            WeaponsInHandName(ihName, sizeof ihName);
            const bool grimHasSword = (strstr(ihName, "Sword") != nullptr);
            const bool grimSword = isGrim && h == 1 && !rightEmpty && grimHasSword;
            const bool duelSword = WeaponsSwordDuel() && h == 1;
            const bool swordBlade = grimSword || duelSword;
            const bool grimShield = isGrim && h == 0;
            bool gripped = isGiant ? VRBruticusGrip(h) : VRPhysPropGrip(h);

            // Compute 4-point swept sword blade positions & combined linear + angular tip velocity (w x lever)
            const float wSc = fminf(fmaxf(g_cfg.weaponScale, 0.25f), 2.0f);
            const float bladeFracs[4] = { 0.25f, 0.55f, 0.85f, 1.15f };
            Vec3f bladePts[4] = {};
            Vec3f effVelUU = rv;
            float effSpdM = spdM;
            if (swordBlade) {
                const Vec3 bAxis = grimSword ? hb : hf;
                for (int bi = 0; bi < 4; ++bi) {
                    const float lenUU = bladeFracs[bi] * ws * wSc;
                    bladePts[bi] = { hp.x + bAxis.x * lenUU, hp.y + bAxis.y * lenUU, hp.z + bAxis.z * lenUU };
                }
                // World angular velocity wW from body-local sampleAngRad -> tip tangential velocity wW x lever
                Vec3f wW = {
                    sampleAngRad.x * bodyCY - sampleAngRad.y * bodySY,
                    sampleAngRad.x * bodySY + sampleAngRad.y * bodyCY,
                    sampleAngRad.z
                };
                const float tipLeverUU = 0.85f * ws * wSc;
                Vec3f lev = { bAxis.x * tipLeverUU, bAxis.y * tipLeverUU, bAxis.z * tipLeverUU };
                Vec3f vTip = {
                    rv.x + (wW.y * lev.z - wW.z * lev.y),
                    rv.y + (wW.z * lev.x - wW.x * lev.z),
                    rv.z + (wW.x * lev.y - wW.y * lev.x)
                };
                float tipSpdUU = sqrtf(vTip.x * vTip.x + vTip.y * vTip.y + vTip.z * vTip.z);
                float tipSpdM = ws > 1.0f ? (tipSpdUU / ws) : 0.0f;
                if (tipSpdM > effSpdM) {
                    effSpdM = tipSpdM;
                    effVelUU = vTip;
                }
                // Air-cut whoosh haptic when slashing fast through the air with the Energon Sword
                if (effSpdM > 3.1f && !handBusyGrab && now - g_brutHands.whooshAt >= 115u) {
                    g_brutHands.whooshAt = now;
                    VRHapticEx(h, fminf((effSpdM - 2.8f) * 0.14f, 0.30f), 0.032f, 195.0f);
                }
            }
            float minSpd = isBrut ? ((h == 1 && !rightEmpty) ? 2.55f : 2.25f)
                         : swordBlade ? (duelSword ? 2.05f : 1.65f)
                         : grimShield ? 1.70f
                         : 2.10f;

            // (a) Universal continuous hand / held-object / sword physical pushing (NO button required, works at slow
            //     speeds & static contact overlap, and even while carrying a weapon or fuse in the right hand!):
            const DWORD pushCoolMs = swordBlade ? 45u : 25u;
            const float pushMinSpd = swordBlade ? 0.12f : 0.03f;
            if (!handBusyGrab && !handBusyExec && !handBusyShield && !brutFlameRight &&
                effSpdM < minSpd && now - g_brutHands.pushAt[h] >= pushCoolMs) {
                const float pushPad = isBrut ? (0.16f * ws) : swordBlade ? (0.16f * ws) : (0.12f * ws);
                const float maxPropR = isBrut ? (2.20f * ws) : swordBlade ? (1.80f * ws) : (2.20f * ws);
                bool pushedAny = false;
                for (int i = 0; i < g_brutNearN; i++) {
                    const BrutTarget& t = g_brutNear[i];
                    if (t.kind != kBrutChunk && t.kind != kBrutEnemy && !(swordBlade && t.kind == kBrutDestruct)) continue;
                    if (t.kind == kBrutChunk && t.bRad > maxPropR) continue;
                    if (t.kind == kBrutEnemy && (!(freeHand || swordBlade) || effSpdM < 0.20f)) continue;
                    if (g_handGrab[1 - h].actor == t.actor || t.actor == g_impale.actor || IsRecentlyThrown(t.actor, 250)) continue;
                    Vec3f liveOrig = t.bOrig;
                    Vec3f liveLoc = t.loc;
                    if (t.kind != kBrutDestruct && ActorLocationLive(t.actor, liveLoc)) {
                        liveOrig = { t.bOrig.x + (liveLoc.x - t.loc.x), t.bOrig.y + (liveLoc.y - t.loc.y), t.bOrig.z + (liveLoc.z - t.loc.z) };
                    }
                    float touchDist = 1e9f;
                    bool touched = false;
                    if (swordBlade) {
                        for (int bi = 0; bi < 3 && !touched; ++bi) {
                            Vec3f qSeg = {};
                            PointSegDist2(liveOrig, bladePts[bi], bladePts[bi + 1], &qSeg);
                            float dSeg = PointToAABB(qSeg, liveOrig, t.bExt);
                            float d0 = PointToAABB(bladePts[bi], liveOrig, t.bExt);
                            float d1 = PointToAABB(bladePts[bi + 1], liveOrig, t.bExt);
                            touchDist = fminf(dSeg, fminf(d0, d1));
                            if (touchDist <= pushPad) touched = true;
                        }
                    } else {
                        touchDist = PointToAABB(curW, liveOrig, t.bExt);
                        touched = (touchDist <= pushPad);
                    }
                    const bool penetrating = (touchDist <= pushPad * 0.45f);
                    if (!touched || (!penetrating && effSpdM < pushMinSpd)) continue;
                    if (!Alive(t.actor) || IsActorAttachedToPawn(t.actor, pawn) || (isGrim && IsExplosiveGrabCanister(t.actor))) continue;
                    const Vec3f& pushSrc = swordBlade ? effVelUU : rv;
                    if (t.kind == kBrutDestruct) {
                        g_brutHands.pushAt[h] = now;
                        BodyTriggerSwordHitStop(0.025f, 0.38f);
                        VRHapticEx(h, fminf(0.18f + effSpdM * 0.14f, 0.40f), 0.024f, 235.0f);
                        break;
                    }
                    float mult = (t.kind == kBrutEnemy && !t.isRagdoll) ? (isBrut ? 0.65f : swordBlade ? 0.60f : 0.45f)
                               : (isBrut ? 1.05f : swordBlade ? 1.15f : 0.85f);
                    Vec3f pushV = { pushSrc.x * mult, pushSrc.y * mult, fmaxf(pushSrc.z * mult * 0.5f, swordBlade ? 80.0f : 0.0f) };
                    if (effSpdM < 0.08f && penetrating) {
                        Vec3f away = { liveOrig.x - curW.x, liveOrig.y - curW.y, 0.0f };
                        float al = sqrtf(away.x * away.x + away.y * away.y);
                        if (al > 1e-3f) {
                            const float nudge = 120.0f;
                            pushV.x += (away.x / al) * nudge;
                            pushV.y += (away.y / al) * nudge;
                        }
                    }
                    if (uintptr_t rb = FindActorRBComp(t.actor)) {
                        if (t.isRagdoll) EngineRBWakeAll(rb);
                        else EngineRBWake(rb);
                        float lv[3] = { pushV.x, pushV.y, pushV.z };
                        if (t.isRagdoll) EngineRBSetAllBodiesVel(rb, lv, false);
                        else EngineRBSetLinearVelocity(rb, lv);
                    } else if (t.kind == kBrutChunk || (swordBlade && t.kind == kBrutEnemy && !PawnIsDead(t.actor) && !IsFriendlyPawn(pawn, t.actor))) {
                        LaunchActor(t.actor, pushV);
                    }
                    pushedAny = true;
                    if (swordBlade) {
                        BodyTriggerSwordHitStop(0.032f, 0.34f);
                        VRHapticEx(h, fminf(0.18f + effSpdM * 0.18f, 0.46f), 0.028f, 205.0f);
                    } else if (effSpdM >= 0.12f) {
                        VRBuzz(h, fminf(0.06f + spdM * 0.08f, 0.22f), 0.018f);
                    }
                }
                if (pushedAny) {
                    g_brutHands.pushAt[h] = now;
                    g_brutNearDirty = true;
                }
            }

            const bool stdMelee = !isBrut && !swordBlade && !grimShield;
            const bool mpStdMelee = (EngineIsMultiplayer(pawn) && stdMelee) || duelSword;
            struct MpSwingSample { DWORD at; Vec3f relM; float speedM; };
            static MpSwingSample s_mpSwing[2][16] = {};
            static int s_mpSwingHead[2] = {}, s_mpSwingCount[2] = {};
            static DWORD s_stdLastMeleeAt = 0;
            bool mpSwingOk = !mpStdMelee;
            if (mpStdMelee) {
                const float invWs = 1.0f / fmaxf(ws, 1.0f);
                const Vec3f relM = { curLocal.x * invWs, curLocal.y * invWs, curLocal.z * invWs };
                s_mpSwing[h][s_mpSwingHead[h]] = { now, relM, duelSword ? effSpdM : spdM };
                s_mpSwingHead[h] = (s_mpSwingHead[h] + 1) % 16;
                if (s_mpSwingCount[h] < 16) ++s_mpSwingCount[h];

                const float needSpd = fmaxf(minSpd, 1.8f);
                if (effSpdM >= needSpd && s_mpSwingCount[h] >= 2) {
                    float maxDisp = 0.0f;
                    Vec3f maxDispVec = {};
                    int fastFrames = 0;
                    for (int si = 0; si < s_mpSwingCount[h]; ++si) {
                        const MpSwingSample& sm = s_mpSwing[h][si];
                        const DWORD age = now - sm.at;
                        if (age <= 170u) {
                            Vec3f dv = { relM.x - sm.relM.x, relM.y - sm.relM.y, relM.z - sm.relM.z };
                            float d = sqrtf(dv.x * dv.x + dv.y * dv.y + dv.z * dv.z);
                            if (d > maxDisp) { maxDisp = d; maxDispVec = dv; }
                        }
                        if (age <= 80u && sm.speedM >= needSpd * 0.55f) ++fastFrames;
                    }
                    Vec3f maxDispW = {
                        maxDispVec.x * bodyCY - maxDispVec.y * bodySY,
                        maxDispVec.x * bodySY + maxDispVec.y * bodyCY,
                        maxDispVec.z
                    };
                    float effSpdUU = sqrtf(effVelUU.x * effVelUU.x + effVelUU.y * effVelUU.y + effVelUU.z * effVelUU.z);
                    float alignDot = 0.0f;
                    if (maxDisp > 0.05f && effSpdUU > 1.0f) {
                        alignDot = (effVelUU.x * maxDispW.x + effVelUU.y * maxDispW.y + effVelUU.z * maxDispW.z)
                                   / (effSpdUU * maxDisp);
                    }
                    mpSwingOk = (maxDisp >= 0.22f) && (fastFrames >= 2) && (alignDot > 0.30f);
                }
            }

            // (b) Universal Boneworks physical contact melee (requires REAL deliberate punch/swing force — never breaks on gentle touch!):
            // Normal characters (SP & MP) match vanilla arena melee cadence (950 ms shared cross-hand); Bruticus & Grimlock unchanged.
            const DWORD stdCdMs = 950u;
            const DWORD sharedCdMs = duelSword ? 800u : stdCdMs;
            const DWORD smashCdMs = stdMelee ? stdCdMs : isBrut ? 185u : duelSword ? 800u : swordBlade ? 260u : 310u;
            const bool smashOnCd = (g_brutHands.smashAt[h] && now >= g_brutHands.smashAt[h] && (now - g_brutHands.smashAt[h] < smashCdMs)) ||
                                   ((stdMelee || duelSword) && s_stdLastMeleeAt && now >= s_stdLastMeleeAt && (now - s_stdLastMeleeAt < sharedCdMs));
            // The sword hand carrying an impaled enemy does not strike: its swings fling or pull the enemy off (2b below).
            const bool bladeLoaded = (h == 1 && g_impale.actor != 0);
            if (!handBusyGrab && !handBusyExec && !handBusyShield && !brutFlameRight && !turnTeleGuarded && !bladeLoaded && (now >= g_brutHands.smashAt[h])) {
                const float gateSpd = stdMelee ? 1.75f : minSpd;
                if (smashOnCd || !mpSwingOk) {
                    if (effSpdM >= minSpd && smashOnCd) {
                        DWORD prevEarly = g_meleeEarlyAt[h].load(std::memory_order_relaxed);
                        if (!prevEarly || now - prevEarly > 160) {
                            g_meleeEarlyAt[h].store(now, std::memory_order_relaxed);
                        }
                    }
                } else if (effSpdM >= gateSpd) {
                    const float effSpdUU = sqrtf(effVelUU.x * effVelUU.x + effVelUU.y * effVelUU.y + effVelUU.z * effVelUU.z);
                    Vec3f vDir = { effVelUU.x / fmaxf(effSpdUU, 1.0f), effVelUU.y / fmaxf(effSpdUU, 1.0f), effVelUU.z / fmaxf(effSpdUU, 1.0f) };
                    float reachMul = swordBlade ? 0.35f : grimShield ? 0.24f : isBrut ? 0.10f : (h == 1 && !rightEmpty) ? 0.46f : 0.42f;
                    Vec3f strikeOrigin = swordBlade ? bladePts[1]
                                       : grimShield ? Vec3f{ curW.x + hf.x * 0.16f * ws, curW.y + hf.y * 0.16f * ws, curW.z + hf.z * 0.16f * ws }
                                       : curW;
                    Vec3f ahead = { strikeOrigin.x + vDir.x * reachMul * ws, strikeOrigin.y + vDir.y * reachMul * ws, strikeOrigin.z + vDir.z * reachMul * ws };
                    Vec3f fwdProbe = { curW.x + hf.x * 0.28f * ws, curW.y + hf.y * 0.28f * ws, curW.z + hf.z * 0.28f * ws };
                    float hitPos[3] = { strikeOrigin.x, strikeOrigin.y, strikeOrigin.z };
                    uintptr_t hitActor = 0;
                    bool hit = false;
                    uintptr_t cleaveExtra[2] = {};
                    float cleavePos[2][3] = {};
                    int cleaveN = 0;
                    auto isRecentlyThrown = [&](uintptr_t act) {
                        for (const auto& th : g_thrown)
                            if (th.actor == act && now - th.at < 450) return true;
                        return false;
                    };
                    // Swept box trace along hand/weapon/4-point blade motion against real collision meshes
                    const Vec3 bAxis = grimSword ? hb : hf;
                    Vec3 edgeDir = { 0.0f, 0.0f, 1.0f }, flatN = { 0.0f, 1.0f, 0.0f };
                    float bladeAlong = vDir.x * bAxis.x + vDir.y * bAxis.y + vDir.z * bAxis.z;
                    float edgeAlign = 1.0f, flatAlign = 0.0f;
                    if (swordBlade) {
                        const float df = hf.x * bAxis.x + hf.y * bAxis.y + hf.z * bAxis.z;
                        Vec3 er = { hf.x - bAxis.x * df, hf.y - bAxis.y * df, hf.z - bAxis.z * df };
                        float el = sqrtf(er.x * er.x + er.y * er.y + er.z * er.z);
                        if (el < 0.25f) {
                            const Vec3 hu = hrot.col(2);
                            const float du = hu.x * bAxis.x + hu.y * bAxis.y + hu.z * bAxis.z;
                            er = { hu.x - bAxis.x * du, hu.y - bAxis.y * du, hu.z - bAxis.z * du };
                            el = sqrtf(er.x * er.x + er.y * er.y + er.z * er.z);
                        }
                        if (el > 1e-3f) {
                            edgeDir = { er.x / el, er.y / el, er.z / el };
                            flatN = { bAxis.y * edgeDir.z - bAxis.z * edgeDir.y,
                                      bAxis.z * edgeDir.x - bAxis.x * edgeDir.z,
                                      bAxis.x * edgeDir.y - bAxis.y * edgeDir.x };
                            float fl = sqrtf(flatN.x * flatN.x + flatN.y * flatN.y + flatN.z * flatN.z);
                            if (fl > 1e-3f) flatN = { flatN.x / fl, flatN.y / fl, flatN.z / fl };
                            edgeAlign = fabsf(vDir.x * edgeDir.x + vDir.y * edgeDir.y + vDir.z * edgeDir.z);
                            flatAlign = fabsf(vDir.x * flatN.x + vDir.y * flatN.y + vDir.z * flatN.z);
                        }
                    }
                    bool hitWorldWall = false;
                    if (duelSword) {
                        const float swRad = 0.15f * ws;
                        for (int bi = 3; bi >= 0 && !hit; --bi) {
                            Vec3f prevP = g_brutHands.prevBladeValid ? g_brutHands.prevBladePts[bi] : g_brutHands.prevWorld[h];
                            Vec3f curP = bladePts[bi];
                            if (WorldSweepHit(pawn, prevP, curP, swRad, hitPos, &hitActor, 0x2287u) &&
                                hitActor != pawn && !isRecentlyThrown(hitActor)) {
                                if (hitActor && BrutKindOf(hitActor) != 0) hit = true;
                                else hitWorldWall = true;
                            }
                        }
                    } else if (!grimSword && WorldSweepHit(pawn, g_brutHands.prevWorld[h], ahead, (isBrut ? 0.13f : grimShield ? 0.24f : 0.20f) * ws, hitPos, &hitActor, 0x2287u) &&
                               hitActor && hitActor != pawn && !isRecentlyThrown(hitActor) && BrutKindOf(hitActor) != 0) {
                        hit = true;
                    }
                    // AABB overlap against nearby destructibles/enemies/chunks (continuous 3D blade-ribbon sweep!)
                    const bool allowThrustMisc = (grimSword && bladeAlong >= 0.62f && effSpdM >= 1.45f && !g_impale.actor);
                    const float basePad = (isBrut ? 0.13f : swordBlade ? 0.24f : grimShield ? 0.26f : 0.24f) * ws;
                    float bestD = 1e9f;
                    auto liveTargetOrigin = [](const BrutTarget& t) -> Vec3f {
                        Vec3f loc = {};
                        if (t.actor && IsLiveObject(t.actor) && ActorLocation(t.actor, loc)) {
                            return { loc.x + (t.bOrig.x - t.loc.x), loc.y + (t.bOrig.y - t.loc.y), loc.z + (t.bOrig.z - t.loc.z) };
                        }
                        return t.bOrig;
                    };
                    for (int i = 0; i < g_brutNearN; i++) {
                        const BrutTarget& t = g_brutNear[i];
                        if (!Alive(t.actor) || (t.isRagdoll && !allowThrustMisc) || isRecentlyThrown(t.actor)) continue;
                        const Vec3f tOrig = liveTargetOrigin(t);
                        const float tPad = (stdMelee && (t.kind == kBrutDestruct || t.kind == kBrutChunk)) ? (0.40f * ws) : basePad;
                        Vec3f bestCp = {};
                        float d = 1e9f;
                        if (swordBlade) {
                            for (int bi = 0; bi < 4; ++bi) {
                                Vec3f cpB;
                                float dB = PointToAABB(bladePts[bi], tOrig, t.bExt, &cpB);
                                if (dB < d) { d = dB; bestCp = cpB; }
                                if (bi < 3) {
                                    Vec3f segMid = { 0.5f * (bladePts[bi].x + bladePts[bi + 1].x),
                                                     0.5f * (bladePts[bi].y + bladePts[bi + 1].y),
                                                     0.5f * (bladePts[bi].z + bladePts[bi + 1].z) };
                                    float dSeg = PointToAABB(segMid, tOrig, t.bExt, &cpB);
                                    if (dSeg < d) { d = dSeg; bestCp = cpB; }
                                    Vec3f segQ = {};
                                    PointSegDist2(tOrig, bladePts[bi], bladePts[bi + 1], &segQ);
                                    float dQ = PointToAABB(segQ, tOrig, t.bExt, &cpB);
                                    if (dQ < d) { d = dQ; bestCp = cpB; }
                                }
                                if (g_brutHands.prevBladeValid) {
                                    Vec3f sweepQ = {};
                                    PointSegDist2(tOrig, g_brutHands.prevBladePts[bi], bladePts[bi], &sweepQ);
                                    float dM = PointToAABB(sweepQ, tOrig, t.bExt, &cpB);
                                    if (dM < d) { d = dM; bestCp = cpB; }
                                }
                            }
                        } else {
                            Vec3f cp1, cp2, cp3;
                            d = PointToAABB(strikeOrigin, tOrig, t.bExt, &cp1);
                            bestCp = cp1;
                            float d2 = PointToAABB(ahead, t.bOrig, t.bExt, &cp2);
                            if (d2 < d) { d = d2; bestCp = cp2; }
                            if (stdMelee) {
                                float d3 = PointToAABB(fwdProbe, t.bOrig, t.bExt, &cp3);
                                if (d3 < d) { d = d3; bestCp = cp3; }
                            }
                        }
                        if (d < tPad) {
                            if (!hit && d < bestD) {
                                bestD = d;
                                hitActor = t.actor;
                                hitPos[0] = bestCp.x; hitPos[1] = bestCp.y; hitPos[2] = bestCp.z;
                                hit = true;
                            } else if (swordBlade && t.kind == kBrutEnemy && t.actor != hitActor && cleaveN < 2 &&
                                       !t.isRagdoll && !PawnIsDead(t.actor) && !IsFriendlyPawn(pawn, t.actor) && !targetRecentlyHit(t.actor)) {
                                cleaveExtra[cleaveN] = t.actor;
                                cleavePos[cleaveN][0] = bestCp.x; cleavePos[cleaveN][1] = bestCp.y; cleavePos[cleaveN][2] = bestCp.z;
                                cleaveN++;
                            }
                        }
                    }
                    if (hit) {
                        int hkCheck = BrutKindOf(hitActor);
                        if (((!swordBlade || g_handGrab[1 - h].isExplosive) && hitActor == g_handGrab[1 - h].actor) ||
                            IsActorAttachedToPawn(hitActor, pawn) || (isGrim && IsExplosiveGrabCanister(hitActor))) {
                            hit = false;
                        }
                        if (hit && hkCheck == kBrutEnemy && (!allowThrustMisc && PawnIsDead(hitActor) || IsFriendlyPawn(pawn, hitActor) ||
                            (!isBrut && targetRecentlyHit(hitActor)))) {
                            hit = false;
                        }
                        if (hit && stdMelee && hkCheck == kBrutEnemy && effSpdM < minSpd) {
                            hit = false;
                        }
                        if (hit && !isGiant && (hkCheck == kBrutDestruct || hkCheck == kBrutChunk) && effSpdM < 1.75f) {
                            hit = false;
                        }
                        if (hit && isBrut && (hkCheck == kBrutDestruct || hkCheck == kBrutChunk) && !gripped && spdM < 3.20f) {
                            hit = false;
                        }
                        if (hit && isBrut && (hkCheck == kBrutDestruct || hkCheck == kBrutChunk) && gripped && spdM < 2.40f) {
                            hit = false;
                        }
                        if (hit && !isBrut && gripped && effSpdM < 3.8f) {
                            hit = false;
                        }
                    }
                    // Swords cut perpendicular to the blade (vDir perpendicular to hilt->hit), so NEVER reject sword slashes by intoDot!
                    if (hit && !swordBlade) {
                        Vec3f toT = { hitPos[0] - curW.x, hitPos[1] - curW.y, hitPos[2] - curW.z };
                        float toL = sqrtf(toT.x * toT.x + toT.y * toT.y + toT.z * toT.z);
                        float intoDot = toL > 1.0f ? ((vDir.x * toT.x + vDir.y * toT.y + vDir.z * toT.z) / toL) : 1.0f;
                        int hkDot = BrutKindOf(hitActor);
                        float minDot = grimShield ? 0.18f
                                     : isBrut ? 0.45f
                                     : (stdMelee && (hkDot == kBrutDestruct || hkDot == kBrutChunk)) ? 0.15f
                                     : stdMelee ? 0.22f
                                     : 0.40f;
                        if (intoDot < minDot) hit = false;
                    }
                    if (hit) {
                        g_brutHands.smashAt[h] = now;
                        if (stdMelee || duelSword) s_stdLastMeleeAt = now;
                        g_meleeCdStart[h].store(now, std::memory_order_relaxed);
                        g_meleeCdDur[h].store(smashCdMs, std::memory_order_relaxed);
                        g_meleeEarlyAt[h].store(0, std::memory_order_relaxed);
                        if (stdMelee || duelSword) {
                            g_meleeCdStart[1 - h].store(now, std::memory_order_relaxed);
                            g_meleeCdDur[1 - h].store(smashCdMs, std::memory_order_relaxed);
                            g_meleeEarlyAt[1 - h].store(0, std::memory_order_relaxed);
                        }
                        int hk = BrutKindOf(hitActor);
                        float rad = isBrut ? ((hk == kBrutDestruct) ? (1.20f * ws) : (1.00f * ws))
                                  : swordBlade ? (0.75f * ws)
                                  : grimShield ? (0.60f * ws)
                                  : (0.32f * ws);
                        float vanillaDmg = 0.0f, vanillaMom = 0.0f;
                        uintptr_t vanillaDt = 0;
                        BodyVanillaMeleeAttack(vanillaDmg, vanillaDt, vanillaMom);
                        if (vanillaDmg < 10.0f || vanillaDmg > 300.0f) vanillaDmg = 45.0f;
                        float bashDmg = 115.0f, bashMom = 106066.0f;
                        uintptr_t bashDt = 0;
                        if (grimShield) BodyGrimlockDashOrBashAttack(bashDmg, bashDt, bashMom);
                        float shieldFinalDmg = fminf(fmaxf(bashDmg, 115.0f) + fminf(fmaxf((effSpdM - 1.70f) / 2.0f, 0.0f), 1.0f) * 115.0f, 230.0f) * (grimBlock ? 1.25f : 1.0f);
                        float brutDmg = (effSpdM >= 2.95f) ? 2500.0f
                                      : (450.0f + fminf(fmaxf((effSpdM - 2.25f) / 0.70f, 0.0f), 1.0f) * 700.0f);
                        float dmg = isBrut ? brutDmg
                                  : grimSword ? ((hk == kBrutEnemy) ? (fmaxf(vanillaDmg, 175.0f) + fminf(fmaxf((effSpdM - 1.65f) / 2.20f, 0.0f), 1.0f) * 185.0f)
                                                                  : fminf(fmaxf(effSpdM * 185.0f, 175.0f), 440.0f))
                                  : duelSword ? ((hk == kBrutEnemy) ? fminf(fmaxf(vanillaDmg, 55.0f), 95.0f) : fminf(fmaxf(effSpdM * 85.0f, 110.0f), 220.0f))
                                  : grimShield ? ((hk == kBrutEnemy) ? shieldFinalDmg : fminf(fmaxf(effSpdM * 135.0f, 150.0f), 340.0f))
                                  : (hk == kBrutEnemy) ? vanillaDmg
                                  : fminf(fmaxf(effSpdM * 55.0f, 90.0f), 175.0f);
                        float mom = isBrut ? 98000.0f
                                  : grimSword ? (vanillaMom > 100.0f ? vanillaMom : 117260.0f)
                                  : grimShield ? fmaxf(bashMom, 115000.0f)
                                  : duelSword ? 65000.0f
                                  : (vanillaMom > 100.0f ? vanillaMom : 45000.0f);
                        float pushS = isBrut ? fminf(fmaxf(effSpdM * 780.0f, 1250.0f), 2400.0f)
                                    : grimShield ? fminf(fmaxf(effSpdM * 310.0f, 520.0f), 880.0f)
                                    : (grimSword || duelSword) ? fminf(fmaxf(effSpdM * 250.0f, 400.0f), 720.0f)
                                    : fminf(fmaxf(effSpdM * 210.0f, 290.0f), 540.0f);
                        uintptr_t overrideDt = grimSword ? vanillaDt : grimShield ? bashDt : ((!isBrut && hk == kBrutEnemy) ? vanillaDt : 0);
                        // Blade & Sorcery style sword hit classification:
                        // THRUST IMPALE (point forward), POMMEL BASH (hilt backward), FLAT SLAP (broad side), or EDGE CUT (sharp).
                        const float pomD2 = (hitPos[0] - hp.x) * (hitPos[0] - hp.x) + (hitPos[1] - hp.y) * (hitPos[1] - hp.y) + (hitPos[2] - hp.z) * (hitPos[2] - hp.z);
                        const bool isThrust = swordBlade && bladeAlong >= 0.66f && effSpdM >= 1.50f && !g_impale.actor;
                        const bool canImpaleThrust = grimSword && isThrust;
                        const bool isPommel = swordBlade && !isThrust && bladeAlong <= -0.68f && effSpdM >= 1.50f && sqrtf(pomD2) <= 0.42f * ws;
                        const bool isFlatSlap = swordBlade && !isThrust && !isPommel && flatAlign > 0.72f && edgeAlign < 0.48f;
                        const char* strikeMode = !swordBlade ? "hit" : canImpaleThrust ? "THRUST IMPALE" : isThrust ? "THRUST" : isPommel ? "POMMEL BASH" : isFlatSlap ? "FLAT SLAP" : "EDGE CUT";
                        if (isFlatSlap) {
                            dmg *= 0.42f;
                            pushS *= 1.55f;
                            cleaveN = 0;
                        } else if (isPommel) {
                            dmg *= 0.55f;
                            mom *= 1.25f;
                            pushS *= 1.35f;
                            cleaveN = 0;
                        } else if (swordBlade && !isThrust) {
                            dmg *= (1.0f + 0.22f * edgeAlign);
                        }
                        bool impaled = false, stabbed = false;
                        if (canImpaleThrust && (hk == kBrutEnemy || (hk == kBrutChunk && !(isGrim && IsExplosiveGrabCanister(hitActor))))) {
                            const float hitAlong = (hitPos[0] - hp.x) * bAxis.x + (hitPos[1] - hp.y) * bAxis.y + (hitPos[2] - hp.z) * bAxis.z;
                            Vec3f bO = {}, bE = {}, aLoc = {};
                            float bR = 0.0f;
                            bool bVis = false;
                            const bool haveB = ActorLocation(hitActor, aLoc) && ActorWorldBounds(hitActor, bO, bE, bR, bVis);
                            const bool targetIsRag = (hk == kBrutEnemy && PawnIsDead(hitActor));
                            const bool targetIsChunk = (hk == kBrutChunk);
                            int hpNow = 0, hpMax = 0;
                            if (hk == kBrutEnemy && !targetIsRag) PawnReadHealth(hitActor, hpNow, hpMax);
                            const float stabDmg = 150.0f + fminf(fmaxf((effSpdM - 1.50f) / 2.20f, 0.0f), 1.0f) * 60.0f;
                            const bool small = haveB && bR <= (targetIsChunk ? 0.85f * ws : 1.75f * ws) && (targetIsRag || targetIsChunk || hpMax <= 1500);
                            const bool mp = EngineIsMultiplayer(pawn);
                            const bool canSkewer = small && (!mp || targetIsChunk) && hitAlong > 0.14f * ws &&
                                                   hitActor != g_handGrab[1 - h].actor &&
                                                   (targetIsRag || targetIsChunk || hpNow <= 0 || (float)hpNow > stabDmg + 1.0f);
                            if (canSkewer) {
                                if (!targetIsRag && !targetIsChunk) {
                                    stabbed = true;
                                    markTargetHit(hitActor);
                                    BruticusApplySmash(pawn, hitActor, hitPos, rad, stabDmg, mom, &vDir, 0.0f, false, overrideDt);
                                }
                                if (targetIsChunk || targetIsRag || (Alive(hitActor) && !PawnIsDead(hitActor))) {
                                    ClearThrownFor(hitActor);
                                    SwordImpale& im = g_impale;
                                    im = {};
                                    im.actor = hitActor;
                                    im.pawn = pawn;
                                    im.kind = hk;
                                    im.isRagdoll = targetIsRag;
                                    im.rbComp = (targetIsRag || targetIsChunk) ? FindActorRBComp(hitActor) : 0;
                                    im.halfExt = { fmaxf(bE.x, 10.0f), fmaxf(bE.y, 10.0f), fmaxf(bE.z, 10.0f) };
                                    im.boundsOff = { bO.x - aLoc.x, bO.y - aLoc.y, bO.z - aLoc.z };
                                    const float cAlong = (bO.x - hp.x) * bAxis.x + (bO.y - hp.y) * bAxis.y + (bO.z - hp.z) * bAxis.z;
                                    im.depth = fminf(fmaxf(cAlong, 0.36f * ws), 0.88f * ws);
                                    im.prevCenter = bO;
                                    const Mat3 bFrame = BuildBladeFrame(bAxis, hrot);
                                    if (im.rbComp && IsLiveObject(im.rbComp)) {
                                        EngineRBSetGravityFactor(im.rbComp, 0.0f, im.isRagdoll);
                                        if (im.isRagdoll) {
                                            float bw[3] = {}, bq[4] = { 0, 0, 0, 1 };
                                            EngineFindClosestRBBone(im.rbComp, &bO.x, im.boneFN, bw, bq);
                                        }
                                    }
                                    int aRot[3] = {};
                                    if (ReadActorRot(hitActor, aRot)) {
                                        im.localRot = Mul(Transpose3(bFrame), RotatorToMat(aRot[0], aRot[1], aRot[2]));
                                        im.hasRot = true;
                                    }
                                    im.dmgType = overrideDt;
                                    im.at = now;
                                    im.tickAt = now + 500;
                                    if (!StealDeferredColRestore(hitActor, im.savedCol))
                                        EngineSuppressActorPawnCollision(hitActor, pawn, im.savedCol);
                                    if (targetIsChunk) ProtectChunk(hitActor, true);
                                    if (!targetIsRag && !targetIsChunk) {
                                        uintptr_t animComp = 0, animSlot = 0;
                                        if (EngineFindPawnAnimSlot(hitActor, animComp, animSlot) && animSlot) {
                                            uint32_t heldFN = EngineFindAnimFName(animComp, "Grapple_Held_Loop");
                                            if (heldFN) {
                                                float dur = EnginePlaySlotAnim(animSlot, heldFN, 1.0f, 0.10f, 0.15f, true, true, false);
                                                im.animSlot = animSlot;
                                                im.heldFN = heldFN;
                                                im.throwFN = EngineFindAnimFName(animComp, "Grapple_Throw_Victim");
                                                im.animCheckAt = now;
                                                im.animNextAt = now + (DWORD)(fmaxf(dur * 0.90f, 0.50f) * 1000.0f);
                                                SuppressHeldEnemyAI(hitActor, pawn, now);
                                            }
                                        }
                                    }
                                    impaled = true;
                                    stabbed = true;
                                    g_brutNearDirty = true;
                                    VRHapticEx(h, 0.96f, 0.14f, 185.0f);
                                }
                            }
                            char cn[96] = "?";
                            ClassName(hitActor, cn, sizeof cn);
                            Log("pull: sword thrust (along %.2f, %.1f m/s, hit %.2f ws out) -> %s %08X bRad %.0f (%.2f ws) hp %d/%d%s -> %s",
                                bladeAlong, effSpdM, hitAlong / fmaxf(ws, 1.0f), cn, (unsigned)hitActor, bR, bR / fmaxf(ws, 1.0f),
                                hpNow, hpMax, mp ? " MP" : "",
                                impaled ? "IMPALED" : canSkewer ? "stab killed it" : "plain hit");
                        }
                        if (!stabbed) {
                            if (!isBrut && hk == kBrutEnemy && !PawnIsDead(hitActor)) markTargetHit(hitActor);
                            const bool wantKb = grimSword || grimShield || duelSword;
                            const bool wantSplash = grimShield;
                            BruticusApplySmash(pawn, hitActor, hitPos, rad, dmg, mom, &vDir, pushS, isBrut, overrideDt, wantKb, wantSplash);
                            if (swordBlade) {
                                BodyTriggerSwordHitStop(isPommel ? 0.032f : isFlatSlap ? 0.036f : 0.055f, isFlatSlap ? 0.28f : 0.18f);
                                VRHapticEx(h, isFlatSlap ? 0.72f : 0.96f, isFlatSlap ? 0.07f : 0.095f,
                                           isPommel ? 125.0f : isFlatSlap ? 205.0f : 165.0f);
                                // Cleave up to 2 extra enemies swept along the blade arc on edge cuts!
                                for (int ci = 0; ci < cleaveN; ++ci) {
                                    if (!Alive(cleaveExtra[ci]) || PawnIsDead(cleaveExtra[ci])) continue;
                                    markTargetHit(cleaveExtra[ci]);
                                    BruticusApplySmash(pawn, cleaveExtra[ci], cleavePos[ci], rad, dmg * 0.85f, mom, &vDir, pushS * 0.85f, false, overrideDt, true, false);
                                }
                            } else if (grimShield) {
                                VRHapticEx(0, 1.0f, 0.13f, 120.0f);
                            } else {
                                VRBuzz(h, isGiant ? 0.95f : fminf(0.45f + effSpdM * 0.14f, 0.90f), isGiant ? 0.10f : 0.065f);
                            }
                            char cn[96] = "?";
                            ClassName(hitActor, cn, sizeof cn);
                            Log("pull: %s [%s] (%s hand, %.1f m/s, dmg=%.0f, along %.2f, edge %.2f, flat %.2f, cleave=%d%s) -> %s %08X at %.0f %.0f %.0f",
                                isBrut ? "Bruticus" : duelSword ? "Final Duel Sword" : grimSword ? "Grimlock Sword" : grimShield ? "Grimlock Shield" : "physical",
                                strikeMode, h ? "right" : "left", effSpdM, dmg, bladeAlong, edgeAlign, flatAlign, cleaveN, (grimShield && grimBlock) ? ", braced" : "",
                                cn, (unsigned)hitActor, hitPos[0], hitPos[1], hitPos[2]);
                        }
                    } else if (duelSword && hitWorldWall) {
                        // Fast sword slash striking solid world wall/floor/pillar: metallic clang + brief rebound hit-stop!
                        static DWORD s_wallClangAt = 0;
                        if (now - s_wallClangAt >= 240u) {
                            s_wallClangAt = now;
                            BodyTriggerSwordHitStop(0.048f, 0.20f);
                            VRHapticEx(h, fminf(0.45f + effSpdM * 0.14f, 0.88f), 0.060f, 240.0f);
                        }
                    }
                }
            }
            if (swordBlade) {
                for (int bi = 0; bi < 4; ++bi) g_brutHands.prevBladePts[bi] = bladePts[bi];
                g_brutHands.prevBladeValid = true;
            } else if (h == 1) {
                g_brutHands.prevBladeValid = false;
            }
        }
        g_brutHands.prevWorld[h] = curW;
        g_brutHands.prevLocal[h] = curLocal;
        g_brutHands.prevRot[h] = hrot;
        g_brutHands.valid[h] = true;
    }

    // 2b) Grimlock sword impale: the skewered enemy/ragdoll/chunk rides the blade with dynamic penetration depth!
    if (g_impale.actor) {
        SwordImpale& im = g_impale;
        char swName[64] = {};
        WeaponsInHandName(swName, sizeof swName);
        Vec3f hp = {}, hrv = {};
        Mat3 hrot = {};
        const bool haveDuelSw = WeaponsSwordDuel();
        const bool swordGone = (!isGrim && !haveDuelSw) || (isGrim && (rightEmpty || !strstr(swName, "Sword")));
        if (im.pawn != pawn || !Alive(im.actor)) {
            DeferRestoreCollision(im.savedCol, now, 120u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
            im = {};
        } else if (!im.isRagdoll && im.kind == kBrutEnemy && PawnIsDead(im.actor)) {
            Log("pull: Grimlock sword impale ended (killed on the blade): %08X after %u ms", (unsigned)im.actor, (unsigned)(now - im.at));
            DeferRestoreCollision(im.savedCol, now, 160u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
            im = {};
        } else if (g_handGrab[0].actor == im.actor || g_handGrab[1].actor == im.actor) {
            Log("pull: sword impale ended (taken off the blade by hand): %08X", (unsigned)im.actor);
            DeferRestoreCollision(im.savedCol, now, 120u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
            im = {};
        } else if (swordGone || !HandWorldMat(pawn, 1, hp, hrot, hrv)) {
            SwordImpaleRelease(ws, {}, "sword gone");
        } else if (now - im.at > 6500) {
            SwordImpaleRelease(ws, {}, "slid off (6.5 s)");
        } else {
            const Vec3 hf = isGrim ? GrimBladeAxis(hrot) : hrot.col(0);   // active blade axis
            const Mat3 bFrame = BuildBladeFrame(hf, hrot);
            const bool grace = (now - im.at < 280) || turnTeleGuarded;
            float rl[3] = {}, ra[3] = {};
            Vec3f vH = {}, wA = {};
            if (CameraRawHandVel(1, rl, ra)) {
                vH = { rl[0] * bodyCY - rl[1] * bodySY, rl[0] * bodySY + rl[1] * bodyCY, rl[2] };
                wA = { ra[0] * bodyCY - ra[1] * bodySY, ra[0] * bodySY + ra[1] * bodyCY, ra[2] };
            } else {
                const Vec3f& rv = g_brutHands.relVel[1];
                vH = { rv.x / fmaxf(ws, 1.0f), rv.y / fmaxf(ws, 1.0f), rv.z / fmaxf(ws, 1.0f) };
            }
            const float handAlong = vH.x * hf.x + vH.y * hf.y + vH.z * hf.z;
            if (!grace && dt > 0.0005f && fabsf(handAlong) > 0.85f) {
                const float slideM = handAlong > 0.0f ? (handAlong - 0.85f) : (handAlong + 0.85f);
                im.depth -= slideM * ws * dt * 0.42f;
                if (im.depth < 0.24f * ws) im.depth = 0.24f * ws;
                if (im.depth > 1.15f * ws) im.depth = 1.15f * ws;
            }
            const float dM = im.depth / fmaxf(ws, 1.0f);
            const Vec3f lever = { hf.x * dM, hf.y * dM, hf.z * dM };
            const Vec3f vT = { vH.x + wA.y * lever.z - wA.z * lever.y,
                               vH.y + wA.z * lever.x - wA.x * lever.z,
                               vH.z + wA.x * lever.y - wA.y * lever.x };
            const float tipAlong = vT.x * hf.x + vT.y * hf.y + vT.z * hf.z;
            const Vec3f vPerp = { vT.x - hf.x * tipAlong, vT.y - hf.y * tipAlong, vT.z - hf.z * tipAlong };
            const float perpM = sqrtf(vPerp.x * vPerp.x + vPerp.y * vPerp.y + vPerp.z * vPerp.z);
            const float tipM = sqrtf(vT.x * vT.x + vT.y * vT.y + vT.z * vT.z);
            const uintptr_t ctrl = PawnController(pawn);

            Vec3f want = { hp.x + hf.x * im.depth, hp.y + hf.y * im.depth, hp.z + hf.z * im.depth };
            {
                const float minR = (isGrim ? 150.0f : 80.0f) + fmaxf(im.halfExt.x, im.halfExt.y) * 0.6f;
                float dxP = want.x - pawnPos.x, dyP = want.y - pawnPos.y;
                float hD = sqrtf(dxP * dxP + dyP * dyP);
                if (hD < minR) {
                    if (hD > 2.0f) { want.x = pawnPos.x + dxP / hD * minR; want.y = pawnPos.y + dyP / hD * minR; }
                    else { want.x = pawnPos.x + hf.x * minR; want.y = pawnPos.y + hf.y * minR; }
                }
            }
            bool floorSlam = false;
            {
                float fA[3] = { want.x, want.y, want.z + im.halfExt.z };
                float fB[3] = { want.x, want.y, want.z - im.halfExt.z - 0.30f * ws };
                float fH[3] = {};
                if (WorldLineHit(pawn, fA, fB, fH, nullptr, 0x2286u)) {
                    const float minZ = fH[2] + im.halfExt.z * 0.90f;
                    if (want.z < minZ) {
                        const float pen = minZ - want.z;
                        want.z = minZ;
                        if (!grace && vT.z < -2.2f && pen > 0.05f * ws) floorSlam = true;
                    }
                }
            }
            bool wallSlam = false;
            Vec3f wallN = {};
            if (!grace) {
                const float r = fminf(fmaxf(fminf(im.halfExt.x, im.halfExt.y) * 0.6f, 12.0f), 0.25f * ws);
                float pa[3] = { im.prevCenter.x, im.prevCenter.y, im.prevCenter.z };
                float pb[3] = { want.x, want.y, want.z };
                float sP[3] = {}, sN[3] = {}, sT = 1.0f;
                uintptr_t sA = 0;
                if (WorldProjectileSweep(pawn, pa, pb, r, sP, sN, &sT, &sA) && sA != im.actor && sA != pawn &&
                    (!sA || BrutKindOf(sA) != kBrutEnemy)) {
                    float nl = sqrtf(sN[0] * sN[0] + sN[1] * sN[1] + sN[2] * sN[2]);
                    if (nl > 0.1f) { sN[0] /= nl; sN[1] /= nl; sN[2] /= nl; }
                    else { sN[0] = 0.0f; sN[1] = 0.0f; sN[2] = 1.0f; }
                    want = { sP[0] + sN[0] * (r + 2.0f), sP[1] + sN[1] * (r + 2.0f), sP[2] + sN[2] * (r + 2.0f) };
                    const float into = -(vT.x * sN[0] + vT.y * sN[1] + vT.z * sN[2]);
                    if (into > 2.2f && sN[2] < 0.7f) { wallSlam = true; wallN = { sN[0], sN[1], sN[2] }; }
                }
            }
            if (turnTeleGuarded) im.prevCenter = want;

            const Vec3f actorP = { want.x - im.boundsOff.x, want.y - im.boundsOff.y, want.z - im.boundsOff.z };
            if ((im.isRagdoll || im.kind == kBrutChunk) && im.rbComp && IsLiveObject(im.rbComp)) {
                EngineRBSetGravityFactor(im.rbComp, 0.0f, im.isRagdoll);
                if (im.isRagdoll) {
                    EngineRBWakeAll(im.rbComp);
                    Vec3f aNow = actorP;
                    ActorLocation(im.actor, aNow);
                    float vAll[3] = {
                        (actorP.x - aNow.x) * 14.0f + vT.x * ws * 0.5f,
                        (actorP.y - aNow.y) * 14.0f + vT.y * ws * 0.5f,
                        (actorP.z - aNow.z) * 14.0f + vT.z * ws * 0.5f
                    };
                    EngineRBSetAllBodiesVel(im.rbComp, vAll, false);
                    if (im.boneFN) {
                        EngineRBSetPosition(im.rbComp, &actorP.x, im.boneFN);
                        float zv[3] = { 0.0f, 0.0f, 0.0f };
                        EngineRBSetLinearVelocity(im.rbComp, zv, im.boneFN);
                        EngineRBSetAngularVelocity(im.rbComp, zv, im.boneFN);
                    }
                } else {
                    EngineRBWake(im.rbComp);
                    EngineRBSetPosition(im.rbComp, &actorP.x);
                    if (im.hasRot) {
                        float qWant[4] = {};
                        Mat3ToQuat(Mul(bFrame, im.localRot), qWant);
                        EngineRBSetRotation(im.rbComp, qWant);
                    }
                    float zv[3] = { 0.0f, 0.0f, 0.0f };
                    EngineRBSetLinearVelocity(im.rbComp, zv);
                    EngineRBSetAngularVelocity(im.rbComp, zv);
                }
            } else {
                MoveActor(im.actor, actorP, true);
                static int s_impPhysOff = -2, s_impVelOff = -2;
                if (s_impPhysOff == -2) s_impPhysOff = PropOffset("Engine.Actor.physics");
                if (s_impVelOff == -2) s_impVelOff = PropOffset("Engine.Actor.Velocity");
                if (s_impPhysOff >= 0) *(volatile uint8_t*)(im.actor + s_impPhysOff) = 0;   // PHYS_None while skewered -> zero gravity jitter
                if (s_impVelOff >= 0) {
                    volatile float* iv = (float*)(im.actor + s_impVelOff);
                    iv[0] = 0.0f; iv[1] = 0.0f; iv[2] = 0.0f;
                }
                if (im.hasRot) {
                    int r[3] = {};
                    MatToRotator(Mul(bFrame, im.localRot), r[0], r[1], r[2]);
                    WriteActorRot(im.actor, r);
                }
            }
            im.prevCenter = want;
            if (!im.isRagdoll && im.kind == kBrutEnemy && !PawnIsDead(im.actor)) {
                SuppressHeldEnemyAI(im.actor, pawn, now);
                if (im.animSlot && im.heldFN)
                    MaintainHeldEnemyAnim(im.actor, im.animSlot, im.heldFN, 0, im.animNextAt, im.animCheckAt, now);
            }
            float wantA[3] = { want.x, want.y, want.z };
            float zeroMom[3] = { 0.0f, 0.0f, 0.0f };
            const uintptr_t hitComp = TargetHitComponent(im.actor, im.kind ? im.kind : kBrutEnemy);

            // Deep-hilt pierce bonus when thrusting further down the blade into a live enemy
            if (!grace && !im.hiltDeepHit && !im.isRagdoll && im.kind == kBrutEnemy && im.depth <= 0.36f * ws && handAlong > 0.75f) {
                im.hiltDeepHit = true;
                Vec3f hfF = { hf.x, hf.y, hf.z };
                BruticusApplySmash(pawn, im.actor, wantA, 0.4f * ws, 75.0f, 40000.0f, &hfF, 0.0f, false, im.dmgType);
                VRHapticEx(1, 0.95f, 0.09f, 150.0f);
            }

            // Club another enemy with the skewered one (both take a hit, 450 ms apart).
            if (!grace && tipM > 2.4f && now - im.bashAt >= 450) {
                for (int i = 0; i < g_brutNearN; i++) {
                    const BrutTarget& t = g_brutNear[i];
                    if (t.kind != kBrutEnemy || t.actor == im.actor || t.isRagdoll || !Alive(t.actor) ||
                        PawnIsDead(t.actor) || IsFriendlyPawn(pawn, t.actor)) continue;
                    if (PointToAABB(want, t.bOrig, t.bExt) > fmaxf(im.halfExt.x, im.halfExt.y) * 0.8f) continue;
                    im.bashAt = now;
                    Vec3f bDir = { vT.x / tipM, vT.y / tipM, vT.z / tipM };
                    BruticusApplySmash(pawn, t.actor, wantA, 0.5f * ws, 160.0f, 117260.0f, &bDir, 0.0f, false, im.dmgType);
                    if (!im.isRagdoll && im.kind == kBrutEnemy)
                        EngineTakeDamage(im.actor, ctrl, pawn, hitComp, wantA, zeroMom, 60.0f, im.dmgType);
                    VRBuzz(1, 0.95f, 0.10f);
                    Log("pull: clubbed %08X with impaled %08X (%.1f m/s)", (unsigned)t.actor, (unsigned)im.actor, tipM);
                    break;
                }
            }

            if (!im.isRagdoll && im.kind == kBrutEnemy && (!Alive(im.actor) || PawnIsDead(im.actor))) {
                // killed on blade: released next frame with deferred collision restore
            } else if (!grace && ((handAlong < -1.25f && perpM < 2.6f) || (im.depth >= 1.10f * ws && handAlong < -0.55f))) {
                Vec3f back = { -hf.x, -hf.y, -hf.z };
                if (!im.isRagdoll && im.kind == kBrutEnemy)
                    BruticusApplySmash(pawn, im.actor, wantA, 0.5f * ws, 140.0f, 60000.0f, &back, 0.0f, false, im.dmgType);
                VRBuzz(1, 0.80f, 0.12f);
                g_brutHands.smashAt[1] = now + 200;
                SwordImpaleRelease(ws, {}, "pulled out");
            } else if (floorSlam || wallSlam) {
                Vec3f sDir = wallSlam ? Vec3f{ -wallN.x, -wallN.y, -wallN.z } : Vec3f{ 0.0f, 0.0f, -1.0f };
                if (!im.isRagdoll && im.kind == kBrutEnemy)
                    BruticusApplySmash(pawn, im.actor, wantA, 0.5f * ws, floorSlam ? 220.0f : 200.0f, 117260.0f, &sDir, 0.0f, false, im.dmgType);
                VRBuzz(1, 1.0f, 0.18f);
                VRBuzz(0, 0.55f, 0.10f);
                g_brutHands.smashAt[1] = now + 250;
                Vec3f bounce = wallSlam ? Vec3f{ wallN.x * 220.0f, wallN.y * 220.0f, 120.0f } : Vec3f{};
                SwordImpaleRelease(ws, bounce, floorSlam ? "slammed into the floor" : "slammed into a wall");
            } else if (!grace && perpM > 3.0f && tipAlong > -1.5f) {
                Vec3f offW = { hf.x * im.depth, hf.y * im.depth, hf.z * im.depth };
                Vec3f linV = {}, angV = {};
                ComputeThrowVel(1, offW, linV, angV);
                float spd = sqrtf(linV.x * linV.x + linV.y * linV.y + linV.z * linV.z);
                Vec3f perpV = { vPerp.x * (ws * 1.45f), vPerp.y * (ws * 1.45f), fmaxf(vPerp.z * (ws * 1.45f), 260.0f) };
                float pSpd = sqrtf(perpV.x * perpV.x + perpV.y * perpV.y + perpV.z * perpV.z);
                if (pSpd > spd) { linV = perpV; spd = pSpd; }
                const float minFling = 2200.0f, maxFling = 4600.0f;
                if (spd > 1.0f && (spd < minFling || spd > maxFling)) {
                    const float s = (spd < minFling ? minFling : maxFling) / spd;
                    linV = { linV.x * s, linV.y * s, linV.z * s };
                }
                VRBuzz(1, 0.85f, 0.09f);
                g_brutHands.smashAt[1] = now + 200;
                SwordImpaleRelease(ws, linV, "flung off");
            } else {
                if (now >= im.tickAt) {
                    im.tickAt = now + 500;
                    if (!im.isRagdoll && im.kind == kBrutEnemy)
                        EngineTakeDamage(im.actor, ctrl, pawn, hitComp, wantA, zeroMom, 10.0f, im.dmgType);
                    VRBuzz(1, 0.35f, 0.03f);
                } else if (now - im.buzzAt >= 140) {
                    im.buzzAt = now;
                    VRBuzz(1, fminf(0.12f + tipM * 0.05f, 0.30f), 0.025f);   // the weight on the blade
                }
            }
        }
    }

    // 3) Vortex Rotor Shield continuous physical chopping (LT only): slices BOTH free targets AND enemies/chunks
    //    held right in Bruticus's right hand (bring a grabbed Autobot into your spinning rotor to slice them live!).
    if (shieldOn && now - g_brutHands.shieldChopAt >= 90) {
        float hp[3], hf[3], hr[3];
        if (HandWorld(pawn, 0, hp, hf, hr)) {
            Vec3f shN = { hf[0], hf[1], hf[2] };
            Vec3f rotorC = { hp[0] + hf[0] * (0.06f * ws), hp[1] + hf[1] * (0.06f * ws), hp[2] + hf[2] * (0.06f * ws) };
            float hitPos[3] = { rotorC.x, rotorC.y, rotorC.z };
            uintptr_t hitActor = 0;
            bool chopped = false;
            bool choppedHeld = false;
            const float pad = 0.62f * ws;
            // Priority check: enemy or debris chunk currently held in Bruticus's right hand brought near the spinning blades!
            if (g_handGrab[1].actor && Alive(g_handGrab[1].actor)) {
                Vec3f heldLoc = {};
                if (ActorLocation(g_handGrab[1].actor, heldLoc)) {
                    float dx = heldLoc.x - rotorC.x, dy = heldLoc.y - rotorC.y, dz = heldLoc.z - rotorC.z;
                    if (dx * dx + dy * dy + dz * dz <= (0.78f * ws) * (0.78f * ws)) {
                        hitActor = g_handGrab[1].actor;
                        hitPos[0] = heldLoc.x; hitPos[1] = heldLoc.y; hitPos[2] = heldLoc.z;
                        chopped = true;
                        choppedHeld = true;
                    }
                }
            }
            float bestD = pad;
            if (!chopped) {
                for (int i = 0; i < g_brutNearN; i++) {
                    const BrutTarget& t = g_brutNear[i];
                    if (!Alive(t.actor)) continue;
            if (isGrim && t.kind == kBrutEnemy && !t.isRagdoll && IsHeavyUnliftableEnemy(t.actor, t.bRad, &t.bExt)) continue;
                    Vec3f cp;
                    float d = PointToAABB(rotorC, t.bOrig, t.bExt, &cp);
                    if (d < bestD) {
                        bestD = d;
                        hitActor = t.actor;
                        hitPos[0] = cp.x; hitPos[1] = cp.y; hitPos[2] = cp.z;
                        chopped = true;
                    }
                }
            }
            if (!chopped) {
                Vec3f tip = { rotorC.x + shN.x * 0.50f * ws, rotorC.y + shN.y * 0.50f * ws, rotorC.z + shN.z * 0.50f * ws };
                if (WorldSweepHit(pawn, rotorC, tip, 0.38f * ws, hitPos, &hitActor, 0x2287u) &&
                    hitActor && hitActor != pawn && BrutKindOf(hitActor) != 0) {
                    chopped = true;
                }
            }
            if (chopped) {
                g_brutHands.shieldChopAt = now;
                Vec3f outDir = { shN.x, shN.y, fmaxf(shN.z, 0.25f) };
                BruticusApplySmash(pawn, hitActor, hitPos, 1.45f * ws, 2500.0f, 95000.0f, &outDir, 1450.0f);
                VRBuzz(0, 0.95f, 0.08f);
                if (choppedHeld || hitActor == g_handGrab[1].actor) {
                    VRBuzz(1, 0.95f, 0.10f);
                    if (!Alive(hitActor) || PawnIsDead(hitActor) || g_handGrab[1].kind == kBrutChunk) {
                        DeferRestoreCollision(g_handGrab[1].savedCol, now, 160u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                        SetSharedHeldPose(1, false, nullptr, nullptr, 0.0f);
                        g_handGrab[1] = {};
                    }
                }
                char cn[96] = "?";
                ClassName(hitActor, cn, sizeof cn);
                Log("pull: Bruticus rotor shield chopped %s%s %08X at %.0f %.0f %.0f",
                    choppedHeld ? "HELD " : "", cn, (unsigned)hitActor, hitPos[0], hitPos[1], hitPos[2]);
            }
        }
    }

    // Legacy explicit swing impulse (if triggered by scripted fallback)
    if (isBrut && InterlockedExchange(&g_brutSwing.pending, 0)) {
        float hp[3], hf[3], hr[3];
        if (HandWorld(pawn, g_brutSwing.hand, hp, hf, hr)) {
            Vec3f dir = { g_brutSwing.dir[0], g_brutSwing.dir[1], g_brutSwing.dir[2] };
            BruticusApplySmash(pawn, 0, hp, 2.2f * ws, 2500.0f, 95000.0f, &dir, 1650.0f);
        }
    } else if (!isBrut) {
        InterlockedExchange(&g_brutSwing.pending, 0);
    }

    // 4) Per-hand Physical Grab, Lift, Rotate, Hand-to-Hand Regrip & Throw (Boneworks / Half-Life: Alyx style!)
    //    - Tight physical reach + fresh grip press (no long-range vacuum!)
    //    - Seamless Left <-> Right <-> Left regrip/transfer on held objects & ragdolls
    //    - Dead ragdolls grabbed by EXACT closest limb/head/torso bone (SetRBPosition on that bone ONLY, natural dangling!)
    static bool s_needReGrip[2] = {};
    static bool s_gripWas[2] = {};
    static DWORD s_gripEdgeAt[2] = {};

    auto attachGrab = [&](HandPropGrab& dst, uintptr_t act, int kind, bool isRag,
                          const Vec3f& curLoc, const Vec3f& bOrig, const Vec3f& bExt, float bRad,
                          int handIdx, const Vec3f& handPos, const Mat3& handRot, bool transferred) {
        ClearThrownFor(act);
        if (kind == kBrutChunk) ProtectChunk(act, true);
        dst = {};
        dst.actor = act;
        dst.kind = kind;
        dst.grabAt = now;
        dst.isExplosive = IsThrowableCanisterActor(act) || IsExplosiveGrabCanister(act);
        if (dst.isExplosive) SetThrowableArmed(act, false, false);
        dst.rbComp = FindActorRBComp(act);
        dst.isRigidBody = (dst.rbComp != 0);
        dst.halfExt = { fmaxf(bExt.x, 10.0f), fmaxf(bExt.y, 10.0f), fmaxf(bExt.z, 10.0f) };
        dst.boundsOff = { bOrig.x - curLoc.x, bOrig.y - curLoc.y, bOrig.z - curLoc.z };
        Vec3 hfwP = handRot.col(0);
        Vec3f preSurfPt = curLoc;
        const bool preRealSurfHit = !(isGiant && kind == kBrutEnemy && !isRag && !PawnIsDead(act)) &&
            FindPropSurfacePoint(pawn, act, handPos, Vec3f{ hfwP.x, hfwP.y, hfwP.z }, bOrig, bRad, preSurfPt);
        if (!StealDeferredColRestore(act, dst.savedCol))
            EngineSuppressActorPawnCollision(act, pawn, dst.savedCol);
        Mat3 hInv = Transpose3(handRot);
        if (isGiant && kind == kBrutEnemy && !isRag && !PawnIsDead(act)) {
            uintptr_t animComp = 0, animSlot = 0;
            if (EngineFindPawnAnimSlot(act, animComp, animSlot) && animSlot) {
                uint32_t heldFN = EngineFindAnimFName(animComp, "Grapple_Held_Loop");
                if (heldFN) {
                    uint32_t grabFN = transferred ? 0 : EngineFindAnimFName(animComp, "Grapple_Grab_Victim");
                    uint32_t playFN = grabFN ? grabFN : heldFN;
                    float dur = EnginePlaySlotAnim(animSlot, playFN, 1.0f, 0.10f, 0.15f, playFN == heldFN, true, false);
                    dst.grabAnimSlot = animSlot;
                    dst.grabAnimFN = heldFN;
                    dst.grabIntroFN = grabFN;
                    dst.throwAnimFN = EngineFindAnimFName(animComp, "Grapple_Throw_Victim");
                    dst.grabAnimCheckAt = now;
                    dst.grabAnimNextAt = now + (DWORD)(fmaxf(dur * (grabFN ? 0.92f : 0.90f), 0.35f) * 1000.0f);
                    SuppressHeldEnemyAI(act, pawn, now);
                }
            }
        }

        // Dead NPC ragdoll or multi-body SkeletalMesh ragdoll: grab the EXACT closest dynamic Havok limb/head/torso bone!
        bool ragCandidate = isRag || (kind == kBrutEnemy && PawnIsDead(act));
        uint32_t boneFN = 0;
        float boneW[3] = {}, boneQ[4] = { 0, 0, 0, 1 };
        char boneNm[64] = "";
        if (dst.isRigidBody && dst.rbComp &&
            EngineFindClosestRBBone(dst.rbComp, &handPos.x, boneFN, boneW, boneQ, boneNm, sizeof boneNm) &&
            (ragCandidate || kind == kBrutChunk)) {
            dst.isRagdoll = true;
            dst.grabBoneName = boneFN;
            if (kind == kBrutEnemy) {
                EngineRBSetGravityFactor(dst.rbComp, 0.25f, true);
                EngineRBWakeAll(dst.rbComp);
            } else {
                // Multi-bone fractured destructible chunks: wake ONLY the grabbed chunk bone so sibling debris never follows!
                EngineRBWake(dst.rbComp, boneFN);
            }
            Vec3f relW = { boneW[0] - handPos.x, boneW[1] - handPos.y, boneW[2] - handPos.z };
            float rLen = sqrtf(relW.x * relW.x + relW.y * relW.y + relW.z * relW.z);
            float maxOff = isGiant ? (0.20f * ws) : (0.12f * ws);
            if (rLen > maxOff && rLen > 1e-3f) {
                float s = maxOff / rLen;
                relW = { relW.x * s, relW.y * s, relW.z * s };
            }
            Vec3 locInH = Mul(hInv, Vec3{ relW.x, relW.y, relW.z });
            dst.localPos = { locInH.x, locInH.y, locInH.z };
            dst.localRot = Mul(hInv, QuatToMat3(boneQ));
            dst.hasRot = true;
            ComputeGripPoseHints(act, kind, true, dst.isExplosive, bOrig, bExt,
                                 Vec3f{ boneW[0], boneW[1], boneW[2] }, handPos, handRot,
                                 dst.hasSurfPose, dst.localSurfN, dst.fingerCurl, dst.palmPadUU);
            Vec3 surfW = Mul(handRot, Vec3{ dst.localSurfN.x, dst.localSurfN.y, dst.localSurfN.z });
            float sW[3] = { surfW.x, surfW.y, surfW.z };
            SetSharedHeldPose(handIdx, dst.hasSurfPose, sW, dst.fingerCurl, dst.palmPadUU);
            VRBuzz(handIdx, isGiant ? 0.80f : 0.42f, isGiant ? 0.07f : 0.04f);
            char cn[96] = "?";
            ClassName(act, cn, sizeof cn);
            Log("pull: %s %s ragdoll %s %08X by bone '%s' with %s hand",
                isBrut ? "Bruticus" : isGrim ? "Grimlock" : "hand",
                transferred ? "regripped" : "grabbed", cn, (unsigned)act, boneNm, handIdx ? "right" : "left");
            return;
        }

        // Live enemy in a giant's hand (Grimlock / Bruticus): part-specific targeted bone (HEAD, L_ARM, R_ARM, LEG, TORSO).
        if (isGiant && kind == kBrutEnemy && !isRag && !PawnIsDead(act)) {
            uintptr_t mesh = PawnSkelMesh(act);
            char gbn[64] = "";
            EnemyGrabPart part = kPartTorso;
            Vec3f tgtBoneW = handPos;
            Vec3 hfw = handRot.col(0);
            int gb = mesh ? PickTargetedEnemyBone(mesh, handPos, handPos, Vec3f{ hfw.x, hfw.y, hfw.z },
                                                  ws, part, tgtBoneW, gbn, sizeof gbn) : -1;
            if (gb < 0 && mesh) gb = PickGripBone(mesh, bOrig, gbn, sizeof gbn);
            float l2w[16] = {}, cb[3] = {};
            int aRot0[3] = {};
            Vec3f aLoc = curLoc;
            ActorLocation(act, aLoc);
            if (gb >= 0 && EngineCompLocalToWorld(mesh, l2w) && ReadActorRot(act, aRot0) &&
                EngineSkelBoneComp(mesh, gb, cb)) {
                Mat3 rA = RotatorToMat(aRot0[0], aRot0[1], aRot0[2]);
                Mat3 rAT = Transpose3(rA);
                Mat3 L;
                L.m[0][0] = l2w[0]; L.m[1][0] = l2w[1]; L.m[2][0] = l2w[2];
                L.m[0][1] = l2w[4]; L.m[1][1] = l2w[5]; L.m[2][1] = l2w[6];
                L.m[0][2] = l2w[8]; L.m[1][2] = l2w[9]; L.m[2][2] = l2w[10];
                dst.meshRelM = Mul(rAT, L);
                Vec3 mt = Mul(rAT, Vec3{ l2w[12] - aLoc.x, l2w[13] - aLoc.y, l2w[14] - aLoc.z });
                dst.meshRelT = { mt.x, mt.y, mt.z };
                dst.gripMesh = mesh;
                dst.gripBone = gb;
                dst.gripBoneComp[0] = cb[0];
                dst.gripBoneComp[1] = cb[1];
                dst.gripBoneComp[2] = cb[2];
                dst.hasGripBoneComp = true;
                dst.enemyGrabPart = (int)part;
                dst.palmFwd = (isBrut ? 0.12f : 0.10f) * ws;
                dst.fingerCurl[0] = 0.86f; dst.fingerCurl[1] = 0.86f; dst.fingerCurl[2] = 0.84f; dst.fingerCurl[3] = 0.64f;
                SetSharedHeldPose(handIdx, false, nullptr, dst.fingerCurl, 0.0f);
                Vec3f pp = aLoc;
                ActorLocation(pawn, pp);
                float fx = pp.x - aLoc.x, fy = pp.y - aLoc.y;
                int yaw = (fx * fx + fy * fy > 1.0f) ? ((int)lroundf(atan2f(fy, fx) / kUURotToRad) & 0xFFFF) : aRot0[1];
                Mat3 wantR = transferred ? rA : RotatorToMat(0, yaw, 0);
                dst.localRot = Mul(hInv, wantR);
                dst.hasRot = true;
                dst.snapFrom = aLoc;
                Mat3ToQuat(rA, dst.snapFromQ);
                Vec3 mb = Mul(dst.meshRelM, Vec3{ cb[0], cb[1], cb[2] });
                Vec3 bw = Mul(wantR, Vec3{ dst.meshRelT.x + mb.x, dst.meshRelT.y + mb.y, dst.meshRelT.z + mb.z });
                Vec3f tgt = { handPos.x + hfw.x * dst.palmFwd - bw.x, handPos.y + hfw.y * dst.palmFwd - bw.y,
                              handPos.z + hfw.z * dst.palmFwd - bw.z };
                Vec3 lp = Mul(hInv, Vec3{ tgt.x - handPos.x, tgt.y - handPos.y, tgt.z - handPos.z });
                dst.localPos = { lp.x, lp.y, lp.z };
                Vec3f boneNow = {};
                SkelBoneWorld(l2w, cb, boneNow);
                float gdx = boneNow.x - handPos.x, gdy = boneNow.y - handPos.y, gdz = boneNow.z - handPos.z;
                VRBuzz(handIdx, 0.80f, 0.07f);
                LogSkelBonesOnce(mesh);
                char cn[96] = "?";
                ClassName(act, cn, sizeof cn);
                Log("pull: %s %s %s %08X by [%s] '%s' (was %.2f ws, moves %.2f ws into fist) with %s hand",
                    isBrut ? "Bruticus" : "Grimlock", transferred ? "regripped" : "grabbed", cn, (unsigned)act,
                    EnemyPartLabel(part), gbn,
                    sqrtf(gdx * gdx + gdy * gdy + gdz * gdz) / fmaxf(ws, 1.0f),
                    sqrtf((tgt.x - aLoc.x) * (tgt.x - aLoc.x) + (tgt.y - aLoc.y) * (tgt.y - aLoc.y) +
                          (tgt.z - aLoc.z) * (tgt.z - aLoc.z)) / fmaxf(ws, 1.0f),
                    handIdx ? "right" : "left");
                return;
            }
            Log("pull: no grip bone for %08X (mesh %08X, bone %d) - held by its offset", (unsigned)act, (unsigned)mesh, gb);
        }

        // Rigid chunk / canister / loose prop: real per-poly 3D mesh surface seating (captured BEFORE collision suppress)
        Vec3f surfPt = preSurfPt;
        const bool realSurfHit = preRealSurfHit;
        if (!realSurfHit) PointToAABB(handPos, bOrig, bExt, &surfPt);
        ComputeGripPoseHints(act, kind, false, dst.isExplosive, bOrig, bExt, surfPt, handPos, handRot,
                             dst.hasSurfPose, dst.localSurfN, dst.fingerCurl, dst.palmPadUU);
        Vec3f toCenter = { bOrig.x - surfPt.x, bOrig.y - surfPt.y, bOrig.z - surfPt.z };
        const float tcLen = sqrtf(toCenter.x * toCenter.x + toCenter.y * toCenter.y + toCenter.z * toCenter.z);
        Vec3f off = {};
        if (realSurfHit) {
            const float palmPad = isGiant ? (0.025f * ws) : (0.020f * ws);
            off = {
                hfwP.x * palmPad + toCenter.x,
                hfwP.y * palmPad + toCenter.y,
                hfwP.z * palmPad + toCenter.z
            };
            const float offLen = sqrtf(off.x * off.x + off.y * off.y + off.z * off.z);
            const float maxOff = fminf(bRad + palmPad, isGiant ? (0.65f * ws) : (0.55f * ws));
            if (offLen > maxOff && offLen > 1e-3f) {
                const float s = maxOff / offLen;
                off = { off.x * s, off.y * s, off.z * s };
            }
        } else if (transferred || dst.isExplosive || bRad <= 0.45f * ws) {
            const float palmPush = fminf(fmaxf(bRad * 0.45f, 0.08f * ws), isGiant ? (0.26f * ws) : (0.14f * ws));
            off = { hfwP.x * palmPush, hfwP.y * palmPush, hfwP.z * palmPush };
        } else {
            const float palmPad = fminf(fmaxf(dst.palmPadUU, 0.035f * ws), 0.06f * ws);
            if (tcLen < 2.0f) {
                const float edgePush = fminf(fmaxf(bRad * 0.45f, 0.05f * ws), isGiant ? (0.28f * ws) : (0.14f * ws));
                off = { hfwP.x * (palmPad + edgePush), hfwP.y * (palmPad + edgePush), hfwP.z * (palmPad + edgePush) };
            } else {
                off = {
                    hfwP.x * palmPad + toCenter.x,
                    hfwP.y * palmPad + toCenter.y,
                    hfwP.z * palmPad + toCenter.z
                };
                const float offLen = sqrtf(off.x * off.x + off.y * off.y + off.z * off.z);
                const float maxOff = isGiant ? (0.34f * ws) : (0.20f * ws);
                if (offLen > maxOff && offLen > 1e-3f) {
                    const float s = maxOff / offLen;
                    off = { off.x * s, off.y * s, off.z * s };
                }
            }
        }
        Vec3f desiredOrig = { handPos.x + off.x, handPos.y + off.y, handPos.z + off.z };
        const Vec3f relW = {
            (desiredOrig.x - dst.boundsOff.x) - handPos.x,
            (desiredOrig.y - dst.boundsOff.y) - handPos.y,
            (desiredOrig.z - dst.boundsOff.z) - handPos.z
        };
        Vec3 locInH = Mul(hInv, Vec3{ relW.x, relW.y, relW.z });
        dst.localPos = { locInH.x, locInH.y, locInH.z };
        dst.snapFrom = curLoc;
        dst.netHome = curLoc;
        dst.isPullIn = true;
        int aRot[3] = {};
        if (ReadActorRot(act, aRot)) {
            Mat3 arM = RotatorToMat(aRot[0], aRot[1], aRot[2]);
            dst.localRot = Mul(hInv, arM);
            Mat3ToQuat(arM, dst.snapFromQ);
            dst.hasRot = true;
        }
        if (kind == kBrutChunk || kind == kBrutDestruct || dst.isRigidBody || dst.isExplosive || dst.isRagdoll) {
            PublishPropState(act, kVrPropHeld, dst.netHome, curLoc, {}, dst.hasRot ? aRot : nullptr,
                             dst.isRigidBody ? kVrPropPhysX : 0, true);
        }
        Vec3 surfW = Mul(handRot, Vec3{ dst.localSurfN.x, dst.localSurfN.y, dst.localSurfN.z });
        float sW[3] = { surfW.x, surfW.y, surfW.z };
        SetSharedHeldPose(handIdx, dst.hasSurfPose, sW, dst.fingerCurl, dst.palmPadUU);
        VRBuzz(handIdx, isGiant ? 0.80f : 0.40f, isGiant ? 0.07f : 0.04f);
        char cn[96] = "?";
        ClassName(act, cn, sizeof cn);
        Log("pull: %s %s %s %08X (kind %d rb=%d exp=%d) with %s hand",
            isBrut ? "Bruticus" : isGrim ? "Grimlock" : "hand",
            transferred ? "transferred" : "grabbed", cn, (unsigned)act, kind,
            dst.isRigidBody ? 1 : 0, dst.isExplosive ? 1 : 0, handIdx ? "right" : "left");
    };

    if (EngineIsNetworkClient(pawn) && !BossModeLocalIsBoss()) {
        for (int h = 0; h < 2; h++) {
            if (g_handGrab[h].kind == kBrutEnemy && !g_handGrab[h].isRagdoll &&
                BossModeIsPawnGrabbedHunter(g_handGrab[h].actor)) {
                BossModeUpdateHeldHunter(nullptr, nullptr, false);
            }
            DeferRestoreCollision(g_handGrab[h].savedCol, now, 120u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
            g_handGrab[h] = {};
            g_canGrabProp[h] = false;
            SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
            SetSharedHoverHint(h, kHintNone, {}, {}, 0.0f);
        }
        return;
    }

    for (int h = 0; h < 2; h++) {
        HandPropGrab& gr = g_handGrab[h];
        SetSharedHoverHint(h, kHintNone, {}, {}, 0.0f);
        bool gripHeld = isGiant ? VRBruticusGrip(h) : VRPhysPropGrip(h);
        bool gripEdge = gripHeld && !s_gripWas[h];
        s_gripWas[h] = gripHeld;
        if (gripEdge) s_gripEdgeAt[h] = now;
        if (!gripHeld) s_needReGrip[h] = false;
        Vec3f hp = {}, hr = {};
        Mat3 hrot = {};
        bool haveHand = HandWorldMat(pawn, h, hp, hrot, hr);
        Vec3 hf = hrot.col(0);

        // Update already-held object (Two-Handed Rip OR Strain-to-Rip-Off OR Rip-Catch OR 1:1 Direct Rigid Hold!)
        if (gr.actor || gr.isRipCatch) {
            g_canGrabProp[h] = true;
            if (gr.isRipCatch) {
                if (!gripHeld || !haveHand || now > gr.ripCatchUntil) {
                    if (now > gr.ripCatchUntil)
                        Log("pull: rip-off caught nothing in hand %d (no new chunk within the window)", h);
                    SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                    gr = {};
                    continue;
                }
                g_brutNearDirty = true;
                RefreshBrutNear(pawn, ws, false, isGiant);
                uintptr_t bestChunk = 0;
                Vec3f bestLoc = {}, bestBO = {}, bestBE = { 24.0f, 24.0f, 24.0f };
                float bestBR = 32.0f;
                float bestCD = isBrut ? (2.2f * ws) : isGrim ? (2.0f * ws) : (1.1f * ws);
                for (int i = 0; i < g_brutNearN; i++) {
                    const BrutTarget& t = g_brutNear[i];
                    if (t.kind != kBrutChunk || !Alive(t.actor) || g_handGrab[1 - h].actor == t.actor) continue;
                    bool seen = false;
                    for (int j = 0; j < gr.ripPreN; j++) if (gr.ripPreExisting[j] == t.actor) { seen = true; break; }
                    if (seen) continue;
                    if (gr.ripCatchCanister && !IsThrowableCanisterActor(t.actor)) continue;
                    float d = PointToAABB(hp, t.bOrig, t.bExt);
                    if (d < bestCD) { bestCD = d; bestChunk = t.actor; bestLoc = t.loc; bestBO = t.bOrig; bestBE = t.bExt; bestBR = t.bRad; }
                }
                if (bestChunk) {
                    bool wasCan = gr.ripCatchCanister;
                    if (wasCan) {
                        SetThrowableArmed(bestChunk, false, false);
                        if (uintptr_t rbC = FindActorRBComp(bestChunk)) {
                            float zv[3] = { 0.0f, 0.0f, 0.0f };
                            EngineRBWake(rbC);
                            EngineRBSetLinearVelocity(rbC, zv);
                            EngineRBSetAngularVelocity(rbC, zv);
                        }
                    }
                    attachGrab(gr, bestChunk, kBrutChunk, false, bestLoc, bestBO, bestBE, bestBR, h, hp, hrot, false);
                    if (wasCan) gr.isExplosive = true;
                }
                continue;
            }
            if (!Alive(gr.actor) || !haveHand) {
                if (gr.kind == kBrutEnemy && !gr.isRagdoll && BossModeIsPawnGrabbedHunter(gr.actor)) {
                    BossModeUpdateHeldHunter(nullptr, nullptr, false);
                }
                if (gr.actor && (gr.kind == kBrutChunk || gr.kind == kBrutDestruct || gr.isRigidBody || gr.isExplosive || gr.isRagdoll)) {
                    PublishPropState(gr.actor, kVrPropReset, gr.netHome, gr.prevHand, {}, nullptr, 0, true);
                }
                DeferRestoreCollision(gr.savedCol, now, 120u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                gr = {};
                continue;
            }
            if (gr.isDualSecondHand) {
                const int oh = 1 - h;
                const bool primGripNow = isGiant ? VRBruticusGrip(oh) : VRPhysPropGrip(oh);
                auto restoreDualStretch = [](HandPropGrab& prim) {
                    if (!prim.dualOrigScaleSaved) { prim.dualRotSaved = false; return; }
                    static int oScale3D = -2;
                    if (oScale3D == -2) oScale3D = PropOffset("Engine.Actor.DrawScale3D");
                    if (prim.actor && Alive(prim.actor) && oScale3D >= 0) {
                        memcpy((void*)(prim.actor + oScale3D), &prim.dualOrigScale3D, sizeof(Vec3f));
                        uintptr_t sm = PawnSkelMesh(prim.actor);
                        if (PullCompAttached(sm)) *(volatile uint32_t*)(sm + 0x38) |= 0x04u;
                    }
                    prim.dualOrigScaleSaved = false;
                    prim.dualRotSaved = false;
                };
                if (!gripHeld || g_handGrab[oh].actor != gr.actor || PawnIsDead(gr.actor)) {
                    restoreDualStretch(g_handGrab[oh]);
                    SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                    gr = {};
                    continue;
                }
                Vec3f p0 = g_handGrab[oh].prevHand;
                Mat3 hr0Tmp = {}; Vec3f hf0Tmp = {};
                if (HandWorldMat(pawn, oh, p0, hr0Tmp, hf0Tmp)) {}
                float dxD = hp.x - p0.x, dyD = hp.y - p0.y, dzD = hp.z - p0.z;
                float distD = sqrtf(dxD * dxD + dyD * dyD + dzD * dzD);
                float stretchM = (distD - gr.dualStartDist) / fmaxf(ws, 1.0f);
                Vec3f rv0 = g_brutHands.relVel[0], rv1 = g_brutHands.relVel[1];
                float relSpdM = sqrtf((rv1.x - rv0.x) * (rv1.x - rv0.x) +
                                      (rv1.y - rv0.y) * (rv1.y - rv0.y) +
                                      (rv1.z - rv0.z) * (rv1.z - rv0.z)) / fmaxf(ws, 1.0f);
                if (now - gr.ripBuzzAt >= 65) {
                    gr.ripBuzzAt = now;
                    float amp = fminf(fmaxf(stretchM * 2.2f, 0.16f), 0.72f);
                    VRBuzz(0, amp, 0.025f);
                    VRBuzz(1, amp, 0.025f);
                }
                if (primGripNow && stretchM >= 0.34f && relSpdM >= 1.50f) {
                    restoreDualStretch(g_handGrab[oh]);
                    Vec3f ripDir = distD > 1.0f ? Vec3f{ dxD / distD, dyD / distD, dzD / distD } : Vec3f{ hf.x, hf.y, hf.z };
                    float hpAt[3] = { 0.5f * (hp.x + p0.x), 0.5f * (hp.y + p0.y), 0.5f * (hp.z + p0.z) };
                    float eDmg = 0.0f, eMom = 0.0f; uintptr_t eDt = 0;
                    BodyGrimlockDashOrBashAttack(eDmg, eDt, eMom);
                    float ripDmg = isGiant ? 2500.0f : 2500.0f;
                    if (isBrut && IsMpBossHunter(pawn, gr.actor)) ripDmg = fminf(ripDmg, MpHunterDmgCap(gr.actor));
                    BruticusApplySmash(pawn, gr.actor, hpAt, 0.9f * ws, ripDmg, 125000.0f, &ripDir, 850.0f, true,
                                       isBrut ? BruticusMeleeDamageType(true, false) : eDt);
                    VRHapticEx(0, 1.0f, 0.18f, 140.0f);
                    VRHapticEx(1, 1.0f, 0.18f, 140.0f);
                    Log("pull: TWO-HANDED RIP-APART on %08X (stretch=%.2f ws, relSpd=%.1f m/s)", (unsigned)gr.actor, stretchM, relSpdM);
                    if (BossModeIsPawnGrabbedHunter(gr.actor)) BossModeUpdateHeldHunter(nullptr, nullptr, false);
                    DeferRestoreCollision(g_handGrab[oh].savedCol, now, 180u, isBrut ? 270.0f : 140.0f);
                    g_handGrab[oh] = {};
                    SetSharedHeldPose(oh, false, nullptr, nullptr, 0.0f);
                    SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                    s_needReGrip[0] = s_needReGrip[1] = true;
                    gr = {};
                }
                continue;
            }
            if (gr.isStrainRip) {
                if (!gripHeld) {
                    DeferRestoreCollision(gr.savedCol, now, 120u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                    SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                    gr = {};
                    continue;
                }
                Vec3f dPull = { hp.x - gr.ripAnchor.x, hp.y - gr.ripAnchor.y, hp.z - gr.ripAnchor.z };
                float pullDist = sqrtf(dPull.x * dPull.x + dPull.y * dPull.y + dPull.z * dPull.z);
                float pullM = pullDist / fmaxf(ws, 1.0f);
                if (now - gr.ripBuzzAt >= 70) {
                    gr.ripBuzzAt = now;
                    VRBuzz(h, fminf(0.14f + pullM * 2.4f, 0.78f), 0.03f);
                }
                if (pullM >= (isGiant ? 0.18f : 0.24f)) {
                    uintptr_t existing[64] = {};
                    int existN = 0;
                    for (int i = 0; i < g_brutNearN && existN < 64; i++) {
                        if (g_brutNear[i].kind == kBrutChunk) existing[existN++] = g_brutNear[i].actor;
                    }
                    static int s_oRec = -2, s_oLastC = -2;
                    if (s_oRec == -2) s_oRec = PropOffset("HM_Engine.HmDestructibleActorBase._RecentlySpawnedActors");
                    if (s_oLastC == -2) s_oLastC = PropOffset("TransGame.TnDestructibleActor._LastSpawnedChunk");
                    uint32_t prevRecN = 0, recArr[3] = {};
                    if (s_oRec >= 0 && Read(gr.actor + s_oRec, recArr, 12) && recArr[1] <= 128) prevRecN = recArr[1];
                    uintptr_t prevLast = (s_oLastC >= 0) ? ReadU32(gr.actor + s_oLastC) : 0;

                    Vec3f pDir = pullDist > 1.0f ? Vec3f{ dPull.x / pullDist, dPull.y / pullDist, dPull.z / pullDist } : Vec3f{ hf.x, hf.y, hf.z };
                    float rhp[3] = { gr.ripHitPos.x, gr.ripHitPos.y, gr.ripHitPos.z };
                    BruticusApplySmash(pawn, gr.actor, rhp, isGiant ? 0.42f * ws : 0.32f * ws,
                                       isGiant ? 2500.0f : 650.0f, 18000.0f, &pDir, 0.0f, false,
                                       isGiant ? BruticusMeleeDamageType(true, false) : 0, false, false, 1);
                    uintptr_t spawnedChunk = 0;
                    if (s_oRec >= 0 && Read(gr.actor + s_oRec, recArr, 12) && recArr[0] >= 0x10000 && recArr[1] <= 256) {
                        for (int i = (int)recArr[1] - 1; i >= (int)prevRecN && i >= 0; --i) {
                            uintptr_t a = ReadU32(recArr[0] + (size_t)i * 4);
                            if (a && a != gr.actor && a != pawn && a != g_handGrab[1 - h].actor && Alive(a)) {
                                spawnedChunk = a;
                                break;
                            }
                        }
                    }
                    if (!spawnedChunk && s_oLastC >= 0) {
                        uintptr_t lc = ReadU32(gr.actor + s_oLastC);
                        if (lc && lc != prevLast && lc != gr.actor && lc != pawn && lc != g_handGrab[1 - h].actor && Alive(lc))
                            spawnedChunk = lc;
                    }
                    uintptr_t srcAct = gr.actor;
                    DeferRestoreCollision(gr.savedCol, now, 120u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                    if (spawnedChunk) {
                        Vec3f cLoc = gr.ripHitPos, cOrig = gr.ripHitPos, cExt = { 24.0f, 24.0f, 24.0f };
                        float cRad = 32.0f; bool cVis = false;
                        ActorLocation(spawnedChunk, cLoc);
                        ActorWorldBounds(spawnedChunk, cOrig, cExt, cRad, cVis);
                        g_brutNearDirty = true;
                        VRBuzz(h, 0.78f, 0.08f);
                        attachGrab(gr, spawnedChunk, kBrutChunk, false, cLoc, cOrig, cExt, cRad, h, hp, hrot, false);
                        Log("pull: snapped piece off %08X -> immediately caught chunk %08X!", (unsigned)srcAct, (unsigned)spawnedChunk);
                    } else {
                        gr = {};
                        gr.isRipCatch = true;
                        gr.ripCatchUntil = now + 500;
                        gr.ripPreN = existN;
                        for (int j = 0; j < existN; j++) gr.ripPreExisting[j] = existing[j];
                        g_brutNearDirty = true;
                        VRBuzz(h, 0.75f, 0.08f);
                        Log("pull: snapped destructible %08X -> awaiting spawned chunk (500 ms catch window)", (unsigned)srcAct);
                    }
                }
                continue;
            }

            if (gr.kind == kBrutChunk) ProtectChunk(gr.actor, true);
            if (gr.kind == kBrutEnemy && !gr.isRagdoll && PawnIsDead(gr.actor)) {
                if (BossModeIsPawnGrabbedHunter(gr.actor)) {
                    BossModeUpdateHeldHunter(nullptr, nullptr, false);
                }
                uintptr_t rbc = FindActorRBComp(gr.actor);
                uint32_t bFN = 0; float bW[3] = {}, bQ[4] = { 0, 0, 0, 1 };
                if (rbc && EngineFindClosestRBBone(rbc, &hp.x, bFN, bW, bQ)) {
                    gr.rbComp = rbc;
                    gr.isRigidBody = true;
                    gr.isRagdoll = true;
                    gr.grabBoneName = bFN;
                    gr.localPos = { 0.0f, 0.0f, 0.0f };
                    gr.localRot = Mul(Transpose3(hrot), QuatToMat3(bQ));
                    gr.hasRot = true;
                } else {
                    DeferRestoreCollision(gr.savedCol, now, 140u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                    SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                    gr = {};
                    s_needReGrip[h] = true;
                    continue;
                }
            }

            Vec3 offW = Mul(hrot, Vec3{ gr.localPos.x, gr.localPos.y, gr.localPos.z });
            Vec3f targetP = { hp.x + offW.x, hp.y + offW.y, hp.z + offW.z };
            Mat3 gripR = {};
            bool gripPose = false;
            if (gr.gripBone >= 0 && gr.gripMesh && gr.kind == kBrutEnemy && !gr.isRagdoll && gr.hasRot) {
                float cb[3];
                const bool haveCb = gr.hasGripBoneComp
                    ? (cb[0] = gr.gripBoneComp[0], cb[1] = gr.gripBoneComp[1], cb[2] = gr.gripBoneComp[2], true)
                    : (IsLiveObject(gr.gripMesh) && EngineSkelBoneComp(gr.gripMesh, gr.gripBone, cb));
                if (haveCb) {
                    gripR = Mul(hrot, gr.localRot);
                    Vec3 mb = Mul(gr.meshRelM, Vec3{ cb[0], cb[1], cb[2] });
                    Vec3 bw = Mul(gripR, Vec3{ gr.meshRelT.x + mb.x, gr.meshRelT.y + mb.y, gr.meshRelT.z + mb.z });
                    targetP = { hp.x + hf.x * gr.palmFwd - bw.x, hp.y + hf.y * gr.palmFwd - bw.y,
                                hp.z + hf.z * gr.palmFwd - bw.z };
                    Vec3 lp = Mul(Transpose3(hrot), Vec3{ targetP.x - hp.x, targetP.y - hp.y, targetP.z - hp.z });
                    gr.localPos = { lp.x, lp.y, lp.z };
                    DWORD age = now - gr.grabAt;
                    if (age < kGripSnapMs) {
                        float u = (float)age / (float)kGripSnapMs;
                        float e = u * u * (3.0f - 2.0f * u);
                        targetP = { gr.snapFrom.x + (targetP.x - gr.snapFrom.x) * e,
                                    gr.snapFrom.y + (targetP.y - gr.snapFrom.y) * e,
                                    gr.snapFrom.z + (targetP.z - gr.snapFrom.z) * e };
                        float q1[4], q[4];
                        Mat3ToQuat(gripR, q1);
                        const float* q0 = gr.snapFromQ;
                        float sgn = (q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3]) < 0.0f ? -1.0f : 1.0f;
                        float ql = 0.0f;
                        for (int k = 0; k < 4; ++k) {
                            q[k] = q0[k] + (sgn * q1[k] - q0[k]) * e;
                            ql += q[k] * q[k];
                        }
                        if (ql > 1e-8f) {
                            ql = 1.0f / sqrtf(ql);
                            for (int k = 0; k < 4; ++k) q[k] *= ql;
                            gripR = QuatToMat3(q);
                        }
                    }
                    gripPose = true;
                } else {
                    gr.gripBone = -1;
                }
            }
            if (!gripPose && gr.isPullIn) {
                DWORD age = now - gr.grabAt;
                if (age < kGripSnapMs) {
                    float u = (float)age / (float)kGripSnapMs;
                    float e = u * u * (3.0f - 2.0f * u);
                    targetP = { gr.snapFrom.x + (targetP.x - gr.snapFrom.x) * e,
                                gr.snapFrom.y + (targetP.y - gr.snapFrom.y) * e,
                                gr.snapFrom.z + (targetP.z - gr.snapFrom.z) * e };
                } else {
                    gr.isPullIn = false;
                }
            }
            // ANTI-PROP-SURFING (combined with UE3/Havok pawn collision suppression):
            // Compute gr.vel strictly from rawTargetP before any floor clamp so floor probes never inject fake spikes!
            Vec3f rawTargetP = targetP;
            {
                Vec3f pawnPos = {};
                if (ActorLocation(pawn, pawnPos)) {
                    const float safeR = isBrut ? 320.0f : isGrim ? 72.0f : 90.0f;
                    float feetZ = pawnPos.z - (isBrut ? 980.0f : isGrim ? 440.0f : 220.0f);
                    // Trace downward under the pawn (stepping past held actors, chunks & destructibles so held debris
                    // never self-hits its own collider and oscillates vertically!).
                    float hitZ = feetZ;
                    float curTop[3] = { pawnPos.x, pawnPos.y, pawnPos.z + (isBrut ? 180.0f : isGrim ? 120.0f : 60.0f) };
                    float curBot[3] = { pawnPos.x, pawnPos.y, pawnPos.z - (isBrut ? 1800.0f : isGrim ? 800.0f : 420.0f) };
                    uintptr_t hOther = g_handGrab[1 - h].actor;
                    for (int stepF = 0; stepF < 4; ++stepF) {
                        float hitF[3] = {};
                        uintptr_t hitA = 0;
                        if (!WorldLineHit(pawn, curTop, curBot, hitF, &hitA, 0x2286u)) break;
                        const bool skipSelfOrChunk = (hitA == pawn || hitA == gr.actor || (hOther && hitA == hOther) ||
                                                      (hitA && BrutKindOf(hitA) != 0) || IsInvisibleWallHit(hitA, 0, pawn));
                        if (!skipSelfOrChunk) { hitZ = hitF[2]; break; }
                        curTop[2] = hitF[2] - 4.0f;
                        if (curTop[2] <= curBot[2] + 5.0f) break;
                    }
                    feetZ = hitZ;
                    const float minUnderZ = pawnPos.z - (isBrut ? 240.0f : isGrim ? 110.0f : 55.0f);
                    float dxP = targetP.x - pawnPos.x, dyP = targetP.y - pawnPos.y;
                    float hDist = sqrtf(dxP * dxP + dyP * dyP);
                    if (!gr.savedCol.saved && targetP.z < minUnderZ && hDist < safeR) {
                        if (hDist > 2.0f) {
                            targetP.x = pawnPos.x + (dxP / hDist) * safeR;
                            targetP.y = pawnPos.y + (dyP / hDist) * safeR;
                        } else {
                            targetP.x = pawnPos.x + hrot.m[0][0] * safeR;
                            targetP.y = pawnPos.y + hrot.m[1][0] * safeR;
                        }
                    }
                    const float minFloorZ = feetZ + fminf(gr.halfExt.z, 0.35f * ws) + (isBrut ? 25.0f : 10.0f);
                    if (targetP.z < minFloorZ) targetP.z = minFloorZ;
                }
                static int oBase = -2;
                if (oBase == -2) oBase = PropOffset("Engine.Actor.Base");
                if (oBase > 0 && ReadU32(pawn + oBase) == gr.actor) {
                    uint32_t z = 0;
                    SIZE_T bw = 0;
                    WriteProcessMemory(GetCurrentProcess(), (LPVOID)(pawn + oBase), &z, 4, &bw);
                }
            }
            if (gr.prevValid && dt > 0.001f) {
                Vec3f inst = { (rawTargetP.x - gr.prevHand.x) / dt, (rawTargetP.y - gr.prevHand.y) / dt, (rawTargetP.z - gr.prevHand.z) / dt };
                float a = fminf(dt / 0.040f, 1.0f);
                gr.vel.x += (inst.x - gr.vel.x) * a;
                gr.vel.y += (inst.y - gr.vel.y) * a;
                gr.vel.z += (inst.z - gr.vel.z) * a;
            }
            float pVelLin[3] = {};
            static int oPawnVelPull = -2;
            if (oPawnVelPull == -2) oPawnVelPull = PropOffset("Engine.Actor.Velocity");
            if (oPawnVelPull > 0 && pawn) Read(pawn + oPawnVelPull, pVelLin, sizeof pVelLin);
            Vec3f relHandVel = { gr.vel.x - pVelLin[0], gr.vel.y - pVelLin[1], gr.vel.z - pVelLin[2] };
            const float relSpdUU = sqrtf(relHandVel.x * relHandVel.x + relHandVel.y * relHandVel.y + relHandVel.z * relHandVel.z);
            const float relSpdM = relSpdUU / fmaxf(ws, 1.0f);
            Vec3f prevHeldP = gr.prevValid ? gr.prevHand : rawTargetP;
            gr.prevHand = rawTargetP;
            gr.prevValid = true;

            if (gripHeld) {
                if (gr.isExplosive) SetThrowableArmed(gr.actor, false, false);
                if (gr.hasSurfPose) {
                    Vec3 surfW = Mul(hrot, Vec3{ gr.localSurfN.x, gr.localSurfN.y, gr.localSurfN.z });
                    float sW[3] = { surfW.x, surfW.y, surfW.z };
                    SetSharedHeldPose(h, true, sW, gr.fingerCurl, gr.palmPadUU);
                } else {
                    SetSharedHeldPose(h, false, nullptr, gr.fingerCurl, 0.0f);
                }
                Mat3 wantR = gripPose ? gripR : gr.hasRot ? Mul(hrot, gr.localRot) : hrot;
                // Two-handed enemy hold: center between both hands, rotate with both hands, and apply subtle visual stretch!
                const int ohDual = 1 - h;
                if (gr.kind == kBrutEnemy && !gr.isRagdoll && g_handGrab[ohDual].actor == gr.actor &&
                    g_handGrab[ohDual].isDualSecondHand && gr.dualRotSaved) {
                    Vec3f hp2 = {}, hf2 = {};
                    Mat3 hrot2 = {};
                    if (HandWorldMat(pawn, ohDual, hp2, hrot2, hf2)) {
                        Vec3f mid = { 0.5f * (hp.x + hp2.x), 0.5f * (hp.y + hp2.y), 0.5f * (hp.z + hp2.z) };
                        targetP = { mid.x - gr.boundsOff.x, mid.y - gr.boundsOff.y, mid.z - gr.boundsOff.z };
                        Vec3f dVec = { hp2.x - hp.x, hp2.y - hp.y, hp2.z - hp.z };
                        float dLen = sqrtf(dVec.x * dVec.x + dVec.y * dVec.y + dVec.z * dVec.z);
                        if (dLen > 1.0f) {
                            Vec3f curDir = { dVec.x / dLen, dVec.y / dLen, dVec.z / dLen };
                            Vec3f a0 = gr.dualStartDir;
                            Vec3f ax = { a0.y * curDir.z - a0.z * curDir.y, a0.z * curDir.x - a0.x * curDir.z, a0.x * curDir.y - a0.y * curDir.x };
                            float s = sqrtf(ax.x * ax.x + ax.y * ax.y + ax.z * ax.z);
                            float c = a0.x * curDir.x + a0.y * curDir.y + a0.z * curDir.z;
                            if (s > 1e-4f) {
                                float kx = ax.x / s, ky = ax.y / s, kz = ax.z / s, t1 = 1.0f - c;
                                Mat3 dR = { { { c + kx * kx * t1, kx * ky * t1 - kz * s, kx * kz * t1 + ky * s },
                                              { ky * kx * t1 + kz * s, c + ky * ky * t1, ky * kz * t1 - kx * s },
                                              { kz * kx * t1 - ky * s, kz * ky * t1 + kx * s, c + kz * kz * t1 } } };
                                wantR = Mul(dR, gr.dualStartActorRot);
                            } else {
                                wantR = gr.dualStartActorRot;
                            }
                            static int oScale3D = -2;
                            if (oScale3D == -2) oScale3D = PropOffset("Engine.Actor.DrawScale3D");
                            if (gr.dualOrigScaleSaved && oScale3D >= 0) {
                                float stretchM = (dLen - g_handGrab[ohDual].dualStartDist) / fmaxf(ws, 1.0f);
                                float u = fminf(fmaxf(stretchM / 0.34f, 0.0f), 1.0f);
                                float sAlong = 1.0f + 0.20f * u;
                                float sPerp = 1.0f - 0.05f * u;
                                Vec3f sc = gr.dualOrigScale3D;
                                sc.x *= (gr.dualStretchAxis == 0) ? sAlong : sPerp;
                                sc.y *= (gr.dualStretchAxis == 1) ? sAlong : sPerp;
                                sc.z *= (gr.dualStretchAxis == 2) ? sAlong : sPerp;
                                memcpy((void*)(gr.actor + oScale3D), &sc, sizeof sc);
                                uintptr_t sm = PawnSkelMesh(gr.actor);
                                if (PullCompAttached(sm)) *(volatile uint32_t*)(sm + 0x38) |= 0x04u;
                            }
                        }
                    }
                }
                int rOut[3] = {};
                if (gr.hasRot) MatToRotator(wantR, rOut[0], rOut[1], rOut[2]);
                if (gr.isRagdoll && gr.rbComp && gr.grabBoneName != 0) {
                    if (gr.kind == kBrutEnemy) {
                        EngineRBWakeAll(gr.rbComp);
                        float curBW[3] = { targetP.x, targetP.y, targetP.z };
                        const bool haveBW = EngineRBGetBoneWorldPos(gr.rbComp, gr.grabBoneName, curBW);
                        Vec3f err = { targetP.x - curBW[0], targetP.y - curBW[1], targetP.z - curBW[2] };
                        float errLen = sqrtf(err.x * err.x + err.y * err.y + err.z * err.z);
                        float vAll[3] = {
                            gr.vel.x * 0.40f + err.x * 4.5f,
                            gr.vel.y * 0.40f + err.y * 4.5f,
                            fmaxf(gr.vel.z * 0.50f + err.z * 6.0f, (err.z > 5.0f ? 180.0f : 40.0f))
                        };
                        float allLen = sqrtf(vAll[0] * vAll[0] + vAll[1] * vAll[1] + vAll[2] * vAll[2]);
                        if (allLen > 1400.0f) {
                            float s = 1400.0f / allLen;
                            vAll[0] *= s; vAll[1] *= s; vAll[2] *= s;
                        }
                        EngineRBSetAllBodiesVel(gr.rbComp, vAll, false);
                        float vBone[3] = {
                            gr.vel.x * 0.90f + err.x * 18.0f,
                            gr.vel.y * 0.90f + err.y * 18.0f,
                            gr.vel.z * 0.90f + err.z * 18.0f
                        };
                        float bLen = sqrtf(vBone[0] * vBone[0] + vBone[1] * vBone[1] + vBone[2] * vBone[2]);
                        if (bLen > 2800.0f) {
                            float s = 2800.0f / bLen;
                            vBone[0] *= s; vBone[1] *= s; vBone[2] *= s;
                        }
                        EngineRBSetLinearVelocity(gr.rbComp, vBone, gr.grabBoneName);
                        if (!haveBW || errLen > 0.35f * ws) {
                            float pullP[3] = {
                                curBW[0] + err.x * 0.45f,
                                curBW[1] + err.y * 0.45f,
                                curBW[2] + err.z * 0.45f
                            };
                            EngineRBSetPosition(gr.rbComp, pullP, gr.grabBoneName);
                        }
                    } else {
                        // Multi-bone fractured debris chunk: drive ONLY gr.grabBoneName so nearby sibling chunks stay put!
                        EngineRBWake(gr.rbComp, gr.grabBoneName);
                        EngineRBSetPosition(gr.rbComp, &targetP.x, gr.grabBoneName);
                        if (gr.hasRot) {
                            float qWant[4] = {};
                            Mat3ToQuat(wantR, qWant);
                            EngineRBSetRotation(gr.rbComp, qWant, gr.grabBoneName);
                        }
                        float zeroV[3] = { 0.0f, 0.0f, 0.0f };
                        EngineRBSetLinearVelocity(gr.rbComp, zeroV, gr.grabBoneName);
                        EngineRBSetAngularVelocity(gr.rbComp, zeroV, gr.grabBoneName);
                    }
                } else if (gr.isRigidBody && gr.rbComp && EngineRBIsDynamic(gr.rbComp)) {
                    EngineRBWake(gr.rbComp);
                    EngineRBSetPosition(gr.rbComp, &targetP.x);
                    if (gr.hasRot) {
                        float qWant[4] = {};
                        Mat3ToQuat(wantR, qWant);
                        EngineRBSetRotation(gr.rbComp, qWant);
                    }
                    float zeroV[3] = { 0.0f, 0.0f, 0.0f };
                    EngineRBSetLinearVelocity(gr.rbComp, zeroV);
                    EngineRBSetAngularVelocity(gr.rbComp, zeroV);
                } else {
                    const bool isMpHunterHeld = (gr.kind == kBrutEnemy && !gr.isRagdoll && isBrut && IsTrackedMpBossHunter(pawn, gr.actor));
                    if (isMpHunterHeld) {
                        targetP = ClampHeldMpHunterSafePos(pawn, gr.actor, targetP, hp);
                    }
                    if (gr.hasRot) WriteActorRot(gr.actor, rOut);
                    MoveActor(gr.actor, targetP, true);
                    if (gr.kind != kBrutDestruct) {
                        static int s_physHoldOff = -2, s_velHoldOff = -2, s_accHoldOff = -2;
                        if (s_physHoldOff == -2) s_physHoldOff = PropOffset("Engine.Actor.physics");
                        if (s_velHoldOff == -2) s_velHoldOff = PropOffset("Engine.Actor.Velocity");
                        if (s_accHoldOff == -2) s_accHoldOff = PropOffset("Engine.Actor.Acceleration");
                        if (s_physHoldOff >= 0) {
                            uint8_t curP = *(volatile uint8_t*)(gr.actor + s_physHoldOff);
                            if (!gr.hasOrigPhys) {
                                const bool isVehNow = (gr.kind == kBrutEnemy && !gr.isRagdoll) && EngineIsPawnInVehicleForm(gr.actor);
                                if (curP != 0 || isVehNow) {
                                    gr.origPhys = curP ? curP : 10;
                                    gr.hasOrigPhys = true;
                                    gr.origWasVehicle = isVehNow || (curP == 10);
                                    if (gr.kind == kBrutEnemy && !gr.isRagdoll) RememberMpVehiclePhys(gr.actor, gr.origPhys, gr.origWasVehicle);
                                }
                            } else if (curP != 0 && curP != gr.origPhys && gr.kind == kBrutEnemy && !gr.isRagdoll) {
                                const bool isVehNow = EngineIsPawnInVehicleForm(gr.actor);
                                if (isVehNow || curP == 10) {
                                    gr.origPhys = (curP != 0) ? curP : 10;
                                    gr.origWasVehicle = true;
                                    RememberMpVehiclePhys(gr.actor, gr.origPhys, true);
                                }
                            }
                            *(volatile uint8_t*)(gr.actor + s_physHoldOff) = 0;   // PHYS_None while held
                        }
                        if (s_velHoldOff >= 0) {
                            volatile float* hv = (float*)(gr.actor + s_velHoldOff);
                            hv[0] = 0.0f; hv[1] = 0.0f; hv[2] = 0.0f;
                        }
                        if (s_accHoldOff >= 0) {
                            volatile float* ha = (float*)(gr.actor + s_accHoldOff);
                            ha[0] = 0.0f; ha[1] = 0.0f; ha[2] = 0.0f;
                        }
                    }
                }
                if (gr.kind == kBrutChunk || gr.kind == kBrutDestruct || gr.isRigidBody || gr.isExplosive || gr.isRagdoll) {
                    PublishPropState(gr.actor, kVrPropHeld, gr.netHome, targetP, {}, gr.hasRot ? rOut : nullptr,
                                     gr.isRigidBody ? kVrPropPhysX : 0, false);
                }
                if (gr.kind == kBrutEnemy && !gr.isRagdoll && isBrut && IsTrackedMpBossHunter(pawn, gr.actor)) {
                    BossModeUpdateHeldHunter(&targetP.x, nullptr, true);
                    if (!BossModeIsGrabbingHunterNow() || BossModeConsumeForceReleaseGrab()) {
                        Vec3f bossLoc = {}, pushV = { 0.0f, 0.0f, 220.0f };
                        if (ActorLocation(pawn, bossLoc)) {
                            float dx = targetP.x - bossLoc.x, dy = targetP.y - bossLoc.y;
                            float dxy = sqrtf(dx * dx + dy * dy);
                            if (dxy > 1.0f) { pushV.x = (dx / dxy) * 440.0f; pushV.y = (dy / dxy) * 440.0f; }
                        }
                        if (gr.grabAnimSlot) EngineStopSlotAnim(gr.grabAnimSlot, 0.15f);
                        FinalizeReleaseMpHunterSafe(pawn, gr.savedCol, gr.actor, targetP, pushV, gr.origPhys, gr.origWasVehicle);
                        SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                        gr = {};
                        s_needReGrip[h] = true;
                        continue;
                    }
                }
                if (gr.kind == kBrutEnemy && !gr.isRagdoll && !PawnIsDead(gr.actor)) {
                    SuppressHeldEnemyAI(gr.actor, pawn, now);
                    if (gr.grabAnimSlot && gr.grabAnimFN)
                        MaintainHeldEnemyAnim(gr.actor, gr.grabAnimSlot, gr.grabAnimFN, gr.grabIntroFN, gr.grabAnimNextAt, gr.grabAnimCheckAt, now);
                }

                // ---- LIVE HELD-ACTOR COMBAT & PHYSICAL INTERACTIONS ----
                static DWORD s_heldBashAt[2] = {};
                const float heldSpdUU = sqrtf(gr.vel.x * gr.vel.x + gr.vel.y * gr.vel.y + gr.vel.z * gr.vel.z);
                const float heldSpdM = heldSpdUU / fmaxf(ws, 50.0f);
                if (gr.kind == kBrutEnemy && !gr.isRagdoll && now - s_heldBashAt[h] >= 260) {
                    const int oh = 1 - h;
                    const bool otherGripping = isGiant ? VRBruticusGrip(oh) : VRPhysPropGrip(oh);
                    // A) Two separate held enemies clapped together -> DUAL CLAP EXPLOSION
                    if (h == 0 && g_handGrab[1].actor && !g_handGrab[1].isDualSecondHand && g_handGrab[1].actor != gr.actor &&
                        g_handGrab[1].kind == kBrutEnemy && !g_handGrab[1].isRagdoll && Alive(g_handGrab[1].actor)) {
                        Vec3f p1 = g_handGrab[1].prevHand;
                        float dx = p1.x - targetP.x, dy = p1.y - targetP.y, dz = p1.z - targetP.z;
                        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
                        Vec3f dv = { gr.vel.x - g_handGrab[1].vel.x, gr.vel.y - g_handGrab[1].vel.y, gr.vel.z - g_handGrab[1].vel.z };
                        float relSpdM = sqrtf(dv.x * dv.x + dv.y * dv.y + dv.z * dv.z) / fmaxf(ws, 50.0f);
                        float closingM = (dist > 1.0f) ? ((dv.x * dx + dv.y * dy + dv.z * dz) / (dist * fmaxf(ws, 50.0f))) : relSpdM;
                        if (dist < 0.68f * ws && (relSpdM > 1.85f || closingM > 1.35f)) {
                            s_heldBashAt[0] = s_heldBashAt[1] = now;
                            float mid[3] = { 0.5f * (targetP.x + p1.x), 0.5f * (targetP.y + p1.y), 0.5f * (targetP.z + p1.z) };
                            Vec3f d0 = { -dx, -dy, 0.3f }, d1 = { dx, dy, 0.3f };
                            float dA = isGiant ? 2500.0f : 180.0f;
                            float dB = isGiant ? 2500.0f : 180.0f;
                            if (isBrut && IsMpBossHunter(pawn, gr.actor)) dA = fminf(dA, MpHunterDmgCap(gr.actor));
                            if (isBrut && IsMpBossHunter(pawn, g_handGrab[1].actor)) dB = fminf(dB, MpHunterDmgCap(g_handGrab[1].actor));
                            BruticusApplySmash(pawn, gr.actor, mid, 0.8f * ws, dA, 95000.0f, &d0, isBrut ? 1200.0f : 650.0f, isGiant);
                            BruticusApplySmash(pawn, g_handGrab[1].actor, mid, 0.8f * ws, dB, 95000.0f, &d1, isBrut ? 1200.0f : 650.0f, isGiant);
                            VRBuzz(0, 1.0f, 0.12f); VRBuzz(1, 1.0f, 0.12f);
                            Log("pull: CLAP-EXPLODED two held enemies %08X + %08X (relSpd=%.1f m/s)!",
                                (unsigned)gr.actor, (unsigned)g_handGrab[1].actor, relSpdM);
                            if (PawnIsDead(gr.actor) || !Alive(gr.actor)) {
                                if (BossModeIsPawnGrabbedHunter(gr.actor)) BossModeUpdateHeldHunter(nullptr, nullptr, false);
                                DeferRestoreCollision(gr.savedCol, now, 160u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                                SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                                gr = {}; s_needReGrip[h] = true; continue;
                            }
                            if (PawnIsDead(g_handGrab[1].actor) || !Alive(g_handGrab[1].actor)) {
                                if (BossModeIsPawnGrabbedHunter(g_handGrab[1].actor)) BossModeUpdateHeldHunter(nullptr, nullptr, false);
                                DeferRestoreCollision(g_handGrab[1].savedCol, now, 160u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                                SetSharedHeldPose(1, false, nullptr, nullptr, 0.0f);
                                g_handGrab[1] = {}; s_needReGrip[1] = true;
                            }
                        }
                    }
                    // B) Held enemy struck by the OTHER hand (skip fist check when other hand holds Grimlock's sword or Bruticus's gun!)
                    if (g_brutHands.valid[oh] && !otherGripping && !((isBrut || isGrim) && oh == 1 && !rightEmpty)) {
                        Vec3f otherP = g_handGrab[oh].actor ? g_handGrab[oh].prevHand : g_brutHands.prevWorld[oh];
                        Vec3f otherV = g_handGrab[oh].actor ? g_handGrab[oh].vel : g_brutHands.relVel[oh];
                        float dx = targetP.x - otherP.x, dy = targetP.y - otherP.y, dz = targetP.z - otherP.z;
                        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
                        float oSpdM = sqrtf(otherV.x * otherV.x + otherV.y * otherV.y + otherV.z * otherV.z) / fmaxf(ws, 50.0f);
                        float relM = sqrtf((otherV.x - gr.vel.x) * (otherV.x - gr.vel.x) +
                                           (otherV.y - gr.vel.y) * (otherV.y - gr.vel.y) +
                                           (otherV.z - gr.vel.z) * (otherV.z - gr.vel.z)) / fmaxf(ws, 50.0f);
                        const float closing = (dist > 1.0f) ? ((otherV.x - gr.vel.x) * dx + (otherV.y - gr.vel.y) * dy +
                                                               (otherV.z - gr.vel.z) * dz) / dist : 0.0f;
                        if (dist < 0.50f * ws && closing > 0.0f && (oSpdM > 2.25f || (relM > 2.40f && oSpdM > 1.20f))) {
                            s_heldBashAt[h] = now;
                            float hpHit[3] = { targetP.x, targetP.y, targetP.z };
                            Vec3f hitDir = { otherV.x, otherV.y, otherV.z + 180.0f };
                            float punchDmg = isBrut ? 2500.0f : isGrim ? 165.0f : 110.0f;
                            if (isBrut && IsMpBossHunter(pawn, gr.actor)) punchDmg = fminf(punchDmg, MpHunterDmgCap(gr.actor));
                            BruticusApplySmash(pawn, gr.actor, hpHit, 0.7f * ws, punchDmg, 88000.0f, &hitDir, isBrut ? 1100.0f : 550.0f, isBrut);
                            VRBuzz(0, 0.95f, 0.10f); VRBuzz(1, 0.95f, 0.10f);
                            Log("pull: other hand %d smashed HELD enemy %08X (spd=%.1f m/s)", oh, (unsigned)gr.actor, fmaxf(oSpdM, relM));
                            if (PawnIsDead(gr.actor) || !Alive(gr.actor)) {
                                if (BossModeIsPawnGrabbedHunter(gr.actor)) BossModeUpdateHeldHunter(nullptr, nullptr, false);
                                DeferRestoreCollision(gr.savedCol, now, 160u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                                SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                                gr = {}; s_needReGrip[h] = true; continue;
                            }
                        }
                    }
                    // C) Held enemy slammed forcefully into a solid wall, pillar, or floor!
                    if (heldSpdM > 2.45f) {
                        float slamPos[3] = {}, slamN[3] = {}, slamT = 1.0f;
                        uintptr_t slamAct = 0;
                        float sa[3] = { prevHeldP.x, prevHeldP.y, prevHeldP.z };
                        float sb[3] = { targetP.x, targetP.y, targetP.z };
                        if (WorldWallSweep(gr.actor, sa, sb, fmaxf(0.14f * ws, 20.0f), slamPos, slamN, &slamT, &slamAct) &&
                            slamAct != pawn && slamAct != gr.actor) {
                            s_heldBashAt[h] = now;
                            Vec3f slamDir = { gr.vel.x, gr.vel.y, gr.vel.z };
                            float slamDmg = isBrut ? 1800.0f : isGrim ? 165.0f : 95.0f;
                            if (isBrut && IsMpBossHunter(pawn, gr.actor)) slamDmg = fminf(slamDmg, MpHunterDmgCap(gr.actor));
                            BruticusApplySmash(pawn, gr.actor, slamPos, 0.9f * ws, slamDmg, 85000.0f, &slamDir, isBrut ? 950.0f : 500.0f, isBrut);
                            VRBuzz(h, 0.95f, 0.10f);
                            Log("pull: slammed HELD enemy %08X into environment (%.1f m/s)", (unsigned)gr.actor, heldSpdM);
                            if (PawnIsDead(gr.actor) || !Alive(gr.actor)) {
                                if (BossModeIsPawnGrabbedHunter(gr.actor)) BossModeUpdateHeldHunter(nullptr, nullptr, false);
                                DeferRestoreCollision(gr.savedCol, now, 160u, isBrut ? 270.0f : isGrim ? 140.0f : 75.0f);
                                SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                                gr = {}; s_needReGrip[h] = true; continue;
                            }
                        }
                    }
                } else if (gr.kind != kBrutEnemy && !gr.isRagdoll && relSpdM > (isGiant ? 2.20f : 1.65f) && now - s_heldBashAt[h] >= 220) {
                    uintptr_t bashTarget = 0;
                    float hitP[3] = {};
                    float ba[3] = { prevHeldP.x + gr.boundsOff.x, prevHeldP.y + gr.boundsOff.y, prevHeldP.z + gr.boundsOff.z };
                    float bb[3] = { targetP.x + gr.boundsOff.x, targetP.y + gr.boundsOff.y, targetP.z + gr.boundsOff.z };
                    float bashSweepR = fminf(fmaxf(gr.halfExt.z * 0.85f, 0.16f * ws), 0.35f * ws);
                    float wHN[3] = {}, wHT = 1.0f; uintptr_t wHA = 0;
                    if (WorldProjectileSweep(gr.actor, ba, bb, bashSweepR, hitP, wHN, &wHT, &wHA, true) &&
                        wHA && wHA != gr.actor && wHA != pawn && wHA != g_handGrab[1 - h].actor) {
                        int wk = BrutKindOf(wHA);
                        if (((wk == kBrutDestruct || wk == kBrutChunk) && !(isGrim && IsExplosiveGrabCanister(wHA))) ||
                            (wk == kBrutEnemy && !PawnIsDead(wHA) && !IsFriendlyPawn(pawn, wHA))) {
                            bashTarget = wHA;
                        }
                    }
                    if (!bashTarget) {
                        const float padB = fmaxf(fmaxf(gr.halfExt.x, gr.halfExt.y), gr.halfExt.z);
                        const float bashRad = padB + (isBrut ? (0.48f * ws) : isGrim ? (0.42f * ws) : (0.24f * ws));
                        for (int i = 0; i < g_brutNearN; i++) {
                            const BrutTarget& t = g_brutNear[i];
                            if (t.actor == gr.actor || t.actor == pawn || t.actor == g_handGrab[1 - h].actor || t.isRagdoll || !Alive(t.actor)) continue;
                            if (IsRecentlyThrown(t.actor, 600) || IsActorAttachedToPawn(t.actor, pawn) || (isGrim && IsExplosiveGrabCanister(t.actor))) continue;
                            if (t.kind == kBrutEnemy && (PawnIsDead(t.actor) || IsFriendlyPawn(pawn, t.actor))) continue;
                            Vec3f cp;
                            float d = PointToAABB(targetP, t.bOrig, t.bExt, &cp);
                            if (d < bashRad) {
                                bashTarget = t.actor;
                                hitP[0] = cp.x; hitP[1] = cp.y; hitP[2] = cp.z;
                                break;
                            }
                        }
                    }
                    if (bashTarget) {
                        s_heldBashAt[h] = now;
                        if (gr.isExplosive) SetThrowableArmed(gr.actor, false, false);
                        Vec3f swingDir = { gr.vel.x, gr.vel.y, fmaxf(gr.vel.z, 220.0f) };
                        const float spdT = fminf(fmaxf((heldSpdM - 0.65f) / 1.35f, 0.0f), 1.0f);
                        float dmg = isBrut ? 2500.0f : isGrim ? (75.0f + spdT * 245.0f) : 110.0f;
                        float pushS = isBrut ? fminf(fmaxf(heldSpdUU * 0.85f, 1500.0f), 2600.0f) : isGrim ? (820.0f + spdT * 980.0f) : 520.0f;
                        float rad = isBrut ? (1.15f * ws) : isGrim ? (0.85f * ws) : (0.45f * ws);
                        uintptr_t prevSkip = g_smashSkip;
                        g_smashSkip = gr.actor;
                        BruticusApplySmash(pawn, bashTarget, hitP, rad, dmg, 92000.0f, &swingDir, pushS, isBrut, 0, isGiant, isGiant && heldSpdM >= 1.35f);
                        g_smashSkip = prevSkip;
                        VRBuzz(h, isGiant ? 0.95f : 0.65f, isGiant ? 0.10f : 0.06f);
                        char cn[96] = "?";
                        ClassName(bashTarget, cn, sizeof cn);
                        Log("pull: held prop %08X bashed %s %08X (%.1f m/s, dmg=%.0f)",
                            (unsigned)gr.actor, cn, (unsigned)bashTarget, heldSpdM, dmg);
                    }
                }
            } else {
                const int oh2 = 1 - h;
                HandPropGrab& sec = g_handGrab[oh2];
                const bool otherGripNow = isGiant ? VRBruticusGrip(oh2) : VRPhysPropGrip(oh2);
                if (gr.kind == kBrutEnemy && !gr.isRagdoll && sec.actor == gr.actor && sec.isDualSecondHand && otherGripNow) {
                    Vec3f oHp = {}, oHr = {};
                    Mat3 oHrot = {};
                    if (HandWorldMat(pawn, oh2, oHp, oHrot, oHr)) {
                        uintptr_t xAct = gr.actor;
                        Vec3f xLoc = gr.prevHand, xOrig = gr.prevHand, xExt = gr.halfExt;
                        float xRad = sqrtf(xExt.x * xExt.x + xExt.y * xExt.y + xExt.z * xExt.z);
                        bool xVis = false;
                        if (ActorLocation(xAct, xLoc)) ActorWorldBounds(xAct, xOrig, xExt, xRad, xVis);
                        if (gr.rbComp && IsLiveObject(gr.rbComp)) EngineRBSetGravityFactor(gr.rbComp, 1.0f, false);
                        DeferRestoreCollision(gr.savedCol, now, 5000u, 0.0f);
                        SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                        gr = {};
                        sec = {};
                        attachGrab(sec, xAct, kBrutEnemy, false, xLoc, xOrig, xExt, xRad, oh2, oHp, oHrot, true);
                        VRBuzz(oh2, 0.38f, 0.04f);
                        Log("pull: %s handed off enemy %08X from %s -> %s hand",
                            isBrut ? "Bruticus" : isGrim ? "Grimlock" : "hand", (unsigned)xAct,
                            h ? "right" : "left", oh2 ? "right" : "left");
                        continue;
                    }
                }
                if (gr.kind == kBrutChunk) ProtectChunk(gr.actor, false);
                {
                    float rPa[3] = { hp.x, hp.y, hp.z };
                    float rPb[3] = { targetP.x + gr.boundsOff.x, targetP.y + gr.boundsOff.y, targetP.z + gr.boundsOff.z };
                    float shP[3] = {}, shN[3] = {}, shT = 1.0f; uintptr_t shA = 0;
                    float relR = fminf(fmaxf(gr.halfExt.z * 0.65f, 12.0f), 0.24f * ws);
                    if (WorldProjectileSweep(pawn, rPa, rPb, relR, shP, shN, &shT, &shA) && shA != gr.actor && shA != pawn &&
                        !IsActorAttachedToPawn(shA, pawn) && !IsExplosiveGrabCanister(shA)) {
                        float nl = sqrtf(shN[0] * shN[0] + shN[1] * shN[1] + shN[2] * shN[2]);
                        if (nl > 0.1f) { shN[0] /= nl; shN[1] /= nl; shN[2] /= nl; }
                        else { shN[0] = 0; shN[1] = 0; shN[2] = 1; }
                        targetP = {
                            shP[0] + shN[0] * (relR + 2.0f) - gr.boundsOff.x,
                            shP[1] + shN[1] * (relR + 2.0f) - gr.boundsOff.y,
                            shP[2] + shN[2] * (relR + 2.0f) - gr.boundsOff.z
                        };
                    }
                    const float minCylR = isBrut ? 270.0f : isGrim ? 140.0f : 75.0f;
                    float dxP = targetP.x - pawnPos.x, dyP = targetP.y - pawnPos.y;
                    float dXY = sqrtf(dxP * dxP + dyP * dyP);
                    if (dXY < minCylR) {
                        if (dXY > 1.0f) { targetP.x = pawnPos.x + (dxP / dXY) * minCylR; targetP.y = pawnPos.y + (dyP / dXY) * minCylR; }
                        else { targetP.x = pawnPos.x + hf.x * minCylR; targetP.y = pawnPos.y + hf.y * minCylR; }
                    }
                    if (!gr.isRagdoll && gr.isRigidBody && gr.rbComp && EngineRBIsDynamic(gr.rbComp)) {
                        EngineRBWake(gr.rbComp);
                        EngineRBSetPosition(gr.rbComp, &targetP.x);
                    } else if (!gr.isRagdoll) {
                        MoveActor(gr.actor, targetP, true);
                    }
                }
                Vec3f linV = {}, angV = {};
                Vec3f offW3 = { offW.x, offW.y, offW.z };
                ComputeThrowVel(h, offW3, linV, angV, 0.0f, gr.isRigidBody && !gr.isRagdoll && gr.kind != kBrutEnemy);
                Vec3f throwV = linV;
                float spd = sqrtf(throwV.x * throwV.x + throwV.y * throwV.y + throwV.z * throwV.z);
                float maxSpd = MaxThrowSpeed();
                if (spd > maxSpd && spd > 1.0f) {
                    float s = maxSpd / spd;
                    throwV = { throwV.x * s, throwV.y * s, throwV.z * s };
                    spd = maxSpd;
                }
                float aSpd = sqrtf(angV.x * angV.x + angV.y * angV.y + angV.z * angV.z);
                if (aSpd > 5.0f) {
                    float sc = 5.0f / aSpd;
                    angV = { angV.x * sc, angV.y * sc, angV.z * sc };
                }
                if (gr.isExplosive) SetThrowableArmed(gr.actor, false, false);
                if (gr.kind == kBrutEnemy && !gr.isRagdoll && gr.grabAnimSlot) {
                    if (!PawnIsDead(gr.actor)) {
                        if (spd > 1.4f * ws && gr.throwAnimFN)
                            EnginePlaySlotAnim(gr.grabAnimSlot, gr.throwAnimFN, 1.0f, 0.08f, 0.15f, false, true, true);
                        else
                            EngineStopSlotAnim(gr.grabAnimSlot, 0.15f);
                    }
                }
                const bool isMpHunterRel = (gr.kind == kBrutEnemy && !gr.isRagdoll && isBrut && IsTrackedMpBossHunter(pawn, gr.actor));
                if (isMpHunterRel) {
                    Vec3f safeRel = targetP;
                    FinalizeReleaseMpHunterSafe(pawn, gr.savedCol, gr.actor, targetP, throwV, gr.origPhys, gr.origWasVehicle);
                    ActorLocation(gr.actor, safeRel);
                    SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                    g_brutHands.smashAt[h] = now + 260;
                    VRBuzz(h, 0.78f, 0.08f);
                    BossModeUpdateHeldHunter(&safeRel.x, &throwV.x, false);
                    Log("pull: Bruticus released/threw MP Hunter %08X cleanly (veh=%d origPhys=%u, |v|=%.0f)",
                        (unsigned)gr.actor, EngineIsPawnInVehicleForm(gr.actor) ? 1 : 0, (unsigned)gr.origPhys, spd);
                    gr = {};
                    continue;
                }
                if (gr.isRagdoll && gr.rbComp) {
                    float tv[3] = { throwV.x, throwV.y, throwV.z };
                    float av[3] = { angV.x * 0.5f, angV.y * 0.5f, angV.z * 0.5f };
                    if (gr.kind == kBrutEnemy) {
                        EngineRBSetGravityFactor(gr.rbComp, 1.0f, true);
                        EngineRBWakeAll(gr.rbComp);
                        if (!EngineRBSetAllBodiesVel(gr.rbComp, tv, false)) {
                            EngineRBSetLinearVelocity(gr.rbComp, tv, gr.grabBoneName);
                            EngineRBSetLinearVelocity(gr.rbComp, tv, 0);
                        }
                    } else {
                        EngineRBWake(gr.rbComp, gr.grabBoneName);
                        EngineRBSetLinearVelocity(gr.rbComp, tv, gr.grabBoneName);
                    }
                    EngineRBSetAngularVelocity(gr.rbComp, av, gr.grabBoneName);
                } else if (gr.isRigidBody && gr.rbComp) {
                    EngineRBWake(gr.rbComp);
                    float tv[3] = { throwV.x, throwV.y, throwV.z };
                    float av[3] = { angV.x, angV.y, angV.z };
                    EngineRBSetLinearVelocity(gr.rbComp, tv);
                    EngineRBSetAngularVelocity(gr.rbComp, av);
                } else if (gr.kind != kBrutDestruct) {
                    if (gr.kind == kBrutEnemy && spd > 1.2f * ws && aSpd < 2.2f) {
                        angV.x += 1.6f; angV.y += 3.0f; angV.z += 1.2f;
                    }
                    LaunchActor(gr.actor, throwV, nullptr);
                    static int s_physOffRel = -2;
                    if (s_physOffRel == -2) s_physOffRel = PropOffset("Engine.Actor.physics");
                    if (gr.kind == kBrutEnemy && s_physOffRel >= 0) {
                        *(volatile uint8_t*)(gr.actor + s_physOffRel) = 0;
                    }
                }
                Vec3f relPos = targetP;
                if (gr.isRagdoll) ActorLocation(gr.actor, relPos);
                RegisterThrown(gr.actor, gr.rbComp, gr.kind, isBrut, gr.isRigidBody, gr.isRagdoll,
                               gr.halfExt, gr.boundsOff, relPos, throwV, angV, ws, gr.isExplosive, gr.sourcePedestal,
                               !gr.isRigidBody && (gr.kind == kBrutChunk || gr.kind == kBrutDestruct || gr.isExplosive || gr.isRagdoll));
                if (gr.kind == kBrutChunk || gr.kind == kBrutDestruct || gr.isRigidBody || gr.isExplosive || gr.isRagdoll) {
                    PublishPropState(gr.actor, spd > 220.0f ? kVrPropThrown : kVrPropSettled, gr.netHome, relPos, throwV, nullptr,
                                     gr.isRigidBody ? kVrPropPhysX : 0, true);
                }
                DeferRestoreCollision(gr.savedCol, now, gr.isExplosive ? 160u : 75u,
                                      isBrut ? 270.0f : isGrim ? (gr.isExplosive ? 190.0f : 140.0f) : 75.0f);
                SetSharedHeldPose(h, false, nullptr, nullptr, 0.0f);
                g_brutHands.smashAt[h] = now + 260;
                VRBuzz(h, isGiant ? 0.78f : 0.35f, isGiant ? 0.08f : 0.045f);
                if (gr.kind == kBrutEnemy && !gr.isRagdoll && isBrut && IsTrackedMpBossHunter(pawn, gr.actor)) {
                    BossModeUpdateHeldHunter(&targetP.x, &throwV.x, false);
                }
                Log("pull: %s threw %08X (kind %d rb=%d rag=%d exp=%d) at %.0f %.0f %.0f uu/s (|v|=%.0f)",
                    isBrut ? "Bruticus" : isGrim ? "Grimlock" : "hand", (unsigned)gr.actor, gr.kind,
                    gr.isRigidBody ? 1 : 0, gr.isRagdoll ? 1 : 0, gr.isExplosive ? 1 : 0,
                    throwV.x, throwV.y, throwV.z, spd);
                gr = {};
            }
            continue;
        }

        // Not holding yet: check if a grabbable prop, ragdoll, or OTHER-HAND HELD OBJECT is right at this free hand!
        bool freeHand = (h == 0) || rightEmpty;
        if (!haveHand || !freeHand || (h == 0 && shieldOn)) {
            g_canGrabProp[h] = false;
            continue;
        }
        Vec3f handPt = { hp.x + hf.x * (isBrut ? 0.18f * ws : isGrim ? 0.16f * ws : 0.08f * ws),
                         hp.y + hf.y * (isBrut ? 0.18f * ws : isGrim ? 0.16f * ws : 0.08f * ws),
                         hp.z + hf.z * (isBrut ? 0.18f * ws : isGrim ? 0.16f * ws : 0.08f * ws) };
        if (gripEdge) g_brutNearDirty = true;
        const bool freshGrip = gripHeld && !s_needReGrip[h] && s_gripEdgeAt[h] && (now - s_gripEdgeAt[h] <= 200u);
        const float transferReach = isBrut ? (0.58f * ws) : isGrim ? (0.45f * ws) : (0.28f * ws);

        // Priority 1: Dual-hand latch (on held live enemy for Rip Execution) OR seamless hand-to-hand transfer!
        const int oh = 1 - h;
        HandPropGrab& other = g_handGrab[oh];
        if (other.actor && !other.isStrainRip && !other.isRipCatch && !other.isDualSecondHand && Alive(other.actor)) {
            Vec3f oLoc = other.prevHand, oOrig = other.prevHand, oExt = other.halfExt;
            float oRad = sqrtf(oExt.x * oExt.x + oExt.y * oExt.y + oExt.z * oExt.z);
            bool oVis = false;
            if (ActorLocation(other.actor, oLoc)) {
                ActorWorldBounds(other.actor, oOrig, oExt, oRad, oVis);
            }
            float dOther = fminf(PointToAABB(handPt, oOrig, oExt), PointToAABB(hp, oOrig, oExt));
            if (other.kind == kBrutEnemy && !other.isRagdoll) {
                float dPh = sqrtf((hp.x - other.prevHand.x) * (hp.x - other.prevHand.x) +
                                  (hp.y - other.prevHand.y) * (hp.y - other.prevHand.y) +
                                  (hp.z - other.prevHand.z) * (hp.z - other.prevHand.z));
                if (dPh < dOther) dOther = dPh;
                if (g_brutHands.valid[oh]) {
                    const Vec3f& pw = g_brutHands.prevWorld[oh];
                    float dPw = sqrtf((hp.x - pw.x) * (hp.x - pw.x) + (hp.y - pw.y) * (hp.y - pw.y) + (hp.z - pw.z) * (hp.z - pw.z));
                    if (dPw < dOther) dOther = dPw;
                }
            }
            if (other.isRagdoll && other.rbComp) {
                uint32_t tmpFN = 0; float tmpW[3] = {}, tmpQ[4] = {};
                if (EngineFindClosestRBBone(other.rbComp, &hp.x, tmpFN, tmpW, tmpQ)) {
                    float dx = tmpW[0] - hp.x, dy = tmpW[1] - hp.y, dz = tmpW[2] - hp.z;
                    float db = sqrtf(dx * dx + dy * dy + dz * dz);
                    if (db < dOther) dOther = db;
                }
            }
            const bool otherStillHeld = isGiant ? VRBruticusGrip(oh) : VRPhysPropGrip(oh);
            bool freeEnemyCloser = false;
            if (isGiant) {
                const float checkR = isBrut ? (0.95f * ws) : (0.90f * ws);
                for (int i = 0; i < g_brutNearN; ++i) {
                    const BrutTarget& t = g_brutNear[i];
                    if (t.kind != kBrutEnemy || t.isRagdoll || t.actor == other.actor || !Alive(t.actor) || PawnIsDead(t.actor)) continue;
                    if (isGiant && !IsTrackedMpBossHunter(pawn, t.actor) && IsHeavyUnliftableEnemy(t.actor, t.bRad, &t.bExt)) continue;
                    Vec3f loc2 = t.loc, orig2 = t.bOrig;
                    if (ActorLocationLive(t.actor, loc2)) {
                        orig2 = { t.bOrig.x + (loc2.x - t.loc.x), t.bOrig.y + (loc2.y - t.loc.y), t.bOrig.z + (loc2.z - t.loc.z) };
                    }
                    float df = fminf(PointToAABB(handPt, orig2, t.bExt), PointToAABB(hp, orig2, t.bExt));
                    if (df <= checkR && df < dOther + 0.15f * ws) { freeEnemyCloser = true; break; }
                }
            }
            const bool canDualRip = isGiant && !freeEnemyCloser && other.kind == kBrutEnemy && !other.isRagdoll && !PawnIsDead(other.actor) && otherStillHeld;
            if (dOther <= transferReach) {
                g_canGrabProp[h] = true;
                Vec3f hNorm = { hp.x - oOrig.x, hp.y - oOrig.y, hp.z - oOrig.z };
                SetSharedHoverHint(h, canDualRip ? kHintGrabEnemy : kHintGrabProp, oOrig, hNorm,
                                   fminf(fmaxf(oRad * 0.40f, 0.07f * ws), 0.25f * ws));
                if (freshGrip) {
                    if (canDualRip) {
                        gr = {};
                        gr.actor = other.actor;
                        gr.kind = kBrutEnemy;
                        gr.grabAt = now;
                        gr.isDualSecondHand = true;
                        Vec3f p0 = other.prevHand, hf0 = {};
                        Mat3 hr0 = {};
                        HandWorldMat(pawn, oh, p0, hr0, hf0);
                        float dxS = hp.x - p0.x, dyS = hp.y - p0.y, dzS = hp.z - p0.z;
                        gr.dualStartDist = fmaxf(sqrtf(dxS * dxS + dyS * dyS + dzS * dzS), 1.0f);
                        other.dualStartDir = { dxS / gr.dualStartDist, dyS / gr.dualStartDist, dzS / gr.dualStartDist };
                        int aRot[3] = {};
                        if (g_off.rotation >= 0 && Read(other.actor + g_off.rotation, aRot, sizeof aRot)) {
                            other.dualStartActorRot = RotatorToMat(aRot[0], aRot[1], aRot[2]);
                            other.dualRotSaved = true;
                            int bestAx = 2; float bestDot = -1.0f;
                            for (int k = 0; k < 3; ++k) {
                                Vec3 c = other.dualStartActorRot.col(k);
                                float ad = fabsf(c.x * other.dualStartDir.x + c.y * other.dualStartDir.y + c.z * other.dualStartDir.z);
                                if (ad > bestDot) { bestDot = ad; bestAx = k; }
                            }
                            other.dualStretchAxis = bestAx;
                        }
                        static int oScale3D = -2;
                        if (oScale3D == -2) oScale3D = PropOffset("Engine.Actor.DrawScale3D");
                        if (oScale3D >= 0 && ReadVec(other.actor + oScale3D, other.dualOrigScale3D)) {
                            other.dualOrigScaleSaved = true;
                        }
                        VRBuzz(h, 0.48f, 0.045f);
                        Log("pull: second hand %d latched %08X for two-handed rip execution!", h, (unsigned)other.actor);
                        continue;
                    }
                    uintptr_t xAct = other.actor;
                    int xKind = other.kind;
                    bool xRag = other.isRagdoll;
                    uintptr_t xPed = other.sourcePedestal;
                    DeferRestoreCollision(other.savedCol, now, 5000u, 0.0f);
                    SetSharedHeldPose(oh, false, nullptr, nullptr, 0.0f);
                    other = {};
                    s_needReGrip[oh] = true;
                    VRBuzz(oh, 0.25f, 0.03f);
                    attachGrab(gr, xAct, xKind, xRag, oLoc, oOrig, oExt, oRad, h, hp, hrot, true);
                    gr.sourcePedestal = xPed;
                    if (gr.isExplosive) SetThrowableArmed(xAct, false, false);
                    continue;
                }
            }
        }

        // Active Bruticus remote debris/NPC force-pull flight -> smoothly flies target into giant palm & auto-catches!
        if (g_brutChunkPull.actor && g_brutChunkPull.hand == h) {
            auto& cp = g_brutChunkPull;
            if (!Alive(cp.actor) || !haveHand || now - cp.startAt > 1500) {
                cp = {};
            } else {
                if (cp.kind == kBrutEnemy && !cp.isRagdoll && PawnIsDead(cp.actor)) {
                    cp.isRagdoll = true;
                    cp.rbComp = FindActorRBComp(cp.actor);
                }
                cp.t = fminf(cp.t + dt / fmaxf(cp.duration, 0.12f), 1.0f);
                float u = cp.t;
                float ease = u * u * (3.0f - 2.0f * u);
                float arc = sinf(u * 3.14159265f) * (0.14f * ws);
                Vec3f aimP = { hp.x + hf.x * (0.16f * ws), hp.y + hf.y * (0.16f * ws), hp.z + hf.z * (0.16f * ws) };
                Vec3f curP = {
                    cp.startPos.x + (aimP.x - cp.startPos.x) * ease,
                    cp.startPos.y + (aimP.y - cp.startPos.y) * ease,
                    cp.startPos.z + (aimP.z - cp.startPos.z) * ease + arc
                };
                if (cp.rbComp && IsLiveObject(cp.rbComp) && EngineRBIsDynamic(cp.rbComp)) {
                    EngineRBWake(cp.rbComp);
                    EngineRBSetPosition(cp.rbComp, &curP.x);
                    float zv[3] = { 0, 0, 0 };
                    EngineRBSetLinearVelocity(cp.rbComp, zv);
                } else {
                    MoveActor(cp.actor, curP, true);
                }
                float dx = aimP.x - curP.x, dy = aimP.y - curP.y, dz = aimP.z - curP.z;
                if (cp.t >= 1.0f || (dx * dx + dy * dy + dz * dz) < (0.48f * ws) * (0.48f * ws)) {
                    uintptr_t caught = cp.actor;
                    int cKind = cp.kind;
                    bool cRag = cp.isRagdoll;
                    Vec3f cExt = cp.halfExt;
                    float cRad = cp.bRad;
                    cp = {};
                    if (gripHeld && Alive(caught)) {
                        Vec3f caughtLoc = curP, caughtOrig = curP; bool cVis = false;
                        ActorLocation(caught, caughtLoc);
                        ActorWorldBounds(caught, caughtOrig, cExt, cRad, cVis);
                        attachGrab(gr, caught, cKind, cRag, caughtLoc, caughtOrig, cExt, cRad, h, hp, hrot, false);
                        Log("pull: Bruticus remote-pulled & caught %s %08X in hand %d",
                            cKind == kBrutEnemy ? "NPC" : "chunk", (unsigned)caught, h);
                    }
                }
                g_canGrabProp[h] = true;
                continue;
            }
        }

        // Priority 2: Physical reach grab of nearby chunks, canisters, breakable walls, corpses, & enemy limbs/heads!
        float bestD = 1e9f;
        uintptr_t best = 0;
        int bestKind = 0;
        bool bestRag = false;
        Vec3f bestLoc = {}, bestOrig = {}, bestExt = {}, bestCP = {}, bestEnemyBoneW = {};
        float bestRad = 32.0f;
        uintptr_t bestRemote = 0;
        int bestRemoteKind = 0;
        bool bestRemoteRag = false;
        Vec3f bestRemoteLoc = {}, bestRemoteExt = {};
        float bestRemoteRad = 32.0f;
        float bestRemoteCos = cosf(22.0f * 0.0174533f);
        const bool canRemoteChunk = !g_fly.actor && !g_points[h] && !g_brutChunkPull.actor;
        const bool allowRemoteNpc = false;

        uintptr_t missEnemy = 0;
        float missEnemyD = 1e30f;
        Vec3f missLoc = {};
        for (int i = 0; i < g_brutNearN; i++) {
            const BrutTarget& t = g_brutNear[i];
            if (g_handGrab[oh].actor == t.actor || IsRecentlyThrown(t.actor, 350)) continue;
            if (!isGiant) {
                if (t.kind == kBrutEnemy && !t.isRagdoll) continue;
                if (t.kind == kBrutChunk && t.bRad > 2.20f * ws) continue;
                if (t.kind == kBrutDestruct && t.bRad > 0.70f * ws) continue;
            } else {
                float maxDestR = isBrut ? fmaxf(1.90f * ws, 1050.0f) : fmaxf(1.90f * ws, 900.0f);
                if (t.kind == kBrutDestruct && t.bRad > maxDestR) continue;
            }
            if (!Alive(t.actor)) continue;
            if (isGiant && t.kind == kBrutEnemy && !t.isRagdoll && !IsTrackedMpBossHunter(pawn, t.actor) && IsHeavyUnliftableEnemy(t.actor, t.bRad, &t.bExt)) continue;
            Vec3f liveLoc = t.loc;
            Vec3f liveOrig = t.bOrig;
            if (t.kind != kBrutDestruct && ActorLocationLive(t.actor, liveLoc)) {
                liveOrig = {
                    t.bOrig.x + (liveLoc.x - t.loc.x),
                    t.bOrig.y + (liveLoc.y - t.loc.y),
                    t.bOrig.z + (liveLoc.z - t.loc.z)
                };
            }
            const bool isExpCan = isGrim && (t.kind == kBrutDestruct) && IsExplosiveGrabCanister(t.actor);
            float directReach = isBrut ? ((t.kind == kBrutDestruct) ? (0.60f * ws) : (0.95f * ws))
                              : isGrim ? (isExpCan ? (0.95f * ws) : (t.kind == kBrutDestruct) ? (0.60f * ws) : (0.90f * ws))
                              : (0.14f * ws);
            float maxReach = (isGiant && t.kind == kBrutEnemy && !t.isRagdoll)
                           ? (isBrut ? (1.50f * ws) : (1.45f * ws))
                           : directReach;
            Vec3f cp, cp2;
            float d = PointToAABB(handPt, liveOrig, t.bExt, &cp);
            float dPalm = PointToAABB(hp, liveOrig, t.bExt, &cp2);
            if (dPalm < d) { d = dPalm; cp = cp2; }
            if (t.kind != kBrutEnemy && d <= maxReach + 0.35f * ws) {
                struct SurfCache { uintptr_t act; DWORD at; Vec3f hand, res; bool ok; };
                static SurfCache s_surf[2][8] = {};
                static int s_surfNext[2] = {};
                int scIdx = -1;
                for (int si = 0; si < 8; ++si) {
                    if (s_surf[h][si].act == t.actor) { scIdx = si; break; }
                }
                bool needSurf = gripEdge || freshGrip || scIdx < 0;
                if (!needSurf) {
                    const SurfCache& sc = s_surf[h][scIdx];
                    const float mdx = hp.x - sc.hand.x, mdy = hp.y - sc.hand.y, mdz = hp.z - sc.hand.z;
                    needSurf = (now - sc.at >= 60u) || (mdx * mdx + mdy * mdy + mdz * mdz > 12.25f);
                }
                bool okSurf = (scIdx >= 0) ? s_surf[h][scIdx].ok : false;
                Vec3f realSurf = (scIdx >= 0) ? s_surf[h][scIdx].res : Vec3f{};
                if (needSurf) {
                    okSurf = FindPropSurfacePoint(pawn, t.actor, hp, Vec3f{ hf.x, hf.y, hf.z }, liveOrig, t.bRad, realSurf);
                    if (scIdx < 0) { scIdx = s_surfNext[h]++ & 7; }
                    s_surf[h][scIdx] = { t.actor, now, hp, realSurf, okSurf };
                }
                if (okSurf) {
                    cp = realSurf;
                    float rdx1 = realSurf.x - hp.x, rdy1 = realSurf.y - hp.y, rdz1 = realSurf.z - hp.z;
                    float rdx2 = realSurf.x - handPt.x, rdy2 = realSurf.y - handPt.y, rdz2 = realSurf.z - handPt.z;
                    float d1 = sqrtf(rdx1 * rdx1 + rdy1 * rdy1 + rdz1 * rdz1);
                    float d2 = sqrtf(rdx2 * rdx2 + rdy2 * rdy2 + rdz2 * rdz2);
                    d = fminf(d1, d2);
                    if (isGiant && !isExpCan) {
                        directReach = fminf(directReach, 0.30f * ws);
                        maxReach = directReach;
                    }
                }
            }
            if (d <= maxReach && IsActorAttachedToPawn(t.actor, pawn)) continue;
            if (gripEdge && isGrim && t.kind == kBrutDestruct && d < 2.0f * ws) {
                char dn[96] = "?";
                ClassName(t.actor, dn, sizeof dn);
                Log("pull: grip near destructible %s %08X d=%.2f ws maxR=%.2f ws exp=%d",
                    dn, (unsigned)t.actor, d / fmaxf(ws, 1.0f), maxReach / fmaxf(ws, 1.0f), isExpCan ? 1 : 0);
            }
            float score = d + (t.kind == kBrutDestruct ? (isExpCan ? -0.05f * ws : (isGiant ? 0.14f : 0.10f) * ws) : 0.0f);
            if (isGiant && t.kind == kBrutEnemy && !t.isRagdoll && d < missEnemyD) { missEnemyD = d; missEnemy = t.actor; missLoc = liveLoc; }

            Vec3f enemyPartW = cp;
            const bool isMpCand = isGiant && t.kind == kBrutEnemy && !t.isRagdoll && IsMpBossHunter(pawn, t.actor);
            if (isMpCand && !BossModeCanGrabHunters()) continue;
            if (isGiant && t.kind == kBrutEnemy && d <= maxReach) {
                float ex = liveOrig.x - hp.x, ey = liveOrig.y - hp.y, ez = liveOrig.z - hp.z;
                float eLen = sqrtf(ex * ex + ey * ey + ez * ez);
                float fwdCone = eLen > 1.0f ? ((ex * hf.x + ey * hf.y + ez * hf.z) / eLen) : 1.0f;
                struct HovCache { uintptr_t act; DWORD tick; bool touch; float score; Vec3f partW; };
                static HovCache s_hov[2][8] = {};
                static int s_hovNext[2] = {};
                int hcIdx = -1;
                for (int hi = 0; hi < 8; ++hi) {
                    if (s_hov[h][hi].act == t.actor) { hcIdx = hi; break; }
                }
                const bool needFreshScan = gripEdge || freshGrip || hcIdx < 0 || (now - s_hov[h][hcIdx].tick >= 45u);
                bool touch = false;
                if (!needFreshScan) {
                    const HovCache& hc = s_hov[h][hcIdx];
                    touch = hc.touch;
                    score = hc.score;
                    enemyPartW = hc.partW;
                } else {
                    const bool inReachCone = (fwdCone >= 0.65f) && LineClear(pawn, hp, liveOrig);
                    const float sz = fminf(t.bRad, ws);
                    const float fist = (isBrut ? 0.38f : 0.42f) * ws, coreT = 0.25f * sz, limbT = 0.14f * sz;
                    float bd = -1e30f;
                    char bnm[64] = "";
                    Vec3f bq = hp;
                    int bcls = 0;
                    uintptr_t mesh = PawnSkelMesh(t.actor);
                    if (mesh) bd = NearestSkelBoneDist(mesh, handPt, hp, coreT, limbT, bnm, sizeof bnm, &bq, &bcls);
                    const bool haveBones = bd > -1e29f;
                    touch = (d <= directReach && (haveBones ? bd <= fist : d <= 0.30f * ws)) ||
                            (inReachCone && !t.isRagdoll);
                    float coreFromPalm = -1.0f;
                    if (touch && haveBones && bcls == 1 && !t.isRagdoll && !inReachCone) {
                        float l2w[16], cb[3];
                        Vec3f gw;
                        const int gb = PickGripBone(mesh, liveOrig, nullptr, 0);
                        if (gb >= 0 && EngineCompLocalToWorld(mesh, l2w) && EngineSkelBoneComp(mesh, gb, cb) &&
                            SkelBoneWorld(l2w, cb, gw)) {
                            coreFromPalm = sqrtf((gw.x - hp.x) * (gw.x - hp.x) + (gw.y - hp.y) * (gw.y - hp.y) +
                                                 (gw.z - hp.z) * (gw.z - hp.z));
                            if (coreFromPalm > (isBrut ? 1.05f : 1.10f) * ws) touch = false;
                        }
                    }
                    if (isMpCand) {
                        // Single stable chest/torso anchor on MP Hunters (never flutter across bone subparts)
                        enemyPartW = { liveOrig.x, liveOrig.y, liveOrig.z + 0.12f * t.bExt.z };
                    } else if (touch && mesh && !t.isRagdoll) {
                        EnemyGrabPart gp = kPartTorso;
                        PickTargetedEnemyBone(mesh, handPt, hp, Vec3f{ hf.x, hf.y, hf.z }, ws, gp, enemyPartW, nullptr, 0);
                    }
                    if (gripEdge || (touch && freshGrip)) {
                        const float iw = 1.0f / fmaxf(ws, 1.0f);
                        Log("pull: %s grip at enemy %08X%s: box %.2f ws%s, surface %.2f ws at '%s' -> %s",
                            h ? "right" : "left", (unsigned)t.actor, gripEdge ? "" : " (auto)",
                            d * iw, inReachCone ? " (cone)" : "", haveBones ? bd * iw : -1.0f,
                            bnm[0] ? bnm : "-", touch ? "touch" : "miss");
                    }
                    score = inReachCone ? (d * 0.65f) : (haveBones ? bd : d);
                    if (hcIdx < 0) { hcIdx = s_hovNext[h]++ & 7; }
                    s_hov[h][hcIdx] = { t.actor, now, touch, score, enemyPartW };
                }
                if (!touch) continue;
            }
            if (d <= maxReach && score < bestD) {
                bestD = score; best = t.actor; bestKind = t.kind; bestRag = t.isRagdoll;
                bestLoc = liveLoc; bestOrig = liveOrig; bestExt = t.bExt; bestRad = t.bRad; bestCP = cp;
                bestEnemyBoneW = enemyPartW;
            } else {
                const bool remoteChunkCand = canRemoteChunk && (t.kind == kBrutChunk || t.isRagdoll) && t.bRad <= 2.2f * ws;
                const bool remoteNpcCand   = allowRemoteNpc && t.kind == kBrutEnemy && !t.isRagdoll && !PawnIsDead(t.actor) && !IsFriendlyPawn(pawn, t.actor);
                if (remoteChunkCand || remoteNpcCand) {
                    float dx = liveOrig.x - hp.x, dy = liveOrig.y - hp.y, dz = liveOrig.z - hp.z;
                    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
                    const float minRemoteD = maxReach;
                    const float maxRemoteD = remoteNpcCand ? (2.35f * ws) : (isBrut ? (5.5f * ws) : (9.0f * ws));
                    if (dist > minRemoteD && dist <= maxRemoteD) {
                        float c = (dx * hf.x + dy * hf.y + dz * hf.z) / dist;
                        if (c > bestRemoteCos) {
                            float k = fmaxf(dist - 0.30f * ws, 0.0f) / dist;
                            Vec3f toPt = { hp.x + dx * k, hp.y + dy * k, hp.z + dz * k + 0.08f * ws };
                            if (LineClear(pawn, hp, toPt)) {
                                bestRemoteCos = c;
                                bestRemote = t.actor;
                                bestRemoteKind = t.kind;
                                bestRemoteRag = t.isRagdoll;
                                bestRemoteLoc = liveOrig;
                                bestRemoteExt = t.bExt;
                                bestRemoteRad = t.bRad;
                            }
                        }
                    }
                }
            }
        }
        g_canGrabProp[h] = (best != 0);
        if (best) {
            int hKind = kHintGrabProp;
            Vec3f hPos = bestCP;
            float hRad = fminf(fmaxf(bestRad * 0.45f, 0.07f * ws), 0.24f * ws);
            if (bestKind == kBrutDestruct) {
                hKind = (isGrim && IsExplosiveGrabCanister(best)) ? kHintGrabProp : kHintBreakRip;
                hRad = 0.11f * ws;
            } else if (bestKind == kBrutEnemy && !bestRag) {
                hKind = kHintGrabEnemy;
                hPos = bestEnemyBoneW;
                hRad = 0.14f * ws;
            }
            Vec3f hNorm = { hp.x - hPos.x, hp.y - hPos.y, hp.z - hPos.z };
            SetSharedHoverHint(h, hKind, hPos, hNorm, hRad);
        }
        if (gripEdge && isGiant && !best && missEnemy && missEnemyD < 2.5f * ws) {
            const float yr = CameraBodyYawDeg() * 0.0174533f, cy = cosf(yr), sy = sinf(yr), iw = 1.0f / fmaxf(ws, 1.0f);
            const float dx = missLoc.x - hp.x, dy = missLoc.y - hp.y, dz = missLoc.z - hp.z;
            float he[3] = { 0, 0, 0 }, hax[3][3];
            const bool haveEye = CameraHeadPose(he, hax);
            const float ex = hr.x - he[0], ey = hr.y - he[1], ez = hr.z - he[2];
            Log("pull: %s grip closed on nothing: nearest enemy %08X box %.2f ws, its location %.2f fwd %.2f right %.2f up (ws) "
                "from the hand; the hand %.2f fwd %.2f right %.2f up from the eyes, the eyes %.0f fwd %.0f right %.0f up (uu) "
                "from the pawn%s (%d targets)", h ? "right" : "left",
                (unsigned)missEnemy, missEnemyD * iw, (dx * cy + dy * sy) * iw, (-dx * sy + dy * cy) * iw, dz * iw,
                (ex * cy + ey * sy) * iw, (-ex * sy + ey * cy) * iw, ez * iw, he[0] * cy + he[1] * sy, -he[0] * sy + he[1] * cy,
                he[2], haveEye ? "" : " (no eyes)", g_brutNearN);
        }
        static uintptr_t s_prevHoverRemote[2] = {};
        if (bestRemote && !best) {
            if (s_prevHoverRemote[h] != bestRemote) {
                s_prevHoverRemote[h] = bestRemote;
                VRBuzz(h, 0.16f, 0.025f);
            }
            g_brutChunkMarkActor = bestRemote;
            g_brutChunkMarkCenter = bestRemoteLoc;
            g_brutChunkMarkRad = fminf(fmaxf(bestRemoteRad * 0.65f, 35.0f), 140.0f);
            g_brutChunkMarkAt = now;
            SetSharedHoverHint(h, kHintGrabProp, bestRemoteLoc, Vec3f{ hp.x - bestRemoteLoc.x, hp.y - bestRemoteLoc.y, hp.z - bestRemoteLoc.z },
                               fminf(fmaxf(bestRemoteRad * 0.45f, 35.0f), 140.0f));
        } else {
            s_prevHoverRemote[h] = 0;
            if (g_brutChunkMarkActor && g_brutChunkMarkActor != bestRemote) {
                if (!best) g_brutChunkMarkAt = 0;
            }
        }
        if (best && freshGrip) {
            SetSharedHoverHint(h, kHintNone, {}, {}, 0.0f);
            if (bestKind == kBrutDestruct) {
                if (isGrim && IsExplosiveGrabCanister(best)) {
                    uintptr_t hitComp = TargetHitComponent(best, kBrutDestruct);
                    uintptr_t spawned = 0;
                    float grabPos[3] = { bestCP.x, bestCP.y, bestCP.z };
                    bool okGrab = EngineTriggerDestructibleGrab(best, pawn, hitComp, grabPos, spawned);
                    if (okGrab && spawned && Alive(spawned)) {
                        SetThrowableArmed(spawned, false, false);
                        if (uintptr_t rbC = FindActorRBComp(spawned)) {
                            float zv[3] = { 0.0f, 0.0f, 0.0f };
                            EngineRBWake(rbC);
                            EngineRBSetLinearVelocity(rbC, zv);
                            EngineRBSetAngularVelocity(rbC, zv);
                        }
                        Vec3f cLoc = bestCP, cOrig = bestCP, cExt = { 24.0f, 24.0f, 24.0f };
                        float cRad = 32.0f; bool cVis = false;
                        ActorLocation(spawned, cLoc);
                        ActorWorldBounds(spawned, cOrig, cExt, cRad, cVis);
                        attachGrab(gr, spawned, kBrutChunk, false, cLoc, cOrig, cExt, cRad, h, hp, hrot, false);
                        gr.isExplosive = true;
                        gr.sourcePedestal = best;
                        Log("pull: pure VR grabbed explosive pedestal canister %08X -> %08X into hand %d (ZERO RT hack)",
                            (unsigned)best, (unsigned)spawned, h);
                    } else if (okGrab) {
                        uintptr_t existing[64] = {};
                        int existN = 0;
                        for (int i = 0; i < g_brutNearN && existN < 64; i++) {
                            if (g_brutNear[i].kind == kBrutChunk) existing[existN++] = g_brutNear[i].actor;
                        }
                        gr = {};
                        gr.isRipCatch = true;
                        gr.ripCatchCanister = true;
                        gr.ripCatchUntil = now + 350;
                        gr.ripPreN = existN;
                        for (int j = 0; j < existN; j++) gr.ripPreExisting[j] = existing[j];
                        g_brutNearDirty = true;
                        VRBuzz(h, 0.45f, 0.05f);
                        Log("pull: pure VR triggered pedestal canister %08X -> awaiting spawn catch (350 ms)", (unsigned)best);
                    }
                } else {
                    gr = {};
                    gr.actor = best;
                    gr.kind = bestKind;
                    gr.grabAt = now;
                    gr.isStrainRip = true;
                    gr.ripAnchor = hp;
                    gr.ripHitPos = bestCP;
                    gr.ripStartAt = now;
                    VRBuzz(h, 0.35f, 0.05f);
                    Log("pull: gripped destructible %08X for Strain-to-Rip-Off (pull back to snap chunk)", (unsigned)best);
                }
            } else {
                const bool mpHunter = isBrut && bestKind == kBrutEnemy && !bestRag && IsMpBossHunter(pawn, best);
                if (mpHunter && !BossModeCanGrabHunters()) {
                    Log("pull: MP Hunter grab skipped (cooldown or busy)");
                } else {
                    bool fVis = false;
                    ActorWorldBounds(best, bestOrig, bestExt, bestRad, fVis);
                    attachGrab(gr, best, bestKind, bestRag, bestLoc, bestOrig, bestExt, bestRad, h, hp, hrot, false);
                    if (mpHunter && gr.actor == best) {
                        BossModeTryGrabHunter(best, &bestLoc.x);
                    }
                }
            }
        } else if (bestRemote && !best && freshGrip) {
            SetSharedHoverHint(h, kHintNone, {}, {}, 0.0f);
            g_brutChunkPull = {};
            g_brutChunkPull.actor = bestRemote;
            g_brutChunkPull.rbComp = FindActorRBComp(bestRemote);
            g_brutChunkPull.kind = bestRemoteKind;
            g_brutChunkPull.isRagdoll = bestRemoteRag;
            g_brutChunkPull.hand = h;
            ActorLocation(bestRemote, g_brutChunkPull.startPos);
            g_brutChunkPull.halfExt = bestRemoteExt;
            g_brutChunkPull.bRad = bestRemoteRad;
            float dx = g_brutChunkPull.startPos.x - hp.x, dy = g_brutChunkPull.startPos.y - hp.y, dz = g_brutChunkPull.startPos.z - hp.z;
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            g_brutChunkPull.duration = (bestRemoteKind == kBrutEnemy)
                ? (0.16f + fminf(dist / (14.0f * ws), 0.22f))
                : (0.20f + fminf(dist / (14.0f * ws), 0.24f));
            g_brutChunkPull.startAt = now;
            if (bestRemoteKind == kBrutChunk) ProtectChunk(bestRemote, true);
            VRBuzz(h, 0.55f, 0.06f);
            Log("pull: Bruticus force-pulling %s %08X (dist=%.0f uu) to hand %d",
                bestRemoteKind == kBrutEnemy ? "NPC" : "debris", (unsigned)bestRemote, dist, h);
        }
    }
}

bool PullHoldingProp(int hand) { return (hand == 0 || hand == 1) && (g_handGrab[hand].actor != 0 || g_handGrab[hand].isRipCatch || IsHoldingPickupProp(hand)); }
uintptr_t PullHeldActor(int hand) { return (hand == 0 || hand == 1) ? g_handGrab[hand].actor : 0; }
bool PullCanGrabProp(int hand) { return (hand == 0 || hand == 1) && g_canGrabProp[hand]; }

void PullBruticusSwing(int hand, const float dirWorld[3])
{
    g_brutSwing.hand = hand;
    g_brutSwing.dir[0] = dirWorld[0];
    g_brutSwing.dir[1] = dirWorld[1];
    g_brutSwing.dir[2] = dirWorld[2];
    InterlockedExchange(&g_brutSwing.pending, 1);
}

void PullKickImpulse() { InterlockedExchange(&g_kickPending, 1); }

// game thread, once per frame; pawn = first-person player pawn (0 = none)
void PullUpdate(uintptr_t pawn)
{
    DWORD now = GetTickCount();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    LONGLONG fq = PullQpf();
    float dt = (g_prevT.QuadPart && fq) ? fminf((float)(t.QuadPart - g_prevT.QuadPart) / fq, 0.1f) : 0.0f;
    g_prevT = t;
    long dbg = InterlockedExchange(&g_debugPull, 0);
    if (InterlockedExchange(&g_dbgMove.pending, 0)) DebugMove(pawn);   // debug navigation (tp / step / goto)
    static uintptr_t s_lastWorld = 0, s_lastPawn = 0;
    uintptr_t curWorld = InitOffsets() ? World() : 0;
    const bool worldChanged = (s_lastWorld && curWorld && curWorld != s_lastWorld);
    if (!pawn || !InitOffsets() || !FindLevelArrays(pawn)) {
        g_inEscalation.store(false, std::memory_order_relaxed);
        g_target = 0; g_fly.actor = 0; g_prevValid = false; g_points[0] = g_points[1] = false;
        if ((g_handGrab[0].actor && BossModeIsPawnGrabbedHunter(g_handGrab[0].actor)) ||
            (g_handGrab[1].actor && BossModeIsPawnGrabbedHunter(g_handGrab[1].actor))) {
            BossModeUpdateHeldHunter(nullptr, nullptr, false);
        }
        g_handGrab[0] = {}; g_handGrab[1] = {};
    ReconcileSuppressedGrabAI(); g_canGrabProp[0] = g_canGrabProp[1] = false;
        SetSharedHeldPose(0, false, nullptr, nullptr, 0.0f);
        SetSharedHeldPose(1, false, nullptr, nullptr, 0.0f);
        SetSharedHoverHint(0, kHintNone, {}, {}, 0.0f);
        SetSharedHoverHint(1, kHintNone, {}, {}, 0.0f);
        ClearDeferredColRestoreAll();
        g_brutChunkPull = {}; g_brutChunkMarkActor = 0;
        if (worldChanged) {
            for (auto& th : g_thrown) th = {};
            BodyClearArmorChunks(false);
        } else {
            // Preserve flying armor chunks in -flat / spectator / client frames and keep stepping their ballistics!
            for (auto& th : g_thrown) {
                if (th.actor && th.kind != kBrutChunk) th = {};
            }
            uintptr_t simPawn = CameraPlayerPawn();
            if (!simPawn) simPawn = BossModeClientBossPawn();
            if (simPawn && InitOffsets() && FindLevelArrays(simPawn) && dt > 0.0f) {
                UpdateThrownObjects(simPawn, 100.0f, dt);
            }
        }
        if (curWorld) s_lastWorld = curWorld;
        for (auto& pp : g_pickupProps) pp = {};
        g_count = 0; g_brutNearN = 0; g_round = {};
        if (dbg) Log("pull: not running (pull %d, pawn %08X)", g_cfg.pull, (unsigned)pawn);
        return;
    }
    // Critical UAF guard across level loads / checkpoint reloads / cutscene pawn swaps (L05 Soundwave crash fix!):
    // Whenever GWorld or the active player pawn changes, immediately clear all tracked actors WITHOUT calling
    // MoveActor or touching freed actors from the previous level!
    if ((s_lastWorld && curWorld != s_lastWorld) || (s_lastPawn && pawn != s_lastPawn)) {
        Log("pull: world/pawn transition (%08X->%08X, %08X->%08X) - clearing tracked pickups & props cleanly",
            (unsigned)s_lastWorld, (unsigned)curWorld, (unsigned)s_lastPawn, (unsigned)pawn);
        g_target = 0; g_fly = {}; g_prevValid = false; g_points[0] = g_points[1] = false;
        g_impale = {};
        if ((g_handGrab[0].actor && BossModeIsPawnGrabbedHunter(g_handGrab[0].actor)) ||
            (g_handGrab[1].actor && BossModeIsPawnGrabbedHunter(g_handGrab[1].actor))) {
            BossModeUpdateHeldHunter(nullptr, nullptr, false);
        }
        g_handGrab[0] = {}; g_handGrab[1] = {};
    ReconcileSuppressedGrabAI(); g_canGrabProp[0] = g_canGrabProp[1] = false;
        SetSharedHeldPose(0, false, nullptr, nullptr, 0.0f);
        SetSharedHeldPose(1, false, nullptr, nullptr, 0.0f);
        SetSharedHoverHint(0, kHintNone, {}, {}, 0.0f);
        SetSharedHoverHint(1, kHintNone, {}, {}, 0.0f);
        ClearDeferredColRestoreAll();
        g_brutChunkPull = {}; g_brutChunkMarkActor = 0;
        for (auto& th : g_thrown) th = {};
        for (auto& pp : g_pickupProps) pp = {};
        g_count = 0; g_brutNearN = 0; g_round = {};
        PlantResetSites(true);
        if (s_lastWorld && curWorld != s_lastWorld) {
            for (auto& st : g_stores) st = 0;
            BodyClearArmorChunks(false);
        }
    }
    s_lastWorld = curWorld;
    s_lastPawn = pawn;
    const bool inEsc = IsEscalation(pawn);
    g_inEscalation.store(inEsc, std::memory_order_relaxed);
    BruticusAndKickUpdate(pawn, dt);
    Scan(pawn, dbg == 1);   // (the next slice, each update)
    if (!g_cfg.pull || inEsc) {   // (the scan still finds the stores)
        if (g_fly.actor) RestorePickupMesh(g_fly);
        for (auto& pp : g_pickupProps) {
            if (pp.actor) ReleasePickupPropSlot(pp, true);
        }
        g_target = 0; g_fly = {}; g_prevValid = false; g_points[0] = g_points[1] = false;
        g_grabNow = 0; g_grabHand = -1; g_interactStartAt = 0; g_interactUntil = 0; g_interactGapStart = 0; g_interactGapEnd = 0; g_count = 0;
        return;
    }
    if (dbg == 4) g_debugAim = true;
    if (dbg == 5) g_debugFlick = true;
    if (!WeaponsRobotForm()) { g_target = 0; g_prevValid = false; g_points[0] = g_points[1] = false; }
    else Aim(pawn, dt, now);
    if (dbg == 2 && !g_fly.actor) {   // debug: pull the nearest one (into the left hand)
        Vec3f p;
        int best = -1;
        float bestD = 1e30f;
        if (ActorLocation(pawn, p))
            for (int i = 0; i < g_count; i++) {
                float dx = g_list[i].loc.x - p.x, dy = g_list[i].loc.y - p.y, dz = g_list[i].loc.z - p.z;
                float d = dx * dx + dy * dy + dz * dz;
                if (d > 100.0f * 100.0f && d < bestD) { bestD = d; best = i; }
            }
        if (best >= 0) {
            if (g_hand < 0) g_hand = 0;
            StartFlight(best);
        } else Log("pull: nothing to pull");
    }
    Fly(pawn, dt, now);
    UpdatePickupProps(pawn, dt, now);
}

// VR input: hand h's grip was just squeezed - true (and the pickup flies) when that hand points at one
bool PullGrab(int h)
{
    if (g_inEscalation.load(std::memory_order_relaxed)) return false;
    if (h < 0 || h > 1 || g_fly.actor || !(g_points[h] || (h == g_hand && g_target))) return false;
    g_grabHand = h;
    g_grabNow = 1;
    return true;
}

bool PullWantInteract()
{
    DWORD now = GetTickCount();
    if (g_interactUntil == 0 || now < g_interactStartAt || now >= g_interactUntil) return false;
    if (g_interactGapStart != 0 && now >= g_interactGapStart && now < g_interactGapEnd) return false;
    return true;
}

bool PullActive()
{
    return g_fly.actor != 0 || (g_interactUntil != 0 && GetTickCount() < g_interactUntil);
}

// The pickup a squeeze of the pointing hand's grip would pull (game thread, after PullUpdate): the centre of what is
// drawn and its radius, Unreal units - vr.cpp marks it with a dot.
bool PullMarkWorld(float centre[3], float& radius)
{
    if (!g_cfg.pull || !g_cfg.pullMark || g_inEscalation.load(std::memory_order_relaxed) || g_fly.actor || !g_off.ready) return false;
    if (g_target && g_hand >= 0 && Alive(g_target)) {
        Vec3f loc, c;
        if (ActorLocation(g_target, loc) && PickupWorldCenter(g_target, loc, c, &radius)) {
            centre[0] = c.x; centre[1] = c.y; centre[2] = c.z;
            return true;
        }
    }
    if (BodyIsBruticus() && g_brutChunkMarkActor && !g_brutChunkPull.actor &&
        GetTickCount() - g_brutChunkMarkAt < 200 && Alive(g_brutChunkMarkActor)) {
        centre[0] = g_brutChunkMarkCenter.x;
        centre[1] = g_brutChunkMarkCenter.y;
        centre[2] = g_brutChunkMarkCenter.z;
        radius = g_brutChunkMarkRad;
        return true;
    }
    return false;
}

// 1 = log the pickups, 2 = pull the nearest, 4 = log where the pointing hand points, 5 = a flick now
// A Teletraan-1 store is in use (any thread).
bool StoreInUse()
{
    static uintptr_t told;
    for (uintptr_t s : g_stores) {
        if (!s || !IsLiveObject(s)) continue;
        bool ok = false;
        int n = (int)ReadU32(s + g_storeUsers + 4, &ok);
        if (ok && n > 0 && n < 16) {
            if (told != s) { Log("pull: store %08X in use", (unsigned)s); told = s; }
            return true;
        }
    }
    if (told) { Log("pull: no store in use"); told = 0; }
    return false;
}

// The store in use: where it stands and its turn (its +X: the side its user stands at) - vr.cpp puts its menu there.
bool StoreInUseAt(float loc[3], int& yaw)
{
    for (uintptr_t s : g_stores) {
        if (!s || !IsLiveObject(s)) continue;
        bool ok = false;
        int n = (int)ReadU32(s + g_storeUsers + 4, &ok);
        if (!ok || n <= 0 || n >= 16) continue;
        Vec3f v;
        int rot[3];
        if (!g_off.ready || g_storeRotOff < 0 || !ActorLocation(s, v) || !Read(s + g_storeRotOff, rot, 12)) return false;
        loc[0] = v.x; loc[1] = v.y; loc[2] = v.z;
        yaw = rot[1];
        static uintptr_t told;
        if (told != s) { told = s; Log("pull: store %08X at %.0f %.0f %.0f, yaw %.1f deg", (unsigned)s, v.x, v.y, v.z, (rot[1] & 0xFFFF) * 360.0f / 65536.0f); }
        return true;
    }
    return false;
}

void PullDebug(int what) { g_debugPull = what; }
void PullDebugMove(float x, float y, float z, uintptr_t face)
{
    g_dbgMove.x = x; g_dbgMove.y = y; g_dbgMove.z = z; g_dbgMove.face = face;
    InterlockedExchange(&g_dbgMove.pending, 1);
}

// ---- for grenades.cpp (game thread) ----
bool ActorsReady(uintptr_t pawn) { return pawn && InitOffsets() && FindLevelArrays(pawn); }
bool ActorAlive(uintptr_t a) { return a && Alive(a); }
bool ActorPos(uintptr_t a, float out[3]) { Vec3f v; if (!ActorLocation(a, v)) return false; out[0] = v.x; out[1] = v.y; out[2] = v.z; return true; }
bool ActorMoveTo(uintptr_t a, const float p[3]) { return MoveActor(a, { p[0], p[1], p[2] }, true); }
bool ActorMoveChecked(uintptr_t a, const float p[3]) { return MoveActor(a, { p[0], p[1], p[2] }, false); }

// Boneworks / Bonelab physical body-shove: walking/running into nearby Havok chunks/debris/crates
// imparts realistic momentum via EngineRBSetLinearVelocity so loose props roll/scatter cleanly out of the robot's legs.
void PullBodyShoveProps(uintptr_t pawn, const float pawnLoc[3], const float pawnVel[3], float radiusUU, float massScale)
{
    if (!pawn || BodyIsBruticus() || !g_cfg.physLocomotion || !g_cfg.physPushback || !g_brutNearN || EngineIsNetworkClient(pawn)) return;
    const float hSpd = sqrtf(pawnVel[0] * pawnVel[0] + pawnVel[1] * pawnVel[1]);
    if (hSpd < 75.0f) return;
    static DWORD s_shoveAt = 0;
    const DWORD now = GetTickCount();
    if (now - s_shoveAt < 55) return;
    const float ws = CameraWorldScale();
    const float maxPropR = BodyIsBruticus() ? (1.50f * ws) : (1.25f * ws);
    const float hitR = fmaxf(radiusUU, 24.0f) + 28.0f;
    const float dirX = pawnVel[0] / hSpd, dirY = pawnVel[1] / hSpd;
    bool shoved = false;
    for (int i = 0; i < g_brutNearN; ++i) {
        const BrutTarget& t = g_brutNear[i];
        if (t.kind != kBrutChunk || t.bRad > maxPropR) continue;
        if (g_handGrab[0].actor == t.actor || g_handGrab[1].actor == t.actor || IsRecentlyThrown(t.actor, 600)) continue;
        float dx = t.bOrig.x - pawnLoc[0], dy = t.bOrig.y - pawnLoc[1], dz = t.bOrig.z - pawnLoc[2];
        if (fabsf(dz) > 190.0f * fmaxf(massScale, 1.0f)) continue;
        float d2 = dx * dx + dy * dy;
        float thresh = hitR + fminf(t.bRad, 75.0f);
        if (d2 > thresh * thresh) continue;
        if (!Alive(t.actor) || IsActorAttachedToPawn(t.actor, pawn) || (BodyIsGrimlock() && IsExplosiveGrabCanister(t.actor))) continue;
        // Only push props ahead of or brushing the moving body
        float d = sqrtf(d2);
        if (d > 1.0f && (dx * dirX + dy * dirY) / d < -0.20f) continue;
        float pushSpd = fminf(hSpd * (1.15f + 0.25f * massScale), 1150.0f);
        float outX = d > 1.0f ? (0.65f * dirX + 0.35f * (dx / d)) : dirX;
        float outY = d > 1.0f ? (0.65f * dirY + 0.35f * (dy / d)) : dirY;
        float ol = sqrtf(outX * outX + outY * outY);
        if (ol > 1e-4f) { outX /= ol; outY /= ol; }
        Vec3f pv = { outX * pushSpd, outY * pushSpd, fminf(90.0f + hSpd * 0.22f, 260.0f) };
        if (uintptr_t rb = FindActorRBComp(t.actor)) {
            EngineRBWake(rb);
            float lv[3] = { pv.x, pv.y, pv.z };
            EngineRBSetLinearVelocity(rb, lv);
        } else {
            LaunchActor(t.actor, pv);
        }
        shoved = true;
    }
    if (shoved) {
        s_shoveAt = now;
        g_brutNearDirty = true;
    }
}
// nothing in the way from a to b (the world; pawns too with pawns set)
bool WorldLineClear(uintptr_t source, const float a[3], const float b[3], bool pawns)
{
    uintptr_t world = World();
    if (!world) return true;
    Vec3f from = { a[0], a[1], a[2] }, to = { b[0], b[1], b[2] }, extent = { 0, 0, 0 };
    return LineCheck()((void*)world, nullptr, nullptr, (void*)source, nullptr, &to, &from,
                                                   pawns ? 0x2287u : 0x2286u, &extent, nullptr, nullptr) != 0;
}
// the first thing on the line from a to b (the world and pawns, not source): its point and actor. false = nothing.
// (FCheckResult: Next, Actor, Location, Normal, Time...)
bool WorldLineHit(uintptr_t source, const float a[3], const float b[3], float hit[3], uintptr_t* actor, unsigned flags)
{
    uintptr_t world = World();
    if (!world) return false;
    alignas(16) uint8_t res[512] = {};
    Vec3f from = { a[0], a[1], a[2] }, to = { b[0], b[1], b[2] }, extent = { 0, 0, 0 };
    if (LineCheck()((void*)world, nullptr, res, (void*)source, nullptr, &to, &from, flags,
                                                &extent, nullptr, nullptr) != 0)
        return false;
    memcpy(hit, res + 8, 12);
    if (actor) memcpy(actor, res + 4, 4);
    return true;
}
// the first piece of the world on the line from a to b (not pawns): how far along it (0..1). false = nothing.
bool WorldWallHit(uintptr_t source, const float a[3], const float b[3], float* t, uintptr_t* actor)
{
    uintptr_t world = World();
    if (!world) return false;
    alignas(16) uint8_t res[512] = {};
    Vec3f from = { a[0], a[1], a[2] }, to = { b[0], b[1], b[2] }, extent = { 0, 0, 0 };
    if (LineCheck()((void*)world, nullptr, res, (void*)source, nullptr, &to, &from, 0x228BEu, &extent, nullptr, nullptr) != 0)
        return false;
    float h[3], d2 = 0, l2 = 0;
    memcpy(h, res + 8, 12);
    for (int k = 0; k < 3; k++) { d2 += (h[k] - a[k]) * (h[k] - a[k]); l2 += (b[k] - a[k]) * (b[k] - a[k]); }
    *t = l2 > 0 ? sqrtf(d2 / l2) : 0.0f;
    if (actor) memcpy(actor, res + 4, 4);
    return true;
}
// 3D world collision sweep for Half-Life: Alyx physical hand MoveAndSlide:
// Combines UE3 non-zero-extent swept box (simple/BSP collision) WITH a radius-padded zero-extent ray trace
// (per-poly StaticMesh walls where TFOC has bBlockNonZeroExtent=false!), returning the earlier hit's exact
// contact location, outward surface normal, parametric hit time 0..1, and hit actor.
static bool IsInvisibleWallHit(uintptr_t actor, uintptr_t comp, uintptr_t source)
{
    if (source && actor == source) return true;
    if (actor && source && IsLiveObject(actor) && IsLiveObject(source) && IsActorAttachedToPawn(actor, source))
        return true;
    if (comp && IsLiveObject(comp)) {
        if (g_off.hidden >= 0 && g_off.hiddenMask && (ReadU32(comp + g_off.hidden) & g_off.hiddenMask))
            return true;
        static int ownerNoSeeOff = -2, compScaleOff = -2, smAssetOff = -2;
        static uint32_t ownerNoSeeMask = 0;
        if (ownerNoSeeOff == -2) {
            ownerNoSeeOff = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &ownerNoSeeMask);
            compScaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
            smAssetOff = PropOffset("Engine.StaticMeshComponent.StaticMesh");
        }
        if (actor == source && ownerNoSeeOff > 0 && ownerNoSeeMask && (ReadU32(comp + ownerNoSeeOff) & ownerNoSeeMask))
            return true;
        if (compScaleOff > 0) {
            uint32_t su = ReadU32(comp + compScaleOff);
            float sv = 1.0f;
            memcpy(&sv, &su, 4);
            if (isfinite(sv) && sv < 0.01f) return true;
        }
        if (uintptr_t cc = ObjClass(comp)) {
            static std::unordered_map<uintptr_t, int> s_invisCompCls;   // 0=normal, 1=alwaysInvisPrim, 2=checkStaticMeshAsset, 3=brushComp
            int cKind = 0;
            auto cit = s_invisCompCls.find(cc);
            if (cit != s_invisCompCls.end()) {
                cKind = cit->second;
            } else {
                if (s_invisCompCls.size() > 4096) s_invisCompCls.clear();
                char ccn[96] = "";
                if (ObjName(cc, ccn, sizeof ccn)) {
                    if (strstr(ccn, "CylinderComponent") || strstr(ccn, "BoxComponent") ||
                        strstr(ccn, "SphereComponent") || strstr(ccn, "CapsuleComponent") ||
                        strstr(ccn, "DrawFrustum") || strstr(ccn, "Trigger"))
                        cKind = 1;
                    else if (strstr(ccn, "BrushComponent"))
                        cKind = 3;
                    else if (!strcmp(ccn, "StaticMeshComponent") || strstr(ccn, "StaticMeshComponent"))
                        cKind = 2;
                }
                s_invisCompCls[cc] = cKind;
            }
            if (cKind == 1) {
                // Keep Terrain/WorldInfo/Landscape solid; reject collision-only volumes/primitives on other actors
                if (!actor || !IsLiveObject(actor)) return true;
                uintptr_t ac = ObjClass(actor);
                char acn[96] = "";
                if (!ac || !ObjName(ac, acn, sizeof acn) ||
                    (!strstr(acn, "WorldInfo") && !strstr(acn, "Terrain") && !strstr(acn, "Landscape")))
                    return true;
            } else if (cKind == 3) {
                // Keep WorldInfo/Terrain/Landscape and solid world brushes/InterpActors climbable; reject Volume/Blocking/Trigger brushes below
                if (!actor || !IsLiveObject(actor)) return true;
            } else if (cKind == 2 && smAssetOff > 0) {
                if (!ReadU32(comp + smAssetOff)) return true;
            }
        }
    }
    if (!actor || !IsLiveObject(actor)) return false;
    if (source && IsLiveObject(source)) {
        static int oOwner = -2, oBase = -2, oCtrl = -2, oWep = -2;
        if (oOwner == -2) {
            oOwner = PropOffset("Engine.Actor.Owner");
            oBase = PropOffset("Engine.Actor.Base");
            oCtrl = PropOffset("Engine.Pawn.Controller");
            oWep = PropOffset("Engine.Pawn.weapon");
        }
        bool okO = false, okB = false;
        uintptr_t own = (oOwner >= 0) ? ReadU32(actor + oOwner, &okO) : 0;
        uintptr_t bas = (oBase >= 0) ? ReadU32(actor + oBase, &okB) : 0;
        uintptr_t ctrl = (oCtrl >= 0) ? ReadU32(source + oCtrl) : 0;
        uintptr_t wep = (oWep >= 0) ? ReadU32(source + oWep) : 0;
        if ((okO && (own == source || (ctrl && own == ctrl) || (wep && own == wep))) ||
            (okB && (bas == source || (ctrl && bas == ctrl) || (wep && bas == wep))))
            return true;
    }
    uintptr_t c = ObjClass(actor);
    if (!c) return false;
    static std::unordered_map<uintptr_t, int> s_invisCls;
    int kind = 0;   // 0=unknown, 1=alwaysInvisibleVolume, 2=neverSkipTerrainOrWorld, 3=checkHidden
    auto it = s_invisCls.find(c);
    if (it != s_invisCls.end()) {
        kind = it->second;
    } else {
        if (s_invisCls.size() > 4096) s_invisCls.clear();
        char cn[96] = "";
        kind = 3;
        if (ObjName(c, cn, sizeof cn)) {
            if (strstr(cn, "Volume") || strstr(cn, "Trigger") || strstr(cn, "Blocking") || strstr(cn, "Collision")) kind = 1;
            else if (strstr(cn, "WorldInfo") || strstr(cn, "Terrain") || strstr(cn, "Landscape") ||
                     strstr(cn, "Level")) kind = 2;
        }
        s_invisCls[c] = kind;
    }
    if (kind == 1) return true;
    if (kind == 2) return false;
    if (g_off.bHidden >= 0 && g_off.bHiddenMask && (ReadU32(actor + g_off.bHidden) & g_off.bHiddenMask)) return true;
    return false;
}

static bool WorldSweepEx(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                         float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor, bool skipVolumes,
                         bool includePawns = false)
{
    uintptr_t world = World();
    if (!world) return false;
    Vec3f from = { a[0], a[1], a[2] }, to = { b[0], b[1], b[2] };
    float d[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
    float l2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    float len = sqrtf(l2);
    float he = fmaxf(halfExtent, 0.0f);
    Vec3f dir = len > 1e-4f ? Vec3f{ d[0] / len, d[1] / len, d[2] / len } : Vec3f{ 1, 0, 0 };
    // 0x228BEu includes TRACE_Volumes (0x0008); strip TRACE_Volumes -> 0x228B6u for hands/projectiles/pickups
    // and ALSO step past UE3 BlockingVolumes (which set bWorldGeometry=1!) and bHidden collision barriers!
    const unsigned traceFlags = skipVolumes ? (includePawns ? 0x228B7u : 0x228B6u) : 0x228BEu;

    auto isSkipActor = [&](uintptr_t act, uintptr_t comp) -> bool {
        if (source && act && PullIsPawnAttachedOrHeld(act, source)) return true;
        if (!skipVolumes) return false;
        return IsInvisibleWallHit(act, comp, source);
    };

    auto parseHit = [&](const uint8_t res[512], float curOrigin[3], float fullFrom[3], float fullLen,
                        float rayLen, float padDist,
                        float outH[3], float outN[3], float& outT, uintptr_t& outA, uintptr_t& outC) -> int {
        // FCheckResult: +0 Next, +4 Actor, +8 Location (12B), +20 Normal (12B), +32 Time (4B), +48 Component (4B)
        float h[3] = {}, n[3] = {}, rt = -1.0f;
        memcpy(h, res + 8, 12);
        memcpy(n, res + 20, 12);
        memcpy(&rt, res + 32, 4);
        memcpy(&outA, res + 4, 4);
        memcpy(&outC, res + 0x30, 4);
        if (isSkipActor(outA, outC)) {
            memcpy(outH, h, 12);
            return -1;   // signal invisible wall -> step past!
        }
        float n2 = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
        if (isfinite(n2) && n2 > 0.25f && n2 < 4.0f) {
            float inv = 1.0f / sqrtf(n2);
            n[0] *= inv; n[1] *= inv; n[2] *= inv;
        } else if (fullLen > 1e-4f) {
            float inv = -1.0f / fullLen;
            n[0] = d[0] * inv; n[1] = d[1] * inv; n[2] = d[2] * inv;
        } else {
            n[0] = 0.0f; n[1] = 0.0f; n[2] = 1.0f;
        }
        float hitDist = 0.0f;
        if (fullLen > 1e-4f) {
            float hx = h[0] - fullFrom[0], hy = h[1] - fullFrom[1], hz = h[2] - fullFrom[2];
            hitDist = hx * dir.x + hy * dir.y + hz * dir.z;
            if (!isfinite(hitDist) || hitDist < 0.0f) {
                if (!isfinite(rt) || rt < 0.0f || rt > 1.0f) rt = 0.0f;
                float ox = curOrigin[0] - fullFrom[0], oy = curOrigin[1] - fullFrom[1], oz = curOrigin[2] - fullFrom[2];
                hitDist = (ox * dir.x + oy * dir.y + oz * dir.z) + rt * rayLen;
            }
        }
        if (padDist > 0.0f && fullLen > 1e-4f) {
            float dirDotN = fabsf(dir.x * n[0] + dir.y * n[1] + dir.z * n[2]);
            float stand = fminf(padDist / fmaxf(dirDotN, 0.45f), padDist * 1.65f);
            if (hitDist - stand >= fullLen) return 0;
            outT = fminf(fmaxf((hitDist - stand) / fullLen, 0.0f), 1.0f);
        } else {
            outT = fullLen > 1e-4f ? fminf(fmaxf(hitDist / fullLen, 0.0f), 1.0f) : 0.0f;
        }
        memcpy(outH, h, 12);
        memcpy(outN, n, 12);
        return 1;
    };

    bool bestOk = false;
    float bestH[3] = {}, bestN[3] = {}, bestT = 2.0f;
    uintptr_t bestA = 0;

    // 1) Non-zero-extent swept box (catches BSP / simple convex hulls)
    const float skipStep = fmaxf(he * 1.25f, 8.0f);
    if (he > 0.5f) {
        Vec3f curFrom = from;
        Vec3f extBox = { he, he, he };
        const int maxSteps = skipVolumes ? 8 : 4;
        for (int step = 0; step < maxSteps; ++step) {
            alignas(16) uint8_t resBox[512] = {};
            if (LineCheck()((void*)world, nullptr, resBox, (void*)source, nullptr, &to, &curFrom, traceFlags, &extBox, nullptr, nullptr) != 0)
                break;
            float curO[3] = { curFrom.x, curFrom.y, curFrom.z }, fO[3] = { from.x, from.y, from.z };
            float curLen = sqrtf((to.x - curFrom.x) * (to.x - curFrom.x) + (to.y - curFrom.y) * (to.y - curFrom.y) + (to.z - curFrom.z) * (to.z - curFrom.z));
            float rh[3] = {}, rn[3] = {}, rt = 1.0f;
            uintptr_t ra = 0, rc = 0;
            int st = parseHit(resBox, curO, fO, len, curLen, 0.0f, rh, rn, rt, ra, rc);
            if (st == 1) { bestH[0] = rh[0]; bestH[1] = rh[1]; bestH[2] = rh[2]; bestN[0] = rn[0]; bestN[1] = rn[1]; bestN[2] = rn[2]; bestT = rt; bestA = ra; bestOk = true; break; }
            if (st == 0) break;
            Vec3f nxt = { rh[0] + dir.x * skipStep, rh[1] + dir.y * skipStep, rh[2] + dir.z * skipStep };
            float rem = (to.x - nxt.x) * dir.x + (to.y - nxt.y) * dir.y + (to.z - nxt.z) * dir.z;
            if (rem <= 2.0f) break;
            curFrom = nxt;
        }
    }

    // 2) Radius-padded zero-extent ray trace (catches per-poly StaticMesh walls via TRACE_ComplexCollision 0x20000!)
    if (!(bestOk && bestT < 0.01f)) {
        Vec3f extZero = { 0.0f, 0.0f, 0.0f };
        Vec3f toPad = to;
        float extDist = 0.0f;
        if (he > 0.5f && len > 1e-4f) {
            extDist = he * (skipVolumes ? 1.15f : 1.65f);
            float maxD = (bestOk && bestT < 1.0f) ? (bestT * len + extDist) : (len + extDist);
            toPad = { from.x + dir.x * maxD, from.y + dir.y * maxD, from.z + dir.z * maxD };
        } else if (bestOk && bestT < 1.0f && len > 1e-4f) {
            float maxD = bestT * len;
            toPad = { from.x + dir.x * maxD, from.y + dir.y * maxD, from.z + dir.z * maxD };
        }
        Vec3f curFrom = from;
        const int maxSteps = skipVolumes ? 8 : 4;
        for (int step = 0; step < maxSteps; ++step) {
            alignas(16) uint8_t resRay[512] = {};
            if (LineCheck()((void*)world, nullptr, resRay, (void*)source, nullptr, &toPad, &curFrom, traceFlags, &extZero, nullptr, nullptr) != 0)
                break;
            float curO[3] = { curFrom.x, curFrom.y, curFrom.z }, fO[3] = { from.x, from.y, from.z };
            float curLen = sqrtf((toPad.x - curFrom.x) * (toPad.x - curFrom.x) + (toPad.y - curFrom.y) * (toPad.y - curFrom.y) + (toPad.z - curFrom.z) * (toPad.z - curFrom.z));
            float rh[3] = {}, rn[3] = {}, rt = 1.0f;
            uintptr_t ra = 0, rc = 0;
            int st = parseHit(resRay, curO, fO, len, curLen, he, rh, rn, rt, ra, rc);
            if (st == 1) {
                if (!bestOk || rt < bestT) {
                    bestOk = true;
                    memcpy(bestH, rh, 12);
                    memcpy(bestN, rn, 12);
                    bestT = rt;
                    bestA = ra;
                }
                break;
            }
            if (st == 0) break;
            Vec3f nxt = { rh[0] + dir.x * skipStep, rh[1] + dir.y * skipStep, rh[2] + dir.z * skipStep };
            float rem = (toPad.x - nxt.x) * dir.x + (toPad.y - nxt.y) * dir.y + (toPad.z - nxt.z) * dir.z;
            if (rem <= 2.0f) break;
            curFrom = nxt;
        }
    }

    if (!bestOk) return false;
    if (hitPos) memcpy(hitPos, bestH, 12);
    if (hitNormal) memcpy(hitNormal, bestN, 12);
    if (hitTime) *hitTime = bestT;
    if (actor) *actor = bestA;
    return true;
}

bool PullIsPawnAttachedOrHeld(uintptr_t actor, uintptr_t pawn)
{
    if (!actor) return false;
    if (pawn && (actor == pawn || IsActorAttachedToPawn(actor, pawn))) return true;
    for (int i = 0; i < 2; ++i) {
        if (g_handGrab[i].actor && actor == g_handGrab[i].actor) return true;
        if (g_handGrab[i].sourcePedestal && actor == g_handGrab[i].sourcePedestal) return true;
    }
    return false;
}

bool WorldWallSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                    float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor)
{
    return WorldSweepEx(source, a, b, halfExtent, hitPos, hitNormal, hitTime, actor, false);
}

bool WorldHandSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                    float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor)
{
    return WorldSweepEx(source, a, b, halfExtent, hitPos, hitNormal, hitTime, actor, true);
}

static bool WorldProjectileSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                                 float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor,
                                 bool includePawns)
{
    return WorldSweepEx(source, a, b, halfExtent, hitPos, hitNormal, hitTime, actor, true, includePawns);
}
bool HandWorldPose(uintptr_t pawn, int h, float pos[3], float fwd[3])
{
    float rel[3];
    return g_off.ready && HandWorld(pawn, h, pos, fwd, rel);
}
// every actor of the world's levels to fn (stops when fn returns false)
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx)
{
    uintptr_t world = World();
    uint32_t lv[2] = {};
    if (!world || g_off.worldLevels < 0 || !Read(world + g_off.worldLevels, lv, 8) || !lv[0] || lv[1] > 256) return;
    std::vector<uint32_t> levels(lv[1]), actors;
    if (!Read(lv[0], levels.data(), lv[1] * 4)) return;
    for (uint32_t level : levels) {
        uint32_t ar[2];
        if (!level || !Read(level + g_off.levelActors, ar, 8) || !ar[0] || ar[1] > 200000) continue;
        actors.resize(ar[1]);
        if (!Read(ar[0], actors.data(), ar[1] * 4)) continue;
        for (uint32_t a : actors)
            if (a && !fn(a, ctx)) return;
    }
}

bool PullIsPawnAttachedOrHeld(uintptr_t actor, uintptr_t pawn);

namespace {

struct RemotePropBind {
    uint64_t senderId = 0;
    uint32_t propId = 0;
    uintptr_t actor = 0;
    uintptr_t cls = 0;
    uint32_t name0 = 0;
    uint32_t name1 = 0;
    Vec3f home = {};
    int savedRate[3] = {};
    bool hasSavedRate = false;
    bool isFactory = false;
    bool isProxy = false;
    bool loggedSync = false;
    bool loggedSettled = false;
    uint8_t lastState = 0;
    uint8_t searchFailCount = 0;
    DWORD lastSearchAt = 0;
    DWORD settledAt = 0;
    uintptr_t pm = 0, pe = 0;
    bool pmDetached = false, peDetached = false;
    uint32_t pmAbsT0 = 0, pmAbsR0 = 0, pmAbsS0 = 0, peAbsT0 = 0, peAbsR0 = 0, peAbsS0 = 0;
    Vec3f pmTrans0 = {}, peTrans0 = {};
    int pmRot0[3] = {}, peRot0[3] = {};
    float pmScale0 = 1.0f, peScale0 = 1.0f;
    Vec3f pmScale3D0 = { 1, 1, 1 }, peScale3D0 = { 1, 1, 1 };
};
constexpr int kMaxRemotePropBinds = 32;
RemotePropBind g_remotePropBinds[kMaxRemotePropBinds];
uintptr_t g_remotePropWorld = 0;

int ActorRotationRateOffset()
{
    static int s_off = -2;
    if (s_off == -2) s_off = PropOffset("Engine.Actor.RotationRate");
    return s_off;
}

bool SameRemotePropActor(uintptr_t a, uintptr_t cls, uint32_t n0, uint32_t n1)
{
    return a && IsLiveObject(a) && ObjClass(a) == cls &&
           ReadU32(a + 0x04) == n0 && ReadU32(a + 0x18) == n1 && Alive(a);
}

bool IsLocalPropOwned(uintptr_t a)
{
    if (!a) return false;
    if (g_fly.actor == a) return true;
    if (FindPickupProp(a) != nullptr) return true;
    return g_handGrab[0].actor == a || g_handGrab[1].actor == a;
}

bool IsRemotePropCandidate(uintptr_t a, bool physX)
{
    char an[160] = "", cn[128] = "";
    uintptr_t cls = ObjClass(a);
    const bool hasCls = cls && ObjName(cls, cn, sizeof cn);
    if (!physX) {
        if (ObjName(a, an, sizeof an) && (strstr(an, "Pickup") || strstr(an, "Dropped"))) return true;
        if (!hasCls) return false;
        return strstr(cn, "KActor") || strstr(cn, "PhysicsActor") || strstr(cn, "SpawnedChunk") || strstr(cn, "FracturedStaticMeshPart") ||
               strstr(cn, "TnThrowable") || strstr(cn, "StaticMeshActor") || strstr(cn, "InterpActor") ||
               strstr(cn, "SkeletalMeshActor") || strstr(cn, "Destructible") || strstr(cn, "KAsset");
    }
    if (!hasCls) return false;
    return strstr(cn, "KActor") || strstr(cn, "PhysicsActor") || strstr(cn, "SpawnedChunk") || strstr(cn, "FracturedStaticMeshPart") ||
           strstr(cn, "TnThrowable") || strstr(cn, "RigidBody") || strstr(cn, "RB_") || strstr(cn, "KAsset");
}

uintptr_t FindLocalActorForRemoteProp(const VrNetPropPkt& pkt)
{
    if (uintptr_t chunkAct = BodyFindArmorChunkByPropId(pkt.propId)) {
        if (IsLiveObject(chunkAct) && Alive(chunkAct) && !IsLocalPropOwned(chunkAct)) return chunkAct;
    }
    if (g_off.worldLevels < 0 || g_off.levelActors < 0) return 0;
    uintptr_t world = World();
    uint32_t lv[2] = {};
    if (!world || !Read(world + g_off.worldLevels, lv, 8) || !lv[0] || lv[1] == 0 || lv[1] > 64) return 0;
    uint32_t levels[64] = {};
    if (!Read(lv[0], levels, lv[1] * 4)) return 0;

    const bool physX = (pkt.flags & kVrPropPhysX) != 0;
    uintptr_t bestClassMatch = 0;
    float bestD2 = physX ? (1200.0f * 1200.0f) : (400.0f * 400.0f);

    for (uint32_t l = 0; l < lv[1]; ++l) {
        uintptr_t level = levels[l];
        if (!level) continue;
        uint32_t ar[2] = {};
        if (!Read(level + g_off.levelActors, ar, 8) || !ar[0] || ar[1] == 0 || ar[1] > 200000) continue;
        uint32_t* actors = (uint32_t*)ar[0];
        for (uint32_t i = 0; i < ar[1]; ++i) {
            uintptr_t a = actors[i];
            if (!a || !IsLiveObject(a) || !Alive(a) || IsLocalPropOwned(a)) continue;
            if (!IsRemotePropCandidate(a, physX)) continue;
            uint32_t pid = 0, ch = 0;
            ComputePropIds(a, pid, ch);
            if (pid == pkt.propId) return a;
            if (pkt.classHash && ch == pkt.classHash) {
                Vec3f loc = {};
                if (ActorLocation(a, loc)) {
                    float dx = loc.x - pkt.home[0], dy = loc.y - pkt.home[1], dz = loc.z - pkt.home[2];
                    float d2h = dx * dx + dy * dy + dz * dz;
                    float px = loc.x - pkt.pos[0], py = loc.y - pkt.pos[1], pz = loc.z - pkt.pos[2];
                    float d2p = px * px + py * py + pz * pz;
                    float d2 = d2h < d2p ? d2h : d2p;
                    if (d2 < bestD2) { bestD2 = d2; bestClassMatch = a; }
                }
            }
        }
    }
    return bestClassMatch;
}

void RestoreRemotePropBind(RemotePropBind& b, bool moveHome)
{
    if (SameRemotePropActor(b.actor, b.cls, b.name0, b.name1)) {
        if (b.isProxy) {
            EngineDestroyActor(b.actor);
            Log("pullnet: destroyed debris proxy %08X (id=%08X)", (unsigned)b.actor, b.propId);
        } else {
            const int rrOff = ActorRotationRateOffset();
            if (b.hasSavedRate && rrOff >= 0) {
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(b.actor + rrOff), b.savedRate, 12, nullptr);
            }
            if (moveHome && b.isFactory) {
                if (b.pmDetached && b.pm) {
                    RestoreDetachedCompState(b.pm, b.pmAbsT0, b.pmAbsR0, b.pmAbsS0, b.pmTrans0, b.pmRot0, b.pmScale0, b.pmScale3D0);
                }
                if (b.peDetached && b.pe) {
                    RestoreDetachedCompState(b.pe, b.peAbsT0, b.peAbsR0, b.peAbsS0, b.peTrans0, b.peRot0, b.peScale0, b.peScale3D0);
                }
                MoveActor(b.actor, b.home, true);
            }
            if (b.loggedSync) {
                Log("pullnet: reset remote prop %08X (id=%08X) to home %.0f %.0f %.0f",
                    (unsigned)b.actor, b.propId, b.home.x, b.home.y, b.home.z);
            }
        }
    }
    b = {};
}

}   // namespace

uintptr_t PullWorld() { return World(); }

void PullLaunchArmorChunk(uintptr_t actor, uintptr_t bossPawn, const float pos[3], const float vel[3], const float angVel[3], bool publishNet)
{
    if (!actor || !pos || !vel || !angVel) return;
    Vec3f p = { pos[0], pos[1], pos[2] };
    Vec3f v = { vel[0], vel[1], vel[2] };
    Vec3f av = { angVel[0], angVel[1], angVel[2] };
    float s = 1.0f;
    static int oScale = -2;
    if (oScale == -2) oScale = PropOffset("Engine.Actor.DrawScale");
    if (oScale >= 0) {
        float ds = 0.0f;
        if (Read(actor + oScale, &ds, 4) && std::isfinite(ds) && ds > 1.0f && ds < 5.0f) s = ds;
    }
    RegisterThrown(actor, 0, kBrutChunk, false, false, false, { 34.0f * s, 34.0f * s, 22.0f * s }, {},
                   p, v, av, 205.0f, false, bossPawn, publishNet);
    for (auto& th : g_thrown) {
        if (th.actor == actor) { th.bounces = 1; break; }
    }
    g_brutNearDirty = true;
}

bool PullIsActorHeldLiveEnemy(uintptr_t actor)
{
    if (!actor) return false;
    for (int h = 0; h < 2; ++h) {
        const auto& gr = g_handGrab[h];
        if (gr.actor == actor && gr.kind == kBrutEnemy && !gr.isRagdoll && !gr.grabAnimFN) {
            return true;
        }
    }
    return false;
}

bool PullEnsureLevelArrays(uintptr_t anyLevelActor)
{
    if (!anyLevelActor || !IsLiveObject(anyLevelActor)) return false;
    if (!g_off.ready && !InitOffsets()) return false;
    if (g_off.worldLevels >= 0 && g_off.levelActors >= 0) return true;
    return FindLevelArrays(anyLevelActor);
}

void PullApplyRemoteProps()
{
    __try {
        uintptr_t world = World();
        if (world != g_remotePropWorld) {
            for (auto& b : g_remotePropBinds) b = {};
            g_remotePropWorld = world;
        }
        bool anyBound = false;
        for (const auto& b : g_remotePropBinds) if (b.senderId || b.actor) { anyBound = true; break; }
        if (!NetHasRemoteProps()) {
            if (anyBound) for (auto& b : g_remotePropBinds) RestoreRemotePropBind(b, true);
            return;
        }
        // Ensure offsets & level arrays are initialized even in PC -flat mode where CameraFirstPersonPawn() is 0!
        if (!g_off.ready) InitOffsets();
        if (g_off.ready && (g_off.worldLevels < 0 || g_off.levelActors < 0)) {
            uintptr_t ctxObj = CameraPlayerPawn();
            if (!ctxObj || !IsLiveObject(ctxObj)) ctxObj = CameraPlayerController();
            if (ctxObj && IsLiveObject(ctxObj)) FindLevelArrays(ctxObj);
        }
        NetRemoteProp list[32];
        int nr = NetGetRemoteProps(list, 32);
        DWORD now = GetTickCount();

        for (auto& b : g_remotePropBinds) {
            if (!b.senderId) continue;
            bool alive = false;
            for (int i = 0; i < nr; ++i) {
                if (list[i].curr.senderId == b.senderId && list[i].curr.propId == b.propId) { alive = true; break; }
            }
            if (!alive) RestoreRemotePropBind(b, true);
        }

        const int rrOff = ActorRotationRateOffset();
        for (int i = 0; i < nr; ++i) {
            const NetRemoteProp& rp = list[i];
            const VrNetPropPkt& pkt = rp.curr;
            if ((pkt.propId & 0xFF000000u) == 0xB7000000u && BossModeLocalIsBoss()) continue;
            if (pkt.state == kVrPropBreak) {
                static uint32_t s_brokenIds[32] = {};
                static int s_brokenNext = 0;
                bool alreadyBroken = false;
                for (int k = 0; k < 32; ++k) if (s_brokenIds[k] == pkt.propId) { alreadyBroken = true; break; }
                if (!alreadyBroken) {
                    s_brokenIds[s_brokenNext++ & 31] = pkt.propId;
                    uintptr_t targetD = FindLocalActorForRemoteProp(pkt);
                    if (targetD && IsLiveObject(targetD) && Alive(targetD)) {
                        uintptr_t ctxPawn = CameraPlayerPawn();
                        float zeroMom[3] = { 0.0f, 0.0f, 0.0f };
                        EngineTakeDamage(targetD, ctxPawn ? PawnController(ctxPawn) : 0, ctxPawn,
                                         TargetHitComponent(targetD, kBrutDestruct), pkt.pos, zeroMom, 2500.0f, 0);
                        Log("pullnet: synced remote destructible break on %08X (id=%08X)", (unsigned)targetD, pkt.propId);
                    }
                }
                continue;
            }
            int slot = -1, freeSlot = -1;
            for (int k = 0; k < kMaxRemotePropBinds; ++k) {
                if (g_remotePropBinds[k].senderId == pkt.senderId && g_remotePropBinds[k].propId == pkt.propId) { slot = k; break; }
                if (!g_remotePropBinds[k].senderId && freeSlot < 0) freeSlot = k;
            }
            if (slot < 0) {
                if (freeSlot < 0 || pkt.state == kVrPropReset) continue;
                slot = freeSlot;
                g_remotePropBinds[slot] = {};
                g_remotePropBinds[slot].senderId = pkt.senderId;
                g_remotePropBinds[slot].propId = pkt.propId;
                g_remotePropBinds[slot].home = { pkt.home[0], pkt.home[1], pkt.home[2] };
                g_remotePropBinds[slot].isFactory = (pkt.flags & kVrPropFactory) != 0;
            }
            RemotePropBind& b = g_remotePropBinds[slot];
            if (b.actor && !SameRemotePropActor(b.actor, b.cls, b.name0, b.name1)) {
                b.actor = 0; b.cls = 0; b.name0 = 0; b.name1 = 0; b.hasSavedRate = false;
            }
            if (!b.actor && pkt.state != kVrPropReset) {
                const DWORD searchIntervalMs = (b.searchFailCount >= 4) ? 3500u : (b.searchFailCount >= 1 ? 1500u : 500u);
                if (b.lastSearchAt && now - b.lastSearchAt < searchIntervalMs) continue;
                b.lastSearchAt = now;
                uintptr_t a = FindLocalActorForRemoteProp(pkt);
                bool spawnedProxy = false;
                if (!a && (pkt.state == kVrPropHeld || pkt.state == kVrPropThrown || pkt.state == kVrPropFly) &&
                    !(pkt.flags & kVrPropFactory) && (pkt.propId & 0xFF000000u) != 0xB7000000u) {
                    uintptr_t ctxPawn = CameraPlayerPawn();
                    if (ctxPawn && IsLiveObject(ctxPawn)) {
                        int rotInit[3] = { (int)(uint16_t)pkt.rot[0], (int)(uint16_t)pkt.rot[1], (int)(uint16_t)pkt.rot[2] };
                        char meshNm[96] = "";
                        a = EngineSpawnPropProxyByMesh(ctxPawn, pkt.meshPathHash, pkt.meshKind, pkt.pos, rotInit,
                                                       pkt.scale3D, pkt.boundsRad, meshNm, sizeof meshNm);
                        if (a && IsLiveObject(a)) {
                            spawnedProxy = true;
                            Log("pullnet: spawned exact-mesh client proxy %08X (id=%08X mesh='%s' hash=%08X kind=%u scale=%.2f,%.2f,%.2f) at %.0f %.0f %.0f",
                                (unsigned)a, pkt.propId, meshNm[0] ? meshNm : "fallback", pkt.meshPathHash,
                                (unsigned)pkt.meshKind, pkt.scale3D[0], pkt.scale3D[1], pkt.scale3D[2],
                                pkt.pos[0], pkt.pos[1], pkt.pos[2]);
                        }
                    }
                }
                if (!a) {
                    if (b.searchFailCount < 255) ++b.searchFailCount;
                    continue;
                }
                b.searchFailCount = 0;
                b.actor = a;
                b.cls = ObjClass(a);
                b.name0 = ReadU32(a + 0x04);
                b.name1 = ReadU32(a + 0x18);
                b.home = { pkt.home[0], pkt.home[1], pkt.home[2] };
                b.isFactory = (pkt.flags & kVrPropFactory) != 0;
                b.isProxy = spawnedProxy;
                b.settledAt = 0;
            }
            if (!b.actor || IsLocalPropOwned(b.actor)) continue;

            if (pkt.state == kVrPropReset || ((pkt.flags & kVrPropFactory) && FactoryEmpty(b.actor))) {
                RestoreRemotePropBind(b, true);
                continue;
            }
            if (b.isProxy && pkt.state == kVrPropSettled) {
                if (!b.settledAt) b.settledAt = now;
                else if (now - b.settledAt > 6000u) {
                    RestoreRemotePropBind(b, false);
                    continue;
                }
            } else {
                b.settledAt = 0;
            }

            Vec3f tgtPos = { pkt.pos[0], pkt.pos[1], pkt.pos[2] };
            if (pkt.state != kVrPropSettled && rp.currTick > rp.prevTick) {
                DWORD span = rp.currTick - rp.prevTick;
                if (span > 5 && span < 400) {
                    float alpha = fminf(fmaxf((float)(now - rp.currTick) / (float)span, 0.0f), 1.0f);
                    tgtPos.x = rp.prev.pos[0] + (pkt.pos[0] - rp.prev.pos[0]) * alpha;
                    tgtPos.y = rp.prev.pos[1] + (pkt.pos[1] - rp.prev.pos[1]) * alpha;
                    tgtPos.z = rp.prev.pos[2] + (pkt.pos[2] - rp.prev.pos[2]) * alpha;
                }
            }
            if (pkt.state == kVrPropThrown && now > rp.currTick) {
                float extraSec = fminf((float)(now - rp.currTick) * 0.001f, 0.10f);
                tgtPos.x += pkt.vel[0] * extraSec;
                tgtPos.y += pkt.vel[1] * extraSec;
                tgtPos.z += pkt.vel[2] * extraSec;
            }

            if ((pkt.flags & kVrPropPhysX) && !b.isProxy) {
                uintptr_t rbComp = FindActorRBComp(b.actor);
                if (rbComp) {
                    EngineRBWake(rbComp);
                    EngineRBSetGravityFactor(rbComp, pkt.state == kVrPropHeld ? 0.0f : 1.0f, false);
                    EngineRBSetPosition(rbComp, &tgtPos.x);
                    int r32[3] = { (int)(uint16_t)pkt.rot[0], (int)(uint16_t)pkt.rot[1], (int)(uint16_t)pkt.rot[2] };
                    float qRot[4] = {};
                    Mat3ToQuat(RotatorToMat(r32[0], r32[1], r32[2]), qRot);
                    EngineRBSetRotation(rbComp, qRot);
                    if (pkt.state == kVrPropSettled) {
                        float z[3] = { 0, 0, 0 };
                        EngineRBSetLinearVelocity(rbComp, z);
                    } else {
                        float v[3] = { pkt.vel[0], pkt.vel[1], pkt.vel[2] };
                        EngineRBSetLinearVelocity(rbComp, v);
                    }
                } else {
                    MoveActor(b.actor, tgtPos, true);
                }
            } else {
                if (((pkt.flags & kVrPropZeroRotRate) || pkt.state >= kVrPropHeld) && rrOff >= 0) {
                    if (!b.hasSavedRate && Read(b.actor + rrOff, b.savedRate, 12)) b.hasSavedRate = true;
                    if (b.hasSavedRate) {
                        int zRot[3] = { 0, 0, 0 };
                        WriteProcessMemory(GetCurrentProcess(), (LPVOID)(b.actor + rrOff), zRot, 12, nullptr);
                    }
                }
                int rot32[3] = { (int)(uint16_t)pkt.rot[0], (int)(uint16_t)pkt.rot[1], (int)(uint16_t)pkt.rot[2] };
                Vec3f curLoc = {};
                int curRot[3] = {};
                ActorLocation(b.actor, curLoc);
                ReadActorRot(b.actor, curRot);
                const float d2 = (curLoc.x - tgtPos.x) * (curLoc.x - tgtPos.x) +
                                 (curLoc.y - tgtPos.y) * (curLoc.y - tgtPos.y) +
                                 (curLoc.z - tgtPos.z) * (curLoc.z - tgtPos.z);
                const bool sameRot = ((curRot[0] & 0xFFFF) == rot32[0] && (curRot[1] & 0xFFFF) == rot32[1] && (curRot[2] & 0xFFFF) == rot32[2]);
                if (pkt.state != kVrPropSettled || d2 > 0.25f || !sameRot) {
                    uintptr_t bm = (b.isFactory && g_off.baseMesh >= 0) ? ReadU32(b.actor + g_off.baseMesh) : 0;
                    if (bm && (!IsLiveObject(bm) || !ObjClass(bm))) bm = 0;
                    if (b.isFactory && bm) {
                        uintptr_t pm = (g_off.pickupMesh >= 0) ? ReadU32(b.actor + g_off.pickupMesh) : 0;
                        uintptr_t pe = (g_off.pickupEffect >= 0) ? ReadU32(b.actor + g_off.pickupEffect) : 0;
                        if (pm && (!IsLiveObject(pm) || !ObjClass(pm))) pm = 0;
                        if (pe && (!IsLiveObject(pe) || !ObjClass(pe))) pe = 0;
                        if (!pm && pe) pm = pe;
                        if (pm && !b.pmDetached && g_off.absT >= 0 && g_off.translation >= 0) {
                            b.pm = pm; b.pmDetached = true;
                            b.pmAbsT0 = ReadU32(pm + g_off.absT);
                            ReadVec(pm + g_off.translation, b.pmTrans0);
                            if (g_off.absR >= 0 && g_off.compRot >= 0) {
                                b.pmAbsR0 = ReadU32(pm + g_off.absR);
                                Read(pm + g_off.compRot, b.pmRot0, sizeof b.pmRot0);
                            }
                            if (g_off.absS >= 0) b.pmAbsS0 = ReadU32(pm + g_off.absS);
                            b.pmScale0 = (g_off.compScale >= 0) ? *(float*)(pm + g_off.compScale) : 1.0f;
                            if (!(b.pmScale0 > 1e-4f && b.pmScale0 < 1000.0f)) b.pmScale0 = 1.0f;
                            if (g_off.compScale3D >= 0) ReadVec(pm + g_off.compScale3D, b.pmScale3D0);
                            else b.pmScale3D0 = { 1, 1, 1 };
                        }
                        if (pe && pe != pm && !b.peDetached && g_off.absT >= 0 && g_off.translation >= 0) {
                            b.pe = pe; b.peDetached = true;
                            b.peAbsT0 = ReadU32(pe + g_off.absT);
                            ReadVec(pe + g_off.translation, b.peTrans0);
                            if (g_off.absR >= 0 && g_off.compRot >= 0) {
                                b.peAbsR0 = ReadU32(pe + g_off.absR);
                                Read(pe + g_off.compRot, b.peRot0, sizeof b.peRot0);
                            }
                            if (g_off.absS >= 0) b.peAbsS0 = ReadU32(pe + g_off.absS);
                            b.peScale0 = (g_off.compScale >= 0) ? *(float*)(pe + g_off.compScale) : 1.0f;
                            if (!(b.peScale0 > 1e-4f && b.peScale0 < 1000.0f)) b.peScale0 = 1.0f;
                            if (g_off.compScale3D >= 0) ReadVec(pe + g_off.compScale3D, b.peScale3D0);
                            else b.peScale3D0 = { 1, 1, 1 };
                        }
                        if (b.pmDetached || b.peDetached) {
                            if (b.pmDetached) WritePickupMeshPos(b.pm, tgtPos, rot32);
                            if (b.peDetached) WritePickupMeshPos(b.pe, tgtPos, rot32);
                            RefreshDetachedMeshTransform(b.actor, b.home);
                        } else {
                            WriteActorRot(b.actor, rot32);
                            MoveActor(b.actor, tgtPos, true);
                        }
                    } else {
                        WriteActorRot(b.actor, rot32);
                        MoveActor(b.actor, tgtPos, true);
                    }
                }
            }

            if (!b.loggedSync) {
                b.loggedSync = true;
                Log("pullnet: synced remote prop %08X (id=%08X state=%u) -> %.0f %.0f %.0f",
                    (unsigned)b.actor, pkt.propId, pkt.state, tgtPos.x, tgtPos.y, tgtPos.z);
            }
            if (pkt.state == kVrPropSettled && !b.loggedSettled) {
                b.loggedSettled = true;
                Log("pullnet: remote prop %08X settled at %.0f %.0f %.0f",
                    (unsigned)b.actor, pkt.pos[0], pkt.pos[1], pkt.pos[2]);
            }
            b.lastState = pkt.state;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void PullOnWorldUnload()
{
    g_target = 0;
    g_fly = {};
    g_impale = {};
    g_prevValid = false;
    g_points[0] = g_points[1] = false;
    g_handGrab[0] = {}; g_handGrab[1] = {};
    ReconcileSuppressedGrabAI();
    g_canGrabProp[0] = g_canGrabProp[1] = false;
    SetSharedHeldPose(0, false, nullptr, nullptr, 0.0f);
    SetSharedHeldPose(1, false, nullptr, nullptr, 0.0f);
    SetSharedHoverHint(0, kHintNone, {}, {}, 0.0f);
    SetSharedHoverHint(1, kHintNone, {}, {}, 0.0f);
    ClearDeferredColRestoreAll();
    g_brutChunkPull = {};
    g_brutChunkMarkActor = 0;
    for (auto& th : g_thrown) th = {};
    for (auto& pp : g_pickupProps) pp = {};
    g_count = 0;
    g_brutNearN = 0;
    g_round = {};
    for (auto& st : g_stores) st = 0;
    for (auto& b : g_remotePropBinds) b = {};
}
