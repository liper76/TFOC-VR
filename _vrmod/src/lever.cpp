// The game's interactive pull owns the lever's cancellation and completion. While the player holds the crossbar (a
// grip squeezed with the hand reached out to it, vr.cpp), the lever is tilted as the hand is about a pivot under it
// (LeverRadius; see LeverUpdate).
#include "common.h"
#include "vrmath.h"
#include <atomic>
#include <stdio.h>
#include <string.h>
#include <unordered_map>
#include <unordered_set>

namespace {

// A lever's skeletal mesh (AP_InteractLever_SKEL; probed at chapter II OBJ06, TnInteractLever_4173): an upright
// U-frame on a hinge. Bone C_Robo04_XT is the hinge (still while the pull goes), C_Robo05_XT the middle of the yellow
// crossbar at the frame's top - the only bone the pull moves. The mesh's local Y is the hinge's axis (along the
// crossbar), its -X towards the player, Z up.
struct Lever {
    uintptr_t actor;
    uintptr_t component;   // 0 until its bones are bound
    int hinge, bar;        // bone indices
    bool noBar;            // true once BindBar confirmed no crossbar bones (e.g. door subclass)
};
struct Bar {
    float hinge[3], bar[3];   // world
    float x[3], z[3];         // the mesh's local X and Z in the world (with its scale)
    float side[3];            // its local Y in the world, unit length: along the crossbar
};
Lever g_levers[16];
DWORD g_scanAt;
std::atomic<uintptr_t> g_current;
std::atomic<DWORD> g_leverNearTick{0};
std::atomic<DWORD> g_leverIconNearTick{0};
std::atomic<DWORD> g_leverPromptHideTick{0};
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
std::atomic<DWORD> g_leverEngagedUntil{ 0 };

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
    if (!source || !out || count <= 0) return false;
    if (!ReadMem(source, out, (size_t)count * sizeof(float))) return false;
    for (int i = 0; i < count; i++) if (!isfinite(out[i])) return false;
    return true;
}

static bool SameUObj(uintptr_t obj, uintptr_t cls, uint32_t n0, uint32_t n1)
{
    return SameLiveObject(obj, cls, n0, n1);
}

struct LeverConditions {
    uintptr_t actor;
    uintptr_t changed[16];
    uintptr_t changedCls[16];
    uint32_t changedN0[16], changedN1[16];
    unsigned count;
} g_useConditions;
std::atomic<uintptr_t> g_useReady;

void SetLeverConditions(uintptr_t actor)
{
    if (actor == g_useConditions.actor) return;
    static const int conditions = PropOffset("TransGame.TnInteractBase.UseConditions");
    static uint32_t mask;
    static const int disabled = PropOffset("TransGame.TnInteractCondition.bDisabled", &mask);
    if (conditions < 0 || disabled < 0 || !mask) return;

    for (unsigned i = 0; i < g_useConditions.count; ++i) {
        const uintptr_t condition = g_useConditions.changed[i];
        if (!SameUObj(condition, g_useConditions.changedCls[i], g_useConditions.changedN0[i], g_useConditions.changedN1[i])) continue;
        if (ObjOuter(condition) != g_useConditions.actor) continue;
        bool ok;
        const uint32_t word = ReadU32(condition + disabled, &ok) & ~mask;
        if (ok) WriteProcessMemory(GetCurrentProcess(), (void*)(condition + disabled), &word, sizeof word, nullptr);
    }
    g_useConditions = {};
    g_useConditions.actor = actor;
    if (!actor) return;

    const uintptr_t data = ReadU32(actor + conditions);
    const uint32_t count = ReadU32(actor + conditions + 4);
    if (!data || count > 16) return;
    for (unsigned i = 0; i < count; ++i) {
        const uintptr_t condition = ReadU32(data + i * 4);
        if (!condition || ObjOuter(condition) != actor) continue;
        const uintptr_t cls = ObjClass(condition);
        if (!Named(cls, "TnInteractConditionWithinDistance") &&
            !Named(cls, "TnInteractConditionWithinAngle") &&
            !Named(cls, "TnInteractConditionAngleToUser")) continue;
        bool ok;
        const uint32_t before = ReadU32(condition + disabled, &ok);
        if (!ok || (before & mask)) continue;
        const uint32_t after = before | mask;
        if (WriteProcessMemory(GetCurrentProcess(), (void*)(condition + disabled), &after, sizeof after, nullptr)) {
            const unsigned idx = g_useConditions.count++;
            g_useConditions.changed[idx] = condition;
            g_useConditions.changedCls[idx] = cls;
            g_useConditions.changedN0[idx] = ReadU32(condition + 0x04);
            g_useConditions.changedN1[idx] = ReadU32(condition + 0x18);
        }
    }
    Log("lever: physical grip relaxed %u actor-owned native reach conditions", g_useConditions.count);
}

void BindBar(Lever& lever)
{
    static const int components = PropOffset("Engine.Actor.Components");
    static const int meshOff = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    if (meshOff < 0) return;
    uintptr_t table = ReadU32((uintptr_t)GetModuleHandleW(nullptr) + 0x1601A60);
    if (!table) return;
    for (int i = 0; i < 32; i++) {
        uintptr_t comp = ArrayItem(lever.actor, components, i, 32);
        if (!comp || !Named(ObjClass(comp), "SkeletalMeshComponent")) continue;
        uintptr_t mesh = ReadU32(comp + meshOff);
        if (!mesh || !IsLiveObject(mesh)) continue;
        unsigned index = ReadU32(mesh + 0x68);
        if (index > 4096) continue;
        uintptr_t ref = ReadU32(table + index * 0x20 + 8);
        unsigned count = ReadU32(table + index * 0x20 + 12);
        if (!ref || count > 400) continue;
        int hinge = -1, bar = -1;
        for (unsigned k = 0; k < count; k++) {
            char name[64];
            if (!FNameStr(ReadU32(ref + k * 0x30 + 0x20), name, sizeof name)) continue;
            if (!strcmp(name, "C_Robo04_XT")) hinge = (int)k;
            else if (!strcmp(name, "C_Robo05_XT")) bar = (int)k;
        }
        // Fallback for non-AP_InteractLever_SKEL meshes (e.g. Decepticon levers): match Pivot/Hinge + Handle/Bar/Lever bones
        if (hinge < 0 || bar < 0) {
            for (unsigned k = 0; k < count; k++) {
                char name[64];
                if (!FNameStr(ReadU32(ref + k * 0x30 + 0x20), name, sizeof name)) continue;
                if (hinge < 0 && (strstr(name, "Hinge") || strstr(name, "Pivot") || strstr(name, "Base"))) hinge = (int)k;
                else if (bar < 0 && (strstr(name, "Handle") || strstr(name, "Bar") || strstr(name, "Lever"))) bar = (int)k;
            }
        }
        if (hinge < 0 || bar < 0) continue;
        char mn[64] = "?";
        ObjName(mesh, mn, sizeof mn);
        lever.component = comp;
        lever.hinge = hinge;
        lever.bar = bar;
        Log("lever: the crossbar bound on %s (hinge bone %d, crossbar bone %d)", mn, hinge, bar);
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

// Pose the lever's crossbar bone C_Robo05_XT directly at travel t so the physical handle moves on frame 1 of contact.
void WriteBarBone(Lever& lever, float t)
{
    static const int bases = PropOffset("Engine.SkeletalMeshComponent.SpaceBases");
    if (bases < 0 || !lever.component || lever.hinge < 0 || lever.bar < 0) return;
    uintptr_t atoms = ReadU32(lever.component + bases);
    unsigned count = ReadU32(lever.component + bases + 4);
    float h[8], b[8];
    if (!atoms || count > 400 || (unsigned)lever.hinge >= count || (unsigned)lever.bar >= count ||
        !ReadFloats(atoms + lever.hinge * 0x20, h, 8) || !ReadFloats(atoms + lever.bar * 0x20, b, 8)) return;
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    int i = 0;
    while (i < kPathN - 2 && t > kPathT[i + 1]) i++;
    float f = (t - kPathT[i]) / (kPathT[i + 1] - kPathT[i]);
    float a = (kPathAngle[i] + f * (kPathAngle[i + 1] - kPathAngle[i])) * 0.01745329f;
    float r = kPathRadius[i] + f * (kPathRadius[i + 1] - kPathRadius[i]);
    b[4] = h[4] - r * sinf(a);
    b[6] = h[6] + r * cosf(a);
    WriteProcessMemory(GetCurrentProcess(), (void*)(atoms + lever.bar * 0x20 + 16), b + 4, 12, nullptr);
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
        if (CameraWorldToVR(w, v)) {
            int k = snprintf(way + n, sizeof way - n, " %.2f at %.2f %.2f %.2f;", t, v[0], v[1], v[2]);
            if (k > 0 && k < (int)sizeof way - n) n += k;
            else break;
        }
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
    uintptr_t pull;      // active TnInteractivePull object (distinguishes offer pre-attach from active pull)
    DWORD activeSince;   // GetTickCount() when native pull attached
    float lastSetTravel; // last _PercentComplete we wrote (-1 if none) for native rollback detection
    float prevProgress;  // previous frame's native progress
    DWORD rollbackUntil; // while now < rollbackUntil, yield completely to native red-beam fail/rollback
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
// MockXR, OBJ06). Keep the authored facing so the native interaction can align the pawn to the lever. The spot stays fixed while
// the game has the lever (its Users: the walk's target), the lever's own back when it is offered no more.
const float kSpotAhead = 5.0f;
struct Spot { uintptr_t lever, cls; uint32_t n0, n1; float x, y; int yaw; };
Spot g_spot;

// Shrink/disable blocking collision on the nearby lever so the player can walk right up to the crossbar.
struct LeverBlock {
    uintptr_t actor, actorCls;
    uint32_t actorN0, actorN1;
    uintptr_t comp, compCls;
    uint32_t compN0, compN1;
    uint32_t actorBit, compBit;
} g_block;

void SetLeverCollider(uintptr_t actor)
{
    if (actor == g_block.actor) return;
    static uint32_t aMask, cMask;
    static const int aOff = PropOffset("Engine.Actor.bBlockActors", &aMask);
    static const int ccOff = PropOffset("Engine.Actor.CollisionComponent");
    static const int cOff = PropOffset("Engine.PrimitiveComponent.BlockActors", &cMask);
    if (g_block.actor) {
        if (SameUObj(g_block.actor, g_block.actorCls, g_block.actorN0, g_block.actorN1) && ActorAlive(g_block.actor)) {
            static uint32_t bhMask = 0;
            static int bhOff = PropOffset("Engine.Actor.bHidden", &bhMask);
            bool isHidden = (bhOff > 0 && bhMask && (ReadU32(g_block.actor + bhOff) & bhMask) != 0);
            if (!isHidden) {
                if (aOff >= 0 && aMask && g_block.actorBit) {
                    uint32_t w = ReadU32(g_block.actor + aOff) | aMask;
                    WriteProcessMemory(GetCurrentProcess(), (void*)(g_block.actor + aOff), &w, sizeof w, nullptr);
                }
                if (SameUObj(g_block.comp, g_block.compCls, g_block.compN0, g_block.compN1) &&
                    ObjOuter(g_block.comp) == g_block.actor && cOff >= 0 && cMask && g_block.compBit) {
                    uint32_t w = ReadU32(g_block.comp + cOff) | cMask;
                    WriteProcessMemory(GetCurrentProcess(), (void*)(g_block.comp + cOff), &w, sizeof w, nullptr);
                }
            }
        }
        g_block = {};
    }
    if (!actor || aOff < 0 || !aMask) return;
    g_block.actor = actor;
    g_block.actorCls = ObjClass(actor);
    g_block.actorN0 = ReadU32(actor + 0x04);
    g_block.actorN1 = ReadU32(actor + 0x18);
    uint32_t aw = ReadU32(actor + aOff);
    g_block.actorBit = aw & aMask;
    if (g_block.actorBit) {
        uint32_t nw = aw & ~aMask;
        WriteProcessMemory(GetCurrentProcess(), (void*)(actor + aOff), &nw, sizeof nw, nullptr);
    }
    uintptr_t cc = ccOff >= 0 ? ReadU32(actor + ccOff) : 0;
    if (cc && ObjOuter(cc) == actor && cOff >= 0 && cMask) {
        g_block.comp = cc;
        g_block.compCls = ObjClass(cc);
        g_block.compN0 = ReadU32(cc + 0x04);
        g_block.compN1 = ReadU32(cc + 0x18);
        uint32_t cw = ReadU32(cc + cOff);
        g_block.compBit = cw & cMask;
        if (g_block.compBit) {
            uint32_t nw = cw & ~cMask;
            WriteProcessMemory(GetCurrentProcess(), (void*)(cc + cOff), &nw, sizeof nw, nullptr);
        }
    }
    if (g_block.actorBit || g_block.compBit)
        Log("lever: blocking collider relaxed on %08X so the player can walk right up to the crossbar", (unsigned)actor);
}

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

    static std::unordered_set<uintptr_t> s_neutralizedLevers;
    void NeutralizeWalkActions(uintptr_t actor)
    {
        if (!actor) return;
        if (s_neutralizedLevers.count(actor)) return;
        if (s_neutralizedLevers.size() > 128) s_neutralizedLevers.clear();
        s_neutralizedLevers.insert(actor);

        static int offInterActs = -2, offSeqActs = -2;
        static int offAdjDur = -2, offAdjZ = -2, offAdjSpd = -2;
        static uint32_t maskAdjZ = 0;
        static int offWalkSpd = -2;
        static bool init = false;
        if (!init) {
            init = true;
            // Only query verified TFOC properties (never nonexistent fields that trigger full GObjects scans!)
            offInterActs = PropOffset("TransGame.TnInteractBase.InteractActions");
            offSeqActs = PropOffset("TransGame.TnInteractActionSequence.Actions");
            offAdjDur = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.Duration");
            offAdjZ = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.AdjustZ", &maskAdjZ);
            offAdjSpd = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.DesiredSpeed");
            offWalkSpd = PropOffset("TransGame.TnInteractActionWalkUserToInteractLocation.DesiredSpeed");
            Log("lever: walk offsets cached (inter=%d seq=%d walkSpd=%d adjDur=%d adjSpd=%d adjZ=%d)",
                offInterActs, offSeqActs, offWalkSpd, offAdjDur, offAdjSpd, offAdjZ);
        }

        auto ownedByActor = [&](uintptr_t obj) -> bool {
            for (int depth = 0; obj && depth < 5; ++depth) {
                if (obj == actor) return true;
                obj = ObjOuter(obj);
            }
            return false;
        };

        auto patchFloat = [](uintptr_t obj, int off, float val) {
            if (off < 0) return false;
            return WriteProcessMemory(GetCurrentProcess(), (void*)(obj + off), &val, sizeof val, nullptr) != 0;
        };

        std::unordered_set<uintptr_t> visited;
        unsigned patchedWalk = 0, patchedAdj = 0;
        auto patchObj = [&](auto&& self, uintptr_t obj, int depth) -> void {
            if (!obj || depth > 4 || !visited.insert(obj).second) return;
            uintptr_t c = ObjClass(obj);
            if (!c) return;
            char cname[96] = {};
            if (!ObjName(c, cname, sizeof cname)) return;
            if (!strcmp(cname, "TnInteractActionAdjustUserToInteractLocation")) {
                patchFloat(obj, offAdjDur, 0.001f);
                patchFloat(obj, offAdjSpd, 0.0f);
                if (offAdjZ >= 0 && maskAdjZ) {
                    bool okZ = false;
                    uint32_t zw = ReadU32(obj + offAdjZ, &okZ) & ~maskAdjZ;
                    if (okZ) WriteProcessMemory(GetCurrentProcess(), (void*)(obj + offAdjZ), &zw, sizeof zw, nullptr);
                }
                patchedAdj++;
            } else if (!strcmp(cname, "TnInteractActionWalkUserToInteractLocation")) {
                patchFloat(obj, offWalkSpd, 0.0f);
                patchedWalk++;
            } else if (!strcmp(cname, "TnInteractActionSequence") && offSeqActs >= 0) {
                for (int j = 0; j < 24; ++j) {
                    uintptr_t sub = ArrayItem(obj, offSeqActs, j, 32);
                    if (!sub) break;
                    self(self, sub, depth + 1);
                }
            }
        };

        for (int i = 0; i < 16; ++i) {
            uintptr_t act = ArrayItem(actor, offInterActs, i, 32);
            if (!act) break;
            patchObj(patchObj, act, 0);
        }
        // Fast O(1) scan of lever's own object reference fields (0x30..0x380) & adjacent GObjects window (+-512)
        // instead of scanning all ~120,000 GObjects (which caused a 650+ ms freeze on lever approach!).
        if (patchedWalk == 0) {
            for (uint32_t off = 0x30; off < 0x380; off += 4) {
                uintptr_t cand = ReadU32(actor + off);
                if (cand < 0x10000 || (cand & 3)) continue;
                if (ownedByActor(ObjOuter(cand))) patchObj(patchObj, cand, 0);
            }
        }
        if (patchedWalk == 0) {
            uint32_t actorIdx = (ReadU32(actor + 0x18) & 0x3FFFFu);
            if (actorIdx > 0) actorIdx--;
            uint32_t tot = ObjCount();
            uint32_t lo = actorIdx > 512 ? actorIdx - 512 : 0;
            uint32_t hi = (actorIdx + 512 < tot) ? (actorIdx + 512) : tot;
            uintptr_t objs[256];
            uint16_t cids[256];
            for (uint32_t pos = lo; pos < hi; pos += 256) {
                uint32_t got = ObjRun(pos, (hi - pos < 256) ? (hi - pos) : 256, objs, cids);
                for (uint32_t k = 0; k < got; ++k) {
                    uintptr_t o = objs[k];
                    if (!o) continue;
                    uintptr_t c = ClassById(cids[k]);
                    if (!c) continue;
                    if ((Named(c, "TnInteractActionWalkUserToInteractLocation") ||
                         Named(c, "TnInteractActionAdjustUserToInteractLocation")) &&
                        ownedByActor(ObjOuter(o))) {
                        patchObj(patchObj, o, 0);
                    }
                }
            }
        }
        Log("lever: neutralized %u walk & %u adjust actions on %08X (stall-free)",
            patchedWalk, patchedAdj, (unsigned)actor);
    }

void SpotRestore()
{
    if (!g_spot.lever) return;
    // Strict UObject identity check prevents writing -241.6f into a GC'd & reused object on checkpoint/level change!
    if (SameUObj(g_spot.lever, g_spot.cls, g_spot.n0, g_spot.n1) && ActorAlive(g_spot.lever) &&
        SpotWrite(g_spot.lever, g_spot.x, g_spot.y, g_spot.yaw))
        Log("lever: its own spot back (%.1f %.1f, yaw %d)", g_spot.x, g_spot.y, g_spot.yaw);
    g_spot = {};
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
        g_spot = { lever, ObjClass(lever), ReadU32(lever + 0x04), ReadU32(lever + 0x18), xy[0], xy[1], (int)ReadU32(lever + rot + 4) };
    }
    if (ReadU32(lever + users + 4)) return;   // (the game has it: its walk's target stays)
    float at[3];
    if (!ActorPos(lever, at)) return;
    int leverYaw = (int)ReadU32(lever + rotation + 4);
    int pawnYaw = (int)ReadU32(pawn + rotation + 4);
    int relYaw = (pawnYaw - leverYaw) & 0xFFFF;
    float a = (leverYaw & 0xFFFF) * (6.2831853f / 65536.0f), c = cosf(a), s = sinf(a);
    float dx = p[0] - at[0], dy = p[1] - at[1];
    float lx = dx * c + dy * s, ly = -dx * s + dy * c;   // (the player in the lever's own axes)
    // True free VR stance: DesiredLocationOffset & DesiredRotationOffset track wherever the player is standing & facing.
    SpotWrite(lever, lx, ly, relYaw);
    static uintptr_t toldOf;
    if (toldOf != lever) {
        toldOf = lever;
        Log("lever: free stance tracking at (%.0f %.0f, relYaw %d) - zero auto-walk", lx, ly, relYaw);
    }
}

static std::unordered_map<uintptr_t, bool> g_leverClsCache;

static bool IsLeverFast(uintptr_t actor)
{
    uintptr_t cls = ObjClass(actor);
    if (!cls) return false;
    auto it = g_leverClsCache.find(cls);
    if (it != g_leverClsCache.end()) return it->second;
    if (g_leverClsCache.size() > 4096) g_leverClsCache.clear();
    static uintptr_t s_leverCls = 0;
    if (!s_leverCls) s_leverCls = FindObject("TransContent.TnInteractLever");
    char cn[96] = {};
    if (ObjName(cls, cn, sizeof cn) && (strstr(cn, "Turret") != nullptr || strstr(cn, "Mountable") != nullptr)) {
        g_leverClsCache[cls] = false;
        return false;
    }
    bool match = (s_leverCls && IsA(actor, s_leverCls)) || strstr(cn, "InteractLever") != nullptr;
    g_leverClsCache[cls] = match;
    return match;
}

static void NoteLeverActorInternal(uintptr_t actor)
{
    if (!actor || !ActorAlive(actor) || !IsLeverFast(actor)) return;
    Lever* free = nullptr;
    for (auto& lever : g_levers) {
        if (lever.actor == actor) return;
        if ((!lever.actor || !ActorAlive(lever.actor) || !IsLeverFast(lever.actor)) && !free) free = &lever;
    }
    if (free) *free = { actor, 0, -1, -1, false };
}

// Keep lever console visible & solid after completion when Kismet hides it purely for a 3P camera cut
// (e.g. L04c TnInteractLever_11830), while respecting true mesh-replacement swaps (L03b TnInteractLever_869).
struct LeverWatch {
    uintptr_t actor;
    DWORD untilAt;
    int hidCountAtStart;
};
static LeverWatch g_leverWatch[8];

static int CountHiddenMeshesNear(const float pos[3], uintptr_t skipActor)
{
    struct Ctx {
        const float* p; uintptr_t skip; int n; uint32_t bhMask; int bhOff;
        uintptr_t cSkma, cIa, cSma;
    } ctx = { pos, skipActor, 0, 0, -1, 0, 0, 0 };
    static uint32_t s_bhMask = 0;
    static int s_bhOff = -2;
    static uintptr_t s_cSkma = 0, s_cIa = 0, s_cSma = 0;
    if (s_bhOff == -2 && ObjCount() > 0) {
        s_bhOff = PropOffset("Engine.Actor.bHidden", &s_bhMask);
        s_cSkma = FindObject("Engine.SkeletalMeshActor");
        s_cIa = FindObject("Engine.InterpActor");
        s_cSma = FindObject("Engine.StaticMeshActor");
    }
    ctx.bhOff = s_bhOff; ctx.bhMask = s_bhMask;
    ctx.cSkma = s_cSkma; ctx.cIa = s_cIa; ctx.cSma = s_cSma;
    if (ctx.bhOff < 0 || !ctx.bhMask) return 0;
    ForEachActor([](uintptr_t a, void* v) -> bool {
        Ctx& c = *(Ctx*)v;
        if (!a || a == c.skip) return true;
        uintptr_t ac = ObjClass(a);
        if (!ac || (ac != c.cSkma && ac != c.cIa && ac != c.cSma)) {
            char cn[64] = "";
            if (!ObjName(ac, cn, sizeof cn)) return true;
            if (!strstr(cn, "SkeletalMeshActor") && !strstr(cn, "InterpActor") && !strstr(cn, "StaticMeshActor")) return true;
        }
        float ap[3] = {};
        if (!ActorPos(a, ap)) return true;
        float dx = ap[0] - c.p[0], dy = ap[1] - c.p[1], dz = ap[2] - c.p[2];
        if (dx * dx + dy * dy + dz * dz > 260.0f * 260.0f) return true;
        if (ReadU32(a + c.bhOff) & c.bhMask) c.n++;
        return true;
    }, &ctx);
    return ctx.n;
}

static void ArmLeverWatch(uintptr_t actor)
{
    if (!actor || !ActorAlive(actor)) return;
    for (auto& w : g_leverWatch) if (w.actor == actor) { w.untilAt = GetTickCount() + 6000; return; }
    float p[3] = {};
    if (!ActorPos(actor, p)) return;
    int free = 0;
    for (int i = 0; i < 8; ++i) if (!g_leverWatch[i].actor) { free = i; break; }
    g_leverWatch[free] = { actor, GetTickCount() + 6000, CountHiddenMeshesNear(p, actor) };
}

static void PreserveLeversAfterUse(DWORD now)
{
    static uint32_t bhMask = 0, hgMask = 0, blkMask = 0, reattMask = 0;
    static int bhOff = -2, hgOff = -2, blkOff = -2, ccOff = -2, compsOff = -2, reattOff = -2;
    if (bhOff == -2) {
        bhOff = PropOffset("Engine.Actor.bHidden", &bhMask);
        hgOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &hgMask);
        blkOff = PropOffset("Engine.Actor.bBlockActors", &blkMask);
        ccOff = PropOffset("Engine.Actor.CollisionComponent");
        compsOff = PropOffset("Engine.Actor.Components");
        reattOff = PropOffset("Engine.ActorComponent.bNeedsReattach", &reattMask);
    }
    if (bhOff < 0 || !bhMask) return;
    for (auto& w : g_leverWatch) {
        if (!w.actor) continue;
        if ((int)(now - w.untilAt) > 0 || !ActorAlive(w.actor)) { w = {}; continue; }
        uint32_t bhw = ReadU32(w.actor + bhOff);
        if (bhw & bhMask) {
            float p[3] = {};
            if (!ActorPos(w.actor, p)) continue;
            // Only un-hide if NO nearby Skeletal/Interp/StaticMeshActor replacement appeared (i.e. not an intentional swap!)
            int curHidden = CountHiddenMeshesNear(p, w.actor);
            if (curHidden >= w.hidCountAtStart) {
                static uint32_t colMask = 0, cBlkMask = 0;
                static int colOff = PropOffset("Engine.Actor.bCollideActors", &colMask);
                static int cBlkOff = PropOffset("Engine.PrimitiveComponent.BlockActors", &cBlkMask);
                *(volatile uint32_t*)(w.actor + bhOff) = bhw & ~bhMask;
                if (blkOff >= 0 && blkMask) *(volatile uint32_t*)(w.actor + blkOff) |= blkMask;
                if (colOff >= 0 && colMask) *(volatile uint32_t*)(w.actor + colOff) |= colMask;
                if (ccOff >= 0 && cBlkOff >= 0 && cBlkMask) {
                    uintptr_t cc = ReadU32(w.actor + ccOff);
                    if (cc && IsLiveObject(cc) && ObjOuter(cc) == w.actor) *(volatile uint32_t*)(cc + cBlkOff) |= cBlkMask;
                }
                if (hgOff >= 0 && hgMask && compsOff > 0) {
                    static uintptr_t primCls = 0;
                    if (!primCls) primCls = FindObject("PrimitiveComponent", FindObject("Class"));
                    uintptr_t data = ReadU32(w.actor + compsOff);
                    uint32_t num = ReadU32(w.actor + compsOff + 4);
                    for (uint32_t i = 0; data && i < num && i < 32; ++i) {
                        uintptr_t c = ReadU32(data + i * 4);
                        if (!c || !IsLiveObject(c) || (primCls && !IsA(c, primCls))) continue;
                        uint32_t hgv = ReadU32(c + hgOff);
                        if (hgv & hgMask) {
                            *(volatile uint32_t*)(c + hgOff) = hgv & ~hgMask;
                            if (reattOff >= 0 && reattMask) *(volatile uint32_t*)(c + reattOff) |= reattMask;
                        }
                    }
                }
                Log("lever: preserved console %08X visible after use (handle stays retracted inside)", (unsigned)w.actor);
            }
            w = {};
        }
    }
}

void Off()
{
    g_hold.hand = -1;
    g_hold.pull = 0;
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
static bool LeverDisabled(uintptr_t actor)
{
    static uint32_t s_disMask = 0;
    static int s_disOff = -2;
    if (s_disOff == -2) s_disOff = PropOffset("TransGame.TnInteractBase._Disabled", &s_disMask);
    return s_disOff >= 0 && s_disMask && actor && (ReadU32(actor + s_disOff) & s_disMask) != 0;
}

// Find an AnimNodeSlot by NodeName under SkeletalMeshComponent.Animations (recursive AnimNodeBlendBase.Children walk)
static uintptr_t FindLeverSlotNode(uintptr_t skelComp, uint32_t wantNameFn)
{
    static int oAnims = -2, oNodeName = -1, oChildren = -1, oAbcAnim = -1, abcSz = 0;
    static uintptr_t clsSlot = 0, clsBlend = 0;
    if (oAnims == -2) {
        oAnims    = PropOffset("Engine.SkeletalMeshComponent.Animations");
        oNodeName = PropOffset("Engine.AnimNode.NodeName");
        oChildren = PropOffset("Engine.AnimNodeBlendBase.Children");
        oAbcAnim  = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
        uintptr_t st = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        abcSz     = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
        clsSlot   = FindObject("Engine.AnimNodeSlot");
        clsBlend  = FindObject("Engine.AnimNodeBlendBase");
    }
    if (!skelComp || !IsLiveObject(skelComp) || oAnims < 0 || oNodeName < 0 || !clsSlot) return 0;
    uintptr_t root = ReadU32(skelComp + oAnims);
    if (!root || !IsLiveObject(root)) return 0;
    uintptr_t stack[64];
    int sp = 0;
    stack[sp++] = root;
    char wantStr[64] = "";
    if (wantNameFn) FNameStr(wantNameFn, wantStr, sizeof wantStr);
    uintptr_t firstSlot = 0;
    while (sp > 0) {
        uintptr_t node = stack[--sp];
        if (!node || !IsLiveObject(node)) continue;
        if (IsA(node, clsSlot)) {
            if (!firstSlot) firstSlot = node;
            uint32_t nn = ReadU32(node + oNodeName);
            if (!wantNameFn || nn == wantNameFn) return node;
            char ns[64] = "";
            if (wantStr[0] && FNameStr(nn, ns, sizeof ns) && !_stricmp(ns, wantStr)) return node;
        }
        if (clsBlend && IsA(node, clsBlend) && oChildren > 0 && oAbcAnim >= 0 && abcSz >= 12 && abcSz <= 64) {
            uintptr_t cData = ReadU32(node + oChildren);
            uint32_t cNum = ReadU32(node + oChildren + 4);
            for (uint32_t i = 0; cData >= 0x10000 && i < cNum && i < 16 && sp < 64; ++i) {
                uintptr_t ch = ReadU32(cData + i * abcSz + oAbcAnim);
                if (ch && IsLiveObject(ch)) stack[sp++] = ch;
            }
        }
    }
    return firstSlot;
}

struct LeverTouchDistSave {
    uintptr_t actor, cls;
    uint32_t n0, n1;
    float origDist;
    bool rearmDone;
} g_touchDistSaves[4];

static LeverTouchDistSave* FindTouchDistSave(uintptr_t actor)
{
    for (auto& s : g_touchDistSaves) if (s.actor == actor) return &s;
    return nullptr;
}

static void RestoreTouchDistSlot(LeverTouchDistSave& s)
{
    static int oTd = -2;
    if (oTd == -2) oTd = PropOffset("TransGame.TnInteractBase.TouchDistance");
    if (s.actor && oTd >= 0 && SameUObj(s.actor, s.cls, s.n0, s.n1) && ActorAlive(s.actor)) {
        WriteProcessMemory(GetCurrentProcess(), (void*)(s.actor + oTd), &s.origDist, 4, nullptr);
    }
    s = {};
}

static void PruneLeverTouchDists(const float* pawnPos, float maxDist)
{
    for (auto& s : g_touchDistSaves) {
        if (!s.actor) continue;
        if (!SameUObj(s.actor, s.cls, s.n0, s.n1) || !ActorAlive(s.actor)) { s = {}; continue; }
        if (!pawnPos) { RestoreTouchDistSlot(s); continue; }
        float lp[3] = {};
        if (!ActorPos(s.actor, lp)) { RestoreTouchDistSlot(s); continue; }
        float dx = lp[0] - pawnPos[0], dy = lp[1] - pawnPos[1], dz = lp[2] - pawnPos[2];
        if (dx * dx + dy * dy + dz * dz > maxDist * maxDist) RestoreTouchDistSlot(s);
    }
}

// Keep lever handle visibly extended while the player stands near an uncompleted lever (fixes handle retracting
// inside console after sharp release/cancel while standing in front of it).
static void EnsureLeverExtended(Lever& lever, const Bar& bar, const float pawnPos[3],
                                uint32_t userCount, bool engaged, DWORD now)
{
    static uintptr_t s_actor = 0;
    static DWORD s_lastEngagedAt = 0, s_lastRetryAt = 0, s_clearedTouchAt = 0;
    static int oInterActs = -2, oSeqActs = -1, oHadTouch = -1, oTouchDist = -1;
    static int oTrigEvt = -1, oAnimName = -1, oSlotName = -1, oPlayRate = -1, oBlendTime = -1, oLooping = -1;
    static uint32_t mHadTouch = 0, mLooping = 0;
    if (oInterActs == -2) {
        oInterActs = PropOffset("TransGame.TnInteractBase.InteractActions");
        oSeqActs   = PropOffset("TransGame.TnInteractActionSequence.Actions");
        oHadTouch  = PropOffset("TransGame.TnInteractActionHandleTouching.HadTouchingUser", &mHadTouch);
        oTouchDist = PropOffset("TransGame.TnInteractBase.TouchDistance");
        oTrigEvt   = PropOffset("TransGame.TnInteractAction.TriggerEventType");
        oAnimName  = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.AnimName");
        oSlotName  = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.SlotNodeName");
        oPlayRate  = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.PlayRate");
        oBlendTime = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.BlendTime");
        oLooping   = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.Looping", &mLooping);
    }
    PruneLeverTouchDists(pawnPos, fmaxf(g_cfg.leverNear + 0.5f, 4.0f) * CameraWorldScale());
    // Continuously ensure TouchDistance covers where the player is standing (with hysteresis) BEFORE rearmDone early-out!
    if (lever.actor && oTouchDist >= 0 && !LeverDone(lever.actor) && !LeverDisabled(lever.actor)) {
        float lp[3] = {};
        if (ActorPos(lever.actor, lp)) {
            float d = sqrtf((lp[0] - pawnPos[0]) * (lp[0] - pawnPos[0]) + (lp[1] - pawnPos[1]) * (lp[1] - pawnPos[1]));
            float curTd = 0.0f;
            if (ReadFloats(lever.actor + oTouchDist, &curTd, 1) && curTd < d + 90.0f) {
                LeverTouchDistSave* slot = FindTouchDistSave(lever.actor);
                if (!slot) {
                    for (auto& s : g_touchDistSaves) if (!s.actor) { slot = &s; break; }
                    if (!slot) { RestoreTouchDistSlot(g_touchDistSaves[0]); slot = &g_touchDistSaves[0]; }
                    *slot = { lever.actor, ObjClass(lever.actor), ReadU32(lever.actor + 0x04), ReadU32(lever.actor + 0x18), curTd, false };
                }
                float newTd = fmaxf(curTd, d + 90.0f);
                WriteProcessMemory(GetCurrentProcess(), (void*)(lever.actor + oTouchDist), &newTd, 4, nullptr);
            }
        }
    }
    if (lever.actor != s_actor) {
        s_actor = lever.actor;
        s_lastEngagedAt = 0;
        s_lastRetryAt = 0;
        s_clearedTouchAt = 0;
    }
    if (userCount > 0 || engaged) {
        s_lastEngagedAt = now;
        s_clearedTouchAt = 0;
        return;
    }
    LeverTouchDistSave* slot = FindTouchDistSave(lever.actor);
    if (slot && slot->rearmDone) return;
    if (LeverDone(lever.actor) || LeverDisabled(lever.actor)) return;
    if (s_lastEngagedAt && (now - s_lastEngagedAt) < 180u) return;

    float restBar[3] = {};
    BarAt(bar, 0.0f, 0.0f, restBar);
    float rx = bar.bar[0] - restBar[0], ry = bar.bar[1] - restBar[1], rz = bar.bar[2] - restBar[2];
    auto markRearmDone = [&]() {
        LeverTouchDistSave* sl = FindTouchDistSave(lever.actor);
        if (!sl && lever.actor) {
            for (auto& s : g_touchDistSaves) if (!s.actor) { sl = &s; break; }
            if (sl) {
                float curTd = 0.0f;
                if (oTouchDist >= 0) ReadFloats(lever.actor + oTouchDist, &curTd, 1);
                *sl = { lever.actor, ObjClass(lever.actor), ReadU32(lever.actor + 0x04), ReadU32(lever.actor + 0x18), curTd, true };
            }
        } else if (sl) sl->rearmDone = true;
    };
    if (rx * rx + ry * ry + rz * rz <= 25.0f * 25.0f) {
        markRearmDone();
        s_clearedTouchAt = 0;
        return; // already visibly extended
    }

    static float s_barAtRearm[3] = {};
    static uintptr_t s_rearmedActor = 0;
    if (s_rearmedActor == lever.actor && s_clearedTouchAt) {
        float mx = bar.bar[0] - s_barAtRearm[0], my = bar.bar[1] - s_barAtRearm[1], mz = bar.bar[2] - s_barAtRearm[2];
        if (mx * mx + my * my + mz * mz >= 6.0f * 6.0f) {
            markRearmDone();
            return; // handle moved/extended natively -> never re-arm again on this approach!
        }
        if ((now - s_clearedTouchAt) < 400u) return;
    } else if (s_lastRetryAt && (now - s_lastRetryAt) < 500u) {
        return;
    }
    s_lastRetryAt = now;
    if (oInterActs < 0) return;

    uintptr_t touchAnimAct = 0;
    bool clearedAny = false;
    uintptr_t stack[64];
    int sp = 0;
    auto pushArr = [&](uintptr_t owner, int off) {
        if (!owner || off < 0) return;
        uintptr_t data = ReadU32(owner + off);
        uint32_t num = ReadU32(owner + off + 4);
        for (uint32_t i = 0; data >= 0x10000 && i < num && i < 32 && sp < 64; ++i) {
            uintptr_t it = ReadU32(data + i * 4);
            if (it && IsLiveObject(it)) stack[sp++] = it;
        }
    };
    pushArr(lever.actor, oInterActs);
    while (sp > 0) {
        uintptr_t act = stack[--sp];
        uintptr_t cls = ObjClass(act);
        if (Named(cls, "TnInteractActionSequence") && oSeqActs >= 0) {
            pushArr(act, oSeqActs);
            continue;
        }
        if (s_rearmedActor != lever.actor && Named(cls, "TnInteractActionHandleTouching") && oHadTouch >= 0 && mHadTouch) {
            uint32_t w = ReadU32(act + oHadTouch);
            if (w & mHadTouch) {
                uint32_t nw = w & ~mHadTouch;
                if (WriteProcessMemory(GetCurrentProcess(), (void*)(act + oHadTouch), &nw, 4, nullptr)) {
                    clearedAny = true;
                }
            }
        }
        if (!touchAnimAct && Named(cls, "TnInteractActionPlayAnimationOnInteract") && oTrigEvt >= 0 && oAnimName >= 0) {
            uintptr_t ev = ReadU32(act + oTrigEvt);
            char evNm[64] = "";
            if (ev && IsLiveObject(ev) && ObjName(ev, evNm, sizeof evNm) &&
                strstr(evNm, "Touch") && !strstr(evNm, "Untouch")) {
                touchAnimAct = act;
            }
        }
    }
    if (clearedAny) {
        s_rearmedActor = lever.actor;
        s_clearedTouchAt = now;
        s_barAtRearm[0] = bar.bar[0]; s_barAtRearm[1] = bar.bar[1]; s_barAtRearm[2] = bar.bar[2];
        Log("lever: re-armed HandleTouching on %08X (handle retracted %.0f uu) so console extends natively",
            (unsigned)lever.actor, sqrtf(rx * rx + ry * ry + rz * rz));
        return;
    }
    // Secondary fallback: if still retracted >= 400 ms after clearing HadTouchingUser, play the Touch extend anim directly ONCE
    if (touchAnimAct && lever.component && (!s_clearedTouchAt || (now - s_clearedTouchAt) >= 400u)) {
        uint32_t animFn = ReadU32(touchAnimAct + oAnimName);
        uint32_t slotFn = (oSlotName >= 0) ? ReadU32(touchAnimAct + oSlotName) : 0;
        float rate = 1.0f, blend = 0.15f;
        if (oPlayRate >= 0) ReadFloats(touchAnimAct + oPlayRate, &rate, 1);
        if (oBlendTime >= 0) ReadFloats(touchAnimAct + oBlendTime, &blend, 1);
        bool loop = (oLooping >= 0 && mLooping) && ((ReadU32(touchAnimAct + oLooping) & mLooping) != 0);
        uintptr_t slot = FindLeverSlotNode(lever.component, slotFn);
        if (slot && animFn) {
            EnginePlaySlotAnim(slot, animFn, rate > 0.05f ? rate : 1.0f, blend >= 0.0f ? blend : 0.15f, 0.0f, loop, true, true);
            Log("lever: played Touch extend anim on %08X slot %08X", (unsigned)lever.actor, (unsigned)slot);
        }
        s_rearmedActor = lever.actor;
        markRearmDone();
    } else if (s_rearmedActor == lever.actor && s_clearedTouchAt && (now - s_clearedTouchAt) >= 400u) {
        markRearmDone();
    }
}

void Offer(Lever& lever, uintptr_t pawn, uintptr_t candidate, const float p[3], DWORD now)
{
    Bar bar = {};
    if (!ReadBar(lever, bar)) return;
    Bar rawBar = bar; // preserve unmodified bar Z so EnsureLeverExtended sees true retracted height!
    // If the lever is enabled (e.g. showing native "Press X" prompt) while its visual handle bone is still
    // retracted deep inside the console (e.g. L05_Soundwave left Megatron lever), project grab height up to
    // comfortable console-top reach so VR Grip can grab it & send native X to pop the handle out cleanly!
    float hrOffer[3], haxOffer[3][3], wsOffer = CameraWorldScale();
    if (CameraHeadPose(hrOffer, haxOffer)) {
        float eyeZ = p[2] + hrOffer[2];
        if (bar.bar[2] < eyeZ - 0.65f * wsOffer) {
            bar.bar[2] = eyeZ - 0.32f * wsOffer;
        }
    }
    float ends[2][3], local[2][3];
    for (int e = 0; e < 2; e++)
        for (int i = 0; i < 3; i++) ends[e][i] = bar.bar[i] + (e ? kBarHalf : -kBarHalf) * bar.side[i];
    if (!CameraWorldToVR(ends[0], local[0]) || !CameraWorldToVR(ends[1], local[1])) return;
    // (the game taking it: Users.Num > 0 or its action the player's, the pull not on yet - vr.cpp keeps X held through that)
    static const int usersOff = PropOffset("TransGame.TnInteractBase.Users");
    uint32_t userCount = usersOff >= 0 ? ReadU32(lever.actor + usersOff + 4) : 0;
    static uint32_t lastUsers;
    if (userCount != lastUsers) {
        lastUsers = userCount;
        Log("lever: Users.Num -> %u on %08X", userCount, (unsigned)lever.actor);
    }
    int state = ActionState(lever.actor, pawn);
    const bool engaged = (userCount > 0 || ((state & 2) && !(state & 24)));
    if (engaged) g_leverEngagedUntil.store(now + 350u, std::memory_order_relaxed);
    EnsureLeverExtended(lever, rawBar, p, userCount, engaged, now);
    VRSetLever(lever.actor, local[0], local[1], true, engaged ? 1 : 0);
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
    static uintptr_t toldCandidate;
    if (told == lever.actor && toldCandidate == candidate && now - toldAt < 2000) return;
    told = lever.actor;
    toldCandidate = candidate;
    toldAt = now;
    float hr[3], hax[3][3], ws = CameraWorldScale();
    if (!CameraHeadPose(hr, hax)) return;
    float fx = bar.hinge[0] - p[0], fy = bar.hinge[1] - p[1], fl = fmaxf(sqrtf(fx * fx + fy * fy), 1.0f);
    float ox = bar.bar[0] - p[0] - hr[0], oy = bar.bar[1] - p[1] - hr[1];
    char name[64] = "?";
    ObjName(lever.actor, name, sizeof name);
    const char* use = candidate == lever.actor ? "lever" : candidate ? "another actor" : "none";
    Log("lever: %s offered to the hand: its crossbar %.2f m ahead of the eyes, %.2f m to the side, %.2f m under (native Use target: %s)",
        name, (ox * fx + oy * fy) / fl / ws, (ox * fy - oy * fx) / fl / ws, (p[2] + hr[2] - bar.bar[2]) / ws, use);
}

} // namespace

bool LeverHandPose(int hand, float world[3], float axes[3][3])
{
    if (g_hand != hand || GetTickCount() - g_handleAt > 100) return false;
    memcpy(world, g_handle, sizeof g_handle);
    memcpy(axes, g_axes, sizeof g_axes);
    return true;
}

static std::atomic<float> g_nativeProgress{ -1.0f };

bool LeverInteractionActive()
{
    if (g_current.load() != 0) return true;
    DWORD until = g_leverEngagedUntil.load(std::memory_order_relaxed);
    return until != 0 && (int)(until - GetTickCount()) > 0;
}
float LeverNativeProgress() { return g_nativeProgress.load(std::memory_order_relaxed); }
bool LeverNearPlayer()
{
    if (g_current.load() != 0) return true;
    DWORD tk = g_leverNearTick.load(std::memory_order_relaxed);
    return tk != 0 && (GetTickCount() - tk) < 700;
}
bool LeverIconNearPlayer()
{
    if (g_current.load() != 0 || LeverInteractionActive()) return true;
    DWORD tk = g_leverIconNearTick.load(std::memory_order_relaxed);
    return tk != 0 && (GetTickCount() - tk) < 500;
}
bool LeverPromptHideActive()
{
    if (g_current.load() != 0 || LeverInteractionActive()) return true;
    DWORD tk = g_leverPromptHideTick.load(std::memory_order_relaxed);
    return tk != 0 && (GetTickCount() - tk) < 500;
}
bool LeverWantsPush() { return g_push.load(); }
float LeverHeldProgress() { return g_heldProgress.load(); }
float LeverHeldStrain() { return g_strain.load(); }
void LeverNoteActor(uintptr_t actor) { NoteLeverActorInternal(actor); }
bool LeverUseReady(uintptr_t actor) { return actor && g_useReady.load() == actor; }

void LeverUpdate(uintptr_t pawn)
{
    DWORD now = GetTickCount();
    PreserveLeversAfterUse(now);
    FuseUpdate(pawn);
    if (!g_cfg.leverByHand || !pawn || !WeaponsRobotForm() || !ActorsReady(pawn) ||
        WeaponsMountedTurret(pawn) || WeaponsTurretMounting(pawn)) {
        g_useReady = 0;
        g_leverIconNearTick.store(0, std::memory_order_relaxed);
        g_leverPromptHideTick.store(0, std::memory_order_relaxed);
        SetLeverConditions(0);
        SetLeverCollider(0);
        NeutralizeWalkActions(0);
        Off();
        SpotRestore();
        return;
    }
    for (auto& lever : g_levers)
        if (lever.actor && (!ActorAlive(lever.actor) || !IsLeverFast(lever.actor))) lever = {};
    static const int usable = PropOffset("TransGame.TnPawn._UseableInteract");
    const uintptr_t candidate = usable >= 0 ? ReadU32(pawn + usable) : 0;
    NoteLeverActorInternal(candidate);
    float p[3];
    if (!ActorPos(pawn, p)) {
        g_useReady = 0;
        SetLeverConditions(0);
        SetLeverCollider(0);
        NeutralizeWalkActions(0);
        Off();
        SpotRestore();
        return;
    }
    float radius = g_cfg.leverNear * CameraWorldScale();
    const uintptr_t request = g_cfg.leverGrabStart ? VRLeverGrabRequest() : 0;
    Lever* offer = nullptr;
    Lever* requested = nullptr;
    Lever* active = nullptr;
    uintptr_t activePull = 0;
    float offerD = 0.0f;
    for (auto& lever : g_levers) {
        float at[3];
        if (!lever.actor || !ActorPos(lever.actor, at)) continue;
        float dx = at[0] - p[0], dy = at[1] - p[1];
        if (dx * dx + dy * dy > radius * radius || fabsf(at[2] - p[2]) > radius) continue;
        if (!lever.component && !lever.noBar) {
            BindBar(lever);
            if (!lever.component) {
                lever.noBar = true;
                char nm[64] = "?", cn[64] = "?";
                ObjName(lever.actor, nm, sizeof nm);
                if (uintptr_t cls = ObjClass(lever.actor)) ObjName(cls, cn, sizeof cn);
                Log("lever: skipping %s (%s %08X) - no crossbar bones (keeping native X & collision)", nm, cn, (unsigned)lever.actor);
            }
        }
        const bool hasPullAct = (ActionState(lever.actor, pawn) & 1) != 0;
        if (lever.noBar || !lever.component || !hasPullAct) continue;
        uintptr_t pull = PlayerPull(lever.actor, pawn);
        if (pull) {
            active = &lever;
            activePull = pull;
            break;
        }
        float d = dx * dx + dy * dy;
        if (!g_cfg.leverGrabStart || LeverDone(lever.actor) || LeverDisabled(lever.actor)) continue;
        if (lever.actor == request && ActorAlive(lever.actor)) requested = &lever;
        if (!offer || lever.actor == candidate || (offer->actor != candidate && d < offerD)) {
            offer = &lever;
            offerD = d;
        }
    }

    static const int usersOff = PropOffset("TransGame.TnInteractBase.Users");
    uint32_t reqUsers = requested && usersOff >= 0 ? ReadU32(requested->actor + usersOff + 4) : 0;
    const int requestedState = requested ? ActionState(request, pawn) : 0;
    const bool taking = ((requestedState & 2) && !(requestedState & 24)) || reqUsers > 0;
    static uintptr_t reqActor;
    static DWORD reqSince;
    if (requested && !active) {
        if (reqActor != requested->actor) { reqActor = requested->actor; reqSince = now; }
        offer = requested;
    } else {
        reqActor = 0;
        reqSince = 0;
    }
    const DWORD heldMs = (requested && reqSince) ? (now - reqSince) : 0;
    const bool pulseGap = requested && !active && !taking && ((heldMs % 160) >= 100);
    g_useReady = (requested && !active && !pulseGap) ? request : 0;

    bool candIsLever = false;
    if (candidate && IsLeverFast(candidate) && !LeverDone(candidate) && !LeverDisabled(candidate)) {
        for (const auto& lever : g_levers) {
            if (lever.actor == candidate && !lever.noBar && lever.component && (ActionState(lever.actor, pawn) & 1) != 0) {
                candIsLever = true;
                break;
            }
        }
    }
    const bool candIsOther = candidate && !candIsLever;
    if (active || offer || requested || candIsLever) {
        g_leverNearTick.store(now ? now : 1, std::memory_order_relaxed);
    }
    if ((active || offer || requested || candIsLever) && !candIsOther) {
        g_leverPromptHideTick.store(now ? now : 1, std::memory_order_relaxed);
    } else {
        g_leverPromptHideTick.store(0, std::memory_order_relaxed);
    }
    bool iconNear = (active || offer || requested || candIsLever);
    if (!iconNear && !candIsOther) {
        const float iconR = fmaxf(g_cfg.leverNear + 3.0f, 6.5f) * CameraWorldScale();
        const float iconR2 = iconR * iconR;
        for (auto& lever : g_levers) {
            float at[3];
            if (!lever.actor || lever.noBar || !lever.component || !ActorPos(lever.actor, at)) continue;
            if ((ActionState(lever.actor, pawn) & 1) == 0) continue;
            if (LeverDone(lever.actor) || LeverDisabled(lever.actor)) continue;
            float dx = at[0] - p[0], dy = at[1] - p[1];
            if (dx * dx + dy * dy <= iconR2 && fabsf(at[2] - p[2]) <= iconR) {
                iconNear = true;
                break;
            }
        }
    }
    g_leverIconNearTick.store((iconNear && !candIsOther) ? (now ? now : 1) : 0, std::memory_order_relaxed);
    if (active) {
        Lever& lever = *active;
        uintptr_t pull = activePull;
        if (pull && g_current != lever.actor) {
            Log("lever: native pull %08X started (%.1f s for all of it)", (unsigned)pull, PullDuration(pull));
            g_current = lever.actor;
        }
        ArmLeverWatch(lever.actor);
        SetLeverConditions(lever.actor);
        SetLeverCollider(lever.actor);
        NeutralizeWalkActions(lever.actor);

        Bar bar = {};
        bool known = ReadBar(lever, bar);
        float progress = 0.0f;
        bool progressOk = ReadProgress(pull, progress);
        if (progressOk) g_nativeProgress.store(progress, std::memory_order_relaxed);
        g_leverEngagedUntil.store(now + 350u, std::memory_order_relaxed);
        float ws = CameraWorldScale();

        int hand;
        float rel[3], ax[3][3];
        g_hand = -1;
        bool held = VRLeverHand(lever.actor, hand);
        bool handOk = held && CameraHandPose(hand, rel, ax);

        // Update the crossbar's VR active segment from the current bar position.
        float curBarCenter[3] = { bar.bar[0], bar.bar[1], bar.bar[2] };
        if (known && g_hold.lever == lever.actor && g_hold.hand >= 0)
            BarAt(bar, g_hold.travel, 0.0f, curBarCenter);
        else if (known) {
            float hrAct[3], haxAct[3][3];
            if (CameraHeadPose(hrAct, haxAct) && curBarCenter[2] < (p[2] + hrAct[2]) - 0.65f * ws)
                curBarCenter[2] = (p[2] + hrAct[2]) - 0.32f * ws;
        }
        float ends[2][3], local[2][3];
        for (int e = 0; e < 2; e++)
            for (int i = 0; i < 3; i++) ends[e][i] = known ? curBarCenter[i] + (e ? kBarHalf : -kBarHalf) * bar.side[i] : p[i];
        if (CameraWorldToVR(ends[0], local[0]) && CameraWorldToVR(ends[1], local[1]))
            VRSetLever(lever.actor, local[0], local[1], known, 2);

        static DWORD logged;
        bool tell = now - logged >= 500;
        if (tell && pull) {
            logged = now;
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
            g_hold.pull = 0;
            g_hold.finishing = false;
            g_hold.lastSetTravel = -1.0f;
            g_heldProgress = -1.0f;
            g_strain = 0.0f;
            g_push = false;
            return;
        }
        if (g_hold.lever != lever.actor || g_hold.hand != hand || g_hold.pull != pull) {
            g_hold.lever = lever.actor;
            g_hold.hand = hand;
            g_hold.pull = pull;
            g_hold.activeSince = now;
            float s = 0.0f;
            for (int i = 0; i < 3; i++) s += (p[i] + rel[i] - bar.bar[i]) * bar.side[i];
            g_hold.along = s < -kBarHalf ? -kBarHalf : s > kBarHalf ? kBarHalf : s;
            g_hold.travel = pull ? progress : 0.0f;
            g_hold.finishing = false;
            g_hold.slid = 0;
            g_hold.speed = 0.0f;
            g_hold.at = Seconds();
            g_hold.lastSetTravel = -1.0f;
            g_hold.prevProgress = pull ? progress : 0.0f;
            g_hold.rollbackUntil = 0;
            Log("lever: taken by the %s hand %.2f m along the crossbar at %.2f (%.0f deg, hinge-pivot)",
                hand ? "right" : "left", g_hold.along / ws, g_hold.travel, PathAngle(g_hold.travel));
        }
        const bool inStartup = (now - g_hold.activeSince) < 220u;
        // Detect native red-beam fail / rollback on TnInteractivePull (e.g. L05_Soundwave Megatron arm assembly)
        if (pull && progressOk && inStartup) {
            if (progress < g_hold.travel - 0.02f) {
                g_hold.travel = progress;
                g_hold.lastSetTravel = -1.0f;
            }
        } else if (pull && progressOk &&
            ((g_hold.lastSetTravel >= 0.0f && progress < g_hold.lastSetTravel - 0.035f) ||
             (progress < g_hold.prevProgress - 0.025f))) {
            g_hold.rollbackUntil = now + 900u;
            g_hold.travel = progress;
            g_hold.finishing = false;
            g_hold.lastSetTravel = -1.0f;
            g_push = false;
            Log("lever: native rollback detected (%.2f -> %.2f) - yielding to game fail/reset", g_hold.prevProgress, progress);
        } else if (pull && progressOk && g_hold.rollbackUntil && (int)(now - g_hold.rollbackUntil) < 0 &&
                   progress < g_hold.prevProgress - 0.005f) {
            g_hold.rollbackUntil = now + 400u;
            g_hold.travel = progress;
            g_push = false;
        }
        g_hold.prevProgress = pull ? progress : g_hold.prevProgress;
        // Compute crossbar angle directly about the real world hinge C_Robo04_XT!
        float d[3], angle = 0.0f, across = 0.0f, want = g_hold.travel;
        for (int i = 0; i < 3; i++) d[i] = (p[i] + rel[i]) - bar.hinge[i];
        if (AngleOf(bar, d, angle, across) && across > 0.14f * ws && fabsf(angle) <= 135.0f) {
            want = PathTravel(angle);
        }
        double t = Seconds();
        float dt = (float)(t - g_hold.at);
        dt = dt < 0.0f ? 0.0f : dt > 0.1f ? 0.1f : dt;
        g_hold.at = t;
        float dur = pull ? PullDuration(pull) : 4.5f;
        // Authentic vanilla TFOC lever stiffness: pull speed matches the exact native pull duration (e.g. 5.5 s),
        // with full heavy mechanical lag (kHeavyGap / kHeavyEase) — pulling fast feels genuinely heavy!
        float rate = 1.0f / fmaxf(dur, 1.0f), aim = (want - g_hold.travel) / fmaxf(kHeavyGap, 0.08f);
        aim = aim < -rate ? -rate : aim > rate ? rate : aim;
        g_hold.speed += (aim - g_hold.speed) * (1.0f - expf(-dt / fmaxf(kHeavyEase, 0.06f)));
        float travel = g_hold.travel + g_hold.speed * dt;
        travel = travel < 0.0f ? 0.0f : travel > 1.0f ? 1.0f : travel;
        const bool inRollback = g_hold.rollbackUntil && (int)(g_hold.rollbackUntil - now) > 0;
        if (inRollback) {
            g_hold.travel = pull ? progress : travel;
            g_hold.finishing = false;
            g_hold.lastSetTravel = -1.0f;
            g_push = false;
        } else {
            if (pull && !g_hold.finishing && travel >= 0.96f) {
                g_hold.finishing = true;
                Log("lever: at the end (%.2f, the hand at %.2f) - the game finishes it", travel, want);
            }
            // Only inject pull stick when the player's hand is actually pulling forward (neutral during timing pauses!)
            g_push = (g_hold.speed > 0.04f) || g_hold.finishing;
            if (g_hold.finishing) {
                g_hold.travel = fmaxf(progress, travel);
                g_hold.lastSetTravel = -1.0f;
            } else {
                // Hold the lever rock-solid at the player's hand position while gripping (even when the hand pauses!),
                // and reset _ReleaseTimer so UE3's ~0.5 s ReleaseDelay never fires IPE_Release during a stationary hold.
                g_hold.travel = travel;
                SetTravel(pull, travel);
                g_hold.lastSetTravel = travel;
                static const int relTimerOff = PropOffset("TransGame.TnInteractivePull._ReleaseTimer");
                if (pull && relTimerOff >= 0) {
                    float z = 0.0f;
                    WriteProcessMemory(GetCurrentProcess(), (void*)(pull + relTimerOff), &z, sizeof z, nullptr);
                }
            }
        }
        g_heldProgress = g_hold.travel;
        g_strain = g_hold.finishing ? 0.0f : want - g_hold.travel;
        BarAt(bar, g_hold.travel, g_hold.along, g_handle);
        memcpy(g_axes, ax, sizeof g_axes);
        g_hand = hand;
        g_handleAt = now;
        if (tell)
            Log("lever: the hand at %.1f deg about hinge (%.2f m), wants %.2f -> %.2f at %+.2f/s%s", angle,
                across / ws, want, g_hold.travel, g_hold.speed, g_hold.finishing ? " (the game finishes it)" : "");
        return;
    }
    if (offer) {
        SetLeverConditions(offer->actor);
        SetLeverCollider(offer->actor);
        NeutralizeWalkActions(offer->actor);
        SpotHold(offer->actor, pawn, p);
        Offer(*offer, pawn, candidate, p, now);

        // Instant frame-1 physical crossbar pull as soon as Grip holds the bar (even before PlayerPull attaches).
        int hand = -1;
        float rel[3], ax[3][3];
        Bar bar = {};
        if (requested && VRLeverHand(offer->actor, hand) && CameraHandPose(hand, rel, ax) && ReadBar(*offer, bar)) {
            float ws = CameraWorldScale();
            if (g_hold.lever != offer->actor || g_hold.hand != hand) {
                g_hold.lever = offer->actor;
                g_hold.hand = hand;
                g_hold.pull = 0;
                float s = 0.0f;
                for (int i = 0; i < 3; i++) s += (p[i] + rel[i] - bar.bar[i]) * bar.side[i];
                g_hold.along = s < -kBarHalf ? -kBarHalf : s > kBarHalf ? kBarHalf : s;
                g_hold.travel = 0.0f;
                g_hold.finishing = false;
                g_hold.speed = 0.0f;
                g_hold.at = Seconds();
            }
            float d[3], angle = 0.0f, across = 0.0f, want = g_hold.travel;
            for (int i = 0; i < 3; i++) d[i] = (p[i] + rel[i]) - bar.hinge[i];
            if (AngleOf(bar, d, angle, across) && across > 0.14f * ws && fabsf(angle) <= 135.0f) want = PathTravel(angle);
            double t = Seconds();
            float dt = (float)(t - g_hold.at);
            dt = dt < 0.0f ? 0.0f : dt > 0.1f ? 0.1f : dt;
            g_hold.at = t;
            // Heavy pre-attach stiffness until native pull starts and supplies exact PullDuration(pull)
            float rate = 1.0f / 4.8f, aim = (want - g_hold.travel) / fmaxf(kHeavyGap, 0.08f);
            aim = aim < -rate ? -rate : aim > rate ? rate : aim;
            g_hold.speed += (aim - g_hold.speed) * (1.0f - expf(-dt / fmaxf(kHeavyEase, 0.06f)));
            float travel = g_hold.travel + g_hold.speed * dt;
            g_hold.travel = fminf(fmaxf(travel, 0.0f), 0.18f);
            WriteBarBone(*offer, g_hold.travel);
            g_heldProgress = g_hold.travel;
            g_strain = want - g_hold.travel;
            g_push = false;
            BarAt(bar, g_hold.travel, g_hold.along, g_handle);
            memcpy(g_axes, ax, sizeof g_axes);
            g_hand = hand;
            g_handleAt = now;
            float curBarCenter[3] = {}, ends[2][3], local[2][3];
            BarAt(bar, g_hold.travel, 0.0f, curBarCenter);
            for (int e = 0; e < 2; e++)
                for (int i = 0; i < 3; i++) ends[e][i] = curBarCenter[i] + (e ? kBarHalf : -kBarHalf) * bar.side[i];
            if (CameraWorldToVR(ends[0], local[0]) && CameraWorldToVR(ends[1], local[1]))
                VRSetLever(offer->actor, local[0], local[1], true, taking ? 1 : 0);
        } else {
            g_hold.hand = -1;
            g_push = false;
            g_heldProgress = -1.0f;
            g_strain = 0.0f;
            g_hand = -1;
            if (g_current) { g_current = 0; Log("lever: native interaction ended"); }
        }
    } else {
        Off();
        SetLeverConditions(0);
        SetLeverCollider(0);
        NeutralizeWalkActions(0);
        float pp[3] = {};
        PruneLeverTouchDists((pawn && ActorPos(pawn, pp)) ? pp : nullptr, fmaxf(g_cfg.leverNear + 0.5f, 4.0f) * CameraWorldScale());
        SpotRestore();
    }
}

void LeverOnWorldUnload()
{
    Off();
    g_hold = {};
    g_current = 0;
    g_scanAt = 0;
    g_spot = {};
    for (auto& w : g_leverWatch) w = {};
    for (auto& s : g_touchDistSaves) s = {};
    g_leverClsCache.clear();
    g_leverNearTick.store(0, std::memory_order_relaxed);
    g_leverIconNearTick.store(0, std::memory_order_relaxed);
    g_leverPromptHideTick.store(0, std::memory_order_relaxed);
    g_push = false;
    g_heldProgress = -1.0f;
    g_strain = 0.0f;
    g_hand = -1;
    g_leverEngagedUntil.store(0, std::memory_order_relaxed);
}
