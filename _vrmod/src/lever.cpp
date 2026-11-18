// The game's interactive pull owns the lever's cancellation and completion. While the player holds the crossbar (a
// grip squeezed with the hand reached out to it, vr.cpp), the lever is tilted as the hand is about a pivot under it
// (LeverRadius; see LeverUpdate).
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

// the crossbar's path over the pull about the hinge, in the mesh's own axes and units: its angle from straight up
// (degrees, + towards the player) and its distance from the hinge. Read off the lever at OBJ06 at each quarter's middle
// of a slow pull and held at 0.01 / 0.25 (it eases in: hardly moves to 0.05); the end drawn out from them.
const float kPathT[] = { 0.0f, 0.125f, 0.25f, 0.375f, 0.625f, 0.875f, 1.0f };
const float kPathAngle[] = { -24.3f, -21.7f, -13.9f, -1.2f, 28.7f, 52.0f, 63.6f };
const float kPathRadius[] = { 178.5f, 179.0f, 179.2f, 178.8f, 176.8f, 172.8f, 171.0f };
const int kPathN = sizeof kPathT / sizeof kPathT[0];
const float kBarHalf = 70.0f;    // world units: the hand takes the crossbar within this of its middle (inside the uprights)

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

// the lever's pull action succeeded (pulled to its end: it offers nothing more)
bool LeverDone(uintptr_t lever)
{
    static const int actionOff = PropOffset("TransContent.TnInteractLever._InteractivePullAction");
    static uint32_t mask;
    static const int succeeded = PropOffset("TransGame.TnInteractActionInteractiveLeverPull._Succeeded", &mask);
    if (actionOff < 0 || succeeded < 0) return false;
    uintptr_t action = ReadU32(lever + actionOff);
    if (!action) return false;
    uint32_t v = ReadU32(action + succeeded);
    return (mask ? (v & mask) : v) != 0;
}

// the lever's pull action as the player's (diagnostics, and vr.cpp's X held while the game takes it): 1 = the action
// is there, 2 = its pawn is the player's, 4 = its input module is on (the pull), 8 = succeeded, 16 = cancelled
int ActionState(uintptr_t lever, uintptr_t pawn)
{
    static const int actionOff = PropOffset("TransContent.TnInteractLever._InteractivePullAction");
    static const int pullPawn = PropOffset("TransGame.TnInteractActionInteractiveLeverPull._Pawn");
    static const int pullInput = PropOffset("TransGame.TnInteractActionInteractiveLeverPull._Input");
    static uint32_t sMask, cMask;
    static const int succeeded = PropOffset("TransGame.TnInteractActionInteractiveLeverPull._Succeeded", &sMask);
    static const int cancelled = PropOffset("TransGame.TnInteractActionInteractiveLeverPull._Cancelled", &cMask);
    if (actionOff < 0 || pullPawn < 0 || pullInput < 0) return 0;
    uintptr_t action = ReadU32(lever + actionOff);
    if (!action) return 0;
    int s = 1;
    if (ReadU32(action + pullPawn) == pawn) s |= 2;
    if (ReadU32(action + pullInput)) s |= 4;
    if (succeeded >= 0 && (ReadU32(action + succeeded) & (sMask ? sMask : ~0u))) s |= 8;
    if (cancelled >= 0 && (ReadU32(action + cancelled) & (cMask ? cMask : ~0u))) s |= 16;
    return s;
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

// the crossbar's angle at travel t (degrees from straight up, + towards the player)
float PathAngle(float t)
{
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    int i = 0;
    while (i < kPathN - 2 && t > kPathT[i + 1]) i++;
    float f = (t - kPathT[i]) / (kPathT[i + 1] - kPathT[i]);
    return kPathAngle[i] + f * (kPathAngle[i + 1] - kPathAngle[i]);
}

// the travel that puts the crossbar at that angle (the path's angle only grows with the travel)
float PathTravel(float angle)
{
    if (angle <= kPathAngle[0]) return 0.0f;
    for (int i = 0; i < kPathN - 1; i++)
        if (angle <= kPathAngle[i + 1])
            return kPathT[i] + (angle - kPathAngle[i]) / (kPathAngle[i + 1] - kPathAngle[i]) * (kPathT[i + 1] - kPathT[i]);
    return 1.0f;
}

// a world direction's angle about the hinge (degrees from straight up, + towards the player) and its length across
// the hinge (its part along the hinge left out); false if the mesh's axes are not there
bool AngleOf(const Bar& b, const float d[3], float& angle, float& across)
{
    float lx = 0.0f, lz = 0.0f, nx = 0.0f, nz = 0.0f;
    for (int i = 0; i < 3; i++) {
        lx += d[i] * b.x[i];
        lz += d[i] * b.z[i];
        nx += b.x[i] * b.x[i];
        nz += b.z[i] * b.z[i];
    }
    if (nx < 1e-6f || nz < 1e-6f) return false;
    lx /= sqrtf(nx);
    lz /= sqrtf(nz);
    across = sqrtf(lx * lx + lz * lz);
    angle = atan2f(-lx, lz) * 57.29578f;
    return true;
}

// the unit world direction from the hinge at that angle (across the hinge)
void DirAt(const Bar& b, float angle, float out[3])
{
    float a = angle * 0.01745329f, nx = 0.0f, nz = 0.0f;
    for (int i = 0; i < 3; i++) {
        nx += b.x[i] * b.x[i];
        nz += b.z[i] * b.z[i];
    }
    nx = fmaxf(sqrtf(nx), 1e-6f);
    nz = fmaxf(sqrtf(nz), 1e-6f);
    for (int i = 0; i < 3; i++) out[i] = -sinf(a) * b.x[i] / nx + cosf(a) * b.z[i] / nz;
}

// the hand's way over the pull about its pivot (headset local space, metres): for the tests
void LogWay(const Bar& b, const float pawn[3], const float pivot[3], float arm)
{
    char way[256];
    int n = 0;
    for (int q = 1; q <= 4 && n < (int)sizeof way - 48; q++) {
        float t = q * 0.25f, dir[3], w[3], v[3];
        DirAt(b, PathAngle(t), dir);
        for (int i = 0; i < 3; i++) w[i] = pawn[i] + pivot[i] + arm * dir[i];
        if (CameraWorldToVR(w, v)) n += snprintf(way + n, sizeof way - n, " %.2f at %.2f %.2f %.2f;", t, v[0], v[1], v[2]);
    }
    way[n] = 0;
    Log("lever: the hand's way:%s", way);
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

// [VR] the lever is tilted as the hand is (user, 2026-11-15: "the lever's tilt must match the controller exactly";
// and "I spawn inside the lever" - the eyes had leaned 0.9 m to the crossbar, over its hinge: no lean now, the player
// stays where the game stood the robot, over a metre from the crossbar, and the robot's long arm holds it). Taken, the
// hand turns about a pivot LeverRadius under it - along the lever as it stood then, so taking it does not move it -
// and the lever takes the hand's angle about that pivot (in the plane across its hinge), at once: a quarter turn of
// the hand is a quarter turn of the lever. Pushed on past the lever's start, the pivot slides along with the hand
// (back from there the lever moves at once - no dead way); the hand under the pivot (past 120 deg either way) keeps
// the lever where it is. Near the end (0.9) the game finishes the pull itself (the stick held back).
// [VR] item 22 (user, 2026-11-17: "the game's long pull must stay - a heavy lever follows the hand slowly, with a big
// lag; it must not be done at once"): the hand's angle is where the lever wants to go; it goes there no faster than
// the game's own pull (all of it in _InputDuration: 2 s at OBJ06, longer for a heavy one), easing in and out of it
// (kHeavyGap, kHeavyEase) - the gap between the hand and the lever is a strain buzzing in the hand (vr.cpp).
const float kHeavyGap = 0.25f;    // the travel gap (0..1) the lever closes at its full speed
const float kHeavyEase = 0.15f;   // seconds: its speed's ease
struct Hold {
    uintptr_t lever;
    int hand;
    float along;       // where on the crossbar the hand took it (world units from its middle)
    float pivot[3];    // what the hand turns about (world units from the pawn's place, as CameraHandPose's)
    float travel;      // the travel set (the game's own runs on between)
    bool finishing;    // the lever at the end: the game finishes the pull (the stick held back)
    DWORD slid;        // when the pivot last slid with the hand (0: its way logged since)
    float speed;       // the travel's speed (per second; kHeavyEase)
    double at;         // when the travel was last moved (seconds)
};
Hold g_hold = { 0, -1 };
std::atomic<bool> g_push;
std::atomic<float> g_heldProgress{ -1.0f };
std::atomic<float> g_strain{ 0.0f };

double Seconds()
{
    static LARGE_INTEGER frequency;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)frequency.QuadPart;
}

// [VR] item 14 (user, 2026-11-17: "walk up, take it with the hand and pull - no sticking to the spot as in the game;
// nothing moves the player; let go any time and walk off"): the game walks the robot to the lever's own spot
// (TnInteractBase.DesiredLocationOffset: 2.4 m out at OBJ06, in the lever's own axes) and turns it to the lever
// (DesiredRotationOffset) before its pull. A player in front of the lever (within 60 deg of its -X) has that spot held
// at their own place, kSpotAhead towards the lever (at the very place or behind it the game never starts the pull:
// MockXR, OBJ06), and the turn at their own yaw - the take moves them that step at most. The spot stays as it is while
// the game has the lever (its Users: the walk's target), the lever's own back when it is offered no more.
const float kSpotAhead = 5.0f;
struct Spot { uintptr_t lever; float x, y; int yaw; };
Spot g_spot;

bool SpotWrite(uintptr_t lever, float x, float y, int yaw)
{
    static const int loc = PropOffset("TransGame.TnInteractBase.DesiredLocationOffset");
    static const int rot = PropOffset("TransGame.TnInteractBase.DesiredRotationOffset");
    if (loc < 0 || rot < 0) return false;
    float was[2];
    if (ReadFloats(lever + loc, was, 2) && fabsf(was[0] - x) < 0.5f && fabsf(was[1] - y) < 0.5f &&
        (int)ReadU32(lever + rot + 4) == yaw) return true;
    float xy[2] = { x, y };
    return WriteProcessMemory(GetCurrentProcess(), (void*)(lever + loc), xy, sizeof xy, nullptr) &&
           WriteProcessMemory(GetCurrentProcess(), (void*)(lever + rot + 4), &yaw, sizeof yaw, nullptr);
}

void SpotRestore()
{
    if (!g_spot.lever) return;
    if (ActorAlive(g_spot.lever) && SpotWrite(g_spot.lever, g_spot.x, g_spot.y, g_spot.yaw))
        Log("lever: its own spot back (%.1f %.1f, yaw %d)", g_spot.x, g_spot.y, g_spot.yaw);
    g_spot.lever = 0;
}

void SpotHold(uintptr_t lever, uintptr_t pawn, const float p[3])
{
    static const int loc = PropOffset("TransGame.TnInteractBase.DesiredLocationOffset");
    static const int rot = PropOffset("TransGame.TnInteractBase.DesiredRotationOffset");
    static const int users = PropOffset("TransGame.TnInteractBase.Users");
    static const int rotation = PropOffset("Engine.Actor.Rotation");
    if (loc < 0 || rot < 0 || users < 0 || rotation < 0) return;
    if (g_spot.lever != lever) {
        SpotRestore();
        float xy[2];
        if (!ReadFloats(lever + loc, xy, 2)) return;
        g_spot = { lever, xy[0], xy[1], (int)ReadU32(lever + rot + 4) };
    }
    if (ReadU32(lever + users + 4)) return;   // (the game has it: its walk's target stays)
    float at[3];
    if (!ActorPos(lever, at)) return;
    int leverYaw = (int)ReadU32(lever + rotation + 4), pawnYaw = (int)ReadU32(pawn + rotation + 4);
    float a = (leverYaw & 0xFFFF) * (6.2831853f / 65536.0f), c = cosf(a), s = sinf(a);
    float dx = p[0] - at[0], dy = p[1] - at[1];
    float lx = dx * c + dy * s, ly = -dx * s + dy * c;   // (the player in the lever's own axes)
    bool ahead = lx < -50.0f && fabsf(ly) <= -lx * 1.732f;
    int yaw = (int16_t)(pawnYaw - leverYaw);
    if (ahead) SpotWrite(lever, lx + kSpotAhead, ly, yaw);
    else SpotWrite(lever, g_spot.x, g_spot.y, g_spot.yaw);
    static uintptr_t toldOf;
    static int told;
    if (toldOf != lever || told != (ahead ? 1 : 2)) {
        toldOf = lever;
        told = ahead ? 1 : 2;
        if (ahead) Log("lever: its spot held at the player's (%.0f %.0f in its axes, yaw %+.0f deg)", lx, ly, yaw * 360.0f / 65536.0f);
        else Log("lever: the player not in front of it (%.0f %.0f in its axes) - its own spot", lx, ly);
    }
}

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
    g_push = false;
    g_heldProgress = -1.0f;
    g_strain = 0.0f;
    if (!g_current) return;
    g_current = 0;
    g_hand = -1;
    float zero[3] = {};
    VRSetLever(0, zero, zero, false, 0);
    Log("lever: native interaction ended");
}

// [VR] LeverGrabStart (user, 2026-11-16: "no button to start the lever - walk up in the game and pull it with the
// hand"): the nearest lever the player could take (near, not pulled to its end) - its crossbar goes to vr.cpp, which
// takes it with a squeeze at the crossbar (or reached out to it) and holds the game's X until the pull starts
void Offer(Lever& lever, uintptr_t pawn, const float p[3], DWORD now)
{
    Bar bar = {};
    if (!ReadBar(lever, bar)) return;
    float ends[2][3], local[2][3];
    for (int e = 0; e < 2; e++)
        for (int i = 0; i < 3; i++) ends[e][i] = bar.bar[i] + (e ? kBarHalf : -kBarHalf) * bar.side[i];
    if (!CameraWorldToVR(ends[0], local[0]) || !CameraWorldToVR(ends[1], local[1])) return;
    // (the game taking it: its action the player's, the pull not on yet - vr.cpp keeps X held through that)
    int state = ActionState(lever.actor, pawn);
    VRSetLever(lever.actor, local[0], local[1], true, (state & 2) && !(state & 24) ? 1 : 0);
    static uintptr_t stateOf;
    static int stateWas;
    if (stateOf != lever.actor || stateWas != state) {
        if (stateOf == lever.actor || state)
            Log("lever: its pull action %s%s%s%s%s", state & 1 ? "there" : "none", state & 2 ? ", the player's" : "",
                state & 4 ? ", input on" : "", state & 8 ? ", succeeded" : "", state & 16 ? ", cancelled" : "");
        stateOf = lever.actor;
        stateWas = state;
    }
    static uintptr_t told;
    static DWORD toldAt;
    if (told == lever.actor && now - toldAt < 2000) return;
    told = lever.actor;
    toldAt = now;
    float hr[3], hax[3][3], ws = CameraWorldScale();
    if (!CameraHeadPose(hr, hax)) return;
    float fx = bar.hinge[0] - p[0], fy = bar.hinge[1] - p[1], fl = fmaxf(sqrtf(fx * fx + fy * fy), 1.0f);
    float ox = bar.bar[0] - p[0] - hr[0], oy = bar.bar[1] - p[1] - hr[1];
    char name[64] = "?";
    ObjName(lever.actor, name, sizeof name);
    Log("lever: %s offered to the hand: its crossbar %.2f m ahead of the eyes, %.2f m to the side, %.2f m under", name,
        (ox * fx + oy * fy) / fl / ws, (ox * fy - oy * fx) / fl / ws, (p[2] + hr[2] - bar.bar[2]) / ws);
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
bool LeverWantsPush() { return g_push.load(); }
float LeverHeldProgress() { return g_heldProgress.load(); }
float LeverHeldStrain() { return g_strain.load(); }

void LeverUpdate(uintptr_t pawn)
{
    if (!g_cfg.leverByHand || !pawn || !WeaponsRobotForm() || !ActorsReady(pawn)) { Off(); SpotRestore(); return; }
    DWORD now = GetTickCount();
    if (now - g_scanAt > 1000) { g_scanAt = now; Scan(); }
    float p[3];
    if (!ActorPos(pawn, p)) { Off(); SpotRestore(); return; }
    float radius = g_cfg.leverNear * CameraWorldScale();
    Lever* offer = nullptr;
    float offerD = 0.0f;
    for (auto& lever : g_levers) {
        float at[3];
        if (!lever.actor || !ActorPos(lever.actor, at)) continue;
        float dx = at[0] - p[0], dy = at[1] - p[1];
        if (dx * dx + dy * dy > radius * radius || fabsf(at[2] - p[2]) > radius) continue;
        uintptr_t pull = PlayerPull(lever.actor, pawn);
        if (!pull) {
            float d = dx * dx + dy * dy;
            if (g_cfg.leverGrabStart && (!offer || d < offerD) && !LeverDone(lever.actor)) { offer = &lever; offerD = d; }
            continue;
        }
        if (g_current != lever.actor) {
            Log("lever: native pull %08X started (%.1f s for all of it)", (unsigned)pull, PullDuration(pull));
            g_current = lever.actor;
            g_hold.hand = -1;
        }
        Bar bar = {};
        bool known = ReadBar(lever, bar);
        float progress = -1.0f;
        bool progressOk = ReadProgress(pull, progress);
        float ws = CameraWorldScale();

        // the crossbar's two ends for the grip (vr.cpp: a squeezed hand reached out towards it takes it)
        float ends[2][3], local[2][3];
        for (int e = 0; e < 2; e++)
            for (int i = 0; i < 3; i++) ends[e][i] = known ? bar.bar[i] + (e ? kBarHalf : -kBarHalf) * bar.side[i] : at[i];
        if (CameraWorldToVR(ends[0], local[0]) && CameraWorldToVR(ends[1], local[1]))
            VRSetLever(lever.actor, local[0], local[1], known, 2);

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
            Log("lever: pull %.2f, crossbar %.0f %.0f %.0f%s (model off %.0f uu; %.2f m ahead of the eyes, %.2f m under); "
                "held by %d%s", progress, bar.bar[0], bar.bar[1], bar.bar[2], known ? "" : " (not bound)",
                known && progressOk ? sqrtf((model[0] - bar.bar[0]) * (model[0] - bar.bar[0]) +
                                            (model[1] - bar.bar[1]) * (model[1] - bar.bar[1]) +
                                            (model[2] - bar.bar[2]) * (model[2] - bar.bar[2])) : -1.0f,
                ahead, below, held ? hand : -1, held && !handOk ? " (no hand pose)" : "");
        }
        if (!held || !known || !handOk || !progressOk) {
            if (g_hold.hand >= 0) Log("lever: let go at %.2f", progress);
            g_hold.hand = -1;
            g_heldProgress = -1.0f;
            g_strain = 0.0f;
            g_push = held;   // (no crossbar or no hand pose: the stick back pulls it at the game's speed, as before)
            return;
        }
        float arm = fmaxf(g_cfg.leverRadius, 0.1f) * ws, dir[3];
        if (g_hold.lever != lever.actor || g_hold.hand != hand) {
            g_hold.lever = lever.actor;
            g_hold.hand = hand;
            float s = 0.0f;
            for (int i = 0; i < 3; i++) s += (p[i] + rel[i] - bar.bar[i]) * bar.side[i];
            g_hold.along = s < -kBarHalf ? -kBarHalf : s > kBarHalf ? kBarHalf : s;
            g_hold.travel = progress;
            g_hold.finishing = false;
            g_hold.slid = 0;
            g_hold.speed = 0.0f;
            g_hold.at = Seconds();
            DirAt(bar, PathAngle(progress), dir);
            for (int i = 0; i < 3; i++) g_hold.pivot[i] = rel[i] - arm * dir[i];
            Log("lever: taken by the %s hand %.2f m along the crossbar at %.2f (%.0f deg) - it turns about a point "
                "%.2f m under the hand (%.1f s for all of it)", hand ? "right" : "left", g_hold.along / ws, progress,
                PathAngle(progress), arm / ws, PullDuration(pull));
            LogWay(bar, p, g_hold.pivot, arm);
        }
        // the travel that tilts the crossbar as the hand is about the pivot (kept while the hand is at or under it)
        float d[3], angle = 0.0f, across = 0.0f, want = g_hold.travel;
        for (int i = 0; i < 3; i++) d[i] = rel[i] - g_hold.pivot[i];
        if (AngleOf(bar, d, angle, across) && across > 0.05f * ws && fabsf(angle) <= 120.0f) {
            want = PathTravel(angle);
            if (angle < kPathAngle[0] && !g_hold.finishing) {   // (past the start: the pivot slides with the hand)
                DirAt(bar, kPathAngle[0], dir);
                for (int i = 0; i < 3; i++) g_hold.pivot[i] = rel[i] - arm * dir[i];
                if (!g_hold.slid) Log("lever: the hand past the start (%.1f deg) - the pivot slides with it", angle);
                g_hold.slid = now | 1;
            }
        }
        if (g_hold.slid && now - g_hold.slid > 300) {   // (the slide over: the hand's way from where it stopped)
            g_hold.slid = 0;
            LogWay(bar, p, g_hold.pivot, arm);
        }
        // the lever after the hand, heavy: no faster than the game's own pull, easing in and out (kHeavyGap, kHeavyEase)
        double t = Seconds();
        float dt = (float)(t - g_hold.at);
        dt = dt < 0.0f ? 0.0f : dt > 0.1f ? 0.1f : dt;
        g_hold.at = t;
        float rate = 1.0f / PullDuration(pull), aim = (want - g_hold.travel) / kHeavyGap;
        aim = aim < -rate ? -rate : aim > rate ? rate : aim;
        g_hold.speed += (aim - g_hold.speed) * (1.0f - expf(-dt / kHeavyEase));
        float travel = g_hold.travel + g_hold.speed * dt;
        travel = travel < 0.0f ? 0.0f : travel > 1.0f ? 1.0f : travel;
        if (!g_hold.finishing && travel >= 0.9f) {
            g_hold.finishing = true;
            Log("lever: at the end (%.2f, the hand at %.2f) - the game finishes it", travel, want);
        }
        // (the stick back all the time: the game's own decay between the writes would shake it)
        g_push = true;
        if (g_hold.finishing) {
            g_hold.travel = fmaxf(progress, travel);
        } else {
            g_hold.travel = travel;
            SetTravel(pull, travel);
        }
        g_heldProgress = g_hold.travel;
        g_strain = g_hold.finishing ? 0.0f : want - g_hold.travel;
        // the robot's hand on the crossbar as drawn, where along it the hand took it, turned as the controller is
        for (int i = 0; i < 3; i++) g_handle[i] = bar.bar[i] + g_hold.along * bar.side[i];
        memcpy(g_axes, ax, sizeof g_axes);
        g_hand = hand;
        g_handleAt = now;
        if (tell)
            Log("lever: the hand at %.1f deg about the pivot (%.2f m from it), wants %.2f -> %.2f at %+.2f/s%s", angle,
                across / ws, want, g_hold.travel, g_hold.speed, g_hold.finishing ? " (the game finishes it)" : "");
        return;
    }
    Off();
    if (offer) {
        SpotHold(offer->actor, pawn, p);
        Offer(*offer, pawn, p, now);
    } else {
        SpotRestore();
    }
}
