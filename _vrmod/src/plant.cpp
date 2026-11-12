// [VR] PlantByHand: the det-pack plant (chapter IV, "Plant a Det-Pack on the Tomb Cave In") by hand. The game's
// TnInteractDetpack shows a white ghost of the det-pack on the wall and plants it on the use button (X) within 3 m,
// facing it. Here, once the player is within PlantNear metres of an armed one, its place goes to vr.cpp
// (VRSetPlantSite, in the headset's local space): the ghost stays on the wall, the det-pack itself floats by the
// player at the belt (drawn by the mod, glowing - vr.cpp BombGrip / BuildPlantMarks); taken with a grip and let go
// within PlantSnap metres of the ghost, the mod holds X for the game - the game's own plant plays from there. The
// plain grip-use (X) is off while one is near, so the plant cannot happen from afar.
//
// Memory is read with ReadU32; nothing of the game is moved.
#include "common.h"
#include <math.h>
#include <string.h>

bool ActorsReady(uintptr_t pawn);                        // pull.cpp
bool ActorAlive(uintptr_t a);
bool ActorPos(uintptr_t a, float out[3]);
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx);

namespace {

const int kOffDisabled = 0x2E0;        // TnInteractBase._Disabled (mask 2); a PropOffset lookup of TnInteractBase stalls
const uint32_t kMaskDisabled = 2;
const int kOffAttached = 0x2E8;        // TnInteractBase.AttachedMeshes (data, num): [0] the ghost StaticMeshComponent

struct Site { uintptr_t actor; float home[3]; bool done; DWORD doneAt; };
Site g_sites[8];
int g_nSites;
DWORD g_scanAt;

int g_cur = -1;          // the site near the player
volatile LONG g_blockUse;
volatile DWORD g_xUntil;

struct { bool ready; int hiddenGame; uint32_t hiddenMask; int bHidden; uint32_t bHiddenMask; } g_off;

bool Offsets()
{
    if (g_off.ready) return true;
    g_off.hiddenGame = PropOffset("Engine.PrimitiveComponent.HiddenGame", &g_off.hiddenMask);
    g_off.bHidden = PropOffset("Engine.Actor.bHidden", &g_off.bHiddenMask);
    g_off.ready = true;
    Log("plant: HiddenGame +0x%X mask %X, bHidden +0x%X mask %X", g_off.hiddenGame, g_off.hiddenMask, g_off.bHidden, g_off.bHiddenMask);
    return true;
}

bool IsDetpack(uintptr_t a)
{
    uintptr_t c = ObjClass(a);
    char n[96] = {};
    return c && ObjName(c, n, sizeof n) && strstr(n, "TnInteractDetpack");
}

// the game would plant it now: enabled, the ghost shown
bool Armed(const Site& s)
{
    bool ok = true;
    if (!ActorAlive(s.actor)) return false;
    if (ReadU32(s.actor + kOffDisabled, &ok) & kMaskDisabled || !ok) return false;
    if (g_off.bHidden >= 0 && g_off.bHiddenMask && (ReadU32(s.actor + g_off.bHidden) & g_off.bHiddenMask)) return false;
    uintptr_t data = ReadU32(s.actor + kOffAttached, &ok);
    uint32_t num = ReadU32(s.actor + kOffAttached + 4);
    if (!ok || !data || num < 1 || num > 16) return false;
    uintptr_t ghost = ReadU32(data, &ok);
    if (!ok || !ghost || g_off.hiddenGame < 0) return false;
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

void Off(const char* why)
{
    if (g_cur >= 0 && why) Log("plant: the det-pack put away (%s)", why);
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
    float loc[3];
    if (!ActorPos(pawn, loc)) return;
    float s = g_cfg.worldScale;
    // a plant that did not take (the ghost still shown 4 s on): it can be tried again
    for (int i = 0; i < g_nSites; i++)
        if (g_sites[i].done && now - g_sites[i].doneAt > 4000 && now - g_sites[i].doneAt < 4500 && Armed(g_sites[i])) {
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
        if (g_cur >= 0) Log("plant: a det-pack spot %.1f m away - the det-pack by the player, take it with a grip, put it on the spot", best / s);
    }
    if (g_cur < 0) return;
    Site& site = g_sites[g_cur];
    if (!Armed(site)) { Off("the game's plant is off"); return; }
    if (Dist(loc, site.home) > (g_cfg.plantNear + 2.0f) * s) { Off("walked away"); return; }
    float local[3];
    if (!CameraWorldToVR(site.home, local)) return;   // (vr.cpp lets it go after 400 ms without news)
    g_blockUse = 1;
    VRSetPlantSite(true, local);
    if (VRPlantPlaced()) {
        site.done = true;
        site.doneAt = now;
        g_xUntil = now + 1500;
        Log("plant: the det-pack on its spot - the use button held for the game");
        Off(nullptr);
    }
}

bool PlantBlocksUse() { return g_cfg.plantByHand && g_blockUse; }
bool PlantWantInteract() { return GetTickCount() < g_xUntil; }
