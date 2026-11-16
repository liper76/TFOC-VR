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
#include <math.h>
#include <unordered_map>

void VRBuzz(int hand, float amplitude, float seconds);   // vr.cpp
bool VRHandFree(int hand);
void* CameraLineCheckOrig();                              // camera.cpp: the unhooked line check                               // vr.cpp: the hand holds nothing (robot form)

namespace {

struct Vec3f { float x, y, z; };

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
    int location, deleteMe, comps, bounds, hidden, pickupHidden;
    uint32_t deleteMeMask, hiddenMask, pickupHiddenMask;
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
    if (g_off.ready) return true;
    if (g_off.failed) return false;
    g_exe = (uintptr_t)GetModuleHandleW(nullptr);
    g_off.location = PropOffset("Engine.Actor.Location");
    g_off.deleteMe = PropOffset("Engine.Actor.bDeleteMe", &g_off.deleteMeMask);
    g_off.comps = PropOffset("Engine.Actor.Components");
    g_off.bounds = PropOffset("Engine.PrimitiveComponent.Bounds");
    g_off.hidden = PropOffset("Engine.PrimitiveComponent.HiddenGame", &g_off.hiddenMask);
    g_off.pickupHidden = PropOffset("Engine.PickupFactory.bPickupHidden", &g_off.pickupHiddenMask);
    if (g_off.location < 0 || g_off.comps < 0 || g_off.bounds < 0) {
        g_off.failed = true;
        Log("pull: actor offsets not found - no pulling");
        return false;
    }
    g_off.ready = true;
    Log("pull: Location +0x%X, Components +0x%X, Bounds +0x%X, bPickupHidden +0x%X/%X", g_off.location, g_off.comps,
        g_off.bounds, g_off.pickupHidden, g_off.pickupHiddenMask);
    return true;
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

// what a class is for the pull (cached): 0 no pickup, 1 factory, 2 dropped item; | 4 a weapon; 8 the Teletraan-1
// store (no pickup: StoreInUse)
std::unordered_map<uintptr_t, int> g_classKind;
int KindOfClass(uintptr_t c)
{
    if (!c) return 0;
    auto it = g_classKind.find(c);
    if (it != g_classKind.end()) return it->second;
    char name[128] = {};
    int kind = 0;
    if (ObjName(c, name, sizeof name) && strstr(name, "TnInteractStore")) kind = 8;
    else if (ObjName(c, name, sizeof name) && !strstr(name, "AudioLog")) {
        if (strstr(name, "PickupFactory")) kind = 1;
        else if (strstr(name, "DroppedPickup")) kind = 2;
        if (kind && strstr(name, "Weapon")) kind |= 4;
    }
    g_classKind[c] = kind;
    return kind;
}

// The same by the object's class id (UObject +0x14, low 13 bits: engine.cpp), read straight from the actor: the
// scan's actors come from the levels' live actor arrays this same update, and a ReadProcessMemory call per actor
// (~2 us, ~25000 actors) was a hitch. -1: not known yet.
int8_t g_kindById[0x2000];
bool g_kindByIdInit;
int KindOf(uintptr_t actor)
{
    if (!g_kindByIdInit) { memset(g_kindById, -1, sizeof g_kindById); g_kindByIdInit = true; }
    uint32_t id = *(volatile uint32_t*)(actor + 0x14) & 0x1FFF;
    if (g_kindById[id] < 0) g_kindById[id] = (int8_t)KindOfClass(ObjClass(actor));
    return g_kindById[id];
}

bool Alive(uintptr_t a)
{
    bool ok = false;
    uint32_t v = g_off.deleteMe >= 0 ? ReadU32(a + g_off.deleteMe, &ok) : 0;
    if (g_off.deleteMe >= 0 && (!ok || (v & g_off.deleteMeMask))) return false;
    return ObjClass(a) != 0;
}

bool ActorLocation(uintptr_t a, Vec3f& v) { return ReadVec(a + g_off.location, v); }

// a factory whose item was taken hides it (bPickupHidden)
bool FactoryEmpty(uintptr_t a)
{
    if (g_off.pickupHidden < 0) return false;
    bool ok = false;
    uint32_t v = ReadU32(a + g_off.pickupHidden, &ok);
    return ok && (v & g_off.pickupHiddenMask);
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
    for (int i = 0; i < n; i++) {
        char cn[96];
        if (!comps[i] || !ClassName(comps[i], cn, sizeof cn) || !strstr(cn, "MeshComponent")) continue;
        bool ok = false;
        if (g_off.hidden >= 0 && (ReadU32(comps[i] + g_off.hidden, &ok) & g_off.hiddenMask)) continue;
        float b[7];   // FBoxSphereBounds (world): origin, extent, radius
        if (!Read(comps[i] + g_off.bounds, b, sizeof b)) continue;
        Vec3f d = { b[0] - loc.x, b[1] - loc.y, b[2] - loc.z };
        if (b[6] > 1.0f && d.x * d.x + d.y * d.y + d.z * d.z < 300.0f * 300.0f) {
            if (radius) *radius = fminf(b[6], 150.0f);
            return d;
        }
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

bool LineClear(uintptr_t source, const Vec3f& from, const Vec3f& to)
{
    uintptr_t world = World();
    if (!world || !g_cfg.pullTrace) return true;
    Vec3f extent = { 0, 0, 0 };
    return LineCheck()((void*)world, nullptr, nullptr, (void*)source, nullptr, &to, &from, 0x2286,
                                                   &extent, nullptr, nullptr) != 0;
}

struct Pickup { uintptr_t actor; Vec3f loc, aim; bool factory, weapon; };   // aim: the drawn item
volatile long g_grabNow;         // vr.cpp: the pointing hand's grip was squeezed - pull now
volatile long g_grabHand = -1;   // the hand whose grip that was
volatile bool g_points[2];       // each free hand points at a pickup now
DWORD g_interactUntil;           // a pulled pickup arrived: the interact button is held until then
Pickup g_list[64];
int g_count;

uintptr_t g_target;          // pickup the pointing hand (g_hand) points at
DWORD g_targetAt;            // last time it was pointed at (the flick may turn the hand away)
float g_prevRel[3];
bool g_prevValid;
int g_hand = -1;             // the hand that points (0 left, 1 right; -1: none is free)
LARGE_INTEGER g_prevT;
float g_vel[3];              // hand velocity relative to the pawn (world axes, Unreal units/s), smoothed
bool g_debugAim, g_debugFlick;

struct Flight { uintptr_t actor; Vec3f from, home, landing, drawn; bool factory, weapon; int hand; float t, duration; DWORD landedAt, retryAt; bool landed; } g_fly;

// The scan of all levels' actors for pickups goes in slices of kScanSlice actors per camera update (a round over
// ~25000 actors); a round done, its list replaces the last one. log: the whole round at once, listed.
const uint32_t kScanSlice = 6000;
struct { uint32_t level, actor; Pickup list[64]; int n; } g_round;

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

void Scan(bool log)
{
    uintptr_t world = World();
    uint32_t lv[2] = {};
    if (!world || !Read(world + g_off.worldLevels, lv, 8) || !lv[0] || lv[1] > 256) { g_count = 0; g_round = {}; return; }
    static uint32_t lastLevels;   // (levels streamed in or out: class ids may have been given to other classes)
    if (lv[1] != lastLevels) {
        lastLevels = lv[1];
        g_kindByIdInit = false;
        g_classKind.clear();
        for (auto& s : g_stores) s = 0;
    }
    std::vector<uint32_t> levels(lv[1]);
    if (!Read(lv[0], levels.data(), lv[1] * 4)) { g_count = 0; g_round = {}; return; }
    if (log) g_round = {};
    uint32_t budget = log ? 0xFFFFFFFF : kScanSlice;
    std::vector<uint32_t> actors;
    int& n = g_round.n;
    for (; g_round.level < lv[1] && budget; g_round.level++, g_round.actor = 0) {
        uint32_t level = levels[g_round.level], ar[2];
        if (!level || !Read(level + g_off.levelActors, ar, 8) || !ar[0] || ar[1] > 200000) continue;
        if (g_round.actor >= ar[1]) continue;
        uint32_t take = std::min(ar[1] - g_round.actor, budget);
        actors.resize(take);
        if (!Read(ar[0] + g_round.actor * 4, actors.data(), take * 4)) continue;
        budget -= take;
        g_round.actor += take;
        if (g_round.actor < ar[1]) g_round.level--;   // (this level goes on in the next slice)
        for (uint32_t a : actors) {
            if (!a || n >= 64) continue;
            int kind = KindOf(a);
            if (!kind) continue;
            if (kind & 8) { NoteStore(a); continue; }
            bool factory = (kind & 3) == 1;
            if (factory && FactoryEmpty(a) && g_fly.actor != a) continue;   // taken (empty)
            if (!Alive(a)) continue;
            Pickup& p = g_round.list[n];
            p.actor = a;
            if (!ActorLocation(a, p.loc)) continue;
            Vec3f off = DrawnOffset(a);
            p.aim = { p.loc.x + off.x, p.loc.y + off.y, p.loc.z + off.z };
            p.factory = factory;
            p.weapon = (kind & 4) != 0;
            n++;
            if (log) {
                char cn[96] = "?";
                ClassName(a, cn, sizeof cn);
                Log("pull: %s %08X at %.0f %.0f %.0f", cn, a, p.loc.x, p.loc.y, p.loc.z);
            }
        }
    }
    if (g_round.level < lv[1]) return;   // (the round goes on)
    memcpy(g_list, g_round.list, sizeof g_list);
    g_count = n;
    if (log) Log("pull: %d pickups in %u levels", n, lv[1]);
    g_round = {};
}

bool Listed(uintptr_t a)
{
    for (int i = 0; i < g_count; i++) if (g_list[i].actor == a) return true;
    return false;
}

void StartFlight(int i)
{
    const Pickup& p = g_list[i];
    g_fly = {};
    if (!ActorLocation(p.actor, g_fly.from)) return;
    g_fly.actor = p.actor;
    g_fly.home = g_fly.from;
    g_fly.factory = p.factory;
    g_fly.weapon = p.weapon;
    g_fly.hand = g_hand;
    g_fly.drawn = DrawnOffset(p.actor);
    g_target = 0;
    VRBuzz(g_hand < 0 ? 0 : g_hand, 0.6f, 0.08f);
    Log("pull: pulling %08X (%s) to hand %d, drawn %.0f %.0f %.0f from its base", p.actor,
        p.factory ? "factory" : "dropped", g_hand, g_fly.drawn.x, g_fly.drawn.y, g_fly.drawn.z);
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

// where the pulled item goes: just in front of the palm, the drawn item (not the actor's base) in it
bool PalmTarget(uintptr_t pawn, int h, Vec3f& out)
{
    float hp[3], hf[3], hr[3];
    if (h < 0 || !HandWorld(pawn, h, hp, hf, hr)) return false;
    out = { hp[0] + hf[0] * 10.0f - g_fly.drawn.x, hp[1] + hf[1] * 10.0f - g_fly.drawn.y, hp[2] + hf[2] * 10.0f - g_fly.drawn.z };
    return true;
}

void Fly(uintptr_t pawn, float dt, DWORD now)
{
    if (!g_fly.actor) return;
    // the actor may be gone (a dropped item picked up and destroyed)
    if (!Alive(g_fly.actor)) { g_fly.actor = 0; return; }
    Vec3f to;
    if (!ActorLocation(pawn, to)) return;
    if (!g_fly.landed) {
        // it flies smoothly into the hand that pulled it (following the hand), then is taken (the last step puts it
        // on the pawn, which touches it)
        Vec3f aim = to;
        PalmTarget(pawn, g_fly.hand, aim);
        float dist = sqrtf((aim.x - g_fly.from.x) * (aim.x - g_fly.from.x) + (aim.y - g_fly.from.y) * (aim.y - g_fly.from.y) +
                           (aim.z - g_fly.from.z) * (aim.z - g_fly.from.z));
        if (g_fly.t == 0.0f) g_fly.duration = 0.25f + fminf(dist / 6000.0f, 0.3f);   // quick: it is taken on arrival
        // the interact button is held from the last part of the flight on: the game takes a weapon (and the ammo of a
        // crate: "hold X") when it touches
        if (g_cfg.pullAutoTake && g_fly.t > 0.6f) g_interactUntil = now + 1500;
        g_fly.t = fminf(g_fly.t + dt / g_fly.duration, 1.0f);
        float t = g_fly.t, s = t * t * t * (t * (t * 6 - 15) + 10);   // smootherstep: eases out of its place and into the hand
        float arc = t < 0.7f ? sinf(t / 0.7f * 3.14159265f) : 0.0f;  // a low arc, gone well before the hand
        Vec3f p = { g_fly.from.x + (aim.x - g_fly.from.x) * s, g_fly.from.y + (aim.y - g_fly.from.y) * s,
                    g_fly.from.z + (aim.z - g_fly.from.z) * s + arc * fminf(dist * 0.05f, 35.0f) };
        if (t < 1.0f) MoveActor(g_fly.actor, p, true);
        else {
            // into the pawn without the checks (with them the engine pushes it out), then the pawn's own move (with
            // the checks, to where it is) finds the touch: the game takes it
            MoveActor(g_fly.actor, to, true);
            MoveActor(pawn, to, false);
            g_fly.landing = to;
            g_fly.landed = true;
            g_fly.landedAt = now;
            VRBuzz(g_fly.hand < 0 ? 0 : g_fly.hand, 0.4f, 0.05f);
            if (g_cfg.pullAutoTake) g_interactUntil = now + 1500;
        }
    } else {
        // not taken (full health / ammo, a weapon not swapped): back to its place after a while, not left floating
        bool taken = g_fly.factory ? FactoryEmpty(g_fly.actor) : !Listed(g_fly.actor);
        DWORD wait = g_fly.weapon ? 2000 : 1000;
        if (!taken && now - g_fly.landedAt < wait) {
            // a crate or health not taken (yet): the touch is tried again, and meanwhile it stays in the hand - not
            // inside the body. (Weapons stay on the pawn: the held interact button takes what it touches.)
            Vec3f palm;
            if (g_fly.factory && !g_fly.weapon && PalmTarget(pawn, g_fly.hand, palm)) {
                if (now - g_fly.retryAt > 150) {
                    g_fly.retryAt = now;
                    MoveActor(g_fly.actor, to, true);
                    MoveActor(pawn, to, false);
                }
                if (!FactoryEmpty(g_fly.actor)) MoveActor(g_fly.actor, palm, true);
            }
            float dx = g_fly.landing.x - to.x, dy = g_fly.landing.y - to.y;
            if (dx * dx + dy * dy < 450.0f * 450.0f) return;
        }
        if (taken && g_fly.factory && now - g_fly.landedAt < 300) return;
        if (g_fly.factory) MoveActor(g_fly.actor, g_fly.home, true);
        Log("pull: landed, %s%s", taken ? "taken" : "not taken", g_fly.factory ? ", factory moved back" : "");
        g_fly.actor = 0;
    }
}

// the pickup closest to a hand's pointing ray, not through walls (-1: none)
int PointedPickup(uintptr_t pawn, const float pos[3], const float fwd[3])
{
    float range = g_cfg.pullRange * g_cfg.worldScale, cone = cosf(g_cfg.pullConeDeg * 0.0174533f);
    int best = -1;
    float bestCos = cone;
    for (int i = 0; i < g_count; i++) {
        Vec3f l = g_list[i].aim;
        float d[3] = { l.x - pos[0], l.y - pos[1], l.z - pos[2] };
        float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len < 80.0f || len > range) continue;
        float c = (d[0] * fwd[0] + d[1] * fwd[1] + d[2] * fwd[2]) / len;
        if (c > bestCos) { bestCos = c; best = i; }
    }
    // the line from the hand to (just short of) the pickup must be free (its own collision is not a wall)
    if (best >= 0) {
        Vec3f l = g_list[best].aim;
        Vec3f from = { pos[0], pos[1], pos[2] };
        float d[3] = { l.x - pos[0], l.y - pos[1], l.z - pos[2] };
        float len = fmaxf(sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), 1.0f);
        float k = fmaxf(len - 70.0f, 0.0f) / len;
        Vec3f to = { pos[0] + d[0] * k, pos[1] + d[1] * k, pos[2] + d[2] * k + 20.0f };
        if (!LineClear(pawn, from, to)) best = -1;
    }
    return best;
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

    // hand velocity relative to the pawn (walking does not count)
    if (g_prevValid && dt > 0) {
        float d[3], len2 = 0;
        for (int k = 0; k < 3; k++) { d[k] = (rel[k] - g_prevRel[k]) / dt; len2 += (rel[k] - g_prevRel[k]) * (rel[k] - g_prevRel[k]); }
        if (len2 < 100.0f * 100.0f) {   // (a snap turn jumps)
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
            float d[3] = { l.x - pos[0], l.y - pos[1], l.z - pos[2] };
            float yaw = remainderf((atan2f(d[1], d[0]) - atan2f(fwd[1], fwd[0])) * 57.29578f, 360.0f);
            Vec3f from = { pos[0], pos[1], pos[2] };
            Log("pull:   %08X %.1f m, %.0f deg to the right, line %s", g_list[i].actor,
                sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) / g_cfg.worldScale, yaw, LineClear(pawn, from, l) ? "clear" : "blocked");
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
        float d[3] = { l.x - pos[0], l.y - pos[1], l.z - pos[2] };
        float len = fmaxf(sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), 1.0f);
        float away = -(g_vel[0] * d[0] + g_vel[1] * d[1] + g_vel[2] * d[2]) / len / g_cfg.worldScale;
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

// game thread, once per frame; pawn = first-person player pawn (0 = none)
void PullUpdate(uintptr_t pawn)
{
    DWORD now = GetTickCount();
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    float dt = g_prevT.QuadPart ? fminf((float)(t.QuadPart - g_prevT.QuadPart) / f.QuadPart, 0.1f) : 0.0f;
    g_prevT = t;
    long dbg = InterlockedExchange(&g_debugPull, 0);
    if (InterlockedExchange(&g_dbgMove.pending, 0)) DebugMove(pawn);   // debug navigation (tp / step / goto)
    if (!pawn || !InitOffsets() || !FindLevelArrays(pawn)) {
        g_target = 0; g_fly.actor = 0; g_prevValid = false; g_points[0] = g_points[1] = false;
        if (dbg) Log("pull: not running (pull %d, pawn %08X)", g_cfg.pull, (unsigned)pawn);
        return;
    }
    Scan(dbg == 1);   // (the next slice, each update)
    if (!g_cfg.pull) {   // (the scan still finds the stores)
        g_target = 0; g_fly.actor = 0; g_prevValid = false; g_points[0] = g_points[1] = false;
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
}

// VR input: hand h's grip was just squeezed - true (and the pickup flies) when that hand points at one
bool PullGrab(int h)
{
    if (h < 0 || h > 1 || g_fly.actor || !(g_points[h] || (h == g_hand && g_target))) return false;
    g_grabHand = h;
    g_grabNow = 1;
    return true;
}

bool PullWantInteract() { return GetTickCount() < g_interactUntil; }

// The pickup a squeeze of the pointing hand's grip would pull (game thread, after PullUpdate): the centre of what is
// drawn and its radius, Unreal units - vr.cpp marks it with a dot.
bool PullMarkWorld(float centre[3], float& radius)
{
    if (!g_cfg.pull || !g_cfg.pullMark || !g_target || g_fly.actor || g_hand < 0 || !g_off.ready) return false;
    Vec3f loc;
    if (!ActorLocation(g_target, loc)) return false;
    Vec3f off = DrawnOffset(g_target, &radius);
    centre[0] = loc.x + off.x; centre[1] = loc.y + off.y; centre[2] = loc.z + off.z;
    return true;
}

// 1 = log the pickups, 2 = pull the nearest, 4 = log where the pointing hand points, 5 = a flick now
// A Teletraan-1 store is in use (any thread).
bool StoreInUse()
{
    static uintptr_t told;
    for (uintptr_t s : g_stores) {
        if (!s) continue;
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
        if (!s) continue;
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
    if (LineCheck()((void*)world, nullptr, res, (void*)source, nullptr, &to, &from, 0x2286u, &extent, nullptr, nullptr) != 0)
        return false;
    float h[3], d2 = 0, l2 = 0;
    memcpy(h, res + 8, 12);
    for (int k = 0; k < 3; k++) { d2 += (h[k] - a[k]) * (h[k] - a[k]); l2 += (b[k] - a[k]) * (b[k] - a[k]); }
    *t = l2 > 0 ? sqrtf(d2 / l2) : 0.0f;
    if (actor) memcpy(actor, res + 4, 4);
    return true;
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
