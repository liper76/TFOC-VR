// First-person VR body (TWFC-VR's ik.cpp, ported step by step): the player's skeleton after the engine poses it.
// Stage 3: research - `skel` logs the pawn's mesh, its pose (SpaceBases) and the skeleton's bones.
#include "common.h"
#include "vrmath.h"
#include "MinHook.h"
#include <mutex>
#include <ctype.h>

bool g_legsLogFast;  // debug `legslog 1`: TurnBodyToHead's legs-kept line every 200 ms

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

// debug "hidebones lo hi": those bones shrink too (to find what a piece of the mesh hangs on); "showbody n"
static int g_dbgHideLo = -1, g_dbgHideHi = -1;
void BodyDebugHide(int lo, int hi) { g_dbgHideLo = lo; g_dbgHideHi = hi; Log("body: debug hide bones %d..%d", lo, hi); }
// what a hidden bone's parts shrink to. It was 0.01: a chest plate of 100 uu stayed a 1 uu speck where its bone is,
// and in the headset those specks floated under the eyes looking down - "tiny bits left of the body model, on almost
// every character" (the user's item 2 of 2026-11-17). 1e-4: a hundredth of that, under a pixel at any distance.
static float g_hideScale = 1e-4f;
void BodyDebugHideScale(float s) { g_hideScale = s; Log("body: debug hide scale %g", s); }
void BodyDebugShowBody(int v) { g_cfg.showBody = v; Log("body: ShowBody %d", v); }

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
// A cinematic plays its characters as puppets (TnMeshSetActorMAT: a skeletal mesh actor with a MeshSet, e.g.
// TR_OptimusPrime_ROBO_p.CharSkel.RB_OptimusPrime_MESHSET) far from the hidden-away pawn. The player's own puppet is
// the one whose MeshSet comes from the package of the pawn's body parts (the robot form's _MeshAttachments meshes).
static volatile uintptr_t g_playerCharPkg;
// [VR] Headset feedback 2026-11-17, item 19 (every calibration but the weapon's is the character's own): the player's
// character by its package (TR_Vortex_ROBO_p -> "Vortex") - config.cpp reads [Character.<name>], camera.cpp
// [Vehicle.<form>@<name>]. Set by the body thread, read by others.
static std::mutex g_charMutex;
static char g_charName[48];
static int g_charVer;
int BodyCharacterName(char* out, int n)
{
    std::lock_guard<std::mutex> lock(g_charMutex);
    strcpy_s(out, n, g_charName);
    return g_charVer;
}
static void SetCharacterName(const char* pkg)
{
    char s[48] = {};
    if (!_strnicmp(pkg, "TR_", 3)) pkg += 3;
    strncpy_s(s, pkg, _TRUNCATE);
    size_t l = strlen(s);
    if (l > 2 && !_stricmp(s + l - 2, "_p")) s[l -= 2] = 0;
    if (l > 5 && !_stricmp(s + l - 5, "_ROBO")) s[l -= 5] = 0;
    for (char* c = s; *c; c++) if (!isalnum((unsigned char)*c) && *c != '_') *c = '_';   // (an ini section name)
    if (!s[0]) return;
    std::lock_guard<std::mutex> lock(g_charMutex);
    if (!strcmp(s, g_charName)) return;
    strcpy_s(g_charName, s);
    g_charVer++;
    Log("body: the player's character %s - its own calibrations: [Character.%s], [Vehicle.<form>@%s]", s, s, s);
}
static uintptr_t Outermost(uintptr_t o)
{
    for (int k = 0; o && k < 16; k++) {
        uintptr_t p = ObjOuter(o);
        if (!p) return o;
        o = p;
    }
    return o;
}
static uintptr_t PlayerCharPackage(uintptr_t rc)
{
    static int attOff = -2;
    static uintptr_t smc;
    if (attOff == -2) {
        attOff = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
        smc = FindObject("Engine.SkeletalMeshComponent");
        Log("body: TnTransformerForm._MeshAttachments +%X", attOff);
    }
    uintptr_t form = ObjOuter(rc);
    if (attOff <= 0 || !smc || !form) return 0;
    uintptr_t data = ReadU32(form + attOff);
    uint32_t n = ReadU32(form + attOff + 4);
    for (uint32_t i = 0; data && i < n && i < 64; i++) {
        uintptr_t c = ReadU32(data + i * 4);
        if (!IsObject(c) || !IsA(c, smc)) continue;
        uintptr_t m = ReadU32(c + g_off.skelMesh);
        if (IsObject(m)) return Outermost(m);
    }
    return 0;
}

// The vehicle form is its own actor with its own SkeletalMeshComponent (e.g. TnPlaneForm_xxx.SkeletalMeshComponent_xxx),
// not the robot's mesh folded up: TnPawn._CurrentForm while it is not the _RobotForm.
static volatile uintptr_t g_vehComp;
static uintptr_t FindVehicleComp(uintptr_t pawn)
{
    static int curOff = -2, robotOff;
    static uintptr_t smc;
    if (curOff == -2) {
        curOff = PropOffset("TransGame.TnPawn._CurrentForm");
        robotOff = PropOffset("TransGame.TnPawn._RobotForm");
        smc = FindObject("Engine.SkeletalMeshComponent");
    }
    if (curOff <= 0 || robotOff <= 0 || !smc || !g_off.ready || !pawn) return 0;
    uintptr_t form = ReadU32(pawn + curOff);
    if (!IsObject(form) || form == ReadU32(pawn + robotOff)) return 0;
    for (int o = 0x3C; o < 0x400; o += 4) {
        uintptr_t r = ReadU32(form + o);
        if (IsObject(r) && ObjOuter(r) == form && IsA(r, smc) && ReadU32(r + g_off.spaceBases + 4) > 0) return r;
    }
    return 0;
}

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
        {   // a frame hitch (a level streaming in) drops first person for a moment: keep it for 0.7 s, or the body flickers
            static uintptr_t lastFp;
            static DWORD fpAt;
            if (fp) { lastFp = fp; fpAt = GetTickCount(); }
            else if (lastFp && GetTickCount() - fpAt < 700) fp = lastFp;
        }
        bool want = fp != 0;
        uintptr_t pp = fp ? fp : CameraPlayerPawn();   // (a scripted scene: its head is needed before first person)
        uintptr_t rc = pp ? FindRobotComp(pp) : 0;
        {
            uintptr_t vc = fp && WeaponsVehicleForm() ? FindVehicleComp(fp) : 0;
            if (vc != g_vehComp) {
                char nm[200] = "-";
                if (vc) ObjPath(vc, nm, sizeof nm);
                Log("body: vehicle mesh %08X %s", (unsigned)vc, nm);
                g_vehComp = vc;
            }
        }
        if (rc != g_robotComp) {
            char nm[200] = "-";
            if (rc) ObjPath(rc, nm, sizeof nm);
            Log("body: robot mesh %08X %s", (unsigned)rc, nm);
            g_robotComp = rc;
            uintptr_t pkg = rc ? PlayerCharPackage(rc) : 0;
            if (pkg && pkg != g_playerCharPkg) {
                ObjName(pkg, nm, sizeof nm);
                Log("body: the player's character package %s (its cinematic puppet gives the eyes)", nm);
                g_playerCharPkg = pkg;
                SetCharacterName(nm);
            }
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
// [VR] the walking lag (user, 2026-11-15: the hands trail the view while walking with the stick). When the pose is
// composed (ComposeSpaceBases) the pawn has moved already but the robot's LocalToWorld is still the last frame's:
// measured in MockXR, the component trails the pawn by exactly that frame's step there and matches it again by the
// time the frame is drawn. The IK put the hand targets into component space through that stale frame, so the hands
// were drawn a frame's step (and turn) off the view, jumping with the uneven steps. BodyCompFrameNow gives the frame
// as it will be drawn: the one drawn last, moved and turned as the pawn has since - only while the component still
// holds that drawn frame (once the game has updated it, it is right as it is).
static struct { uintptr_t comp; float l2w[16], loc[3]; int yaw; bool ok; } g_drawnFrame;
static float g_foreseenPos[3], g_staleComposePos[3];
static float g_gripWorld[2][3];   // the IK's grip targets in the world (debug drawlog)
static uintptr_t g_foreseenComp;
// the last compose's frame (the walk check): 0 foreseen, 1 no frame drawn yet, 2 another component, 3 no pawn, 4 the
// component's frame already new (the game updated it), 5 a teleport
static int g_foresight = 1;
static const char* const kForesight[] = { "foreseen", "no drawn frame", "another component", "no pawn", "already new", "a teleport" };
static bool ReadPawnPlace(uintptr_t pawn, float loc[3], int* yaw)
{
    static int locOff = PropOffset("Engine.Actor.Location"), rotOff = PropOffset("Engine.Actor.Rotation");
    if (locOff <= 0 || rotOff <= 0 || !pawn) return false;
    for (int i = 0; i < 3; i++) { uint32_t u = ReadU32(pawn + locOff + i * 4); memcpy(&loc[i], &u, 4); }
    *yaw = (int)(ReadU32(pawn + rotOff + 4) & 0xFFFF);
    return isfinite(loc[0]) && isfinite(loc[1]) && isfinite(loc[2]);
}
static void BodyCompFrameNow(uintptr_t comp, float l2w[16])
{
    memcpy(g_staleComposePos, l2w + 12, sizeof g_staleComposePos);
    g_foreseenComp = comp;
    float loc[3];
    int yaw;
    g_foresight = !g_drawnFrame.ok ? 1 : comp != g_drawnFrame.comp ? 2 : 3;
    if (!g_drawnFrame.ok || comp != g_drawnFrame.comp || !ReadPawnPlace(CameraFirstPersonPawn(), loc, &yaw)) goto done;
    g_foresight = 4;
    for (int i = 0; i < 15; i++)
        if (fabsf(l2w[i] - g_drawnFrame.l2w[i]) > 1e-3f) goto done;
    g_foresight = 5;
    {
        float d[3] = { loc[0] - g_drawnFrame.loc[0], loc[1] - g_drawnFrame.loc[1], loc[2] - g_drawnFrame.loc[2] };
        if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 200.0f * 200.0f) goto done;   // a teleport or a respawn: no guess
        g_foresight = 0;
        float t = (float)(short)(uint16_t)(yaw - g_drawnFrame.yaw) * (6.2831853f / 65536.0f);
        float c = cosf(t), s = sinf(t);
        auto turn = [c, s](float* v) { float x = v[0], y = v[1]; v[0] = x * c - y * s; v[1] = x * s + y * c; };
        turn(l2w); turn(l2w + 4); turn(l2w + 8);   // (FMatrix rows are the axes; the turn is about the world's up)
        float p[3] = { l2w[12] - g_drawnFrame.loc[0], l2w[13] - g_drawnFrame.loc[1], l2w[14] - g_drawnFrame.loc[2] };
        turn(p);
        for (int i = 0; i < 3; i++) l2w[12 + i] = loc[i] + p[i];
    }
done:
    memcpy(g_foreseenPos, l2w + 12, sizeof g_foreseenPos);
}
// at the draw (camera.cpp HookViewportDraw, once a frame): the frame the robot is drawn with, and how well the pose foresaw it
static struct { uintptr_t comp; float l2w[16], loc[3]; int yaw; bool ok; } g_vehDrawn;
void BodyNoteDrawn(uintptr_t pawn)
{
    static int l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    {
        uintptr_t vc = g_vehComp;
        g_vehDrawn.ok = false;
        if (l2wOff > 0 && vc && ReadPawnPlace(pawn, g_vehDrawn.loc, &g_vehDrawn.yaw)) {
            for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(vc + l2wOff + i * 4); memcpy(&g_vehDrawn.l2w[i], &u, 4); }
            g_vehDrawn.comp = vc;
            g_vehDrawn.ok = true;
        }
    }
    uintptr_t comp = g_robotComp;
    g_drawnFrame.ok = false;
    if (l2wOff <= 0 || !comp || !ReadPawnPlace(pawn, g_drawnFrame.loc, &g_drawnFrame.yaw)) { g_foreseenComp = 0; return; }
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&g_drawnFrame.l2w[i], &u, 4); }
    g_drawnFrame.comp = comp;
    g_drawnFrame.ok = true;
    if (g_foreseenComp == comp) {
        auto dist = [](const float* a, const float* b) {
            return sqrtf((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
        };
        float off = dist(g_foreseenPos, g_drawnFrame.l2w + 12), stale = dist(g_staleComposePos, g_drawnFrame.l2w + 12);
        static DWORD told;
        static int lines;
        if ((stale > 0.5f || off > 0.5f) && GetTickCount() - told > (lines < 30 ? 1000u : 30000u)) {
            told = GetTickCount();
            lines++;
            Log("body: the drawn frame: the pose's frame %.2f off it (the game's own was %.1f off)", off, stale);
        }
    }
    g_foreseenComp = 0;
}
namespace {
const uint32_t kComposeRva = 0x5C9080, kRefTableRva = 0x1601A60;
const int kCompLocalAtoms = 0x274, kMeshRefIndex = 0x68, kBoneSize = 0x30, kBoneParent = 0x28, kBoneName = 0x20;
const int kMaxBones = 400;

struct Skeleton {
    uintptr_t mesh;            // the SkeletalMesh these are for
    int n;
    int parent[kMaxBones];
    char name[kMaxBones][48];
    int head;                  // the head bone (-1: none)
    int yawBone;               // the pelvis: a turn inside an animation shows on it (scenes follow it)
    int hideRoot[kMaxBones];   // the hidden part's top bone (collapsed onto it), -1: shown
    uint8_t group[kMaxBones];   // 1 = torso (hidden unless ShowBody=2), 2 = waist (hidden with ShowBody=0)
    int legRoot[kMaxBones];     // the thigh a leg bone hangs on (hidden with ShowBody=0), -1: none
    float ref[kMaxBones][7];    // the reference (bind) pose, relative to the parent: quat xyzw, pos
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
        for (int k = 0; k < 7; k++) { uint32_t u = ReadU32(b + (k < 4 ? k * 4 : 0x10 + (k - 4) * 4)); memcpy(&g_sk.ref[i][k], &u, 4); }
    }
    g_sk.n = n;
    // hidden in first person: the head (the eyes are inside it) with all its children
    int head = -1;
    for (int i = 0; i < n && head < 0; i++)
        if (strstr(g_sk.name[i], "Head") && !(g_sk.parent[i] >= 0 && strstr(g_sk.name[g_sk.parent[i]], "Head"))) head = i;
    g_sk.head = head;
    g_sk.yawBone = n > 1 ? 1 : 0;
    for (int i = 0; i < n; i++) if (strstr(g_sk.name[i], "Spine00_Hips")) { g_sk.yawBone = i; break; }
    for (int i = 0; i < n; i++) {
        int p = g_sk.parent[i];
        g_sk.hideRoot[i] = i == head ? i : p >= 0 ? g_sk.hideRoot[p] : -1;
    }
    // (the shoulders stay: without them the arms grew out of nothing). The shoulder pads on the clavicles go with
    // the torso: they stand up beside the eyes and filled a quarter of the view (turning them with the arm, as
    // TWFC-VR does, swung them further in front)
    static const char* torso[] = { "C_Spine02", "C_Spine03", "Lumbar02Robo", "ClavRobo", "PadRobo" };
    static const char* waist[] = { "C_Spine01", "HipsRobo", "Lumbar01Robo" };
    int ng[3] = {};
    for (int i = 0; i < n; i++) {
        g_sk.group[i] = 0;
        for (auto t : torso) if (strstr(g_sk.name[i], t)) g_sk.group[i] = 1;
        for (auto t : waist) if (strstr(g_sk.name[i], t)) g_sk.group[i] = 2;
        int p = g_sk.parent[i];
        g_sk.legRoot[i] = strstr(g_sk.name[i], "Leg01_Thigh") ? i : p >= 0 ? g_sk.legRoot[p] : -1;
        ng[g_sk.group[i]]++;
        if (g_sk.legRoot[i] == i) ng[0] += 1000;
    }
    Log("body: head bone %d %s; %d torso bones, %d waist bones, %d legs", head, head >= 0 ? g_sk.name[head] : "-", ng[1], ng[2],
        ng[0] / 1000);
    char nm[128] = "?";
    ObjPath(mesh, nm, sizeof nm);
    Log("body: skeleton %s, %d bones", nm, n);
    for (int i = 0; i < n; i++) Log("body:   bone %d %s, parent %d", i, g_sk.name[i], g_sk.parent[i]);
    return true;
}

// ---- the arms follow the controllers (TWFC-VR's ik.cpp, simplified) ----
// Per arm: the hand bone goes where the controller grip is, the elbow bends down, out and back, the shoulder and
// the forearm turn to reach it. Every change is a rigid turn of a bone with all its children (armour, fingers, the
// weapon bone), so the body parts and the gun attached to them follow.
struct Arm { int clav, shoulder, elbow, hand, weapon, finger, thumb; };
Arm g_arm[2];                // 0 left, 1 right (-1: not in this skeleton)
Mat3 g_weaponMap;            // the right weapon bone's axes in the controller's frame (calibrated from the aim pose)
bool g_weaponMapOk;
uintptr_t g_ikMesh;          // the skeleton the arms were found for

Vec3 V3(const float* f) { return { f[0], f[1], f[2] }; }
Vec3 Add(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
Vec3 Sub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
Vec3 Scl(Vec3 a, float k) { return { a.x * k, a.y * k, a.z * k }; }
float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Cross(Vec3 a, Vec3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
float Len(Vec3 a) { return sqrtf(Dot(a, a)); }
Vec3 Nrm(Vec3 a) { float l = Len(a); return l > 1e-6f ? Scl(a, 1.0f / l) : Vec3{ 1, 0, 0 }; }
Mat3 Tr(const Mat3& a) { Mat3 r; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) r.m[i][j] = a.m[j][i]; return r; }
Mat3 FromCols(Vec3 x, Vec3 y, Vec3 z)
{
    Mat3 r;
    r.m[0][0] = x.x; r.m[1][0] = x.y; r.m[2][0] = x.z;
    r.m[0][1] = y.x; r.m[1][1] = y.y; r.m[2][1] = y.z;
    r.m[0][2] = z.x; r.m[1][2] = z.y; r.m[2][2] = z.z;
    return r;
}
// an orthonormal frame: x along `x`, y towards `yHint`
Mat3 Frame(Vec3 x, Vec3 yHint)
{
    x = Nrm(x);
    Vec3 y = Nrm(Sub(yHint, Scl(x, Dot(yHint, x))));
    return FromCols(x, y, Cross(x, y));
}
Mat3 RotFromTo(Vec3 a, Vec3 b)
{
    a = Nrm(a); b = Nrm(b);
    Vec3 v = Cross(a, b);
    float c = Dot(a, b), s = Len(v);
    if (s < 1e-6f) { Mat3 r = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } }; return r; }   // (no half turns here)
    Vec3 k = Scl(v, 1.0f / s);
    float t = 1 - c;
    Mat3 r = { { { c + k.x * k.x * t, k.x * k.y * t - k.z * s, k.x * k.z * t + k.y * s },
                 { k.y * k.x * t + k.z * s, c + k.y * k.y * t, k.y * k.z * t - k.x * s },
                 { k.z * k.x * t - k.y * s, k.z * k.y * t + k.x * s, c + k.z * k.z * t } } };
    return r;
}
// FBoneAtom quat (x y z w): UE3's FQuat gives the same axes as QuatToMat's columns
Mat3 BoneRot(const float* b) { return QuatToMat(b[0], b[1], b[2], b[3]); }
void SetBoneRot(float* b, const Mat3& m)
{
    float tr = m.m[0][0] + m.m[1][1] + m.m[2][2], x, y, z, w;
    if (tr > 0) {
        float s = sqrtf(tr + 1.0f) * 2;
        w = 0.25f * s; x = (m.m[2][1] - m.m[1][2]) / s; y = (m.m[0][2] - m.m[2][0]) / s; z = (m.m[1][0] - m.m[0][1]) / s;
    } else if (m.m[0][0] > m.m[1][1] && m.m[0][0] > m.m[2][2]) {
        float s = sqrtf(1.0f + m.m[0][0] - m.m[1][1] - m.m[2][2]) * 2;
        w = (m.m[2][1] - m.m[1][2]) / s; x = 0.25f * s; y = (m.m[0][1] + m.m[1][0]) / s; z = (m.m[0][2] + m.m[2][0]) / s;
    } else if (m.m[1][1] > m.m[2][2]) {
        float s = sqrtf(1.0f + m.m[1][1] - m.m[0][0] - m.m[2][2]) * 2;
        w = (m.m[0][2] - m.m[2][0]) / s; x = (m.m[0][1] + m.m[1][0]) / s; y = 0.25f * s; z = (m.m[1][2] + m.m[2][1]) / s;
    } else {
        float s = sqrtf(1.0f + m.m[2][2] - m.m[0][0] - m.m[1][1]) * 2;
        w = (m.m[1][0] - m.m[0][1]) / s; x = (m.m[0][2] + m.m[2][0]) / s; y = (m.m[1][2] + m.m[2][1]) / s; z = 0.25f * s;
    }
    float l = sqrtf(x * x + y * y + z * z + w * w);
    b[0] = x / l; b[1] = y / l; b[2] = z / l; b[3] = w / l;
}

bool IsUnder(int i, int root)
{
    for (; i >= 0; i = g_sk.parent[i]) if (i == root) return true;
    return false;
}

// bone `root` gets rotation `rot` at `pos`; its children keep their place on it
void MoveSubtree(float* a, int n, int root, const Mat3& rot, Vec3 pos)
{
    float* r = a + root * 8;
    Vec3 p0 = V3(r + 4);
    Mat3 d = Mul(rot, Tr(BoneRot(r)));
    for (int i = root; i < n; i++) {
        if (!IsUnder(i, root)) continue;
        float* b = a + i * 8;
        Vec3 p = Add(pos, Mul(d, Sub(V3(b + 4), p0)));
        SetBoneRot(b, Mul(d, BoneRot(b)));
        b[4] = p.x; b[5] = p.y; b[6] = p.z;
    }
}

int FindBone(const char* name)
{
    for (int i = 0; i < g_sk.n; i++) if (!strcmp(g_sk.name[i], name)) return i;
    return -1;
}

void FindArms(uintptr_t mesh)
{
    if (g_ikMesh == mesh) return;
    g_ikMesh = mesh;
    g_weaponMapOk = false;
    const char* sideName[2] = { "L", "R" };
    for (int s = 0; s < 2; s++) {
        char b[64];
        Arm& a = g_arm[s];
        sprintf_s(b, "%s_Arm01_Clav_XB", sideName[s]);          a.clav = FindBone(b);
        sprintf_s(b, "%s_Arm02_Shoulder_XB", sideName[s]);      a.shoulder = FindBone(b);
        sprintf_s(b, "%s_Arm03_Elbow_XB", sideName[s]);         a.elbow = FindBone(b);
        sprintf_s(b, "%s_Arm04_Hand_XB", sideName[s]);          a.hand = FindBone(b);
        sprintf_s(b, "%s_Weapon01_Wpn_XW", sideName[s]);        a.weapon = FindBone(b);
        sprintf_s(b, "%s_Finger03_Middle01_XL2", sideName[s]);  a.finger = FindBone(b);
        sprintf_s(b, "%s_Finger01_Thumb01_XL2", sideName[s]);   a.thumb = FindBone(b);
        Log("body: %s arm: clavicle %d shoulder %d elbow %d hand %d weapon %d finger %d thumb %d", sideName[s], a.clav,
            a.shoulder, a.elbow, a.hand, a.weapon, a.finger, a.thumb);
    }
}

struct CompFrame { Mat3 rot; float scale; Vec3 pos; };   // component -> world

Vec3 ToComp(const CompFrame& c, Vec3 w) { return Scl(Mul(Tr(c.rot), Sub(w, c.pos)), 1.0f / c.scale); }
Vec3 DirToComp(const CompFrame& c, Vec3 d) { return Mul(Tr(c.rot), d); }

// Two-bone solve of arm `s` to the hand pose (handRot at T), component space. `fwd`: the controller's forward,
// `up`: world up, `out`: away from the body on this side. k1 / k2: the sizes SizeLimbs gives the upper arm and the
// forearm afterwards (about the shoulder and the elbow): the arm is solved with those shorter lengths, so the thinner
// arm still joins at the elbow and the wrist. (Solved at full length and shrunk about each segment's middle, it left
// a gap at every joint.) A reach longer than the arm takes the whole arm along, off the shoulder - the one joint out
// of sight in first person - instead of leaving the hand behind.
bool g_armSolved[2];
bool g_armFitOn[2];   // ArmFit this frame: the arm solved at g_armFit times the robot's length (SizeLimbs sizes it so)
float g_armFit[2];
float g_bodyTurn;  // TurnBodyToHead's turn of the skeleton this frame (world yaw, UU)
void SolveArm(float* a, int n, int s, const Mat3& handRot, Vec3 T, Vec3 fwd, Vec3 up, Vec3 out, float k1, float k2)
{
    const Arm& A = g_arm[s];
    Vec3 S = V3(a + A.shoulder * 8 + 4), E0 = V3(a + A.elbow * 8 + 4), W0 = V3(a + A.hand * 8 + 4);
    float l1 = Len(Sub(E0, S)) * k1, l2 = Len(Sub(W0, E0)) * k2;
    if (l1 < 1e-3f || l2 < 1e-3f) return;
    Vec3 toT = Sub(T, S);
    Vec3 dir = Nrm(toT);
    const float reach = (l1 + l2) * 0.999f;
    Vec3 S2 = S;
    if (Len(toT) > reach) S2 = Add(S, Scl(dir, Len(toT) - reach));
    float dist = fminf(fmaxf(Len(Sub(T, S2)), fabsf(l1 - l2) + 0.5f), reach);
    // pole: like a human elbow - behind the hand along the forearm, down, and out to the side
    Vec3 pole = Nrm(Add(Add(Scl(fwd, -0.6f), Scl(up, -0.8f)), Scl(out, 0.5f)));
    Vec3 perp = Sub(pole, Scl(dir, Dot(pole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(out, Scl(dir, Dot(out, dir)));
    perp = Nrm(perp);
    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    float sinA = sqrtf(1.0f - cosA * cosA);
    Vec3 E = Add(S2, Scl(Add(Scl(dir, cosA), Scl(perp, sinA)), l1));
    // the upper arm turned onto the shoulder-elbow line, the forearm from the elbow onto the hand
    MoveSubtree(a, n, A.shoulder, Mul(RotFromTo(Sub(E0, S), Sub(E, S2)), BoneRot(a + A.shoulder * 8)), S2);
    Vec3 E1 = V3(a + A.elbow * 8 + 4), W1 = V3(a + A.hand * 8 + 4);   // (as the upper arm's turn left them)
    MoveSubtree(a, n, A.elbow, Mul(RotFromTo(Sub(W1, E1), Sub(T, E)), BoneRot(a + A.elbow * 8)), E);
    // the hand: the controller's orientation, at the target
    MoveSubtree(a, n, A.hand, handRot, T);
    g_armSolved[s] = true;
}

static void SafeNames(uint32_t obj, uint32_t fname, char* nm, int nn, char* b, int bnn)
{
    __try {
        if (obj) ObjPath(obj, nm, nn);
        FNameStr(fname, b, bnn);
    } __except (EXCEPTION_EXECUTE_HANDLER) { strcpy_s(nm, nn, "(bad)"); }
}

// The pose's arms on the controllers. Called after the engine posed the robot (ComposeSpaceBases).
// The gun's size: its meshes (HmWeapon._WeaponMeshes, actors whose mesh components hang on the arm) drawn at
// WeaponScale, shrunk to nothing for the wheel's empty hand; their sizes go back when the gun changes.
struct Shrunk { uintptr_t comp; uint32_t scale; };
Shrunk g_shrunk[16];
int g_shrunkN;
uintptr_t g_gunActor[8];   // the gun's mesh actors (diagnostics)
int g_gunActorN;

// The held gun's mesh components: HmWeapon._WeaponMeshes holds TnWeaponMesh objects (not actors), each drawing its
// HmAnimatedMesh (HmWeaponMesh.AnimatedMesh, skinned on the robot's own bones through UseParentAnimComponent)
static uintptr_t g_poseWeapon;   // the gun in hand as the last pose saw it (debug drawlog)
int GunMeshComps(uintptr_t weapon, uintptr_t* out, int max)
{
    static int meshesOff = -2, animOff, meshOff;
    if (meshesOff == -2) {
        meshesOff = PropOffset("HM_Engine.HmWeapon._WeaponMeshes");
        animOff = PropOffset("HM_Engine.HmWeaponMesh.AnimatedMesh");
        meshOff = PropOffset("HM_Engine.HmAnimatedMesh.Mesh");   // HmAnimatedMesh is a wrapper: its Mesh is the component
        Log("body: HmWeapon._WeaponMeshes +%X, HmWeaponMesh.AnimatedMesh +%X, HmAnimatedMesh.Mesh +%X", meshesOff, animOff, meshOff);
    }
    if (!weapon || meshesOff <= 0 || animOff <= 0 || meshOff <= 0) return 0;
    uint32_t arr = ReadU32(weapon + meshesOff), num = ReadU32(weapon + meshesOff + 4);
    int n = 0;
    for (uint32_t m = 0; m < num && m < 8 && n < max; m++) {
        uintptr_t wm = ReadU32(arr + m * 4);
        uintptr_t a = wm && IsObject(wm) ? ReadU32(wm + animOff) : 0;
        uintptr_t c = a && IsObject(a) ? ReadU32(a + meshOff) : 0;
        if (c && IsObject(c)) out[n++] = c;
    }
    return n;
}

void RestoreGun()
{
    static int scaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
    for (int i = 0; i < g_shrunkN; i++)
        if (scaleOff > 0 && ReadU32(g_shrunk[i].comp)) *(uint32_t*)(g_shrunk[i].comp + scaleOff) = g_shrunk[i].scale;
    if (g_shrunkN) Log("body: the gun back at its own size (%d meshes)", g_shrunkN);
    g_shrunkN = 0;
}

void SizeGun(uintptr_t weapon, float k)
{
    static uintptr_t hidden;
    bool own = fabsf(k - 1.0f) < 1e-3f;
    if (own || weapon != hidden) { RestoreGun(); hidden = 0; }
    if (own || !weapon) return;
    static int meshesOff = -2, compsOff, scaleOff;
    if (meshesOff == -2) {
        meshesOff = PropOffset("HM_Engine.HmWeapon._WeaponMeshes");
        compsOff = PropOffset("Engine.Actor.Components");
        scaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
        Log("body: HmWeapon._WeaponMeshes +%X, Actor.Components +%X, PrimitiveComponent.Scale +%X", meshesOff, compsOff, scaleOff);
    }
    if (meshesOff <= 0 || compsOff <= 0 || scaleOff <= 0) return;
    static DWORD collectedAt;
    if (hidden != weapon || (!g_shrunkN && GetTickCount() - collectedAt > 1000)) {   // collect the gun's mesh components
        // (again while there are none: a gun first seen at the level's start has no meshes yet)
        RestoreGun();
        hidden = weapon;
        collectedAt = GetTickCount();
        uintptr_t comps[16];
        int nc = GunMeshComps(weapon, comps, 16);
        g_gunActorN = 0;
        for (int c = 0; c < nc && g_shrunkN < 16; c++) g_shrunk[g_shrunkN++] = { comps[c], ReadU32(comps[c] + scaleOff) };
        if (g_shrunkN) Log("body: the gun's %d meshes resized (%d mesh actors)", g_shrunkN, g_gunActorN);
    }
    for (int i = 0; i < g_shrunkN; i++) {
        float f;
        memcpy(&f, &g_shrunk[i].scale, 4);
        f *= k;
        memcpy((void*)(g_shrunk[i].comp + scaleOff), &f, 4);
    }
}

// debug `gunskel`: the held gun's mesh components - their skeleton's bones (names: which robot bones the gun takes
// through UseParentAnimComponent), their own SpaceBases, scale and LocalToWorld origin
void GunSkelLog(uintptr_t weapon)
{
    static int scaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
    uintptr_t comps[16];
    int nc = GunMeshComps(weapon, comps, 16);
    Log("gunskel: weapon %08X, %d gun meshes", (unsigned)weapon, nc);
    for (int i = 0; i < nc; i++) {
        uintptr_t c = comps[i];
        char cn[128] = "?", mn[200] = "?";
        ObjName(c, cn, sizeof cn);
        uintptr_t mesh = g_off.skelMesh > 0 ? ReadU32(c + g_off.skelMesh) : 0;
        if (mesh) ObjPath(mesh, mn, sizeof mn);
        uintptr_t sb = g_off.spaceBases > 0 ? ReadU32(c + g_off.spaceBases) : 0;
        int sn = g_off.spaceBases > 0 ? (int)ReadU32(c + g_off.spaceBases + 4) : 0;
        float sc = 0, l2w[16];
        if (scaleOff > 0) memcpy(&sc, (void*)(c + scaleOff), 4);
        memcpy(l2w, (void*)(c + 0x50), sizeof l2w);
        Log("gunskel: [%d] %s %08X mesh %s, Scale %.3f, SpaceBases %08X x%d, L2W row0 %.3f %.3f %.3f origin %.1f %.1f %.1f",
            i, cn, (unsigned)c, mn, sc, (unsigned)sb, sn, l2w[0], l2w[1], l2w[2], l2w[12], l2w[13], l2w[14]);
        if (!mesh) continue;
        int idx = (int)ReadU32(mesh + kMeshRefIndex);
        uintptr_t table = ReadU32((uintptr_t)g_exe + kRefTableRva);
        if (idx < 0 || !table) continue;
        uintptr_t bones = ReadU32(table + idx * 0x20 + 8);
        int n = (int)ReadU32(table + idx * 0x20 + 12);
        for (int b = 0; b < n && b < 200; b++) {
            char s[64] = "?";
            FNameStr(ReadU32(bones + b * kBoneSize + kBoneName), s, sizeof s);
            int par = (int)ReadU32(bones + b * kBoneSize + kBoneParent);
            float p[3] = {}, k = 0;
            if (sb && b < sn) { memcpy(p, (void*)(sb + b * 0x20 + 16), 12); memcpy(&k, (void*)(sb + b * 0x20 + 28), 4); }
            Log("gunskel:   bone %d %s, parent %d, space pos %.1f %.1f %.1f scale %.3f", b, s, par, p[0], p[1], p[2], k);
        }
    }
}

// ---- fingers (TWFC-VR's PoseFingers): a free hand's fingers follow the ones on the controller ----
// From the reference pose (an open hand, relative to the hand bone), each finger laid straight along the hand and
// bent towards the palm (the palm side: where the thumb sits) by curl[] (0..1: index, middle, ring, thumb).
int g_fingerBone[2][4][2];   // [side][index, middle, ring, thumb][base, tip], -1: none
uintptr_t g_fingerMesh;

Mat3 AxisAngle(Vec3 k, float ang)
{
    float c = cosf(ang), s = sinf(ang), t = 1.0f - c;
    Mat3 r;
    r.m[0][0] = c + t * k.x * k.x;       r.m[0][1] = t * k.x * k.y - s * k.z; r.m[0][2] = t * k.x * k.z + s * k.y;
    r.m[1][0] = t * k.x * k.y + s * k.z; r.m[1][1] = c + t * k.y * k.y;       r.m[1][2] = t * k.y * k.z - s * k.x;
    r.m[2][0] = t * k.x * k.z - s * k.y; r.m[2][1] = t * k.y * k.z + s * k.x; r.m[2][2] = c + t * k.z * k.z;
    return r;
}

Mat3 RefRot(int i) { return QuatToMat(g_sk.ref[i][0], g_sk.ref[i][1], g_sk.ref[i][2], g_sk.ref[i][3]); }
Vec3 RefPos(int i) { return { g_sk.ref[i][4], g_sk.ref[i][5], g_sk.ref[i][6] }; }

// A bone in the bind pose, component space (the parents' reference poses composed)
static void BindPose(int b, Mat3& r, Vec3& p)
{
    int chain[64], k = 0;
    for (int i = b; i >= 0 && k < 64; i = g_sk.parent[i]) chain[k++] = i;
    r = Mat3{ { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
    p = { 0, 0, 0 };
    while (k-- > 0) { int i = chain[k]; p = Add(p, Mul(r, RefPos(i))); r = Mul(r, RefRot(i)); }
}

// The face (camera.cpp: a first-person scene sees from it and turns with it - user, 2026-11-16: "in some scenes the
// camera's direction does not match the position and direction of the character's head"): the eyes are the eyelid
// bones' middle; the face's forward is the line from the left eyelids to the right ones x up (a nod leaves it), held
// in the head bone's frame from the bind pose. (R_ is the robot's right: the arms' R_ bones are the right arm.)
struct FaceBind { uintptr_t mesh; bool ok; Vec3 right, fwd; int eye[8]; int eyes; };
static FaceBind g_faceBind;
static void ResolveFace()
{
    if (g_faceBind.mesh == g_sk.mesh) return;
    g_faceBind = {};
    g_faceBind.mesh = g_sk.mesh;
    int h = g_sk.head;
    if (h < 0) return;
    Vec3 side[2] = {};
    int ns[2] = {};
    for (int i = 0; i < g_sk.n && g_faceBind.eyes < 8; i++) {
        if (!strstr(g_sk.name[i], "Eyelid")) continue;
        bool under = false;
        for (int p = g_sk.parent[i]; p >= 0; p = g_sk.parent[p]) if (p == h) { under = true; break; }
        int s = g_sk.name[i][0] == 'R' ? 1 : g_sk.name[i][0] == 'L' ? 0 : -1;
        if (!under || s < 0) continue;
        Mat3 r;
        Vec3 p;
        BindPose(i, r, p);
        side[s] = Add(side[s], p);
        ns[s]++;
        g_faceBind.eye[g_faceBind.eyes++] = i;
    }
    if (!ns[0] || !ns[1]) { Log("body: no eyelid bones under the head - a scene's eyes from the head bone, its facing from the body"); return; }
    Vec3 L = Scl(side[0], 1.0f / ns[0]), R = Scl(side[1], 1.0f / ns[1]);
    Vec3 right = Sub(R, L);
    right.z = 0.0f;
    if (Len(right) < 0.5f) { Log("body: the eyelids are not side by side - a scene's facing from the body"); return; }
    right = Nrm(right);
    Mat3 hr;
    Vec3 hp;
    BindPose(h, hr, hp);
    Vec3 fwd = Cross(right, Vec3{ 0, 0, 1 });   // (X forward, Y right, Z up)
    g_faceBind.right = Mul(Tr(hr), right);
    g_faceBind.fwd = Mul(Tr(hr), fwd);
    g_faceBind.ok = true;
    Vec3 mid = Sub(Scl(Add(L, R), 0.5f), hp);
    Log("body: the face: %d eyelid bones, the eyes %.1f forward %.1f up from the head bone (bind pose), %.1f apart", g_faceBind.eyes,
        Dot(mid, fwd), mid.z, Len(Sub(R, L)));
}

// the eyes and the face's forward (flat, unit) in the world, from a posed component (m: its LocalToWorld)
static bool FaceWorld(const float* a, int n, const float m[16], float eye[3], float fwd[3])
{
    ResolveFace();
    int h = g_sk.head;
    if (!g_faceBind.ok || h < 0 || h >= n) return false;
    Mat3 cr = FromCols(Nrm(Vec3{ m[0], m[1], m[2] }), Nrm(Vec3{ m[4], m[5], m[6] }), Nrm(Vec3{ m[8], m[9], m[10] }));
    Mat3 hw = Mul(cr, BoneRot(a + h * 8));
    Vec3 r = Mul(hw, g_faceBind.right), f = Mul(hw, g_faceBind.fwd);
    Vec3 fl = { r.y, -r.x, 0.0f };   // (right x up: a nod does not turn it)
    if (fl.x * fl.x + fl.y * fl.y < 0.09f) fl = { f.x, f.y, 0.0f };   // (the head rolled onto its side: the nose)
    if (fl.x * fl.x + fl.y * fl.y < 0.01f) return false;
    fl = Nrm(fl);
    Vec3 e = { 0, 0, 0 };
    for (int k = 0; k < g_faceBind.eyes; k++) {
        int b = g_faceBind.eye[k];
        if (b >= n) return false;
        const float* p = a + b * 8 + 4;
        e = Add(e, Vec3{ p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12], p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13],
                         p[0] * m[2] + p[1] * m[6] + p[2] * m[10] + m[14] });
    }
    e = Scl(e, 1.0f / g_faceBind.eyes);
    eye[0] = e.x; eye[1] = e.y; eye[2] = e.z;
    fwd[0] = fl.x; fwd[1] = fl.y; fwd[2] = 0.0f;
    return true;
}

void FindFingers()
{
    if (g_fingerMesh == g_sk.mesh) return;
    g_fingerMesh = g_sk.mesh;
    const char* sideName[2] = { "L", "R" };
    const char* fname[4] = { "Finger02_Index", "Finger03_Middle", "Finger04_Ring", "Finger01_Thumb" };
    for (int s = 0; s < 2; s++)
        for (int f = 0; f < 4; f++)
            for (int j = 0; j < 2; j++) {
                char b[64];
                sprintf_s(b, "%s_%s%02d_XL2", sideName[s], fname[f], j + 1);
                g_fingerBone[s][f][j] = FindBone(b);
            }
    Log("body: fingers L %d %d %d %d, R %d %d %d %d", g_fingerBone[0][0][0], g_fingerBone[0][1][0], g_fingerBone[0][2][0],
        g_fingerBone[0][3][0], g_fingerBone[1][0][0], g_fingerBone[1][1][0], g_fingerBone[1][2][0], g_fingerBone[1][3][0]);
}

void PoseFingers(float* a, int n, int s, const float curl[4])
{
    FindFingers();
    int hand = g_arm[s].hand;
    const auto& fb = g_fingerBone[s];
    if (hand < 0) return;
    for (int f = 0; f < 4; f++) if (fb[f][0] < 0 || g_sk.parent[fb[f][0]] != hand) return;
    Vec3 along = Nrm(RefPos(fb[1][0]));
    Vec3 across = Nrm(Sub(RefPos(fb[0][0]), RefPos(fb[2][0])));
    Vec3 palm = Nrm(Cross(along, across));
    if (Dot(palm, RefPos(fb[3][0])) < 0.0f) palm = Scl(palm, -1.0f);
    if (g_cfg.fingerPalmSign < 0) palm = Scl(palm, -1.0f);
    Vec3 straight = Nrm(Sub(along, Scl(palm, Dot(along, palm))));
    const float kBase = 75.0f * 0.0174533f, kTip = 85.0f * 0.0174533f, kThumbBase = 35.0f * 0.0174533f, kThumbTip = 50.0f * 0.0174533f;
    const float* hb = a + hand * 8;
    Mat3 H = BoneRot(hb);
    Vec3 HP = V3(hb + 4);
    float hs = hb[7];
    for (int f = 0; f < 4; f++) {
        int b1 = fb[f][0], b2 = fb[f][1];
        bool tip = b2 >= 0 && g_sk.parent[b2] == b1;
        float c = fminf(fmaxf(curl[f], 0.0f), 1.0f);
        Mat3 r1 = RefRot(b1);
        Vec3 boneDir = tip ? Nrm(Mul(r1, RefPos(b2))) : straight;
        Vec3 dir = f == 3 ? boneDir : straight;
        Vec3 axis = Nrm(Cross(dir, palm));   // turning dir about it moves it towards the palm
        Mat3 l1 = r1;
        if (f != 3) l1 = Mul(RotFromTo(boneDir, straight), l1);
        l1 = Mul(AxisAngle(axis, c * (f == 3 ? kThumbBase : kBase)), l1);
        Mat3 w1 = Mul(H, l1);
        Vec3 p1 = Add(HP, Scl(Mul(H, RefPos(b1)), hs));
        MoveSubtree(a, n, b1, w1, p1);
        if (!tip) continue;
        Mat3 l2 = f == 3 ? RefRot(b2) : Mat3{ { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
        l2 = Mul(AxisAngle(Nrm(Mul(Tr(l1), axis)), c * (f == 3 ? kThumbTip : kTip)), l2);
        MoveSubtree(a, n, b2, Mul(w1, l2), Add(p1, Scl(Mul(w1, RefPos(b2)), a[b1 * 8 + 7])));
    }
}

// The fine-aim gun maps, per weapon class (BinariesVR\tfocvr_guns.txt): known from the first LT on, in every session.
void GunKey(uint32_t weapon, char* key, size_t n)
{
    char wn[256] = "", d[8];
    SafeNames(weapon, 0, wn, sizeof wn, d, sizeof d);
    const char* b = strrchr(wn, '.');
    strncpy_s(key, n, b ? b + 1 : wn, _TRUNCATE);
    char* u = strrchr(key, '_');                     // TnWeaponHeavyPistol_16307 -> TnWeaponHeavyPistol
    if (u && u[1] >= '0' && u[1] <= '9') *u = 0;
}

bool LoadGunMap(const char* key, Mat3& m)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, (ModDir() + L"tfocvr_guns.txt").c_str(), L"r") || !f) return false;
    char line[512], k[200];
    bool found = false;
    Mat3 r = {};
    while (fgets(line, sizeof line, f)) {
        if (sscanf_s(line, "%199s %f %f %f %f %f %f %f %f %f", k, (unsigned)sizeof k, &r.m[0][0], &r.m[0][1], &r.m[0][2],
                     &r.m[1][0], &r.m[1][1], &r.m[1][2], &r.m[2][0], &r.m[2][1], &r.m[2][2]) == 10 && !strcmp(k, key)) {
            m = r; found = true;
        }
    }
    fclose(f);
    return found;
}

void SaveGunMap(const char* key, const Mat3& m)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, (ModDir() + L"tfocvr_guns.txt").c_str(), L"a") || !f) return;   // the last line of a key wins
    fprintf(f, "%s %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n", key, m.m[0][0], m.m[0][1], m.m[0][2], m.m[1][0],
            m.m[1][1], m.m[1][2], m.m[2][0], m.m[2][1], m.m[2][2]);
    fclose(f);
}

// the right hand holds a gun (as the arms last saw it): no gun given yet - a free hand (melee, pulling)
volatile bool g_rightGun = true;

// The gun's own bones: TFOC's arm guns are skinned (UseParentAnimComponent) to the arm's "cloud" pieces, the
// <side>_Cloud*_ElbowRobo##_XT bones under the elbow, not to the weapon bone (the forearm pieces that fold out into the
// gun). In the game's pose they sit round the weapon bone in the palm; here they keep that place on the weapon bone
// (which goes on the controller) at the gun's own size, WeaponScale - not the forearm's (ArmSize) nor where the solved
// forearm went. g_gunBone marks them for this frame (SizeLimbs leaves them alone).
bool g_gunBone[kMaxBones];
struct GunPiece { int bone; Mat3 rot; Vec3 pos; };
GunPiece g_gunPiece[64];
int g_gunPieceN;

// angle of the rotation between two frames (degrees)
static float MatAngleDeg(const Mat3& a, const Mat3& b)
{
    float t = 0;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) t += a.m[j][i] * b.m[j][i];   // trace(a^T b)
    float c = fminf(fmaxf((t - 1.0f) * 0.5f, -1.0f), 1.0f);
    return acosf(c) * 57.29578f;
}

// The gun's shape, frozen: the pieces as the game posed them once, while that pose held still and the gun was not
// fine-aiming. The game animates the weapon mesh (FineAimPose on LT, idle, recoil); a gun rebuilt on the live pose every
// frame tilted with it - that was the gun turning up ~20 degrees on LT. Frozen per weapon and hand.
// [VR] The gun rigid in the hand (user, 2026-11-15: "the gun sometimes points along the aim, sometimes not - it moves;
// tie the model to the hand, nothing else may move it"): the game's walking and running poses turn the gun's body 20-27
// deg against the weapon bone, and a shape that pose kept off for 1 s was taken again - each start and stop of a walk
// turned the gun (MockXR L03b: 3 times in 5 s). Now the shape is taken standing still only (the pawn's Velocity under
// 40 uu/s) and is then final: nothing the game's pose does takes it again. (Walking on after the draw: after 2.5 s a
// provisional shape from whatever pose, taken once more at the first still stand.) The final shapes are kept per robot
// mesh, gun class and hand: a gun drawn again unfolds live as ever and takes its kept shape after the fold-out (0.6 s).
// The one retake left (b0db7fe's guard against a shape frozen in the fold-out): in the first 5 s after a freeze, once,
// standing still and not fine-aiming, if most pieces stay 15 deg off for 1 s.
GunPiece g_gunShape[64];
int g_gunShapeN;
static uint32_t g_gunShapeWeapon;
static int g_gunShapeSide = -1;
static GunPiece g_gunShapePrev[64];
static int g_gunShapePrevN;
static int g_gunShapeHeld;
static bool g_gunShapeFinal, g_gunShapeRetaken;
static DWORD g_gunShapeSince, g_gunShapeFrozenAt, g_gunShapeOffSince;
static struct GunShapeKept { uintptr_t mesh; char key[64]; int side, n; GunPiece p[64]; } g_gunShapeKept[16];
static int g_gunShapeKeptN, g_gunShapeKeptAt = -1;

static void FreezeGunShape(bool fine, uint32_t weapon, int side, bool moving)
{
    DWORD now = GetTickCount();
    if (g_gunShapeWeapon != weapon || g_gunShapeSide != side) {
        g_gunShapeWeapon = weapon;
        g_gunShapeSide = side;
        g_gunShapeN = g_gunShapePrevN = g_gunShapeHeld = 0;
        g_gunShapeFinal = g_gunShapeRetaken = false;
        g_gunShapeSince = now;
        g_gunShapeOffSince = 0;
        char key[200];
        GunKey(weapon, key, sizeof key);
        g_gunShapeKeptAt = -1;
        for (int i = 0; i < g_gunShapeKeptN; i++) {
            const GunShapeKept& k = g_gunShapeKept[i];
            if (k.mesh == g_sk.mesh && k.side == side && !strncmp(k.key, key, sizeof k.key - 1)) g_gunShapeKeptAt = i;
        }
        if (g_gunShapeKeptAt < 0) {   // (a new one: the oldest slot when all are taken)
            static int next;
            g_gunShapeKeptAt = g_gunShapeKeptN < 16 ? g_gunShapeKeptN++ : (next++ % 16);
            GunShapeKept& k = g_gunShapeKept[g_gunShapeKeptAt];
            k.mesh = g_sk.mesh;
            k.side = side;
            k.n = 0;
            strncpy_s(k.key, key, _TRUNCATE);
        }
        return;
    }
    if (fine || g_gunPieceN < 8) { g_gunShapeOffSince = 0; return; }
    if (g_gunShapeFinal) {
        if (moving || g_gunShapeRetaken || now - g_gunShapeFrozenAt > 5000 || g_gunShapeN != g_gunPieceN) {
            g_gunShapeOffSince = 0;
            return;
        }
        float off = 0;
        int offN = 0;
        for (int j = 0; j < g_gunShapeN; j++) {
            float d = MatAngleDeg(g_gunShape[j].rot, g_gunPiece[j].rot);
            off = fmaxf(off, d);
            offN += d > 15.0f;
        }
        if (offN * 2 <= g_gunShapeN) { g_gunShapeOffSince = 0; return; }
        if (!g_gunShapeOffSince) { g_gunShapeOffSince = now; return; }
        if (now - g_gunShapeOffSince < 1000) return;
        Log("gun: standing still, the game's pose has been off the new shape for 1 s (%d of %d pieces, up to %.0f deg)"
            " - taken again, once", offN, g_gunShapeN, off);
        g_gunShapeN = g_gunShapePrevN = g_gunShapeHeld = 0;
        g_gunShapeFinal = false;
        g_gunShapeRetaken = true;
        g_gunShapeSince = now - 600;
        g_gunShapeOffSince = 0;
    }
    DWORD age = now - g_gunShapeSince;
    GunShapeKept* kept = g_gunShapeKeptAt >= 0 ? &g_gunShapeKept[g_gunShapeKeptAt] : nullptr;
    if (kept && kept->n == g_gunPieceN && age >= 600 && !g_gunShapeRetaken) {   // (drawn again: its shape as first taken, after the fold-out)
        bool same = true;
        for (int j = 0; j < kept->n; j++) same = same && kept->p[j].bone == g_gunPiece[j].bone;
        if (same) {
            memcpy(g_gunShape, kept->p, sizeof(GunPiece) * kept->n);
            g_gunShapeN = kept->n;
            g_gunShapeFinal = true;
            g_gunShapeFrozenAt = now;
            Log("gun: the kept shape again (%s, %s hand, %d pieces)", kept->key, side ? "right" : "left", kept->n);
            return;
        }
    }
    float worst = 0;
    if (g_gunShapePrevN == g_gunPieceN)
        for (int j = 0; j < g_gunPieceN; j++) worst = fmaxf(worst, MatAngleDeg(g_gunShapePrev[j].rot, g_gunPiece[j].rot));
    g_gunShapeHeld = (g_gunShapePrevN == g_gunPieceN && worst < 2.0f && !moving) ? g_gunShapeHeld + 1 : 0;
    memcpy(g_gunShapePrev, g_gunPiece, sizeof(GunPiece) * g_gunPieceN);
    g_gunShapePrevN = g_gunPieceN;
    bool still = g_gunShapeHeld >= 3;
    bool late = age > 2500 && !g_gunShapeN;   // (walking on: a provisional one, taken again at the first stand)
    if (age < 600 || (!still && !late)) return;
    memcpy(g_gunShape, g_gunPiece, sizeof(GunPiece) * g_gunPieceN);
    g_gunShapeN = g_gunPieceN;
    g_gunShapeFinal = still;
    g_gunShapeFrozenAt = now;
    if (still && kept) {
        memcpy(kept->p, g_gunPiece, sizeof(GunPiece) * g_gunPieceN);
        kept->n = g_gunPieceN;
    }
    float ext = 0;
    for (int j = 0; j < g_gunShapeN; j++) ext = fmaxf(ext, Len(g_gunShape[j].pos));
    Log("gun: shape frozen from the game's %s pose (%d pieces, %.1f s after the draw, out to %.0f uu)%s",
        still ? "still" : moving ? "walking" : "moving", g_gunShapeN, age / 1000.0f, ext,
        still ? " - final" : " - provisional, taken again standing still");
}

static bool PawnMoving(uintptr_t pawn)   // (walking, running, falling: over 40 uu/s)
{
    static int velOff = PropOffset("Engine.Actor.Velocity");
    if (velOff <= 0 || !pawn) return false;
    float v[3];
    for (int i = 0; i < 3; i++) { uint32_t u = ReadU32(pawn + velOff + i * 4); memcpy(&v[i], &u, 4); }
    return isfinite(v[0]) && v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > 40.0f * 40.0f;
}

// how far the game's live animation of the gun is from the frozen shape (while fine-aiming, at most every 2 s)
static void GunShapeDiag(bool fine)
{
    static DWORD told;
    if (!g_gunShapeN || !fine || GetTickCount() - told < 2000) return;
    told = GetTickCount();
    float worst = 0, worstPos = 0;
    for (int j = 0; j < g_gunShapeN && j < g_gunPieceN; j++) {
        worst = fmaxf(worst, MatAngleDeg(g_gunShape[j].rot, g_gunPiece[j].rot));
        worstPos = fmaxf(worstPos, Len(Sub(g_gunShape[j].pos, g_gunPiece[j].pos)));
    }
    Log("gun: the game's pose moved the gun's pieces %.1f deg / %.1f uu", worst, worstPos);
}


// the cloud pieces on arm A in the weapon bone's frame, from the game's pose
void TakeGunPieces(const float* a, int n, int elbow, int hand, int weapon)
{
    g_gunPieceN = 0;
    const float* w = a + weapon * 8;
    Mat3 wr = BoneRot(w);
    for (int i = elbow + 1; i < n && g_gunPieceN < 64; i++) {
        if (!IsUnder(i, elbow) || IsUnder(i, hand) || !strstr(g_sk.name[i], "_Cloud")) continue;
        const float* b = a + i * 8;
        g_gunPiece[g_gunPieceN++] = { i, Mul(Tr(wr), BoneRot(b)), Mul(Tr(wr), Sub(V3(b + 4), V3(w + 4))) };
        g_gunBone[i] = true;
    }
}

// the pieces back on the weapon bone as it is now, k times their size about it
void PlaceGunPieces(float* a, int weapon, float k)
{
    const float* w = a + weapon * 8;
    Mat3 wr = BoneRot(w);
    Vec3 wp = V3(w + 4);
    const GunPiece* shape = g_gunShapeN ? g_gunShape : g_gunPiece;   // (not frozen yet: the live pose)
    int shapeN = g_gunShapeN ? g_gunShapeN : g_gunPieceN;
    for (int j = 0; j < shapeN; j++) {
        const GunPiece& g = shape[j];
        float* b = a + g.bone * 8;
        SetBoneRot(b, Mul(wr, g.rot));
        Vec3 p = Add(wp, Scl(Mul(wr, g.pos), k));
        b[4] = p.x; b[5] = p.y; b[6] = p.z;
        b[7] *= k;
    }
}
// The wheel's empty hand (user, 2026-11-15: "the arm is invisible, or it keeps turning into the gun and back"): the
// gun stays the game's current weapon (vr.cpp keeps its trigger off), only its look changes. The game draws each arm
// as its TnArmAttachmentManager's _RightArmAttachments / _LeftArmAttachments meshes (Jazz: RB_Jazz_CHARSKEL_ArmLoR,
// ArmUpR and a wheel, skinned on the robot's own bones); with a gun in that hand they are HiddenGame and the gun's
// meshes draw the arm instead. So the empty hand shows that arm's own meshes and shrinks the gun's away (SizeGun):
// the arm as the game draws it unarmed, for any character and gun. Over, they are hidden again if the gun is still in
// that hand (put away by the game - a scene - they are left to it). (Telling the game to holster - TnWeapon.
// _IsHolstered - it took the gun out again at once: an endless transform, or no arm. The bones need nothing: with the
// gun out the arm's _Cloud armour bones are posed as the free arm's, within a fraction of a degree.)
static void ShowFreeArm(uintptr_t aam, int side, bool show, bool gunStill)
{
    static int rightOff = -2, leftOff, meshesOff, hidOff;
    static uint32_t hidMask;
    if (rightOff == -2) {
        rightOff = PropOffset("TransGame.TnArmAttachmentManager._RightArmAttachments");
        leftOff = PropOffset("TransGame.TnArmAttachmentManager._LeftArmAttachments");
        meshesOff = PropOffset("TransGame.TnArmAttachmentManager.TnArmAttachmentContainer.Meshes");
        hidOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &hidMask);
        Log("body: TnArmAttachmentManager._RightArmAttachments +%X, _LeftArmAttachments +%X, .Meshes +%X; "
            "PrimitiveComponent.HiddenGame +%X/%X", rightOff, leftOff, meshesOff, hidOff, hidMask);
    }
    static uintptr_t shown[8];
    static int shownN;
    if (!show) {
        if (!shownN) return;
        for (int i = 0; i < shownN; i++)
            if (gunStill && IsObject(shown[i])) *(uint32_t*)(shown[i] + hidOff) |= hidMask;
        Log("body: the empty hand over: the arm's %d meshes %s", shownN,
            gunStill ? "hidden again (the gun in that hand)" : "left to the game (the gun put away)");
        shownN = 0;
        return;
    }
    int off = side ? rightOff : leftOff;
    if (!aam || off <= 0 || meshesOff < 0 || hidOff <= 0 || !hidMask) return;
    uint32_t arr = ReadU32(aam + off + meshesOff), num = ReadU32(aam + off + meshesOff + 4);
    bool first = !shownN;
    shownN = 0;
    char names[256];
    int len = 0;
    names[0] = 0;
    for (uint32_t i = 0; arr && i < num && i < 8; i++) {
        uintptr_t c = ReadU32(arr + i * 4);
        if (!c || !IsObject(c)) continue;
        *(uint32_t*)(c + hidOff) &= ~hidMask;
        shown[shownN++] = c;
        if (first && len < (int)sizeof names - 64) {
            char cn[64] = "?", mn[96] = "";
            ObjName(ObjClass(c), cn, sizeof cn);
            uintptr_t mesh = !strcmp(cn, "SkeletalMeshComponent") && g_off.skelMesh > 0 ? ReadU32(c + g_off.skelMesh) : 0;
            if (mesh) ObjName(mesh, mn, sizeof mn);
            len += _snprintf_s(names + len, sizeof names - len, _TRUNCATE, " %s", mesh ? mn : cn);
        }
    }
    if (first && shownN) Log("body: the empty hand: the %s arm's own %d meshes shown, the gun's shrunk away:%s",
                             side ? "right" : "left", shownN, names);
}
volatile DWORD g_rightGunAt;
// the hand the game holds the gun in (TnArmAttachmentManager._CurrentHandedness), as the arms last saw it
volatile int g_gunSideSeen = 1;
volatile DWORD g_gunSideAt;

// the right weapon bone's aim map turned into the left one's: the left arm's bones are the right arm's mirrored with
// every local axis reversed (the weapon bone sits at -x -y -z of where the right one does in its hand), so the same
// gun pose has the left weapon bone half a turn about the gun's sideways axis from the right one
static Mat3 MirrorGunMap(const Mat3& m)
{
    Mat3 r = m;
    for (int c = 0; c < 3; c++) { r.m[0][c] = -m.m[0][c]; r.m[2][c] = -m.m[2][c]; }
    return r;
}

void ArmsIK(uintptr_t comp, float* a, int n)
{
    memset(g_gunBone, 0, sizeof g_gunBone);
    g_gunPieceN = 0;
    g_armSolved[0] = g_armSolved[1] = false;
    static int locOff = -2, l2wOff = -2;
    if (locOff == -2) {
        locOff = PropOffset("Engine.Actor.Location");
        l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        Log("body: Actor.Location +%X, PrimitiveComponent.LocalToWorld +%X", locOff, l2wOff);
    }
    uintptr_t pawn = CameraFirstPersonPawn();
    if (!g_cfg.handIK || locOff < 0 || l2wOff < 0 || !pawn) return;
    FindArms(g_sk.mesh);
    float l2w[16], loc[3];
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2w[i], &u, 4); }
    BodyCompFrameNow(comp, l2w);   // (the frame it will be drawn with, not the last one)
    for (int i = 0; i < 3; i++) { uint32_t u = ReadU32(pawn + locOff + i * 4); memcpy(&loc[i], &u, 4); }
    CompFrame cf;
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    cf.scale = Len(rx);
    if (cf.scale < 1e-4f) return;
    cf.rot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));   // (FMatrix rows are the axes)
    cf.pos = V3(l2w + 12);
    Vec3 up = DirToComp(cf, { 0, 0, 1 });

    // the gun in hand: TnRobotForm._ArmAttachmentManager._CurrentWeapon (none while weapons are put away or not
    // given yet), in the hand _CurrentHandedness names
    static int aamOff = -2, curOff = -2, handedOff = -2;
    if (aamOff == -2) {
        aamOff = PropOffset("TransGame.TnRobotForm._ArmAttachmentManager");
        curOff = PropOffset("TransGame.TnArmAttachmentManager._CurrentWeapon");
        handedOff = PropOffset("TransGame.TnArmAttachmentManager._CurrentHandedness");
        Log("body: TnRobotForm._ArmAttachmentManager +%X, _CurrentWeapon +%X, _CurrentHandedness +%X", aamOff, curOff, handedOff);
    }
    uintptr_t form = ObjOuter(comp);
    uint32_t aam = aamOff > 0 && form ? ReadU32(form + aamOff) : 0;
    uint32_t weapon = aam && curOff > 0 ? ReadU32(aam + curOff) : 0;
    g_poseWeapon = weapon;
    int gunSide = aam && handedOff > 0 && (ReadU32(aam + handedOff) & 0xFF) == 1 ? 0 : 1;
    g_gunSideSeen = gunSide;
    g_gunSideAt = GetTickCount();
    // [Input] SwapHands: with the gun in the left hand the controllers swap roles in vr.cpp - hand pose 1 is then the
    // left controller (the gun hand), pose 0 the right one; each arm still follows its own controller
    const bool swapped = VRHandsSwapped();
    const int gunCtl = swapped ? 1 - gunSide : gunSide;   // the gun hand's controller role (1: the aiming one)
    // the wheel's empty hand: the gun stays the game's, the arm drawn as the game draws it unarmed (ShowFreeArm)
    const bool putAway = weapon && gunCtl == 1 && VRRightEmpty();
    static bool wasPutAway;
    static int putAwaySide = 1;
    if (putAway != wasPutAway) {
        wasPutAway = putAway;
        Log("body: the empty hand %s", putAway ? "chosen" : "over");
    }
    if (putAway) putAwaySide = gunSide;
    ShowFreeArm(aam, putAwaySide, putAway, weapon && gunSide == putAwaySide);
    // the sniper's lens (vr.cpp): the gun held at the eye covers the aim in the eye image the lens is cut from
    const bool lensHides = weapon && gunCtl == 1 && VRScopeHidesGun();
    static bool lensHidWas;
    if (lensHides != lensHidWas) {
        lensHidWas = lensHides;
        Log("body: the gun %s for the lens", lensHides ? "hidden" : "back");
    }
    SizeGun(weapon, putAway || lensHides ? 0.001f : 1.0f);   // (put away: shrunk away; held: its size is on its bones, PlaceGunPieces)
    g_rightGun = weapon && gunCtl == 1;
    g_rightGunAt = GetTickCount();
    if (putAway) weapon = 0;
    static uint32_t loggedWeapon = ~0u;
    if (weapon != loggedWeapon) {
        loggedWeapon = weapon;
        char wn[256] = "none", d[8];
        if (weapon) SafeNames(weapon, 0, wn, sizeof wn, d, sizeof d);
        Log("body: weapon in hand: %s (%s hand)", wn, gunSide ? "right" : "left");
    }

    // The gun (per weapon and hand), as TWFC-VR holds it: the gun takes the controller's aim, the hand holds it.
    //  - its axes: the weapon bone's axes in the aim's frame - from the game's hip pose when the gun is first seen (snapped
    //    to whole axes), exactly the first time the game fine-aims it (LT; kept per weapon class in tfocvr_guns.txt);
    //  - the hand on it: the weapon bone in the hand's frame, kept from the game's pose while not fine-aiming (the
    //    fine-aim pose, TnWeaponMesh.FineAimPose, turns the gun in the hand: the gun moved when LT was pressed).
    static int fineOff = -2;
    if (fineOff == -2) {
        fineOff = PropOffset("TransGame.TnWeapon._IsFineAiming");
        Log("body: TnWeapon._IsFineAiming +%X%s", fineOff, fineOff == 0x310 ? "" : " (not the known +310: not read)");
    }
    bool fine = weapon && fineOff == 0x310 && (ReadU32(weapon + fineOff) & 0x80);
    static uint32_t mapWeapon;
    static int mapSide;
    static bool mapFromAim, holdOk, holdSettled;
    static float mapWorst;   // how well the map's pose was along the aim (1: exactly)
    static char gunKey[200];
    static Mat3 holdRot;   // the weapon bone in the hand's frame
    static Vec3 holdPos;
    const Arm& G = g_arm[gunSide];
    if (weapon && (mapWeapon != weapon || mapSide != gunSide)) {
        mapWeapon = weapon; mapSide = gunSide;
        g_weaponMapOk = holdOk = holdSettled = false;
        mapWorst = 0;
        GunKey(weapon, gunKey, sizeof gunKey);
        // (a map is the weapon bone's axes for one hand: the left hand's are kept as <class>@L. Before, the right
        // hand's map was used for the left weapon bone too - the gun sat in the left hand turned half round.)
        char rightKey[200];
        strcpy_s(rightKey, gunKey);
        if (gunSide == 0) strcat_s(gunKey, "@L");
        if (LoadGunMap(gunKey, g_weaponMap)) {
            g_weaponMapOk = mapFromAim = true;
            mapWorst = 1.0f;
            Log("body: the gun's aim map (%s) from tfocvr_guns.txt", gunKey);
        } else if (gunSide == 0 && LoadGunMap(rightKey, g_weaponMap)) {
            g_weaponMap = MirrorGunMap(g_weaponMap);
            g_weaponMapOk = true;
            mapFromAim = false;   // (the first fine aim in this hand takes the exact one and saves it as @L)
            mapWorst = 1.0f;
            Log("body: the gun's aim map (%s) mirrored from the right hand's", gunKey);
        }
    }
    if (weapon && G.weapon >= 0 && G.hand >= 0) {
        const float* hb = a + G.hand * 8;
        const float* wb = a + G.weapon * 8;
        int pitch, yaw;
        // (a map taken from a poor pose - the 3 s ran out - is taken again from a better one)
        if ((!g_weaponMapOk || (fine && !mapFromAim) || mapWorst < 0.8f) && CameraAimRotation(pitch, yaw)) {
            // in component space; (turned with the body: the game's hip pose of the gun was turned with it)
            Mat3 aim = Mul(Tr(cf.rot), RotatorToMat(pitch, (yaw + (int)g_bodyTurn) & 0xFFFF, 0));
            Mat3 m = Mul(Tr(aim), BoneRot(wb));
            Mat3 snap = {};
            bool used[3] = {};
            float worst = 1.0f;
            for (int c = 0; c < 3; c++) {
                int best = 0; float bv = -1;
                for (int r = 0; r < 3; r++) if (!used[r] && fabsf(m.m[r][c]) > bv) { bv = fabsf(m.m[r][c]); best = r; }
                used[best] = true;
                worst = fminf(worst, bv);
                snap.m[best][c] = m.m[best][c] < 0 ? -1.0f : 1.0f;
            }
            static DWORD waitFrom;
            static uint32_t waitFor;
            if (waitFor != weapon) { waitFor = weapon; waitFrom = GetTickCount(); }
            // the gun not along the aim (a scene, a reload, a turn): wait for a better pose (3 s at most)
            if (!fine && worst < 0.8f && (GetTickCount() - waitFrom < 3000 || (g_weaponMapOk && worst <= mapWorst + 0.05f))) {
                static DWORD told;
                if (GetTickCount() - told > 5000) { told = GetTickCount(); Log("body: the gun not along the aim yet (%.2f)", worst); }
                goto noMap;
            }
            // fine aim: the game points the gun along the aim exactly - taken as is (TFOC's weapon bones are not
            // along the barrel: their axes are ~45 degrees off it, so whole axes picked a wrong one); the hip pose
            // only approximately - snapped to whole axes
            g_weaponMap = fine ? m : snap;
            g_weaponMapOk = true;
            mapFromAim = fine;
            mapWorst = fine ? 1.0f : worst;
            if (fine) SaveGunMap(gunKey, m);
            Log("body: weapon bone in the aim's frame (%s) %.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f %.2f",
                fine ? "fine aim" : "first seen", m.m[0][0], m.m[0][1], m.m[0][2], m.m[1][0], m.m[1][1], m.m[1][2],
                m.m[2][0], m.m[2][1], m.m[2][2]);
        }
    noMap:
        Mat3 hr = BoneRot(hb);
        Vec3 hp = Mul(Tr(hr), Sub(V3(wb + 4), V3(hb + 4)));
        Mat3 lr = Mul(Tr(hr), BoneRot(wb));
        // the gun in the palm only: not while the game moves it apart from the hand (a pickup, a reload, a scene),
        // nor collapsed onto the wrist (hidden for the scope's lens: a hold of 0 0 0 was taken once)
        bool inHand = Len(hp) < 40.0f && Len(hp) > 2.0f;
        // The hold is the gun's settled place in the palm (item 10 of 2026-11-17: "the machine gun changes its place
        // in the hand at random"). It was taken at the first frame the gun was near the hand - after a hand swap
        // (VR Y = the game's B) and back that was the middle of the swap's animation: -11 33 3 from the wrist, not
        // the hip's -26 19 14, and it stayed so until the next draw. Now: a hold kept for this robot and gun (with
        // its hand) is taken at once; else the weapon bone's reference pose under the hand when the live one is
        // turned as it (the hip pose is exactly it: 0.0 deg, -25.9 18.7 14.0 for every gun in the right hand);
        // else the live pose, followed until it holds still 0.4 s (not in fine aim) and then kept. (The draw - a
        // level's start, a transformation back to the robot - also scales the hand from ~0 to 1 as the gun comes out
        // of the arm: the hold of -24.3 18.7 14.0 in the user's log was one taken in it.)
        struct HoldKept { uintptr_t mesh; char key[200]; Mat3 rot; Vec3 pos; };
        static std::vector<HoldKept> kept;
        static Mat3 lastRot;
        static Vec3 lastPos;
        static DWORD stillFrom;
        auto keep = [&](const char* how) {
            holdOk = holdSettled = true;
            HoldKept* k = nullptr;
            for (auto& e : kept) if (e.mesh == g_sk.mesh && !strcmp(e.key, gunKey)) k = &e;
            if (!k) { kept.push_back({}); k = &kept.back(); k->mesh = g_sk.mesh; strcpy_s(k->key, gunKey); }
            k->rot = holdRot; k->pos = holdPos;
            Log("body: the gun in the hand (%s, %s): %.1f %.1f %.1f from the wrist", gunKey, how, holdPos.x, holdPos.y, holdPos.z);
        };
        if (!holdSettled) {
            for (auto& e : kept)
                if (e.mesh == g_sk.mesh && !strcmp(e.key, gunKey)) {
                    holdRot = e.rot; holdPos = e.pos;
                    holdOk = holdSettled = true;
                    Log("body: the gun in the hand (%s, kept): %.1f %.1f %.1f from the wrist", gunKey, holdPos.x, holdPos.y, holdPos.z);
                    break;
                }
        }
        if (!holdSettled && inHand) {
            if (g_sk.parent[G.weapon] == G.hand && MatAngleDeg(lr, RefRot(G.weapon)) < 3.0f) {
                holdRot = RefRot(G.weapon);
                holdPos = RefPos(G.weapon);   // (at the hand's own size: it grows from ~0 as the gun comes out)
                char how[120];
                sprintf_s(how, "the reference pose; live %.1f %.1f %.1f, hand scale %.3f", hp.x, hp.y, hp.z, hb[7]);
                keep(how);
            } else {
                if (Len(Sub(hp, lastPos)) > 0.2f || MatAngleDeg(lr, lastRot) > 0.5f || fine || !holdOk ||
                    fabsf(hb[7] - 1.0f) > 0.05f) stillFrom = GetTickCount();
                lastRot = lr; lastPos = hp;
                holdRot = lr; holdPos = hp;
                if (!holdOk) Log("body: the gun in the hand (%s): %.1f %.1f %.1f from the wrist, followed until it holds still", gunKey, hp.x, hp.y, hp.z);
                holdOk = true;
                if (GetTickCount() - stillFrom >= 400) keep("held still 0.4 s");
            }
        }
    }

    Vec3 right = g_arm[0].shoulder >= 0 && g_arm[1].shoulder >= 0
                     ? Nrm(Sub(V3(a + g_arm[1].shoulder * 8 + 4), V3(a + g_arm[0].shoulder * 8 + 4))) : Vec3{ 0, 1, 0 };
    // ArmFit (VRArmIK / Lone Echo / Final IK's arm length): the arms are the player's. The shoulders go where the
    // player's are - from the headset: a neck pivot behind and below the eyes (turning with the head), the shoulders
    // below it on the head's heading - not where the robot's are (~50 uu under, 26 behind and 22 to the side of the
    // eyes: the arm then spanned more than the player's, and wide robot shoulders put the upper arms into the view).
    // The arm is as long as the player's (ArmLength, or half UserArmSpan less half the shoulders), shoulder to grip,
    // at the world scale; its thickness goes with its length (SizeLimbs), ArmWidth / UpperArmWidth on top.
    // (ShowBody=2: the torso is drawn - the arms stay on its shoulders, fitted in length only.)
    Vec3 fitShoulder[2];
    bool fitAt = false;
    float ws = CameraWorldScale();
    g_armFitOn[0] = g_armFitOn[1] = false;
    if (g_cfg.armFit && ws > 1.0f) {
        float hr[3], hax[3][3];
        if (g_cfg.showBody < 2 && CameraHeadPose(hr, hax)) {
            Vec3 hf = V3(hax[0]), hu = V3(hax[2]);
            Vec3 eye = { loc[0] + hr[0], loc[1] + hr[1], loc[2] + hr[2] };
            Vec3 neck = Sub(eye, Add(Scl(hf, 0.08f * ws), Scl(hu, 0.10f * ws)));
            Vec3 f2 = Sub(hf, Scl(hu, hf.z));   // the heading (looking straight down or up: the head's up gives it)
            f2.z = 0;
            f2 = Nrm(f2);
            Vec3 r2 = { -f2.y, f2.x, 0 };       // (UE: x forward, y right, z up)
            float drop = fmaxf(g_cfg.shoulderDrop - 0.10f, 0.0f) * ws, half = 0.5f * g_cfg.shoulderWidth * ws;
            for (int s = 0; s < 2; s++)
                fitShoulder[s] = ToComp(cf, Add(Add(neck, Scl(f2, -0.02f * ws)), Add(Scl(r2, s ? half : -half), Vec3{ 0, 0, -drop })));
            fitAt = true;
            right = Nrm(Sub(fitShoulder[1], fitShoulder[0]));
        }
    }
    for (int s = 0; s < 2; s++) {
        const Arm& A = g_arm[s];
        if (A.shoulder < 0 || A.elbow < 0 || A.hand < 0) continue;
        float rel[3], ax[3][3];
        const int ctl = swapped ? 1 - s : s;   // this arm's controller, by role
        bool lever = LeverHandPose(ctl, rel, ax);
        if (lever) {
            for (int i = 0; i < 3; i++) rel[i] -= loc[i];
        } else if (!CameraHandPose(ctl, rel, ax)) {
            static DWORD told;
            if (GetTickCount() - told > 5000) { told = GetTickCount(); Log("body: no controller pose for hand %d", s); }
            continue;
        }
        Mat3 ctrl = Mul(Tr(cf.rot), FromCols(V3(ax[0]), V3(ax[1]), V3(ax[2])));   // controller axes, component space
        Vec3 grip = ToComp(cf, { loc[0] + rel[0], loc[1] + rel[1], loc[2] + rel[2] });
        for (int i = 0; i < 3; i++) g_gripWorld[s][i] = loc[i] + rel[i];   // (debug drawlog)
        float* hb = a + A.hand * 8;
        Mat3 handNow = BoneRot(hb);
        Mat3 handWant;
        Vec3 handPos;
        Mat3 gunRot;
        bool gunHand = !lever && weapon && s == gunSide && A.weapon >= 0 && g_weaponMapOk && holdOk;
        if (weapon && s == gunSide && !gunHand) {
            static DWORD told;
            if (GetTickCount() - told > 5000) {
                told = GetTickCount();
                Log("body: the gun not on the controller: weapon bone %d, map %d, hold %d", A.weapon, g_weaponMapOk, holdOk);
            }
        }
        if (gunHand) {
            // the gun hand: the weapon bone (the grip in the palm) on the controller's grip, along its aim; the hand
            // holds it as the game's hip pose does
            gunRot = Mul(ctrl, g_weaponMap);
            handWant = Mul(gunRot, Tr(holdRot));
            // (the wrist that far from the grip that the hand, once SizeLimbs has shrunk it about the wrist, has the
            // palm on the grip)
            handPos = Sub(grip, Mul(handWant, Scl(holdPos, fminf(fmaxf(g_cfg.handScale, 0.1f), 2.0f))));
        } else if (A.finger >= 0 && A.thumb >= 0) {
            // a free hand: the fingers along the controller, the thumb up (a little inward)
            Vec3 fl = Mul(Tr(handNow), Sub(V3(a + A.finger * 8 + 4), V3(hb + 4)));
            Vec3 tl = Mul(Tr(handNow), Sub(V3(a + A.thumb * 8 + 4), V3(hb + 4)));
            Mat3 local = Frame(fl, tl);                                  // finger/thumb frame in the hand's frame
            Vec3 inward = Scl(ctrl.col(1), s ? -0.3f : 0.3f);
            handWant = Mul(Frame(ctrl.col(0), Add(ctrl.col(2), inward)), Tr(local));
            // the palm on the grip - the palm as SizeLimbs leaves it (the hand shrinks about the wrist by HandScale)
            handPos = Sub(grip, Scl(Mul(handWant, fl), 0.5f * fminf(fmaxf(g_cfg.handScale, 0.1f), 2.0f)));
        } else {
            continue;
        }
        if (gunHand) {
            TakeGunPieces(a, n, A.elbow, A.hand, A.weapon);
            FreezeGunShape(fine, weapon, gunSide, PawnMoving(pawn));
            GunShapeDiag(fine);
        }
        if (g_cfg.armFit && ws > 1.0f) {
            // the shoulder (with the clavicle and all on it) onto the player's shoulder
            Vec3 S = V3(a + A.shoulder * 8 + 4);
            if (fitAt) {
                int top = A.clav >= 0 && IsUnder(A.shoulder, A.clav) ? A.clav : A.shoulder;
                float* tb = a + top * 8;
                MoveSubtree(a, n, top, BoneRot(tb), Add(V3(tb + 4), Sub(fitShoulder[s], S)));
                S = fitShoulder[s];
            }
            // the robot's shoulder - wrist, shortened (or lengthened) to the player's shoulder - wrist: the player's
            // shoulder - grip less the robot hand's wrist - grip (as placed above, at HandScale)
            float L = Len(Sub(V3(a + A.elbow * 8 + 4), S)) + Len(Sub(V3(a + A.hand * 8 + 4), V3(a + A.elbow * 8 + 4)));
            float armM = g_cfg.armLength > 0.05f ? g_cfg.armLength
                       : g_cfg.userArmSpan > 0.5f ? 0.5f * (g_cfg.userArmSpan - g_cfg.shoulderWidth) : 0.58f;
            float palm = Len(Sub(grip, handPos)) * cf.scale;
            float want = fmaxf(armM * ws - palm, 0.2f * ws);
            float f = L > 1e-3f ? fminf(fmaxf(want / (L * cf.scale), 0.25f), 1.6f) : 1.0f;
            g_armFit[s] = f;
            g_armFitOn[s] = true;
            static DWORD told[2];
            if (GetTickCount() - told[s] > 20000) {
                told[s] = GetTickCount();
                Log("body: %s arm fitted: the robot's %.0f uu shoulder - wrist x %.2f = %.0f uu (arm %.2f m, palm %.0f uu, world %.0f uu/m)%s",
                    s ? "right" : "left", L * cf.scale, f, L * cf.scale * f, armM, palm, ws,
                    fitAt ? ", the shoulder at the player's" : ", the robot's shoulder");
            }
            // the elbow as VRArmIK's: down and out from the body, the body's heading more than the controller's
            // (a hand turned down keeps the elbow at the side, not up at the face)
            Vec3 ef = Nrm(Add(Scl(Nrm(Cross(right, up)), 0.7f), Scl(ctrl.col(0), 0.3f)));
            SolveArm(a, n, s, handWant, handPos, ef, up, Scl(right, s ? 1.0f : -1.0f), f, f);
        } else {
            float k2 = fminf(fmaxf(g_cfg.armSize, 0.1f), 2.0f), k1 = k2 * fminf(fmaxf(g_cfg.limbThickness, 0.1f), 2.0f);
            if (g_cfg.armJoin != 1) k1 = k2 = 1.0f;   // (ArmJoin=2: the arm keeps its length)
            SolveArm(a, n, s, handWant, handPos, ctrl.col(0), up, Scl(right, s ? 1.0f : -1.0f), k1, k2);
        }
        // the gun exactly on the controller (whatever the game's aim pose did to the weapon bone, wherever the arm
        // reached), the hand as solved
        if (gunHand) {
            MoveSubtree(a, n, A.weapon, gunRot, grip);
            // WeaponScale is the gun's size in the world (as in TWFC-VR); the bones are in the component's units
            PlaceGunPieces(a, A.weapon, fminf(fmaxf(g_cfg.weaponScale, 0.1f), 2.0f) / fmaxf(cf.scale, 0.05f));
            static uint32_t told;
            if (told != weapon) {
                told = weapon;
                Log("body: the gun's %d cloud pieces on the weapon bone, %.2f of their size", g_gunPieceN,
                    fminf(fmaxf(g_cfg.weaponScale, 0.1f), 2.0f) / fmaxf(cf.scale, 0.05f));
            }
        }
        if (!gunHand && g_cfg.fingerPoses) {   // (the gun hand keeps the game's fingers round the grip)
            float curl[4];
            VRFingerCurls(ctl, curl);
            PoseFingers(a, n, s, curl);
        }
    }
    static bool logged;
    if (!logged) { logged = true; Log("body: arms on the controllers (component scale %.2f)", cf.scale); }
}

// ---- sizes (TWFC-VR's look): slimmer arms and legs, smaller hands ----
// A bone atom has one scale (no thinner-across as in TWFC), so each limb segment (a main _XB bone with all its armour
// pieces, the _XT bones hanging on it) shrinks as one piece about the middle of the segment (to its main child):
// the pieces stay on the segment, the joints in place. (Each piece about its own origin left them floating where
// they were over the thinner arm.) The hands shrink whole about the wrist (the gun - the weapon bone and the gun side's
// cloud pieces, g_gunBone - keeps its place and its own size, WeaponScale: PlaceGunPieces).
int g_mainChild[kMaxBones];     // the child with the most bones under it (the limb goes on there), -1: none
int g_segRoot[kMaxBones];       // the segment a bone belongs to: its nearest _XB bone (itself included), -1: none
uintptr_t g_mainChildFor;

void FindMainChildren()
{
    if (g_mainChildFor == g_sk.mesh) return;
    g_mainChildFor = g_sk.mesh;
    static int under[kMaxBones];
    for (int i = 0; i < g_sk.n; i++) { under[i] = 0; g_mainChild[i] = -1; }
    for (int i = g_sk.n - 1; i >= 0; i--) {   // (parents come before their children)
        int p = g_sk.parent[i];
        if (p < 0 || p >= i) continue;
        under[p] += under[i] + 1;
        if (g_mainChild[p] < 0 || under[i] > under[g_mainChild[p]]) g_mainChild[p] = i;
    }
    for (int i = 0; i < g_sk.n; i++) {
        int p = g_sk.parent[i];
        g_segRoot[i] = strstr(g_sk.name[i], "_XB") ? i : p >= 0 && p < i ? g_segRoot[p] : -1;
    }
}

void ShrinkBone(float* a, int i, float k, Vec3 pivot)
{
    float* b = a + i * 8;
    b[4] = pivot.x + (b[4] - pivot.x) * k;
    b[5] = pivot.y + (b[5] - pivot.y) * k;
    b[6] = pivot.z + (b[6] - pivot.z) * k;
    b[7] *= k;
}

// the middle of segment r (to its main child), from the pose before anything shrank
static Vec3 g_segMid[kMaxBones];
static Vec3 SegMid(const float* a, int r)
{
    int c = g_mainChild[r];
    Vec3 p = V3(a + r * 8 + 4);
    return c >= 0 ? Scl(Add(p, V3(a + c * 8 + 4)), 0.5f) : p;
}

void SizeLimbs(float* a, int n)
{
    FindArms(g_sk.mesh);
    FindMainChildren();
    float arm = fminf(fmaxf(g_cfg.armSize, 0.1f), 2.0f), upper = fminf(fmaxf(g_cfg.limbThickness, 0.1f), 2.0f);
    float hand = fminf(fmaxf(g_cfg.handScale, 0.1f), 2.0f), leg = fminf(fmaxf(g_cfg.legThickness, 0.1f), 2.0f);
    for (int i = 0; i < n; i++) if (g_segRoot[i] == i) g_segMid[i] = SegMid(a, i);
    for (int s = 0; s < 2; s++) {
        const Arm& A = g_arm[s];
        if (A.shoulder < 0 || A.elbow < 0 || A.hand < 0) continue;
        const float k1 = arm * upper, k2 = arm;
        Vec3 S = V3(a + A.shoulder * 8 + 4), E = V3(a + A.elbow * 8 + 4), wrist = V3(a + A.hand * 8 + 4);
        if (g_armFitOn[s] && g_armSolved[s]) {
            // ArmFit: the arm was solved at f times its length (the joints are there already); every piece of it comes
            // to f of its place along its segment's line and ArmWidth (the upper arm: x UpperArmWidth) times f of its
            // distance from that line, at that size - the robot's arm in proportion, at the player's length. The
            // clavicle's own pieces (not the arm) go with the upper arm about the shoulder.
            const float f = g_armFit[s], w = fminf(fmaxf(g_cfg.armWidth, 0.1f), 2.0f) * f;
            const float wu = w * fminf(fmaxf(g_cfg.upperArmWidth, 0.1f), 2.0f);
            Vec3 ax1 = Nrm(Sub(E, S)), ax2 = Nrm(Sub(wrist, E));
            int top = A.clav >= 0 && IsUnder(A.shoulder, A.clav) ? A.clav : A.shoulder;
            for (int i = top; i < n; i++) {
                if (!IsUnder(i, top) || (A.weapon >= 0 && IsUnder(i, A.weapon)) || g_gunBone[i]) continue;
                if (IsUnder(i, A.hand)) { if (fabsf(hand - 1) > 1e-3f) ShrinkBone(a, i, hand, wrist); continue; }
                // (the clavicle's pieces - the shoulder armour, on the player's shoulder just under the eyes it stood
                // in the view looking down: gone without the torso, ShowBody < 2)
                if (!IsUnder(i, A.shoulder)) { ShrinkBone(a, i, g_cfg.showBody < 2 ? g_hideScale : wu, S); continue; }
                bool fore = IsUnder(i, A.elbow);
                float k = fore ? w : wu;
                Vec3 o = fore ? E : S, ax = fore ? ax2 : ax1;
                float* b = a + i * 8;
                Vec3 d = Sub(V3(b + 4), o);
                float t = Dot(d, ax);
                // (the upper arm's pieces stay: their origins sit at the shoulder joint, a cut by the distance from
                // it took the whole upper arm - a hand with no arm up to it)
                Vec3 p = Add(o, Add(Scl(ax, t * f), Scl(Sub(d, Scl(ax, t)), k)));
                b[4] = p.x; b[5] = p.y; b[6] = p.z;
                b[7] *= k;
            }
            continue;
        }
        if (g_cfg.armJoin != 1) {
            // ArmJoin=2: the arm keeps its length. Every bone of a segment keeps its place along the segment's line
            // (shoulder - elbow, elbow - wrist), comes in towards that line by the segment's size and shrinks there:
            // a thinner arm with its joints where they were, no gap at the elbow or the wrist. (Shrinking a segment
            // whole, about its middle, made it shorter too - the gaps at every joint.)
            Vec3 ax1 = Nrm(Sub(E, S)), ax2 = Nrm(Sub(wrist, E));
            for (int i = A.shoulder; i < n; i++) {
                if (!IsUnder(i, A.shoulder) || (A.weapon >= 0 && IsUnder(i, A.weapon)) || g_gunBone[i]) continue;
                if (IsUnder(i, A.hand)) { if (fabsf(hand - 1) > 1e-3f) ShrinkBone(a, i, hand, wrist); continue; }
                bool fore = IsUnder(i, A.elbow);
                float k = fore ? k2 : k1;
                if (fabsf(k - 1) <= 1e-3f) continue;
                Vec3 o = fore ? E : S, ax = fore ? ax2 : ax1;
                float* b = a + i * 8;
                Vec3 d = Sub(V3(b + 4), o);
                float t = Dot(d, ax);
                Vec3 p = Add(o, Add(Scl(ax, t), Scl(Sub(d, Scl(ax, t)), k)));
                b[4] = p.x; b[5] = p.y; b[6] = p.z;
                b[7] *= k;
            }
            continue;
        }
        // ArmJoin=1: the arm's segments shrink whole towards the body's end of each (the upper arm about the shoulder,
        // the forearm about the elbow), and the chain stays joined: an arm the controllers placed was solved with these
        // shorter lengths already (SolveArm); an arm in the game's own pose has its forearm and hand brought in to meet.
        if (!g_armSolved[s]) {
            Vec3 dE = Scl(Sub(E, S), k1 - 1.0f);
            Vec3 dW = Add(dE, Scl(Sub(wrist, E), k2 - 1.0f));
            for (int i = A.elbow; i < n; i++) {
                if (!IsUnder(i, A.elbow)) continue;
                Vec3 d = IsUnder(i, A.hand) ? dW : dE;
                float* b = a + i * 8;
                b[4] += d.x; b[5] += d.y; b[6] += d.z;
            }
            E = Add(E, dE);
            wrist = Add(wrist, dW);
        }
        for (int i = A.shoulder; i < n; i++) {
            if (!IsUnder(i, A.shoulder) || (A.weapon >= 0 && IsUnder(i, A.weapon)) || g_gunBone[i]) continue;
            if (IsUnder(i, A.hand)) { if (fabsf(hand - 1) > 1e-3f) ShrinkBone(a, i, hand, wrist); }
            else if (IsUnder(i, A.elbow)) { if (fabsf(k2 - 1) > 1e-3f) ShrinkBone(a, i, k2, E); }
            else if (fabsf(k1 - 1) > 1e-3f) ShrinkBone(a, i, k1, S);
        }
    }
    if (g_cfg.showBody > 0 && fabsf(leg - 1) > 1e-3f)
        for (int i = 0; i < n; i++)
            if (g_sk.legRoot[i] >= 0 && g_sk.hideRoot[i] < 0 && g_segRoot[i] >= 0) ShrinkBone(a, i, leg, g_segMid[g_segRoot[i]]);
}

// ---- crouching for real (TWFC-VR's ik.cpp): the head lower than at the start takes the body down with it; the
// feet stay where the animation put them and the knees bend forward (the toes say where forward is) ----
struct Leg { int thigh, knee, ankle, toes; };
Leg g_leg[2];
uintptr_t g_legMesh;

// Two-bone solve of a leg: the thigh stays, the ankle goes to `A2want` (its orientation kept: the foot stays flat).
void BendLeg(float* a, int n, const Leg& L, Vec3 A2want, Vec3 fwd)
{
    Vec3 T = V3(a + L.thigh * 8 + 4), K = V3(a + L.knee * 8 + 4), A = V3(a + L.ankle * 8 + 4);
    float l1 = Len(Sub(K, T)), l2 = Len(Sub(A, K));
    if (l1 < 1e-3f || l2 < 1e-3f) return;
    Mat3 footRot = BoneRot(a + L.ankle * 8);
    Vec3 dir = Nrm(Sub(A2want, T));
    float dist = fminf(fmaxf(Len(Sub(A2want, T)), fabsf(l1 - l2) + 0.5f), (l1 + l2) * 0.999f);
    Vec3 perp = Sub(fwd, Scl(dir, Dot(fwd, dir)));
    if (Len(perp) < 1e-3f) return;
    perp = Nrm(perp);
    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    Vec3 K2 = Add(T, Scl(Add(Scl(dir, cosA), Scl(perp, sqrtf(1.0f - cosA * cosA))), l1));
    Vec3 A2 = Add(T, Scl(dir, dist));
    MoveSubtree(a, n, L.thigh, Mul(RotFromTo(Sub(K, T), Sub(K2, T)), BoneRot(a + L.thigh * 8)), T);
    Vec3 A1 = V3(a + L.ankle * 8 + 4);
    MoveSubtree(a, n, L.knee, Mul(RotFromTo(Sub(A1, K2), Sub(A2, K2)), BoneRot(a + L.knee * 8)), K2);
    MoveSubtree(a, n, L.ankle, footRot, A2);
}

void Crouch(uintptr_t comp, float* a, int n)
{
    if (!g_cfg.crouchLegs || g_cfg.showBody <= 0) return;
    float drop = CameraHeadDrop() - 0.05f * g_cfg.worldScale;   // (5 cm of slack: standing still never bends)
    if (drop <= 0.0f) return;
    if (g_legMesh != g_sk.mesh) {
        g_legMesh = g_sk.mesh;
        const char* sideName[2] = { "L", "R" };
        for (int s = 0; s < 2; s++) {
            char b[64];
            Leg& L = g_leg[s];
            sprintf_s(b, "%s_Leg01_Thigh_XB", sideName[s]);  L.thigh = FindBone(b);
            sprintf_s(b, "%s_Leg02_Knee_XB", sideName[s]);   L.knee = FindBone(b);
            sprintf_s(b, "%s_Leg03_Ankle_XB", sideName[s]);  L.ankle = FindBone(b);
            sprintf_s(b, "%s_Leg04_Toes_XL2", sideName[s]);  L.toes = FindBone(b);
            Log("body: %s leg: thigh %d knee %d ankle %d toes %d", sideName[s], L.thigh, L.knee, L.ankle, L.toes);
        }
    }
    for (const Leg& L : g_leg)
        if (L.thigh < 0 || L.knee < 0 || L.ankle < 0 || L.toes < 0 || g_sk.parent[L.knee] != L.thigh || g_sk.parent[L.ankle] != L.knee)
            return;
    static int l2wOff = -2;
    if (l2wOff == -2) l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (l2wOff <= 0) return;
    float l2w[12];
    for (int i = 0; i < 12; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2w[i], &u, 4); }
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    float scale = Len(rx);
    if (scale < 1e-4f) return;
    Mat3 rot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
    Vec3 up = Mul(Tr(rot), Vec3{ 0, 0, 1 });
    const Leg& L0 = g_leg[0];
    float leg = Len(Sub(V3(a + L0.knee * 8 + 4), V3(a + L0.thigh * 8 + 4))) + Len(Sub(V3(a + L0.ankle * 8 + 4), V3(a + L0.knee * 8 + 4)));
    float crouch = fminf(drop / scale, leg * 0.6f);
    Vec3 ankle[2], fwd[2];
    for (int s = 0; s < 2; s++) {
        ankle[s] = V3(a + g_leg[s].ankle * 8 + 4);
        Vec3 f = Sub(V3(a + g_leg[s].toes * 8 + 4), ankle[s]);
        fwd[s] = Nrm(Sub(f, Scl(up, Dot(f, up))));
    }
    for (int i = 0; i < n; i++) {   // the whole body down (the camera went down with the head already)
        float* b = a + i * 8;
        b[4] -= up.x * crouch; b[5] -= up.y * crouch; b[6] -= up.z * crouch;
    }
    for (int s = 0; s < 2; s++) BendLeg(a, n, g_leg[s], ankle[s], fwd[s]);
    static DWORD loggedAt;
    if (GetTickCount() - loggedAt > 3000) {
        loggedAt = GetTickCount();
        Log("body: crouch %.1f (head %.0f below the start, leg %.1f)", crouch, CameraHeadDrop(), leg);
    }
}

// ---- [VR] LegsUnderHead: the legs stay under the eyes while walking (user, 2026-11-16: "the body goes ahead of you
// when the left stick moves the robot - not when you move your hands or yourself; it did not before the Boneworks
// body"). The eyes ride the pawn's capsule; the game's walk and run poses carry the pelvis - and the legs and the belt
// with it - ahead of where it stands (aside on a strafe), so the lower body strode out in front of the eyes (MockXR
// L03b: the belt came into view looking down). As in Boneworks the body's root stays under the head: while the pawn
// moves, the skeleton is shifted level so the pelvis keeps the place it has standing still (learnt standing, in the
// component's frame, before the body is turned to the head); the strides still play about it.
// (user, 2026-11-17, item 6: "walking with the stick, any way, the body falls behind the controllers and the head;
// standing, however the arms move, it is fine"): the walk and run poses lean - the pelvis goes ahead of where it stands
// and the feet stay back - so the pelvis held put left the strides behind the eyes (MockXR L03b, cm from the eyes
// along the head: standing the pelvis -24 and the ankles -22; walking forward the ankles -40..-61, to the right -6..-26
// aside). What is held now is the stride's centre: the pelvis and the feet's middle (low-passed over a stride) mixed by
// [VR] LegsStrideHold (0 the pelvis alone as before, 1 the feet alone) - the feet near their standing place under
// the eyes, the pelvis only a little ahead of its own. ----
static float g_legsShift[3];   // this frame's shift (component space; debug drawlog)

static void LegsUnderHead(uintptr_t comp, float* a, int n)
{
    static uintptr_t mesh;
    static int hips = -1, ankle[2] = { -1, -1 };
    static Vec3 ref, feet;
    static bool refOk, feetOk;
    static DWORD at;
    g_legsShift[0] = g_legsShift[1] = g_legsShift[2] = 0.0f;
    if (mesh != g_sk.mesh) {
        mesh = g_sk.mesh;
        refOk = feetOk = false;
        hips = FindBone("C_Spine00_Hips_XB");
        int thigh = FindBone("L_Leg01_Thigh_XB");
        if (hips < 0 && thigh >= 0) hips = g_sk.parent[thigh];
        ankle[0] = FindBone("L_Leg03_Ankle_XB");
        ankle[1] = FindBone("R_Leg03_Ankle_XB");
        Log("body: legs under the head: pelvis bone %d, ankles %d %d", hips, ankle[0], ankle[1]);
    }
    DWORD now = GetTickCount();
    float dt = at && now - at < 500 ? (now - at) / 1000.0f : 0.0f;
    at = now;
    uintptr_t pawn = CameraFirstPersonPawn();
    if (!g_cfg.legsUnderHead || g_cfg.showBody <= 0 || hips < 0 || hips >= n || !pawn || CameraSceneOn() ||
        CameraSpecialMove() || WeaponsMountedTurret(pawn)) { refOk = feetOk = false; return; }
    static int l2wOff = -2;
    if (l2wOff == -2) l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (l2wOff <= 0) return;
    float l2w[12];
    for (int i = 0; i < 12; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2w[i], &u, 4); }
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    float scale = Len(rx);
    if (scale < 1e-4f) return;
    Vec3 up = Mul(Tr(FromCols(Nrm(rx), Nrm(ry), Nrm(rz))), Vec3{ 0, 0, 1 });
    Vec3 pelvis = V3(a + hips * 8 + 4), p = pelvis;
    float mix = fminf(fmaxf(g_cfg.legsStrideHold, 0.0f), 1.0f);
    if (mix > 0.0f && ankle[0] >= 0 && ankle[0] < n && ankle[1] >= 0 && ankle[1] < n) {
        Vec3 f = Scl(Add(V3(a + ankle[0] * 8 + 4), V3(a + ankle[1] * 8 + 4)), 0.5f);
        if (!feetOk) { feet = f; feetOk = true; }
        feet = Add(feet, Scl(Sub(f, feet), 1.0f - expf(-dt / 0.3f)));   // (a stride's swing averaged out)
        p = Add(Scl(pelvis, 1.0f - mix), Scl(feet, mix));
    }
    bool moving = PawnMoving(pawn);
    if (!refOk) { ref = p; refOk = true; }
    if (!moving) ref = Add(ref, Scl(Sub(p, ref), 1.0f - expf(-dt / 0.4f)));   // (standing: it follows the idle pose)
    Vec3 d = Sub(ref, p);
    d = Sub(d, Scl(up, Dot(d, up)));   // (level only: the strides' bob stays)
    float len = Len(d), most = 60.0f / scale;
    if (len < 0.05f) return;
    if (len > most) d = Scl(d, most / len);
    for (int i = 0; i < n; i++) {
        float* b = a + i * 8;
        b[4] += d.x; b[5] += d.y; b[6] += d.z;
    }
    g_legsShift[0] = d.x; g_legsShift[1] = d.y; g_legsShift[2] = d.z;
    static DWORD told;
    if (moving && now - told > 3000) {
        told = now;
        Log("body: legs under the head: the stride's centre held %.1f uu back to where it stands (component %.1f %.1f, "
            "the feet's share %.2f)", Len(d) * scale, d.x, d.y, mix);
    }
}

// ---- the melee attack unseen: the game's attack animation swings the whole body (the torso turns, the legs
// step); in first person the body keeps the pose it had just before the punch while the attack plays (the arms stay on
// the controllers anyway). The attack: from the punch (vr.cpp) until TnMeleeManager._AttackCompleted, at least
// 0.7 s, at most 2 s; the body blends back over 0.2 s. ----
float g_held[kMaxBones * 8];
int g_heldN;
uintptr_t g_heldMesh;

bool MeleeAttacking(uintptr_t comp)
{
    DWORD at = VRMeleeAt(), now = GetTickCount();
    if (!at || now - at >= 2000) return false;
    if (now - at < 700) return true;
    static int mmOff = -2, doneOff = -2;
    static uint32_t doneMask;
    if (mmOff == -2) {
        mmOff = PropOffset("TransGame.TnRobotForm._MeleeManager");
        doneOff = PropOffset("TransGame.TnMeleeManager._AttackCompleted", &doneMask);
        Log("body: TnRobotForm._MeleeManager +%X, TnMeleeManager._AttackCompleted +%X mask %X", mmOff, doneOff, doneMask);
    }
    uintptr_t form = ObjOuter(comp);
    uint32_t mm = mmOff > 0 && form ? ReadU32(form + mmOff) : 0;
    if (!mm || doneOff <= 0 || !doneMask) return true;
    return !(ReadU32(mm + doneOff) & doneMask);
}

void MeleeHold(uintptr_t comp, float* a, int n)
{
    static DWORD endAt;
    static bool was;
    DWORD now = GetTickCount();
    bool attacking = g_cfg.showBody > 0 && MeleeAttacking(comp);
    if (attacking != was) {
        was = attacking;
        Log("body: melee attack %s (%u ms after the punch)", attacking ? "starts: the body holds its pose" : "over", now - VRMeleeAt());
        if (!attacking) endAt = now - VRMeleeAt() < 2300 ? now : 0;   // (seen late: no blend back from an old pose)
    }
    float w = attacking ? 1.0f : now - endAt < 200 ? 1.0f - (now - endAt) / 200.0f : 0.0f;
    if (w <= 0.0f || g_heldMesh != g_sk.mesh || g_heldN != n) {
        if (!attacking) {   // (the pose to hold: the last one before the attack)
            memcpy(g_held, a, n * 8 * sizeof(float));
            g_heldN = n;
            g_heldMesh = g_sk.mesh;
        }
        return;
    }
    for (int i = 0; i < n; i++) {
        float* b = a + i * 8;
        const float* h = g_held + i * 8;
        float d = b[0] * h[0] + b[1] * h[1] + b[2] * h[2] + b[3] * h[3], sg = d < 0 ? -1.0f : 1.0f, q2 = 0;
        for (int k = 0; k < 4; k++) { b[k] += (h[k] * sg - b[k]) * w; q2 += b[k] * b[k]; }
        float inv = q2 > 1e-12f ? 1.0f / sqrtf(q2) : 1.0f;
        for (int k = 0; k < 4; k++) b[k] *= inv;
        for (int k = 4; k < 8; k++) b[k] += (h[k] - b[k]) * w;
    }
}

typedef void(__fastcall* PFN_Compose)(void* comp, void* edx, float arg);
PFN_Compose g_origCompose;

// debug `composelog`: the components ComposeSpaceBases runs for (2 s)
volatile DWORD g_composeLogUntil;
uintptr_t g_composeSeen[48];
volatile long g_composeSeenN, g_composeSeenHits[48];

// The robot's head bone in the world, as animated (before first person hides it): the eyes in a scripted scene
// (camera.cpp). FMatrix rows: the axes, then the origin.
float g_headWorld[3];
float g_headEye[3], g_headFace[3];   // the eyes and the face's forward (g_headFaceOk)
bool g_headFaceOk;
volatile DWORD g_headTick;
void NoteHead(uintptr_t comp, const float* a, int n)
{
    static int l2wOff = -2;
    if (l2wOff == -2) l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    int h = g_sk.head;
    if (l2wOff <= 0 || h < 0 || h >= n) return;
    float m[16];
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&m[i], &u, 4); }
    BodyCompFrameNow(comp, m);   // (the frame it will be drawn with: walking, the last one is a step behind)
    const float* p = a + h * 8 + 4;
    for (int k = 0; k < 3; k++) g_headWorld[k] = p[0] * m[k] + p[1] * m[4 + k] + p[2] * m[8 + k] + m[12 + k];
    g_headFaceOk = FaceWorld(a, n, m, g_headEye, g_headFace);
    g_headTick = GetTickCount();
}

// [VR] VehicleSeatOnMesh (user, 2026-11-16: "the helicopter's or the plane's model keeps flying into the camera or
// covering the view when I move my head"; then: "don't work with the mesh - move the camera to a better place and fix
// it relative to a fitting part of the mesh"). The vehicle form is its own mesh (g_vehComp) and it tilts in flight (the
// Vortex helicopter: 5 deg nose down hovering, 9 flying forward, rolled 8 in a turn) while the seat stood on the pawn's
// place and yaw alone - the rotor and the body swung into the eyes. Now the seat rides on the vehicle's body bone
// (C_Body_XB, else the root's first child): its place and turn against the pawn are taken once the transform is over
// and again while the vehicle stands still (hovering), and the seat moves as the bone has moved and turned from there.
// Only the place follows - the view's horizon stays level. The vehicle's frame is foreseen as the robot's is.
// the vehicle mesh's skeleton (parents, names; kept apart from the robot's g_sk)
static struct { uintptr_t mesh; int n; int parent[512]; char name[512][40]; char meshName[64]; } g_vsk;
static bool ResolveVehicleSkeleton(uintptr_t mesh)
{
    if (g_vsk.mesh == mesh) return g_vsk.n > 0;
    g_vsk.mesh = mesh;
    g_vsk.n = 0;
    int idx = (int)ReadU32(mesh + kMeshRefIndex);
    uintptr_t table = ReadU32((uintptr_t)g_exe + kRefTableRva);
    if (idx < 0 || !table) return false;
    uintptr_t bones = ReadU32(table + idx * 0x20 + 8);
    int n = (int)ReadU32(table + idx * 0x20 + 12);
    if (!bones || n <= 0 || n > 512) return false;
    for (int i = 0; i < n; i++) {
        uintptr_t b = bones + i * kBoneSize;
        g_vsk.parent[i] = (int)ReadU32(b + kBoneParent);
        if (g_vsk.parent[i] >= i) g_vsk.parent[i] = -1;
        if (!FNameStr(ReadU32(b + kBoneName), g_vsk.name[i], sizeof g_vsk.name[i])) strcpy_s(g_vsk.name[i], "?");
    }
    g_vsk.n = n;
    char nm[160] = "?";
    ObjPath(mesh, nm, sizeof nm);
    ObjName(mesh, g_vsk.meshName, sizeof g_vsk.meshName);
    Log("body: the vehicle mesh %s: %d bones", nm, n);
    return true;
}
// the vehicle's frame as it will be drawn (as BodyCompFrameNow: the compose still holds the frame drawn last)
static void VehicleFrameNow(uintptr_t comp, float l2w[16])
{
    float loc[3];
    int yaw;
    if (!g_vehDrawn.ok || comp != g_vehDrawn.comp || !ReadPawnPlace(CameraFirstPersonPawn(), loc, &yaw)) return;
    for (int i = 0; i < 15; i++)
        if (fabsf(l2w[i] - g_vehDrawn.l2w[i]) > 1e-3f) return;
    float d[3] = { loc[0] - g_vehDrawn.loc[0], loc[1] - g_vehDrawn.loc[1], loc[2] - g_vehDrawn.loc[2] };
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 400.0f * 400.0f) return;
    float t = (float)(short)(uint16_t)(yaw - g_vehDrawn.yaw) * (6.2831853f / 65536.0f);
    float c = cosf(t), s = sinf(t);
    auto turn = [c, s](float* v) { float x = v[0], y = v[1]; v[0] = x * c - y * s; v[1] = x * s + y * c; };
    turn(l2w); turn(l2w + 4); turn(l2w + 8);
    float p[3] = { l2w[12] - g_vehDrawn.loc[0], l2w[13] - g_vehDrawn.loc[1], l2w[14] - g_vehDrawn.loc[2] };
    turn(p);
    for (int i = 0; i < 3; i++) l2w[12 + i] = loc[i] + p[i];
}
static Mat3 L2WRot(const float* m)   // a LocalToWorld's axes (rows of the FMatrix), unscaled, as Mat3 columns
{
    Mat3 r;
    for (int c = 0; c < 3; c++) {
        Vec3 v = Nrm(Vec3{ m[c * 4], m[c * 4 + 1], m[c * 4 + 2] });
        r.m[0][c] = v.x; r.m[1][c] = v.y; r.m[2][c] = v.z;
    }
    return r;
}
static Mat3 Orthonormal(const Mat3& r)
{
    Vec3 x = Nrm(r.col(0)), z = Nrm(Cross(x, r.col(1))), y = Cross(z, x);
    Mat3 o;
    o.m[0][0] = x.x; o.m[1][0] = x.y; o.m[2][0] = x.z;
    o.m[0][1] = y.x; o.m[1][1] = y.y; o.m[2][1] = y.z;
    o.m[0][2] = z.x; o.m[1][2] = z.y; o.m[2][2] = z.z;
    return o;
}
static struct { uintptr_t mesh; int bone; bool rest; Mat3 rot; Vec3 pos; DWORD settleAt, at; } g_seatRest;
static struct { float shift[3]; DWORD tick; } g_seatShift;
static void VehicleSeatCompose(uintptr_t comp, const float* a, int n)
{
    static int l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    static uintptr_t planeCls = FindObject("TransGame.TnPlaneForm");
    if (g_seatRest.mesh != g_vsk.mesh) {
        g_seatRest.mesh = g_vsk.mesh;
        g_seatRest.rest = false;
        g_seatRest.bone = n > 1 ? 1 : 0;
        for (int i = 0; i < n; i++) if (!strcmp(g_vsk.name[i], "C_Body_XB")) { g_seatRest.bone = i; break; }
        Log("body: the seat rides on the vehicle's bone %d %s", g_seatRest.bone, g_seatRest.bone < n ? g_vsk.name[g_seatRest.bone] : "?");
    }
    uintptr_t pawn = CameraFirstPersonPawn();
    uintptr_t form = ObjOuter(comp);
    int mode = g_cfg.vehicleSeatOnMesh;
    float seat[3], loc[3];
    int yaw;
    bool on = mode > 0 && (mode >= 2 || (planeCls && form && IsA(form, planeCls))) && l2wOff > 0 && n == g_vsk.n &&
              g_seatRest.bone < n && !CameraSceneOn() && CameraVehicleSeatNow(seat) && ReadPawnPlace(pawn, loc, &yaw);
    DWORD now = GetTickCount();
    if (!on || WeaponsTransforming()) { g_seatRest.rest = false; g_seatRest.settleAt = 0; return; }
    // the vehicle's frame and the pawn's place as read together at the last draw (what the eyes saw); the compose's
    // own read (foreseen) is the fallback
    float m[16], mc[16];
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&mc[i], &u, 4); }
    VehicleFrameNow(comp, mc);
    float locNow[3] = { loc[0], loc[1], loc[2] };
    bool drawn = g_vehDrawn.ok && g_vehDrawn.comp == comp;
    if (drawn) { memcpy(m, g_vehDrawn.l2w, sizeof m); memcpy(loc, g_vehDrawn.loc, sizeof loc); yaw = g_vehDrawn.yaw; }
    else memcpy(m, mc, sizeof m);
    const float* ba = a + g_seatRest.bone * 8;
    Vec3 pw = { ba[4] * m[0] + ba[5] * m[4] + ba[6] * m[8] + m[12], ba[4] * m[1] + ba[5] * m[5] + ba[6] * m[9] + m[13],
                ba[4] * m[2] + ba[5] * m[6] + ba[6] * m[10] + m[14] };
    Mat3 ry = RotatorToMat(0, yaw, 0), ryT = Tr(ry);
    Mat3 rr = Mul(ryT, Mul(L2WRot(m), BoneRot(ba)));   // the bone's turn in the pawn's yaw frame
    Vec3 pr = Mul(ryT, Vec3{ pw.x - loc[0], pw.y - loc[1], pw.z - loc[2] });
    Vec3 sy = Mul(ryT, Vec3{ seat[0], seat[1], seat[2] });   // the seat (forward right up from the pawn)
    bool still = !PawnMoving(pawn);
    if (!g_seatRest.rest) {
        if (!g_seatRest.settleAt) g_seatRest.settleAt = now;
        if (now - g_seatRest.settleAt < 400) return;
        g_seatRest.rot = rr;
        g_seatRest.pos = pr;
        g_seatRest.rest = true;
        g_seatRest.at = now;
        float rel[3], ax[3][3];
        Vec3 ey = { 0, 0, 0 };
        if (CameraHeadPose(rel, ax)) ey = Mul(ryT, Vec3{ rel[0], rel[1], rel[2] });
        Log("body: the seat's rest on the vehicle taken (%s): the bone %.0f %.0f %.0f from the pawn (forward right up), the seat "
            "%.0f %.0f %.0f, the eyes %.0f %.0f %.0f", still ? "standing still" : "moving - again once still", pr.x, pr.y, pr.z,
            sy.x, sy.y, sy.z, ey.x, ey.y, ey.z);
    } else if (still) {
        float dt = (now - g_seatRest.at) * 0.001f;
        float k = 1.0f - expf(-(dt < 0.1f ? dt : 0.1f) / 0.5f);
        g_seatRest.pos = Add(g_seatRest.pos, Scl(Sub(pr, g_seatRest.pos), k));
        Mat3 bl;
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) bl.m[r][c] = g_seatRest.rot.m[r][c] + (rr.m[r][c] - g_seatRest.rot.m[r][c]) * k;
        g_seatRest.rot = Orthonormal(bl);
    }
    g_seatRest.at = now;
    Mat3 t = Mul(rr, Tr(g_seatRest.rot));   // the bone's turn since its rest
    Vec3 sh = Sub(Add(pr, Mul(t, Sub(sy, g_seatRest.pos))), sy);
    if (Len(sh) > 300.0f) return;   // (something is off: no move)
    Vec3 sw = Mul(ry, sh);
    g_seatShift.shift[0] = sw.x; g_seatShift.shift[1] = sw.y; g_seatShift.shift[2] = sw.z;
    g_seatShift.tick = now;
    static DWORD told;
    if (Len(sh) > 8.0f && now - told > 4000) {
        told = now;
        int pp, py, pro;
        MatToRotator(t, pp, py, pro);
        Vec3 od = Mul(ryT, Vec3{ m[12] - loc[0], m[13] - loc[1], m[14] - loc[2] });
        Vec3 oc = Mul(ryT, Vec3{ mc[12] - locNow[0], mc[13] - locNow[1], mc[14] - locNow[2] });
        Log("body: the seat moves with the vehicle %.0f %.0f %.0f uu (forward right up; its body turned %.0f pitch %.0f roll; "
            "the mesh's origin from the pawn %.0f %.0f %.0f as drawn%s, %.0f %.0f %.0f as read now)",
            sh.x, sh.y, sh.z, (short)(uint16_t)pp * (360.0f / 65536.0f), (short)(uint16_t)pro * (360.0f / 65536.0f),
            od.x, od.y, od.z, drawn ? "" : " (none)", oc.x, oc.y, oc.z);
    }
}

// The robot mesh's yaw in the world (its LocalToWorld's X axis, Unreal rotation units): camera.cpp turns a puppet's
// mesh yaw into a pawn-like yaw with the pawn's own mesh - pawn yaw difference.
float g_robotMeshYaw;
volatile DWORD g_robotMeshYawTick;
static float MeshYaw(uintptr_t comp)
{
    static int l2wOff = -2;
    if (l2wOff == -2) l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (l2wOff <= 0) return 0.0f;
    uint32_t a = ReadU32(comp + l2wOff), b = ReadU32(comp + l2wOff + 4);
    float x, y;
    memcpy(&x, &a, 4); memcpy(&y, &b, 4);
    float yaw = atan2f(y, x) * 65536.0f / 6.2831853f;
    return yaw < 0.0f ? yaw + 65536.0f : yaw;
}

// The player's puppets in a cinematic (camera.cpp asks for them while a scripted view plays far from the pawn).
volatile DWORD g_puppetWantTick;
volatile uintptr_t g_puppetUsed;     // the puppet the eyes are in: its head is hidden (fresh: g_puppetUsedTick)
volatile DWORD g_puppetUsedTick;
struct Puppet { uintptr_t comp; float head[3]; float yaw; float boneYaw; DWORD tick; float eye[3], face[3]; };

// The yaw (UU) of a bone's X axis in its component (FBoneAtom quat xyzw at a[b*8]): a turn the animation makes
// inside the component (root motion left in the bones) - the component's own yaw does not show it.
static float BoneCompYaw(const float* a, int b)
{
    const float* q = a + b * 8;
    float x = 1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2]), y = 2.0f * (q[0] * q[1] + q[3] * q[2]);
    return atan2f(y, x) * 65536.0f / 6.2831853f;
}
static float WrapUU(float d) { return remainderf(d, 65536.0f); }

// [VR] BodyFacesHead: the pawn turns with the aim (the right controller is the game's aim), and the whole robot with
// it - turning the gun hand swung the other arm's shoulder and elbow round with it ("the other hand follows the gun
// hand"). The skeleton is turned (before the arms are solved) to a body yaw that follows the head, as TWFC-VR's:
// it stays while the head looks round and steps round once the head is 50 degrees off it (never more than 90);
// walking lines it up with the head at once.
static void TurnBodyToHead(uintptr_t comp, float* a, int n)
{
    static float bodyYaw;   // world, UU
    static DWORD at;
    static bool stepping;
    DWORD now = GetTickCount();
    uintptr_t pawn = CameraFirstPersonPawn();
    float head;
    g_bodyTurn = 0.0f;
    if (!g_cfg.bodyFacesHead || !pawn || CameraSceneOn() || CameraSpecialMove() || WeaponsMountedTurret(pawn) || !CameraHeadYaw(&head)) { at = 0; return; }
    static int locOff = -2, rotOff, velOff, l2wOff;
    if (locOff == -2) {
        locOff = PropOffset("Engine.Actor.Location");
        rotOff = PropOffset("Engine.Actor.Rotation");
        velOff = PropOffset("Engine.Actor.Velocity");
        l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    }
    if (locOff <= 0 || rotOff <= 0 || velOff <= 0 || l2wOff <= 0) return;
    float dt = at && now - at < 500 ? (now - at) / 1000.0f : -1.0f;
    at = now;
    float v[2], loc[3];
    for (int i = 0; i < 2; i++) { uint32_t u = ReadU32(pawn + velOff + i * 4); memcpy(&v[i], &u, 4); }
    for (int i = 0; i < 3; i++) { uint32_t u = ReadU32(pawn + locOff + i * 4); memcpy(&loc[i], &u, 4); }
    bool walking = v[0] * v[0] + v[1] * v[1] > 150.0f * 150.0f;
    const float deg = 65536.0f / 360.0f;
    if (dt < 0) { bodyYaw = head; stepping = false; }
    float off = WrapUU(head - bodyYaw);
    if (walking || fabsf(off) > 50.0f * deg) stepping = true;
    if (stepping && dt > 0) {
        bodyYaw += off * (1.0f - expf(-dt * (walking ? 10.0f : 6.0f)));
        off = WrapUU(head - bodyYaw);
        if (!walking && fabsf(off) < 3.0f * deg) stepping = false;
    }
    off = fminf(fmaxf(off, -90.0f * deg), 90.0f * deg);
    bodyYaw = fmodf(head - off + 65536.0f, 65536.0f);
    int pawnYaw = (int)(ReadU32(pawn + rotOff + 4) & 0xFFFF);
    float l2w[16];
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2w[i], &u, 4); }
    BodyCompFrameNow(comp, l2w);
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    float scale = Len(rx);
    if (scale < 1e-4f) return;
    // The component transform can lag or jump during scene transitions.  Do not
    // calibrate its offset against the pawn at that instant: the bad offset would
    // persist and turn the legs away from the headset.  Pawn yaw is the stable
    // aim basis the unmodified skeleton follows.
    float turn = WrapUU(bodyYaw - (float)pawnYaw);
    // [VR] The legs not turned by the aim (user, 2026-11-17: "the legs still turn after the gun hand"). The game turns
    // the pawn with the aim and plays its turn in place: the hips - and the legs on them - lag the pawn's turns, then
    // step round (MockXR, Vortex: the hips 20 deg either way in the component at each 20 deg turn of the hand, idle
    // stances 9 and 29 deg off a straight walk's). Turned to the head, the legs moved whenever the gun turned. Standing,
    // the lower body (the hips and all on them but the spine) is turned back to the hips' yaw of a straight walk -
    // learned while walking straight ahead, the hips' yaw when play began until then; walking, the gait is the game's.
    {
        static uintptr_t nMesh;
        static float hipsN, legW, learnT;
        static int upper = -2;
        int hips = g_sk.yawBone;
        if (nMesh != g_sk.mesh) {
            nMesh = g_sk.mesh; learnT = 0.0f; legW = 1.0f; upper = -1;
            hipsN = hips >= 0 && hips < n ? BoneCompYaw(a, hips) : 0.0f;
            for (int c = 0; c < n; c++)
                if (g_sk.parent[c] == hips && g_sk.head >= 0 && IsUnder(g_sk.head, c)) { upper = c; break; }
            Log("body: legs kept from the aim's turns: hips bone %d %s, the spine from %d %s, hips yaw %.1f to begin",
                hips, hips >= 0 ? g_sk.name[hips] : "-", upper, upper >= 0 ? g_sk.name[upper] : "-", hipsN / deg);
        }
        if (g_cfg.legsKeep && hips > 0 && hips < n && dt > 0) {
            float h = BoneCompYaw(a, hips);
            float speed = sqrtf(v[0] * v[0] + v[1] * v[1]);
            float moveDir = atan2f(v[1], v[0]) * 65536.0f / 6.2831853f;
            bool straight = speed > 300.0f && fabsf(WrapUU(moveDir - (float)pawnYaw)) < 20.0f * deg;
            if (straight) {
                learnT += dt;
                hipsN = fmodf(hipsN + WrapUU(h - hipsN) * fminf(1.0f, dt * (learnT < 1.0f ? 3.0f : 0.7f)) + 65536.0f, 65536.0f);
            }
            legW += ((walking ? 0.0f : 1.0f) - legW) * fminf(1.0f, dt * 8.0f);
            float phi = WrapUU(hipsN - h) * legW;
            phi = fminf(fmaxf(phi, -60.0f * deg), 60.0f * deg);
            if (fabsf(phi) > 0.2f * deg) {
                Mat3 rz = RotatorToMat(0, (int)phi & 0xFFFF, 0);
                Vec3 piv = V3(a + hips * 8 + 4);
                for (int i = 0; i < n; i++) {
                    if (!IsUnder(i, hips) || (upper >= 0 && IsUnder(i, upper))) continue;
                    float* bb = a + i * 8;
                    Vec3 p = Add(piv, Mul(rz, Sub(V3(bb + 4), piv)));
                    SetBoneRot(bb, Mul(rz, BoneRot(bb)));
                    bb[4] = p.x; bb[5] = p.y; bb[6] = p.z;
                }
            }
            static DWORD said;
            if (now - said > (g_legsLogFast ? 200u : 10000u)) {
                said = now;
                Log("body: legs kept: hips %.1f deg in the animation, %.1f after (a straight walk's %.1f, %s), turned %.1f, weight %.2f",
                    h / deg, BoneCompYaw(a, hips) / deg, hipsN / deg, learnT >= 1.0f ? "learned" : "the start's", phi / deg, legW);
            }
        }
    }
    // [VR] The body under the eyes (user, 2026-11-16: "the body goes ahead of you when the left stick moves the
    // character, any way - not the hands, not walking in the room; it did not before the Boneworks body"): the eyes sit
    // EyeForward ahead of the pawn along the room's forward (camera.cpp's body yaw), the robot's head as far ahead along
    // its own facing. Turned about the pawn, a head turned θ in the room left the body 15 (1 - cos θ) cm ahead of the
    // eyes and 15 sin θ cm aside (MockXR, θ 60: 7.5 ahead, 13 aside), and walking - the body squares up to the head at
    // once - brought it out whichever way the stick pointed. The turned skeleton slides so its head's upright line is
    // the eyes' again: it turns about that line, as a body turns under its head.
    Vec3 slide = { 0, 0, 0 };
    float roomYaw, fwd;
    if (g_cfg.legsUnderHead && CameraEyeForward(&roomYaw, &fwd)) {
        const float r = 6.2831853f / 65536.0f;
        slide = { fwd * (cosf(roomYaw * r) - cosf(bodyYaw * r)), fwd * (sinf(roomYaw * r) - sinf(bodyYaw * r)), 0.0f };
    }
    if (fabsf(turn) < 1.0f && Len(slide) < 0.05f) return;
    g_bodyTurn = turn;
    CompFrame cf;
    cf.rot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
    cf.scale = scale;
    cf.pos = V3(l2w + 12);
    Vec3 slideC = Scl(DirToComp(cf, slide), 1.0f / scale);
    // the world turn about the pawn's upright line, in component space
    Mat3 t = Mul(Mul(Tr(cf.rot), RotatorToMat(0, (int)turn & 0xFFFF, 0)), cf.rot);
    Vec3 piv = ToComp(cf, { loc[0], loc[1], loc[2] });
    for (int i = 0; i < n; i++) {
        float* b = a + i * 8;
        Vec3 p = Add(Add(piv, Mul(t, Sub(V3(b + 4), piv))), slideC);
        SetBoneRot(b, Mul(t, BoneRot(b)));
        b[4] = p.x; b[5] = p.y; b[6] = p.z;
    }
    static DWORD told;
    if (now - told > 10000) {
        told = now;
        Log("body: turned to the head's way: %.0f deg from the aim's, slid %.1f uu under the eyes", turn / deg, Len(slide));
    }
}
// the pawn's pelvis yaw as play has it (low-passed out of scenes), now; the chosen puppet's
static float g_boneYawCal, g_pawnBoneYaw, g_puppetBoneYaw;
static bool g_boneYawCalOk;
static DWORD g_pawnBoneYawTick, g_puppetBoneYawTick;
Puppet g_puppets[4];
CRITICAL_SECTION g_puppetLock;
bool g_puppetLockInit;

static bool IsPlayerPuppet(uintptr_t comp)
{
    static struct { uintptr_t comp, actor; bool ok; } seen[32];
    static int n, next;
    static uintptr_t pkgAt;
    static int setOff = -2, hidOff = -2;
    static uint32_t hidMask;
    static uintptr_t cls;
    if (setOff == -2) {
        setOff = PropOffset("TransGame.TnMeshSetActorMAT.MeshSet");
        hidOff = PropOffset("Engine.Actor.bHidden", &hidMask);
        cls = FindObject("TransGame.TnMeshSetActorMAT");
        Log("body: TnMeshSetActorMAT %08X, .MeshSet +%X", (unsigned)cls, setOff);
    }
    if (setOff <= 0 || !cls || hidOff <= 0 || !hidMask) return false;
    uintptr_t actor = ObjOuter(comp);
    if (!actor) return false;
    if (pkgAt != g_playerCharPkg) { n = 0; pkgAt = g_playerCharPkg; }
    int i = 0;
    for (; i < n; i++) if (seen[i].comp == comp && seen[i].actor == actor) break;
    if (i == n) {
        bool ok = false;
        if (pkgAt && IsObject(actor) && IsA(actor, cls)) {
            uintptr_t set = ReadU32(actor + setOff);
            ok = IsObject(set) && Outermost(set) == pkgAt;
            char an[120] = "?", sn[120] = "?";
            ObjName(actor, an, sizeof an);
            ObjName(set, sn, sizeof sn);
            Log("body: cinematic puppet %s (%s)%s", an, sn, ok ? " - the player's" : "");
        }
        if (n < 32) i = n++;
        else i = next++ % 32;
        seen[i].comp = comp; seen[i].actor = actor; seen[i].ok = ok;
    }
    return seen[i].ok && !(ReadU32(actor + hidOff) & hidMask);
}

static void NotePuppet(uintptr_t comp, float* a, int n)
{
    static int l2wOff = -2;
    if (l2wOff == -2) l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    int h = g_sk.head;
    if (l2wOff <= 0 || h < 0 || h >= n || n != g_sk.n || !IsPlayerPuppet(comp)) return;
    float m[16];
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&m[i], &u, 4); }
    const float* p = a + h * 8 + 4;
    Puppet q;
    q.comp = comp;
    for (int k = 0; k < 3; k++) q.head[k] = p[0] * m[k] + p[1] * m[4 + k] + p[2] * m[8 + k] + m[12 + k];
    q.yaw = MeshYaw(comp);
    q.boneYaw = g_sk.yawBone < n ? BoneCompYaw(a, g_sk.yawBone) : 0.0f;
    if (!FaceWorld(a, n, m, q.eye, q.face)) memset(q.face, 0, sizeof q.face);
    q.tick = GetTickCount();
    if (!g_puppetLockInit) return;
    EnterCriticalSection(&g_puppetLock);
    int slot = 0;
    for (int i = 0; i < 4; i++) {
        if (g_puppets[i].comp == comp) { slot = i; break; }
        if (g_puppets[i].tick < g_puppets[slot].tick) slot = i;
    }
    g_puppets[slot] = q;
    LeaveCriticalSection(&g_puppetLock);
    // the eyes are in this head: it shrinks away (the pawn's own head does the same in first person)
    if (g_puppetUsed == comp && GetTickCount() - g_puppetUsedTick < 300) {
        for (int i = 0; i < n; i++) {
            if (g_sk.hideRoot[i] != h) continue;
            float* b = a + i * 8;
            const float* t = a + h * 8;
            if (i != h) for (int k = 4; k < 7; k++) b[k] = t[k] + (b[k] - t[k]) * g_hideScale;
            b[7] *= g_hideScale;
        }
        // and its chest and shoulder pads under the eyes (what hangs on them stays: scale only)
        if (g_cfg.cutsceneHideChest)
            for (int i = 0; i < n; i++) if (g_sk.hideRoot[i] < 0 && g_sk.group[i] == 1) a[i * 8 + 7] *= g_hideScale;
    }
}

void __fastcall HookCompose(void* comp, void* edx, float arg)
{
    g_origCompose(comp, edx, arg);
    if (g_composeLogUntil && GetTickCount() < g_composeLogUntil) {
        long n = g_composeSeenN, i = 0;
        for (; i < n; i++) if (g_composeSeen[i] == (uintptr_t)comp) break;
        if (i < n) g_composeSeenHits[i]++;
        else if (n < 48) { g_composeSeen[n] = (uintptr_t)comp; g_composeSeenHits[n] = 1; g_composeSeenN = n + 1; }
    }
    static uintptr_t robotMesh;
    if (g_robotComp && (uintptr_t)comp != g_robotComp && robotMesh && g_playerCharPkg &&
        GetTickCount() - g_puppetWantTick < 500 && ReadU32((uintptr_t)comp + g_off.skelMesh) == robotMesh &&
        g_sk.mesh == robotMesh) {
        float* a = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
        int n = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
        if (a) NotePuppet((uintptr_t)comp, a, n);
        return;
    }
    if (g_vehComp && (uintptr_t)comp == g_vehComp) {
        uintptr_t vm = ReadU32((uintptr_t)comp + g_off.skelMesh);
        float* va = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
        int vn = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
        if (vm && va && CameraFirstPersonPawn() && ResolveVehicleSkeleton(vm)) VehicleSeatCompose((uintptr_t)comp, va, vn);
        return;
    }
    if (!g_robotComp || (uintptr_t)comp != g_robotComp) return;
    uintptr_t mesh = ReadU32((uintptr_t)comp + g_off.skelMesh);
    if (!mesh || !ResolveSkeleton(mesh)) return;
    robotMesh = mesh;
    float* a = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
    int n = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
    if (!a || n != g_sk.n) return;
    NoteHead((uintptr_t)comp, a, n);
    if (g_sk.yawBone < n) {
        // (before the VR edits: the game's own pose)
        g_pawnBoneYaw = BoneCompYaw(a, g_sk.yawBone);
        g_pawnBoneYawTick = GetTickCount();
        if (!CameraSceneOn()) {
            if (!g_boneYawCalOk) { g_boneYawCal = g_pawnBoneYaw; g_boneYawCalOk = true; }
            g_boneYawCal = fmodf(g_boneYawCal + WrapUU(g_pawnBoneYaw - g_boneYawCal) * 0.02f + 65536.0f, 65536.0f);
        }
    }
    g_robotMeshYaw = MeshYaw((uintptr_t)comp);
    g_robotMeshYawTick = GetTickCount();
    if (!CameraFirstPersonPawn()) return;
    // the transform (weapons.cpp): the edits fade out while the robot folds into the vehicle and back in as it
    // unfolds, so the morph plays on the game's own pose instead of popping between the VR arms and the morph
    const float bw = WeaponsBodyWeight();
    if (bw <= 0.0f) return;
    static float s_orig[8 * 512];
    const bool blend = bw < 0.999f && n <= 512;
    if (blend) memcpy(s_orig, a, n * 8 * sizeof(float));
    MeleeHold((uintptr_t)comp, a, n);
    // FBoneAtom (8 floats): quat xyzw, pos xyz, scale. Hidden parts shrink onto their top bone.
    int show = g_cfg.showBody;
    if (show == 2 && g_cfg.cutsceneHideChest && CameraSceneOn()) show = 1;   // (a scene's bow: no chest in the eyes)
    for (int i = g_dbgHideLo; i >= 0 && i <= g_dbgHideHi && i < n; i++) a[i * 8 + 7] *= g_hideScale;
    FindArms(g_sk.mesh);
    for (int i = 0; i < n; i++) {
        int r = g_sk.hideRoot[i];
        if (r < 0 && show == 0) r = g_sk.legRoot[i];
        if (r < 0) {
            // the torso (and the waist): those bones alone shrink, what hangs on them (arms, legs) stays. ShowBody=1
            // keeps the belt - the waist, the pelvis and the root join the legs (hiding them left two loose legs);
            // ShowBody=0 leaves nothing but the arms (their clavicles and all on them).
            bool hide = (g_sk.group[i] == 1 && show < 2) || (g_sk.group[i] == 2 && show == 0);
            if (show == 0 && !hide) {
                bool arm = false;
                for (const Arm& A : g_arm) {
                    int top = A.clav >= 0 ? A.clav : A.shoulder;
                    if (top >= 0 && IsUnder(i, top)) arm = true;
                }
                hide = !arm;
            }
            if (hide) a[i * 8 + 7] *= g_hideScale;
            continue;
        }
        float* b = a + i * 8;
        const float* t = a + r * 8;
        if (i != r) for (int k = 4; k < 7; k++) b[k] = t[k] + (b[k] - t[k]) * g_hideScale;
        b[7] *= g_hideScale;
    }
    LegsUnderHead((uintptr_t)comp, a, n);
    TurnBodyToHead((uintptr_t)comp, a, n);
    Crouch((uintptr_t)comp, a, n);
    ArmsIK((uintptr_t)comp, a, n);
    SizeLimbs(a, n);
    if (!blend) return;
    const float u = 1.0f - bw;   // back toward the game's pose; the head stays hidden (it is at the eyes)
    for (int i = 0; i < n; i++) {
        if (g_sk.head >= 0 && g_sk.hideRoot[i] == g_sk.head) continue;
        float* b = a + i * 8;
        const float* h = s_orig + i * 8;
        float d = b[0] * h[0] + b[1] * h[1] + b[2] * h[2] + b[3] * h[3], sg = d < 0 ? -1.0f : 1.0f, q2 = 0;
        for (int k = 0; k < 4; k++) { b[k] += (h[k] * sg - b[k]) * u; q2 += b[k] * b[k]; }
        float inv = q2 > 1e-12f ? 1.0f / sqrtf(q2) : 1.0f;
        for (int k = 0; k < 4; k++) b[k] *= inv;
        for (int k = 4; k < 8; k++) b[k] += (h[k] - b[k]) * u;
    }
}
}

void BodyDebugGunSkel(uintptr_t weapon) { GunSkelLog(weapon); }

// [VR] VehicleSeatOnMesh: the seat's move with the vehicle (world axes, uu) - camera.cpp adds it to the seat
bool BodyVehicleSeatShift(float out[3])
{
    if (GetTickCount() - g_seatShift.tick > 250) return false;
    memcpy(out, g_seatShift.shift, sizeof g_seatShift.shift);
    return true;
}
// a vehicle's own seat when the ini has none for its form (forward, up, right uu from the pawn along its yaw): the
// Vortex helicopter's eyes sat behind its mast and over the rotor's disc (the pawn's place is behind the mast) - now
// over the nose's top, in front of the mast and well under the disc (MockXR: 250 forward / 88 up had a blade over the
// top third of a hover; at 300 / 70 a hover is clean, looking down shows the nose's tip, the blades pass only over
// the top of the view in fast flight, when the disc tips forward with the body, and a 30 cm lean back stays over the
// hull)
bool BodyVehicleSeatDefault(float v[3])
{
    if (g_cfg.vehicleSeatOnMesh <= 0 || !g_vsk.n || !g_vehComp) return false;
    if (!strcmp(g_vsk.meshName, "VH_Vortex_SKEL")) { v[0] = 300.0f; v[1] = 70.0f; v[2] = 17.0f; return true; }
    return false;
}

// The walk check (user, 2026-11-15: "pushing the stick, the hands are a little ahead of the controllers and the body
// goes ahead of you - forward, back, left and right alike"; MockXR shows none): at each pair's draw, after the eyes'
// late latch, the drawn hands against the controllers as the player sees them (the eyes + the hand's offset from the
// head), in the controller's own axes - the same standing and walking if nothing trails. Logged while walking, 1 a
// second for the first 20 (then 1 in 30 s), and a standing line after each walk to compare with:
//   body: walk check walking: step <f r> cm | <foresight> | rhand <f r u> lhand <f r u> cm (controller axes) | ...
// debug `drawlog <s>`: each 2nd frame, the eyes, the robot's frame, its hands and the IK's grip targets against the
// pawn / the eyes, in the pawn's axes (cm: forward, right, up).
static void WalkCheck(const float* step, const float* eye, const float* hr, const float* hl, const float* lt, bool latched)
{
    DWORD now = GetTickCount();
    static DWORD movedAt, toldAt, standAt;
    static int lines;
    bool walking = step[0] * step[0] + step[1] * step[1] > 0.25f;   // (> 0.5 cm a frame)
    if (walking) movedAt = now;
    if (lines >= 60) return;
    if (walking && now - toldAt > (lines < 20 ? 1000u : 30000u)) toldAt = now;
    else if (!walking && toldAt > standAt && now - movedAt > 700) standAt = toldAt = now;
    else return;
    lines++;
    float hax[3][3], hrel[3], head[3], hdax[3][3];
    float rc[3] = {}, lc[3] = {};
    for (int s = 0; s < 2; s++) {
        const float* h = s ? hr : hl;
        if (!h || !CameraHandPose(s, hrel, hax) || !CameraHeadPose(head, hdax)) continue;
        float d[3];   // the drawn hand - the controller where the player sees it (the eyes + its offset from the head)
        for (int i = 0; i < 3; i++) d[i] = h[i] - (eye[i] + hrel[i] - head[i]);
        float* o = s ? rc : lc;
        for (int c = 0; c < 3; c++) o[c] = (d[0] * hax[c][0] + d[1] * hax[c][1] + d[2] * hax[c][2]) * (100.0f / CameraWorldScale());
    }
    Log("body: walk check %s: step %.1f %.1f cm | pose frame %s | rhand %.1f %.1f %.1f lhand %.1f %.1f %.1f cm "
        "(controller axes) | latch%s %.1f %.1f", walking ? "walking" : "standing", step[0], step[1],
        kForesight[g_foresight < 0 || g_foresight > 5 ? 1 : g_foresight], rc[0], rc[1], rc[2], lc[0], lc[1], lc[2],
        latched ? "" : "(off)", lt[0], lt[1]);
}

void BodyDrawLog(const float eye[3], const float latch[3], bool latched, bool debug)
{
    static int l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    uintptr_t comp = g_robotComp;
    float loc[3];
    int yaw;
    if (l2wOff <= 0 || !comp || !ReadPawnPlace(CameraFirstPersonPawn(), loc, &yaw)) return;
    float m[16];
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&m[i], &u, 4); }
    const float* a = (const float*)ReadU32(comp + g_off.spaceBases);
    int n = (int)ReadU32(comp + g_off.spaceBases + 4);
    float t = (float)yaw * (6.2831853f / 65536.0f), c = cosf(t), s = sinf(t), k = 100.0f / CameraWorldScale();
    float hy;   // (debug: the head's axes - "ahead of you" is where you look; the walk check keeps the pawn's)
    if (debug && CameraHeadYaw(&hy)) { t = hy * (6.2831853f / 65536.0f); c = cosf(t); s = sinf(t); }
    auto local = [&](const float* w, const float* o, float* out) {   // w - o in the pawn's (debug: the head's) axes, cm
        float d[3] = { w[0] - o[0], w[1] - o[1], w[2] - o[2] };
        out[0] = (d[0] * c + d[1] * s) * k;
        out[1] = (-d[0] * s + d[1] * c) * k;
        out[2] = d[2] * k;
    };
    auto bone = [&](int b, float* w) -> bool {
        if (!a || b < 0 || b >= n) return false;
        const float* p = a + b * 8 + 4;
        for (int r = 0; r < 3; r++) w[r] = p[0] * m[r] + p[1] * m[4 + r] + p[2] * m[8 + r] + m[12 + r];
        return true;
    };
    static float last[3];
    static int frame;
    float step[3], e[3], rob[3], hr[3] = {}, hl[3] = {}, gr[3] = {}, w[3], lt[3];
    const float zero[3] = {};
    local(loc, last, step);
    memcpy(last, loc, sizeof last);
    local(latch, zero, lt);
    if (!debug) {
        float wr[3], wl[3];
        bool r = bone(g_arm[1].hand, wr), l = bone(g_arm[0].hand, wl);
        WalkCheck(step, eye, r ? wr : nullptr, l ? wl : nullptr, lt, latched);
        return;
    }
    if (++frame % 2) return;
    local(eye, loc, e);
    local(m + 12, eye, rob);
    if (bone(g_arm[1].hand, w)) local(w, eye, hr);
    if (bone(g_arm[0].hand, w)) local(w, eye, hl);
    local(g_gripWorld[1], eye, gr);
    float want[3] = {}, hrel[3], hax[3][3], head[3];
    if (CameraHandPose(1, hrel, hax) && CameraHeadPose(head, hax)) {
        float d[3] = { hrel[0] - head[0], hrel[1] - head[1], hrel[2] - head[2] };
        local(d, zero, want);
    }
    float rs[3] = {}, ls[3] = {}, th[3] = {}, an[3] = {}, pv[3] = {}, w2[3];
    if (bone(g_arm[1].shoulder, w)) local(w, eye, rs);
    if (bone(g_arm[0].shoulder, w)) local(w, eye, ls);
    // (by name: g_leg is only looked up once the player crouches)
    static int thL = -2, thR, anL, anR, hips;
    static uintptr_t legMesh;
    if (thL == -2 || legMesh != g_sk.mesh) {
        legMesh = g_sk.mesh;
        thL = FindBone("L_Leg01_Thigh_XB"); thR = FindBone("R_Leg01_Thigh_XB");
        anL = FindBone("L_Leg03_Ankle_XB"); anR = FindBone("R_Leg03_Ankle_XB");
        hips = FindBone("C_Spine00_Hips_XB");
    }
    if (bone(thL, w) && bone(thR, w2)) {
        for (int i = 0; i < 3; i++) w[i] = 0.5f * (w[i] + w2[i]);
        local(w, eye, th);
    }
    if (bone(anL, w) && bone(anR, w2)) {
        for (int i = 0; i < 3; i++) w[i] = 0.5f * (w[i] + w2[i]);
        local(w, eye, an);
    }
    if (bone(hips, w)) local(w, eye, pv);
    {   // the other meshes drawn with the robot (the gun's, the form's attachments): their origin against the robot's
        static int attOff = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
        static uint32_t hidMask;
        static int hidOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &hidMask);
        uintptr_t list[24];
        int ln = GunMeshComps(g_poseWeapon, list, 8), gn = ln;
        uintptr_t form = ObjOuter(comp);
        if (form && attOff > 0) {
            uintptr_t data = ReadU32(form + attOff);
            uint32_t na = ReadU32(form + attOff + 4);
            for (uint32_t i = 0; data && i < na && i < 32 && ln < 24; i++) {
                uintptr_t c = ReadU32(data + i * 4);
                if (IsObject(c) && c != comp && !(hidOff > 0 && (ReadU32(c + hidOff) & hidMask))) list[ln++] = c;
            }
        }
        char buf[900];
        int at = 0;
        for (int i = 0; i < ln && at < (int)sizeof buf - 40; i++) {
            float o[3], d[3];
            for (int r = 0; r < 3; r++) { uint32_t u = ReadU32(list[i] + l2wOff + (12 + r) * 4); memcpy(&o[r], &u, 4); }
            local(o, m + 12, d);
            at += sprintf_s(buf + at, sizeof buf - at, " %s%.1f,%.1f,%.1f", i == gn ? "| att " : "", d[0], d[1], d[2]);
        }
        Log("drawlog: other meshes - robot (gun %d):%s", gn, ln ? buf : " none");
    }
    float myaw = atan2f(m[1], m[0]) * 57.29578f - t * 57.29578f;   // the mesh's yaw against the head's
    Log("drawlog: shoulders r %.1f %.1f %.1f l %.1f %.1f %.1f | pelvis %.1f %.1f %.1f thighs %.1f %.1f %.1f ankles "
        "%.1f %.1f %.1f | mesh yaw %.1f", rs[0], rs[1], rs[2], ls[0], ls[1], ls[2], pv[0], pv[1], pv[2], th[0], th[1],
        th[2], an[0], an[1], an[2], remainderf(myaw, 360.0f));
    Log("drawlog: step %.1f %.1f | eye-pawn %.1f %.1f %.1f | latch%s %.1f %.1f | robot-eye %.1f %.1f %.1f | "
        "rhand-eye %.1f %.1f %.1f | rgrip-eye %.1f %.1f %.1f want %.1f %.1f %.1f | lhand-eye %.1f %.1f %.1f",
        step[0], step[1], e[0], e[1], e[2], latched ? "" : "(off)", lt[0], lt[1], rob[0], rob[1], rob[2],
        hr[0], hr[1], hr[2], gr[0], gr[1], gr[2], want[0], want[1], want[2], hl[0], hl[1], hl[2]);
}

// debug `armparts`: the robot's body parts (the robot form's _MeshAttachments): mesh, hidden, scale
void BodyDebugParts()
{
    static int attOff = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
    static uint32_t hidMask;
    static int hidOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &hidMask);
    static int scaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
    static int smOff = PropOffset("Engine.StaticMeshComponent.StaticMesh");
    static uintptr_t smc = FindObject("Engine.SkeletalMeshComponent");
    uintptr_t rc = g_robotComp, form = rc ? ObjOuter(rc) : 0;
    if (!form || attOff <= 0) { Log("armparts: no robot form"); return; }
    uintptr_t data = ReadU32(form + attOff);
    uint32_t n = ReadU32(form + attOff + 4);
    Log("armparts: %u parts (HiddenGame +%X/%X, Scale +%X)", n, hidOff, hidMask, scaleOff);
    for (uint32_t i = 0; data && i < n && i < 64; i++) {
        uintptr_t c = ReadU32(data + i * 4);
        if (!IsObject(c)) continue;
        char cn[100] = "?", mn[120] = "-";
        ObjName(c, cn, sizeof cn);
        uintptr_t m = IsA(c, smc) ? ReadU32(c + g_off.skelMesh) : smOff > 0 ? ReadU32(c + smOff) : 0;
        if (IsObject(m)) ObjName(m, mn, sizeof mn);
        float sc = 0;
        if (scaleOff > 0) { uint32_t u = ReadU32(c + scaleOff); memcpy(&sc, &u, 4); }
        Log("armparts: [%u] %s %08X %s hidden %d scale %.3f", i, cn, (unsigned)c, mn,
            hidOff > 0 ? (ReadU32(c + hidOff) & hidMask) != 0 : -1, sc);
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
    if (!g_puppetLockInit) { InitializeCriticalSection(&g_puppetLock); g_puppetLockInit = true; }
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

void BodyWantPuppet() { g_puppetWantTick = GetTickCount(); }

// how far the pelvis is turned inside the animation (UU, + = the yaw's way) from where play holds it: the pawn's, or
// with puppet the puppet's chosen by BodyPuppetHead; false until play has been seen or when not fresh
bool BodyBoneYawDelta(bool puppet, float* d)
{
    DWORD t = puppet ? g_puppetBoneYawTick : g_pawnBoneYawTick;
    if (!g_boneYawCalOk || GetTickCount() - t > 250) return false;
    *d = WrapUU((puppet ? g_puppetBoneYaw : g_pawnBoneYaw) - g_boneYawCal);
    return true;
}

bool BodyRobotMeshYaw(float* yaw)
{
    if (GetTickCount() - g_robotMeshYawTick > 250) return false;
    *yaw = g_robotMeshYaw;
    return true;
}

// the nearest of the player's puppets posed in the last 250 ms within maxDist of `at`: its head bone and mesh yaw;
// the chosen one's head is hidden from then on (while asked for)
bool BodyPuppetHead(const float at[3], float maxDist, float head[3], float* meshYaw, float eye[3], float face[3])
{
    if (!g_puppetLockInit) return false;
    DWORD now = GetTickCount();
    float best = maxDist * maxDist;
    int bi = -1;
    EnterCriticalSection(&g_puppetLock);
    for (int i = 0; i < 4; i++) {
        const Puppet& q = g_puppets[i];
        if (!q.comp || now - q.tick > 250) continue;
        float d2 = 0;
        for (int k = 0; k < 3; k++) d2 += (q.head[k] - at[k]) * (q.head[k] - at[k]);
        if (d2 < best) { best = d2; bi = i; }
    }
    if (bi >= 0) {
        memcpy(head, g_puppets[bi].head, 3 * sizeof(float));
        if (eye) memcpy(eye, g_puppets[bi].eye, 3 * sizeof(float));
        if (face) memcpy(face, g_puppets[bi].face, 3 * sizeof(float));
        *meshYaw = g_puppets[bi].yaw;
        g_puppetBoneYaw = g_puppets[bi].boneYaw;
        g_puppetBoneYawTick = now;
        if (g_puppetUsed != g_puppets[bi].comp) {
            char nm[120] = "?";
            ObjName(ObjOuter(g_puppets[bi].comp), nm, sizeof nm);
            Log("body: the eyes are in the cinematic puppet %s (%.0f from the game's camera)", nm, sqrtf(best));
        }
        g_puppetUsed = g_puppets[bi].comp;
        g_puppetUsedTick = now;
    }
    LeaveCriticalSection(&g_puppetLock);
    return bi >= 0;
}

bool BodyHeadWorld(float out[3])
{
    if (GetTickCount() - g_headTick > 250) return false;
    for (int k = 0; k < 3; k++) out[k] = g_headWorld[k];
    return true;
}

bool BodyHeadFace(float eye[3], float face[3])
{
    if (GetTickCount() - g_headTick > 250 || !g_headFaceOk) return false;
    for (int k = 0; k < 3; k++) { eye[k] = g_headEye[k]; face[k] = g_headFace[k]; }
    return true;
}

bool BodyRightHandFree() { return !g_rightGun && GetTickCount() - g_rightGunAt < 1000; }
// (not posed for half a second - vehicle form, a scene, no body: the right hand)
int BodyGunSide() { return GetTickCount() - g_gunSideAt < 500 ? g_gunSideSeen : 1; }
