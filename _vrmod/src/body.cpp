// First-person VR body (TWFC-VR's ik.cpp, ported step by step): the player's skeleton after the engine poses it.
// Stage 3: research - `skel` logs the pawn's mesh, its pose (SpaceBases) and the skeleton's bones.
#include "common.h"
#include "MinHook.h"

static struct {
    bool ready;
    int mesh, spaceBases, skelMesh;   // Pawn.Mesh, SkeletalMeshComponent.SpaceBases / .SkeletalMesh
} g_off;

static bool ResolveOffsets()
{
    if (g_off.ready) return true;
    g_off.mesh = PropOffset("Engine.Pawn.Mesh");
    g_off.spaceBases = PropOffset("Engine.SkeletalMeshComponent.SpaceBases");
    g_off.skelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    Log("body: Pawn.Mesh +%X, SpaceBases +%X, SkeletalMesh +%X", g_off.mesh, g_off.spaceBases, g_off.skelMesh);
    g_off.ready = g_off.mesh >= 0 && g_off.spaceBases >= 0 && g_off.skelMesh >= 0;
    return g_off.ready;
}

static void LogArrays(uintptr_t skel, uint32_t n)
{
    // RefSkeleton: a TArray in the SkeletalMesh with as many elements as SpaceBases, an FName first
    for (int o = 0x3C; o < 0x1000; o += 4) {
        uint32_t data = ReadU32(skel + o), num = ReadU32(skel + o + 4), max = ReadU32(skel + o + 8);
        if (num != n || max < num || data < 0x10000) continue;
        char b0[64] = "?", b1[64] = "?", b2[64] = "?";
        FNameStr(ReadU32(data), b0, sizeof b0);
        FNameStr(ReadU32(data + 0x40), b1, sizeof b1);
        FNameStr(ReadU32(data + 0x50), b2, sizeof b2);
        Log("body:   SkeletalMesh +%X: array x%u, [0] %s, [1] at 40: %s, at 50: %s", o, num, b0, b1, b2);
    }
}

void BodyDebugSkel()
{
    uintptr_t pawn = CameraFirstPersonPawn();
    if (!pawn) { Log("body: no first-person pawn"); return; }
    if (!ResolveOffsets()) return;
    char nm[256] = "?";
    ObjPath(ObjClass(pawn), nm, sizeof nm);
    Log("body: pawn %08X class %s, Pawn.Mesh +%X", (unsigned)pawn, nm, g_off.mesh);
    uintptr_t smc = FindObject("Engine.SkeletalMeshComponent");
    for (int o = 0; o < 0x1000; o += 4) {
        uintptr_t comp = ReadU32(pawn + o);
        if (comp < 0x10000 || !smc || !IsA(comp, smc)) continue;
        uintptr_t bases = ReadU32(comp + g_off.spaceBases);
        uint32_t n = ReadU32(comp + g_off.spaceBases + 4);
        uintptr_t skel = ReadU32(comp + g_off.skelMesh);
        ObjPath(skel, nm, sizeof nm);
        char cn[128] = "?";
        ObjName(comp, cn, sizeof cn);
        Log("body: pawn +%X: %s %08X, SpaceBases %08X x%u, mesh %s", o, cn, (unsigned)comp, (unsigned)bases, n, nm);
        if (skel && n && n <= 1000) LogArrays(skel, n);
    }
}

// Debug: the objects an object points to (dword-aligned fields), recursing into forms / components / mesh objects.
static bool IsObject(uintptr_t p)
{
    if (p < 0x10000 || (p & 3)) return false;
    bool ok = false;
    uint32_t idx = ReadU32(p + 0x18, &ok) & 0x3FFFF;   // index + 1 (low 18 bits, see engine.cpp)
    return ok && idx && idx <= ObjCount() && ObjAt(idx - 1) == p;
}

static void Refs(uintptr_t o, int bytes, int depth, int indent, uintptr_t* seen, int& nSeen)
{
    for (int k = 0; k < nSeen; k++) if (seen[k] == o) return;
    if (nSeen < 256) seen[nSeen++] = o;
    for (int off = 0x3C; off < bytes; off += 4) {
        uintptr_t r = ReadU32(o + off);
        if (!IsObject(r)) continue;
        char cn[96] = "?", pn[200] = "?";
        ObjName(ObjClass(r), cn, sizeof cn);
        ObjPath(r, pn, sizeof pn);
        if (strstr(cn, "Class") || strstr(cn, "Property") || strstr(cn, "Function")) continue;
        char extra[160] = "";
        if (strstr(cn, "SkeletalMeshComponent") || strstr(cn, "TnMeshPart") || strstr(cn, "MeshComponent")) {
            char mn[120] = "-";
            if (g_off.ready) ObjPath(ReadU32(r + g_off.skelMesh), mn, sizeof mn);
            sprintf_s(extra, " | skelmesh %s, bases x%u", mn, g_off.ready ? ReadU32(r + g_off.spaceBases + 4) : 0);
        }
        Log("refs: %*s+%X %08X %s %s%s", indent * 2, "", off, (unsigned)r, cn, pn, extra);
        bool dive = strstr(cn, "Form") || strstr(cn, "Component") || strstr(cn, "Mesh") || strstr(cn, "Part") ||
                    strstr(cn, "Skel");
        if (depth > 0 && dive) Refs(r, 0x400, depth - 1, indent + 1, seen, nSeen);
    }
}

void BodyDebugRefs(uintptr_t o, int bytes, int depth)
{
    ResolveOffsets();
    if (!o) o = CameraFirstPersonPawn();
    if (!o) { Log("refs: no object"); return; }
    static uintptr_t seen[256];
    int n = 0;
    char pn[200] = "?";
    ObjPath(o, pn, sizeof pn);
    Log("refs: %08X %s", (unsigned)o, pn);
    Refs(o, bytes, depth, 0, seen, n);
}

void BodyDebugBones(uintptr_t skel, int off, int stride)
{
    uint32_t data = ReadU32(skel + off), num = ReadU32(skel + off + 4);
    for (uint32_t i = 0; i < num && i < 1000; i++) {
        uintptr_t b = data + i * stride;
        char s[64] = "?";
        FNameStr(ReadU32(b), s, sizeof s);
        uint32_t f[16];
        for (int k = 0; k < 16; k++) f[k] = ReadU32(b + k * 4);
        Log("bone %u %s | %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X", i, s,
            f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15]);
    }
}

// The game fades robots near the camera (made for its third-person camera; first person sees its own body
// half-transparent). Its own debug switch TnDebugManager.DisablePawnTransparency (bool) turns that off: set while
// first person is on, cleared again after. HmCameraStrategy.PlayerFadeStartDistance / TnCamera.PawnFadeStartDistance
// set to 0 did not help (the fade had already been applied).
void BodyInstallHooks();
// The robot form's own SkeletalMeshComponent (the shared robot skeleton, e.g. TR_Skeletons_p.RB_Iconic_SKEL): the
// body parts (TnMeshPart: Head, Chest, arms, legs) are child components that take its pose.
static volatile uintptr_t g_robotComp;

static uintptr_t FindRobotComp(uintptr_t pawn)
{
    static int formOff = -2;
    static uintptr_t smc;
    if (formOff == -2) {
        formOff = PropOffset("TransGame.TnPawn._RobotForm");
        smc = FindObject("Engine.SkeletalMeshComponent");
        Log("body: TnPawn._RobotForm +%X", formOff);
    }
    if (formOff < 0 || !smc || !g_off.ready) return 0;
    uintptr_t form = ReadU32(pawn + formOff);
    if (!IsObject(form)) return 0;
    for (int o = 0x3C; o < 0x400; o += 4) {
        uintptr_t r = ReadU32(form + o);
        if (IsObject(r) && ObjOuter(r) == form && IsA(r, smc) && ReadU32(r + g_off.spaceBases + 4) > 0) return r;
    }
    return 0;
}

static DWORD WINAPI SolidBodyThread(LPVOID)
{
    int off = -1;
    uint32_t mask = 0;
    uintptr_t cls = 0, mgr = 0;
    bool set = false;
    for (;;) {
        Sleep(100);
        if (off < 0) {
            if (!CameraInGameplay()) continue;
            BodyInstallHooks();   // MinHook is initialised by now (camera.cpp), the engine scan is done
            off = PropOffset("TransGame.TnDebugManager.DisablePawnTransparency", &mask);
            cls = FindObject("TransGame.TnDebugManager");
            Log("body: TnDebugManager.DisablePawnTransparency +%X mask %X", off, mask);
            if (off < 0 || !mask || !cls) { off = -2; Log("body: no pawn transparency switch"); }
        }
        if (off < 0) {
            if (off == -2) return 0;   // (the pose hook stays)
            continue;
        }
        uintptr_t fp = CameraFirstPersonPawn();
        bool want = fp != 0;
        uintptr_t rc = fp ? FindRobotComp(fp) : 0;
        if (rc != g_robotComp) {
            char nm[200] = "-";
            if (rc) ObjPath(rc, nm, sizeof nm);
            Log("body: robot mesh %08X %s", (unsigned)rc, nm);
            g_robotComp = rc;
        }
        if (mgr && ObjClass(mgr) != cls) mgr = 0;   // the level changed: a new manager
        if (!mgr && want) {
            char nm[64];
            for (uint32_t i = 0, n = ObjCount(); i < n && !mgr; i++) {
                uintptr_t o = ObjAt(i);
                if (o && ObjClass(o) == cls && ObjName(o, nm, sizeof nm) && strncmp(nm, "Default__", 9)) mgr = o;
            }
            if (mgr) Log("body: TnDebugManager %08X", (unsigned)mgr);
            else { Sleep(2000); continue; }
            set = false;
        }
        if (!mgr) continue;
        uint32_t v = ReadU32(mgr + off);
        bool on = (v & mask) != 0;
        if (want != on) {
            uint32_t nv = want ? v | mask : v & ~mask;
            WriteProcessMemory(GetCurrentProcess(), (void*)(mgr + off), &nv, 4, nullptr);
            if (want != set) Log("body: own body %s", want ? "solid (pawn transparency off)" : "fades again");
            set = want;
        }
    }
}

void BodyStart()
{
    CloseHandle(CreateThread(nullptr, 0, SolidBodyThread, nullptr, 0, nullptr));
}

// debug `reftable <index> <count>`: the global table of reference skeletons (SkeletalMesh.RefSkeletonIndex /
// RefSkeletonBoneCount point into it) - TArrays in the exe's data whose element <index> holds <count> items.
void BodyDebugRefTable(int index, int count)
{
    uint8_t* exe = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    int hits = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections; s++, sec++) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
        uintptr_t lo = (uintptr_t)exe + sec->VirtualAddress, hi = lo + sec->Misc.VirtualSize;
        static uint32_t buf[0x4000];
        for (uintptr_t a = lo; a < hi; a += sizeof buf - 16) {
            SIZE_T got = 0;
            ReadProcessMemory(GetCurrentProcess(), (void*)a, buf, sizeof buf, &got);
            for (size_t i = 0; i + 3 <= got / 4; i++) {
                uint32_t data = buf[i], num = buf[i + 1], max = buf[i + 2];
                if (data < 0x10000 || num <= (uint32_t)index || num > 100000 || max < num || max > num * 2 + 64) continue;
                for (int st = 12; st <= 0x40; st += 4) {
                    uintptr_t e = data + index * st;
                    uint32_t en = ReadU32(e + 4), em = ReadU32(e + 8);
                    if (en != (uint32_t)count || em < en) continue;
                    uintptr_t bones = ReadU32(e);
                    char b0[64] = "?", b1[64] = "?";
                    FNameStr(ReadU32(bones), b0, sizeof b0);
                    Log("reftable: exe+%X: TArray x%u, stride %X: [%d] = %08X x%u, first %s", (unsigned)(a + i * 4 - (uintptr_t)exe),
                        num, st, index, (unsigned)bones, en, b0);
                    if (++hits > 30) return;
                }
            }
        }
    }
    Log("reftable: %d candidates", hits);
}

// ---------------------------------------------------------------------------------------------
// The pose. SkeletalMeshComponent::ComposeSpaceBases (exe+5C9080, __thiscall(comp), ret 4): LocalAtoms
// (comp+0x274) -> SpaceBases (comp+0x268), both arrays of FBoneAtom (0x20: quat xyzw, pos xyz, scale), parent
// first. The reference skeleton is not in the SkeletalMesh: SkeletalMesh.RefSkeletonIndex (+0x68) indexes a global
// table (exe+1601A60 -> entries of 0x20, TArray<FMeshBone> at +8; exe+4A1D60 is the getter). FMeshBone is 0x30
// bytes: quat +0, pos +0x10, FName +0x20, parent index +0x28, child count +0x2C.
namespace {
const uint32_t kComposeRva = 0x5C9080, kRefTableRva = 0x1601A60;
const int kCompLocalAtoms = 0x274, kMeshRefIndex = 0x68, kBoneSize = 0x30, kBoneParent = 0x28, kBoneName = 0x20;
const int kMaxBones = 400;

struct Skeleton {
    uintptr_t mesh;            // the SkeletalMesh these are for
    int n;
    int parent[kMaxBones];
    char name[kMaxBones][48];
    int hideRoot[kMaxBones];   // the hidden part's top bone (collapsed onto it), -1: shown
} g_sk;

uint8_t* g_exe;

bool ResolveSkeleton(uintptr_t mesh)
{
    if (g_sk.mesh == mesh) return g_sk.n > 0;
    g_sk.mesh = mesh;
    g_sk.n = 0;
    int idx = (int)ReadU32(mesh + kMeshRefIndex);
    uintptr_t table = ReadU32((uintptr_t)g_exe + kRefTableRva);
    if (idx < 0 || !table) return false;
    uintptr_t bones = ReadU32(table + idx * 0x20 + 8);
    int n = (int)ReadU32(table + idx * 0x20 + 12);
    if (!bones || n <= 0 || n > kMaxBones) return false;
    for (int i = 0; i < n; i++) {
        uintptr_t b = bones + i * kBoneSize;
        g_sk.parent[i] = (int)ReadU32(b + kBoneParent);
        if (g_sk.parent[i] >= i) g_sk.parent[i] = -1;
        if (!FNameStr(ReadU32(b + kBoneName), g_sk.name[i], sizeof g_sk.name[i])) strcpy_s(g_sk.name[i], "?");
    }
    g_sk.n = n;
    // hidden in first person: the head (the eyes are inside it) with all its children
    int head = -1;
    for (int i = 0; i < n && head < 0; i++)
        if (strstr(g_sk.name[i], "Head") && !(g_sk.parent[i] >= 0 && strstr(g_sk.name[g_sk.parent[i]], "Head"))) head = i;
    for (int i = 0; i < n; i++) {
        int p = g_sk.parent[i];
        g_sk.hideRoot[i] = i == head ? i : p >= 0 ? g_sk.hideRoot[p] : -1;
    }
    Log("body: head bone %d %s", head, head >= 0 ? g_sk.name[head] : "-");
    char nm[128] = "?";
    ObjPath(mesh, nm, sizeof nm);
    Log("body: skeleton %s, %d bones", nm, n);
    for (int i = 0; i < n; i++) Log("body:   bone %d %s, parent %d", i, g_sk.name[i], g_sk.parent[i]);
    return true;
}

typedef void(__fastcall* PFN_Compose)(void* comp, void* edx, float arg);
PFN_Compose g_origCompose;

// debug `composelog`: the components ComposeSpaceBases runs for (2 s)
volatile DWORD g_composeLogUntil;
uintptr_t g_composeSeen[48];
volatile long g_composeSeenN, g_composeSeenHits[48];

void __fastcall HookCompose(void* comp, void* edx, float arg)
{
    g_origCompose(comp, edx, arg);
    if (g_composeLogUntil && GetTickCount() < g_composeLogUntil) {
        long n = g_composeSeenN, i = 0;
        for (; i < n; i++) if (g_composeSeen[i] == (uintptr_t)comp) break;
        if (i < n) g_composeSeenHits[i]++;
        else if (n < 48) { g_composeSeen[n] = (uintptr_t)comp; g_composeSeenHits[n] = 1; g_composeSeenN = n + 1; }
    }
    if (!g_robotComp || (uintptr_t)comp != g_robotComp || !CameraFirstPersonPawn()) return;
    uintptr_t mesh = ReadU32((uintptr_t)comp + g_off.skelMesh);
    if (!mesh || !ResolveSkeleton(mesh)) return;
    float* a = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
    int n = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
    if (!a || n != g_sk.n) return;
    // FBoneAtom (8 floats): quat xyzw, pos xyz, scale. Hidden parts shrink onto their top bone.
    for (int i = 0; i < n; i++) {
        int r = g_sk.hideRoot[i];
        if (r < 0) continue;
        float* b = a + i * 8;
        const float* t = a + r * 8;
        if (i != r) for (int k = 4; k < 7; k++) b[k] = t[k] + (b[k] - t[k]) * 0.01f;
        b[7] *= 0.01f;
    }
}
}

void BodyDebugComposeLog()
{
    g_composeSeenN = 0;
    g_composeLogUntil = GetTickCount() + 2000;
    Sleep(2200);
    g_composeLogUntil = 0;
    Log("body: ComposeSpaceBases ran for %ld components in 2 s:", g_composeSeenN);
    for (long i = 0; i < g_composeSeenN; i++) {
        uintptr_t c = g_composeSeen[i];
        char pn[200] = "?", mn[120] = "?";
        ObjPath(c, pn, sizeof pn);
        ObjPath(ReadU32(c + g_off.skelMesh), mn, sizeof mn);
        Log("body:   %08X x%ld %s | %s, bases x%u", (unsigned)c, g_composeSeenHits[i], pn, mn, ReadU32(c + g_off.spaceBases + 4));
    }
}

void BodyInstallHooks()
{
    g_exe = (uint8_t*)GetModuleHandleW(nullptr);
    ResolveOffsets();
    // push -1; push <seh handler>; mov eax, fs:[0]; push eax; sub esp, 0x28
    static const uint8_t a[] = { 0x6A, 0xFF, 0x68 }, b[] = { 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x50, 0x83, 0xEC, 0x28 };
    uint8_t* f = g_exe + kComposeRva;
    if (!memcmp(f, a, sizeof a) && !memcmp(f + 7, b, sizeof b) &&
        MH_CreateHook(f, (void*)HookCompose, (void**)&g_origCompose) == MH_OK && MH_EnableHook(f) == MH_OK)
        Log("body: ComposeSpaceBases hooked");
    else
        Log("body: ComposeSpaceBases not found");
}
