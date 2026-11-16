// [VR] PlantByHand: the det-pack plant (chapter IV, "Plant a Det-Pack on the Tomb Cave In") by hand. The game's
// TnInteractDetpack shows a white ghost of the det-pack on the wall and plants it on the use button (X) within 3 m,
// facing it. Here, once the player is within PlantNear metres of an armed one, its place goes to vr.cpp
// (VRSetPlantSite, in the headset's local space): the ghost stays on the wall, the det-pack itself floats by the
// player in the lower view (vr.cpp: PlantBombAt, a pulsing ring about it) - the game's own det-pack: the site's
// BaseMesh (AP_DetPack_SKEL, hidden by the game until planted) shown and carried there (PlantGameMesh; the actor itself
// stays on its spot, only that component is moved, with absolute translation and rotation), shrunk to PlantBombSize
// metres across by the player and grown to the ghost's size and turn on the last stretch to it. Taken with a grip and
// let go within PlantSnap metres of the ghost, it is put on the ghost exactly and the mod holds X for the game - the
// game's own plant plays from there (the det-pack the game's again once the ghost goes). The plain grip-use (X) is off while one is near, so the plant cannot happen from
// afar.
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
const int kOffBaseMesh = 0x2E4;        // TnInteractBase.BaseMesh: the real det-pack (SkeletalMeshComponent), hidden till planted
const int kOffAttached = 0x2E8;        // TnInteractBase.AttachedMeshes (data, num): [0] the ghost StaticMeshComponent

struct Site { uintptr_t actor; float home[3]; bool done; DWORD doneAt; };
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
    g_off.ready = true;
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

// The game's det-pack (the site's BaseMesh) shown by the player: its fields as the game had them, put back after.
// Its spot is the ghost's (its LocalToWorld: L03a, 1.2 m in from the site's origin, 1.1 m up the wall; the site's origin
// is where the player stands to plant it); both are the same mesh, so carried there it grows to the ghost's size and
// turns to its turn, and let go there it is put on the ghost exactly. Its bounds are loose (2.7 m across for 0.65).
const float kOwnAcross = 0.65f;   // metres: the det-pack as the game draws it
struct {
    uintptr_t actor, mesh;
    float home[3];
    uint32_t absWord;
    float trans[3];
    int rot[3];
    float scale0;        // its own Scale (put back after)
    float shrink;        // its size by the player, of its own (PlantBombSize)
    bool ghostOk;
    float spot[3];       // the ghost's origin: where it is carried to
    float gx[3], gz[3];  // the ghost's axes
    int grot[3];         // its turn
    float ghostRel;      // its size, of the det-pack's own
    // The ghost hangs on the det-pack (moved with it: L03a, 1.2 m in front of it and 1.1 m up, turned with it): pinned
    // where the game has it while the det-pack is the player's - its fields as the game had them, put back after.
    uintptr_t ghost;
    uint32_t gAbsT, gAbsR, gAbsS;
    float gTrans[3];
    int gRot[3];
    bool on;             // shown by the player (floating, in a hand)
    DWORD placedAt;      // put on the ghost: held there till the game plants it (the ghost goes), then the game's again
} g_show;

bool ShowFields() { return g_off.hiddenGame >= 0 && g_off.absT >= 0 && g_off.absR >= 0 && g_off.translation >= 0 && g_off.rotation >= 0; }

uintptr_t SceneInfo(uintptr_t c) { return g_off.sceneInfo >= 0 ? ReadU32(c + g_off.sceneInfo) : 0; }

float Len3(const float* v) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

void PinGhost()
{
    uintptr_t g = g_show.ghost;
    if (!g || !g_show.ghostOk) return;
    *(volatile uint32_t*)(g + g_off.absT) = ReadU32(g + g_off.absT) | g_off.absTMask;
    *(volatile uint32_t*)(g + g_off.absR) = ReadU32(g + g_off.absR) | g_off.absRMask;
    if (g_off.absS >= 0) *(volatile uint32_t*)(g + g_off.absS) = ReadU32(g + g_off.absS) | g_off.absSMask;
    memcpy((void*)(g + g_off.translation), g_show.spot, sizeof g_show.spot);
    memcpy((void*)(g + g_off.rotation), g_show.grot, sizeof g_show.grot);
}

// its fields as the game had them; hidden (and out of the scene) or shown there - the game's from here
void PutBack(bool hide, const char* why)
{
    if (!g_show.mesh) return;
    uintptr_t m = g_show.mesh;
    if (ActorAlive(g_show.actor) && ReadU32(g_show.actor + kOffBaseMesh) == m) {
        if (uintptr_t g = g_show.ghost) {
            *(volatile uint32_t*)(g + g_off.absT) = g_show.gAbsT;
            *(volatile uint32_t*)(g + g_off.absR) = g_show.gAbsR;
            if (g_off.absS >= 0) *(volatile uint32_t*)(g + g_off.absS) = g_show.gAbsS;
            memcpy((void*)(g + g_off.translation), g_show.gTrans, sizeof g_show.gTrans);
            memcpy((void*)(g + g_off.rotation), g_show.gRot, sizeof g_show.gRot);
        }
        *(volatile uint32_t*)(m + g_off.absT) = g_show.absWord;
        memcpy((void*)(m + g_off.translation), g_show.trans, sizeof g_show.trans);
        memcpy((void*)(m + g_off.rotation), g_show.rot, sizeof g_show.rot);
        if (g_off.scale >= 0) *(volatile float*)(m + g_off.scale) = g_show.scale0;
        uint32_t hw = ReadU32(m + g_off.hiddenGame);
        if (hide) hw |= g_off.hiddenMask; else hw &= ~g_off.hiddenMask;
        *(volatile uint32_t*)(m + g_off.hiddenGame) = hw;
        // (hidden alone it stays drawn where it was last moved to: reattached, it leaves the scene)
        if (hide && g_off.reattach >= 0 && g_off.reattachMask)
            *(volatile uint32_t*)(m + g_off.reattach) = ReadU32(m + g_off.reattach) | g_off.reattachMask;
        ActorMoveTo(g_show.actor, g_show.home);
        Log("plant: the game's det-pack back on its spot, %s (%s; scene info %08X)", hide ? "hidden" : "shown there", why,
            (unsigned)SceneInfo(m));
    }
    g_show = {};
}

bool ShowStart(const Site& s, float* radius)
{
    if (!g_cfg.plantGameMesh || !ShowFields()) return false;
    uintptr_t m = ReadU32(s.actor + kOffBaseMesh);
    char cls[64] = {};
    if (!m || !ObjName(ObjClass(m), cls, sizeof cls) || !strstr(cls, "SkeletalMeshComponent") || ReadU32(m + 0x3C) != s.actor) {
        Log("plant: no game det-pack to show (BaseMesh %08X %s)", (unsigned)m, cls);
        return false;
    }
    if (g_show.mesh && (g_show.mesh != m || !g_show.on)) PutBack(true, "another site");
    if (!g_show.mesh) {   // (as the game has it)
        g_show.actor = s.actor;
        g_show.mesh = m;
        memcpy(g_show.home, s.home, sizeof g_show.home);
        g_show.absWord = ReadU32(m + g_off.absT);
        memcpy(g_show.trans, (void*)(m + g_off.translation), sizeof g_show.trans);
        memcpy(g_show.rot, (void*)(m + g_off.rotation), sizeof g_show.rot);
        g_show.scale0 = g_off.scale >= 0 ? *(float*)(m + g_off.scale) : 1.0f;
        if (!(g_show.scale0 > 0.01f && g_show.scale0 < 100.0f)) g_show.scale0 = 1.0f;
        // the ghost: where it goes, turned and sized as there
        float own[16] = {}, gl[16] = {};
        uintptr_t ghost = Ghost(s.actor);
        if (g_off.l2w >= 0) memcpy(own, (void*)(m + g_off.l2w), sizeof own);
        if (g_off.l2w >= 0 && ghost) memcpy(gl, (void*)(ghost + g_off.l2w), sizeof gl);
        float gs = Len3(gl), os = Len3(own);
        g_show.ghostOk = ghost && Dist(gl + 12, s.home) < 800.0f && gs > 1e-3f && Len3(gl + 8) > 1e-3f;
        if (g_show.ghostOk) {
            g_show.ghost = ghost;
            g_show.gAbsT = ReadU32(ghost + g_off.absT);
            g_show.gAbsR = ReadU32(ghost + g_off.absR);
            g_show.gAbsS = g_off.absS >= 0 ? ReadU32(ghost + g_off.absS) : 0;
            memcpy(g_show.gTrans, (void*)(ghost + g_off.translation), sizeof g_show.gTrans);
            memcpy(g_show.gRot, (void*)(ghost + g_off.rotation), sizeof g_show.gRot);
            for (int i = 0; i < 3; i++) { g_show.spot[i] = gl[12 + i]; g_show.gx[i] = gl[i] / gs; g_show.gz[i] = gl[8 + i] / Len3(gl + 8); }
            RotFrom(g_show.gx, g_show.gz, g_show.grot);
            g_show.ghostRel = os > 1e-3f ? fminf(fmaxf(gs / os, 0.2f), 5.0f) : 1.0f;
        } else {
            memcpy(g_show.spot, s.home, sizeof g_show.spot);
            g_show.ghostRel = 1.0f;
        }
        float sl[3] = {};
        CameraWorldToVR(g_show.spot, sl);
        char gc[64] = {};
        if (ghost) ObjName(ObjClass(ghost), gc, sizeof gc);
        Log("plant: the ghost (%08X %s) at %.0f %.0f %.0f (local %.2f %.2f %.2f), turned %d %d %d, x%.2f of the det-pack (%.2f, "
            "its own %.2f at %.0f %.0f %.0f); its own fields %.0f %.0f %.0f turned %d %d %d, absolute %08X%s", (unsigned)ghost, gc,
            gl[12], gl[13], gl[14], sl[0], sl[1], sl[2], g_show.grot[0], g_show.grot[1], g_show.grot[2], g_show.ghostRel, gs, os,
            own[12], own[13], own[14], g_show.gTrans[0], g_show.gTrans[1], g_show.gTrans[2], g_show.gRot[0], g_show.gRot[1],
            g_show.gRot[2], (unsigned)g_show.gAbsT, g_show.ghostOk ? "" : " - not used, its spot the site's origin");
    }
    g_show.shrink = g_off.scale >= 0 ? fminf(fmaxf(g_cfg.plantBombSize / kOwnAcross, 0.1f), 1.0f) : 1.0f;
    *radius = kOwnAcross * g_show.shrink * 0.5f;
    uint32_t a = ReadU32(m + g_off.absT);
    *(volatile uint32_t*)(m + g_off.absT) = a | g_off.absTMask;
    a = ReadU32(m + g_off.absR);
    *(volatile uint32_t*)(m + g_off.absR) = a | g_off.absRMask;
    *(volatile uint32_t*)(m + g_off.hiddenGame) = ReadU32(m + g_off.hiddenGame) & ~g_off.hiddenMask;
    g_show.on = true;
    g_show.placedAt = 0;
    uintptr_t before = SceneInfo(m);
    PinGhost();
    ActorMoveTo(s.actor, s.home);
    Log("plant: the game's det-pack (%08X) shown by the player at x%.2f; scene info %08X -> %08X", (unsigned)m, g_show.shrink,
        (unsigned)before, (unsigned)SceneInfo(m));
    return true;
}

void ShowAt(const float t[3], const int r[3], float k)
{
    uintptr_t m = g_show.mesh;
    if (g_off.scale >= 0) *(volatile float*)(m + g_off.scale) = g_show.scale0 * k;
    memcpy((void*)(m + g_off.translation), t, 3 * sizeof(float));
    memcpy((void*)(m + g_off.rotation), r, 3 * sizeof(int));
    PinGhost();
    ActorMoveTo(g_show.actor, g_show.home);
}

// let go on the ghost: put on it exactly, held there till the game plants it
void Place()
{
    if (!g_show.on || !ActorAlive(g_show.actor) || ReadU32(g_show.actor + kOffBaseMesh) != g_show.mesh) { PutBack(true, "gone"); return; }
    ShowAt(g_show.spot, g_show.grot, g_show.ghostRel);
    g_show.on = false;
    g_show.placedAt = GetTickCount();
    Log("plant: the game's det-pack put on the ghost at %.0f %.0f %.0f, x%.2f", g_show.spot[0], g_show.spot[1], g_show.spot[2],
        g_show.ghostRel);
}

// each game frame while shown: the mesh where vr.cpp has the det-pack (floating, or in the hand)
void ShowUpdate()
{
    if (!g_show.on) return;
    float at[3], fwd[3], up[3], w[3], wf[3], wu[3];
    int hand;
    if (!VRPlantBomb(at, fwd, up, &hand) || !CameraVRToWorld(at, w) || !CameraVRToWorld(fwd, wf, false) || !CameraVRToWorld(up, wu, false))
        return;
    if (!ActorAlive(g_show.actor) || ReadU32(g_show.actor + kOffBaseMesh) != g_show.mesh) { g_show = {}; return; }
    // on the last 0.6 m to the ghost (in the hand): grown to its size there (PlantBombSize by the player), turned as it is
    float grow = 0.0f;
    if (hand >= 0) grow = fminf(fmaxf(1.0f - (Dist(w, g_show.spot) / CameraWorldScale() - g_cfg.plantSnap * 0.5f) / 0.6f, 0.0f), 1.0f);
    float k = g_off.scale >= 0 ? g_show.shrink + (g_show.ghostRel - g_show.shrink) * grow : 1.0f;
    if (g_show.ghostOk && grow > 0.0f)
        for (int i = 0; i < 3; i++) { wf[i] += (g_show.gx[i] - wf[i]) * grow; wu[i] += (g_show.gz[i] - wu[i]) * grow; }
    int r[3];
    RotFrom(wf, wu, r);
    ShowAt(w, r, k);
    static DWORD logAt;
    if (GetTickCount() - logAt > 3000) {
        logAt = GetTickCount();
        float sl[3] = {}, gl[16] = {};
        CameraWorldToVR(g_show.spot, sl);
        if (g_show.ghost && g_off.l2w >= 0) memcpy(gl, (void*)(g_show.ghost + g_off.l2w), sizeof gl);
        Log("plant: the game's det-pack %s at %.0f %.0f %.0f (local %.2f %.2f %.2f), turned %d %d %d, x%.2f; scene info %08X; its spot "
            "local %.2f %.2f %.2f; the ghost at %.0f %.0f %.0f x%.2f", hand < 0 ? "floating" : hand ? "in the right hand" : "in the left hand",
            w[0], w[1], w[2], at[0], at[1], at[2], r[0], r[1], r[2], k, (unsigned)SceneInfo(g_show.mesh), sl[0], sl[1], sl[2], gl[12],
            gl[13], gl[14], Len3(gl));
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

}   // namespace

void PlantUpdate(uintptr_t pawn)
{
    DWORD now = GetTickCount();
    if (!g_cfg.plantByHand || !pawn || !ActorsReady(pawn) || !Offsets() || !WeaponsRobotForm()) {
        Off(g_cur < 0 ? nullptr : !pawn ? "no first-person pawn" : "not in robot form");
        return;
    }
    if (now - g_scanAt > 1000) { g_scanAt = now; Scan(); }
    // put on the ghost: the game's again once it plants it (the ghost goes); not planted in 4.5 s - hidden, to be taken again
    if (g_show.mesh && !g_show.on && g_show.placedAt) {
        bool armed = false;
        for (int i = 0; i < g_nSites; i++) if (g_sites[i].actor == g_show.actor) armed = Armed(g_sites[i]);
        if (!armed) { Log("plant: the det-pack planted by the game"); PutBack(false, "planted"); }
        else if (now - g_show.placedAt > 4500) PutBack(true, "the game did not plant it");
    }
    float loc[3];
    if (!ActorPos(pawn, loc)) return;
    float s = g_cfg.worldScale;
    // A ghost still shown after the use pulse can be retried, including after walking out and back.
    for (int i = 0; i < g_nSites; i++)
        if (g_sites[i].done && now - g_sites[i].doneAt > 4500 && Armed(g_sites[i])) {
            g_sites[i].done = false;
            Log("plant: the det-pack was not planted - it can be taken again");
        }
    if (g_cur < 0) {
        float best = g_cfg.plantNear * s;
        for (int i = 0; i < g_nSites; i++) {
            if (!g_sites[i].actor || g_sites[i].done || now - g_sites[i].doneAt < 4500) continue;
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
        if (g_show.on) Place();
        Off(nullptr);
    }
}

bool PlantBlocksUse() { return g_cfg.plantByHand && g_blockUse; }
bool PlantWantInteract() { return GetTickCount() < g_xUntil; }
