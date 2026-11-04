// Contact melee (TWFC-VR's MeleeContact): a punch strikes only when the fist really reaches another robot - a swing
// through the air does nothing (no attack animation, no lunge). The game's own melee attack (RS) is started at the
// moment of contact; it picks its target itself (the robot in front).
//
// The robots: the world's pawn list (WorldInfo.PawnList -> Pawn.NextPawn), the live ones (health > 0) other than the
// player. A robot's body: an upright cylinder at its location, MeleeHitRadius across (height twice that each way).
// The fist: the hand's world position and MeleeReach (metres) in front of it, swept from the last update.
// Game thread: MeleeUpdate (each camera update); VR input: MeleeTouching.
#include "common.h"
#include <math.h>

namespace {

struct {
    bool ready, failed;
    int location, worldInfo, pawnList, nextPawn, health;
} g_off;

volatile DWORD g_touchAt[2];      // last update the hand's fist touched a robot
float g_prev[2][3];
bool g_prevValid[2];
uintptr_t g_target;
DWORD g_targetAt;
volatile long g_debug;

bool InitOffsets()
{
    if (g_off.ready) return true;
    if (g_off.failed) return false;
    g_off.location = PropOffset("Engine.Actor.Location");
    g_off.worldInfo = PropOffset("Engine.Actor.WorldInfo");
    g_off.pawnList = PropOffset("Engine.WorldInfo.PawnList");
    g_off.nextPawn = PropOffset("Engine.Pawn.NextPawn");
    g_off.health = PropOffset("Engine.Pawn.health");   // (a float, lower case in this build)
    Log("melee: Location +0x%X, WorldInfo +0x%X, PawnList +0x%X, NextPawn +0x%X, Health +0x%X", g_off.location,
        g_off.worldInfo, g_off.pawnList, g_off.nextPawn, g_off.health);
    if (g_off.location < 0 || g_off.worldInfo < 0 || g_off.pawnList < 0 || g_off.nextPawn < 0 || g_off.health < 0) {
        g_off.failed = true;
        Log("melee: pawn offsets not found - no contact melee");
        return false;
    }
    g_off.ready = true;
    return true;
}

bool ReadVec(uintptr_t a, float v[3])
{
    bool ok1 = false, ok2 = false, ok3 = false;
    uint32_t x = ReadU32(a, &ok1), y = ReadU32(a + 4, &ok2), z = ReadU32(a + 8, &ok3);
    if (!ok1 || !ok2 || !ok3) return false;
    memcpy(&v[0], &x, 4); memcpy(&v[1], &y, 4); memcpy(&v[2], &z, 4);
    return true;
}

bool Touches(const float* p, const float* at, float radius, float halfHeight)
{
    float dx = p[0] - at[0], dy = p[1] - at[1], dz = p[2] - at[2];
    return dx * dx + dy * dy < radius * radius && fabsf(dz) < halfHeight;
}

// the live robots other than the player (at most n)
int ListPawns(uintptr_t player, uintptr_t* out, int n)
{
    bool ok = false;
    uintptr_t wi = ReadU32(player + g_off.worldInfo, &ok);
    if (!ok || !wi) return 0;
    uintptr_t p = ReadU32(wi + g_off.pawnList, &ok);
    int count = 0;
    for (int guard = 0; ok && p && guard < 512 && count < n; guard++) {
        if (p != player) {
            bool hok = false;
            uint32_t raw = ReadU32(p + g_off.health, &hok);
            float health;
            memcpy(&health, &raw, 4);
            if (hok && health > 0 && ObjClass(p)) out[count++] = p;
        }
        p = ReadU32(p + g_off.nextPawn, &ok);
    }
    return count;
}

}   // namespace

void MeleeUpdate(uintptr_t pawn)
{
    if (!pawn || !g_cfg.meleeContact || !InitOffsets()) { g_prevValid[0] = g_prevValid[1] = false; return; }
    uintptr_t pawns[128];
    int n = ListPawns(pawn, pawns, 128);
    if (InterlockedExchange(&g_debug, 0)) {
        float me[3] = {};
        ReadVec(pawn + g_off.location, me);
        for (int i = 0; i < n; i++) {
            float at[3] = {};
            char name[96] = "?";
            uintptr_t c = ObjClass(pawns[i]);
            if (c) ObjName(c, name, sizeof name);
            ReadVec(pawns[i] + g_off.location, at);
            float dx = at[0] - me[0], dy = at[1] - me[1], dz = at[2] - me[2];
            uint32_t raw = ReadU32(pawns[i] + g_off.health);
            float health;
            memcpy(&health, &raw, 4);
            Log("melee debug: %08X %s health %.0f dist %.0f", (unsigned)pawns[i], name, health,
                sqrtf(dx * dx + dy * dy + dz * dz));
        }
        Log("melee debug: %d robots", n);
    }
    float loc[3];
    if (!ReadVec(pawn + g_off.location, loc)) return;
    float radius = g_cfg.meleeHitRadius, halfHeight = g_cfg.meleeHitRadius * 2.0f;
    float reach = g_cfg.meleeReach * g_cfg.worldScale;
    DWORD now = GetTickCount();
    for (int h = 0; h < 2; h++) {
        float rel[3], axes[3][3];
        if (!CameraHandPose(h, rel, axes)) { g_prevValid[h] = false; continue; }
        float pos[3] = { loc[0] + rel[0], loc[1] + rel[1], loc[2] + rel[2] };
        float head[3] = { pos[0] + axes[0][0] * reach, pos[1] + axes[0][1] * reach, pos[2] + axes[0][2] * reach };
        float prev[3] = { head[0], head[1], head[2] };
        if (g_prevValid[h]) memcpy(prev, g_prev[h], sizeof prev);
        memcpy(g_prev[h], head, sizeof head);
        g_prevValid[h] = true;
        const int kSteps = 8;
        for (int i = 0; i < n; i++) {
            float at[3];
            if (!ReadVec(pawns[i] + g_off.location, at)) continue;
            bool hit = false;
            for (int s = 0; s <= kSteps && !hit; s++) {
                float t = (float)s / kSteps, p[3], q[3];
                for (int k = 0; k < 3; k++) { p[k] = prev[k] + (head[k] - prev[k]) * t; q[k] = pos[k] + (head[k] - pos[k]) * t; }
                hit = Touches(p, at, radius, halfHeight) || Touches(q, at, radius, halfHeight);
            }
            if (!hit) continue;
            if (g_target != pawns[i] || now - g_targetAt > 600) Log("melee: %s fist reached %08X", h ? "right" : "left", (unsigned)pawns[i]);
            g_target = pawns[i];
            g_targetAt = now;
            g_touchAt[h] = now;
            break;
        }
    }
}

// VR input: the hand's fist touched a robot just now (MeleeContact=1: a punch counts only then)
bool MeleeTouching(int hand) { return hand >= 0 && hand < 2 && GetTickCount() - g_touchAt[hand] < 150; }

void MeleeDebug() { g_debug = 1; }
