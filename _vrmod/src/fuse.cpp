// Stage 6.1: Physical 3D Fuse / Transformer insertion (TnInteractFuseBox).
// Carries the real in-game 3D fuse mesh component (AttachedMeshes / BaseMesh child) directly in the player's
// VR hand with AbsoluteTranslation/Rotation/Scale (zero fake 2D bomb sprite!), neutralizes TnInteractBase
// auto-walk/adjust actions (DesiredLocationOffset + reach UseConditions), and delivers progressive alignment
// haptics as the player physically slides the fuse into the socket.
#include "common.h"
#include "vrmath.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace {
std::mutex fuseMutex;
uintptr_t fuseSite;
std::atomic<bool> g_hasFuseSite{ false };
Vec3 socketAt, outside;         // VR local space (m)
Vec3 socketWorld, outsideWorld; // World space (uu)
DWORD siteSeen;
std::atomic<int> holding{ -1 };
Vec3 pickedAt;
DWORD insertedAt;
bool insertedNativeFuse;
DWORD lastBuzzAt;
uintptr_t loggedNativePinActor;
std::atomic<bool> g_insertAccepted{ false };
uintptr_t g_postInsertActor = 0;
DWORD g_postInsertAt = 0;
uintptr_t g_twistSkippedActor = 0;
uintptr_t g_twistFinishedActor = 0;
char g_twistSkippedSeq[64] = "";

struct FuseNativePin {
    uintptr_t actor;
    uintptr_t comp;
    uint32_t absT;
    float trans[3];
    bool active;
} g_nativePin;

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
    int candidate, rot, hotspot, desired, desiredRot, baseMesh, attached, comps, users, conds;
    int disabled, condDis, hiddenGame, absT, absR, absS, translation, compRot, scale, l2w, bounds, reattach, attachedFlag;
    int skelMesh, spaceBases, sockets, sockName, sockBone, sockLoc, sockRot;
    uint32_t disabledMask, condDisMask, hiddenMask, absTMask, absRMask, absSMask, reattachMask, attachedMask;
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
    g_off.baseMesh = PropOffset("TransGame.TnInteractBase.BaseMesh");
    g_off.attached = PropOffset("TransGame.TnInteractBase.AttachedMeshes");
    g_off.comps = PropOffset("Engine.Actor.Components");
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
    g_off.bounds = PropOffset("Engine.PrimitiveComponent.Bounds");
    g_off.reattach = PropOffset("Engine.ActorComponent.bNeedsReattach", &g_off.reattachMask);
    g_off.attachedFlag = PropOffset("Engine.ActorComponent.bAttached", &g_off.attachedMask);
    g_off.skelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    g_off.spaceBases = PropOffset("Engine.SkeletalMeshComponent.SpaceBases");
    g_off.sockets = PropOffset("Engine.SkeletalMesh.Sockets");
    g_off.sockName = PropOffset("Engine.SkeletalMeshSocket.SocketName");
    g_off.sockBone = PropOffset("Engine.SkeletalMeshSocket.BoneName");
    g_off.sockLoc = PropOffset("Engine.SkeletalMeshSocket.RelativeLocation");
    g_off.sockRot = PropOffset("Engine.SkeletalMeshSocket.RelativeRotation");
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

// Fast UClass-pointer + FName-verified class-id cache: O(1) speed and 100% immune to BOTH classId reuse AND
// UClass pool-address reuse across sublevel streaming/GC (e.g. TnInteractFuseBox unloaded -> TnInteractStore at same ptr!).
static uintptr_t g_fuseCls[0x2000];
static uint32_t  g_fuseClsName04[0x2000];
static int8_t    g_fuseCid[0x2000];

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
    bool okNm = false;
    uint32_t cName04 = ReadU32(c + 0x04, &okNm);
    if (!okNm) return false;
    if (g_fuseCls[cid] != c || g_fuseClsName04[cid] != cName04) {
        char cls[64] = "";
        g_fuseCls[cid] = c;
        g_fuseClsName04[cid] = cName04;
        bool match = false;
        if (ObjName(c, cls, sizeof cls) && cls[0]) {
            const bool denied = StrContainsCI(cls, "Store") || StrContainsCI(cls, "Lever") ||
                                StrContainsCI(cls, "Detpack") || StrContainsCI(cls, "Door") ||
                                StrContainsCI(cls, "Button") || StrContainsCI(cls, "Switch") ||
                                StrContainsCI(cls, "Console") || StrContainsCI(cls, "Terminal") ||
                                StrContainsCI(cls, "Turret") || StrContainsCI(cls, "Pickup");
            if (!denied && (strcmp(cls, "TnInteractFuseBox") == 0 || strstr(cls, "FuseBox") != nullptr))
                match = true;
        }
        g_fuseCid[cid] = match ? 1 : 0;
    }
    return g_fuseCid[cid] > 0;
}

struct VerifiedFuseEntry { uintptr_t ptr; uint32_t name04; uint32_t idx18; int8_t ok; };
static VerifiedFuseEntry g_verifiedFuse[32] = {};
static int g_verifiedFuseNext = 0;

// Structural verification on InteractActions: NEVER match stores (TnInteractActionSetStoreStatus / PlayGFxMovie),
// levers, doors, terminals, or any interact lacking a real Fuse animation (FuseActivate / FuseStandby).
bool IsVerifiedFuseBoxInteract(uintptr_t actor)
{
    if (!actor || !IsFuseBoxClassFast(actor) || !ActorAlive(actor)) return false;
    const uint32_t n04 = ReadU32(actor + 0x04);
    const uint32_t idx18 = ReadU32(actor + 0x18) & 0x3FFFFu;
    for (int i = 0; i < 32; ++i) {
        if (g_verifiedFuse[i].ptr == actor && g_verifiedFuse[i].name04 == n04 && g_verifiedFuse[i].idx18 == idx18)
            return g_verifiedFuse[i].ok > 0;
    }

    static bool init = false;
    static int offInterActs = -2, offSeqActs = -2, offAnimName = -2, offUserAnimName = -2;
    if (!init) {
        init = true;
        offInterActs    = PropOffset("TransGame.TnInteractBase.InteractActions");
        offSeqActs      = PropOffset("TransGame.TnInteractActionSequence.Actions");
        offAnimName     = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.AnimName");
        offUserAnimName = PropOffset("TransGame.TnInteractActionPlayAnimationOnUser.animation");
    }
    if (offInterActs < 0) return false;

    auto readArrItem = [](uintptr_t owner, int off, int idx, int lim) -> uintptr_t {
        if (!owner || off < 0 || idx < 0) return 0;
        uintptr_t data = ReadU32(owner + off);
        uint32_t num = ReadU32(owner + off + 4);
        if (data < 0x10000 || (uint32_t)idx >= num || (uint32_t)idx >= (uint32_t)lim) return 0;
        return ReadU32(data + (uint32_t)idx * 4u);
    };

    uintptr_t visited[64] = {};
    int visitedN = 0;
    bool hasForbidden = false;
    bool hasFuseAnim = false;

    auto walk = [&](auto&& self, uintptr_t obj, int depth) -> void {
        if (hasForbidden || !obj || !IsObjValid(obj) || depth > 4 || visitedN >= 64) return;
        for (int i = 0; i < visitedN; ++i) if (visited[i] == obj) return;
        visited[visitedN++] = obj;
        char cname[96] = {};
        uintptr_t cls = ObjClass(obj);
        if (!cls || !ObjName(cls, cname, sizeof cname)) return;
        if (StrContainsCI(cname, "Store") || StrContainsCI(cname, "GFxMovie") ||
            StrContainsCI(cname, "Currency") || StrContainsCI(cname, "TogglePause") ||
            StrContainsCI(cname, "AnimatedCamera") || StrContainsCI(cname, "Lever") ||
            StrContainsCI(cname, "Detpack") || StrContainsCI(cname, "Door")) {
            hasForbidden = true;
            return;
        }
        if (!strcmp(cname, "TnInteractActionPlayAnimationOnInteract") && offAnimName >= 0) {
            char aname[64] = "";
            if (FNameStr(ReadU32(obj + offAnimName), aname, sizeof aname) && StrContainsCI(aname, "Fuse"))
                hasFuseAnim = true;
        } else if (!strcmp(cname, "TnInteractActionPlayAnimationOnUser") && offUserAnimName >= 0) {
            char uan[64] = "";
            if (FNameStr(ReadU32(obj + offUserAnimName), uan, sizeof uan) && StrContainsCI(uan, "Fuse"))
                hasFuseAnim = true;
        } else if (!strcmp(cname, "TnInteractActionSequence") && offSeqActs >= 0) {
            for (int j = 0; j < 24 && !hasForbidden; ++j) {
                uintptr_t sub = readArrItem(obj, offSeqActs, j, 32);
                if (!sub) break;
                self(self, sub, depth + 1);
            }
        }
    };

    for (int i = 0; i < 16 && !hasForbidden; ++i) {
        uintptr_t act = readArrItem(actor, offInterActs, i, 32);
        if (!act) break;
        walk(walk, act, 0);
    }

    const bool ok = !hasForbidden && hasFuseAnim;
    g_verifiedFuse[g_verifiedFuseNext] = { actor, n04, idx18, ok ? (int8_t)1 : (int8_t)0 };
    g_verifiedFuseNext = (g_verifiedFuseNext + 1) & 31;
    if (!ok) {
        char clsNm[64] = "?";
        ObjName(ObjClass(actor), clsNm, sizeof clsNm);
        Log("fuse: rejected non-fuse interact %08X (cls='%s' forbidden=%d hasFuseAnim=%d)",
            (unsigned)actor, clsNm, hasForbidden ? 1 : 0, hasFuseAnim ? 1 : 0);
    }
    return ok;
}

bool IsFuseBoxActor(uintptr_t actor)
{
    if (!IsFuseBoxClassFast(actor) || !ActorAlive(actor)) return false;
    if (g_off.disabled >= 0 && g_off.disabledMask && (ReadU32(actor + g_off.disabled) & g_off.disabledMask))
        return false;
    return IsVerifiedFuseBoxInteract(actor);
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

bool ComputeCompWorldPoint(uintptr_t comp, float outPos[3], float outBnd[3], bool* outHidden = nullptr)
{
    if (outHidden) *outHidden = false;
    if (!comp || !IsObjValid(comp)) return false;
    if (outHidden && g_off.hiddenGame >= 0 && g_off.hiddenMask)
        *outHidden = (ReadU32(comp + g_off.hiddenGame) & g_off.hiddenMask) != 0;
    bool ok = false;
    if (g_off.l2w >= 0) {
        float l2w[16] = {};
        if (ReadField(comp + g_off.l2w, l2w, sizeof l2w) &&
            isfinite(l2w[12]) && isfinite(l2w[13]) && isfinite(l2w[14])) {
            outPos[0] = l2w[12]; outPos[1] = l2w[13]; outPos[2] = l2w[14];
            ok = true;
        }
    }
    if (g_off.bounds >= 0) {
        float bnd[3] = {};
        if (ReadField(comp + g_off.bounds, bnd, sizeof bnd) &&
            isfinite(bnd[0]) && isfinite(bnd[1]) && isfinite(bnd[2])) {
            outBnd[0] = bnd[0]; outBnd[1] = bnd[1]; outBnd[2] = bnd[2];
        } else {
            memcpy(outBnd, outPos, 12);
        }
    } else {
        memcpy(outBnd, outPos, 12);
    }
    return ok;
}

bool EvalSkelSocketWorld(uintptr_t comp, uintptr_t sock, float outPos[3], float outFwd[3] = nullptr)
{
    if (!comp || !sock || !IsObjValid(comp) || !IsObjValid(sock) ||
        g_off.skelMesh < 0 || g_off.spaceBases < 0 || g_off.l2w < 0 || g_off.sockBone < 0 || g_off.sockLoc < 0)
        return false;
    uintptr_t skel = ReadU32(comp + g_off.skelMesh);
    if (!skel || !IsObjValid(skel)) return false;
    uint32_t bFn = ReadU32(sock + g_off.sockBone);
    char bName[64] = "";
    if (!FNameStr(bFn, bName, sizeof bName)) return false;
    if (!EngineIsKnownTfocExe()) return false;
    uintptr_t exe = (uintptr_t)GetModuleHandleW(nullptr);
    int idx = (int)ReadU32(skel + 0x68);
    uintptr_t table = exe ? ReadU32(exe + 0x1601A60u) : 0;
    uint32_t tableNum = exe ? ReadU32(exe + 0x1601A64u) : 0;
    if (idx < 0 || (uint32_t)idx >= tableNum || table < 0x10000) return false;
    uintptr_t bones = ReadU32(table + (uint32_t)idx * 0x20u + 8u);
    uint32_t refN = ReadU32(table + (uint32_t)idx * 0x20u + 12u);
    if (bones < 0x10000 || refN == 0 || refN > 512) return false;
    int boneIdx = -1;
    for (uint32_t bi = 0; bi < refN; ++bi) {
        char bn[64] = "";
        if (FNameStr(ReadU32(bones + bi * 0x30u + 0x20u), bn, sizeof bn) && !_stricmp(bn, bName)) {
            boneIdx = (int)bi;
            break;
        }
    }
    if (boneIdx < 0) return false;
    uintptr_t sbData = ReadU32(comp + g_off.spaceBases);
    uint32_t sbNum = ReadU32(comp + g_off.spaceBases + 4);
    if (sbData < 0x10000 || (uint32_t)boneIdx >= sbNum) return false;
    float bone[8] = {}, rl[3] = {}, l2w[16] = {};
    int rr[3] = {};
    if (!ReadField(sbData + (uint32_t)boneIdx * 32u, bone, sizeof bone) ||
        !ReadField(sock + g_off.sockLoc, rl, sizeof rl) ||
        !ReadField(comp + g_off.l2w, l2w, sizeof l2w))
        return false;
    Mat3 bRot = QuatToMat(bone[0], bone[1], bone[2], bone[3]);
    float bScale = (bone[7] > 0.05f && bone[7] < 10.0f) ? bone[7] : 1.0f;
    Vec3 compP = {
        bone[4] + (bRot.m[0][0] * rl[0] + bRot.m[0][1] * rl[1] + bRot.m[0][2] * rl[2]) * bScale,
        bone[5] + (bRot.m[1][0] * rl[0] + bRot.m[1][1] * rl[1] + bRot.m[1][2] * rl[2]) * bScale,
        bone[6] + (bRot.m[2][0] * rl[0] + bRot.m[2][1] * rl[1] + bRot.m[2][2] * rl[2]) * bScale
    };
    outPos[0] = l2w[12] + l2w[0] * compP.x + l2w[4] * compP.y + l2w[8] * compP.z;
    outPos[1] = l2w[13] + l2w[1] * compP.x + l2w[5] * compP.y + l2w[9] * compP.z;
    outPos[2] = l2w[14] + l2w[2] * compP.x + l2w[6] * compP.y + l2w[10] * compP.z;
    if (outFwd && g_off.sockRot >= 0 && ReadField(sock + g_off.sockRot, rr, sizeof rr)) {
        Mat3 sRot = RotatorToMat(rr[0], rr[1], rr[2]);
        Vec3 sfC = {
            bRot.m[0][0] * sRot.m[0][0] + bRot.m[0][1] * sRot.m[1][0] + bRot.m[0][2] * sRot.m[2][0],
            bRot.m[1][0] * sRot.m[0][0] + bRot.m[1][1] * sRot.m[1][0] + bRot.m[1][2] * sRot.m[2][0],
            bRot.m[2][0] * sRot.m[0][0] + bRot.m[2][1] * sRot.m[1][0] + bRot.m[2][2] * sRot.m[2][0]
        };
        Vec3 fw = {
            l2w[0] * sfC.x + l2w[4] * sfC.y + l2w[8] * sfC.z,
            l2w[1] * sfC.x + l2w[5] * sfC.y + l2w[9] * sfC.z,
            l2w[2] * sfC.x + l2w[6] * sfC.y + l2w[10] * sfC.z
        };
        float fl = sqrtf(fw.x * fw.x + fw.y * fw.y + fw.z * fw.z);
        if (fl > 1e-4f) { outFwd[0] = fw.x / fl; outFwd[1] = fw.y / fl; outFwd[2] = fw.z / fl; }
    }
    return isfinite(outPos[0]) && isfinite(outPos[1]) && isfinite(outPos[2]);
}

bool DumpCompBonesAndFindFrontSlot(uintptr_t comp, const float origin[3], const Mat3& basis, Vec3& outFrontSlot, bool logNow)
{
    if (!comp || g_off.skelMesh < 0 || g_off.spaceBases < 0 || g_off.l2w < 0) return false;
    uintptr_t skel = ReadU32(comp + g_off.skelMesh);
    if (!EngineIsKnownTfocExe()) return false;
    uintptr_t exe = (uintptr_t)GetModuleHandleW(nullptr);
    if (!skel || !exe) return false;
    int idx = (int)ReadU32(skel + 0x68);
    uintptr_t table = ReadU32(exe + 0x1601A60u);
    uint32_t tableNum = ReadU32(exe + 0x1601A64u);
    if (idx < 0 || (uint32_t)idx >= tableNum || table < 0x10000) return false;
    uintptr_t bones = ReadU32(table + (uint32_t)idx * 0x20u + 8u);
    uint32_t refN = ReadU32(table + (uint32_t)idx * 0x20u + 12u);
    uintptr_t sbData = ReadU32(comp + g_off.spaceBases);
    uint32_t sbNum = ReadU32(comp + g_off.spaceBases + 4);
    float l2w[16] = {};
    if (bones < 0x10000 || sbData < 0x10000 || !ReadField(comp + g_off.l2w, l2w, sizeof l2w)) return false;

    const Vec3 fwd = basis.col(0);   // Actor +X outward face
    uint32_t n = std::min<uint32_t>(refN, std::min<uint32_t>(sbNum, 48u));
    struct FrontCand { Vec3 pos; float proj; };
    std::vector<FrontCand> frontBones;
    float maxProj = -1e9f;

    for (uint32_t bi = 0; bi < n; ++bi) {
        char bn[64] = "";
        FNameStr(ReadU32(bones + bi * 0x30u + 0x20u), bn, sizeof bn);
        float bone[8] = {};
        if (!ReadField(sbData + bi * 32u, bone, sizeof bone)) continue;
        float wx = l2w[12] + l2w[0] * bone[4] + l2w[4] * bone[5] + l2w[8] * bone[6];
        float wy = l2w[13] + l2w[1] * bone[4] + l2w[5] * bone[5] + l2w[9] * bone[6];
        float wz = l2w[14] + l2w[2] * bone[4] + l2w[6] * bone[5] + l2w[10] * bone[6];
        if (logNow) Log("fuse:     Bone[%u] '%s' world=(%.1f %.1f %.1f)", bi, bn, wx, wy, wz);
        // Look for front faceplate bones up to 340 uu above origin.z
        if (bi >= 2 && wz >= origin[2] + 60.0f && wz <= origin[2] + 340.0f) {
            float dx = wx - origin[0], dy = wy - origin[1];
            float proj = dx * fwd.x + dy * fwd.y;
            float side = fabsf(-dx * fwd.y + dy * fwd.x);
            if (proj > 40.0f && side < 65.0f) {
                frontBones.push_back({ { wx, wy, wz }, proj });
                if (proj > maxProj) maxProj = proj;
            }
        }
    }
    // Target upper front glowing twin socket (XY from front faceplate L/R_Robo01_XT, raised Z from C_Robo04_XT / L/R_Robo06_XT)
    {
        bool haveL01 = false, haveR01 = false, haveC04 = false, haveL06 = false, haveR06 = false;
        Vec3 pL01 = {}, pR01 = {}, pC04 = {}, pL06 = {}, pR06 = {};
        for (uint32_t bi = 0; bi < n; ++bi) {
            char bn[64] = "";
            FNameStr(ReadU32(bones + bi * 0x30u + 0x20u), bn, sizeof bn);
            float bone[8] = {};
            if (!ReadField(sbData + bi * 32u, bone, sizeof bone)) continue;
            Vec3 wp = {
                l2w[12] + l2w[0] * bone[4] + l2w[4] * bone[5] + l2w[8] * bone[6],
                l2w[13] + l2w[1] * bone[4] + l2w[5] * bone[5] + l2w[9] * bone[6],
                l2w[14] + l2w[2] * bone[4] + l2w[6] * bone[5] + l2w[10] * bone[6]
            };
            if (_stricmp(bn, "L_Robo01_XT") == 0) { pL01 = wp; haveL01 = true; }
            else if (_stricmp(bn, "R_Robo01_XT") == 0) { pR01 = wp; haveR01 = true; }
            else if (_stricmp(bn, "C_Robo04_XT") == 0) { pC04 = wp; haveC04 = true; }
            else if (_stricmp(bn, "L_Robo06_XT") == 0) { pL06 = wp; haveL06 = true; }
            else if (_stricmp(bn, "R_Robo06_XT") == 0) { pR06 = wp; haveR06 = true; }
        }
        if (haveL01 && haveR01) {
            float sx = 0.5f * (pL01.x + pR01.x);
            float sy = 0.5f * (pL01.y + pR01.y);
            float sz = (haveC04 && haveL06 && haveR06) ? 0.5f * (pC04.z + 0.5f * (pL06.z + pR06.z))
                     : haveC04 ? (pC04.z + 22.0f)
                     : (0.5f * (pL01.z + pR01.z) + 82.0f);
            outFrontSlot = { sx, sy, sz };
            if (logNow) Log("fuse: picked raised front socket (%.1f %.1f %.1f)", outFrontSlot.x, outFrontSlot.y, outFrontSlot.z);
            return true;
        }
        if (haveC04) {
            outFrontSlot = { pC04.x, pC04.y, pC04.z + 22.0f };
            if (logNow) Log("fuse: picked C_Robo04_XT raised outlet (%.1f %.1f %.1f)", outFrontSlot.x, outFrontSlot.y, outFrontSlot.z);
            return true;
        }
    }
    if (frontBones.empty()) return false;
    Vec3 sum = {};
    int cnt = 0;
    for (const auto& fc : frontBones) {
        if (fc.proj >= maxProj - 30.0f) {
            sum.x += fc.pos.x; sum.y += fc.pos.y; sum.z += fc.pos.z;
            cnt++;
        }
    }
    if (cnt <= 0) return false;
    outFrontSlot = { sum.x / cnt, sum.y / cnt, sum.z / cnt };
    return true;
}

static uintptr_t g_dumpedBox = 0;

bool ResolveRealFuseSlotWorld(uintptr_t actor, const float origin[3], const Mat3& basis, const Vec3& hotspotWorld, Vec3& outSlotWorld)
{
    const bool logNow = (actor && actor != g_dumpedBox);
    if (logNow) {
        g_dumpedBox = actor;
        int ar[3] = {};
        float hs[3] = {}, ds[3] = {};
        ReadField(actor + g_off.rot, ar, 12);
        ReadField(actor + g_off.hotspot, hs, 12);
        ReadField(actor + g_off.desired, ds, 12);
        char clsNm[64] = "TnInteractFuseBox";
        ObjName(ObjClass(actor), clsNm, sizeof clsNm);
        Log("fuse: inspect %s %08X origin=(%.1f %.1f %.1f) rotY=%.1f hotspotOff=(%.1f %.1f %.1f) desiredOff=(%.1f %.1f %.1f) hotspotW=(%.1f %.1f %.1f)",
            clsNm, (unsigned)actor, origin[0], origin[1], origin[2], (float)(short)(uint16_t)ar[1] * 360.0f / 65536.0f,
            hs[0], hs[1], hs[2], ds[0], ds[1], ds[2], hotspotWorld.x, hotspotWorld.y, hotspotWorld.z);
    }

    uintptr_t attachedPrefNames[8] = {};
    char attachedSockStr[8][64] = {};
    int attachedSockN = 0;
    Vec3 attachedSlotCand = {};
    bool haveAttachedCand = false;

    if (g_off.attached >= 0) {
        bool ok = false;
        uintptr_t data = ReadU32(actor + g_off.attached, &ok);
        uint32_t num = ReadU32(actor + g_off.attached + 4);
        if (ok && data && num > 0 && num <= 16) {
            for (uint32_t i = 0; i < num; ++i) {
                uintptr_t c = ReadU32(data + i * 8);
                uint32_t sFn = ReadU32(data + i * 8 + 4);
                char sn[64] = "", cn[64] = "";
                if (sFn) FNameStr(sFn, sn, sizeof sn);
                if (c && IsObjValid(c)) ObjName(ObjClass(c), cn, sizeof cn);
                float lp[3] = {}, bp[3] = {};
                bool hid = false;
                bool okP = ComputeCompWorldPoint(c, lp, bp, &hid);
                if (logNow) {
                    Log("fuse:   AttachedMeshes[%u] comp=%08X (%s) sock='%s' hid=%d l2w=(%.1f %.1f %.1f) bnd=(%.1f %.1f %.1f)",
                        i, (unsigned)c, cn[0] ? cn : "?", sn[0] ? sn : "-", hid ? 1 : 0,
                        lp[0], lp[1], lp[2], bp[0], bp[1], bp[2]);
                }
                if (sn[0] && _stricmp(sn, "None") != 0 && attachedSockN < 8) {
                    attachedPrefNames[attachedSockN] = sFn;
                    strcpy_s(attachedSockStr[attachedSockN], sn);
                    attachedSockN++;
                }
                // Skip component currently overridden in hand by g_mesh
                if (okP && !(g_mesh.active && g_mesh.comp == c)) {
                    // Bounds origin of non-first mesh (or socketed mesh) inside the box sits at the physical fuse!
                    if (i >= 1 || strstr(sn, "Fuse") || strstr(sn, "Slot")) {
                        attachedSlotCand = { bp[0], bp[1], bp[2] };
                        haveAttachedCand = true;
                    }
                }
            }
        }
    }

    uintptr_t candComps[20] = {};
    int nComps = 0;
    auto pushComp = [&](uintptr_t c) {
        if (!c || !IsObjValid(c) || nComps >= 20) return;
        for (int k = 0; k < nComps; ++k) if (candComps[k] == c) return;
        candComps[nComps++] = c;
    };
    if (g_off.baseMesh >= 0) pushComp(ReadU32(actor + g_off.baseMesh));
    if (g_off.comps >= 0) {
        uintptr_t cd = ReadU32(actor + g_off.comps);
        uint32_t cn = ReadU32(actor + g_off.comps + 4);
        for (uint32_t i = 0; cd >= 0x10000 && i < cn && i < 24; ++i) pushComp(ReadU32(cd + i * 4));
    }

    Vec3 sockCand = {}, frontBoneCand = {};
    int sockBestScore = -1;
    bool haveFrontBoneCand = false;
    for (int ci = 0; ci < nComps; ++ci) {
        uintptr_t c = candComps[ci];
        char cn[64] = "";
        ObjName(ObjClass(c), cn, sizeof cn);
        float lp[3] = {}, bp[3] = {};
        bool hid = false;
        bool okP = ComputeCompWorldPoint(c, lp, bp, &hid);
        if (logNow && (strstr(cn, "Mesh") || strstr(cn, "Box") || strstr(cn, "Cylinder"))) {
            Log("fuse:   Comp[%d] %08X (%s) hid=%d l2w=(%.1f %.1f %.1f) bnd=(%.1f %.1f %.1f)",
                ci, (unsigned)c, cn, hid ? 1 : 0, lp[0], lp[1], lp[2], bp[0], bp[1], bp[2]);
        }
        if (g_off.skelMesh >= 0 && g_off.sockets >= 0 && g_off.sockName >= 0 && strstr(cn, "SkeletalMeshComponent")) {
            uintptr_t sk = ReadU32(c + g_off.skelMesh);
            if (sk && IsObjValid(sk)) {
                uintptr_t sd = ReadU32(sk + g_off.sockets);
                uint32_t sn = ReadU32(sk + g_off.sockets + 4);
                for (uint32_t si = 0; sd >= 0x10000 && si < sn && si < 48; ++si) {
                    uintptr_t sock = ReadU32(sd + si * 4);
                    if (!sock || !IsObjValid(sock)) continue;
                    char sNm[64] = "", bNm[64] = "";
                    FNameStr(ReadU32(sock + g_off.sockName), sNm, sizeof sNm);
                    FNameStr(ReadU32(sock + g_off.sockBone), bNm, sizeof bNm);
                    float sp[3] = {}, sf[3] = {};
                    bool okS = EvalSkelSocketWorld(c, sock, sp, sf);
                    if (logNow) {
                        Log("fuse:     Socket '%s' (bone '%s') world=(%.1f %.1f %.1f) fwd=(%.2f %.2f %.2f) ok=%d",
                            sNm, bNm, sp[0], sp[1], sp[2], sf[0], sf[1], sf[2], okS ? 1 : 0);
                    }
                    if (!okS) continue;
                    int score = 0;
                    if (!StrContainsCI(sNm, "Placement")) {
                        for (int ak = 0; ak < attachedSockN; ++ak) {
                            if (!_stricmp(sNm, attachedSockStr[ak])) score = 100;
                        }
                    }
                    if (score == 0 && !StrContainsCI(sNm, "Placement") &&
                        (StrContainsCI(sNm, "fuse") || StrContainsCI(sNm, "slot") ||
                         StrContainsCI(sNm, "insert") || StrContainsCI(sNm, "plug") ||
                         StrContainsCI(sNm, "attach"))) {
                        score = 80;
                    }
                    // Reject far actor-stand sockets (e.g. PlacementSocket ~375 uu in front of the console)
                    float sdx = sp[0] - origin[0], sdy = sp[1] - origin[1];
                    if (sdx * sdx + sdy * sdy > 220.0f * 220.0f) score = 0;
                    if (score > sockBestScore) {
                        sockBestScore = score;
                        sockCand = { sp[0], sp[1], sp[2] };
                    }
                }
            }
            Vec3 fCand = {};
            if (DumpCompBonesAndFindFrontSlot(c, origin, basis, fCand, logNow) && !haveFrontBoneCand) {
                frontBoneCand = fCand;
                haveFrontBoneCand = true;
            }
        }
    }

    auto nearOrigin = [&](Vec3 p) -> bool {
        float dx = p.x - origin[0], dy = p.y - origin[1], dz = p.z - origin[2];
        return (dx * dx + dy * dy + dz * dz) < 380.0f * 380.0f;
    };
    if (sockBestScore >= 80 && nearOrigin(sockCand)) {
        outSlotWorld = sockCand;
        if (logNow) Log("fuse: picked real skeletal slot (%.1f %.1f %.1f, score=%d)", outSlotWorld.x, outSlotWorld.y, outSlotWorld.z, sockBestScore);
        return true;
    }
    if (haveAttachedCand && nearOrigin(attachedSlotCand)) {
        outSlotWorld = attachedSlotCand;
        if (logNow) Log("fuse: picked real AttachedMeshes bounds (%.1f %.1f %.1f)", outSlotWorld.x, outSlotWorld.y, outSlotWorld.z);
        return true;
    }
    if (haveFrontBoneCand && nearOrigin(frontBoneCand)) {
        outSlotWorld = frontBoneCand;
        if (logNow) Log("fuse: picked real front faceplate receptacle (%.1f %.1f %.1f)", outSlotWorld.x, outSlotWorld.y, outSlotWorld.z);
        return true;
    }
    if (logNow) Log("fuse: fallback to HotSpotLocationOffset (%.1f %.1f %.1f)", hotspotWorld.x, hotspotWorld.y, hotspotWorld.z);
    outSlotWorld = hotspotWorld;
    return false;
}

void MarkCompReattach(uintptr_t comp)
{
    if (!comp || !IsLiveObject(comp) || g_off.reattach < 0 || !g_off.reattachMask) return;
    const bool attached = (g_off.attachedFlag >= 0 && g_off.attachedMask)
        ? ((ReadU32(comp + g_off.attachedFlag) & g_off.attachedMask) != 0)
        : ((ReadU32(comp + 0x38) & 1u) != 0);
    if (!attached) return;
    *(volatile uint32_t*)(comp + g_off.reattach) = ReadU32(comp + g_off.reattach) | g_off.reattachMask;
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
        MarkCompReattach(g_mesh.comp);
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
        MarkCompReattach(comp);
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

void RestoreNativeFusePin()
{
    if (!g_nativePin.active) return;
    if (IsLiveObject(g_nativePin.comp) && ActorAlive(g_nativePin.actor)) {
        if (g_off.absT >= 0 && g_off.absTMask)
            *(volatile uint32_t*)(g_nativePin.comp + g_off.absT) =
                (ReadU32(g_nativePin.comp + g_off.absT) & ~g_off.absTMask) | (g_nativePin.absT & g_off.absTMask);
        if (g_off.translation >= 0)
            memcpy((void*)(g_nativePin.comp + g_off.translation), g_nativePin.trans, sizeof g_nativePin.trans);
        MarkCompReattach(g_nativePin.comp);
    }
    g_nativePin = {};
}

struct SeenFuse { uintptr_t ptr; uint32_t name04; uint32_t internalIdx; };
static SeenFuse g_seenFuse[16] = {};
static int g_seenFuseN = 0;

void NeutralizeFuseInteractActions(uintptr_t actor)
{
    if (!actor || !IsVerifiedFuseBoxInteract(actor)) return;
    uint32_t n04 = ReadU32(actor + 0x04);
    uint32_t iIdx = ReadU32(actor + 0x18) & 0x3FFFFu;
    for (int i = 0; i < g_seenFuseN; ++i) {
        if (g_seenFuse[i].ptr == actor && g_seenFuse[i].name04 == n04 && g_seenFuse[i].internalIdx == iIdx) return;
    }
    if (g_seenFuseN < 16) g_seenFuse[g_seenFuseN++] = { actor, n04, iIdx };
    else g_seenFuse[0] = { actor, n04, iIdx };

    static bool init = false;
    static int offInterActs = -2, offSeqActs = -2;
    static int offAdjDur = -2, offAdjZ = -2, offAdjSpd = -2, offAdjNoCol = -2, offWalkSpd = -2;
    static int offWalkAdjZ = -2, offWalkAdjZH = -2, offWalkBlock = -2, offWalkNoCol = -2;
    static int offPlayRate = -2, offAnimName = -2, offBlendTime = -2, offLooping = -2;
    static int offUserAnimLen = -2, offUserAnimBlend = -2, offUserAnimName = -2, offUserAnimFail = -2;
    static int offSetState = -2, offHolster = -2;
    static uint32_t maskAdjZ = 0, maskAdjNoCol = 0, maskWalkAdjZ = 0, maskWalkAdjZH = 0, maskWalkBlock = 0, maskWalkNoCol = 0, maskLooping = 0;
    static uint32_t maskUserAnimFail = 0, maskHolster = 0;
    if (!init) {
        init = true;
        offInterActs = PropOffset("TransGame.TnInteractBase.InteractActions");
        offSeqActs   = PropOffset("TransGame.TnInteractActionSequence.Actions");
        offAdjDur    = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.Duration");
        offAdjZ      = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.AdjustZ", &maskAdjZ);
        offAdjSpd    = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.DesiredSpeed");
        offAdjNoCol  = PropOffset("TransGame.TnInteractActionAdjustUserToInteractLocation.DisableWorldCollision", &maskAdjNoCol);
        offWalkSpd   = PropOffset("TransGame.TnInteractActionWalkUserToInteractLocation.DesiredSpeed");
        offWalkAdjZ  = PropOffset("TransGame.TnInteractActionWalkUserToInteractLocation.AdjustZ", &maskWalkAdjZ);
        offWalkAdjZH = PropOffset("TransGame.TnInteractActionWalkUserToInteractLocation.AdjustZByUserHeight", &maskWalkAdjZH);
        offWalkBlock = PropOffset("TransGame.TnLatentInteractAction.BlockingAction", &maskWalkBlock);
        offWalkNoCol = PropOffset("TransGame.TnInteractActionWalkUserToInteractLocation.DisableWorldCollision", &maskWalkNoCol);
        offPlayRate  = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.PlayRate");
        offAnimName  = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.AnimName");
        offBlendTime = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.BlendTime");
        offLooping   = PropOffset("TransGame.TnInteractActionPlayAnimationOnInteract.Looping", &maskLooping);
        offUserAnimLen   = PropOffset("TransGame.TnInteractActionPlayAnimationOnUser.Length");
        offUserAnimBlend = PropOffset("TransGame.TnInteractActionPlayAnimationOnUser.BlendTime");
        offUserAnimName  = PropOffset("TransGame.TnInteractActionPlayAnimationOnUser.animation");
        offUserAnimFail  = PropOffset("TransGame.TnInteractActionPlayAnimationOnUser.ShouldFailActionOnAnimationFail", &maskUserAnimFail);
        offSetState      = PropOffset("TransGame.TnInteractActionSetUserInteractState.DesiredState");
        offHolster       = PropOffset("TransGame.TnInteractActionHolsterWeapon.HolsterWeapon", &maskHolster);
    }
    if (offInterActs < 0) return;

    uintptr_t visited[64] = {};
    int visitedN = 0;
    unsigned patchedAdj = 0, patchedWalk = 0, patchedAnim = 0, patchedUserAnim = 0, patchedState = 0, patchedHolster = 0;
    auto patchFloat = [](uintptr_t obj, int off, float val) {
        if (off < 0) return;
        *(volatile float*)(obj + off) = val;
    };
    auto readArrItem = [](uintptr_t owner, int off, int idx, int lim) -> uintptr_t {
        if (!owner || off < 0 || idx < 0) return 0;
        uintptr_t data = ReadU32(owner + off);
        uint32_t num = ReadU32(owner + off + 4);
        if (data < 0x10000 || (uint32_t)idx >= num || (uint32_t)idx >= (uint32_t)lim) return 0;
        return ReadU32(data + (uint32_t)idx * 4u);
    };
    auto walk = [&](auto&& self, uintptr_t obj, int depth) -> void {
        if (!obj || !IsObjValid(obj) || depth > 4 || visitedN >= 64) return;
        for (int i = 0; i < visitedN; ++i) if (visited[i] == obj) return;
        visited[visitedN++] = obj;
        char cname[96] = {};
        uintptr_t cls = ObjClass(obj);
        if (!cls || !ObjName(cls, cname, sizeof cname)) return;
        if (!strcmp(cname, "TnInteractActionAdjustUserToInteractLocation")) {
            patchFloat(obj, offAdjDur, 0.001f);
            patchFloat(obj, offAdjSpd, 0.0f);
            if (offWalkBlock >= 0 && maskWalkBlock) *(volatile uint32_t*)(obj + offWalkBlock) = ReadU32(obj + offWalkBlock) & ~maskWalkBlock;
            if (offAdjNoCol >= 0 && maskAdjNoCol) *(volatile uint32_t*)(obj + offAdjNoCol) = ReadU32(obj + offAdjNoCol) & ~maskAdjNoCol;
            if (offAdjZ >= 0 && maskAdjZ) *(volatile uint32_t*)(obj + offAdjZ) = ReadU32(obj + offAdjZ) & ~maskAdjZ;
            patchedAdj++;
            Log("fuse:   InteractAction[%d] cls='%s' obj=%08X (neutralized, non-blocking, keep-collision)", depth, cname, (unsigned)obj);
        } else if (!strcmp(cname, "TnInteractActionWalkUserToInteractLocation")) {
            patchFloat(obj, offWalkSpd, 0.0f);
            if (offWalkBlock >= 0 && maskWalkBlock) *(volatile uint32_t*)(obj + offWalkBlock) = ReadU32(obj + offWalkBlock) & ~maskWalkBlock;
            if (offWalkNoCol >= 0 && maskWalkNoCol) *(volatile uint32_t*)(obj + offWalkNoCol) = ReadU32(obj + offWalkNoCol) & ~maskWalkNoCol;
            if (offWalkAdjZ >= 0 && maskWalkAdjZ) *(volatile uint32_t*)(obj + offWalkAdjZ) = ReadU32(obj + offWalkAdjZ) & ~maskWalkAdjZ;
            if (offWalkAdjZH >= 0 && maskWalkAdjZH) *(volatile uint32_t*)(obj + offWalkAdjZH) = ReadU32(obj + offWalkAdjZH) & ~maskWalkAdjZH;
            patchedWalk++;
            Log("fuse:   InteractAction[%d] cls='%s' obj=%08X (speed=0, non-blocking, keep-collision)", depth, cname, (unsigned)obj);
        } else if (!strcmp(cname, "TnInteractActionSetUserInteractState")) {
            uint8_t oldSt = (offSetState >= 0) ? *(volatile uint8_t*)(obj + offSetState) : 0;
            if (offSetState >= 0 && oldSt != 0) {
                *(volatile uint8_t*)(obj + offSetState) = 0;
                patchedState++;
            }
            Log("fuse:   InteractAction[%d] cls='%s' state=%u->0 obj=%08X", depth, cname, (unsigned)oldSt, (unsigned)obj);
        } else if (!strcmp(cname, "TnInteractActionHolsterWeapon")) {
            bool oldH = (offHolster >= 0 && maskHolster) ? ((ReadU32(obj + offHolster) & maskHolster) != 0) : false;
            if (offHolster >= 0 && maskHolster && oldH) {
                *(volatile uint32_t*)(obj + offHolster) = ReadU32(obj + offHolster) & ~maskHolster;
                patchedHolster++;
            }
            Log("fuse:   InteractAction[%d] cls='%s' holster=%d->0 obj=%08X", depth, cname, oldH ? 1 : 0, (unsigned)obj);
        } else if (!strcmp(cname, "TnInteractActionPlayAnimationOnUser")) {
            char uan[64] = "-";
            if (offUserAnimName >= 0) FNameStr(ReadU32(obj + offUserAnimName), uan, sizeof uan);
            float len0 = -1.0f;
            if (offUserAnimLen >= 0) ReadField(obj + offUserAnimLen, &len0, 4);
            if (offWalkBlock >= 0 && maskWalkBlock) *(volatile uint32_t*)(obj + offWalkBlock) = ReadU32(obj + offWalkBlock) & ~maskWalkBlock;
            if (offUserAnimFail >= 0 && maskUserAnimFail) *(volatile uint32_t*)(obj + offUserAnimFail) = ReadU32(obj + offUserAnimFail) & ~maskUserAnimFail;
            if (offUserAnimName >= 0) *(volatile uint32_t*)(obj + offUserAnimName) = 0;
            patchFloat(obj, offUserAnimLen, 0.0f);
            patchFloat(obj, offUserAnimBlend, 0.0f);
            patchedUserAnim++;
            Log("fuse:   InteractAction[%d] cls='%s' anim='%s'->None len=%.2f->0.00 (no-fail, non-blocking) obj=%08X",
                depth, cname, uan, len0, (unsigned)obj);
        } else if (!strcmp(cname, "TnInteractActionPlayAnimationOnInteract")) {
            char aname[64] = "-";
            if (offAnimName >= 0) FNameStr(ReadU32(obj + offAnimName), aname, sizeof aname);
            bool loop = (offLooping >= 0 && maskLooping) ? ((ReadU32(obj + offLooping) & maskLooping) != 0) : false;
            float rate = 1.0f;
            if (offPlayRate >= 0) ReadField(obj + offPlayRate, &rate, 4);
            if (!loop) {
                patchFloat(obj, offBlendTime, 0.0f);
                patchFloat(obj, offPlayRate, 1.0f);
                patchedAnim++;
            }
            Log("fuse:   InteractAction[%d] cls='%s' anim='%s' rate=%.2f->1.00 loop=%d obj=%08X",
                depth, cname, aname, rate, loop ? 1 : 0, (unsigned)obj);
        } else if (!strcmp(cname, "TnInteractActionSequence") && offSeqActs >= 0) {
            Log("fuse:   InteractAction[%d] cls='%s' obj=%08X", depth, cname, (unsigned)obj);
            for (int j = 0; j < 24; ++j) {
                uintptr_t sub = readArrItem(obj, offSeqActs, j, 32);
                if (!sub) break;
                self(self, sub, depth + 1);
            }
        } else {
            Log("fuse:   InteractAction[%d] cls='%s' obj=%08X", depth, cname, (unsigned)obj);
        }
    };
    for (int i = 0; i < 16; ++i) {
        uintptr_t act = readArrItem(actor, offInterActs, i, 32);
        if (!act) break;
        walk(walk, act, 0);
    }
    Log("fuse: InteractActions on %08X patched (adj=%u walk=%u anim=%u userAnim=%u state=%u holster=%u)",
        (unsigned)actor, patchedAdj, patchedWalk, patchedAnim, patchedUserAnim, patchedState, patchedHolster);
}

void UpdateSeatedNativeFusePin(uintptr_t actor)
{
    if (!actor || g_off.attached < 0) return;
    uintptr_t data = ReadU32(actor + g_off.attached);
    uint32_t num = ReadU32(actor + g_off.attached + 4);
    if (!data || num == 0 || num > 16) return;

    // Leave PlacementSocket transform untouched and scrub AttachedMeshes AnimNodeSequence straight
    // to its seated end pose (no push-in travel from offset origin, behaves like C4 bomb placement).
    uintptr_t targetComp = 0;
    for (uint32_t i = 0; i < num; ++i) {
        uintptr_t c = ReadU32(data + i * 8);
        if (!c || !IsObjValid(c)) continue;
        char cn[64] = "";
        if (!ObjName(ObjClass(c), cn, sizeof cn) || !strstr(cn, "MeshComponent")) continue;
        if (!targetComp) targetComp = c;
        if (g_off.hiddenGame >= 0 && g_off.hiddenMask && (ReadU32(c + g_off.hiddenGame) & g_off.hiddenMask) == 0) {
            targetComp = c;
            break;
        }
    }
    if (!targetComp) return;

    static int oAnims = -2, oSeqName = -1, oSeqObj = -1, oCurTime = -1, oRate = -1;
    static int oPlaying = -1, oSeqLen = -1, oChildren = -1, oChildAnim = -1, childSz = 20;
    static int oSlotPlaying = -1, oSlotCustomIdx = -1;
    static uint32_t mPlaying = 0, mSlotPlaying = 0;
    static uintptr_t clsSeq = 0, clsBlend = 0, clsSlot = 0;
    if (oAnims == -2) {
        oAnims = PropOffset("Engine.SkeletalMeshComponent.Animations");
        oSeqName = PropOffset("Engine.AnimNodeSequence.AnimSeqName");
        oSeqObj = PropOffset("Engine.AnimNodeSequence.AnimSeq");
        oCurTime = PropOffset("Engine.AnimNodeSequence.CurrentTime");
        oRate = PropOffset("Engine.AnimNodeSequence.Rate");
        oPlaying = PropOffset("Engine.AnimNodeSequence.bPlaying", &mPlaying);
        oSeqLen = PropOffset("Engine.AnimSequence.SequenceLength");
        oChildren = PropOffset("Engine.AnimNodeBlendBase.Children");
        oChildAnim = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
        oSlotPlaying = PropOffset("Engine.AnimNodeSlot.bIsPlayingCustomAnim", &mSlotPlaying);
        oSlotCustomIdx = PropOffset("Engine.AnimNodeSlot.CustomChildIdx");
        uintptr_t st = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        int sz = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
        if (sz >= 8 && sz <= 64) childSz = sz;
        clsSeq = FindObject("AnimNodeSequence", FindObject("Class"));
        clsBlend = FindObject("Engine.AnimNodeBlendBase");
        clsSlot = FindObject("Engine.AnimNodeSlot");
    }

    auto scoreSeq = [&](uintptr_t node) -> int {
        if (!node || !IsObjValid(node) || !clsSeq || !IsA(node, clsSeq)) return -1;
        char sn[64] = "";
        if (oSeqName >= 0) FNameStr(ReadU32(node + oSeqName), sn, sizeof sn);
        uintptr_t aObj = (oSeqObj >= 0) ? ReadU32(node + oSeqObj) : 0;
        bool playing = (oPlaying >= 0 && mPlaying) ? ((ReadU32(node + oPlaying) & mPlaying) != 0) : false;
        int sc = 1;
        if (aObj && IsObjValid(aObj)) sc += 10;
        if (playing) sc += 20;
        if (StrContainsCI(sn, "Activate") || StrContainsCI(sn, "Insert") || StrContainsCI(sn, "Fuse")) sc += 40;
        if (StrContainsCI(sn, "Standby")) sc -= 15;
        return sc;
    };

    uintptr_t bestSeq = 0;
    int bestScore = -1;
    auto findSeq = [&](auto&& self, uintptr_t node, int depth) -> void {
        if (!node || !IsObjValid(node) || depth > 4) return;
        if (clsSeq && IsA(node, clsSeq)) {
            int sc = scoreSeq(node);
            if (sc > bestScore) { bestScore = sc; bestSeq = node; }
            return;
        }
        if (clsBlend && IsA(node, clsBlend) && oChildren >= 0 && oChildAnim >= 0) {
            uintptr_t cData = ReadU32(node + oChildren);
            uint32_t cNum = ReadU32(node + oChildren + 4);
            if (cData < 0x10000 || cNum == 0 || cNum > 16) return;
            // For AnimNodeSlot, inspect custom slot children first (CustomChildIdx and indices >= 1)
            if (clsSlot && IsA(node, clsSlot) && oSlotPlaying >= 0 && mSlotPlaying &&
                (ReadU32(node + oSlotPlaying) & mSlotPlaying) != 0) {
                int cIdx = (oSlotCustomIdx >= 0) ? (int)ReadU32(node + oSlotCustomIdx) : 1;
                if (cIdx >= 0 && (uint32_t)cIdx < cNum) {
                    uintptr_t ch = ReadU32(cData + (uint32_t)cIdx * childSz + oChildAnim);
                    self(self, ch, depth + 1);
                }
            }
            for (uint32_t i = 0; i < cNum; ++i) {
                uintptr_t ch = ReadU32(cData + i * childSz + oChildAnim);
                self(self, ch, depth + 1);
            }
        }
    };

    if (oAnims >= 0) findSeq(findSeq, ReadU32(targetComp + oAnims), 0);
    uintptr_t seqNode = bestSeq;
    char seq[64] = "-";
    float oldCt = -1.0f, seqLen = -1.0f;
    if (seqNode) {
        if (oSeqName >= 0) FNameStr(ReadU32(seqNode + oSeqName), seq, sizeof seq);
        if (oCurTime >= 0) ReadField(seqNode + oCurTime, &oldCt, 4);
        if (oSeqObj >= 0 && oSeqLen >= 0) {
            uintptr_t animSeq = ReadU32(seqNode + oSeqObj);
            if (animSeq && IsObjValid(animSeq)) ReadField(animSeq + oSeqLen, &seqLen, 4);
        }
    }

    float lp[3] = {}, bp[3] = {};
    bool hid = false;
    ComputeCompWorldPoint(targetComp, lp, bp, &hid);

    // Skip the bring/push-in travel phase of FuseActivate once so ONLY the in-socket 90-degree twist plays!
    // Measured on L01 FuseActivate (5.03 s): seated at 0.32*len (1.61 s), pure 90-deg twist 0.32..0.40*len (1.61..1.99 s),
    // static idle tail 0.40..1.00*len. Skip travel -> 0.32*len, then skip static tail after 0.46*len settle!
    if (!hid && seqNode && seqLen > 0.25f && isfinite(seqLen) &&
        StrContainsCI(seq, "Activate") && !StrContainsCI(seq, "Standby")) {
        const float twistStart = seqLen * 0.32f;
        const float twistSettleEnd = seqLen * 0.46f;
        const bool alreadySkipped = (g_twistSkippedActor == actor && strcmp(g_twistSkippedSeq, seq) == 0);
        if (!alreadySkipped && oCurTime >= 0 && oldCt >= 0.0f && oldCt < twistStart) {
            *(volatile float*)(seqNode + oCurTime) = twistStart;
            if (oRate >= 0) *(volatile float*)(seqNode + oRate) = 1.0f;
            if (oPlaying >= 0 && mPlaying) *(volatile uint32_t*)(seqNode + oPlaying) = ReadU32(seqNode + oPlaying) | mPlaying;
            g_twistSkippedActor = actor;
            g_twistFinishedActor = 0;
            strncpy_s(g_twistSkippedSeq, seq, _TRUNCATE);
            Log("fuse: jumped native '%s' to twist start t=%.2f->%.2f/%.2f (in-socket 90-deg twist only)",
                seq, oldCt, twistStart, seqLen);
            oldCt = twistStart;
        } else if (alreadySkipped && g_twistFinishedActor != actor && oCurTime >= 0 &&
                   oldCt >= twistSettleEnd && oldCt < seqLen - 0.05f) {
            const float endT = seqLen - 0.02f;
            *(volatile float*)(seqNode + oCurTime) = endT;
            g_twistFinishedActor = actor;
            Log("fuse: native '%s' 90-deg twist finished t=%.2f->%.2f/%.2f (skipping idle tail)",
                seq, oldCt, endT, seqLen);
            oldCt = endT;
        }
    }

    static char s_loggedSeq[64] = "";
    static bool s_loggedHid = true;
    if (actor != loggedNativePinActor) {
        s_loggedSeq[0] = 0;
        s_loggedHid = true;
    }
    const bool seqChanged = (strcmp(seq, s_loggedSeq) != 0);
    const bool hidChanged = (hid != s_loggedHid);
    if (actor != loggedNativePinActor || seqChanged || hidChanged) {
        loggedNativePinActor = actor;
        strncpy_s(s_loggedSeq, seq, _TRUNCATE);
        s_loggedHid = hid;
        Log("fuse: native anim state comp=%08X seq='%s' len=%.2f t=%.2f hid=%d l2w=(%.1f %.1f %.1f) bnd=(%.1f %.1f %.1f)",
            (unsigned)targetComp, seq, seqLen, oldCt, hid ? 1 : 0, lp[0], lp[1], lp[2], bp[0], bp[1], bp[2]);
    }
}

static DWORD g_collideGuardUntil = 0;

static void ClearPawnInputLocks(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn) || CameraSceneOn()) return;
    static int oCtrl = -2, oIgnMove = -2, oIgnLook = -2, oCine = -2;
    static uint32_t mCine = 0;
    if (oCtrl == -2) {
        oCtrl = PropOffset("Engine.Pawn.Controller");
        oIgnMove = PropOffset("Engine.PlayerController.bIgnoreMoveInput");
        if (oIgnMove < 0) oIgnMove = PropOffset("Engine.Controller.bIgnoreMoveInput");
        oIgnLook = PropOffset("Engine.PlayerController.bIgnoreLookInput");
        if (oIgnLook < 0) oIgnLook = PropOffset("Engine.Controller.bIgnoreLookInput");
        oCine = PropOffset("Engine.PlayerController.bCinematicMode", &mCine);
    }
    if (oCtrl > 0) {
        uintptr_t ctrl = ReadU32(pawn + oCtrl);
        if (ctrl && IsObjValid(ctrl)) {
            if (oIgnMove > 0 && *(volatile uint8_t*)(ctrl + oIgnMove) != 0)
                *(volatile uint8_t*)(ctrl + oIgnMove) = 0;
            if (oIgnLook > 0 && *(volatile uint8_t*)(ctrl + oIgnLook) != 0)
                *(volatile uint8_t*)(ctrl + oIgnLook) = 0;
            if (oCine > 0 && mCine && (ReadU32(ctrl + oCine) & mCine) != 0)
                *(volatile uint32_t*)(ctrl + oCine) = ReadU32(ctrl + oCine) & ~mCine;
        }
    }
}

static void StopPawnFuseAnimSlots(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn) || CameraSceneOn()) return;
    static int oForm = -2, oAnim = -2, oPlayers = -2, oSlot = -2, oPlaying = -2;
    static int oChildren = -2, oCustomIdx = -2, oAbcAnim = -2, abcSz = 0, oSeqName = -2;
    static uint32_t mPlaying = 0;
    static uintptr_t clsSeq = 0;
    if (oForm == -2) {
        oForm      = PropOffset("TransGame.TnPawn._RobotForm");
        oAnim      = PropOffset("TransGame.TnRobotForm._Animator");
        oPlayers   = PropOffset("TransGame.TnRobotAnimator.Players");
        oSlot      = PropOffset("TransGame.TnCustomAnimationPlayer.Slot");
        oPlaying   = PropOffset("Engine.AnimNodeSlot.bIsPlayingCustomAnim", &mPlaying);
        oChildren  = PropOffset("Engine.AnimNodeBlendBase.Children");
        oCustomIdx = PropOffset("Engine.AnimNodeSlot.CustomChildIdx");
        oAbcAnim   = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
        uintptr_t abcStruct = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        abcSz = abcStruct ? (int)(ReadU32(abcStruct + 0x34) & 0xFFFF) : 0;
        oSeqName = PropOffset("Engine.AnimNodeSequence.AnimSeqName");
        clsSeq   = FindObject("Engine.AnimNodeSequence");
    }
    if (oForm < 0 || oAnim < 0 || oPlayers < 0 || oSlot < 0 || oPlaying < 0 || !mPlaying ||
        oChildren < 0 || oAbcAnim < 0 || abcSz < 12 || abcSz > 64 || oSeqName < 0 || !clsSeq)
        return;
    uintptr_t form = ReadU32(pawn + oForm);
    uintptr_t anim = (form && IsLiveObject(form)) ? ReadU32(form + oAnim) : 0;
    if (!anim || !IsLiveObject(anim)) return;
    uintptr_t pData = ReadU32(anim + oPlayers);
    uint32_t pNum = ReadU32(anim + oPlayers + 4);
    for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 16; ++pi) {
        uintptr_t pl = ReadU32(pData + pi * 4);
        if (!pl || !IsLiveObject(pl)) continue;
        uintptr_t sl = ReadU32(pl + oSlot);
        if (!sl || !IsLiveObject(sl)) continue;
        if ((ReadU32(sl + oPlaying) & mPlaying) == 0) continue;
        uintptr_t cData = ReadU32(sl + oChildren);
        uint32_t cNum = ReadU32(sl + oChildren + 4);
        if (cData < 0x10000 || cNum == 0 || cNum > 16) continue;
        for (uint32_t ci = 1; ci < cNum; ++ci) {
            uintptr_t ch = ReadU32(cData + ci * abcSz + oAbcAnim);
            if (!ch || !IsLiveObject(ch) || !IsA(ch, clsSeq)) continue;
            char seqNm[64] = "";
            if (!FNameStr(ReadU32(ch + oSeqName), seqNm, sizeof seqNm) || !seqNm[0]) continue;
            if (StrContainsCI(seqNm, "Fuse") || StrContainsCI(seqNm, "Interact")) {
                EngineStopSlotAnim(sl, 0.0f);
                Log("fuse: stopped stray pawn slot anim '%s' on slot %08X", seqNm, (unsigned)sl);
                break;
            }
        }
    }
}

static void EnsurePawnCollisionIntact(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int oColW = -2, oColA = -2, oPhys = -2;
    static uint32_t mColW = 0, mColA = 0;
    if (oColW == -2) {
        oColW = PropOffset("Engine.Actor.bCollideWorld", &mColW);
        oColA = PropOffset("Engine.Actor.bCollideActors", &mColA);
        oPhys = PropOffset("Engine.Actor.Physics");
    }
    if (oColW >= 0 && mColW) {
        uint32_t v = ReadU32(pawn + oColW);
        if ((v & mColW) == 0) {
            *(volatile uint32_t*)(pawn + oColW) = v | mColW;
            Log("fuse: restored pawn bCollideWorld=1");
        }
    }
    if (oColA >= 0 && mColA) {
        uint32_t v = ReadU32(pawn + oColA);
        if ((v & mColA) == 0) {
            *(volatile uint32_t*)(pawn + oColA) = v | mColA;
            Log("fuse: restored pawn bCollideActors=1");
        }
    }
    if (oPhys >= 0 && !CameraSceneOn()) {
        uint8_t ph = *(volatile uint8_t*)(pawn + oPhys);
        if (ph == 0 || ph == 7) {
            *(volatile uint8_t*)(pawn + oPhys) = 1;
            Log("fuse: restored pawn Physics %u->1 (PHYS_Walking)", (unsigned)ph);
        }
    }
}

void FuseHoldEnd()
{
    if (!g_hold.actor) return;
    g_collideGuardUntil = GetTickCount() + 6000u;
    EnsurePawnCollisionIntact(CameraFirstPersonPawn());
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
    g_collideGuardUntil = GetTickCount() + 6000u;
    EnsurePawnCollisionIntact(pawn);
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
    if ((g_off.users < 0 || ReadU32(actor + g_off.users + 4) == 0) &&
        ActorPos(pawn, pLoc) && ActorPos(actor, aLoc) &&
        ReadField(actor + g_off.rot, aRot, sizeof aRot) && ReadField(pawn + g_off.rot, pRot, sizeof pRot)) {
        Mat3 aBasis = RotatorToMat(aRot[0], aRot[1], aRot[2]);
        Vec3 rel = Mul(TransposeM(aBasis), Vec3{ pLoc[0] - aLoc[0], pLoc[1] - aLoc[1], pLoc[2] - aLoc[2] });
        float d[3] = { rel.x, rel.y, g_hold.origLoc[2] };
        memcpy((void*)(actor + g_off.desired), d, sizeof d);
        *(volatile int*)(actor + g_off.desiredRot + 4) = (pRot[1] - aRot[1]) & 0xFFFF;
    }
    if (insertedAt && !CameraSceneOn()) {
        ClearPawnInputLocks(pawn);
        StopPawnFuseAnimSlots(pawn);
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
        holding.store(-1, std::memory_order_release);
        insertedAt = 0;
        insertedNativeFuse = false;
        loggedNativePinActor = 0;
    }
    fuseSite = actor;
    g_hasFuseSite.store(actor != 0, std::memory_order_release);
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
    if (pawn && g_collideGuardUntil && (int)(g_collideGuardUntil - GetTickCount()) > 0)
        EnsurePawnCollisionIntact(pawn);

    bool pinUpdatedThisFrame = false;
    // Keep post-insert fuse twist & player-freedom guards running even after TnInteractFuseBox sets _Disabled=1!
    if (g_postInsertActor && g_postInsertAt) {
        const DWORD postElapsed = GetTickCount() - g_postInsertAt;
        if (postElapsed < 4500u && ActorAlive(g_postInsertActor)) {
            if (pawn) {
                EnsurePawnCollisionIntact(pawn);
                if (postElapsed < 2000u && !CameraSceneOn()) {
                    ClearPawnInputLocks(pawn);
                    StopPawnFuseAnimSlots(pawn);
                }
            }
            bool boxDisabled = (g_off.disabled >= 0 && g_off.disabledMask &&
                                (ReadU32(g_postInsertActor + g_off.disabled) & g_off.disabledMask) != 0);
            bool hasUsers = (g_off.users >= 0 && ReadU32(g_postInsertActor + g_off.users + 4) > 0);
            if (boxDisabled || hasUsers || (insertedNativeFuse && !WeaponsHoldingFuse())) {
                if (!g_insertAccepted.exchange(true, std::memory_order_acq_rel)) {
                    Log("fuse: insert accepted in %u ms (disabled=%d users=%d holdingFuse=%d) -> player free",
                        (unsigned)postElapsed, boxDisabled ? 1 : 0, hasUsers ? 1 : 0, WeaponsHoldingFuse() ? 1 : 0);
                }
            }
            UpdateSeatedNativeFusePin(g_postInsertActor);
            pinUpdatedThisFrame = true;
        } else {
            g_postInsertActor = 0;
            g_postInsertAt = 0;
            g_twistSkippedActor = 0;
            g_twistFinishedActor = 0;
            g_twistSkippedSeq[0] = 0;
        }
    }
    if (!pawn || !WeaponsRobotForm()) {
        SetSite(0);
        RestoreFuseMesh();
        RestoreNativeFusePin();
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
        RestoreNativeFusePin();
        FuseHoldEnd();
        return;
    }

    float origin[3];
    int rotation[3];
    Vec3 offset, stand;
    if (!ActorPos(actor, origin) || !ReadField(actor + g_off.rot, rotation, sizeof rotation) ||
        !ReadField(actor + g_off.hotspot, &offset, sizeof offset)) {
        SetSite(0);
        RestoreFuseMesh();
        RestoreNativeFusePin();
        FuseHoldEnd();
        return;
    }
    if (g_hold.actor == actor) {
        stand = { g_hold.origLoc[0], g_hold.origLoc[1], g_hold.origLoc[2] };
    } else if (!ReadField(actor + g_off.desired, &stand, sizeof stand)) {
        SetSite(0);
        RestoreFuseMesh();
        RestoreNativeFusePin();
        FuseHoldEnd();
        return;
    }
    const Mat3 basis = RotatorToMat(rotation[0], rotation[1], rotation[2]);
    const Vec3 center = Mul(basis, offset);
    Vec3 normal = Mul(basis, Vec3{stand.x - offset.x, stand.y - offset.y, 0.0f});
    const float length = hypotf(normal.x, normal.y);
    if (length > 1.0f) normal = {normal.x / length, normal.y / length, 0.0f};
    else normal = basis.col(0);

    float socket[3], front[3];
    const Vec3 hotspotWorld = { origin[0] + center.x, origin[1] + center.y, origin[2] + center.z };
    NeutralizeFuseInteractActions(actor);
    Vec3 realSlotW = hotspotWorld;
    ResolveRealFuseSlotWorld(actor, origin, basis, hotspotWorld, realSlotW);
    const float w[3] = { realSlotW.x, realSlotW.y, realSlotW.z };
    const float f[3] = {w[0] + normal.x, w[1] + normal.y, w[2] + normal.z};
    if (!CameraWorldToVR(w, socket) || !CameraWorldToVR(f, front)) {
        SetSite(0);
        RestoreFuseMesh();
        RestoreNativeFusePin();
        FuseHoldEnd();
        return;
    }
    Vec3 nLocal = {front[0] - socket[0], front[1] - socket[1], front[2] - socket[2]};
    const float localLength = sqrtf(Dot(nLocal, nLocal));
    if (!(localLength > 1e-6f)) {
        SetSite(0);
        RestoreFuseMesh();
        RestoreNativeFusePin();
        FuseHoldEnd();
        return;
    }
    SetSite(actor, {socket[0], socket[1], socket[2]},
            {nLocal.x / localLength, nLocal.y / localLength, nLocal.z / localLength},
            {w[0], w[1], w[2]}, normal);

    int heldNow = holding.load(std::memory_order_acquire);
    bool insertingNow = false;
    bool nativeInsertActive = false;
    {
        std::lock_guard<std::mutex> lock(fuseMutex);
        DWORD elapsed = insertedAt ? (GetTickCount() - insertedAt) : 0xFFFFFFFFu;
        if (insertedNativeFuse && elapsed >= 2800u) {
            insertedNativeFuse = false;
            loggedNativePinActor = 0;
        }
        insertingNow = insertedAt && elapsed < 1300u;
        nativeInsertActive = insertedNativeFuse && elapsed < 2800u;
    }
    if (!WeaponsHoldingFuse() && !nativeInsertActive && (heldNow >= 0 || insertingNow)) {
        RestoreNativeFusePin();
        FuseHoldUpdate(actor, pawn);
        UpdateFuseMeshInHand(actor, pawn, heldNow, insertingNow);
    } else if (nativeInsertActive || (WeaponsHoldingFuse() && insertingNow)) {
        // Native fuse insertion: neutralize auto-walk AND jump AttachedMeshes straight to in-socket 90-deg twist!
        FuseHoldUpdate(actor, pawn);
        RestoreFuseMesh();
        if (!pinUpdatedThisFrame) UpdateSeatedNativeFusePin(actor);
    } else if (WeaponsHoldingFuse()) {
        // Continuously track player stance & relax conditions BEFORE Use starts so WalkUser finishes in 0 ms at current spot!
        RestoreNativeFusePin();
        RestoreFuseMesh();
        FuseHoldUpdate(actor, pawn);
    } else {
        RestoreNativeFusePin();
        RestoreFuseMesh();
        if (g_hold.actor) FuseHoldEnd();
    }
}

bool FuseNearby()
{
    if (!g_hasFuseSite.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(fuseMutex);
    return fuseSite && GetTickCount() - siteSeen < 250;
}

bool FuseHolding()
{
    return holding.load(std::memory_order_acquire) >= 0;
}

bool FuseVisual(int& heldHand, float socket[3])
{
    if (!g_hasFuseSite.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(fuseMutex);
    const DWORD now = GetTickCount();
    if (!fuseSite || now - siteSeen >= 250 || (insertedAt && now - insertedAt < 1200)) return false;
    heldHand = holding.load(std::memory_order_acquire);
    socket[0] = socketAt.x + outside.x * 0.035f;
    socket[1] = socketAt.y + outside.y * 0.035f;
    socket[2] = socketAt.z + outside.z * 0.035f;
    return true;
}

bool FuseInput(bool eligible, const bool fresh[2], const bool down[2], const VRHandPose& head,
               const VRHandPose hands[2], bool& use, int& feedbackHand)
{
    if (!g_hasFuseSite.load(std::memory_order_acquire) && holding.load(std::memory_order_acquire) < 0) {
        use = false;
        feedbackHand = -1;
        return false;
    }
    // Evaluate outside fuseMutex because WeaponsHoldingFuse() may query FuseHolding()
    const bool carryingNativeFuse = eligible ? WeaponsHoldingFuse() : false;
    std::lock_guard<std::mutex> lock(fuseMutex);
    const DWORD now = GetTickCount();
    use = false;
    feedbackHand = -1;
    if (!eligible || !head.valid || !fuseSite || now - siteSeen >= 250) {
        holding.store(-1, std::memory_order_release);
        insertedAt = 0;
        insertedNativeFuse = false;
        loggedNativePinActor = 0;
        return false;
    }
    if (insertedAt && now - insertedAt < 1200) {
        if (!g_insertAccepted.load(std::memory_order_acquire) && now - insertedAt < 500) {
            use = true;
            return true;
        }
        return false;
    }
    int held = holding.load(std::memory_order_acquire);
    if (held >= 0 && (!down[held] || !hands[held].valid)) {
        holding.store(-1, std::memory_order_release);
        held = -1;
    }
    if (carryingNativeFuse) {
        // Native TnWeaponFuse is already carried in player's VR hand: never hijack AttachedMeshes or spawn hip-grab!
        if (held >= 0) {
            holding.store(-1, std::memory_order_release);
            held = -1;
        }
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
            if ((depth >= -0.24f && depth <= 0.26f && offAxis2 <= 0.34f * 0.34f) || dist2 <= 0.32f * 0.32f) {
                feedbackHand = hand;
                VRBuzz(hand, 0.85f, 0.09f);
                holding.store(-1, std::memory_order_release);
                insertedAt = now;
                insertedNativeFuse = true;
                loggedNativePinActor = 0;
                g_insertAccepted.store(false, std::memory_order_release);
                g_postInsertActor = fuseSite;
                g_postInsertAt = now;
                g_twistSkippedActor = 0;
                g_twistFinishedActor = 0;
                g_twistSkippedSeq[0] = 0;
                use = true;
                Log("fuse: physically inserted held TnWeaponFuse with %s hand (prox), triggering native Use",
                    hand ? "right" : "left");
                return true;
            }
        }
        return false;
    }
    if (held < 0) {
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
            holding.store(hand, std::memory_order_release);
            pickedAt = pos;
            feedbackHand = hand;
            Log("fuse: grabbed 3D fuse with %s hand (%s)", hand ? "right" : "left", atHip ? "hip" : "near box");
            return true;
        }
        return false;
    }

    const Vec3 pos = Point(hands[held]);
    const Vec3 fromSocket = Delta(pos, socketAt);
    const float depth = Dot(fromSocket, outside);
    const float offAxis2 = fmaxf(Dot(fromSocket, fromSocket) - depth * depth, 0.0f);
    // Progressive alignment haptics as the 3D fuse approaches and slides into the socket bore
    if (depth > 0.08f && depth < 0.42f && offAxis2 < 0.22f * 0.22f && now - lastBuzzAt >= 75) {
        lastBuzzAt = now;
        float prox = 1.0f - (depth - 0.08f) / 0.34f;
        VRBuzz(held, 0.14f + prox * 0.35f, 0.025f);
    }
    if (depth >= -0.22f && depth <= 0.20f && offAxis2 <= 0.28f * 0.28f &&
        Dot(Delta(pickedAt, pos), outside) >= 0.14f) {
        feedbackHand = held;
        VRBuzz(held, 0.85f, 0.09f);
        holding.store(-1, std::memory_order_release);
        insertedAt = now;
        g_insertAccepted.store(false, std::memory_order_release);
        g_postInsertActor = fuseSite;
        g_postInsertAt = now;
        g_twistSkippedActor = 0;
        g_twistFinishedActor = 0;
        g_twistSkippedSeq[0] = 0;
        use = true;
        Log("fuse: physically inserted 3D fuse into socket (no auto-walk), triggering native Use");
    }
    return true;
}

void FuseNoteActor(uintptr_t actor) { FuseScanNote(actor); }

void FuseOnWorldUnload()
{
    SetSite(0);
    g_mesh = {};
    g_nativePin = {};
    g_hold = {};
    g_seenFuseN = 0;
    g_dumpedBox = 0;
    g_scannedSite = 0;
    memset(g_fuseSites, 0, sizeof g_fuseSites);
    memset(g_fuseCls, 0, sizeof g_fuseCls);
    memset(g_fuseClsName04, 0, sizeof g_fuseClsName04);
    memset(g_fuseCid, 0, sizeof g_fuseCid);
    memset(g_verifiedFuse, 0, sizeof g_verifiedFuse);
    g_verifiedFuseNext = 0;
    holding.store(-1, std::memory_order_release);
    std::lock_guard<std::mutex> lock(fuseMutex);
    insertedAt = 0;
    insertedNativeFuse = false;
    loggedNativePinActor = 0;
    g_insertAccepted.store(false, std::memory_order_release);
    g_postInsertActor = 0;
    g_postInsertAt = 0;
    g_twistSkippedActor = 0;
    g_twistFinishedActor = 0;
    g_twistSkippedSeq[0] = 0;
}
