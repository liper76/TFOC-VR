// Stage 6.1: Physical 3D Fuse / Transformer insertion (TnInteractFuseBox).
// Carries the real in-game 3D fuse mesh component (AttachedMeshes / BaseMesh child) directly in the player's
// VR hand with AbsoluteTranslation/Rotation/Scale (zero fake 2D bomb sprite!), neutralizes TnInteractBase
// auto-walk/adjust actions (DesiredLocationOffset + reach UseConditions), and delivers progressive alignment
// haptics as the player physically slides the fuse into the socket.
#include "common.h"
#include "vrmath.h"
#include <cmath>
#include <cstring>
#include <mutex>

namespace {
std::mutex fuseMutex;
uintptr_t fuseSite;
Vec3 socketAt, outside;         // VR local space (m)
Vec3 socketWorld, outsideWorld; // World space (uu)
DWORD siteSeen;
int holding = -1;
Vec3 pickedAt;
DWORD insertedAt;
DWORD lastBuzzAt;

// Cached nearby TnInteractFuseBox actors (fed from shared pull.cpp scan + UseableInteract -> zero sync ForEachActor!)
uintptr_t g_scannedSite;
uintptr_t g_fuseSites[8];

// Real 3D fuse mesh component carried in hand via AbsoluteTranslation/Rotation/Scale (same proven UE3 method as plant.cpp)
struct FuseMeshCarry {
    uintptr_t actor;
    uintptr_t comp;
    uint32_t absT, absR, absS, hidden;
    float trans[3];
    int rot[3];
    float scale0;
    bool active;
} g_mesh;

// Auto-walk neutralization (keeps DesiredLocationOffset at player's current position & relaxes reach UseConditions)
struct FuseHold {
    uintptr_t actor;
    float origLoc[3];
    int origYaw;
    uintptr_t cond[8];
    uint32_t condWord[8];
    int nCond;
} g_hold;

struct FuseOffsets {
    bool init;
    int candidate, rot, hotspot, desired, desiredRot, attached, users, conds;
    int disabled, condDis, hiddenGame, absT, absR, absS, translation, compRot, scale, l2w, reattach;
    uint32_t disabledMask, condDisMask, hiddenMask, absTMask, absRMask, absSMask, reattachMask;
} g_off;

void InitOffsets()
{
    if (g_off.init) return;
    g_off.init = true;
    g_off.candidate = PropOffset("TransGame.TnPawn._UseableInteract");
    g_off.rot = PropOffset("Engine.Actor.Rotation");
    g_off.hotspot = PropOffset("TransGame.TnInteractBase.HotSpotLocationOffset");
    g_off.desired = PropOffset("TransGame.TnInteractBase.DesiredLocationOffset");
    g_off.desiredRot = PropOffset("TransGame.TnInteractBase.DesiredRotationOffset");
    g_off.attached = PropOffset("TransGame.TnInteractBase.AttachedMeshes");
    g_off.users = PropOffset("TransGame.TnInteractBase.Users");
    g_off.conds = PropOffset("TransGame.TnInteractBase.UseConditions");
    g_off.disabled = PropOffset("TransGame.TnInteractBase._Disabled", &g_off.disabledMask);
    g_off.condDis = PropOffset("TransGame.TnInteractCondition.bDisabled", &g_off.condDisMask);
    g_off.hiddenGame = PropOffset("Engine.PrimitiveComponent.HiddenGame", &g_off.hiddenMask);
    g_off.absT = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &g_off.absTMask);
    g_off.absR = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &g_off.absRMask);
    g_off.absS = PropOffset("Engine.PrimitiveComponent.AbsoluteScale", &g_off.absSMask);
    g_off.translation = PropOffset("Engine.PrimitiveComponent.Translation");
    g_off.compRot = PropOffset("Engine.PrimitiveComponent.Rotation");
    g_off.scale = PropOffset("Engine.PrimitiveComponent.Scale");
    g_off.l2w = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    g_off.reattach = PropOffset("Engine.ActorComponent.bNeedsReattach", &g_off.reattachMask);
}

bool ReadField(uintptr_t address, void* out, size_t size)
{
    SIZE_T read = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, size, &read) &&
        read == size;
}

bool IsObjValid(uintptr_t o) { return o >= 0x10000 && ObjClass(o) != 0; }
Vec3 CrossV(Vec3 a, Vec3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
Vec3 NrmV(Vec3 v) { float l = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z); return l > 1e-6f ? Vec3{ v.x / l, v.y / l, v.z / l } : Vec3{ 1, 0, 0 }; }
Mat3 FromColsM(Vec3 x, Vec3 y, Vec3 z) { return { { { x.x, y.x, z.x }, { x.y, y.y, z.y }, { x.z, y.z, z.z } } }; }
Mat3 TransposeM(const Mat3& m)
{
    Mat3 r;
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) r.m[i][j] = m.m[j][i];
    return r;
}

// Fast UClass-pointer-verified class-id cache: O(1) speed and 100% immune to classId reuse!
static uintptr_t g_fuseCls[0x2000];
static int8_t g_fuseCid[0x2000];

bool IsFuseBoxClassFast(uintptr_t actor)
{
    if (actor < 0x10000 || (actor & 3)) return false;
    bool ok = false;
    uint32_t h = ReadU32(actor + 0x14, &ok);
    if (!ok) return false;
    uint16_t cid = (uint16_t)(h & 0x1FFFu);
    uintptr_t c = ClassByIdFast(cid);
    if (!c) c = ObjClass(actor);
    if (!c) return false;
    if (g_fuseCls[cid] != c) {
        char cls[64] = "";
        g_fuseCls[cid] = c;
        g_fuseCid[cid] = (ObjName(c, cls, sizeof cls) &&
                          (strcmp(cls, "TnInteractFuseBox") == 0 || strstr(cls, "FuseBox"))) ? 1 : 0;
    }
    return g_fuseCid[cid] > 0;
}

bool IsFuseBoxActor(uintptr_t actor)
{
    if (!IsFuseBoxClassFast(actor) || !ActorAlive(actor)) return false;
    if (g_off.disabled >= 0 && g_off.disabledMask && (ReadU32(actor + g_off.disabled) & g_off.disabledMask))
        return false;
    return true;
}

// Find the real 3D fuse mesh component attached to TnInteractFuseBox (AttachedMeshes[0..N])
uintptr_t FindFuseMeshComponent(uintptr_t actor)
{
    if (!actor || g_off.attached < 0) return 0;
    bool ok = false;
    uintptr_t data = ReadU32(actor + g_off.attached, &ok);
    uint32_t num = ReadU32(actor + g_off.attached + 4);
    if (!ok || !data || num == 0 || num > 16) return 0;
    // AttachedMeshes entries are 8 bytes (Component*, FName Socket) — prefer entry 1 (carried fuse mesh) else entry 0
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t i = 0; i < num; ++i) {
            if (pass == 0 && num >= 2 && i == 0) continue;
            uintptr_t c = ReadU32(data + i * 8, &ok);
            if (!ok || !IsObjValid(c)) continue;
            char cn[64] = "";
            if (ObjName(ObjClass(c), cn, sizeof cn) && strstr(cn, "MeshComponent"))
                return c;
        }
    }
    return 0;
}

void RestoreFuseMesh()
{
    if (!g_mesh.active) return;
    if (IsLiveObject(g_mesh.comp) && ActorAlive(g_mesh.actor)) {
        if (g_off.absT >= 0 && g_off.absTMask) *(volatile uint32_t*)(g_mesh.comp + g_off.absT) = (ReadU32(g_mesh.comp + g_off.absT) & ~g_off.absTMask) | (g_mesh.absT & g_off.absTMask);
        if (g_off.absR >= 0 && g_off.absRMask) *(volatile uint32_t*)(g_mesh.comp + g_off.absR) = (ReadU32(g_mesh.comp + g_off.absR) & ~g_off.absRMask) | (g_mesh.absR & g_off.absRMask);
        if (g_off.absS >= 0 && g_off.absSMask) *(volatile uint32_t*)(g_mesh.comp + g_off.absS) = (ReadU32(g_mesh.comp + g_off.absS) & ~g_off.absSMask) | (g_mesh.absS & g_off.absSMask);
        if (g_off.hiddenGame >= 0 && g_off.hiddenMask) *(volatile uint32_t*)(g_mesh.comp + g_off.hiddenGame) = (ReadU32(g_mesh.comp + g_off.hiddenGame) & ~g_off.hiddenMask) | (g_mesh.hidden & g_off.hiddenMask);
        if (g_off.translation >= 0) memcpy((void*)(g_mesh.comp + g_off.translation), g_mesh.trans, sizeof g_mesh.trans);
        if (g_off.compRot >= 0) memcpy((void*)(g_mesh.comp + g_off.compRot), g_mesh.rot, sizeof g_mesh.rot);
        if (g_off.scale >= 0 && g_mesh.scale0 > 0.01f) *(volatile float*)(g_mesh.comp + g_off.scale) = g_mesh.scale0;
        if (g_off.reattach >= 0 && g_off.reattachMask)
            *(volatile uint32_t*)(g_mesh.comp + g_off.reattach) = ReadU32(g_mesh.comp + g_off.reattach) | g_off.reattachMask;
    }
    g_mesh = {};
}

void UpdateFuseMeshInHand(uintptr_t actor, uintptr_t pawn, int heldHand, bool inserting)
{
    if (g_off.absT < 0 || g_off.absR < 0 || g_off.absS < 0 || g_off.translation < 0 || g_off.compRot < 0)
        return;
    if ((heldHand < 0 && !inserting) || !actor || !ActorAlive(actor)) {
        RestoreFuseMesh();
        return;
    }
    if (!g_mesh.active || g_mesh.actor != actor) {
        RestoreFuseMesh();
        uintptr_t comp = FindFuseMeshComponent(actor);
        if (!comp) return;
        g_mesh.actor = actor;
        g_mesh.comp = comp;
        g_mesh.absT = ReadU32(comp + g_off.absT);
        g_mesh.absR = ReadU32(comp + g_off.absR);
        g_mesh.absS = ReadU32(comp + g_off.absS);
        g_mesh.hidden = g_off.hiddenGame >= 0 ? ReadU32(comp + g_off.hiddenGame) : 0;
        ReadField(comp + g_off.translation, g_mesh.trans, sizeof g_mesh.trans);
        ReadField(comp + g_off.compRot, g_mesh.rot, sizeof g_mesh.rot);
        g_mesh.scale0 = g_off.scale >= 0 ? *(float*)(comp + g_off.scale) : 1.0f;
        if (!(g_mesh.scale0 > 0.01f && g_mesh.scale0 < 100.0f)) g_mesh.scale0 = 1.0f;
        g_mesh.active = true;
        if (g_off.hiddenGame >= 0 && g_off.hiddenMask)
            *(volatile uint32_t*)(comp + g_off.hiddenGame) = ReadU32(comp + g_off.hiddenGame) & ~g_off.hiddenMask;
        if (g_off.reattach >= 0 && g_off.reattachMask)
            *(volatile uint32_t*)(comp + g_off.reattach) = ReadU32(comp + g_off.reattach) | g_off.reattachMask;
        Log("fuse: carrying real 3D fuse mesh %08X from TnInteractFuseBox %08X", (unsigned)comp, (unsigned)actor);
    }

    uintptr_t m = g_mesh.comp;
    if (!IsObjValid(m)) { RestoreFuseMesh(); return; }
    float targetW[3] = { socketWorld.x, socketWorld.y, socketWorld.z };
    int targetRot[3] = { 0, 0, 0 };
    if (heldHand >= 0 && !inserting) {
        float pawnLoc[3] = {}, hRel[3] = {}, hAx[3][3] = {};
        if (ActorPos(pawn, pawnLoc) && CameraRawHandPose(heldHand, hRel, hAx)) {
            const float ws = CameraWorldScale();
            for (int k = 0; k < 3; ++k) targetW[k] = pawnLoc[k] + hRel[k] + hAx[0][k] * (0.06f * ws);
            Mat3 hm = FromColsM({ hAx[0][0], hAx[0][1], hAx[0][2] },
                                { hAx[1][0], hAx[1][1], hAx[1][2] },
                                { hAx[2][0], hAx[2][1], hAx[2][2] });
            MatToRotator(hm, targetRot[0], targetRot[1], targetRot[2]);
        }
    } else {
        // Snapped smoothly into the fuse socket along inward normal
        Vec3 inN = { -outsideWorld.x, -outsideWorld.y, -outsideWorld.z };
        Vec3 up = { 0.0f, 0.0f, 1.0f };
        Vec3 r = NrmV(CrossV(up, inN));
        Mat3 sm = FromColsM(inN, r, CrossV(inN, r));
        MatToRotator(sm, targetRot[0], targetRot[1], targetRot[2]);
    }
    *(volatile uint32_t*)(m + g_off.absT) = ReadU32(m + g_off.absT) | g_off.absTMask;
    *(volatile uint32_t*)(m + g_off.absR) = ReadU32(m + g_off.absR) | g_off.absRMask;
    *(volatile uint32_t*)(m + g_off.absS) = ReadU32(m + g_off.absS) | g_off.absSMask;
    if (g_off.hiddenGame >= 0 && g_off.hiddenMask)
        *(volatile uint32_t*)(m + g_off.hiddenGame) = ReadU32(m + g_off.hiddenGame) & ~g_off.hiddenMask;
    memcpy((void*)(m + g_off.translation), targetW, sizeof targetW);
    memcpy((void*)(m + g_off.compRot), targetRot, sizeof targetRot);
}

void FuseHoldEnd()
{
    if (!g_hold.actor) return;
    if (ActorAlive(g_hold.actor)) {
        if (g_off.desired >= 0) memcpy((void*)(g_hold.actor + g_off.desired), g_hold.origLoc, sizeof g_hold.origLoc);
        if (g_off.desiredRot >= 0) *(volatile int*)(g_hold.actor + g_off.desiredRot + 4) = g_hold.origYaw;
        for (int i = 0; i < g_hold.nCond; ++i)
            if (IsLiveObject(g_hold.cond[i]) && g_off.condDis >= 0 && g_off.condDisMask)
                *(volatile uint32_t*)(g_hold.cond[i] + g_off.condDis) = (ReadU32(g_hold.cond[i] + g_off.condDis) & ~g_off.condDisMask) | (g_hold.condWord[i] & g_off.condDisMask);
    }
    g_hold = {};
}

// Keep TnInteractFuseBox from auto-walking or turning the VR player when inserting the fuse by hand
void FuseHoldUpdate(uintptr_t actor, uintptr_t pawn)
{
    if (!actor || !pawn || g_off.desired < 0 || g_off.desiredRot < 0 || g_off.rot < 0) return;
    if (g_hold.actor != actor) {
        FuseHoldEnd();
        g_hold.actor = actor;
        ReadField(actor + g_off.desired, g_hold.origLoc, sizeof g_hold.origLoc);
        g_hold.origYaw = (int)ReadU32(actor + g_off.desiredRot + 4);
        if (g_off.conds >= 0 && g_off.condDis >= 0 && g_off.condDisMask) {
            uintptr_t data = ReadU32(actor + g_off.conds);
            uint32_t n = ReadU32(actor + g_off.conds + 4);
            for (uint32_t i = 0; data && i < n && i < 16 && g_hold.nCond < 8; ++i) {
                uintptr_t c = ReadU32(data + i * 4);
                if (!IsObjValid(c)) continue;
                char cn[64] = "";
                if (!ObjName(ObjClass(c), cn, sizeof cn)) continue;
                if (!strstr(cn, "Distance") && !strstr(cn, "Angle")) continue;
                uint32_t w = ReadU32(c + g_off.condDis);
                g_hold.cond[g_hold.nCond] = c;
                g_hold.condWord[g_hold.nCond] = w;
                g_hold.nCond++;
                *(volatile uint32_t*)(c + g_off.condDis) = w | g_off.condDisMask;
            }
        }
        Log("fuse: auto-walk neutralized on TnInteractFuseBox %08X (%d reach conditions relaxed)", (unsigned)actor, g_hold.nCond);
    }
    float pLoc[3] = {}, aLoc[3] = {};
    int aRot[3] = {}, pRot[3] = {};
    if (ActorPos(pawn, pLoc) && ActorPos(actor, aLoc) &&
        ReadField(actor + g_off.rot, aRot, sizeof aRot) && ReadField(pawn + g_off.rot, pRot, sizeof pRot)) {
        Mat3 aBasis = RotatorToMat(aRot[0], aRot[1], aRot[2]);
        Vec3 rel = Mul(TransposeM(aBasis), Vec3{ pLoc[0] - aLoc[0], pLoc[1] - aLoc[1], pLoc[2] - aLoc[2] });
        float d[3] = { rel.x, rel.y, rel.z };
        memcpy((void*)(actor + g_off.desired), d, sizeof d);
        *(volatile int*)(actor + g_off.desiredRot + 4) = (pRot[1] - aRot[1]) & 0xFFFF;
    }
}

void FuseScanNote(uintptr_t actor)
{
    if (!actor || !IsFuseBoxActor(actor) || !ActorAlive(actor)) return;
    int free = -1;
    for (int i = 0; i < 8; ++i) {
        if (g_fuseSites[i] == actor) return;
        if ((!g_fuseSites[i] || !ActorAlive(g_fuseSites[i])) && free < 0) free = i;
    }
    if (free >= 0) g_fuseSites[free] = actor;
}

void SetSite(uintptr_t actor, Vec3 socket = {}, Vec3 normal = {}, Vec3 sockW = {}, Vec3 normW = {})
{
    std::lock_guard<std::mutex> lock(fuseMutex);
    const DWORD now = GetTickCount();
    if (actor != fuseSite || now - siteSeen >= 250) {
        holding = -1;
        insertedAt = 0;
    }
    fuseSite = actor;
    socketAt = socket;
    outside = normal;
    socketWorld = sockW;
    outsideWorld = normW;
    siteSeen = now;
}

float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Delta(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 Point(const VRHandPose& pose) { return {pose.px, pose.py, pose.pz}; }
} // namespace

void FuseUpdate(uintptr_t pawn)
{
    InitOffsets();
    if (!pawn || !WeaponsRobotForm()) {
        SetSite(0);
        RestoreFuseMesh();
        FuseHoldEnd();
        return;
    }
    uintptr_t actor = g_off.candidate >= 0 ? ReadU32(pawn + g_off.candidate) : 0;
    if (IsFuseBoxActor(actor)) {
        FuseScanNote(actor);
    } else {
        float pp[3] = {}, q[3] = {};
        float r = 3.2f * CameraWorldScale(), bestD2 = r * r;
        uintptr_t best = 0;
        if (ActorPos(pawn, pp)) {
            for (int i = 0; i < 8; ++i) {
                uintptr_t a = g_fuseSites[i];
                if (!a) continue;
                if (!IsFuseBoxActor(a) || !ActorAlive(a) || !ActorPos(a, q)) { g_fuseSites[i] = 0; continue; }
                float dx = q[0] - pp[0], dy = q[1] - pp[1], dz = q[2] - pp[2];
                float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < bestD2) { bestD2 = d2; best = a; }
            }
        }
        g_scannedSite = best;
        actor = best;
    }
    if (!IsFuseBoxActor(actor) || g_off.rot < 0 || g_off.hotspot < 0 || g_off.desired < 0) {
        SetSite(0);
        RestoreFuseMesh();
        FuseHoldEnd();
        return;
    }

    float origin[3];
    int rotation[3];
    Vec3 offset, stand;
    if (!ActorPos(actor, origin) || !ReadField(actor + g_off.rot, rotation, sizeof rotation) ||
        !ReadField(actor + g_off.hotspot, &offset, sizeof offset)) {
        SetSite(0);
        return;
    }
    if (g_hold.actor == actor) {
        stand = { g_hold.origLoc[0], g_hold.origLoc[1], g_hold.origLoc[2] };
    } else if (!ReadField(actor + g_off.desired, &stand, sizeof stand)) {
        SetSite(0);
        return;
    }
    const Mat3 basis = RotatorToMat(rotation[0], rotation[1], rotation[2]);
    const Vec3 center = Mul(basis, offset);
    Vec3 normal = Mul(basis, Vec3{stand.x - offset.x, stand.y - offset.y, 0.0f});
    const float length = hypotf(normal.x, normal.y);
    if (length > 1.0f) normal = {normal.x / length, normal.y / length, 0.0f};
    else normal = basis.col(0);

    float socket[3], front[3];
    const float w[3] = {origin[0] + center.x, origin[1] + center.y, origin[2] + center.z};
    const float f[3] = {w[0] + normal.x, w[1] + normal.y, w[2] + normal.z};
    if (!CameraWorldToVR(w, socket) || !CameraWorldToVR(f, front)) {
        SetSite(0);
        return;
    }
    Vec3 nLocal = {front[0] - socket[0], front[1] - socket[1], front[2] - socket[2]};
    const float localLength = sqrtf(Dot(nLocal, nLocal));
    if (!(localLength > 1e-6f)) {
        SetSite(0);
        return;
    }
    SetSite(actor, {socket[0], socket[1], socket[2]},
            {nLocal.x / localLength, nLocal.y / localLength, nLocal.z / localLength},
            {w[0], w[1], w[2]}, normal);

    int heldNow = -1;
    bool insertingNow = false;
    {
        std::lock_guard<std::mutex> lock(fuseMutex);
        heldNow = holding;
        insertingNow = insertedAt && GetTickCount() - insertedAt < 1300;
    }
    if (heldNow >= 0 || insertingNow) {
        FuseHoldUpdate(actor, pawn);
        UpdateFuseMeshInHand(actor, pawn, heldNow, insertingNow);
    } else {
        RestoreFuseMesh();
        if (g_hold.actor) FuseHoldEnd();
    }
}

bool FuseNearby()
{
    std::lock_guard<std::mutex> lock(fuseMutex);
    return fuseSite && GetTickCount() - siteSeen < 250;
}

bool FuseHolding()
{
    std::lock_guard<std::mutex> lock(fuseMutex);
    return holding >= 0;
}

bool FuseVisual(int& heldHand, float socket[3])
{
    std::lock_guard<std::mutex> lock(fuseMutex);
    const DWORD now = GetTickCount();
    if (!fuseSite || now - siteSeen >= 250 || (insertedAt && now - insertedAt < 1200)) return false;
    heldHand = holding;
    socket[0] = socketAt.x + outside.x * 0.035f;
    socket[1] = socketAt.y + outside.y * 0.035f;
    socket[2] = socketAt.z + outside.z * 0.035f;
    return true;
}

bool FuseInput(bool eligible, const bool fresh[2], const bool down[2], const VRHandPose& head,
               const VRHandPose hands[2], bool& use, int& feedbackHand)
{
    std::lock_guard<std::mutex> lock(fuseMutex);
    const DWORD now = GetTickCount();
    use = false;
    feedbackHand = -1;
    if (!eligible || !head.valid || !fuseSite || now - siteSeen >= 250) {
        holding = -1;
        insertedAt = 0;
        return false;
    }
    if (insertedAt && now - insertedAt < 1200) {
        use = true;
        return true;
    }
    const bool carryingNativeFuse = WeaponsHoldingFuse();
    if (holding >= 0 && (!down[holding] || !hands[holding].valid)) holding = -1;
    if (holding < 0 && carryingNativeFuse) {
        // Direct proximity insertion when natively holding TnWeaponFuse (no Grip squeeze or hip-pull required!)
        for (int hand = 1; hand >= 0; --hand) {
            if (!hands[hand].valid) continue;
            const Vec3 pos = Point(hands[hand]);
            const Vec3 fromSocket = Delta(pos, socketAt);
            const float dist2 = Dot(fromSocket, fromSocket);
            const float depth = Dot(fromSocket, outside);
            const float offAxis2 = fmaxf(dist2 - depth * depth, 0.0f);
            if (depth > 0.10f && depth < 0.45f && offAxis2 < 0.25f * 0.25f && now - lastBuzzAt >= 75) {
                lastBuzzAt = now;
                float prox = 1.0f - (depth - 0.10f) / 0.35f;
                VRBuzz(hand, 0.14f + prox * 0.32f, 0.025f);
            }
            if ((depth >= -0.24f && depth <= 0.24f && offAxis2 <= 0.30f * 0.30f) || dist2 <= 0.28f * 0.28f) {
                feedbackHand = hand;
                VRBuzz(hand, 0.85f, 0.09f);
                holding = -1;
                insertedAt = now;
                use = true;
                Log("fuse: physically inserted held TnWeaponFuse with %s hand (prox), triggering native Use",
                    hand ? "right" : "left");
                return true;
            }
        }
    }
    if (holding < 0) {
        for (int hand = 0; hand < 2; ++hand) {
            if (!fresh[hand] || !hands[hand].valid) continue;
            const Vec3 pos = Point(hands[hand]);
            const Vec3 fromHead = Delta(pos, Point(head));
            const Vec3 fromSocket = Delta(pos, socketAt);
            const float sockDist2 = Dot(fromSocket, fromSocket);
            const bool atHip = (fromHead.y >= -0.92f && fromHead.y <= -0.32f && hypotf(fromHead.x, fromHead.z) <= 0.42f);
            const bool nearBox = (Dot(fromSocket, outside) >= 0.05f && sockDist2 <= 0.65f * 0.65f);
            if (!atHip && !nearBox) continue;
            if (sockDist2 > 2.2f * 2.2f) continue;
            holding = hand;
            pickedAt = pos;
            feedbackHand = hand;
            Log("fuse: grabbed 3D fuse with %s hand (%s)", hand ? "right" : "left", atHip ? "hip" : "near box");
            return true;
        }
        return false;
    }

    const Vec3 pos = Point(hands[holding]);
    const Vec3 fromSocket = Delta(pos, socketAt);
    const float depth = Dot(fromSocket, outside);
    const float offAxis2 = fmaxf(Dot(fromSocket, fromSocket) - depth * depth, 0.0f);
    // Progressive alignment haptics as the 3D fuse approaches and slides into the socket bore
    if (depth > 0.08f && depth < 0.42f && offAxis2 < 0.22f * 0.22f && now - lastBuzzAt >= 75) {
        lastBuzzAt = now;
        float prox = 1.0f - (depth - 0.08f) / 0.34f;
        VRBuzz(holding, 0.14f + prox * 0.35f, 0.025f);
    }
    if (depth >= -0.22f && depth <= 0.20f && offAxis2 <= 0.28f * 0.28f &&
        Dot(Delta(pickedAt, pos), outside) >= 0.14f) {
        feedbackHand = holding;
        VRBuzz(holding, 0.85f, 0.09f);
        holding = -1;
        insertedAt = now;
        use = true;
        Log("fuse: physically inserted 3D fuse into socket (no auto-walk), triggering native Use");
    }
    return true;
}

void FuseNoteActor(uintptr_t actor) { FuseScanNote(actor); }
