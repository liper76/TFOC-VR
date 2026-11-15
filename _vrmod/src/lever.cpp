// The game's interactive pull owns the lever's animation rate, cancellation and completion.
// The controller limits its travel while the player holds the handle.
#include "common.h"
#include "vrmath.h"
#include <atomic>
#include <string.h>

bool ActorsReady(uintptr_t pawn);
bool ActorAlive(uintptr_t actor);
bool ActorPos(uintptr_t actor, float out[3]);
void ForEachActor(bool (*fn)(uintptr_t, void*), void* context);

namespace {

struct Lever {
    uintptr_t actor;
    uintptr_t component;
    uintptr_t socket;
    int bone;
};
Lever g_levers[16];
DWORD g_scanAt;
std::atomic<uintptr_t> g_current;
int g_hand = -1;
float g_handle[3], g_axes[3][3];
DWORD g_handleAt;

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

void BindHandle(Lever& lever)
{
    static const int components = PropOffset("Engine.Actor.Components");
    static const int meshOff = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    static const int sockets = PropOffset("Engine.SkeletalMesh.Sockets");
    static const int socketName = PropOffset("Engine.SkeletalMeshSocket.SocketName");
    static const int boneName = PropOffset("Engine.SkeletalMeshSocket.BoneName");
    if (meshOff < 0 || socketName < 0 || boneName < 0) return;
    for (int i = 0; i < 32; i++) {
        uintptr_t comp = ArrayItem(lever.actor, components, i, 32);
        if (!comp) continue;
        if (!Named(ObjClass(comp), "SkeletalMeshComponent")) continue;
        uintptr_t mesh = ReadU32(comp + meshOff);
        if (!Named(mesh, "AP_InteractLever_SKEL")) continue;
        for (int j = 0; j < 32; j++) {
            uintptr_t socket = ArrayItem(mesh, sockets, j, 32);
            if (!socket) continue;
            char name[64];
            if (!FNameStr(ReadU32(socket + socketName), name, sizeof name) || strcmp(name, "Socket_FX1")) continue;
            // The skeletal reference table and bone record layout are documented in body.cpp.
            uintptr_t table = ReadU32((uintptr_t)GetModuleHandleW(nullptr) + 0x1601A60);
            unsigned index = ReadU32(mesh + 0x68);
            if (!table || index > 4096) return;
            uintptr_t entry = table + index * 0x20;
            uintptr_t ref = ReadU32(entry + 8);
            unsigned count = ReadU32(entry + 12);
            uint32_t wanted = ReadU32(socket + boneName);
            if (!ref || count > 400) return;
            for (unsigned k = 0; k < count; k++) {
                if (ReadU32(ref + k * 0x30 + 0x20) != wanted) continue;
                lever.component = comp;
                lever.socket = socket;
                lever.bone = (int)k;
                Log("lever: live handle bound to Socket_FX1, bone %u", k);
                return;
            }
        }
    }
}

bool ReadHandle(Lever& lever)
{
    static const int location = PropOffset("Engine.SkeletalMeshSocket.RelativeLocation");
    static const int rotation = PropOffset("Engine.SkeletalMeshSocket.RelativeRotation");
    static const int bases = PropOffset("Engine.SkeletalMeshComponent.SpaceBases");
    static const int localToWorld = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (location < 0 || rotation < 0 || bases < 0 || localToWorld < 0) return false;
    if (!lever.socket) BindHandle(lever);
    if (!lever.socket) return false;
    uintptr_t atoms = ReadU32(lever.component + bases);
    unsigned count = ReadU32(lever.component + bases + 4);
    float atom[8], offset[3], matrix[16];
    if (!atoms || count > 400 || (unsigned)lever.bone >= count ||
        !ReadFloats(atoms + lever.bone * 0x20, atom, 8) || !ReadFloats(lever.socket + location, offset, 3) ||
        !ReadFloats(lever.component + localToWorld, matrix, 16)) return false;

    Mat3 bone = QuatToMat(atom[0], atom[1], atom[2], atom[3]);
    Vec3 p = Mul(bone, Vec3{ offset[0] * atom[7], offset[1] * atom[7], offset[2] * atom[7] });
    p.x += atom[4];
    p.y += atom[5];
    p.z += atom[6];
    for (int i = 0; i < 3; i++) g_handle[i] = matrix[12 + i] + p.x * matrix[i] + p.y * matrix[4 + i] + p.z * matrix[8 + i];
    Mat3 grip = Mul(bone, RotatorToMat((int)ReadU32(lever.socket + rotation), (int)ReadU32(lever.socket + rotation + 4),
                                      (int)ReadU32(lever.socket + rotation + 8)));
    for (int axis = 0; axis < 3; axis++) {
        Vec3 v = grip.col(axis);
        float* out = g_axes[axis];
        for (int i = 0; i < 3; i++) out[i] = v.x * matrix[i] + v.y * matrix[4 + i] + v.z * matrix[8 + i];
        float len = sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
        if (len < 0.001f) return false;
        for (int i = 0; i < 3; i++) out[i] /= len;
    }
    return true;
}

float LimitTravel(uintptr_t pull, float target)
{
    static const int percent = PropOffset("TransGame.TnInteractivePull._PercentComplete");
    static const int master = PropOffset("TransGame.TnInteractivePull._MasterAnimator");
    static const int slave = PropOffset("TransGame.TnInteractivePull._SlaveAnimator");
    static const int desired = PropOffset("TransGame.TnAnimNodeInteractivePull._DesiredPullPosition");
    if (percent < 0 || master < 0 || slave < 0 || desired < 0) return -1.0f;
    float progress;
    if (!ReadFloats(pull + percent, &progress, 1) || progress < 0.0f || progress > 1.0f) return -1.0f;
    if (progress <= target || target >= 1.0f) return progress;
    uintptr_t animators[] = { ReadU32(pull + master), ReadU32(pull + slave) };
    if (!WriteProcessMemory(GetCurrentProcess(), (void*)(pull + percent), &target, sizeof target, nullptr)) return progress;
    for (uintptr_t animator : animators)
        if (animator) WriteProcessMemory(GetCurrentProcess(), (void*)(animator + desired), &target, sizeof target, nullptr);
    return target;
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
        free->actor = actor;
        return true;
    }, nullptr);
}

void Off()
{
    if (!g_current) return;
    g_current = 0;
    g_hand = -1;
    float zero[3] = {};
    VRSetLever(0, zero, false);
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
            Log("lever: native pull %08X started", (unsigned)pull);
            g_current = lever.actor;
        }
        bool socket = ReadHandle(lever);
        float local[3];
        if (CameraWorldToVR(socket ? g_handle : at, local)) VRSetLever(lever.actor, local, socket);

        int hand;
        float target;
        g_hand = -1;
        if (VRLeverTarget(lever.actor, hand, target)) {
            // Leave a frame of headroom below completion. A full stroke lets the game finish the pull.
            float actual = LimitTravel(pull, target >= 1.0f ? 1.0f : fminf(target, 0.95f));
            if (socket) { g_hand = hand; g_handleAt = now; }
            static DWORD logged;
            if (now - logged >= 500) {
                logged = now;
                Log("lever: hand target %.2f, native %.2f, handle %.1f %.1f %.1f%s",
                    target, actual, g_handle[0], g_handle[1], g_handle[2], socket ? "" : " (unavailable)");
            }
        }
        return;
    }
    Off();
}
