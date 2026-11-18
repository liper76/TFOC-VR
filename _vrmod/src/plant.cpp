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

bool ActorsReady(uintptr_t pawn);                        // pull.cpp
bool ActorAlive(uintptr_t a);
bool ActorPos(uintptr_t a, float out[3]);
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx);
bool ActorMoveTo(uintptr_t a, const float p[3]);

namespace {

const int kOffDisabled = 0x2E0;        // TnInteractBase._Disabled (mask 2); a PropOffset lookup of TnInteractBase stalls
const uint32_t kMaskDisabled = 2;
const int kOffBaseMesh = 0x2E4;        // TnInteractBase.BaseMesh: hidden SkeletalMeshComponent, the ghost and [1] hang on it
const int kOffAttached = 0x2E8;        // TnInteractBase.AttachedMeshes (data, num): [0] the ghost, [1] the real det-pack

struct Site { uintptr_t actor; float home[3]; bool done; DWORD doneAt; bool natOk; float nat[16]; };   // (nat: [1]'s own LocalToWorld)
Site g_sites[8];
int g_nSites;
DWORD g_scanAt;

int g_cur = -1;          // the site near the player
volatile LONG g_blockUse;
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
    return true;
}

bool IsDetpack(uintptr_t a)
{
    uintptr_t c = ObjClass(a);
    char n[96] = {};
    return c && ObjName(c, n, sizeof n) && strstr(n, "TnInteractDetpack");
}

uintptr_t Ghost(uintptr_t actor)
{
    bool ok = true;
    uintptr_t data = ReadU32(actor + kOffAttached, &ok);
    uint32_t num = ReadU32(actor + kOffAttached + 4);
    if (!ok || !data || num < 1 || num > 16) return 0;
    uintptr_t ghost = ReadU32(data, &ok);
    return ok ? ghost : 0;
}

// the game would plant it now: enabled, the ghost shown
bool Armed(const Site& s)
{
    bool ok = true;
    if (!ActorAlive(s.actor)) return false;
    if (ReadU32(s.actor + kOffDisabled, &ok) & kMaskDisabled || !ok) return false;
    if (g_off.bHidden >= 0 && g_off.bHiddenMask && (ReadU32(s.actor + g_off.bHidden) & g_off.bHiddenMask)) return false;
    uintptr_t ghost = Ghost(s.actor);
    if (!ghost || g_off.hiddenGame < 0) return false;
    return !(ReadU32(ghost + g_off.hiddenGame) & g_off.hiddenMask);
}

void Scan()
{
    for (int i = 0; i < g_nSites; i++) if (!ActorAlive(g_sites[i].actor)) { if (g_cur == i) g_cur = -1; g_sites[i].actor = 0; }
    ForEachActor([](uintptr_t a, void*) -> bool {
        if (!IsDetpack(a)) return true;
        int free = -1;
        for (int i = 0; i < g_nSites; i++) { if (g_sites[i].actor == a) return true; if (!g_sites[i].actor && free < 0) free = i; }
        if (free < 0 && g_nSites < 8) free = g_nSites++;
        if (free < 0) return false;
        Site& s = g_sites[free];
        s = {};
        s.actor = a;
        ActorPos(a, s.home);
        Log("plant: det-pack site %08X at %.0f %.0f %.0f", (unsigned)a, s.home[0], s.home[1], s.home[2]);
        return true;
    }, nullptr);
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

bool OwnMesh(uintptr_t m, uintptr_t actor)
{
    char cls[64] = {};
    return m && ObjName(ObjClass(m), cls, sizeof cls) && strstr(cls, "MeshComponent") && ReadU32(m + 0x3C) == actor;
}

// AttachedMeshes[1] (the array's entries are 8 bytes: the component, a word)
uintptr_t Real(uintptr_t actor)
{
    bool ok = true;
    uintptr_t data = ReadU32(actor + kOffAttached, &ok);
    uint32_t num = ReadU32(actor + kOffAttached + 4);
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
    uintptr_t data = ReadU32(g_show.actor + kOffAttached, &ok);
    uint32_t num = ReadU32(g_show.actor + kOffAttached + 4);
    if (!ok || !data || num < 2 || num > 16) return false;
    if (ReadU32(data + 8, &ok) != g_show.mesh || !ok) return g_show.mesh == ReadU32(g_show.actor + kOffBaseMesh);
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
        for (int i = 0; i < g_hold.nCond; i++) *(volatile uint32_t*)(g_hold.cond[i] + dis) = g_hold.condWord[i];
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
    if (ReadU32(actor + users + 4)) return;   // (the game has it: its walk's target stays)
    float at[3], p[3];
    if (!ActorPos(actor, at) || !ActorPos(pawn, p)) return;
    int siteYaw = (int)ReadU32(actor + rotation + 4), pawnYaw = (int)ReadU32(pawn + rotation + 4);
    float a = (siteYaw & 0xFFFF) * (6.2831853f / 65536.0f), c = cosf(a), s = sinf(a);
    float b = (pawnYaw & 0xFFFF) * (6.2831853f / 65536.0f);
    float dx = p[0] - at[0] + 5.0f * cosf(b), dy = p[1] - at[1] + 5.0f * sinf(b);
    float xy[2] = { dx * c + dy * s, -dx * s + dy * c };   // (5 uu ahead of the player, in the site's own axes)
    int yaw = (int16_t)(pawnYaw - siteYaw);
    memcpy((void*)(actor + loc), xy, sizeof xy);
    *(volatile int*)(actor + rot + 4) = yaw;
    static DWORD toldAt;
    if (GetTickCount() - toldAt > 1000) {
        toldAt = GetTickCount();
        Log("plant: the walk's target held at the player's (%.0f %.0f in the site's axes, yaw %+.0f deg)", xy[0], xy[1],
            yaw * 360.0f / 65536.0f);
    }
}

// its fields as the game had them; hidden (and out of the scene), or as the game has it now (the game hid it)
void PutBack(bool hide, const char* why)
{
    if (!g_show.mesh) return;
    uintptr_t m = g_show.mesh;
    if (Kept()) {
        if (uintptr_t g = g_show.ghost) {
            *(volatile uint32_t*)(g + g_off.absT) = g_show.gAbsT;
            *(volatile uint32_t*)(g + g_off.absR) = g_show.gAbsR;
            *(volatile uint32_t*)(g + g_off.absS) = g_show.gAbsS;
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
    HoldEnd(why);
}

bool ShowStart(Site& s, float* radius)
{
    if (!g_cfg.plantGameMesh || !ShowFields()) return false;
    uintptr_t base = ReadU32(s.actor + kOffBaseMesh);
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
        // its own place: [1]'s own (taken once, as the game has it: on the wall at the ghost), else the ghost's
        if (!useBase && !s.natOk && !(ReadU32(m + g_off.absT) & g_off.absTMask) && Len3(own) > 1e-3f && Len3(own + 8) > 1e-3f &&
            Dist(own + 12, s.home) < 800.0f && (!ghostOk || Dist(own + 12, gl + 12) < 60.0f)) {
            memcpy(s.nat, own, sizeof s.nat);
            s.natOk = true;
        }
        if (!useBase && s.natOk) memcpy(tl, s.nat, sizeof tl);
        else if (ghostOk) memcpy(tl, gl, sizeof tl);
        else {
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
        RotFrom(g_show.ax, g_show.az, g_show.nrot);
        // the wall's frame: from the site's origin (where the game has the player plant it) to its place, level
        float F[3] = { g_show.spot[0] - s.home[0], g_show.spot[1] - s.home[1], 0 }, U[3] = { 0, 0, 1 };
        float fl = Len3(F);
        if (fl < 1.0f) { F[0] = 1; F[1] = 0; fl = 1; }
        F[0] /= fl; F[1] /= fl;
        float R[3] = { -F[1], F[0], 0 };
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
    ActorMoveTo(g_show.actor, g_show.home);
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
    }
    if (!g_show.gameAt) {
        if (armed && owner == g_show.actor) {
            HoldUpdate(g_show.actor, pawn);
            if (!g_show.pressAt && now - g_show.placedAt > 2500) {
                g_show.pressAt = now;
                g_xUntil = now + 1500;
                Log("plant: not taken yet - the use held again");
            }
            if (now - g_show.placedAt > 6000) { PutBack(true, "the game did not plant it"); return; }
        } else {
            g_show.gameAt = now;
            Log("plant: the game took the det-pack (%.1f s) - held on its place through its plant", (now - g_show.placedAt) * 0.001f);
        }
    }
    if (g_show.gameAt && (ReadU32(g_show.mesh + g_off.hiddenGame) & g_off.hiddenMask)) {
        Log("plant: the game hid the det-pack (%.1f s on)", (now - g_show.gameAt) * 0.001f);
        PutBack(false, "the plant is over");
        return;
    }
    if (g_show.gameAt && now - g_show.gameAt > 15000) { PutBack(true, "the plant took over 15 s"); return; }
    ShowAt(g_show.spot, g_show.nrot, 1.0f);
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
    if (now - g_scanAt > 1000) { g_scanAt = now; Scan(); }
    float loc[3];
    if (!ActorPos(pawn, loc)) return;
    float s = g_cfg.worldScale;
    // A ghost still shown after the plant was let go of can be taken again, including after walking out and back.
    for (int i = 0; i < g_nSites; i++)
        if (g_sites[i].done && !(g_show.mesh && g_show.actor == g_sites[i].actor) && now - g_sites[i].doneAt > 1000 && Armed(g_sites[i])) {
            g_sites[i].done = false;
            Log("plant: the det-pack was not planted - it can be taken again");
        }
    if (g_cur < 0) {
        float best = g_cfg.plantNear * s;
        for (int i = 0; i < g_nSites; i++) {
            if (!g_sites[i].actor || g_sites[i].done) continue;
            float d = Dist(loc, g_sites[i].home);
            if (d < best && Armed(g_sites[i])) { best = d; g_cur = i; }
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
    if (!Armed(site)) { Off("the game's plant is off"); return; }
    if (Dist(loc, site.home) > (g_cfg.plantNear + 2.0f) * s) { Off("walked away"); return; }
    float local[3];
    if (!CameraWorldToVR(g_show.mesh && g_show.actor == site.actor ? g_show.spot : site.home, local)) return;   // (vr.cpp lets it go after 400 ms without news)
    g_blockUse = 1;
    VRSetPlantSite(true, local);
    ShowUpdate();
    if (VRPlantPlaced()) {
        site.done = true;
        site.doneAt = now;
        g_xUntil = now + 1500;
        Log("plant: the det-pack on its spot - the use button held for the game");
        if (g_show.on) { Place(); HoldUpdate(site.actor, pawn); }
        Off(nullptr);
    }
}

bool PlantBlocksUse() { return g_cfg.plantByHand && g_blockUse; }
bool PlantWantInteract() { return GetTickCount() < g_xUntil; }
