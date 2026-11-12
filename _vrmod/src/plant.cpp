// [VR] PlantByHand: the det-pack plant (chapter IV, "Plant a Det-Pack on the Tomb Cave In") by hand. The game's
// TnInteractDetpack shows a white ghost of the det-pack on the wall and plants it on the use button (X) within 3 m,
// facing it. Here, once the player is within PlantNear metres of an armed one, the ghost itself (the actor: its
// StaticMeshComponent sits at the actor's origin) floats out to the player's front-left at chest height; a grip
// squeezed with the hand at it takes it into the palm; let go within PlantSnap metres of the spot it snaps back there
// and the mod holds X for the game - the game's own plant plays from there. Let go elsewhere it floats back by the
// player. The plain grip-use (X) is off while one floats by the player, so the plant cannot happen from afar.
// Walking away (or a transform, a scene) puts the ghost back on the wall.
//
// Memory is read with ReadU32; the actor is moved with FarMoveActor (pull.cpp ActorMoveTo).
#include "common.h"
#include <math.h>
#include <string.h>

void VRBuzz(int hand, float amplitude, float seconds);   // vr.cpp
bool ActorsReady(uintptr_t pawn);                        // pull.cpp
bool ActorAlive(uintptr_t a);
bool ActorPos(uintptr_t a, float out[3]);
bool ActorMoveTo(uintptr_t a, const float p[3]);
bool HandWorldPose(uintptr_t pawn, int h, float pos[3], float fwd[3]);
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx);

namespace {

const int kOffDisabled = 0x2E0;        // TnInteractBase._Disabled (mask 2); a PropOffset lookup of TnInteractBase stalls
const uint32_t kMaskDisabled = 2;
const int kOffAttached = 0x2E8;        // TnInteractBase.AttachedMeshes (data, num): [0] the ghost StaticMeshComponent

struct Site { uintptr_t actor; float home[3]; bool done; DWORD doneAt; };
Site g_sites[8];
int g_nSites;
DWORD g_scanAt;

enum { kIdle, kHover, kHeld } g_state;
int g_cur = -1;          // the site whose ghost is out
int g_hand = -1;         // the hand holding it
float g_at[3];           // where the ghost is now
volatile LONG g_edge[2]; // VR input: a new squeeze of the grip
volatile LONG g_down[2]; // VR input: the grip held
volatile LONG g_blockUse;
volatile DWORD g_xUntil;
bool g_nearBuzzed;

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
    // (the sites found before keep their home: the ghost may be out just now)
    for (int i = 0; i < g_nSites; i++) if (!ActorAlive(g_sites[i].actor)) { if (g_cur == i) { g_cur = -1; g_state = kIdle; } g_sites[i].actor = 0; }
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

void PutBack(const char* why)
{
    if (g_cur >= 0 && ActorAlive(g_sites[g_cur].actor)) ActorMoveTo(g_sites[g_cur].actor, g_sites[g_cur].home);
    if (g_cur >= 0) Log("plant: the det-pack back on its spot (%s)", why);
    g_cur = -1;
    g_hand = -1;
    g_state = kIdle;
}

// where it floats: front-left of the head's yaw, a hand below the eyes
bool HoverPoint(uintptr_t pawn, float out[3])
{
    float loc[3], yawUU;
    if (!ActorPos(pawn, loc) || !CameraHeadYaw(&yawUU)) return false;
    float y = yawUU * 3.14159265f / 32768.0f, s = g_cfg.worldScale;
    float fwd = 0.45f * s, left = 0.25f * s, up = g_cfg.eyeHeight - 0.45f * s;
    out[0] = loc[0] + cosf(y) * fwd + sinf(y) * left;
    out[1] = loc[1] + sinf(y) * fwd - cosf(y) * left;
    out[2] = loc[2] + up;
    return true;
}

}   // namespace

void PlantUpdate(uintptr_t pawn)
{
    static LARGE_INTEGER prev;
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    float dt = prev.QuadPart ? fminf((float)(t.QuadPart - prev.QuadPart) / f.QuadPart, 0.1f) : 0.0f;
    prev = t;
    DWORD now = GetTickCount();
    LONG edge[2] = { InterlockedExchange(&g_edge[0], 0), InterlockedExchange(&g_edge[1], 0) };
    if (!g_cfg.plantByHand || !pawn || !ActorsReady(pawn) || !Offsets() || !WeaponsRobotForm()) {
        if (g_cur >= 0) PutBack(!pawn ? "no first-person pawn" : "not in robot form");
        g_blockUse = 0;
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
        if (g_cur >= 0) {
            g_state = kHover;
            ActorPos(g_sites[g_cur].actor, g_at);
            g_nearBuzzed = false;
            Log("plant: a det-pack by the player (%.1f m from its spot) - take it with a grip, put it on the spot", best / s);
        }
    }
    if (g_cur < 0) { g_blockUse = 0; return; }
    Site& site = g_sites[g_cur];
    if (!Armed(site)) { PutBack("the game's plant is off"); g_blockUse = 0; return; }
    if (Dist(loc, site.home) > (g_cfg.plantNear + 2.0f) * s) { PutBack("walked away"); g_blockUse = 0; return; }
    g_blockUse = 1;
    if (g_state == kHover) {
        float want[3];
        if (HoverPoint(pawn, want)) {
            float k = 1.0f - expf(-dt / 0.25f);
            for (int j = 0; j < 3; j++) g_at[j] += (want[j] - g_at[j]) * k;
            ActorMoveTo(site.actor, g_at);
        }
        for (int h = 0; h < 2; h++) {
            float hp[3], hf[3];
            if (!HandWorldPose(pawn, h, hp, hf)) continue;
            float hd = Dist(hp, g_at);
            bool atIt = hd < 0.35f * s;
            if (edge[h]) {
                Log("plant: the %s hand %.2f m from the det-pack (%.0f %.0f %.0f / %.0f %.0f %.0f)%s", h ? "right" : "left", hd / s,
                    hp[0], hp[1], hp[2], g_at[0], g_at[1], g_at[2], edge[h] ? " - grip" : "");
            }
            if (atIt && !g_nearBuzzed) { g_nearBuzzed = true; VRBuzz(h, 0.15f, 0.03f); }
            if (edge[h] && atIt) {
                g_state = kHeld;
                g_hand = h;
                VRBuzz(h, 0.4f, 0.05f);
                Log("plant: the det-pack taken in the %s hand", h ? "right" : "left");
                break;
            }
        }
    } else if (g_state == kHeld) {
        float hp[3], hf[3];
        if (HandWorldPose(pawn, g_hand, hp, hf)) {
            for (int j = 0; j < 3; j++) g_at[j] = hp[j] + hf[j] * 10.0f;
            float d = Dist(g_at, site.home);
            if (d < g_cfg.plantSnap * s) {   // close: a pull towards the spot (the ghost moves into place)
                float k = 1.0f - d / (g_cfg.plantSnap * s);
                for (int j = 0; j < 3; j++) g_at[j] += (site.home[j] - g_at[j]) * k * 0.5f;
            }
            ActorMoveTo(site.actor, g_at);
        }
        if (!g_down[g_hand]) {
            float d = Dist(g_at, site.home);
            if (d < g_cfg.plantSnap * s) {
                ActorMoveTo(site.actor, site.home);
                site.done = true;
                site.doneAt = now;
                g_xUntil = now + 1500;
                VRBuzz(g_hand, 0.7f, 0.1f);
                Log("plant: the det-pack put on its spot (%.2f m off) - planting", d / s);
                g_cur = -1;
                g_hand = -1;
                g_state = kIdle;
                g_blockUse = 0;
                return;
            }
            VRBuzz(g_hand, 0.2f, 0.03f);
            Log("plant: the det-pack let go %.1f m from its spot - it floats back by the player", d / s);
            g_state = kHover;
            g_hand = -1;
            g_nearBuzzed = true;
        }
    }
}

// VR input thread: the grips
void PlantGrip(int h, bool pressed, bool down)
{
    if (h < 0 || h > 1) return;
    if (pressed) InterlockedExchange(&g_edge[h], 1);
    InterlockedExchange(&g_down[h], down ? 1 : 0);
}
bool PlantBlocksUse() { return g_cfg.plantByHand && g_blockUse; }
bool PlantWantInteract() { return GetTickCount() < g_xUntil; }
