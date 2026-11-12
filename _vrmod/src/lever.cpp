// [VR] LeverByHand: the game's levers (TnInteractLever, "GrabLever") pulled by hand. In the game a lever is taken
// with the use button (X: the grip, vr.cpp GripUse) - the player is put in front of it, the gun goes away - and then
// pulled with the left stick held back (TnInputOverrideModuleStickPull) until it is through. Here, once a lever is
// taken (an enabled lever within LeverNear metres and no gun in the hand), its place goes to vr.cpp (VRSetLever,
// headset local space): with a grip held the hand pulled back towards the player is the stick held back, by how far
// (LeverPull metres for all of it); the stick itself is still there while no grip is held.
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

const int kOffDisabled = 0x2E0;        // TnInteractBase._Disabled (mask 2), as plant.cpp
const uint32_t kMaskDisabled = 2;

uintptr_t g_levers[16];
int g_nLevers;
DWORD g_scanAt;
uintptr_t g_cur;
bool g_grabbed;

bool IsLever(uintptr_t a)
{
    uintptr_t c = ObjClass(a);
    char n[96] = {};
    return c && ObjName(c, n, sizeof n) && strstr(n, "TnInteractLever");
}

bool Enabled(uintptr_t a)
{
    bool ok = true;
    if (!ActorAlive(a)) return false;
    uint32_t v = ReadU32(a + kOffDisabled, &ok);
    return ok && !(v & kMaskDisabled);
}

void Scan()
{
    for (int i = 0; i < g_nLevers; i++) if (!ActorAlive(g_levers[i])) g_levers[i] = 0;
    ForEachActor([](uintptr_t a, void*) -> bool {
        if (!IsLever(a)) return true;
        int free = -1;
        for (int i = 0; i < g_nLevers; i++) { if (g_levers[i] == a) return true; if (!g_levers[i] && free < 0) free = i; }
        if (free < 0 && g_nLevers < 16) free = g_nLevers++;
        if (free < 0) return false;
        g_levers[free] = a;
        float p[3] = {};
        ActorPos(a, p);
        Log("lever: %08X at %.0f %.0f %.0f%s", (unsigned)a, p[0], p[1], p[2], Enabled(a) ? "" : " (disabled)");
        return true;
    }, nullptr);
}

void Off(const char* why)
{
    if (g_grabbed && why) Log("lever: let go (%s)", why);
    g_cur = 0;
    g_grabbed = false;
    float z[3] = {};
    VRSetLever(false, z);
}

}   // namespace

void LeverUpdate(uintptr_t pawn)
{
    DWORD now = GetTickCount();
    if (!g_cfg.leverByHand || !pawn || !ActorsReady(pawn)) { Off(!pawn ? "no first-person pawn" : "off"); return; }
    if (now - g_scanAt > 1000) { g_scanAt = now; Scan(); }
    float loc[3];
    if (!ActorPos(pawn, loc)) return;
    float s = g_cfg.worldScale, best = g_cfg.leverNear * s;
    uintptr_t cur = 0;
    float at[3] = {};
    for (int i = 0; i < g_nLevers; i++) {
        float p[3];
        if (!g_levers[i] || !ActorPos(g_levers[i], p)) continue;
        float dx = p[0] - loc[0], dy = p[1] - loc[1], d = sqrtf(dx * dx + dy * dy);
        if (d < best && fabsf(p[2] - loc[2]) < 3.0f * s && Enabled(g_levers[i])) { best = d; cur = g_levers[i]; memcpy(at, p, sizeof at); }
    }
    char hand[64] = {};
    WeaponsInHandName(hand, sizeof hand);
    bool grabbed = cur && !hand[0] && WeaponsRobotForm();   // (the game takes the gun away while a lever is held)
    if (!grabbed) { Off(!cur ? "the lever is through or away" : "the gun is back"); return; }
    if (!g_grabbed || cur != g_cur) Log("lever: %08X taken by the game, %.1f m away - the hand pulls it now", (unsigned)cur, best / s);
    g_cur = cur;
    g_grabbed = true;
    float local[3];
    if (CameraWorldToVR(at, local)) VRSetLever(true, local);
}
