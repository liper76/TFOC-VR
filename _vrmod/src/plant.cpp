// [VR] PlantByHand: the det-pack plant (chapter IV, "Plant a Det-Pack on the Tomb Cave In") by hand. The game's
// TnInteractDetpack shows a white ghost of the det-pack on the wall and plants it on the use button (X) within 3 m,
// facing it. Here, once the player is within PlantNear metres of an armed one, its place goes to vr.cpp
// (VRSetPlantSite, in the headset's local space): the ghost stays on the wall, the det-pack itself floats by the
// player in the lower view (vr.cpp: PlantBombAt, a pulsing ring about it) - the game's own det-pack, the one its plant
// shows (the site's AttachedMeshes[1]; PlantGameMesh), carried there with absolute translation, rotation and scale,
// shrunk to PlantBombSize metres across by the player and grown to its own size and turn on the last stretch to the
// ghost. Taken with a grip and let go within PlantSnap metres of the ghost, it is put on its place exactly and the mod
// holds X for the game, the game's walk to its spot held where the player stands and its distance / angle conditions
// off - the game's own plant plays from there, the det-pack held on the wall through it till the game hides it at the
// explosion. The plain grip-use (X) is off while one is near, so the plant cannot happen from afar.
#include "common.h"
#include <math.h>
#include <string.h>
#include <unordered_map>
#include <unordered_set>

namespace {

int g_offDisabled = -1;
uint32_t g_maskDisabled = 0;
int g_offBaseMesh = -1;
int g_offAttached = -1;

int DisabledOff() { return g_offDisabled >= 0 ? g_offDisabled : 0x2E0; }
uint32_t DisabledMask() { return (g_offDisabled >= 0 && g_maskDisabled) ? g_maskDisabled : 2u; }
int BaseMeshOff() { return g_offBaseMesh >= 0 ? g_offBaseMesh : 0x2E4; }
int AttachedOff() { return g_offAttached >= 0 ? g_offAttached : 0x2E8; }

enum { kMaxSites = 64 };
struct Site { uintptr_t actor; float home[3]; bool done; DWORD doneAt; bool natOk; float nat[16]; };   // (nat: [1]'s own LocalToWorld)
Site g_sites[kMaxSites];
int g_nSites;
DWORD g_scanAt;

int g_cur = -1;          // the site near the player
volatile LONG g_blockUse;
volatile DWORD g_xStart;
volatile DWORD g_xUntil;

struct {
    bool ready;
    int hiddenGame; uint32_t hiddenMask;
    int bHidden; uint32_t bHiddenMask;
    int absT; uint32_t absTMask; int absR; uint32_t absRMask; int absS; uint32_t absSMask;
    int translation, rotation, bounds, sceneInfo, scale, l2w;
    int reattach; uint32_t reattachMask;
} g_off;

bool Offsets()
{
    if (g_off.ready) return true;
    static DWORD s_tryAt = 0;
    DWORD now = GetTickCount();
    if (s_tryAt && now - s_tryAt < 3000) return false;
    s_tryAt = now ? now : 1;
    g_offDisabled = PropOffset("TransGame.TnInteractBase._Disabled", &g_maskDisabled);
    g_offBaseMesh = PropOffset("TransGame.TnInteractBase.BaseMesh");
    g_offAttached = PropOffset("TransGame.TnInteractBase.AttachedMeshes");
    g_off.hiddenGame = PropOffset("Engine.PrimitiveComponent.HiddenGame", &g_off.hiddenMask);
    g_off.bHidden = PropOffset("Engine.Actor.bHidden", &g_off.bHiddenMask);
    g_off.absT = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &g_off.absTMask);
    g_off.absR = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &g_off.absRMask);
    g_off.absS = PropOffset("Engine.PrimitiveComponent.AbsoluteScale", &g_off.absSMask);
    g_off.translation = PropOffset("Engine.PrimitiveComponent.Translation");
    g_off.rotation = PropOffset("Engine.PrimitiveComponent.Rotation");
    g_off.bounds = PropOffset("Engine.PrimitiveComponent.Bounds");
    g_off.sceneInfo = PropOffset("Engine.PrimitiveComponent.SceneInfo");
    g_off.scale = PropOffset("Engine.PrimitiveComponent.Scale");
    g_off.l2w = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    g_off.reattach = PropOffset("Engine.ActorComponent.bNeedsReattach", &g_off.reattachMask);
    g_off.ready = g_off.hiddenGame >= 0 && g_off.absT >= 0;   // (none yet at the title menu: again later)
    Log("plant: HiddenGame +0x%X mask %X, bHidden +0x%X mask %X; Absolute +0x%X/%X +0x%X/%X, Translation +0x%X, Rotation +0x%X, "
        "Bounds +0x%X, SceneInfo +0x%X, Scale +0x%X, LocalToWorld +0x%X, bNeedsReattach +0x%X/%X", g_off.hiddenGame, g_off.hiddenMask,
        g_off.bHidden, g_off.bHiddenMask, g_off.absT, g_off.absTMask, g_off.absR, g_off.absRMask, g_off.translation, g_off.rotation,
        g_off.bounds, g_off.sceneInfo, g_off.scale, g_off.l2w, g_off.reattach, g_off.reattachMask);
    return g_off.ready;
}

struct DetClsEntry { uint32_t name04; bool match; };
static std::unordered_map<uintptr_t, DetClsEntry> g_detClsCache;

bool IsDetpack(uintptr_t a)
{
    uintptr_t c = ObjClass(a);
    if (!c) return false;
    uint32_t n04 = ReadU32(c + 4);
    auto it = g_detClsCache.find(c);
    if (it != g_detClsCache.end() && it->second.name04 == n04) return it->second.match;
    if (g_detClsCache.size() > 4096) g_detClsCache.clear();
    char n[96] = {};
    bool match = ObjName(c, n, sizeof n) && strstr(n, "TnInteractDetpack") != nullptr;
    g_detClsCache[c] = { n04, match };
    return match;
}

uintptr_t Ghost(uintptr_t actor)
{
    bool ok = true;
    uintptr_t data = ReadU32(actor + AttachedOff(), &ok);
    uint32_t num = ReadU32(actor + AttachedOff() + 4);
    if (!ok || !data || num < 1 || num > 16) return 0;
    uintptr_t ghost = ReadU32(data, &ok);
    return ok ? ghost : 0;
}

// the game would plant it now: enabled, the ghost shown (or active _UseableInteract candidate fallback)
bool Armed(const Site& s, uintptr_t candidate = 0, bool* outGhostMissing = nullptr)
{
    if (outGhostMissing) *outGhostMissing = false;
    bool ok = true;
    if (!ActorAlive(s.actor) || !IsDetpack(s.actor)) return false;
    if ((ReadU32(s.actor + DisabledOff(), &ok) & DisabledMask()) || !ok) return false;
    if (g_off.bHidden >= 0 && g_off.bHiddenMask && (ReadU32(s.actor + g_off.bHidden) & g_off.bHiddenMask)) return false;
    uintptr_t ghost = Ghost(s.actor);
    if (ghost && g_off.hiddenGame >= 0 && !(ReadU32(ghost + g_off.hiddenGame) & g_off.hiddenMask)) return true;
    if (candidate && s.actor == candidate) {
        if (outGhostMissing) *outGhostMissing = true;
        return true;
    }
    return false;
}

int NoteDetpackActor(uintptr_t a, bool priority = false)
{
    if (!a || !IsDetpack(a) || !ActorAlive(a)) return -1;
    int free = -1;
    for (int i = 0; i < g_nSites; i++) {
        if (g_sites[i].actor == a) return i;
        if (g_sites[i].actor && (!ActorAlive(g_sites[i].actor) || !IsDetpack(g_sites[i].actor))) {
            if (g_cur == i) g_cur = -1;
            g_sites[i].actor = 0;
        }
        if (!g_sites[i].actor && free < 0) free = i;
    }
    if (free < 0 && g_nSites < kMaxSites) free = g_nSites++;
    if (free < 0 && priority) {
        for (int i = 0; i < g_nSites; i++) {
            if (i != g_cur && g_sites[i].done) { free = i; break; }
        }
        if (free < 0) free = (g_cur == 0 && g_nSites > 1) ? 1 : 0;
    }
    if (free < 0) return -1;
    Site& s = g_sites[free];
    s = {};
    s.actor = a;
    ActorPos(a, s.home);
    Log("plant: det-pack site %08X at %.0f %.0f %.0f (%s)", (unsigned)a, s.home[0], s.home[1], s.home[2],
        priority ? "candidate" : "shared scan");
    return free;
}

float Dist(const float a[3], const float b[3])
{
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return sqrtf(x * x + y * y + z * z);
}

// an Unreal rotator (pitch, yaw, roll, 65536 = a turn) as the three axes it turns X, Y, Z to (columns of m)
void RotAxes(const int r[3], float m[3][3])
{
    const float k = 6.2831853f / 65536.0f;
    float sp = sinf(r[0] * k), cp = cosf(r[0] * k), sy = sinf(r[1] * k), cy = cosf(r[1] * k), sr = sinf(r[2] * k), cr = cosf(r[2] * k);
    float x[3] = { cp * cy, cp * sy, sp };
    float y[3] = { sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp };
    float z[3] = { -(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp };
    for (int i = 0; i < 3; i++) { m[i][0] = x[i]; m[i][1] = y[i]; m[i][2] = z[i]; }
}

// the rotator that turns X to fwd with Z as near up as it goes
void RotFrom(const float f[3], const float u[3], int r[3])
{
    const float k = 65536.0f / 6.2831853f;
    float yaw = atan2f(f[1], f[0]), pitch = atan2f(f[2], sqrtf(f[0] * f[0] + f[1] * f[1]));
    float sy = sinf(yaw), cy = cosf(yaw), sp = sinf(pitch), cp = cosf(pitch);
    float y0[3] = { -sy, cy, 0 }, z0[3] = { -sp * cy, -sp * sy, cp };
    float roll = atan2f(u[0] * y0[0] + u[1] * y0[1] + u[2] * y0[2], u[0] * z0[0] + u[1] * z0[1] + u[2] * z0[2]);
    r[0] = (int)(pitch * k); r[1] = (int)(yaw * k); r[2] = (int)(roll * k);
}

// The game's det-pack, shown by the player: the site's AttachedMeshes[1] (SkeletalMeshComponent, AP_DetPack_SKEL, the
// tan plate with the purple Decepticon mark and two pods) - the one the game's plant shows. It hangs on the BaseMesh's
// FX_Socket: natively on the wall exactly at the ghost, hidden; the plant attaches it to the user's WeaponSocket_Melee (in
// VR the right hand), swaps it back to the wall and hides it at the explosion. The BaseMesh (the same mesh's hidden anim
// parent: a dark box from where the player sees it) stays hidden on its spot. Carried with absolute translation, rotation
// and scale: shrunk to PlantBombSize by the player, turned to show them the side the wall shows them, grown and turned to
// its own place on the last stretch; put there, it is held there through the game's plant (in the hand otherwise) till
// the game hides it. Its fields as the game had them are put back after. (No [1]: the BaseMesh itself, its place the
// ghost's, the ghost pinned - it hangs on the BaseMesh.)
const float kOwnAcross = 0.65f;   // metres: the det-pack as the game draws it (at the BaseMesh's own scale)
struct {
    uintptr_t actor, mesh;
    bool base;           // the BaseMesh (no AttachedMeshes[1])
    float home[3];
    uint32_t absT, absR, absS;
    float trans[3];
    int rot[3];
    float scale0;        // its own Scale (put back after)
    float s3d;           // its Scale3D (x)
    float shrink;        // its size by the player, of its own (PlantBombSize)
    float across;        // metres: its own size
    float spot[3];       // its own place: where it is carried to
    float ax[3], az[3];  // its axes there
    int nrot[3];         // its turn there
    float nscale;        // its world scale there
    float cx[3], cz[3];  // its axes there in the wall's frame (into the wall, right, up)
    // (the BaseMesh: the ghost hangs on it - pinned where the game has it while the det-pack is the player's)
    uintptr_t ghost;
    uint32_t gAbsT, gAbsR, gAbsS;
    float gTrans[3];
    int gRot[3];
    bool on;             // shown by the player (floating, in a hand)
    DWORD placedAt;      // put on its place: held there, the use held for the game
    DWORD pressAt;       // the use held again (once, 2.5 s on)
    DWORD gameAt;        // the game took it (attached it to the player's hand): held there till the game hides it
    bool sawPawn;        // saw it attached to TnPlayerPawn before returning to the site
    bool holdDone;       // walk target / use conditions restored already for this placement
    uint32_t owner;      // its Owner as last seen (the site's; the player's once the game took it)
} g_show;

bool ShowFields()
{
    return g_off.hiddenGame >= 0 && g_off.absT >= 0 && g_off.absR >= 0 && g_off.absS >= 0 && g_off.translation >= 0 &&
           g_off.rotation >= 0 && g_off.scale >= 0 && g_off.l2w >= 0;
}

uintptr_t SceneInfo(uintptr_t c) { return g_off.sceneInfo >= 0 ? ReadU32(c + g_off.sceneInfo) : 0; }

float Len3(const float* v) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
float Dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void Cross3(const float* a, const float* b, float* o) { o[0] = a[1] * b[2] - a[2] * b[1]; o[1] = a[2] * b[0] - a[0] * b[2]; o[2] = a[0] * b[1] - a[1] * b[0]; }

bool OwnMesh(uintptr_t m, uintptr_t actor)
{
    char cls[64] = {};
    return m && IsLiveObject(m) && ObjName(ObjClass(m), cls, sizeof cls) && strstr(cls, "MeshComponent") && ReadU32(m + 0x3C) == actor;
}

// AttachedMeshes[1] (the array's entries are 8 bytes: the component, a word)
uintptr_t Real(uintptr_t actor)
{
    bool ok = true;
    uintptr_t data = ReadU32(actor + AttachedOff(), &ok);
    uint32_t num = ReadU32(actor + AttachedOff() + 4);
    if (!ok || !data || num < 2 || num > 16) return 0;
    uintptr_t m = ReadU32(data + 8, &ok);
    return ok && OwnMesh(m, actor) ? m : 0;
}

bool StillOurs() { return g_show.mesh && ActorAlive(g_show.actor) && ReadU32(g_show.mesh + 0x3C) == g_show.actor; }

// still the site's AttachedMeshes[1], whoever it is attached to now (the game's plant attaches it to the player's hand)
bool Kept()
{
    if (!g_show.mesh || !ActorAlive(g_show.actor)) return false;
    bool ok = true;
    uintptr_t data = ReadU32(g_show.actor + AttachedOff(), &ok);
    uint32_t num = ReadU32(g_show.actor + AttachedOff() + 4);
    if (!ok || !data || num < 2 || num > 16) return g_show.mesh == ReadU32(g_show.actor + BaseMeshOff());
    if (ReadU32(data + 8, &ok) != g_show.mesh || !ok) return g_show.mesh == ReadU32(g_show.actor + BaseMeshOff());
    char cls[64] = {};
    return ObjName(ObjClass(g_show.mesh), cls, sizeof cls) && strstr(cls, "MeshComponent");
}

void PinGhost()
{
    uintptr_t g = g_show.ghost;
    if (!g) return;
    *(volatile uint32_t*)(g + g_off.absT) = ReadU32(g + g_off.absT) | g_off.absTMask;
    *(volatile uint32_t*)(g + g_off.absR) = ReadU32(g + g_off.absR) | g_off.absRMask;
    *(volatile uint32_t*)(g + g_off.absS) = ReadU32(g + g_off.absS) | g_off.absSMask;
    memcpy((void*)(g + g_off.translation), g_show.spot, sizeof g_show.spot);
    memcpy((void*)(g + g_off.rotation), g_show.nrot, sizeof g_show.nrot);
}

// The game walks the player to the site's origin (DesiredLocationOffset 0 0 0: L03a 2.4 m back from the wall) and turns
// them to its yaw for its plant, and takes the use only within 3 m of it, facing it (WithinDistance 300, WithinAngle
// 45). Put on its place by hand, the plant is the player's from where they stand: the walk's target held at their place,
// 5 uu ahead of them, at their own yaw (as the levers', lever.cpp), and the two conditions off till the plant is over.
struct {
    uintptr_t actor;
    float loc[3];
    int yaw;
    uintptr_t cond[6];
    uint32_t condWord[6];
    int nCond;
} g_hold;

std::unordered_set<uintptr_t> g_neutralizedDetpacks;

void HoldEnd(const char* why)
{
    if (!g_hold.actor) return;
    static const int loc = PropOffset("TransGame.TnInteractBase.DesiredLocationOffset");
    static const int rot = PropOffset("TransGame.TnInteractBase.DesiredRotationOffset");
    static uint32_t mask;
    static const int dis = PropOffset("TransGame.TnInteractCondition.bDisabled", &mask);
    if (ActorAlive(g_hold.actor)) {
        memcpy((void*)(g_hold.actor + loc), g_hold.loc, sizeof g_hold.loc);
        *(volatile int*)(g_hold.actor + rot + 4) = g_hold.yaw;
        for (int i = 0; i < g_hold.nCond; i++) {
            if (g_hold.cond[i] && IsLiveObject(g_hold.cond[i])) {
                *(volatile uint32_t*)(g_hold.cond[i] + dis) =
                    (ReadU32(g_hold.cond[i] + dis) & ~mask) | (g_hold.condWord[i] & mask);
            }
        }
        Log("plant: the site's own walk target and use conditions back (%s)", why);
    }
    g_hold = {};
}

void HoldUpdate(uintptr_t actor, uintptr_t pawn)
{
    static const int loc = PropOffset("TransGame.TnInteractBase.DesiredLocationOffset");
    static const int rot = PropOffset("TransGame.TnInteractBase.DesiredRotationOffset");
    static const int users = PropOffset("TransGame.TnInteractBase.Users");
    static const int conds = PropOffset("TransGame.TnInteractBase.UseConditions");
    static uint32_t mask;
    static const int dis = PropOffset("TransGame.TnInteractCondition.bDisabled", &mask);
    static const int rotation = PropOffset("Engine.Actor.Rotation");
    if (loc < 0 || rot < 0 || users < 0 || conds < 0 || dis < 0 || !mask || rotation < 0) {
        static bool told;
        if (!told) Log("plant: no walk target / use conditions to hold (%d %d %d %d %d/%X %d)", loc, rot, users, conds, dis, mask, rotation);
        told = true;
        return;
    }
    if (!pawn) return;
    if (g_hold.actor != actor) {
        HoldEnd("another site");
        g_hold.actor = actor;
        memcpy(g_hold.loc, (void*)(actor + loc), sizeof g_hold.loc);
        g_hold.yaw = (int)ReadU32(actor + rot + 4);
        uintptr_t data = ReadU32(actor + conds);
        uint32_t num = ReadU32(actor + conds + 4);
        char names[160] = {};
        for (uint32_t i = 0; data && i < num && i < 16 && g_hold.nCond < 6; i++) {
            uintptr_t c = ReadU32(data + i * 4);
            char cls[64] = {};
            if (!c || !ObjName(ObjClass(c), cls, sizeof cls) || (!strstr(cls, "WithinDistance") && !strstr(cls, "WithinAngle"))) continue;
            g_hold.cond[g_hold.nCond] = c;
            g_hold.condWord[g_hold.nCond] = ReadU32(c + dis);
            *(volatile uint32_t*)(c + dis) = g_hold.condWord[g_hold.nCond] | mask;
            g_hold.nCond++;
            strncat_s(names, cls, _TRUNCATE);
            strncat_s(names, " ", _TRUNCATE);
        }
        Log("plant: the use conditions off till the plant is over: %s(bDisabled +0x%X/%X)", names, dis, mask);
    }
    // Neutralize UE3 adjust-to-interact actions on TnInteractDetpack so Boneworks tight hitbox / wall trim never stalls the plant!
    if (!g_neutralizedDetpacks.count(actor)) {
        if (g_neutralizedDetpacks.size() > 64) g_neutralizedDetpacks.clear();
        g_neutralizedDetpacks.insert(actor);
        static int offInterActs = -2, offSeqActs = -2;
        static int offAdjDur = -2, offAdjZ = -2, offAdjSpd = -2;
        static uint32_t maskAdjZ = 0;
        if (offInterActs == -2) {
            offInterActs = PropOffset("TransGame.TnInteractBase.InteractActions");
            offSeqActs   = PropOffset("TransGame.TnInteractActionSequence.Actions");
            offAdjDur    = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.Duration");
            offAdjZ      = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.AdjustZ", &maskAdjZ);
            offAdjSpd    = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.DesiredSpeed");
        }
        auto patchFloat = [](uintptr_t obj, int off, float val) {
            if (off < 0) return false;
            return WriteProcessMemory(GetCurrentProcess(), (void*)(obj + off), &val, sizeof val, nullptr) != 0;
        };
        auto ownedByActor = [&](uintptr_t obj) {
            for (int depth = 0; obj && depth < 5; ++depth) { if (obj == actor) return true; obj = ObjOuter(obj); }
            return false;
        };
        std::unordered_set<uintptr_t> vis;
        unsigned pa = 0;
        auto patchObj = [&](auto&& self, uintptr_t obj, int depth) -> void {
            if (!obj || depth > 4 || !vis.insert(obj).second) return;
            uintptr_t c = ObjClass(obj);
            char cn[96] = {};
            if (!c || !ObjName(c, cn, sizeof cn)) return;
            if (!strcmp(cn, "TnInteractActionAdjustUserToInteractLocation")) {
                patchFloat(obj, offAdjDur, 0.001f);
                patchFloat(obj, offAdjSpd, 0.0f);
                if (offAdjZ >= 0 && maskAdjZ) {
                    bool okZ = false;
                    uint32_t zw = ReadU32(obj + offAdjZ, &okZ) & ~maskAdjZ;
                    if (okZ) WriteProcessMemory(GetCurrentProcess(), (void*)(obj + offAdjZ), &zw, sizeof zw, nullptr);
                }
                pa++;
            } else if (!strcmp(cn, "TnInteractActionSequence") && offSeqActs >= 0) {
                uint32_t sd = ReadU32(obj + offSeqActs), sn = ReadU32(obj + offSeqActs + 4);
                for (uint32_t j = 0; sd && j < sn && j < 24; ++j) {
                    uintptr_t sub = ReadU32(sd + j * 4);
                    if (sub) self(self, sub, depth + 1);
                }
            }
        };
        if (offInterActs >= 0) {
            uint32_t id = ReadU32(actor + offInterActs), in = ReadU32(actor + offInterActs + 4);
            for (uint32_t i = 0; id && i < in && i < 16; ++i) {
                uintptr_t act = ReadU32(id + i * 4);
                if (act) patchObj(patchObj, act, 0);
            }
        }
        if (pa == 0) {
            for (uint32_t off = 0x30; off < 0x380; off += 4) {
                uintptr_t cand = ReadU32(actor + off);
                if (cand >= 0x10000 && !(cand & 3) && ownedByActor(ObjOuter(cand))) patchObj(patchObj, cand, 0);
            }
        }
        Log("plant: neutralized %u adjust actions on det-pack %08X", pa, (unsigned)actor);
    }
    if (ReadU32(actor + users + 4)) return;   // (the game has it: its walk's target stays)
    float at[3], p[3];
    if (!ActorPos(actor, at) || !ActorPos(pawn, p)) return;
    int siteYaw = (int)ReadU32(actor + rotation + 4), pawnYaw = (int)ReadU32(pawn + rotation + 4);
    float a = (siteYaw & 0xFFFF) * (6.2831853f / 65536.0f), c = cosf(a), s = sinf(a);
    float dx = p[0] - at[0], dy = p[1] - at[1];
    float xy[2] = { dx * c + dy * s, -dx * s + dy * c };   // (in the site's own axes, exact pawn pos — no wall push)
    int yaw = (int16_t)(pawnYaw - siteYaw);
    float hLen2 = g_hold.loc[0] * g_hold.loc[0] + g_hold.loc[1] * g_hold.loc[1];
    bool sameSide = true;
    float wf[2] = { g_show.home[0] - g_show.spot[0], g_show.home[1] - g_show.spot[1] };
    float wLen = sqrtf(wf[0] * wf[0] + wf[1] * wf[1]);
    if (g_show.actor == actor && wLen > 10.0f) {
        float inFront = ((p[0] - g_show.spot[0]) * wf[0] + (p[1] - g_show.spot[1]) * wf[1]) / wLen;
        sameSide = (inFront > 8.0f);
    } else if (hLen2 >= 100.0f) {
        sameSide = (xy[0] * g_hold.loc[0] + xy[1] * g_hold.loc[1] > 0.0f) &&
                   (xy[0] * xy[0] + xy[1] * xy[1] > 10.0f * 10.0f);
    }
    bool clear = sameSide;
    if (clear) {
        memcpy((void*)(actor + loc), xy, sizeof xy);
        *(volatile int*)(actor + rot + 4) = yaw;
    } else {
        memcpy((void*)(actor + loc), g_hold.loc, sizeof g_hold.loc);
        *(volatile int*)(actor + rot + 4) = g_hold.yaw;
    }
    static DWORD toldAt;
    if (GetTickCount() - toldAt > 1000) {
        toldAt = GetTickCount();
        if (clear)
            Log("plant: the walk's target held at the player's (%.0f %.0f in the site's axes, yaw %+.0f deg)", xy[0], xy[1],
                yaw * 360.0f / 65536.0f);
        else
            Log("plant: player too close or occluded (%.0f %.0f) - holding authored walk target (%.0f %.0f)",
                xy[0], xy[1], g_hold.loc[0], g_hold.loc[1]);
    }
}

// its fields as the game had them; hidden (and out of the scene), or as the game has it now (the game hid it)
void PutBack(bool hide, const char* why)
{
    if (!g_show.mesh) return;
    uintptr_t m = g_show.mesh;
    if (Kept() && IsLiveObject(m)) {
        uintptr_t g = g_show.ghost;
        if (g && IsLiveObject(g)) {
            *(volatile uint32_t*)(g + g_off.absT) = (ReadU32(g + g_off.absT) & ~g_off.absTMask) | (g_show.gAbsT & g_off.absTMask);
            *(volatile uint32_t*)(g + g_off.absR) = (ReadU32(g + g_off.absR) & ~g_off.absRMask) | (g_show.gAbsR & g_off.absRMask);
            *(volatile uint32_t*)(g + g_off.absS) = (ReadU32(g + g_off.absS) & ~g_off.absSMask) | (g_show.gAbsS & g_off.absSMask);
            memcpy((void*)(g + g_off.translation), g_show.gTrans, sizeof g_show.gTrans);
            memcpy((void*)(g + g_off.rotation), g_show.gRot, sizeof g_show.gRot);
        }
        *(volatile uint32_t*)(m + g_off.absT) = (ReadU32(m + g_off.absT) & ~g_off.absTMask) | (g_show.absT & g_off.absTMask);
        *(volatile uint32_t*)(m + g_off.absR) = (ReadU32(m + g_off.absR) & ~g_off.absRMask) | (g_show.absR & g_off.absRMask);
        *(volatile uint32_t*)(m + g_off.absS) = (ReadU32(m + g_off.absS) & ~g_off.absSMask) | (g_show.absS & g_off.absSMask);
        memcpy((void*)(m + g_off.translation), g_show.trans, sizeof g_show.trans);
        memcpy((void*)(m + g_off.rotation), g_show.rot, sizeof g_show.rot);
        *(volatile float*)(m + g_off.scale) = g_show.scale0;
        if (hide) *(volatile uint32_t*)(m + g_off.hiddenGame) = ReadU32(m + g_off.hiddenGame) | g_off.hiddenMask;
        // (hidden alone it stays drawn where it was last moved to: reattached, it leaves the scene)
        if (g_off.reattach >= 0 && g_off.reattachMask)
            *(volatile uint32_t*)(m + g_off.reattach) = ReadU32(m + g_off.reattach) | g_off.reattachMask;
        ActorMoveTo(g_show.actor, g_show.home);
        Log("plant: the game's det-pack back as the game had it, %s (%s; scene info %08X)", hide ? "hidden" : "as the game has it",
            why, (unsigned)SceneInfo(m));
    }
    g_show = {};
    g_xStart = 0;
    g_xUntil = 0;
    HoldEnd(why);
}

bool ShowStart(Site& s, float* radius)
{
    if (!g_cfg.plantGameMesh || !ShowFields()) return false;
    uintptr_t base = ReadU32(s.actor + BaseMeshOff());
    uintptr_t m = Real(s.actor);
    bool useBase = !m;
    if (useBase) m = OwnMesh(base, s.actor) ? base : 0;
    if (!m) {
        Log("plant: no game det-pack to show (AttachedMeshes[1] none, BaseMesh %08X)", (unsigned)base);
        return false;
    }
    if (g_show.mesh && (g_show.mesh != m || !g_show.on)) PutBack(true, "another site");
    if (!g_show.mesh) {   // (as the game has it)
        float own[16] = {}, gl[16] = {}, bl[16] = {}, tl[16] = {};
        uintptr_t ghost = Ghost(s.actor);
        memcpy(own, (void*)(m + g_off.l2w), sizeof own);
        if (ghost) memcpy(gl, (void*)(ghost + g_off.l2w), sizeof gl);
        if (base) memcpy(bl, (void*)(base + g_off.l2w), sizeof bl);
        bool ghostOk = ghost && Dist(gl + 12, s.home) < 800.0f && Len3(gl) > 1e-3f && Len3(gl + 8) > 1e-3f;
        bool ownOk = !useBase && !(ReadU32(m + g_off.absT) & g_off.absTMask) && Len3(own) > 1e-3f && Len3(own + 8) > 1e-3f &&
                     Dist(own + 12, s.home) < 800.0f && (!ghostOk || Dist(own + 12, gl + 12) < 60.0f);
        const float* refSpot = ghostOk ? (gl + 12) : ownOk ? (own + 12) : (s.nat + 12);
        float F[3] = { refSpot[0] - s.home[0], refSpot[1] - s.home[1], 0.0f }, U[3] = { 0, 0, 1 };
        float fl = Len3(F);
        if (fl < 1.0f) { F[0] = 1.0f; F[1] = 0.0f; fl = 1.0f; }
        F[0] /= fl; F[1] /= fl;
        bool ownAligned = false;
        if (ownOk) {
            float os = Len3(own);
            float ox[3] = { own[0] / os, own[1] / os, own[2] / os };
            ownAligned = fabsf(Dot3(ox, F)) > 0.5f;
        }
        // Prefer AttachedMeshes[1]'s authored FX_Socket transform when already aligned perpendicular to the wall;
        // otherwise take the live ghost transform and apply the +90 deg StaticMesh->SkeletalMesh yaw alignment below.
        if (ownAligned) {
            memcpy(tl, own, sizeof tl);
            memcpy(s.nat, own, sizeof s.nat);
            s.natOk = true;
        } else if (ghostOk) {
            memcpy(tl, gl, sizeof tl);
            memcpy(s.nat, gl, sizeof s.nat);
            s.natOk = true;
        } else if (s.natOk) {
            memcpy(tl, s.nat, sizeof tl);
        } else if (ownOk) {
            memcpy(tl, own, sizeof tl);
            memcpy(s.nat, own, sizeof s.nat);
            s.natOk = true;
        } else {
            Log("plant: the det-pack's own place unknown ([1] at %.0f %.0f %.0f, the ghost %08X at %.0f %.0f %.0f)", own[12], own[13],
                own[14], (unsigned)ghost, gl[12], gl[13], gl[14]);
            return false;
        }
        g_show.actor = s.actor;
        g_show.mesh = m;
        g_show.owner = s.actor;
        g_show.base = useBase;
        memcpy(g_show.home, s.home, sizeof g_show.home);
        g_show.absT = ReadU32(m + g_off.absT);
        g_show.absR = ReadU32(m + g_off.absR);
        g_show.absS = ReadU32(m + g_off.absS);
        memcpy(g_show.trans, (void*)(m + g_off.translation), sizeof g_show.trans);
        memcpy(g_show.rot, (void*)(m + g_off.rotation), sizeof g_show.rot);
        g_show.scale0 = *(float*)(m + g_off.scale);
        if (!(g_show.scale0 > 0.01f && g_show.scale0 < 100.0f)) g_show.scale0 = 1.0f;
        static const int s3dOff = PropOffset("Engine.PrimitiveComponent.Scale3D");
        g_show.s3d = s3dOff >= 0 ? *(float*)(m + s3dOff) : 1.0f;
        if (!(g_show.s3d > 0.01f && g_show.s3d < 100.0f)) g_show.s3d = 1.0f;
        g_show.nscale = Len3(tl);
        for (int i = 0; i < 3; i++) { g_show.spot[i] = tl[12 + i]; g_show.ax[i] = tl[i] / g_show.nscale; g_show.az[i] = tl[8 + i] / Len3(tl + 8); }
        // the wall's frame: from the site's origin (where the game has the player plant it) to its place, level
        F[0] = g_show.spot[0] - s.home[0]; F[1] = g_show.spot[1] - s.home[1]; F[2] = 0.0f;
        fl = Len3(F);
        if (fl < 1.0f) { F[0] = 1.0f; F[1] = 0.0f; fl = 1.0f; }
        F[0] /= fl; F[1] /= fl;
        float R[3] = { -F[1], F[0], 0 };
        // AP_DetPack_STAT (ghost / BaseMesh) has its wall-normal along local +Y while AP_DetPack_SKEL (AttachedMeshes[1]
        // on FX_Socket) has its front normal along local -Y (-90 deg yaw around Z, pointing out of the wall -F toward
        // the player). Align ax with -F so AttachedMeshes[1]'s front faces the player when floating and on the wall.
        if (!useBase && fabsf(Dot3(g_show.ax, F)) < 0.5f) {
            float ay[3];
            Cross3(g_show.az, g_show.ax, ay);
            float ayl = Len3(ay);
            if (ayl > 1e-3f) {
                ay[0] /= ayl; ay[1] /= ayl; ay[2] /= ayl;
                if (Dot3(ay, F) > 0.0f) { ay[0] = -ay[0]; ay[1] = -ay[1]; ay[2] = -ay[2]; }
                memcpy(g_show.ax, ay, sizeof ay);
            }
        }
        RotFrom(g_show.ax, g_show.az, g_show.nrot);
        g_show.cx[0] = Dot3(g_show.ax, F); g_show.cx[1] = Dot3(g_show.ax, R); g_show.cx[2] = Dot3(g_show.ax, U);
        g_show.cz[0] = Dot3(g_show.az, F); g_show.cz[1] = Dot3(g_show.az, R); g_show.cz[2] = Dot3(g_show.az, U);
        if (useBase && ghostOk) {
            g_show.ghost = ghost;
            g_show.gAbsT = ReadU32(ghost + g_off.absT);
            g_show.gAbsR = ReadU32(ghost + g_off.absR);
            g_show.gAbsS = ReadU32(ghost + g_off.absS);
            memcpy(g_show.gTrans, (void*)(ghost + g_off.translation), sizeof g_show.gTrans);
            memcpy(g_show.gRot, (void*)(ghost + g_off.rotation), sizeof g_show.gRot);
        }
        float bs = useBase ? Len3(own) : Len3(bl);
        float across = kOwnAcross * (bs > 1e-3f ? g_show.nscale / bs : 1.0f);
        g_show.shrink = fminf(fmaxf(g_cfg.plantBombSize / across, 0.1f), 1.0f);
        g_show.across = across;
        float sl[3] = {};
        CameraWorldToVR(g_show.spot, sl);
        Log("plant: the game's det-pack (%08X, %s): its place %.0f %.0f %.0f (local %.2f %.2f %.2f), turned %d %d %d, x%.2f (%.2f m "
            "across), in the wall's frame X %.2f %.2f %.2f Z %.2f %.2f %.2f; the ghost %08X at %.0f %.0f %.0f; by the player x%.2f",
            (unsigned)m, useBase ? "the BaseMesh" : "AttachedMeshes[1]", g_show.spot[0], g_show.spot[1], g_show.spot[2], sl[0], sl[1],
            sl[2], g_show.nrot[0], g_show.nrot[1], g_show.nrot[2], g_show.nscale, across, g_show.cx[0], g_show.cx[1], g_show.cx[2],
            g_show.cz[0], g_show.cz[1], g_show.cz[2], (unsigned)ghost, gl[12], gl[13], gl[14], g_show.shrink);
    }
    *radius = g_show.across * g_show.shrink * 0.5f;
    *(volatile uint32_t*)(m + g_off.absT) = ReadU32(m + g_off.absT) | g_off.absTMask;
    *(volatile uint32_t*)(m + g_off.absR) = ReadU32(m + g_off.absR) | g_off.absRMask;
    *(volatile uint32_t*)(m + g_off.absS) = ReadU32(m + g_off.absS) | g_off.absSMask;
    *(volatile uint32_t*)(m + g_off.hiddenGame) = ReadU32(m + g_off.hiddenGame) & ~g_off.hiddenMask;
    if (g_off.reattach >= 0 && g_off.reattachMask)   // (into the scene)
        *(volatile uint32_t*)(m + g_off.reattach) = ReadU32(m + g_off.reattach) | g_off.reattachMask;
    g_show.on = true;
    g_show.placedAt = g_show.pressAt = g_show.gameAt = 0;
    g_show.holdDone = false;
    uintptr_t before = SceneInfo(m);
    PinGhost();
    ActorMoveTo(s.actor, s.home);
    Log("plant: the game's det-pack shown by the player; scene info %08X -> %08X", (unsigned)before, (unsigned)SceneInfo(m));
    return true;
}

void ShowAt(const float t[3], const int r[3], float k)
{
    uintptr_t m = g_show.mesh;
    *(volatile uint32_t*)(m + g_off.absT) = ReadU32(m + g_off.absT) | g_off.absTMask;
    *(volatile uint32_t*)(m + g_off.absR) = ReadU32(m + g_off.absR) | g_off.absRMask;
    *(volatile uint32_t*)(m + g_off.absS) = ReadU32(m + g_off.absS) | g_off.absSMask;
    *(volatile float*)(m + g_off.scale) = g_show.nscale * k / g_show.s3d;
    memcpy((void*)(m + g_off.translation), t, 3 * sizeof(float));
    memcpy((void*)(m + g_off.rotation), r, 3 * sizeof(int));
    PinGhost();
    if (!g_show.placedAt) ActorMoveTo(g_show.actor, g_show.home);
}

// let go on its place: put there exactly, held there through the game's plant
void Place()
{
    if (!g_show.on || !StillOurs()) { PutBack(true, "gone"); return; }
    ShowAt(g_show.spot, g_show.nrot, 1.0f);
    g_show.on = false;
    g_show.placedAt = GetTickCount();
    Log("plant: the game's det-pack put on its place at %.0f %.0f %.0f", g_show.spot[0], g_show.spot[1], g_show.spot[2]);
}

// each game frame while shown: the mesh where vr.cpp has the det-pack (floating, or in the hand)
void ShowUpdate()
{
    if (!g_show.on) return;
    float at[3], fwd[3], up[3], w[3], wf[3], wu[3];
    int hand;
    if (!VRPlantBomb(at, fwd, up, &hand) || !CameraVRToWorld(at, w) || !CameraVRToWorld(fwd, wf, false) || !CameraVRToWorld(up, wu, false))
        return;
    if (!StillOurs()) { g_show = {}; return; }
    // turned to show the player the side the wall shows them (its axes in the wall's frame, put in the hand's)
    float wr[3] = { wu[1] * wf[2] - wu[2] * wf[1], wu[2] * wf[0] - wu[0] * wf[2], wu[0] * wf[1] - wu[1] * wf[0] };
    float X[3], Z[3];
    for (int i = 0; i < 3; i++) {
        X[i] = g_show.cx[0] * wf[i] + g_show.cx[1] * wr[i] + g_show.cx[2] * wu[i];
        Z[i] = g_show.cz[0] * wf[i] + g_show.cz[1] * wr[i] + g_show.cz[2] * wu[i];
    }
    // on the last 0.6 m to its place (in the hand): grown to its size there, turned as it is there
    float grow = 0.0f;
    if (hand >= 0) grow = fminf(fmaxf(1.0f - (Dist(w, g_show.spot) / CameraWorldScale() - g_cfg.plantSnap * 0.5f) / 0.6f, 0.0f), 1.0f);
    float k = g_show.shrink + (1.0f - g_show.shrink) * grow;
    if (grow > 0.0f)
        for (int i = 0; i < 3; i++) { X[i] += (g_show.ax[i] - X[i]) * grow; Z[i] += (g_show.az[i] - Z[i]) * grow; }
    int r[3];
    RotFrom(X, Z, r);
    ShowAt(w, r, k);
    static DWORD logAt;
    if (GetTickCount() - logAt > 3000) {
        logAt = GetTickCount();
        float sl[3] = {}, ml[16] = {};
        CameraWorldToVR(g_show.spot, sl);
        memcpy(ml, (void*)(g_show.mesh + g_off.l2w), sizeof ml);
        Log("plant: the game's det-pack %s at %.0f %.0f %.0f (local %.2f %.2f %.2f), turned %d %d %d, x%.2f; scene info %08X, drawn at "
            "%.0f %.0f %.0f x%.2f; its place local %.2f %.2f %.2f", hand < 0 ? "floating" : hand ? "in the right hand" : "in the left hand",
            w[0], w[1], w[2], at[0], at[1], at[2], r[0], r[1], r[2], k, (unsigned)SceneInfo(g_show.mesh), ml[12], ml[13], ml[14],
            Len3(ml), sl[0], sl[1], sl[2]);
    }
}

void Off(const char* why)
{
    if (g_cur >= 0 && why) Log("plant: the det-pack put away (%s)", why);
    if (g_show.on) PutBack(true, why ? why : "off");
    g_cur = -1;
    g_blockUse = 0;
    float z[3] = {};
    VRSetPlantSite(false, z);
}

Site* SiteOf(uintptr_t actor)
{
    for (int i = 0; i < g_nSites; i++) if (g_sites[i].actor == actor) return &g_sites[i];
    return nullptr;
}

// put on its place: held there; the use held for the game (again 2.5 s on); the game took it (the ghost went) - held there
// through its plant (attached to the player's hand) till the game hides it (the explosion); not taken in 6 s - put away, to
// be taken again
void Placed(uintptr_t pawn, DWORD now)
{
    if (!g_show.mesh || g_show.on || !g_show.placedAt) return;
    if (!Kept()) { PutBack(true, "gone"); return; }
    Site* site = SiteOf(g_show.actor);
    bool armed = site && Armed(*site);
    uint32_t owner = ReadU32(g_show.mesh + 0x3C);
    if (owner != g_show.owner) {
        char on[64] = "-";
        if (owner) ObjName(owner, on, sizeof on);
        Log("plant: the det-pack attached to %s (%.1f s after it was put on its place)", on, (now - g_show.placedAt) * 0.001f);
        g_show.owner = owner;
        if (owner && owner != g_show.actor) g_show.sawPawn = true;
    }
    if (!g_show.gameAt) {
        if (pawn) {
            static const int physOff = PropOffset("Engine.Actor.physics");
            if (physOff >= 0 && *(uint8_t*)(pawn + physOff) == 4) {
                // Never leave pawn in PHYS_Flying (from climbing) during det-pack activation — land immediately.
                *(volatile uint8_t*)(pawn + physOff) = 2;
            }
        }
        if (armed && owner == g_show.actor) {
            HoldUpdate(g_show.actor, pawn);
            static int oCandP = -2;
            if (oCandP == -2) oCandP = PropOffset("TransGame.TnPawn._UseableInteract");
            uintptr_t candP = (pawn && oCandP > 0) ? ReadU32(pawn + oCandP) : 0;
            const DWORD xs = g_xStart, xu = g_xUntil;
            if (xu != 0 && (int32_t)(xs - now) > 0 && candP == g_show.actor && now - g_show.placedAt >= 35) {
                g_xStart = now;
                g_xUntil = now + 180;
            }
            if (xu != 0 && (int32_t)(now - xu) >= 220) {
                g_xStart = now;
                g_xUntil = now + 180;
                g_show.pressAt = now;
                Log("plant: retrying use pulse (cand=%08X == site %d)", (unsigned)candP, candP == g_show.actor ? 1 : 0);
            }
            if (now - g_show.placedAt > 6000) { PutBack(true, "the game did not plant it"); return; }
        } else {
            g_show.gameAt = now;
            g_xStart = 0;
            g_xUntil = 0;
            Log("plant: the game took the det-pack (%.1f s) - held on its place through its plant", (now - g_show.placedAt) * 0.001f);
        }
    }
    if (g_show.gameAt && !g_show.sawPawn && !g_show.holdDone && now - g_show.gameAt > 2500) {
        g_show.holdDone = true;
        Log("plant: game took site without attaching to pawn in 2.5 s - restoring authored walk target");
        HoldEnd("attach watchdog");
    }
    if (g_show.gameAt && !g_show.sawPawn && now - g_show.gameAt > 6000) {
        static int oUsers = -2, oDis = -2;
        static uint32_t mDis = 0;
        if (oUsers == -2) {
            oUsers = PropOffset("TransGame.TnInteractBase.Users");
            oDis   = PropOffset("TransGame.TnInteractBase._Disabled", &mDis);
        }
        uint32_t uNum = (oUsers >= 0 && g_show.actor) ? ReadU32(g_show.actor + oUsers + 4) : 0;
        uint32_t disW = (oDis >= 0 && g_show.actor) ? ReadU32(g_show.actor + oDis) : 0;
        uintptr_t resetAct = g_show.actor;
        Log("plant: attach timeout on %08X (users=%u, disabled=%d) — recovering site so it never softlocks",
            (unsigned)resetAct, uNum, (mDis && (disW & mDis)) ? 1 : 0);
        PutBack(true, "attach timeout");
        if (resetAct && uNum == 0) {
            if (oDis >= 0 && mDis && (disW & mDis)) {
                uint32_t nv = disW & ~mDis;
                WriteProcessMemory(GetCurrentProcess(), (void*)(resetAct + oDis), &nv, 4, nullptr);
            }
            for (int si = 0; si < g_nSites; ++si) {
                if (g_sites[si].actor == resetAct) {
                    uintptr_t attD = ReadU32(resetAct + AttachedOff());
                    uint32_t attN = ReadU32(resetAct + AttachedOff() + 4);
                    uintptr_t ghost = (attD >= 0x10000 && attN > 0) ? ReadU32(attD) : 0;
                    if (ghost && IsLiveObject(ghost) && g_off.hiddenGame >= 0 && g_off.hiddenMask) {
                        uint32_t hm = ReadU32(ghost + g_off.hiddenGame) & ~g_off.hiddenMask;
                        WriteProcessMemory(GetCurrentProcess(), (void*)(ghost + g_off.hiddenGame), &hm, 4, nullptr);
                    }
                    g_sites[si].done = false;
                    break;
                }
            }
        }
        return;
    }
    if (g_show.gameAt && (ReadU32(g_show.mesh + g_off.hiddenGame) & g_off.hiddenMask)) {
        Log("plant: the game hid the det-pack (%.1f s on)", (now - g_show.gameAt) * 0.001f);
        PutBack(false, "the plant is over");
        return;
    }
    if (g_show.gameAt && g_show.sawPawn && owner == g_show.actor && !g_show.holdDone) {
        g_show.holdDone = true;
        HoldEnd("attached back to site");
        Log("plant: det-pack back on site (%.1f s on) - freeing player movement immediately", (now - g_show.gameAt) * 0.001f);
    }
    // Eliminate post-plant movement freeze: once the det-pack is officially re-attached onto the site (holdDone),
    // clear UE3's IgnoreMoveInput lock on PlayerController so you can turn and run away immediately without ever
    // aborting the initial 0.4 s attachment handoff!
    if (g_show.gameAt && g_show.sawPawn && g_show.holdDone && pawn) {
        static int oCtrl = -2, oIgnMove = -2, oPhys = -2;
        if (oCtrl == -2) {
            oCtrl    = PropOffset("Engine.Pawn.Controller");
            oIgnMove = PropOffset("Engine.PlayerController.bIgnoreMoveInput");
            oPhys    = PropOffset("Engine.Actor.physics");
            Log("plant: free-move offsets ctrl=+0x%X ignMove=+0x%X phys=+0x%X", oCtrl, oIgnMove, oPhys);
        }
        if (oCtrl > 0 && oIgnMove > 0) {
            uintptr_t ctrl = ReadU32(pawn + oCtrl);
            if (ctrl && ObjClass(ctrl)) {
                uint8_t curIgn = *(volatile uint8_t*)(ctrl + oIgnMove);
                if (curIgn != 0) *(volatile uint8_t*)(ctrl + oIgnMove) = 0;
            }
        }
        if (oPhys > 0 && g_show.sawPawn && owner == g_show.actor) {
            uint8_t ph = *(volatile uint8_t*)(pawn + oPhys);
            if (ph == 0) *(volatile uint8_t*)(pawn + oPhys) = 1; // PHYS_Walking if frozen in PHYS_None
        }
    }
    if (g_show.gameAt && now - g_show.gameAt > 15000) { PutBack(false, "the plant took over 15 s"); return; }
    float drawSpot[3] = { g_show.spot[0], g_show.spot[1], g_show.spot[2] };
    float curPos[3];
    if (ActorPos(g_show.actor, curPos)) {
        for (int i = 0; i < 3; i++) drawSpot[i] += curPos[i] - g_show.home[i];
    }
    ShowAt(drawSpot, g_show.nrot, 1.0f);
}

}   // namespace

void PlantUpdate(uintptr_t pawn)
{
    DWORD now = GetTickCount();
    if (g_show.mesh) Placed(pawn, now);   // (through the game's plant too: no first-person pawn, no weapons)
    if (!g_cfg.plantByHand || !pawn || !ActorsReady(pawn) || !Offsets() || !WeaponsRobotForm()) {
        Off(g_cur < 0 ? nullptr : !pawn ? "no first-person pawn" : "not in robot form");
        return;
    }
    for (int i = 0; i < g_nSites; i++) {
        if (g_sites[i].actor && (!ActorAlive(g_sites[i].actor) || !IsDetpack(g_sites[i].actor))) {
            if (g_cur == i) { Off("site removed"); }
            g_sites[i].actor = 0;
        }
    }
    static int oCand = -2;
    if (oCand == -2) oCand = PropOffset("TransGame.TnPawn._UseableInteract");
    uintptr_t candidate = oCand > 0 ? ReadU32(pawn + oCand) : 0;
    if (candidate) NoteDetpackActor(candidate, true);
    float loc[3];
    if (!ActorPos(pawn, loc)) return;
    float s = g_cfg.worldScale;
    // A ghost still shown after the plant was let go of can be taken again, including after walking out and back.
    for (int i = 0; i < g_nSites; i++)
        if (g_sites[i].done && !(g_show.mesh && g_show.actor == g_sites[i].actor) && now - g_sites[i].doneAt > 1000 &&
            Armed(g_sites[i], candidate)) {
            g_sites[i].done = false;
            Log("plant: the det-pack was not planted - it can be taken again");
        }
    if (g_cur < 0) {
        float best = g_cfg.plantNear * s;
        static uintptr_t s_loggedCandFallback = 0;
        for (int i = 0; i < g_nSites; i++) {
            if (!g_sites[i].actor || g_sites[i].done) continue;
            ActorPos(g_sites[i].actor, g_sites[i].home);
            float d = Dist(loc, g_sites[i].home);
            bool ghostMissing = false;
            if ((d < best || (candidate && g_sites[i].actor == candidate && g_cur < 0)) &&
                Armed(g_sites[i], candidate, &ghostMissing)) {
                if (ghostMissing && s_loggedCandFallback != g_sites[i].actor) {
                    s_loggedCandFallback = g_sites[i].actor;
                    Log("plant: active _UseableInteract det-pack %08X has hidden/missing Ghost — activating fallback",
                        (unsigned)g_sites[i].actor);
                }
                if (d < best || g_sites[i].actor == candidate) { best = d; g_cur = i; }
            }
        }
        if (g_cur >= 0) {
            Log("plant: a det-pack spot %.1f m away - the det-pack floats by the player, a grip at it takes it", best / s);
            float radius = 0.12f;
            bool game = ShowStart(g_sites[g_cur], &radius);
            VRSetPlantBomb(radius, game);
        }
    }
    if (g_cur < 0) return;
    Site& site = g_sites[g_cur];
    ActorPos(site.actor, site.home);
    if (!Armed(site, candidate)) { Off("the game's plant is off"); return; }
    if (Dist(loc, site.home) > (g_cfg.plantNear + 2.0f) * s) { Off("walked away"); return; }
    float local[3];
    if (!CameraWorldToVR(g_show.mesh && g_show.actor == site.actor ? g_show.spot : site.home, local)) return;   // (vr.cpp lets it go after 400 ms without news)
    g_blockUse = 1;
    VRSetPlantSite(true, local);
    ShowUpdate();
    if (VRPlantPlaced()) {
        site.done = true;
        site.doneAt = now;
        Log("plant: the det-pack on its spot - scheduling use pulse after conditions clear");
        if (g_show.on) { Place(); HoldUpdate(site.actor, pawn); }
        g_xStart = now + 80;
        g_xUntil = now + 260;
        Off(nullptr);
    }
}

void PlantResetSites(bool forceIfActive)
{
    g_detClsCache.clear();
    if (forceIfActive || g_show.mesh == 0) {
        Off("level transition");
        g_show = {};
        g_hold = {};
        g_neutralizedDetpacks.clear();
        g_xStart = 0;
        g_xUntil = 0;
        memset(g_sites, 0, sizeof g_sites);
        g_nSites = 0;
        g_cur = -1;
        return;
    }
    for (int i = 0; i < g_nSites; i++) {
        if (g_sites[i].actor && (!ActorAlive(g_sites[i].actor) || !IsDetpack(g_sites[i].actor))) {
            if (g_cur == i) g_cur = -1;
            g_sites[i].actor = 0;
        }
    }
}

void PlantNoteActor(uintptr_t actor) { NoteDetpackActor(actor, false); }
bool PlantBlocksUse() { return g_cfg.plantByHand && g_blockUse; }
bool PlantWantInteract()
{
    DWORD n = GetTickCount(), s = g_xStart, u = g_xUntil;
    return u != 0 && (int32_t)(n - s) >= 0 && (int32_t)(u - n) > 0;
}
bool PlantBusy()
{
    DWORD u = g_xUntil;
    return g_cfg.plantByHand && (g_show.on || g_show.placedAt != 0 || (u != 0 && (int32_t)(u - GetTickCount()) > 0));
}
