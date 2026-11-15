// The game's interactive pull owns the lever's cancellation and completion. While the player holds the crossbar (a
// grip squeezed at it, vr.cpp), the lever turns as far as the hand moves it (see LeverUpdate).
#include "common.h"
#include "vrmath.h"
#include <atomic>
#include <stdio.h>
#include <string.h>

bool ActorsReady(uintptr_t pawn);
bool ActorAlive(uintptr_t actor);
bool ActorPos(uintptr_t actor, float out[3]);
void ForEachActor(bool (*fn)(uintptr_t, void*), void* context);

namespace {

// A lever's skeletal mesh (AP_InteractLever_SKEL; probed at chapter II OBJ06, TnInteractLever_4173): an upright
// U-frame on a hinge. Bone C_Robo04_XT is the hinge (still while the pull goes), C_Robo05_XT the middle of the yellow
// crossbar at the frame's top - the only bone the pull moves. The mesh's local Y is the hinge's axis (along the
// crossbar), its -X towards the player, Z up.
struct Lever {
    uintptr_t actor;
    uintptr_t component;   // 0 until its bones are bound
    int hinge, bar;        // bone indices
};
struct Bar {
    float hinge[3], bar[3];   // world
    float x[3], z[3];         // the mesh's local X and Z in the world (with its scale)
    float side[3];            // its local Y in the world, unit length: along the crossbar
};
Lever g_levers[16];
DWORD g_scanAt;
std::atomic<uintptr_t> g_current;
int g_hand = -1;
float g_handle[3], g_axes[3][3];
DWORD g_handleAt;
float g_lean[3];   // the eyes' lean wanted (world, flat): LeverLean
bool g_leanOk;

// the crossbar's path over the pull about the hinge, in the mesh's own axes and units: its angle from straight up
// (degrees, + towards the player) and its distance from the hinge. Read off the lever at OBJ06 at each quarter's middle
// of a slow pull and held at 0.01 / 0.25 (it eases in: hardly moves to 0.05); the end drawn out from them.
const float kPathT[] = { 0.0f, 0.125f, 0.25f, 0.375f, 0.625f, 0.875f, 1.0f };
const float kPathAngle[] = { -24.3f, -21.7f, -13.9f, -1.2f, 28.7f, 52.0f, 63.6f };
const float kPathRadius[] = { 178.5f, 179.0f, 179.2f, 178.8f, 176.8f, 172.8f, 171.0f };
const int kPathN = sizeof kPathT / sizeof kPathT[0];
const float kBarHalf = 70.0f;    // world units: the hand takes the crossbar within this of its middle (inside the uprights)
const float kReachEnd = 0.25f;   // metres: the crossbar pulled all the way is this far ahead of the eyes (LeanAt)

uintptr_t ArrayItem(uintptr_t owner, int offset, int index, int limit)
{
    if (!owner || offset < 0 || index < 0) return 0;
    uintptr_t data = ReadU32(owner + offset);
    uint32_t count = ReadU32(owner + offset + 4);
    return data && count <= (unsigned)limit && (unsigned)index < count ? ReadU32(data + index * 4) : 0;
}

bool Named(uintptr_t object, const char* wanted)
{
    char name[64];
    return object && ObjName(object, name, sizeof name) && !strcmp(name, wanted);
}

uintptr_t PlayerPull(uintptr_t lever, uintptr_t pawn)
{
    static const int actionOff = PropOffset("TransContent.TnInteractLever._InteractivePullAction");
    static const int pullPawn = PropOffset("TransGame.TnInteractActionInteractiveLeverPull._Pawn");
    static const int pullInput = PropOffset("TransGame.TnInteractActionInteractiveLeverPull._Input");
    static const int pullOff = PropOffset("TransGame.TnInteractActionInteractiveLeverPull._InteractivePull");
    if (actionOff < 0 || pullPawn < 0 || pullInput < 0 || pullOff < 0) return 0;
    uintptr_t action = ReadU32(lever + actionOff);
    return action && ReadU32(action + pullPawn) == pawn && ReadU32(action + pullInput) ? ReadU32(action + pullOff) : 0;
}

bool ReadFloats(uintptr_t source, float* out, int count)
{
    for (int i = 0; i < count; i++) {
        bool ok;
        uint32_t word = ReadU32(source + i * sizeof word, &ok);
        memcpy(out + i, &word, sizeof word);
        if (!ok || !isfinite(out[i])) return false;
    }
    return true;
}

void BindBar(Lever& lever)
{
    static const int components = PropOffset("Engine.Actor.Components");
    static const int meshOff = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    if (meshOff < 0) return;
    for (int i = 0; i < 32; i++) {
        uintptr_t comp = ArrayItem(lever.actor, components, i, 32);
        if (!comp || !Named(ObjClass(comp), "SkeletalMeshComponent")) continue;
        uintptr_t mesh = ReadU32(comp + meshOff);
        if (!Named(mesh, "AP_InteractLever_SKEL")) continue;
        // The skeletal reference table and bone record layout are documented in body.cpp.
        uintptr_t table = ReadU32((uintptr_t)GetModuleHandleW(nullptr) + 0x1601A60);
        unsigned index = ReadU32(mesh + 0x68);
        if (!table || index > 4096) return;
        uintptr_t ref = ReadU32(table + index * 0x20 + 8);
        unsigned count = ReadU32(table + index * 0x20 + 12);
        if (!ref || count > 400) return;
        int hinge = -1, bar = -1;
        for (unsigned k = 0; k < count; k++) {
            char name[64];
            if (!FNameStr(ReadU32(ref + k * 0x30 + 0x20), name, sizeof name)) continue;
            if (!strcmp(name, "C_Robo04_XT")) hinge = (int)k;
            else if (!strcmp(name, "C_Robo05_XT")) bar = (int)k;
        }
        if (hinge < 0 || bar < 0) return;
        lever.component = comp;
        lever.hinge = hinge;
        lever.bar = bar;
        Log("lever: the crossbar bound (hinge bone %d, crossbar bone %d)", hinge, bar);
        return;
    }
}

bool ReadBar(Lever& lever, Bar& out)
{
    static const int bases = PropOffset("Engine.SkeletalMeshComponent.SpaceBases");
    static const int localToWorld = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (bases < 0 || localToWorld < 0) return false;
    if (!lever.component) BindBar(lever);
    if (!lever.component) return false;
    uintptr_t atoms = ReadU32(lever.component + bases);
    unsigned count = ReadU32(lever.component + bases + 4);
    float h[8], b[8], m[16];
    if (!atoms || count > 400 || (unsigned)lever.hinge >= count || (unsigned)lever.bar >= count ||
        !ReadFloats(atoms + lever.hinge * 0x20, h, 8) || !ReadFloats(atoms + lever.bar * 0x20, b, 8) ||
        !ReadFloats(lever.component + localToWorld, m, 16)) return false;
    float side = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
    if (side < 0.001f) return false;
    for (int i = 0; i < 3; i++) {
        out.hinge[i] = m[12 + i] + h[4] * m[i] + h[5] * m[4 + i] + h[6] * m[8 + i];
        out.bar[i] = m[12 + i] + b[4] * m[i] + b[5] * m[4 + i] + b[6] * m[8 + i];
        out.x[i] = m[i];
        out.z[i] = m[8 + i];
        out.side[i] = m[4 + i] / side;
    }
    return true;
}

// the crossbar's place at travel t (world), `along` world units along it from its middle
void BarAt(const Bar& b, float t, float along, float out[3])
{
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    int i = 0;
    while (i < kPathN - 2 && t > kPathT[i + 1]) i++;
    float f = (t - kPathT[i]) / (kPathT[i + 1] - kPathT[i]);
    float a = (kPathAngle[i] + f * (kPathAngle[i + 1] - kPathAngle[i])) * 0.01745329f;
    float r = kPathRadius[i] + f * (kPathRadius[i + 1] - kPathRadius[i]);
    float lx = -r * sinf(a), lz = r * cosf(a);
    for (int k = 0; k < 3; k++) out[k] = b.hinge[k] + lx * b.x[k] + lz * b.z[k] + along * b.side[k];
}

// [VR] LeverReach: the eyes' lean at travel t (world, flat). The game stands the robot over a metre from the crossbar
// (its long arms reach it): the eyes lean towards the lever until the crossbar is LeverReach ahead of where the player
// stands (`from`: the eyes' base with no lean; the pawn's place, 0.24 m behind the eyes, put it 0.26 m ahead) as taken
// .. kReachEnd pulled all the way - the robot leans in to take it and comes back with it, so the hand pulls it a
// player's length (about 0.25 m back and 0.3 m down), not the robot's metre.
void LeanAt(const Bar& b, const float pawn[3], float t, float out[3])
{
    out[0] = out[1] = out[2] = 0.0f;
    float from[3];
    if (!CameraUnleanedBase(from)) memcpy(from, pawn, sizeof from);
    pawn = from;
    float dx = b.hinge[0] - pawn[0], dy = b.hinge[1] - pawn[1], l = sqrtf(dx * dx + dy * dy);
    if (l < 1.0f || g_cfg.leverReach <= 0.0f) return;
    dx /= l;
    dy /= l;
    float at[3];
    BarAt(b, t, 0.0f, at);
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    float ahead = (at[0] - pawn[0]) * dx + (at[1] - pawn[1]) * dy;
    float reach = (g_cfg.leverReach + (kReachEnd - g_cfg.leverReach) * t) * CameraWorldScale();
    float lean = fmaxf(ahead - reach, 0.0f);
    out[0] = dx * lean;
    out[1] = dy * lean;
}

bool ReadProgress(uintptr_t pull, float& progress)
{
    static const int percent = PropOffset("TransGame.TnInteractivePull._PercentComplete");
    return percent >= 0 && ReadFloats(pull + percent, &progress, 1) && progress >= 0.0f && progress <= 1.0f;
}

// the pull's own time for all of it with the stick held back (seconds; 2 at OBJ06): a heavy lever's is longer
float PullDuration(uintptr_t pull)
{
    static const int duration = PropOffset("TransGame.TnInteractivePull._InputDuration");
    float d = 0.0f;
    return duration >= 0 && ReadFloats(pull + duration, &d, 1) && d > 0.2f && d < 60.0f ? d : 2.0f;
}

// the pull's travel set (both ways), and the lever's two animation nodes with it
void SetTravel(uintptr_t pull, float value)
{
    static const int percent = PropOffset("TransGame.TnInteractivePull._PercentComplete");
    static const int master = PropOffset("TransGame.TnInteractivePull._MasterAnimator");
    static const int slave = PropOffset("TransGame.TnInteractivePull._SlaveAnimator");
    static const int desired = PropOffset("TransGame.TnAnimNodeInteractivePull._DesiredPullPosition");
    if (percent < 0 || master < 0 || slave < 0 || desired < 0) return;
    uintptr_t animators[] = { ReadU32(pull + master), ReadU32(pull + slave) };
    if (!WriteProcessMemory(GetCurrentProcess(), (void*)(pull + percent), &value, sizeof value, nullptr)) return;
    for (uintptr_t animator : animators)
        if (animator) WriteProcessMemory(GetCurrentProcess(), (void*)(animator + desired), &value, sizeof value, nullptr);
}

// [VR] the lever turns as far as the hand moves it (user, 2026-11-15: "the hand disappears, is not on the handle, the
// handle does not follow the hand"; HANDOFF item 12: the hand stays where it took it, a heavy lever moves slowly).
// Held: the travel is the one that puts the crossbar (where the hand took it along it) nearest the hand - its place on
// its own arc (BarAt) less the eyes' lean then (LeanAt), against the hand's place in the room (the lean taken out of it,
// so the lean following the travel does not feed back) and where on the crossbar it took it. The lever goes there at
// most 1.5x its own pace with the stick (2x that back): a heavy lever lags the hand, the robot's hand stays on the
// crossbar. Near the end (0.9) the game finishes the pull itself (the stick held back).
struct Hold {
    uintptr_t lever;
    int hand;
    float along;       // where on the crossbar the hand took it (world units from its middle)
    float offset[3];   // the crossbar (less the lean) less the hand's place in the room, when taken
    float travel;      // the travel set (the game's own runs on between)
    bool finishing;    // the hand at the end: the game finishes the pull (the stick held back)
    DWORD at;
};
Hold g_hold = { 0, -1 };
std::atomic<bool> g_push;
std::atomic<float> g_heldProgress{ -1.0f };

void Scan()
{
    for (auto& lever : g_levers) if (lever.actor && !ActorAlive(lever.actor)) lever = {};
    ForEachActor([](uintptr_t actor, void*) {
        if (!Named(ObjClass(actor), "TnInteractLever")) return true;
        Lever* free = nullptr;
        for (auto& lever : g_levers) {
            if (lever.actor == actor) return true;
            if (!lever.actor && !free) free = &lever;
        }
        if (!free) return false;
        *free = { actor, 0, -1, -1 };
        return true;
    }, nullptr);
}

void Off()
{
    g_hold.hand = -1;
    g_leanOk = false;
    g_push = false;
    g_heldProgress = -1.0f;
    if (!g_current) return;
    g_current = 0;
    g_hand = -1;
    float zero[3] = {};
    VRSetLever(0, zero, zero, false);
    Log("lever: native interaction ended");
}

} // namespace

bool LeverHandPose(int hand, float world[3], float axes[3][3])
{
    if (g_hand != hand || GetTickCount() - g_handleAt > 100) return false;
    memcpy(world, g_handle, sizeof g_handle);
    memcpy(axes, g_axes, sizeof g_axes);
    return true;
}

bool LeverInteractionActive() { return g_current.load() != 0; }
bool LeverLean(float world[3])
{
    if (!g_current.load() || !g_leanOk) return false;
    memcpy(world, g_lean, sizeof g_lean);
    return true;
}
bool LeverWantsPush() { return g_push.load(); }
float LeverHeldProgress() { return g_heldProgress.load(); }

void LeverUpdate(uintptr_t pawn)
{
    if (!g_cfg.leverByHand || !pawn || !WeaponsRobotForm() || !ActorsReady(pawn)) { Off(); return; }
    DWORD now = GetTickCount();
    if (now - g_scanAt > 1000) { g_scanAt = now; Scan(); }
    float p[3];
    if (!ActorPos(pawn, p)) { Off(); return; }
    float radius = g_cfg.leverNear * CameraWorldScale();
    for (auto& lever : g_levers) {
        float at[3];
        if (!lever.actor || !ActorPos(lever.actor, at)) continue;
        float dx = at[0] - p[0], dy = at[1] - p[1];
        if (dx * dx + dy * dy > radius * radius || fabsf(at[2] - p[2]) > radius) continue;
        uintptr_t pull = PlayerPull(lever.actor, pawn);
        if (!pull) continue;
        if (g_current != lever.actor) {
            Log("lever: native pull %08X started (%.1f s for all of it)", (unsigned)pull, PullDuration(pull));
            g_current = lever.actor;
            g_hold.hand = -1;
        }
        Bar bar = {};
        bool known = ReadBar(lever, bar);
        float progress = -1.0f;
        bool progressOk = ReadProgress(pull, progress);
        bool holding = g_hold.hand >= 0 && g_hold.lever == lever.actor;
        float ws = CameraWorldScale();

        // the eyes lean to the crossbar (at the travel set while held: the game's own runs on between)
        g_leanOk = known && progressOk;
        if (g_leanOk) LeanAt(bar, p, holding ? g_hold.travel : progress, g_lean);
        // the crossbar's two ends for the grip (vr.cpp: a squeezed hand that comes near it takes it)
        float ends[2][3], local[2][3];
        for (int e = 0; e < 2; e++)
            for (int i = 0; i < 3; i++) ends[e][i] = known ? bar.bar[i] + (e ? kBarHalf : -kBarHalf) * bar.side[i] : at[i];
        if (CameraWorldToVR(ends[0], local[0]) && CameraWorldToVR(ends[1], local[1]))
            VRSetLever(lever.actor, local[0], local[1], known);

        int hand;
        float rel[3], ax[3][3];
        g_hand = -1;
        bool held = VRLeverHand(lever.actor, hand);
        bool handOk = held && CameraHandPose(hand, rel, ax);
        static DWORD logged;
        bool tell = now - logged >= 500;
        if (tell) {
            logged = now;
            // (the model's crossbar against the drawn one: how far the path read at OBJ06 is off on this lever)
            float model[3] = {}, hr[3], hax[3][3];
            if (known && progressOk) BarAt(bar, progress, 0.0f, model);
            bool head = CameraHeadPose(hr, hax);
            float ahead = 0.0f, below = 0.0f;
            if (known && head) {
                float fx = bar.hinge[0] - p[0], fy = bar.hinge[1] - p[1], fl = fmaxf(sqrtf(fx * fx + fy * fy), 1.0f);
                ahead = ((bar.bar[0] - p[0] - hr[0]) * fx + (bar.bar[1] - p[1] - hr[1]) * fy) / fl / ws;
                below = (p[2] + hr[2] - bar.bar[2]) / ws;
            }
            Log("lever: pull %.2f, crossbar %.0f %.0f %.0f%s (model off %.0f uu; %.2f m ahead of the eyes, %.2f m under), "
                "lean %.2f m; held by %d%s", progress, bar.bar[0], bar.bar[1], bar.bar[2], known ? "" : " (not bound)",
                known && progressOk ? sqrtf((model[0] - bar.bar[0]) * (model[0] - bar.bar[0]) +
                                            (model[1] - bar.bar[1]) * (model[1] - bar.bar[1]) +
                                            (model[2] - bar.bar[2]) * (model[2] - bar.bar[2])) : -1.0f,
                ahead, below, g_leanOk ? sqrtf(g_lean[0] * g_lean[0] + g_lean[1] * g_lean[1]) / ws : 0.0f,
                held ? hand : -1, held && !handOk ? " (no hand pose)" : "");
        }
        if (!held || !known || !handOk || !progressOk) {
            if (g_hold.hand >= 0) Log("lever: let go at %.2f", progress);
            g_hold.hand = -1;
            g_heldProgress = -1.0f;
            g_push = held;   // (no crossbar or no hand pose: the stick back pulls it at the game's speed, as before)
            return;
        }
        // the hand's place in the room: in the world less the eyes' lean now (the hands go with the eyes)
        float lean[3], room[3];
        CameraLeverLean(lean);
        for (int i = 0; i < 3; i++) room[i] = p[i] + rel[i] - lean[i];
        float b[3], l[3];
        if (g_hold.lever != lever.actor || g_hold.hand != hand) {
            g_hold.lever = lever.actor;
            g_hold.hand = hand;
            float s = 0.0f;
            for (int i = 0; i < 3; i++) s += (p[i] + rel[i] - bar.bar[i]) * bar.side[i];
            g_hold.along = s < -kBarHalf ? -kBarHalf : s > kBarHalf ? kBarHalf : s;
            g_hold.travel = progress;
            g_hold.finishing = false;
            g_hold.at = now;
            BarAt(bar, progress, g_hold.along, b);
            LeanAt(bar, p, progress, l);
            for (int i = 0; i < 3; i++) g_hold.offset[i] = b[i] - l[i] - room[i];
            Log("lever: taken by the %s hand %.2f m from the crossbar, %.2f m along it, at %.2f (%.1f s for all of it)",
                hand ? "right" : "left", sqrtf(g_hold.offset[0] * g_hold.offset[0] + g_hold.offset[1] * g_hold.offset[1] +
                                               g_hold.offset[2] * g_hold.offset[2]) / ws,
                g_hold.along / ws, progress, PullDuration(pull));
            // the hand's way (headset local space, metres; the lean does not change it): for the tests
            char way[256];
            int n = 0;
            for (int q = 1; q <= 4 && n < (int)sizeof way - 48; q++) {
                float t = q * 0.25f, w[3], v[3];
                BarAt(bar, t, g_hold.along, b);
                LeanAt(bar, p, t, l);
                for (int i = 0; i < 3; i++) w[i] = b[i] - l[i] - g_hold.offset[i] + lean[i];
                if (CameraWorldToVR(w, v)) n += snprintf(way + n, sizeof way - n, " %.2f at %.2f %.2f %.2f;", t, v[0], v[1], v[2]);
            }
            way[n] = 0;
            Log("lever: the hand's way:%s", way);
        }
        // the travel that puts the crossbar nearest the hand
        float want = 0.0f, nearest = 1e30f;
        for (int k = 0; k <= 100; k++) {
            float t = k * 0.01f, d = 0.0f;
            BarAt(bar, t, g_hold.along, b);
            LeanAt(bar, p, t, l);
            for (int i = 0; i < 3; i++) {
                float e = b[i] - l[i] - g_hold.offset[i] - room[i];
                d += e * e;
            }
            if (d < nearest) { nearest = d; want = t; }
        }
        float dur = PullDuration(pull), dt = fminf((now - g_hold.at) / 1000.0f, 0.1f);
        g_hold.at = now;
        float up = 1.5f / dur * dt, down = 3.0f / dur * dt, move = want - g_hold.travel;
        float next = g_hold.travel + (move > up ? up : move < -down ? -down : move);
        if (!g_hold.finishing && want >= 0.9f && next >= 0.85f) {
            g_hold.finishing = true;
            Log("lever: the hand at the end (%.2f) - the game finishes it", next);
        }
        if (g_hold.finishing) {
            g_hold.travel = fmaxf(progress, next);
            g_push = true;
        } else {
            g_hold.travel = next;
            SetTravel(pull, next);
            // (the stick back while the hand is not going back: the game's own decay between the writes would
            // shake it)
            g_push = want > next - 0.01f;
        }
        g_heldProgress = g_hold.travel;
        // the robot's hand on the crossbar as drawn, where along it the hand took it, turned as the controller is
        for (int i = 0; i < 3; i++) g_handle[i] = bar.bar[i] + g_hold.along * bar.side[i];
        memcpy(g_axes, ax, sizeof g_axes);
        g_hand = hand;
        g_handleAt = now;
        if (tell)
            Log("lever: the hand %.2f m from the crossbar's way, wants %.2f -> %.2f%s", sqrtf(nearest) / ws, want,
                g_hold.travel, g_hold.finishing ? " (the game finishes it)" : "");
        return;
    }
    Off();
}
