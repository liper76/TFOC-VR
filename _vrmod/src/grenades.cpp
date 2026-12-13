// Grenades in the hand (TWFC-VR's, like Half-Life: Alyx). Dormant in this game (no grenades; vr.cpp LeftPocket takes
// the T.E.C.H. items from the belt's pockets). The free left hand squeezes at the body (the "pouch") - the game's offensive equipment button (d-pad left) is pressed for it and the projectile
// the player then throws is caught and kept in the hand. The left trigger arms it; letting go throws it with the
// hand's own motion (GrenadeThrowScale), flown by the mod along an arc (GrenadeGravity) up to the first thing in the
// way, where the game's physics takes it again. An unarmed grenade let go is parked out of the world and is the next
// one taken (no new throw then).
//
// Memory is read with ReadU32 (no __try: dgVoodoo's exception handler hung on faults); actors are moved with
// UWorld::FarMoveActor and the world's line check (pull.cpp).
#include "common.h"
#include <math.h>
#include <unordered_map>
#include <vector>
#include <algorithm>

namespace {

struct {
    bool ready, failed;
    int velocity, instigator, rotation, rotationRate, comps, scale;
} g_off;

bool InitOffsets()
{
    if (g_off.ready) return true;
    if (g_off.failed) return false;
    g_off.velocity = PropOffset("Engine.Actor.Velocity");
    g_off.instigator = PropOffset("Engine.Actor.Instigator");
    g_off.rotation = PropOffset("Engine.Actor.Rotation");
    g_off.rotationRate = PropOffset("Engine.Actor.RotationRate");
    g_off.comps = PropOffset("Engine.Actor.Components");
    g_off.scale = PropOffset("Engine.PrimitiveComponent.Scale");
    if (g_off.velocity < 0 || g_off.instigator < 0) {
        g_off.failed = true;
        Log("grenades: actor offsets not found - no grenades in the hand");
        return false;
    }
    g_off.ready = true;
    Log("grenades: Velocity +0x%X, Instigator +0x%X, Rotation +0x%X, RotationRate +0x%X, Scale +0x%X", g_off.velocity,
        g_off.instigator, g_off.rotation, g_off.rotationRate, g_off.scale);
    return true;
}

// a projectile class (1-cycle classId cache — zero per-actor ReadProcessMemory during ForEachActor!):
// 0 no, 1 a projectile, 2 a thrown one (grenade, mine, ...)
uintptr_t g_projCls[0x2000];
int8_t g_projCid[0x2000];
int ProjectileKind(uintptr_t actor)
{
    if (actor < 0x10000 || (actor & 3)) return 0;
    bool ok = false;
    uint32_t h = ReadU32(actor + 0x14, &ok);
    if (!ok) return 0;
    uint16_t cid = (uint16_t)(h & 0x1FFFu);
    uintptr_t c = ClassByIdFast(cid);
    if (!c) c = ObjClass(actor);
    if (!c) return 0;
    if (g_projCls[cid] != c) {
        char n[128] = {};
        int k = 0;
        if (ObjName(c, n, sizeof n) && strstr(n, "Projectile")) {
            k = 1;
            if ((strstr(n, "Grenade") || strstr(n, "Mine") || strstr(n, "Flash") || strstr(n, "Emp") || strstr(n, "EMP") ||
                 strstr(n, "Bomb") || strstr(n, "Equip")) && !strstr(n, "Launcher"))
                k = 2;
        }
        g_projCls[cid] = c;
        g_projCid[cid] = (int8_t)k;
    }
    return g_projCid[cid];
}

uintptr_t Instigator(uintptr_t a) { return ReadU32(a + g_off.instigator); }

struct ScanCtx { std::vector<uintptr_t>* out; uintptr_t pawn; };
// the player's projectiles now in the world
void PlayerProjectiles(uintptr_t pawn, std::vector<uintptr_t>& out)
{
    out.clear();
    ScanCtx c = { &out, pawn };
    ForEachActor([](uintptr_t a, void* p) {
        ScanCtx& c = *(ScanCtx*)p;
        if (ProjectileKind(a) && Instigator(a) == c.pawn) c.out->push_back(a);
        return c.out->size() < 256;
    }, &c);
}

void SetVelocity(uintptr_t a, const float v[3])
{
    if (!ActorAlive(a)) return;
    float* f = (float*)(a + g_off.velocity);
    f[0] = v[0]; f[1] = v[1]; f[2] = v[2];
}

void TurnWithHand(uintptr_t a, const float fwd[3])
{
    if (g_off.rotation < 0 || !ActorAlive(a)) return;
    int* rot = (int*)(a + g_off.rotation);
    rot[0] = (int)(asinf(fmaxf(-1.0f, fminf(1.0f, fwd[2]))) * 65536.0f / 6.2831853f);
    rot[1] = (int)(atan2f(fwd[1], fwd[0]) * 65536.0f / 6.2831853f);
    rot[2] = 0;
}

int g_savedRate[3];
void Spin(uintptr_t a, bool on)
{
    if (g_off.rotationRate < 0 || !ActorAlive(a)) return;
    int* rate = (int*)(a + g_off.rotationRate);
    if (!on) { memcpy(g_savedRate, rate, sizeof g_savedRate); memset(rate, 0, sizeof g_savedRate); }
    else memcpy(rate, g_savedRate, sizeof g_savedRate);
}

// the caught grenade drawn at GrenadeScale (its meshes and effects, not its collision)
void Shrink(uintptr_t a)
{
    if (g_off.comps < 0 || g_off.scale < 0) return;
    bool ok = false;
    uintptr_t arr = ReadU32(a + g_off.comps, &ok);
    int n = (int)ReadU32(a + g_off.comps + 4);
    int k = 0;
    for (int i = 0; ok && arr && i < n && i < 32; i++) {
        uintptr_t comp = ReadU32(arr + i * 4);
        if (!comp || !IsLiveObject(comp)) continue;
        uintptr_t cls = ObjClass(comp);
        char cn[96] = {};
        if (!cls || !ObjName(cls, cn, sizeof cn)) continue;
        if (strstr(cn, "MeshComponent") || strstr(cn, "ParticleSystemComponent")) {
            *(float*)(comp + g_off.scale) = fmaxf(g_cfg.grenadeScale, 0.05f);
            k++;
        }
    }
    Log("grenades: %d of its %d components drawn at %.2f", k, n, g_cfg.grenadeScale);
}

enum State { Idle, Waiting, Holding };
State g_state;
DWORD g_stateAt;
uintptr_t g_grenade, g_spare;
float g_sparePos[3];
bool g_armed;
std::vector<uintptr_t> g_before;   // the player's projectiles already flying when the grenade was asked for
volatile long g_reqGrab, g_reqArm, g_reqRelease, g_wantPress;
const int g_hand = 0;              // the left hand takes them

struct Flight { uintptr_t actor; float pos[3], vel[3]; DWORD since; } g_fly;
float g_prevPos[3], g_vel[3];
bool g_prevValid;
LARGE_INTEGER g_prevT;

void FlyStep(uintptr_t pawn, float dt, DWORD now)
{
    Flight& f = g_fly;
    if (!ActorAlive(f.actor) || now - f.since > 5000) { f.actor = 0; return; }
    if (dt <= 0.0f) return;
    float next[3], vel[3] = { f.vel[0], f.vel[1], f.vel[2] - 9.8f * CameraWorldScale() * g_cfg.grenadeGravity * dt };
    for (int k = 0; k < 3; k++) next[k] = f.pos[k] + (f.vel[k] + vel[k]) * 0.5f * dt;
    memcpy(f.vel, vel, sizeof vel);
    // (just out of the hand the robot's own gun and body are around it: walls only at first)
    if (!WorldLineClear(pawn, f.pos, next, now - f.since >= 150)) {
        SetVelocity(f.actor, f.vel);   // something in the way: the game's physics takes it from here
        if (g_cfg.logFps) Log("grenades: hit something after %.2f s", (now - f.since) / 1000.0f);
        f.actor = 0;
        return;
    }
    ActorMoveTo(f.actor, next);
    SetVelocity(f.actor, f.vel);
    memcpy(f.pos, next, sizeof next);
}

void LetGo(const float hand[3])
{
    if (g_armed) {
        float v[3];
        for (int k = 0; k < 3; k++) v[k] = g_vel[k] * g_cfg.grenadeThrowScale;
        ActorMoveTo(g_grenade, hand);
        SetVelocity(g_grenade, v);
        Spin(g_grenade, true);
        if (g_cfg.grenadeGravity > 0.0f) g_fly = { g_grenade, { hand[0], hand[1], hand[2] }, { v[0], v[1], v[2] }, GetTickCount() };
        VRBuzz(g_hand, 0.5f, 0.04f);
        Log("grenades: thrown at %.0f units/s", sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]));
    } else {
        g_spare = g_grenade;   // back into the pouch: it waits out of the world for the next grab
        g_sparePos[0] = hand[0]; g_sparePos[1] = hand[1]; g_sparePos[2] = hand[2] - 60000.0f;
        VRBuzz(g_hand, 0.2f, 0.03f);
        Log("grenades: put back");
    }
    g_grenade = 0;
    g_state = Idle;
}

}   // namespace

void GrenadeGrab() { g_reqGrab = 1; }
void GrenadeArm() { g_reqArm = 1; }
void GrenadeRelease() { g_reqRelease = 1; }
bool GrenadeHeld() { return g_state != Idle; }
bool GrenadeWantPress() { return InterlockedExchange(&g_wantPress, 0) != 0; }

// game thread, once per frame; pawn = the first-person pawn (0 = none)
void GrenadesUpdate(uintptr_t pawn)
{
    static LARGE_INTEGER s_freq = {};
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    float dt = (g_prevT.QuadPart && s_freq.QuadPart) ? fminf((float)(t.QuadPart - g_prevT.QuadPart) / s_freq.QuadPart, 0.1f) : 0.0f;
    g_prevT = t;
    bool grab = InterlockedExchange(&g_reqGrab, 0) != 0, arm = InterlockedExchange(&g_reqArm, 0) != 0,
         release = InterlockedExchange(&g_reqRelease, 0) != 0;
    if (!pawn || !g_cfg.grenadeGrab || !WeaponsRobotForm() || EngineIsNetworkClient(pawn) || !ActorsReady(pawn) || !InitOffsets()) {
        if (g_grenade && ActorAlive(g_grenade)) Spin(g_grenade, true);
        g_state = Idle;
        g_grenade = g_spare = g_fly.actor = 0;
        g_prevValid = false;
        memset(g_vel, 0, sizeof g_vel);
        InterlockedExchange(&g_wantPress, 0);
        return;
    }
    float pos[3], fwd[3];
    bool hand = HandWorldPose(pawn, g_hand, pos, fwd);
    if (hand) {
        for (int k = 0; k < 3; k++)
            if (!_finite(pos[k]) || !_finite(fwd[k])) { hand = false; break; }
    }
    // A tracking gap or reset must not retain a previous throw's speed.
    if (!hand || !g_prevValid) memset(g_vel, 0, sizeof g_vel);
    if (hand && g_prevValid && dt > 0) {   // the hand's own motion in the world (walking adds to a throw)
        float dx = pos[0] - g_prevPos[0], dy = pos[1] - g_prevPos[1], dz = pos[2] - g_prevPos[2];
        float stepDist = sqrtf(dx * dx + dy * dy + dz * dz);
        // Reject snap-turn / teleport spikes (> 0.45 m in one frame) so velocity never explodes
        if (stepDist <= 0.45f * CameraWorldScale()) {
            float a = fminf(dt / 0.03f, 1.0f);
            for (int k = 0; k < 3; k++) g_vel[k] += ((pos[k] - g_prevPos[k]) / dt - g_vel[k]) * a;
        }
    }
    if (hand) memcpy(g_prevPos, pos, sizeof pos);
    g_prevValid = hand;
    DWORD now = GetTickCount();
    float held[3];   // only valid while the hand is tracked
    if (hand) for (int k = 0; k < 3; k++) held[k] = pos[k] + fwd[k] * 10.0f;

    // If tracking disappears before the projectile arrives, leave it to the game.
    // Do not catch a new projectile using a missing hand pose.
    if (!hand && g_state == Waiting) {
        g_state = Idle;
        InterlockedExchange(&g_wantPress, 0);
    }

    if (grab && hand && g_state == Idle) {
        if (g_spare && ActorAlive(g_spare)) {   // the one put back
            g_grenade = g_spare;
            g_spare = 0;
            g_state = Holding;
            g_armed = false;
            VRBuzz(g_hand, 0.5f, 0.05f);
            Log("grenades: the put-back one taken again");
        } else {
            g_spare = 0;
            PlayerProjectiles(pawn, g_before);
            g_wantPress = 1;   // the game's equipment button (vr.cpp)
            g_state = Waiting;
            g_stateAt = now;
            g_armed = false;
        }
    }
    if (arm && g_state != Idle && !g_armed) {
        g_armed = true;
        VRBuzz(g_hand, 0.3f, 0.03f);
        Log("grenades: armed");
    }
    if (g_state == Waiting) {
        std::vector<uintptr_t> cur;
        PlayerProjectiles(pawn, cur);
        uintptr_t got = 0;
        int gotKind = 0;
        for (uintptr_t a : cur) {
            if (std::find(g_before.begin(), g_before.end(), a) != g_before.end()) continue;
            int k = ProjectileKind(a);
            char cn[96] = "?";
            if (uintptr_t c = ObjClass(a)) ObjName(c, cn, sizeof cn);
            Log("grenades: new projectile %s %08X%s", cn, (unsigned)a, k == 2 ? " (thrown kind)" : "");
            if (k > gotKind) { got = a; gotKind = k; }
            g_before.push_back(a);
        }
        if (got && gotKind == 2) {
            g_grenade = got;
            g_state = Holding;
            Spin(g_grenade, false);
            Shrink(g_grenade);
            VRBuzz(g_hand, 0.5f, 0.05f);
            Log("grenades: in the hand (%08X)", (unsigned)g_grenade);
        } else if (now - g_stateAt > 1500) {
            Log("grenades: the game threw none");
            g_state = Idle;
        }
    }
    static DWORD spareCheck;
    if (g_spare && now - spareCheck > 500) {
        spareCheck = now;
        if (!ActorAlive(g_spare)) g_spare = 0;
    }
    if (g_spare) {
        float zero[3] = {};
        ActorMoveTo(g_spare, g_sparePos);
        SetVelocity(g_spare, zero);
    }
    if (g_fly.actor) FlyStep(pawn, dt, now);
    if (g_state == Holding) {
        // The projectile can explode between consecutive updates. Validate every frame
        // before moving it or writing Rotation/RotationRate, including the release path.
        if (!ActorAlive(g_grenade)) {
            Log("grenades: gone from the hand");
            g_state = Idle;
            g_grenade = 0;
            return;
        }
        if (!hand) {
            // Drop an armed grenade where it actually is, without stale throw velocity;
            // put an unarmed one back. ActorPos may fail after destruction/level changes.
            float last[3];
            bool valid = ActorAlive(g_grenade) && ActorPos(g_grenade, last);
            if (valid) for (int k = 0; k < 3; k++) if (!_finite(last[k])) valid = false;
            if (valid) LetGo(last);
            else {
                if (ActorAlive(g_grenade)) {
                    SetVelocity(g_grenade, g_vel);   // zero after tracking loss
                    Spin(g_grenade, true);
                }
                g_grenade = 0;
                g_state = Idle;
            }
            Log("grenades: hand tracking lost - released without a throw");
            return;
        }
        if (release) { LetGo(held); return; }
        float zero[3] = {};
        ActorMoveTo(g_grenade, held);
        TurnWithHand(g_grenade, fwd);
        SetVelocity(g_grenade, zero);
    } else if (release && g_state == Waiting) {
        g_reqRelease = 1;   // let go before the grenade came: handled when it does
    }
}
