// First-person VR body (TWFC-VR's ik.cpp, ported step by step): the player's skeleton after the engine poses it.
// Stage 3: research - `skel` logs the pawn's mesh, its pose (SpaceBases) and the skeleton's bones.
#include "common.h"
#include "vrmath.h"
#include "net.h"
#include "bossmode.h"
#include "customchar.h"
#include "MinHook.h"
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <ctype.h>
#include <math.h>

bool g_legsLogFast;  // debug `legslog 1`: TurnBodyToHead's legs-kept line every 200 ms
bool VRBruticusShieldActive();   // vr.cpp: Bruticus Vortex rotor shield held
float VRKickPhase();             // vr.cpp: 0..1 forward kick animation phase (R3)
bool VRFloorCalibration(float& standingEyeM, float& stageBiasM);
bool VRRightEmpty();
bool VRHandsSwapped();
static std::atomic<bool> g_emptyPersisted{ false };
static volatile bool g_isBruticus = false, g_isGrimlock = false;
static volatile LONG g_grimSwordDrawReq = 0;
static std::atomic<DWORD> g_grimSwordDrawAt{ 0 };
static volatile DWORD g_nativeKickActiveUntil = 0;

static struct {
    bool ready;
    int mesh, spaceBases, skelMesh, l2w;   // Pawn.Mesh, SkeletalMeshComponent.SpaceBases / .SkeletalMesh / PrimitiveComponent.LocalToWorld
} g_off;

static bool ResolveOffsets()
{
    if (g_off.ready) return true;
    g_off.mesh = PropOffset("Engine.Pawn.Mesh");
    g_off.spaceBases = PropOffset("Engine.SkeletalMeshComponent.SpaceBases");
    g_off.skelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    g_off.l2w = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    Log("body: Pawn.Mesh +%X, SpaceBases +%X, SkeletalMesh +%X, L2W +%X", g_off.mesh, g_off.spaceBases, g_off.skelMesh, g_off.l2w);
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
    return IsLiveObject(p);
}

// Invariant #7: verify component liveness + bAttached (flags bit 0) + attached Scene before marking dirty flags.
static inline bool IsComponentAttached(uintptr_t comp)
{
    if (!comp || !IsLiveObject(comp)) return false;
    bool okScene = false, okFlags = false;
    uint32_t scene = ReadU32(comp + 0x30, &okScene);
    uint32_t flags = ReadU32(comp + 0x38, &okFlags);
    return okScene && okFlags && scene >= 0x10000u && (flags & 1u) != 0u;
}

static inline void SafeMarkNeedsUpdateTransform(uintptr_t comp, int off = 0x38, uint32_t mask = 0x04u)
{
    if (off < 0 || !mask || !IsComponentAttached(comp)) return;
    bool ok = false;
    uint32_t cur = ReadU32(comp + off, &ok);
    if (ok && (cur & mask) != mask) *(volatile uint32_t*)(comp + off) = cur | mask;
}

static inline void SafeMarkNeedsReattach(uintptr_t comp, int off, uint32_t mask)
{
    if (off <= 0 || !mask || !IsComponentAttached(comp)) return;
    bool ok = false;
    uint32_t cur = ReadU32(comp + off, &ok);
    if (ok && (cur & mask) != mask) *(volatile uint32_t*)(comp + off) = cur | mask;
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
static void BodyInstallHooks();
static float BodyScaleRatio();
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
    static int curOff = -2, robotOff = -1, meshCompOff = -1;
    static uintptr_t smc;
    if (curOff == -2) {
        curOff = PropOffset("TransGame.TnPawn._CurrentForm");
        robotOff = PropOffset("TransGame.TnPawn._RobotForm");
        meshCompOff = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        smc = FindObject("Engine.SkeletalMeshComponent");
    }
    if (curOff <= 0 || robotOff <= 0 || !smc || !g_off.ready || !pawn) return 0;
    uintptr_t form = ReadU32(pawn + curOff);
    if (!IsObject(form) || form == ReadU32(pawn + robotOff)) return 0;
    if (meshCompOff >= 0) {
        uintptr_t mc = ReadU32(form + meshCompOff);
        if (IsLiveObject(mc) && IsA(mc, smc) && ReadU32(mc + g_off.spaceBases + 4) > 0) return mc;
    }
    for (int o = 0x3C; o < 0x400; o += 4) {
        uintptr_t r = ReadU32(form + o);
        if (IsObject(r) && ObjOuter(r) == form && IsA(r, smc) && ReadU32(r + g_off.spaceBases + 4) > 0) return r;
    }
    return 0;
}

static uintptr_t FindRobotComp(uintptr_t pawn)
{
    static int formOff = -2, meshCompOff = -2;
    static uintptr_t smc;
    if (formOff == -2) {
        formOff = PropOffset("TransGame.TnPawn._RobotForm");
        meshCompOff = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        smc = FindObject("Engine.SkeletalMeshComponent");
        Log("body: TnPawn._RobotForm +%X, _MeshComponent +%X", formOff, meshCompOff);
    }
    if (formOff < 0 || !smc || !g_off.ready) return 0;
    uintptr_t form = ReadU32(pawn + formOff);
    if (!IsObject(form)) return 0;
    if (meshCompOff >= 0) {
        uintptr_t mc = ReadU32(form + meshCompOff);
        if (IsLiveObject(mc) && IsA(mc, smc) && ReadU32(mc + g_off.spaceBases + 4) > 0) return mc;
    }
    for (int o = 0x3C; o < 0x400; o += 4) {
        uintptr_t r = ReadU32(form + o);
        if (IsObject(r) && ObjOuter(r) == form && IsA(r, smc) && ReadU32(r + g_off.spaceBases + 4) > 0) return r;
    }
    return 0;
}

static long g_bodyGameFrame = 0;
static bool g_isMpFrame = false;

void BodyTickGameThread()
{
    ++g_bodyGameFrame;
    static DWORD s_lastTick = 0, s_lastMgrScan = 0;
    static uintptr_t s_lastSeenFp = 0;
    const DWORD now = GetTickCount();
    uintptr_t curFp = CameraFirstPersonPawn();
    if (curFp == s_lastSeenFp && now - s_lastTick < 100u) return;
    g_isMpFrame = curFp ? EngineIsMultiplayer(curFp) : false;
    s_lastSeenFp = curFp;
    s_lastTick = now;

    static int off = -1, oActWi = -2, oWiDbg = -2;
    static uint32_t mask = 0;
    static uintptr_t cls = 0, mgr = 0;
    static bool set = false;
    if (off == -2) return;
    if (off < 0) {
        if (!CameraInGameplay() && !CustomCharActive()) return;
        BodyInstallHooks();   // MinHook is initialised by now (camera.cpp), the engine scan is done
        off = PropOffset("TransGame.TnDebugManager.DisablePawnTransparency", &mask);
        cls = FindObject("TransGame.TnDebugManager");
        oActWi = PropOffset("Engine.Actor.WorldInfo");
        oWiDbg = PropOffset("Engine.WorldInfo.DebugManager");
        if (oWiDbg < 0) oWiDbg = PropOffset("TransGame.TnWorldInfo.DebugManager");
        if (oWiDbg < 0) {
            uint8_t* exe = (uint8_t*)GetModuleHandleW(nullptr);
            if (exe) {
                auto nt = (IMAGE_NT_HEADERS*)(exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
                if (nt->FileHeader.TimeDateStamp == 1347326875u) oWiDbg = 0x588;
            }
        }
        Log("body: TnDebugManager.DisablePawnTransparency +%X mask %X (wiDbg +%X)", off, mask, oWiDbg);
        if (off < 0 || !mask || !cls) { off = -2; Log("body: no pawn transparency switch"); return; }
    }
    uintptr_t fp = CameraFirstPersonPawn();
    {   // a frame hitch (a level streaming in) drops first person for a moment: keep it for 0.7 s, or the body flickers
        static uintptr_t lastFp = 0;
        static DWORD fpAt = 0;
        if (lastFp && !IsLiveObject(lastFp)) lastFp = 0;
        if (fp && IsLiveObject(fp)) { lastFp = fp; fpAt = now; }
        else if (lastFp && now - fpAt < 700u) fp = lastFp;
    }
    const bool pausedHeld = CameraHeldPair();
    uintptr_t pp = fp ? fp : CameraPlayerPawn();   // (a scripted scene: its head is needed before first person)
    if (pp && !IsLiveObject(pp)) pp = 0;
    uintptr_t rc = pp ? FindRobotComp(pp) : 0;
    {
        uintptr_t vc = fp && (WeaponsVehicleForm() || WeaponsTRexForm()) ? FindVehicleComp(fp) : 0;
        if (vc != g_vehComp) {
            char nm[200] = "-";
            if (vc) ObjPath(vc, nm, sizeof nm);
            Log("body: vehicle mesh %08X %s", (unsigned)vc, nm);
            g_vehComp = vc;
        }
    }
    if (rc != g_robotComp) {
        if (!rc && pausedHeld) {
            // Keep character identity & Bruticus/Grimlock flags intact across Pause menu / Alt-Tab!
        } else {
            char nm[200] = "-";
            if (rc) ObjPath(rc, nm, sizeof nm);
            Log("body: robot mesh %08X %s", (unsigned)rc, nm);
            g_robotComp = rc;
            if (!rc) {
                void BodyResetOnMeshLost();
                BodyResetOnMeshLost();
            }
            uintptr_t pkg = rc ? PlayerCharPackage(rc) : 0;
            if (!pkg && rc && g_off.ready) {
                uintptr_t m = ReadU32(rc + g_off.skelMesh);
                if (IsObject(m)) pkg = Outermost(m);
            }
            if (rc) {
                char mnm[160] = "";
                if (pkg) ObjName(pkg, mnm, sizeof mnm);
                else if (g_off.ready) {
                    uintptr_t m = ReadU32(rc + g_off.skelMesh);
                    if (IsObject(m)) ObjPath(m, mnm, sizeof mnm);
                }
                g_isBruticus = (strstr(mnm, "Bruticus") != nullptr);
                g_isGrimlock = (strstr(mnm, "Grimlock") != nullptr);
            }
            if (pkg && pkg != g_playerCharPkg) {
                ObjName(pkg, nm, sizeof nm);
                Log("body: the player's character package %s (its cinematic puppet gives the eyes)", nm);
                g_playerCharPkg = pkg;
                SetCharacterName(nm);
            }
        }
    }
    bool want = (fp != 0) || CustomCharActive();
    if (mgr && (!IsLiveObject(mgr) || ObjClass(mgr) != cls)) mgr = 0;   // the level changed: a new manager
    if (oActWi >= 0 && oWiDbg >= 0) {
        uintptr_t actor = (pp && IsLiveObject(pp)) ? pp : CameraPlayerController();
        uintptr_t wi = (actor && IsLiveObject(actor)) ? ReadU32(actor + oActWi) : 0;
        uintptr_t wiDbg = (wi && IsLiveObject(wi)) ? ReadU32(wi + oWiDbg) : 0;
        if (wiDbg && IsLiveObject(wiDbg) && IsA(wiDbg, cls) && wiDbg != mgr) {
            mgr = wiDbg;
            set = false;
            Log("body: TnDebugManager %08X (from WorldInfo %08X)", (unsigned)mgr, (unsigned)wi);
        }
    }
    if (!mgr && want && now - s_lastMgrScan >= 5000u) {
        s_lastMgrScan = now;
        char nm[64];
        uintptr_t objs[512]; uint16_t ids[512];
        for (uint32_t i = 0, n = ObjCount(); i < n && !mgr; ) {
            uint32_t got = ObjRun(i, 512, objs, ids);
            if (!got) break;
            for (uint32_t k = 0; k < got && !mgr; ++k) {
                if (objs[k] && ClassById(ids[k]) == cls && ObjName(objs[k], nm, sizeof nm) && strncmp(nm, "Default__", 9))
                    mgr = objs[k];
            }
            i += got;
        }
        if (mgr) Log("body: TnDebugManager %08X", (unsigned)mgr);
        set = false;
    }
    if (!mgr || !IsLiveObject(mgr)) return;
    bool okRd = false;
    uint32_t v = ReadU32(mgr + off, &okRd);
    if (!okRd) return;
    bool on = (v & mask) != 0;
    if (want != on) {
        uint32_t nv = want ? (v | mask) : (v & ~mask);
        WriteProcessMemory(GetCurrentProcess(), (void*)(mgr + off), &nv, 4, nullptr);
        if (want != set) Log("body: own body %s", want ? "solid (pawn transparency off)" : "fades again");
        set = want;
    }
}

void BodyStart()
{
    // BodyTickGameThread() now runs synchronously on the game thread inside GfxTick() to eliminate GC/level-unload races.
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
static void BodyCompFrameNow(uintptr_t comp, float l2w[16], bool updateDiag = true)
{
    if (updateDiag) {
        memcpy(g_staleComposePos, l2w + 12, sizeof g_staleComposePos);
        g_foreseenComp = comp;
    }
    float loc[3];
    int yaw;
    if (updateDiag) g_foresight = !g_drawnFrame.ok ? 1 : comp != g_drawnFrame.comp ? 2 : 3;
    uintptr_t fpPawn = CameraFirstPersonPawn();
    if (!g_drawnFrame.ok || comp != g_drawnFrame.comp || !ReadPawnPlace(fpPawn, loc, &yaw)) goto done;
    if (comp == g_robotComp && WeaponsRobotForm() && !WeaponsTransforming() && !CameraSpecialMove() && !CameraSceneOn() && !(CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive()) && !CameraPawnIsProne() && !WeaponsMountedTurret(fpPawn) && !WeaponsTurretMounting(fpPawn)) {
        const float dxy = hypotf(l2w[12] - loc[0], l2w[13] - loc[1]);
        if (dxy > 25.0f) {
            l2w[12] = loc[0];
            l2w[13] = loc[1];
            if (updateDiag) g_drawnFrame.ok = false;
            goto done;
        }
    }
    if (updateDiag) g_foresight = 4;
    for (int i = 0; i < 15; i++)
        if (fabsf(l2w[i] - g_drawnFrame.l2w[i]) > 1e-3f) goto done;
    if (updateDiag) g_foresight = 5;
    {
        float d[3] = { loc[0] - g_drawnFrame.loc[0], loc[1] - g_drawnFrame.loc[1], loc[2] - g_drawnFrame.loc[2] };
        if (d[0] * d[0] + d[1] * d[1] > 200.0f * 200.0f || fabsf(d[2]) > 400.0f) goto done;   // a teleport or a respawn: no guess (allow fast falls vertically)
        if (updateDiag) g_foresight = 0;
        float t = (float)(short)(uint16_t)(yaw - g_drawnFrame.yaw) * (6.2831853f / 65536.0f);
        float c = cosf(t), s = sinf(t);
        auto turn = [c, s](float* v) { float x = v[0], y = v[1]; v[0] = x * c - y * s; v[1] = x * s + y * c; };
        turn(l2w); turn(l2w + 4); turn(l2w + 8);   // (FMatrix rows are the axes; the turn is about the world's up)
        float p[3] = { l2w[12] - g_drawnFrame.loc[0], l2w[13] - g_drawnFrame.loc[1], l2w[14] - g_drawnFrame.loc[2] };
        turn(p);
        for (int i = 0; i < 3; i++) l2w[12 + i] = loc[i] + p[i];
    }
done:
    if (updateDiag) memcpy(g_foreseenPos, l2w + 12, sizeof g_foreseenPos);
}
// at the draw (camera.cpp HookViewportDraw, once a frame): the frame the robot is drawn with, and how well the pose foresaw it
static struct { uintptr_t comp; float l2w[16], loc[3]; int yaw; bool ok; } g_vehDrawn;
void BodyNoteDrawn(uintptr_t pawn)
{
    static int l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    {
        uintptr_t vc = g_vehComp;
        g_vehDrawn.ok = false;
        if (l2wOff > 0 && vc && IsLiveObject(vc) && ReadPawnPlace(pawn, g_vehDrawn.loc, &g_vehDrawn.yaw)
            && ReadMem(vc + l2wOff, g_vehDrawn.l2w, sizeof g_vehDrawn.l2w)) {
            g_vehDrawn.comp = vc;
            g_vehDrawn.ok = true;
        }
    }
    uintptr_t comp = g_robotComp;
    g_drawnFrame.ok = false;
    uintptr_t form = (comp && IsLiveObject(comp)) ? ObjOuter(comp) : 0;
    if (l2wOff <= 0 || !comp || !IsLiveObject(comp) || !IsLiveObject(pawn) || !form || ObjOuter(form) != pawn
        || !ReadPawnPlace(pawn, g_drawnFrame.loc, &g_drawnFrame.yaw)
        || !ReadMem(comp + l2wOff, g_drawnFrame.l2w, sizeof g_drawnFrame.l2w)) {
        g_foreseenComp = 0;
        return;
    }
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

static bool PawnMoving(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return false;
    static int oVel = -2;
    if (oVel == -2) oVel = PropOffset("Engine.Actor.Velocity");
    if (oVel < 0) return false;
    float vel[3] = {};
    if (!ReadMem(pawn + oVel, vel, sizeof vel)) return false;
    return (vel[0] * vel[0] + vel[1] * vel[1]) > 100.0f;
}

struct Skeleton {
    uintptr_t mesh;            // the SkeletalMesh these are for
    int n;
    int parent[kMaxBones];
    char name[kMaxBones][48];
    int head;                  // the head bone (-1: none)
    int yawBone;               // the pelvis: a turn inside an animation shows on it (scenes follow it)
    int spine[3];              // C_Spine01, C_Spine02, C_Spine03 (for Bonelab procedural torso lean & gaze twist)
    int thighL, thighR;        // thigh sockets on the pelvis (exact world hip yaw basis)
    int ankleL, ankleR;        // ankle bones for stride averaging
    float hipFwdSign;          // +1 or -1: guarantees Cross(thighR - thighL, Up) * sign matches bind +X
    int hideRoot[kMaxBones];   // the hidden part's top bone (collapsed onto it), -1: shown
    uint8_t group[kMaxBones];   // 1 = torso / shoulder pads (hidden unless ShowBody=2), 2 = waist (hidden with ShowBody=0)
    int legRoot[kMaxBones];     // the thigh a leg bone hangs on (hidden with ShowBody=0), -1: none
    float ref[kMaxBones][7];    // the reference (bind) pose, relative to the parent: quat xyzw, pos
    bool isBruticus;
    bool isGrimlock;
    bool isNpcAi;
} g_sk;

static uintptr_t g_wepSlotComp = 0;
static uintptr_t g_wepSlotObj = 0;
volatile float g_compScale = 1.0f;
static float g_vrBodyYaw = 0.0f;
static DWORD g_vrBodyYawTick = 0;
static float g_localPelvisWorldYaw = 0.0f;
static float g_localChestWorldYaw = 0.0f;

static SRWLOCK g_weaponColLock = SRWLOCK_INIT;
static WeaponCollider g_weaponCol = {};
static DWORD g_weaponColTick = 0;
static Vec3 g_wristAxisW[2] = {};
static Vec3 g_wristNormW[2] = {};
static DWORD g_wristFrameTick[2] = {};
static float g_brutFlameMorph = 1.0f;
static std::atomic<DWORD> g_brutFlameActiveTick{ 0 };
static float g_brutFlameOrig[3] = {}, g_brutFlameDir[3] = { 1, 0, 0 };
static std::atomic<uint8_t> g_brutKickSeq{ 0 };
// Bruticus's flamethrower barrel moved forward off the wrist onto the controller (bind uu, x the forearm's length scale):
// straight wrist / extra at a 90 deg bend
static const float kBrutBarrelAdvance = 20.0f, kBrutBarrelAdvanceBent = 12.0f;
static float g_grimSwordMorph = 1.0f;
static Vec3 g_leftCtrlUpW = { 0.0f, 0.0f, 1.0f };
static Vec3 g_leftCtrlOutW = { 0.0f, -1.0f, 0.0f };
static bool g_leftCtrlUpOk = false;
static volatile float g_leftForeLenScale = 1.0f;
static volatile uintptr_t g_grimShieldComp = 0;
static volatile bool g_grimShieldOk = false;
static volatile DWORD g_grimShieldComposeAt = 0;
static volatile uintptr_t g_duelShieldComp = 0;
static volatile DWORD g_duelShieldComposeAt = 0;

constexpr int kMaxBossHitCaps = 24;
static SRWLOCK g_bossCapLock = SRWLOCK_INIT;
static BodyBossCapsule g_bossCaps[kMaxBossHitCaps] = {};
static int g_bossCapCount = 0;
static uintptr_t g_bossCapPawn = 0;
static Vec3 g_bossCapFwdW = { 1.0f, 0.0f, 0.0f };
static Vec3 g_bossCapChestW = { 0.0f, 0.0f, 0.0f };
static DWORD g_bossCapTick = 0;

uint8_t* g_exe;

bool ResolveSkeleton(uintptr_t mesh)
{
    if (g_sk.mesh == mesh) {
        g_isBruticus = g_sk.isBruticus;
        g_isGrimlock = g_sk.isGrimlock;
        return g_sk.n > 0;
    }
    g_sk.mesh = mesh;
    g_sk.n = 0;
    g_sk.isBruticus = false;
    g_sk.isGrimlock = false;
    g_sk.isNpcAi = false;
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
    g_sk.spine[0] = g_sk.spine[1] = g_sk.spine[2] = -1;
    g_sk.thighL = g_sk.thighR = g_sk.ankleL = g_sk.ankleR = -1;
    g_sk.hipFwdSign = 1.0f;
    for (int i = 0; i < n; i++) {
        if (strstr(g_sk.name[i], "Spine00_Hips")) g_sk.yawBone = i;
        else if (g_sk.spine[0] < 0 && strstr(g_sk.name[i], "C_Spine01") && !strstr(g_sk.name[i], "Robo")) g_sk.spine[0] = i;
        else if (g_sk.spine[1] < 0 && strstr(g_sk.name[i], "C_Spine02") && !strstr(g_sk.name[i], "Robo")) g_sk.spine[1] = i;
        else if (g_sk.spine[2] < 0 && strstr(g_sk.name[i], "C_Spine03") && !strstr(g_sk.name[i], "Robo")) g_sk.spine[2] = i;
        else if (!strcmp(g_sk.name[i], "L_Leg01_Thigh_XB")) g_sk.thighL = i;
        else if (!strcmp(g_sk.name[i], "R_Leg01_Thigh_XB")) g_sk.thighR = i;
        else if (!strcmp(g_sk.name[i], "L_Leg03_Ankle_XB")) g_sk.ankleL = i;
        else if (!strcmp(g_sk.name[i], "R_Leg03_Ankle_XB")) g_sk.ankleR = i;
    }
    for (int i = 0; i < n; i++) {
        int p = g_sk.parent[i];
        g_sk.hideRoot[i] = i == head ? i : p >= 0 ? g_sk.hideRoot[p] : -1;
    }
    if (g_sk.thighL >= 0 && g_sk.thighR >= 0) {
        auto bindPos = [&](int b, float out[3]) {
            int chain[64], k = 0;
            for (int j = b; j >= 0 && k < 64; j = g_sk.parent[j]) chain[k++] = j;
            float r[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
            out[0] = out[1] = out[2] = 0.0f;
            while (k-- > 0) {
                int j = chain[k];
                const float* q = g_sk.ref[j];
                float px = q[4], py = q[5], pz = q[6];
                out[0] += r[0] * px + r[1] * py + r[2] * pz;
                out[1] += r[3] * px + r[4] * py + r[5] * pz;
                out[2] += r[6] * px + r[7] * py + r[8] * pz;
                float xx = q[0] * q[0], yy = q[1] * q[1], zz = q[2] * q[2];
                float xy = q[0] * q[1], xz = q[0] * q[2], yz = q[1] * q[2];
                float wx = q[3] * q[0], wy = q[3] * q[1], wz = q[3] * q[2];
                float m[9] = {
                    1 - 2 * (yy + zz), 2 * (xy - wz), 2 * (xz + wy),
                    2 * (xy + wz), 1 - 2 * (xx + zz), 2 * (yz - wx),
                    2 * (xz - wy), 2 * (yz + wx), 1 - 2 * (xx + yy)
                };
                float nr[9] = {};
                for (int row = 0; row < 3; row++)
                    for (int col = 0; col < 3; col++)
                        for (int c2 = 0; c2 < 3; c2++) nr[row * 3 + col] += r[row * 3 + c2] * m[c2 * 3 + col];
                memcpy(r, nr, sizeof r);
            }
        };
        float pL[3], pR[3];
        bindPos(g_sk.thighL, pL);
        bindPos(g_sk.thighR, pR);
        float rx = pR[0] - pL[0], ry = pR[1] - pL[1];
        // Cross(hipRight, Up) = (ry, -rx, 0): must agree with character +X forward in bind pose
        if (ry < 0.0f && fabsf(ry) >= fabsf(rx)) g_sk.hipFwdSign = -1.0f;
    }
    // Include ShoulderRobo alongside ClavRobo / PadRobo and propagate through pad subtrees so upper-shoulder
    // armor never pops into view when ShowBody < 2.
    static const char* torso[] = { "C_Spine01", "C_Spine02", "C_Spine03", "Lumbar01Robo", "Lumbar02Robo",
                                   "ClavRobo", "PadRobo", "ShoulderRobo" };
    static const char* waist[] = { "HipsRobo" };
    char nm[128] = "?";
    ObjPath(mesh, nm, sizeof nm);
    bool padTree[kMaxBones] = {};
    bool rotorTree[kMaxBones] = {};
    int ng[3] = {};
    for (int i = 0; i < n; i++) {
        g_sk.group[i] = 0;
        for (auto t : torso) if (strstr(g_sk.name[i], t)) g_sk.group[i] = 1;
        for (auto t : waist) if (strstr(g_sk.name[i], t)) g_sk.group[i] = 2;
        int p = g_sk.parent[i];
        // Bruticus Vortex helicopter rotor subtree (L_ClavRobo01_XT + L_CloudA_PadRobo01..05_XT):
        // NEVER classify as shoulder-pad torso armor (`group == 1`), so the rotor is ALWAYS visible
        // in gameplay AND in cutscenes (even when ShowBody < 2 / CutsceneHideChest is active)!
        bool isBrutRotor = strstr(nm, "Bruticus") && (strstr(g_sk.name[i], "L_ClavRobo01") != nullptr);
        rotorTree[i] = isBrutRotor || (p >= 0 && rotorTree[p]);
        bool isPad = !rotorTree[i] && (strstr(g_sk.name[i], "ClavRobo") || strstr(g_sk.name[i], "PadRobo") || strstr(g_sk.name[i], "ShoulderRobo"));
        padTree[i] = !rotorTree[i] && (isPad || (p >= 0 && padTree[p]));
        if (rotorTree[i]) g_sk.group[i] = 0;
        else if (padTree[i]) g_sk.group[i] = 1;
        g_sk.legRoot[i] = strstr(g_sk.name[i], "Leg01_Thigh") ? i : p >= 0 ? g_sk.legRoot[p] : -1;
        ng[g_sk.group[i]]++;
        if (g_sk.legRoot[i] == i) ng[0] += 1000;
    }
    Log("body: head bone %d %s; %d torso bones, %d waist bones, %d legs", head, head >= 0 ? g_sk.name[head] : "-", ng[1], ng[2],
        ng[0] / 1000);
    g_sk.isBruticus = (strstr(nm, "Bruticus") != nullptr);
    g_sk.isGrimlock = (strstr(nm, "Grimlock") != nullptr);
    g_sk.isNpcAi = (strstr(nm, "RB_NpcAi_SKEL") != nullptr);
    g_isBruticus = g_sk.isBruticus;
    g_isGrimlock = g_sk.isGrimlock;
    Log("body: skeleton %s, %d bones%s", nm, n, g_isBruticus ? " [BRUTICUS]" : g_isGrimlock ? " [GRIMLOCK]" : g_sk.isNpcAi ? " [NPC_AI]" : "");
    for (int i = 0; i < n; i++) Log("body:   bone %d %s, parent %d", i, g_sk.name[i], g_sk.parent[i]);
    return true;
}

// ---- the arms follow the controllers (TWFC-VR's ik.cpp, simplified) ----
// Per arm: the hand bone goes where the controller grip is, the elbow bends down, out and back, the shoulder and
// the forearm turn to reach it. Every change is a rigid turn of a bone with all its children (armour, fingers, the
// weapon bone), so the body parts and the gun attached to them follow.
struct Arm {
    int clav, shoulder, elbow, hand, weapon, finger, thumb;
    bool bindOk, bindWepOk;
    float l1Ref, l2Ref;
    Mat3 uRefFrameT, fRefFrameT, hFromE, wFromE;
    Vec3 wPosInE;
    Mat3 handLocalBind;
    Vec3 flBind;
    float palmOffBind;
    bool handBindOk;
};
Arm g_arm[2];                // 0 left, 1 right (-1: not in this skeleton)
static float g_wristSurfOffM[2] = { 0.095f, 0.095f };
static float g_lastArmCompScale = 1.0f;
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
static std::atomic<bool> g_autoMuzzleValid{ false };
static std::atomic<float> g_autoMuzzleR{ 0.0f }, g_autoMuzzleU{ 0.0f }, g_autoMuzzleF{ 0.0f };
static std::atomic<bool> g_liveMuzzleOk{ false };
static std::atomic<float> g_liveMuzzleW[3] = { 0.0f, 0.0f, 0.0f };
static std::atomic<int> g_liveMuzzleRot[3] = { 0, 0, 0 };
static std::atomic<float> g_liveMuzzleAxes[9] = { 1,0,0, 0,1,0, 0,0,1 };
static std::atomic<DWORD> g_liveMuzzleAt{ 0 };

static int MuzzleSocketRank(const char* nm)
{
    if (!nm || !*nm) return 0;
    auto hasCI = [](const char* h, const char* n) {
        size_t nl = strlen(n);
        for (const char* p = h; *p; ++p) {
            size_t i = 0;
            while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)n[i])) ++i;
            if (i == nl) return true;
        }
        return false;
    };
    if (hasCI(nm, "exhaust") || hasCI(nm, "smoke") || hasCI(nm, "eject") || hasCI(nm, "shell") || hasCI(nm, "casing"))
        return 0;
    if (!_stricmp(nm, "MuzzleFlash")) return 6;
    if (!_stricmp(nm, "MuzzleFlashCenter")) return 5;
    if (hasCI(nm, "muzzleflash") && !hasCI(nm, "2") && !hasCI(nm, "left") && !hasCI(nm, "right") && !hasCI(nm, "charge"))
        return 5;
    if (hasCI(nm, "muzzle") && !hasCI(nm, "2") && !hasCI(nm, "charge")) return 4;
    if (hasCI(nm, "muzzle")) return 3;
    if (hasCI(nm, "barrel")) return 2;
    if (hasCI(nm, "fire") || hasCI(nm, "flash") || hasCI(nm, "rocket") || hasCI(nm, "launch") ||
        hasCI(nm, "tip") || hasCI(nm, "nozzle") || hasCI(nm, "beam") || hasCI(nm, "laser") ||
        hasCI(nm, "saw") || hasCI(nm, "emitter") || hasCI(nm, "projectile") || hasCI(nm, "exit"))
        return 1;
    return 0;
}

struct GunPiece { int bone; Mat3 rot; Vec3 pos; };
GunPiece g_gunPiece[64];
int g_gunPieceN;
static Mat3 g_gunPieceWpnInElbRot = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static Vec3 g_gunPieceWpnInElbPos = {};

// Pristine backup of USkeletalMeshSocket RelativeLocation / RelativeRotation so dynamic VR muzzle-socket
// alignment (SyncWeaponMuzzleSockets) never corrupts ResolveWeaponSocketMap and always restores cleanly!
struct OrigSockEntry {
    uintptr_t cls;
    uint32_t name04;
    uint32_t idx18;
    float rl[3];
    int   rr[3];
};
static std::unordered_map<uintptr_t, OrigSockEntry> g_origSocks;
static uintptr_t g_patchedSockWep = 0;
static int g_sockLocOffCached = -1, g_sockRotOffCached = -1;
static uintptr_t g_syncWep = 0;
static int g_syncGunSide = 1;
static Vec3 g_syncMuzComp = {};
static Mat3 g_syncMuzRotComp = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static Mat3 g_syncElbRot = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static Vec3 g_syncElbPos = {};
static float g_syncElbScale = 1.0f;
static Vec3 g_syncSockMuzzle = {};
static bool g_syncHasSock = false;
static bool g_syncValid = false;

static bool ReadOrigSocketPose(uintptr_t sock, int oLoc, int oRot, float outRl[3], int outRr[3])
{
    if (!sock || !IsLiveObject(sock)) return false;
    uintptr_t cls = ObjClass(sock);
    uint32_t n04 = ReadU32(sock + 0x04), i18 = ReadU32(sock + 0x18);
    auto it = g_origSocks.find(sock);
    if (it != g_origSocks.end()) {
        if (it->second.cls == cls && it->second.name04 == n04 && it->second.idx18 == i18) {
            memcpy(outRl, it->second.rl, 12);
            memcpy(outRr, it->second.rr, 12);
            return true;
        }
        g_origSocks.erase(it);
    }
    if (!ReadMem(sock + oLoc, outRl, 12) || !ReadMem(sock + oRot, outRr, 12)) return false;
    OrigSockEntry e = { cls, n04, i18, { outRl[0], outRl[1], outRl[2] }, { outRr[0], outRr[1], outRr[2] } };
    g_origSocks[sock] = e;
    return true;
}

static void RestoreWeaponMuzzleSockets()
{
    if (g_sockLocOffCached < 0 || g_sockRotOffCached < 0) return;
    for (auto it = g_origSocks.begin(); it != g_origSocks.end(); ) {
        uintptr_t sock = it->first;
        const OrigSockEntry& e = it->second;
        if (!SameLiveObject(sock, e.cls, e.name04, e.idx18)) {
            it = g_origSocks.erase(it);
            continue;
        }
        __try {
            memcpy((void*)(sock + g_sockLocOffCached), e.rl, 12);
            memcpy((void*)(sock + g_sockRotOffCached), e.rr, 12);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        ++it;
    }
    g_patchedSockWep = 0;
}

// Dynamically align the active weapon's USkeletalMeshSocket muzzle sockets (often attached to R_Arm03_Elbow_XB!)
// so UE3's own GetSocketWorldLocationAndRotation (tracers, beams, muzzle flashes, projectiles) spawns at the
// exact live 3D visual barrel tip & forward axis instead of floating off the elbow/forearm!
static void SyncWeaponMuzzleSockets(uintptr_t weapon, int gunSide, const float* a, int n,
                                    const Vec3& muzComp, const Mat3& muzRotComp)
{
    static int oMeshes = -2, oAnim = -1, oMeshComp = -1, oSkelMesh = -1, oSockets = -1;
    static int oSockName = -1, oSockBone = -1, oSockLoc = -1, oSockRot = -1;
    static int oMuzzleSocks = -1, oFmSocks = -1, fmStructSz = 0;
    if (oMeshes == -2) {
        oMeshes = PropOffset("HM_Engine.HmWeapon._WeaponMeshes");
        oAnim = PropOffset("HM_Engine.HmWeaponMesh.AnimatedMesh");
        oMeshComp = PropOffset("HM_Engine.HmAnimatedMesh.Mesh");
        oSkelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oSockets = PropOffset("Engine.SkeletalMesh.Sockets");
        oSockName = PropOffset("Engine.SkeletalMeshSocket.SocketName");
        oSockBone = PropOffset("Engine.SkeletalMeshSocket.BoneName");
        oSockLoc = PropOffset("Engine.SkeletalMeshSocket.RelativeLocation");
        oSockRot = PropOffset("Engine.SkeletalMeshSocket.RelativeRotation");
        oMuzzleSocks = PropOffset("TransGame.TnWeaponMesh.MuzzleSockets");
        oFmSocks = PropOffset("TransGame.TnWeaponMesh.FireModeMuzzleSockets.Sockets");
        uintptr_t st = FindObject("TransGame.TnWeaponMesh.FireModeMuzzleSockets");
        fmStructSz = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
        g_sockLocOffCached = oSockLoc;
        g_sockRotOffCached = oSockRot;
    }
    if (g_patchedSockWep && g_patchedSockWep != weapon) RestoreWeaponMuzzleSockets();
    if (!weapon || !IsLiveObject(weapon) || !a || n <= 0 ||
        oMeshes <= 0 || oAnim <= 0 || oMeshComp <= 0 || oSkelMesh <= 0 || oSockets <= 0 ||
        oSockName < 0 || oSockBone < 0 || oSockLoc < 0 || oSockRot < 0)
        return;

    uint32_t wmData = ReadU32(weapon + oMeshes), wmNum = ReadU32(weapon + oMeshes + 4);
    if (wmData < 0x10000 || wmNum == 0 || wmNum > 8) return;

    uintptr_t pickedWms[8] = {}, pickedSkels[8] = {};
    int pickedN = 0;
    for (uint32_t pass = 0; pass < 2 && pickedN == 0; ++pass) {
        for (uint32_t m = 0; m < wmNum; ++m) {
            uintptr_t wm = ReadU32(wmData + m * 4);
            if (!wm || !IsLiveObject(wm)) continue;
            uintptr_t anim = ReadU32(wm + oAnim);
            uintptr_t comp = (anim && IsLiveObject(anim)) ? ReadU32(anim + oMeshComp) : 0;
            uintptr_t skel = (comp && IsLiveObject(comp)) ? ReadU32(comp + oSkelMesh) : 0;
            if (!skel || !IsLiveObject(skel)) continue;
            if (pass == 0 && wmNum >= 2) {
                char sn[96] = {};
                ObjName(skel, sn, sizeof sn);
                bool wantsL = (gunSide == 0);
                bool hasL = strstr(sn, "L_SKEL") != nullptr || strstr(sn, "_L_") != nullptr;
                bool hasR = strstr(sn, "R_SKEL") != nullptr || strstr(sn, "_R_") != nullptr;
                if (wantsL && !hasL && hasR) continue;
                if (!wantsL && !hasR && hasL) continue;
            }
            if (pickedN < 8) {
                pickedWms[pickedN] = wm;
                pickedSkels[pickedN] = skel;
                pickedN++;
            }
        }
    }
    if (pickedN == 0) return;

    uint32_t prefNames[16] = {};
    int prefN = 0;
    if (oMuzzleSocks > 0 && oFmSocks >= 0 && fmStructSz >= 12 && fmStructSz <= 128) {
        for (int pi = 0; pi < pickedN; ++pi) {
            uintptr_t pickedWm = pickedWms[pi];
            uint32_t msData = ReadU32(pickedWm + oMuzzleSocks), msNum = ReadU32(pickedWm + oMuzzleSocks + 4);
            for (uint32_t fm = 0; msData >= 0x10000 && fm < msNum && fm < 8; ++fm) {
                uintptr_t fmBase = msData + fm * (uint32_t)fmStructSz;
                uint32_t fnData = ReadU32(fmBase + oFmSocks), fnNum = ReadU32(fmBase + oFmSocks + 4);
                for (uint32_t k = 0; fnData >= 0x10000 && k < fnNum && k < 16 && prefN < 16; ++k) {
                    uint32_t fn = ReadU32(fnData + k * 4);
                    if (!fn) continue;
                    bool dup = false;
                    for (int d = 0; d < prefN; ++d) if (prefNames[d] == fn) { dup = true; break; }
                    if (!dup) prefNames[prefN++] = fn;
                }
            }
        }
    }

    uintptr_t skelList[9] = {};
    int skelN = 0;
    for (int pi = 0; pi < pickedN; ++pi) {
        bool dup = false;
        for (int k = 0; k < skelN; ++k) if (skelList[k] == pickedSkels[pi]) { dup = true; break; }
        if (!dup && skelN < 9) skelList[skelN++] = pickedSkels[pi];
    }
    if (g_sk.mesh && IsLiveObject(g_sk.mesh)) {
        bool dup = false;
        for (int k = 0; k < skelN; ++k) if (skelList[k] == g_sk.mesh) { dup = true; break; }
        if (!dup && skelN < 9) skelList[skelN++] = g_sk.mesh;
    }
    for (int si = 0; si < skelN; ++si) {
        uintptr_t curSkel = skelList[si];
        if (!curSkel) continue;
        uint32_t sData = ReadU32(curSkel + oSockets), sNum = ReadU32(curSkel + oSockets + 4);
        if (sData < 0x10000 || sNum == 0 || sNum > 64) continue;

        for (uint32_t i = 0; i < sNum; ++i) {
            uintptr_t sock = ReadU32(sData + i * 4);
            if (!sock || !IsLiveObject(sock)) continue;
            uint32_t sFn = ReadU32(sock + oSockName);
            char sName[64] = {};
            if (!FNameStr(sFn, sName, sizeof sName)) continue;
            bool isMuz = false;
            for (int k = 0; k < prefN; ++k) if (prefNames[k] == sFn) { isMuz = true; break; }
            if (!isMuz && MuzzleSocketRank(sName) >= 1) isMuz = true;
            if (!isMuz) continue;

            float origRl[3] = {};
            int origRr[3] = {};
            if (!ReadOrigSocketPose(sock, oSockLoc, oSockRot, origRl, origRr)) continue;

            uint32_t bFn = ReadU32(sock + oSockBone);
            char bName[64] = {};
            if (!FNameStr(bFn, bName, sizeof bName)) continue;
            int mb = -1;
            for (int bi = 0; bi < g_sk.n && bi < n; ++bi) {
                if (!_stricmp(g_sk.name[bi], bName)) { mb = bi; break; }
            }
            if (mb < 0) continue;

            const float* bb = a + mb * 8;
            Mat3 bRot = QuatToMat(bb[0], bb[1], bb[2], bb[3]);
            Vec3 bPos = V3(bb + 4);
            float bScale = (bb[7] > 0.05f && bb[7] < 10.0f) ? bb[7] : 1.0f;
            Vec3 targetComp = muzComp;
            Mat3 targetRotComp = muzRotComp;
            float dbgDeltaLen = 0.0f;
            const int activeElb = g_arm[gunSide ? 1 : 0].elbow;
            if (mb == activeElb && g_syncHasSock && g_syncElbScale > 0.01f) {
                Vec3 sockGunP = Add(g_syncElbPos, Scl(Mul(g_syncElbRot, Vec3{ origRl[0], origRl[1], origRl[2] }), g_syncElbScale));
                Vec3 centerGunP = Add(g_syncElbPos, Scl(Mul(g_syncElbRot, g_syncSockMuzzle), g_syncElbScale));
                Vec3 deltaP = Sub(sockGunP, centerGunP);
                dbgDeltaLen = Len(deltaP);
                if (dbgDeltaLen < 160.0f) targetComp = Add(muzComp, deltaP);
                Mat3 sockGunR = Mul(g_syncElbRot, RotatorToMat(origRr[0], origRr[1], origRr[2]));
                if (Dot(sockGunR.col(0), muzRotComp.col(0)) > 0.5f) targetRotComp = sockGunR;
            }
            static uintptr_t s_loggedSockWep = 0;
            static uint32_t s_loggedSocks[16] = {};
            static int s_loggedSockN = 0;
            if (s_loggedSockWep != weapon) { s_loggedSockWep = weapon; s_loggedSockN = 0; }
            bool seenLog = false;
            for (int k = 0; k < s_loggedSockN; ++k) if (s_loggedSocks[k] == sFn) { seenLog = true; break; }
            if (!seenLog && s_loggedSockN < 16) {
                s_loggedSocks[s_loggedSockN++] = sFn;
                Log("body: sync muzzle socket %s (bone=%s origRl=(%.1f,%.1f,%.1f) delta=%.1f uu)",
                    sName, bName, origRl[0], origRl[1], origRl[2], dbgDeltaLen);
            }
            Vec3 relLoc = Scl(Mul(Tr(bRot), Sub(targetComp, bPos)), 1.0f / bScale);
            Mat3 relRot = Mul(Tr(bRot), targetRotComp);
            int rr[3] = {};
            MatToRotator(relRot, rr[0], rr[1], rr[2]);
            float rl[3] = { relLoc.x, relLoc.y, relLoc.z };
            __try {
                memcpy((void*)(sock + oSockLoc), rl, 12);
                memcpy((void*)(sock + oSockRot), rr, 12);
                g_patchedSockWep = weapon;
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
}

// Deterministic asset-space alignment in <side>_Arm03_Elbow_XB space using native TnWeaponMesh.MuzzleSockets
// and the skeleton's static BindPose (zero runtime world-Z roll contamination from cutscenes or prone animations).
static Mat3 CanonicalRightWeaponMap();
static Mat3 MirrorGunMap(const Mat3& m);
static void BindPose(int b, Mat3& r, Vec3& p);

static bool ResolveWeaponSocketMap(uintptr_t weapon, int gunSide, const Arm& arm, const float* a,
                                   Mat3& outElbMap, Vec3& outMuzzleInElb,
                                   char* outSockName = nullptr, int outSockNameSz = 0)
{
    static int oMeshes = -2, oAnim = -1, oMeshComp = -1, oSkelMesh = -1, oSockets = -1;
    static int oSockName = -1, oSockBone = -1, oSockLoc = -1, oSockRot = -1;
    static int oMuzzleSocks = -1, oFmSocks = -1, fmStructSz = 0;
    if (oMeshes == -2) {
        oMeshes = PropOffset("HM_Engine.HmWeapon._WeaponMeshes");
        oAnim = PropOffset("HM_Engine.HmWeaponMesh.AnimatedMesh");
        oMeshComp = PropOffset("HM_Engine.HmAnimatedMesh.Mesh");
        oSkelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oSockets = PropOffset("Engine.SkeletalMesh.Sockets");
        oSockName = PropOffset("Engine.SkeletalMeshSocket.SocketName");
        oSockBone = PropOffset("Engine.SkeletalMeshSocket.BoneName");
        oSockLoc = PropOffset("Engine.SkeletalMeshSocket.RelativeLocation");
        oSockRot = PropOffset("Engine.SkeletalMeshSocket.RelativeRotation");
        oMuzzleSocks = PropOffset("TransGame.TnWeaponMesh.MuzzleSockets");
        oFmSocks = PropOffset("TransGame.TnWeaponMesh.FireModeMuzzleSockets.Sockets");
        uintptr_t st = FindObject("TransGame.TnWeaponMesh.FireModeMuzzleSockets");
        fmStructSz = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
        Log("body: weapon socket offsets meshes+%X skel+%X socks+%X name+%X bone+%X loc+%X rot+%X muzz+%X(sz=%d)",
            oMeshes, oSkelMesh, oSockets, oSockName, oSockBone, oSockLoc, oSockRot, oMuzzleSocks, fmStructSz);
    }
    const int elbowBone = arm.elbow;
    const int wpnBone = arm.weapon;
    if (!weapon || !IsLiveObject(weapon) || elbowBone < 0 || !a ||
        oMeshes <= 0 || oAnim <= 0 || oMeshComp <= 0 || oSkelMesh <= 0 || oSockets <= 0 ||
        oSockName < 0 || oSockBone < 0 || oSockLoc < 0 || oSockRot < 0)
        return false;

    uint32_t wmData = ReadU32(weapon + oMeshes), wmNum = ReadU32(weapon + oMeshes + 4);
    if (wmData < 0x10000 || wmNum == 0 || wmNum > 8) return false;

    uintptr_t candWm[16] = {}, candSkel[16] = {};
    int candN = 0;
    const char wantPrefix = (gunSide == 0) ? 'L' : 'R';
    const char otherPrefix = (gunSide == 0) ? 'R' : 'L';
    auto meshHasPrefixBone = [&](uintptr_t skel, char prefix) -> bool {
        uint32_t sd = ReadU32(skel + oSockets), sn = ReadU32(skel + oSockets + 4);
        if (sd < 0x10000 || sn == 0 || sn > 64) return false;
        for (uint32_t si = 0; si < sn; ++si) {
            uintptr_t sock = ReadU32(sd + si * 4);
            if (!sock || !IsLiveObject(sock)) continue;
            char sNm[64] = {}, bNm[64] = {};
            if (!FNameStr(ReadU32(sock + oSockName), sNm, sizeof sNm)) continue;
            if (MuzzleSocketRank(sNm) <= 0) continue;
            if (!FNameStr(ReadU32(sock + oSockBone), bNm, sizeof bNm)) continue;
            if ((bNm[0] == prefix || bNm[0] == (prefix + 32)) && bNm[1] == '_') return true;
        }
        return false;
    };
    auto addCand = [&](uintptr_t wm, uintptr_t skel) {
        if (candN >= 16) return;
        for (int k = 0; k < candN; ++k) if (candSkel[k] == skel && candWm[k] == wm) return;
        candWm[candN] = wm;
        candSkel[candN] = skel;
        candN++;
    };
    for (int pass = 0; pass < 3; ++pass) {
        for (uint32_t m = 0; m < wmNum; ++m) {
            uintptr_t wm = ReadU32(wmData + m * 4);
            if (!wm || !IsLiveObject(wm)) continue;
            uintptr_t anim = ReadU32(wm + oAnim);
            uintptr_t comp = (anim && IsLiveObject(anim)) ? ReadU32(anim + oMeshComp) : 0;
            uintptr_t skel = (comp && IsLiveObject(comp)) ? ReadU32(comp + oSkelMesh) : 0;
            if (!skel || !IsLiveObject(skel)) continue;
            if (pass == 0 && wmNum >= 2) {
                if (!meshHasPrefixBone(skel, wantPrefix)) continue;
            } else if (pass == 1 && wmNum >= 2) {
                char sn[96] = {};
                ObjName(skel, sn, sizeof sn);
                size_t slen = strlen(sn);
                bool hasL = strstr(sn, "L_SKEL") || strstr(sn, "_L_") || (slen >= 2 && !_stricmp(sn + slen - 2, "_L"));
                bool hasR = strstr(sn, "R_SKEL") || strstr(sn, "_R_") || (slen >= 2 && !_stricmp(sn + slen - 2, "_R"));
                if (gunSide == 0 && !hasL && hasR) continue;
                if (gunSide == 1 && !hasR && hasL) continue;
                if (meshHasPrefixBone(skel, otherPrefix) && !meshHasPrefixBone(skel, wantPrefix)) continue;
            }
            addCand(wm, skel);
        }
    }
    if (candN == 0) return false;

    // ALWAYS use static BindPose for reference skeleton transformations (NEVER live SpaceBases `a`,
    // which holds mid-swap / lowered-arm animation poses and twists the left hand by ~90 deg!).
    Mat3 elbBind = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
    Vec3 elbBindPos = {};
    BindPose(elbowBone, elbBind, elbBindPos);

    uintptr_t pickedWm = 0, pickedSkel = 0;
    Vec3 sumPos = {}, sumFwd = {}, sumUp = {};
    Vec3 refFwd = {};
    bool hasRefFwd = false;
    int bestRank = 0, usedN = 0;
    char firstSockName[64] = {}, firstBoneName[64] = {};

    for (int ci = 0; ci < candN && usedN == 0; ++ci) {
        pickedWm = candWm[ci];
        pickedSkel = candSkel[ci];
        uint32_t prefNames[16] = {};
        int prefN = 0;
        if (pickedWm && oMuzzleSocks > 0 && oFmSocks >= 0 && fmStructSz >= 12 && fmStructSz <= 128) {
            uint32_t msData = ReadU32(pickedWm + oMuzzleSocks), msNum = ReadU32(pickedWm + oMuzzleSocks + 4);
            if (msData >= 0x10000 && msNum > 0 && msNum <= 8) {
                uint32_t fnData = ReadU32(msData + oFmSocks), fnNum = ReadU32(msData + oFmSocks + 4);
                for (uint32_t k = 0; fnData >= 0x10000 && k < fnNum && k < 16 && prefN < 16; ++k) {
                    uint32_t fn = ReadU32(fnData + k * 4);
                    if (fn) prefNames[prefN++] = fn;
                }
                if (prefN == 0) {
                    for (uint32_t fm = 1; fm < msNum && fm < 8; ++fm) {
                        uintptr_t fmBase = msData + fm * (uint32_t)fmStructSz;
                        uint32_t fd2 = ReadU32(fmBase + oFmSocks), fn2 = ReadU32(fmBase + oFmSocks + 4);
                        for (uint32_t k = 0; fd2 >= 0x10000 && k < fn2 && k < 16 && prefN < 16; ++k) {
                            uint32_t fn = ReadU32(fd2 + k * 4);
                            if (fn) prefNames[prefN++] = fn;
                        }
                    }
                }
            }
        }
        uint32_t sData = ReadU32(pickedSkel + oSockets), sNum = ReadU32(pickedSkel + oSockets + 4);
        if (sData < 0x10000 || sNum == 0 || sNum > 64) continue;
        sumPos = sumFwd = sumUp = {};
        hasRefFwd = false;
        bestRank = 0;
        for (int mode = 0; mode < 2 && usedN == 0; ++mode) {
            for (uint32_t i = 0; i < sNum; ++i) {
                uintptr_t sock = ReadU32(sData + i * 4);
                if (!sock || !IsLiveObject(sock)) continue;
                uint32_t sFn = ReadU32(sock + oSockName);
                char sName[64] = {};
                if (!FNameStr(sFn, sName, sizeof sName)) continue;
                bool match = false;
                if (mode == 0 && prefN > 0) {
                    for (int k = 0; k < prefN; ++k) if (prefNames[k] == sFn) { match = true; break; }
                } else if (mode == 1) {
                    int r = MuzzleSocketRank(sName);
                    if (r > bestRank) { bestRank = r; sumPos = sumFwd = sumUp = {}; hasRefFwd = false; usedN = 0; match = true; }
                    else if (r > 0 && r == bestRank) match = true;
                }
                if (!match) continue;

                uint32_t bFn = ReadU32(sock + oSockBone);
                char bName[64] = {};
                if (!FNameStr(bFn, bName, sizeof bName)) continue;
                int mb = elbowBone;
                for (int bi = 0; bi < g_sk.n; ++bi) {
                    if (!_stricmp(g_sk.name[bi], bName)) { mb = bi; break; }
                }
                float rl[3] = {};
                int rr[3] = {};
                if (!ReadOrigSocketPose(sock, oSockLoc, oSockRot, rl, rr)) continue;

                Mat3 mbInElbRot = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
                Vec3 mbInElbPos = {};
                if (mb == elbowBone) {
                    // Static socket on elbow bone directly — 100% pose-independent!
                } else if (mb == wpnBone) {
                    if (arm.bindWepOk) {
                        mbInElbRot = arm.wFromE;
                        mbInElbPos = arm.wPosInE;
                    } else {
                        mbInElbRot = g_gunPieceWpnInElbRot;
                        mbInElbPos = g_gunPieceWpnInElbPos;
                    }
                } else {
                    bool foundPiece = false;
                    for (int j = 0; j < g_gunPieceN; ++j) {
                        if (g_gunPiece[j].bone == mb) {
                            mbInElbRot = g_gunPiece[j].rot;
                            mbInElbPos = g_gunPiece[j].pos;
                            foundPiece = true;
                            break;
                        }
                    }
                    if (!foundPiece && mb >= 0 && mb < g_sk.n) {
                        Mat3 mbBind = {};
                        Vec3 mbBindPos = {};
                        BindPose(mb, mbBind, mbBindPos);
                        mbInElbRot = Mul(Tr(elbBind), mbBind);
                        mbInElbPos = Mul(Tr(elbBind), Sub(mbBindPos, elbBindPos));
                    }
                }
                Mat3 relM = RotatorToMat(rr[0], rr[1], rr[2]);
                Mat3 mRot = Mul(mbInElbRot, relM);
                Vec3 mPos = Add(mbInElbPos, Mul(mbInElbRot, Vec3{ rl[0], rl[1], rl[2] }));
                Vec3 mFwd = { mRot.m[0][0], mRot.m[1][0], mRot.m[2][0] };
                Vec3 mUp  = { mRot.m[0][2], mRot.m[1][2], mRot.m[2][2] };
                Vec3 rlV  = { rl[0], rl[1], rl[2] };
                if (mb == elbowBone && Len(rlV) > 20.0f &&
                    Dot(Vec3{ relM.m[0][0], relM.m[1][0], relM.m[2][0] }, Nrm(rlV)) < -0.5f) {
                    mFwd = Scl(mFwd, -1.0f);
                }
                Vec3 mFwdN = Nrm(mFwd);
                if (mode == 0) {
                    if (hasRefFwd && Dot(mFwdN, refFwd) < 0.96f) continue;
                    if (!hasRefFwd) { refFwd = mFwdN; hasRefFwd = true; }
                }
                sumPos = Add(sumPos, mPos);
                sumFwd = Add(sumFwd, mFwd);
                sumUp  = Add(sumUp,  mUp);
                if (usedN == 0) {
                    strcpy_s(firstSockName, sName);
                    strcpy_s(firstBoneName, bName);
                }
                usedN++;
            }
        }
    }
    if (usedN <= 0 || Len(sumFwd) < 1e-4f) {
        static uintptr_t s_lastNoSockWep = 0;
        static int s_lastNoSockSide = -1;
        if (weapon != s_lastNoSockWep || gunSide != s_lastNoSockSide) {
            s_lastNoSockWep = weapon;
            s_lastNoSockSide = gunSide;
            char wn[64] = "?", list[384] = "";
            ObjName(ObjClass(weapon), wn, sizeof wn);
            for (int ci = 0; ci < candN; ++ci) {
                uint32_t sd = ReadU32(candSkel[ci] + oSockets), sn = ReadU32(candSkel[ci] + oSockets + 4);
                for (uint32_t i = 0; sd >= 0x10000 && i < sn && i < 16; ++i) {
                    uintptr_t sk = ReadU32(sd + i * 4);
                    char sNm[48] = "";
                    if (sk && IsLiveObject(sk) && FNameStr(ReadU32(sk + oSockName), sNm, sizeof sNm)) {
                        if (list[0]) strcat_s(list, ",");
                        strcat_s(list, sNm);
                    }
                }
            }
            Log("body: weapon %s (%c) had 0 matching muzzle sockets (cands=%d, sockets=[%s])",
                wn, gunSide ? 'R' : 'L', candN, list[0] ? list : "none");
        }
        return false;
    }

    Vec3 mPos = Scl(sumPos, 1.0f / (float)usedN);
    Vec3 fwd = Nrm(sumFwd);
    // Construct roll-free upright basis strictly from static canonical skeleton bind axes (never live SpaceBases!)
    Vec3 canonFwd = {}, canonUp = {};
    if (gunSide == 1 || g_arm[1].elbow < 0 || !g_arm[1].bindWepOk) {
        Mat3 canonWpn = (gunSide == 0) ? MirrorGunMap(CanonicalRightWeaponMap()) : CanonicalRightWeaponMap();
        Mat3 canonElb = arm.bindWepOk ? Mul(canonWpn, Tr(arm.wFromE)) : Mul(canonWpn, Tr(g_gunPieceWpnInElbRot));
        canonFwd = { canonElb.m[0][0], canonElb.m[0][1], canonElb.m[0][2] };
        canonUp  = { canonElb.m[2][0], canonElb.m[2][1], canonElb.m[2][2] };
    } else {
        // Mirror Right Elbow canonical posture across character Y=0 plane strictly in static BindPose Component Space!
        Mat3 elbBindR = {};
        Vec3 elbBindRPos = {};
        BindPose(g_arm[1].elbow, elbBindR, elbBindRPos);
        Mat3 canonElbR = Mul(CanonicalRightWeaponMap(), Tr(g_arm[1].wFromE));
        Vec3 rFwdComp = Mul(elbBindR, Vec3{ canonElbR.m[0][0], canonElbR.m[0][1], canonElbR.m[0][2] });
        Vec3 rUpComp  = Mul(elbBindR, Vec3{ canonElbR.m[2][0], canonElbR.m[2][1], canonElbR.m[2][2] });
        Vec3 lFwdComp = { rFwdComp.x, -rFwdComp.y, rFwdComp.z };
        Vec3 lUpComp  = { rUpComp.x,  -rUpComp.y,  rUpComp.z };
        canonFwd = Nrm(Mul(Tr(elbBind), lFwdComp));
        canonUp  = Nrm(Mul(Tr(elbBind), lUpComp));
    }
    float canonDot = Dot(fwd, canonFwd);
    if (canonDot < 0.45f) {
        static uintptr_t s_lastSkipWep = 0;
        static int s_lastSkipSide = -1;
        if (weapon != s_lastSkipWep || gunSide != s_lastSkipSide) {
            s_lastSkipWep = weapon;
            s_lastSkipSide = gunSide;
            char wn[64] = "?", sn[96] = "?";
            ObjName(ObjClass(weapon), wn, sizeof wn);
            ObjName(pickedSkel, sn, sizeof sn);
            Log("body: skipped socket auto-align for %s (%c, skel=%s, bone=%s, sock=%s, wm=%u): canonDot=%.2f",
                wn, gunSide ? 'R' : 'L', sn, firstBoneName, firstSockName, (unsigned)wmNum, canonDot);
        }
        return false;
    }
    Vec3 upRef = canonUp;
    float sockUpDot = 0.0f;
    if (Len(sumUp) > 1e-4f) {
        Vec3 mUpN = Nrm(sumUp);
        sockUpDot = Dot(mUpN, canonUp);
        if (fabsf(sockUpDot) > 0.65f) {
            // Exact model-authored upright axis (mirrored on left-hand -Z sockets) when consistent with top of gun!
            upRef = (sockUpDot >= 0.0f) ? mUpN : Scl(mUpN, -1.0f);
        }
    }
    Vec3 right = Nrm(Cross(upRef, fwd));
    Vec3 up = Nrm(Cross(fwd, right));
    outElbMap = Tr(FromCols(fwd, right, up));
    outMuzzleInElb = mPos;
    if (outSockName && outSockNameSz > 0) strncpy_s(outSockName, outSockNameSz, firstSockName, _TRUNCATE);

    static uintptr_t s_lastLoggedWep = 0;
    static int s_lastLoggedSide = -1;
    if (weapon != s_lastLoggedWep || gunSide != s_lastLoggedSide) {
        s_lastLoggedWep = weapon;
        s_lastLoggedSide = gunSide;
        char wn[64] = "?";
        ObjName(ObjClass(weapon), wn, sizeof wn);
        Log("body: auto-aligned %s (%c, BindPose elbow) from socket %s (bone=%s, n=%d, muzElb=(%.1f %.1f %.1f) uu, canonDot=%.2f, sockUpDot=%.2f, usedSockUp=%d)",
            wn, gunSide ? 'R' : 'L', firstSockName, firstBoneName, usedN, mPos.x, mPos.y, mPos.z, canonDot, sockUpDot, fabsf(sockUpDot) > 0.65f ? 1 : 0);
    }
    return true;
}

static std::atomic<bool> g_muzzleInHandOk{ false };
static std::atomic<float> g_muzzleInHand[3] = { 0.0f, 0.0f, 0.0f };

// Unified built-in per-weapon VR calibration table (right-hand authored; left hand auto-mirrored across Y=0).
// yawDeg/pitchDeg/rollDeg rotate the elbow/weapon frame in controller aim space so the visual barrel == ctrl.col(0).
struct WeaponCalibEntry {
    const char* cls;
    float yawDeg, pitchDeg, rollDeg;
    float shiftF, shiftR, shiftU;   // optional explicit grip offset (m) if hasShift
    bool  hasShift;
    float muzF, muzR, muzU;         // optional explicit muzzle tip from grip (m) if hasMuz
    bool  hasMuz;
};
static const WeaponCalibEntry kWeaponCalib[] = {
    { "TnWeaponAssaultRifle",    0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponHeavyPistol",     0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponBurstRifle",      0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponIonBlaster",      0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponShotgun",         0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponEmpShotgun",      0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponSniperRifle",     0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponRocketLauncher",  0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponBazooka",         0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponHeavyMG",         0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponSawblade",        0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponGrenadeLauncher", 0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponClusterCannon",   0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponChainBeam",       0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponDrainGun",        0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponAoESlow",         0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponRepairRay",       0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponTracerDart",      0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponSysCorruptor",    0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponPlasmaCannon",    0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
    { "TnWeaponFlakCannon",      0.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, false,  0.0f, 0.0f, 0.0f, false },
};
static const WeaponCalibEntry* FindWeaponCalib(const char* cls)
{
    if (!cls || !*cls) return nullptr;
    for (const auto& e : kWeaponCalib) {
        if (!_stricmp(cls, e.cls)) return &e;
    }
    return nullptr;
}
static Mat3 ApplyWeaponCalibRot(const Mat3& baseElbMap, const WeaponCalibEntry* cal, int gunSide)
{
    if (!cal) return baseElbMap;
    if (fabsf(cal->yawDeg) < 0.01f && fabsf(cal->pitchDeg) < 0.01f && fabsf(cal->rollDeg) < 0.01f) return baseElbMap;
    const float m = (gunSide == 0) ? -1.0f : 1.0f;
    const int pUU = (int)lrintf(cal->pitchDeg * (65536.0f / 360.0f)) & 0xFFFF;
    const int yUU = (int)lrintf(m * cal->yawDeg * (65536.0f / 360.0f)) & 0xFFFF;
    const int rUU = (int)lrintf(m * cal->rollDeg * (65536.0f / 360.0f)) & 0xFFFF;
    return Mul(RotatorToMat(pUU, yUU, rUU), baseElbMap);
}
static char g_auditWepCls[64] = "";
static char g_auditSockName[64] = "-";
static int  g_auditSide = 1;
static bool g_auditSockOk = false;
static bool g_auditFrozen = false;
static Vec3 g_auditShiftCm = {};
static Vec3 g_auditMuzCm = {};
static float g_auditCMinXCm = 0.0f, g_auditCMaxXCm = 0.0f;

static Vec3 ComputeWeaponAutoShift(const Mat3& weaponMap, bool hasMuzzle, const Vec3& muzzleLocal,
                                   const GunPiece* pieces, int pieceN, float wWorldScale, float ws, bool isFrozen,
                                   Vec3* outCMin = nullptr, Vec3* outCMax = nullptr, Vec3* outMAim = nullptr,
                                   bool hasGrip = false, const Vec3& gripLocal = Vec3{ 0, 0, 0 })
{
    auto clampF = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
    Vec3 cMin = { 1e9f, 1e9f, 1e9f };
    Vec3 cMax = { -1e9f, -1e9f, -1e9f };
    if (pieces && pieceN > 0) {
        for (int j = 0; j < pieceN; ++j) {
            Vec3 pa = Scl(Mul(weaponMap, pieces[j].pos), wWorldScale);
            cMin.x = fminf(cMin.x, pa.x); cMax.x = fmaxf(cMax.x, pa.x);
            cMin.y = fminf(cMin.y, pa.y); cMax.y = fmaxf(cMax.y, pa.y);
            cMin.z = fminf(cMin.z, pa.z); cMax.z = fmaxf(cMax.z, pa.z);
        }
    } else {
        cMin = cMax = { 0, 0, 0 };
    }
    Vec3 cMid = Scl(Add(cMin, cMax), 0.5f);
    Vec3 mAim = hasMuzzle ? Scl(Mul(weaponMap, muzzleLocal), wWorldScale) : Vec3{ 0, 0, 0 };
    Vec3 gripAim = hasGrip ? Scl(Mul(weaponMap, gripLocal), wWorldScale) : Vec3{ 0, 0, 0 };
    if (outCMin) *outCMin = cMin;
    if (outCMax) *outCMax = cMax;
    if (outMAim) *outMAim = mAim;

    // When a validated MuzzleFlash socket is available, trust mAim.y / mAim.z directly instead of clamping
    // against cloud-piece bone origins (cMin..cMax): heavy weapons (ShockwaveGun, etc.) have muzzle sockets
    // lower than their cloud bone pivots, so clamping on freeze slammed the gun 11-20 cm downward 1 s after swap!
    const float anchorY = hasMuzzle ? mAim.y : (hasGrip ? gripAim.y : cMid.y);
    const float shiftR = clampF(-anchorY, -0.35f * ws, 0.35f * ws);

    const float targetBarrelUp = 0.008f * ws;
    const float anchorZ = hasMuzzle ? mAim.z : (hasGrip ? gripAim.z : cMid.z);
    float shiftU = clampF(targetBarrelUp - anchorZ, -0.25f * ws, 0.30f * ws);
    if (!hasMuzzle && isFrozen && pieceN >= 8 && (cMin.z + shiftU) < -0.24f * ws) {
        shiftU = fminf(shiftU + (-0.24f * ws - (cMin.z + shiftU)) * 0.50f, 0.30f * ws);
    }

    float shiftF = 0.0f;
    if (hasGrip) {
        // Align weapon handle/barrel forward from Wpn_XW (+18 cm default matching user calibration) so barrel & cuff
        // sit naturally on the forearm without leaving gaps or floating too far back/forward.
        shiftF = -gripAim.x + 0.18f * ws;
        if (hasMuzzle && (mAim.x + shiftF) < 0.14f * ws) {
            shiftF = 0.14f * ws - mAim.x;
        }
        shiftF = clampF(shiftF, -0.36f * ws, 0.22f * ws);
    } else {
        shiftF = (pieceN >= 8) ? (-0.10f * ws - cMin.x) : 0.0f;
        if (hasMuzzle && (mAim.x + shiftF) < 0.16f * ws) {
            float wantF = 0.16f * ws - mAim.x;
            if (pieceN >= 8 && (cMin.x + wantF) > -0.02f * ws) wantF = -0.02f * ws - cMin.x;
            if (wantF > shiftF) shiftF = wantF;
        }
        shiftF = clampF(shiftF, -0.12f * ws, 0.22f * ws);
    }
    return { shiftF, shiftR, shiftU };
}

static Mat3 CanonicalRightWeaponMap()
{
    Vec3 r0 = Nrm({ 0.71f, 0.65f, 0.22f });
    Vec3 r1 = Nrm(Sub({ -0.66f, 0.56f, 0.48f }, Scl(r0, Dot({ -0.66f, 0.56f, 0.48f }, r0))));
    Vec3 r2 = Nrm(Cross(r0, r1));
    Mat3 m = { { { r0.x, r0.y, r0.z }, { r1.x, r1.y, r1.z }, { r2.x, r2.y, r2.z } } };
    return m;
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

static void BindPose(int b, Mat3& r, Vec3& p);
Mat3 AxisAngle(Vec3 k, float ang);
bool MeleeAttacking(uintptr_t comp);

void FindArms(uintptr_t mesh)
{
    if (g_ikMesh == mesh) return;
    g_ikMesh = mesh;
    g_weaponMapOk = false;
    const char* sideName[2] = { "L", "R" };
    Vec3 shBindP[2] = {};
    bool shBindOk[2] = {};
    for (int s = 0; s < 2; s++) {
        char b[64];
        sprintf_s(b, "%s_Arm02_Shoulder_XB", sideName[s]);
        int shIdx = FindBone(b);
        if (shIdx >= 0) { Mat3 sr; BindPose(shIdx, sr, shBindP[s]); shBindOk[s] = true; }
    }
    Vec3 bindBodyFwd = { 1, 0, 0 };
    if (shBindOk[0] && shBindOk[1]) {
        Vec3 shLine = Sub(shBindP[1], shBindP[0]); shLine.z = 0.0f;
        if (Len(shLine) > 1e-3f) {
            bindBodyFwd = Nrm(Cross(Nrm(shLine), Vec3{ 0, 0, 1 }));
            if (bindBodyFwd.x < 0.0f) bindBodyFwd = Scl(bindBodyFwd, -1.0f);
        }
    }
    for (int s = 0; s < 2; s++) {
        char b[64];
        Arm& a = g_arm[s];
        a.bindOk = false;
        a.bindWepOk = false;
        a.handBindOk = false;
        a.l1Ref = a.l2Ref = 0.0f;
        a.palmOffBind = 12.0f;
        sprintf_s(b, "%s_Arm01_Clav_XB", sideName[s]);          a.clav = FindBone(b);
        sprintf_s(b, "%s_Arm02_Shoulder_XB", sideName[s]);      a.shoulder = FindBone(b);
        sprintf_s(b, "%s_Arm03_Elbow_XB", sideName[s]);         a.elbow = FindBone(b);
        sprintf_s(b, "%s_Arm04_Hand_XB", sideName[s]);          a.hand = FindBone(b);
        sprintf_s(b, "%s_Weapon01_Wpn_XW", sideName[s]);        a.weapon = FindBone(b);
        sprintf_s(b, "%s_Finger03_Middle01_XL2", sideName[s]);  a.finger = FindBone(b);
        sprintf_s(b, "%s_Finger01_Thumb01_XL2", sideName[s]);   a.thumb = FindBone(b);
        if (a.shoulder >= 0 && a.elbow >= 0 && a.hand >= 0) {
            Mat3 sR, eR, hR;
            Vec3 sP, eP, hP;
            BindPose(a.shoulder, sR, sP);
            BindPose(a.elbow, eR, eP);
            BindPose(a.hand, hR, hP);
            Vec3 uBind = Sub(eP, sP), fBind = Sub(hP, eP);
            float l1 = Len(uBind), l2 = Len(fBind);
            if (l1 > 1.0f && l2 > 1.0f) {
                Vec3 uDir = Nrm(uBind), fDir = Nrm(fBind);
                Vec3 up = { 0, 0, 1 };
                Vec3 uPerp = Sub(up, Scl(uDir, Dot(up, uDir)));
                if (Len(uPerp) < 0.1f) uPerp = Sub(Vec3{ 1, 0, 0 }, Scl(uDir, uDir.x));
                Vec3 fPerp = Sub(up, Scl(fDir, Dot(up, fDir)));
                if (Len(fPerp) < 0.1f) fPerp = Sub(Vec3{ 1, 0, 0 }, Scl(fDir, fDir.x));
                a.l1Ref = l1;
                a.l2Ref = l2;
                a.uRefFrameT = Tr(Frame(Mul(Tr(sR), uDir), Mul(Tr(sR), Nrm(uPerp))));
                a.fRefFrameT = Tr(Frame(Mul(Tr(eR), fDir), Mul(Tr(eR), Nrm(fPerp))));
                a.hFromE = Mul(Tr(eR), hR);
                a.bindOk = true;
                Vec3 flB = Mul(Tr(hR), fDir);
                Vec3 tlB = Mul(Tr(hR), bindBodyFwd);
                if (Len(Sub(tlB, Scl(flB, Dot(tlB, flB)))) < 0.15f) tlB = Mul(Tr(hR), Vec3{ 0, 0, 1 });
                a.flBind = flB;
                a.handLocalBind = Frame(flB, tlB);
                if (a.weapon >= 0) {
                    Mat3 wR; Vec3 wP;
                    BindPose(a.weapon, wR, wP);
                    a.wFromE = Mul(Tr(eR), wR);
                    a.wPosInE = Mul(Tr(eR), Sub(wP, eP));
                    a.bindWepOk = true;
                    Vec3 wp = { g_sk.ref[a.weapon][4], g_sk.ref[a.weapon][5], g_sk.ref[a.weapon][6] };
                    a.palmOffBind = fminf(fmaxf(Len(wp) * 0.5f, 8.0f), 18.0f);
                } else {
                    a.palmOffBind = 12.0f;
                }
                a.handBindOk = true;
            }
        }
        Log("body: %s arm: clavicle %d shoulder %d elbow %d hand %d weapon %d finger %d thumb %d (bind %s %.0f/%.0f)", sideName[s], a.clav,
            a.shoulder, a.elbow, a.hand, a.weapon, a.finger, a.thumb, a.bindOk ? "ok" : "no", a.l1Ref, a.l2Ref);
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
float g_armFitBase[2] = { 1.0f, 1.0f };
static float g_dbgArmIkDeg[2] = {}, g_dbgArmVisDeg[2] = {}, g_dbgArmWristErr[2] = {};
float g_bodyTurn;  // ApplyVRBodyFrame's turn of the skeleton this frame (world yaw, UU)

// Singularity-free VRIK 2-bone solver using the bend-plane normal and wrist-continuity elbow pole so turning the
// hand sideways ("checking wristwatch" pose) swings the elbow and forearm naturally behind the hand.
void SolveVRArm(float* a, int n, int s, const Mat3& handRot, Vec3 T, Vec3 bodyFwd, Vec3 up, Vec3 out, Vec3 ctrlFwd, Vec3 ctrlUp,
                float k1, float k2, float& outStretch, float foreVisualPref = 1.0f)
{
    outStretch = 1.0f;
    const Arm& A = g_arm[s];
    Vec3 S = V3(a + A.shoulder * 8 + 4), E0 = V3(a + A.elbow * 8 + 4), W0 = V3(a + A.hand * 8 + 4);
    float l1 = (A.bindOk ? A.l1Ref : Len(Sub(E0, S))) * k1;
    float l2 = (A.bindOk ? A.l2Ref : Len(Sub(W0, E0))) * k2;
    if (l1 < 1e-3f || l2 < 1e-3f) return;
    Vec3 toT = Sub(T, S);
    float rawDist = Len(toT);
    Vec3 dir = rawDist > 1e-3f ? Scl(toT, 1.0f / rawDist) : bodyFwd;
    float reach = (l1 + l2) * 0.998f;
    Vec3 S2 = S;
    if (rawDist > reach) {
        float protract = fminf(rawDist - reach, (l1 + l2) * 0.16f);
        S2 = Add(S, Scl(dir, protract));
        toT = Sub(T, S2);
        rawDist = Len(toT);
        if (rawDist > 1e-3f) dir = Scl(toT, 1.0f / rawDist);
    }
    if (rawDist > reach && reach > 1e-3f) {
        float stretch = fminf(rawDist / reach, 1.55f);
        l1 *= stretch;
        l2 *= stretch;
        reach = (l1 + l2) * 0.998f;
        outStretch = stretch;
        // If player reaches even beyond 1.55x calibrated ArmLength, shift shoulder S2 forward for the tiny remainder
        // so the forearm bone ALWAYS connects seamlessly to the wrist (zero mid-calibration wrist detachment!).
        if (rawDist > reach) {
            S2 = Add(S2, Scl(dir, rawDist - reach));
            toT = Sub(T, S2);
            rawDist = Len(toT);
            if (rawDist > 1e-3f) dir = Scl(toT, 1.0f / rawDist);
        }
    }
    float dist = fminf(fmaxf(rawDist, fabsf(l1 - l2) + 0.5f), reach);

    // Wrist-continuity VRIK elbow pole: the forearm flows from the elbow directly into the hand's pointing direction
    // (wristBack = -ctrlFwd) and ulnar edge (-ctrlUp), clamped against inward chest cross-over.
    Vec3 wristBack = Scl(ctrlFwd, -1.0f);
    float outDot = Dot(wristBack, out);
    if (outDot < -0.15f) wristBack = Add(wristBack, Scl(out, -0.15f - outDot));
    Vec3 torsoPole = Add(Add(Scl(up, -0.60f), Scl(out, 0.45f)), Scl(bodyFwd, -0.20f));
    Vec3 handPole = Add(Scl(wristBack, 1.15f), Scl(ctrlUp, -0.55f));
    if (s == 0 && ((g_isBruticus && VRBruticusShieldActive()) || (WeaponsSwordDuel() && VRDuelBlocking()))) {
        // Bruticus left-arm Vortex propeller shield IK: drop elbow down & outward left so holding the left forearm
        // naturally across the chest aims the huge outer-forearm rotor shield straight forward with zero wrist strain!
        torsoPole = Add(Add(Scl(up, -0.95f), Scl(out, 0.90f)), Scl(bodyFwd, -0.15f));
        handPole  = Add(Scl(wristBack, 0.75f), Scl(ctrlUp, -0.25f));
    }
    Vec3 pole = Add(torsoPole, handPole);
    if (Len(pole) < 1e-3f) pole = Add(Scl(up, -0.85f), Scl(out, 0.50f));
    Vec3 perp = Sub(pole, Scl(dir, Dot(pole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(torsoPole, Scl(dir, Dot(torsoPole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(out, Scl(dir, Dot(out, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(up, Scl(dir, Dot(up, dir)));
    perp = Nrm(perp);

    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    float sinA = sqrtf(fmaxf(0.0f, 1.0f - cosA * cosA));
    Vec3 E_ik = Add(S2, Scl(Add(Scl(dir, cosA), Scl(perp, sinA)), l1));
    Vec3 E = E_ik;
    if (fabsf(foreVisualPref - 1.0f) > 1e-3f) {
        // Keep the visible forearm proportionally scaled (both width & length = l2 * foreVisualPref),
        // anchored strictly to the wrist T along the TRUE IK forearm direction (T - E_ik) so elbow bend timing
        // and angle match the player's real ArmLength while wrist stays locked with zero gaps.
        Vec3 fDirIk = Nrm(Sub(T, E_ik));
        Vec3 E_cand = Sub(T, Scl(fDirIk, l2 * foreVisualPref));
        if (Len(Sub(E_cand, S2)) >= l1 * 0.35f) {
            E = E_cand;
        }
    }

    if (A.bindOk) {
        Vec3 uDir = Nrm(Sub(E, S2));
        Vec3 fDir = Nrm(Sub(T, E));
        // Bend-plane normal stays perpendicular to both upper arm and forearm across 0..180 deg bend.
        Vec3 planeN = Nrm(Cross(dir, perp));
        Vec3 uUp = Nrm(Cross(uDir, planeN));
        Vec3 fUp = Nrm(Cross(fDir, planeN));
        Mat3 upperRot = Mul(Frame(uDir, uUp), A.uRefFrameT);
        MoveSubtree(a, n, A.shoulder, upperRot, S2);

        Mat3 foreBase = Mul(Frame(fDir, fUp), A.fRefFrameT);
        Mat3 expectedHand = Mul(foreBase, A.hFromE);
        Vec3 rLocal = Mul(Tr(expectedHand), fUp);
        Vec3 rWant = Mul(handRot, rLocal);
        Vec3 rProj = Sub(rWant, Scl(fDir, Dot(rWant, fDir)));
        Mat3 foreRot = foreBase;
        if (Len(rProj) > 0.1f) {
            rProj = Nrm(rProj);
            float twist = atan2f(Dot(fDir, Cross(fUp, rProj)), Dot(fUp, rProj));
            // Anatomical pronation/supination: 82% of wrist roll happens along the radius/ulna of the forearm.
            float foreTwist = fminf(fmaxf(twist * 0.82f, -1.83f), 1.83f);
            foreRot = Mul(AxisAngle(fDir, foreTwist), foreBase);
        }
        MoveSubtree(a, n, A.elbow, foreRot, E);
    } else {
        MoveSubtree(a, n, A.shoulder, Mul(RotFromTo(Sub(E0, S), Sub(E, S2)), BoneRot(a + A.shoulder * 8)), S2);
        Vec3 E1 = V3(a + A.elbow * 8 + 4), W1 = V3(a + A.hand * 8 + 4);
        MoveSubtree(a, n, A.elbow, Mul(RotFromTo(Sub(W1, E1), Sub(T, E)), BoneRot(a + A.elbow * 8)), E);
    }
    MoveSubtree(a, n, A.hand, handRot, T);
    {
        Vec3 uIk = Nrm(Sub(E_ik, S2)), fIk = Nrm(Sub(T, E_ik));
        Vec3 uVis = Nrm(Sub(E, S2)), fVis = Nrm(Sub(T, E));
        g_dbgArmIkDeg[s] = acosf(fminf(fmaxf(Dot(uIk, fIk), -1.0f), 1.0f)) * 57.29578f;
        g_dbgArmVisDeg[s] = acosf(fminf(fmaxf(Dot(uVis, fVis), -1.0f), 1.0f)) * 57.29578f;
        g_dbgArmWristErr[s] = Len(Sub(V3(a + A.hand * 8 + 4), T));
    }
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
    if (!weapon || !IsLiveObject(weapon) || meshesOff <= 0 || animOff <= 0 || meshOff <= 0) return 0;
    uint32_t arr = ReadU32(weapon + meshesOff), num = ReadU32(weapon + meshesOff + 4);
    if (arr < 0x10000u || num == 0 || num > 16u) return 0;
    int n = 0;
    for (uint32_t m = 0; m < num && m < 8 && n < max; m++) {
        uintptr_t wm = ReadU32(arr + m * 4);
        uintptr_t a = wm && IsLiveObject(wm) ? ReadU32(wm + animOff) : 0;
        uintptr_t c = a && IsLiveObject(a) ? ReadU32(a + meshOff) : 0;
        if (c && IsLiveObject(c)) out[n++] = c;
    }
    return n;
}

static int CollectWeaponModComps(uintptr_t weapon, uintptr_t* out, int max)
{
    static int meshesOff = -2, modAttOff = -1, modMeshCompOff = -1, modStructSz = 0;
    if (meshesOff == -2) {
        meshesOff = PropOffset("HM_Engine.HmWeapon._WeaponMeshes");
        modAttOff = PropOffset("TransGame.TnWeaponMesh.WeaponModificationMeshAttachments");
        modMeshCompOff = PropOffset("TransGame.TnWeaponMesh.WeaponModificationInfo.MeshComp");
        uintptr_t st = FindObject("TransGame.TnWeaponMesh.WeaponModificationInfo");
        modStructSz = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
        Log("body: TnWeaponMesh mods +%X MeshComp +%X structSz %d", modAttOff, modMeshCompOff, modStructSz);
    }
    if (!weapon || !IsLiveObject(weapon) || meshesOff <= 0 || modAttOff <= 0 || modMeshCompOff < 0 || modStructSz < 4 || modStructSz > 256)
        return 0;
    uint32_t arr = ReadU32(weapon + meshesOff), num = ReadU32(weapon + meshesOff + 4);
    if (arr < 0x10000 || num == 0 || num > 8) return 0;
    int n = 0;
    for (uint32_t m = 0; m < num && n < max; ++m) {
        uintptr_t wm = ReadU32(arr + m * 4);
        if (!wm || !IsLiveObject(wm)) continue;
        uintptr_t mData = ReadU32(wm + modAttOff);
        uint32_t mNum = ReadU32(wm + modAttOff + 4);
        if (mData < 0x10000 || mNum == 0 || mNum > 32) continue;
        for (uint32_t k = 0; k < mNum && n < max; ++k) {
            uintptr_t mc = ReadU32(mData + k * modStructSz + modMeshCompOff);
            if (mc && IsLiveObject(mc)) {
                bool dup = false;
                for (int q = 0; q < n; ++q) if (out[q] == mc) { dup = true; break; }
                if (!dup) out[n++] = mc;
            }
        }
    }
    return n;
}

void RestoreGun()
{
    static int scaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
    for (int i = 0; i < g_shrunkN; i++)
        if (scaleOff > 0 && IsLiveObject(g_shrunk[i].comp)) *(uint32_t*)(g_shrunk[i].comp + scaleOff) = g_shrunk[i].scale;
    if (g_shrunkN) Log("body: the gun back at its own size (%d meshes)", g_shrunkN);
    g_shrunkN = 0;
}

void SizeGun(uintptr_t weapon, float k)
{
    static uintptr_t hidden;
    bool own = fabsf(k - 1.0f) < 1e-3f;
    if (own || weapon != hidden) { RestoreGun(); hidden = 0; }
    if (own || !weapon || !IsLiveObject(weapon)) return;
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
        for (int c = 0; c < nc && g_shrunkN < 16; c++) {
            if (comps[c] && IsLiveObject(comps[c])) g_shrunk[g_shrunkN++] = { comps[c], ReadU32(comps[c] + scaleOff) };
        }
        if (g_shrunkN) Log("body: the gun's %d meshes resized (%d mesh actors)", g_shrunkN, g_gunActorN);
    }
    for (int i = 0; i < g_shrunkN; i++) {
        if (!IsLiveObject(g_shrunk[i].comp)) continue;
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
struct FaceBind {
    uintptr_t mesh;
    bool ok;
    bool headRotOk;
    Vec3 right, fwd;
    Vec3 headRight, headFwd, headUp;   // local basis in head bone frame for full 3D orientation (somersaults / flips)
    int eye[8];
    int eyes;
};
static FaceBind g_faceBind;
static void ResolveFace()
{
    if (g_faceBind.mesh == g_sk.mesh) return;
    g_faceBind = {};
    g_faceBind.mesh = g_sk.mesh;
    int h = g_sk.head;
    if (h < 0) return;
    Mat3 hr;
    Vec3 hp;
    BindPose(h, hr, hp);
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
    if (ns[0] && ns[1]) {
        Vec3 L = Scl(side[0], 1.0f / ns[0]), R = Scl(side[1], 1.0f / ns[1]);
        Vec3 right = Sub(R, L);
        right.z = 0.0f;
        if (Len(right) >= 0.5f) {
            right = Nrm(right);
            Vec3 fwd = Cross(right, Vec3{ 0, 0, 1 });   // (X forward, Y right, Z up)
            g_faceBind.right = Mul(Tr(hr), right);
            g_faceBind.fwd = Mul(Tr(hr), fwd);
            g_faceBind.headRight = g_faceBind.right;
            g_faceBind.headFwd = g_faceBind.fwd;
            g_faceBind.headUp = Mul(Tr(hr), Vec3{ 0, 0, 1 });
            g_faceBind.ok = true;
            g_faceBind.headRotOk = true;
            Vec3 mid = Sub(Scl(Add(L, R), 0.5f), hp);
            Log("body: the face: %d eyelid bones, the eyes %.1f forward %.1f up from the head bone (bind pose), %.1f apart", g_faceBind.eyes,
                Dot(mid, fwd), mid.z, Len(Sub(R, L)));
            return;
        }
        Log("body: the eyelids are not side by side - a scene's facing from the body");
    } else {
        Log("body: no eyelid bones under the head - a scene's eyes from the head bone, its facing from the body");
    }
    // Fallback 3D head orientation basis for skeletons without eyelid bones (e.g. Bruticus): use shoulder line in bind pose.
    int lSh = FindBone("L_Arm02_Shoulder_XB"), rSh = FindBone("R_Arm02_Shoulder_XB");
    Vec3 right = { 0, 1, 0 };
    if (lSh >= 0 && rSh >= 0) {
        Mat3 lr, rr;
        Vec3 lp, rp;
        BindPose(lSh, lr, lp);
        BindPose(rSh, rr, rp);
        Vec3 d = Sub(rp, lp);
        d.z = 0.0f;
        if (Len(d) > 1.0f) right = Nrm(d);
    }
    Vec3 fwd = Cross(right, Vec3{ 0, 0, 1 });
    g_faceBind.headRight = Mul(Tr(hr), right);
    g_faceBind.headFwd = Mul(Tr(hr), fwd);
    g_faceBind.headUp = Mul(Tr(hr), Vec3{ 0, 0, 1 });
    g_faceBind.headRotOk = true;
}

// Full 3x3 world orientation of the robot's head (cols = fwd, right, up; row-major 9 floats) for immersive flips/somersaults.
static bool HeadRotWorld(const float* a, int n, const float m[16], float outRot[9])
{
    ResolveFace();
    int h = g_sk.head;
    if (!g_faceBind.headRotOk || h < 0 || h >= n) return false;
    Mat3 cr = FromCols(Nrm(Vec3{ m[0], m[1], m[2] }), Nrm(Vec3{ m[4], m[5], m[6] }), Nrm(Vec3{ m[8], m[9], m[10] }));
    Mat3 hw = Mul(cr, BoneRot(a + h * 8));
    Vec3 F = Nrm(Mul(hw, g_faceBind.headFwd));
    Vec3 U = Nrm(Mul(hw, g_faceBind.headUp));
    Vec3 R = Cross(U, F);
    if (Len(R) < 0.01f) R = Mul(hw, g_faceBind.headRight);
    R = Nrm(R);
    U = Nrm(Cross(F, R));
    outRot[0] = F.x; outRot[1] = R.x; outRot[2] = U.x;
    outRot[3] = F.y; outRot[4] = R.y; outRot[5] = U.y;
    outRot[6] = F.z; outRot[7] = R.z; outRot[8] = U.z;
    return true;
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
static volatile bool g_gunInLeftHand = false;

// The gun's own bones: TFOC's arm guns are skinned (UseParentAnimComponent) to the arm's "cloud" pieces, the
// <side>_Cloud*_ElbowRobo##_XT bones under the elbow, not to the weapon bone (the forearm pieces that fold out into the
// gun). In the game's pose they sit round the weapon bone in the palm; here they keep that place on the weapon bone
// (which goes on the controller) at the gun's own size, WeaponScale - not the forearm's (ArmSize) nor where the solved
// forearm went. g_gunBone marks them for this frame (SizeLimbs leaves them alone).
bool g_gunBone[kMaxBones];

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
static uint32_t g_gunShapeWeapon;
static int g_gunShapeSide = -1;
static GunPiece g_gunShapePrev[64];
struct FrozenGunEntry {
    uintptr_t mesh;
    char cls[64];
    int side;
    int n;
    int modCount;
    GunPiece pieces[64];
    Mat3 wpnInElbRot;
    Vec3 wpnInElbPos;
    bool final;
};
static FrozenGunEntry g_frozenGuns[32] = {};
static int g_frozenGunsN = 0;

// Clean-sheet elbow-space weapon piece capture & direct placement (preserves 100% of native animations).
void TakeGunPieces(const float* a, int n, int elbow, int hand, int weapon)
{
    g_gunPieceN = 0;
    if (!a || n <= 0 || elbow < 0 || elbow >= n) return;
    const float* eb = a + elbow * 8;
    Mat3 er = BoneRot(eb);
    Vec3 ep = V3(eb + 4);
    if (weapon >= 0 && weapon < n) {
        const float* w = a + weapon * 8;
        g_gunPieceWpnInElbRot = Mul(Tr(er), BoneRot(w));
        g_gunPieceWpnInElbPos = Mul(Tr(er), Sub(V3(w + 4), ep));
    }
    for (int i = elbow + 1; i < n && g_gunPieceN < 64; i++) {
        if (!IsUnder(i, elbow) || IsUnder(i, hand) || !strstr(g_sk.name[i], "_Cloud")) continue;
        const float* b = a + i * 8;
        g_gunPiece[g_gunPieceN++] = { i, Mul(Tr(er), BoneRot(b)), Mul(Tr(er), Sub(V3(b + 4), ep)) };
        g_gunBone[i] = true;
    }
}

static bool ContainsCI(const char* hay, const char* needle);

static bool IsDynamicBarrelWeapon(const char* wCls)
{
    if (!wCls || !wCls[0]) return false;
    return ContainsCI(wCls, "GrenadeLauncher") || ContainsCI(wCls, "Pulsar") ||
           ContainsCI(wCls, "Sawblade") || ContainsCI(wCls, "Cluster") ||
           ContainsCI(wCls, "Slime") || ContainsCI(wCls, "Deton") ||
           ContainsCI(wCls, "AoeSlow") || ContainsCI(wCls, "GravityGrenade") ||
           ContainsCI(wCls, "PlasmaCannon") || ContainsCI(wCls, "FlakCannon") ||
           ContainsCI(wCls, "DrainGun");
}

static bool ApplyFrozenGunShape(uintptr_t weapon, int gunSide, bool animPlaying, bool fine, float pawnSpeed, DWORD heldMs)
{
    static DWORD s_lastAnimAt = 0;
    static uintptr_t s_steadyWep = 0;
    static int s_steadySide = -1, s_steadyN = 0;
    static GunPiece s_steadyPrev[64] = {};
    static DWORD s_steadySince = 0;
    const DWORD now = GetTickCount();
    bool piecesSteady = false;
    if (weapon && g_gunPieceN > 0 && g_gunPieceN <= 64) {
        if (weapon != s_steadyWep || gunSide != s_steadySide || g_gunPieceN != s_steadyN || animPlaying || fine) {
            s_steadyWep = weapon;
            s_steadySide = gunSide;
            s_steadyN = g_gunPieceN;
            memcpy(s_steadyPrev, g_gunPiece, (size_t)g_gunPieceN * sizeof(GunPiece));
            s_steadySince = now;
        } else {
            float maxDP = 0.0f, maxDA = 0.0f;
            for (int j = 0; j < g_gunPieceN; ++j) {
                float dp = Len(Sub(g_gunPiece[j].pos, s_steadyPrev[j].pos));
                float da = MatAngleDeg(g_gunPiece[j].rot, s_steadyPrev[j].rot);
                if (dp > maxDP) maxDP = dp;
                if (da > maxDA) maxDA = da;
            }
            memcpy(s_steadyPrev, g_gunPiece, (size_t)g_gunPieceN * sizeof(GunPiece));
            if (maxDP > 0.35f || maxDA > 0.60f) s_steadySince = now;
            piecesSteady = (s_steadySince != 0 && (now - s_steadySince) >= 400u);
        }
    }
    if (animPlaying) { s_lastAnimAt = now; return false; }
    if (!weapon || g_gunPieceN <= 0 || !g_sk.mesh) return false;
    if (heldMs < 900u || (s_lastAnimAt && now - s_lastAnimAt < 1200u)) return false;
    char wCls[64] = "";
    ObjName(ObjClass(weapon), wCls, sizeof wCls);
    if (!wCls[0]) return false;
    if (IsDynamicBarrelWeapon(wCls)) return false;

    uintptr_t tmpMods[16] = {};
    const int curModN = CollectWeaponModComps(weapon, tmpMods, 16);

    int found = -1;
    int staleSlot = -1;
    for (int i = 0; i < g_frozenGunsN; ++i) {
        if (g_frozenGuns[i].mesh == g_sk.mesh && g_frozenGuns[i].side == gunSide && !_stricmp(g_frozenGuns[i].cls, wCls)) {
            if (g_frozenGuns[i].modCount == curModN) found = i;
            else staleSlot = i;
            break;
        }
    }
    const bool stillNow = !fine && pawnSpeed < 60.0f;
    const bool allowCapture = stillNow && piecesSteady;
    if (found < 0 && allowCapture) {
        if (staleSlot >= 0) found = staleSlot;
        else if (g_frozenGunsN < 32) found = g_frozenGunsN++;
        else found = 0;
        FrozenGunEntry& fe = g_frozenGuns[found];
        fe = {};
        fe.mesh = g_sk.mesh;
        strncpy_s(fe.cls, wCls, _TRUNCATE);
        fe.side = gunSide;
        fe.n = g_gunPieceN;
        fe.modCount = curModN;
        memcpy(fe.pieces, g_gunPiece, (size_t)g_gunPieceN * sizeof(GunPiece));
        fe.wpnInElbRot = g_gunPieceWpnInElbRot;
        fe.wpnInElbPos = g_gunPieceWpnInElbPos;
        fe.final = true;
        Log("body: froze gun shape for %s (%c, %d pieces, mods=%d, still+steady)", wCls, gunSide ? 'R' : 'L', fe.n, fe.modCount);
        return true;
    }
    if (found >= 0) {
        FrozenGunEntry& fe = g_frozenGuns[found];
        if (heldMs < 2500u && !piecesSteady) return false;
        if (fe.n > 0 && fe.n <= 64) {
            g_gunPieceN = fe.n;
            memcpy(g_gunPiece, fe.pieces, (size_t)fe.n * sizeof(GunPiece));
            g_gunPieceWpnInElbRot = fe.wpnInElbRot;
            g_gunPieceWpnInElbPos = fe.wpnInElbPos;
            for (int j = 0; j < fe.n; ++j) g_gunBone[fe.pieces[j].bone] = true;
            return true;
        }
    }
    return false;
}

static std::atomic<float> g_gunMorphLive{ 1.0f };

void PlaceGunPieces(float* a, int elbow, const Mat3& gunElbRot, const Vec3& gunElbPos, float k, bool emptyFallback = false)
{
    if (!a || elbow < 0) return;
    const float* eb = a + elbow * 8;
    Mat3 er = BoneRot(eb);
    Vec3 ep = V3(eb + 4);
    if (emptyFallback) {
        for (int j = 0; j < g_gunPieceN; ++j) {
            const int bone = g_gunPiece[j].bone;
            float* b = a + bone * 8;
            Mat3 foldRot = Mul(er, RefRot(bone));
            Vec3 foldPos = Add(ep, Mul(er, RefPos(bone)));
            SetBoneRot(b, foldRot);
            b[4] = foldPos.x; b[5] = foldPos.y; b[6] = foldPos.z;
            g_gunBone[bone] = false;
        }
        return;
    }
    for (int j = 0; j < g_gunPieceN; ++j) {
        const GunPiece& g = g_gunPiece[j];
        float* b = a + g.bone * 8;
        Mat3 gunRot = Mul(gunElbRot, g.rot);
        Vec3 gunPos = Add(gunElbPos, Scl(Mul(gunElbRot, g.pos), k));
        SetBoneRot(b, gunRot);
        b[4] = gunPos.x; b[5] = gunPos.y; b[6] = gunPos.z;
        b[7] *= k;
    }
}

static void CallSawbladeUpdateTransformSafe(uintptr_t utAddr, uintptr_t primComp)
{
    __try {
        typedef void(__thiscall* PFN_UpdateTransform)(void* primComp);
        ((PFN_UpdateTransform)utAddr)((void*)primComp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static uintptr_t GetUpdateTransformAddr()
{
    static int checked = 0;
    static uintptr_t addr = 0;
    if (!checked && g_exe) {
        checked = 1;
        uintptr_t ut = (uintptr_t)g_exe + 0x337770;
        const uint8_t kUtSig[6] = { 0x83, 0xEC, 0x1C, 0x56, 0x8B, 0xF1 };
        if (ut > (uintptr_t)g_exe && memcmp((const void*)ut, kUtSig, sizeof kUtSig) == 0) addr = ut;
    }
    return addr;
}

struct ManagedWeaponFxEntry {
    uintptr_t smc, psc, cls;
    uint32_t name04, idx18;
    float origLoc[3];
    int origRot[3];
    float gunLoc[3];
    int gunRot[3];
    float lastWrittenLoc[3];
    bool hasLastWritten;
    float origScale[3];
    bool hasScale;
    bool isMuzzle;
};
static ManagedWeaponFxEntry g_managedFx[128] = {};
static int g_managedFxN = 0;

static int s_fxAttOff = -2, s_fxAttCompOff = 0, s_fxAttBoneOff = 4;
static int s_fxAttLocOff = 0x08, s_fxAttRotOff = 0x14, s_fxAttScaleOff = 0x20, s_fxAttSz = 0x30;
static void EnsureFxAttOffsets()
{
    if (s_fxAttOff != -2) return;
    int ao = PropOffset("Engine.SkeletalMeshComponent.Attachments");
    s_fxAttOff = (ao > 0) ? ao : 0x2F8;
    int co = PropOffset("Engine.SkeletalMeshComponent.Attachment.Component");
    int bo = PropOffset("Engine.SkeletalMeshComponent.Attachment.BoneName");
    int lo = PropOffset("Engine.SkeletalMeshComponent.Attachment.RelativeLocation");
    int ro = PropOffset("Engine.SkeletalMeshComponent.Attachment.RelativeRotation");
    int so = PropOffset("Engine.SkeletalMeshComponent.Attachment.RelativeScale");
    uintptr_t st = FindObject("Engine.SkeletalMeshComponent.Attachment");
    int sz = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
    if (co >= 0) s_fxAttCompOff = co;
    if (bo >= 0) s_fxAttBoneOff = bo;
    if (lo >= 0) s_fxAttLocOff = lo;
    if (ro >= 0) s_fxAttRotOff = ro;
    if (so >= 0) s_fxAttScaleOff = so;
    if (sz >= 0x20 && sz <= 0x60) s_fxAttSz = sz;
    Log("body: weapon FX attachment offsets atts+%X sz=%X comp+%X bone+%X loc+%X rot+%X scale+%X",
        s_fxAttOff, s_fxAttSz, s_fxAttCompOff, s_fxAttBoneOff, s_fxAttLocOff, s_fxAttRotOff, s_fxAttScaleOff);
}

static void RestoreWeaponAttachedFX()
{
    EnsureFxAttOffsets();
    for (int k = 0; k < g_managedFxN; ++k) {
        const auto& c = g_managedFx[k];
        if (!c.smc || !IsLiveObject(c.smc) || !c.psc || !IsLiveObject(c.psc)) continue;
        if (ObjClass(c.psc) != c.cls || ReadU32(c.psc + 0x04) != c.name04 || ReadU32(c.psc + 0x18) != c.idx18) continue;
        uintptr_t attData = ReadU32(c.smc + s_fxAttOff);
        uint32_t attNum = ReadU32(c.smc + s_fxAttOff + 4);
        if (attData < 0x10000 || attNum == 0 || attNum > 64) continue;
        for (uint32_t i = 0; i < attNum; ++i) {
            uintptr_t entry = attData + i * (uint32_t)s_fxAttSz;
            if (ReadU32(entry + s_fxAttCompOff) == c.psc) {
                __try {
                    memcpy((void*)(entry + s_fxAttLocOff), c.origLoc, 12);
                    memcpy((void*)(entry + s_fxAttRotOff), c.origRot, 12);
                    if (c.hasScale && s_fxAttScaleOff >= 0)
                        memcpy((void*)(entry + s_fxAttScaleOff), c.origScale, 12);
                } __except (EXCEPTION_EXECUTE_HANDLER) {}
                break;
            }
        }
    }
    g_managedFxN = 0;
}

// Universal post-SizeLimbs weapon FX attachment sync:
// Updates SkeletalMeshComponent->Attachments RelativeLocation (+0x08), RelativeRotation (+0x14),
// and RelativeScale (+0x20) directly in the active arm's FINAL post-SizeLimbs elbow bone space so
// UE3's own UpdateChildComponents places ALL weapon FX (muzzle flashes, Sawblade/GearShredder charging
// discs, TracerDart idle/muzzle FX, plasma glows) strictly on the 3D VR gun barrel with ZERO lag and
// ZERO opposite-direction elbow swing!
static void SyncWeaponAttachedFX(uintptr_t comp, uintptr_t weapon, int gunSide, const float* a, int n,
                                 const Vec3& muzComp, const Mat3& muzRotComp)
{
    if (!weapon || !IsLiveObject(weapon) || g_isBruticus || !a || n <= 0) return;
    EnsureFxAttOffsets();
    static uintptr_t s_lastFxComp = 0, s_lastFxWep = 0;
    if (comp != s_lastFxComp || weapon != s_lastFxWep) {
        RestoreWeaponAttachedFX();
        s_lastFxComp = comp;
        s_lastFxWep = weapon;
    }
    const int side = (gunSide == 0) ? 0 : 1;
    const int elbowBone = g_arm[side].elbow;
    const int wpnBone = g_arm[side].weapon;
    const int handBone = g_arm[side].hand;
    if (elbowBone < 0 || elbowBone >= n || wpnBone < 0 || wpnBone >= n) return;

    static int s_init = 0, s_tmplOff = -1, s_absTOff = -1, s_absROff = -1, s_pscTransOff = -1;
    static int s_smcSkelOff = -1, s_skelSocksOff = -1, s_skNameOff = -1, s_skBoneOff = -1;
    static int s_skLocOff = -1, s_skRotOff = -1;
    static uint32_t s_absTMask = 0, s_absRMask = 0;
    static uintptr_t s_pscCls = 0;
    if (!s_init) {
        s_init = 1;
        s_pscCls  = FindObject("Engine.ParticleSystemComponent");
        s_tmplOff = PropOffset("Engine.ParticleSystemComponent.Template");
        s_pscTransOff = PropOffset("Engine.PrimitiveComponent.Translation");
        s_absTOff = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &s_absTMask);
        s_absROff = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &s_absRMask);
        s_smcSkelOff = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        s_skelSocksOff = PropOffset("Engine.SkeletalMesh.Sockets");
        s_skNameOff = PropOffset("Engine.SkeletalMeshSocket.SocketName");
        s_skBoneOff = PropOffset("Engine.SkeletalMeshSocket.BoneName");
        s_skLocOff = PropOffset("Engine.SkeletalMeshSocket.RelativeLocation");
        s_skRotOff = PropOffset("Engine.SkeletalMeshSocket.RelativeRotation");
    }
    if (!s_pscCls || s_tmplOff < 0) return;

    const char* elbowName = g_sk.name[elbowBone];
    const char* wpnName = g_sk.name[wpnBone];
    const char* handName = (handBone >= 0 && handBone < n) ? g_sk.name[handBone] : "";

    uintptr_t comps[18] = {};
    int nc = 0;
    if (comp && IsLiveObject(comp)) comps[nc++] = comp;
    int ngm = GunMeshComps(weapon, comps + nc, 16);
    if (ngm > 0) nc += ngm;
    uintptr_t wepMods[16] = {};
    const int wepModN = CollectWeaponModComps(weapon, wepMods, 16);

    for (int ci = 0; ci < nc; ++ci) {
        uintptr_t smc = comps[ci];
        if (!smc || !IsLiveObject(smc)) continue;
        uintptr_t attData = ReadU32(smc + s_fxAttOff);
        uint32_t attNum = ReadU32(smc + s_fxAttOff + 4);
        if (attData < 0x10000 || attNum == 0 || attNum > 64) continue;
        for (uint32_t i = 0; i < attNum; ++i) {
            uintptr_t entry = attData + i * (uint32_t)s_fxAttSz;
            uintptr_t psc = ReadU32(entry + s_fxAttCompOff);
            if (!psc || !IsLiveObject(psc)) continue;
            bool isWepMod = false;
            for (int wm = 0; wm < wepModN; ++wm) {
                if (wepMods[wm] == psc) { isWepMod = true; break; }
            }
            if (!isWepMod && !IsA(psc, s_pscCls)) continue;
            char bn[64] = "";
            if (!FNameStr(ReadU32(entry + s_fxAttBoneOff), bn, sizeof bn)) continue;
            int mb = -1;
            if (_stricmp(bn, elbowName) == 0) mb = elbowBone;
            else if (_stricmp(bn, wpnName) == 0) mb = wpnBone;
            else if (handName[0] && _stricmp(bn, handName) == 0) mb = handBone;
            else {
                for (int bi = 0; bi < g_sk.n && bi < n; ++bi) {
                    if (g_gunBone[bi] && !_stricmp(g_sk.name[bi], bn)) { mb = bi; break; }
                }
            }
            bool fromSocket = false, isMuzzleSock = false;
            Vec3 sockLoc = { 0.0f, 0.0f, 0.0f };
            Mat3 sockRot = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
            if (mb < 0 && s_smcSkelOff > 0 && s_skelSocksOff > 0 && s_skNameOff >= 0 && s_skBoneOff >= 0) {
                uintptr_t skel = ReadU32(smc + s_smcSkelOff);
                if (skel && IsLiveObject(skel)) {
                    uintptr_t sd = ReadU32(skel + s_skelSocksOff);
                    uint32_t sn = ReadU32(skel + s_skelSocksOff + 4);
                    for (uint32_t si = 0; sd >= 0x10000u && si < sn && si < 64; ++si) {
                        uintptr_t sk = ReadU32(sd + si * 4u);
                        char sNm[64] = "", sbNm[64] = "";
                        if (sk && IsLiveObject(sk) && FNameStr(ReadU32(sk + s_skNameOff), sNm, sizeof sNm) && !_stricmp(sNm, bn)) {
                            if (FNameStr(ReadU32(sk + s_skBoneOff), sbNm, sizeof sbNm)) {
                                if (_stricmp(sbNm, elbowName) == 0) mb = elbowBone;
                                else if (_stricmp(sbNm, wpnName) == 0) mb = wpnBone;
                                else if (handName[0] && _stricmp(sbNm, handName) == 0) mb = handBone;
                            }
                            fromSocket = true;
                            isMuzzleSock = ContainsCI(sNm, "Muzzle");
                            float sl[3] = {};
                            int sr[3] = {};
                            if (s_skLocOff >= 0 && ReadMem(sk + s_skLocOff, sl, sizeof sl)) sockLoc = { sl[0], sl[1], sl[2] };
                            if (s_skRotOff >= 0 && ReadMem(sk + s_skRotOff, sr, sizeof sr)) sockRot = RotatorToMat(sr[0], sr[1], sr[2]);
                            break;
                        }
                    }
                }
            }
            if (mb < 0 || mb >= n) continue;
            const float* bb = a + mb * 8;
            const Mat3 bRot = BoneRot(bb);
            const Vec3 bPos = V3(bb + 4);
            const float bScale = (bb[7] > 0.05f && bb[7] < 10.0f) ? bb[7] : 1.0f;
            const Mat3 effRot = fromSocket ? Mul(bRot, sockRot) : bRot;
            const Vec3 effPos = fromSocket ? Add(bPos, Scl(Mul(bRot, sockLoc), bScale)) : bPos;
            const Mat3 effRotT = Tr(effRot);

            char tn[96] = "WeaponMod";
            bool isSawCharge = false, isMuz = false, isGlow = false;
            if (isWepMod) {
                if (mb != elbowBone && mb != handBone) continue;
                isMuzzleSock = false;
                isGlow = true;
            } else {
                uintptr_t tmpl = ReadU32(psc + s_tmplOff);
                tn[0] = '\0';
                if (tmpl && IsLiveObject(tmpl)) ObjName(tmpl, tn, sizeof tn);
                if (!tn[0] ||
                    ContainsCI(tn, "Shell") || ContainsCI(tn, "Casing") || ContainsCI(tn, "Eject") ||
                    ContainsCI(tn, "Reload") || ContainsCI(tn, "Steam") || ContainsCI(tn, "Hit") ||
                    ContainsCI(tn, "Impact") || ContainsCI(tn, "Explosion") || ContainsCI(tn, "Trail") ||
                    ContainsCI(tn, "Grapple") || ContainsCI(tn, "Hook") || ContainsCI(tn, "Cable") ||
                    ContainsCI(tn, "Tether") || ContainsCI(tn, "Rope") || ContainsCI(tn, "Claw") ||
                    ContainsCI(tn, "Swing") || ContainsCI(tn, "Zip")) {
                    continue;
                }
                isSawCharge = ContainsCI(tn, "SawBlade") && !ContainsCI(tn, "MuzzleFlash");
                isMuz = !isSawCharge && (ContainsCI(tn, "Muzzle") || ContainsCI(tn, "Flash") ||
                             ContainsCI(tn, "RepairBeam") || ContainsCI(tn, "DeathBeam") ||
                             ContainsCI(tn, "Tracer") || ContainsCI(tn, "Laser") || ContainsCI(tn, "Beam"));
                isGlow = isSawCharge || (!isMuz && (ContainsCI(tn, "Idle") || ContainsCI(tn, "Charge") ||
                                         ContainsCI(tn, "Glow") || ContainsCI(tn, "Weapon_FX") ||
                                         ContainsCI(tn, "Gear") || ContainsCI(tn, "Shredder") ||
                                         ContainsCI(tn, "Blade") || ContainsCI(tn, "Disc") ||
                                         ContainsCI(tn, "Pulsar") || ContainsCI(tn, "Plasma") ||
                                         ContainsCI(tn, "Orb") || ContainsCI(tn, "Core") ||
                                         ContainsCI(tn, "Ring") || ContainsCI(tn, "Energy") ||
                                         ContainsCI(tn, "Deton") || ContainsCI(tn, "Slime") ||
                                         ContainsCI(tn, "Barrel") || ContainsCI(tn, "Chamber") ||
                                         ContainsCI(tn, "Arc") || ContainsCI(tn, "Bolt") ||
                                         ContainsCI(tn, "Active") || ContainsCI(tn, "Ready") ||
                                         ContainsCI(tn, "Loop") || ContainsCI(tn, "Ammo") ||
                                         ContainsCI(tn, "Cell") || ContainsCI(tn, "Shock") ||
                                         ContainsCI(tn, "Thermo") || ContainsCI(tn, "Rocket") ||
                                         ContainsCI(tn, "Bomb") || ContainsCI(tn, "Mine") ||
                                         ContainsCI(tn, "EMP") || isMuzzleSock || ci > 0));
                if (!isMuz && !isGlow) continue;
            }

            uintptr_t pCls = ObjClass(psc);
            uint32_t pN04 = ReadU32(psc + 0x04), pIdx18 = ReadU32(psc + 0x18);
            ManagedWeaponFxEntry* ce = nullptr;
            for (int k = 0; k < g_managedFxN; ++k) {
                auto& c = g_managedFx[k];
                if (c.smc == smc && c.psc == psc && c.cls == pCls && c.name04 == pN04 && c.idx18 == pIdx18) {
                    ce = &c;
                    break;
                }
            }
            if (!ce) {
                // Skip PSCs where UE3 natively locked world-space AbsoluteTranslation=1 (e.g. ChainBeam_MainBeam_FX)
                if (s_absTOff > 0 && s_absTMask && (ReadU32(psc + s_absTOff) & s_absTMask)) continue;
                float origLoc[3] = {};
                int origRot[3] = {};
                float origSc[3] = { 1.0f, 1.0f, 1.0f };
                if (!ReadMem(entry + s_fxAttLocOff, origLoc, sizeof origLoc) || !ReadMem(entry + s_fxAttRotOff, origRot, sizeof origRot)) continue;
                bool hasSc = (s_fxAttScaleOff >= 0) && ReadMem(entry + s_fxAttScaleOff, origSc, sizeof origSc) &&
                             isfinite(origSc[0]) && isfinite(origSc[1]) && isfinite(origSc[2]) &&
                             fabsf(origSc[0]) > 1e-4f && fabsf(origSc[1]) > 1e-4f && fabsf(origSc[2]) > 1e-4f;
                // Prune dead entries before allocating; NEVER overwrite a live entry (which would compound origLoc!)
                if (g_managedFxN >= 128) {
                    int wr = 0;
                    for (int k = 0; k < g_managedFxN; ++k) {
                        if (g_managedFx[k].psc && IsLiveObject(g_managedFx[k].psc) &&
                            g_managedFx[k].smc && IsLiveObject(g_managedFx[k].smc)) {
                            if (wr != k) g_managedFx[wr] = g_managedFx[k];
                            wr++;
                        }
                    }
                    g_managedFxN = wr;
                }
                if (g_managedFxN >= 128) continue;
                ce = &g_managedFx[g_managedFxN++];
                *ce = {};
                ce->smc = smc; ce->psc = psc; ce->cls = pCls; ce->name04 = pN04; ce->idx18 = pIdx18;
                memcpy(ce->origLoc, origLoc, sizeof origLoc);
                memcpy(ce->origRot, origRot, sizeof origRot);
                memcpy(ce->gunLoc, origLoc, sizeof origLoc);
                memcpy(ce->gunRot, origRot, sizeof origRot);
                memcpy(ce->origScale, origSc, sizeof origSc);
                ce->hasScale = hasSc;
                ce->isMuzzle = isMuz;
                bool fromPatchedSock = false;
                if (!isMuz && (mb == elbowBone || mb == handBone) && g_patchedSockWep == weapon && g_syncElbScale > 0.05f) {
                    Vec3 spawnCompP = Add(effPos, Scl(Mul(effRot, Vec3{ origLoc[0], origLoc[1], origLoc[2] }), bScale));
                    if (isSawCharge || isMuzzleSock || Len(Sub(spawnCompP, muzComp)) < 45.0f) {
                        Mat3 spawnCompR = Mul(effRot, RotatorToMat(origRot[0], origRot[1], origRot[2]));
                        Vec3 inGunP = Scl(Mul(Tr(g_syncElbRot), Sub(spawnCompP, g_syncElbPos)), 1.0f / g_syncElbScale);
                        Mat3 inGunR = Mul(Tr(g_syncElbRot), spawnCompR);
                        ce->gunLoc[0] = inGunP.x; ce->gunLoc[1] = inGunP.y; ce->gunLoc[2] = inGunP.z;
                        MatToRotator(inGunR, ce->gunRot[0], ce->gunRot[1], ce->gunRot[2]);
                        fromPatchedSock = true;
                    }
                }
                float pscTr[3] = {};
                if (s_pscTransOff > 0) ReadMem(psc + s_pscTransOff, pscTr, sizeof pscTr);
                Log("body: weapon FX attachment %08X (%s on %s, %s, origLoc=(%.1f,%.1f,%.1f), gunLoc=(%.1f,%.1f,%.1f), pscTr=(%.1f,%.1f,%.1f), patchedSock=%d) synced to VR barrel",
                    (unsigned)psc, tn, bn, isMuz ? "muzzle" : "weapon-part", origLoc[0], origLoc[1], origLoc[2],
                    ce->gunLoc[0], ce->gunLoc[1], ce->gunLoc[2], pscTr[0], pscTr[1], pscTr[2], fromPatchedSock ? 1 : 0);
            } else if (!ce->isMuzzle && !isWepMod && ce->hasLastWritten && (mb == elbowBone || mb == handBone) && g_syncElbScale > 0.05f) {
                float curLoc[3] = {};
                int curRot[3] = {};
                if (ReadMem(entry + s_fxAttLocOff, curLoc, sizeof curLoc) && ReadMem(entry + s_fxAttRotOff, curRot, sizeof curRot)) {
                    Vec3 diff = Sub(V3(curLoc), V3(ce->lastWrittenLoc));
                    if (Len(diff) > 1.0f) {
                        if (g_patchedSockWep == weapon) {
                            Vec3 spCompP = Add(effPos, Scl(Mul(effRot, V3(curLoc)), bScale));
                            Mat3 spCompR = Mul(effRot, RotatorToMat(curRot[0], curRot[1], curRot[2]));
                            Vec3 inGunP = Scl(Mul(Tr(g_syncElbRot), Sub(spCompP, g_syncElbPos)), 1.0f / g_syncElbScale);
                            // When a weapon socket is patched (e.g. Sawblade MuzzleFlashCenter/Left/Right), UE3 re-spawns or
                            // re-attaches new charge discs using the recent patched socket location; ignore small hand-velocity
                            // deltas (< 8 uu in gun space) so gunLoc never drifts or spams re-capture logs.
                            if (Len(Sub(inGunP, V3(ce->gunLoc))) >= 8.0f) {
                                Mat3 inGunR = Mul(Tr(g_syncElbRot), spCompR);
                                ce->gunLoc[0] = inGunP.x; ce->gunLoc[1] = inGunP.y; ce->gunLoc[2] = inGunP.z;
                                MatToRotator(inGunR, ce->gunRot[0], ce->gunRot[1], ce->gunRot[2]);
                                Log("body: weapon FX attachment %08X (%s) re-captured dynamic offset gunLoc=(%.1f,%.1f,%.1f)",
                                    (unsigned)psc, tn, ce->gunLoc[0], ce->gunLoc[1], ce->gunLoc[2]);
                            }
                        } else {
                            memcpy(ce->gunLoc, curLoc, sizeof curLoc);
                            memcpy(ce->gunRot, curRot, sizeof curRot);
                            Log("body: weapon FX attachment %08X (%s) re-captured dynamic offset gunLoc=(%.1f,%.1f,%.1f)",
                                (unsigned)psc, tn, ce->gunLoc[0], ce->gunLoc[1], ce->gunLoc[2]);
                        }
                    }
                }
            }

            // Clear AbsoluteTranslation/Rotation so UE3's own UpdateChildComponents drives this PSC cleanly from Attachments[]
            if (s_absTOff > 0 && s_absTMask) {
                bool okAT = false;
                uint32_t av = ReadU32(psc + s_absTOff, &okAT);
                if (okAT && (av & s_absTMask)) *(volatile uint32_t*)(psc + s_absTOff) = av & ~s_absTMask;
            }
            if (s_absROff > 0 && s_absRMask) {
                bool okAR = false;
                uint32_t av = ReadU32(psc + s_absROff, &okAR);
                if (okAR && (av & s_absRMask)) *(volatile uint32_t*)(psc + s_absROff) = av & ~s_absRMask;
            }

            Vec3 inCompP;
            Mat3 inCompR;
            if (ce->isMuzzle) {
                inCompP = Add(muzComp, Scl(muzRotComp.col(0), 4.0f));
                inCompR = muzRotComp;
            } else if (isMuzzleSock && Len(V3(ce->origLoc)) < 8.0f) {
                inCompP = muzComp;
                inCompR = muzRotComp;
            } else {
                // Only remap attachments parented to arm IK bones (elbow/hand); wpnBone/g_gunBone already sit at exact gun pose!
                if (mb != elbowBone && mb != handBone) continue;
                Mat3 origR = RotatorToMat(ce->gunRot[0], ce->gunRot[1], ce->gunRot[2]);
                Vec3 origP = { ce->gunLoc[0], ce->gunLoc[1], ce->gunLoc[2] };
                inCompR = Mul(g_syncElbRot, origR);
                inCompP = Add(g_syncElbPos, Scl(Mul(g_syncElbRot, origP), g_syncElbScale));
            }

            Vec3 relLoc = Scl(Mul(effRotT, Sub(inCompP, effPos)), 1.0f / bScale);
            Mat3 relRot = Mul(effRotT, inCompR);
            int rr[3] = {};
            MatToRotator(relRot, rr[0], rr[1], rr[2]);
            float rl[3] = { relLoc.x, relLoc.y, relLoc.z };
            __try {
                memcpy((void*)(entry + s_fxAttLocOff), rl, 12);
                memcpy((void*)(entry + s_fxAttRotOff), rr, 12);
                memcpy(ce->lastWrittenLoc, rl, 12);
                ce->hasLastWritten = true;
                if (ce->hasScale && s_fxAttScaleOff >= 0 && g_syncElbScale > 0.05f) {
                    const float scRatio = g_syncElbScale / bScale;
                    float rs[3] = { ce->origScale[0] * scRatio, ce->origScale[1] * scRatio, ce->origScale[2] * scRatio };
                    memcpy((void*)(entry + s_fxAttScaleOff), rs, 12);
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
}

// Align TnWeaponSawblade._SawBladeEffects (legacy no-op: superseded by universal SyncWeaponAttachedFX post-SizeLimbs)
static void AlignSawbladeChargeFX(uintptr_t, int, const Mat3&, const Vec3&, float, const CompFrame&) {}

static bool IsWeaponCustomSlotReloading(uintptr_t comp)
{
    if (!comp || !IsLiveObject(comp)) return false;
    static int s_formAnimOff = -2, s_playersOff = -2, s_pNodeNameOff = -2, s_pSlotOff = -2, s_playingOff = -2;
    static int s_childrenOff = -1, s_customIdxOff = -1, s_abcAnimOff = -1, s_abcSz = 0, s_seqNameOff = -1;
    static int s_seqPlayOff = -1, s_nodeWeightOff = -1;
    static uintptr_t s_seqCls = 0;
    static uint32_t s_playingMask = 0, s_seqPlayMask = 0;
    if (s_formAnimOff == -2) {
        s_formAnimOff = PropOffset("TransGame.TnRobotForm._Animator");
        s_playersOff = PropOffset("TransGame.TnRobotAnimator.Players");
        s_pNodeNameOff = PropOffset("TransGame.TnCustomAnimationPlayer.AnimNodeName");
        s_pSlotOff = PropOffset("TransGame.TnCustomAnimationPlayer.Slot");
        s_playingOff = PropOffset("Engine.AnimNodeSlot.bIsPlayingCustomAnim", &s_playingMask);
        s_childrenOff = PropOffset("Engine.AnimNodeBlendBase.Children");
        s_customIdxOff = PropOffset("Engine.AnimNodeSlot.CustomChildIdx");
        s_abcAnimOff = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
        uintptr_t abcStruct = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        s_abcSz = abcStruct ? (int)(ReadU32(abcStruct + 0x34) & 0xFFFF) : 0;
        s_seqNameOff = PropOffset("Engine.AnimNodeSequence.AnimSeqName");
        s_seqPlayOff = PropOffset("Engine.AnimNodeSequence.bPlaying", &s_seqPlayMask);
        s_nodeWeightOff = PropOffset("Engine.AnimNode.NodeTotalWeight");
        s_seqCls = FindObject("Engine.AnimNodeSequence");
    }
    if (g_wepSlotComp != comp) {
        g_wepSlotComp = comp;
        g_wepSlotObj = 0;
        uintptr_t form = ObjOuter(comp);
        uintptr_t anim = (form && s_formAnimOff > 0) ? ReadU32(form + s_formAnimOff) : 0;
        if (anim && IsLiveObject(anim) && s_playersOff > 0 && s_pNodeNameOff >= 0 && s_pSlotOff >= 0) {
            uintptr_t pData = ReadU32(anim + s_playersOff);
            uint32_t pNum = ReadU32(anim + s_playersOff + 4);
            for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 16; ++pi) {
                uintptr_t pl = ReadU32(pData + pi * 4);
                if (!pl || !IsLiveObject(pl)) continue;
                char nn[64] = "";
                FNameStr(ReadU32(pl + s_pNodeNameOff), nn, sizeof nn);
                if (!_stricmp(nn, "WeaponCustom")) {
                    uintptr_t sl = ReadU32(pl + s_pSlotOff);
                    if (sl && IsLiveObject(sl)) { g_wepSlotObj = sl; break; }
                }
            }
        }
    }
    if (!g_wepSlotObj || !IsLiveObject(g_wepSlotObj) || s_playingOff <= 0 || !s_playingMask) return false;
    if ((ReadU32(g_wepSlotObj + s_playingOff) & s_playingMask) == 0) return false;
    // Note: bIsPlayingCustomAnim stays 1 continuously while holding a weapon (even when idle/walking);
    // inspect the active custom child AnimNodeSequence.AnimSeqName so walk cycles keep 0.00 deg lock!
    if (s_childrenOff > 0 && s_abcAnimOff >= 0 && s_abcSz >= 12 && s_abcSz <= 64 && s_seqNameOff > 0 && s_seqCls) {
        uintptr_t cData = ReadU32(g_wepSlotObj + s_childrenOff);
        uint32_t cNum = ReadU32(g_wepSlotObj + s_childrenOff + 4);
        int idx = (s_customIdxOff > 0) ? (int)ReadU32(g_wepSlotObj + s_customIdxOff) : 1;
        if (idx < 0 || (uint32_t)idx >= cNum) idx = (cNum > 1) ? 1 : 0;
        if (cData >= 0x10000 && (uint32_t)idx < cNum && cNum <= 16) {
            uintptr_t ch = ReadU32(cData + idx * s_abcSz + s_abcAnimOff);
            if (ch && IsLiveObject(ch) && IsA(ch, s_seqCls)) {
                if (s_seqPlayOff > 0 && s_seqPlayMask && (ReadU32(ch + s_seqPlayOff) & s_seqPlayMask) == 0) return false;
                if (s_nodeWeightOff > 0) {
                    uint32_t wu = ReadU32(ch + s_nodeWeightOff);
                    float w = 0.0f;
                    memcpy(&w, &wu, 4);
                    if (!isfinite(w) || w < 0.05f) return false;
                }
                char seqNm[64] = "";
                if (FNameStr(ReadU32(ch + s_seqNameOff), seqNm, sizeof seqNm) && seqNm[0]) {
                    return ContainsCI(seqNm, "reload") || ContainsCI(seqNm, "vent") ||
                           ContainsCI(seqNm, "cool") || ContainsCI(seqNm, "jam") ||
                           ContainsCI(seqNm, "chamber") || ContainsCI(seqNm, "charge") ||
                           ContainsCI(seqNm, "fire") || ContainsCI(seqNm, "shoot") ||
                           ContainsCI(seqNm, "deton") || ContainsCI(seqNm, "open") ||
                           ContainsCI(seqNm, "close") || ContainsCI(seqNm, "fold") ||
                           ContainsCI(seqNm, "deploy") || ContainsCI(seqNm, "equip") ||
                           ContainsCI(seqNm, "recoil") || ContainsCI(seqNm, "alt") ||
                           ContainsCI(seqNm, "trigger") || ContainsCI(seqNm, "pump") ||
                           ContainsCI(seqNm, "spin") || ContainsCI(seqNm, "prime") ||
                           ContainsCI(seqNm, "transform") || ContainsCI(seqNm, "morph");
                }
            }
        }
    }
    return false;
}

// Detects active X-button native interactions (e.g. door open/button press, Grimlock TnInteractDoorRipOpen) that use
// dedicated full-body / arm animations outside levers, grapple, stores, detpacks, fuseboxes & turrets.
static bool PawnInNativeNonLeverInteract(uintptr_t pawn)
{
    if (!pawn || LeverInteractionActive() || CameraGrappleActive() || WeaponsMountedTurret(pawn)) return false;
    static int oIntState = -2, oUseable = -1, oUsers = -1;
    if (oIntState == -2) {
        oIntState = PropOffset("TransGame.TnPawn.CurrentInteractState");
        oUseable  = PropOffset("TransGame.TnPawn._UseableInteract");
        oUsers    = PropOffset("TransGame.TnInteractBase.Users");
    }
    static uintptr_t s_actU = 0, s_actCls = 0;
    static uint32_t s_actN0 = 0, s_actN1 = 0;
    static bool s_wasActive = false;
    static char s_lastCls[96] = "";
    uintptr_t u = (oUseable > 0) ? ReadU32(pawn + oUseable) : 0;
    const uint8_t intState = (oIntState > 0) ? *(uint8_t*)(pawn + oIntState) : 0;
    bool active = false;
    char hitCls[96] = "";
    if (intState == 0) {
        s_actU = s_actCls = 0;
        s_actN0 = s_actN1 = 0;
    } else {
        uintptr_t cand = u;
        if ((!cand || !IsLiveObject(cand)) && s_actU && SameLiveObject(s_actU, s_actCls, s_actN0, s_actN1))
            cand = s_actU;
        if (cand && IsLiveObject(cand)) {
            uintptr_t uc = ObjClass(cand);
            char cn[96] = "";
            if (uc && ObjName(uc, cn, sizeof cn)) {
                if (!strstr(cn, "InteractLever") && !strstr(cn, "InteractStore") &&
                    !strstr(cn, "InteractDetpack") && !strstr(cn, "InteractFuseBox") &&
                    !strstr(cn, "Turret")) {
                    const int usersOff = (oUsers > 0) ? oUsers : 0x308;
                    bool pawnInUsers = false;
                    uintptr_t uData = ReadU32(cand + usersOff);
                    uint32_t uNum = ReadU32(cand + usersOff + 4);
                    if (uData >= 0x10000 && uNum > 0 && uNum <= 8) {
                        for (uint32_t i = 0; i < uNum; ++i) {
                            if (ReadU32(uData + i * 4) == pawn) { pawnInUsers = true; break; }
                        }
                    }
                    if (pawnInUsers) {
                        active = true;
                        strcpy_s(hitCls, cn);
                        s_actU = cand;
                        s_actCls = uc;
                        s_actN0 = ReadU32(cand + 0x04);
                        s_actN1 = ReadU32(cand + 0x18);
                    }
                }
            }
        }
    }
    if (active != s_wasActive || (active && strcmp(hitCls, s_lastCls) != 0)) {
        s_wasActive = active;
        if (active) {
            strcpy_s(s_lastCls, hitCls);
            Log("body: native non-lever interact ON (%s, state=%u) -> yielding VR arms", hitCls, (unsigned)intState);
        } else {
            Log("body: native non-lever interact OFF (%s, state=%u) -> resuming VR arms", s_lastCls, (unsigned)intState);
            s_lastCls[0] = '\0';
        }
    }
    return active;
}

// Detects native Grimlock/robot execution custom animations (Grapple_Execution, Grapple_Execution_Robo,
// Grapple_Execution_RoboHeavy, Assassinate, Finisher) playing on ANY TnRobotAnimator.Players AnimNodeSlot,
// so VR arms yield cleanly on frame 0 and the native execution plays with animated robot arms.
static bool g_execStrictCached = false;
static bool ExecutionAnimActiveImpl(uintptr_t pawn)
{
    static long s_execFrame = -1;
    static uintptr_t s_execPawn = 0;
    static bool s_execCached = false;
    if (s_execFrame == g_bodyGameFrame && s_execPawn == pawn) return s_execCached;
    s_execFrame = g_bodyGameFrame;
    s_execPawn = pawn;
    s_execCached = false;
    g_execStrictCached = false;
    if (PawnInNativeNonLeverInteract(pawn)) {
        s_execCached = true;
        return true;
    }
    uintptr_t comp = g_robotComp;
    if (!pawn || !comp || !IsLiveObject(comp)) return false;
    static int s_formAnimOff = -2, s_playersOff = -2, s_pSlotOff = -2, s_playingOff = -2;
    static int s_childrenOff = -1, s_customIdxOff = -1, s_abcAnimOff = -1, s_abcSz = 0, s_seqNameOff = -1;
    static int s_seqPlayOff = -1, s_nodeWeightOff = -1;
    static uintptr_t s_seqCls = 0;
    static uint32_t s_playingMask = 0, s_seqPlayMask = 0;
    if (s_formAnimOff == -2) {
        s_formAnimOff = PropOffset("TransGame.TnRobotForm._Animator");
        s_playersOff = PropOffset("TransGame.TnRobotAnimator.Players");
        s_pSlotOff = PropOffset("TransGame.TnCustomAnimationPlayer.Slot");
        s_playingOff = PropOffset("Engine.AnimNodeSlot.bIsPlayingCustomAnim", &s_playingMask);
        s_childrenOff = PropOffset("Engine.AnimNodeBlendBase.Children");
        s_customIdxOff = PropOffset("Engine.AnimNodeSlot.CustomChildIdx");
        s_abcAnimOff = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
        uintptr_t abcStruct = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        s_abcSz = abcStruct ? (int)(ReadU32(abcStruct + 0x34) & 0xFFFF) : 0;
        s_seqNameOff = PropOffset("Engine.AnimNodeSequence.AnimSeqName");
        s_seqPlayOff = PropOffset("Engine.AnimNodeSequence.bPlaying", &s_seqPlayMask);
        s_nodeWeightOff = PropOffset("Engine.AnimNode.NodeTotalWeight");
        s_seqCls = FindObject("Engine.AnimNodeSequence");
    }
    static uintptr_t s_cachedComp = 0;
    static uintptr_t s_slots[12] = {};
    static int s_slotN = 0;
    if (s_cachedComp != comp) {
        s_cachedComp = comp;
        s_slotN = 0;
        uintptr_t form = ObjOuter(comp);
        uintptr_t anim = (form && s_formAnimOff > 0) ? ReadU32(form + s_formAnimOff) : 0;
        if (anim && IsLiveObject(anim) && s_playersOff > 0 && s_pSlotOff >= 0) {
            uintptr_t pData = ReadU32(anim + s_playersOff);
            uint32_t pNum = ReadU32(anim + s_playersOff + 4);
            for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 16 && s_slotN < 12; ++pi) {
                uintptr_t pl = ReadU32(pData + pi * 4);
                if (!pl || !IsLiveObject(pl)) continue;
                uintptr_t sl = ReadU32(pl + s_pSlotOff);
                if (!sl || !IsLiveObject(sl)) continue;
                bool dup = false;
                for (int k = 0; k < s_slotN; ++k) if (s_slots[k] == sl) { dup = true; break; }
                if (!dup) s_slots[s_slotN++] = sl;
            }
        }
    }
    bool active = false;
    char hitSeq[64] = "";
    if (s_slotN > 0 && s_playingOff > 0 && s_playingMask && s_childrenOff > 0 &&
        s_abcAnimOff >= 0 && s_abcSz >= 12 && s_abcSz <= 64 && s_seqNameOff > 0 && s_seqCls) {
        for (int si = 0; si < s_slotN && !active; ++si) {
            uintptr_t sl = s_slots[si];
            if (!sl || !IsLiveObject(sl)) continue;
            if ((ReadU32(sl + s_playingOff) & s_playingMask) == 0) continue;
            uintptr_t cData = ReadU32(sl + s_childrenOff);
            uint32_t cNum = ReadU32(sl + s_childrenOff + 4);
            if (cData < 0x10000 || cNum == 0 || cNum > 16) continue;
            int idx = (s_customIdxOff > 0) ? (int)ReadU32(sl + s_customIdxOff) : 1;
            if (idx < 0 || (uint32_t)idx >= cNum) idx = (cNum > 1) ? 1 : 0;
            // Check ONLY the active CustomChildIdx (never scan stale inactive slot children!) and verify it is actually playing.
            const uint32_t ci = (uint32_t)idx;
            {
                {
                    uintptr_t ch = ReadU32(cData + ci * s_abcSz + s_abcAnimOff);
                    if (!ch || !IsLiveObject(ch) || !IsA(ch, s_seqCls)) continue;
                    bool seqActive = true;
                    if (s_seqPlayOff > 0 && s_seqPlayMask)
                        seqActive = (ReadU32(ch + s_seqPlayOff) & s_seqPlayMask) != 0;
                    if (seqActive && s_nodeWeightOff > 0) {
                        uint32_t wb = ReadU32(ch + s_nodeWeightOff);
                        float wf = 1.0f;
                        memcpy(&wf, &wb, 4);
                        if (isfinite(wf) && wf < 0.05f) seqActive = false;
                    }
                    if (!seqActive) continue;
                    char seqNm[64] = "";
                    if (!FNameStr(ReadU32(ch + s_seqNameOff), seqNm, sizeof seqNm) || !seqNm[0]) continue;
                    bool match = ContainsCI(seqNm, "Execution") || ContainsCI(seqNm, "Assassinate") ||
                                 ContainsCI(seqNm, "Finisher") || ContainsCI(seqNm, "Grapple_Exec");
                    if (match) g_execStrictCached = true;
                    static int s_execIntStateOff = -2;
                    if (s_execIntStateOff == -2) s_execIntStateOff = PropOffset("TransGame.TnPawn.CurrentInteractState");
                    const uint8_t execIntState = (s_execIntStateOff > 0) ? *(uint8_t*)(pawn + s_execIntStateOff) : 0;
                    const bool allowInteractSlot =
                        (CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive()) ||
                        (execIntState != 0 && !LeverInteractionActive() && !CameraGrappleActive() &&
                         !WeaponsMountedTurret(pawn) && !FuseNearby() && !PlantBusy());
                    if (!match && !LeverInteractionActive() && allowInteractSlot && _stricmp(seqNm, "None") != 0) {
                        const bool isDoorKeyword = ContainsCI(seqNm, "Door") || ContainsCI(seqNm, "Gate") ||
                                                   ContainsCI(seqNm, "Pry") || ContainsCI(seqNm, "Rip") ||
                                                   ContainsCI(seqNm, "Breach") || ContainsCI(seqNm, "Mash") ||
                                                   ContainsCI(seqNm, "Struggle") || ContainsCI(seqNm, "ForceOpen") ||
                                                   ContainsCI(seqNm, "Open_") || ContainsCI(seqNm, "_Open") ||
                                                   ContainsCI(seqNm, "Button") || ContainsCI(seqNm, "Panel") ||
                                                   ContainsCI(seqNm, "Press") || ContainsCI(seqNm, "Activate") ||
                                                   ContainsCI(seqNm, "Terminal") || ContainsCI(seqNm, "Keypad");
                        const bool isExcluded = !isDoorKeyword && (
                                                ContainsCI(seqNm, "Idle") || ContainsCI(seqNm, "Walk") ||
                                                ContainsCI(seqNm, "Jog") || ContainsCI(seqNm, "Run") ||
                                                ContainsCI(seqNm, "Equip") || ContainsCI(seqNm, "Unequip") ||
                                                ContainsCI(seqNm, "Reload") || ContainsCI(seqNm, "Fire") ||
                                                ContainsCI(seqNm, "Shoot") || ContainsCI(seqNm, "HitReaction") ||
                                                ContainsCI(seqNm, "Flinch") || ContainsCI(seqNm, "Shield") ||
                                                ContainsCI(seqNm, "Block") || ContainsCI(seqNm, "Melee") ||
                                                ContainsCI(seqNm, "Attack") || ContainsCI(seqNm, "Swing") ||
                                                ContainsCI(seqNm, "Combo") || ContainsCI(seqNm, "Jump") ||
                                                ContainsCI(seqNm, "Land") || ContainsCI(seqNm, "Fall") ||
                                                ContainsCI(seqNm, "Transform") || ContainsCI(seqNm, "Dash") ||
                                                ContainsCI(seqNm, "Stomp") || ContainsCI(seqNm, "Slam"));
                        if (!isExcluded) {
                            char slNm[64] = "";
                            ObjName(sl, slNm, sizeof slNm);
                            const bool isFullBodySlot = ContainsCI(slNm, "FullBody");
                            if (isFullBodySlot || isDoorKeyword ||
                                ContainsCI(seqNm, "Interact") ||
                                ContainsCI(seqNm, "Push_") || ContainsCI(seqNm, "_Push") ||
                                ContainsCI(seqNm, "Pull_") || ContainsCI(seqNm, "_Pull") ||
                                ContainsCI(seqNm, "Lift") || ContainsCI(seqNm, "Console") ||
                                ContainsCI(seqNm, "Switch") || ContainsCI(seqNm, "Hack") ||
                                ContainsCI(seqNm, "Tear")) {
                                match = true;
                            }
                        }
                        if (g_isGrimlock) {
                            static char s_seenGrimSeqs[12][64] = {};
                            static int s_seenGrimN = 0;
                            bool alreadySeen = false;
                            for (int gi = 0; gi < s_seenGrimN; ++gi) {
                                if (!_stricmp(s_seenGrimSeqs[gi], seqNm)) { alreadySeen = true; break; }
                            }
                            if (!alreadySeen) {
                                if (s_seenGrimN < 12) strcpy_s(s_seenGrimSeqs[s_seenGrimN++], seqNm);
                                Log("body: Grimlock custom slot anim playing: %s (match=%d)", seqNm, match ? 1 : 0);
                            }
                        }
                    }
                    if (!match && g_isBruticus && _stricmp(seqNm, "None") != 0) {
                        static char s_seenBrutSeqs[12][64] = {};
                        static int s_seenBrutN = 0;
                        bool alreadySeen = false;
                        for (int bi = 0; bi < s_seenBrutN; ++bi) {
                            if (!_stricmp(s_seenBrutSeqs[bi], seqNm)) { alreadySeen = true; break; }
                        }
                        if (!alreadySeen) {
                            if (s_seenBrutN < 12) strcpy_s(s_seenBrutSeqs[s_seenBrutN++], seqNm);
                            Log("body: Bruticus custom slot anim playing: %s", seqNm);
                        }
                        if (ContainsCI(seqNm, "SPW") || ContainsCI(seqNm, "Shockwave") ||
                            ContainsCI(seqNm, "GroundSlam") || ContainsCI(seqNm, "GroundPound")) {
                            match = true;
                        } else if (ContainsCI(seqNm, "Ability") && !ContainsCI(seqNm, "Idle") &&
                                   !ContainsCI(seqNm, "Walk") && !ContainsCI(seqNm, "Jog") &&
                                   !ContainsCI(seqNm, "HitReaction") && !ContainsCI(seqNm, "Shield")) {
                            match = true;
                        }
                    }
                    if (match) {
                        active = true;
                        strcpy_s(hitSeq, seqNm);
                    }
                }
            }
        }
    }
    static bool s_wasExec = false;
    if (active != s_wasExec) {
        s_wasExec = active;
        if (active) Log("body: native execution animation active (%s) -> yielding VR arms", hitSeq);
        else Log("body: native execution animation finished -> resuming VR arms");
    }
    s_execCached = active;
    return active;
}
// The wheel's / wristwatch's empty hand: shows the arm's unarmed forearm+hand mesh (ArmLo) while syncing its
// LocalToWorld to the robot's main skeletal component and setting bNeedsReattach when toggled.
// Never zeroes PrimitiveComponent.Scale permanently (which caused left/right arms to vanish in scenes & cutscenes)
// and heals any visible arm attachment whose Scale dropped near 0.
static bool s_showFreeArmReset = false;
static void ShowFreeArm(uintptr_t aam, uintptr_t robotComp, int side, bool show, bool gunStill, float armScale = 1.0f)
{
    static int rightOff = -2, leftOff, meshesOff, hidOff, scaleOff, l2wOff, reattachOff;
    static uint32_t hidMask, reattachMask;
    if (rightOff == -2) {
        rightOff = PropOffset("TransGame.TnArmAttachmentManager._RightArmAttachments");
        leftOff = PropOffset("TransGame.TnArmAttachmentManager._LeftArmAttachments");
        meshesOff = PropOffset("TransGame.TnArmAttachmentManager.TnArmAttachmentContainer.Meshes");
        hidOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &hidMask);
        scaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
        l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        reattachOff = PropOffset("Engine.ActorComponent.bNeedsReattach", &reattachMask);
        Log("body: TnArmAttachmentManager._RightArmAttachments +%X, _LeftArmAttachments +%X, .Meshes +%X; "
            "PrimitiveComponent.HiddenGame +%X/%X, Scale +%X, bNeedsReattach +%X/%X",
            rightOff, leftOff, meshesOff, hidOff, hidMask, scaleOff, reattachOff, reattachMask);
    }
    struct ShownComp { uintptr_t comp; float origScale; };
    static ShownComp shown[8];
    static int shownN;
    static DWORD s_healTick = 0;
    static uintptr_t s_healAam = 0;
    if (s_showFreeArmReset) {
        s_showFreeArmReset = false;
        shownN = 0;
        s_healTick = 0;
        s_healAam = 0;
    }
    auto syncL2W = [&](uintptr_t c) {
        if (robotComp && IsLiveObject(robotComp) && c && IsLiveObject(c) && l2wOff > 0 && c != robotComp) {
            float m[16] = {};
            if (ReadMem(robotComp + l2wOff, m, sizeof m)) WriteMemSafe(c + l2wOff, m, sizeof m);
        }
    };
    // Always heal both left and right visible arm attachments so neither arm can ever stay invisible at Scale=0
    // after a weapon swap, holstered scene, or cutscene transition (throttled when idle).
    const DWORD healNow = GetTickCount();
    const bool needHeal = show || shownN > 0 || aam != s_healAam || (healNow - s_healTick >= 350u);
    if (needHeal && aam && IsLiveObject(aam) && meshesOff >= 0 && hidOff > 0 && hidMask && scaleOff > 0) {
        s_healTick = healNow;
        s_healAam = aam;
        int sides[2] = { leftOff, rightOff };
        for (int sOff : sides) {
            if (sOff <= 0) continue;
            uint32_t arr = ReadU32(aam + sOff + meshesOff), num = ReadU32(aam + sOff + meshesOff + 4);
            for (uint32_t i = 0; arr >= 0x10000u && i < num && i < 8; i++) {
                uintptr_t c = ReadU32(arr + i * 4);
                if (!c || !IsLiveObject(c)) continue;
                syncL2W(c);
                bool okH = false;
                uint32_t hv = ReadU32(c + hidOff, &okH);
                if (okH && (hv & hidMask) == 0) {
                    float curS = 1.0f;
                    if (ReadMem(c + scaleOff, &curS, 4) && (!isfinite(curS) || curS < 0.05f)) {
                        float one = 1.0f;
                        WriteMemSafe(c + scaleOff, &one, 4);
                        SafeMarkNeedsReattach(c, reattachOff, reattachMask);
                    }
                }
            }
        }
    }
    int off = side ? rightOff : leftOff;
    if (!show) {
        if (shownN) {
            for (int i = 0; i < shownN; i++) {
                uintptr_t c = shown[i].comp;
                if (!c || !IsLiveObject(c)) continue;
                syncL2W(c);
                if (scaleOff > 0) WriteMemSafe(c + scaleOff, &shown[i].origScale, 4);
                if (gunStill) {
                    bool okH = false;
                    uint32_t hv = ReadU32(c + hidOff, &okH);
                    if (okH) *(volatile uint32_t*)(c + hidOff) = hv | hidMask;
                }
                SafeMarkNeedsReattach(c, reattachOff, reattachMask);
            }
            Log("body: the empty hand over: the arm's %d meshes %s", shownN,
                gunStill ? "hidden again (the gun in that hand)" : "left to the game (the gun put away)");
            shownN = 0;
        }
        return;
    }
    if (!aam || !IsLiveObject(aam) || off <= 0 || meshesOff < 0 || hidOff <= 0 || !hidMask) return;
    uint32_t arr = ReadU32(aam + off + meshesOff), num = ReadU32(aam + off + meshesOff + 4);
    bool first = !shownN;
    ShownComp prev[8];
    int prevN = shownN;
    memcpy(prev, shown, sizeof prev);
    shownN = 0;
    char names[256];
    int len = 0;
    names[0] = 0;
    for (uint32_t i = 0; arr >= 0x10000u && i < num && i < 8; i++) {
        uintptr_t c = ReadU32(arr + i * 4);
        if (!c || !IsLiveObject(c)) continue;
        char cn[64] = "?", mn[96] = "";
        ObjName(ObjClass(c), cn, sizeof cn);
        uintptr_t mesh = !strcmp(cn, "SkeletalMeshComponent") && g_off.skelMesh > 0 ? ReadU32(c + g_off.skelMesh) : 0;
        if (mesh && IsLiveObject(mesh)) ObjName(mesh, mn, sizeof mn); else mn[0] = 0;
        // Show ALL unarmed arm meshes (both ArmUp forearm sleeve and ArmLo wrist/hand) so Empty Hand NEVER loses
        // the upper/mid forearm! (Shoulder pads are hidden cleanly per-bone by SizeLimbs when ShowBody < 2.)
        float origScale = 1.0f;
        for (int p = 0; p < prevN; ++p) if (prev[p].comp == c) { origScale = prev[p].origScale; break; }
        if (first && scaleOff > 0) {
            float curS = 1.0f;
            if (ReadMem(c + scaleOff, &curS, 4) && isfinite(curS) && curS > 0.05f && curS < 10.0f) origScale = curS;
        }
        syncL2W(c);
        bool okH = false;
        uint32_t hv = ReadU32(c + hidOff, &okH);
        if (okH) *(volatile uint32_t*)(c + hidOff) = hv & ~hidMask;
        if (scaleOff > 0) {
            float sc = origScale * fmaxf(armScale, 0.05f);
            WriteMemSafe(c + scaleOff, &sc, 4);
        }
        if (first) SafeMarkNeedsReattach(c, reattachOff, reattachMask);
        shown[shownN++] = { c, origScale };
        if (first && len < (int)sizeof names - 64)
            len += _snprintf_s(names + len, sizeof names - len, _TRUNCATE, " %s", mesh ? mn : cn);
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

static void SetEmptyHandWeaponHidden(uintptr_t weapon, bool hide, uintptr_t robotComp = 0, int gunSide = 1)
{
    static int s_wHidOff = -2, s_wReattOff = -2, s_wCompsOff = -2, s_wAttOff = -2, s_wTmplOff = -2;
    static uint32_t s_wHidMask = 0, s_wReattMask = 0;
    static uintptr_t s_primCls = 0, s_pscCls = 0, s_hmPscCls = 0;
    static uintptr_t s_hidWepComps[48];
    static int s_hidWepN = 0;
    if (s_wHidOff == -2) {
        s_wHidOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &s_wHidMask);
        s_wReattOff = PropOffset("Engine.ActorComponent.bNeedsReattach", &s_wReattMask);
        s_wCompsOff = PropOffset("Engine.Actor.Components");
        s_wAttOff = PropOffset("Engine.SkeletalMeshComponent.Attachments");
        s_wTmplOff = PropOffset("Engine.ParticleSystemComponent.Template");
        s_primCls = FindObject("Engine.PrimitiveComponent");
        s_pscCls = FindObject("Engine.ParticleSystemComponent");
        s_hmPscCls = FindObject("HM_Engine.HmParticleSystemComponent");
    }
    if (s_wHidOff <= 0 || !s_wHidMask) return;
    static int s_wScaleOff = -2, s_wPscActOff = -2, s_wEffMgrOff = -2, s_wPfxArrOff = -2, s_wPfxFxOff = -2, s_wPfxSz = 0;
    static uint32_t s_wPscActMask = 0;
    static uintptr_t s_skelCompCls = 0;
    if (s_wScaleOff == -2) {
        s_wScaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
        s_wPscActOff = PropOffset("Engine.ParticleSystemComponent.bIsActive", &s_wPscActMask);
        s_wEffMgrOff = PropOffset("TransGame.TnWeapon._EffectManager");
        s_wPfxArrOff = PropOffset("HM_Engine.HmParticleEffectManagerComponent.ParticleFXs");
        s_wPfxFxOff = PropOffset("HM_Engine.HmParticleEffectManagerComponent.AttachableParticleFX.FX");
        uintptr_t st = FindObject("HM_Engine.HmParticleEffectManagerComponent.AttachableParticleFX");
        s_wPfxSz = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
        s_skelCompCls = FindObject("Engine.SkeletalMeshComponent");
    }
    struct HidWepEntry { uintptr_t comp; uintptr_t cls; uint32_t name04; uint32_t idx18; uint32_t origScale; bool scaledByUs; bool actByUs; };
    static HidWepEntry s_hidEnts[96];
    static int s_hidEntN = 0;
    auto restoreEntry = [&](const HidWepEntry& e) {
        if (!SameLiveObject(e.comp, e.cls, e.name04, e.idx18)) return;
        bool okH = false;
        uint32_t hv = ReadU32(e.comp + s_wHidOff, &okH);
        if (okH && (hv & s_wHidMask)) {
            *(volatile uint32_t*)(e.comp + s_wHidOff) = hv & ~s_wHidMask;
            SafeMarkNeedsReattach(e.comp, s_wReattOff, s_wReattMask);
        }
        if (e.scaledByUs && s_wScaleOff > 0) {
            WriteMemSafe(e.comp + s_wScaleOff, &e.origScale, 4);
            SafeMarkNeedsUpdateTransform(e.comp);
        }
        if (e.actByUs && s_wPscActOff > 0 && s_wPscActMask) {
            bool okA = false;
            uint32_t av = ReadU32(e.comp + s_wPscActOff, &okA);
            if (okA) *(volatile uint32_t*)(e.comp + s_wPscActOff) = av | s_wPscActMask;
        }
    };
    if (!hide || !weapon || !IsLiveObject(weapon)) {
        for (int ci = 0; ci < s_hidEntN; ++ci) restoreEntry(s_hidEnts[ci]);
        s_hidEntN = 0;
        s_hidWepN = 0;
        return;
    }
    uintptr_t wc[96];
    int nwc = 0;
    auto isGrapplePsc = [&](uintptr_t v) -> bool {
        if (s_wTmplOff <= 0 || !s_pscCls || !IsA(v, s_pscCls)) return false;
        uintptr_t tmpl = ReadU32(v + s_wTmplOff);
        if (!tmpl || !IsObject(tmpl)) return false;
        char tn[128] = "";
        ObjName(tmpl, tn, sizeof tn);
        for (char* p = tn; *p; ++p) *p = (char)tolower((unsigned char)*p);
        return strstr(tn, "grapple") || strstr(tn, "hook") || strstr(tn, "cable") ||
               strstr(tn, "tether") || strstr(tn, "rope") || strstr(tn, "swing") ||
               strstr(tn, "claw") || strstr(tn, "zip") || strstr(tn, "line");
    };
    auto addComp = [&](uintptr_t c) {
        if (!c || !IsObject(c) || nwc >= 96) return;
        if (s_primCls && !IsA(c, s_primCls)) return;
        if (isGrapplePsc(c)) return;
        for (int k = 0; k < nwc; ++k) if (wc[k] == c) return;
        wc[nwc++] = c;
    };
    auto addSkelAttachments = [&](uintptr_t skc) {
        if (!skc || !IsObject(skc) || s_wAttOff <= 0 || (s_skelCompCls && !IsA(skc, s_skelCompCls))) return;
        uintptr_t ad = ReadU32(skc + s_wAttOff);
        uint32_t an = ReadU32(skc + s_wAttOff + 4);
        if (ad < 0x10000 || an == 0 || an > 64) return;
        for (uint32_t j = 0; j < an; ++j) {
            uintptr_t ac = ReadU32(ad + j * 0x30);
            if (ac && IsObject(ac)) addComp(ac);
        }
    };
    // 1) HmWeapon._WeaponMeshes, WeaponModificationMeshAttachments, and their child Attachments (ChainBeam rear dots/mods!)
    uintptr_t gm[16];
    int ngm = GunMeshComps(weapon, gm, 16);
    for (int i = 0; i < ngm; ++i) { addComp(gm[i]); addSkelAttachments(gm[i]); }
    uintptr_t mm[16];
    int nmm = CollectWeaponModComps(weapon, mm, 16);
    for (int i = 0; i < nmm; ++i) { addComp(mm[i]); addSkelAttachments(mm[i]); }
    // 1b) weapon->_EffectManager->ParticleFXs[k].FX (ChainBeam charge/rear glow emitters)
    if (s_wEffMgrOff > 0 && s_wPfxArrOff > 0 && s_wPfxFxOff >= 0 && s_wPfxSz >= 4 && s_wPfxSz <= 256 && IsObject(weapon)) {
        uintptr_t em = ReadU32(weapon + s_wEffMgrOff);
        if (em && IsObject(em)) {
            uintptr_t pd = ReadU32(em + s_wPfxArrOff);
            uint32_t pn = ReadU32(em + s_wPfxArrOff + 4);
            if (pd >= 0x10000 && pn > 0 && pn <= 64) {
                for (uint32_t k = 0; k < pn; ++k) {
                    uintptr_t fx = ReadU32(pd + k * s_wPfxSz + s_wPfxFxOff);
                    if (fx && IsObject(fx)) addComp(fx);
                }
            }
        }
    }
    // 2) ALL PrimitiveComponents on the weapon actor itself
    if (s_wCompsOff > 0 && s_primCls && IsObject(weapon)) {
        uintptr_t arr = ReadU32(weapon + s_wCompsOff);
        uint32_t num = ReadU32(weapon + s_wCompsOff + 4);
        if (arr >= 0x10000 && num > 0 && num <= 64) {
            for (uint32_t i = 0; i < num; ++i) {
                uintptr_t c = ReadU32(arr + i * 4);
                if (c && IsObject(c) && IsA(c, s_primCls)) addComp(c);
            }
        }
    }
    // 3) Weapon-attached PSCs on the robot skeleton's gun-side bones (exact 0x30 FAttachment stride)
    if (robotComp && !g_isBruticus && s_wAttOff > 0 && s_pscCls && IsObject(robotComp)) {
        uintptr_t attData = ReadU32(robotComp + s_wAttOff);
        uint32_t attNum = ReadU32(robotComp + s_wAttOff + 4);
        const char sideChar = (gunSide == 0) ? 'L' : 'R';
        if (attData >= 0x10000 && attNum > 0 && attNum <= 64) {
            for (uint32_t j = 0; j < attNum; ++j) {
                uintptr_t v = ReadU32(attData + j * 0x30);
                if (!v || !IsObject(v)) continue;
                uintptr_t oc = ObjClass(v);
                if (oc != s_pscCls && (!s_hmPscCls || oc != s_hmPscCls) && !IsA(v, s_pscCls)) continue;
                uint32_t bf = ReadU32(attData + j * 0x30 + 4);
                char bn[64] = "";
                if (!bf || !FNameStr(bf, bn, sizeof bn)) continue;
                bool onGunBone = (bn[0] == sideChar && bn[1] == '_' &&
                                  (strstr(bn, "Weapon") || strstr(bn, "Wpn") || strstr(bn, "Muzzle") ||
                                   strstr(bn, "Gun") || strstr(bn, "Hand") || strstr(bn, "Elbow") || strstr(bn, "Cloud"))) ||
                                 strstr(bn, "WeaponSocket") || strstr(bn, "Muzzle");
                if (!onGunBone) continue;
                addComp(v);
            }
        }
    }
    int keptN = 0;
    for (int ci = 0; ci < s_hidEntN; ++ci) {
        uintptr_t oldC = s_hidEnts[ci].comp;
        bool still = false;
        for (int k = 0; k < nwc; ++k) if (wc[k] == oldC) { still = true; break; }
        if (still) s_hidEnts[keptN++] = s_hidEnts[ci];
        else restoreEntry(s_hidEnts[ci]);
    }
    s_hidEntN = keptN;
    int newlyHid = 0, skippedAlready = 0;
    for (int ci = 0; ci < nwc; ++ci) {
        uintptr_t c = wc[ci];
        bool tracked = false;
        for (int k = 0; k < s_hidEntN; ++k) if (s_hidEnts[k].comp == c) { tracked = true; break; }
        bool okH = false;
        uint32_t hv = ReadU32(c + s_wHidOff, &okH);
        if (!okH) continue;
        if (!(hv & s_wHidMask)) {
            *(volatile uint32_t*)(c + s_wHidOff) = hv | s_wHidMask;
            SafeMarkNeedsReattach(c, s_wReattOff, s_wReattMask);
            bool inGm = false;
            for (int k = 0; k < ngm; ++k) if (gm[k] == c) { inGm = true; break; }
            uint32_t origSc = 0x3F800000u;
            bool scaledUs = false, actUs = false;
            if (!inGm && s_wScaleOff > 0) {
                bool okS = false;
                origSc = ReadU32(c + s_wScaleOff, &okS);
                if (okS) {
                    float tiny = 1e-4f;
                    uint32_t tinyBits = 0;
                    memcpy(&tinyBits, &tiny, 4);
                    WriteMemSafe(c + s_wScaleOff, &tinyBits, 4);
                    SafeMarkNeedsUpdateTransform(c);
                    scaledUs = true;
                }
            }
            if (s_pscCls && IsA(c, s_pscCls) && s_wPscActOff > 0 && s_wPscActMask) {
                bool okA = false;
                uint32_t av = ReadU32(c + s_wPscActOff, &okA);
                if (okA && (av & s_wPscActMask)) {
                    *(volatile uint32_t*)(c + s_wPscActOff) = av & ~s_wPscActMask;
                    actUs = true;
                }
            }
            if (!tracked && s_hidEntN < 96) {
                s_hidEnts[s_hidEntN++] = { c, ObjClass(c), ReadU32(c + 0x04), ReadU32(c + 0x18), origSc, scaledUs, actUs };
                newlyHid++;
            }
        } else if (!tracked) {
            skippedAlready++;
        }
    }
    if (newlyHid > 0) {
        Log("body: empty hand hid %d visible weapon comp(s) (skipped %d already-hidden off-hand comp(s))",
            newlyHid, skippedAlready);
    }
}

static Mat3 g_brutLeftCtrlRot = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static bool g_brutLeftCtrlOk = false;
static Mat3 g_brutRightCtrlRot = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };   // the right controller (raw aim), component space
static DWORD g_brutRightCtrlAt = 0;
// Grimlock's Energon Sword blade: it hangs on the right hand's weapon bone (not on the gun map), so it points where the
// hand puts it (up out of the fist for a level aim), not along the aim. Its axis in the calibrated controller frame
// (CameraHandPose's axes) and its length from the weapon bone (world uu), for pull.cpp's thrust / impale.
static Mat3 g_rightCtrlCal = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };   // calibrated right controller, component space
static DWORD g_rightCtrlCalAt = 0;
static Mat3 g_grimRawCtrl = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static Mat3 g_grimCalCtrl = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static Vec3 g_grimRawGrip = {}, g_grimCalGrip = {};
static float g_grimCompScale = 1.0f;
static DWORD g_grimSwordPoseAt = 0;
static std::atomic<DWORD> g_swordHitStopUntil{ 0 };
static std::atomic<float> g_swordHitStopDrag{ 0.18f };
static void TriggerSwordHitStopImpl(float durationSec, float drag01)
{
    DWORD ms = (DWORD)fminf(fmaxf(durationSec * 1000.0f, 15.0f), 180.0f);
    g_swordHitStopDrag.store(fminf(fmaxf(drag01, 0.05f), 0.90f), std::memory_order_relaxed);
    g_swordHitStopUntil.store(GetTickCount() + ms, std::memory_order_relaxed);
}
static struct { float dir[3]; float len; DWORD at; } g_grimBlade;
static float g_rawComposeBases[kMaxBones * 8];
static uintptr_t g_rawComposeComp = 0;
static uintptr_t g_rawComposeMesh = 0;
static uintptr_t g_rawComposeWeapon = 0;
static int g_rawComposeN = 0;
static DWORD g_rawComposeTick = 0;

void ArmsIK(uintptr_t comp, float* a, int n, bool liveDrawRefresh = false)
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
    if (!g_cfg.handIK || locOff < 0 || l2wOff < 0 || !pawn || WeaponsTurretEntering(pawn)) return;
    FindArms(g_sk.mesh);
    float l2w[16] = {}, loc[3] = {};
    if (!ReadMem(comp + l2wOff, l2w, sizeof l2w)) {
        for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2w[i], &u, 4); }
    }
    if (!liveDrawRefresh) BodyCompFrameNow(comp, l2w);   // (the frame it will be drawn with, not the last one)
    if (!ReadMem(pawn + locOff, loc, sizeof loc)) {
        for (int i = 0; i < 3; i++) { uint32_t u = ReadU32(pawn + locOff + i * 4); memcpy(&loc[i], &u, 4); }
    }
    CompFrame cf;
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    cf.scale = Len(rx);
    if (cf.scale < 1e-4f) return;
    cf.rot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));   // (FMatrix rows are the axes)
    cf.pos = V3(l2w + 12);
    Vec3 up = DirToComp(cf, { 0, 0, 1 });

    // the gun in hand: TnRobotForm._ArmAttachmentManager._CurrentWeapon (none while weapons are put away or not
    // given yet), in the hand _CurrentHandedness names
    static int aamOff = -2, curOff = -2, handedOff = -2, playAnimOff = -2;
    static uint32_t playAnimMask = 0;
    if (aamOff == -2) {
        aamOff = PropOffset("TransGame.TnRobotForm._ArmAttachmentManager");
        curOff = PropOffset("TransGame.TnArmAttachmentManager._CurrentWeapon");
        handedOff = PropOffset("TransGame.TnArmAttachmentManager._CurrentHandedness");
        playAnimOff = PropOffset("TransGame.TnArmAttachmentManager._IsPlayingAnimation", &playAnimMask);
        Log("body: TnRobotForm._ArmAttachmentManager +%X, _CurrentWeapon +%X, _CurrentHandedness +%X, _IsPlayingAnimation +%X/%X",
            aamOff, curOff, handedOff, playAnimOff, playAnimMask);
    }
    uintptr_t form = ObjOuter(comp);
    uint32_t rawAam = aamOff > 0 && form && IsLiveObject(form) ? ReadU32(form + aamOff) : 0;
    uint32_t aam = (rawAam && IsLiveObject(rawAam)) ? rawAam : 0;
    uint32_t rawWep = aam && curOff > 0 ? ReadU32(aam + curOff) : 0;
    uint32_t weapon = (rawWep && IsLiveObject(rawWep)) ? rawWep : 0;
    int gunSide = aam && handedOff > 0 && (ReadU32(aam + handedOff) & 0xFF) == 1 ? 0 : 1;
    bool nativeAnimNow = aam && playAnimOff > 0 && playAnimMask && (ReadU32(aam + playAnimOff) & playAnimMask) != 0;
    static DWORD s_nativeAnimUntil = 0, s_nativeAnimStart = 0;
    static uint32_t s_nativeAnimWep = 0;
    static int s_nativeAnimSide = -1;
    static bool s_nativeAnimWas = false, s_nativeAnimTimedOut = false, s_nativeAnimPlayed = false;
    DWORD nowAnim = GetTickCount();
    if (!liveDrawRefresh) {
        if (weapon != s_nativeAnimWep || gunSide != s_nativeAnimSide) {
            s_nativeAnimWep = weapon;
            s_nativeAnimSide = gunSide;
            s_nativeAnimStart = nativeAnimNow ? nowAnim : 0;
            s_nativeAnimTimedOut = false;
            s_nativeAnimPlayed = false;
        }
        if (nativeAnimNow != s_nativeAnimWas) {
            s_nativeAnimWas = nativeAnimNow;
            if (nativeAnimNow) { s_nativeAnimStart = nowAnim; s_nativeAnimTimedOut = false; }
            else { s_nativeAnimStart = 0; s_nativeAnimTimedOut = false; }
            Log("body: TnArmAttachmentManager._IsPlayingAnimation = %d (weapon %08X)", nativeAnimNow ? 1 : 0, weapon);
        }
        if (nativeAnimNow && s_nativeAnimStart && (nowAnim - s_nativeAnimStart > 1350)) {
            if (!s_nativeAnimTimedOut) {
                s_nativeAnimTimedOut = true;
                Log("body: TnArmAttachmentManager._IsPlayingAnimation stuck > 1.35 s (weapon %08X) - releasing to rigid gun lock", weapon);
            }
        }
        if (nativeAnimNow && !s_nativeAnimTimedOut) {
            s_nativeAnimUntil = nowAnim + 30;
            s_nativeAnimPlayed = true;
        }
    }
    const bool nativeAnim = (!s_nativeAnimTimedOut) && (nativeAnimNow || (s_nativeAnimUntil && (int)(s_nativeAnimUntil - nowAnim) > 0));
    if (!liveDrawRefresh) {
        g_poseWeapon = weapon;
        g_gunSideSeen = gunSide;
        g_gunSideAt = nowAnim;
    }
    const bool swapped = VRHandsSwapped();
    const int gunCtl = swapped ? 1 - gunSide : gunSide;   // the gun hand's controller role (1: the aiming one)
    const bool grappleLive = CameraGrappleActive();
    const bool wantEmpty = weapon && gunCtl == 1 && VRRightEmpty() && !g_isBruticus && !grappleLive;
    static DWORD s_wantEmptySince = 0;
    static DWORD s_vrEmptySince = 0;
    if (!liveDrawRefresh) {
        if (!VRRightEmpty() || g_isBruticus) {
            s_vrEmptySince = 0;
            g_emptyPersisted.store(false, std::memory_order_relaxed);
        } else {
            if (!s_vrEmptySince) s_vrEmptySince = GetTickCount();
            if (GetTickCount() - s_vrEmptySince > 950) g_emptyPersisted.store(true, std::memory_order_relaxed);
        }
        if (!wantEmpty) s_wantEmptySince = 0;
        else if (!s_wantEmptySince) s_wantEmptySince = GetTickCount();
    }
    const bool emptyPersisted = g_emptyPersisted.load(std::memory_order_relaxed);
    const bool putAway = wantEmpty && (emptyPersisted || (!nativeAnim && s_wantEmptySince && (GetTickCount() - s_wantEmptySince > 950)));
    if (!liveDrawRefresh && putAway) g_emptyPersisted.store(true, std::memory_order_relaxed);
    static bool wasPutAway;
    static int putAwaySide = 1;
    if (!liveDrawRefresh) {
        if (putAway != wasPutAway) {
            wasPutAway = putAway;
            Log("body: fallback empty hand %s (weapon %08X)", putAway ? "engaged" : "over", weapon);
        }
        if (putAway || weapon) putAwaySide = gunSide;
    }
    static LARGE_INTEGER s_morphLastT, s_morphFreq;
    float morphDt = 0.0f;
    if (!liveDrawRefresh) {
        if (!s_morphFreq.QuadPart) QueryPerformanceFrequency(&s_morphFreq);
        LARGE_INTEGER morphNow;
        QueryPerformanceCounter(&morphNow);
        morphDt = s_morphLastT.QuadPart ? (float)((morphNow.QuadPart - s_morphLastT.QuadPart) / (double)s_morphFreq.QuadPart) : 0.016f;
        s_morphLastT = morphNow;
        if (morphDt < 0.0f) morphDt = 0.0f;
        if (morphDt > 0.05f) morphDt = 0.05f;
        const bool holdFreeMorph = !weapon && VRRightEmpty() && emptyPersisted && !g_isBruticus && !grappleLive && nativeAnimNow;
        const bool showFreeNow = putAway || holdFreeMorph;
        g_gunMorphLive.store((weapon && !putAway) ? 1.0f : 0.0f, std::memory_order_relaxed);
        ShowFreeArm(aam, comp, putAwaySide, showFreeNow, (weapon && gunSide == putAwaySide) || holdFreeMorph, 1.0f);
    }
    // the sniper's lens (vr.cpp): the gun held at the eye covers the aim in the eye image the lens is cut from
    const bool lensHides = weapon && gunCtl == 1 && VRScopeHidesGun();
    static bool lensHidWas;
    if (!liveDrawRefresh && lensHides != lensHidWas) {
        lensHidWas = lensHides;
        Log("body: the gun %s for the lens", lensHides ? "hidden" : "back");
    }
    // Grimlock's sword (robot form) is sized and hidden by its own block below, like Bruticus's flamethrower: his arm
    // attachment manager holds no weapon (weapon 0 here), so this block restored and unhid the sword every frame and
    // his block shrank and hid it again - a reattach of every sword component per frame and ~140 log lines a second
    // while his hand was empty (the freezes, headset 2026-11-27).
    if (!liveDrawRefresh && !g_isBruticus && !(g_isGrimlock && !WeaponsTRexForm())) {
        const bool hideWeaponNow = weapon && (lensHides || putAway);
        const uintptr_t holsteredWep = (!weapon && VRRightEmpty()) ? WeaponsHolsteredWeapon() : 0;
        const uintptr_t hideTarget = hideWeaponNow ? weapon : holsteredWep;
        SizeGun(weapon, hideWeaponNow ? 0.001f : 1.0f);
        SetEmptyHandWeaponHidden(hideTarget, hideTarget != 0, comp, gunSide);
    }
    if (!liveDrawRefresh) g_rightGun = weapon && gunCtl == 1;
    if (g_isBruticus) {
        // Bruticus: TnWeaponBruticusFlameThrower is Pawn.Weapon (Blast Off's right arm) — cleanly separate
        // Flamethrower vs Empty Hand via g_brutFlameMorph (smooth ~0.22s morph) and hide reticle when Empty Hand.
        const float targetMorph = VRRightEmpty() ? 0.0f : 1.0f;
        if (!liveDrawRefresh) {
            if (g_brutFlameMorph < targetMorph) g_brutFlameMorph = fminf(targetMorph, g_brutFlameMorph + morphDt / 0.22f);
            else if (g_brutFlameMorph > targetMorph) g_brutFlameMorph = fmaxf(targetMorph, g_brutFlameMorph - morphDt / 0.22f);
        }
        const float brutSmooth = g_brutFlameMorph * g_brutFlameMorph * (3.0f - 2.0f * g_brutFlameMorph);
        static int pawnWepOff = PropOffset("Engine.Pawn.weapon");
        static int hidOffB = -2, reattOffB = -2, scOffB = -2, bndOffB = -2;
        static uint32_t hidMaskB = 0, reattMaskB = 0;
        static uintptr_t s_hidBrutComps[16] = {};
        static int s_hidBrutN = 0;
        if (hidOffB == -2) {
            hidOffB = PropOffset("Engine.PrimitiveComponent.HiddenGame", &hidMaskB);
            reattOffB = PropOffset("Engine.ActorComponent.bNeedsReattach", &reattMaskB);
            scOffB = PropOffset("Engine.PrimitiveComponent.Scale");
            bndOffB = PropOffset("Engine.PrimitiveComponent.Bounds");
        }
        uintptr_t brutWepRaw = (pawnWepOff > 0) ? ReadU32(pawn + pawnWepOff) : 0;
        uintptr_t brutWep = (brutWepRaw && IsLiveObject(brutWepRaw)) ? brutWepRaw : 0;
        if (!liveDrawRefresh && brutWep) {
            SizeGun(brutWep, fmaxf(brutSmooth, 0.001f));
            uintptr_t wcComps[16];
            int nwc = GunMeshComps(brutWep, wcComps, 16);
            static uintptr_t s_loggedBrutWep = 0;
            if (nwc > 0 && s_loggedBrutWep != brutWep) {
                s_loggedBrutWep = brutWep;
                for (int ci = 0; ci < nwc; ci++) {
                    if (!wcComps[ci] || !IsLiveObject(wcComps[ci])) continue;
                    uintptr_t m = g_off.skelMesh > 0 ? ReadU32(wcComps[ci] + g_off.skelMesh) : 0;
                    char mn[160] = "-";
                    if (m && IsLiveObject(m)) ObjPath(m, mn, sizeof mn);
                    bool hid = hidOffB > 0 && hidMaskB && (ReadU32(wcComps[ci] + hidOffB) & hidMaskB) != 0;
                    float sc = 1.0f, bndR = 0.0f;
                    if (scOffB > 0) { uint32_t u = ReadU32(wcComps[ci] + scOffB); memcpy(&sc, &u, sizeof sc); }
                    if (bndOffB > 0) { uint32_t u = ReadU32(wcComps[ci] + bndOffB + 24); memcpy(&bndR, &u, sizeof bndR); }
                    Log("body: Bruticus weapon %08X comp[%d] %08X mesh=%s hid=%d sc=%.2f bndR=%.0f",
                        (unsigned)brutWep, ci, (unsigned)wcComps[ci], mn, hid ? 1 : 0, sc, bndR);
                }
            }
            if (hidOffB > 0 && hidMaskB) {
                const bool hideWep = (brutSmooth < 0.05f);
                int kept = 0;
                for (int ki = 0; ki < s_hidBrutN; ++ki) {
                    uintptr_t oc = s_hidBrutComps[ki];
                    bool inCur = false;
                    for (int ci = 0; ci < nwc; ++ci) if (wcComps[ci] == oc) { inCur = true; break; }
                    if (inCur && hideWep) {
                        s_hidBrutComps[kept++] = oc;
                    } else if (oc && IsLiveObject(oc)) {
                        bool okH = false;
                        uint32_t hv = ReadU32(oc + hidOffB, &okH);
                        if (okH && (hv & hidMaskB)) {
                            *(volatile uint32_t*)(oc + hidOffB) = hv & ~hidMaskB;
                            SafeMarkNeedsReattach(oc, reattOffB, reattMaskB);
                        }
                    }
                }
                s_hidBrutN = kept;
                if (hideWep) {
                    for (int ci = 0; ci < nwc; ci++) {
                        if (!wcComps[ci] || !IsLiveObject(wcComps[ci])) continue;
                        bool okH = false;
                        uint32_t hv = ReadU32(wcComps[ci] + hidOffB, &okH);
                        if (!okH) continue;
                        if (!(hv & hidMaskB)) {
                            *(volatile uint32_t*)(wcComps[ci] + hidOffB) = hv | hidMaskB;
                            SafeMarkNeedsReattach(wcComps[ci], reattOffB, reattMaskB);
                            bool already = false;
                            for (int ki = 0; ki < s_hidBrutN; ++ki) if (s_hidBrutComps[ki] == wcComps[ci]) { already = true; break; }
                            if (!already && s_hidBrutN < 16) s_hidBrutComps[s_hidBrutN++] = wcComps[ci];
                        }
                    }
                }
            }
        }
        if (!liveDrawRefresh) g_rightGun = !VRRightEmpty() && brutWep != 0;
    } else if (!liveDrawRefresh) {
        g_brutFlameMorph = 1.0f;
    }
    static bool s_prevGrimHoldOut = false;
    const bool execNow = BodyExecutionAnimActive(pawn) ||
                         (CameraSpecialMove() && !CameraGrappleActive() && !LeverInteractionActive());
    if (g_isGrimlock && !WeaponsTRexForm()) {
        const bool doorInteract = PawnInNativeNonLeverInteract(pawn);
        const bool holdOut = !doorInteract && (execNow || CameraSceneOn() || !VRRightEmpty());
        const float targetG = holdOut ? 1.0f : 0.0f;
        if (!liveDrawRefresh) {
            if (holdOut && !s_prevGrimHoldOut && !execNow && !CameraSceneOn()) {
                g_grimSwordDrawAt.store(GetTickCount(), std::memory_order_relaxed);
                InterlockedExchange(&g_grimSwordDrawReq, 1);
                g_grimSwordMorph = 1.0f;
            }
            s_prevGrimHoldOut = holdOut;
            if (execNow || holdOut) g_grimSwordMorph = 1.0f;
            else if (g_grimSwordMorph > targetG) g_grimSwordMorph = fmaxf(targetG, g_grimSwordMorph - morphDt / 0.18f);
        }
        const float grimSmooth = g_grimSwordMorph * g_grimSwordMorph * (3.0f - 2.0f * g_grimSwordMorph);
        static int s_grimPawnWepOff = PropOffset("Engine.Pawn.weapon");
        uintptr_t grimWep = (s_grimPawnWepOff > 0) ? ReadU32(pawn + s_grimPawnWepOff) : 0;
        if (!liveDrawRefresh && grimWep) {
            SizeGun(grimWep, fmaxf(grimSmooth, 0.001f));
            SetEmptyHandWeaponHidden(grimWep, grimSmooth < 0.05f, comp, 1);
        }
        if (!liveDrawRefresh) g_rightGun = holdOut && grimWep != 0;
    } else if (!liveDrawRefresh) {
        s_prevGrimHoldOut = false;
        g_grimSwordMorph = 1.0f;
    }
    if (execNow) return;
    const uint32_t rawWeapon = weapon;
    if (!liveDrawRefresh) g_rightGunAt = GetTickCount();
    if (putAway) weapon = 0;
    static uint32_t loggedWeapon = ~0u;
    if (!liveDrawRefresh && weapon != loggedWeapon) {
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
    static bool holdOk, holdSettled;
    static char gunKey[200];
    static Mat3 holdRot;   // the weapon bone in the hand's frame
    static Vec3 holdPos;
    const Arm& G = g_arm[gunSide];
    if (weapon && !liveDrawRefresh && (mapWeapon != weapon || mapSide != gunSide)) {
        mapWeapon = weapon; mapSide = gunSide;
        g_weaponMapOk = holdOk = holdSettled = false;
        GunKey(weapon, gunKey, sizeof gunKey);
        // (a map is the weapon bone's axes for one hand: the left hand's are kept as <class>@L. Before, the right
        // hand's map was used for the left weapon bone too - the gun sat in the left hand turned half round.)
        char rightKey[200];
        strcpy_s(rightKey, gunKey);
        if (gunSide == 0) strcat_s(gunKey, "@L");
        if (!g_cfg.autoAlignWeapons) {
            if (LoadGunMap(gunKey, g_weaponMap)) {
                g_weaponMapOk = true;
                Log("body: the gun's aim map (%s) from tfocvr_guns.txt", gunKey);
            } else if (gunSide == 0 && LoadGunMap(rightKey, g_weaponMap)) {
                g_weaponMap = MirrorGunMap(g_weaponMap);
                g_weaponMapOk = true;
                Log("body: the gun's aim map (%s) mirrored from the right hand's", gunKey);
            }
        }
    }
    const bool reloadingNow = WeaponsReloading() || IsWeaponCustomSlotReloading(comp);
    const bool wepAnimActive = WeaponsAnimActive() || reloadingNow;
    static uintptr_t s_sockWep = 0;
    static int s_sockSide = -1;
    static DWORD s_sockSwitchedAt = 0;
    static Mat3 s_elbMap = {};
    static Vec3 s_sockMuzzle = {};
    static Vec3 s_autoShift = {};
    static Vec3 s_appliedShift = {};
    static Vec3 s_clampedMuzInHand = {};
    static bool s_sockOk = false, s_sockDone = false, s_frozenShiftDone = false;
    const bool useAutoAlign = g_cfg.autoAlignWeapons && !g_isBruticus && !g_isGrimlock && !WeaponsSwordDuel();
    if (weapon && G.elbow >= 0 && G.hand >= 0) {
        TakeGunPieces(a, n, G.elbow, G.hand, G.weapon);
        static int s_velOffWep = -2;
        if (s_velOffWep == -2) s_velOffWep = PropOffset("Engine.Actor.Velocity");
        float pawnSpd = 0.0f;
        if (s_velOffWep > 0) {
            float pv[3] = {};
            if (ReadMem(pawn + s_velOffWep, pv, 12)) pawnSpd = hypotf(pv[0], pv[1]);
        }
        int pitch, yaw;
        if (useAutoAlign) {
            const bool mountedTurret = WeaponsMountedTurret(pawn);
            static bool s_wasMountedTurret = false;
            bool turretExited = false;
            if (!liveDrawRefresh) {
                if (mountedTurret) s_wasMountedTurret = true;
                else if (s_wasMountedTurret) { s_wasMountedTurret = false; turretExited = true; }
            }
            const bool switched = !liveDrawRefresh && ((weapon != s_sockWep || gunSide != s_sockSide) || turretExited);
            static bool s_shiftSeeded = false;
            static DWORD s_sockRetryAt = 0;
            if (switched) {
                s_sockWep = weapon;
                s_sockSide = gunSide;
                s_sockSwitchedAt = GetTickCount();
                s_sockRetryAt = 0;
                s_sockOk = false;
                s_sockDone = false;
                s_shiftSeeded = false;
                s_frozenShiftDone = false;
                s_autoShift = { 0, 0, 0 };
                s_appliedShift = { 0, 0, 0 };
                s_clampedMuzInHand = { 0, 0, 0 };
                g_autoMuzzleValid.store(false, std::memory_order_release);
                g_muzzleInHandOk.store(false, std::memory_order_release);
            }
            const DWORD nowSock = GetTickCount();
            const DWORD heldMs = s_sockSwitchedAt ? (nowSock - s_sockSwitchedAt) : 0u;
            const bool gunFrozen = ApplyFrozenGunShape(weapon, gunSide, wepAnimActive || nativeAnimNow || mountedTurret || WeaponsTransforming() || WeaponsTransformEnvelope() > 0.01f, fine, pawnSpd, heldMs);
            char wnCls[64] = "";
            ObjName(ObjClass(weapon), wnCls, sizeof wnCls);
            const WeaponCalibEntry* cal = FindWeaponCalib(wnCls);
            const bool hasGripAnchor = G.bindWepOk || (G.l2Ref > 1.0f);
            const Vec3 gripAnchorLocal = G.bindWepOk ? G.wPosInE : Vec3{ G.l2Ref, 0.0f, 0.0f };
            const bool retrySock = !s_sockOk && (heldMs < 6000u) && (s_sockRetryAt == 0 || nowSock - s_sockRetryAt >= 100u);
            if (switched || (!s_sockDone && g_gunPieceN > 0) || retrySock || (gunFrozen && !s_frozenShiftDone)) {
                char sName[64] = "-";
                Mat3 baseElbMap = {};
                if (switched || !s_sockDone || retrySock) {
                    s_sockRetryAt = nowSock;
                    bool nowOk = ResolveWeaponSocketMap(weapon, gunSide, G, a, baseElbMap, s_sockMuzzle, sName, sizeof sName);
                    if (nowOk) {
                        s_sockOk = true;
                        s_sockDone = true;
                        s_frozenShiftDone = false;
                        s_elbMap = ApplyWeaponCalibRot(baseElbMap, cal, gunSide);
                        strncpy_s(g_auditSockName, sName, _TRUNCATE);
                    } else if (switched || !s_sockDone) {
                        s_sockDone = (g_gunPieceN > 0);
                        if (gunSide == 0 && g_arm[1].elbow >= 0 && g_arm[1].bindWepOk) {
                            Mat3 elbBindL = {}, elbBindR = {};
                            Vec3 elbBindLPos = {}, elbBindRPos = {};
                            BindPose(G.elbow, elbBindL, elbBindLPos);
                            BindPose(g_arm[1].elbow, elbBindR, elbBindRPos);
                            Mat3 canonElbR = Mul(CanonicalRightWeaponMap(), Tr(g_arm[1].wFromE));
                            Vec3 rFwdComp = Mul(elbBindR, Vec3{ canonElbR.m[0][0], canonElbR.m[0][1], canonElbR.m[0][2] });
                            Vec3 rUpComp  = Mul(elbBindR, Vec3{ canonElbR.m[2][0], canonElbR.m[2][1], canonElbR.m[2][2] });
                            Vec3 fwdL = Nrm(Mul(Tr(elbBindL), Vec3{ rFwdComp.x, -rFwdComp.y, rFwdComp.z }));
                            Vec3 upRefL = Nrm(Mul(Tr(elbBindL), Vec3{ rUpComp.x, -rUpComp.y, rUpComp.z }));
                            Vec3 rightL = Nrm(Cross(upRefL, fwdL));
                            Vec3 upL = Nrm(Cross(fwdL, rightL));
                            baseElbMap = Tr(FromCols(fwdL, rightL, upL));
                        } else {
                            Mat3 canonWpn = (gunSide == 0) ? MirrorGunMap(CanonicalRightWeaponMap()) : CanonicalRightWeaponMap();
                            baseElbMap = G.bindWepOk ? Mul(canonWpn, Tr(G.wFromE)) : Mul(canonWpn, Tr(g_gunPieceWpnInElbRot));
                        }
                        s_elbMap = ApplyWeaponCalibRot(baseElbMap, cal, gunSide);
                        strncpy_s(g_auditSockName, sName, _TRUNCATE);
                    }
                }
                const float wsNow = fmaxf(CameraWorldScale(), 50.0f);
                const float wWorldScale = fminf(fmaxf(g_cfg.weaponScale, 0.1f), 2.0f);
                Vec3 cMin = {}, cMax = {}, mAim = {};
                Vec3 compShift = ComputeWeaponAutoShift(s_elbMap, s_sockOk, s_sockMuzzle, g_gunPiece, g_gunPieceN,
                                                        wWorldScale, wsNow, gunFrozen, &cMin, &cMax, &mAim,
                                                        hasGripAnchor, gripAnchorLocal);
                if (cal && cal->hasShift) {
                    const float mSide = (gunSide == 0) ? -1.0f : 1.0f;
                    s_autoShift = { cal->shiftF * wsNow, mSide * cal->shiftR * wsNow, cal->shiftU * wsNow };
                } else {
                    s_autoShift = compShift;
                }
                s_appliedShift = s_autoShift;
                if (g_gunPieceN > 0 || s_sockOk) s_shiftSeeded = true;
                if (gunFrozen) s_frozenShiftDone = true;

                // Validate muzzle tip: never allow anomalous sockets (e.g. HeavyPistol -401 uu) to sit 82 cm in empty air!
                Vec3 finalMuz = s_sockOk ? Add(mAim, s_appliedShift) : Vec3{ cMax.x + s_appliedShift.x + 0.12f * wsNow, 0.0f, 0.008f * wsNow };
                if (cal && cal->hasMuz) {
                    const float mSide = (gunSide == 0) ? -1.0f : 1.0f;
                    finalMuz = { cal->muzF * wsNow, mSide * cal->muzR * wsNow, cal->muzU * wsNow };
                } else if (g_gunPieceN >= 8) {
                    const float visFront = cMax.x + s_appliedShift.x;
                    const float minMuzF = fmaxf(visFront + 0.02f * wsNow, 0.12f * wsNow);
                    const float maxMuzF = fminf(fmaxf(visFront + 0.30f * wsNow, 0.25f * wsNow), 0.65f * wsNow);
                    if (finalMuz.x < minMuzF) finalMuz.x = minMuzF;
                    else if (finalMuz.x > maxMuzF) finalMuz.x = maxMuzF;
                } else {
                    if (finalMuz.x < 0.12f * wsNow) finalMuz.x = 0.12f * wsNow;
                    else if (finalMuz.x > 0.65f * wsNow) finalMuz.x = 0.65f * wsNow;
                }
                s_clampedMuzInHand = finalMuz;

                const float cmScale = 100.0f / wsNow;
                strncpy_s(g_auditWepCls, wnCls, _TRUNCATE);
                g_auditSide = gunSide;
                g_auditSockOk = s_sockOk;
                g_auditFrozen = gunFrozen;
                g_auditCMinXCm = cMin.x * cmScale;
                g_auditCMaxXCm = cMax.x * cmScale;
                g_auditShiftCm = Scl(s_appliedShift, cmScale);
                g_auditMuzCm = Scl(finalMuz, cmScale);
                Log("body: auto-align %s (%c, %s): rawMuz=(%.1f,%.1f,%.1f) cX=[%.1f..%.1f] cm -> shift=(%.1f,%.1f,%.1f) cm, finalMuz=(%.1f,%.1f,%.1f) cm",
                    wnCls, gunSide ? 'R' : 'L', gunFrozen ? "frozen" : "Frame-0", mAim.x, mAim.y, mAim.z,
                    cMin.x * cmScale, cMax.x * cmScale,
                    s_appliedShift.x * cmScale, s_appliedShift.y * cmScale, s_appliedShift.z * cmScale,
                    finalMuz.x * cmScale, finalMuz.y * cmScale, finalMuz.z * cmScale);
            }
            g_weaponMap = G.bindWepOk ? Mul(s_elbMap, G.wFromE) : Mul(s_elbMap, g_gunPieceWpnInElbRot);
            g_weaponMapOk = true;
            if (s_shiftSeeded) {
                float wsNow = fmaxf(CameraWorldScale(), 50.0f);
                g_autoMuzzleR.store(s_clampedMuzInHand.y / wsNow, std::memory_order_relaxed);
                g_autoMuzzleU.store(s_clampedMuzInHand.z / wsNow, std::memory_order_relaxed);
                g_autoMuzzleF.store(fmaxf(s_clampedMuzInHand.x, 0.0f) / wsNow, std::memory_order_relaxed);
                g_autoMuzzleValid.store(true, std::memory_order_release);
                g_muzzleInHand[0].store(s_clampedMuzInHand.x, std::memory_order_relaxed);
                g_muzzleInHand[1].store(s_clampedMuzInHand.y, std::memory_order_relaxed);
                g_muzzleInHand[2].store(s_clampedMuzInHand.z, std::memory_order_relaxed);
                g_muzzleInHandOk.store(true, std::memory_order_release);
            } else {
                g_autoMuzzleValid.store(false, std::memory_order_release);
                g_muzzleInHandOk.store(false, std::memory_order_release);
            }
        } else {
            s_sockWep = 0;
            s_sockOk = false;
            s_frozenShiftDone = false;
            s_autoShift = { 0, 0, 0 };
            s_appliedShift = { 0, 0, 0 };
            s_clampedMuzInHand = { 0, 0, 0 };
            g_autoMuzzleValid.store(false, std::memory_order_release);
            g_muzzleInHandOk.store(false, std::memory_order_release);
        }
        const float* wb = (G.weapon >= 0) ? (a + G.weapon * 8) : (a + G.elbow * 8);
        const float* hb = a + G.hand * 8;
        if (!g_weaponMapOk) {
            Mat3 canon = CanonicalRightWeaponMap();
            g_weaponMap = (gunSide == 0) ? MirrorGunMap(canon) : canon;
            g_weaponMapOk = true;
            Log("body: weapon bone using canonical TFOC fallback (%s, %c)", gunKey, gunSide ? 'R' : 'L');
        }
        if (false && !g_weaponMapOk && CameraAimRotation(pitch, yaw)) {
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
            if (!fine && worst < 0.8f && GetTickCount() - waitFrom < 3000) {
                static DWORD told;
                if (GetTickCount() - told > 5000) { told = GetTickCount(); Log("body: the gun not along the aim yet (%.2f)", worst); }
                goto noMap;
            }
            // fine aim: the game points the gun along the aim exactly - taken as is (TFOC's weapon bones are not
            // along the barrel: their axes are ~45 degrees off it, so whole axes picked a wrong one); the hip pose
            // only approximately - snapped to whole axes
            g_weaponMap = fine ? m : snap;
            g_weaponMapOk = true;
            if (gunKey[0] && (fine || (worst >= 0.85f && !PawnMoving(pawn)))) SaveGunMap(gunKey, g_weaponMap);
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
        } else if (!holdSettled && !inHand && !holdOk) {
            // Seed immediate Frame-0 wrist-local grip pose during the first ~16 ticks while the game weapon unfolds
            // so weapon bones never hang un-IK'd / unscaled in world space before snapping into the hand!
            if (g_sk.parent[G.weapon] == G.hand && Len(RefPos(G.weapon)) > 2.0f && Len(RefPos(G.weapon)) < 45.0f) {
                holdRot = RefRot(G.weapon);
                holdPos = RefPos(G.weapon);
            } else {
                holdRot = lr;
                holdPos = { -25.9f, gunSide ? 18.7f : -18.7f, 14.0f };
            }
            holdOk = true;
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
        if ((g_cfg.showBody < 2 || LeverInteractionActive()) && CameraHeadPose(hr, hax)) {
            Vec3 hf = V3(hax[0]), hu = V3(hax[2]);
            Vec3 eye = { loc[0] + hr[0], loc[1] + hr[1], loc[2] + hr[2] };
            Vec3 neck = Sub(eye, Add(Scl(hf, 0.08f * ws), Scl(hu, 0.10f * ws)));
            Vec3 f2;
            if (GetTickCount() - g_vrBodyYawTick < 250) {
                float br = g_vrBodyYaw * (6.2831853f / 65536.0f);
                f2 = { cosf(br), sinf(br), 0.0f };
            } else {
                f2 = Sub(hf, Scl(hu, hf.z));   // the heading (looking straight down or up: the head's up gives it)
                f2.z = 0;
                f2 = Nrm(f2);
            }
            Vec3 r2 = { -f2.y, f2.x, 0 };       // (UE: x forward, y right, z up)
            float drop = fmaxf(g_cfg.shoulderDrop - 0.10f, 0.0f) * ws, half = 0.5f * g_cfg.shoulderWidth * ws;
            for (int s = 0; s < 2; s++)
                fitShoulder[s] = ToComp(cf, Add(Add(neck, Scl(f2, -0.02f * ws)), Add(Scl(r2, s ? half : -half), Vec3{ 0, 0, -drop })));
            fitAt = true;
            right = Nrm(Sub(fitShoulder[1], fitShoulder[0]));
        }
    }
    for (int s = 0; s < 2; s++) {
        if (g_isGrimlock && !WeaponsTRexForm() && s == 1 && g_nativeKickActiveUntil &&
            (int)(g_nativeKickActiveUntil - GetTickCount()) > 0) {
            continue;
        }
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
        Mat3 ctrl = Mul(Tr(cf.rot), FromCols(V3(ax[0]), V3(ax[1]), V3(ax[2])));   // calibrated controller axes, component space
        Vec3 grip = ToComp(cf, { loc[0] + rel[0], loc[1] + rel[1], loc[2] + rel[2] });
        // Uncalibrated physical controller pose: forearm & wrist always track the real hand regardless of GunGrip calibration.
        float rawRel[3], rawAx[3][3];
        bool hasRaw = !lever && CameraRawHandPose(ctl, rawRel, rawAx);
        Mat3 rawCtrl = hasRaw ? Mul(Tr(cf.rot), FromCols(V3(rawAx[0]), V3(rawAx[1]), V3(rawAx[2]))) : ctrl;
        Vec3 rawGrip = hasRaw ? ToComp(cf, { loc[0] + rawRel[0], loc[1] + rawRel[1], loc[2] + rawRel[2] }) : grip;
        if (s == 1 && !lever) {
            g_brutRightCtrlRot = rawCtrl;
            g_brutRightCtrlAt = GetTickCount();
            g_rightCtrlCal = ctrl;
            g_rightCtrlCalAt = GetTickCount();
            g_grimRawCtrl = rawCtrl;
            g_grimCalCtrl = ctrl;
            g_grimRawGrip = rawGrip;
            g_grimCalGrip = grip;
            g_grimCompScale = cf.scale;
            g_grimSwordPoseAt = g_rightCtrlCalAt;
        }
        if (s == 0) {
            g_brutLeftCtrlRot = rawCtrl;
            g_brutLeftCtrlOk = true;
            g_leftCtrlUpW = Nrm(Mul(cf.rot, rawCtrl.col(2)));
            g_leftCtrlOutW = Nrm(Mul(cf.rot, Scl(rawCtrl.col(1), -1.0f)));
            g_leftCtrlUpOk = (Len(g_leftCtrlUpW) > 0.5f);
        }
        for (int i = 0; i < 3; i++) g_gripWorld[s][i] = loc[i] + rel[i];   // (debug drawlog)
        float* hb = a + A.hand * 8;
        Mat3 handNow = BoneRot(hb);
        Mat3 handWant;
        Vec3 handPos;
        Mat3 gunRot;
        bool gunHand = !lever && weapon && s == gunSide && A.weapon >= 0 && g_weaponMapOk && holdOk;
        bool meleeNow = MeleeAttacking(comp);
        bool wallConform = false;
        float wallPressM = 0.0f;
        if (weapon && s == gunSide && !gunHand) {
            memset(g_gunBone, 0, sizeof g_gunBone);
            static DWORD told;
            if (GetTickCount() - told > 5000) {
                told = GetTickCount();
                Log("body: the gun not on the controller: weapon bone %d, map %d, hold %d", A.weapon, g_weaponMapOk, holdOk);
            }
        }
        if (gunHand) {
            g_gunInLeftHand = (gunSide == 0);
            Mat3 curElbMap = useAutoAlign ? s_elbMap : (G.bindWepOk ? Mul(g_weaponMap, Tr(G.wFromE)) : Mul(g_weaponMap, Tr(g_gunPieceWpnInElbRot)));
            Mat3 gunElbRot = Mul(ctrl, curElbMap);
            Mat3 rawElbRot = Mul(rawCtrl, curElbMap);
            gunRot = G.bindWepOk ? Mul(gunElbRot, G.wFromE) : Mul(ctrl, g_weaponMap);
            Mat3 rawGunRot = G.bindWepOk ? Mul(rawElbRot, G.wFromE) : Mul(rawCtrl, g_weaponMap);
            if (useAutoAlign) {
                handWant = G.bindOk ? Mul(rawElbRot, G.hFromE) : Mul(rawGunRot, Tr(holdRot));
                const float wristBackWorld = 0.06f * fmaxf(ws, 50.0f) * fminf(fmaxf(g_cfg.handScale, 0.35f), 1.5f) / 0.65f;
                handPos = Sub(rawGrip, Scl(rawCtrl.col(0), wristBackWorld / fmaxf(cf.scale, 0.05f)));
            } else {
                handWant = Mul(rawGunRot, Tr(holdRot));
                handPos = Sub(rawGrip, Mul(handWant, Scl(holdPos, fminf(fmaxf(g_cfg.handScale, 0.1f), 2.0f))));
            }
        } else if (A.finger >= 0 && A.thumb >= 0) {
            // a free hand: the fingers along the controller, the thumb up (a little inward)
            Vec3 fl = Mul(Tr(handNow), Sub(V3(a + A.finger * 8 + 4), V3(hb + 4)));
            Vec3 tl = Mul(Tr(handNow), Sub(V3(a + A.thumb * 8 + 4), V3(hb + 4)));
            Mat3 local = Frame(fl, tl);                                  // finger/thumb frame in the hand's frame
            Vec3 inward = Scl(rawCtrl.col(1), s ? -0.3f : 0.3f);
            handWant = Mul(Frame(rawCtrl.col(0), Add(rawCtrl.col(2), inward)), Tr(local));
            // HIGGS / Half-Life: Alyx palm conformation (unified skeleton-invariant path for both held objects and free-hand walls):
            float wallNW[3] = {}, holdNW[3] = {}, holdCurl[4] = {}, holdPad = 0.0f;
            const bool canConform = !lever && !(g_isBruticus && s == 1 && !VRRightEmpty());
            const bool heldSurf = canConform && PullHoldingProp(ctl) && PullHeldHandPose(ctl, holdNW, holdCurl, holdPad);
            const bool freeWall = canConform && !heldSurf && !PullHoldingProp(ctl) && CameraHandWallContact(ctl, wallNW, wallPressM);
            float conformW = 0.0f;
            if (heldSurf) {
                wallNW[0] = holdNW[0]; wallNW[1] = holdNW[1]; wallNW[2] = holdNW[2];
                wallPressM = holdPad / fmaxf(0.014f * fmaxf(ws, 1.0f), 1e-3f) * 0.045f;
                conformW = 0.58f;
            } else if (freeWall) {
                conformW = fminf(fmaxf(wallPressM / 0.045f, 0.25f), 0.90f);
            }
            if (heldSurf || freeWall) {
                Vec3 nComp = Nrm(Mul(Tr(cf.rot), Vec3{ wallNW[0], wallNW[1], wallNW[2] }));
                if (Len(nComp) > 0.5f) {
                    Vec3 f0 = rawCtrl.col(0);
                    Vec3 u0 = rawCtrl.col(2);
                    Vec3 fProj = Sub(f0, Scl(nComp, Dot(f0, nComp)));
                    Vec3 uProj = Sub(u0, Scl(nComp, Dot(u0, nComp)));
                    float fLen = Len(fProj);
                    if (fLen < 0.45f) {
                        if (Len(uProj) < 0.15f) {
                            Vec3 ref = fabsf(nComp.z) < 0.85f ? Vec3{ 0, 0, 1 } : Vec3{ 1, 0, 0 };
                            uProj = Sub(ref, Scl(nComp, Dot(ref, nComp)));
                        }
                        float uBlend = fminf(fmaxf((0.45f - fLen) / 0.30f, 0.0f), 1.0f);
                        fProj = Add(fProj, Scl(Nrm(uProj), uBlend));
                    }
                    if (Len(fProj) > 1e-3f) {
                        Vec3 fingerDir = Nrm(fProj);
                        Vec3 thumbDir = (s == 1) ? Cross(fingerDir, nComp) : Cross(nComp, fingerDir);
                        if (Len(thumbDir) > 1e-3f) {
                            Mat3 surfWant = Mul(Frame(fingerDir, Nrm(thumbDir)), Tr(local));
                            float q0[4], q1[4], qb[4];
                            SetBoneRot(q0, handWant);
                            SetBoneRot(q1, surfWant);
                            float dq = q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3];
                            float sg = dq < 0.0f ? -1.0f : 1.0f;
                            for (int c = 0; c < 4; ++c) qb[c] = q0[c] + (q1[c] * sg - q0[c]) * conformW;
                            handWant = BoneRot(qb);
                            wallConform = true;
                        }
                    }
                }
            }
            // the palm on the grip - the palm as SizeLimbs leaves it (including Bruticus proportional ArmFit hand scale)
            float handFit = (g_isBruticus && g_cfg.armFit)
                          ? ((g_armFitOn[s] && g_armFit[s] > 0.1f) ? g_armFit[s] : 0.44f)
                          : 1.0f;
            handPos = Sub(rawGrip, Scl(Mul(handWant, fl), 0.5f * fminf(fmaxf(g_cfg.handScale, 0.1f), 2.0f) * handFit));
            if (wallConform) {
                Vec3 nComp = Nrm(Mul(Tr(cf.rot), Vec3{ wallNW[0], wallNW[1], wallNW[2] }));
                float padComp = heldSurf
                    ? (holdPad / fmaxf(cf.scale, 0.05f))
                    : ((0.014f * fmaxf(ws, 1.0f) / fmaxf(cf.scale, 0.05f)) * fminf(fmaxf(wallPressM / 0.045f, 0.25f), 1.0f));
                handPos = Add(handPos, Scl(nComp, padComp));
            }
        } else {
            // Skeleton without individual finger/thumb bones (e.g. 51-bone RB_NpcAi_SKEL in L08a intro SoldierDecCust):
            // use canonical bind-pose hand axes so elbows & wrists align naturally with controller without twisting wrist.
            Vec3 fl = A.handBindOk ? A.flBind : Vec3{ 1, 0, 0 };
            Mat3 local = A.handBindOk ? A.handLocalBind : Frame(fl, fabsf(fl.z) < 0.85f ? Vec3{ 0, 0, 1 } : Vec3{ 0, 1, 0 });
            Vec3 inward = Scl(rawCtrl.col(1), s ? -0.3f : 0.3f);
            handWant = Mul(Frame(rawCtrl.col(0), Add(rawCtrl.col(2), inward)), Tr(local));
            float palmC = A.handBindOk ? A.palmOffBind : 12.0f;
            handPos = Sub(rawGrip, Scl(Mul(handWant, fl), palmC * 0.5f * fminf(fmaxf(g_cfg.handScale, 0.1f), 2.0f)));
        }
        // (TakeGunPieces / FreezeGunShape already ran above before ResolveWeaponSocketMap)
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
            float L = A.bindOk ? (A.l1Ref + A.l2Ref)
                               : Len(Sub(V3(a + A.elbow * 8 + 4), S)) + Len(Sub(V3(a + A.hand * 8 + 4), V3(a + A.elbow * 8 + 4)));
            float armM = g_cfg.armLength > 0.05f ? g_cfg.armLength
                       : g_cfg.userArmSpan > 0.5f ? 0.5f * (g_cfg.userArmSpan - g_cfg.shoulderWidth) : 0.58f;
            float palm = Len(Sub(rawGrip, handPos)) * cf.scale;
            float want = fmaxf(armM * ws - palm, 0.2f * ws);
            float f = L > 1e-3f ? fminf(fmaxf(want / (L * cf.scale), 0.30f), 1.65f) : 1.0f;
            g_armFit[s] = f;
            g_armFitBase[s] = f;
            g_armFitOn[s] = true;
            static DWORD told[2];
            static float toldArm[2];
            if (!liveDrawRefresh && (GetTickCount() - told[s] > 20000 || fabsf(armM - toldArm[s]) > 0.01f)) {
                told[s] = GetTickCount();
                toldArm[s] = armM;
                Log("body: %s arm fitted: the robot's %.0f uu shoulder - wrist x %.2f = %.0f uu (arm %.2f m, palm %.0f uu, world %.0f uu/m)%s",
                    s ? "right" : "left", L * cf.scale, f, L * cf.scale * f, armM, palm, ws,
                    fitAt ? ", the shoulder at the player's" : ", the robot's shoulder");
            }
            Vec3 bodyFwd = Nrm(Cross(right, up));
            // Marrow Heptabody clavicle coupling: subtly elevate/protract clavicle when reaching high overhead (climbing) or far forward
            if (g_cfg.physLocomotion && !g_isBruticus && A.clav >= 0 && A.clav < n && IsUnder(A.shoulder, A.clav)) {
                Vec3 clavP = V3(a + A.clav * 8 + 4);
                Vec3 toHand = Sub(handPos, S);
                float armReach = fmaxf(L * f, 10.0f);
                float upFrac = fminf(fmaxf(Dot(toHand, up) / armReach, 0.0f), 1.0f);
                float fwdFrac = fminf(fmaxf((Dot(toHand, bodyFwd) / armReach) - 0.35f, 0.0f), 0.65f);
                float elevRad = upFrac * 0.24f;   // up to ~14 deg organic clavicle lift on overhead climb/aim
                float protRad = fwdFrac * 0.20f;  // up to ~7.5 deg shoulder protraction on full forward reach
                if (elevRad > 0.01f || protRad > 0.01f) {
                    float sideSign = s ? 1.0f : -1.0f;
                    Mat3 cRot = Mul(AxisAngle(bodyFwd, sideSign * elevRad), AxisAngle(up, -sideSign * protRad));
                    MoveSubtree(a, n, A.clav, Mul(cRot, BoneRot(a + A.clav * 8)), clavP);
                }
            }
            // Solve 2-bone IK at FULL calibrated ArmLength (f, f) so elbow bend timing & angle match the player's real arm,
            // while placing the visible forearm at proportional foreVisPref (ArmWidth) anchored to the wrist T.
            const float foreVisPref = fminf(fmaxf(g_cfg.armWidth, 0.55f), 1.05f);
            float stretch = 1.0f;
            SolveVRArm(a, n, s, handWant, handPos, bodyFwd, up, Scl(right, s ? 1.0f : -1.0f), rawCtrl.col(0), rawCtrl.col(2), f, f, stretch, foreVisPref);
            g_armFit[s] = f * foreVisPref * stretch;
        } else {
            float k2 = fminf(fmaxf(g_cfg.armSize, 0.1f), 2.0f), k1 = k2 * fminf(fmaxf(g_cfg.limbThickness, 0.1f), 2.0f);
            if (g_cfg.armJoin != 1) k1 = k2 = 1.0f;
            float stretch = 1.0f;
            SolveVRArm(a, n, s, handWant, handPos, rawCtrl.col(0), up, Scl(right, s ? 1.0f : -1.0f), rawCtrl.col(0), rawCtrl.col(2), k1, k2, stretch);
        }
        // Fallback Grimlock shield +20 deg outward-right tilt on L_Weapon01_Wpn_XW when ShieldMesh isn't HookComposed separately
        if (s == 0 && g_isGrimlock && !WeaponsTRexForm() && A.weapon >= 0 && A.weapon < n &&
            (!g_grimShieldOk || GetTickCount() - g_grimShieldComposeAt > 150)) {
            Mat3 shTurn = AxisAngle(rawCtrl.col(2), 20.0f * 0.0174533f);
            Vec3 wp = V3(a + A.weapon * 8 + 4);
            MoveSubtree(a, n, A.weapon, Mul(shTurn, BoneRot(a + A.weapon * 8)), wp);
        }
        // Fallback L09 duel energy shield tilt & forearm-de-shrink when ShieldMesh isn't HookComposed separately
        if (s == 0 && WeaponsSwordDuel() && A.weapon >= 0 && A.weapon < n &&
            (!g_duelShieldComp || GetTickCount() - g_duelShieldComposeAt > 150)) {
            const float sc = fminf(fmaxf(1.10f / fmaxf(g_leftForeLenScale, 0.35f), 1.25f), 1.90f);
            Mat3 shTurn = AxisAngle(rawCtrl.col(2), 22.0f * 0.0174533f);
            Vec3 wp = V3(a + A.weapon * 8 + 4);
            MoveSubtree(a, n, A.weapon, Mul(shTurn, BoneRot(a + A.weapon * 8)), wp);
            for (int bi = A.weapon; bi < n; ++bi) {
                if (!IsUnder(bi, A.weapon)) continue;
                float* b = a + bi * 8;
                Vec3 p = Add(wp, Scl(Sub(V3(b + 4), wp), sc));
                b[4] = p.x; b[5] = p.y; b[6] = p.z; b[7] *= sc;
            }
        }
        // Bruticus right arm (Blast Off flamethrower) stays 100% locked onto the player's right wrist via SolveVRArm above
        // (no elbow displacement pivoting the wrist/nozzle away from the right hand; SizeLimbs hides fingers cleanly).
        // the gun exactly on the calibrated controller, the hand/forearm on the real controller
        if (gunHand) {
            float wScale = fminf(fmaxf(g_cfg.weaponScale, 0.1f), 2.0f) / fmaxf(cf.scale, 0.05f);
            Vec3 autoShiftComp = useAutoAlign ? Scl(s_appliedShift, 1.0f / fmaxf(cf.scale, 0.05f)) : Vec3{ 0, 0, 0 };
            Vec3 gunElbPos = Add(grip, Mul(ctrl, autoShiftComp));
            Mat3 curElbMap = useAutoAlign ? s_elbMap : (G.bindWepOk ? Mul(g_weaponMap, Tr(G.wFromE)) : Mul(g_weaponMap, Tr(g_gunPieceWpnInElbRot)));
            Mat3 gunElbRot = Mul(ctrl, curElbMap);
            if (A.weapon >= 0) {
                Mat3 gunWpnR = G.bindWepOk ? Mul(gunElbRot, G.wFromE) : gunRot;
                Vec3 gunWpnP = G.bindWepOk ? Add(gunElbPos, Scl(Mul(gunElbRot, G.wPosInE), wScale)) : gunElbPos;
                MoveSubtree(a, n, A.weapon, gunWpnR, gunWpnP);
                a[A.weapon * 8 + 7] = wScale;
            }
            PlaceGunPieces(a, A.elbow, gunElbRot, gunElbPos, wScale, false);

            // Defer SyncWeaponMuzzleSockets & SyncWeaponAttachedFX until AFTER SizeLimbs(a, n)
            if ((s_sockOk || (useAutoAlign && s_clampedMuzInHand.x > 0.5f)) && !lensHides && !putAway) {
                Vec3 muzComp = (useAutoAlign && s_clampedMuzInHand.x > 0.5f)
                    ? Add(grip, Mul(ctrl, Scl(s_clampedMuzInHand, 1.0f / fmaxf(cf.scale, 0.05f))))
                    : Add(gunElbPos, Mul(gunElbRot, Scl(s_sockMuzzle, wScale)));
                Mat3 muzRotComp = Mul(gunElbRot, Tr(curElbMap));
                g_syncWep = weapon;
                g_syncGunSide = gunSide;
                g_syncMuzComp = muzComp;
                g_syncMuzRotComp = muzRotComp;
                g_syncElbRot = gunElbRot;
                g_syncElbPos = gunElbPos;
                g_syncElbScale = wScale;
                g_syncSockMuzzle = s_sockMuzzle;
                g_syncHasSock = s_sockOk;
                g_syncValid = true;
                Vec3 muzW = Add(cf.pos, Scl(Mul(cf.rot, muzComp), cf.scale));
                Mat3 muzRotW = Mul(cf.rot, muzRotComp);
                int muzR[3] = {};
                MatToRotator(muzRotW, muzR[0], muzR[1], muzR[2]);
                Vec3 mf = Nrm(muzRotW.col(0)), mr = Nrm(muzRotW.col(1)), mu = Nrm(muzRotW.col(2));
                g_liveMuzzleW[0].store(muzW.x, std::memory_order_relaxed);
                g_liveMuzzleW[1].store(muzW.y, std::memory_order_relaxed);
                g_liveMuzzleW[2].store(muzW.z, std::memory_order_relaxed);
                g_liveMuzzleRot[0].store(muzR[0], std::memory_order_relaxed);
                g_liveMuzzleRot[1].store(muzR[1], std::memory_order_relaxed);
                g_liveMuzzleRot[2].store(muzR[2], std::memory_order_relaxed);
                g_liveMuzzleAxes[0].store(mf.x, std::memory_order_relaxed);
                g_liveMuzzleAxes[1].store(mf.y, std::memory_order_relaxed);
                g_liveMuzzleAxes[2].store(mf.z, std::memory_order_relaxed);
                g_liveMuzzleAxes[3].store(mr.x, std::memory_order_relaxed);
                g_liveMuzzleAxes[4].store(mr.y, std::memory_order_relaxed);
                g_liveMuzzleAxes[5].store(mr.z, std::memory_order_relaxed);
                g_liveMuzzleAxes[6].store(mu.x, std::memory_order_relaxed);
                g_liveMuzzleAxes[7].store(mu.y, std::memory_order_relaxed);
                g_liveMuzzleAxes[8].store(mu.z, std::memory_order_relaxed);
                g_liveMuzzleAt.store(GetTickCount(), std::memory_order_relaxed);
                g_liveMuzzleOk.store(true, std::memory_order_release);
            } else {
                g_syncValid = false;
                if (!liveDrawRefresh && g_patchedSockWep) RestoreWeaponMuzzleSockets();
                if (!liveDrawRefresh && g_managedFxN > 0) RestoreWeaponAttachedFX();
                g_liveMuzzleOk.store(false, std::memory_order_release);
            }
            if (!liveDrawRefresh && !g_isBruticus && !lensHides && !putAway) {
                const float wsc = fminf(fmaxf(g_cfg.weaponScale, 0.25f), 2.0f);
                Vec3 minP = { -2.0f * wsc, -2.2f * wsc, -2.5f * wsc };
                Vec3 maxP = {  6.0f * wsc,  2.2f * wsc,  3.0f * wsc };
                const Mat3& aimT = curElbMap;
                const float pieceScale = wScale * fmaxf(cf.scale, 0.05f);
                for (int j = 0; j < g_gunPieceN; ++j) {
                    Vec3 gp = Scl(Mul(aimT, g_gunPiece[j].pos), pieceScale);
                    if (useAutoAlign) gp = Add(gp, s_appliedShift);
                    const float pad = fminf(fmaxf(3.2f * pieceScale, 1.8f), 6.5f);
                    minP.x = fminf(minP.x, gp.x - pad); maxP.x = fmaxf(maxP.x, gp.x + pad);
                    minP.y = fminf(minP.y, gp.y - pad); maxP.y = fmaxf(maxP.y, gp.y + pad);
                    minP.z = fminf(minP.z, gp.z - pad); maxP.z = fmaxf(maxP.z, gp.z + pad);
                }
                uintptr_t gComps[16];
                int ngc = GunMeshComps(weapon, gComps, 16);
                static int boundsOff = PropOffset("Engine.PrimitiveComponent.Bounds");
                if (ngc > 0 && boundsOff > 0) {
                    Vec3 wg = Add(cf.pos, Scl(Mul(cf.rot, grip), cf.scale));
                    Mat3 aw = Mul(cf.rot, ctrl);
                    for (int ci = 0; ci < ngc; ++ci) {
                        if (!gComps[ci] || !IsLiveObject(gComps[ci])) continue;
                        float bo[3] = {}, be[3] = {};
                        bool okb = true;
                        for (int k = 0; k < 3 && okb; ++k) {
                            uint32_t uo = ReadU32(gComps[ci] + boundsOff + k * 4, &okb);
                            uint32_t ue = ReadU32(gComps[ci] + boundsOff + 12 + k * 4, &okb);
                            memcpy(&bo[k], &uo, 4);
                            memcpy(&be[k], &ue, 4);
                        }
                        if (!okb || !isfinite(bo[0]) || !isfinite(be[0])) continue;
                        if (be[0] <= 0.1f || be[0] > 220.0f || be[1] > 220.0f || be[2] > 220.0f) continue;
                        Vec3 relC = Sub(Vec3{ bo[0], bo[1], bo[2] }, wg);
                        if (Len(relC) > 260.0f) continue;
                        // Slightly tighten AABB corners (0.86x) to cancel axis-aligned diagonal bloat on rotated weapons
                        for (int sx = -1; sx <= 1; sx += 2)
                            for (int sy = -1; sy <= 1; sy += 2)
                                for (int sz = -1; sz <= 1; sz += 2) {
                                    Vec3 wpt = Add(relC, Vec3{ sx * be[0] * 0.86f, sy * be[1] * 0.86f, sz * be[2] * 0.86f });
                                    float lx = Dot(wpt, aw.col(0)), ly = Dot(wpt, aw.col(1)), lz = Dot(wpt, aw.col(2));
                                    minP.x = fminf(minP.x, lx); maxP.x = fmaxf(maxP.x, lx);
                                    minP.y = fminf(minP.y, ly); maxP.y = fmaxf(maxP.y, ly);
                                    minP.z = fminf(minP.z, lz); maxP.z = fmaxf(maxP.z, lz);
                                }
                    }
                }
                WeaponCollider wc = {};
                wc.valid = true;
                wc.minX = fmaxf(fminf(minP.x, -0.04f * ws * wsc), -0.32f * ws * wsc);
                wc.maxX = fminf(fmaxf(maxP.x,  0.14f * ws * wsc),  1.05f * ws * wsc);
                wc.minY = fmaxf(fminf(minP.y, -0.030f * ws * wsc), -0.22f * ws * wsc);
                wc.maxY = fminf(fmaxf(maxP.y,  0.030f * ws * wsc),  0.22f * ws * wsc);
                wc.minZ = fmaxf(fminf(minP.z, -0.045f * ws * wsc), -0.26f * ws * wsc);
                wc.maxZ = fminf(fmaxf(maxP.z,  0.045f * ws * wsc),  0.28f * ws * wsc);
                wc.halfFwd  = wc.maxX;
                wc.halfBack = -wc.minX;
                wc.halfSide = 0.5f * (wc.maxY - wc.minY);
                wc.halfUp   = 0.5f * (wc.maxZ - wc.minZ);
                wc.localCenter[0] = 0.5f * (wc.minX + wc.maxX);
                wc.localCenter[1] = 0.5f * (wc.minY + wc.maxY);
                wc.localCenter[2] = 0.5f * (wc.minZ + wc.maxZ);
                AcquireSRWLockExclusive(&g_weaponColLock);
                g_weaponCol = wc;
                g_weaponColTick = GetTickCount();
                ReleaseSRWLockExclusive(&g_weaponColLock);
                static uint32_t colLoggedWep;
                static int colLoggedSide = -1;
                if (colLoggedWep != weapon || colLoggedSide != gunSide) {
                    colLoggedWep = weapon;
                    colLoggedSide = gunSide;
                    Log("body: 3D weapon collider (%08X): X[%.1f..%.1f] Y[%.1f..%.1f] Z[%.1f..%.1f] uu (center %.1f %.1f %.1f)",
                        weapon, wc.minX, wc.maxX, wc.minY, wc.maxY, wc.minZ, wc.maxZ,
                        wc.localCenter[0], wc.localCenter[1], wc.localCenter[2]);
                }
            } else if (!liveDrawRefresh) {
                AcquireSRWLockExclusive(&g_weaponColLock);
                g_weaponCol.valid = false;
                ReleaseSRWLockExclusive(&g_weaponColLock);
            }

            static uint32_t told;
            if (told != weapon) {
                told = weapon;
                Log("body: the gun's %d cloud pieces on the weapon bone, %.2f of their size", g_gunPieceN, wScale);
            }
        } else if (s == gunSide) {
            if (!liveDrawRefresh) {
                if (g_patchedSockWep) RestoreWeaponMuzzleSockets();
                if (g_managedFxN > 0) RestoreWeaponAttachedFX();
                g_liveMuzzleOk.store(false, std::memory_order_release);
            }
            // CRITICAL (Swindle / Empty Hand fix): when the weapon is holstered (putAway), weapon was zeroed so
            // gunHand == false — we MUST still collapse A.weapon and ALL _Cloud gun bones onto the elbow at g_hideScale
            // so ZERO weapon pieces or bone-attached FX ever pop back out over the empty hand!
            if (putAway && rawWeapon && !g_isBruticus && A.elbow >= 0) {
                TakeGunPieces(a, n, A.elbow, A.hand, A.weapon);
                if (A.weapon >= 0) {
                    const float* eb = a + A.elbow * 8;
                    a[A.weapon * 8 + 4] = eb[4]; a[A.weapon * 8 + 5] = eb[5]; a[A.weapon * 8 + 6] = eb[6];
                    a[A.weapon * 8 + 7] = g_hideScale;
                }
                Mat3 id = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
                PlaceGunPieces(a, A.elbow, id, { 0, 0, 0 }, 1.0f, true);
            }
            const bool grimSwordOut = g_isGrimlock && !WeaponsTRexForm() && g_grimSwordMorph > 0.25f;
            if ((WeaponsSwordDuel() || grimSwordOut) && !g_isBruticus) {
                // L09 Final Duel / Grimlock Energon Sword: attached directly to right hand bone without
                // TnArmAttachmentManager; export upright slim 3D blade collider for wall sliding!
                const float wsc = fminf(fmaxf(g_cfg.weaponScale, 0.25f), 2.0f);
                WeaponCollider wc = {};
                wc.valid = true;
                wc.minX = -0.08f * ws * wsc;
                wc.maxX = (grimSwordOut ? 0.86f : 0.72f) * ws * wsc;
                wc.minY = -0.07f * ws * wsc;
                wc.maxY =  0.07f * ws * wsc;
                wc.minZ = -0.08f * ws * wsc;
                wc.maxZ = (grimSwordOut ? 0.90f : 0.78f) * ws * wsc;
                wc.halfFwd  = wc.maxX;
                wc.halfBack = -wc.minX;
                wc.halfSide = 0.5f * (wc.maxY - wc.minY);
                wc.halfUp   = 0.5f * (wc.maxZ - wc.minZ);
                wc.localCenter[0] = 0.5f * (wc.minX + wc.maxX);
                wc.localCenter[1] = 0.5f * (wc.minY + wc.maxY);
                wc.localCenter[2] = 0.5f * (wc.minZ + wc.maxZ);
                AcquireSRWLockExclusive(&g_weaponColLock);
                g_weaponCol = wc;
                g_weaponColTick = GetTickCount();
                ReleaseSRWLockExclusive(&g_weaponColLock);
            } else if (!liveDrawRefresh) {
                AcquireSRWLockExclusive(&g_weaponColLock);
                g_weaponCol.valid = false;
                ReleaseSRWLockExclusive(&g_weaponColLock);
            }
        }
        if (!gunHand && g_cfg.fingerPoses) {   // (the gun hand keeps the game's fingers round the grip)
            float curl[4];
            VRFingerCurls(ctl, curl);
            float hNW[3] = {}, hCurl[4] = {}, hPad = 0.0f;
            if (PullHoldingProp(ctl)) {
                if (PullHeldHandPose(ctl, hNW, hCurl, hPad)) {
                    for (int k = 0; k < 4; k++) curl[k] = fmaxf(curl[k], hCurl[k]);
                } else {
                    for (int k = 0; k < 3; k++) curl[k] = fmaxf(curl[k], 0.72f);
                    curl[3] = fmaxf(curl[3], 0.50f);
                }
            } else if (wallConform && wallPressM > 0.004f) {
                // Half-Life: Alyx wall touch: splay fingers open flat onto the surface
                float open = fminf(wallPressM / 0.035f, 1.0f) * 0.92f;
                for (int k = 0; k < 4; k++) curl[k] *= (1.0f - open);
            }
            PoseFingers(a, n, s, curl);
        }
        // Export exact solved forearm bone axis (elbow -> wrist) & orthogonal dorsal cuff normal for zero-tilt wristwatch alignment
        {
            Vec3 elW = Add(cf.pos, Scl(Mul(cf.rot, V3(a + A.elbow * 8 + 4)), cf.scale));
            Vec3 haW = Add(cf.pos, Scl(Mul(cf.rot, V3(a + A.hand * 8 + 4)), cf.scale));
            Vec3 fa = Sub(haW, elW);
            float faLen = Len(fa);
            if (faLen > 8.0f && (ctl == 0 || ctl == 1)) {
                Vec3 faDir = Scl(fa, 1.0f / faLen);
                const float bSign = (s == 0) ? -1.0f : 1.0f;
                // Outward dorsal wrist normal matching free-hand wrist cuff, Gram-Schmidt orthogonalized to forearm axis
                Vec3 rawDorsal = Mul(cf.rot, Add(Scl(rawCtrl.col(1), bSign * 0.9578f), Scl(rawCtrl.col(2), 0.2873f)));
                Vec3 dN = Sub(rawDorsal, Scl(faDir, Dot(rawDorsal, faDir)));
                if (Len(dN) < 0.2f) dN = Mul(cf.rot, Scl(rawCtrl.col(1), bSign));
                dN = Nrm(dN);
                AcquireSRWLockExclusive(&g_weaponColLock);
                g_wristAxisW[ctl] = faDir;
                g_wristNormW[ctl] = dN;
                g_wristFrameTick[ctl] = GetTickCount();
                ReleaseSRWLockExclusive(&g_weaponColLock);
            }
        }
        g_lastArmCompScale = (cf.scale > 0.05f && cf.scale < 20.0f) ? cf.scale : 1.0f;
    }
    static bool logged;
    if (!liveDrawRefresh && !logged) { logged = true; Log("body: arms on the controllers (component scale %.2f)", cf.scale); }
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

static int BruticusRotorBone()
{
    static uintptr_t s_mesh = 0;
    static int s_bone = -1;
    if (!g_isBruticus) return -1;
    if (s_mesh != g_sk.mesh) { s_mesh = g_sk.mesh; s_bone = FindBone("L_ClavRobo01_XT"); }
    return s_bone;
}

// Separate the 4 spinning Vortex helicopter rotor blade bones (L_CloudA_PadRobo01, 02, 04, 05_XT) from
// Vortex's static shoulder armor pod (L_ClavRobo01_XT, Decepticon emblem) and tail fin (L_CloudA_PadRobo03_XT).
static bool BruticusBladeBones(int out[4])
{
    static uintptr_t s_mesh = 0;
    static int s_b[4] = { -1, -1, -1, -1 };
    static bool s_ok = false;
    if (!g_isBruticus) return false;
    if (s_mesh != g_sk.mesh) {
        s_mesh = g_sk.mesh;
        s_b[0] = FindBone("L_CloudA_PadRobo01_XT");
        s_b[1] = FindBone("L_CloudA_PadRobo02_XT");
        s_b[2] = FindBone("L_CloudA_PadRobo04_XT");
        s_b[3] = FindBone("L_CloudA_PadRobo05_XT");
        s_ok = (s_b[0] >= 0 && s_b[1] >= 0 && s_b[2] >= 0 && s_b[3] >= 0);
    }
    if (!s_ok) return false;
    for (int i = 0; i < 4; ++i) out[i] = s_b[i];
    return true;
}

static bool IsBruticusBladeBone(int bi, const int blades[4], bool hasBlades)
{
    if (!hasBlades) return false;
    return bi == blades[0] || bi == blades[1] || bi == blades[2] || bi == blades[3];
}

static bool IsBruticusHiddenShoulderBone(int i, const int blades[4], bool hasBlades)
{
    if (!g_isBruticus) return false;
    for (int s = 0; s < 2; ++s) {
        const int sh = g_arm[s].shoulder;
        const int el = g_arm[s].elbow;
        if (sh < 0 || el < 0) continue;
        const int top = (g_arm[s].clav >= 0 && IsUnder(sh, g_arm[s].clav)) ? g_arm[s].clav : sh;
        if (IsUnder(i, top) && !IsUnder(i, el) && !IsBruticusBladeBone(i, blades, hasBlades))
            return true;
    }
    return false;
}

static void HideBruticusShoulders(float* a, int n)
{
    if (!g_isBruticus || !a || n <= 0) return;
    int blades[4] = { -1, -1, -1, -1 };
    const bool hasBlades = BruticusBladeBones(blades);
    for (int s = 0; s < 2; ++s) {
        const int sh = g_arm[s].shoulder;
        const int el = g_arm[s].elbow;
        if (sh < 0 || el < 0 || el >= n) continue;
        const int top = (g_arm[s].clav >= 0 && IsUnder(sh, g_arm[s].clav)) ? g_arm[s].clav : sh;
        const Vec3 E = V3(a + el * 8 + 4);
        for (int i = top; i < n; ++i) {
            if (!IsUnder(i, top) || IsUnder(i, el) || IsBruticusBladeBone(i, blades, hasBlades)) continue;
            float* b = a + i * 8;
            b[4] = E.x; b[5] = E.y; b[6] = E.z;
            b[7] = g_hideScale;
        }
    }
}

static Vec3 g_brutShieldWorldPos = {};
static Mat3 g_brutShieldWorldRot = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static bool g_brutShieldWorldOk = false;

static volatile bool g_duelShieldShrink = false;

static bool DuelBlockAnimActive(uintptr_t robotComp, bool vrik3p = false)
{
    if (!robotComp || (!WeaponsSwordDuel() && !g_isGrimlock) || WeaponsTRexForm()) {
        g_duelShieldShrink = false;
        g_duelShieldComp = 0;
        g_grimShieldOk = false;
        g_grimShieldComp = 0;
        return false;
    }
    static int oBlkCtrl = -2, oBlocking = -1, oShieldMesh = -1, oAnimMesh = -1, oMesh = -1;
    static uint32_t mBlocking = 0;
    static uintptr_t smcCls = 0;
    uintptr_t form = ObjOuter(robotComp);
    if (!form) return false;
    if (oBlkCtrl == -2) {
        oBlkCtrl = PropOffset("TransGame.TnRobotForm._BlockController");
        if (oBlkCtrl < 0) oBlkCtrl = EngineFindPropOnClass(ObjClass(form), "BlockController", "ObjectProperty");
        oBlocking = PropOffset("TransGame.TnBlockController.Blocking", &mBlocking);
        oShieldMesh = PropOffset("TransGame.TnBlockController.ShieldMesh");
        oAnimMesh = PropOffset("HM_Engine.HmWeaponMesh.AnimatedMesh");
        oMesh = PropOffset("HM_Engine.HmAnimatedMesh.Mesh");
        smcCls = FindObject("Engine.SkeletalMeshComponent");
        Log("body: duel block tracker: _BlockController +%X, Blocking +%X/%X, ShieldMesh +%X, AnimMesh +%X, Mesh +%X",
            oBlkCtrl, oBlocking, mBlocking, oShieldMesh, oAnimMesh, oMesh);
    }
    if (oBlkCtrl <= 0 || oBlocking <= 0 || !mBlocking) return false;
    uintptr_t bc = ReadU32(form + oBlkCtrl);
    if (!bc || !IsObject(bc)) return false;
    bool blocking = (ReadU32(bc + oBlocking) & mBlocking) != 0;
    uintptr_t skelComp = 0;
    if (oShieldMesh > 0) {
        uintptr_t sm = ReadU32(bc + oShieldMesh);
        if (sm && IsObject(sm)) {
            if (smcCls && IsA(sm, smcCls)) {
                skelComp = sm;
            } else if (oAnimMesh > 0 && oMesh > 0) {
                uintptr_t am = ReadU32(sm + oAnimMesh);
                uintptr_t mc = (am && IsObject(am)) ? ReadU32(am + oMesh) : 0;
                if (mc && IsObject(mc) && (!smcCls || IsA(mc, smcCls))) skelComp = mc;
            }
        }
    }
    if (g_isGrimlock) {
        g_duelShieldShrink = false;
        g_duelShieldComp = 0;
        g_grimShieldComp = skelComp;
        g_grimShieldOk = (skelComp != 0);
        return blocking;
    }
    g_grimShieldOk = false;
    g_grimShieldComp = 0;
    if (skelComp) {
        static uintptr_t s_loggedComp = 0;
        if (skelComp != s_loggedComp) {
            s_loggedComp = skelComp;
            char p[180] = ""; ObjPath(skelComp, p, sizeof p);
            Log("body: duel 1P forearm energy shield SkeletalMeshComponent %08X (%s)", (unsigned)skelComp, p);
        }
    }
    g_duelShieldComp = skelComp;
    g_duelShieldShrink = false;
    return blocking;
}

// True radial-only anisotropic ArmWidth / UpperArmWidth via GPU skinning (FSkeletalMeshObjectGPUSkin::UpdateDynamicData_RenderThread):
// UE3 FBoneAtom has only a single scalar scale, so lowering ArmWidth in SizeLimbs opened gaps between forearm/upper-arm parts.
// Instead, SizeLimbs keeps SpaceBases at uniform 1.00 segment length while HookUpdateDynDataRT applies an exact radial pinch
// R = w*I + (1-w)*(ax*ax^T), t = o - R*o to each arm segment's FMatrix3x4 BoneMatrices right before GPU upload (zero gaps!).
static const uint32_t kUpdateDynDataRTRva = 0x410B90;
typedef void(__fastcall* PFN_UpdateDynDataRT)(void* meshObj, void* edx, void* dynData);
static PFN_UpdateDynDataRT g_origUpdateDynDataRT = nullptr;
static bool g_anisoHookOn = false;
static SRWLOCK g_anisoLock = SRWLOCK_INIT;

struct AnisoSeg {
    bool on;
    float R[3][3];
    float t[3];
    Vec3 origin;
    Vec3 axis;
    float width;
};
struct AnisoTarget {
    uintptr_t meshObj;
    bool isChild;
    uint32_t mapNum;
    int16_t parentMap[kMaxBones];
};
struct AnisoArmState {
    bool active;
    int boneCount;
    uint8_t boneSeg[kMaxBones]; // 0=none, 1=L upper, 2=L fore, 3=R upper, 4=R fore, 5=L thigh, 6=L shin, 7=R thigh, 8=R shin
    AnisoSeg seg[9];
    int targetN;
    AnisoTarget targets[32];
};
static AnisoArmState g_anisoArm = {};

struct AnisoAttEntry {
    uintptr_t comp;
    uintptr_t attOwner;
    int slotIdx;
    float origScale;
    Vec3 origRelLoc;
    bool hasRelLoc;
    bool logged;
};
static uintptr_t g_anisoAttRoot = 0;
static uintptr_t g_anisoAttDumpedRoot = 0;
static AnisoAttEntry g_anisoAtt[32] = {};
static int g_anisoAttN = 0;
static int g_anisoAttOff = -2, g_anisoAttCompOff = 0, g_anisoAttBoneOff = 4, g_anisoAttLocOff = 0x0C, g_anisoAttSz = 0x30;
static int g_anisoPrimScaleOff = -1, g_anisoUpdXformOff = 0x38;
static uint32_t g_anisoUpdXformMask = 0x04u;

static void EnsureAnisoAttOffsets()
{
    if (g_anisoAttOff != -2) return;
    g_anisoAttOff = PropOffset("Engine.SkeletalMeshComponent.Attachments");
    g_anisoPrimScaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
    uint32_t um = 0;
    int uo = PropOffset("Engine.ActorComponent.bNeedsUpdateTransform", &um);
    if (uo > 0 && um) { g_anisoUpdXformOff = uo; g_anisoUpdXformMask = um; }
    int co = PropOffset("Engine.SkeletalMeshComponent.Attachment.Component");
    int bo = PropOffset("Engine.SkeletalMeshComponent.Attachment.BoneName");
    int lo = PropOffset("Engine.SkeletalMeshComponent.Attachment.RelativeLocation");
    uintptr_t st = FindObject("Engine.SkeletalMeshComponent.Attachment");
    int sz = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
    if (co >= 0) g_anisoAttCompOff = co;
    if (bo >= 0) g_anisoAttBoneOff = bo;
    if (lo >= 0) g_anisoAttLocOff = lo;
    if (sz >= 0x20 && sz <= 0x60) g_anisoAttSz = sz;
    Log("body: anisotropic attachment offsets atts+%X sz=%X comp+%X bone+%X loc+%X scale+%X upd+%X/%X",
        g_anisoAttOff, g_anisoAttSz, g_anisoAttCompOff, g_anisoAttBoneOff, g_anisoAttLocOff,
        g_anisoPrimScaleOff, g_anisoUpdXformOff, g_anisoUpdXformMask);
}

// Shared helper: restore one anisotropic attachment entry (enforces Invariant #7)
static void RestoreAnisoAttEntry(const AnisoAttEntry& e)
{
    if (!e.comp || !IsLiveObject(e.comp)) return;
    if (g_anisoPrimScaleOff > 0) {
        float cur = 1.0f;
        if (ReadMem(e.comp + g_anisoPrimScaleOff, &cur, 4) && fabsf(cur - e.origScale) > 1e-4f) {
            WriteMemSafe(e.comp + g_anisoPrimScaleOff, &e.origScale, 4);
            if ((ReadU32(e.comp + 0x38) & 1u) != 0 && ReadU32(e.comp + 0x30) >= 0x10000u)
                *(volatile uint32_t*)(e.comp + g_anisoUpdXformOff) = ReadU32(e.comp + g_anisoUpdXformOff) | g_anisoUpdXformMask;
        }
    }
    if (e.hasRelLoc && e.attOwner && IsLiveObject(e.attOwner) && g_anisoAttOff > 0) {
        uintptr_t arr = ReadU32(e.attOwner + g_anisoAttOff);
        uint32_t num = (arr >= 0x10000u) ? ReadU32(e.attOwner + g_anisoAttOff + 4) : 0;
        uintptr_t foundSlot = 0;
        if (arr >= 0x10000u && e.slotIdx >= 0 && (uint32_t)e.slotIdx < num) {
            uintptr_t s0 = arr + (uint32_t)e.slotIdx * (uint32_t)g_anisoAttSz;
            if (ReadU32(s0 + g_anisoAttCompOff) == e.comp) foundSlot = s0;
        }
        if (!foundSlot && arr >= 0x10000u && num > 0 && num <= 128) {
            for (uint32_t si = 0; si < num; ++si) {
                uintptr_t s0 = arr + si * (uint32_t)g_anisoAttSz;
                if (ReadU32(s0 + g_anisoAttCompOff) == e.comp) { foundSlot = s0; break; }
            }
        }
        if (foundSlot) {
            float loc3[3] = { e.origRelLoc.x, e.origRelLoc.y, e.origRelLoc.z };
            WriteMemSafe(foundSlot + g_anisoAttLocOff, loc3, 12);
            if ((ReadU32(e.attOwner + 0x38) & 1u) != 0 && ReadU32(e.attOwner + 0x30) >= 0x10000u)
                *(volatile uint32_t*)(e.attOwner + g_anisoUpdXformOff) = ReadU32(e.attOwner + g_anisoUpdXformOff) | g_anisoUpdXformMask;
        }
    }
}

static void RestoreAnisoAttachedArmComps()
{
    if (g_anisoAttN <= 0) { g_anisoAttRoot = 0; return; }
    for (int i = 0; i < g_anisoAttN; ++i) RestoreAnisoAttEntry(g_anisoAtt[i]);
    g_anisoAttN = 0;
    g_anisoAttRoot = 0;
}

static void ApplyAnisoToAttachedArmComps(uintptr_t rootComp, const float* a, int n,
                                         const uint8_t* boneSeg, const AnisoSeg segs[9])
{
    EnsureAnisoAttOffsets();
    if (!rootComp || !IsLiveObject(rootComp) || !a || n <= 0 || g_anisoPrimScaleOff <= 0) {
        RestoreAnisoAttachedArmComps();
        return;
    }
    if (g_anisoAttRoot && g_anisoAttRoot != rootComp) RestoreAnisoAttachedArmComps();
    static uintptr_t smcCls = 0, statCls = 0, wepCls = 0, hmWepCls = 0, hmWepMeshCls = 0;
    if (!smcCls) smcCls = FindObject("Engine.SkeletalMeshComponent");
    if (!statCls) statCls = FindObject("Engine.StaticMeshComponent");
    if (!wepCls) wepCls = FindObject("TransGame.TnWeapon");
    if (!hmWepCls) hmWepCls = FindObject("HM_Engine.HmWeapon");
    if (!hmWepMeshCls) hmWepMeshCls = FindObject("HM_Engine.HmWeaponMesh");
    uintptr_t wepMods[16] = {};
    const int wepModN = g_poseWeapon ? CollectWeaponModComps(g_poseWeapon, wepMods, 16) : 0;
    static int oInitA = 0, oAam = -1, oLAtt = -1, oRAtt = -1, oMeshes = -1, oMeshAtt = -1;
    static int oSkelMesh = -1, oSockets = -1, oSockName = -1, oSockBone = -1;
    if (!oInitA) {
        oInitA = 1;
        oAam = PropOffset("TransGame.TnRobotForm._ArmAttachmentManager");
        oLAtt = PropOffset("TransGame.TnArmAttachmentManager._LeftArmAttachments");
        oRAtt = PropOffset("TransGame.TnArmAttachmentManager._RightArmAttachments");
        oMeshes = PropOffset("TransGame.TnArmAttachmentManager.TnArmAttachmentContainer.Meshes");
        oMeshAtt = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
        oSkelMesh = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
        oSockets = PropOffset("Engine.SkeletalMesh.Sockets");
        oSockName = PropOffset("Engine.SkeletalMeshSocket.SocketName");
        oSockBone = PropOffset("Engine.SkeletalMeshSocket.BoneName");
    }

    uintptr_t form = ObjOuter(rootComp);
    uintptr_t aam = (form && IsLiveObject(form) && oAam > 0) ? ReadU32(form + oAam) : 0;

    auto resolveBoneOrSocket = [&](const char* bName) -> int {
        if (!bName || !*bName) return -1;
        for (int k = 0; k < g_sk.n && k < n; ++k) {
            if (!_stricmp(g_sk.name[k], bName)) return k;
        }
        if (oSkelMesh > 0 && oSockets > 0 && oSockName >= 0 && oSockBone >= 0) {
            uintptr_t skel = ReadU32(rootComp + oSkelMesh);
            if (skel && IsLiveObject(skel)) {
                uintptr_t sd = ReadU32(skel + oSockets);
                uint32_t sn = ReadU32(skel + oSockets + 4);
                for (uint32_t si = 0; sd >= 0x10000u && si < sn && si < 64; ++si) {
                    uintptr_t sk = ReadU32(sd + si * 4u);
                    char sNm[64] = "", sbNm[64] = "";
                    if (sk && IsLiveObject(sk) && FNameStr(ReadU32(sk + oSockName), sNm, sizeof sNm) && !_stricmp(sNm, bName)) {
                        if (FNameStr(ReadU32(sk + oSockBone), sbNm, sizeof sbNm)) {
                            for (int k = 0; k < g_sk.n && k < n; ++k) {
                                if (!_stricmp(g_sk.name[k], sbNm)) return k;
                            }
                        }
                    }
                }
            }
        }
        return -1;
    };

    // One-time diagnostic dump per rootComp so we see every StaticMeshComponent & Attachment
    if (g_anisoAttDumpedRoot != rootComp) {
        g_anisoAttDumpedRoot = rootComp;
        char dBuf[1024] = "";
        int dLen = 0;
        int statCnt = 0;
        auto appendComp = [&](const char* tag, uintptr_t c, const char* bn) {
            if (!c || !IsLiveObject(c)) return;
            if (!(statCls && IsA(c, statCls))) return;
            statCnt++;
            if (dLen >= (int)sizeof(dBuf) - 128) return;
            char cn[48] = "?";
            ObjName(c, cn, sizeof cn);
            int w = _snprintf_s(dBuf + dLen, sizeof(dBuf) - dLen, _TRUNCATE, "%s%s:%s(%s)",
                dLen > 0 ? ", " : "", tag, cn, bn ? bn : "-");
            if (w > 0) dLen += w;
        };
        if (aam && IsLiveObject(aam) && oMeshes >= 0) {
            int sOffs[2] = { oLAtt, oRAtt };
            const char* tags[2] = { "LArm", "RArm" };
            for (int si = 0; si < 2; ++si) {
                if (sOffs[si] <= 0) continue;
                uintptr_t arr = ReadU32(aam + sOffs[si] + oMeshes);
                uint32_t num = ReadU32(aam + sOffs[si] + oMeshes + 4);
                for (uint32_t i = 0; arr >= 0x10000u && i < num && i < 16; ++i)
                    appendComp(tags[si], ReadU32(arr + i * 4u), nullptr);
            }
        }
        if (form && IsLiveObject(form) && oMeshAtt > 0) {
            uintptr_t arr = ReadU32(form + oMeshAtt);
            uint32_t num = ReadU32(form + oMeshAtt + 4);
            for (uint32_t i = 0; arr >= 0x10000u && i < num && i < 64; ++i)
                appendComp("MAtt", ReadU32(arr + i * 4u), nullptr);
        }
        uint32_t rNum = (g_anisoAttOff > 0) ? ReadU32(rootComp + g_anisoAttOff + 4) : 0;
        uintptr_t rArr = (g_anisoAttOff > 0) ? ReadU32(rootComp + g_anisoAttOff) : 0;
        for (uint32_t si = 0; rArr >= 0x10000u && si < rNum && si < 64; ++si) {
            uintptr_t slot = rArr + si * (uint32_t)g_anisoAttSz;
            char bn[48] = "?";
            FNameStr(ReadU32(slot + g_anisoAttBoneOff), bn, sizeof bn);
            appendComp("RAtt", ReadU32(slot + g_anisoAttCompOff), bn);
        }
        Log("body: arm StaticMesh dump (rootAtts=%u, statCount=%d): %s", rNum, statCnt, dBuf[0] ? dBuf : "none");
    }

    bool seen[32] = {};
    g_anisoAttRoot = rootComp;

    auto applyScaleToComp = [&](uintptr_t comp, uintptr_t attOwner, int slotIdx, int bi, uint8_t sg, const char* tagName) {
        if (!comp || !IsLiveObject(comp) || sg < 1 || sg > 8 || !segs[sg].on) return;
        int ci = -1;
        for (int k = 0; k < g_anisoAttN; ++k) {
            if (g_anisoAtt[k].comp == comp) { ci = k; break; }
        }
        if (ci < 0) {
            if (g_anisoAttN >= 32) return;
            ci = g_anisoAttN++;
            AnisoAttEntry& ne = g_anisoAtt[ci];
            ne = {};
            ne.comp = comp;
            ne.attOwner = attOwner;
            ne.slotIdx = slotIdx;
            float sc = 1.0f;
            if (!ReadMem(comp + g_anisoPrimScaleOff, &sc, 4) || !isfinite(sc) || sc <= 0.01f) sc = 1.0f;
            ne.origScale = sc;
            if (attOwner && slotIdx >= 0 && g_anisoAttOff > 0) {
                uintptr_t arr = ReadU32(attOwner + g_anisoAttOff);
                uint32_t num = ReadU32(attOwner + g_anisoAttOff + 4);
                if (arr >= 0x10000u && (uint32_t)slotIdx < num) {
                    float rl[3] = {};
                    ReadMem(arr + (uint32_t)slotIdx * (uint32_t)g_anisoAttSz + g_anisoAttLocOff, rl, 12);
                    ne.origRelLoc = { rl[0], rl[1], rl[2] };
                    ne.hasRelLoc = true;
                }
            }
        }
        seen[ci] = true;
        AnisoAttEntry& e = g_anisoAtt[ci];
        if (attOwner && slotIdx >= 0) { e.attOwner = attOwner; e.slotIdx = slotIdx; }
        const AnisoSeg& seg = segs[sg];
        float wantScale = e.origScale * seg.width;
        float curScale = 1.0f;
        ReadMem(comp + g_anisoPrimScaleOff, &curScale, 4);
        if (fabsf(curScale - wantScale) > 1e-4f) {
            WriteMemSafe(comp + g_anisoPrimScaleOff, &wantScale, 4);
            if (ReadU32(comp + 0x38) & 1u)
                *(volatile uint32_t*)(comp + g_anisoUpdXformOff) = ReadU32(comp + g_anisoUpdXformOff) | g_anisoUpdXformMask;
        }
        float relShift = 0.0f;
        if (e.hasRelLoc && e.attOwner && e.slotIdx >= 0 && bi >= 0 && bi < n && g_anisoAttOff > 0) {
            uintptr_t arr = ReadU32(e.attOwner + g_anisoAttOff);
            uint32_t num = ReadU32(e.attOwner + g_anisoAttOff + 4);
            if (arr >= 0x10000u && (uint32_t)e.slotIdx < num) {
                uintptr_t slot = arr + (uint32_t)e.slotIdx * (uint32_t)g_anisoAttSz;
                if (ReadU32(slot + g_anisoAttCompOff) == comp) {
                    Vec3 bp = V3(a + bi * 8 + 4);
                    Mat3 br = BoneRot(a + bi * 8);
                    Vec3 attComp = Add(bp, Mul(br, e.origRelLoc));
                    Vec3 d = Sub(attComp, seg.origin);
                    Vec3 dPerp = Sub(d, Scl(seg.axis, Dot(d, seg.axis)));
                    Vec3 attPinched = Sub(attComp, Scl(dPerp, 1.0f - seg.width));
                    Vec3 newRel = Mul(Tr(br), Sub(attPinched, bp));
                    float newRl[3] = { newRel.x, newRel.y, newRel.z };
                    WriteMemSafe(slot + g_anisoAttLocOff, newRl, 12);
                    relShift = Len(Sub(newRel, e.origRelLoc));
                    if (relShift > 1e-3f) SafeMarkNeedsUpdateTransform(e.attOwner, g_anisoUpdXformOff, g_anisoUpdXformMask);
                }
            }
        }
        if (!e.logged) {
            e.logged = true;
            char cn[64] = "?";
            ObjName(comp, cn, sizeof cn);
            Log("body: anisotropic arm attachment %s (%s) scaled x%.2f (relOff shifted %.1f uu)",
                cn, tagName ? tagName : "?", seg.width, relShift);
        }
    };

    auto scanAttachmentsOf = [&](uintptr_t skelComp, uint8_t fallbackSeg) {
        if (!skelComp || !IsLiveObject(skelComp) || g_anisoAttOff <= 0) return;
        uintptr_t arr = ReadU32(skelComp + g_anisoAttOff);
        uint32_t num = ReadU32(skelComp + g_anisoAttOff + 4);
        if (arr < 0x10000u || num == 0 || num > 128) return;
        for (uint32_t si = 0; si < num; ++si) {
            uintptr_t slot = arr + si * (uint32_t)g_anisoAttSz;
            uintptr_t comp = ReadU32(slot + g_anisoAttCompOff);
            if (!comp || comp == rootComp || comp == skelComp || !IsLiveObject(comp)) continue;
            bool isStat = statCls && IsA(comp, statCls);
            bool isSkel = smcCls && IsA(comp, smcCls);
            if (!isStat && !isSkel) continue;
            if (isSkel && ReadU32(comp + 0x298) == rootComp && (ReadU32(comp + 0x1F4) & 0x100u)) continue;
            uintptr_t outer = ObjOuter(comp);
            if (outer && IsLiveObject(outer) &&
                ((wepCls && IsA(outer, wepCls)) || (hmWepCls && IsA(outer, hmWepCls)) || (hmWepMeshCls && IsA(outer, hmWepMeshCls)))) continue;
            bool isWepMod = false;
            for (int wm = 0; wm < wepModN; ++wm) if (wepMods[wm] == comp) { isWepMod = true; break; }
            if (isWepMod) continue;

            uint32_t bFn = ReadU32(slot + g_anisoAttBoneOff);
            char bName[64] = "";
            FNameStr(bFn, bName, sizeof bName);
            // NEVER scale or shift attachments mounted on weapon-transform *_Cloud* bones (e.g. upgraded Riot Cannon mods)!
            if (strstr(bName, "_Cloud") != nullptr) continue;
            int bi = resolveBoneOrSocket(bName);
            if (bi >= 0 && bi < kMaxBones && g_gunBone[bi]) continue;
            uint8_t sg = (bi >= 0 && bi < kMaxBones) ? boneSeg[bi] : fallbackSeg;
            if (sg >= 1 && sg <= 8 && segs[sg].on) {
                applyScaleToComp(comp, skelComp, (int)si, bi, sg, bName[0] ? bName : "att");
            }
        }
    };

    // 1) Scan rootComp->Attachments
    scanAttachmentsOf(rootComp, 0);

    // 2) Explicitly scale StaticMeshComponents & nested Attachments in _LeftArmAttachments / _RightArmAttachments
    if (aam && IsLiveObject(aam) && oMeshes >= 0) {
        int sOffs[2] = { oLAtt, oRAtt };
        uint8_t foreSegs[2] = { 2, 4 };
        const char* tags[2] = { "LArmMesh", "RArmMesh" };
        for (int s = 0; s < 2; ++s) {
            if (sOffs[s] <= 0) continue;
            uintptr_t arr = ReadU32(aam + sOffs[s] + oMeshes);
            uint32_t num = ReadU32(aam + sOffs[s] + oMeshes + 4);
            for (uint32_t i = 0; arr >= 0x10000u && i < num && i < 16; ++i) {
                uintptr_t c = ReadU32(arr + i * 4u);
                if (!c || !IsLiveObject(c)) continue;
                if (statCls && IsA(c, statCls)) {
                    applyScaleToComp(c, 0, -1, -1, foreSegs[s], tags[s]);
                } else if (smcCls && IsA(c, smcCls)) {
                    scanAttachmentsOf(c, foreSegs[s]);
                }
            }
        }
    }

    int wr = 0;
    for (int i = 0; i < g_anisoAttN; ++i) {
        if (seen[i]) {
            if (wr != i) g_anisoAtt[wr] = g_anisoAtt[i];
            wr++;
            continue;
        }
        RestoreAnisoAttEntry(g_anisoAtt[i]);
    }
    g_anisoAttN = wr;
}

static std::atomic<bool> g_anisoActive{ false };
static void ClearAnisoArmState()
{
    RestoreAnisoAttachedArmComps();
    AcquireSRWLockExclusive(&g_anisoLock);
    g_anisoArm.active = false;
    g_anisoActive.store(false, std::memory_order_relaxed);
    g_anisoArm.targetN = 0;
    ReleaseSRWLockExclusive(&g_anisoLock);
}

static AnisoSeg MakeRadialPinchSeg(Vec3 origin, Vec3 axis, float width)
{
    AnisoSeg s = {};
    float w = fminf(fmaxf(width, 0.15f), 1.50f);
    if (fabsf(w - 1.0f) < 1e-3f) return s;
    Vec3 ax = Nrm(axis);
    if (Len(ax) < 0.5f) return s;
    s.on = true;
    s.origin = origin;
    s.axis = ax;
    s.width = w;
    const float k = 1.0f - w;
    const float a[3] = { ax.x, ax.y, ax.z };
    const float o[3] = { origin.x, origin.y, origin.z };
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            s.R[r][c] = (r == c ? w : 0.0f) + k * a[r] * a[c];
        }
        s.t[r] = o[r] - (s.R[r][0] * o[0] + s.R[r][1] * o[1] + s.R[r][2] * o[2]);
    }
    return s;
}

static void PatchVfBoneMatricesSafe(uintptr_t vf, const AnisoTarget& tgt, uint16_t* boneMap, int bmNum, const AnisoArmState& snap)
{
    if (!vf || vf < 0x10000u) return;
    float* mats = *(float**)(vf + 0x14C);
    int matNum = *(int*)(vf + 0x150);
    if (!mats || (uintptr_t)mats < 0x10000u || matNum <= 0 || matNum > 256) return;
    int lim = bmNum < matNum ? bmNum : matNum;
    for (int j = 0; j < lim; ++j) {
        uint16_t lb = boneMap[j];
        int rb = tgt.isChild ? ((lb < tgt.mapNum) ? (int)tgt.parentMap[lb] : -1) : (int)lb;
        if (rb < 0 || rb >= snap.boneCount) continue;
        uint8_t sg = snap.boneSeg[rb];
        if (sg < 1 || sg > 8 || !snap.seg[sg].on) continue;
        const AnisoSeg& seg = snap.seg[sg];
        float* m = mats + j * 12;
        float src[12];
        memcpy(src, m, sizeof src);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                m[r * 4 + c] = seg.R[r][0] * src[c] + seg.R[r][1] * src[4 + c] + seg.R[r][2] * src[8 + c];
            }
            m[r * 4 + 3] = seg.R[r][0] * src[3] + seg.R[r][1] * src[7] + seg.R[r][2] * src[11] + seg.t[r];
        }
    }
}

static int ApplyAnisoToMeshObjSafe(uintptr_t meshObj, void* dynData, const AnisoTarget& tgt, const AnisoArmState& snap)
{
    int chunksApplied = 0;
    __try {
        uintptr_t skelMesh = *(uintptr_t*)(meshObj + 0x24);
        int lodIdx = *(int*)((uintptr_t)dynData + 0x10);
        if (skelMesh < 0x10000u || lodIdx < 0 || lodIdx > 16) return 0;
        uintptr_t lodModelsData = *(uintptr_t*)(skelMesh + 0x78);
        int lodModelsNum = *(int*)(skelMesh + 0x7C);
        if (lodModelsData < 0x10000u || lodIdx >= lodModelsNum) return 0;
        uintptr_t lodModel = *(uintptr_t*)(lodModelsData + (uint32_t)lodIdx * 4u);
        uintptr_t lodsData = *(uintptr_t*)(meshObj + 0x34);
        int lodsNum = *(int*)(meshObj + 0x38);
        if (lodModel < 0x10000u || lodsData < 0x10000u || lodIdx >= lodsNum) return 0;
        uintptr_t chunkData = *(uintptr_t*)(lodModel + 0x0C);
        int chunkNum = *(int*)(lodModel + 0x10);
        if (chunkData < 0x10000u || chunkNum <= 0 || chunkNum > 32) return 0;
        uintptr_t lodData = lodsData + (uintptr_t)lodIdx * 0x74u;
        bool hasMorphs = (*(int*)((uintptr_t)dynData + 0x20) > 0);
        uintptr_t vfArr = *(uintptr_t*)(lodData + (hasMorphs ? 0x54u : 0x30u));
        int vfNum = *(int*)(lodData + (hasMorphs ? 0x58u : 0x34u));
        uintptr_t dvfArr = *(uintptr_t*)(lodData + 0x3Cu);
        int dvfNum = *(int*)(lodData + 0x40u);
        for (int c = 0; c < chunkNum; ++c) {
            uintptr_t chunk = chunkData + (uintptr_t)c * 0x38u;
            uint16_t* boneMap = *(uint16_t**)(chunk + 0x1Cu);
            int bmNum = *(int*)(chunk + 0x20u);
            if (!boneMap || (uintptr_t)boneMap < 0x10000u || bmNum <= 0 || bmNum > 256) continue;
            if (vfArr >= 0x10000u && c < vfNum) {
                uintptr_t vf = *(uintptr_t*)(vfArr + (uint32_t)c * 4u);
                PatchVfBoneMatricesSafe(vf, tgt, boneMap, bmNum, snap);
                if (dvfArr >= 0x10000u && c < dvfNum) {
                    uintptr_t dvf = *(uintptr_t*)(dvfArr + (uint32_t)c * 4u);
                    if (dvf && dvf != vf) PatchVfBoneMatricesSafe(dvf, tgt, boneMap, bmNum, snap);
                }
                chunksApplied++;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return chunksApplied;
}

static void __fastcall HookUpdateDynDataRT(void* meshObj, void* edx, void* dynData)
{
    g_origUpdateDynDataRT(meshObj, edx, dynData);
    if (!meshObj || !dynData || !g_anisoActive.load(std::memory_order_relaxed)) return;
    AnisoTarget matched;
    AnisoArmState snap;
    bool found = false;
    AcquireSRWLockShared(&g_anisoLock);
    if (g_anisoArm.active) {
        for (int i = 0; i < g_anisoArm.targetN; ++i) {
            if (g_anisoArm.targets[i].meshObj == (uintptr_t)meshObj) {
                matched = g_anisoArm.targets[i];
                snap.active = true;
                snap.boneCount = g_anisoArm.boneCount;
                if (snap.boneCount > 0 && snap.boneCount <= kMaxBones)
                    memcpy(snap.boneSeg, g_anisoArm.boneSeg, (size_t)snap.boneCount);
                memcpy(snap.seg, g_anisoArm.seg, sizeof snap.seg);
                found = true;
                break;
            }
        }
    }
    ReleaseSRWLockShared(&g_anisoLock);
    if (!found) return;
    int ch = ApplyAnisoToMeshObjSafe((uintptr_t)meshObj, dynData, matched, snap);
    static bool s_loggedPinch = false;
    if (ch > 0 && !s_loggedPinch) {
        s_loggedPinch = true;
        Log("body: anisotropic ArmWidth GPU skinning active (chunks=%d, bones=%d)", ch, snap.boneCount);
    }
}

static void RegisterAnisoChildComp(uintptr_t c, uintptr_t rootComp, AnisoArmState& st, uintptr_t smcCls)
{
    if (!c || c == rootComp || st.targetN >= 32 || !IsLiveObject(c)) return;
    if (!smcCls || !IsA(c, smcCls)) return;
    if (ReadU32(c + 0x298) != rootComp || !(ReadU32(c + 0x1F4) & 0x100u)) return;
    uintptr_t mObj = ReadU32(c + 0x264);
    if (mObj < 0x10000u) return;
    for (int k = 0; k < st.targetN; ++k) if (st.targets[k].meshObj == mObj) return;
    AnisoTarget& tgt = st.targets[st.targetN++];
    tgt.meshObj = mObj;
    tgt.isChild = true;
    uintptr_t pbmData = ReadU32(c + 0x2A0);
    uint32_t pbmNum = ReadU32(c + 0x2A4);
    if (pbmData >= 0x10000u && pbmNum > 0 && pbmNum <= (uint32_t)kMaxBones) {
        tgt.mapNum = pbmNum;
        for (uint32_t i = 0; i < pbmNum; ++i) {
            int pb = (int)ReadU32(pbmData + i * 4u);
            tgt.parentMap[i] = (pb >= 0 && pb < kMaxBones) ? (int16_t)pb : -1;
        }
    } else {
        tgt.mapNum = 0;
    }
}

static float SampleForearmRadiusSafe(uintptr_t skelMesh, const Vec3& elRef, const Vec3& haRef, int& outSamples)
{
    outSamples = 0;
    if (!skelMesh || !IsLiveObject(skelMesh)) return 0.0f;
    // USkeletalMesh -> LODModels (TIndirectArray<FStaticLODModel> at +0x78 data, +0x7C num) -> LODModels[0] -> VertexBufferGPUSkin (+0x98 data, +0x9C num, +0xA0 stride)
    uintptr_t lodData = ReadU32(skelMesh + 0x78);
    uint32_t lodNum = ReadU32(skelMesh + 0x7C);
    if (lodData < 0x10000u || lodNum == 0 || lodNum > 16u) return 0.0f;
    uintptr_t lodModel = ReadU32(lodData);
    if (lodModel < 0x10000u) return 0.0f;
    uintptr_t vbData = ReadU32(lodModel + 0x98);
    uint32_t vbNum = ReadU32(lodModel + 0x9C);
    uint32_t vbStride = ReadU32(lodModel + 0xA0);
    if (vbData < 0x10000u || vbNum < 16u || vbNum > 200000u || vbStride < 12u || vbStride > 128u) return 0.0f;

    Vec3 fa = Sub(haRef, elRef);
    float faLen = Len(fa);
    if (faLen < 4.0f) return 0.0f;
    Vec3 faDir = Scl(fa, 1.0f / faLen);
    float tMin = faLen * 0.22f;
    float tMax = faLen * 0.90f;
    float maxR = fmaxf(faLen * 0.85f, 18.0f);

    static const uint32_t kCandPosOff[] = { 16u, 0u, 20u, 24u, 12u };
    uint32_t posOff = 16u;
    bool foundOff = false;
    uint32_t probeStep = (vbNum > 256u) ? (vbNum / 256u) : 1u;
    for (uint32_t ci = 0; ci < 5u; ++ci) {
        uint32_t off = kCandPosOff[ci];
        if (off + 12u > vbStride) continue;
        int valid = 0, total = 0;
        for (uint32_t vi = 0; vi < vbNum && total < 64; vi += probeStep) {
            float fp[3] = {};
            if (ReadMem(vbData + vi * vbStride + off, fp, 12)) {
                float x = fp[0], y = fp[1], z = fp[2];
                ++total;
                if (isfinite(x) && isfinite(y) && isfinite(z) &&
                    fabsf(x) < 2500.0f && fabsf(y) < 2500.0f && fabsf(z) < 2500.0f &&
                    (x != 0.0f || y != 0.0f || z != 0.0f)) {
                    ++valid;
                }
            }
        }
        if (total >= 8 && valid * 4 >= total * 3) {
            posOff = off;
            foundOff = true;
            break;
        }
    }
    if (!foundOff) return 0.0f;

    float radii[512];
    int nR = 0;
    uint32_t step = (vbNum > 2048u) ? (vbNum / 2048u) : 1u;
    for (uint32_t vi = 0; vi < vbNum && nR < 512; vi += step) {
        float fp[3] = {};
        if (!ReadMem(vbData + vi * vbStride + posOff, fp, 12)) continue;
        Vec3 p = { fp[0], fp[1], fp[2] };
        if (!isfinite(p.x) || !isfinite(p.y) || !isfinite(p.z)) continue;
        Vec3 d = Sub(p, elRef);
        float t = Dot(d, faDir);
        if (t < tMin || t > tMax) continue;
        Vec3 perp = Sub(d, Scl(faDir, t));
        float r = Len(perp);
        if (r > 1.0f && r < maxR) {
            radii[nR++] = r;
        }
    }
    if (nR < 8) return 0.0f;
    int idx = (nR * 85) / 100;
    if (idx >= nR) idx = nR - 1;
    std::nth_element(radii, radii + idx, radii + nR);
    outSamples = nR;
    return radii[idx];
}

static void UpdateWristForearmFit(int s, const Arm& A, const Vec3& elPos, const Vec3& haPos, float fLenS, float resForePinch)
{
    if (s < 0 || s > 1 || !A.bindOk || A.l2Ref < 1.0f) return;
    static uintptr_t s_lastMesh[2] = {};
    static float s_rawForearmR[2] = {};
    static int s_lastSamples[2] = {};
    uintptr_t meshObj = g_sk.mesh;
    if (meshObj && meshObj != s_lastMesh[s]) {
        s_lastMesh[s] = meshObj;
        int samples = 0;
        Vec3 elB = elPos, haB = haPos;
        Mat3 rTmp = {};
        if (A.elbow >= 0 && A.hand >= 0) {
            BindPose(A.elbow, rTmp, elB);
            BindPose(A.hand, rTmp, haB);
        }
        float r = SampleForearmRadiusSafe(meshObj, elB, haB, samples);
        s_rawForearmR[s] = r;
        s_lastSamples[s] = samples;
    }
    float ws = (g_cfg.worldScale > 1.0f) ? g_cfg.worldScale : 100.0f;
    if (s_rawForearmR[s] > 1.0f) {
        float liveR = s_rawForearmR[s] * fLenS * resForePinch * g_lastArmCompScale;
        float offM = liveR / ws + 0.018f;
        if (offM < 0.036f) offM = 0.036f;
        if (offM > 0.135f) offM = 0.135f;
        g_wristSurfOffM[s] = offM;
        static DWORD s_fitLogTick[2] = {};
        DWORD now = GetTickCount();
        if (now - s_fitLogTick[s] > 5000u) {
            s_fitLogTick[s] = now;
            Log("body: wrist HUD forearm fit[%c] samples=%d rawR=%.2f liveR=%.2f off=%.3fm",
                s ? 'R' : 'L', s_lastSamples[s], s_rawForearmR[s], liveR, offM);
        }
    }
}

static void UpdateAnisoTargets(uintptr_t rootComp)
{
    static uintptr_t s_anisoCacheRoot = 0, s_anisoCacheMesh = 0, s_anisoCacheWep = 0;
    static DWORD     s_anisoCacheTick = 0;
    if (!g_anisoHookOn || !rootComp || !IsLiveObject(rootComp)) {
        s_anisoCacheRoot = 0;
        ClearAnisoArmState();
        return;
    }
    static int oInit = 0, oMeshAtt = -1, oAam = -1, oLAtt = -1, oRAtt = -1, oMeshes = -1;
    static uintptr_t smcCls = 0;
    if (!oInit) {
        oInit = 1;
        oMeshAtt = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
        oAam = PropOffset("TransGame.TnRobotForm._ArmAttachmentManager");
        oLAtt = PropOffset("TransGame.TnArmAttachmentManager._LeftArmAttachments");
        oRAtt = PropOffset("TransGame.TnArmAttachmentManager._RightArmAttachments");
        oMeshes = PropOffset("TransGame.TnArmAttachmentManager.TnArmAttachmentContainer.Meshes");
    }
    if (!smcCls) smcCls = FindObject("Engine.SkeletalMeshComponent");
    uintptr_t rootMeshObj = ReadU32(rootComp + 0x264);
    const DWORD nowAniso = GetTickCount();
    if (rootComp == s_anisoCacheRoot && rootMeshObj == s_anisoCacheMesh &&
        g_poseWeapon == s_anisoCacheWep && (nowAniso - s_anisoCacheTick) < 350u) {
        return;
    }
    s_anisoCacheRoot = rootComp;
    s_anisoCacheMesh = rootMeshObj;
    s_anisoCacheWep  = g_poseWeapon;
    s_anisoCacheTick = nowAniso;
    AnisoArmState tmp = {};
    if (rootMeshObj >= 0x10000u) {
        tmp.targets[tmp.targetN++] = { rootMeshObj, false, 0, {} };
    }
    uintptr_t form = ObjOuter(rootComp);
    if (form && IsLiveObject(form)) {
        uintptr_t aam = (oAam > 0) ? ReadU32(form + oAam) : 0;
        if (aam && IsLiveObject(aam) && oMeshes >= 0) {
            int sOffs[2] = { oLAtt, oRAtt };
            for (int so : sOffs) {
                if (so <= 0) continue;
                uintptr_t arr = ReadU32(aam + so + oMeshes);
                uint32_t num = ReadU32(aam + so + oMeshes + 4);
                if (arr >= 0x10000u && num > 0 && num <= 16) {
                    for (uint32_t i = 0; i < num; ++i) RegisterAnisoChildComp(ReadU32(arr + i * 4u), rootComp, tmp, smcCls);
                }
            }
        }
        if (g_poseWeapon) {
            uintptr_t gComps[16] = {};
            int ng = GunMeshComps(g_poseWeapon, gComps, 16);
            for (int i = 0; i < ng; ++i) RegisterAnisoChildComp(gComps[i], rootComp, tmp, smcCls);
        }
        if (oMeshAtt > 0) {
            uintptr_t arr = ReadU32(form + oMeshAtt);
            uint32_t num = ReadU32(form + oMeshAtt + 4);
            if (arr >= 0x10000u && num > 0 && num <= 64) {
                for (uint32_t i = 0; i < num; ++i) RegisterAnisoChildComp(ReadU32(arr + i * 4u), rootComp, tmp, smcCls);
            }
        }
    }
    AcquireSRWLockExclusive(&g_anisoLock);
    g_anisoArm.targetN = tmp.targetN;
    for (int i = 0; i < tmp.targetN; ++i) g_anisoArm.targets[i] = tmp.targets[i];
    ReleaseSRWLockExclusive(&g_anisoLock);
}

struct AnisoPlan {
    bool  valid = false;
    int   show = 1;
    bool  armOn[2] = {};
    float uPinch[2] = { 1.0f, 1.0f };
    float fPinch[2] = { 1.0f, 1.0f };
    bool  legOn = false;
    float legW = 1.0f;
};
static AnisoPlan g_lastAnisoPlan;

static void ApplyAnisoSegments(uintptr_t comp, float* a, int n, const AnisoPlan& plan, float blendW)
{
    if (!g_anisoHookOn || !a || n <= 0) return;
    if (!plan.valid || blendW <= 1e-4f || (!plan.armOn[0] && !plan.armOn[1] && !plan.legOn)) {
        ClearAnisoArmState();
        return;
    }
    uint8_t localBoneSeg[kMaxBones] = {};
    AnisoSeg localSeg[9] = {};
    for (int s = 0; s < 2; ++s) {
        if (!plan.armOn[s]) continue;
        const Arm& A = g_arm[s];
        if (A.shoulder < 0 || A.elbow < 0 || A.hand < 0 || A.shoulder >= n || A.elbow >= n || A.hand >= n) continue;
        Vec3 S = V3(a + A.shoulder * 8 + 4), E = V3(a + A.elbow * 8 + 4), wrist = V3(a + A.hand * 8 + 4);
        const float uW = 1.0f + (plan.uPinch[s] - 1.0f) * blendW;
        const float fW = 1.0f + (plan.fPinch[s] - 1.0f) * blendW;
        localSeg[s * 2 + 1] = MakeRadialPinchSeg(S, Nrm(Sub(E, S)), uW);
        localSeg[s * 2 + 2] = MakeRadialPinchSeg(E, Nrm(Sub(wrist, E)), fW);
        const int rb = (g_isBruticus && s == 0) ? BruticusRotorBone() : -1;
        const int top = A.clav >= 0 && IsUnder(A.shoulder, A.clav) ? A.clav : A.shoulder;
        for (int i = top; i < n; ++i) {
            if (!IsUnder(i, top) || g_gunBone[i]) continue;
            if (!g_isBruticus && A.weapon >= 0 && IsUnder(i, A.weapon)) continue;
            if (g_isBruticus && s == 1 && A.weapon >= 0 && IsUnder(i, A.weapon)) continue;
            if (g_isGrimlock && s == 1 && A.weapon >= 0 && IsUnder(i, A.weapon)) continue;
            if (IsUnder(i, A.hand)) continue;
            if (rb >= 0 && IsUnder(i, rb)) continue;
            if (g_sk.group[i] == 1 && plan.show < 2) continue;
            if (!IsUnder(i, A.shoulder)) continue;
            const bool fore = IsUnder(i, A.elbow);
            if (g_isBruticus && plan.show < 2 && !fore) continue;
            const bool skipBrutBarrel = g_isBruticus && s == 1 && fore &&
                (!strcmp(g_sk.name[i], "R_CloudA_ElbowRobo12_XT") || !strcmp(g_sk.name[i], "R_CloudA_ElbowRobo10_XT"));
            if (i < kMaxBones && !skipBrutBarrel) localBoneSeg[i] = (uint8_t)(s * 2 + (fore ? 2 : 1));
        }
    }
    if (plan.legOn && plan.show > 0) {
        const float lW = 1.0f + (plan.legW - 1.0f) * blendW;
        const int legThigh[2] = { g_sk.thighL, g_sk.thighR };
        const int legAnkle[2] = { g_sk.ankleL, g_sk.ankleR };
        for (int s = 0; s < 2; ++s) {
            int th = legThigh[s], an = legAnkle[s];
            int kn = (an >= 0 && an < n) ? g_sk.parent[an] : -1;
            if (th < 0 || kn < 0 || an < 0 || th >= n || kn >= n || an >= n || g_sk.parent[kn] != th) continue;
            Vec3 T = V3(a + th * 8 + 4), K = V3(a + kn * 8 + 4), A = V3(a + an * 8 + 4);
            localSeg[5 + s * 2] = MakeRadialPinchSeg(T, Sub(K, T), lW);
            localSeg[6 + s * 2] = MakeRadialPinchSeg(K, Sub(A, K), lW);
            if (localSeg[5 + s * 2].on || localSeg[6 + s * 2].on) {
                for (int i = 0; i < n && i < kMaxBones; ++i) {
                    if (g_sk.legRoot[i] != th || g_sk.hideRoot[i] >= 0) continue;
                    localBoneSeg[i] = (uint8_t)(IsUnder(i, kn) ? (6 + s * 2) : (5 + s * 2));
                }
            }
        }
    }
    const int bn = (n <= kMaxBones) ? n : kMaxBones;
    bool anySeg = false;
    for (int si = 1; si <= 8; ++si) if (localSeg[si].on) { anySeg = true; break; }
    AcquireSRWLockExclusive(&g_anisoLock);
    g_anisoArm.boneCount = bn;
    if (bn > 0) memcpy(g_anisoArm.boneSeg, localBoneSeg, (size_t)bn);
    memcpy(g_anisoArm.seg, localSeg, sizeof localSeg);
    g_anisoArm.active = anySeg;
    g_anisoActive.store(anySeg, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_anisoLock);
    if (anySeg && comp && IsLiveObject(comp)) ApplyAnisoToAttachedArmComps(comp, a, n, localBoneSeg, localSeg);
    else RestoreAnisoAttachedArmComps();
}

static void SizeLimbsImpl(float* a, int n, bool deferAniso)
{
    if (BodyExecutionAnimActive(CameraFirstPersonPawn()) ||
        (CameraSpecialMove() && !CameraGrappleActive() && !LeverInteractionActive())) {
        g_lastAnisoPlan = {};
        ClearAnisoArmState();
        return;
    }
    FindArms(g_sk.mesh);
    FindMainChildren();
    // Resolve DuelBlock/Grimlock ShieldMesh BEFORE PoseArms/SizeLimbs so fallback never double-tilts!
    const bool grimBlk = g_isGrimlock && !WeaponsTRexForm() && DuelBlockAnimActive(g_robotComp, g_dbgVrik3P > 0);
    (void)grimBlk;
    const bool duelBlk = WeaponsSwordDuel() && (VRDuelBlocking() || DuelBlockAnimActive(g_robotComp, g_dbgVrik3P > 0));
    int show = (g_dbgVrik3P > 0) ? 2 : g_cfg.showBody;
    if (show == 2 && g_dbgVrik3P <= 0 && ((g_cfg.cutsceneHideChest && CameraSceneOn()) || duelBlk)) show = 1;
    float arm = fminf(fmaxf(g_cfg.armSize, 0.1f), 2.0f), upper = fminf(fmaxf(g_cfg.limbThickness, 0.1f), 2.0f);
    float hand = fminf(fmaxf(g_cfg.handScale, 0.1f), 2.0f), leg = fminf(fmaxf(g_cfg.legThickness, 0.1f), 2.0f);
    AnisoPlan plan = {};
    plan.show = show;
    for (int i = 0; i < n; i++) if (g_segRoot[i] == i) g_segMid[i] = SegMid(a, i);
    for (int s = 0; s < 2; s++) {
        const Arm& A = g_arm[s];
        if (A.shoulder < 0 || A.elbow < 0 || A.hand < 0) continue;
        const float k1 = arm * upper, k2 = arm;
        Vec3 S = V3(a + A.shoulder * 8 + 4), E = V3(a + A.elbow * 8 + 4), wrist = V3(a + A.hand * 8 + 4);
        const float brutSmooth = g_brutFlameMorph * g_brutFlameMorph * (3.0f - 2.0f * g_brutFlameMorph);
        const float grimSmooth = g_grimSwordMorph * g_grimSwordMorph * (3.0f - 2.0f * g_grimSwordMorph);
        if (g_armFitOn[s] && g_armSolved[s]) {
            const float f = g_armFit[s];
            const float fBase = (g_armFitBase[s] > 0.05f) ? g_armFitBase[s] : f;
            // Uniform proportional segment scale (uLenS / fLenS already includes UpperArmWidth / ArmWidth);
            // apply only the residual radial pinch when outstretched so bent slim arms stay 100% proportional.
            const float uLenS = (A.bindOk && A.l1Ref > 1.0f) ? (Len(Sub(E, S)) / A.l1Ref) : f;
            const float fLenS = (A.bindOk && A.l2Ref > 1.0f) ? (Len(Sub(wrist, E)) / A.l2Ref) : f;
            if (s == 0) g_leftForeLenScale = fLenS;
            const float handEff = hand * (g_isBruticus ? fLenS : 1.0f);
            const float baseW = fminf(fmaxf(g_cfg.armWidth, 0.15f), 1.8f);
            const float upperW = fminf(fmaxf(g_cfg.upperArmWidth, 0.15f), 1.8f);
            const float effUpperW = (show < 2) ? fminf(upperW, 1.15f) : upperW;
            const float resUpperPinch = fminf(fmaxf((fBase * effUpperW) / fmaxf(uLenS, 0.05f), 0.42f), 1.25f);
            const float resForePinch  = fminf(fmaxf((fBase * baseW) / fmaxf(fLenS, 0.05f), 0.55f), 1.25f);
            plan.armOn[s] = true;
            plan.uPinch[s] = resUpperPinch;
            plan.fPinch[s] = resForePinch;
            plan.valid = true;
            float wUpper = uLenS * resUpperPinch;
            UpdateWristForearmFit(s, A, E, wrist, fLenS, resForePinch);
            static DWORD s_armDbgTick[2] = {};
            const DWORD nowArmDbg = GetTickCount();
            if (nowArmDbg - s_armDbgTick[s] > 3000u) {
                s_armDbgTick[s] = nowArmDbg;
                Log("body: armIK[%c] ikDeg=%.1f visDeg=%.1f fBase=%.2f uLenS=%.2f fLenS=%.2f uPinch=%.2f fPinch=%.2f wristErr=%.2f",
                    s ? 'R' : 'L', g_dbgArmIkDeg[s], g_dbgArmVisDeg[s], fBase, uLenS, fLenS, resUpperPinch, resForePinch, g_dbgArmWristErr[s]);
            }
            Vec3 ax1 = Nrm(Sub(E, S)), ax2 = Nrm(Sub(wrist, E));
            int top = A.clav >= 0 && IsUnder(A.shoulder, A.clav) ? A.clav : A.shoulder;
            for (int i = top; i < n; i++) {
                if (!IsUnder(i, top) || g_gunBone[i]) continue;
                bool isGrimSwordBone = g_isGrimlock && s == 1 && A.weapon >= 0 && IsUnder(i, A.weapon);
                if (isGrimSwordBone) {
                    // Anchor sword hilt to the scaled hand position, but size the sword strictly by WeaponScale
                    // so shrinking HandScale (e.g. [Character.Grimlock] HandScale=0.65) never makes the sword tiny!
                    const float wSc = fminf(fmaxf(g_cfg.weaponScale, 0.1f), 2.0f);
                    float* b = a + i * 8;
                    b[4] = wrist.x + (b[4] - wrist.x) * handEff;
                    b[5] = wrist.y + (b[5] - wrist.y) * handEff;
                    b[6] = wrist.z + (b[6] - wrist.z) * handEff;
                    b[7] *= wSc * grimSmooth + g_hideScale * (1.0f - grimSmooth);
                    continue;
                }
                bool isBrutWepBone = g_isBruticus && s == 1 && A.weapon >= 0 && IsUnder(i, A.weapon);
                if (isBrutWepBone) {
                    // Keep Bruticus's Blast Off flamethrower muzzle smoothly mounted on the wrist (never floating detached!)
                    float kF = handEff * brutSmooth + g_hideScale * (1.0f - brutSmooth);
                    ShrinkBone(a, i, kF, wrist);
                    continue;
                }
                if (!g_isBruticus && A.weapon >= 0 && IsUnder(i, A.weapon)) continue;
                if (IsUnder(i, A.hand)) {
                    if (g_isBruticus && s == 1) {
                        // Hide Bruticus's right hand & fingers cleanly when the Blast Off flamethrower is morphed out!
                        // Forearm cuff & flamethrower muzzle stay solid; empty hand brings his giant fist right back!
                        float kHand = handEff * (1.0f - brutSmooth) + g_hideScale * brutSmooth;
                        ShrinkBone(a, i, kHand, wrist);
                    } else if (fabsf(handEff - 1.0f) > 1e-3f) {
                        ShrinkBone(a, i, handEff, wrist);
                    }
                    continue;
                }
                int rb = (g_isBruticus && s == 0) ? BruticusRotorBone() : -1;
                if (rb >= 0 && IsUnder(i, rb)) continue;
                // Strictly hide clavicle/shoulder-pad armor (ClavRobo, PadRobo, ShoulderRobo) when ShowBody < 2
                if (g_sk.group[i] == 1 && show < 2) {
                    ShrinkBone(a, i, g_hideScale, S);
                    continue;
                }
                if (!IsUnder(i, A.shoulder)) {
                    ShrinkBone(a, i, show < 2 ? g_hideScale : wUpper, S);
                    continue;
                }
                bool fore = IsUnder(i, A.elbow);
                float segLenS = fore ? fLenS : uLenS;
                float rawRatio = fore ? baseW : upperW;
                if (show < 2 && !fore) rawRatio = fminf(rawRatio, 1.15f);
                if (g_anisoHookOn) {
                    // Preserve 100% uniform segment length segLenS in SpaceBases (ZERO gaps between parts!),
                    // while GPU skinning matrices radially pinch each bone toward its segment axis!
                    Vec3 o = fore ? E : S;
                    float* b = a + i * 8;
                    Vec3 d = Sub(V3(b + 4), o);
                    Vec3 p = Add(o, Scl(d, segLenS));
                    b[4] = p.x; b[5] = p.y; b[6] = p.z;
                    b[7] *= segLenS;
                } else {
                    float scaleRatio, radRatio;
                    if (i == A.shoulder || i == A.elbow) {
                        scaleRatio = fminf(fmaxf(rawRatio, 1.00f), 1.15f);
                        radRatio = scaleRatio;
                    } else if (g_isBruticus) {
                        scaleRatio = fminf(fmaxf(rawRatio, 0.85f), 1.15f);
                        radRatio = fmaxf(fminf(fmaxf(rawRatio, 0.82f), 1.15f), scaleRatio * 0.92f);
                    } else {
                        scaleRatio = fminf(fmaxf(rawRatio, 0.90f), 1.35f);
                        radRatio = fmaxf(fminf(fmaxf(rawRatio, 0.72f), 1.35f), scaleRatio * 0.85f);
                    }
                    float radK = segLenS * radRatio;
                    float scaleK = segLenS * scaleRatio;
                    Vec3 o = fore ? E : S, ax = fore ? ax2 : ax1;
                    float* b = a + i * 8;
                    Vec3 d = Sub(V3(b + 4), o);
                    float t = Dot(d, ax);
                    Vec3 p = Add(o, Add(Scl(ax, t * segLenS), Scl(Sub(d, Scl(ax, t)), radK)));
                    b[4] = p.x; b[5] = p.y; b[6] = p.z;
                    b[7] *= scaleK;
                }
            }
            continue;
        }
        Vec3 ax1 = Nrm(Sub(E, S)), ax2 = Nrm(Sub(wrist, E));
        const float handEffFb = hand * (g_isBruticus ? 0.44f : 1.0f);
        for (int i = A.shoulder; i < n; i++) {
            if (!IsUnder(i, A.shoulder) || g_gunBone[i]) continue;
            if (g_isGrimlock && s == 1 && A.weapon >= 0 && IsUnder(i, A.weapon)) {
                const float wSc = fminf(fmaxf(g_cfg.weaponScale, 0.1f), 2.0f);
                float* b = a + i * 8;
                b[4] = wrist.x + (b[4] - wrist.x) * handEffFb;
                b[5] = wrist.y + (b[5] - wrist.y) * handEffFb;
                b[6] = wrist.z + (b[6] - wrist.z) * handEffFb;
                b[7] *= wSc * grimSmooth + g_hideScale * (1.0f - grimSmooth);
                continue;
            }
            if (g_isBruticus && s == 1 && A.weapon >= 0 && IsUnder(i, A.weapon)) {
                float kF = handEffFb * brutSmooth + g_hideScale * (1.0f - brutSmooth);
                ShrinkBone(a, i, kF, wrist);
                continue;
            }
            if (!g_isBruticus && A.weapon >= 0 && IsUnder(i, A.weapon)) continue;
            if (IsUnder(i, A.hand)) {
                if (g_isBruticus && s == 1) {
                    float kHand = handEffFb * (1.0f - brutSmooth) + g_hideScale * brutSmooth;
                    ShrinkBone(a, i, kHand, wrist);
                } else if (fabsf(handEffFb - 1) > 1e-3f) {
                    ShrinkBone(a, i, handEffFb, wrist);
                }
                continue;
            }
            if (g_sk.group[i] == 1 && show < 2) { ShrinkBone(a, i, g_hideScale, S); continue; }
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
    }
    if (g_anisoHookOn && show > 0 && fabsf(leg - 1.0f) > 1e-3f) {
        // True GPU radial leg thickness scaling (0.30..1.50) along thigh (T->K) and shin (K->A) axes:
        // changes visual thickness of structural + armor leg meshes immediately with ZERO IK length distortion and ZERO knee/ankle gaps!
        const float legW = fminf(fmaxf(leg, 0.30f), 1.50f);
        plan.legOn = true;
        plan.legW = legW;
        plan.valid = true;
        const int legThigh[2] = { g_sk.thighL, g_sk.thighR };
        const int legAnkle[2] = { g_sk.ankleL, g_sk.ankleR };
        int legBoneCnt = 0;
        for (int s = 0; s < 2; ++s) {
            int th = legThigh[s], an = legAnkle[s];
            int kn = (an >= 0 && an < n) ? g_sk.parent[an] : -1;
            if (th < 0 || kn < 0 || an < 0 || th >= n || kn >= n || an >= n || g_sk.parent[kn] != th) continue;
            for (int i = 0; i < n && i < kMaxBones; ++i) {
                if (g_sk.legRoot[i] != th || g_sk.hideRoot[i] >= 0) continue;
                legBoneCnt++;
            }
        }
        static float s_lastLoggedLegW = -1.0f;
        static uintptr_t s_lastLoggedLegMesh = 0;
        if (legBoneCnt > 0 && (s_lastLoggedLegMesh != g_sk.mesh || fabsf(legW - s_lastLoggedLegW) > 0.01f)) {
            s_lastLoggedLegMesh = g_sk.mesh;
            s_lastLoggedLegW = legW;
            Log("body: LegThickness GPU radial pinch %.2f (%d leg bones)", legW, legBoneCnt);
        }
    }
    g_lastAnisoPlan = plan;
    if (g_anisoHookOn) {
        if (!deferAniso) ApplyAnisoSegments(g_robotComp, a, n, plan, 1.0f);
    } else if (show > 0 && fabsf(leg - 1) > 1e-3f) {
        // Fallback when GPU skinning hook is unavailable: slim outer decorative armor shells (*Robo* / *_Cloud*) only.
        for (int i = 0; i < n; i++) {
            if (g_sk.legRoot[i] < 0 || g_sk.hideRoot[i] >= 0) continue;
            const char* bn = g_sk.name[i];
            if (!strstr(bn, "Robo") && !strstr(bn, "_Cloud")) continue;
            int par = g_sk.parent[i];
            Vec3 anchor = (par >= 0 && par < n) ? V3(a + par * 8 + 4) : (g_segRoot[i] >= 0 ? g_segMid[g_segRoot[i]] : V3(a + i * 8 + 4));
            ShrinkBone(a, i, fmaxf(leg, 0.72f), anchor);
        }
    }
}

void SizeLimbs(float* a, int n)
{
    SizeLimbsImpl(a, n, false);
}

// ---- Bonelab-Grade Procedural Full-Body VR IK (Bind-Pose Plane-Locked Leg Solver, Planted-Foot Alternating Stepper,
//      Terrain Raycast Foot Grounding, Airborne Dangle / Forward Leg-Tuck, Multi-Bone Spine Lean & Gaze Twist) ----
struct Leg {
    int thigh = -1, knee = -1, ankle = -1, toes = -1;
    bool bindOk = false;
    float l1Ref = 0.0f, l2Ref = 0.0f, footSoleH = 14.0f;
    Mat3 tRefFrameT = {}, sRefFrameT = {}, footRefLocal = {};
};
Leg g_leg[2];
uintptr_t g_legMesh;

static void FindLegs()
{
    if (g_legMesh == g_sk.mesh) return;
    g_legMesh = g_sk.mesh;
    const char* sideName[2] = { "L", "R" };
    // Determine canonical bind-pose forward (+X or hip cross product)
    Vec3 bindFwd = { 1, 0, 0 };
    if (g_sk.thighL >= 0 && g_sk.thighR >= 0) {
        Mat3 rL, rR; Vec3 pL, pR;
        BindPose(g_sk.thighL, rL, pL);
        BindPose(g_sk.thighR, rR, pR);
        Vec3 hR = Sub(pR, pL); hR.z = 0.0f;
        if (Len(hR) > 1e-3f) bindFwd = Nrm(Scl(Vec3{ hR.y, -hR.x, 0.0f }, g_sk.hipFwdSign));
    }
    for (int s = 0; s < 2; s++) {
        char b[64];
        Leg& L = g_leg[s];
        L = {};
        sprintf_s(b, "%s_Leg01_Thigh_XB", sideName[s]);  L.thigh = FindBone(b);
        sprintf_s(b, "%s_Leg02_Knee_XB", sideName[s]);   L.knee = FindBone(b);
        sprintf_s(b, "%s_Leg03_Ankle_XB", sideName[s]);  L.ankle = FindBone(b);
        sprintf_s(b, "%s_Leg04_Toes_XL2", sideName[s]);  L.toes = FindBone(b);
        if (L.thigh >= 0 && L.knee >= 0 && L.ankle >= 0 && L.toes >= 0 &&
            g_sk.parent[L.knee] == L.thigh && g_sk.parent[L.ankle] == L.knee) {
            Mat3 tR, kR, aR, toR;
            Vec3 tP, kP, aP, toP;
            BindPose(L.thigh, tR, tP);
            BindPose(L.knee,  kR, kP);
            BindPose(L.ankle, aR, aP);
            BindPose(L.toes,  toR, toP);
            Vec3 tBind = Sub(kP, tP), sBind = Sub(aP, kP);
            float l1 = Len(tBind), l2 = Len(sBind);
            Vec3 fBind = Sub(toP, aP); fBind.z = 0.0f;
            Vec3 footFwdBind = (Len(fBind) > 1.0f) ? Nrm(fBind) : bindFwd;
            if (Dot(footFwdBind, bindFwd) < 0.0f) footFwdBind = Scl(footFwdBind, -1.0f);
            if (l1 > 1.0f && l2 > 1.0f) {
                Vec3 tDir = Nrm(tBind), sDir = Nrm(sBind);
                Vec3 tFwd = Sub(bindFwd, Scl(tDir, Dot(bindFwd, tDir)));
                Vec3 sFwd = Sub(bindFwd, Scl(sDir, Dot(bindFwd, sDir)));
                if (Len(tFwd) > 0.1f && Len(sFwd) > 0.1f) {
                    L.l1Ref = l1;
                    L.l2Ref = l2;
                    L.footSoleH = fminf(fmaxf(aP.z - toP.z + 6.0f, 8.0f), 60.0f);
                    // Bind-pose canonical bone frames: col0 = bone axis, col1 = straight-ahead front normal!
                    L.tRefFrameT = Tr(Frame(Mul(Tr(tR), tDir), Mul(Tr(tR), Nrm(tFwd))));
                    L.sRefFrameT = Tr(Frame(Mul(Tr(kR), sDir), Mul(Tr(kR), Nrm(sFwd))));
                    L.footRefLocal = Mul(Tr(Frame(footFwdBind, Vec3{ 0, 0, 1 })), aR);
                    L.bindOk = true;
                }
            }
        }
        Log("body: %s leg: thigh %d knee %d ankle %d toes %d (bind %s %.0f/%.0f sole %.1f)",
            sideName[s], L.thigh, L.knee, L.ankle, L.toes, L.bindOk ? "ok" : "no", L.l1Ref, L.l2Ref, L.footSoleH);
    }
}

// Singularity-free plane-locked 2-bone VR Leg IK solver (exact Bonelab sagittal knee hinge: zero outward twist,
// zero sideways frog splay across 0..165 deg bend, flat terrain-aligned foot orientation).
static void SolveVRLeg(float* a, int n, const Leg& L, Vec3 A2want, Vec3 kneePole, Vec3 footFwd, Vec3 footUp, bool useFootRot)
{
    Vec3 T = V3(a + L.thigh * 8 + 4), K = V3(a + L.knee * 8 + 4), A = V3(a + L.ankle * 8 + 4);
    float l1 = Len(Sub(K, T)), l2 = Len(Sub(A, K));
    if (l1 < 1e-3f || l2 < 1e-3f) return;
    Mat3 oldFootRot = BoneRot(a + L.ankle * 8);
    Vec3 toA = Sub(A2want, T);
    float rawDist = Len(toA);
    Vec3 dir = rawDist > 1e-3f ? Scl(toA, 1.0f / rawDist) : Scl(footUp, -1.0f);
    // Allow true full leg extension when standing upright (0.992 forced a ~15 deg permanent knee bend)
    float maxL = (l1 + l2) * 0.9995f;
    float minL = fabsf(l1 - l2) + 2.0f;
    float dist = fminf(fmaxf(rawDist, minL), maxL);
    Vec3 perp = Sub(kneePole, Scl(dir, Dot(kneePole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(footFwd, Scl(dir, Dot(footFwd, dir)));
    if (Len(perp) < 1e-3f) return;
    perp = Nrm(perp);
    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    float sinA = sqrtf(fmaxf(1.0f - cosA * cosA, 0.0f));
    Vec3 K2 = Add(T, Scl(Add(Scl(dir, cosA), Scl(perp, sinA)), l1));
    Vec3 A2 = Add(T, Scl(dir, dist));

    if (L.bindOk) {
        // Exact anatomical sagittal hinge axis: Cross(dir, perp) keeps both thigh & shin facing strictly along
        // kneePole with ZERO outward combat-stance hip twist and ZERO 180-deg flip past 90 deg bend!
        Vec3 planeN = Nrm(Cross(dir, perp));
        Vec3 tDir = Nrm(Sub(K2, T));
        Vec3 sDir = Nrm(Sub(A2, K2));
        Vec3 tFwd = Nrm(Cross(planeN, tDir));
        Vec3 sFwd = Nrm(Cross(planeN, sDir));
        Mat3 thighRot = Mul(Frame(tDir, tFwd), L.tRefFrameT);
        Mat3 kneeRot  = Mul(Frame(sDir, sFwd), L.sRefFrameT);
        MoveSubtree(a, n, L.thigh, thighRot, T);
        MoveSubtree(a, n, L.knee, kneeRot, K2);
        Mat3 footRot = oldFootRot;
        if (useFootRot) {
            Vec3 ff = Sub(footFwd, Scl(footUp, Dot(footFwd, footUp)));
            if (Len(ff) > 1e-3f) footRot = Mul(Frame(Nrm(ff), Nrm(footUp)), L.footRefLocal);
        }
        MoveSubtree(a, n, L.ankle, footRot, A2);
    } else {
        MoveSubtree(a, n, L.thigh, Mul(RotFromTo(Sub(K, T), Sub(K2, T)), BoneRot(a + L.thigh * 8)), T);
        Vec3 A1 = V3(a + L.ankle * 8 + 4);
        MoveSubtree(a, n, L.knee, Mul(RotFromTo(Sub(A1, K2), Sub(A2, K2)), BoneRot(a + L.knee * 8)), K2);
        MoveSubtree(a, n, L.ankle, oldFootRot, A2);
    }
}

// Legacy wrapper for Bruticus procedural stomp-kick fallback
void BendLeg(float* a, int n, const Leg& L, Vec3 A2want, Vec3 fwd)
{
    SolveVRLeg(a, n, L, A2want, fwd, fwd, Vec3{ 0, 0, 1 }, false);
}

// Persistent Bonelab planted-foot & procedural stepping state (world space)
struct PlantedFoot {
    bool  valid = false;
    Vec3  posW = {};
    Vec3  normalW = { 0, 0, 1 };
    float yawRad = 0.0f;
    bool  stepping = false;
    float stepT = 1.0f;
    Vec3  fromW = {}, toW = {};
    float fromYaw = 0.0f, toYaw = 0.0f;
};
static PlantedFoot g_foot[2];
static uintptr_t g_footPawn = 0;
static LARGE_INTEGER g_ikLastT = {}, g_ikFreq = {};
static float g_ikStandW = 1.0f, g_ikAirW = 0.0f;
static float g_spinePitchSm = 0.0f, g_spineRollSm = 0.0f, g_spineYawSm = 0.0f;

static float WrapRad(float a) { return remainderf(a, 6.2831853f); }

void Crouch(uintptr_t comp, float* a, int n, bool liveDrawRefresh = false)
{
    if (!g_cfg.crouchLegs || g_cfg.showBody <= 0) return;
    FindLegs();
    for (const Leg& L : g_leg)
        if (L.thigh < 0 || L.knee < 0 || L.ankle < 0 || L.toes < 0 ||
            L.thigh >= n || L.knee >= n || L.ankle >= n || L.toes >= n ||
            g_sk.parent[L.knee] != L.thigh || g_sk.parent[L.ankle] != L.knee)
            return;

    uintptr_t pawn = CameraFirstPersonPawn();
    if (!pawn || CameraSceneOn() || (CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive()) || CameraPawnIsProne() || BodyExecutionAnimActive(pawn) ||
        (CameraSpecialMove() && !CameraGrappleAirborne() && !LeverInteractionActive()) ||
        WeaponsMountedTurret(pawn) || WeaponsVehicleForm() || WeaponsTRexForm()) {
        if (!liveDrawRefresh) {
            g_foot[0].valid = g_foot[1].valid = false;
            g_ikLastT.QuadPart = 0;
            if (CameraPawnIsProne()) {
                g_ikStandW = 0.0f;
                g_ikAirW = 0.0f;
            }
        }
        return;
    }

    static int l2wOff = -2, locOff = -2, velOff = -2, physOff = -2, baseOff = -2;
    if (l2wOff == -2) {
        l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        locOff = PropOffset("Engine.Actor.Location");
        velOff = PropOffset("Engine.Actor.Velocity");
        physOff = PropOffset("Engine.Actor.physics");
        baseOff = PropOffset("Engine.Actor.Base");
    }
    if (l2wOff <= 0 || locOff <= 0) return;

    float l2w[16] = {};
    if (!ReadMem(comp + l2wOff, l2w, sizeof l2w)) {
        for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2w[i], &u, 4); }
    }
    if (!liveDrawRefresh) BodyCompFrameNow(comp, l2w, true);
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    float scale = Len(rx);
    if (scale < 1e-4f) return;
    CompFrame cf;
    cf.rot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
    cf.scale = scale;
    cf.pos = V3(l2w + 12);
    auto toWorld = [&](Vec3 c) -> Vec3 { return Add(cf.pos, Scl(Mul(cf.rot, c), cf.scale)); };
    auto toComp  = [&](Vec3 w) -> Vec3 { return Scl(Mul(Tr(cf.rot), Sub(w, cf.pos)), 1.0f / cf.scale); };

    float dt = 0.0f;
    const bool stepIkNow = !liveDrawRefresh || CameraHeldPair();
    if (stepIkNow) {
        if (!g_ikFreq.QuadPart) QueryPerformanceFrequency(&g_ikFreq);
        LARGE_INTEGER nowT;
        QueryPerformanceCounter(&nowT);
        dt = g_ikLastT.QuadPart ? (float)((nowT.QuadPart - g_ikLastT.QuadPart) / (double)g_ikFreq.QuadPart) : 0.016f;
        if (dt < 0.0f || dt > 0.1f) dt = 0.016f;
        g_ikLastT = nowT;
    }

    float locF[3] = {}, velF[3] = {};
    for (int i = 0; i < 3; i++) {
        uint32_t u = ReadU32(pawn + locOff + i * 4); memcpy(&locF[i], &u, 4);
        if (velOff > 0) { uint32_t uv = ReadU32(pawn + velOff + i * 4); memcpy(&velF[i], &uv, 4); }
    }
    uint8_t phys = 1;
    if (physOff > 0) {
        bool okP = false;
        uint32_t pb = ReadU32(pawn + physOff, &okP);
        if (okP) phys = (uint8_t)(pb & 0xFFu);
    }
    const bool inAir = (phys == 2) || CameraGrappleAirborne();
    const bool climbing = CameraIsClimbing();
    const float hSpd = sqrtf(velF[0] * velF[0] + velF[1] * velF[1]);

    // Track moving platforms / elevators (Pawn.Base or vertical Pawn.Location.z speed) so feet ride lifts with 0 jitter
    static float s_prevLocZ = 0.0f, s_composeLocZ = 0.0f, s_vSpdZSm = 0.0f;
    static bool s_locZValid = false, s_baseLocValid = false;
    static uintptr_t s_prevBase = 0;
    static Vec3 s_prevBaseLoc = {};
    float baseSpd = 0.0f;
    if (!liveDrawRefresh) {
        if (g_footPawn != pawn) {
            s_locZValid = false;
            s_baseLocValid = false;
            s_prevBase = 0;
            s_vSpdZSm = 0.0f;
        }
        float dzPawn = (s_locZValid && fabsf(locF[2] - s_prevLocZ) < 200.0f) ? (locF[2] - s_prevLocZ) : 0.0f;
        float instVZ = (s_locZValid && dt > 1e-4f) ? (fabsf(dzPawn) / dt) : 0.0f;
        float alphaVZ = (instVZ > s_vSpdZSm) ? fminf(dt / 0.025f, 1.0f) : fminf(dt / 0.15f, 1.0f);
        s_vSpdZSm += (instVZ - s_vSpdZSm) * alphaVZ;
        if (s_vSpdZSm < 0.1f && instVZ < 0.1f) s_vSpdZSm = 0.0f;

        uintptr_t curBase = (baseOff > 0) ? ReadU32(pawn + baseOff) : 0;
        Vec3 curBaseLoc = {};
        bool curBaseOk = false;
        Vec3 baseDelta = {};
        if (curBase && IsLiveObject(curBase)) {
            float bl[3] = {};
            if (ReadMem(curBase + locOff, bl, sizeof bl) && isfinite(bl[0]) && isfinite(bl[1]) && isfinite(bl[2])) {
                curBaseLoc = { bl[0], bl[1], bl[2] };
                curBaseOk = true;
                if (curBase == s_prevBase && s_baseLocValid) {
                    Vec3 d = Sub(curBaseLoc, s_prevBaseLoc);
                    if (Len(d) < 200.0f) {
                        baseDelta = d;
                        if (dt > 1e-4f) baseSpd = Len(d) / dt;
                    }
                }
            }
        }
        // Carry planted feet along with the moving elevator/platform so world-space foot targets never lag behind
        if (!inAir && !climbing) {
            if (Len(baseDelta) > 0.02f) {
                for (int s = 0; s < 2; ++s) {
                    if (!g_foot[s].valid) continue;
                    g_foot[s].posW = Add(g_foot[s].posW, baseDelta);
                    g_foot[s].fromW = Add(g_foot[s].fromW, baseDelta);
                    g_foot[s].toW = Add(g_foot[s].toW, baseDelta);
                }
            } else if (fabsf(dzPawn) > 0.02f) {
                for (int s = 0; s < 2; ++s) {
                    if (!g_foot[s].valid) continue;
                    g_foot[s].posW.z += dzPawn;
                    g_foot[s].fromW.z += dzPawn;
                    g_foot[s].toW.z += dzPawn;
                }
            }
        }
        s_prevLocZ = locF[2];
        s_composeLocZ = locF[2];
        s_locZValid = true;
        s_prevBase = curBase;
        s_prevBaseLoc = curBaseLoc;
        s_baseLocValid = curBaseOk;
    }
    const bool onMovingPlatform = !inAir && !climbing && (fabsf(velF[2]) > 6.0f || s_vSpdZSm > 6.0f || baseSpd > 4.0f);
    float lsX = 0.0f, lsY = 0.0f;
    VRGetLeftStick(lsX, lsY);
    const bool stickPushed = (lsX * lsX + lsY * lsY) > (0.12f * 0.12f);
    const bool stickMoving = (stickPushed || hSpd > 50.0f) && !inAir && !climbing;

    const float cylDelta = CameraCylCenterDeltaUU();
    const float landDip = CameraLandDipUU();
    const float legTuck = CameraLegTuck01();
    const float ws = CameraWorldScale();
    const float drop = fmaxf(CameraHeadDrop() - 0.04f * ws, 0.0f) + landDip;
    const float sprint01 = VRBonelabSprint01();

    // Canonical VR pelvis orientation in world & component space (driven strictly by headset-based g_vrBodyYaw)
    const float kUU2Rad = 6.2831853f / 65536.0f;
    float headYawUU = g_vrBodyYaw;
    CameraHeadYaw(&headYawUU);
    const float bodyYawRad = g_vrBodyYaw * kUU2Rad;
    const float headYawRad = headYawUU * kUU2Rad;
    if (!liveDrawRefresh) {
        g_localPelvisWorldYaw = bodyYawRad;
        float fallbackTwist = fminf(fmaxf(WrapRad(headYawRad - bodyYawRad), -60.0f * 0.0174533f), 60.0f * 0.0174533f);
        g_localChestWorldYaw = WrapRad(bodyYawRad + fallbackTwist);
    }
    const Vec3 bodyFwdW   = { cosf(bodyYawRad), sinf(bodyYawRad), 0.0f };
    const Vec3 bodyRightW = { -sinf(bodyYawRad), cosf(bodyYawRad), 0.0f };
    const Vec3 upC        = Nrm(Mul(Tr(cf.rot), Vec3{ 0, 0, 1 }));
    const Vec3 pelvisFwd  = Nrm(Mul(Tr(cf.rot), bodyFwdW));
    const Vec3 pelvisRight = Nrm(Mul(Tr(cf.rot), bodyRightW));

    const Leg& L0 = g_leg[0];
    const float leg = Len(Sub(V3(a + L0.knee * 8 + 4), V3(a + L0.thigh * 8 + 4))) +
                      Len(Sub(V3(a + L0.ankle * 8 + 4), V3(a + L0.knee * 8 + 4)));
    if (leg < 10.0f) return;

    // 1) Vertical skeleton origin compensation for telescopic capsule + athletic ground crouch & counterbalance
    const bool mpBrutMeshCompensated = g_isBruticus && EngineIsMultiplayer(pawn) && !EngineIsNetworkClient(pawn);
    const float compShift = mpBrutMeshCompensated ? 0.0f : (-cylDelta / scale);
    const float rawAnkleZ = fminf(a[g_leg[0].ankle * 8 + 6], a[g_leg[1].ankle * 8 + 6]);
    const float rawPelvisH = ((g_sk.yawBone >= 0 && g_sk.yawBone < n) ? a[g_sk.yawBone * 8 + 6]
        : 0.5f * (a[g_leg[0].thigh * 8 + 6] + a[g_leg[1].thigh * 8 + 6])) - rawAnkleZ;
    const bool geomSquat = (!inAir && !climbing && rawPelvisH > 1.0f && rawPelvisH < leg * 0.72f);
    static float s_standLiftW = 0.0f;
    static uintptr_t s_calSoleMesh = 0;
    static float s_calSoleC = 0.0f;
    static bool s_calSoleInit = false;
    const bool nativeCrouch = BodyPawnNativeCrouching(pawn) || geomSquat;
    const float nativeDropC = nativeCrouch ? fmaxf(leg * 0.90f - rawPelvisH, 0.0f) : 0.0f;
    float crouchC = (legTuck > 0.05f || climbing) ? 0.0f : fminf(drop / scale, leg * 0.66f + fmaxf(s_standLiftW / scale, 0.0f));
    if (nativeCrouch) {
        crouchC = fmaxf(crouchC - nativeDropC, 0.0f);
        float maxExtra = fmaxf(rawPelvisH - (fabsf(g_leg[0].l1Ref - g_leg[0].l2Ref) + 15.0f), 0.0f);
        crouchC = fminf(crouchC, maxExtra);
    }
    // Natural Bonelab squat counterbalance: pelvis shifts back ~22% of crouch drop so center of mass stays over heels!
    const float squatBackC = crouchC * 0.22f;
    const float bodyDz = compShift - crouchC;

    // Snapshot raw animated ankle positions (compensated to standing ground plane) BEFORE shifting body
    Vec3 animAnkleW[2];
    for (int s = 0; s < 2; ++s) {
        Vec3 aC = Add(V3(a + g_leg[s].ankle * 8 + 4), Scl(upC, compShift));
        animAnkleW[s] = toWorld(aC);
    }

    if (fabsf(bodyDz) > 1e-3f || squatBackC > 1e-3f) {
        for (int i = 0; i < n; i++) {
            float* b = a + i * 8;
            b[4] += upC.x * bodyDz - pelvisFwd.x * squatBackC;
            b[5] += upC.y * bodyDz - pelvisFwd.y * squatBackC;
            b[6] += upC.z * bodyDz - pelvisFwd.z * squatBackC;
        }
    }

    // 2) Smooth mode weights (Standing/Planted vs Walking/Running vs Airborne/Climbing)
    const bool bonelabIK = g_cfg.physLocomotion != 0;
    const float wantAir = (inAir || climbing || legTuck > 0.04f) ? 1.0f : 0.0f;
    const float wantStand = (!nativeCrouch && !stickMoving && wantAir < 0.5f) ? 1.0f : 0.0f;
    if (!liveDrawRefresh && dt > 0.0f) {
        g_ikAirW += (wantAir - g_ikAirW) * fminf(dt / (climbing ? 0.045f : 0.09f), 1.0f);
        if (wantStand == 0.0f) {
            // Release planted feet immediately on left-stick movement so the body never lags behind the player!
            g_ikStandW = stickPushed ? 0.0f : fmaxf(0.0f, g_ikStandW - dt / 0.03f);
        } else {
            g_ikStandW += (wantStand - g_ikStandW) * fminf(dt / 0.13f, 1.0f);
        }
        if (g_ikAirW < 0.004f && wantAir == 0.0f) g_ikAirW = 0.0f;
        if (g_ikStandW < 0.004f && wantStand == 0.0f) g_ikStandW = 0.0f;
    }

    // Compute clean hip socket midpoint & natural narrow athletic stance width (ZERO crab/wide splay!)
    Vec3 T0W = toWorld(V3(a + g_leg[0].thigh * 8 + 4));
    Vec3 T1W = toWorld(V3(a + g_leg[1].thigh * 8 + 4));
    Vec3 hipMidW = Scl(Add(T0W, T1W), 0.5f);
    float hipSpanW = Len(Sub(T1W, T0W));
    const float stanceHalfW = fmaxf(hipSpanW * 0.58f, leg * scale * 0.145f);
    if (s_calSoleMesh != g_sk.mesh) {
        s_calSoleMesh = g_sk.mesh;
        s_calSoleC = g_leg[0].footSoleH;
        s_calSoleInit = false;
    }
    static DWORD s_calSoleAt = 0;
    const DWORD nowCal = GetTickCount();
    if (!liveDrawRefresh && !inAir && !climbing && !stickMoving && !nativeCrouch && !onMovingPlatform && crouchC < 1.0f &&
        (!s_calSoleAt || (nowCal - s_calSoleAt) >= (s_calSoleInit ? 1000u : 250u))) {
        s_calSoleAt = nowCal ? nowCal : 1u;
        float pa[3] = { hipMidW.x, hipMidW.y, hipMidW.z + 10.0f };
        float pb[3] = { hipMidW.x, hipMidW.y, hipMidW.z - leg * scale * 1.6f };
        float hp[3] = {}, hn[3] = {}, ht = 1.0f;
        uintptr_t ha = 0;
        if (WorldWallSweep(pawn, pa, pb, 6.0f, hp, hn, &ht, &ha) && ht > 0.05f && hn[2] >= 0.92f) {
            float liveSoleC = (fminf(animAnkleW[0].z, animAnkleW[1].z) - hp[2]) / scale;
            if (liveSoleC >= 4.0f && liveSoleC <= g_leg[0].footSoleH) {
                float targetSoleC = fminf(g_leg[0].footSoleH, liveSoleC + 1.0f);
                if (!s_calSoleInit) { s_calSoleC = targetSoleC; s_calSoleInit = true; }
                else s_calSoleC += (targetSoleC - s_calSoleC) * fminf(dt / 0.10f, 1.0f);
            }
        }
    }
    const float effSoleW = s_calSoleC * scale;
    const float baseFloorZ = fminf(animAnkleW[0].z, animAnkleW[1].z) - effSoleW;

    // Raycast exact terrain height & slope normal beneath a world XY foot spot (cached 35 ms / 6 uu XY, invalidated on Z change)
    struct FloorSample { uintptr_t pawn; float x, y, z, pawnZ; Vec3 nrm; DWORD tick; };
    static FloorSample s_floorCache[8] = {};
    static int s_floorW = 0;
    const DWORD nowFc = GetTickCount();
    auto sampleFloor = [&](Vec3 refXY, float soleHWorld, Vec3& outNormal) -> float {
        if (onMovingPlatform) {
            // On a moving elevator/lift, anchor directly to live animated ground plane (same cf.pos.z as hips -> 0.00 uu jitter!)
            outNormal = { 0, 0, 1 };
            return baseFloorZ + soleHWorld;
        }
        for (int ci = 0; ci < 8; ++ci) {
            const FloorSample& fc = s_floorCache[ci];
            if (fc.pawn == pawn && (nowFc - fc.tick) < (liveDrawRefresh ? 80u : 35u) && fabsf(fc.pawnZ - locF[2]) < 2.0f) {
                float dx = fc.x - refXY.x, dy = fc.y - refXY.y;
                if (dx * dx + dy * dy < 36.0f) {
                    outNormal = fc.nrm;
                    return fc.z + soleHWorld;
                }
            }
        }
        outNormal = { 0, 0, 1 };
        float groundZ = baseFloorZ;
        float pa[3] = { refXY.x, refXY.y, hipMidW.z + 10.0f };
        float pb[3] = { refXY.x, refXY.y, baseFloorZ - 55.0f };
        float hp[3] = {}, hn[3] = {}, ht = 1.0f;
        uintptr_t ha = 0;
        if (WorldWallSweep(pawn, pa, pb, 6.0f, hp, hn, &ht, &ha) && ht > 0.05f && hn[2] >= 0.72f) {
            // Clamp slope normal to max ~25 deg tilt for natural cybernetic ankles
            Vec3 nrm = Nrm(Vec3{ hn[0], hn[1], hn[2] });
            if (nrm.z < 0.90f) {
                float hL = sqrtf(nrm.x * nrm.x + nrm.y * nrm.y);
                float k = (hL > 1e-4f) ? (0.435f / hL) : 0.0f;
                nrm = Nrm(Vec3{ nrm.x * k, nrm.y * k, 0.90f });
            }
            outNormal = nrm;
            groundZ = hp[2];
        }
        s_floorCache[s_floorW] = { pawn, refXY.x, refXY.y, groundZ, locF[2], outNormal, nowFc };
        s_floorW = (s_floorW + 1) & 3;
        return groundZ + soleHWorld;
    };

    // Reset planted feet on pawn swap or large teleport (> 1.8 m)
    if (g_footPawn != pawn) {
        if (!liveDrawRefresh) {
            g_footPawn = pawn;
            g_foot[0].valid = g_foot[1].valid = false;
            s_standLiftW = 0.0f;
        }
    }

    // 3) Bonelab Planted-Foot Alternating Stepper (standing/turning/roomscale -> ZERO foot sliding or wide combat splay!)
    Vec3 footTargetW[2];
    Vec3 footNormalW[2] = { { 0, 0, 1 }, { 0, 0, 1 } };
    float footYawW[2] = { bodyYawRad, bodyYawRad };
    float footPitchDeg[2] = { 0.0f, 0.0f };

    if (bonelabIK) {
        // Compute pawnYaw-invariant standing pelvis center directly under the VR head so swinging the right hand
        // (which turns pawnYaw) moves homeW[s] by 0.00 uu and NEVER triggers sideways stepping or foot rotation!
        Vec3 standComW = hipMidW;
        if (wantStand > 0.5f && !climbing) {
            float ho[3] = {}, ha[3][3] = {}, rYaw = 0.0f, rFwd = 0.0f;
            if (CameraEyeForward(&rYaw, &rFwd)) {
                if (g_cfg.bodyFollowHead && CameraHeadPose(ho, ha)) {
                    standComW.x = locF[0] + ho[0] - rFwd * bodyFwdW.x;
                    standComW.y = locF[1] + ho[1] - rFwd * bodyFwdW.y;
                } else {
                    const float rr = 6.2831853f / 65536.0f;
                    standComW.x = locF[0] + rFwd * (cosf(rYaw * rr) - bodyFwdW.x);
                    standComW.y = locF[1] + rFwd * (sinf(rYaw * rr) - bodyFwdW.y);
                }
            }
        }
        Vec3 homeW[2];
        for (int s = 0; s < 2; ++s) {
            float sideSign = (s == 0) ? -1.0f : 1.0f;
            float soleW = effSoleW;
            // Anchor stance home under standing COM (undo pelvis squat-counterbalance shift so squatting never triggers a backward step)
            homeW[s] = Add(Add(standComW, Scl(bodyFwdW, squatBackC * scale)), Scl(bodyRightW, sideSign * stanceHalfW));
            homeW[s].z = sampleFloor(homeW[s], soleW, footNormalW[s]);
            if (!liveDrawRefresh && (!g_foot[s].valid || Len(Sub(g_foot[s].posW, homeW[s])) > leg * scale * 1.45f)) {
                g_foot[s].valid = true;
                g_foot[s].posW = homeW[s];
                g_foot[s].normalW = footNormalW[s];
                g_foot[s].yawRad = bodyYawRad;
                g_foot[s].stepping = false;
                g_foot[s].stepT = 1.0f;
            }
        }

        if (g_ikStandW > 0.05f && g_ikAirW < 0.5f) {
            // Evaluate alternating single-foot Bonelab step triggers while planted
            const float stepDistThresh = leg * scale * 0.24f;
            const float stepYawThresh = 0.56f;   // ~32 deg twist triggers a natural foot pivot step
            const bool anyStepping = g_foot[0].stepping || g_foot[1].stepping;
            if (!liveDrawRefresh && !anyStepping) {
                int bestS = -1;
                float bestScore = 0.0f;
                for (int s = 0; s < 2; ++s) {
                    Vec3 d = Sub(homeW[s], g_foot[s].posW);
                    float distXY = sqrtf(d.x * d.x + d.y * d.y);
                    float dYaw = fabsf(WrapRad(bodyYawRad - g_foot[s].yawRad));
                    float score = fmaxf(distXY / fmaxf(stepDistThresh, 1.0f), dYaw / stepYawThresh);
                    if (score > 1.0f && score > bestScore) { bestScore = score; bestS = s; }
                }
                if (bestS >= 0) {
                    PlantedFoot& pf = g_foot[bestS];
                    pf.stepping = true;
                    pf.stepT = 0.0f;
                    pf.fromW = pf.posW;
                    pf.toW = homeW[bestS];
                    pf.fromYaw = pf.yawRad;
                    pf.toYaw = bodyYawRad;
                }
            }
            for (int s = 0; s < 2; ++s) {
                PlantedFoot& pf = g_foot[s];
                if (pf.stepping) {
                    if (!liveDrawRefresh) {
                        pf.stepT += dt / 0.21f;
                        // Continuously track live homeW[s] if player keeps stepping/turning mid-stride
                        pf.toW = homeW[s];
                        pf.toYaw = bodyYawRad;
                        if (pf.stepT >= 1.0f) {
                            pf.stepping = false;
                            pf.stepT = 1.0f;
                            pf.posW = pf.toW;
                            pf.yawRad = pf.toYaw;
                        } else {
                            float u = pf.stepT;
                            float sm = u * u * (3.0f - 2.0f * u);
                            pf.posW = Add(Scl(pf.fromW, 1.0f - sm), Scl(pf.toW, sm));
                            float arcH = sinf(u * 3.14159265f) * (leg * scale * 0.14f);
                            pf.posW.z += arcH;
                            pf.yawRad = pf.fromYaw + WrapRad(pf.toYaw - pf.fromYaw) * sm;
                            footPitchDeg[s] = -sinf(u * 3.14159265f) * 14.0f;
                        }
                    } else if (pf.stepT < 1.0f) {
                        footPitchDeg[s] = -sinf(pf.stepT * 3.14159265f) * 14.0f;
                    }
                } else if (!liveDrawRefresh) {
                    // Stay planted at world XY while adapting Z gently to moving platforms/terrain
                    pf.posW.z = sampleFloor(pf.posW, effSoleW, pf.normalW);
                }
                footNormalW[s] = pf.normalW;
            }
        } else if (!liveDrawRefresh) {
            // While walking/running/airborne: keep planted foot records synced so stopping plants smoothly with zero snap
            for (int s = 0; s < 2; ++s) {
                g_foot[s].stepping = false;
                g_foot[s].stepT = 1.0f;
                Vec3 nrm;
                float gz = sampleFloor(animAnkleW[s], effSoleW, nrm);
                g_foot[s].posW = { animAnkleW[s].x, animAnkleW[s].y, inAir ? animAnkleW[s].z : gz };
                g_foot[s].normalW = nrm;
                g_foot[s].yawRad = bodyYawRad;
                footNormalW[s] = nrm;
            }
        }

        // Blend ground targets (Planted athletic stance <-> Terrain-grounded live walk/sprint stride)
        const float drawFootDz = (liveDrawRefresh && !inAir && !climbing && s_locZValid && fabsf(locF[2] - s_composeLocZ) < 100.0f)
            ? (locF[2] - s_composeLocZ) : 0.0f;
        for (int s = 0; s < 2; ++s) {
            Vec3 groundedAnim = animAnkleW[s];
            if (!inAir && !climbing) {
                Vec3 nrm;
                float floorZ = sampleFloor(animAnkleW[s], effSoleW, nrm);
                // Preserve animated foot lift above ground during walk strides while preventing sink below ground!
                float animLift = fmaxf(animAnkleW[s].z - (baseFloorZ + effSoleW), 0.0f);
                groundedAnim.z = floorZ + animLift;
                if (g_ikStandW < 0.5f) footNormalW[s] = nrm;
            }
            Vec3 plantedW = g_foot[s].posW;
            if (onMovingPlatform) plantedW.z = baseFloorZ + effSoleW;
            else plantedW.z += drawFootDz;
            footTargetW[s] = Add(Scl(groundedAnim, 1.0f - g_ikStandW), Scl(plantedW, g_ikStandW));
            footYawW[s] = bodyYawRad + WrapRad(g_foot[s].yawRad - bodyYawRad) * g_ikStandW;
        }

        // Blend Airborne / Climbing / Leg-Tuck targets (clean hip-width athletic dangle & straight-forward tuck!)
        if (g_ikAirW > 0.005f) {
            const float tk = fminf(fmaxf(legTuck, 0.0f), 1.0f);
            // While hanging/climbing on a wall or ceiling: anchor ankles strictly under HEAD XY & HEAD YAW
            // (completely decoupled from right-hand aim / pawnYaw!) so legs always hang calmly right below your head!
            const float hangYawRad = climbing ? headYawRad : bodyYawRad;
            const Vec3 hangFwdW   = { cosf(hangYawRad), sinf(hangYawRad), 0.0f };
            const Vec3 hangRightW = { -sinf(hangYawRad), cosf(hangYawRad), 0.0f };
            Vec3 hangAnchorW = hipMidW;
            if (climbing) {
                float ho[3] = {}, ha[3][3] = {};
                if (CameraHeadPose(ho, ha)) {
                    hangAnchorW.x = locF[0] + ho[0] - hangFwdW.x * (leg * scale * 0.08f);
                    hangAnchorW.y = locF[1] + ho[1] - hangFwdW.y * (leg * scale * 0.08f);
                }
            }
            const float velFwd = climbing ? 0.0f : (velF[0] * hangFwdW.x + velF[1] * hangFwdW.y);
            const float strideBias = climbing ? 0.0f : (fminf(fmaxf(velFwd / 1400.0f, -1.0f), 1.0f) * (leg * scale * 0.14f));
            const float effAirW = climbing ? 1.0f : g_ikAirW;
            for (int s = 0; s < 2; ++s) {
                float sideSign = (s == 0) ? -1.0f : 1.0f;
                float hangLen = climbing
                    ? (leg * scale * 0.64f)
                    : (leg * scale * (0.84f - 0.42f * tk));
                float fwdOff = climbing
                    ? (-leg * scale * 0.12f)
                    : ((s == 0 ? strideBias : -strideBias) * (1.0f - 0.7f * tk) - leg * scale * (0.06f + 0.14f * tk));
                Vec3 airAnkle = Add(hangAnchorW, Add(Scl(hangRightW, sideSign * stanceHalfW), Scl(hangFwdW, fwdOff)));
                airAnkle.z = hipMidW.z - hangLen;
                footTargetW[s] = Add(Scl(footTargetW[s], 1.0f - effAirW), Scl(airAnkle, effAirW));
                footNormalW[s] = Nrm(Add(Scl(footNormalW[s], 1.0f - effAirW), Scl(Vec3{ 0, 0, 1 }, effAirW)));
                footYawW[s] = hangYawRad;
                footPitchDeg[s] += effAirW * (climbing ? 12.0f : (15.0f * (1.0f - 0.35f * tk)));
            }
        }

        // Full-height standing pelvis lift: raise out of UE3's crouched combat-idle stance so standing upright has straight legs
        {
            float targetLiftW = 0.0f;
            if (g_ikStandW > 0.02f && g_ikAirW < 0.2f && !climbing && !nativeCrouch) {
                float liftS[2] = { 0.0f, 0.0f };
                const float wantLegW = leg * scale * 0.999f;
                for (int s = 0; s < 2; ++s) {
                    Vec3 hipStandW = Add((s == 0) ? T0W : T1W, Vec3{ 0.0f, 0.0f, crouchC * scale });
                    float dx = hipStandW.x - footTargetW[s].x;
                    float dy = hipStandW.y - footTargetW[s].y;
                    float h = sqrtf(dx * dx + dy * dy);
                    float straightDz = sqrtf(fmaxf(wantLegW * wantLegW - h * h, 0.0f));
                    float curDz = hipStandW.z - footTargetW[s].z;
                    liftS[s] = fmaxf(straightDz - curDz, 0.0f);
                }
                targetLiftW = fminf(fminf(liftS[0], liftS[1]), leg * scale * 0.30f);
            }
            if (!liveDrawRefresh && dt > 0.0f) {
                s_standLiftW += (targetLiftW - s_standLiftW) * fminf(dt / 0.08f, 1.0f);
                if (s_standLiftW < 0.1f && targetLiftW < 0.1f) s_standLiftW = 0.0f;
            }
            const float effLiftW = (g_ikAirW < 0.2f && !climbing && !nativeCrouch) ? (s_standLiftW * g_ikStandW) : 0.0f;
            if (effLiftW > 0.2f) {
                const float liftC = effLiftW / scale;
                for (int i = 0; i < n; i++) {
                    float* b = a + i * 8;
                    b[4] += upC.x * liftC; b[5] += upC.y * liftC; b[6] += upC.z * liftC;
                }
                T0W.z += effLiftW;
                T1W.z += effLiftW;
            }
        }

        // Slope pelvis adaptation: when standing on uneven ground/stairs, dip pelvis gently only if a lower foot is genuinely unreachable
        if (g_ikStandW > 0.2f && g_ikAirW < 0.2f && !climbing) {
            float maxReach = leg * scale * 0.998f;
            float needDipW = 0.0f;
            for (int s = 0; s < 2; ++s) {
                Vec3 hipW = (s == 0) ? T0W : T1W;
                float d = Len(Sub(footTargetW[s], hipW));
                if (d > maxReach) needDipW = fmaxf(needDipW, d - maxReach);
            }
            needDipW = fminf(needDipW, leg * scale * 0.22f) * g_ikStandW;
            if (needDipW > 0.5f) {
                float dipC = needDipW / scale;
                for (int i = 0; i < n; i++) {
                    float* b = a + i * 8;
                    b[4] -= upC.x * dipC; b[5] -= upC.y * dipC; b[6] -= upC.z * dipC;
                }
            }
        }

        // 4) Solve BOTH legs via singularity-free sagittal SolveVRLeg (strictly straight-forward knees ±4.5 deg!)
        const bool solveLegsNow = (!nativeCrouch || crouchC > 2.0f || inAir) &&
            ((g_ikStandW > 0.02f) || (g_ikAirW > 0.02f) || (crouchC > 0.5f) || (landDip > 0.5f));
        if (solveLegsNow) {
            for (int s = 0; s < 2; ++s) {
                float sideSign = (s == 0) ? -1.0f : 1.0f;
                // Anatomical knee bend plane: strictly along pelvis/foot forward with tiny 4.5-deg natural alignment!
                Vec3 fFwdW = { cosf(footYawW[s]), sinf(footYawW[s]), 0.0f };
                Vec3 fRightW = { -sinf(footYawW[s]), cosf(footYawW[s]), 0.0f };
                Vec3 refFwdW = climbing ? fFwdW : bodyFwdW;
                Vec3 refRightW = climbing ? fRightW : bodyRightW;
                Vec3 kneePoleW = Nrm(Add(Add(Scl(refFwdW, 0.70f), Scl(fFwdW, 0.30f)), Scl(refRightW, sideSign * 0.08f)));
                Vec3 fUpW = footNormalW[s];
                if (fabsf(footPitchDeg[s]) > 0.5f) {
                    float pr = footPitchDeg[s] * 0.0174533f;
                    fFwdW = Nrm(Add(Scl(fFwdW, cosf(pr)), Scl(fUpW, -sinf(pr))));
                    fUpW  = Nrm(Cross(fRightW, fFwdW));
                    if (fUpW.z < 0.0f) fUpW = Scl(fUpW, -1.0f);
                }
                Vec3 aC = toComp(footTargetW[s]);
                Vec3 kpC = Nrm(Mul(Tr(cf.rot), kneePoleW));
                Vec3 ffC = Nrm(Mul(Tr(cf.rot), fFwdW));
                Vec3 fuC = Nrm(Mul(Tr(cf.rot), fUpW));
                SolveVRLeg(a, n, g_leg[s], aC, kpC, ffC, fuC, true);
            }
        }

        // 5) Bonelab Multi-Bone Procedural Spine Lean, Athletic Squat/Sprint Pitch & Head-Gaze Chest Twist
        int spBones[3] = { g_sk.spine[0], g_sk.spine[1], g_sk.spine[2] };
        int spValid = 0;
        for (int k = 0; k < 3; ++k) if (spBones[k] >= 0 && spBones[k] < n) ++spValid;
        if (spValid > 0) {
            float headOff[3] = {}, headAx[3][3] = {};
            float leanFwdDeg = 0.0f, leanSideDeg = 0.0f;
            if (!stickMoving && CameraHeadPose(headOff, headAx)) {
                Vec3 headW = { locF[0] + headOff[0], locF[1] + headOff[1], locF[2] + headOff[2] };
                Vec3 footMidW = Scl(Add(footTargetW[0], footTargetW[1]), 0.5f);
                Vec3 overFeet = Sub(headW, footMidW);
                float fwdM = (overFeet.x * bodyFwdW.x + overFeet.y * bodyFwdW.y) / fmaxf(ws, 100.0f);
                float sideM = (overFeet.x * bodyRightW.x + overFeet.y * bodyRightW.y) / fmaxf(ws, 100.0f);
                leanFwdDeg  = fminf(fmaxf(fwdM * 26.0f, -10.0f), 18.0f);
                leanSideDeg = fminf(fmaxf(sideM * 24.0f, -14.0f), 14.0f);
            }
            const float crouchPitchDeg = nativeCrouch ? 0.0f : ((crouchC / leg) * 24.0f);
            const float sprintPitchDeg = sprint01 * 11.0f;
            const float landPitchDeg   = fminf(landDip / 45.0f, 1.0f) * 9.0f;
            const float grappleBraceDeg = VRGrappleTension01() * 12.0f;
            const float minPitchDeg    = grappleBraceDeg > 0.5f ? -18.0f : -10.0f;
            // Keep spine strictly decoupled from hand aim so moving the right hand NEVER twists or moves the body!
            const float targetPitch = nativeCrouch ? 0.0f
                : climbing ? 4.0f
                : fminf(fmaxf(leanFwdDeg + crouchPitchDeg + sprintPitchDeg + landPitchDeg - grappleBraceDeg, minPitchDeg), 28.0f);
            const float targetRoll  = climbing ? 0.0f : leanSideDeg;
            const float headRelDeg  = WrapRad(headYawRad - bodyYawRad) * 57.29578f;
            const float targetYaw   = climbing ? 0.0f
                                               : fminf(fmaxf(headRelDeg * 0.30f, -18.0f), 18.0f);

            if (stepIkNow && dt > 0.0f) {
                const float spAlpha = fminf(dt / 0.08f, 1.0f);
                g_spinePitchSm += (targetPitch - g_spinePitchSm) * spAlpha;
                g_spineRollSm  += (targetRoll  - g_spineRollSm)  * spAlpha;
                g_spineYawSm   += (targetYaw   - g_spineYawSm)   * spAlpha;
                g_localPelvisWorldYaw = bodyYawRad;
                g_localChestWorldYaw  = WrapRad(bodyYawRad + g_spineYawSm * 0.0174533f);
            }

            if (fabsf(g_spinePitchSm) > 0.3f || fabsf(g_spineRollSm) > 0.3f || fabsf(g_spineYawSm) > 0.3f) {
                const float w3[3] = { 0.25f, 0.35f, 0.40f };
                float wSum = 0.0f;
                for (int k = 0; k < 3; ++k) if (spBones[k] >= 0 && spBones[k] < n) wSum += w3[k];
                const float kDeg2Rad = 0.0174533f;
                for (int k = 0; k < 3; ++k) {
                    int sb = spBones[k];
                    if (sb < 0 || sb >= n) continue;
                    float frac = w3[k] / fmaxf(wSum, 0.01f);
                    // Pitch forward about pelvisRight (verify sign: Cross(pelvisRight, up) = +pelvisFwd -> positive angle leans forward!)
                    Vec3 pitchAxis = Nrm(Cross(upC, pelvisFwd));
                    Mat3 dR = Mul(AxisAngle(upC, g_spineYawSm * frac * kDeg2Rad),
                              Mul(AxisAngle(pitchAxis, g_spinePitchSm * frac * kDeg2Rad),
                                  AxisAngle(pelvisFwd, -g_spineRollSm * frac * kDeg2Rad)));
                    Vec3 spPos = V3(a + sb * 8 + 4);
                    MoveSubtree(a, n, sb, Mul(dR, BoneRot(a + sb * 8)), spPos);
                }
            }
        }
    } else if (crouchC > 0.01f) {
        // Fallback when PhysLocomotion=0: still use clean pelvis-forward SolveVRLeg (zero sideways frog splay!)
        Vec3 kneeFwd[2] = {
            Nrm(Add(pelvisFwd, Scl(pelvisRight, -0.08f))),
            Nrm(Add(pelvisFwd, Scl(pelvisRight,  0.08f)))
        };
        for (int s = 0; s < 2; s++) {
            SolveVRLeg(a, n, g_leg[s], toComp(animAnkleW[s]), kneeFwd[s], pelvisFwd, upC, true);
        }
    }

    static DWORD loggedAt;
    if (!liveDrawRefresh && (drop > 0.5f || legTuck > 0.05f || g_foot[0].stepping || g_foot[1].stepping || g_ikStandW > 0.5f) && GetTickCount() - loggedAt > 3000) {
        loggedAt = GetTickCount();
        float kneeDeg[2] = {};
        for (int s = 0; s < 2; ++s) {
            Vec3 T = V3(a + g_leg[s].thigh * 8 + 4), K = V3(a + g_leg[s].knee * 8 + 4), A = V3(a + g_leg[s].ankle * 8 + 4);
            kneeDeg[s] = acosf(fminf(fmaxf(Dot(Nrm(Sub(K, T)), Nrm(Sub(A, K))), -1.0f), 1.0f)) * 57.29578f;
        }
        Log("body: bonelabIK crouch=%.1f tuck=%.2f landDip=%.1f cylDelta=%.1f standW=%.2f airW=%.2f sole=%.1f/%.1f standLift=%.1f kneeDeg=%.1f/%.1f spine=(p%.1f r%.1f y%.1f)",
            crouchC, legTuck, landDip, cylDelta, g_ikStandW, g_ikAirW, s_calSoleC, g_leg[0].footSoleH, s_standLiftW / scale, kneeDeg[0], kneeDeg[1], g_spinePitchSm, g_spineRollSm, g_spineYawSm);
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

// ---- the melee attack unseen: the game's attack animation swings the whole body (the torso turns, the legs
// step); in first person the body keeps the pose it had just before the punch while the attack plays (the arms stay on
// the controllers anyway). The attack: from the punch (vr.cpp) until TnMeleeManager._AttackCompleted, at least
// 0.7 s, at most 2 s; the body blends back over 0.2 s. ----
float g_held[kMaxBones * 8];
int g_heldN;
uintptr_t g_heldMesh;

static std::atomic<DWORD> g_nativeMeleeAt{ 0 };
static std::atomic<DWORD> g_nativeMeleeEst{ 650 };
static std::atomic<int>   g_nativeMeleeActive{ 0 };

bool MeleeAttacking(uintptr_t comp)
{
    DWORD at = VRMeleeAt(), now = GetTickCount();
    if (!at || now - at >= 2000) {
        g_nativeMeleeActive.store(0, std::memory_order_relaxed);
        return false;
    }
    static int mmOff = -2, doneOff = -2;
    static uint32_t doneMask;
    if (mmOff == -2) {
        mmOff = PropOffset("TransGame.TnRobotForm._MeleeManager");
        doneOff = PropOffset("TransGame.TnMeleeManager._AttackCompleted", &doneMask);
        Log("body: TnRobotForm._MeleeManager +%X, TnMeleeManager._AttackCompleted +%X mask %X", mmOff, doneOff, doneMask);
    }
    uintptr_t form = ObjOuter(comp);
    uint32_t mm = mmOff > 0 && form ? ReadU32(form + mmOff) : 0;
    const bool nativeDone = (mm && doneOff > 0 && doneMask) ? ((ReadU32(mm + doneOff) & doneMask) != 0) : false;
    // Track live native melee lockout for the VR cooldown indicator (starts immediately; clears on _AttackCompleted after >=180 ms)
    const DWORD estMs = WeaponsSwordDuel() ? 420u : (g_isGrimlock ? 560u : 680u);
    const bool lockedNow = (now - at < 180) || (!nativeDone && (now - at < 1500));
    g_nativeMeleeAt.store(at, std::memory_order_relaxed);
    g_nativeMeleeEst.store(estMs, std::memory_order_relaxed);
    g_nativeMeleeActive.store(lockedNow ? 1 : 0, std::memory_order_relaxed);
    if (now - at < 700) return true;
    if (!mm || doneOff <= 0 || !doneMask) return true;
    return !nativeDone;
}

void MeleeHold(uintptr_t comp, float* a, int n, bool liveDrawRefresh = false)
{
    if (CameraSpecialMove()) return;
    static DWORD endAt;
    static bool was;
    DWORD now = GetTickCount();
    bool rawAttacking = MeleeAttacking(comp);
    bool attacking = g_cfg.showBody > 0 && rawAttacking;
    if (!liveDrawRefresh && attacking != was) {
        was = attacking;
        Log("body: melee attack %s (%u ms after the punch)", attacking ? "starts: the body holds its pose" : "over", now - VRMeleeAt());
        if (!attacking) endAt = now - VRMeleeAt() < 2300 ? now : 0;   // (seen late: no blend back from an old pose)
    }
    float w = attacking ? 1.0f : now - endAt < 200 ? 1.0f - (now - endAt) / 200.0f : 0.0f;
    if (w <= 0.0f || g_heldMesh != g_sk.mesh || g_heldN != n) {
        if (!liveDrawRefresh && !attacking) {   // (the pose to hold: the last one before the attack)
            memcpy(g_held, a, n * 8 * sizeof(float));
            g_heldN = n;
            g_heldMesh = g_sk.mesh;
        }
        return;
    }
    const int gunArmShoulder = g_arm[g_gunInLeftHand ? 0 : 1].shoulder;
    const int leftArmShoulder = g_arm[0].shoulder;
    const int rightArmShoulder = g_arm[1].shoulder;
    for (int i = 0; i < n; i++) {
        // Let the weapon arm's bones (including the melee blade / _Cloud pieces) animate freely so the Energon blade unfolds.
        // On Bruticus, let both arms animate freely so Vortex's rotor shield and both smashing fists never freeze.
        if (gunArmShoulder >= 0 && IsUnder(i, gunArmShoulder)) continue;
        if (g_isBruticus && ((leftArmShoulder >= 0 && IsUnder(i, leftArmShoulder)) ||
                             (rightArmShoulder >= 0 && IsUnder(i, rightArmShoulder))))
            continue;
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
float g_headRot[9];                  // full 3x3 world orientation of the robot's head (row-major, cols=F,R,U)
bool g_headFaceOk;
bool g_headRotOk;
volatile DWORD g_headTick;
void NoteHead(uintptr_t comp, const float* a, int n)
{
    static int l2wOff = -2, transOff = -2, updOff = 0x38;
    static uint32_t updMask = 0x04u;
    if (l2wOff == -2) {
        l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        transOff = PropOffset("Engine.PrimitiveComponent.Translation");
        uint32_t um = 0;
        int uo = PropOffset("Engine.ActorComponent.bNeedsUpdateTransform", &um);
        if (uo > 0 && um) { updOff = uo; updMask = um; }
    }
    int h = g_sk.head;
    if (!comp || !IsLiveObject(comp) || l2wOff <= 0 || h < 0 || h >= n) return;
    float m[16] = {};
    if (!ReadMem(comp + l2wOff, m, sizeof m)) {
        for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&m[i], &u, 4); }
    }
    static uintptr_t s_baseTransComp = 0, s_baseTransMesh = 0;
    static float s_baseTransZ = 0.0f;
    static bool s_baseTransZValid = false;
    if (comp != s_baseTransComp || g_sk.mesh != s_baseTransMesh) {
        s_baseTransComp = comp;
        s_baseTransMesh = g_sk.mesh;
        s_baseTransZ = 0.0f;
        s_baseTransZValid = false;
    }
    bool repaired = false;
    if (comp == g_robotComp && WeaponsRobotForm() && !WeaponsTransforming() && !CameraSpecialMove() && !CameraSceneOn() && !(CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive()) && !CameraPawnIsProne()) {
        uintptr_t pPawn = CameraFirstPersonPawn();
        float pLoc[3] = {};
        int pYaw = 0;
        if (!WeaponsMountedTurret(pPawn) && !WeaponsTurretMounting(pPawn) && ReadPawnPlace(pPawn, pLoc, &pYaw)) {
            float tr[3] = {};
            const bool haveTr = (transOff > 0) && ReadMem(comp + transOff, tr, 12) &&
                                isfinite(tr[0]) && isfinite(tr[1]) && isfinite(tr[2]);
            const bool allowZTrack = pPawn && !BodyPawnNativeCrouching(pPawn) && !(EngineIsMultiplayer(pPawn) && BodyIsBruticus());
            const float dxy = hypotf(m[12] - pLoc[0], m[13] - pLoc[1]);
            if (!s_baseTransZValid && haveTr && allowZTrack && dxy <= 12.0f && hypotf(tr[0], tr[1]) <= 10.0f && fabsf(tr[2]) <= 500.0f) {
                s_baseTransZ = tr[2];
                s_baseTransZValid = true;
            }
            const bool xyTrDrift = haveTr && hypotf(tr[0], tr[1]) > 15.0f;
            const bool zTrDrift = haveTr && allowZTrack && s_baseTransZValid && fabsf(tr[2] - s_baseTransZ) > 35.0f;
            const bool l2wXyDrift = dxy > 25.0f;
            if (l2wXyDrift || xyTrDrift || zTrDrift) {
                float newTr[3] = { tr[0], tr[1], tr[2] };
                if (haveTr) {
                    if (xyTrDrift || (l2wXyDrift && hypotf(tr[0], tr[1]) > 2.0f)) {
                        newTr[0] = 0.0f;
                        newTr[1] = 0.0f;
                    }
                    if (zTrDrift) {
                        newTr[2] = s_baseTransZ;
                    }
                    if (newTr[0] != tr[0] || newTr[1] != tr[1] || newTr[2] != tr[2]) {
                        WriteMemSafe(comp + transOff, newTr, 12);
                        SafeMarkNeedsUpdateTransform(comp, updOff, updMask);
                    }
                }
                static DWORD s_driftLogAt = 0;
                DWORD nowD = GetTickCount();
                if (nowD - s_driftLogAt > 2000u) {
                    s_driftLogAt = nowD;
                    Log("body: robot mesh drift repaired (dxy=%.1f uu, trans %.1f %.1f %.1f -> %.1f %.1f %.1f, baseZ=%.1f/%d)",
                        dxy, tr[0], tr[1], tr[2], newTr[0], newTr[1], newTr[2], s_baseTransZ, s_baseTransZValid ? 1 : 0);
                }
                if (l2wXyDrift || xyTrDrift) {
                    m[12] = pLoc[0];
                    m[13] = pLoc[1];
                }
                if (zTrDrift) {
                    m[14] += (s_baseTransZ - tr[2]);
                } else if (l2wXyDrift && m[14] > pLoc[2] + 35.0f) {
                    m[14] = pLoc[2];
                }
                repaired = true;
            }
        }
    }
    if (!repaired) BodyCompFrameNow(comp, m, false);   // (the frame it will be drawn with: walking, the last one is a step behind)
    const float* p = a + h * 8 + 4;
    for (int k = 0; k < 3; k++) g_headWorld[k] = p[0] * m[k] + p[1] * m[4 + k] + p[2] * m[8 + k] + m[12 + k];
    g_headFaceOk = FaceWorld(a, n, m, g_headEye, g_headFace);
    g_headRotOk = HeadRotWorld(a, n, m, g_headRot);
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
    g_vsk.n = 0;
    g_vsk.mesh = mesh;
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
    ObjName(mesh, g_vsk.meshName, sizeof g_vsk.meshName);   // (before n: the camera thread reads the name once n is set)
    g_vsk.n = n;
    char nm[160] = "?";
    ObjPath(mesh, nm, sizeof nm);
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
static struct VehSeatRestCache { uintptr_t mesh; int bone; Vec3 pos; Mat3 rot; bool settled; DWORD levelMs; } g_vehRestCache[8];
static int g_vehRestCacheN = 0;
static struct { float shift[3]; DWORD tick; float rot[9]; DWORD rotTick; } g_seatShift;
static void VehicleSeatCompose(uintptr_t comp, const float* a, int n)
{
    static int l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    static uintptr_t planeCls = 0;
    static DWORD planeClsTry = 0;
    DWORD now = GetTickCount();
    if ((!planeCls || !IsLiveObject(planeCls)) && (!planeClsTry || now - planeClsTry > 2000u)) {
        planeClsTry = now;
        planeCls = FindObject("TransGame.TnPlaneForm");
    }
    if (g_seatRest.mesh != g_vsk.mesh) {
        g_seatRest.mesh = g_vsk.mesh;
        g_seatRest.rest = false;
        g_seatRest.settleAt = 0;
        g_seatRest.bone = n > 1 ? 1 : 0;
        for (int i = 0; i < n; i++) if (!strcmp(g_vsk.name[i], "C_Body_XB")) { g_seatRest.bone = i; break; }
        Log("body: the seat rides on the vehicle's bone %d %s", g_seatRest.bone, g_seatRest.bone < n ? g_vsk.name[g_seatRest.bone] : "?");
    }
    uintptr_t pawn = CameraFirstPersonPawn();
    uintptr_t form = ObjOuter(comp);
    int mode = g_cfg.vehicleSeatOnMesh;
    float seat[3] = {}, loc[3];
    int yaw;
    const bool isFlying = WeaponsFlyingForm() || (planeCls && form && IsA(form, planeCls));
    const bool isSwoop = ContainsCI(g_vsk.meshName, "Swoolock") || ContainsCI(g_vsk.meshName, "Swoop") || ContainsCI(g_vsk.meshName, "Ptero");
    bool wantShift = mode > 0 && (mode >= 2 || isFlying);
    bool wantRot = wantShift || g_cfg.immersiveVehicle || g_cfg.immersiveHeadRot;
    bool haveSeat = CameraVehicleSeatNow(seat);
    bool on = wantRot && l2wOff > 0 && n == g_vsk.n &&
              g_seatRest.bone < n && !CameraSceneOn() && ReadPawnPlace(pawn, loc, &yaw);
    if (!on || WeaponsTransforming()) { g_seatRest.rest = false; g_seatRest.settleAt = 0; g_seatShift.tick = 0; return; }
    // Use live LocalToWorld when it already advanced past g_vehDrawn.l2w during dives/climbs; otherwise predict with VehicleFrameNow.
    float m[16], mc[16];
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&mc[i], &u, 4); }
    float locNow[3] = { loc[0], loc[1], loc[2] };
    bool drawn = g_vehDrawn.ok && g_vehDrawn.comp == comp;
    bool mcFresh = !drawn;
    if (drawn) {
        for (int i = 0; i < 16; i++) {
            if (fabsf(mc[i] - g_vehDrawn.l2w[i]) > 1e-3f) { mcFresh = true; break; }
        }
    }
    if (mcFresh) {
        memcpy(m, mc, sizeof m);
    } else {
        VehicleFrameNow(comp, mc);
        bool predicted = false;
        for (int i = 0; i < 16; i++) {
            if (fabsf(mc[i] - g_vehDrawn.l2w[i]) > 1e-3f) { predicted = true; break; }
        }
        if (predicted) memcpy(m, mc, sizeof m);
        else { memcpy(m, g_vehDrawn.l2w, sizeof m); memcpy(loc, g_vehDrawn.loc, sizeof loc); yaw = g_vehDrawn.yaw; }
    }
    const float* ba = a + g_seatRest.bone * 8;
    Vec3 pw = isSwoop
        ? Vec3{ m[12], m[13], m[14] }
        : Vec3{ ba[4] * m[0] + ba[5] * m[4] + ba[6] * m[8] + m[12], ba[4] * m[1] + ba[5] * m[5] + ba[6] * m[9] + m[13],
                ba[4] * m[2] + ba[5] * m[6] + ba[6] * m[10] + m[14] };
    Mat3 ry = RotatorToMat(0, yaw, 0), ryT = Tr(ry);
    Mat3 l2wInYaw = Mul(ryT, L2WRot(m));
    Mat3 rr = isSwoop ? l2wInYaw : Mul(l2wInYaw, BoneRot(ba));   // the hull/bone's turn in the pawn's yaw frame
    Vec3 pr = Mul(ryT, Vec3{ pw.x - loc[0], pw.y - loc[1], pw.z - loc[2] });
    Vec3 sy = Mul(ryT, Vec3{ seat[0], seat[1], seat[2] });   // the seat (forward right up from the pawn)
    bool still = !PawnMoving(pawn);
    int bonePitch = 0, boneYaw = 0, boneRoll = 0;
    MatToRotator(rr, bonePitch, boneYaw, boneRoll);
    const float degPerUU = 360.0f / 65536.0f;
    float bonePitchDeg = fabsf((short)(uint16_t)bonePitch * degPerUU);
    float boneRollDeg = fabsf((short)(uint16_t)boneRoll * degPerUU);
    int l2wP = 0, l2wY = 0, l2wR = 0;
    MatToRotator(l2wInYaw, l2wP, l2wY, l2wR);
    float l2wPDeg = fabsf((short)(uint16_t)l2wP * degPerUU);
    float l2wRDeg = fabsf((short)(uint16_t)l2wR * degPerUU);
    bool level = bonePitchDeg < 6.0f && boneRollDeg < 6.0f;
    VehSeatRestCache* vCache = nullptr;
    for (int ci = 0; ci < g_vehRestCacheN; ++ci) {
        if (g_vehRestCache[ci].mesh == g_vsk.mesh && g_vehRestCache[ci].bone == g_seatRest.bone) { vCache = &g_vehRestCache[ci]; break; }
    }
    if (!g_seatRest.rest) {
        if (vCache && vCache->settled) {
            g_seatRest.pos = vCache->pos;
            g_seatRest.rot = vCache->rot;
            g_seatRest.rest = true;
            g_seatRest.at = now;
        } else {
            if (!g_seatRest.settleAt) g_seatRest.settleAt = now;
            const DWORD settleMs = 80u;
            if (now - g_seatRest.settleAt < settleMs) return;
            // Strip terrain slope / mid-dive hull pitch & roll from l2w before capturing bone rest pose,
            // while preserving genuine >65 deg mesh-axis bind orientations or >45 deg skeletal bind orientations.
            Mat3 l2wLevel = (l2wPDeg <= 65.0f && l2wRDeg <= 65.0f) ? RotatorToMat(0, l2wY, 0) : l2wInYaw;
            Mat3 boneOnly = isSwoop ? l2wLevel : Mul(l2wLevel, BoneRot(ba));
            int bP = 0, bY = 0, bR = 0;
            MatToRotator(boneOnly, bP, bY, bR);
            float bPDeg = fabsf((short)(uint16_t)bP * degPerUU);
            float bRDeg = fabsf((short)(uint16_t)bR * degPerUU);
            bool boneAxis = !isSwoop && (bPDeg > 45.0f || bRDeg > 45.0f);
            g_seatRest.rot = (boneAxis || still) ? boneOnly : RotatorToMat(0, bY, 0);
            // Un-rotate hull pitch/roll out of pr so entering a vehicle on a slope or mid-dive still gets a level rest offset.
            Vec3 prInit = pr;
            if ((l2wPDeg > 2.0f || l2wRDeg > 2.0f) && l2wPDeg <= 65.0f && l2wRDeg <= 65.0f) {
                Mat3 hullTilt = Mul(l2wInYaw, Tr(l2wLevel));
                prInit = Mul(Tr(hullTilt), pr);
            }
            g_seatRest.pos = prInit;
            g_seatRest.rest = true;
            g_seatRest.at = now;
            if (!vCache) {
                int slot = (g_vehRestCacheN < 8) ? g_vehRestCacheN++ : 7;
                vCache = &g_vehRestCache[slot];
                *vCache = { g_vsk.mesh, g_seatRest.bone, g_seatRest.pos, g_seatRest.rot, false, 0 };
            }
            float rel[3], ax[3][3];
            Vec3 ey = { 0, 0, 0 };
            if (CameraHeadPose(rel, ax)) ey = Mul(ryT, Vec3{ rel[0], rel[1], rel[2] });
            Log("body: the seat's rest on the vehicle taken (%s, l2w=%.0f/%.0f deg): the bone %.0f %.0f %.0f from the pawn (forward right up), the seat "
                "%.0f %.0f %.0f, the eyes %.0f %.0f %.0f", still ? "standing still" : "moving - again once still", l2wPDeg, l2wRDeg, prInit.x, prInit.y, prInit.z,
                sy.x, sy.y, sy.z, ey.x, ey.y, ey.z);
        }
    } else if ((still && level && l2wPDeg < 4.0f && l2wRDeg < 4.0f) ||
               (vCache && !vCache->settled && l2wPDeg < 3.0f && l2wRDeg < 3.0f && bonePitchDeg < 3.0f && boneRollDeg < 3.0f)) {
        DWORD dtMs = now - g_seatRest.at;
        float dt = dtMs * 0.001f;
        float k = 1.0f - expf(-(dt < 0.1f ? dt : 0.1f) / 0.5f);
        g_seatRest.pos = Add(g_seatRest.pos, Scl(Sub(pr, g_seatRest.pos), k));
        Mat3 bl;
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) bl.m[r][c] = g_seatRest.rot.m[r][c] + (rr.m[r][c] - g_seatRest.rot.m[r][c]) * k;
        g_seatRest.rot = Orthonormal(bl);
        if (vCache) {
            vCache->pos = g_seatRest.pos;
            vCache->rot = g_seatRest.rot;
            vCache->levelMs += (dtMs < 100u ? dtMs : 100u);
            if (!vCache->settled && vCache->levelMs >= 500u) {
                vCache->settled = true;
                Log("body: vehicle seat rest locked permanently for mesh %08X (pos %.0f %.0f %.0f)",
                    (unsigned)g_vsk.mesh, vCache->pos.x, vCache->pos.y, vCache->pos.z);
            }
        }
    }
    g_seatRest.at = now;
    Mat3 t = Mul(rr, Tr(g_seatRest.rot));   // the hull/bone's turn since its rest (in pawn yaw frame)
    if (!isSwoop || g_cfg.immersiveVehicle || g_cfg.immersiveHeadRot) {
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) g_seatShift.rot[r * 3 + c] = t.m[r][c];
        g_seatShift.rotTick = now;
    }
    if (!wantShift || !haveSeat) return;
    Vec3 sh = Sub(Add(pr, Mul(t, Sub(sy, g_seatRest.pos))), sy);
    if (Len(sh) > 1000.0f) return;   // (allow full steep dives/climbs at nose distance 460 uu)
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
struct Puppet { uintptr_t comp; float head[3]; float yaw; float boneYaw; DWORD tick; float eye[3], face[3]; float headRot[9]; bool headRotOk; bool playerTag; bool isDmg; bool isVeh; };

// The yaw (UU) of a bone's X axis in its component (FBoneAtom quat xyzw at a[b*8]): a turn the animation makes
// inside the component (root motion left in the bones) - the component's own yaw does not show it.
static float BoneCompYaw(const float* a, int b)
{
    const float* q = a + b * 8;
    float x = 1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2]), y = 2.0f * (q[0] * q[1] + q[3] * q[2]);
    return atan2f(y, x) * 65536.0f / 6.2831853f;
}
static float WrapUU(float d) { return remainderf(d, 65536.0f); }

// Unified VRIK full-body root solver: locks pelvis/legs world facing to a headset-only body yaw
// (cancelling UE3's aim-turn-in-place and pawnYaw coupling so right-hand rotation never turns or twitches the legs)
// and centers the lower-body root directly under the VR headset with zero velocity lag.
static void ApplyVRBodyFrame(uintptr_t comp, float* a, int n, bool liveDrawRefresh = false)
{
    static float bodyYaw;   // world, UU
    static LARGE_INTEGER lastT, freq;
    static bool stepping;
    static uintptr_t lastMesh;
    // Standing lower-body pose cache in canonical (bodyYaw = 0) pelvis-relative space so right-hand aiming
    // (which rotates pawnYaw and triggers UE3 turn-in-place leg shuffling) never twitches the legs while standing.
    static float standQuat[kMaxBones][4];
    static Vec3 standPos[kMaxBones];
    static bool standPoseOk;
    static float standBlend = 1.0f;
    static int lastPawnYaw;
    static DWORD pawnYawMovedAt;

    DWORD now = GetTickCount();
    g_legsShift[0] = g_legsShift[1] = g_legsShift[2] = 0.0f;
    g_bodyTurn = 0.0f;
    uintptr_t pawn = CameraFirstPersonPawn();
    static int locOff = -2, rotOff, velOff, l2wOff;
    if (locOff == -2) {
        locOff = PropOffset("Engine.Actor.Location");
        rotOff = PropOffset("Engine.Actor.Rotation");
        velOff = PropOffset("Engine.Actor.Velocity");
        l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    }
    static float s_proneAnchorYawUU = 0.0f;
    static bool s_proneAnchorOk = false;
    static uintptr_t s_proneAnchorPawn = 0;
    const bool proneShootNow = pawn && CameraPawnIsProne() && CameraSceneShooting() && !CameraCinematic();
    if (!proneShootNow || pawn != s_proneAnchorPawn) {
        s_proneAnchorOk = false;
    }
    if (proneShootNow && rotOff > 0 && l2wOff > 0) {
        const float degP = 65536.0f / 360.0f;
        int pawnYawP = (int)(ReadU32(pawn + rotOff + 4) & 0xFFFF);
        float l2wP[16];
        for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2wP[i], &u, 4); }
        Vec3 rxP = V3(l2wP), ryP = V3(l2wP + 4), rzP = V3(l2wP + 8);
        float scaleP = Len(rxP);
        if (scaleP >= 1e-4f) {
            CompFrame cfP;
            cfP.rot = FromCols(Nrm(rxP), Nrm(ryP), Nrm(rzP));
            cfP.scale = scaleP;
            cfP.pos = V3(l2wP + 12);
            float actualWorldYawUU = (float)pawnYawP;
            if (g_sk.thighL >= 0 && g_sk.thighL < n && g_sk.thighR >= 0 && g_sk.thighR < n) {
                Vec3 hipRightW = Mul(cfP.rot, Sub(V3(a + g_sk.thighR * 8 + 4), V3(a + g_sk.thighL * 8 + 4)));
                hipRightW.z = 0.0f;
                if (Len(hipRightW) > 1e-3f) {
                    Vec3 hipFwdW = Nrm(Scl(Vec3{ hipRightW.y, -hipRightW.x, 0.0f }, g_sk.hipFwdSign));
                    actualWorldYawUU = atan2f(hipFwdW.y, hipFwdW.x) * (65536.0f / 6.2831853f);
                }
            }
            if (!s_proneAnchorOk) {
                s_proneAnchorYawUU = actualWorldYawUU;
                s_proneAnchorPawn = pawn;
                s_proneAnchorOk = true;
                Log("body: prone lower-body yaw anchored at %.1f deg", remainderf(s_proneAnchorYawUU, 65536.0f) * 360.0f / 65536.0f);
            }
            if (!liveDrawRefresh) {
                int wantYawP = (int)s_proneAnchorYawUU & 0xFFFF;
                if (abs((int)(short)(uint16_t)((wantYawP - pawnYawP) & 0xFFFF)) > (int)(1.5f * degP)) {
                    __try { *(int*)(pawn + rotOff + 4) = wantYawP; } __except (EXCEPTION_EXECUTE_HANDLER) {}
                }
            }
            float turnP = WrapUU(s_proneAnchorYawUU - actualWorldYawUU);
            if (fabsf(turnP) >= 1.0f) {
                int hipsP = g_sk.yawBone >= 0 && g_sk.yawBone < n ? g_sk.yawBone : -1;
                Vec3 pivP = hipsP >= 0 ? V3(a + hipsP * 8 + 4) : Vec3{ 0, 0, 0 };
                Mat3 tP = Mul(Mul(Tr(cfP.rot), RotatorToMat(0, (int)turnP & 0xFFFF, 0)), cfP.rot);
                for (int i = 0; i < n; i++) {
                    float* b = a + i * 8;
                    Vec3 p = Add(pivP, Mul(tP, Sub(V3(b + 4), pivP)));
                    SetBoneRot(b, Mul(tP, BoneRot(b)));
                    b[4] = p.x; b[5] = p.y; b[6] = p.z;
                }
            }
        }
        if (!liveDrawRefresh) {
            lastT.QuadPart = 0;
            standPoseOk = false;
        }
        return;
    }
    float head = 0.0f;
    if (!g_cfg.bodyFacesHead || !pawn || CameraSceneOn() || (CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive()) || CameraPawnIsProne() || BodyExecutionAnimActive(pawn) ||
        (CameraSpecialMove() && !CameraGrappleAirborne() && !LeverInteractionActive()) ||
        WeaponsMountedTurret(pawn) || !CameraHeadYaw(&head)) {
        if (!liveDrawRefresh) {
            lastT.QuadPart = 0;
            standPoseOk = false;
        }
        return;
    }
    if (!liveDrawRefresh && lastMesh != g_sk.mesh) {
        lastMesh = g_sk.mesh;
        standPoseOk = false;
    }
    if (locOff <= 0 || rotOff <= 0 || velOff <= 0 || l2wOff <= 0) return;
    float dt = 0.0f;
    const bool stepBodyNow = !liveDrawRefresh || CameraHeldPair();
    if (stepBodyNow) {
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        LARGE_INTEGER nowT;
        QueryPerformanceCounter(&nowT);
        dt = lastT.QuadPart ? (float)((nowT.QuadPart - lastT.QuadPart) / (double)freq.QuadPart) : -1.0f;
        if (dt > 0.5f) dt = -1.0f;
        lastT = nowT;
    }

    float v[3] = {}, loc[3] = {};
    ReadMem(pawn + velOff, v, 12);
    ReadMem(pawn + locOff, loc, 12);
    const bool climbing = CameraIsClimbing();
    bool walking = !climbing && ((v[0] * v[0] + v[1] * v[1] > 60.0f * 60.0f) || (fabsf(v[2]) > 80.0f));
    const float deg = 65536.0f / 360.0f;
    if (stepBodyNow) {
        if (dt < 0.0f) { bodyYaw = head; stepping = false; }
        float off = WrapUU(head - bodyYaw);
        if (climbing) {
            // While hanging/climbing on a wall or ceiling: lock hips/legs 1:1 to HEAD yaw with zero lag and zero
            // right-hand influence so moving your right arm NEVER swings or turns your hanging legs!
            bodyYaw = head;
            off = 0.0f;
            stepping = false;
        } else {
            if (walking || fabsf(off) > 42.0f * deg) stepping = true;
            if (stepping && dt > 0.0f) {
                bodyYaw += off * (1.0f - expf(-dt * (walking ? 9.0f : 6.0f)));
                off = WrapUU(head - bodyYaw);
                if (!walking && fabsf(off) < 3.0f * deg) stepping = false;
            }
            off = fminf(fmaxf(off, -65.0f * deg), 65.0f * deg);
        }
        bodyYaw = fmodf(head - off + 65536.0f, 65536.0f);
        g_vrBodyYaw = bodyYaw;
        g_vrBodyYawTick = now;
    }

    // Disable native TnLocomotionTurnInPlace while standing in 1P VR robot mode so head/hand rotation never triggers
    // phantom Nav_IdlePivot90 footstep sounds or leg shuffles while standing still!
    if (!liveDrawRefresh) {
        static int s_tipTried = 0, oTipEn = -1;
        static uint32_t mTipEn = 0;
        static uintptr_t s_tipCls = 0, s_tipPawn = 0, s_tipObj = 0;
        if (!s_tipTried) {
            s_tipTried = 1;
            s_tipCls = FindObject("TransGame.TnLocomotionTurnInPlace");
            oTipEn = PropOffset("TransGame.TnLocomotionTurnInPlace._Enabled", &mTipEn);
        }
        if (s_tipCls && oTipEn > 0 && mTipEn) {
            if (pawn != s_tipPawn || (s_tipObj && !IsLiveObject(s_tipObj))) {
                s_tipPawn = pawn;
                s_tipObj = 0;
                uintptr_t containers[2] = { pawn, ObjOuter(comp) };
                for (int ci = 0; ci < 2 && !s_tipObj; ++ci) {
                    if (!containers[ci] || !IsLiveObject(containers[ci])) continue;
                    for (int o = 0x40; o < 0x900; o += 4) {
                        uintptr_t p = ReadU32(containers[ci] + o);
                        if (IsLiveObject(p) && IsA(p, s_tipCls)) { s_tipObj = p; break; }
                    }
                }
            }
            if (s_tipObj && IsLiveObject(s_tipObj)) {
                uint32_t v = ReadU32(s_tipObj + oTipEn);
                if (v & mTipEn) *(volatile uint32_t*)(s_tipObj + oTipEn) = v & ~mTipEn;
            }
        }
    }

    int pawnYaw = (int)(ReadU32(pawn + rotOff + 4) & 0xFFFF);
    if (!liveDrawRefresh && abs((int)(short)(uint16_t)((pawnYaw - lastPawnYaw) & 0xFFFF)) > (int)(1.5f * deg)) {
        lastPawnYaw = pawnYaw;
        pawnYawMovedAt = now;
    }
    float l2w[16];
    for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2w[i], &u, 4); }
    if (!liveDrawRefresh) BodyCompFrameNow(comp, l2w, true);
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    float scale = Len(rx);
    if (scale < 1e-4f) return;
    g_compScale = scale;
    CompFrame cf;
    cf.rot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
    cf.scale = scale;
    cf.pos = V3(l2w + 12);

    // Measure actual live pelvis/legs world facing from the thigh sockets on the pelvis so UE3 turn-in-place
    // and pawnYaw turns are 100% cancelled (unless pawn is natively crouching / cloaked, where hip skew confuses yaw).
    const bool nativeCrouch = BodyPawnNativeCrouching(pawn);
    static bool s_wasNativeCrouch = false;
    if (!liveDrawRefresh && nativeCrouch != s_wasNativeCrouch) {
        s_wasNativeCrouch = nativeCrouch;
        standPoseOk = false;
        standBlend = 0.0f;
    }
    if (nativeCrouch && !liveDrawRefresh) {
        standPoseOk = false;
        standBlend = 0.0f;
    }
    float actualWorldYawUU = (float)pawnYaw;
    if (!nativeCrouch && g_sk.thighL >= 0 && g_sk.thighL < n && g_sk.thighR >= 0 && g_sk.thighR < n) {
        Vec3 hipRightW = Mul(cf.rot, Sub(V3(a + g_sk.thighR * 8 + 4), V3(a + g_sk.thighL * 8 + 4)));
        hipRightW.z = 0.0f;
        if (Len(hipRightW) > 1e-3f) {
            Vec3 hipFwdW = Nrm(Scl(Vec3{ hipRightW.y, -hipRightW.x, 0.0f }, g_sk.hipFwdSign));
            actualWorldYawUU = atan2f(hipFwdW.y, hipFwdW.x) * (65536.0f / 6.2831853f);
        }
    }
    float turn = g_cfg.legsKeep ? WrapUU(bodyYaw - actualWorldYawUU) : WrapUU(bodyYaw - (float)pawnYaw);
    g_bodyTurn = turn;

    int hips = g_sk.yawBone >= 0 && g_sk.yawBone < n ? g_sk.yawBone : -1;
    Vec3 piv = hips >= 0 ? V3(a + hips * 8 + 4) : ToComp(cf, { loc[0], loc[1], loc[2] });
    if (fabsf(turn) >= 1.0f) {
        Mat3 t = Mul(Mul(Tr(cf.rot), RotatorToMat(0, (int)turn & 0xFFFF, 0)), cf.rot);
        for (int i = 0; i < n; i++) {
            float* b = a + i * 8;
            Vec3 p = Add(piv, Mul(t, Sub(V3(b + 4), piv)));
            SetBoneRot(b, Mul(t, BoneRot(b)));
            b[4] = p.x; b[5] = p.y; b[6] = p.z;
        }
    }

    // Freeze out UE3 turn-in-place leg shuffling AND PHYS_Flying pelvis/torso twist while standing still or climbing!
    const bool envGrapple = CameraGrappleActive() && !CameraGrappleAirborne();
    if (g_cfg.legsKeep && !nativeCrouch && hips >= 0 && n <= kMaxBones) {
        float compYawUU = atan2f(cf.rot.m[1][0], cf.rot.m[0][0]) * (65536.0f / 6.2831853f);
        int relYaw = (int)WrapUU(bodyYaw - compYawUU) & 0xFFFF;
        Mat3 toCanon = Mul(Mul(Tr(cf.rot), RotatorToMat(0, (-relYaw) & 0xFFFF, 0)), cf.rot);
        Mat3 fromCanon = Tr(toCanon);
        const bool nativeKickOn = g_nativeKickActiveUntil && (int)(g_nativeKickActiveUntil - now) > 0;
        const bool calmStand = !climbing && !walking && !stepping && !nativeKickOn &&
                               (now - pawnYawMovedAt > 600) && (fabsf(turn) < 20.0f * deg);
        if (!liveDrawRefresh) {
            if (!standPoseOk || calmStand) {
                for (int i = 0; i < n; ++i) {
                    if (i != hips && g_sk.legRoot[i] < 0 && g_sk.group[i] != 2) continue;
                    const float* b = a + i * 8;
                    standPos[i] = Mul(toCanon, Sub(V3(b + 4), piv));
                    SetBoneRot(standQuat[i], Mul(toCanon, BoneRot(b)));
                }
                standPoseOk = true;
            }
            const float wantStand = (climbing || (!walking && !stepping && !nativeKickOn)) ? 1.0f : 0.0f;
            const float stepDt = dt > 0.0f ? dt : 0.016f;
            if (nativeKickOn) standBlend = 0.0f;
            else if (standBlend < wantStand) standBlend = fminf(wantStand, standBlend + stepDt / 0.14f);
            else if (standBlend > wantStand) standBlend = fmaxf(wantStand, standBlend - stepDt / 0.09f);
        }
        if (standPoseOk && standBlend > 0.001f) {
            for (int i = 0; i < n; ++i) {
                if (i != hips && g_sk.legRoot[i] < 0 && g_sk.group[i] != 2) continue;
                float* b = a + i * 8;
                Vec3 wantP = Add(piv, Mul(fromCanon, standPos[i]));
                Mat3 wantR = Mul(fromCanon, BoneRot(standQuat[i]));
                if (standBlend >= 0.999f) {
                    SetBoneRot(b, wantR);
                    b[4] = wantP.x; b[5] = wantP.y; b[6] = wantP.z;
                } else {
                    float qWant[4];
                    SetBoneRot(qWant, wantR);
                    float d = b[0] * qWant[0] + b[1] * qWant[1] + b[2] * qWant[2] + b[3] * qWant[3];
                    float sg = d < 0.0f ? -1.0f : 1.0f, q2 = 0.0f;
                    for (int c = 0; c < 4; ++c) {
                        b[c] += (qWant[c] * sg - b[c]) * standBlend;
                        q2 += b[c] * b[c];
                    }
                    float inv = q2 > 1e-12f ? 1.0f / sqrtf(q2) : 1.0f;
                    for (int c = 0; c < 4; ++c) b[c] *= inv;
                    b[4] += (wantP.x - b[4]) * standBlend;
                    b[5] += (wantP.y - b[5]) * standBlend;
                    b[6] += (wantP.z - b[6]) * standBlend;
                }
            }
        }
    }

    // Cancel UE3 AnimNodeAimOffset yaw & pitch on the upper spine so aiming/moving the gun hand
    // never twists or bends the torso (Crouch() layers strictly head-driven Bonelab lean/twist on top).
    if (!nativeCrouch && !CameraPawnIsProne()) {
        int sp0 = (g_sk.spine[0] >= 0 && g_sk.spine[0] < n) ? g_sk.spine[0]
                : ((g_sk.spine[1] >= 0 && g_sk.spine[1] < n) ? g_sk.spine[1] : -1);
        int sh0 = g_arm[0].shoulder, sh1 = g_arm[1].shoulder;
        if (sp0 >= 0 && sh0 >= 0 && sh0 < n && sh1 >= 0 && sh1 < n) {
            Vec3 shRightW = Mul(cf.rot, Sub(V3(a + sh1 * 8 + 4), V3(a + sh0 * 8 + 4)));
            shRightW.z = 0.0f;
            if (Len(shRightW) > 1e-3f) {
                Vec3 shFwdW = Nrm(Scl(Vec3{ shRightW.y, -shRightW.x, 0.0f }, g_sk.hipFwdSign));
                float chestYawUU = atan2f(shFwdW.y, shFwdW.x) * (65536.0f / 6.2831853f);
                float chestTurnUU = WrapUU(bodyYaw - chestYawUU);
                if (fabsf(chestTurnUU) > 0.35f * deg) {
                    Mat3 tChest = Mul(Mul(Tr(cf.rot), RotatorToMat(0, (int)chestTurnUU & 0xFFFF, 0)), cf.rot);
                    Vec3 sp0Pos = V3(a + sp0 * 8 + 4);
                    MoveSubtree(a, n, sp0, Mul(tChest, BoneRot(a + sp0 * 8)), sp0Pos);
                }
            }
            static uintptr_t s_spBindMesh = 0;
            static float s_spBindPitchRad = 0.0f;
            if (s_spBindMesh != g_sk.mesh) {
                s_spBindMesh = g_sk.mesh;
                s_spBindPitchRad = 0.0f;
                Mat3 rSp = {}, rL = {}, rR = {}, rTL = {}, rTR = {};
                Vec3 pSp = {}, pL = {}, pR = {}, pTL = {}, pTR = {};
                if (g_sk.thighL >= 0 && g_sk.thighR >= 0) {
                    BindPose(sp0, rSp, pSp);
                    BindPose(sh0, rL, pL);
                    BindPose(sh1, rR, pR);
                    BindPose(g_sk.thighL, rTL, pTL);
                    BindPose(g_sk.thighR, rTR, pTR);
                    Vec3 hR = Sub(pTR, pTL); hR.z = 0.0f;
                    if (Len(hR) > 1e-3f) {
                        Vec3 bFwd = Nrm(Scl(Vec3{ hR.y, -hR.x, 0.0f }, g_sk.hipFwdSign));
                        Vec3 bAxis = Sub(Scl(Add(pL, pR), 0.5f), pSp);
                        if (bAxis.z > 1.0f) s_spBindPitchRad = atan2f(Dot(bAxis, bFwd), bAxis.z);
                    }
                }
            }
            const float bodyRad = bodyYaw * (6.2831853f / 65536.0f);
            Vec3 bodyFwdW = { cosf(bodyRad), sinf(bodyRad), 0.0f };
            Vec3 spAxisW = Mul(cf.rot, Sub(Scl(Add(V3(a + sh0 * 8 + 4), V3(a + sh1 * 8 + 4)), 0.5f), V3(a + sp0 * 8 + 4)));
            if (spAxisW.z > 1.0f) {
                float livePitch = atan2f(Dot(spAxisW, bodyFwdW), spAxisW.z);
                float pitchFix = fminf(fmaxf(s_spBindPitchRad - livePitch, -0.85f), 0.85f);
                if (fabsf(pitchFix) > 0.01f) {
                    Vec3 upC = Nrm(Mul(Tr(cf.rot), Vec3{ 0.0f, 0.0f, 1.0f }));
                    Vec3 fwdC = Nrm(Mul(Tr(cf.rot), bodyFwdW));
                    Vec3 pitchAxisC = Nrm(Cross(upC, fwdC));
                    if (Len(pitchAxisC) > 0.5f) {
                        Mat3 pRot = AxisAngle(pitchAxisC, pitchFix);
                        Vec3 sp0Pos = V3(a + sp0 * 8 + 4);
                        MoveSubtree(a, n, sp0, Mul(pRot, BoneRot(a + sp0 * 8)), sp0Pos);
                    }
                }
            }
        }
    }

    // Center the lower-body component root directly under the VR head with zero velocity lag (using cf.pos as the
    // component's world origin so walking in any stick direction never pushes the legs ahead of the player).
    Vec3 slide = { 0, 0, 0 };
    float roomYaw = 0.0f, fwd = 0.0f;
    if ((g_cfg.legsUnderHead || g_cfg.bodyFollowHead) && CameraEyeForward(&roomYaw, &fwd) && hips >= 0) {
        const float r = 6.2831853f / 65536.0f;
        float headOffset[3], axes[3][3];
        bool haveTarget = false;
        Vec3 targetW = {};
        if (g_cfg.bodyFollowHead && CameraHeadPose(headOffset, axes)) {
            targetW = { loc[0] + headOffset[0] - fwd * cosf(bodyYaw * r),
                        loc[1] + headOffset[1] - fwd * sinf(bodyYaw * r), 0.0f };
            haveTarget = true;
        } else if (g_cfg.legsUnderHead) {
            targetW = { loc[0] + fwd * (cosf(roomYaw * r) - cosf(bodyYaw * r)),
                        loc[1] + fwd * (sinf(roomYaw * r) - sinf(bodyYaw * r)), 0.0f };
            haveTarget = true;
        }
        if (haveTarget) {
            if (climbing || envGrapple || !nativeCrouch) {
                // Pin the ACTUAL pelvis bone (piv) directly under the VR head so UE3's pawnYaw / AimOffset / stance
                // offset NEVER orbits hipsW in a circle when swinging the right hand!
                Vec3 hipsW = Add(cf.pos, Scl(Mul(cf.rot, piv), scale));
                slide = { targetW.x - hipsW.x, targetW.y - hipsW.y, 0.0f };
            } else {
                slide = { targetW.x - cf.pos.x, targetW.y - cf.pos.y, 0.0f };
            }
            const float wsSlide = fmaxf(CameraWorldScale(), 100.0f);
            float sl = Len(slide), maxSlide = fmaxf(5.0f * wsSlide, 1000.0f); // 5 m roomscale radius
            if (sl > maxSlide) slide = Scl(slide, maxSlide / sl);
        }
    }
    if (Len(slide) > 80.0f && g_robotComp && IsLiveObject(g_robotComp)) {
        static int oBoundsScale = -2;
        if (oBoundsScale == -2) oBoundsScale = PropOffset("Engine.PrimitiveComponent.BoundsScale");
        if (oBoundsScale > 0) {
            float bs = 1.0f;
            if (ReadMem(g_robotComp + oBoundsScale, &bs, 4) && isfinite(bs) && bs < 4.0f) {
                float wantBs = 4.0f;
                WriteMemSafe(g_robotComp + oBoundsScale, &wantBs, 4);
            }
        }
    }
    if (Len(slide) >= 0.05f) {
        Vec3 slideC = Scl(DirToComp(cf, slide), 1.0f / scale);
        for (int i = 0; i < n; i++) {
            float* b = a + i * 8;
            b[4] += slideC.x; b[5] += slideC.y; b[6] += slideC.z;
        }
        g_legsShift[0] = slideC.x; g_legsShift[1] = slideC.y; g_legsShift[2] = slideC.z;
    }

    static DWORD told = 0;
    static float s_lastLoggedSlide = 0.0f;
    const float curSlideLen = Len(slide);
    if (!liveDrawRefresh && (now - told > (g_legsLogFast ? 200u : 10000u) || fabsf(curSlideLen - s_lastLoggedSlide) > 60.0f)) {
        told = now;
        s_lastLoggedSlide = curSlideLen;
        float postHipsUU = actualWorldYawUU + turn;
        Log("body: vrik body: head %.1f body %.1f hips_pre %.1f hips_post %.1f turn %.1f deg, slide %.1f uu",
            head / deg, bodyYaw / deg, actualWorldYawUU / deg, WrapUU(postHipsUU) / deg, turn / deg, curSlideLen);
    }
}
// the pawn's pelvis yaw as play has it (low-passed out of scenes), now; the chosen puppet's
static float g_boneYawCal, g_pawnBoneYaw, g_puppetBoneYaw;
static bool g_boneYawCalOk;
static DWORD g_pawnBoneYawTick, g_puppetBoneYawTick;
static constexpr int kMaxPuppets = 16;
Puppet g_puppets[kMaxPuppets];
CRITICAL_SECTION g_puppetLock;
bool g_puppetLockInit;

static bool IsPlayerPuppet(uintptr_t comp, bool* outPlayerTag = nullptr, bool* outIsDmg = nullptr)
{
    if (outPlayerTag) *outPlayerTag = false;
    if (outIsDmg) *outIsDmg = false;
    static struct { uintptr_t comp, actor; bool ok, playerTag, isDmg; } seen[64];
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
    static SRWLOCK s_isPuppetSeenLock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&s_isPuppetSeenLock);
    int i = 0;
    for (; i < n; i++) if (seen[i].comp == comp && seen[i].actor == actor) break;
    if (i == n) {
        ReleaseSRWLockExclusive(&s_isPuppetSeenLock);
        bool ok = false, ptag = false, dmg = false;
        if (pkgAt && IsObject(actor) && IsA(actor, cls)) {
            uintptr_t set = ReadU32(actor + setOff);
            ok = IsObject(set) && Outermost(set) == pkgAt;
            char an[120] = "?", sn[120] = "?";
            ObjName(actor, an, sizeof an);
            ObjName(set, sn, sizeof sn);
            if (!ok && IsObject(set) && !strstr(sn, "BossAI") && !strstr(an, "BossAI")) {
                char ch[48] = "";
                BodyCharacterName(ch, sizeof ch);
                if (ch[0] && ContainsCI(sn, ch)) {
                    ok = true;
                } else if (ch[0]) {
                    // Strip DLC/variant skin suffixes (e.g. OptimusG1 -> Optimus, BruticusG2 -> Bruticus)
                    // so story cutscene puppets (RB_OptimusPrime_MESHSET) match the player cleanly in 1P.
                    char baseCh[48] = "";
                    strncpy_s(baseCh, ch, _TRUNCATE);
                    static const char* const kSkinSuffixes[] = {
                        "G1", "G2", "Retro", "DLC", "Damaged", "Dmg", "MP", "Prime"
                    };
                    bool stripped = true;
                    while (stripped) {
                        stripped = false;
                        size_t len = strlen(baseCh);
                        for (const char* sfx : kSkinSuffixes) {
                            size_t sl = strlen(sfx);
                            if (len > sl + 3 && _stricmp(baseCh + len - sl, sfx) == 0) {
                                baseCh[len - sl] = '\0';
                                stripped = true;
                                break;
                            }
                        }
                        len = strlen(baseCh);
                        while (len > 4 && baseCh[len - 1] >= '0' && baseCh[len - 1] <= '9') {
                            baseCh[--len] = '\0';
                            stripped = true;
                        }
                    }
                    if (strlen(baseCh) >= 4 && ContainsCI(sn, baseCh)) ok = true;
                }
            }
            ptag = (strstr(an, "Player") != nullptr) || (strstr(sn, "Player") != nullptr);
            dmg = ContainsCI(sn, "DMG_") || ContainsCI(sn, "_DMG");
            Log("body: cinematic puppet %s (%s)%s%s", an, sn, ok ? " - the player's" : "", dmg ? " [DMG]" : "");
        }
        AcquireSRWLockExclusive(&s_isPuppetSeenLock);
        if (n < 64) i = n++;
        else i = next++ % 64;
        seen[i].comp = comp; seen[i].actor = actor; seen[i].ok = ok; seen[i].playerTag = ptag; seen[i].isDmg = dmg;
    }
    const bool resOk = seen[i].ok;
    const bool resPtag = seen[i].playerTag;
    const bool resDmg = seen[i].isDmg;
    ReleaseSRWLockExclusive(&s_isPuppetSeenLock);
    if (outPlayerTag) *outPlayerTag = resPtag;
    if (outIsDmg) *outIsDmg = resDmg;
    return resOk && !(ReadU32(actor + hidOff) & hidMask);
}

static void NotePuppet(uintptr_t comp, float* a, int n)
{
    if (EngineIsMultiplayer(CameraPlayerPawn())) return;
    static int l2wOff = -2;
    if (l2wOff == -2) l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    int h = g_sk.head;
    bool playerTag = false, isDmg = false;
    if (l2wOff <= 0 || h < 0 || h >= n || n != g_sk.n || !IsPlayerPuppet(comp, &playerTag, &isDmg)) return;
    float m[16] = {};
    if (!ReadMem(comp + l2wOff, m, sizeof m)) {
        for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&m[i], &u, 4); }
    }
    const float* p = a + h * 8 + 4;
    Puppet q;
    q.comp = comp;
    for (int k = 0; k < 3; k++) q.head[k] = p[0] * m[k] + p[1] * m[4 + k] + p[2] * m[8 + k] + m[12 + k];
    q.yaw = MeshYaw(comp);
    q.boneYaw = g_sk.yawBone < n ? BoneCompYaw(a, g_sk.yawBone) : 0.0f;
    if (!FaceWorld(a, n, m, q.eye, q.face)) memset(q.face, 0, sizeof q.face);
    q.headRotOk = HeadRotWorld(a, n, m, q.headRot);
    q.playerTag = playerTag;
    q.isDmg = isDmg;
    q.isVeh = false;
    q.tick = GetTickCount();
    if (!g_puppetLockInit) return;
    EnterCriticalSection(&g_puppetLock);
    int slot = 0;
    for (int i = 0; i < kMaxPuppets; i++) {
        if (g_puppets[i].comp == comp) { slot = i; break; }
        if (g_puppets[i].tick < g_puppets[slot].tick) slot = i;
    }
    g_puppets[slot] = q;
    LeaveCriticalSection(&g_puppetLock);
    // the eyes are in this head: it shrinks away (the pawn's own head does the same in first person)
    if (CameraSceneOn() && g_puppetUsed == comp && GetTickCount() - g_puppetUsedTick < 750) {
        for (int i = 0; i < n; i++) {
            if (g_sk.hideRoot[i] != h) continue;
            float* b = a + i * 8;
            const float* t = a + h * 8;
            if (i != h) for (int k = 4; k < 7; k++) b[k] = t[k] + (b[k] - t[k]) * g_hideScale;
            b[7] *= g_hideScale;
        }
        // and its chest and shoulder pads under the eyes (what hangs on them stays: scale only; collapse clavicle/pre-shoulder kibble too)
        if (g_cfg.cutsceneHideChest) {
            FindArms(g_sk.mesh);
            int rb = g_isBruticus ? BruticusRotorBone() : -1;
            for (int i = 0; i < n; i++) {
                if (g_sk.hideRoot[i] >= 0) continue;
                if (g_sk.group[i] == 1) {
                    a[i * 8 + 7] *= g_hideScale;
                    continue;
                }
                for (int s = 0; s < 2; s++) {
                    if (g_arm[s].clav >= 0 && g_arm[s].shoulder >= 0 &&
                        IsUnder(i, g_arm[s].clav) && !IsUnder(i, g_arm[s].shoulder)) {
                        if (s == 0 && rb >= 0 && IsUnder(i, rb)) break;
                        ShrinkBone(a, i, g_hideScale, V3(a + g_arm[s].shoulder * 8 + 4));
                        break;
                    }
                }
            }
            if (g_isBruticus) HideBruticusShoulders(a, n);
        }
    }
}

static void NoteVehiclePuppet(uintptr_t comp, float* a, int n)
{
    if (EngineIsMultiplayer(CameraPlayerPawn())) return;
    static int l2wOff = -2;
    if (l2wOff == -2) l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    bool playerTag = false, isDmg = false;
    if (l2wOff <= 0 || n <= 0 || n != g_vsk.n || !IsPlayerPuppet(comp, &playerTag, &isDmg)) return;
    static uintptr_t s_vPupMesh = 0;
    static int s_vPupBone = 0;
    if (s_vPupMesh != g_vsk.mesh) {
        s_vPupMesh = g_vsk.mesh;
        s_vPupBone = 0;
        for (int i = 0; i < g_vsk.n; i++) {
            if (!strcmp(g_vsk.name[i], "C_Body_XB")) { s_vPupBone = i; break; }
        }
    }
    int bi = (s_vPupBone >= 0 && s_vPupBone < n) ? s_vPupBone : 0;
    float m[16] = {};
    if (!ReadMem(comp + l2wOff, m, sizeof m)) {
        for (int i = 0; i < 16; i++) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&m[i], &u, 4); }
    }
    const float* p = a + bi * 8 + 4;
    Vec3 vZ = Nrm(Vec3{ m[8], m[9], m[10] });
    if (vZ.x * vZ.x + vZ.y * vZ.y + vZ.z * vZ.z < 0.25f) vZ = { 0.0f, 0.0f, 1.0f };
    Vec3 vFwd = { m[4], m[5], 0.0f };
    float fl = sqrtf(vFwd.x * vFwd.x + vFwd.y * vFwd.y);
    if (fl > 0.1f) { vFwd.x /= fl; vFwd.y /= fl; }
    else { vFwd = { 0.0f, 0.0f, 0.0f }; }
    Puppet q = {};
    q.comp = comp;
    for (int k = 0; k < 3; k++) {
        float bp = p[0] * m[k] + p[1] * m[4 + k] + p[2] * m[8 + k] + m[12 + k];
        float upOff = (k == 0 ? vZ.x : k == 1 ? vZ.y : vZ.z) * 120.0f;
        q.head[k] = bp + upOff;
        q.eye[k] = q.head[k];
    }
    q.face[0] = vFwd.x; q.face[1] = vFwd.y; q.face[2] = 0.0f;
    q.yaw = MeshYaw(comp);
    q.boneYaw = 0.0f;
    q.headRotOk = false;
    q.playerTag = playerTag;
    q.isDmg = isDmg;
    q.isVeh = true;
    q.tick = GetTickCount();
    if (!g_puppetLockInit) return;
    EnterCriticalSection(&g_puppetLock);
    int slot = 0;
    for (int i = 0; i < kMaxPuppets; i++) {
        if (g_puppets[i].comp == comp) { slot = i; break; }
        if (g_puppets[i].tick < g_puppets[slot].tick) slot = i;
    }
    g_puppets[slot] = q;
    LeaveCriticalSection(&g_puppetLock);
}

static void UpdateBruticusShield(uintptr_t form, bool active)
{
    (void)form; (void)active;
}

static bool ContainsCI(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    for (; *hay; hay++) {
        const char* a = hay;
        const char* b = needle;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
        if (!*b) return true;
    }
    return false;
}

static volatile LONG g_nativeKickReq = 0;
static volatile LONG g_kickNotifyStartReq = 0;
static volatile LONG g_kickNotifyImpactReq = 0;
static volatile DWORD g_grimSlamImpactMs = 500;
static std::mutex g_dbgPlayAnimMtx;
static std::string g_dbgPlayAnimReq;
static uintptr_t g_cachedFullBodyComp = 0;
static uintptr_t g_cachedFullBodySlot = 0;
static uint32_t g_cachedBrutKickFName = 0;
static uintptr_t g_cachedGrimEquipSlot = 0;
static uint32_t g_cachedGrimEquipFName = 0;

struct BrutKickNotifyEntry {
    uintptr_t obj;
    float time;
    bool isStart;
    char clsName[48];
};
static BrutKickNotifyEntry g_brutKickNotifies[12] = {};
static int g_brutKickNotifyN = 0;
static uintptr_t g_brutKickNotifyComp = 0;
static uintptr_t g_brutKickAnimSeq = 0;

static uintptr_t FindSlotAnimNodeSequence(uintptr_t comp, uintptr_t fullBodySlot)
{
    static int s_childrenOff = -2, s_childAnimOff = -2, s_childSz = 0;
    static uintptr_t s_seqNodeCls = 0;
    if (s_childrenOff == -2) {
        s_childrenOff = PropOffset("Engine.AnimNodeBlendBase.Children");
        s_childAnimOff = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
        uintptr_t st = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        s_childSz = st ? (int)(ReadU32(st + 0x34) & 0xFFFF) : 0;
        s_seqNodeCls = FindObject("AnimNodeSequence", FindObject("Class"));
        if (s_childrenOff <= 0) s_childrenOff = 0x90;
        if (s_childAnimOff < 0) s_childAnimOff = 4;
        if (s_childSz < 8 || s_childSz > 64) s_childSz = 20;
    }
    if (!fullBodySlot || !IsLiveObject(fullBodySlot)) return 0;
    uintptr_t cData = ReadU32(fullBodySlot + s_childrenOff);
    uint32_t cNum = ReadU32(fullBodySlot + s_childrenOff + 4);
    if (cData < 0x10000 || cNum == 0 || cNum > 16) return 0;
    for (uint32_t i = 0; i < cNum; ++i) {
        uintptr_t child = ReadU32(cData + i * s_childSz + s_childAnimOff);
        if (!child || !IsLiveObject(child)) continue;
        if (s_seqNodeCls && !IsA(child, s_seqNodeCls)) continue;
        if (ReadU32(child + 0x28) == comp) return child;
    }
    // Fallback: return first live AnimNodeSequence child even if SkelComponent is set elsewhere
    for (uint32_t i = 0; i < cNum; ++i) {
        uintptr_t child = ReadU32(cData + i * s_childSz + s_childAnimOff);
        if (child && IsLiveObject(child) && (!s_seqNodeCls || IsA(child, s_seqNodeCls))) return child;
    }
    return 0;
}

static int InvokeBrutKickNotifies(uintptr_t comp, uintptr_t fullBodySlot, bool impact)
{
    if (!comp || !fullBodySlot || comp != g_brutKickNotifyComp || g_brutKickNotifyN <= 0) return 0;
    if (!IsLiveObject(comp) || !IsLiveObject(fullBodySlot)) return 0;
    uintptr_t nodeSeq = FindSlotAnimNodeSequence(comp, fullBodySlot);
    if (!nodeSeq || !IsLiveObject(nodeSeq)) return 0;
    // UAnimNotify::Notify(UAnimNodeSequence* NodeSeq) is at +0x10 vtable slot +0x58 (1 arg: nodeSeq + 0x10).
    // UHmAnimNotify_PlayEffect::Notify checks NodeSeq->SkelComponent (+0x28), NodeTotalWeight, and calls
    // UAnimNodeSequence::GetTimeLeft() (reads AnimSeq/CurrentTime/Rate) when bAutoDeactivate is set!
    static int s_totWeightOff = -2, s_animSeqOff = -2, s_curTimeOff = -2, s_rateOff = -2;
    if (s_totWeightOff == -2) {
        s_totWeightOff = PropOffset("Engine.AnimNode.NodeTotalWeight");
        s_animSeqOff = PropOffset("Engine.AnimNodeSequence.AnimSeq");
        s_curTimeOff = PropOffset("Engine.AnimNodeSequence.CurrentTime");
        s_rateOff = PropOffset("Engine.AnimNodeSequence.Rate");
    }
    uintptr_t savedSkelComp = ReadU32(nodeSeq + 0x28);
    if (savedSkelComp != comp) *(volatile uintptr_t*)(nodeSeq + 0x28) = comp;

    float savedWeight = 0.0f;
    bool patchedWeight = false;
    if (s_totWeightOff > 0) {
        uint32_t wu = ReadU32(nodeSeq + s_totWeightOff);
        memcpy(&savedWeight, &wu, 4);
        if (savedWeight < 0.99f) {
            float one = 1.0f;
            memcpy((void*)(nodeSeq + s_totWeightOff), &one, 4);
            patchedWeight = true;
        }
    }
    const bool haveSeq = (s_animSeqOff > 0 && g_brutKickAnimSeq && IsLiveObject(g_brutKickAnimSeq));
    uintptr_t savedSeq = haveSeq ? ReadU32(nodeSeq + s_animSeqOff) : 0;
    uint32_t savedTimeU = (haveSeq && s_curTimeOff > 0) ? ReadU32(nodeSeq + s_curTimeOff) : 0;
    uint32_t savedRateU = (haveSeq && s_rateOff > 0) ? ReadU32(nodeSeq + s_rateOff) : 0;

    typedef void(__thiscall* PFN_AnimNotify)(void* notifyPlus10, void* nodeSeqPlus10);
    int fired = 0;
    for (int i = 0; i < g_brutKickNotifyN; ++i) {
        const auto& e = g_brutKickNotifies[i];
        if (impact ? e.isStart : !e.isStart) continue;
        if (!e.obj || !IsLiveObject(e.obj)) continue;
        uintptr_t vt = ReadU32(e.obj + 0x10);
        uintptr_t fnAddr = vt >= 0x10000 ? ReadU32(vt + 0x58) : 0;
        if (fnAddr < 0x10000) continue;
        if (haveSeq) {
            *(volatile uintptr_t*)(nodeSeq + s_animSeqOff) = g_brutKickAnimSeq;
            if (s_curTimeOff > 0) memcpy((void*)(nodeSeq + s_curTimeOff), &e.time, 4);
            if (s_rateOff > 0) { float rOne = 1.0f; memcpy((void*)(nodeSeq + s_rateOff), &rOne, 4); }
        }
        __try {
            auto fn = (PFN_AnimNotify)fnAddr;
            fn((void*)(e.obj + 0x10), (void*)(nodeSeq + 0x10));
            fired++;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("body: Bruticus kick notify %s (%08X) faulted", e.clsName, (unsigned)e.obj);
        }
    }
    if (haveSeq) {
        *(volatile uintptr_t*)(nodeSeq + s_animSeqOff) = savedSeq;
        if (s_curTimeOff > 0) memcpy((void*)(nodeSeq + s_curTimeOff), &savedTimeU, 4);
        if (s_rateOff > 0) memcpy((void*)(nodeSeq + s_rateOff), &savedRateU, 4);
    }
    if (patchedWeight) memcpy((void*)(nodeSeq + s_totWeightOff), &savedWeight, 4);
    if (savedSkelComp != comp) *(volatile uintptr_t*)(nodeSeq + 0x28) = savedSkelComp;
    Log("body: %s native %s notifies fired (%d/%d, nodeSeq=%08X)",
        g_isGrimlock ? "Grimlock" : "Bruticus",
        impact ? "IMPACT" : "START", fired, g_brutKickNotifyN, (unsigned)nodeSeq);
    return fired;
}

static void DispatchBruticusNativeAnim(uintptr_t comp, uintptr_t fullBodySlot, uint32_t kickFName)
{
    if (!comp || !fullBodySlot || !IsLiveObject(comp) || !IsLiveObject(fullBodySlot)) return;
    DWORD now = GetTickCount();
    if (InterlockedExchange(&g_nativeKickReq, 0) || InterlockedExchange(&g_kickNotifyStartReq, 0)) {
        if (g_isGrimlock && !WeaponsTRexForm() && kickFName) {
            float dur = EnginePlaySlotAnim(fullBodySlot, kickFName, 1.10f, 0.08f, 0.22f, false, true, true);
            if (dur > 0.05f) g_nativeKickActiveUntil = now + (DWORD)(dur * 1000.0f);
            else g_nativeKickActiveUntil = now + 900u;
            char kn[96] = "-";
            FNameStr(kickFName, kn, sizeof kn);
            Log("body: Grimlock playing final combo ground-slam %s on FullBodyCustom (dur=%.2fs, impactMs=%u)",
                kn, dur, (unsigned)g_grimSlamImpactMs);
        }
        // Fire start notify (and for Bruticus keep procedural right-leg high-lift & stomp in HookCompose via BendLeg)
        InvokeBrutKickNotifies(comp, fullBodySlot, false);
    }
    if (InterlockedExchange(&g_kickNotifyImpactReq, 0)) {
        // Fire native impact notifies (ground slam FX + stomp/slam sound + camera shake)
        InvokeBrutKickNotifies(comp, fullBodySlot, true);
        if (g_isBruticus) g_brutKickSeq.fetch_add(1, std::memory_order_relaxed);
    }
    if (InterlockedExchange(&g_grimSwordDrawReq, 0)) {
        if (g_isGrimlock && !WeaponsTRexForm() && g_cachedGrimEquipSlot && g_cachedGrimEquipFName &&
            IsLiveObject(g_cachedGrimEquipSlot) && (g_nativeKickActiveUntil == 0 || (int)(g_nativeKickActiveUntil - now) <= 0)) {
            float dur = EnginePlaySlotAnim(g_cachedGrimEquipSlot, g_cachedGrimEquipFName, 1.0f, 0.05f, 0.16f, false, true, true);
            Log("body: Grimlock sword draw playing ADD_Melee_Equip on slot=%08X (dur=%.2fs)", (unsigned)g_cachedGrimEquipSlot, dur);
        }
    }
    std::string req;
    {
        std::lock_guard<std::mutex> lk(g_dbgPlayAnimMtx);
        if (!g_dbgPlayAnimReq.empty()) req.swap(g_dbgPlayAnimReq);
    }
    if (!req.empty()) {
        uint32_t fn = EngineFindAnimFName(comp, req.c_str());
        if (fn) {
            float dur = EnginePlaySlotAnim(fullBodySlot, fn, 1.0f, 0.08f, 0.20f, false, true, true);
            if (dur > 0.05f) g_nativeKickActiveUntil = now + (DWORD)(dur * 1000.0f);
        } else {
            Log("body: playanim \"%s\" not found in animsets", req.c_str());
        }
    }
}

static void CacheGiantKickNotifies(uintptr_t comp)
{
    if (!g_isBruticus && !g_isGrimlock) return;
    static uintptr_t s_dumpedAnimComp = 0;
    static uintptr_t s_fullBodySlot = 0;
    static uintptr_t s_grimEquipSlot = 0;
    static uint32_t s_giantKickFName = 0;
    static uint32_t s_grimEquipFName = 0;
    if (s_dumpedAnimComp != comp || g_brutKickNotifyComp != comp) {
        s_dumpedAnimComp = comp;
        s_fullBodySlot = 0;
        s_grimEquipSlot = 0;
        s_giantKickFName = 0;
        s_grimEquipFName = 0;
        g_brutKickNotifyN = 0;
        g_brutKickNotifyComp = comp;
        g_brutKickAnimSeq = 0;
        g_grimSlamImpactMs = 500u;
        static int animSetsOff = -2, seqsOff = -2, seqNameOff = -2, notifiesOff = -2, notifyCommentOff = -2, notifyObjOff = -2, notifyTimeOff = -2, notifyStructSz = 0;
        static uintptr_t sweepCls = 0;
        static int sweepSockOff = -2;
        static int mmOff = -2, msetOff = -2, atkArrOff = -2, combosOff = -2, comboAtksOff = -2, mAnimSetOff = -2;
        static int atkTypeOff = -2, atkAnimOff = -2, atkDmgOff = -2, atkStructSz = 0, comboStructSz = 0;
        static int formAnimOff = -2, formAddAnimOff = -2, playersOff = -2, pNodeNameOff = -2, pSlotOff = -2;
        if (animSetsOff == -2) {
            animSetsOff = PropOffset("Engine.SkeletalMeshComponent.animsets");
            seqsOff = PropOffset("Engine.AnimSet.Sequences");
            seqNameOff = PropOffset("Engine.AnimSequence.SequenceName");
            notifiesOff = PropOffset("Engine.AnimSequence.Notifies");
            notifyCommentOff = PropOffset("Engine.AnimSequence.AnimNotifyEvent.Comment");
            notifyObjOff = PropOffset("Engine.AnimSequence.AnimNotifyEvent.Notify");
            notifyTimeOff = PropOffset("Engine.AnimSequence.AnimNotifyEvent.Time");
            sweepCls = FindObject("TransGame.TnAnimNotify_ImpactDamageSweep");
            sweepSockOff = PropOffset("TransGame.TnAnimNotify_ImpactDamageSweep.SocketName");
            uintptr_t nfStruct = FindObject("Engine.AnimSequence.AnimNotifyEvent");
            notifyStructSz = nfStruct ? (int)(ReadU32(nfStruct + 0x34) & 0xFFFF) : 0;
            mmOff = PropOffset("TransGame.TnRobotForm._MeleeManager");
            msetOff = PropOffset("TransGame.TnMeleeManager._MeleeSet");
            atkArrOff = PropOffset("TransGame.TnMeleeSet.Attacks");
            combosOff = PropOffset("TransGame.TnMeleeSet.Combos");
            comboAtksOff = PropOffset("TransGame.TnMeleeSet.TnMeleeCombo.Attacks");
            mAnimSetOff = PropOffset("TransGame.TnMeleeSet.MeleeAnimSet");
            atkTypeOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.MeleeType");
            atkAnimOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.AnimName");
            atkDmgOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.Damage");
            uintptr_t atkStruct = FindObject("TransGame.TnMeleeSet.TnMeleeAttack");
            atkStructSz = atkStruct ? (int)(ReadU32(atkStruct + 0x34) & 0xFFFF) : 0;
            uintptr_t comboStruct = FindObject("TransGame.TnMeleeSet.TnMeleeCombo");
            comboStructSz = comboStruct ? (int)(ReadU32(comboStruct + 0x34) & 0xFFFF) : 0;
            formAnimOff = PropOffset("TransGame.TnRobotForm._Animator");
            formAddAnimOff = PropOffset("TransGame.TnRobotForm._AdditiveAnimator");
            playersOff = PropOffset("TransGame.TnRobotAnimator.Players");
            pNodeNameOff = PropOffset("TransGame.TnCustomAnimationPlayer.AnimNodeName");
            pSlotOff = PropOffset("TransGame.TnCustomAnimationPlayer.Slot");
        }
        uint32_t spwFName = 0, stompFName = 0, combo3bFName = 0, combo3aFName = 0, notifyStompFName = 0;
        uint32_t grimComboFinalFN = 0, grimCombo06FN = 0, grimCombo03FN = 0, grimChargeStrikeFN = 0;
        const char* who = g_isBruticus ? "Bruticus" : "Grimlock";
        uintptr_t form = ObjOuter(comp);
        uintptr_t mset = 0;
        if (form && mmOff > 0 && msetOff > 0) {
            uintptr_t mm = ReadU32(form + mmOff);
            mset = mm ? ReadU32(mm + msetOff) : 0;
            if (mset && IsObject(mset)) {
                char msn[96] = "?"; ObjName(mset, msn, sizeof msn);
                Log("body: %s MeleeManager %08X MeleeSet %08X (%s, atkSz=%d, comboSz=%d)",
                    who, (unsigned)mm, (unsigned)mset, msn, atkStructSz, comboStructSz);
                if (atkArrOff > 0 && atkStructSz >= 16 && atkStructSz <= 512 && atkTypeOff >= 0 && atkAnimOff >= 0) {
                    uintptr_t aData = ReadU32(mset + atkArrOff);
                    uint32_t aNum = ReadU32(mset + atkArrOff + 4);
                    for (uint32_t ai = 0; aData >= 0x10000 && ai < aNum && ai < 32; ++ai) {
                        uintptr_t elem = aData + ai * atkStructSz;
                        uint8_t mtype = (uint8_t)(ReadU32(elem + atkTypeOff) & 0xFF);
                        char animN[96] = "-";
                        FNameStr(ReadU32(elem + atkAnimOff), animN, sizeof animN);
                        float dmg = 0.0f;
                        if (atkDmgOff >= 0) { uint32_t u = ReadU32(elem + atkDmgOff); memcpy(&dmg, &u, 4); }
                        Log("body: %s MeleeSet.Attacks[%u]: MeleeType=%u AnimName=%s dmg=%.0f", who, ai, (unsigned)mtype, animN, dmg);
                    }
                }
                if (combosOff > 0 && comboAtksOff >= 0 && comboStructSz >= 12 && comboStructSz <= 256 &&
                    atkStructSz >= 16 && atkStructSz <= 512 && atkAnimOff >= 0) {
                    uintptr_t cData = ReadU32(mset + combosOff);
                    uint32_t cNum = ReadU32(mset + combosOff + 4);
                    for (uint32_t ci = 0; cData >= 0x10000 && ci < cNum && ci < 16; ++ci) {
                        uintptr_t ce = cData + ci * comboStructSz;
                        uintptr_t caData = ReadU32(ce + comboAtksOff);
                        uint32_t caNum = ReadU32(ce + comboAtksOff + 4);
                        for (uint32_t ai = 0; caData >= 0x10000 && ai < caNum && ai < 16; ++ai) {
                            uintptr_t ae = caData + ai * atkStructSz;
                            uint32_t fn = ReadU32(ae + atkAnimOff);
                            char animN[96] = "-";
                            FNameStr(fn, animN, sizeof animN);
                            float dmg = 0.0f;
                            if (atkDmgOff >= 0) { uint32_t u = ReadU32(ae + atkDmgOff); memcpy(&dmg, &u, 4); }
                            Log("body: %s MeleeSet.Combos[%u].Attacks[%u]: AnimName=%s dmg=%.0f", who, ci, ai, animN, dmg);
                            if (g_isGrimlock && ci == 0 && fn) grimComboFinalFN = fn;
                        }
                    }
                }
            }
        }
        int disabledWalkSweeps = 0;
        int disabledSpwSweeps = 0;
        auto dumpAnimSet = [&](const char* tag, uintptr_t aset) {
            if (!aset || !IsObject(aset) || seqsOff <= 0 || seqNameOff <= 0) return;
            char an[96] = "?";
            ObjName(aset, an, sizeof an);
            uintptr_t sqData = ReadU32(aset + seqsOff);
            uint32_t sqNum = ReadU32(aset + seqsOff + 4);
            if (sqData < 0x10000 || sqNum == 0 || sqNum > 512) return;
            std::string chunk;
            for (uint32_t qi = 0; qi < sqNum; ++qi) {
                uintptr_t seq = ReadU32(sqData + qi * 4);
                if (!seq || !IsObject(seq)) continue;
                uint32_t fnVal = ReadU32(seq + seqNameOff);
                char sn[96] = "";
                if (!FNameStr(fnVal, sn, sizeof sn)) ObjName(seq, sn, sizeof sn);
                if (!stompFName && (ContainsCI(sn, "stomp") || ContainsCI(sn, "kick"))) stompFName = fnVal;
                if (!combo3bFName && !_stricmp(sn, "Melee_Combo3b")) combo3bFName = fnVal;
                if (!combo3aFName && !_stricmp(sn, "Melee_Combo3a")) combo3aFName = fnVal;
                if (!spwFName && !_stricmp(sn, "Melee_SPW")) spwFName = fnVal;
                if (!grimCombo06FN && (!_stricmp(sn, "Melee_SwordCombo_06") || ContainsCI(sn, "SwordCombo_06"))) grimCombo06FN = fnVal;
                if (!grimCombo03FN && (!_stricmp(sn, "Melee_SwordCombo_03") || ContainsCI(sn, "SwordCombo_03"))) grimCombo03FN = fnVal;
                if (!grimChargeStrikeFN && !_stricmp(sn, "Melee_ChargeUp_Strike")) grimChargeStrikeFN = fnVal;
                if (g_isGrimlock && !s_grimEquipFName && !_stricmp(sn, "ADD_Melee_Equip")) s_grimEquipFName = fnVal;
                const bool isSpwSeq = g_isBruticus && !_stricmp(sn, "Melee_SPW");
                const bool isMeleeSeq = ContainsCI(sn, "Melee") || ContainsCI(sn, "Stomp") || ContainsCI(sn, "Kick") || ContainsCI(sn, "Slam");
                const bool isWalkLocomotion = g_isBruticus && !isMeleeSeq;
                if (notifiesOff > 0 && notifyStructSz >= 12 && notifyStructSz <= 64) {
                    uintptr_t nData = ReadU32(seq + notifiesOff);
                    uint32_t nNum = ReadU32(seq + notifiesOff + 4);
                    for (uint32_t ni = 0; nData >= 0x10000 && ni < nNum && ni < 32; ) {
                        uintptr_t elem = nData + ni * notifyStructSz;
                        char cn[96] = "";
                        if (notifyCommentOff >= 0) FNameStr(ReadU32(elem + notifyCommentOff), cn, sizeof cn);
                        uintptr_t nfObj = (notifyObjOff >= 0) ? ReadU32(elem + notifyObjOff) : 0;
                        float nfTime = 0.0f;
                        if (notifyTimeOff >= 0) { uint32_t tu = ReadU32(elem + notifyTimeOff); memcpy(&nfTime, &tu, 4); }
                        char nfCls[96] = "", sockN[96] = "";
                        bool isSweep = false;
                        if (nfObj && IsObject(nfObj)) {
                            uintptr_t nfC = ObjClass(nfObj);
                            ObjName(nfC, nfCls, sizeof nfCls);
                            isSweep = (sweepCls && IsA(nfObj, sweepCls)) || ContainsCI(nfCls, "DamageSweep") ||
                                      ContainsCI(nfCls, "HitRadius") || ContainsCI(nfCls, "ImpactDamageSweep");
                            if (isSweep && sweepSockOff > 0) FNameStr(ReadU32(nfObj + sweepSockOff), sockN, sizeof sockN);
                        }
                        if (isSpwSeq) {
                            Log("body: Bruticus Melee_SPW (%s/%s) notify[%u]: t=%.3f cls=%s sock=%s comment=%s",
                                tag, an, ni, nfTime, nfCls[0] ? nfCls : "-", sockN[0] ? sockN : "-", cn[0] ? cn : "-");
                        }
                        const bool isLocDamage = isSweep || (isWalkLocomotion && ContainsCI(nfCls, "HurtRadius"));
                        if ((isWalkLocomotion && isLocDamage && notifyObjOff >= 0) || (isSpwSeq && isSweep && notifyObjOff >= 0)) {
                            if (ni + 1 < nNum) {
                                memmove((void*)elem, (const void*)(elem + notifyStructSz), (size_t)(nNum - ni - 1) * notifyStructSz);
                            }
                            --nNum;
                            *(volatile uint32_t*)(seq + notifiesOff + 4) = nNum;
                            if (isSpwSeq) disabledSpwSweeps++;
                            else disabledWalkSweeps++;
                            continue;
                        }
                        if (isMeleeSeq && (nfObj || cn[0])) {
                            const bool isGrimFinalMatch = g_isGrimlock && !ContainsCI(nfCls, "DamageSweep") &&
                                ((grimComboFinalFN && fnVal == grimComboFinalFN) ||
                                 (!grimComboFinalFN && (ContainsCI(sn, "SwordCombo_03") || ContainsCI(sn, "SwordCombo_06") || ContainsCI(sn, "Slam"))));
                            const bool isBrutCombo = g_isBruticus && !_stricmp(sn, "Melee_Combo3b");
                            if (isBrutCombo || isGrimFinalMatch) {
                                if (grimComboFinalFN && fnVal == grimComboFinalFN && g_brutKickAnimSeq != seq) {
                                    g_brutKickNotifyN = 0;
                                    g_brutKickAnimSeq = seq;
                                    g_grimSlamImpactMs = 500u;
                                } else if (!g_brutKickAnimSeq) {
                                    g_brutKickAnimSeq = seq;
                                }
                                if (nfObj && IsLiveObject(nfObj) && nfTime <= 1.85f && g_brutKickNotifyN < 12) {
                                    if (ContainsCI(nfCls, "PlayEffect") || ContainsCI(nfCls, "Sound") ||
                                        ContainsCI(nfCls, "CameraShake") || (g_isGrimlock && ContainsCI(nfCls, "Decal"))) {
                                        auto& dst = g_brutKickNotifies[g_brutKickNotifyN++];
                                        dst.obj = nfObj;
                                        dst.time = nfTime;
                                        dst.isStart = (nfTime < 0.28f);
                                        strncpy_s(dst.clsName, nfCls, _TRUNCATE);
                                        if (g_isGrimlock && !dst.isStart && (ContainsCI(nfCls, "PlayEffect") || ContainsCI(nfCls, "Decal"))) {
                                            DWORD ms = (DWORD)(nfTime * 1000.0f / 1.10f);
                                            if (ms >= 250u && ms <= 1500u) g_grimSlamImpactMs = ms;
                                        }
                                    }
                                }
                            }
                            if (!notifyStompFName &&
                                (ContainsCI(sockN, "FootStomp") || ContainsCI(sockN, "LeftFoot") ||
                                 ContainsCI(sockN, "RightFoot") || ContainsCI(cn, "stomp") || ContainsCI(cn, "kick"))) {
                                notifyStompFName = fnVal;
                            }
                        }
                        ++ni;
                    }
                }
                if (strstr(an, who)) {
                    if (!chunk.empty()) chunk += ", ";
                    chunk += sn;
                    if (chunk.size() >= 360 || qi + 1 == sqNum) {
                        Log("body: %s %s %s: [%s]", who, tag, an, chunk.c_str());
                        chunk.clear();
                    }
                }
            }
        };
        if (animSetsOff > 0 && seqsOff > 0 && seqNameOff > 0) {
            uintptr_t asData = ReadU32(comp + animSetsOff);
            uint32_t asNum = ReadU32(comp + animSetsOff + 4);
            if (asData >= 0x10000 && asNum <= 32) {
                for (uint32_t si = 0; si < asNum; ++si) {
                    char tag[32]; sprintf_s(tag, "AnimSet[%u]", si);
                    dumpAnimSet(tag, ReadU32(asData + si * 4));
                }
            }
        }
        if (mset && IsObject(mset) && mAnimSetOff > 0) dumpAnimSet("MeleeAnimSet", ReadU32(mset + mAnimSetOff));
        if (disabledWalkSweeps > 0) {
            Log("body: Bruticus passive walk-crush DISABLED: neutralized %d TnAnimNotify_ImpactDamageSweep notifies on locomotion sequences",
                disabledWalkSweeps);
        }
        if (disabledSpwSweeps > 0) {
            Log("body: Bruticus Melee_SPW premature sweeps DISABLED: neutralized %d TnAnimNotify_ImpactDamageSweep notifies",
                disabledSpwSweeps);
        }
        if (g_isGrimlock) {
            s_giantKickFName = grimComboFinalFN ? grimComboFinalFN : (grimCombo03FN ? grimCombo03FN : (grimCombo06FN ? grimCombo06FN : grimChargeStrikeFN));
            if (!s_grimEquipFName) s_grimEquipFName = EngineFindAnimFName(comp, "ADD_Melee_Equip");
        } else {
            s_giantKickFName = combo3bFName ? combo3bFName : (combo3aFName ? combo3aFName : (stompFName ? stompFName : (notifyStompFName ? notifyStompFName : spwFName)));
        }
        auto scanPlayers = [&](uintptr_t anim, const char* lbl) {
            if (!anim || !IsObject(anim) || playersOff <= 0 || pNodeNameOff < 0 || pSlotOff < 0) return;
            uintptr_t pData = ReadU32(anim + playersOff);
            uint32_t pNum = ReadU32(anim + playersOff + 4);
            for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 16; ++pi) {
                uintptr_t pl = ReadU32(pData + pi * 4);
                if (!pl || !IsObject(pl)) continue;
                char nn[96] = "-"; FNameStr(ReadU32(pl + pNodeNameOff), nn, sizeof nn);
                uintptr_t sl = ReadU32(pl + pSlotOff);
                if (!sl || !IsObject(sl)) continue;
                if (!strcmp(nn, "FullBodyCustom")) s_fullBodySlot = sl;
                if (g_isGrimlock) {
                    if (!s_grimEquipSlot && (ContainsCI(nn, "Additive") || ContainsCI(nn, "RightArm") || ContainsCI(nn, "UpperBody") || !strcmp(lbl, "Additive")))
                        s_grimEquipSlot = sl;
                    Log("body: Grimlock %s Player[%u]: AnimNodeName=%s Slot=%08X", lbl, pi, nn, (unsigned)sl);
                }
            }
        };
        if (form && formAnimOff > 0) scanPlayers(ReadU32(form + formAnimOff), "Main");
        if (form && formAddAnimOff > 0) scanPlayers(ReadU32(form + formAddAnimOff), "Additive");
        if (!s_grimEquipSlot) s_grimEquipSlot = s_fullBodySlot;
        char kickNm[96] = "-"; if (s_giantKickFName) FNameStr(s_giantKickFName, kickNm, sizeof kickNm);
        Log("body: %s kick notify cache ready (%d notifies, kick=%s, impactMs=%u, slot=%08X, equipSlot=%08X, equipFn=%08X, seq=%08X)",
            who, g_brutKickNotifyN, kickNm, (unsigned)g_grimSlamImpactMs,
            (unsigned)s_fullBodySlot, (unsigned)s_grimEquipSlot, (unsigned)s_grimEquipFName, (unsigned)g_brutKickAnimSeq);
    }
    g_cachedFullBodyComp = comp;
    g_cachedFullBodySlot = s_fullBodySlot;
    g_cachedBrutKickFName = s_giantKickFName;
    g_cachedGrimEquipSlot = s_grimEquipSlot;
    g_cachedGrimEquipFName = s_grimEquipFName;
    DispatchBruticusNativeAnim(comp, s_fullBodySlot, s_giantKickFName);
}

// Keep every real in-game Bruticus Vortex rotor shield FX (Heliblade_Shield_FX) visible and scaled up cleanly
// against ArmFit forearm shrinking without ever stalling HookCompose with a full ObjCount() sweep.
static void UpdateBruticusHelibladeFX(uintptr_t comp)
{
    if (!g_isBruticus) return;
    static uintptr_t s_heliPscs[8], s_loggedAttPscs[16], s_loggedIdlePscs[16];
    static bool s_loggedActSlot[8];
    static int s_heliN = 0, s_loggedAttN = 0, s_loggedIdleN = 0;
    static uint32_t s_heliCursor = 0;
    static uintptr_t s_heliMesh = 0;
    static DWORD s_ltStartAt = 0;
    static bool s_loggedSettled = false;
    static int s_tmplOff = -2, s_scOff = -2, s_hidOff = -2, s_actOff = -2, s_attOff = -2;
    static int s_onsOff = -2, s_reattOff = -2, s_l2wOff = -2, s_bndOff = -2;
    static int s_absSOff = -2, s_absTOff = -2, s_absROff = -2, s_transOff = -2, s_rotOff = -2;
    static uint32_t s_hidMask = 0, s_actMask = 0, s_onsMask = 0, s_reattMask = 0, s_absSMask = 0;
    static uint32_t s_absTMask = 0, s_absRMask = 0;
    static uintptr_t s_pscCls = 0, s_hmPscCls = 0;
    if (s_tmplOff == -2) {
        s_tmplOff = PropOffset("Engine.ParticleSystemComponent.Template");
        s_scOff = PropOffset("Engine.PrimitiveComponent.Scale");
        s_hidOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &s_hidMask);
        s_actOff = PropOffset("Engine.ParticleSystemComponent.bIsActive", &s_actMask);
        s_attOff = PropOffset("Engine.SkeletalMeshComponent.Attachments");
        s_onsOff = PropOffset("Engine.PrimitiveComponent.bOwnerNoSee", &s_onsMask);
        s_reattOff = PropOffset("Engine.ActorComponent.bNeedsReattach", &s_reattMask);
        s_absSOff = PropOffset("Engine.PrimitiveComponent.AbsoluteScale", &s_absSMask);
        s_absTOff = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &s_absTMask);
        s_absROff = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &s_absRMask);
        s_transOff = PropOffset("Engine.PrimitiveComponent.Translation");
        s_rotOff = PropOffset("Engine.PrimitiveComponent.Rotation");
        s_l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        s_bndOff = PropOffset("Engine.PrimitiveComponent.Bounds");
        s_pscCls = FindObject("Engine.ParticleSystemComponent");
        s_hmPscCls = FindObject("HM_Engine.HmParticleSystemComponent");
        if (s_tmplOff <= 0) s_tmplOff = 0x1E4;
        if (s_scOff <= 0) s_scOff = 0x1A8;
    }
    if (!s_pscCls || s_tmplOff <= 0 || s_scOff <= 0) return;

    if (s_heliMesh != g_sk.mesh) {
        s_heliN = 0;
        s_heliCursor = 0;
        s_loggedAttN = 0;
        s_loggedIdleN = 0;
        memset(s_loggedActSlot, 0, sizeof s_loggedActSlot);
        s_ltStartAt = 0;
        s_loggedSettled = false;
        s_heliMesh = g_sk.mesh;
    }

    auto isPscClass = [&](uintptr_t obj) {
        if (!obj || !IsObject(obj)) return false;
        uintptr_t oc = ObjClass(obj);
        return oc == s_pscCls || (s_hmPscCls && oc == s_hmPscCls) || IsA(obj, s_pscCls);
    };
    auto addHeliPsc = [&](uintptr_t obj) {
        for (int i = 0; i < s_heliN; i++) if (s_heliPscs[i] == obj) return;
        if (s_heliN < 8) s_heliPscs[s_heliN++] = obj;
    };
    auto applyShieldPsc = [&](uintptr_t p, float invF) {
        bool dirty = false;
        int dummyB[4];
        if (BruticusBladeBones(dummyB)) {
            if (s_hidOff > 0 && s_hidMask) {
                bool okH = false;
                uint32_t hv = ReadU32(p + s_hidOff, &okH);
                if (okH && !(hv & s_hidMask)) {
                    *(volatile uint32_t*)(p + s_hidOff) = hv | s_hidMask;
                    dirty = true;
                }
            }
            if (dirty && IsComponentAttached(p)) SafeMarkNeedsReattach(p, s_reattOff, s_reattMask);
            return;
        }
        if (s_hidOff > 0 && s_hidMask) {
            bool okH = false;
            uint32_t hv = ReadU32(p + s_hidOff, &okH);
            if (okH && (hv & s_hidMask)) {
                *(volatile uint32_t*)(p + s_hidOff) = hv & ~s_hidMask;
                dirty = true;
            }
        }
        if (s_onsOff > 0 && s_onsMask) {
            bool okO = false;
            uint32_t ov = ReadU32(p + s_onsOff, &okO);
            if (okO && (ov & s_onsMask)) {
                *(volatile uint32_t*)(p + s_onsOff) = ov & ~s_onsMask;
                dirty = true;
            }
        }
        if (s_absSOff > 0 && s_absSMask) {
            bool okA = false;
            uint32_t av = ReadU32(p + s_absSOff, &okA);
            if (okA && (av & s_absSMask)) {
                *(volatile uint32_t*)(p + s_absSOff) = av & ~s_absSMask;
                dirty = true;
            }
        }
        const float targetScale = 0.85f;
        bool okS = false;
        uint32_t curU = ReadU32(p + s_scOff, &okS);
        if (okS) {
            float curS = 1.0f;
            memcpy(&curS, &curU, sizeof curS);
            if (fabsf(curS - targetScale) > 0.05f) {
                *(volatile float*)(p + s_scOff) = targetScale;
                dirty = true;
            }
        }
        if (g_brutShieldWorldOk && s_absTOff > 0 && s_absTMask && s_transOff > 0) {
            bool okT = false;
            uint32_t tv = ReadU32(p + s_absTOff, &okT);
            if (okT && !(tv & s_absTMask)) {
                *(volatile uint32_t*)(p + s_absTOff) = tv | s_absTMask;
                dirty = true;
            }
            *(volatile float*)(p + s_transOff + 0) = g_brutShieldWorldPos.x;
            *(volatile float*)(p + s_transOff + 4) = g_brutShieldWorldPos.y;
            *(volatile float*)(p + s_transOff + 8) = g_brutShieldWorldPos.z;
            if (s_absROff > 0 && s_absRMask && s_rotOff > 0) {
                bool okR2 = false;
                uint32_t rv2 = ReadU32(p + s_absROff, &okR2);
                if (okR2 && !(rv2 & s_absRMask)) {
                    *(volatile uint32_t*)(p + s_absROff) = rv2 | s_absRMask;
                    dirty = true;
                }
                Vec3 fx = g_brutShieldWorldRot.col(0);
                int rPitch = (int)(atan2f(fx.z, sqrtf(fx.x * fx.x + fx.y * fx.y)) * (65536.0f / 6.2831853f)) & 0xFFFF;
                int rYaw   = (int)(atan2f(fx.y, fx.x) * (65536.0f / 6.2831853f)) & 0xFFFF;
                *(volatile int*)(p + s_rotOff + 0) = rPitch;
                *(volatile int*)(p + s_rotOff + 4) = rYaw;
                *(volatile int*)(p + s_rotOff + 8) = 0;
            }
        }
        if (dirty && IsComponentAttached(p)) SafeMarkNeedsReattach(p, s_reattOff, s_reattMask);
    };
    auto logAttachedPsc = [&](const char* tag, uintptr_t v, const char* tn, uint32_t fnameVal, const char* fallbackBone) {
        char bn[64] = "?";
        if (fnameVal) FNameStr(fnameVal, bn, sizeof bn);
        else if (fallbackBone) strcpy_s(bn, fallbackBone);
        bool act = s_actOff > 0 && s_actMask && (ReadU32(v + s_actOff) & s_actMask) != 0;
        bool hid = s_hidOff > 0 && s_hidMask && (ReadU32(v + s_hidOff) & s_hidMask) != 0;
        bool ons = s_onsOff > 0 && s_onsMask && (ReadU32(v + s_onsOff) & s_onsMask) != 0;
        uint32_t su = ReadU32(v + s_scOff);
        float sc = 1.0f;
        memcpy(&sc, &su, sizeof sc);
        float pos[3] = {}, bndR = 0.0f;
        if (s_l2wOff > 0) {
            for (int k = 0; k < 3; k++) {
                uint32_t u = ReadU32(v + s_l2wOff + (12 + k) * 4);
                memcpy(&pos[k], &u, sizeof pos[k]);
            }
        }
        if (s_bndOff > 0) {
            uint32_t u = ReadU32(v + s_bndOff + 24);
            memcpy(&bndR, &u, sizeof bndR);
        }
        float dx = pos[0] - g_gripWorld[0][0], dy = pos[1] - g_gripWorld[0][1], dz = pos[2] - g_gripWorld[0][2];
        float dHand = sqrtf(dx * dx + dy * dy + dz * dz);
        Log("body: Bruticus attached PSC[%s] %08X tmpl=%s bone=%s act=%d hid=%d ons=%d scale=%.2f pos=(%.0f %.0f %.0f) bndR=%.0f dHand=%.0f",
            tag, (unsigned)v, tn, bn, act ? 1 : 0, hid ? 1 : 0, ons ? 1 : 0, sc, pos[0], pos[1], pos[2], bndR, dHand);
    };

    const bool shOn = VRBruticusShieldActive();
    const DWORD now = GetTickCount();
    const float rf = (g_armFitOn[0] && g_armFit[0] > 0.15f) ? g_armFit[0] : 0.44f;
    const float invF = fminf(fmaxf(1.25f / rf, 1.05f), 2.80f);

    uintptr_t attData = (s_attOff > 0) ? ReadU32(comp + s_attOff) : 0;
    uint32_t attNum = (s_attOff > 0) ? ReadU32(comp + s_attOff + 4) : 0;
    if (attData < 0x10000 || attNum == 0 || attNum > 64) attNum = 0;

    if (!shOn) {
        if (s_ltStartAt) {
            memset(s_loggedActSlot, 0, sizeof s_loggedActSlot);
            s_loggedAttN = 0;
            s_ltStartAt = 0;
            s_loggedSettled = false;
        }
        return;   // Zero per-frame work when Vortex rotor shield is NOT active!
    }

    if (!s_ltStartAt) { s_ltStartAt = now ? now : 1; s_loggedSettled = false; }
    const bool logSettledNow = !s_loggedSettled && s_ltStartAt && (now - s_ltStartAt >= 500);
    if (logSettledNow) s_loggedSettled = true;
    if (attNum > 0) {
        for (uint32_t j = 0; j < attNum; j++) {
            uintptr_t v = ReadU32(attData + j * 0x30u);
            if (!isPscClass(v)) continue;
            uintptr_t t = ReadU32(v + s_tmplOff);
            char tn[96] = "?";
            if (t) ObjName(t, tn, sizeof tn);
            if (!ContainsCI(tn, "heliblade") && !ContainsCI(tn, "rotor")) continue;
            addHeliPsc(v);
            applyShieldPsc(v, invF);
            bool loggedAtt = false;
            for (int li = 0; li < s_loggedAttN; li++) if (s_loggedAttPscs[li] == v) { loggedAtt = true; break; }
            if (!loggedAtt && s_loggedAttN < 16) {
                s_loggedAttPscs[s_loggedAttN++] = v;
                logAttachedPsc("LT", v, tn, ReadU32(attData + j * 0x30u + 4), nullptr);
            }
            if (logSettledNow) {
                logAttachedPsc("LT+500ms", v, tn, ReadU32(attData + j * 0x30u + 4), nullptr);
            }
        }
    }

    // Sliced GObjects scan ONLY while shield is active AND no pooled Heliblade PSC has been discovered yet!
    if (s_heliN == 0) {
        uint32_t tot = ObjCount();
        if (tot > 0) {
            for (int step = 0; step < 256; step++) {
                uintptr_t o = ObjAt(s_heliCursor);
                s_heliCursor = (s_heliCursor + 1 < tot) ? (s_heliCursor + 1) : 0;
                if (!o || !IsObject(o)) continue;
                uintptr_t oc = ObjClass(o);
                if (oc != s_pscCls && (!s_hmPscCls || oc != s_hmPscCls)) continue;
                uintptr_t t = ReadU32(o + s_tmplOff);
                char tn[96] = "";
                if (!t || !ObjName(t, tn, sizeof tn)) continue;
                if (ContainsCI(tn, "heliblade") || ContainsCI(tn, "rotor"))
                    addHeliPsc(o);
            }
        }
    }

    if (s_heliN > 0) {
        const bool logPoolSettled = !s_loggedSettled && s_ltStartAt && (now - s_ltStartAt >= 500);
        if (logPoolSettled) s_loggedSettled = true;
        for (int k = 0; k < s_heliN; k++) {
            uintptr_t p = s_heliPscs[k];
            if (!isPscClass(p)) continue;
            bool act = s_actOff > 0 && s_actMask && (ReadU32(p + s_actOff) & s_actMask) != 0;
            uint32_t attBone = 0;
            bool att = false;
            if (attNum > 0) {
                for (uint32_t j = 0; j < attNum; j++) {
                    if (ReadU32(attData + j * 0x30u) == p) {
                        att = true;
                        attBone = ReadU32(attData + j * 0x30u + 4);
                        break;
                    }
                }
            }
            if (!act && !att) continue;
            applyShieldPsc(p, invF);
            uintptr_t t = ReadU32(p + s_tmplOff);
            char tn[96] = "?";
            if (t) ObjName(t, tn, sizeof tn);
            if (!s_loggedActSlot[k]) {
                s_loggedActSlot[k] = true;
                Log("body: Bruticus active Heliblade_Shield_FX PSC %08X (tmpl=%s act=%d att=%d scale=%.2f)",
                    (unsigned)p, tn, act ? 1 : 0, att ? 1 : 0, invF);
            }
            if (logPoolSettled && !att) {
                logAttachedPsc("LT+500ms", p, tn, attBone, "pool");
            }
        }
    }
}

// Stage 4.1: Align Bruticus's FlamethrowerTorch_FX particle stream 1:1 with the VR aim ray & Blast Off barrel.
// Caches discovered FlamethrowerTorch_FX PSC pointers (refreshes every 250 ms or on mesh change -> near-zero CPU!).
static void AlignBruticusFlamethrowerFX(uintptr_t comp, const float* a = nullptr, int n = 0, int nozzleBone = -1)
{
    if (!g_isBruticus || !g_armSolved[1]) return;
    static int s_attOff = -2, s_tmplOff = -2, s_actOff = -2, s_absTOff = -2, s_absROff = -2, s_absSOff = -2;
    static int s_transOff = -2, s_rotOff = -2, s_scOff = -2, s_l2wOff = -2, s_reattOff = -2;
    static int s_sockLocOff = -2, s_sockDirOff = -2, s_pawnWepOff = -2;
    static uint32_t s_actMask = 0, s_absTMask = 0, s_absRMask = 0, s_absSMask = 0, s_reattMask = 0;
    static uintptr_t s_pscCls = 0, s_hmPscCls = 0, s_flameWepCls = 0;
    static uintptr_t s_flameMesh = 0;
    static uintptr_t s_flamePscs[8] = {};
    static int s_flamePscN = 0;
    static DWORD s_scanAt = 0;
    static uintptr_t s_reattached[8] = {};
    static int s_reattachedN = 0;
    static DWORD s_logAt = 0;
    if (s_attOff == -2) {
        s_attOff = PropOffset("Engine.SkeletalMeshComponent.Attachments");
        s_tmplOff = PropOffset("Engine.ParticleSystemComponent.Template");
        s_actOff = PropOffset("Engine.ParticleSystemComponent.bIsActive", &s_actMask);
        s_absTOff = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &s_absTMask);
        s_absROff = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &s_absRMask);
        s_absSOff = PropOffset("Engine.PrimitiveComponent.AbsoluteScale", &s_absSMask);
        s_transOff = PropOffset("Engine.PrimitiveComponent.Translation");
        s_rotOff = PropOffset("Engine.PrimitiveComponent.Rotation");
        s_scOff = PropOffset("Engine.PrimitiveComponent.Scale");
        s_l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        s_reattOff = PropOffset("Engine.ActorComponent.bNeedsReattach", &s_reattMask);
        s_sockLocOff = PropOffset("TransGame.TnWeaponFlamethrower.FlameSocketLocation");
        s_sockDirOff = PropOffset("TransGame.TnWeaponFlamethrower.FlameSocketDirection");
        s_pawnWepOff = PropOffset("Engine.Pawn.weapon");
        s_pscCls = FindObject("Engine.ParticleSystemComponent");
        s_hmPscCls = FindObject("HM_Engine.HmParticleSystemComponent");
        s_flameWepCls = FindObject("TransGame.TnWeaponFlamethrower");
    }
    if (!s_pscCls || s_attOff <= 0 || s_tmplOff <= 0 || s_transOff <= 0 || s_rotOff <= 0 || s_l2wOff <= 0) return;

    auto isPsc = [&](uintptr_t obj) {
        if (!obj || !IsObject(obj)) return false;
        uintptr_t oc = ObjClass(obj);
        return oc == s_pscCls || (s_hmPscCls && oc == s_hmPscCls) || IsA(obj, s_pscCls);
    };
    const DWORD now = GetTickCount();
    if (s_flameMesh != g_sk.mesh) {
        s_reattachedN = 0;
        s_flamePscN = 0;
        s_scanAt = 0;
        s_flameMesh = g_sk.mesh;
    }
    int aimP = 0, aimY = 0;
    if (!CameraAimRotation(aimP, aimY)) return;
    Mat3 aimM = RotatorToMat(aimP, aimY, 0);
    Vec3 aimFwd = aimM.col(0), aimRight = aimM.col(1), aimUp = aimM.col(2);
    // Anchor on the transformed Blast Off nozzle bone when equipped so flame pours straight from the tip.
    const float nozzleFwd = fmaxf(0.10f * CameraWorldScale(), 70.0f);
    float nozzle[3] = {
        g_gripWorld[1][0] + aimFwd.x * nozzleFwd,
        g_gripWorld[1][1] + aimFwd.y * nozzleFwd,
        g_gripWorld[1][2] + aimFwd.z * nozzleFwd
    };
    if (a && nozzleBone >= 0 && nozzleBone < n) {
        float l2wComp[16] = {};
        if (ReadMem(comp + s_l2wOff, l2wComp, sizeof l2wComp)) {
            BodyCompFrameNow(comp, l2wComp);
            Vec3 cx = V3(l2wComp), cy = V3(l2wComp + 4), cz = V3(l2wComp + 8);
            float cScale = Len(cx);
            if (cScale > 0.01f) {
                Mat3 cRot = FromCols(Nrm(cx), Nrm(cy), Nrm(cz));
                Vec3 nbW = Add(V3(l2wComp + 12), Scl(Mul(cRot, V3(a + nozzleBone * 8 + 4)), cScale));
                nozzle[0] = nbW.x + aimFwd.x * (0.04f * CameraWorldScale());
                nozzle[1] = nbW.y + aimFwd.y * (0.04f * CameraWorldScale());
                nozzle[2] = nbW.z + aimFwd.z * (0.04f * CameraWorldScale());
            }
        }
    }
    int rot[3] = { aimP, aimY, 0 };
    float l2w[16] = {
        aimFwd.x,   aimFwd.y,   aimFwd.z,   0.0f,
        aimRight.x, aimRight.y, aimRight.z, 0.0f,
        aimUp.x,    aimUp.y,    aimUp.z,    0.0f,
        nozzle[0],  nozzle[1],  nozzle[2],  1.0f
    };

    // Refresh cached FlamethrowerTorch_FX list at most every 250 ms (instead of scanning Attachments every frame!)
    if (s_flamePscN == 0 || now - s_scanAt >= 250) {
        s_scanAt = now;
        s_flamePscN = 0;
        uintptr_t attData = ReadU32(comp + s_attOff);
        uint32_t attNum = ReadU32(comp + s_attOff + 4);
        if (attData >= 0x10000 && attNum > 0 && attNum <= 64) {
            for (uint32_t j = 0; j < attNum; j++) {
                uintptr_t v = ReadU32(attData + j * 0x30u);
                if (!isPsc(v)) continue;
                uintptr_t t = ReadU32(v + s_tmplOff);
                char tn[96] = "";
                if (!t || !ObjName(t, tn, sizeof tn) || !ContainsCI(tn, "FlamethrowerTorch")) continue;
                bool dup = false;
                for (int k = 0; k < s_flamePscN; ++k) if (s_flamePscs[k] == v) { dup = true; break; }
                if (!dup && s_flamePscN < 8) s_flamePscs[s_flamePscN++] = v;
            }
        }
    }

    for (int k = 0; k < s_flamePscN; ++k) {
        uintptr_t v = s_flamePscs[k];
        if (!isPsc(v)) continue;
        bool seen = false;
        for (int ri = 0; ri < s_reattachedN; ++ri) if (s_reattached[ri] == v) { seen = true; break; }
        if (s_absTOff > 0 && s_absTMask) *(volatile uint32_t*)(v + s_absTOff) = ReadU32(v + s_absTOff) | s_absTMask;
        if (s_absROff > 0 && s_absRMask) *(volatile uint32_t*)(v + s_absROff) = ReadU32(v + s_absROff) | s_absRMask;
        if (s_absSOff > 0 && s_absSMask) *(volatile uint32_t*)(v + s_absSOff) = ReadU32(v + s_absSOff) | s_absSMask;
        memcpy((void*)(v + s_transOff), nozzle, sizeof nozzle);
        memcpy((void*)(v + s_rotOff), rot, sizeof rot);
        if (s_scOff > 0) *(volatile float*)(v + s_scOff) = 1.0f;
        memcpy((void*)(v + s_l2wOff), l2w, sizeof l2w);
        if (!seen && s_reattOff > 0 && s_reattMask && IsComponentAttached(v)) {
            SafeMarkNeedsReattach(v, s_reattOff, s_reattMask);
            if (s_reattachedN < 8) s_reattached[s_reattachedN++] = v;
            else s_reattached[s_reattachedN - 1] = v;
        }
        bool act = s_actOff > 0 && s_actMask && (ReadU32(v + s_actOff) & s_actMask) != 0;
        if (act) {
            g_brutFlameActiveTick.store(now, std::memory_order_relaxed);
            g_brutFlameOrig[0] = nozzle[0]; g_brutFlameOrig[1] = nozzle[1]; g_brutFlameOrig[2] = nozzle[2];
            g_brutFlameDir[0]  = aimFwd.x;  g_brutFlameDir[1]  = aimFwd.y;  g_brutFlameDir[2]  = aimFwd.z;
        }
        if (act && now - s_logAt > 2000) {
            s_logAt = now;
            Log("body: Bruticus FlamethrowerTorch_FX %08X aligned 1:1 to VR aim: nozzle=(%.0f %.0f %.0f) fwd=(%.2f %.2f %.2f)",
                (unsigned)v, nozzle[0], nozzle[1], nozzle[2], aimFwd.x, aimFwd.y, aimFwd.z);
        }
    }
    // Sync UE3's own TnWeaponFlamethrower socket location & direction (using live Pawn.Weapon, since g_poseWeapon==0 on Bruticus!)
    uintptr_t flameWep = g_poseWeapon;
    if (!flameWep && s_pawnWepOff > 0) {
        if (uintptr_t fp = CameraFirstPersonPawn()) flameWep = ReadU32(fp + s_pawnWepOff);
    }
    if (flameWep && s_flameWepCls && IsObject(flameWep) && IsA(flameWep, s_flameWepCls)) {
        if (s_sockLocOff > 0) memcpy((void*)(flameWep + s_sockLocOff), nozzle, sizeof nozzle);
        if (s_sockDirOff > 0) {
            float d[3] = { aimFwd.x, aimFwd.y, aimFwd.z };
            memcpy((void*)(flameWep + s_sockDirOff), d, sizeof d);
        }
    }
}

// Visible T-Rex flamethrower flame stream (RB_GrimlockALT_SKEL): shrinking s_trexHead to 0.001x also shrank
// any ParticleSystemComponent attached to jaw/head sockets. Detach/realign PSCs into world space anchored slightly
// below & forward of the live VR eye along the aim vector so flames visibly pour out under the jaw without blinding eyes.
static void AlignTRexFlamethrowerFX(uintptr_t comp)
{
    if (!g_isGrimlock || !WeaponsTRexForm() || !comp) return;
    static int s_attOff = -2, s_tmplOff = -2, s_actOff = -2, s_absTOff = -2, s_absROff = -2, s_absSOff = -2;
    static int s_transOff = -2, s_rotOff = -2, s_scOff = -2, s_l2wOff = -2, s_reattOff = -2;
    static int s_sockLocOff = -2, s_sockDirOff = -2, s_pawnWepOff = -2, s_wepCompsOff = -2;
    static uint32_t s_actMask = 0, s_absTMask = 0, s_absRMask = 0, s_absSMask = 0, s_reattMask = 0;
    static uintptr_t s_pscCls = 0, s_hmPscCls = 0, s_flameWepCls = 0;
    static uintptr_t s_trexMesh = 0, s_trexWep = 0;
    static uintptr_t s_pscs[8] = {};
    static int s_pscN = 0;
    static DWORD s_scanAt = 0, s_logAt = 0;
    static uintptr_t s_reatt[8] = {};
    static int s_reattN = 0;
    static uintptr_t s_loggedPscs[8] = {};
    static int s_loggedN = 0;
    if (s_attOff == -2) {
        s_attOff = PropOffset("Engine.SkeletalMeshComponent.Attachments");
        s_tmplOff = PropOffset("Engine.ParticleSystemComponent.Template");
        s_actOff = PropOffset("Engine.ParticleSystemComponent.bIsActive", &s_actMask);
        s_absTOff = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &s_absTMask);
        s_absROff = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &s_absRMask);
        s_absSOff = PropOffset("Engine.PrimitiveComponent.AbsoluteScale", &s_absSMask);
        s_transOff = PropOffset("Engine.PrimitiveComponent.Translation");
        s_rotOff = PropOffset("Engine.PrimitiveComponent.Rotation");
        s_scOff = PropOffset("Engine.PrimitiveComponent.Scale");
        s_l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        s_reattOff = PropOffset("Engine.ActorComponent.bNeedsReattach", &s_reattMask);
        s_sockLocOff = PropOffset("TransGame.TnWeaponFlamethrower.FlameSocketLocation");
        s_sockDirOff = PropOffset("TransGame.TnWeaponFlamethrower.FlameSocketDirection");
        s_pawnWepOff = PropOffset("Engine.Pawn.weapon");
        s_wepCompsOff = PropOffset("Engine.Actor.Components");
        s_pscCls = FindObject("Engine.ParticleSystemComponent");
        s_hmPscCls = FindObject("HM_Engine.HmParticleSystemComponent");
        s_flameWepCls = FindObject("TransGame.TnWeaponFlamethrower");
    }
    if (!s_pscCls || s_transOff <= 0 || s_rotOff <= 0 || s_l2wOff <= 0) return;

    auto isPsc = [&](uintptr_t obj) {
        if (!obj || !IsObject(obj)) return false;
        uintptr_t oc = ObjClass(obj);
        return oc == s_pscCls || (s_hmPscCls && oc == s_hmPscCls) || IsA(obj, s_pscCls);
    };
    const DWORD now = GetTickCount();
    uintptr_t fp = CameraFirstPersonPawn();
    uintptr_t wep = (fp && s_pawnWepOff > 0) ? ReadU32(fp + s_pawnWepOff) : 0;
    if (s_trexMesh != g_vsk.mesh || s_trexWep != wep) {
        s_reattN = 0;
        s_pscN = 0;
        s_loggedN = 0;
        s_scanAt = 0;
        s_trexMesh = g_vsk.mesh;
        s_trexWep = wep;
    }

    int aimP = 0, aimY = 0;
    if (!CameraVehicleShotRotation(aimP, aimY) && !CameraAimRotation(aimP, aimY)) return;
    float eyeW[3] = {}, eyeFwd[3] = {};
    if (!CameraLiveEyeWorld(eyeW, eyeFwd)) return;

    Mat3 aimM = RotatorToMat(aimP, aimY, 0);
    Vec3 af = aimM.col(0), ar = aimM.col(1), au = aimM.col(2);
    Vec3 hf = { eyeFwd[0], eyeFwd[1], eyeFwd[2] };
    float hLen = Len(hf);
    hf = (hLen > 1e-4f) ? Scl(hf, 1.0f / hLen) : af;
    const float ws = fmaxf(CameraWorldScale(), 120.0f);
    // Anchor nozzle at the T-Rex mouth below the eyes while orienting the stream along the right controller ray.
    float nozzle[3] = {
        eyeW[0] + hf.x * (0.36f * ws) + af.x * (0.20f * ws),
        eyeW[1] + hf.y * (0.36f * ws) + af.y * (0.20f * ws),
        eyeW[2] + hf.z * (0.36f * ws) + af.z * (0.20f * ws) - 0.34f * ws
    };
    int rot[3] = { aimP, aimY, 0 };
    float l2w[16] = {
        af.x, af.y, af.z, 0.0f,
        ar.x, ar.y, ar.z, 0.0f,
        au.x, au.y, au.z, 0.0f,
        nozzle[0], nozzle[1], nozzle[2], 1.0f
    };

    if (s_pscN == 0 || now - s_scanAt >= 250) {
        s_scanAt = now;
        s_pscN = 0;
        auto tryAdd = [&](uintptr_t v) {
            if (!isPsc(v)) return;
            uintptr_t t = (s_tmplOff > 0) ? ReadU32(v + s_tmplOff) : 0;
            char tn[96] = "";
            if (!t || !ObjName(t, tn, sizeof tn)) return;
            if (ContainsCI(tn, "Foot") || ContainsCI(tn, "Step") || ContainsCI(tn, "Dust") || ContainsCI(tn, "Transform")) return;
            if (!ContainsCI(tn, "Flame") && !ContainsCI(tn, "Fire") && !ContainsCI(tn, "Torch") &&
                !ContainsCI(tn, "Breath") && !ContainsCI(tn, "Jaw") && !ContainsCI(tn, "Mouth")) return;
            for (int k = 0; k < s_pscN; ++k) if (s_pscs[k] == v) return;
            if (s_pscN < 8) {
                s_pscs[s_pscN++] = v;
                bool logged = false;
                for (int li = 0; li < s_loggedN; ++li) if (s_loggedPscs[li] == v) { logged = true; break; }
                if (!logged && s_loggedN < 8) {
                    s_loggedPscs[s_loggedN++] = v;
                    Log("body: T-Rex flamethrower FX discovered %08X template='%s'", (unsigned)v, tn);
                }
            }
        };
        if (s_attOff > 0) {
            uintptr_t attData = ReadU32(comp + s_attOff);
            uint32_t attNum = ReadU32(comp + s_attOff + 4);
            if (attData >= 0x10000 && attNum > 0 && attNum <= 64) {
                for (uint32_t j = 0; j < attNum; j++) tryAdd(ReadU32(attData + j * 0x30u));
            }
        }
        if (wep && IsObject(wep) && s_wepCompsOff > 0) {
            uintptr_t cData = ReadU32(wep + s_wepCompsOff);
            uint32_t cNum = ReadU32(wep + s_wepCompsOff + 4);
            if (cData >= 0x10000 && cNum > 0 && cNum <= 32) {
                for (uint32_t j = 0; j < cNum; j++) tryAdd(ReadU32(cData + j * 4));
            }
        }
    }

    for (int k = 0; k < s_pscN; ++k) {
        uintptr_t v = s_pscs[k];
        if (!isPsc(v)) continue;
        bool seen = false;
        for (int ri = 0; ri < s_reattN; ++ri) if (s_reatt[ri] == v) { seen = true; break; }
        if (s_absTOff > 0 && s_absTMask) *(volatile uint32_t*)(v + s_absTOff) = ReadU32(v + s_absTOff) | s_absTMask;
        if (s_absROff > 0 && s_absRMask) *(volatile uint32_t*)(v + s_absROff) = ReadU32(v + s_absROff) | s_absRMask;
        if (s_absSOff > 0 && s_absSMask) *(volatile uint32_t*)(v + s_absSOff) = ReadU32(v + s_absSOff) | s_absSMask;
        memcpy((void*)(v + s_transOff), nozzle, sizeof nozzle);
        memcpy((void*)(v + s_rotOff), rot, sizeof rot);
        if (s_scOff > 0) *(volatile float*)(v + s_scOff) = 1.0f;
        memcpy((void*)(v + s_l2wOff), l2w, sizeof l2w);
        if (!seen && s_reattOff > 0 && s_reattMask && IsComponentAttached(v)) {
            SafeMarkNeedsReattach(v, s_reattOff, s_reattMask);
            if (s_reattN < 8) s_reatt[s_reattN++] = v;
        }
        bool act = s_actOff > 0 && s_actMask && (ReadU32(v + s_actOff) & s_actMask) != 0;
        if (act && now - s_logAt > 2000) {
            s_logAt = now;
            Log("body: T-Rex flame FX %08X aligned below jaw: nozzle=(%.0f %.0f %.0f) fwd=(%.2f %.2f %.2f)",
                (unsigned)v, nozzle[0], nozzle[1], nozzle[2], af.x, af.y, af.z);
        }
    }
    if (wep && s_flameWepCls && IsObject(wep) && IsA(wep, s_flameWepCls)) {
        if (s_sockLocOff > 0) memcpy((void*)(wep + s_sockLocOff), nozzle, sizeof nozzle);
        if (s_sockDirOff > 0) {
            float d[3] = { af.x, af.y, af.z };
            memcpy((void*)(wep + s_sockDirOff), d, sizeof d);
        }
    }
}

// [VR] 1P Limb-Morph Transformation (TransformMode == 1, DEFAULT):
// - On Robot mesh: hides ONLY head/neck/chest/upper-torso bones (group == 1 or hideRoot >= 0) so your view stays
//   crystal-clear with ZERO polygon mess in your face, WHILE YOUR ARMS AND LEGS REMAIN 100% VISIBLE as they fold
//   and unfold into wheels/wings around your periphery!
// - On Vehicle mesh: smoothly deploys the vehicle chassis during the second half of Robot->Vehicle (p = 0.48..1.00)
//   and retracts during the first half of Vehicle->Robot (p = 0.00..0.48), so the car/tank/jet materializes cleanly
//   around your transforming limbs instead of popping out of thin air or slamming through your lenses!
static float ApplyTransformVehicleDeploy(float* a, int n)
{
    if (!a || n <= 0 || !WeaponsTransforming()) return 0.0f;
    const float p = fminf(fmaxf(WeaponsTransformProgress(), 0.0f), 1.0f);
    const bool toVeh = WeaponsTransformToVehicle();
    auto sm = [](float u) { u = fminf(fmaxf(u, 0.0f), 1.0f); return u * u * (3.0f - 2.0f * u); };
    float hideU = 0.0f;
    if (toVeh) {
        // Robot -> Vehicle: hide vehicle shell while robot arms/legs fold (p < 0.45), then smoothly deploy chassis (0.45..0.92)
        if (p < 0.45f) hideU = 1.0f;
        else if (p < 0.92f) hideU = 1.0f - sm((p - 0.45f) / 0.47f);
        else hideU = 0.0f;
    } else {
        // Vehicle -> Robot: smoothly retract vehicle shell (0.06..0.50) as robot arms/legs unfold around you
        if (p < 0.06f) hideU = 0.0f;
        else if (p < 0.50f) hideU = sm((p - 0.06f) / 0.44f);
        else hideU = 1.0f;
    }
    if (hideU <= 0.005f) return 0.0f;

    const float s = 1.0f - hideU * (1.0f - g_hideScale);
    const float px = a[4], py = a[5], pz = a[6] - 135.0f;
    for (int i = 0; i < n; ++i) {
        float* b = a + i * 8;
        b[4] = px + (b[4] - px) * s;
        b[5] = py + (b[5] - py) * s;
        b[6] = pz + (b[6] - pz) * s;
        b[7] *= s;
    }
    return hideU;
}

static void ApplyBruticusArmorPlates(uintptr_t comp, uintptr_t mesh, float* a, int n);

static void HideRobotTorsoKeepLimbs(float* a, int n)
{
    if (!a || n <= 0) return;
    for (int i = 0; i < n; i++) {
        // Always keep BOTH arms and BOTH legs (plus Bruticus Vortex rotor) visible! Hide ONLY head/neck/chest/spine torso!
        bool isLimb = (g_sk.legRoot[i] >= 0) || (g_isBruticus && BruticusRotorBone() >= 0 && IsUnder(i, BruticusRotorBone()));
        if (!isLimb) {
            for (const Arm& A : g_arm) {
                if ((A.shoulder >= 0 && IsUnder(i, A.shoulder)) || (A.elbow >= 0 && IsUnder(i, A.elbow))) {
                    isLimb = true;
                    break;
                }
            }
        }
        if (isLimb) continue;
        int r = g_sk.hideRoot[i];
        if (r >= 0) {
            float* b = a + i * 8;
            const float* t = a + r * 8;
            if (i != r) for (int k = 4; k < 7; k++) b[k] = t[k] + (b[k] - t[k]) * g_hideScale;
            b[7] *= g_hideScale;
        } else if (g_sk.group[i] == 1 || g_sk.group[i] == 2) {
            a[i * 8 + 7] *= g_hideScale;
        }
    }
}

static void PublishLocalVRPoseIfMP(uintptr_t pawn, bool inVehicle);

// Grimlock's Energon Sword pose (runs right after SizeLimbs in both Compose and drawn-pose refresh):
// 1) Applies [Weapon.TnWeaponEnergoSword] GunGrip calibration (calibrated ctrl/grip delta over uncalibrated hand pose)
//    so user weapon-grip calibration works on Grimlock's sword even though TnArmAttachmentManager.weapon == 0.
// 2) Adds crisp physical blade weight (high-stiffness rotational spring lag <= 9 deg) + 55 ms "blade bite" hit-stop drag
//    when a slash impacts an enemy (BodyTriggerSwordHitStop).
// 3) Exports the sword's blade axis in the calibrated controller frame with a locked local bone axis (never flips Z->X
//    when tilted horizontally during a slash!).
static void ApplyGrimlockSwordPose(float* a, int n, bool liveDrawRefresh)
{
    if (!g_isGrimlock || WeaponsTRexForm()) return;
    if (CameraSpecialMove() || BodyExecutionAnimActive(CameraFirstPersonPawn())) return;
    const DWORD nowB = GetTickCount();
    if (g_nativeKickActiveUntil && (int)(g_nativeKickActiveUntil - nowB) > 0) return;
    const int wbIdx = g_arm[1].weapon;
    if (wbIdx < 0 || wbIdx >= n) return;
    const DWORD ctrlAge = nowB - g_grimSwordPoseAt;
    if (g_grimSwordMorph <= 0.01f || ctrlAge >= 250u) return;

    float* wb = a + wbIdx * 8;
    const Mat3 dCal = Mul(g_grimCalCtrl, Tr(g_grimRawCtrl));
    const Vec3 animP = V3(wb + 4);
    const Mat3 animR = BoneRot(wb);
    const Vec3 pTgt = Add(g_grimCalGrip, Mul(dCal, Sub(animP, g_grimRawGrip)));
    const Mat3 rTgt = Mul(dCal, animR);

    static Mat3 s_swRot = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
    static bool s_swInit = false;
    static LARGE_INTEGER s_swLastT = {}, s_swFreq = {};
    if (!liveDrawRefresh) {
        if (!s_swFreq.QuadPart) QueryPerformanceFrequency(&s_swFreq);
        LARGE_INTEGER nowQ;
        QueryPerformanceCounter(&nowQ);
        float dt = s_swLastT.QuadPart ? (float)((nowQ.QuadPart - s_swLastT.QuadPart) / (double)s_swFreq.QuadPart) : 0.016f;
        s_swLastT = nowQ;
        dt = fminf(fmaxf(dt, 0.001f), 0.05f);

        const DWORD stopUntil = g_swordHitStopUntil.load(std::memory_order_relaxed);
        const bool hitStop = (stopUntil != 0 && (int)(stopUntil - nowB) > 0);
        const float stopDrag = g_swordHitStopDrag.load(std::memory_order_relaxed);

        // Compute relative rotation from s_swRot -> rTgt (axis-angle)
        Mat3 dR = Mul(rTgt, Tr(s_swRot));
        float tr = fminf(fmaxf(dR.m[0][0] + dR.m[1][1] + dR.m[2][2], -1.0f), 3.0f);
        float ang = acosf(fminf(fmaxf(0.5f * (tr - 1.0f), -1.0f), 1.0f));
        if (!s_swInit || ang > 1.25f) {
            s_swRot = rTgt;
            s_swInit = true;
        } else if (ang > 1e-4f) {
            Vec3 ax = { dR.m[2][1] - dR.m[1][2], dR.m[0][2] - dR.m[2][0], dR.m[1][0] - dR.m[0][1] };
            float axL = Len(ax);
            if (axL > 1e-4f) {
                ax = Scl(ax, 1.0f / axL);
                const float rate = hitStop ? (3.5f + 10.0f * stopDrag) : 34.0f;
                float step = ang * (1.0f - expf(-dt * rate));
                const float maxLag = hitStop ? (18.0f * 0.0174533f) : (9.0f * 0.0174533f);
                if (ang - step > maxLag) step = ang - maxLag;
                Mat3 nextR = Mul(AxisAngle(ax, step), s_swRot);
                // Orthonormalize columns
                Vec3 c0 = Nrm(nextR.col(0));
                Vec3 c1 = Sub(nextR.col(1), Scl(c0, Dot(nextR.col(1), c0)));
                if (Len(c1) > 1e-4f) {
                    c1 = Nrm(c1);
                    s_swRot = FromCols(c0, c1, Cross(c0, c1));
                } else {
                    s_swRot = rTgt;
                }
            } else {
                s_swRot = rTgt;
            }
        }
    }
    Mat3 rUse = s_swInit ? s_swRot : rTgt;
    Vec3 pUse = pTgt;
    const DWORD drawAt = g_grimSwordDrawAt.load(std::memory_order_relaxed);
    if (drawAt && nowB >= drawAt && nowB - drawAt < 350u) {
        float u = (float)(nowB - drawAt) / 350.0f;
        u = u * u * (3.0f - 2.0f * u);
        pUse = Add(animP, Scl(Sub(pTgt, animP), u));
        float q0[4], q1[4], qb[4];
        SetBoneRot(q0, animR);
        SetBoneRot(q1, rUse);
        float dq = q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3];
        float sg = dq < 0.0f ? -1.0f : 1.0f;
        for (int c = 0; c < 4; ++c) qb[c] = q0[c] + (q1[c] * sg - q0[c]) * u;
        rUse = BoneRot(qb);
    }
    MoveSubtree(a, n, wbIdx, rUse, pUse);

    // Export calibrated sword blade axis (locking local bone axis once per skeleton so tilting horizontally never flips Z->X!)
    static uintptr_t s_grimAxMesh = 0;
    static int s_grimLockedAxis = -1;
    static float s_grimLockedSign = 1.0f;
    if (s_grimAxMesh != g_sk.mesh) {
        s_grimAxMesh = g_sk.mesh;
        s_grimLockedAxis = -1;
        s_grimLockedSign = 1.0f;
    }
    int tip = -1, kids = 0;
    float best = 0.0f;
    Vec3 dl = {};
    Vec3 root = V3(a + wbIdx * 8 + 4);
    for (int i = wbIdx + 1; i < n; i++) {
        if (!IsUnder(i, wbIdx)) continue;
        kids++;
        float d = Len(Sub(V3(a + i * 8 + 4), root));
        if (d > best) { best = d; tip = i; }
    }
    if (tip >= 0 && best > 4.0f) {
        dl = Mul(Tr(g_grimCalCtrl), Scl(Sub(V3(a + tip * 8 + 4), root), 1.0f / best));
    }
    Vec3 boneAx[3] = {};
    int axPick = -1;
    if (tip < 0) {
        const Mat3 wr = Mul(Tr(g_grimCalCtrl), BoneRot(a + wbIdx * 8));
        for (int k = 0; k < 3; k++) boneAx[k] = wr.col(k);
        if (s_grimLockedAxis < 0) {
            float bestUp = 0.0f;
            int cand = -1;
            for (int k = 0; k < 3; k++) {
                if (fabsf(boneAx[k].z) > fabsf(bestUp)) { bestUp = boneAx[k].z; cand = k; }
            }
            if (cand >= 0 && fabsf(bestUp) >= 0.72f) {
                s_grimLockedAxis = cand;
                s_grimLockedSign = bestUp < 0.0f ? -1.0f : 1.0f;
            } else if (cand >= 0) {
                axPick = cand;
                dl = Scl(boneAx[cand], bestUp < 0.0f ? -1.0f : 1.0f);
            }
        }
        if (s_grimLockedAxis >= 0) {
            axPick = s_grimLockedAxis;
            dl = Scl(boneAx[s_grimLockedAxis], s_grimLockedSign);
        }
    }
    const bool ok = g_grimSwordMorph > 0.90f && ((tip >= 0 && best > 4.0f) || axPick >= 0);
    if (ok) {
        AcquireSRWLockExclusive(&g_weaponColLock);
        g_grimBlade.dir[0] = dl.x; g_grimBlade.dir[1] = dl.y; g_grimBlade.dir[2] = dl.z;
        g_grimBlade.len = tip >= 0 ? best * g_grimCompScale : 0.0f;
        g_grimBlade.at = nowB;
        ReleaseSRWLockExclusive(&g_weaponColLock);
    }
    static DWORD toldAt = 0;
    if (!liveDrawRefresh && nowB - toldAt > 10000) {
        toldAt = nowB;
        Log("body: Grimlock sword blade %s: weapon bone %d %s (scale %.2f), lockedAxis=%c%s, morph %.2f, axis in cal ctrl %.2f %.2f %.2f",
            ok ? "ok" : "NOT SET", wbIdx, g_sk.name[wbIdx], wb[7],
            axPick >= 0 ? "XYZ"[axPick] : '-', s_grimLockedAxis >= 0 ? "(locked)" : "(pending)",
            g_grimSwordMorph, dl.x, dl.y, dl.z);
    }
}

// Bruticus's flamethrower in place of the fist (headset: "the flamethrower should take the hand's place and follow the
// controller - now only the flame follows it"). Blast Off's barrel is two plates on the forearm, children of the elbow,
// coaxial with it and ending at the wrist: R_CloudA_ElbowRobo12_XT the collar, R_CloudA_ElbowRobo10_XT the nozzle (the
// flame's anchor). With the flamethrower out (the fist hidden by SizeLimbs) they turn about the wrist onto the right
// controller's aim and slide forward into the fist's place, rigidly - their shape as SizeLimbs sized it; the empty hand
// lets them back onto the forearm with the morph. Runs after SizeLimbs in the compose and the drawn-pose refresh alike.
static void ApplyBruticusFlamethrowerBarrel(float* a, int n, bool liveDrawRefresh)
{
    static uintptr_t s_mesh = 0;
    static int s_bone[2] = { -1, -1 };
    static bool s_barrelMask[320] = {};
    static bool s_maskReady = false;
    if (!g_isBruticus) return;
    const Arm& A = g_arm[1];
    if (!g_armSolved[1] || A.elbow < 0 || A.hand < 0 || A.elbow >= n || A.hand >= n) return;
    if (s_mesh != g_sk.mesh) {
        s_mesh = g_sk.mesh;
        s_bone[0] = FindBone("R_CloudA_ElbowRobo12_XT");
        s_bone[1] = FindBone("R_CloudA_ElbowRobo10_XT");
        memset(s_barrelMask, 0, sizeof s_barrelMask);
        s_maskReady = false;
        Log("body: Bruticus flamethrower barrel bones %d (collar) %d (nozzle)", s_bone[0], s_bone[1]);
    }
    if (s_bone[0] < 0 && s_bone[1] < 0) return;
    if (GetTickCount() - g_brutRightCtrlAt > 250 || CameraSceneOn()) return;
    const float m = fminf(fmaxf(g_brutFlameMorph, 0.0f), 1.0f);
    const float w = m * m * (3.0f - 2.0f * m);
    if (w < 0.005f) return;
    const Vec3 E = V3(a + A.elbow * 8 + 4), W = V3(a + A.hand * 8 + 4);
    Vec3 fore = Sub(W, E);
    const float fl = Len(fore);
    if (fl < 1.0f) return;
    fore = Scl(fore, 1.0f / fl);
    const float fLenS = (A.bindOk && A.l2Ref > 1.0f) ? fl / A.l2Ref : 1.0f;
    if (!s_maskReady) {
        s_maskReady = true;
        int cnt = 0;
        for (int i = 0; i < n && i < 320; i++) {
            if (!IsUnder(i, A.elbow) || IsUnder(i, A.hand)) continue;
            if (!strstr(g_sk.name[i], "ElbowRobo")) continue;
            float proj = Dot(Sub(V3(a + i * 8 + 4), W), fore) / fmaxf(fLenS, 0.05f);
            if (proj > -78.0f || i == s_bone[0] || i == s_bone[1]) {
                s_barrelMask[i] = true;
                cnt++;
            }
        }
        Log("body: Bruticus whole flamethrower assembly bound (%d bones under elbow)", cnt);
    }
    Vec3 aim = g_brutRightCtrlRot.col(0);
    if (Len(aim) < 0.5f) return;
    aim = Nrm(aim);
    // Wrist bend capped at 95 deg so entire flamethrower housing stays anchored cleanly to the forearm
    const float cosAng = fminf(fmaxf(Dot(fore, aim), -1.0f), 1.0f);
    float ang = acosf(cosAng);
    Vec3 axis = Cross(fore, aim);
    Mat3 D = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
    if (Len(axis) > 1e-4f) {
        axis = Nrm(axis);
        ang = fminf(ang, 1.658f);
        D = AxisAngle(axis, ang);
    } else {
        ang = 0.0f;
    }
    const Vec3 dir = Mul(D, fore);
    // Rigid shared pivot slightly behind the wrist + modest forward advance keeps nozzle & housing attached as one cannon.
    const float sinAng = sinf(fminf(ang, 1.5708f));
    const Vec3 pivot = Sub(W, Scl(fore, 18.0f * fLenS));
    const float adv = (10.0f + 8.0f * sinAng) * fLenS;
    for (int i = 0; i < n && i < 320; i++) {
        if (!s_barrelMask[i]) continue;
        float* b = a + i * 8;
        const Vec3 p0 = V3(b + 4);
        const Vec3 p1 = Add(pivot, Add(Mul(D, Sub(p0, pivot)), Scl(dir, adv)));
        float q1[4];
        SetBoneRot(q1, Mul(D, BoneRot(b)));
        float dq = b[0] * q1[0] + b[1] * q1[1] + b[2] * q1[2] + b[3] * q1[3];
        const float sg = dq < 0.0f ? -1.0f : 1.0f;
        float q[4], ql = 0.0f;
        for (int c = 0; c < 4; c++) { q[c] = b[c] + (q1[c] * sg - b[c]) * w; ql += q[c] * q[c]; }
        ql = sqrtf(ql);
        if (ql > 1e-6f) for (int c = 0; c < 4; c++) b[c] = q[c] / ql;
        b[4] = p0.x + (p1.x - p0.x) * w;
        b[5] = p0.y + (p1.y - p0.y) * w;
        b[6] = p0.z + (p1.z - p0.z) * w;
    }
    static uintptr_t s_listedMesh = 0;
    if (!liveDrawRefresh && s_listedMesh != g_sk.mesh) {   // (once per mesh: what hangs on the right forearm)
        s_listedMesh = g_sk.mesh;
        for (int i = 0; i < n; i++) {
            if (!IsUnder(i, A.elbow)) continue;
            Vec3 d = Sub(V3(a + i * 8 + 4), W);
            Log("body: Bruticus right forearm bone %d %s (parent %d) scale %.3f, %.1f ahead / %.1f off the axis%s",
                i, g_sk.name[i], g_sk.parent[i], a[i * 8 + 7], Dot(d, dir) / fmaxf(fLenS, 0.05f),
                Len(Sub(d, Scl(dir, Dot(d, dir)))) / fmaxf(fLenS, 0.05f),
                (A.weapon >= 0 && IsUnder(i, A.weapon)) ? " [weapon]" : IsUnder(i, A.hand) ? " [hand]" : "");
        }
    }
    static DWORD s_logAt = 0;
    if (!liveDrawRefresh && GetTickCount() - s_logAt > 3000) {
        s_logAt = GetTickCount();
        float t[2] = { 0, 0 }, r[2] = { 0, 0 };
        for (int k = 0; k < 2; k++) {
            if (s_bone[k] < 0 || s_bone[k] >= n) continue;
            Vec3 d = Sub(V3(a + s_bone[k] * 8 + 4), W);
            t[k] = Dot(d, dir) / fmaxf(fLenS, 0.05f);
            r[k] = Len(Sub(d, Scl(dir, Dot(d, dir)))) / fmaxf(fLenS, 0.05f);
        }
        Log("body: Bruticus barrel on the controller: morph %.2f, wrist bend %.0f deg, forward %.1f uu (x%.2f); "
            "collar %.1f ahead / %.1f off the axis, nozzle %.1f / %.1f (bind uu from the wrist)",
            w, ang * 57.2958f, adv, fLenS, t[0], r[0], t[1], r[1]);
    }
}

static void UpdateBossHitCapsules(
    uintptr_t comp, uintptr_t bossPawn, const float* a, int n,
    int head, int hips, int chestBone,
    const int sh[2], const int elb[2], const int ha[2],
    const int th[2], const int kn[2], const int ak[2], const int toe[2],
    bool isLocal1P)
{
    if (!comp || !bossPawn || !a || n <= 0 || !g_off.ready || g_off.l2w <= 0) return;
    if (hips < 0 || hips >= n || chestBone < 0 || chestBone >= n) return;
    float l2w[16] = {};
    if (!ReadMem(comp + g_off.l2w, l2w, sizeof l2w)) return;
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    float cScale = Len(rx);
    if (!isfinite(cScale) || cScale < 0.05f || cScale > 20.0f) return;
    Mat3 cRot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
    Vec3 cPos = V3(l2w + 12);
    auto boneW = [&](int idx) -> Vec3 {
        return Add(cPos, Scl(Mul(cRot, V3(a + idx * 8 + 4)), cScale));
    };

    Vec3 pelvisW = boneW(hips);
    Vec3 chestW = boneW(chestBone);
    Vec3 upW = Sub(chestW, pelvisW);
    float torsoH = Len(upW);
    if (torsoH < 20.0f) { upW = Vec3{ 0.0f, 0.0f, 1.0f }; torsoH = 160.0f; }
    else upW = Scl(upW, 1.0f / torsoH);

    Vec3 rawR = Vec3{ cRot.m[0][1], cRot.m[1][1], cRot.m[2][1] };
    float shSpan = torsoH * 1.15f;
    if (sh[0] >= 0 && sh[0] < n && sh[1] >= 0 && sh[1] < n) {
        Vec3 dSh = Sub(boneW(sh[1]), boneW(sh[0]));
        if (Len(dSh) > 30.0f) { rawR = dSh; shSpan = Len(dSh); }
    } else if (th[0] >= 0 && th[0] < n && th[1] >= 0 && th[1] < n) {
        Vec3 dTh = Sub(boneW(th[1]), boneW(th[0]));
        if (Len(dTh) > 20.0f) rawR = dTh;
    }
    Vec3 rightProj = Sub(rawR, Scl(upW, Dot(rawR, upW)));
    Vec3 rightW = (Len(rightProj) > 1e-3f) ? Nrm(rightProj) : Vec3{ cRot.m[0][1], cRot.m[1][1], cRot.m[2][1] };
    Vec3 fwdW = Nrm(Cross(rightW, upW));

    BodyBossCapsule caps[kMaxBossHitCaps] = {};
    int cnt = 0;
    auto addCap = [&](Vec3 aW, Vec3 bW, float r, int8_t zone) {
        if (cnt >= kMaxBossHitCaps) return;
        if (!isfinite(aW.x) || !isfinite(bW.x) || !isfinite(r) || r <= 1.0f) return;
        BodyBossCapsule& c = caps[cnt++];
        c.a[0] = aW.x; c.a[1] = aW.y; c.a[2] = aW.z;
        c.b[0] = bW.x; c.b[1] = bW.y; c.b[2] = bW.z;
        c.r = r;
        c.zone = zone;
    };

    // Head & Neck (-1 = unarmored headshot 1.35x crit)
    Vec3 neckW = Add(chestW, Scl(upW, torsoH * 0.22f));
    Vec3 headW = (head >= 0 && head < n) ? Add(boneW(head), Scl(upW, 20.0f)) : Add(chestW, Scl(upW, torsoH * 0.45f));
    float eyeW[3] = {}, eyeFwdW[3] = {};
    if (isLocal1P && CameraLiveEyeWorld(eyeW, eyeFwdW)) {
        Vec3 e = V3(eyeW), ef = V3(eyeFwdW);
        headW = Sub(e, Scl(ef, 8.0f));
    }
    const float headR = fminf(fmaxf(shSpan * 0.16f, 36.0f), 50.0f);
    addCap(Sub(headW, Scl(upW, 14.0f)), Add(headW, Scl(upW, 24.0f)), headR, -1);
    addCap(neckW, Sub(headW, Scl(upW, 8.0f)), headR * 0.84f, -1);

    // Chest Armor Plates (0=Center, 1=L.Chest, 2=R.Chest) shifted slightly forward + Unarmored Back (-2)
    const float chestR = fminf(fmaxf(shSpan * 0.24f, 44.0f), 72.0f);
    const Vec3 chLow = Add(pelvisW, Scl(upW, torsoH * 0.18f));
    const Vec3 fwdShift = Scl(fwdW, shSpan * 0.06f);
    const Vec3 sideOff = Scl(rightW, shSpan * 0.23f);
    addCap(Add(chLow, fwdShift), Add(chestW, fwdShift), chestR, 0);
    addCap(Add(Sub(chLow, sideOff), fwdShift), Add(Sub(chestW, sideOff), fwdShift), chestR * 0.88f, 1);
    addCap(Add(Add(chLow, sideOff), fwdShift), Add(Add(chestW, sideOff), fwdShift), chestR * 0.88f, 2);
    addCap(pelvisW, Add(pelvisW, Scl(upW, torsoH * 0.22f)), fminf(fmaxf(shSpan * 0.26f, 48.0f), 78.0f), 0);
    const Vec3 backShift = Scl(fwdW, -shSpan * 0.18f);
    addCap(Add(chLow, backShift), Add(chestW, backShift), fminf(fmaxf(shSpan * 0.22f, 40.0f), 68.0f), -2);

    // Shoulders (4=Left Vortex, 3=Right Blast Off) + Unarmored Arms & Hands (-2)
    for (int s = 0; s < 2; ++s) {
        if (sh[s] < 0 || sh[s] >= n || elb[s] < 0 || elb[s] >= n || ha[s] < 0 || ha[s] >= n) continue;
        Vec3 S = boneW(sh[s]), E = boneW(elb[s]), H = boneW(ha[s]);
        float upLen = fmaxf(Len(Sub(E, S)), 60.0f);
        float foreLen = fmaxf(Len(Sub(H, E)), 60.0f);
        int8_t shZone = (s == 0) ? 4 : 3;
        addCap(Add(chestW, Scl(Sub(S, chestW), 0.35f)), Add(S, Scl(Sub(E, S), 0.22f)),
               fminf(fmaxf(upLen * 0.42f, 46.0f), 74.0f), shZone);
        addCap(Add(S, Scl(Sub(E, S), 0.28f)), E, fminf(fmaxf(upLen * 0.28f, 32.0f), 54.0f), -2);
        addCap(E, H, fminf(fmaxf(foreLen * 0.30f, 34.0f), 56.0f), -2);
        addCap(H, Add(H, Scl(Nrm(Sub(H, E)), 36.0f)), fminf(fmaxf(foreLen * 0.28f, 30.0f), 50.0f), -2);
    }

    // Armored Legs (5=L.Leg Swindle, 6=R.Leg Brawl) + Unarmored Feet (-2)
    for (int s = 0; s < 2; ++s) {
        if (th[s] < 0 || th[s] >= n || kn[s] < 0 || kn[s] >= n || ak[s] < 0 || ak[s] >= n) continue;
        Vec3 T = boneW(th[s]), K = boneW(kn[s]), A = boneW(ak[s]);
        float thighLen = fmaxf(Len(Sub(K, T)), 60.0f);
        float shinLen = fmaxf(Len(Sub(A, K)), 60.0f);
        int8_t legZone = (s == 0) ? 5 : 6;
        addCap(T, K, fminf(fmaxf(thighLen * 0.34f, 40.0f), 68.0f), legZone);
        addCap(K, A, fminf(fmaxf(shinLen * 0.30f, 34.0f), 60.0f), legZone);
        if (toe[s] >= 0 && toe[s] < n) {
            addCap(A, boneW(toe[s]), fminf(fmaxf(shinLen * 0.22f, 28.0f), 46.0f), -2);
        }
    }

    if (cnt > 0) {
        AcquireSRWLockExclusive(&g_bossCapLock);
        g_bossCapPawn = bossPawn;
        g_bossCapCount = cnt;
        g_bossCapFwdW = fwdW;
        g_bossCapChestW = chestW;
        g_bossCapTick = GetTickCount();
        memcpy(g_bossCaps, caps, (size_t)cnt * sizeof(BodyBossCapsule));
        ReleaseSRWLockExclusive(&g_bossCapLock);
    }
}

struct CutArmExitState {
    uintptr_t comp = 0;
    bool      wasNativeCut = false;
    bool      blending = false;
    uint64_t  lastQpc = 0;
    float     t = 1.0f;
};
static CutArmExitState s_cutArmExit;
static std::atomic<DWORD> g_vrIkAppliedTick{ 0 };

static void ResetCutArmExitState()
{
    s_cutArmExit = {};
    g_vrIkAppliedTick.store(0u, std::memory_order_relaxed);
}

static void RunRobotVRIK(uintptr_t comp, float* a, int n, bool liveDrawRefresh)
{
    const float rawSceneW = CameraSceneArmBlend();
    const float glideBodyW = CameraCutsceneGlideBodyWeight();
    const bool nativeCutNow = (rawSceneW < 0.999f) || CameraCutsceneGlideOutside();
    float armBlendS = rawSceneW * rawSceneW * (3.0f - 2.0f * rawSceneW);
    const float xEnv = WeaponsTransformEnvelope();
    const bool vrik3p = g_dbgVrik3P > 0;
    if (!vrik3p) {
        if (s_cutArmExit.comp && s_cutArmExit.comp != comp && !nativeCutNow) {
            // If pawn/mesh changed at cutscene end while wasNativeCut was set from HookCompose, carry wasNativeCut
            s_cutArmExit.comp = comp;
        } else if (s_cutArmExit.comp != comp) {
            s_cutArmExit.comp = comp;
            s_cutArmExit.wasNativeCut = nativeCutNow;
            s_cutArmExit.blending = false;
            s_cutArmExit.lastQpc = 0;
            s_cutArmExit.t = nativeCutNow ? 0.0f : 1.0f;
        }
        if (nativeCutNow) {
            if (!liveDrawRefresh) {
                s_cutArmExit.wasNativeCut = (rawSceneW <= 0.001f) || CameraCutsceneGlideOutside() || s_cutArmExit.wasNativeCut;
                s_cutArmExit.blending = false;
                s_cutArmExit.lastQpc = 0;
                s_cutArmExit.t = rawSceneW;
            }
        } else {
            if (!liveDrawRefresh) {
                if (s_cutArmExit.wasNativeCut && !s_cutArmExit.blending) {
                    s_cutArmExit.wasNativeCut = false;
                    if (g_cfg.cutsceneExitGlide) {
                        LARGE_INTEGER qNow = {};
                        QueryPerformanceCounter(&qNow);
                        s_cutArmExit.blending = true;
                        s_cutArmExit.t = 0.15f;
                        s_cutArmExit.lastQpc = (uint64_t)qNow.QuadPart;
                        Log("body: 1P cutscene arm exit blend started (0.22 s)");
                    } else {
                        s_cutArmExit.t = 1.0f;
                    }
                } else if (s_cutArmExit.blending) {
                    LARGE_INTEGER qNow = {}, qFreq = {};
                    QueryPerformanceCounter(&qNow);
                    QueryPerformanceFrequency(&qFreq);
                    float dt = (qFreq.QuadPart > 0 && s_cutArmExit.lastQpc > 0)
                             ? (float)((double)((uint64_t)qNow.QuadPart - s_cutArmExit.lastQpc) / (double)qFreq.QuadPart)
                             : 0.016f;
                    s_cutArmExit.lastQpc = (uint64_t)qNow.QuadPart;
                    dt = fminf(fmaxf(dt, 0.001f), 0.05f);
                    s_cutArmExit.t += dt / 0.22f;
                    if (s_cutArmExit.t >= 1.0f) {
                        s_cutArmExit.t = 1.0f;
                        s_cutArmExit.blending = false;
                        Log("body: 1P cutscene arm exit blend complete");
                    }
                }
            }
            if (s_cutArmExit.blending || s_cutArmExit.t < 0.999f) {
                float u = fminf(fmaxf(s_cutArmExit.t, 0.0f), 1.0f);
                armBlendS = 1.0f - (1.0f - u) * (1.0f - u);
            }
        }
    }
    const float bw = WeaponsBodyWeight() * glideBodyW * armBlendS;
    if (!vrik3p) {
        uintptr_t fp = CameraFirstPersonPawn();
        if (fp && WeaponsTurretEntering(fp)) {
            if (CameraTurretGlideOutside()) return;
            if (!liveDrawRefresh) {
                ShowFreeArm(0, 0, 1, false, false);
                SetEmptyHandWeaponHidden(0, false);
                UpdateBruticusShield(ObjOuter(comp), false);
            }
            FindArms(g_sk.mesh);
            int rb = g_isBruticus ? BruticusRotorBone() : -1;
            for (int i = 0; i < n; i++) {
                int r = g_sk.hideRoot[i];
                if (r >= 0) {
                    float* b = a + i * 8;
                    const float* t = a + r * 8;
                    if (i != r) for (int k = 4; k < 7; k++) b[k] = t[k] + (b[k] - t[k]) * g_hideScale;
                    b[7] *= g_hideScale;
                } else if (g_sk.group[i] == 1) {
                    a[i * 8 + 7] *= g_hideScale;
                } else {
                    for (int s = 0; s < 2; s++) {
                        if (g_arm[s].clav >= 0 && g_arm[s].shoulder >= 0 &&
                            IsUnder(i, g_arm[s].clav) && !IsUnder(i, g_arm[s].shoulder)) {
                            if (s == 0 && rb >= 0 && IsUnder(i, rb)) break;
                            ShrinkBone(a, i, g_hideScale, V3(a + g_arm[s].shoulder * 8 + 4));
                            break;
                        }
                    }
                }
            }
            if (g_isBruticus) HideBruticusShoulders(a, n);
            return;
        }
    }
    if (g_dbgVrik3P == 3) {
        if (!liveDrawRefresh) {
            FindArms(g_sk.mesh);
            int rb = BruticusRotorBone(), el = g_arm[0].elbow, sh = g_arm[0].shoulder, ha = g_arm[0].hand;
            static DWORD s_v3Log = 0;
            if (g_isBruticus && rb >= 0 && el >= 0 && ha >= 0 && GetTickCount() - s_v3Log > 600) {
                s_v3Log = GetTickCount();
                Vec3 pSh = sh >= 0 ? V3(a + sh * 8 + 4) : Vec3{};
                Vec3 pEl = V3(a + el * 8 + 4), pHa = V3(a + ha * 8 + 4), pRo = V3(a + rb * 8 + 4);
                Mat3 rEl = BoneRot(a + el * 8), rHa = BoneRot(a + ha * 8), rRo = BoneRot(a + rb * 8);
                Vec3 dEl = Mul(Tr(rEl), Sub(pRo, pEl));
                Vec3 dHa = Mul(Tr(rHa), Sub(pRo, pHa));
                Log("body: VANILLA Bruticus [LT=%d] dSh=%.0f dEl=%.0f dHa=%.0f | roInEl=(%.0f,%.0f,%.0f) roInHa=(%.0f,%.0f,%.0f) | elX=(%.2f,%.2f,%.2f) roX=(%.2f,%.2f,%.2f) roY=(%.2f,%.2f,%.2f) roZ=(%.2f,%.2f,%.2f)",
                    (int)VRBruticusShieldActive(), Len(Sub(pRo, pSh)), Len(Sub(pRo, pEl)), Len(Sub(pRo, pHa)),
                    dEl.x, dEl.y, dEl.z, dHa.x, dHa.y, dHa.z,
                    rEl.m[0][0], rEl.m[1][0], rEl.m[2][0],
                    rRo.m[0][0], rRo.m[1][0], rRo.m[2][0],
                    rRo.m[0][1], rRo.m[1][1], rRo.m[2][1],
                    rRo.m[0][2], rRo.m[1][2], rRo.m[2][2]);
                for (int bi = rb; bi <= rb + 6 && bi < n; ++bi) {
                    Vec3 pb = V3(a + bi * 8 + 4);
                    Mat3 rbM = BoneRot(a + bi * 8);
                    Vec3 locRo = Mul(Tr(rRo), Sub(pb, pRo));
                    Vec3 locEl = Mul(Tr(rEl), Sub(pb, pEl));
                    Log("body:   VANILLA bone[%d] %s par=%d sc=%.2f inRo=(%.0f,%.0f,%.0f) inEl=(%.0f,%.0f,%.0f) bX=(%.2f,%.2f,%.2f)",
                        bi, g_sk.name[bi], g_sk.parent[bi], a[bi * 8 + 7],
                        locRo.x, locRo.y, locRo.z, locEl.x, locEl.y, locEl.z,
                        rbM.m[0][0], rbM.m[1][0], rbM.m[2][0]);
                }
            }
        }
        return;
    }
    if (bw <= 0.0f) {
        g_vrIkAppliedTick.store(0u, std::memory_order_relaxed);
        if (!liveDrawRefresh) {
            ShowFreeArm(0, 0, 1, false, false);
            SetEmptyHandWeaponHidden(0, false);
            UpdateBruticusShield(ObjOuter(comp), false);
            RestoreGun();
            RestoreWeaponMuzzleSockets();
            RestoreWeaponAttachedFX();
            ClearAnisoArmState();
        }
        if (!vrik3p && (CameraFirstPersonPawn() != 0 || CameraSceneOn() || WeaponsTransforming() || xEnv > 0.01f)) {
            if ((g_cfg.transformMode == 1 || g_cfg.transformMode == 3) && !CameraSceneOn()) {
                FindArms(g_sk.mesh);
                HideRobotTorsoKeepLimbs(a, n);
            } else {
                int showT = g_cfg.showBody;
                if (showT == 2 && CameraSceneOn() && g_cfg.cutsceneHideChest) showT = 1;
                if (showT < 2) FindArms(g_sk.mesh);
                int rb = g_isBruticus ? BruticusRotorBone() : -1;
                for (int i = 0; i < n; i++) {
                    int r = g_sk.hideRoot[i];
                    if (r >= 0) {
                        float* b = a + i * 8;
                        const float* t = a + r * 8;
                        if (i != r) for (int k = 4; k < 7; k++) b[k] = t[k] + (b[k] - t[k]) * g_hideScale;
                        b[7] *= g_hideScale;
                    } else if (showT < 2) {
                        if (g_sk.group[i] == 1) {
                            a[i * 8 + 7] *= g_hideScale;
                        } else {
                            for (int s = 0; s < 2; s++) {
                                if (g_arm[s].clav >= 0 && g_arm[s].shoulder >= 0 &&
                                    IsUnder(i, g_arm[s].clav) && !IsUnder(i, g_arm[s].shoulder)) {
                                    if (s == 0 && rb >= 0 && IsUnder(i, rb)) break;
                                    ShrinkBone(a, i, g_hideScale, V3(a + g_arm[s].shoulder * 8 + 4));
                                    break;
                                }
                            }
                        }
                    }
                }
                if (showT < 2 && g_isBruticus) HideBruticusShoulders(a, n);
            }
        }
        return;
    }
    FindArms(g_sk.mesh);
    if (!vrik3p && bw > 0.0005f && !CameraSceneOn() && !(CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive())) {
        g_vrIkAppliedTick.store(GetTickCount(), std::memory_order_relaxed);
    }
    const bool blend = bw < 0.999f && n <= kMaxBones && g_rawComposeComp == comp && g_rawComposeN == n;
    MeleeHold(comp, a, n, liveDrawRefresh);
    const int brutRotorBone = BruticusRotorBone();
    int brutBlades[4] = { -1, -1, -1, -1 };
    const bool brutHasBlades = BruticusBladeBones(brutBlades) &&
                               brutBlades[0] < n && brutBlades[1] < n && brutBlades[2] < n && brutBlades[3] < n;
    const int brutShoulderL = g_arm[0].shoulder;
    const int brutElbowL = g_arm[0].elbow;
    const int brutHandL = g_arm[0].hand;
    static uintptr_t s_brutFlameMesh = 0;
    static int s_brutFlameNozzleBone = -1;
    if (g_isBruticus && s_brutFlameMesh != g_sk.mesh) {
        s_brutFlameMesh = g_sk.mesh;
        s_brutFlameNozzleBone = FindBone("R_CloudA_ElbowRobo10_XT");   // nozzle tip
    }
    const bool brutRotorOn = g_isBruticus &&
                             brutRotorBone >= 0 && brutRotorBone < n &&
                             brutShoulderL >= 0 && brutShoulderL < n &&
                             brutElbowL >= 0 && brutElbowL < n &&
                             brutHandL >= 0 && brutHandL < n;
    const Vec3 kHubCenterRo = { 52.0f, -4.2f, 15.0f };
    const Vec3 kHubXRo = Nrm(Vec3{ 0.775f, 0.0f, 0.632f });
    const Vec3 kHubYRo = { 0.0f, 1.0f, 0.0f };
    const Vec3 kHubZRo = Cross(kHubXRo, kHubYRo);
    const Mat3 kHubInRo = FromCols(kHubXRo, kHubYRo, kHubZRo);

    Mat3 brutNativeRotorInShR = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
    Vec3 brutNativeRotorInShP = {};
    Mat3 brutBladeInHubR[4];
    Vec3 brutBladeInHubP[4];
    bool brutNativeRotorOk = false;
    static bool s_rotLogged = false;
    if (brutRotorOn) {
        Mat3 natShR = BoneRot(a + brutShoulderL * 8);
        Vec3 natShP = V3(a + brutShoulderL * 8 + 4);
        Mat3 natRotorR = BoneRot(a + brutRotorBone * 8);
        Vec3 natRotorP = V3(a + brutRotorBone * 8 + 4);
        brutNativeRotorInShR = Mul(Tr(natShR), natRotorR);
        brutNativeRotorInShP = Mul(Tr(natShR), Sub(natRotorP, natShP));
        if (brutHasBlades) {
            Mat3 natHubR = Mul(natRotorR, kHubInRo);
            Vec3 natHubP = Add(natRotorP, Mul(natRotorR, kHubCenterRo));
            for (int k = 0; k < 4; ++k) {
                int bi = brutBlades[k];
                brutBladeInHubR[k] = Mul(Tr(natHubR), BoneRot(a + bi * 8));
                brutBladeInHubP[k] = Mul(Tr(natHubR), Sub(V3(a + bi * 8 + 4), natHubP));
            }
        }
        brutNativeRotorOk = true;
    } else if (!liveDrawRefresh) {
        s_rotLogged = false;
        g_brutShieldWorldOk = false;
    }
    const bool duelBlk = WeaponsSwordDuel() && (VRDuelBlocking() || DuelBlockAnimActive(g_robotComp, vrik3p));
    int show = vrik3p ? 2 : g_cfg.showBody;
    if (show == 2 && !vrik3p && ((g_cfg.cutsceneHideChest && CameraSceneOn()) || duelBlk)) show = 1;
    for (int i = g_dbgHideLo; i >= 0 && i <= g_dbgHideHi && i < n; i++) a[i * 8 + 7] *= g_hideScale;
    for (int i = 0; i < n; i++) {
        int r = vrik3p ? -1 : g_sk.hideRoot[i];
        if (r < 0 && show == 0) r = g_sk.legRoot[i];
        if (r < 0) {
            bool hide = (g_sk.group[i] == 1 && show < 2) || (g_sk.group[i] == 2 && show == 0);
            if (brutRotorOn && IsUnder(i, brutRotorBone)) hide = false;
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
    ApplyVRBodyFrame(comp, a, n, liveDrawRefresh);
    Crouch(comp, a, n, liveDrawRefresh);
    if (float kp = VRKickPhase(); kp > 0.001f && show > 0 && !g_isGrimlock) {
        FindLegs();
        const Leg& RL = g_leg[1];
        if (RL.thigh >= 0 && RL.knee >= 0 && RL.ankle >= 0 && RL.thigh < n && RL.knee < n && RL.ankle < n) {
            Vec3 T = V3(a + RL.thigh * 8 + 4), K = V3(a + RL.knee * 8 + 4), A = V3(a + RL.ankle * 8 + 4);
            float legLen = Len(Sub(K, T)) + Len(Sub(A, K));
            Vec3 fwd = { 1.0f, 0.0f, 0.0f };
            if (RL.toes >= 0 && RL.toes < n) {
                Vec3 tf = Sub(V3(a + RL.toes * 8 + 4), A);
                tf.z = 0.0f;
                if (Len(tf) > 1.0f) fwd = Nrm(tf);
            }
            float upFrac = 0.0f, fwdFrac = 0.0f;
            if (kp < 0.42f) {
                float u = kp / 0.42f;
                u = u * u * (3.0f - 2.0f * u);
                upFrac = 0.58f * u;
                fwdFrac = 0.36f * u;
            } else if (kp < 0.58f) {
                float u = (kp - 0.42f) / 0.16f;
                u = u * u * u;
                upFrac = 0.58f * (1.0f - u) - 0.08f * u;
                fwdFrac = 0.36f + 0.12f * u;
            } else {
                float u = (kp - 0.58f) / 0.42f;
                u = u * u * (3.0f - 2.0f * u);
                upFrac = -0.08f * (1.0f - u);
                fwdFrac = 0.48f * (1.0f - u);
            }
            Vec3 stompTarget = Add(A, Add(Scl(fwd, legLen * fwdFrac), Vec3{ 0.0f, 0.0f, legLen * upFrac }));
            BendLeg(a, n, RL, stompTarget, fwd);
        }
    }
    g_syncValid = false;
    ArmsIK(comp, a, n, liveDrawRefresh);
    SizeLimbsImpl(a, n, blend);
    ApplyGrimlockSwordPose(a, n, liveDrawRefresh);
    ApplyBruticusFlamethrowerBarrel(a, n, liveDrawRefresh);
    if (!liveDrawRefresh) AlignBruticusFlamethrowerFX(comp, a, n, s_brutFlameNozzleBone);
    if (!liveDrawRefresh) CacheGiantKickNotifies(comp);
    if (brutRotorOn && brutNativeRotorOk && !CameraSceneOn() && g_armSolved[0]) {
        static float s_shieldBlend = 0.0f;
        static DWORD s_shieldLastT = 0;
        if (!liveDrawRefresh) {
            DWORD nowS = GetTickCount();
            float dtS = s_shieldLastT ? fminf(fmaxf((float)(nowS - s_shieldLastT) * 0.001f, 0.001f), 0.05f) : 0.016f;
            s_shieldLastT = nowS;
            const float targetSB = VRBruticusShieldActive() ? 1.0f : 0.0f;
            if (targetSB > s_shieldBlend) s_shieldBlend = fminf(targetSB, s_shieldBlend + dtS * 7.5f);
            else                          s_shieldBlend = fmaxf(targetSB, s_shieldBlend - dtS * 6.0f);
        }
        const float sb = s_shieldBlend * s_shieldBlend * (3.0f - 2.0f * s_shieldBlend);

        Mat3 vrShR = BoneRot(a + brutShoulderL * 8);
        Vec3 vrShP = V3(a + brutShoulderL * 8 + 4);
        Vec3 vrForeP = V3(a + brutElbowL * 8 + 4);
        Vec3 vrHandP = V3(a + brutHandL * 8 + 4);
        const float uScale = (g_arm[0].bindOk && g_arm[0].l1Ref > 1.0f)
                           ? (Len(Sub(vrForeP, vrShP)) / g_arm[0].l1Ref)
                           : ((g_armFitOn[0] && g_armFit[0] > 0.15f) ? g_armFit[0] : 0.72f);
        const float fScale = (g_arm[0].bindOk && g_arm[0].l2Ref > 1.0f)
                           ? (Len(Sub(vrHandP, vrForeP)) / g_arm[0].l2Ref)
                           : uScale;

        if (show < 2 && !vrik3p) {
            for (int i = brutRotorBone; i < n; i++) {
                if (!IsUnder(i, brutRotorBone)) continue;
                if (brutHasBlades && (i == brutBlades[0] || i == brutBlades[1] || i == brutBlades[2] || i == brutBlades[3]))
                    continue;
                float* b = a + i * 8;
                b[4] = vrShP.x; b[5] = vrShP.y; b[6] = vrShP.z;
                b[7] = g_hideScale;
            }
        } else {
            Mat3 shPodR = Mul(vrShR, brutNativeRotorInShR);
            Vec3 shPodP = Add(vrShP, Scl(Mul(vrShR, brutNativeRotorInShP), uScale));
            MoveSubtree(a, n, brutRotorBone, shPodR, shPodP);
            for (int i = brutRotorBone; i < n; i++) {
                if (!IsUnder(i, brutRotorBone)) continue;
                if (brutHasBlades && (i == brutBlades[0] || i == brutBlades[1] || i == brutBlades[2] || i == brutBlades[3]))
                    continue;
                float* b = a + i * 8;
                if (i != brutRotorBone) {
                    Vec3 d = Sub(V3(b + 4), shPodP);
                    Vec3 p = Add(shPodP, Scl(d, uScale));
                    b[4] = p.x; b[5] = p.y; b[6] = p.z;
                }
                b[7] *= uScale;
            }
        }

        const float rotorBase = (g_armFitOn[0] && g_armFitBase[0] > 0.15f) ? fmaxf(g_armFitBase[0], fScale) : fScale;
        const float stowedSc = fminf(fmaxf(rotorBase * 0.62f, fScale * 0.72f), 0.72f);
        const float shieldSc = fminf(fmaxf(rotorBase * 1.30f, 0.98f), 1.12f);

        if (brutHasBlades) {
            Vec3 foreVec = Sub(vrHandP, vrForeP);
            float foreLen = Len(foreVec);
            Vec3 foreDir = foreLen > 1.0f ? Scl(foreVec, 1.0f / foreLen) : Vec3{ 1.0f, 0.0f, 0.0f };
            Vec3 rawOut = g_brutLeftCtrlOk ? Scl(g_brutLeftCtrlRot.col(1), -1.0f) : Vec3{ 0.0f, -1.0f, 0.0f };
            Vec3 outProj = Sub(rawOut, Scl(foreDir, Dot(rawOut, foreDir)));
            Vec3 outerDir = (Len(outProj) > 0.15f) ? Nrm(outProj) : Nrm(Cross(foreDir, Vec3{ 0.0f, 0.0f, 1.0f }));

            Vec3 hubX = outerDir;
            Vec3 hubZ = foreDir;
            Vec3 hubY = Nrm(Cross(hubZ, hubX));
            Mat3 hubR = FromCols(hubX, hubY, hubZ);

            // Exact same forearm mount point (~54% elbow->wrist): mounted flush onto the outer face of the restored
            // Vortex fuselage plates with zero clip or midair gap!
            const float outDist = (46.0f + 6.0f * (1.0f - sb)) * fScale + 10.0f * sb;
            Vec3 hubP = Add(Add(vrForeP, Scl(foreVec, 0.54f)), Scl(outerDir, outDist));
            const float bladeSc = stowedSc + (shieldSc - stowedSc) * sb;

            for (int k = 0; k < 4; ++k) {
                int bi = brutBlades[k];
                Mat3 bR = Mul(hubR, brutBladeInHubR[k]);
                Vec3 bP = Add(hubP, Scl(Mul(hubR, brutBladeInHubP[k]), bladeSc));
                float* bb = a + bi * 8;
                SetBoneRot(bb, bR);
                bb[4] = bP.x; bb[5] = bP.y; bb[6] = bP.z;
                bb[7] = bladeSc;
            }

            if (!liveDrawRefresh) {
                float l2w[16] = {};
                if (g_off.l2w > 0 && ReadMem(comp + g_off.l2w, l2w, sizeof l2w)) {
                    BodyCompFrameNow(comp, l2w);
                    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
                    float cScale = Len(rx);
                    if (cScale > 0.01f) {
                        Mat3 cRot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
                        Vec3 cPos = V3(l2w + 12);
                        g_brutShieldWorldPos = Add(cPos, Scl(Mul(cRot, hubP), cScale));
                        g_brutShieldWorldRot = Mul(cRot, hubR);
                        g_brutShieldWorldOk = (sb > 0.05f);
                    }
                }
            }
        }
        if (!liveDrawRefresh && !s_rotLogged) {
            s_rotLogged = true;
            Log("body: Bruticus Vortex Rotor split-mount active (shoulder pod+tail on shoulder, 4 blades organically folded on forearm -> LT wrist shield, uS=%.2f fS=%.2f baseS=%.2f shS=%.2f)", uScale, fScale, rotorBase, shieldSc);
        }
    } else if (!liveDrawRefresh && !brutRotorOn) {
        g_brutShieldWorldOk = false;
    }
    if (!liveDrawRefresh) UpdateBruticusHelibladeFX(comp);
    if (g_sk.isBruticus && !liveDrawRefresh) {
        FindLegs();
        int chestB = g_sk.spine[2] >= 0 ? g_sk.spine[2] : (g_sk.spine[1] >= 0 ? g_sk.spine[1] : g_sk.spine[0]);
        int sh[2] = { g_arm[0].shoulder, g_arm[1].shoulder };
        int elb[2] = { g_arm[0].elbow, g_arm[1].elbow };
        int ha[2] = { g_arm[0].hand, g_arm[1].hand };
        int th[2] = { g_leg[0].thigh, g_leg[1].thigh };
        int kn[2] = { g_leg[0].knee, g_leg[1].knee };
        int ak[2] = { g_leg[0].ankle, g_leg[1].ankle };
        int toe[2] = { g_leg[0].toes, g_leg[1].toes };
        UpdateBossHitCapsules(comp, CameraFirstPersonPawn(), a, n, g_sk.head, g_sk.yawBone, chestB,
                              sh, elb, ha, th, kn, ak, toe, true);
    }
    if (show < 2) {
        for (int i = 0; i < n; i++)
            if (g_sk.group[i] == 1 && !(brutRotorOn && IsUnder(i, brutRotorBone)))
                a[i * 8 + 7] = g_hideScale;
        if (g_isBruticus && !vrik3p) HideBruticusShoulders(a, n);
    }
    if (blend) {
        const float u = 1.0f - bw;   // back toward the game's pose; head & upper chest stay hidden (never pop into eyes!)
        for (int i = 0; i < n; i++) {
            if (!vrik3p && g_sk.head >= 0 && g_sk.hideRoot[i] == g_sk.head) continue;
            if (!vrik3p && show < 2 && g_sk.group[i] == 1 && !(brutRotorOn && IsUnder(i, brutRotorBone))) continue;
            if (!vrik3p && g_isBruticus && show < 2 && IsBruticusHiddenShoulderBone(i, brutBlades, brutHasBlades)) continue;
            float* b = a + i * 8;
            const float* h = g_rawComposeBases + i * 8;
            float d = b[0] * h[0] + b[1] * h[1] + b[2] * h[2] + b[3] * h[3], sg = d < 0 ? -1.0f : 1.0f, q2 = 0;
            for (int k = 0; k < 4; k++) { b[k] += (h[k] * sg - b[k]) * u; q2 += b[k] * b[k]; }
            float inv = q2 > 1e-12f ? 1.0f / sqrtf(q2) : 1.0f;
            for (int k = 0; k < 4; k++) b[k] *= inv;
            for (int k = 4; k < 8; k++) b[k] += (h[k] - b[k]) * u;
        }
        ApplyAnisoSegments(comp, a, n, g_lastAnisoPlan, bw);
        if (g_syncValid) {
            const int elbB = (g_syncGunSide == 0 || g_syncGunSide == 1) ? g_arm[g_syncGunSide].elbow : -1;
            if (elbB >= 0 && elbB < n) {
                const float* hb = g_rawComposeBases + elbB * 8;
                Vec3 natElbP = V3(hb + 4);
                Mat3 natElbR = BoneRot(hb);
                float natElbS = (hb[7] > 0.05f && hb[7] < 10.0f) ? hb[7] : 1.0f;
                g_syncElbPos = Add(natElbP, Scl(Sub(g_syncElbPos, natElbP), bw));
                g_syncElbScale = natElbS + (g_syncElbScale - natElbS) * bw;
                g_syncElbRot = Frame(
                    Nrm(Add(natElbR.col(0), Scl(Sub(g_syncElbRot.col(0), natElbR.col(0)), bw))),
                    Nrm(Add(natElbR.col(2), Scl(Sub(g_syncElbRot.col(2), natElbR.col(2)), bw))));
                if (g_syncHasSock) {
                    g_syncMuzComp = Add(g_syncElbPos, Mul(g_syncElbRot, Scl(g_syncSockMuzzle, g_syncElbScale)));
                } else {
                    g_syncMuzComp = Add(natElbP, Scl(Sub(g_syncMuzComp, natElbP), bw));
                }
                g_syncMuzRotComp = Frame(
                    Nrm(Add(natElbR.col(0), Scl(Sub(g_syncMuzRotComp.col(0), natElbR.col(0)), bw))),
                    Nrm(Add(natElbR.col(2), Scl(Sub(g_syncMuzRotComp.col(2), natElbR.col(2)), bw))));
            }
        }
    }
    if (g_syncValid) {
        SyncWeaponMuzzleSockets(g_syncWep, g_syncGunSide, a, n, g_syncMuzComp, g_syncMuzRotComp);
        SyncWeaponAttachedFX(comp, g_syncWep, g_syncGunSide, a, n, g_syncMuzComp, g_syncMuzRotComp);
    }
    // 1P Limb-Morph Transformation: keep arms & legs visible while hiding ONLY torso/chest/head so view stays clear!
    if (!vrik3p && (g_cfg.transformMode == 1 || g_cfg.transformMode == 3) && WeaponsTransforming()) {
        HideRobotTorsoKeepLimbs(a, n);
    }
    if (g_sk.isBruticus) {
        ApplyBruticusArmorPlates(g_robotComp, g_sk.mesh, a, n);
    }
    UpdateAnisoTargets(comp);
    if (!liveDrawRefresh) PublishLocalVRPoseIfMP(CameraFirstPersonPawn(), false);
}

struct BrutArmorMap {
    uintptr_t mesh = 0;
    bool valid = false;
    bool isBruticus = false;
    int n = 0;
    int8_t  plateIdx[kMaxBones] = {};
    uint8_t peelTier[kMaxBones] = {};
    int parent[kMaxBones] = {};
};
static std::unordered_map<uintptr_t, BrutArmorMap> g_brutArmorCache;

static void ClassifyBruticusArmorBone(const char* bn, int8_t& outPlate, uint8_t& outTier)
{
    outPlate = -1;
    outTier = 0;
    if (!bn || !*bn) return;
    // Never shrink core skeleton joints, hand grips, weapons, or Vortex rotor shield!
    if (strstr(bn, "_XB") || strstr(bn, "_XR") || strstr(bn, "_XL2") || strstr(bn, "_XW")) return;
    if (strstr(bn, "L_ClavRobo01") || strstr(bn, "L_CloudA_PadRobo") || strstr(bn, "L_CloudB_PadRobo")) return;

    auto setBone = [&](int8_t p, uint8_t t) { outPlate = p; outTier = t; };
    auto anySub = [&](std::initializer_list<const char*> keys) -> bool {
        for (const char* k : keys) if (strstr(bn, k)) return true;
        return false;
    };

    // Plate 0: Center Chest (Onslaught)
    if (strstr(bn, "C_Lumbar")) {
        if (anySub({ "01Robo01", "02Robo01" })) setBone(0, 1);
        else if (anySub({ "01Robo02", "02Robo02", "02Robo03" })) setBone(0, 2);
        else setBone(0, 3);
        return;
    }
    // Plate 1: Left Chest (Onslaught)
    if (strstr(bn, "L_Lumbar")) {
        if (anySub({ "Robo01", "Robo02", "Robo03" })) setBone(1, 1);
        else if (anySub({ "Robo04", "Robo05", "Robo06" })) setBone(1, 2);
        else setBone(1, 3);
        return;
    }
    // Plate 2: Right Chest (Onslaught)
    if (strstr(bn, "R_Lumbar")) {
        if (anySub({ "Robo01", "Robo02", "Robo03" })) setBone(2, 1);
        else if (anySub({ "Robo04", "Robo05", "Robo06" })) setBone(2, 2);
        else setBone(2, 3);
        return;
    }
    // Plate 3: Right Shoulder (Blast Off; keep parent R_ClavRobo01 in tier 3 so PadRobo01..04 peel first)
    if (strstr(bn, "R_ClavRobo01") || strstr(bn, "R_CloudA_PadRobo") || strstr(bn, "R_CloudB_PadRobo") ||
        strstr(bn, "R_CloudA_ShoulderRobo") || strstr(bn, "R_CloudA_ClavRobo") || strstr(bn, "R_CloudB_ClavRobo")) {
        if (anySub({ "PadRobo01", "PadRobo02", "ShoulderRobo01" })) setBone(3, 1);
        else if (anySub({ "PadRobo03", "PadRobo04", "ShoulderRobo02" })) setBone(3, 2);
        else setBone(3, 3);
        return;
    }
    // Plate 4: Left Shoulder (Vortex, rotor-safe!)
    if (strstr(bn, "L_CloudA_ShoulderRobo") || strstr(bn, "L_CloudA_ClavRobo") || strstr(bn, "L_CloudB_ClavRobo")) {
        if (strstr(bn, "ShoulderRobo01")) setBone(4, 1);
        else if (strstr(bn, "ShoulderRobo02")) setBone(4, 2);
        else setBone(4, 3);
        return;
    }
    // Plate 5: Left Leg (Swindle knee/calf outer armor; keep ThighRobo/HipsRobo structural)
    if (strstr(bn, "L_KneeRobo")) {
        if (strstr(bn, "Robo01")) setBone(5, 1);
        else if (strstr(bn, "Robo02")) setBone(5, 2);
        else setBone(5, 3);
        return;
    }
    // Plate 6: Right Leg (Brawl knee/calf outer armor; keep ThighRobo/HipsRobo structural)
    if (strstr(bn, "R_KneeRobo")) {
        if (strstr(bn, "Robo01")) setBone(6, 1);
        else if (strstr(bn, "Robo02")) setBone(6, 2);
        else setBone(6, 3);
        return;
    }
}

static const BrutArmorMap* ResolveBrutArmorMap(uintptr_t mesh, int expectedN)
{
    if (!mesh) return nullptr;
    auto it = g_brutArmorCache.find(mesh);
    if (it == g_brutArmorCache.end()) {
        if (g_brutArmorCache.size() >= 16) g_brutArmorCache.clear();
        BrutArmorMap& m = g_brutArmorCache[mesh];
        m.mesh = mesh;
        char meshNm[128] = "";
        ObjPath(mesh, meshNm, sizeof meshNm);
        m.isBruticus = (strstr(meshNm, "Bruticus") != nullptr);
        if (!m.isBruticus) { m.valid = true; return nullptr; }
        int idx = (int)ReadU32(mesh + kMeshRefIndex);
        uintptr_t table = ReadU32((uintptr_t)g_exe + kRefTableRva);
        uintptr_t bones = (idx >= 0 && table) ? ReadU32(table + idx * 0x20 + 8) : 0;
        int rn = (idx >= 0 && table) ? (int)ReadU32(table + idx * 0x20 + 12) : 0;
        if (!bones || rn <= 0 || rn > kMaxBones) { m.isBruticus = false; m.valid = true; return nullptr; }
        m.n = rn;
        for (int i = 0; i < rn; ++i) {
            uintptr_t b = bones + i * kBoneSize;
            int p = (int)ReadU32(b + kBoneParent);
            m.parent[i] = (p >= 0 && p < i) ? p : -1;
            char bn[64] = "";
            if (!FNameStr(ReadU32(b + kBoneName), bn, sizeof bn)) bn[0] = 0;
            ClassifyBruticusArmorBone(bn, m.plateIdx[i], m.peelTier[i]);
        }
        m.valid = true;
        it = g_brutArmorCache.find(mesh);
    }
    const BrutArmorMap& m = it->second;
    if (!m.valid || !m.isBruticus || (expectedN > 0 && m.n != expectedN)) return nullptr;
    return &m;
}

struct ArmorChunkRec {
    uintptr_t actor = 0;
    uintptr_t skelComp = 0;
    int plateIdx = -1;
    int tier = 0;
    uint32_t propId = 0;
    DWORD spawnAt = 0;
    bool loggedPose = false;
    bool poseLocked = false;
};
static constexpr int kMaxArmorChunks = 24;
static ArmorChunkRec g_armorChunks[kMaxArmorChunks] = {};
static float g_brutZoneWorldPos[7][3][3] = {};
static bool  g_brutZoneWorldOk[7][3] = {};
static uintptr_t g_brutCachedSkelMesh = 0;
static DWORD g_brutZoneCacheTick = 0;

static void HideArmorChunkSlot(ArmorChunkRec& rec)
{
    static int oActHid = -2, oCompHid = -2, oNeedRe = -2;
    static uint32_t mActHid = 0, mCompHid = 0, mNeedRe = 0;
    if (oActHid == -2) {
        oActHid = PropOffset("Engine.Actor.bHidden", &mActHid);
        oCompHid = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
        oNeedRe = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedRe);
    }
    if (rec.actor && IsLiveObject(rec.actor) && oActHid >= 0 && mActHid) {
        uint32_t w = ReadU32(rec.actor + oActHid);
        *(volatile uint32_t*)(rec.actor + oActHid) = w | mActHid;
    }
    if (rec.skelComp && IsLiveObject(rec.skelComp) && oCompHid >= 0 && mCompHid) {
        uint32_t w = ReadU32(rec.skelComp + oCompHid);
        *(volatile uint32_t*)(rec.skelComp + oCompHid) = w | mCompHid;
        SafeMarkNeedsUpdateTransform(rec.skelComp);
        SafeMarkNeedsReattach(rec.skelComp, oNeedRe, mNeedRe);
    }
}

static void ApplyArmorChunkPose(ArmorChunkRec& rec, uintptr_t mesh, float* a, int n)
{
    if (!mesh || !a || n <= 0 || n > kMaxBones) return;
    const BrutArmorMap* m = ResolveBrutArmorMap(mesh, n);
    if (!m) return;
    double sx = 0.0, sy = 0.0, sz = 0.0;
    int matchCount = 0;
    bool useAnyTier = false;
    for (int i = 0; i < n; ++i) {
        if (m->plateIdx[i] == rec.plateIdx && (int)m->peelTier[i] == rec.tier) {
            const float* bb = a + i * 8;
            sx += bb[4]; sy += bb[5]; sz += bb[6];
            ++matchCount;
        }
    }
    if (matchCount <= 0) {
        useAnyTier = true;
        for (int i = 0; i < n; ++i) {
            if (m->plateIdx[i] == rec.plateIdx) {
                const float* bb = a + i * 8;
                sx += bb[4]; sy += bb[5]; sz += bb[6];
                ++matchCount;
            }
        }
    }
    if (matchCount <= 0) return;
    const float cx = (float)(sx / matchCount);
    const float cy = (float)(sy / matchCount);
    const float cz = (float)(sz / matchCount);
    for (int i = 0; i < n; ++i) {
        float* bb = a + i * 8;
        const bool keep = useAnyTier ? (m->plateIdx[i] == rec.plateIdx)
                                     : (m->plateIdx[i] == rec.plateIdx && (int)m->peelTier[i] == rec.tier);
        if (keep) {
            bb[4] -= cx;
            bb[5] -= cy;
            bb[6] -= cz;
            bb[7] = 1.0f;
        } else {
            bb[4] = 0.0f;
            bb[5] = 0.0f;
            bb[6] = 0.0f;
            bb[7] = g_hideScale;
        }
    }
    rec.poseLocked = true;
    if (!rec.loggedPose) {
        rec.loggedPose = true;
        Log("body: armor chunk %08X isolated plate=%d tier=%d (%d bones centered at 0,0,0%s)",
            (unsigned)rec.actor, rec.plateIdx, rec.tier, matchCount, useAnyTier ? ", fallback-all-tiers" : "");
    }
    static int oActHid = -2, oCompHid = -2, oNeedRe = -2, oNoSkelUpd = -2, oForceRef = -2;
    static uint32_t mActHid = 0, mCompHid = 0, mNeedRe = 0, mNoSkelUpd = 0, mForceRef = 0;
    if (oActHid == -2) {
        oActHid = PropOffset("Engine.Actor.bHidden", &mActHid);
        oCompHid = PropOffset("Engine.PrimitiveComponent.HiddenGame", &mCompHid);
        oNeedRe = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedRe);
        oNoSkelUpd = PropOffset("Engine.SkeletalMeshComponent.bNoSkeletonUpdate", &mNoSkelUpd);
        oForceRef = PropOffset("Engine.SkeletalMeshComponent.bForceRefpose", &mForceRef);
    }
    if (rec.skelComp && IsLiveObject(rec.skelComp)) {
        if (oNoSkelUpd >= 0 && mNoSkelUpd) {
            uint32_t w = ReadU32(rec.skelComp + oNoSkelUpd);
            if (!(w & mNoSkelUpd)) *(volatile uint32_t*)(rec.skelComp + oNoSkelUpd) = w | mNoSkelUpd;
        }
        if (oForceRef >= 0 && mForceRef) {
            uint32_t w = ReadU32(rec.skelComp + oForceRef);
            if (w & mForceRef) *(volatile uint32_t*)(rec.skelComp + oForceRef) = w & ~mForceRef;
        }
    }
    bool dirtyComp = false;
    if (rec.actor && IsLiveObject(rec.actor) && oActHid >= 0 && mActHid) {
        uint32_t w = ReadU32(rec.actor + oActHid);
        if (w & mActHid) *(volatile uint32_t*)(rec.actor + oActHid) = w & ~mActHid;
    }
    if (rec.skelComp && IsLiveObject(rec.skelComp) && oCompHid >= 0 && mCompHid) {
        uint32_t w = ReadU32(rec.skelComp + oCompHid);
        if (w & mCompHid) {
            *(volatile uint32_t*)(rec.skelComp + oCompHid) = w & ~mCompHid;
            dirtyComp = true;
        }
    }
    if (dirtyComp && IsComponentAttached(rec.skelComp)) {
        SafeMarkNeedsUpdateTransform(rec.skelComp);
        SafeMarkNeedsReattach(rec.skelComp, oNeedRe, mNeedRe);
    }
}

static void ApplyBruticusArmorPlates(uintptr_t comp, uintptr_t mesh, float* a, int n)
{
    if (!mesh || !a || n <= 0 || n > kMaxBones) return;
    if (!BossModeIsMatchActive()) return;
    const BrutArmorMap* mp = ResolveBrutArmorMap(mesh, n);
    if (!mp) return;
    const BrutArmorMap& m = *mp;

    // Cache Bruticus bone-cluster world centroids for chunk drop spawns (host + clients)
    const DWORD nowMs = GetTickCount();
    g_brutCachedSkelMesh = mesh;
    if (comp && (nowMs - g_brutZoneCacheTick >= 60u)) {
        float l2w[16] = {};
        if (EngineCompLocalToWorld(comp, l2w)) {
            g_brutZoneCacheTick = nowMs;
            double sum[7][3][3] = {};
            int cnt[7][3] = {};
            for (int i = 0; i < n; ++i) {
                const int8_t pi = m.plateIdx[i];
                const uint8_t tr = m.peelTier[i];
                if (pi < 0 || pi >= 7 || tr < 1 || tr > 3) continue;
                const float* bb = a + i * 8;
                sum[pi][tr - 1][0] += bb[4];
                sum[pi][tr - 1][1] += bb[5];
                sum[pi][tr - 1][2] += bb[6];
                ++cnt[pi][tr - 1];
            }
            for (int p = 0; p < 7; ++p) {
                for (int t = 0; t < 3; ++t) {
                    if (cnt[p][t] > 0) {
                        const float lx = (float)(sum[p][t][0] / cnt[p][t]);
                        const float ly = (float)(sum[p][t][1] / cnt[p][t]);
                        const float lz = (float)(sum[p][t][2] / cnt[p][t]);
                        g_brutZoneWorldPos[p][t][0] = l2w[0] * lx + l2w[4] * ly + l2w[8]  * lz + l2w[12];
                        g_brutZoneWorldPos[p][t][1] = l2w[1] * lx + l2w[5] * ly + l2w[9]  * lz + l2w[13];
                        g_brutZoneWorldPos[p][t][2] = l2w[2] * lx + l2w[6] * ly + l2w[10] * lz + l2w[14];
                        g_brutZoneWorldOk[p][t] = isfinite(g_brutZoneWorldPos[p][t][0]) &&
                                                  isfinite(g_brutZoneWorldPos[p][t][1]) &&
                                                  isfinite(g_brutZoneWorldPos[p][t][2]);
                    }
                }
            }
        }
    }

    const uint8_t intactMask = BossModeArmorIntactMask();
    const uint16_t stageMask = BossModeArmorStageMask();
    if (stageMask == 0 && intactMask == 0x7Fu) return;

    static uint8_t  s_loggedMask = 0x7Fu;
    static uint16_t s_loggedStageMask = 0;
    int hiddenBones = 0;
    for (int i = 0; i < n; ++i) {
        const int8_t pi = m.plateIdx[i];
        if (pi < 0 || pi >= 7) continue;
        uint8_t st = (uint8_t)((stageMask >> (2 * pi)) & 3u);
        if (!(intactMask & (1u << pi))) st = 3u;
        if (st == 0 || st < m.peelTier[i]) continue;
        float* bb = a + i * 8;
        int p = m.parent[i];
        if (p >= 0 && p < n) {
            const float* pb = a + p * 8;
            bb[4] = pb[4]; bb[5] = pb[5]; bb[6] = pb[6];
        }
        bb[7] *= g_hideScale;
        ++hiddenBones;
    }
    if (stageMask != s_loggedStageMask || intactMask != s_loggedMask) {
        s_loggedMask = intactMask;
        s_loggedStageMask = stageMask;
        Log("body: Bruticus armor plates applied (mask=0x%02X stages=0x%04X hiddenBones=%d)",
            intactMask, stageMask, hiddenBones);
    }
}

// ---- Multiplayer Remote VR Player IK (Strict Native Proportions: height + posture + limbs/head/fingers ONLY) ----
struct RemoteSkel {
    uintptr_t mesh = 0;
    bool valid = false;
    bool isBruticus = false;
    int n = 0;
    int parent[kMaxBones] = {};
    float ref[kMaxBones][7] = {};
    int head = -1, hips = -1, chest = -1, spine[3] = { -1, -1, -1 };
    bool headRotOk = false;
    Vec3 headFwd = { 1, 0, 0 }, headRight = { 0, 1, 0 }, headUp = { 0, 0, 1 };
    Vec3 bindFwd = { 1, 0, 0 }, bindRight = { 0, 1, 0 };
    Arm arm[2] = {};
    Leg leg[2] = {};
    int fingerBone[2][4][2] = {};
    bool fingersOk[2] = {};
    Vec3 fingerPalm[2] = {}, fingerStraight[2] = {};
    float bindEyeH = 200.0f;
    int brutRotorBone = -1;
    int brutBlades[4] = { -1, -1, -1, -1 };
    bool brutHasBlades = false;
    Mat3 brutBladeInHubR[4] = {};
    Vec3 brutBladeInHubP[4] = {};
};
static std::unordered_map<uintptr_t, RemoteSkel> g_remoteSkelCache;

static void RemoteBindPose(const RemoteSkel& sk, int b, Mat3& r, Vec3& p)
{
    int chain[64], k = 0;
    for (int i = b; i >= 0 && i < sk.n && k < 64; i = sk.parent[i]) chain[k++] = i;
    r = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
    p = { 0, 0, 0 };
    while (k-- > 0) {
        int i = chain[k];
        const float* q = sk.ref[i];
        p = Add(p, Mul(r, Vec3{ q[4], q[5], q[6] }));
        r = Mul(r, QuatToMat(q[0], q[1], q[2], q[3]));
    }
}

static const RemoteSkel* ResolveRemoteSkel(uintptr_t mesh)
{
    if (!mesh) return nullptr;
    auto it = g_remoteSkelCache.find(mesh);
    if (it != g_remoteSkelCache.end()) return it->second.valid ? &it->second : nullptr;
    if (g_remoteSkelCache.size() >= 32) g_remoteSkelCache.clear();

    RemoteSkel& sk = g_remoteSkelCache[mesh];
    sk.mesh = mesh;
    int idx = (int)ReadU32(mesh + kMeshRefIndex);
    uintptr_t table = ReadU32((uintptr_t)g_exe + kRefTableRva);
    if (idx < 0 || !table) return nullptr;
    uintptr_t bones = ReadU32(table + idx * 0x20 + 8);
    int n = (int)ReadU32(table + idx * 0x20 + 12);
    if (!bones || n <= 0 || n > kMaxBones) return nullptr;
    sk.n = n;

    char bnames[kMaxBones][48] = {};
    for (int i = 0; i < n; ++i) {
        uintptr_t b = bones + i * kBoneSize;
        sk.parent[i] = (int)ReadU32(b + kBoneParent);
        if (sk.parent[i] >= i) sk.parent[i] = -1;
        if (!FNameStr(ReadU32(b + kBoneName), bnames[i], 48)) strcpy_s(bnames[i], "?");
        for (int k = 0; k < 7; ++k) {
            uint32_t u = ReadU32(b + (k < 4 ? k * 4 : 0x10 + (k - 4) * 4));
            memcpy(&sk.ref[i][k], &u, 4);
        }
    }
    auto findB = [&](const char* name) -> int {
        for (int i = 0; i < n; ++i) if (!strcmp(bnames[i], name)) return i;
        return -1;
    };
    for (int i = 0; i < n; ++i) {
        if (sk.head < 0 && strstr(bnames[i], "Head") && !(sk.parent[i] >= 0 && strstr(bnames[sk.parent[i]], "Head"))) sk.head = i;
        if (strstr(bnames[i], "Spine00_Hips")) sk.hips = i;
        else if (sk.spine[0] < 0 && strstr(bnames[i], "C_Spine01") && !strstr(bnames[i], "Robo")) sk.spine[0] = i;
        else if (sk.spine[1] < 0 && strstr(bnames[i], "C_Spine02") && !strstr(bnames[i], "Robo")) sk.spine[1] = i;
        else if (sk.spine[2] < 0 && strstr(bnames[i], "C_Spine03") && !strstr(bnames[i], "Robo")) sk.spine[2] = i;
    }
    char meshNm[128] = "";
    ObjPath(mesh, meshNm, sizeof meshNm);
    sk.isBruticus = (strstr(meshNm, "Bruticus") != nullptr);
    if (sk.isBruticus) {
        sk.brutRotorBone = findB("L_ClavRobo01_XT");
        sk.brutBlades[0] = findB("L_CloudA_PadRobo01_XT");
        sk.brutBlades[1] = findB("L_CloudA_PadRobo02_XT");
        sk.brutBlades[2] = findB("L_CloudA_PadRobo04_XT");
        sk.brutBlades[3] = findB("L_CloudA_PadRobo05_XT");
        if (sk.brutRotorBone >= 0 && sk.brutBlades[0] >= 0 && sk.brutBlades[1] >= 0 &&
            sk.brutBlades[2] >= 0 && sk.brutBlades[3] >= 0) {
            const Vec3 kHubCenterRo = { 52.0f, -4.2f, 15.0f };
            const Vec3 kHubXRo = Nrm(Vec3{ 0.775f, 0.0f, 0.632f });
            const Vec3 kHubYRo = { 0.0f, 1.0f, 0.0f };
            const Vec3 kHubZRo = Cross(kHubXRo, kHubYRo);
            const Mat3 kHubInRo = FromCols(kHubXRo, kHubYRo, kHubZRo);
            Mat3 natRotorR; Vec3 natRotorP;
            RemoteBindPose(sk, sk.brutRotorBone, natRotorR, natRotorP);
            Mat3 natHubR = Mul(natRotorR, kHubInRo);
            Vec3 natHubP = Add(natRotorP, Mul(natRotorR, kHubCenterRo));
            for (int k = 0; k < 4; ++k) {
                Mat3 bR0; Vec3 bP0;
                RemoteBindPose(sk, sk.brutBlades[k], bR0, bP0);
                sk.brutBladeInHubR[k] = Mul(Tr(natHubR), bR0);
                sk.brutBladeInHubP[k] = Mul(Tr(natHubR), Sub(bP0, natHubP));
            }
            sk.brutHasBlades = true;
        }
    }

    const char* sideName[2] = { "L", "R" };
    Vec3 shBindP[2] = {}; bool shBindOk[2] = {};
    for (int s = 0; s < 2; ++s) {
        char bn[64]; sprintf_s(bn, "%s_Arm02_Shoulder_XB", sideName[s]);
        int si = findB(bn);
        if (si >= 0) { Mat3 sr; RemoteBindPose(sk, si, sr, shBindP[s]); shBindOk[s] = true; }
    }
    Vec3 bindBodyFwd = { 1, 0, 0 };
    if (shBindOk[0] && shBindOk[1]) {
        Vec3 sl = Sub(shBindP[1], shBindP[0]); sl.z = 0.0f;
        if (Len(sl) > 1e-3f) {
            bindBodyFwd = Nrm(Cross(Nrm(sl), Vec3{ 0, 0, 1 }));
            if (bindBodyFwd.x < 0.0f) bindBodyFwd = Scl(bindBodyFwd, -1.0f);
        }
    }
    for (int s = 0; s < 2; ++s) {
        char bn[64];
        Arm& A = sk.arm[s];
        sprintf_s(bn, "%s_Arm01_Clav_XB", sideName[s]);         A.clav = findB(bn);
        sprintf_s(bn, "%s_Arm02_Shoulder_XB", sideName[s]);     A.shoulder = findB(bn);
        sprintf_s(bn, "%s_Arm03_Elbow_XB", sideName[s]);        A.elbow = findB(bn);
        sprintf_s(bn, "%s_Arm04_Hand_XB", sideName[s]);         A.hand = findB(bn);
        sprintf_s(bn, "%s_Weapon01_Wpn_XW", sideName[s]);       A.weapon = findB(bn);
        sprintf_s(bn, "%s_Finger03_Middle01_XL2", sideName[s]); A.finger = findB(bn);
        sprintf_s(bn, "%s_Finger01_Thumb01_XL2", sideName[s]);  A.thumb = findB(bn);
        if (A.shoulder >= 0 && A.elbow >= 0 && A.hand >= 0) {
            Mat3 sR, eR, hR; Vec3 sP, eP, hP;
            RemoteBindPose(sk, A.shoulder, sR, sP);
            RemoteBindPose(sk, A.elbow, eR, eP);
            RemoteBindPose(sk, A.hand, hR, hP);
            Vec3 uBind = Sub(eP, sP), fBind = Sub(hP, eP);
            float l1 = Len(uBind), l2 = Len(fBind);
            if (l1 > 1.0f && l2 > 1.0f) {
                Vec3 uDir = Nrm(uBind), fDir = Nrm(fBind), up = { 0, 0, 1 };
                Vec3 uPerp = Sub(up, Scl(uDir, Dot(up, uDir)));
                if (Len(uPerp) < 0.1f) uPerp = Sub(Vec3{ 1, 0, 0 }, Scl(uDir, uDir.x));
                Vec3 fPerp = Sub(up, Scl(fDir, Dot(up, fDir)));
                if (Len(fPerp) < 0.1f) fPerp = Sub(Vec3{ 1, 0, 0 }, Scl(fDir, fDir.x));
                A.l1Ref = l1; A.l2Ref = l2;
                A.uRefFrameT = Tr(Frame(Mul(Tr(sR), uDir), Mul(Tr(sR), Nrm(uPerp))));
                A.fRefFrameT = Tr(Frame(Mul(Tr(eR), fDir), Mul(Tr(eR), Nrm(fPerp))));
                A.hFromE = Mul(Tr(eR), hR);
                A.bindOk = true;
                Vec3 flB = Mul(Tr(hR), fDir);
                Vec3 tlB = Mul(Tr(hR), bindBodyFwd);
                if (Len(Sub(tlB, Scl(flB, Dot(tlB, flB)))) < 0.15f) tlB = Mul(Tr(hR), Vec3{ 0, 0, 1 });
                A.flBind = flB;
                A.handLocalBind = Frame(flB, tlB);
                if (A.weapon >= 0) {
                    Vec3 wp = { sk.ref[A.weapon][4], sk.ref[A.weapon][5], sk.ref[A.weapon][6] };
                    A.palmOffBind = fminf(fmaxf(Len(wp) * 0.5f, 8.0f), 18.0f);
                } else {
                    A.palmOffBind = 12.0f;
                }
                A.handBindOk = true;
            }
        }
    }
    if (!sk.arm[0].bindOk || !sk.arm[1].bindOk) return nullptr;

    Vec3 bindFwd = { 1, 0, 0 };
    int thighL = findB("L_Leg01_Thigh_XB"), thighR = findB("R_Leg01_Thigh_XB");
    float hipFwdSign = 1.0f;
    if (thighL >= 0 && thighR >= 0) {
        Mat3 rL, rR; Vec3 pL, pR;
        RemoteBindPose(sk, thighL, rL, pL);
        RemoteBindPose(sk, thighR, rR, pR);
        float rx = pR.x - pL.x, ry = pR.y - pL.y;
        if (ry < 0.0f && fabsf(ry) >= fabsf(rx)) hipFwdSign = -1.0f;
        Vec3 hR = Sub(pR, pL); hR.z = 0.0f;
        if (Len(hR) > 1e-3f) bindFwd = Nrm(Scl(Vec3{ hR.y, -hR.x, 0.0f }, hipFwdSign));
    }
    sk.chest = (sk.spine[0] >= 0) ? sk.spine[0] : (sk.spine[1] >= 0) ? sk.spine[1] : (sk.spine[2] >= 0) ? sk.spine[2] : sk.hips;
    sk.bindFwd = bindFwd;
    sk.bindRight = Nrm(Cross(Vec3{ 0, 0, 1 }, bindFwd));

    float minFootZ = 0.0f; bool haveFootZ = false;
    for (int s = 0; s < 2; ++s) {
        char bn[64];
        Leg& L = sk.leg[s];
        sprintf_s(bn, "%s_Leg01_Thigh_XB", sideName[s]); L.thigh = findB(bn);
        sprintf_s(bn, "%s_Leg02_Knee_XB", sideName[s]);  L.knee = findB(bn);
        sprintf_s(bn, "%s_Leg03_Ankle_XB", sideName[s]); L.ankle = findB(bn);
        sprintf_s(bn, "%s_Leg04_Toes_XL2", sideName[s]); L.toes = findB(bn);
        if (L.thigh >= 0 && L.knee >= 0 && L.ankle >= 0 && L.toes >= 0 &&
            sk.parent[L.knee] == L.thigh && sk.parent[L.ankle] == L.knee) {
            Mat3 tR, kR, aR, toR; Vec3 tP, kP, aP, toP;
            RemoteBindPose(sk, L.thigh, tR, tP);
            RemoteBindPose(sk, L.knee,  kR, kP);
            RemoteBindPose(sk, L.ankle, aR, aP);
            RemoteBindPose(sk, L.toes,  toR, toP);
            Vec3 tBind = Sub(kP, tP), sBind = Sub(aP, kP);
            float l1 = Len(tBind), l2 = Len(sBind);
            Vec3 fBind = Sub(toP, aP); fBind.z = 0.0f;
            Vec3 footFwdBind = (Len(fBind) > 1.0f) ? Nrm(fBind) : bindFwd;
            if (Dot(footFwdBind, bindFwd) < 0.0f) footFwdBind = Scl(footFwdBind, -1.0f);
            if (l1 > 1.0f && l2 > 1.0f) {
                Vec3 tDir = Nrm(tBind), sDir = Nrm(sBind);
                Vec3 tFwd = Sub(bindFwd, Scl(tDir, Dot(bindFwd, tDir)));
                Vec3 sFwd = Sub(bindFwd, Scl(sDir, Dot(bindFwd, sDir)));
                if (Len(tFwd) > 0.1f && Len(sFwd) > 0.1f) {
                    L.l1Ref = l1; L.l2Ref = l2;
                    L.footSoleH = fminf(fmaxf(aP.z - toP.z + 6.0f, 8.0f), 60.0f);
                    L.tRefFrameT = Tr(Frame(Mul(Tr(tR), tDir), Mul(Tr(tR), Nrm(tFwd))));
                    L.sRefFrameT = Tr(Frame(Mul(Tr(kR), sDir), Mul(Tr(kR), Nrm(sFwd))));
                    L.footRefLocal = Mul(Tr(Frame(footFwdBind, Vec3{ 0, 0, 1 })), aR);
                    L.bindOk = true;
                    float fz = aP.z - L.footSoleH;
                    if (!haveFootZ || fz < minFootZ) { minFootZ = fz; haveFootZ = true; }
                }
            }
        }
    }

    if (sk.head >= 0) {
        Mat3 hr; Vec3 hp;
        RemoteBindPose(sk, sk.head, hr, hp);
        Vec3 side[2] = {}; int ns[2] = {};
        for (int i = 0; i < n; ++i) {
            if (!strstr(bnames[i], "Eyelid")) continue;
            bool under = false;
            for (int p = sk.parent[i]; p >= 0; p = sk.parent[p]) if (p == sk.head) { under = true; break; }
            int sd = bnames[i][0] == 'R' ? 1 : bnames[i][0] == 'L' ? 0 : -1;
            if (!under || sd < 0) continue;
            Mat3 r; Vec3 p; RemoteBindPose(sk, i, r, p);
            side[sd] = Add(side[sd], p); ns[sd]++;
        }
        Vec3 right = { 0, 1, 0 };
        bool gotEyelids = false;
        if (ns[0] && ns[1]) {
            Vec3 rE = Sub(Scl(side[1], 1.0f / ns[1]), Scl(side[0], 1.0f / ns[0]));
            rE.z = 0.0f;
            if (Len(rE) >= 0.5f) { right = Nrm(rE); gotEyelids = true; }
        }
        if (!gotEyelids) {
            Mat3 lr, rr; Vec3 lp, rp;
            RemoteBindPose(sk, sk.arm[0].shoulder, lr, lp);
            RemoteBindPose(sk, sk.arm[1].shoulder, rr, rp);
            Vec3 d = Sub(rp, lp); d.z = 0.0f;
            if (Len(d) > 1.0f) right = Nrm(d);
        }
        Vec3 fwd = Cross(right, Vec3{ 0, 0, 1 });
        sk.headRight = Mul(Tr(hr), right);
        sk.headFwd = Mul(Tr(hr), fwd);
        sk.headUp = Mul(Tr(hr), Vec3{ 0, 0, 1 });
        sk.headRotOk = true;
        if (haveFootZ) sk.bindEyeH = fminf(fmaxf(hp.z - minFootZ + 8.0f, 90.0f), 750.0f);
    }

    const char* fname[4] = { "Finger02_Index", "Finger03_Middle", "Finger04_Ring", "Finger01_Thumb" };
    for (int s = 0; s < 2; ++s) {
        for (int f = 0; f < 4; ++f)
            for (int j = 0; j < 2; ++j) {
                char bn[64];
                sprintf_s(bn, "%s_%s%02d_XL2", sideName[s], fname[f], j + 1);
                sk.fingerBone[s][f][j] = findB(bn);
            }
        int hand = sk.arm[s].hand;
        bool fok = (hand >= 0);
        for (int f = 0; f < 4 && fok; ++f) {
            int b1 = sk.fingerBone[s][f][0];
            if (b1 < 0 || sk.parent[b1] != hand) fok = false;
        }
        if (fok) {
            auto rPos = [&](int i) { return Vec3{ sk.ref[i][4], sk.ref[i][5], sk.ref[i][6] }; };
            Vec3 along = Nrm(rPos(sk.fingerBone[s][1][0]));
            Vec3 across = Nrm(Sub(rPos(sk.fingerBone[s][0][0]), rPos(sk.fingerBone[s][2][0])));
            Vec3 palm = Nrm(Cross(along, across));
            if (Dot(palm, rPos(sk.fingerBone[s][3][0])) < 0.0f) palm = Scl(palm, -1.0f);
            if (g_cfg.fingerPalmSign < 0) palm = Scl(palm, -1.0f);
            sk.fingerPalm[s] = palm;
            sk.fingerStraight[s] = Nrm(Sub(along, Scl(palm, Dot(along, palm))));
            sk.fingersOk[s] = true;
        }
    }

    sk.valid = true;
    Log("body: resolved RemoteSkel %s (bones=%d, bindEyeH=%.1f, legs=%d/%d)",
        meshNm, n, sk.bindEyeH, sk.leg[0].bindOk ? 1 : 0, sk.leg[1].bindOk ? 1 : 0);
    return &sk;
}

static bool IsUnderR(const int* parent, int i, int root)
{
    for (; i >= 0; i = parent[i]) if (i == root) return true;
    return false;
}

static void MoveSubtreeR(float* a, int n, const int* parent, int root, const Mat3& rot, Vec3 pos)
{
    float* r = a + root * 8;
    Vec3 p0 = V3(r + 4);
    Mat3 d = Mul(rot, Tr(BoneRot(r)));
    for (int i = root; i < n; ++i) {
        if (!IsUnderR(parent, i, root)) continue;
        float* b = a + i * 8;
        Vec3 p = Add(pos, Mul(d, Sub(V3(b + 4), p0)));
        SetBoneRot(b, Mul(d, BoneRot(b)));
        b[4] = p.x; b[5] = p.y; b[6] = p.z;
    }
}

static void SolveRemoteVRLeg(float* a, int n, const int* parent, const Leg& L, Vec3 A2want, Vec3 kneePole, Vec3 footFwd, Vec3 footUp)
{
    Vec3 T = V3(a + L.thigh * 8 + 4), K = V3(a + L.knee * 8 + 4), A = V3(a + L.ankle * 8 + 4);
    float l1 = Len(Sub(K, T)), l2 = Len(Sub(A, K));
    if (l1 < 1e-3f || l2 < 1e-3f) return;
    Mat3 oldFootRot = BoneRot(a + L.ankle * 8);
    Vec3 toA = Sub(A2want, T);
    float rawDist = Len(toA);
    Vec3 dir = rawDist > 1e-3f ? Scl(toA, 1.0f / rawDist) : Scl(footUp, -1.0f);
    float maxL = (l1 + l2) * 0.992f, minL = fabsf(l1 - l2) + 2.0f;
    float dist = fminf(fmaxf(rawDist, minL), maxL);
    Vec3 perp = Sub(kneePole, Scl(dir, Dot(kneePole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(footFwd, Scl(dir, Dot(footFwd, dir)));
    if (Len(perp) < 1e-3f) return;
    perp = Nrm(perp);
    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    float sinA = sqrtf(fmaxf(1.0f - cosA * cosA, 0.0f));
    Vec3 K2 = Add(T, Scl(Add(Scl(dir, cosA), Scl(perp, sinA)), l1));
    Vec3 A2 = Add(T, Scl(dir, dist));

    Vec3 planeN = Nrm(Cross(dir, perp));
    Vec3 tDir = Nrm(Sub(K2, T)), sDir = Nrm(Sub(A2, K2));
    Vec3 tFwd = Nrm(Cross(planeN, tDir)), sFwd = Nrm(Cross(planeN, sDir));
    MoveSubtreeR(a, n, parent, L.thigh, Mul(Frame(tDir, tFwd), L.tRefFrameT), T);
    MoveSubtreeR(a, n, parent, L.knee, Mul(Frame(sDir, sFwd), L.sRefFrameT), K2);
    Mat3 footRot = oldFootRot;
    Vec3 ff = Sub(footFwd, Scl(footUp, Dot(footFwd, footUp)));
    if (Len(ff) > 1e-3f) footRot = Mul(Frame(Nrm(ff), Nrm(footUp)), L.footRefLocal);
    MoveSubtreeR(a, n, parent, L.ankle, footRot, A2);
}

static void SolveRemoteVRArm(float* a, int n, const RemoteSkel& rsk, int s, const Mat3& handRot, Vec3 rawT,
                             Vec3 bodyFwd, Vec3 up, Vec3 out, Vec3 ctrlFwd, Vec3 ctrlUp, float hScale)
{
    const Arm& A = rsk.arm[s];
    if (A.clav >= 0 && A.clav < n) {
        auto smooth01 = [](float t) { t = fminf(fmaxf(t, 0.0f), 1.0f); return t * t * (3.0f - 2.0f * t); };
        Vec3 S0 = V3(a + A.shoulder * 8 + 4), E00 = V3(a + A.elbow * 8 + 4), W00 = V3(a + A.hand * 8 + 4);
        float l1c = (A.bindOk ? A.l1Ref * hScale : Len(Sub(E00, S0)));
        float l2c = (A.bindOk ? A.l2Ref * hScale : Len(Sub(W00, E00)));
        Vec3 C = V3(a + A.clav * 8 + 4);
        Vec3 c = Sub(S0, C);
        float lift = smooth01(Dot(Sub(rawT, S0), up) / fmaxf(l1c + l2c, 1.0f));
        Vec3 axis = Cross(c, up);
        if (lift > 0.0f && Len(axis) > 1e-3f) {
            Mat3 r = AxisAngle(Nrm(axis), lift * 16.0f * 0.0174533f);
            MoveSubtreeR(a, n, rsk.parent, A.clav, Mul(r, BoneRot(a + A.clav * 8)), C);
            S0 = V3(a + A.shoulder * 8 + 4);
        }
        c = Sub(S0, C);
        Vec3 toW = Sub(rawT, C);
        float reach = Len(Sub(rawT, S0)) / fmaxf(l1c + l2c, 1.0f);
        float reachW = smooth01((reach - 0.45f) / 0.60f);
        float behindClamp = 1.0f - 0.55f * fminf(fmaxf(-Dot(Nrm(toW), bodyFwd), 0.0f), 1.0f);
        Vec3 axis2 = Cross(c, toW);
        if (reachW > 0.001f && Len(axis2) > 1e-3f && Len(toW) > 1e-3f) {
            float want = acosf(fminf(fmaxf(Dot(Nrm(c), Nrm(toW)), -1.0f), 1.0f));
            float ang = fminf(want * 0.60f, reachW * 20.0f * 0.0174533f * behindClamp);
            Mat3 r = AxisAngle(Nrm(axis2), ang);
            MoveSubtreeR(a, n, rsk.parent, A.clav, Mul(r, BoneRot(a + A.clav * 8)), C);
        }
    }
    Vec3 S = V3(a + A.shoulder * 8 + 4), E0 = V3(a + A.elbow * 8 + 4), W0 = V3(a + A.hand * 8 + 4);
    float l1 = (A.bindOk ? A.l1Ref * hScale : Len(Sub(E0, S)));
    float l2 = (A.bindOk ? A.l2Ref * hScale : Len(Sub(W0, E0)));
    if (l1 < 1e-3f || l2 < 1e-3f) return;

    // Strictly native proportions: clamp target inside native shoulder-anchored reach (zero stretch, zero detachment!)
    Vec3 toT = Sub(rawT, S);
    float rawDist = Len(toT);
    Vec3 dir = rawDist > 1e-3f ? Scl(toT, 1.0f / rawDist) : bodyFwd;
    float maxReach = (l1 + l2) * 0.992f;
    float minReach = fabsf(l1 - l2) + 0.5f;
    float dist = fminf(fmaxf(rawDist, minReach), maxReach);
    Vec3 T = (rawDist > maxReach) ? Add(S, Scl(dir, maxReach)) : (rawDist < minReach) ? Add(S, Scl(dir, minReach)) : rawT;

    Vec3 wristBack = Scl(ctrlFwd, -1.0f);
    float outDot = Dot(wristBack, out);
    if (outDot < -0.15f) wristBack = Add(wristBack, Scl(out, -0.15f - outDot));
    float behindFrac = fminf(fmaxf(-Dot(dir, bodyFwd), 0.0f), 1.0f);
    float rollOutBias = Dot(ctrlUp, out) * 0.18f;
    Vec3 torsoPole = Add(Add(Scl(up, -0.68f), Scl(out, 0.50f + 0.42f * behindFrac + rollOutBias)), Scl(bodyFwd, -0.20f));
    Vec3 handPole = Add(Scl(wristBack, 1.15f * (1.0f - 0.65f * behindFrac)), Scl(ctrlUp, -0.55f));
    Vec3 pole = Add(torsoPole, handPole);
    if (Len(pole) < 1e-3f) pole = Add(Scl(up, -0.85f), Scl(out, 0.50f));
    Vec3 perp = Sub(pole, Scl(dir, Dot(pole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(torsoPole, Scl(dir, Dot(torsoPole, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(out, Scl(dir, Dot(out, dir)));
    if (Len(perp) < 1e-3f) perp = Sub(up, Scl(dir, Dot(up, dir)));
    perp = Nrm(perp);

    float cosA = fminf(fmaxf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f), 1.0f);
    float sinA = sqrtf(fmaxf(0.0f, 1.0f - cosA * cosA));
    Vec3 E = Add(S, Scl(Add(Scl(dir, cosA), Scl(perp, sinA)), l1));

    Vec3 uDir = Nrm(Sub(E, S)), fDir = Nrm(Sub(T, E));
    Vec3 planeN = Nrm(Cross(dir, perp));
    Vec3 uUp = Nrm(Cross(uDir, planeN)), fUp = Nrm(Cross(fDir, planeN));
    Mat3 upperRot = Mul(Frame(uDir, uUp), A.uRefFrameT);
    MoveSubtreeR(a, n, rsk.parent, A.shoulder, upperRot, S);

    Mat3 foreBase = Mul(Frame(fDir, fUp), A.fRefFrameT);
    Mat3 expectedHand = Mul(foreBase, A.hFromE);
    Vec3 rLocal = Mul(Tr(expectedHand), fUp);
    Vec3 rWant = Mul(handRot, rLocal);
    Vec3 rProj = Sub(rWant, Scl(fDir, Dot(rWant, fDir)));
    Mat3 foreRot = foreBase;
    if (Len(rProj) > 0.1f) {
        rProj = Nrm(rProj);
        float twist = atan2f(Dot(fDir, Cross(fUp, rProj)), Dot(fUp, rProj));
        foreRot = Mul(AxisAngle(fDir, fminf(fmaxf(twist * 0.82f, -1.83f), 1.83f)), foreBase);
    }
    MoveSubtreeR(a, n, rsk.parent, A.elbow, foreRot, E);
    MoveSubtreeR(a, n, rsk.parent, A.hand, handRot, T);
}

static void PoseFingersRemote(float* a, int n, const RemoteSkel& rsk, int s, const uint8_t curlBytes[4])
{
    if (!rsk.fingersOk[s]) return;
    int hand = rsk.arm[s].hand;
    const auto& fb = rsk.fingerBone[s];
    const Vec3 palm = rsk.fingerPalm[s];
    const Vec3 straight = rsk.fingerStraight[s];
    const float kBase = 75.0f * 0.0174533f, kTip = 85.0f * 0.0174533f, kThumbBase = 35.0f * 0.0174533f, kThumbTip = 50.0f * 0.0174533f;
    const float* hb = a + hand * 8;
    Mat3 H = BoneRot(hb);
    Vec3 HP = V3(hb + 4);
    float hs = hb[7];
    auto rPos = [&](int i) { return Vec3{ rsk.ref[i][4], rsk.ref[i][5], rsk.ref[i][6] }; };
    auto rRot = [&](int i) { return QuatToMat(rsk.ref[i][0], rsk.ref[i][1], rsk.ref[i][2], rsk.ref[i][3]); };
    for (int f = 0; f < 4; ++f) {
        int b1 = fb[f][0], b2 = fb[f][1];
        bool tip = b2 >= 0 && rsk.parent[b2] == b1;
        float c = fminf(fmaxf((float)curlBytes[f] / 255.0f, 0.0f), 1.0f);
        Mat3 r1 = rRot(b1);
        Vec3 boneDir = tip ? Nrm(Mul(r1, rPos(b2))) : straight;
        Vec3 dir = (f == 3) ? boneDir : straight;
        Vec3 axis = Nrm(Cross(dir, palm));
        Mat3 l1 = r1;
        if (f != 3) l1 = Mul(RotFromTo(boneDir, straight), l1);
        l1 = Mul(AxisAngle(axis, c * (f == 3 ? kThumbBase : kBase)), l1);
        Mat3 w1 = Mul(H, l1);
        Vec3 p1 = Add(HP, Scl(Mul(H, rPos(b1)), hs));
        MoveSubtreeR(a, n, rsk.parent, b1, w1, p1);
        if (!tip) continue;
        Mat3 l2 = (f == 3) ? rRot(b2) : Mat3{ { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
        l2 = Mul(AxisAngle(Nrm(Mul(Tr(l1), axis)), c * (f == 3 ? kThumbTip : kTip)), l2);
        MoveSubtreeR(a, n, rsk.parent, b2, Mul(w1, l2), Add(p1, Scl(Mul(w1, rPos(b2)), a[b1 * 8 + 7])));
    }
}

static void ApplyRemoteVRIK(uintptr_t comp, float* a, int n, const RemoteSkel& rsk, const VrNetPosePkt& pose, bool logDiag = false)
{
    if (!rsk.valid || n != rsk.n || (pose.flags & kVrPoseInVehicle)) return;
    static int l2wOff = -2;
    if (l2wOff == -2) l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (l2wOff <= 0) return;

    float l2w[16] = {};
    if (!ReadMem(comp + l2wOff, l2w, sizeof l2w)) {
        for (int i = 0; i < 16; ++i) { uint32_t u = ReadU32(comp + l2wOff + i * 4); memcpy(&l2w[i], &u, 4); }
    }
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    float cScale = Len(rx);
    if (cScale < 1e-4f) return;
    CompFrame cf;
    cf.rot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
    cf.scale = cScale;
    cf.pos = V3(l2w + 12);

    const float standM = fminf(fmaxf(pose.standEyeM, 1.35f), 2.00f);
    const float hScale = fminf(fmaxf(standM / 1.65f, 0.85f), 1.15f);

    // 1) Optional calibrated standing height scaling ONLY (uniform from ground plane; zero limb thickness/ratio edits!)
    Vec3 upC = Nrm(DirToComp(cf, { 0, 0, 1 }));
    if (fabsf(hScale - 1.0f) > 0.015f) {
        Vec3 piv = (rsk.hips >= 0) ? V3(a + rsk.hips * 8 + 4) : V3(a + 4);
        if (rsk.leg[0].bindOk && rsk.leg[1].bindOk) {
            float z0 = a[rsk.leg[0].ankle * 8 + 6] - rsk.leg[0].footSoleH;
            float z1 = a[rsk.leg[1].ankle * 8 + 6] - rsk.leg[1].footSoleH;
            piv.z = fminf(z0, z1);
        }
        for (int i = 0; i < n; ++i) {
            float* b = a + i * 8;
            b[4] = piv.x + (b[4] - piv.x) * hScale;
            b[5] = piv.y + (b[5] - piv.y) * hScale;
            b[6] = piv.z + (b[6] - piv.z) * hScale;
            b[7] *= hScale;
        }
    }

    // 2) Pelvis/Chest orientation + Climbing leg-tuck OR Physical crouch leg IK
    const float pelvisYaw = (pose.version >= 2) ? pose.pelvisYawRad : pose.bodyYawRad;
    const float chestYaw  = (pose.version >= 2) ? pose.chestYawRad  : pose.bodyYawRad;
    const float meshYaw = atan2f(cf.rot.m[1][0], cf.rot.m[0][0]);
    const float turn = WrapRad(pelvisYaw - meshYaw);
    if (fabsf(turn) > 1e-4f) {
        Mat3 rTurn = AxisAngle(upC, turn);
        for (int i = 0; i < n; ++i) {
            float* b = a + i * 8;
            Vec3 p = Mul(rTurn, V3(b + 4));
            SetBoneRot(b, Mul(rTurn, BoneRot(b)));
            b[4] = p.x; b[5] = p.y; b[6] = p.z;
        }
    }
    const float maxTwist = 60.0f * 0.0174533f;
    const float twist = fminf(fmaxf(WrapRad(chestYaw - pelvisYaw), -maxTwist), maxTwist);
    if (rsk.chest >= 0 && rsk.chest < n && fabsf(twist) > 1e-4f) {
        Mat3 rTwist = AxisAngle(upC, twist);
        Vec3 pivot = V3(a + rsk.chest * 8 + 4);
        bool upper[kMaxBones] = {};
        for (int i = rsk.chest; i < n; ++i) {
            int p = rsk.parent[i];
            upper[i] = (i == rsk.chest) || (p >= 0 && upper[p] && i != rsk.leg[0].thigh && i != rsk.leg[1].thigh);
            if (!upper[i]) continue;
            float* b = a + i * 8;
            Vec3 pos = Add(pivot, Mul(rTwist, Sub(V3(b + 4), pivot)));
            SetBoneRot(b, Mul(rTwist, BoneRot(b)));
            b[4] = pos.x; b[5] = pos.y; b[6] = pos.z;
        }
    }

    Vec3 bodyFwdW = { cosf(chestYaw), sinf(chestYaw), 0.0f };
    Vec3 bodyRightW = { -sinf(chestYaw), cosf(chestYaw), 0.0f };
    Vec3 bodyFwdC = Nrm(DirToComp(cf, bodyFwdW));
    Vec3 bodyRightC = Nrm(DirToComp(cf, bodyRightW));
    Vec3 legFwdW = { cosf(pelvisYaw), sinf(pelvisYaw), 0.0f };
    Vec3 legRightW = { -sinf(pelvisYaw), cosf(pelvisYaw), 0.0f };
    Vec3 legFwdC = Nrm(DirToComp(cf, legFwdW));
    Vec3 legRightC = Nrm(DirToComp(cf, legRightW));

    const float crouchF = fminf(fmaxf(pose.crouchFrac, 0.0f), 0.55f);
    const bool remoteClimbing = (pose.flags & kVrPoseClimbing) != 0;
    if (remoteClimbing && rsk.leg[0].bindOk && rsk.leg[1].bindOk) {
        Vec3 hipsMid = Scl(Add(V3(a + rsk.leg[0].thigh * 8 + 4), V3(a + rsk.leg[1].thigh * 8 + 4)), 0.5f);
        float legLen = (rsk.leg[0].l1Ref + rsk.leg[0].l2Ref) * hScale;
        if (legLen < 20.0f) legLen = 85.0f;
        for (int s = 0; s < 2; ++s) {
            float sideSign = s ? 1.0f : -1.0f;
            Vec3 ankWant = Add(hipsMid, Add(Scl(legRightC, sideSign * legLen * 0.18f),
                                            Add(Scl(legFwdC, -legLen * 0.12f), Scl(upC, -legLen * 0.64f))));
            Vec3 kneePoleC = Nrm(Add(legFwdC, Scl(legRightC, sideSign * 0.08f)));
            SolveRemoteVRLeg(a, n, rsk.parent, rsk.leg[s], ankWant, kneePoleC, legFwdC, upC);
        }
    } else if (crouchF > 0.015f && rsk.leg[0].bindOk && rsk.leg[1].bindOk) {
        Vec3 animAnkle[2] = { V3(a + rsk.leg[0].ankle * 8 + 4), V3(a + rsk.leg[1].ankle * 8 + 4) };
        float legLen = (rsk.leg[0].l1Ref + rsk.leg[0].l2Ref) * hScale;
        float crouchC = fminf(crouchF * legLen * 0.72f, legLen * 0.56f);
        float backC = crouchC * 0.18f;
        for (int i = 0; i < n; ++i) {
            float* b = a + i * 8;
            b[4] -= upC.x * crouchC + legFwdC.x * backC;
            b[5] -= upC.y * crouchC + legFwdC.y * backC;
            b[6] -= upC.z * crouchC + legFwdC.z * backC;
        }
        for (int s = 0; s < 2; ++s) {
            float sideSign = s ? 1.0f : -1.0f;
            Vec3 kneePoleC = Nrm(Add(legFwdC, Scl(legRightC, sideSign * 0.08f)));
            SolveRemoteVRLeg(a, n, rsk.parent, rsk.leg[s], animAnkle[s], kneePoleC, legFwdC, upC);
        }
    }

    // 3) Subtle upper-spine gaze follow + full 3D Head orientation
    if ((pose.flags & kVrPoseHeadOk) && rsk.head >= 0 && rsk.headRotOk) {
        Mat3 hComp = Mul(Tr(cf.rot), QuatToMat(pose.headQ[0], pose.headQ[1], pose.headQ[2], pose.headQ[3]));
        Vec3 hFwdC = Nrm(hComp.col(0));
        int spBone = rsk.spine[2] >= 0 ? rsk.spine[2] : rsk.spine[1];
        if (spBone >= 0 && spBone < n) {
            float yawDiff = atan2f(Dot(hFwdC, bodyRightC), Dot(hFwdC, bodyFwdC));
            yawDiff = fminf(fmaxf(yawDiff, -0.55f), 0.55f) * 0.15f;
            float pitchDiff = asinf(fminf(fmaxf(Dot(hFwdC, upC), -0.75f), 0.75f)) * 0.20f;
            Mat3 spTurn = Mul(AxisAngle(upC, yawDiff), AxisAngle(bodyRightC, -pitchDiff));
            MoveSubtreeR(a, n, rsk.parent, spBone, Mul(spTurn, BoneRot(a + spBone * 8)), V3(a + spBone * 8 + 4));
        }
        Mat3 headLocal = FromCols(rsk.headFwd, rsk.headRight, rsk.headUp);
        Mat3 headWant = Mul(hComp, Tr(headLocal));
        MoveSubtreeR(a, n, rsk.parent, rsk.head, headWant, V3(a + rsk.head * 8 + 4));
    }

    // 4) Native-proportion 2-bone Left & Right Arm IK + Fingers
    Vec3 eyePosC = (rsk.head >= 0) ? V3(a + rsk.head * 8 + 4) : V3(a + 4);
    eyePosC = Add(eyePosC, Add(Scl(bodyFwdC, 4.0f * hScale), Scl(upC, 4.0f * hScale)));
    const float metersToComp = (rsk.bindEyeH * hScale) / standM;
    Vec3 armRight = Nrm(Sub(V3(a + rsk.arm[1].shoulder * 8 + 4), V3(a + rsk.arm[0].shoulder * 8 + 4)));
    Vec3 torsoFwd = Nrm(Cross(armRight, upC));

    Vec3 dbgPos[2] = {};
    for (int s = 0; s < 2; ++s) {
        const uint8_t okBit = (s == 0) ? kVrPoseLeftOk : kVrPoseRightOk;
        if (!(pose.flags & okBit)) continue;
        const Arm& A = rsk.arm[s];
        Vec3 offW = V3(pose.handFromHeadM[s]);
        Vec3 handGripC = Add(eyePosC, Scl(DirToComp(cf, offW), metersToComp));
        Mat3 ctrlC = Mul(Tr(cf.rot), QuatToMat(pose.handQ[s][0], pose.handQ[s][1], pose.handQ[s][2], pose.handQ[s][3]));

        float* hb = a + A.hand * 8;
        Mat3 handNow = BoneRot(hb);
        Mat3 handWant;
        Vec3 handPos;
        if (A.finger >= 0 && A.thumb >= 0) {
            Vec3 fl = Mul(Tr(handNow), Sub(V3(a + A.finger * 8 + 4), V3(hb + 4)));
            Vec3 tl = Mul(Tr(handNow), Sub(V3(a + A.thumb * 8 + 4), V3(hb + 4)));
            Mat3 local = Frame(fl, tl);
            Vec3 inward = Scl(ctrlC.col(1), s ? -0.3f : 0.3f);
            handWant = Mul(Frame(ctrlC.col(0), Add(ctrlC.col(2), inward)), Tr(local));
            handPos = Sub(handGripC, Scl(Mul(handWant, fl), 0.5f));   // exact native palm offset (never local handScale!)
        } else {
            Vec3 fl = A.handBindOk ? A.flBind : Vec3{ 1, 0, 0 };
            Mat3 local = A.handBindOk ? A.handLocalBind : Frame(fl, fabsf(fl.z) < 0.85f ? Vec3{ 0, 0, 1 } : Vec3{ 0, 1, 0 });
            Vec3 inward = Scl(ctrlC.col(1), s ? -0.3f : 0.3f);
            handWant = Mul(Frame(ctrlC.col(0), Add(ctrlC.col(2), inward)), Tr(local));
            handPos = Sub(handGripC, Scl(Mul(handWant, fl), (A.handBindOk ? A.palmOffBind : 12.0f) * 0.5f));
        }
        SolveRemoteVRArm(a, n, rsk, s, handWant, handPos, torsoFwd, upC,
                         Scl(armRight, s ? 1.0f : -1.0f), ctrlC.col(0), ctrlC.col(2), hScale);
        dbgPos[s] = V3(a + A.hand * 8 + 4);

        const int wepSide = (pose.flags & kVrPoseWeaponLeft) ? 0 : 1;
        const bool holdingWeaponHere = (pose.flags & kVrPoseHasWeapon) && (s == wepSide);
        if (!holdingWeaponHere) PoseFingersRemote(a, n, rsk, s, pose.fingerCurl[s]);
    }

    if (logDiag) {
        static DWORD lastDiag = 0;
        DWORD nowD = GetTickCount();
        if (nowD - lastDiag > 1000) {
            lastDiag = nowD;
            float mnS = 100.0f, mxS = 0.0f;
            for (int i = 0; i < n; ++i) {
                float sc = a[i * 8 + 7];
                if (sc < mnS) mnS = sc;
                if (sc > mxS) mxS = sc;
            }
            Log("body: remoteIK applied (bones=%d, standEyeM=%.2f, hScale=%.3f, crouch=%.2f, scaleRange=[%.3f..%.3f], L=(%.1f,%.1f,%.1f), R=(%.1f,%.1f,%.1f))",
                n, standM, hScale, crouchF, mnS, mxS,
                dbgPos[0].x, dbgPos[0].y, dbgPos[0].z, dbgPos[1].x, dbgPos[1].y, dbgPos[1].z);
        }
    }
}

static void PublishLocalVRPoseIfMP(uintptr_t pawn, bool inVehicle)
{
    if (!pawn || (!EngineIsMultiplayer(pawn) && NetRemoteIkSimMode() == 0)) return;
    static DWORD lastPub = 0;
    DWORD now = GetTickCount();
    if (now - lastPub < (inVehicle ? 30u : 12u)) return;
    lastPub = now;

    float loc[3] = {}; int pyaw = 0;
    if (!ReadPawnPlace(pawn, loc, &pyaw)) return;

    VrNetPosePkt pkt = {};
    pkt.magic = kVrPoseMagic;
    pkt.version = 2;
    pkt.nameHash = EnginePawnPlayerNameHash(pawn);
    memcpy(pkt.pawnLoc, loc, sizeof(pkt.pawnLoc));
    float standM = 1.65f, biasM = 0.0f;
    VRFloorCalibration(standM, biasM);
    pkt.standEyeM = fminf(fmaxf(standM, 1.35f), 2.00f);
    const float ws = fmaxf(CameraWorldScale(), 1.0f);
    pkt.crouchFrac = fminf(fmaxf((CameraHeadDrop() / ws) / pkt.standEyeM, 0.0f), 0.58f);
    pkt.bodyYawRad = g_vrBodyYaw * (6.2831853f / 65536.0f);
    pkt.pelvisYawRad = g_localPelvisWorldYaw;
    pkt.chestYawRad = g_localChestWorldYaw;
    pkt.headQ[3] = pkt.handQ[0][3] = pkt.handQ[1][3] = 1.0f;
    if (g_isBruticus) pkt.flags |= kVrPoseBruticus;
    if (CameraIsClimbing()) pkt.flags |= kVrPoseClimbing;
    if (!inVehicle && CameraTightWallActive()) pkt.extFlags |= kVrPoseTightCol;
    if (inVehicle) {
        pkt.flags |= kVrPoseInVehicle;
        NetPublishLocalVRPose(pkt);
        return;
    }

    float hr[3] = {}, hax[3][3] = {};
    bool haveHead = CameraHeadPose(hr, hax);
    if (haveHead) {
        pkt.flags |= kVrPoseHeadOk;
        Mat3 hm = FromCols(V3(hax[0]), V3(hax[1]), V3(hax[2]));
        SetBoneRot(pkt.headQ, hm);
    }
    const bool swapped = VRHandsSwapped();
    for (int s = 0; s < 2; ++s) {
        int ctl = swapped ? (1 - s) : s;
        float rel[3] = {}, ax[3][3] = {};
        if (CameraRawHandPose(ctl, rel, ax)) {
            pkt.flags |= (s == 0 ? kVrPoseLeftOk : kVrPoseRightOk);
            for (int k = 0; k < 3; ++k) pkt.handFromHeadM[s][k] = (rel[k] - hr[k]) / ws;
            Mat3 cm = FromCols(V3(ax[0]), V3(ax[1]), V3(ax[2]));
            SetBoneRot(pkt.handQ[s], cm);
            float curls[4] = {};
            VRFingerCurls(ctl, curls);
            for (int f = 0; f < 4; ++f) {
                float c = fminf(fmaxf(curls[f], 0.0f), 1.0f);
                pkt.fingerCurl[s][f] = (uint8_t)(c * 255.0f + 0.5f);
            }
        }
    }
    if (g_poseWeapon != 0 && !VRRightEmpty()) {
        pkt.flags |= kVrPoseHasWeapon;
        if (g_gunInLeftHand) pkt.flags |= kVrPoseWeaponLeft;
    }
    NetPublishLocalVRPose(pkt);
}

static uintptr_t ResolveRemoteRobotPawn(uintptr_t comp)
{
    struct RemCompCache { uintptr_t pawn = 0; DWORD tick = 0; };
    static std::unordered_map<uintptr_t, RemCompCache> s_compMap;
    DWORD now = GetTickCount();
    const bool havePoses = (NetHasRemotePoses() || NetRemoteIkSimMode() != 0);
    auto it = s_compMap.find(comp);
    if (it != s_compMap.end()) {
        const DWORD ttl = (it->second.pawn == 0 && havePoses) ? 100u : 500u;
        if ((now - it->second.tick) < ttl) {
            uintptr_t p = it->second.pawn;
            return (p && IsLiveObject(p)) ? p : 0;
        }
    }
    if (s_compMap.size() >= 512) s_compMap.clear();
    static int oOwner = -2, oRf = -2, oFormMesh = -2, oWi = -2, oPawnList = -2, oNextPawn = -2;
    static uintptr_t clsPawn = 0;
    if (oOwner == -2) {
        oOwner = PropOffset("Engine.Actor.Owner");
        oRf = PropOffset("TransGame.TnPawn._RobotForm");
        oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
        oWi = PropOffset("Engine.Actor.WorldInfo");
        oPawnList = PropOffset("Engine.WorldInfo.PawnList");
        oNextPawn = PropOffset("Engine.Pawn.NextPawn");
        clsPawn = FindObject("Engine.Pawn");
    }
    uintptr_t localPawn = CameraFirstPersonPawn();
    if (!localPawn) localPawn = CameraPlayerPawn();
    uintptr_t pawn = 0;
    uintptr_t form = ObjOuter(comp);
    if (form && IsObject(form)) {
        if (oOwner >= 0) {
            uintptr_t own = ReadU32(form + oOwner);
            if (own && EnginePawnIsRemoteHuman(own, localPawn)) pawn = own;
        }
        if (!pawn && clsPawn && IsA(form, clsPawn) && EnginePawnIsRemoteHuman(form, localPawn)) {
            pawn = form;
        }
        if (!pawn && clsPawn) {
            uintptr_t formOuter = ObjOuter(form);
            if (formOuter && IsObject(formOuter) && IsA(formOuter, clsPawn) &&
                EnginePawnIsRemoteHuman(formOuter, localPawn)) {
                pawn = formOuter;
            }
        }
    }
    const uintptr_t clientBoss = BossModeClientBossPawn();
    if (!pawn && clientBoss && clientBoss != localPawn && IsLiveObject(clientBoss)) {
        uintptr_t pm = (g_off.mesh >= 0) ? ReadU32(clientBoss + g_off.mesh) : 0;
        uintptr_t rf = (oRf >= 0) ? ReadU32(clientBoss + oRf) : 0;
        uintptr_t fm = (rf && IsLiveObject(rf) && oFormMesh >= 0) ? ReadU32(rf + oFormMesh) : 0;
        if (pm == comp || fm == comp) pawn = clientBoss;
    }
    if (!pawn && oWi >= 0 && oPawnList >= 0 && oNextPawn >= 0) {
        uintptr_t ctxAct = localPawn ? localPawn : CameraPlayerController();
        uintptr_t wi = (ctxAct && IsLiveObject(ctxAct)) ? ReadU32(ctxAct + oWi) : 0;
        uintptr_t p = (wi && IsLiveObject(wi)) ? ReadU32(wi + oPawnList) : 0;
        for (int guard = 0; p && IsLiveObject(p) && guard < 128; ++guard) {
            if (p != localPawn) {
                uintptr_t pm = (g_off.mesh >= 0) ? ReadU32(p + g_off.mesh) : 0;
                uintptr_t rf = (oRf >= 0) ? ReadU32(p + oRf) : 0;
                uintptr_t fm = (rf && IsLiveObject(rf) && oFormMesh >= 0) ? ReadU32(rf + oFormMesh) : 0;
                if (pm == comp || fm == comp) {
                    if (EnginePawnIsRemoteHuman(p, localPawn) || p == clientBoss) {
                        pawn = p;
                        break;
                    }
                }
            }
            p = ReadU32(p + oNextPawn);
        }
    }
    s_compMap[comp] = { pawn, now };
    return pawn;
}

static void SlerpQuat(const float a[4], const float b[4], float t, float out[4])
{
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    float sg = (dot < 0.0f) ? -1.0f : 1.0f;
    float q2 = 0.0f;
    for (int i = 0; i < 4; ++i) { out[i] = a[i] + (b[i] * sg - a[i]) * t; q2 += out[i] * out[i]; }
    float inv = q2 > 1e-12f ? 1.0f / sqrtf(q2) : 1.0f;
    for (int i = 0; i < 4; ++i) out[i] *= inv;
}

static double SmoothNowSec();

static void ComputeSmoothedVrPose(const NetRemotePose& rp, VrNetPosePkt& out)
{
    struct VrInterpState {
        DWORD lastSeenCurr = 0;
        double lastSeenCurrSec = 0.0;
        float emaSpanMs = 16.0f;
    };
    static std::unordered_map<uint64_t, VrInterpState> s_vrInterp;
    if (s_vrInterp.size() >= 64) s_vrInterp.clear();
    out = rp.curr;
    auto& st = s_vrInterp[rp.curr.senderId];
    float t = 1.0f;
    if (rp.currSec > 0.0) {
        if (rp.currSec != st.lastSeenCurrSec) {
            if (st.lastSeenCurrSec > 0.0 && rp.currSec > rp.prevSec) {
                const double rawSpanMs = (rp.currSec - rp.prevSec) * 1000.0;
                if (rawSpanMs >= 4.0 && rawSpanMs <= 250.0) {
                    const float clamped = fminf(fmaxf((float)rawSpanMs, 8.0f), 120.0f);
                    st.emaSpanMs = st.emaSpanMs * 0.8f + clamped * 0.2f;
                }
            }
            st.lastSeenCurrSec = rp.currSec;
        }
        const float span = fminf(fmaxf(st.emaSpanMs, 8.0f), 120.0f);
        t = fminf(fmaxf((float)((SmoothNowSec() - rp.currSec) * 1000.0) / span, 0.0f), 1.0f);
    } else {
        if (rp.currTick != st.lastSeenCurr) {
            if (st.lastSeenCurr != 0 && rp.currTick > rp.prevTick) {
                const DWORD rawSpan = rp.currTick - rp.prevTick;
                if (rawSpan >= 5 && rawSpan <= 250) {
                    const float clamped = fminf(fmaxf((float)rawSpan, 14.0f), 120.0f);
                    st.emaSpanMs = st.emaSpanMs * 0.8f + clamped * 0.2f;
                }
            }
            st.lastSeenCurr = rp.currTick;
        }
        const float span = fminf(fmaxf(st.emaSpanMs, 14.0f), 120.0f);
        t = fminf(fmaxf((float)(GetTickCount() - rp.currTick) / span, 0.0f), 1.0f);
    }
    for (int i = 0; i < 3; ++i) out.pawnLoc[i] = rp.prev.pawnLoc[i] + (rp.curr.pawnLoc[i] - rp.prev.pawnLoc[i]) * t;
    out.standEyeM = rp.prev.standEyeM + (rp.curr.standEyeM - rp.prev.standEyeM) * t;
    out.crouchFrac   = rp.prev.crouchFrac + (rp.curr.crouchFrac - rp.prev.crouchFrac) * t;
    out.bodyYawRad   = WrapRad(rp.prev.bodyYawRad   + WrapRad(rp.curr.bodyYawRad   - rp.prev.bodyYawRad)   * t);
    out.pelvisYawRad = WrapRad(rp.prev.pelvisYawRad + WrapRad(rp.curr.pelvisYawRad - rp.prev.pelvisYawRad) * t);
    out.chestYawRad  = WrapRad(rp.prev.chestYawRad  + WrapRad(rp.curr.chestYawRad  - rp.prev.chestYawRad)  * t);
    SlerpQuat(rp.prev.headQ, rp.curr.headQ, t, out.headQ);
    for (int s = 0; s < 2; ++s) {
        for (int i = 0; i < 3; ++i)
            out.handFromHeadM[s][i] = rp.prev.handFromHeadM[s][i] + (rp.curr.handFromHeadM[s][i] - rp.prev.handFromHeadM[s][i]) * t;
        SlerpQuat(rp.prev.handQ[s], rp.curr.handQ[s], t, out.handQ[s]);
        for (int f = 0; f < 4; ++f) {
            float fc = (float)rp.prev.fingerCurl[s][f] + ((float)rp.curr.fingerCurl[s][f] - (float)rp.prev.fingerCurl[s][f]) * t;
            out.fingerCurl[s][f] = (uint8_t)fminf(fmaxf(fc + 0.5f, 0.0f), 255.0f);
        }
    }
}

struct SmoothSample {
    double t = 0.0;
    Vec3   pos = {};
    float  yaw = 0.0f;
};

struct RemoteSmoothState {
    static constexpr int kCap = 16;
    SmoothSample ring[kCap] = {};
    int head = 0;
    int count = 0;
    Vec3 lastPos = {};
    float lastYaw = 0.0f;
    double lastChangeSec = 0.0;
    double lastEvalSec = 0.0;
    double lastRenderTime = 0.0;
    float emaSpan = 0.032f;
    float smoothDelay = 0.035f;
    long lastFrame = -1;
    Vec3 lastWorldDelta = {};
    float lastDeltaYaw = 0.0f;
    int role = 0;
    int remRole = 0;
    bool valid = false;

    void Clear(double nowSec, Vec3 p, float y) {
        head = 1;
        count = 1;
        ring[0] = { nowSec, p, y };
        lastPos = p;
        lastYaw = y;
        lastChangeSec = nowSec;
        lastEvalSec = nowSec;
        lastRenderTime = nowSec;
        lastWorldDelta = {};
        lastDeltaYaw = 0.0f;
        valid = true;
    }

    void Push(double t, Vec3 p, float y) {
        ring[head] = { t, p, y };
        head = (head + 1) % kCap;
        if (count < kCap) ++count;
    }

    const SmoothSample& At(int idxFromOldest) const {
        const int start = (head - count + kCap) % kCap;
        return ring[(start + idxFromOldest) % kCap];
    }
};

static double SmoothNowSec()
{
    static LARGE_INTEGER s_freq = {};
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    return (s_freq.QuadPart > 0) ? ((double)now.QuadPart / (double)s_freq.QuadPart) : 0.0;
}

static bool ReadRemoteSmoothInputs(uintptr_t comp, uintptr_t& outOwner, int& outRole, int& outRemRole,
                                   Vec3& outActualPos, float& outActualYaw, Vec3 outU[3], float& outScale)
{
    outOwner = 0;
    outRole = outRemRole = 0;
    outActualYaw = 0.0f;
    outScale = 1.0f;
    if (!comp || !g_off.ready || g_off.l2w <= 0) return false;
    static int oOwner = -2, oCurForm = -2, oFormMesh = -2;
    if (oOwner == -2) {
        oOwner = PropOffset("Engine.Actor.Owner");
        oCurForm = PropOffset("TransGame.TnPawn._CurrentForm");
        oFormMesh = PropOffset("TransGame.TnTransformerForm._MeshComponent");
    }
    uintptr_t localPawn = CameraFirstPersonPawn();
    if (!localPawn) localPawn = CameraPlayerPawn();

    uintptr_t owner = 0;
    uintptr_t outer = ObjOuter(comp);
    if (!outer || !IsLiveObject(outer)) return false;
    if (oOwner >= 0 && oCurForm >= 0 && oFormMesh >= 0) {
        uintptr_t own = ReadU32(outer + oOwner);
        if (own && IsLiveObject(own) && ReadU32(own + oCurForm) == outer && ReadU32(outer + oFormMesh) == comp) {
            owner = own;
        }
    }
    if (!owner && g_off.mesh >= 0 && ReadU32(outer + g_off.mesh) == comp) {
        owner = outer;
    }
    if (!owner || owner == localPawn) return false;
    if (EngineWorldNetMode(owner) < 2) return false;
    const int role = EngineActorRole(owner);
    const int remRole = EngineActorRemoteRole(owner);
    if (!(role == 1 || (role == 3 && remRole == 2))) return false;

    float* bases = (float*)ReadU32(comp + g_off.spaceBases);
    int count = (int)ReadU32(comp + g_off.spaceBases + 4);
    if (!bases || count <= 0 || count > kMaxBones) return false;

    float l2w[16] = {};
    if (!ReadMem(comp + g_off.l2w, l2w, sizeof l2w)) return false;
    Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
    float sc = Len(rx);
    if (sc < 1e-3f) return false;
    outU[0] = Nrm(rx);
    outU[1] = Nrm(ry);
    outU[2] = Nrm(rz);
    outOwner = owner;
    outRole = role;
    outRemRole = remRole;
    outScale = sc;
    outActualPos = V3(l2w + 12);
    outActualYaw = atan2f(outU[0].y, outU[0].x);
    return true;
}

static void ApplyRemoteSmoothToBases(uintptr_t comp, const Vec3 u[3], float sc, Vec3 worldDelta, float deltaYaw)
{
    float* bases = (float*)ReadU32(comp + g_off.spaceBases);
    int count = (int)ReadU32(comp + g_off.spaceBases + 4);
    if (!bases || count <= 0 || count > kMaxBones) return;
    const bool doYaw = (fabsf(deltaYaw) >= 0.0005f) && (u[2].z > 0.9f) && (Dot(Cross(u[0], u[1]), u[2]) > 0.5f);
    const float c = doYaw ? cosf(deltaYaw) : 1.0f;
    const float s = doYaw ? sinf(deltaYaw) : 0.0f;
    const Mat3 rz = { { { c, -s, 0.0f }, { s, c, 0.0f }, { 0.0f, 0.0f, 1.0f } } };
    const Vec3 localDelta = Scl(Vec3{ Dot(worldDelta, u[0]), Dot(worldDelta, u[1]), Dot(worldDelta, u[2]) }, 1.0f / sc);
    for (int i = 0; i < count; ++i) {
        float* b = bases + i * 8;
        Vec3 p = V3(b + 4);
        if (doYaw) {
            SetBoneRot(b, Mul(rz, BoneRot(b)));
            p = { p.x * c - p.y * s, p.x * s + p.y * c, p.z };
        }
        p = Add(p, localDelta);
        b[4] = p.x; b[5] = p.y; b[6] = p.z;
    }
}

static void OnRemotePawnSmooth(uintptr_t comp, bool resetOnly = false)
{
    if (!comp || !g_off.ready || ObjCount() == 0 || EngineInServerTravel()) return;

    uintptr_t owner = 0;
    int role = 0, remRole = 0;
    Vec3 actualPos = {}, u[3] = {};
    float actualYaw = 0.0f, sc = 1.0f;
    if (!ReadRemoteSmoothInputs(comp, owner, role, remRole, actualPos, actualYaw, u, sc)) return;

    static std::unordered_map<uintptr_t, RemoteSmoothState> s_smooth;
    if (resetOnly) {
        s_smooth.erase(owner);
        return;
    }

    const double nowSec = SmoothNowSec();
    if (nowSec <= 0.0) return;

    static double s_lastPruneSec = 0.0;
    if (nowSec - s_lastPruneSec >= 1.0) {
        s_lastPruneSec = nowSec;
        for (auto it = s_smooth.begin(); it != s_smooth.end(); ) {
            if (nowSec - it->second.lastEvalSec > 2.5) it = s_smooth.erase(it);
            else ++it;
        }
    }
    if (s_smooth.find(owner) == s_smooth.end() && s_smooth.size() >= 32) return;

    RemoteSmoothState& st = s_smooth[owner];
    st.role = role;
    st.remRole = remRole;

    const long gf = g_bodyGameFrame;
    st.lastFrame = gf;

    const float moveFromLast = st.valid ? Len(Sub(actualPos, st.lastPos)) : 0.0f;
    if (!st.valid || (nowSec - st.lastEvalSec > 0.35) || moveFromLast > 250.0f) {
        st.Clear(nowSec, actualPos, actualYaw);
        return;
    }

    const double rawDt = nowSec - st.lastEvalSec;
    const float dt = (float)(rawDt < 0.0 ? 0.0 : (rawDt > 0.25 ? 0.25 : rawDt));
    st.lastEvalSec = nowSec;

    const float yawFromLast = fabsf(WrapRad(actualYaw - st.lastYaw));
    if (moveFromLast > 0.15f || yawFromLast > 0.002f) {
        const float rawSpan = (float)(nowSec - st.lastChangeSec);
        if (rawSpan >= 0.006f && rawSpan <= 0.14f) {
            st.emaSpan = st.emaSpan * 0.80f + rawSpan * 0.20f;
        } else if (st.count > 0) {
            const SmoothSample& newest = st.At(st.count - 1);
            if (nowSec - newest.t > 0.05) {
                const double clampedSpan = (double)fminf(fmaxf(st.emaSpan, 0.016f), 0.090f);
                const double cand = nowSec - clampedSpan;
                const double anchorT = newest.t > cand ? newest.t : cand;
                st.Push(anchorT, st.lastPos, st.lastYaw);
            }
        }
        st.Push(nowSec, actualPos, actualYaw);
        st.lastPos = actualPos;
        st.lastYaw = actualYaw;
        st.lastChangeSec = nowSec;
    }

    const float wantDelay = (st.emaSpan < 0.018f) ? 0.0f : fminf(fmaxf(st.emaSpan * 1.05f, 0.016f), 0.065f);
    st.smoothDelay += (wantDelay - st.smoothDelay) * fminf(fmaxf(dt * 3.5f, 0.0f), 0.25f);

    const double targetRT = nowSec - (double)st.smoothDelay;
    const double rt = (st.lastRenderTime > 0.0 && (nowSec - st.lastRenderTime) <= 0.12)
        ? (st.lastRenderTime > targetRT ? st.lastRenderTime : targetRT) : targetRT;
    st.lastRenderTime = rt;

    Vec3 visPos = actualPos;
    float visYaw = actualYaw;
    if (st.count > 0) {
        const SmoothSample& oldest = st.At(0);
        const SmoothSample& newest = st.At(st.count - 1);
        if (rt <= oldest.t) {
            visPos = oldest.pos;
            visYaw = oldest.yaw;
        } else if (rt >= newest.t) {
            visPos = newest.pos;
            visYaw = newest.yaw;
        } else {
            for (int i = 0; i < st.count - 1; ++i) {
                const SmoothSample& sa = st.At(i);
                const SmoothSample& sb = st.At(i + 1);
                if (rt >= sa.t && rt <= sb.t) {
                    const double den = sb.t - sa.t;
                    const float f = (den > 1e-6) ? (float)((rt - sa.t) / den) : 1.0f;
                    visPos = Add(sa.pos, Scl(Sub(sb.pos, sa.pos), f));
                    visYaw = WrapRad(sa.yaw + WrapRad(sb.yaw - sa.yaw) * f);
                    break;
                }
            }
        }
    }

    Vec3 worldDelta = Sub(visPos, actualPos);
    const float wLen = Len(worldDelta);
    if (wLen > 180.0f) worldDelta = Scl(worldDelta, 180.0f / wLen);

    float deltaYaw = WrapRad(visYaw - actualYaw);
    deltaYaw = fminf(fmaxf(deltaYaw, -0.8f), 0.8f);

    st.lastWorldDelta = worldDelta;
    st.lastDeltaYaw = deltaYaw;

    if (Len(worldDelta) < 0.05f && fabsf(deltaYaw) < 0.0005f) return;

    ApplyRemoteSmoothToBases(comp, u, sc, worldDelta, deltaYaw);

    static bool s_smoothOnce = false;
    static DWORD s_smoothLogAt = 0;
    const DWORD nowMs = GetTickCount();
    if (!s_smoothOnce || (g_cfg.logFps && nowMs - s_smoothLogAt >= 3000)) {
        s_smoothOnce = true;
        s_smoothLogAt = nowMs;
        Log("body: remote pawn smooth active on %p (role=%d/%d span=%.1fms delay=%.1fms off=%.1fuu yaw=%.1fdeg)",
            (void*)owner, role, remRole, st.emaSpan * 1000.0f, st.smoothDelay * 1000.0f,
            Len(worldDelta), deltaYaw * 57.29578f);
    }
}

static VrNetPosePkt BuildSimRemotePose(uintptr_t pawn, int simMode)
{
    float loc[3] = {}; int pyaw = 0;
    ReadPawnPlace(pawn, loc, &pyaw);
    float bodyYaw = pyaw * (6.2831853f / 65536.0f);
    Vec3 fwd = { cosf(bodyYaw), sinf(bodyYaw), 0.0f };
    Vec3 right = { -sinf(bodyYaw), cosf(bodyYaw), 0.0f };
    Vec3 up = { 0.0f, 0.0f, 1.0f };

    VrNetPosePkt p = {};
    p.magic = kVrPoseMagic; p.version = 2;
    p.flags = kVrPoseHeadOk | kVrPoseLeftOk | kVrPoseRightOk;
    memcpy(p.pawnLoc, loc, sizeof(p.pawnLoc));
    p.bodyYawRad = bodyYaw;
    p.pelvisYawRad = bodyYaw;
    p.chestYawRad = bodyYaw;
    p.standEyeM = (simMode == 3) ? 1.85f : 1.65f;
    p.crouchFrac = (simMode == 2) ? 0.36f : 0.0f;

    Mat3 headM = FromCols(fwd, right, up);
    if (simMode == 1 || simMode == 3) {
        Vec3 hFwd = Nrm(Add(Add(Scl(fwd, 0.90f), Scl(right, 0.40f)), Scl(up, 0.17f)));
        headM = Frame(hFwd, Nrm(Add(up, Scl(fwd, -0.17f))));
    }
    SetBoneRot(p.headQ, headM);

    auto packLocalOff = [&](int s, float df, float dr, float du, Vec3 hf, Vec3 hu) {
        Vec3 offW = Add(Add(Scl(fwd, df), Scl(right, dr)), Scl(up, du));
        p.handFromHeadM[s][0] = offW.x; p.handFromHeadM[s][1] = offW.y; p.handFromHeadM[s][2] = offW.z;
        SetBoneRot(p.handQ[s], Frame(Nrm(hf), Nrm(hu)));
    };

    if (simMode == 1 || simMode == 3) {
        // Wave left arm overhead with open hand; aim right arm forward with closed fist
        Vec3 lf = Nrm(Add(Scl(fwd, 0.35f), Scl(up, 0.93f)));
        Vec3 lu = Nrm(Add(Scl(right, -0.85f), Scl(fwd, -0.52f)));
        packLocalOff(0, 0.35f, -0.35f, 0.25f, lf, lu);
        Vec3 rf = Nrm(Add(Scl(fwd, 0.96f), Scl(right, -0.10f)));
        packLocalOff(1, 0.48f, 0.18f, -0.12f, rf, up);
        for (int f = 0; f < 4; ++f) { p.fingerCurl[0][f] = 0; p.fingerCurl[1][f] = 220; }
    } else {
        // Ready combat guard crouch
        Vec3 lf = Nrm(Add(Scl(fwd, 0.85f), Scl(right, 0.35f)));
        Vec3 rf = Nrm(Add(Scl(fwd, 0.88f), Scl(right, -0.15f)));
        packLocalOff(0, 0.42f, -0.18f, -0.18f, lf, up);
        packLocalOff(1, 0.45f, 0.20f, -0.15f, rf, up);
        for (int f = 0; f < 4; ++f) { p.fingerCurl[0][f] = 180; p.fingerCurl[1][f] = 220; }
    }
    return p;
}

static SRWLOCK g_trexSeatLock = SRWLOCK_INIT;
static float g_trexSeat[3] = { 320.0f, 390.0f, 0.0f };   // fwd, up, right uu relative to pawn along pawn yaw
static DWORD g_trexSeatTick = 0;

static SRWLOCK g_trexExecJawLock = SRWLOCK_INIT;
static float g_trexExecJawEye[3] = {};
static float g_trexExecJawRot[9] = { 1,0,0, 0,1,0, 0,0,1 };
static DWORD g_trexExecJawTick = 0;
static volatile bool g_dbgForceTrexJawCam = false;

static bool TRexExecutionJawCamImpl(float eyeW[3], float headRotW[9])
{
    if (!eyeW) return false;
    AcquireSRWLockShared(&g_trexExecJawLock);
    const bool ok = (g_trexExecJawTick != 0 && GetTickCount() - g_trexExecJawTick < 350u);
    if (ok) {
        memcpy(eyeW, g_trexExecJawEye, sizeof g_trexExecJawEye);
        if (headRotW) memcpy(headRotW, g_trexExecJawRot, sizeof g_trexExecJawRot);
    }
    ReleaseSRWLockShared(&g_trexExecJawLock);
    return ok;
}

static bool TRexExecutionActive(uintptr_t comp, char* outSeq = nullptr, size_t outSz = 0)
{
    if (outSeq && outSz) outSeq[0] = 0;
    if (!comp || !IsLiveObject(comp) || !WeaponsTRexForm()) return false;
    static int s_formAnimOff = -2, s_playersOff = -2, s_pSlotOff = -2, s_playingOff = -2;
    static int s_childrenOff = -1, s_customIdxOff = -1, s_abcAnimOff = -1, s_abcSz = 0, s_seqNameOff = -1;
    static uintptr_t s_seqCls = 0;
    static uint32_t s_playingMask = 0;
    if (s_formAnimOff == -2) {
        s_formAnimOff = PropOffset("TransGame.TnTRexForm._Animator");
        s_playersOff = PropOffset("TransGame.TnRobotAnimator.Players");
        s_pSlotOff = PropOffset("TransGame.TnCustomAnimationPlayer.Slot");
        s_playingOff = PropOffset("Engine.AnimNodeSlot.bIsPlayingCustomAnim", &s_playingMask);
        s_childrenOff = PropOffset("Engine.AnimNodeBlendBase.Children");
        s_customIdxOff = PropOffset("Engine.AnimNodeSlot.CustomChildIdx");
        s_abcAnimOff = PropOffset("Engine.AnimNodeBlendBase.AnimBlendChild.Anim");
        uintptr_t abcStruct = FindObject("Engine.AnimNodeBlendBase.AnimBlendChild");
        s_abcSz = abcStruct ? (int)(ReadU32(abcStruct + 0x34) & 0xFFFF) : 0;
        s_seqNameOff = PropOffset("Engine.AnimNodeSequence.AnimSeqName");
        s_seqCls = FindObject("Engine.AnimNodeSequence");
    }
    static uintptr_t s_cachedComp = 0;
    static uintptr_t s_slots[12] = {};
    static int s_slotN = 0;
    if (s_cachedComp != comp) {
        s_cachedComp = comp;
        s_slotN = 0;
        uintptr_t form = ObjOuter(comp);
        uintptr_t anim = (form && IsLiveObject(form) && s_formAnimOff > 0) ? ReadU32(form + s_formAnimOff) : 0;
        if (anim && IsLiveObject(anim) && s_playersOff > 0 && s_pSlotOff >= 0) {
            uintptr_t pData = ReadU32(anim + s_playersOff);
            uint32_t pNum = ReadU32(anim + s_playersOff + 4);
            for (uint32_t pi = 0; pData >= 0x10000 && pi < pNum && pi < 16 && s_slotN < 12; ++pi) {
                uintptr_t pl = ReadU32(pData + pi * 4);
                if (!pl || !IsLiveObject(pl)) continue;
                uintptr_t sl = ReadU32(pl + s_pSlotOff);
                if (!sl || !IsLiveObject(sl)) continue;
                bool dup = false;
                for (int k = 0; k < s_slotN; ++k) if (s_slots[k] == sl) { dup = true; break; }
                if (!dup) s_slots[s_slotN++] = sl;
            }
        }
    }
    bool active = false;
    if (s_slotN > 0 && s_playingOff > 0 && s_playingMask && s_childrenOff > 0 &&
        s_abcAnimOff >= 0 && s_abcSz >= 12 && s_abcSz <= 64 && s_seqNameOff > 0 && s_seqCls) {
        for (int si = 0; si < s_slotN && !active; ++si) {
            uintptr_t sl = s_slots[si];
            if (!sl || !IsLiveObject(sl)) continue;
            if ((ReadU32(sl + s_playingOff) & s_playingMask) == 0) continue;
            uintptr_t cData = ReadU32(sl + s_childrenOff);
            uint32_t cNum = ReadU32(sl + s_childrenOff + 4);
            if (cData < 0x10000 || cNum == 0 || cNum > 16) continue;
            int idx = (s_customIdxOff > 0) ? (int)ReadU32(sl + s_customIdxOff) : 1;
            if (idx < 0 || (uint32_t)idx >= cNum) idx = (cNum > 1) ? 1 : 0;
            for (uint32_t pass = 0; pass < 2 && !active; ++pass) {
                uint32_t lo = (pass == 0) ? (uint32_t)idx : 1u;
                uint32_t hi = (pass == 0) ? (uint32_t)(idx + 1) : cNum;
                for (uint32_t ci = lo; ci < hi && !active; ++ci) {
                    uintptr_t ch = ReadU32(cData + ci * s_abcSz + s_abcAnimOff);
                    if (!ch || !IsLiveObject(ch) || !IsA(ch, s_seqCls)) continue;
                    char seqNm[64] = "";
                    if (!FNameStr(ReadU32(ch + s_seqNameOff), seqNm, sizeof seqNm) || !seqNm[0]) continue;
                    const bool match =
                        ContainsCI(seqNm, "Exec") || ContainsCI(seqNm, "Bite") || ContainsCI(seqNm, "Chomp") ||
                        ContainsCI(seqNm, "Eat") || ContainsCI(seqNm, "Swallow") || ContainsCI(seqNm, "Finisher") ||
                        ContainsCI(seqNm, "Sync") || ContainsCI(seqNm, "Kill");
                    if (_stricmp(seqNm, "None") != 0) {
                        static char s_lastCustomSeq[64] = "";
                        if (_stricmp(s_lastCustomSeq, seqNm) != 0) {
                            strncpy_s(s_lastCustomSeq, sizeof s_lastCustomSeq, seqNm, _TRUNCATE);
                            Log("body: T-Rex custom anim seq=%s (exec=%d)", seqNm, match ? 1 : 0);
                        }
                    }
                    if (match) {
                        active = true;
                        if (outSeq && outSz) strncpy_s(outSeq, outSz, seqNm, _TRUNCATE);
                    }
                }
            }
        }
    }
    if (!active && g_dbgForceTrexJawCam) {
        active = true;
        if (outSeq && outSz) strncpy_s(outSeq, outSz, "DebugForce", _TRUNCATE);
    }
    if (!active && CameraCinematic() && !WeaponsTransforming() && !CameraSceneOn()) {
        active = true;
        if (outSeq && outSz) strncpy_s(outSeq, outSz, "Cinematic", _TRUNCATE);
    }
    static bool s_wasTrexExec = false;
    if (active != s_wasTrexExec) {
        s_wasTrexExec = active;
        if (active) Log("body: T-Rex execution jaw cam ON (seq=%s)", (outSeq && outSeq[0]) ? outSeq : "?");
        else Log("body: T-Rex execution jaw cam OFF");
    }
    return active;
}

static bool TRexEyeOffsetImpl(float out[3])
{
    if (!out) return false;
    AcquireSRWLockShared(&g_trexSeatLock);
    const bool ok = (g_trexSeatTick != 0 && GetTickCount() - g_trexSeatTick < 1200u);
    if (ok) memcpy(out, g_trexSeat, sizeof g_trexSeat);
    ReleaseSRWLockShared(&g_trexSeatLock);
    return ok;
}

static float g_remBrutFlameOrg[3] = {};
static float g_remBrutFlameDir[3] = { 1, 0, 0 };
static DWORD g_remBrutFlameTick = 0;
static float g_remBrutShieldOrg[3] = {};
static float g_remBrutShieldDir[3] = { 1, 0, 0 };
static DWORD g_remBrutShieldTick = 0;

static void ApplyGrabbedStrugglePose(uintptr_t comp, float* a, int n, const RemoteSkel& rsk, bool legsAndSpineOnly = false)
{
    if (!comp || !a || n <= 0 || n != rsk.n) return;
    static int s_remUpdOff = -2;
    static uint32_t s_remUpdMask = 0;
    if (s_remUpdOff == -2) {
        s_remUpdOff = PropOffset("Engine.SkeletalMeshComponent.bUpdateSkelWhenNotRendered", &s_remUpdMask);
    }
    if (s_remUpdOff > 0 && s_remUpdMask) {
        bool okU = false;
        uint32_t uv = ReadU32(comp + s_remUpdOff, &okU);
        if (okU && !(uv & s_remUpdMask)) *(volatile uint32_t*)(comp + s_remUpdOff) = uv | s_remUpdMask;
    }
    const float t = (float)GetTickCount() * 0.001f;
    Vec3 hipP = (rsk.hips >= 0) ? V3(a + rsk.hips * 8 + 4) : V3(a + 4);
    int chB = (rsk.spine[2] >= 0) ? rsk.spine[2]
            : (rsk.spine[1] >= 0 ? rsk.spine[1] : rsk.spine[0]);
    Vec3 upC = (chB >= 0) ? Nrm(Sub(V3(a + chB * 8 + 4), hipP)) : Vec3{ 0.0f, 0.0f, 1.0f };
    Vec3 rawR = { 0.0f, 1.0f, 0.0f };
    if (rsk.leg[0].thigh >= 0 && rsk.leg[1].thigh >= 0) {
        rawR = Sub(V3(a + rsk.leg[1].thigh * 8 + 4), V3(a + rsk.leg[0].thigh * 8 + 4));
    } else if (rsk.arm[0].shoulder >= 0 && rsk.arm[1].shoulder >= 0) {
        rawR = Sub(V3(a + rsk.arm[1].shoulder * 8 + 4), V3(a + rsk.arm[0].shoulder * 8 + 4));
    }
    Vec3 rightC = Nrm(Sub(rawR, Scl(upC, Dot(rawR, upC))));
    Vec3 fwdC = Nrm(Cross(rightC, upC));

    if (!legsAndSpineOnly) {
        const float yawSquirm = 0.36f * sinf(t * 9.0f);
        const float pitchHeave = 0.24f * sinf(t * 10.5f + 0.8f) + 0.14f;
        const float rollThrash = 0.18f * cosf(t * 7.8f);
        for (int si = 0; si < 3; ++si) {
            int sp = rsk.spine[si];
            if (sp < 0 || sp >= n) continue;
            Mat3 spR = Mul(AxisAngle(upC, yawSquirm * 0.42f),
                           Mul(AxisAngle(rightC, pitchHeave * 0.35f), AxisAngle(fwdC, rollThrash * 0.35f)));
            MoveSubtreeR(a, n, rsk.parent, sp, Mul(spR, BoneRot(a + sp * 8)), V3(a + sp * 8 + 4));
        }
        if (rsk.head >= 0 && rsk.head < n) {
            float hYaw = 0.50f * sinf(t * 13.0f + 1.1f);
            float hPitch = 0.30f * sinf(t * 9.2f + 0.4f);
            Mat3 hR = Mul(AxisAngle(upC, hYaw), AxisAngle(rightC, hPitch));
            MoveSubtreeR(a, n, rsk.parent, rsk.head, Mul(hR, BoneRot(a + rsk.head * 8)), V3(a + rsk.head * 8 + 4));
        }
    }
    for (int s = 0; s < 2; ++s) {
        const Leg& L = rsk.leg[s];
        const float ph = t * 14.5f + (s ? 3.14159265f : 0.0f);
        if (L.thigh >= 0 && L.thigh < n) {
            float thPitch = 0.45f + 0.72f * sinf(ph);
            float thSplay = (s == 0 ? -0.22f : 0.22f) + 0.14f * cosf(ph);
            Mat3 thR = Mul(AxisAngle(rightC, -thPitch), AxisAngle(fwdC, thSplay));
            MoveSubtreeR(a, n, rsk.parent, L.thigh, Mul(thR, BoneRot(a + L.thigh * 8)), V3(a + L.thigh * 8 + 4));
        }
        if (L.knee >= 0 && L.knee < n) {
            float knBend = 0.78f + 0.62f * sinf(ph - 0.85f);
            Mat3 knR = AxisAngle(rightC, knBend);
            MoveSubtreeR(a, n, rsk.parent, L.knee, Mul(knR, BoneRot(a + L.knee * 8)), V3(a + L.knee * 8 + 4));
        }
        if (L.ankle >= 0 && L.ankle < n) {
            Mat3 akR = AxisAngle(rightC, 0.35f * sinf(ph + 0.5f));
            MoveSubtreeR(a, n, rsk.parent, L.ankle, Mul(akR, BoneRot(a + L.ankle * 8)), V3(a + L.ankle * 8 + 4));
        }
        if (!legsAndSpineOnly) {
            const Arm& A = rsk.arm[s];
            const float aph = t * 11.8f + (s ? 2.4f : 0.0f);
            if (A.shoulder >= 0 && A.shoulder < n) {
                float shLift = 1.05f + 0.50f * sinf(aph);
                float shOut = (s == 0 ? -0.62f : 0.62f) + 0.30f * cosf(aph * 1.25f);
                Mat3 shR = Mul(AxisAngle(rightC, -shLift), AxisAngle(fwdC, shOut));
                MoveSubtreeR(a, n, rsk.parent, A.shoulder, Mul(shR, BoneRot(a + A.shoulder * 8)), V3(a + A.shoulder * 8 + 4));
            }
            if (A.elbow >= 0 && A.elbow < n) {
                float elPitch = -0.85f - 0.40f * cosf(aph * 1.15f);
                float elYaw = (s == 0 ? 0.55f : -0.55f) + 0.35f * sinf(aph + 0.7f);
                Mat3 elR = Mul(AxisAngle(rightC, elPitch), AxisAngle(upC, elYaw));
                MoveSubtreeR(a, n, rsk.parent, A.elbow, Mul(elR, BoneRot(a + A.elbow * 8)), V3(a + A.elbow * 8 + 4));
            }
        }
    }
}

void __fastcall HookCompose(void* comp, void* edx, float arg)
{
    g_origCompose(comp, edx, arg);
    if ((uintptr_t)comp == g_grimShieldComp && g_isGrimlock && !WeaponsTRexForm() && g_dbgVrik3P <= 0 && g_off.ready) {
        g_grimShieldComposeAt = GetTickCount();
        float* sa = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
        int sn = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
        if (sa && sn > 0 && sn <= kMaxBones && g_leftCtrlUpOk && g_off.l2w > 0) {
            float l2w[16] = {};
            if (ReadMem((uintptr_t)comp + g_off.l2w, l2w, sizeof l2w)) {
                Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
                if (Len(rx) > 1e-4f) {
                    Mat3 shRot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
                    Vec3 uLocal = Nrm(Mul(Tr(shRot), g_leftCtrlUpW));
                    Mat3 turn = AxisAngle(uLocal, 20.0f * 0.0174533f);
                    Vec3 p0 = V3(sa + 4);
                    for (int i = 0; i < sn; ++i) {
                        float* b = sa + i * 8;
                        Vec3 p = Add(p0, Mul(turn, Sub(V3(b + 4), p0)));
                        SetBoneRot(b, Mul(turn, BoneRot(b)));
                        b[4] = p.x; b[5] = p.y; b[6] = p.z;
                    }
                }
            }
        }
        return;
    }
    if ((uintptr_t)comp == g_duelShieldComp && WeaponsSwordDuel() && g_dbgVrik3P <= 0 && g_off.ready) {
        g_duelShieldComposeAt = GetTickCount();
        float* sa = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
        int sn = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
        if (sa && sn > 0 && sn <= kMaxBones && g_leftCtrlUpOk && g_off.l2w > 0) {
            float l2w[16] = {};
            if (ReadMem((uintptr_t)comp + g_off.l2w, l2w, sizeof l2w)) {
                Vec3 rx = V3(l2w), ry = V3(l2w + 4), rz = V3(l2w + 8);
                if (Len(rx) > 1e-4f) {
                    Mat3 shRot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
                    Vec3 uLocal = Nrm(Mul(Tr(shRot), g_leftCtrlUpW));
                    Vec3 outLocal = Nrm(Mul(Tr(shRot), g_leftCtrlOutW));
                    const float sc = fminf(fmaxf(1.10f / fmaxf(g_leftForeLenScale, 0.35f), 1.25f), 1.90f);
                    Mat3 turn = AxisAngle(uLocal, 22.0f * 0.0174533f);
                    Vec3 p0 = V3(sa + 4);
                    Vec3 p0Shift = Add(p0, Scl(outLocal, 4.0f));
                    for (int i = 0; i < sn; ++i) {
                        float* b = sa + i * 8;
                        Vec3 p = Add(p0Shift, Scl(Mul(turn, Sub(V3(b + 4), p0)), sc));
                        SetBoneRot(b, Mul(turn, BoneRot(b)));
                        b[4] = p.x; b[5] = p.y; b[6] = p.z; b[7] *= sc;
                    }
                }
            }
        }
        return;
    }
    const bool profSelf = g_perfActive && ((g_robotComp && (uintptr_t)comp == g_robotComp) || (g_vehComp && (uintptr_t)comp == g_vehComp));
    PerfScope perfBody(profSelf ? kPerfBody : kPerfCount);
    if (g_composeLogUntil && GetTickCount() < g_composeLogUntil) {
        long n = g_composeSeenN, i = 0;
        for (; i < n; i++) if (g_composeSeen[i] == (uintptr_t)comp) break;
        if (i < n) g_composeSeenHits[i]++;
        else if (n < 48) { g_composeSeen[n] = (uintptr_t)comp; g_composeSeenHits[n] = 1; g_composeSeenN = n + 1; }
    }
    static uintptr_t robotMesh;
    if (g_robotComp && (uintptr_t)comp != g_robotComp && g_playerCharPkg &&
        GetTickCount() - g_puppetWantTick < 500) {
        uintptr_t sm = ReadU32((uintptr_t)comp + g_off.skelMesh);
        if (robotMesh && sm == robotMesh && g_sk.mesh == robotMesh) {
            float* a = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
            int n = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
            if (a) NotePuppet((uintptr_t)comp, a, n);
            return;
        }
        if (g_vsk.mesh && sm == g_vsk.mesh && (!g_vehComp || (uintptr_t)comp != g_vehComp)) {
            float* a = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
            int n = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
            if (a && n == g_vsk.n) NoteVehiclePuppet((uintptr_t)comp, a, n);
            return;
        }
    }
    if (g_vehComp && (uintptr_t)comp == g_vehComp) {
        uintptr_t vm = ReadU32((uintptr_t)comp + g_off.skelMesh);
        float* va = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
        int vn = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
        if (vm && va && CameraFirstPersonPawn() && ResolveVehicleSkeleton(vm)) {
            const bool out3p = g_dbgVrik3P || CameraCutsceneGlideOutside() || CameraTransform3POutside();
            if (WeaponsTRexForm()) {
                // Stage 7.2: Grimlock T-Rex 1st-person VR:
                // 1) Track live C_Spine04_Head_XB world position in the pawn's yaw frame to anchor the 1P VR camera
                //    cleanly at the dinosaur's brow/eyes instead of buried inside the torso!
                // 2) Shrink skull/head/jaw bones, upper neck bones, AND any mesh bone within 135 uu comp-space (~200 uu world)
                //    of the actual live camera eye so ZERO torso/shoulder/back geometry ever clips into the lenses.
                //    (Keep full dino skull intact during external vrik3p / 3P chase / TransformMode=3!)
                static uintptr_t s_trexMesh = 0;
                static int s_trexHead = -1, s_trexNeck = -1, s_trexJaw = -1, s_trexHeadL = -1, s_trexHeadR = -1;
                static float s_trexSmooth[3] = { 320.0f, 390.0f, 0.0f };
                static bool s_trexSmoothInit = false, s_trexHeadCalOk = false;
                static Mat3 s_trexHeadLocalBasis = { { { 1,0,0 }, { 0,1,0 }, { 0,0,1 } } };
                static DWORD s_trexLastMs = 0;
                static float s_trexBodyYaw = 0.0f;
                static bool s_trexBodyYawInit = false, s_trexStepping = false;
                static DWORD s_trexYawLastMs = 0, s_trexYawLogAt = 0;
                static int s_trexVelOff = -2;
                if (s_trexVelOff == -2) s_trexVelOff = PropOffset("Engine.Actor.Velocity");
                if (s_trexMesh != vm) {
                    s_trexMesh = vm;
                    s_trexHead = -1;
                    s_trexNeck = -1;
                    s_trexJaw = -1;
                    s_trexHeadL = -1;
                    s_trexHeadR = -1;
                    s_trexSmoothInit = false;
                    s_trexHeadCalOk = false;
                    s_trexBodyYawInit = false;
                    s_trexStepping = false;
                    s_trexYawLastMs = 0;
                    std::string hList;
                    int fbL = -1, fbR = -1;
                    for (int i = 0; i < g_vsk.n; i++) {
                        if (ContainsCI(g_vsk.name[i], "Head") || ContainsCI(g_vsk.name[i], "Jaw") ||
                            ContainsCI(g_vsk.name[i], "Neck") || ContainsCI(g_vsk.name[i], "Skull")) {
                            if (!hList.empty()) hList += ", ";
                            char tmp[64]; sprintf_s(tmp, "%d:%s", i, g_vsk.name[i]);
                            hList += tmp;
                            if (s_trexHead < 0 && (ContainsCI(g_vsk.name[i], "Head") || ContainsCI(g_vsk.name[i], "Skull")))
                                s_trexHead = i;
                            if (s_trexNeck < 0 && ContainsCI(g_vsk.name[i], "Neck"))
                                s_trexNeck = i;
                            if (s_trexJaw < 0 && ContainsCI(g_vsk.name[i], "Jaw"))
                                s_trexJaw = i;
                            if (s_trexHeadL < 0 && !_stricmp(g_vsk.name[i], "L_HeadRobo1_XT")) s_trexHeadL = i;
                            if (s_trexHeadR < 0 && !_stricmp(g_vsk.name[i], "R_HeadRobo1_XT")) s_trexHeadR = i;
                            if (fbL < 0 && (!strncmp(g_vsk.name[i], "L_Head", 6) || !strncmp(g_vsk.name[i], "L_Jaw", 5))) fbL = i;
                            if (fbR < 0 && (!strncmp(g_vsk.name[i], "R_Head", 6) || !strncmp(g_vsk.name[i], "R_Jaw", 5))) fbR = i;
                        }
                    }
                    if (s_trexHeadL < 0) s_trexHeadL = fbL;
                    if (s_trexHeadR < 0) s_trexHeadR = fbR;
                    Log("body: Grimlock T-Rex skeleton %s (%d bones, head=%d, neck=%d, jaw=%d, headLR=%d/%d) head/neck/jaw=[%s]",
                        g_vsk.meshName, g_vsk.n, s_trexHead, s_trexNeck, s_trexJaw, s_trexHeadL, s_trexHeadR, hList.c_str());
                }
                CompFrame vcf = {};
                bool haveVcf = false;
                float vl2w[16] = {};
                if (g_off.l2w > 0 && ReadMem((uintptr_t)comp + g_off.l2w, vl2w, sizeof vl2w)) {
                    Vec3 vx = V3(vl2w), vy = V3(vl2w + 4), vz = V3(vl2w + 8);
                    vcf.scale = Len(vx);
                    if (vcf.scale > 1e-4f) {
                        vcf.rot = FromCols(Nrm(vx), Nrm(vy), Nrm(vz));
                        vcf.pos = V3(vl2w + 12);
                        haveVcf = true;
                    }
                }
                if (haveVcf && s_trexHead >= 0 && vn == g_vsk.n) {
                    float pLoc[3] = {}; int pYaw = 0;
                    uintptr_t fpPawn = CameraFirstPersonPawn();
                    if (fpPawn && ReadPawnPlace(fpPawn, pLoc, &pYaw)) {
                        Vec3 hComp = V3(va + s_trexHead * 8 + 4);
                        Vec3 hW = Add(vcf.pos, Scl(Mul(vcf.rot, hComp), vcf.scale));
                        const float yr = (float)pYaw * (6.2831853f / 65536.0f);
                        const float cy = cosf(yr), sy = sinf(yr);
                        const float dx = hW.x - pLoc[0], dy = hW.y - pLoc[1], dz = hW.z - pLoc[2];
                        // Recess 1P eyes inward/back into dino brow/skull junction so short T-Rex arms & legs stay visible below!
                        float wantFwd = fminf(fmaxf((dx * cy + dy * sy) - 45.0f, 140.0f), 490.0f);
                        float wantUp  = fminf(fmaxf(dz + 12.0f, 220.0f), 520.0f);
                        float wantRgt = fminf(fmaxf((-dx * sy + dy * cy) * 0.85f, -180.0f), 180.0f);
                        DWORD nowT = GetTickCount();
                        float dtT = s_trexLastMs ? fminf(fmaxf((float)(nowT - s_trexLastMs) * 0.001f, 0.004f), 0.1f) : 0.016f;
                        s_trexLastMs = nowT;
                        if (!s_trexSmoothInit) {
                            s_trexSmooth[0] = wantFwd; s_trexSmooth[1] = wantUp; s_trexSmooth[2] = wantRgt;
                            s_trexSmoothInit = true;
                            Log("body: Grimlock T-Rex live head C_Spine04_Head_XB -> seat fwd=%.0f up=%.0f right=%.0f (compScale=%.2f, raw d=%.0f,%.0f,%.0f)",
                                wantFwd, wantUp, wantRgt, vcf.scale, dx * cy + dy * sy, -dx * sy + dy * cy, dz);
                        } else {
                            float aT = 1.0f - expf(-dtT / 0.045f);
                            s_trexSmooth[0] += (wantFwd - s_trexSmooth[0]) * aT;
                            s_trexSmooth[1] += (wantUp  - s_trexSmooth[1]) * aT;
                            s_trexSmooth[2] += (wantRgt - s_trexSmooth[2]) * aT;
                        }
                        AcquireSRWLockExclusive(&g_trexSeatLock);
                        memcpy(g_trexSeat, s_trexSmooth, sizeof g_trexSeat);
                        g_trexSeatTick = nowT;
                        ReleaseSRWLockExclusive(&g_trexSeatLock);
                    }
                }
                char trexSeqNm[64] = "";
                const bool trexExec = TRexExecutionActive((uintptr_t)comp, trexSeqNm, sizeof trexSeqNm);
                Vec3 mouthFwdComp = { 1.0f, 0.0f, 0.0f };
                Vec3 jawEyeComp = {};
                bool haveJawEyeComp = false;
                const float invScale = haveVcf ? (1.0f / fmaxf(vcf.scale, 0.5f)) : 1.0f;
                if (haveVcf && s_trexHead >= 0 && vn == g_vsk.n) {
                    Vec3 hComp = V3(va + s_trexHead * 8 + 4);
                    Mat3 hRotW = Mul(vcf.rot, BoneRot(va + s_trexHead * 8));
                    if (!s_trexHeadCalOk) {
                        float pLocC[3] = {}; int pYawC = 0;
                        uintptr_t fpC = CameraFirstPersonPawn();
                        if (!trexExec && !WeaponsTransforming() && fpC && ReadPawnPlace(fpC, pLocC, &pYawC)) {
                            const float yrC = (float)pYawC * (6.2831853f / 65536.0f);
                            Vec3 pFwdW = { cosf(yrC), sinf(yrC), 0.0f };
                            Vec3 pRightW = { -sinf(yrC), cosf(yrC), 0.0f };
                            Vec3 pUpW = { 0.0f, 0.0f, 1.0f };
                            Vec3 fwdW = pFwdW, rightW = pRightW, upW = pUpW;
                            if (s_trexHeadL >= 0 && s_trexHeadL < vn && s_trexHeadR >= 0 && s_trexHeadR < vn) {
                                Vec3 lW = Add(vcf.pos, Scl(Mul(vcf.rot, V3(va + s_trexHeadL * 8 + 4)), vcf.scale));
                                Vec3 rW = Add(vcf.pos, Scl(Mul(vcf.rot, V3(va + s_trexHeadR * 8 + 4)), vcf.scale));
                                Vec3 lrW = Sub(rW, lW);
                                if (Len(lrW) > 5.0f) {
                                    rightW = Nrm(lrW);
                                    if (Dot(rightW, pRightW) < 0.0f) rightW = Scl(rightW, -1.0f);
                                    Vec3 fwdProj = Sub(pFwdW, Scl(rightW, Dot(pFwdW, rightW)));
                                    if (Len(fwdProj) > 0.2f) fwdW = Nrm(fwdProj);
                                    upW = Nrm(Cross(fwdW, rightW));
                                    rightW = Nrm(Cross(upW, fwdW));
                                }
                            }
                            s_trexHeadLocalBasis = Mul(Tr(hRotW), FromCols(fwdW, rightW, upW));
                            s_trexHeadCalOk = true;
                            Vec3 lf = s_trexHeadLocalBasis.col(0), lr = s_trexHeadLocalBasis.col(1), lu = s_trexHeadLocalBasis.col(2);
                            Log("body: T-Rex head local basis calibrated: fwd=(%.2f,%.2f,%.2f) right=(%.2f,%.2f,%.2f) up=(%.2f,%.2f,%.2f)",
                                lf.x, lf.y, lf.z, lr.x, lr.y, lr.z, lu.x, lu.y, lu.z);
                        } else if (trexExec) {
                            Vec3 fwdW = { 1.0f, 0.0f, 0.0f }, rightW = { 0.0f, 1.0f, 0.0f }, upW = { 0.0f, 0.0f, 1.0f };
                            if (fpC && ReadPawnPlace(fpC, pLocC, &pYawC)) {
                                const float yrC = (float)pYawC * (6.2831853f / 65536.0f);
                                fwdW = { cosf(yrC), sinf(yrC), 0.0f };
                                rightW = { -sinf(yrC), cosf(yrC), 0.0f };
                            }
                            if (s_trexHeadL >= 0 && s_trexHeadL < vn && s_trexHeadR >= 0 && s_trexHeadR < vn) {
                                Vec3 lW = Add(vcf.pos, Scl(Mul(vcf.rot, V3(va + s_trexHeadL * 8 + 4)), vcf.scale));
                                Vec3 rW = Add(vcf.pos, Scl(Mul(vcf.rot, V3(va + s_trexHeadR * 8 + 4)), vcf.scale));
                                Vec3 lrW = Sub(rW, lW);
                                if (Len(lrW) > 5.0f) {
                                    rightW = Nrm(lrW);
                                    if (s_trexNeck >= 0 && s_trexNeck < vn) {
                                        Vec3 hW = Add(vcf.pos, Scl(Mul(vcf.rot, hComp), vcf.scale));
                                        Vec3 nW = Add(vcf.pos, Scl(Mul(vcf.rot, V3(va + s_trexNeck * 8 + 4)), vcf.scale));
                                        Vec3 fProj = Sub(Sub(hW, nW), Scl(rightW, Dot(Sub(hW, nW), rightW)));
                                        if (Len(fProj) > 5.0f) fwdW = Nrm(fProj);
                                    }
                                    upW = Nrm(Cross(fwdW, rightW));
                                    rightW = Nrm(Cross(upW, fwdW));
                                }
                            }
                            s_trexHeadLocalBasis = Mul(Tr(hRotW), FromCols(fwdW, rightW, upW));
                            s_trexHeadCalOk = true;
                            Vec3 lf = s_trexHeadLocalBasis.col(0), lr = s_trexHeadLocalBasis.col(1), lu = s_trexHeadLocalBasis.col(2);
                            Log("body: T-Rex head local basis calibrated (exec fallback): fwd=(%.2f,%.2f,%.2f) right=(%.2f,%.2f,%.2f) up=(%.2f,%.2f,%.2f)",
                                lf.x, lf.y, lf.z, lr.x, lr.y, lr.z, lu.x, lu.y, lu.z);
                        }
                    }
                    if (s_trexHeadCalOk) {
                        Mat3 headBasisW = Mul(hRotW, s_trexHeadLocalBasis);
                        Vec3 fwdW = Nrm(headBasisW.col(0));
                        Vec3 upTmp = Nrm(headBasisW.col(2));
                        Vec3 rightW = Cross(upTmp, fwdW);
                        rightW = (Len(rightW) >= 0.5f) ? Nrm(rightW) : Nrm(headBasisW.col(1));
                        Vec3 upW = Nrm(Cross(fwdW, rightW));
                        rightW = Nrm(Cross(upW, fwdW));
                        headBasisW = FromCols(fwdW, rightW, upW);
                        mouthFwdComp = Nrm(Mul(Tr(vcf.rot), fwdW));
                        Vec3 mouthUpComp = Nrm(Mul(Tr(vcf.rot), upW));
                        if (trexExec) {
                            Vec3 jComp = (s_trexJaw >= 0 && s_trexJaw < vn) ? V3(va + s_trexJaw * 8 + 4) : hComp;
                            Vec3 midComp = (s_trexJaw >= 0 && s_trexJaw < vn)
                                         ? Vec3{ 0.5f * (hComp.x + jComp.x), 0.5f * (hComp.y + jComp.y), 0.5f * (hComp.z + jComp.z) }
                                         : hComp;
                            jawEyeComp = Add(midComp, Scl(mouthFwdComp, 42.0f * invScale));
                            haveJawEyeComp = true;
                            static uintptr_t s_dumpedTrexMesh = 0;
                            if (s_dumpedTrexMesh != vm) {
                                s_dumpedTrexMesh = vm;
                                Vec3 mouthRightComp = Nrm(Mul(Tr(vcf.rot), rightW));
                                for (int i = 0; i < vn; ++i) {
                                    bool underHead = false;
                                    for (int c = i, lim = 0; c >= 0 && lim < 64; c = g_vsk.parent[c], lim++)
                                        if (c == s_trexHead) { underHead = true; break; }
                                    if (!underHead) continue;
                                    Vec3 rel = Sub(V3(va + i * 8 + 4), midComp);
                                    Log("body: T-Rex skull bone %2d %-18s rel=(fwd=%.1f rgt=%.1f up=%.1f) uu",
                                        i, g_vsk.name[i],
                                        Dot(rel, mouthFwdComp) * vcf.scale,
                                        Dot(rel, mouthRightComp) * vcf.scale,
                                        Dot(rel, mouthUpComp) * vcf.scale);
                                }
                            }
                            Vec3 jawEyeW = Add(vcf.pos, Scl(Mul(vcf.rot, jawEyeComp), vcf.scale));
                            AcquireSRWLockExclusive(&g_trexExecJawLock);
                            g_trexExecJawEye[0] = jawEyeW.x;
                            g_trexExecJawEye[1] = jawEyeW.y;
                            g_trexExecJawEye[2] = jawEyeW.z;
                            for (int r = 0; r < 3; ++r)
                                for (int c = 0; c < 3; ++c)
                                    g_trexExecJawRot[r * 3 + c] = headBasisW.m[r][c];
                            g_trexExecJawTick = GetTickCount();
                            ReleaseSRWLockExclusive(&g_trexExecJawLock);
                        }
                    }
                }
                const bool trex1P = (g_cfg.trexFirstPerson || trexExec) && !out3p && (!CameraVehicleChase() || trexExec);
                if (trex1P && s_trexHead >= 0 && vn == g_vsk.n) {
                    float eyeW[3] = {}, eyeFwdW[3] = {};
                    const bool haveEyeC = haveVcf && CameraLiveEyeWorld(eyeW, eyeFwdW);
                    const Vec3 eyeComp = haveEyeC ? ToComp(vcf, V3(eyeW)) : V3(va + s_trexHead * 8 + 4);

                    // VRIK-style body yaw follow + hard +-50 deg neck limit so turning IRL turns the T-Rex
                    // body smoothly and prevents looking inside the hollow neck/torso cavity. (Disabled during execution jaw cam!)
                    float headYaw = 0.0f;
                    float pLoc[3] = {};
                    int pYaw = 0;
                    uintptr_t fpPawn = CameraFirstPersonPawn();
                    if (!trexExec && haveVcf && fpPawn && CameraHeadYaw(&headYaw) && ReadPawnPlace(fpPawn, pLoc, &pYaw)) {
                        DWORD nowY = GetTickCount();
                        float dtY = s_trexYawLastMs ? fminf(fmaxf((float)(nowY - s_trexYawLastMs) * 0.001f, 0.001f), 1.0f) : 0.016f;
                        s_trexYawLastMs = nowY;
                        if (!s_trexBodyYawInit || dtY > 0.5f) {
                            s_trexBodyYaw = (float)pYaw;
                            s_trexBodyYawInit = true;
                            s_trexStepping = false;
                        }
                        bool walking = false;
                        float vel[3] = {};
                        if (s_trexVelOff > 0 && ReadMem(fpPawn + s_trexVelOff, vel, sizeof vel)) {
                            walking = (vel[0] * vel[0] + vel[1] * vel[1]) > (60.0f * 60.0f);
                        }
                        const float deg = 65536.0f / 360.0f;
                        float off = WrapUU(headYaw - s_trexBodyYaw);
                        if (walking || fabsf(off) > 35.0f * deg) s_trexStepping = true;
                        if (s_trexStepping && dtY > 0.0f) {
                            s_trexBodyYaw += off * (1.0f - expf(-dtY * (walking ? 10.0f : 7.5f)));
                            off = WrapUU(headYaw - s_trexBodyYaw);
                            if (!walking && fabsf(off) < 3.0f * deg) s_trexStepping = false;
                        }
                        off = fminf(fmaxf(off, -50.0f * deg), 50.0f * deg);
                        s_trexBodyYaw = fmodf(headYaw - off + 65536.0f, 65536.0f);

                        float turn = WrapUU(s_trexBodyYaw - (float)pYaw);
                        if (fabsf(turn) >= 1.0f) {
                            Vec3 headPos0 = V3(va + s_trexHead * 8 + 4);
                            Vec3 piv = haveEyeC ? Vec3{ eyeComp.x, eyeComp.y, headPos0.z } : headPos0;
                            Mat3 tRot = Mul(Mul(Tr(vcf.rot), RotatorToMat(0, (int)turn & 0xFFFF, 0)), vcf.rot);
                            for (int i = 0; i < vn; i++) {
                                float* b = va + i * 8;
                                Vec3 p = Add(piv, Mul(tRot, Sub(V3(b + 4), piv)));
                                SetBoneRot(b, Mul(tRot, BoneRot(b)));
                                b[4] = p.x; b[5] = p.y; b[6] = p.z;
                            }
                            if (fabsf(turn) > 5.0f * deg && nowY - s_trexYawLogAt >= 500u) {
                                s_trexYawLogAt = nowY;
                                Log("body: T-Rex VRIK body yaw: head=%.1f body=%.1f pawn=%.1f turn=%.1f off=%.1f deg",
                                    headYaw * 360.0f / 65536.0f, s_trexBodyYaw * 360.0f / 65536.0f,
                                    (float)pYaw * 360.0f / 65536.0f, turn * 360.0f / 65536.0f, off * 360.0f / 65536.0f);
                            }
                        }
                    } else {
                        s_trexBodyYawInit = false;
                        s_trexStepping = false;
                        s_trexYawLastMs = 0;
                    }

                    auto isUnderV = [&](int idx, int root) {
                        if (root < 0) return false;
                        for (int c = idx, lim = 0; c >= 0 && lim < 64; c = g_vsk.parent[c], lim++)
                            if (c == root) return true;
                        return false;
                    };
                    const float* t = va + s_trexHead * 8;
                    Vec3 headPos = V3(t + 4);
                    const Vec3 hideEyeComp = (trexExec && haveJawEyeComp) ? jawEyeComp : (haveEyeC ? eyeComp : headPos);
                    const float eyeClearComp = haveVcf ? ((trexExec ? 70.0f : 240.0f) * invScale) : 165.0f;
                    for (int i = 0; i < vn; i++) {
                        Vec3 bp = V3(va + i * 8 + 4);
                        if (trexExec) {
                            if (i == s_trexJaw) continue;
                            const bool hideCheekBall = ContainsCI(g_vsk.name[i], "JawRobo2");
                            if (!hideCheekBall && ((s_trexJaw >= 0 && isUnderV(i, s_trexJaw)) || isUnderV(i, s_trexHead))) {
                                if (Dot(Sub(bp, hideEyeComp), mouthFwdComp) > 8.0f * invScale) continue;
                            }
                        }
                        bool hideB = isUnderV(i, s_trexHead) || (s_trexNeck >= 0 && isUnderV(i, s_trexNeck));
                        if (!hideB && haveEyeC && !strstr(g_vsk.name[i], "Arm") && !strstr(g_vsk.name[i], "Leg") &&
                            !strstr(g_vsk.name[i], "Hand") && !strstr(g_vsk.name[i], "Foot") &&
                            !strstr(g_vsk.name[i], "Claw") && Len(Sub(bp, hideEyeComp)) < eyeClearComp) {
                            hideB = true;
                        }
                        if (!hideB) continue;
                        float* b = va + i * 8;
                        if (i != s_trexHead) for (int k = 4; k < 7; k++) b[k] = t[k] + (b[k] - t[k]) * g_hideScale;
                        b[7] *= g_hideScale;
                    }
                } else {
                    s_trexBodyYawInit = false;
                    s_trexStepping = false;
                    s_trexYawLastMs = 0;
                }
                AlignTRexFlamethrowerFX((uintptr_t)comp);
            } else {
                VehicleSeatCompose((uintptr_t)comp, va, vn);
            }
            PublishLocalVRPoseIfMP(CameraFirstPersonPawn(), true);
            // Smooth 1P vehicle chassis deploy during second half of transformation (TransformMode == 1 "1P Limbs")
            if (!out3p && (g_cfg.transformMode == 1 || g_cfg.transformMode == 3) && WeaponsTransforming() && vn == g_vsk.n) {
                float hu = ApplyTransformVehicleDeploy(va, vn);
                static DWORD s_vCutLogAt = 0;
                DWORD nowT = GetTickCount();
                if (hu > 0.01f && nowT - s_vCutLogAt > 900) {
                    s_vCutLogAt = nowT;
                    Log("body: 1P limb-morph vehicle deploy active (hideU=%.2f, bones=%d)", hu, vn);
                }
            }
        }
        return;
    }
    if (!g_robotComp || (uintptr_t)comp != g_robotComp) {
        if (g_off.ready) {
            for (auto& ch : g_armorChunks) {
                if (!ch.actor || ch.skelComp != (uintptr_t)comp) continue;
                if (!IsLiveObject(ch.actor) || !IsLiveObject(ch.skelComp)) { ch = {}; continue; }
                uintptr_t cMesh = ReadU32((uintptr_t)comp + g_off.skelMesh);
                float* ca = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
                int cn = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
                ApplyArmorChunkPose(ch, cMesh, ca, cn);
                return;
            }
        }
    // Fast-path: in single-player campaign, non-player skeletal meshes never need MP IK/smoothing/cache
    if (!g_isMpFrame && !BossModeIsMatchActive() && !NetHasRemotePoses() && NetRemoteIkSimMode() == 0 &&
        !PullHeldActor(0) && !PullHeldActor(1)) {
        return;
    }
        static DWORD s_lastPrune = 0;
        const DWORD nowPrune = GetTickCount();
        if (nowPrune - s_lastPrune >= 250u) {
            s_lastPrune = nowPrune;
            CameraPruneRemotePawnStates();
        }
        struct RemoteFrameCacheEntry {
            long lastFrame = -1;
            int n = 0;
            uintptr_t mesh = 0;
            DWORD lastTick = 0;
            float frozen[kMaxBones * 8];
        };
        static std::unordered_map<uintptr_t, RemoteFrameCacheEntry> s_frameCache;
        if (s_frameCache.size() > 32) {
            for (auto it = s_frameCache.begin(); it != s_frameCache.end(); ) {
                if (nowPrune - it->second.lastTick > 2000u) it = s_frameCache.erase(it);
                else ++it;
            }
        }
        uintptr_t curMeshC = g_off.ready ? ReadU32((uintptr_t)comp + g_off.skelMesh) : 0;
        float* curRa = g_off.ready ? (float*)ReadU32((uintptr_t)comp + g_off.spaceBases) : nullptr;
        int curRn = g_off.ready ? (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4) : 0;
        const bool canCache = (curRa && curMeshC && curRn > 0 && curRn <= kMaxBones);
        const long gf = g_bodyGameFrame;
        if (canCache) {
            auto itC = s_frameCache.find((uintptr_t)comp);
            if (itC != s_frameCache.end() && itC->second.lastFrame == gf &&
                itC->second.n == curRn && itC->second.mesh == curMeshC) {
                memcpy(curRa, itC->second.frozen, (size_t)curRn * 8u * sizeof(float));
                static long s_cacheHits = 0;
                static DWORD s_cacheLogAt = 0;
                ++s_cacheHits;
                if (g_cfg.logFps && nowPrune - s_cacheLogAt >= 3000u) {
                    Log("body: remote frame cache replayed %ld pass-2 calls (0.000 uu stereo delta)", s_cacheHits);
                    s_cacheHits = 0;
                    s_cacheLogAt = nowPrune;
                }
                return;
            }
        }
        const uintptr_t remPawnCheck = g_off.ready ? ResolveRemoteRobotPawn((uintptr_t)comp) : 0;
        const bool isGrabbedStruggle = canCache && remPawnCheck &&
            (BossModeIsPawnGrabbedHunter(remPawnCheck) || PullIsActorHeldLiveEnemy(remPawnCheck));
        if (!isGrabbedStruggle && (NetHasRemotePoses() || NetRemoteIkSimMode() != 0) && g_off.ready) {
            uintptr_t remPawn = remPawnCheck;
            if (remPawn) {
                uintptr_t rMesh = ReadU32((uintptr_t)comp + g_off.skelMesh);
                const RemoteSkel* rsk = ResolveRemoteSkel(rMesh);
                if (rsk) {
                    float* ra = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
                    int rn = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
                    if (ra && rn == rsk->n) {
                        NetRemotePose rps[16];
                        int np = NetGetRemotePoses(rps, 16);
                        if (np > 0) {
                            float pLoc[3] = {}; int pyaw = 0;
                            if (ReadPawnPlace(remPawn, pLoc, &pyaw)) {
                                uint32_t pHash = EnginePawnPlayerNameHash(remPawn);
                                const bool wantBrut = rsk->isBruticus || (remPawn == BossModeClientBossPawn());
                                int bestName = -1, bestDist = -1, bestBrut = -1;
                                float bestNameD2 = 1e18f;
                                float bestD2 = wantBrut ? (2800.0f * 2800.0f) : (1200.0f * 1200.0f);
                                float bestBrutD2 = 1e18f;
                                for (int k = 0; k < np; ++k) {
                                    float dx = rps[k].curr.pawnLoc[0] - pLoc[0];
                                    float dy = rps[k].curr.pawnLoc[1] - pLoc[1];
                                    float dz = rps[k].curr.pawnLoc[2] - pLoc[2];
                                    float d2 = dx * dx + dy * dy + dz * dz;
                                    if (pHash && rps[k].curr.nameHash && rps[k].curr.nameHash == pHash && d2 < bestNameD2) {
                                        bestNameD2 = d2;
                                        bestName = k;
                                    }
                                    if (wantBrut && (rps[k].curr.flags & kVrPoseBruticus) && d2 < bestBrutD2) {
                                        bestBrutD2 = d2;
                                        bestBrut = k;
                                    }
                                    if (d2 < bestD2) { bestD2 = d2; bestDist = k; }
                                }
                                int bestIdx = bestName >= 0 ? bestName : (bestBrut >= 0 ? bestBrut : bestDist);
                                if (bestIdx < 0 && np == 1 && (pHash == 0 || rps[0].curr.nameHash == 0) &&
                                    (((rps[0].curr.flags & kVrPoseBruticus) != 0) == wantBrut)) {
                                    bestIdx = 0;
                                }
                                if (bestIdx >= 0) {
                                    VrNetPosePkt ipkt;
                                    ComputeSmoothedVrPose(rps[bestIdx], ipkt);
                                    CameraSyncRemotePawnState(remPawn,
                                        (ipkt.extFlags & kVrPoseTightCol) != 0,
                                        (ipkt.flags & kVrPoseClimbing) != 0,
                                        (ipkt.flags & kVrPoseInVehicle) != 0,
                                        ipkt.pawnLoc);
                                    ApplyRemoteVRIK((uintptr_t)comp, ra, rn, *rsk, ipkt, true);
                                    static bool s_remOnce = false;
                                    static DWORD s_remLogAt = 0;
                                    const DWORD nowMs = GetTickCount();
                                    if (!s_remOnce || (g_cfg.logFps && nowMs - s_remLogAt >= 3000)) {
                                        s_remOnce = true;
                                        s_remLogAt = nowMs;
                                        Log("body: remote VR IK applied on %p (sender=%llu hash=%08X/%08X brut=%d crouch=%.2f)",
                                            (void*)remPawn, (unsigned long long)ipkt.senderId, pHash, ipkt.nameHash,
                                            wantBrut ? 1 : 0, ipkt.crouchFrac);
                                    }
                                } else {
                                    static DWORD s_missAt = 0;
                                    if (nowPrune - s_missAt >= 5000u) {
                                        s_missAt = nowPrune;
                                        Log("body: remote IK match miss pawn=%08X hash=%08X brut=%d np=%d r0hash=%08X r0loc=(%.0f,%.0f,%.0f) p=(%.0f,%.0f,%.0f)",
                                            (unsigned)remPawn, pHash, wantBrut ? 1 : 0, np, rps[0].curr.nameHash,
                                            rps[0].curr.pawnLoc[0], rps[0].curr.pawnLoc[1], rps[0].curr.pawnLoc[2],
                                            pLoc[0], pLoc[1], pLoc[2]);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (isGrabbedStruggle && canCache) {
            const RemoteSkel* gRsk = ResolveRemoteSkel(curMeshC);
            if (gRsk && gRsk->n == curRn) {
                static uintptr_t s_lastStrugglePawn = 0;
                if (s_lastStrugglePawn != remPawnCheck) {
                    s_lastStrugglePawn = remPawnCheck;
                    Log("body: applying grabbed hunter struggle pose on remote %08X", (unsigned)remPawnCheck);
                }
                ApplyGrabbedStrugglePose((uintptr_t)comp, curRa, curRn, *gRsk, false);
            }
        }
        OnRemotePawnSmooth((uintptr_t)comp, isGrabbedStruggle);
        if (canCache) ApplyBruticusArmorPlates((uintptr_t)comp, curMeshC, curRa, curRn);
        if (canCache && BossModeIsMatchActive()) {
            const RemoteSkel* bRsk = ResolveRemoteSkel(curMeshC);
            if (bRsk && bRsk->isBruticus) {
                uintptr_t bPawn = ResolveRemoteRobotPawn((uintptr_t)comp);
                if (bPawn) {
                    int chB = bRsk->spine[2] >= 0 ? bRsk->spine[2]
                            : (bRsk->spine[1] >= 0 ? bRsk->spine[1] : bRsk->spine[0]);
                    int sh[2] = { bRsk->arm[0].shoulder, bRsk->arm[1].shoulder };
                    int elb[2] = { bRsk->arm[0].elbow, bRsk->arm[1].elbow };
                    int ha[2] = { bRsk->arm[0].hand, bRsk->arm[1].hand };
                    int th[2] = { bRsk->leg[0].thigh, bRsk->leg[1].thigh };
                    int kn[2] = { bRsk->leg[0].knee, bRsk->leg[1].knee };
                    int ak[2] = { bRsk->leg[0].ankle, bRsk->leg[1].ankle };
                    int toe[2] = { bRsk->leg[0].toes, bRsk->leg[1].toes };
                    UpdateBossHitCapsules((uintptr_t)comp, bPawn, curRa, curRn, bRsk->head, bRsk->hips, chB,
                                          sh, elb, ha, th, kn, ak, toe, false);
                }
            }
        }
        // Remote Bruticus attack visuals (FlamethrowerTorch_FX & procedural rotor shield spin) on MP clients
        if (canCache && BossModeIsMatchActive() && !BossModeLocalIsBoss()) {
            const RemoteSkel* bRsk = ResolveRemoteSkel(curMeshC);
            if (bRsk && bRsk->isBruticus) {
                bool rFlame = false, rShield = false;
                uint8_t rKick = 0;
                if (BossModeGetRemoteAttackState(rFlame, rShield, rKick)) {
                    static bool s_prevRFlame = false, s_prevRShield = false;
                    // Publish remote Bruticus right-arm flamethrower muzzle origin & direction for 3D volumetric FX fallback
                    if (rFlame && bRsk->arm[1].hand >= 0 && bRsk->arm[1].hand < curRn && g_off.l2w > 0) {
                        float fl2w[16] = {};
                        if (ReadMem((uintptr_t)comp + g_off.l2w, fl2w, sizeof fl2w)) {
                            Vec3 rx = V3(fl2w), ry = V3(fl2w + 4), rz = V3(fl2w + 8);
                            float sc = Len(rx);
                            if (sc > 1e-4f) {
                                Mat3 cfRot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
                                Vec3 cfPos = V3(fl2w + 12);
                                int bi = (bRsk->arm[1].weapon >= 0 && bRsk->arm[1].weapon < curRn)
                                    ? bRsk->arm[1].weapon : bRsk->arm[1].hand;
                                Vec3 hpC = V3(curRa + bi * 8 + 4);
                                Vec3 hpW = Add(cfPos, Scl(Mul(cfRot, hpC), sc));
                                Vec3 elW = (bRsk->arm[1].elbow >= 0 && bRsk->arm[1].elbow < curRn)
                                    ? Add(cfPos, Scl(Mul(cfRot, V3(curRa + bRsk->arm[1].elbow * 8 + 4)), sc))
                                    : Add(hpW, Scl(cfRot.col(0), -50.0f));
                                Vec3 dirW = Nrm(Sub(hpW, elW));
                                Vec3 muzzleW = Add(hpW, Scl(dirW, 55.0f));
                                memcpy(g_remBrutFlameOrg, &muzzleW.x, 12);
                                memcpy(g_remBrutFlameDir, &dirW.x, 12);
                                g_remBrutFlameTick = GetTickCount();
                            }
                        }
                    }
                    // Safe bone-only procedural Vortex rotor shield spin in curRa (no UE3 ProcessEvent / Attachments deref inside HookCompose)
                    int spunBlades = 0;
                    if (rShield && bRsk->brutHasBlades && bRsk->brutRotorBone >= 0 && bRsk->brutRotorBone < curRn &&
                        bRsk->brutBlades[0] < curRn && bRsk->brutBlades[1] < curRn &&
                        bRsk->brutBlades[2] < curRn && bRsk->brutBlades[3] < curRn &&
                        bRsk->arm[0].elbow >= 0 && bRsk->arm[0].elbow < curRn &&
                        bRsk->arm[0].hand >= 0 && bRsk->arm[0].hand < curRn) {
                        static float s_remRotorAng = 0.0f;
                        static DWORD s_remRotorTick = 0;
                        DWORD nowR = GetTickCount();
                        float dtR = s_remRotorTick ? fminf(fmaxf((float)(nowR - s_remRotorTick) * 0.001f, 0.001f), 0.05f) : 0.016f;
                        s_remRotorTick = nowR;
                        s_remRotorAng += dtR * 22.0f;
                        if (s_remRotorAng > 6.2831853f) s_remRotorAng -= 6.2831853f;
                        Vec3 foreP = V3(curRa + bRsk->arm[0].elbow * 8 + 4);
                        Vec3 handP = V3(curRa + bRsk->arm[0].hand * 8 + 4);
                        Vec3 foreVec = Sub(handP, foreP);
                        Vec3 foreDir = Len(foreVec) > 1.0f ? Nrm(foreVec) : Vec3{ 1.0f, 0.0f, 0.0f };
                        const float fScale = (bRsk->arm[0].l2Ref > 1.0f) ? fminf(fmaxf(Len(foreVec) / bRsk->arm[0].l2Ref, 0.35f), 2.0f) : 1.0f;
                        Mat3 rR = BoneRot(curRa + bRsk->brutRotorBone * 8);
                        Vec3 hubX = rR.col(0);
                        Vec3 outProj = Sub(hubX, Scl(foreDir, Dot(hubX, foreDir)));
                        hubX = (Len(outProj) > 0.15f) ? Nrm(outProj) : Nrm(Cross(foreDir, Vec3{ 0.0f, 0.0f, 1.0f }));
                        Vec3 hubY = Nrm(Cross(foreDir, hubX));
                        Vec3 hubZ = Nrm(Cross(hubX, hubY));
                        float ca = cosf(s_remRotorAng), sa = sinf(s_remRotorAng);
                        Mat3 spinHubR = FromCols(hubX, Add(Scl(hubY, ca), Scl(hubZ, sa)), Sub(Scl(hubZ, ca), Scl(hubY, sa)));
                        Vec3 hubP = Add(Add(foreP, Scl(foreVec, 0.54f)), Scl(hubX, 46.0f * fScale));
                        for (int k = 0; k < 4; ++k) {
                            int bi = bRsk->brutBlades[k];
                            Mat3 bR = Mul(spinHubR, bRsk->brutBladeInHubR[k]);
                            Vec3 bP = Add(hubP, Scl(Mul(spinHubR, bRsk->brutBladeInHubP[k]), fScale));
                            float* bb = curRa + bi * 8;
                            SetBoneRot(bb, bR);
                            bb[4] = bP.x; bb[5] = bP.y; bb[6] = bP.z;
                            bb[7] = fScale;
                        }
                        spunBlades = 4;
                        if (g_off.l2w > 0) {
                            float sl2w[16] = {};
                            if (ReadMem((uintptr_t)comp + g_off.l2w, sl2w, sizeof sl2w)) {
                                Vec3 rx = V3(sl2w), ry = V3(sl2w + 4), rz = V3(sl2w + 8);
                                float sc = Len(rx);
                                if (sc > 1e-4f) {
                                    Mat3 cfRot = FromCols(Nrm(rx), Nrm(ry), Nrm(rz));
                                    Vec3 hubW = Add(V3(sl2w + 12), Scl(Mul(cfRot, hubP), sc));
                                    Vec3 dirW = Nrm(Mul(cfRot, hubX));
                                    memcpy(g_remBrutShieldOrg, &hubW.x, 12);
                                    memcpy(g_remBrutShieldDir, &dirW.x, 12);
                                    g_remBrutShieldTick = nowR;
                                }
                            }
                        }
                    }
                    if (rFlame != s_prevRFlame || rShield != s_prevRShield) {
                        s_prevRFlame = rFlame;
                        s_prevRShield = rShield;
                        Log("body: remote Bruticus FX flame=%d shield=%d(blades=%d)",
                            rFlame ? 1 : 0, rShield ? 1 : 0, spunBlades);
                    }
                }
            }
        }
        if (canCache && (s_frameCache.find((uintptr_t)comp) != s_frameCache.end() || s_frameCache.size() < 32)) {
            auto& ent = s_frameCache[(uintptr_t)comp];
            ent.lastFrame = gf;
            ent.n = curRn;
            ent.mesh = curMeshC;
            ent.lastTick = nowPrune;
            memcpy(ent.frozen, curRa, (size_t)curRn * 8u * sizeof(float));
        }
        return;
    }
    uintptr_t mesh = ReadU32((uintptr_t)comp + g_off.skelMesh);
    if (!mesh || !ResolveSkeleton(mesh)) return;
    if (g_sk.isBruticus || g_sk.isGrimlock) CacheGiantKickNotifies((uintptr_t)comp);
    robotMesh = mesh;
    float* a = (float*)ReadU32((uintptr_t)comp + g_off.spaceBases);
    int n = (int)ReadU32((uintptr_t)comp + g_off.spaceBases + 4);
    if (!a || n != g_sk.n) return;
    NoteHead((uintptr_t)comp, a, n);
    if ((g_dbgVrik3P > 0 || !VRIsRunning()) && NetRemoteIkSimMode() > 0) {
        uintptr_t simPawn = CameraFirstPersonPawn();
        if (!simPawn) simPawn = CameraPlayerPawn();
        if (simPawn && !CameraSceneOn()) {
            const RemoteSkel* rsk = ResolveRemoteSkel(mesh);
            if (rsk && rsk->n == n) {
                VrNetPosePkt simPkt = BuildSimRemotePose(simPawn, NetRemoteIkSimMode());
                ApplyRemoteVRIK((uintptr_t)comp, a, n, *rsk, simPkt, true);
                ClearAnisoArmState();
                return;
            }
        }
    }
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
    const bool localGrabbed = BossModeLocalIsGrabbedHunter(nullptr);
    if (!CameraFirstPersonPawn() || CameraCutsceneGlideOutside() || CameraTransform3POutside()) {
        g_rawComposeComp = 0;
        g_vrIkAppliedTick.store(0u, std::memory_order_relaxed);
        if (CameraSceneOn() && !CameraSceneHandsOn()) s_cutArmExit.wasNativeCut = true;
        ShowFreeArm(0, 0, 1, false, false);
        SetEmptyHandWeaponHidden(0, false);
        UpdateBruticusShield(ObjOuter((uintptr_t)comp), false);
        if (localGrabbed) {
            const RemoteSkel* lRsk = ResolveRemoteSkel(mesh);
            if (lRsk && lRsk->n == n) {
                static uintptr_t s_lastLocalStruggleComp = 0;
                if (s_lastLocalStruggleComp != (uintptr_t)comp) {
                    s_lastLocalStruggleComp = (uintptr_t)comp;
                    Log("body: applying local grabbed struggle pose on 3P comp %08X", (unsigned)(uintptr_t)comp);
                }
                ApplyGrabbedStrugglePose((uintptr_t)comp, a, n, *lRsk, false);
            }
        }
        if (g_sk.isBruticus) ApplyBruticusArmorPlates((uintptr_t)comp, mesh, a, n);
        ClearAnisoArmState();
        return;
    }
    // Keep USkeletalMeshComponent updating every tick even if crouched looking straight up!
    {
        static int s_updNotRenOff = -2;
        static uint32_t s_updNotRenMask = 0;
        if (s_updNotRenOff == -2) s_updNotRenOff = PropOffset("Engine.SkeletalMeshComponent.bUpdateSkelWhenNotRendered", &s_updNotRenMask);
        if (s_updNotRenOff > 0 && s_updNotRenMask) {
            bool okU = false;
            uint32_t uv = ReadU32((uintptr_t)comp + s_updNotRenOff, &okU);
            if (okU && !(uv & s_updNotRenMask)) *(volatile uint32_t*)((uintptr_t)comp + s_updNotRenOff) = uv | s_updNotRenMask;
        }
    }
    if (n <= kMaxBones) {
        memcpy(g_rawComposeBases, a, (size_t)n * 8 * sizeof(float));
        g_rawComposeComp = (uintptr_t)comp;
        g_rawComposeMesh = mesh;
        g_rawComposeN = n;
        g_rawComposeTick = GetTickCount();
        static int s_rcAamOff = -2, s_rcCurOff = -1;
        if (s_rcAamOff == -2) {
            s_rcAamOff = PropOffset("TransGame.TnRobotForm._ArmAttachmentManager");
            s_rcCurOff = PropOffset("TransGame.TnArmAttachmentManager._CurrentWeapon");
        }
        uintptr_t rcForm = ObjOuter((uintptr_t)comp);
        uintptr_t rcAam = (s_rcAamOff > 0 && rcForm) ? ReadU32(rcForm + s_rcAamOff) : 0;
        g_rawComposeWeapon = (rcAam && s_rcCurOff > 0) ? ReadU32(rcAam + s_rcCurOff) : 0;
    } else {
        g_rawComposeComp = 0;
        g_rawComposeWeapon = 0;
    }
    RunRobotVRIK((uintptr_t)comp, a, n, false);
    if (localGrabbed) {
        const RemoteSkel* lRsk = ResolveRemoteSkel(mesh);
        if (lRsk && lRsk->n == n) {
            ApplyGrabbedStrugglePose((uintptr_t)comp, a, n, *lRsk, (g_dbgVrik3P == 0));
        }
    }
}
}

void BodyDebugGunSkel(uintptr_t weapon) { GunSkelLog(weapon); }

void BodyRegisterArmorChunk(uintptr_t actor, uintptr_t skelComp, int plateIdx, int tier, uint32_t propId)
{
    if (!actor) return;
    int slot = -1, empty = -1, oldest = 0, liveCount = 0;
    for (int i = 0; i < kMaxArmorChunks; ++i) {
        if (g_armorChunks[i].actor && !IsLiveObject(g_armorChunks[i].actor)) g_armorChunks[i] = {};
        if (g_armorChunks[i].actor == actor || (propId && g_armorChunks[i].propId == propId)) { slot = i; break; }
        if (!g_armorChunks[i].actor) {
            if (empty < 0) empty = i;
        } else {
            ++liveCount;
            if (g_armorChunks[i].spawnAt < g_armorChunks[oldest].spawnAt || !g_armorChunks[oldest].actor) oldest = i;
        }
    }
    if (slot < 0) {
        if (liveCount >= (kMaxArmorChunks - 2) || empty < 0) {
            slot = oldest;
            HideArmorChunkSlot(g_armorChunks[slot]);
            if (g_armorChunks[slot].actor && IsLiveObject(g_armorChunks[slot].actor)) {
                EngineDestroyActor(g_armorChunks[slot].actor);
            }
        } else {
            slot = empty;
        }
    }
    g_armorChunks[slot] = { actor, skelComp, plateIdx, tier, propId, GetTickCount(), false, false };
    if (skelComp && IsLiveObject(skelComp)) {
        static int oNeedRe = -2, oUpdNotRen = -2;
        static uint32_t mNeedRe = 0, mUpdNotRen = 0;
        if (oNeedRe == -2) {
            oNeedRe = PropOffset("Engine.ActorComponent.bNeedsReattach", &mNeedRe);
            oUpdNotRen = PropOffset("Engine.SkeletalMeshComponent.bUpdateSkelWhenNotRendered", &mUpdNotRen);
        }
        if (oUpdNotRen >= 0 && mUpdNotRen) {
            uint32_t w = ReadU32(skelComp + oUpdNotRen);
            *(volatile uint32_t*)(skelComp + oUpdNotRen) = w | mUpdNotRen;
        }
        SafeMarkNeedsUpdateTransform(skelComp);
        SafeMarkNeedsReattach(skelComp, oNeedRe, mNeedRe);
        if (g_off.ready) {
            uintptr_t cMesh = ReadU32(skelComp + g_off.skelMesh);
            float* ca = (float*)ReadU32(skelComp + g_off.spaceBases);
            int cn = (int)ReadU32(skelComp + g_off.spaceBases + 4);
            if (cMesh && IsLiveObject(cMesh) && ca && cn > 0 && cn <= kMaxBones) {
                ApplyArmorChunkPose(g_armorChunks[slot], cMesh, ca, cn);
            }
        }
    }
}

void BodyPruneArmorChunks()
{
    const DWORD now = GetTickCount();
    const uintptr_t held0 = PullHeldActor(0);
    const uintptr_t held1 = PullHeldActor(1);
    for (int i = 0; i < kMaxArmorChunks; ++i) {
        auto& ch = g_armorChunks[i];
        if (!ch.actor) continue;
        if (!IsLiveObject(ch.actor)) {
            ch = {};
            continue;
        }
        if (ch.actor == held0 || ch.actor == held1) {
            ch.spawnAt = now; // Never expire while Bruticus is holding it!
        } else if ((now - ch.spawnAt) >= 45000u) {
            HideArmorChunkSlot(ch);
            EngineDestroyActor(ch.actor);
            ch = {};
            continue;
        }
        // Maintain skeletal armor plate isolation on game thread so UE3 UpdateSkelPose can NEVER revert it to T-pose
        if (ch.skelComp && IsLiveObject(ch.skelComp) && g_off.ready) {
            uintptr_t cMesh = ReadU32(ch.skelComp + g_off.skelMesh);
            float* ca = (float*)ReadU32(ch.skelComp + g_off.spaceBases);
            int cn = (int)ReadU32(ch.skelComp + g_off.spaceBases + 4);
            if (cMesh && ca && cn > 0 && cn <= kMaxBones) {
                bool needsApply = !ch.poseLocked;
                if (!needsApply) {
                    const BrutArmorMap* m = ResolveBrutArmorMap(cMesh, cn);
                    if (m) {
                        for (int bi = 0; bi < cn; ++bi) {
                            if (m->plateIdx[bi] != ch.plateIdx && ca[bi * 8 + 7] > 0.01f) {
                                needsApply = true;
                                break;
                            }
                        }
                    }
                }
                if (needsApply) {
                    ApplyArmorChunkPose(ch, cMesh, ca, cn);
                }
            }
        }
    }
}

bool BodyGetRemoteBruticusFlamePose(float outOrigin[3], float outDir[3])
{
    if (!BossModeIsMatchActive() || BossModeLocalIsBoss()) return false;
    if (BossModeGetRemoteFlameRay(outOrigin, outDir)) return true;
    if (!g_remBrutFlameTick || (GetTickCount() - g_remBrutFlameTick) > 350u) return false;
    bool rFlame = false, rShield = false; uint8_t rKick = 0;
    if (!BossModeGetRemoteAttackState(rFlame, rShield, rKick) || !rFlame) return false;
    if (outOrigin) memcpy(outOrigin, g_remBrutFlameOrg, 12);
    if (outDir) memcpy(outDir, g_remBrutFlameDir, 12);
    return true;
}

bool BodyGetRemoteBruticusShieldPose(float outOrigin[3], float outDir[3])
{
    if (!BossModeIsMatchActive() || BossModeLocalIsBoss()) return false;
    if (!g_remBrutShieldTick || (GetTickCount() - g_remBrutShieldTick) > 350u) return false;
    bool rFlame = false, rShield = false; uint8_t rKick = 0;
    if (!BossModeGetRemoteAttackState(rFlame, rShield, rKick) || !rShield) return false;
    if (outOrigin) memcpy(outOrigin, g_remBrutShieldOrg, 12);
    if (outDir) memcpy(outDir, g_remBrutShieldDir, 12);
    return true;
}

void BodyTriggerRemoteBruticusKickFX(uintptr_t bossPawn)
{
    if (!bossPawn || !IsLiveObject(bossPawn) || EngineInServerTravel()) return;
    uintptr_t comp = 0, slot = 0;
    if (!EngineFindPawnAnimSlot(bossPawn, comp, slot) || !comp || !slot) return;
    if (g_brutKickNotifyComp != comp || g_brutKickNotifyN <= 0) {
        static int animSetsOff = -2, seqsOff = -1, seqNameOff = -1, notifiesOff = -1, notifyObjOff = -1, notifyTimeOff = -1, notifySz = 0;
        if (animSetsOff == -2) {
            animSetsOff = PropOffset("Engine.SkeletalMeshComponent.AnimSets");
            seqsOff = PropOffset("Engine.AnimSet.Sequences");
            seqNameOff = PropOffset("Engine.AnimSequence.SequenceName");
            notifiesOff = PropOffset("Engine.AnimSequence.Notifies");
            notifyObjOff = PropOffset("Engine.AnimSequence.AnimNotifyEvent.Notify");
            notifyTimeOff = PropOffset("Engine.AnimSequence.AnimNotifyEvent.Time");
            uintptr_t ns = FindObject("Engine.AnimSequence.AnimNotifyEvent");
            notifySz = ns ? (int)(ReadU32(ns + 0x34) & 0xFFFF) : 0;
        }
        g_brutKickNotifyComp = comp;
        g_brutKickNotifyN = 0;
        g_brutKickAnimSeq = 0;
        if (animSetsOff > 0 && seqsOff > 0 && seqNameOff > 0 && notifiesOff > 0 && notifyObjOff >= 0 && notifySz >= 8 && notifySz <= 128) {
            uintptr_t asData = ReadU32(comp + animSetsOff);
            uint32_t asNum = ReadU32(comp + animSetsOff + 4);
            for (uint32_t si = 0; asData >= 0x10000 && si < asNum && si < 32 && g_brutKickNotifyN == 0; ++si) {
                uintptr_t aset = ReadU32(asData + si * 4);
                if (!aset || !IsLiveObject(aset)) continue;
                uintptr_t sqData = ReadU32(aset + seqsOff);
                uint32_t sqNum = ReadU32(aset + seqsOff + 4);
                for (uint32_t qi = 0; sqData >= 0x10000 && qi < sqNum && qi < 512; ++qi) {
                    uintptr_t seq = ReadU32(sqData + qi * 4);
                    if (!seq || !IsLiveObject(seq)) continue;
                    char sn[96] = "";
                    if (!FNameStr(ReadU32(seq + seqNameOff), sn, sizeof sn)) continue;
                    if (!ContainsCI(sn, "Stomp") && !ContainsCI(sn, "Combo3")) continue;
                    uintptr_t nData = ReadU32(seq + notifiesOff);
                    uint32_t nNum = ReadU32(seq + notifiesOff + 4);
                    for (uint32_t ni = 0; nData >= 0x10000 && ni < nNum && ni < 32 && g_brutKickNotifyN < 12; ++ni) {
                        uintptr_t ev = nData + ni * notifySz;
                        uintptr_t nObj = ReadU32(ev + notifyObjOff);
                        if (!nObj || !IsLiveObject(nObj)) continue;
                        char nCls[48] = "";
                        ObjName(ObjClass(nObj), nCls, sizeof nCls);
                        if (!strstr(nCls, "PlayEffect") && !strstr(nCls, "Sound") && !strstr(nCls, "Camera")) continue;
                        float nt = 0.0f;
                        if (notifyTimeOff >= 0) ReadMem(ev + notifyTimeOff, &nt, 4);
                        g_brutKickNotifies[g_brutKickNotifyN++] = { nObj, nt, nt < 0.25f, "" };
                        strncpy_s(g_brutKickNotifies[g_brutKickNotifyN - 1].clsName, nCls, _TRUNCATE);
                        g_brutKickAnimSeq = seq;
                    }
                    if (g_brutKickNotifyN > 0) break;
                }
            }
        }
    }
    InvokeBrutKickNotifies(comp, slot, true);
}

static uintptr_t s_fcFlushCache[32] = {};
static int s_fcFlushN = 0;
static uintptr_t s_fcWepRoots[16] = {};
static int s_fcWepRootN = 0;
static uintptr_t s_fcComp = 0, s_fcWep = 0, s_fcBrutWep = 0, s_fcForm = 0;
static DWORD s_fcAt = 0;

static void ResetDrawnPoseCache()
{
    s_fcComp = 0;
    s_fcWep = 0;
    s_fcBrutWep = 0;
    s_fcForm = 0;
    s_fcFlushN = 0;
    s_fcWepRootN = 0;
    s_fcAt = 0;
}

void BodyOnWorldUnload()
{
    RestoreWeaponMuzzleSockets();
    RestoreWeaponAttachedFX();
    ClearAnisoArmState();
    g_anisoAttN = 0;
    g_lastAnisoPlan = {};
    ResetCutArmExitState();
    ResetDrawnPoseCache();
    BodyClearArmorChunks(false);
    g_robotComp = 0;
    g_rawComposeComp = 0;
    g_rawComposeWeapon = 0;
    g_vehComp = 0;
    g_playerCharPkg = 0;
    g_isBruticus = false;
    g_isGrimlock = false;
    g_cachedFullBodyComp = 0;
    g_cachedFullBodySlot = 0;
    g_cachedBrutKickFName = 0;
    g_cachedGrimEquipSlot = 0;
    g_cachedGrimEquipFName = 0;
    g_brutKickNotifyComp = 0;
    g_brutKickNotifyN = 0;
    g_brutKickAnimSeq = 0;
    g_remBrutFlameTick = 0;
    g_remBrutShieldTick = 0;
    g_liveMuzzleOk.store(false, std::memory_order_release);
    g_managedFxN = 0;
    s_showFreeArmReset = true;
    AcquireSRWLockExclusive(&g_bossCapLock);
    g_bossCapCount = 0;
    g_bossCapPawn = 0;
    ReleaseSRWLockExclusive(&g_bossCapLock);
}

void BodyClearArmorChunks(bool destroyActors)
{
    for (int i = 0; i < kMaxArmorChunks; ++i) {
        if (g_armorChunks[i].actor && IsLiveObject(g_armorChunks[i].actor)) {
            HideArmorChunkSlot(g_armorChunks[i]);
            if (destroyActors) EngineDestroyActor(g_armorChunks[i].actor);
        }
        g_armorChunks[i] = {};
    }
    memset(g_brutZoneWorldOk, 0, sizeof(g_brutZoneWorldOk));
    g_brutCachedSkelMesh = 0;
}

bool BodyIsArmorChunkActor(uintptr_t actor)
{
    if (!actor) return false;
    for (const auto& ch : g_armorChunks) {
        if (ch.actor == actor) return IsLiveObject(actor);
    }
    return false;
}

uint32_t BodyArmorChunkPropId(uintptr_t actor)
{
    if (!actor) return 0;
    for (const auto& ch : g_armorChunks) {
        if (ch.actor == actor && IsLiveObject(actor)) return ch.propId;
    }
    return 0;
}

uintptr_t BodyFindArmorChunkByPropId(uint32_t propId)
{
    if (!propId) return 0;
    for (const auto& ch : g_armorChunks) {
        if (ch.propId == propId && ch.actor && IsLiveObject(ch.actor)) return ch.actor;
    }
    return 0;
}

bool BodyGetBruticusPlateWorldPos(int plateIdx, int tier, float outWorldPos[3], uintptr_t& outSkelMesh)
{
    outSkelMesh = g_brutCachedSkelMesh;
    if (plateIdx < 0 || plateIdx >= 7 || tier < 1 || tier > 3 || !outWorldPos) return false;
    if (!g_brutZoneWorldOk[plateIdx][tier - 1]) return false;
    outWorldPos[0] = g_brutZoneWorldPos[plateIdx][tier - 1][0];
    outWorldPos[1] = g_brutZoneWorldPos[plateIdx][tier - 1][1];
    outWorldPos[2] = g_brutZoneWorldPos[plateIdx][tier - 1][2];
    return true;
}

bool BodyExecutionAnimActive(uintptr_t pawn) { return ExecutionAnimActiveImpl(pawn); }
bool BodyIsStrictExecutionAnim(uintptr_t pawn) { ExecutionAnimActiveImpl(pawn); return g_execStrictCached; }
float BodyCurrentVRBodyYaw()
{
    if (GetTickCount() - g_vrBodyYawTick < 500u) return g_vrBodyYaw;
    float h = 0.0f;
    return CameraHeadYaw(&h) ? h : 0.0f;
}
void BodyTriggerSwordHitStop(float durationSec, float drag01) { TriggerSwordHitStopImpl(durationSec, drag01); }

// [VR] VehicleSeatOnMesh: the seat's move with the vehicle (world axes, uu) - camera.cpp adds it to the seat
bool BodyVehicleSeatShift(float out[3])
{
    if (GetTickCount() - g_seatShift.tick > 250) return false;
    memcpy(out, g_seatShift.shift, sizeof g_seatShift.shift);
    return true;
}

bool BodyVehicleSeatRot(float out[9])
{
    if (GetTickCount() - g_seatShift.rotTick > 250) return false;
    memcpy(out, g_seatShift.rot, sizeof g_seatShift.rot);
    return true;
}
// a vehicle's own seat when the ini has none for its form (forward, up, right uu from the pawn along its yaw): the
// Vortex helicopter's eyes sat behind its mast and over the rotor's disc (the pawn's place is behind the mast) - now
// over the nose's top, in front of the mast and well under the disc (MockXR: 250 forward / 88 up had a blade over the
// top third of a hover; at 300 / 70 a hover is clean, looking down shows the nose's tip, the blades pass only over
// the top of the view in fast flight, when the disc tips forward with the body, and a 30 cm lean back stays over the
// hull)
// Headset 2026-11-27 (the user liked Shockwave's jet view: "так было на всех самолетах, за исключением вертолетов по
// типу Вортекса и, может быть, за исключением Птеродактиля"): every flying form gets that canopy seat but the Vortex
// helicopter (its own, above) and Swoop's pterodactyl (the plain [VR] VehicleEyeForward / VehicleEyeHeight). The
// skeleton read last is used only while it is this vehicle's mesh (a jet right after the helicopter had the
// helicopter's seat until the new mesh was read); until then the character decides (TR_Vortex / TR_Swoop).
bool BodyVehicleSeatDefault(float v[3])
{
    const uintptr_t vc = g_vehComp;
    if (g_cfg.vehicleSeatOnMesh <= 0 || !vc) return false;
    char who[48];
    BodyCharacterName(who, sizeof who);
    const bool meshNow = g_vsk.n > 0 && g_vsk.mesh && ReadU32(vc + g_off.skelMesh) == g_vsk.mesh;
    const char* mn = meshNow ? g_vsk.meshName : "";
    int kind = 0;   // 0 none (the [VR] default eyes), 1 T-Rex, 2 helicopter, 3 pterodactyl (none), 4 jet
    if (WeaponsTRexForm() || strstr(mn, "GrimlockALT")) kind = 1;
    else if (meshNow ? (ContainsCI(mn, "Vortex") || ContainsCI(mn, "Heli")) : !_stricmp(who, "Vortex")) kind = 2;
    else if (ContainsCI(mn, "Swoolock") || ContainsCI(mn, "Swoop") || ContainsCI(mn, "Ptero") || !_stricmp(who, "Swoop")) kind = 3;
    else if (WeaponsFlyingForm()) kind = 4;
    static int s_kind = -1;
    static uintptr_t s_vc;
    if (kind != s_kind || vc != s_vc) {
        static const char* const kName[5] = { "none (the [VR] eyes)", "the T-Rex's", "the helicopter's 460 / 75",
                                              "the pterodactyl / Swoolock front brow", "the jet canopy 170 / 100" };
        Log("body: the vehicle's own seat: %s (mesh %s, character %s)", kName[kind], meshNow ? mn : "not read yet",
            who[0] ? who : "-");
        s_kind = kind;
        s_vc = vc;
    }
    if (kind == 1) {
        if (TRexEyeOffsetImpl(v)) return true;
        v[0] = 320.0f; v[1] = 390.0f; v[2] = 0.0f;
        return true;
    }
    if (kind == 3) {
        if (ContainsCI(mn, "Swoolock")) {
            // Swoolock: seat ahead & high clear of Swoop torso/wings and dangling Grimlock below
            v[0] = 300.0f; v[1] = 175.0f; v[2] = 0.0f;
            return true;
        }
        return false;
    }
    static const float kSeat[5][2] = { { 0, 0 }, { 320.0f, 390.0f }, { 460.0f, 75.0f }, { 0, 0 }, { 170.0f, 100.0f } };
    if (kind == 0) return false;
    v[0] = kSeat[kind][0]; v[1] = kSeat[kind][1]; v[2] = 0.0f;
    return true;
}

// The walk check (user, 2026-11-15: "pushing the stick, the hands are a little ahead of the controllers and the body
// goes ahead of you - forward, back, left and right alike"; MockXR shows none): at each pair's draw, after the eyes'
// late latch, the drawn hands against the controllers as the player sees them (the eyes + the hand's offset from the
// head), in the controller's own axes - the same standing and walking if nothing trails. Logged while walking, 1 a
// second for the first 20 (then 1 in 30 s), and a standing line after each walk to compare with:
//   body: walk check walking: step <f r> cm | <foresight> | rhand <f r u> lhand <f r u> cm (controller axes) | ...
// debug `drawlog <s>`: each 2nd frame, the eyes, the robot's frame, its hands and the IK's grip targets against the
// pawn / the eyes, in the pawn's axes (cm: forward, right, up).
static bool s_walkCheckDone = false;
static void WalkCheck(const float* step, const float* eye, const float* hr, const float* hl, const float* lt, bool latched)
{
    DWORD now = GetTickCount();
    static DWORD movedAt, toldAt, standAt;
    static int lines;
    bool walking = step[0] * step[0] + step[1] * step[1] > 0.25f;   // (> 0.5 cm a frame)
    if (walking) movedAt = now;
    if (lines >= 60) { s_walkCheckDone = true; return; }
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

void BodyResetOnMeshLost()
{
    g_isBruticus = false;
    g_isGrimlock = false;
    g_sk.mesh = 0;
    g_sk.n = 0;
    g_sk.isBruticus = false;
    g_sk.isGrimlock = false;
    g_sk.isNpcAi = false;
    g_grimShieldOk = false;
    g_grimShieldComp = 0;
    g_duelShieldComp = 0;
    g_duelShieldShrink = false;
    g_cachedFullBodyComp = 0;
    g_cachedFullBodySlot = 0;
    g_brutKickNotifyComp = 0;
    g_brutKickNotifyN = 0;
    g_brutKickAnimSeq = 0;
    g_wepSlotComp = 0;
    g_wepSlotObj = 0;
    g_rawComposeComp = 0;
    g_rawComposeMesh = 0;
    g_rawComposeWeapon = 0;
    g_rawComposeN = 0;
    g_drawnFrame.ok = false;
    g_lastAnisoPlan = {};
    ResetCutArmExitState();
    ResetDrawnPoseCache();
}

static uintptr_t ExeImageHi()
{
    static uintptr_t s_hi = 0;
    if (!s_hi && g_exe) {
        auto* dos = (const IMAGE_DOS_HEADER*)g_exe;
        auto* nt = (const IMAGE_NT_HEADERS32*)(g_exe + dos->e_lfanew);
        s_hi = (uintptr_t)g_exe + nt->OptionalHeader.SizeOfImage;
    }
    return s_hi;
}

static bool FlushSkelMeshObject(uintptr_t skelComp)
{
    if (!g_exe || !IsComponentAttached(skelComp)) return false;
    const uintptr_t lo = (uintptr_t)g_exe, hi = ExeImageHi();
    uintptr_t meshObj = ReadU32(skelComp + 0x264);
    uintptr_t skelMesh = ReadU32(skelComp + 0x208);
    if (meshObj < 0x10000 || !skelMesh || !IsLiveObject(skelMesh)) return false;
    int lodNum = (int)ReadU32(skelMesh + 0x7C);
    if (lodNum <= 0 || lodNum > 16) return false;
    uintptr_t parentAnim = ReadU32(skelComp + 0x298);
    uintptr_t lodSrc = (parentAnim && IsLiveObject(parentAnim)) ? parentAnim : skelComp;
    int lod = (int)ReadU32(lodSrc + 0x320);
    if (lod < 0) lod = 0;
    if (lod >= lodNum) lod = lodNum - 1;
    uintptr_t vt = ReadU32(meshObj);
    uintptr_t fnAddr = (vt >= 0x10000) ? ReadU32(vt + 0x10) : 0;
    if (fnAddr < lo || fnAddr >= hi) return false;
    __try {
        typedef void(__thiscall* PFN_MeshObjUpdate)(void* meshObj, int lodIdx, void* comp, void* activeMorphs);
        ((PFN_MeshObjUpdate)fnAddr)((void*)meshObj, lod, (void*)skelComp, (void*)(skelComp + 0x2EC));
        static bool s_loggedOnce = false;
        if (!s_loggedOnce) {
            s_loggedOnce = true;
            Log("body: FlushSkelMeshObject active (GPU skinning matrix flush OK, lod=%d/%d)", lod, lodNum);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static bool s_faultLogged = false;
        if (!s_faultLogged) {
            s_faultLogged = true;
            Log("body: FlushSkelMeshObject FAULTED on %08X (fn=%08X)", (unsigned)skelComp, (unsigned)fnAddr);
        }
        return false;
    }
}

static void CallUpdateTransformSafe(uintptr_t utAddr, uintptr_t skelComp)
{
    __try {
        typedef void(__thiscall* PFN_UpdateTransform)(void* primComp);
        ((PFN_UpdateTransform)utAddr)((void*)skelComp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static bool CallUpdateAttachmentsSafe(uintptr_t uaAddr, uintptr_t skelComp)
{
    __try {
        typedef void(__thiscall* PFN_UpdateAtt)(void* compPtr, int bUsePostTransformUpdate);
        ((PFN_UpdateAtt)uaAddr)((void*)skelComp, 0);
        ((PFN_UpdateAtt)uaAddr)((void*)skelComp, 1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsSkelMeshCompFast(uintptr_t obj, uintptr_t smcCls)
{
    if (!obj || !smcCls || obj < 0x10000 || (obj & 3)) return false;
    static uintptr_t s_lastSmcCls = 0;
    static uintptr_t s_cidCls[0x2000] = {};
    static int8_t    s_cidIsSmc[0x2000] = {};
    if (s_lastSmcCls != smcCls) {
        memset(s_cidCls, 0, sizeof s_cidCls);
        s_lastSmcCls = smcCls;
    }
    uint16_t cid = (uint16_t)(*(const uint32_t*)(obj + 0x14) & 0x1FFFu);
    uintptr_t cls = ClassByIdFast(cid);
    if (!cls) return false;
    if (s_cidCls[cid] != cls) {
        s_cidIsSmc[cid] = IsA(obj, smcCls) ? 1 : 0;
        s_cidCls[cid] = cls;
    }
    return s_cidIsSmc[cid] == 1;
}

static void RefreshSkelAttachments(uintptr_t skelComp, uintptr_t rootComp, uintptr_t* visited, int& visitedN, int depth,
                                   uintptr_t uaAddr, uintptr_t utAddr, uintptr_t* flushed, int& flushedN)
{
    if (!skelComp || depth > 3 || visitedN >= 32 || !IsLiveObject(skelComp)) return;
    for (int i = 0; i < visitedN; ++i) if (visited[i] == skelComp) return;
    visited[visitedN++] = skelComp;
    if (!IsComponentAttached(skelComp)) return;   // Scene + bAttached must both be valid

    // Keep ParentToWorld (+0x150) synchronized with rootComp->LocalToWorld (+0x70) for a part that takes its transform
    // from the root as its anim parent (ParentAnimComponent == root AND bTransformFromAnimParent, +0x1F4 & 0x100) - what
    // the engine's own SetParentToWorld does. Both are needed: the flag is 1 by default on every SkeletalMeshComponent,
    // so the flag alone also matched socket-attached parts (Grimlock's sword and shield) and snapped them to the body's
    // centre (headset 2026-11-27).
    if (utAddr && rootComp && skelComp != rootComp && IsLiveObject(rootComp)) {
        uint32_t animFlags = ReadU32(skelComp + 0x1F4);
        uintptr_t parentAnim = ReadU32(skelComp + 0x298);
        if ((animFlags & 0x100u) && parentAnim == rootComp) {
            float l2wRoot[16] = {}, p2wCur[16] = {};
            if (ReadMem(rootComp + 0x70, l2wRoot, sizeof l2wRoot) && ReadMem(skelComp + 0x150, p2wCur, sizeof p2wCur)) {
                if (memcmp(l2wRoot, p2wCur, sizeof l2wRoot) != 0) {
                    WriteMemSafe(skelComp + 0x150, l2wRoot, sizeof l2wRoot);
                    CallUpdateTransformSafe(utAddr, skelComp);
                }
            }
            bool rootAlreadyFlushed = false;
            for (int fi = 0; fi < flushedN; ++fi) if (flushed[fi] == skelComp) { rootAlreadyFlushed = true; break; }
            if (!rootAlreadyFlushed && FlushSkelMeshObject(skelComp) && flushedN < 64) flushed[flushedN++] = skelComp;
        }
    }

    uintptr_t animSrc = ReadU32(skelComp + 0x298);
    if (!animSrc || !IsLiveObject(animSrc)) animSrc = skelComp;
    if (!ReadU32(animSrc + g_off.spaceBases) && !ReadU32(animSrc + kCompLocalAtoms)) return;

    static uintptr_t s_smcCls = FindObject("Engine.SkeletalMeshComponent");
    if (!s_smcCls || !IsLiveObject(s_smcCls)) s_smcCls = FindObject("Engine.SkeletalMeshComponent");
    static int s_absTOff = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", nullptr);
    static int s_absROff = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", nullptr);
    static uint32_t s_absTMask = 0, s_absRMask = 0;
    if (s_absTOff > 0 && !s_absTMask) PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &s_absTMask);
    if (s_absROff > 0 && !s_absRMask) PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &s_absRMask);

    uintptr_t attData = ReadU32(skelComp + 0x2F8);
    uint32_t attNum = ReadU32(skelComp + 0x2F8 + 4);
    uintptr_t children[32] = {};
    int nChildren = 0;
    const bool hasAtt = (attData >= 0x10000 && attNum > 0 && attNum <= 128);
    if (hasAtt) {
        for (uint32_t i = 0; i < attNum; ++i) {
            uintptr_t child = ReadU32(attData + i * 0x30);
            if (!IsComponentAttached(child)) continue;
            uint32_t fl = ReadU32(child + 0x38);
            bool skipAbs = (s_absTOff > 0 && s_absTMask && s_absROff > 0 && s_absRMask &&
                            ((ReadU32(child + s_absTOff) & s_absTMask) != 0) &&
                            ((ReadU32(child + s_absROff) & s_absRMask) != 0));
            if (!(fl & 0x02u) && !skipAbs) {
                SafeMarkNeedsUpdateTransform(child);
            }
            if (nChildren < 32 && IsSkelMeshCompFast(child, s_smcCls)) children[nChildren++] = child;
        }
    }
    if (hasAtt && uaAddr && IsComponentAttached(skelComp) && !CallUpdateAttachmentsSafe(uaAddr, skelComp)) {
        static bool s_uaFault = false;
        if (!s_uaFault) {
            s_uaFault = true;
            Log("body: UpdateAttachments(0/1) FAULTED on %08X", (unsigned)skelComp);
        }
    }
    for (int ci = 0; ci < nChildren; ++ci) {
        uintptr_t ch = children[ci];
        uintptr_t pa = ReadU32(ch + 0x298);
        if (pa == rootComp || pa == skelComp) {
            bool alreadyFlushed = false;
            for (int fi = 0; fi < flushedN; ++fi) {
                if (flushed[fi] == ch) { alreadyFlushed = true; break; }
            }
            if (!alreadyFlushed) {
                FlushSkelMeshObject(ch);
                if (flushedN < 64) flushed[flushedN++] = ch;
            }
        }
        RefreshSkelAttachments(ch, rootComp, visited, visitedN, depth + 1, uaAddr, utAddr, flushed, flushedN);
    }
}

// Re-solve FULL VRIK skeleton right before viewport draw against final Frame N eyes/capsule/hands,
// then flush GPU skinning buffers & bone attachments so eyes, hands, gun, torso, and legs have ZERO 1-frame lag!
void BodyRefreshDrawnPose(uintptr_t pawn)
{
    if (!g_cfg.handIK || !pawn || !IsLiveObject(pawn) || !g_off.ready) return;
    if ((CameraSceneOn() && !CameraSceneHandsOn()) || (CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive()) || CameraSpecialMove() || BodyExecutionAnimActive(pawn) || !WeaponsRobotForm() || WeaponsTransforming() || WeaponsMountedTurret(pawn))
        return;
    uintptr_t comp = g_robotComp;
    if (!comp || comp != g_rawComposeComp || !IsComponentAttached(comp)) return;
    if (g_rawComposeMesh != g_sk.mesh || g_rawComposeN <= 0 || g_rawComposeN != g_sk.n || g_rawComposeN > kMaxBones)
        return;
    if (GetTickCount() - g_rawComposeTick > 150 && !CameraHeldPair()) return;

    float* a = (float*)ReadU32(comp + g_off.spaceBases);
    int n = (int)ReadU32(comp + g_off.spaceBases + 4);
    if (!a || (uintptr_t)a < 0x10000u || n != g_rawComposeN) return;

    static int oSmcResolved = 0;
    static uintptr_t s_smcCls = 0;
    static int s_hidOff = -1, s_meshAttOff = -1, s_aamOff = -1, s_curWepOff = -1, s_handOff = -1;
    static int s_rAttOff = -1, s_lAttOff = -1, s_attMeshesOff = -1, s_pawnWepOff = -1;
    static uint32_t s_hidMask = 0;
    if (!oSmcResolved) {
        oSmcResolved = 1;
        s_smcCls = FindObject("Engine.SkeletalMeshComponent");
        s_hidOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &s_hidMask);
        s_meshAttOff = PropOffset("TransGame.TnTransformerForm._MeshAttachments");
        s_aamOff = PropOffset("TransGame.TnRobotForm._ArmAttachmentManager");
        s_curWepOff = PropOffset("TransGame.TnArmAttachmentManager._CurrentWeapon");
        s_handOff = PropOffset("TransGame.TnArmAttachmentManager._CurrentHandedness");
        s_rAttOff = PropOffset("TransGame.TnArmAttachmentManager._RightArmAttachments");
        s_lAttOff = PropOffset("TransGame.TnArmAttachmentManager._LeftArmAttachments");
        s_attMeshesOff = PropOffset("TransGame.TnArmAttachmentManager.TnArmAttachmentContainer.Meshes");
        s_pawnWepOff = PropOffset("Engine.Pawn.weapon");
    }

    // If WeaponsUpdate equipped an uncached weapon mid-frame AFTER HookCompose, keep its mesh hidden
    // for this single pre-compose draw frame and invalidate the flush cache so detached/old weapon comps are never touched!
    const uintptr_t form = ObjOuter(comp);
    if (!g_isBruticus && !(g_isGrimlock && !WeaponsTRexForm()) && form && IsLiveObject(form) && s_aamOff > 0 && s_curWepOff > 0) {
        uintptr_t raAam = ReadU32(form + s_aamOff);
        uintptr_t curAamWep = (raAam && IsLiveObject(raAam)) ? ReadU32(raAam + s_curWepOff) : 0;
        const bool hideEmptyNow = curAamWep && IsLiveObject(curAamWep) && VRRightEmpty() &&
                                  g_emptyPersisted.load(std::memory_order_relaxed) && !CameraGrappleActive();
        if (curAamWep != g_rawComposeWeapon || hideEmptyNow) {
            if (curAamWep != g_rawComposeWeapon) ResetDrawnPoseCache();
            if (curAamWep && IsLiveObject(curAamWep) && s_hidOff > 0 && s_hidMask) {
                uintptr_t hidComps[16] = {};
                int nhc = GunMeshComps(curAamWep, hidComps, 16);
                for (int hi = 0; hi < nhc; ++hi) {
                    if (hidComps[hi] && IsLiveObject(hidComps[hi])) {
                        uint32_t hv = ReadU32(hidComps[hi] + s_hidOff);
                        if (!(hv & s_hidMask)) *(volatile uint32_t*)(hidComps[hi] + s_hidOff) = hv | s_hidMask;
                    }
                }
                if (hideEmptyNow) SizeGun(curAamWep, 0.001f);
            }
        }
    }

    static bool s_loggedPausedIk = false;
    if (CameraHeldPair()) {
        if (!s_loggedPausedIk) {
            s_loggedPausedIk = true;
            Log("body: live paused VRIK active in menu (comp=%08X, n=%d)", (unsigned)comp, n);
        }
    } else {
        s_loggedPausedIk = false;
    }

    memcpy(a, g_rawComposeBases, (size_t)n * 8 * sizeof(float));
    RunRobotVRIK(comp, a, n, true);

    FlushSkelMeshObject(comp);
    if (!s_smcCls || !IsLiveObject(s_smcCls)) s_smcCls = FindObject("Engine.SkeletalMeshComponent");
    const uintptr_t brutWepRaw = ((g_isBruticus || g_isGrimlock) && s_pawnWepOff > 0) ? (uintptr_t)ReadU32(pawn + s_pawnWepOff) : 0;
    const uintptr_t brutWep = (brutWepRaw && IsLiveObject(brutWepRaw)) ? brutWepRaw : 0;
    const DWORD nowFc = GetTickCount();
    bool cacheHealthy = (s_fcComp == comp && s_fcWep == g_poseWeapon && s_fcBrutWep == brutWep && s_fcForm == form && (nowFc - s_fcAt) < 500u);
    if (cacheHealthy) {
        for (int wi = 0; wi < s_fcWepRootN; ++wi) {
            if (!IsComponentAttached(s_fcWepRoots[wi])) { cacheHealthy = false; break; }
        }
        for (int ci = 0; cacheHealthy && ci < s_fcFlushN; ++ci) {
            if (!IsComponentAttached(s_fcFlushCache[ci])) { cacheHealthy = false; break; }
        }
    }
    if (!cacheHealthy) {
        s_fcComp = comp;
        s_fcWep = g_poseWeapon;
        s_fcBrutWep = brutWep;
        s_fcForm = form;
        s_fcAt = nowFc;
        s_fcFlushN = 0;
        s_fcWepRootN = 0;
        uintptr_t seen[32] = { comp };
        int seenN = 1;
        auto addChild = [&](uintptr_t c) {
            if (!c || c == comp || seenN >= 32 || !IsComponentAttached(c) || !IsSkelMeshCompFast(c, s_smcCls)) return;
            for (int k = 0; k < seenN; ++k) if (seen[k] == c) return;
            if (ReadU32(c + 0x298) != comp) return;
            if (s_hidOff > 0 && s_hidMask && (ReadU32(c + s_hidOff) & s_hidMask)) return;
            seen[seenN++] = c;
            s_fcFlushCache[s_fcFlushN++] = c;
        };
        auto addWepMods = [&](uintptr_t w) {
            uintptr_t wc[16] = {}, mods[16] = {};
            int nwc = GunMeshComps(w, wc, 16);
            for (int i = 0; i < nwc; ++i) {
                addChild(wc[i]);
                if (IsComponentAttached(wc[i]) && s_fcWepRootN < 16) s_fcWepRoots[s_fcWepRootN++] = wc[i];
            }
            int nm = CollectWeaponModComps(w, mods, 16);
            for (int i = 0; i < nm; ++i) {
                if (mods[i] && IsComponentAttached(mods[i]) && IsSkelMeshCompFast(mods[i], s_smcCls) && s_fcFlushN < 32) {
                    bool dup = false;
                    for (int k = 0; k < s_fcFlushN; ++k) if (s_fcFlushCache[k] == mods[i]) { dup = true; break; }
                    if (!dup) s_fcFlushCache[s_fcFlushN++] = mods[i];
                }
            }
        };
        if (g_poseWeapon && IsLiveObject(g_poseWeapon)) addWepMods(g_poseWeapon);
        if (brutWep && brutWep != g_poseWeapon && IsLiveObject(brutWep)) addWepMods(brutWep);
        if (form && IsLiveObject(form)) {
            if (s_meshAttOff > 0) {
                uintptr_t arr = ReadU32(form + s_meshAttOff);
                uint32_t num = ReadU32(form + s_meshAttOff + 4);
                if (arr >= 0x10000 && num > 0 && num <= 64) {
                    for (uint32_t i = 0; i < num; ++i) addChild(ReadU32(arr + i * 4));
                }
            }
            uintptr_t aam = (s_aamOff > 0) ? ReadU32(form + s_aamOff) : 0;
            if (aam && IsLiveObject(aam) && s_attMeshesOff >= 0) {
                int sOffs[2] = { s_lAttOff, s_rAttOff };
                for (int so : sOffs) {
                    if (so <= 0) continue;
                    uintptr_t arr = ReadU32(aam + so + s_attMeshesOff);
                    uint32_t num = ReadU32(aam + so + s_attMeshesOff + 4);
                    if (arr >= 0x10000 && num > 0 && num <= 16) {
                        for (uint32_t i = 0; i < num; ++i) addChild(ReadU32(arr + i * 4));
                    }
                }
            }
        }
    }
    uintptr_t flushed[64] = { comp };
    int flushedN = 1;
    if (g_exe) {
        static int s_uaChecked = 0;
        static uintptr_t s_uaAddr = 0, s_utAddr = 0;
        if (!s_uaChecked) {
            s_uaChecked = 1;
            uintptr_t addr = (uintptr_t)g_exe + 0x197860;
            const uint8_t kSig[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0 };
            if (addr < ExeImageHi() && memcmp((const void*)addr, kSig, sizeof kSig) == 0) {
                s_uaAddr = addr;
                Log("body: UpdateAttachments prologue verified at %08X", (unsigned)s_uaAddr);
            } else {
                Log("body: UpdateAttachments prologue MISMATCH at %08X", (unsigned)addr);
            }
            uintptr_t ut = (uintptr_t)g_exe + 0x337770;
            const uint8_t kUtSig[6] = { 0x83, 0xEC, 0x1C, 0x56, 0x8B, 0xF1 };
            if (ut < ExeImageHi() && memcmp((const void*)ut, kUtSig, sizeof kUtSig) == 0) {
                s_utAddr = ut;
                Log("body: UpdateTransform prologue verified at %08X", (unsigned)s_utAddr);
            } else {
                Log("body: UpdateTransform prologue MISMATCH at %08X", (unsigned)ut);
            }
        }
        uintptr_t visited[32] = {};
        int visitedN = 0;
        RefreshSkelAttachments(comp, comp, visited, visitedN, 0, s_uaAddr, s_utAddr, flushed, flushedN);
        for (int wi = 0; wi < s_fcWepRootN; ++wi) {
            if (IsComponentAttached(s_fcWepRoots[wi])) {
                RefreshSkelAttachments(s_fcWepRoots[wi], comp, visited, visitedN, 0, s_uaAddr, s_utAddr, flushed, flushedN);
            }
        }
    }
    for (int ci = 0; ci < s_fcFlushN; ++ci) {
        uintptr_t fc = s_fcFlushCache[ci];
        if (!IsComponentAttached(fc)) continue;
        bool already = false;
        for (int fi = 0; fi < flushedN; ++fi) if (flushed[fi] == fc) { already = true; break; }
        if (already) continue;
        FlushSkelMeshObject(fc);
        if (flushedN < 64) flushed[flushedN++] = fc;
    }
}

void BodyDrawLog(const float eye[3], const float latch[3], bool latched, bool debug)
{
    if (!debug && s_walkCheckDone) return;
    static int l2wOff = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    uintptr_t comp = g_robotComp;
    uintptr_t fp = CameraFirstPersonPawn();
    float loc[3];
    int yaw;
    if (l2wOff <= 0 || !comp || !IsLiveObject(comp) || !fp || !IsLiveObject(fp)) return;
    uintptr_t form = ObjOuter(comp);
    if (!form || ObjOuter(form) != fp) return;
    if (!ReadPawnPlace(fp, loc, &yaw)) return;
    float m[16] = {};
    if (!ReadMem(comp + l2wOff, m, sizeof m)) return;
    uintptr_t aAddr = ReadU32(comp + g_off.spaceBases);
    int n = (int)ReadU32(comp + g_off.spaceBases + 4);
    if (aAddr < 0x10000 || n <= 0 || n > kMaxBones) aAddr = 0;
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
        float p[3];
        if (!aAddr || b < 0 || b >= n || !ReadMem(aAddr + (size_t)b * 32 + 16, p, 12)) return false;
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

static void BodyInstallHooks()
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

    static const uint8_t uSig[12] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x84, 0x00, 0x00, 0x00 };
    uint8_t* uFn = g_exe + kUpdateDynDataRTRva;
    if (!memcmp(uFn, uSig, sizeof uSig) &&
        MH_CreateHook(uFn, (void*)HookUpdateDynDataRT, (void**)&g_origUpdateDynDataRT) == MH_OK && MH_EnableHook(uFn) == MH_OK) {
        g_anisoHookOn = true;
        Log("body: anisotropic arm skin hook installed at %p", uFn);
    } else {
        Log("body: anisotropic arm skin hook NOT installed (sig mismatch at %p)", uFn);
    }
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

bool BodyVRBodyYaw(float* yawUU)
{
    if (GetTickCount() - g_vrBodyYawTick > 250) return false;
    *yawUU = g_vrBodyYaw;
    return true;
}

static float g_puppetHeadRot[9];
static bool g_puppetHeadRotOk;
static DWORD g_puppetHeadRotTick;

// the nearest of the player's puppets posed in the last 250 ms within maxDist of `at`: its head bone and mesh yaw;
// the chosen one's head is hidden from then on (while asked for)
bool BodyPuppetHead(const float at[3], float maxDist, float head[3], float* meshYaw, float eye[3], float face[3], bool claimForEyes)
{
    if (!g_puppetLockInit) return false;
    DWORD now = GetTickCount();
    float best = maxDist * maxDist;
    int bi = -1;
    EnterCriticalSection(&g_puppetLock);
    // Lock onto currently active player puppet while still fresh, alive, and within range
    if (g_puppetUsed) {
        for (int i = 0; i < kMaxPuppets; i++) {
            const Puppet& q = g_puppets[i];
            if (q.comp != g_puppetUsed || now - q.tick > 750) continue;
            if (!IsPlayerPuppet(q.comp)) break;
            float d2 = 0;
            for (int k = 0; k < 3; k++) d2 += (q.head[k] - at[k]) * (q.head[k] - at[k]);
            if (d2 < best) { best = d2; bi = i; }
            break;
        }
    }
    if (bi < 0 || g_puppets[bi].isVeh) {
        float bestPlayer = maxDist * maxDist, bestAny = maxDist * maxDist;
        float bestVehPlayer = maxDist * maxDist, bestVehAny = maxDist * maxDist;
        int biPlayer = -1, biAny = -1, biVehPlayer = -1, biVehAny = -1;
        for (int i = 0; i < kMaxPuppets; i++) {
            const Puppet& q = g_puppets[i];
            if (!q.comp || now - q.tick > 750 || !IsPlayerPuppet(q.comp)) continue;
            float d2 = 0;
            for (int k = 0; k < 3; k++) d2 += (q.head[k] - at[k]) * (q.head[k] - at[k]);
            if (!q.isVeh) {
                if (q.playerTag && d2 < bestPlayer) { bestPlayer = d2; biPlayer = i; }
                if (d2 < bestAny) { bestAny = d2; biAny = i; }
            } else {
                if (q.playerTag && d2 < bestVehPlayer) { bestVehPlayer = d2; biVehPlayer = i; }
                if (d2 < bestVehAny) { bestVehAny = d2; biVehAny = i; }
            }
        }
        if (biPlayer >= 0) { bi = biPlayer; best = bestPlayer; }
        else if (biAny >= 0) { bi = biAny; best = bestAny; }
        else if (bi < 0) {
            if (biVehPlayer >= 0) { bi = biVehPlayer; best = bestVehPlayer; }
            else if (biVehAny >= 0) { bi = biVehAny; best = bestVehAny; }
        }
    }
    if (bi >= 0) {
        memcpy(head, g_puppets[bi].head, 3 * sizeof(float));
        if (eye) memcpy(eye, g_puppets[bi].eye, 3 * sizeof(float));
        if (face) memcpy(face, g_puppets[bi].face, 3 * sizeof(float));
        *meshYaw = g_puppets[bi].yaw;
        if (claimForEyes) {
            g_puppetBoneYaw = g_puppets[bi].boneYaw;
            g_puppetBoneYawTick = now;
            g_puppetHeadRotOk = g_puppets[bi].headRotOk;
            if (g_puppetHeadRotOk) {
                memcpy(g_puppetHeadRot, g_puppets[bi].headRot, sizeof g_puppetHeadRot);
                g_puppetHeadRotTick = now;
            }
            if (g_puppetUsed != g_puppets[bi].comp) {
                char nm[120] = "?";
                ObjName(ObjOuter(g_puppets[bi].comp), nm, sizeof nm);
                Log("body: the eyes are in the cinematic puppet %s (%.0f from the game's camera)", nm, sqrtf(best));
            }
            g_puppetUsed = g_puppets[bi].comp;
            g_puppetUsedTick = now;
        }
    }
    LeaveCriticalSection(&g_puppetLock);
    return bi >= 0;
}

int BodyPlayerPuppetCount()
{
    if (!g_puppetLockInit) return 0;
    DWORD now = GetTickCount();
    int roboCnt = 0, vehCnt = 0;
    EnterCriticalSection(&g_puppetLock);
    for (int i = 0; i < kMaxPuppets; i++) {
        if (g_puppets[i].comp && now - g_puppets[i].tick <= 250 && IsPlayerPuppet(g_puppets[i].comp)) {
            if (g_puppets[i].isVeh) vehCnt++;
            else roboCnt++;
        }
    }
    LeaveCriticalSection(&g_puppetLock);
    return roboCnt > 0 ? roboCnt : vehCnt;
}

bool BodyDamagedPlayerPuppetActive()
{
    if (!g_puppetLockInit) return false;
    DWORD now = GetTickCount();
    bool found = false;
    EnterCriticalSection(&g_puppetLock);
    for (int i = 0; i < kMaxPuppets; i++) {
        if (g_puppets[i].comp && g_puppets[i].isDmg && now - g_puppets[i].tick <= 250 && IsPlayerPuppet(g_puppets[i].comp)) {
            found = true;
            break;
        }
    }
    LeaveCriticalSection(&g_puppetLock);
    return found;
}

void BodyClearPuppetUsed()
{
    g_puppetUsed = 0;
    g_puppetUsedTick = 0;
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

bool BodyHeadRot(float out[9])
{
    if (GetTickCount() - g_headTick > 250 || !g_headRotOk) return false;
    memcpy(out, g_headRot, sizeof g_headRot);
    return true;
}

bool BodyPuppetHeadRot(float out[9])
{
    if (GetTickCount() - g_puppetHeadRotTick > 250 || !g_puppetHeadRotOk) return false;
    memcpy(out, g_puppetHeadRot, sizeof g_puppetHeadRot);
    return true;
}

bool BodyRightHandFree() { return !g_rightGun && GetTickCount() - g_rightGunAt < 1000; }

bool BodyWeaponMuzzleOffset(float outRightUpFwdM[3])
{
    if (!outRightUpFwdM || !g_autoMuzzleValid.load(std::memory_order_acquire)) return false;
    outRightUpFwdM[0] = g_autoMuzzleR.load(std::memory_order_relaxed);
    outRightUpFwdM[1] = g_autoMuzzleU.load(std::memory_order_relaxed);
    outRightUpFwdM[2] = g_autoMuzzleF.load(std::memory_order_relaxed);
    return true;
}

bool BodyWeaponAutoForegrip(float outFg[3])
{
    if (!outFg || !g_autoMuzzleValid.load(std::memory_order_acquire)) return false;
    const float muzF = g_autoMuzzleF.load(std::memory_order_relaxed);
    if (muzF <= 0.22f) return false;
    const float reach = fminf(fmaxf(muzF * 0.52f, 0.18f), 0.34f);
    outFg[0] = -0.02f;
    outFg[1] = 0.0f;
    outFg[2] = -reach;
    return true;
}

bool BodyWeaponMuzzleWorld(float outWorld[3])
{
    if (!outWorld || !g_liveMuzzleOk.load(std::memory_order_acquire)) return false;
    if (GetTickCount() - g_liveMuzzleAt.load(std::memory_order_relaxed) > 150u) return false;
    outWorld[0] = g_liveMuzzleW[0].load(std::memory_order_relaxed);
    outWorld[1] = g_liveMuzzleW[1].load(std::memory_order_relaxed);
    outWorld[2] = g_liveMuzzleW[2].load(std::memory_order_relaxed);
    return true;
}

bool BodyWeaponMuzzleWorldTransform(float outPos[3], int outRot[3], float outAxes[9])
{
    if (!g_liveMuzzleOk.load(std::memory_order_acquire)) return false;
    if (GetTickCount() - g_liveMuzzleAt.load(std::memory_order_relaxed) > 150u) return false;
    if (outPos) {
        outPos[0] = g_liveMuzzleW[0].load(std::memory_order_relaxed);
        outPos[1] = g_liveMuzzleW[1].load(std::memory_order_relaxed);
        outPos[2] = g_liveMuzzleW[2].load(std::memory_order_relaxed);
    }
    if (outRot) {
        outRot[0] = g_liveMuzzleRot[0].load(std::memory_order_relaxed);
        outRot[1] = g_liveMuzzleRot[1].load(std::memory_order_relaxed);
        outRot[2] = g_liveMuzzleRot[2].load(std::memory_order_relaxed);
    }
    if (outAxes) {
        for (int i = 0; i < 9; ++i) outAxes[i] = g_liveMuzzleAxes[i].load(std::memory_order_relaxed);
    }
    return true;
}

bool BodyWeaponMuzzleInHand(float outHandLocal[3])
{
    if (!outHandLocal || !g_muzzleInHandOk.load(std::memory_order_acquire)) return false;
    outHandLocal[0] = g_muzzleInHand[0].load(std::memory_order_relaxed);
    outHandLocal[1] = g_muzzleInHand[1].load(std::memory_order_relaxed);
    outHandLocal[2] = g_muzzleInHand[2].load(std::memory_order_relaxed);
    return true;
}

void BodyWeaponAuditLog()
{
    float mw[3] = {};
    bool mwOk = BodyWeaponMuzzleWorld(mw);
    float relH[3] = {};
    bool rhOk = BodyWeaponMuzzleInHand(relH);
    float ws = fmaxf(CameraWorldScale(), 50.0f);
    Log("weaponaudit: cls='%s' side=%c sockOk=%d sock='%s' frozen=%d cX=[%.1f..%.1f]cm shift=(%.1f,%.1f,%.1f)cm muzInHand=(%.1f,%.1f,%.1f)cm (ok=%d) muzW=(%.1f,%.1f,%.1f) (ok=%d) hit=%.2fm",
        g_auditWepCls[0] ? g_auditWepCls : "none", g_auditSide ? 'R' : 'L', g_auditSockOk ? 1 : 0, g_auditSockName,
        g_auditFrozen ? 1 : 0, g_auditCMinXCm, g_auditCMaxXCm,
        g_auditShiftCm.x, g_auditShiftCm.y, g_auditShiftCm.z,
        relH[0] * 100.0f / ws, relH[1] * 100.0f / ws, relH[2] * 100.0f / ws, rhOk ? 1 : 0,
        mw[0], mw[1], mw[2], mwOk ? 1 : 0, CameraAimHitMeters());
}

void BodySetPredictedMuzzleWorld(const float pos[3], const float axes[9])
{
    if (!pos || !axes) return;
    Mat3 rm = { {
        { axes[0], axes[3], axes[6] },
        { axes[1], axes[4], axes[7] },
        { axes[2], axes[5], axes[8] }
    } };
    int r[3] = {};
    MatToRotator(rm, r[0], r[1], r[2]);
    for (int i = 0; i < 3; ++i) {
        g_liveMuzzleW[i].store(pos[i], std::memory_order_relaxed);
        g_liveMuzzleRot[i].store(r[i], std::memory_order_relaxed);
    }
    for (int i = 0; i < 9; ++i) g_liveMuzzleAxes[i].store(axes[i], std::memory_order_relaxed);
    g_liveMuzzleAt.store(GetTickCount(), std::memory_order_relaxed);
    g_liveMuzzleOk.store(true, std::memory_order_release);
}

bool BodyIsManagedWeaponFX(uintptr_t psc)
{
    if (!psc) return false;
    for (int i = 0; i < g_managedFxN; ++i) {
        if (g_managedFx[i].psc == psc) return true;
    }
    return false;
}
// (not posed for half a second - vehicle form, a scene, no body: the right hand)
int BodyGunSide() { return GetTickCount() - g_gunSideAt < 500 ? g_gunSideSeen : 1; }
bool BodyIsBruticus() { return g_isBruticus; }
bool BodyIsBruticusFiringFlame(float outOrigin[3], float outDir[3])
{
    if (!g_isBruticus) return false;
    DWORD tk = g_brutFlameActiveTick.load(std::memory_order_relaxed);
    if (!tk || (GetTickCount() - tk) > 250u) return false;
    if (outOrigin) { outOrigin[0] = g_brutFlameOrig[0]; outOrigin[1] = g_brutFlameOrig[1]; outOrigin[2] = g_brutFlameOrig[2]; }
    if (outDir)    { outDir[0]    = g_brutFlameDir[0];  outDir[1]    = g_brutFlameDir[1];  outDir[2]    = g_brutFlameDir[2]; }
    return true;
}
uint8_t BodyBruticusKickSeq() { return g_brutKickSeq.load(std::memory_order_relaxed); }
float BodyGunMorph() { return g_gunMorphLive.load(std::memory_order_relaxed); }
bool BodyIsGrimlock() { return g_isGrimlock; }
bool BodyNativeMeleeBusy(float& progress01)
{
    progress01 = 1.0f;
    if (!g_nativeMeleeActive.load(std::memory_order_relaxed)) return false;
    const DWORD at = g_nativeMeleeAt.load(std::memory_order_relaxed);
    const DWORD now = GetTickCount();
    if (!at || now - at >= 1800) return false;
    const DWORD est = std::max<DWORD>(g_nativeMeleeEst.load(std::memory_order_relaxed), 240UL);
    progress01 = std::min((float)(now - at) / (float)est, 0.96f);
    return true;
}
void BodyTriggerNativeKick() { InterlockedExchange(&g_nativeKickReq, 1); }
DWORD BodyGrimSlamImpactMs() { return g_grimSlamImpactMs ? g_grimSlamImpactMs : 500u; }
bool BodyTRexExecutionJawCam(float eyeW[3], float headRotW[9]) { return TRexExecutionJawCamImpl(eyeW, headRotW); }
void BodyDebugForceTRexJawCam(bool on)
{
    g_dbgForceTrexJawCam = on;
    Log("body: debug force T-Rex jaw cam %s", on ? "ON" : "OFF");
}
void BodyTriggerKickNotify(bool impact)
{
    if (impact) {
        // Trigger immediately on the game thread if already on it, else queue for next DispatchBruticusNativeAnim
        if (InvokeBrutKickNotifies(g_cachedFullBodyComp, g_cachedFullBodySlot, true) > 0) {
            if (g_isBruticus) g_brutKickSeq.fetch_add(1, std::memory_order_relaxed);
        } else {
            InterlockedExchange(&g_kickNotifyImpactReq, 1);
        }
    } else {
        InterlockedExchange(&g_kickNotifyStartReq, 1);
    }
}
void BodyDebugPlayAnim(const char* name)
{
    if (!name || !*name) return;
    std::lock_guard<std::mutex> lk(g_dbgPlayAnimMtx);
    g_dbgPlayAnimReq = name;
}
void BodyTickNativeAnims()
{
    DispatchBruticusNativeAnim(g_cachedFullBodyComp, g_cachedFullBodySlot, g_cachedBrutKickFName);
}
static float BodyScaleRatio() { float s = g_compScale; return (s > 0.5f && s < 10.0f) ? s : 1.0f; }

bool BodyGrimSwordBlade(float dir[3], float* lenUU)
{
    AcquireSRWLockShared(&g_weaponColLock);
    auto b = g_grimBlade;
    ReleaseSRWLockShared(&g_weaponColLock);
    if (!b.at || GetTickCount() - b.at > 300) return false;
    for (int k = 0; k < 3; k++) dir[k] = b.dir[k];
    if (lenUU) *lenUU = b.len;
    return true;
}

bool BodyWeaponCollider(WeaponCollider& out)
{
    AcquireSRWLockShared(&g_weaponColLock);
    WeaponCollider c = g_weaponCol;
    DWORD tk = g_weaponColTick;
    ReleaseSRWLockShared(&g_weaponColLock);
    if (!c.valid || GetTickCount() - tk > 350) { out = {}; return false; }
    out = c;
    return true;
}

bool BodyWristWatchFrame(int physHand, float axisW[3], float normW[3])
{
    if (physHand < 0 || physHand > 1) return false;
    AcquireSRWLockShared(&g_weaponColLock);
    Vec3 ax = g_wristAxisW[physHand];
    Vec3 nm = g_wristNormW[physHand];
    DWORD tk = g_wristFrameTick[physHand];
    ReleaseSRWLockShared(&g_weaponColLock);
    if (!tk || GetTickCount() - tk > 350) return false;
    if (Len(ax) < 0.5f || Len(nm) < 0.5f) return false;
    axisW[0] = ax.x; axisW[1] = ax.y; axisW[2] = ax.z;
    normW[0] = nm.x; normW[1] = nm.y; normW[2] = nm.z;
    return true;
}

float BodyWristSurfaceOffsetMeters(int physHand)
{
    if (physHand < 0 || physHand > 1) return 0.062f;
    float off = g_wristSurfOffM[physHand];
    return (off >= 0.030f && off <= 0.160f) ? off : 0.062f;
}

bool BodyVrIkActive()
{
    DWORD t = g_vrIkAppliedTick.load(std::memory_order_relaxed);
    return t != 0 && (GetTickCount() - t) <= 150u && !CameraSceneOn() && !(CameraCinematic() && !CameraLeverViewActive() && !CameraGrappleActive());
}

bool BodyNoVrMelee()
{
    uintptr_t pp = CameraPlayerPawn();
    if (EngineIsMultiplayer(pp)) return false;
    static uintptr_t s_lastPawn = 0;
    static int s_lastCharVer = -1;
    static bool s_stickyNoVr = false;
    uintptr_t fp = CameraFirstPersonPawn();
    uintptr_t cur = fp ? fp : pp;
    char cname[48] = "";
    const int cver = BodyCharacterName(cname, sizeof cname);
    // The latch belongs to one pawn AND one character: a new pawn spawned in a scene still carries the old
    // character's name for a moment (L08a: the soldier's name on Starscream's fresh pawn latched "unarmed" for the
    // whole level - no weapon wheel until something reset it).
    if (cur != s_lastPawn || cver != s_lastCharVer) {
        s_lastPawn = cur;
        s_lastCharVer = cver;
        s_stickyNoVr = false;
    }
    const bool soldierName = !_stricmp(cname, "SoldierDecCust");
    if (soldierName || g_sk.isNpcAi) {
        if (cur && soldierName) s_stickyNoVr = true;   // (only the confirmed name latches; the skeleton alone does not)
        return true;
    }
    return cur && s_stickyNoVr;
}

bool BodyPawnNativeCrouching(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return false;
    static int oCrouched = -2, oCloak = -1, oStealthMgr = -1, oStealthing = -1;
    static uint32_t mCrouched = 0, mCloak = 0, mStealthing = 0;
    if (oCrouched == -2) {
        oCrouched = PropOffset("Engine.Pawn.bIsCrouched", &mCrouched);
        oCloak = PropOffset("TransGame.TnPawn._IsCloaking", &mCloak);
        oStealthMgr = PropOffset("TransGame.TnPawn._StealthManager");
        oStealthing = PropOffset("TransGame.TnStealthManager._IsStealthing", &mStealthing);
    }
    if (oCrouched > 0 && mCrouched && (ReadU32(pawn + oCrouched) & mCrouched)) return true;
    if (oCloak > 0 && mCloak && (ReadU32(pawn + oCloak) & mCloak)) return true;
    if (oStealthMgr > 0 && oStealthing > 0 && mStealthing) {
        uintptr_t sm = ReadU32(pawn + oStealthMgr);
        if (sm && IsLiveObject(sm) && (ReadU32(sm + oStealthing) & mStealthing)) return true;
    }
    return false;
}

// Read the current Cybertronian's exact vanilla TnMeleeSet.Attacks[0] Damage, DamageType, and HitMomentum
// so physical contact punches match vanilla hit counts AND trigger authentic TFOC stagger/knockdown/flip reactions!
bool BodyVanillaMeleeAttack(float& outDamage, uintptr_t& outDamageType, float& outMomentum)
{
    if (BodyNoVrMelee()) return false;
    static uintptr_t s_cachedComp = 0;
    static float s_cachedDmg = 0.0f, s_cachedMom = 0.0f;
    static uintptr_t s_cachedDt = 0;
    static int s_mmOff = -2, s_msetOff = -2, s_atkArrOff = -2, s_atkDmgOff = -2, s_atkDtOff = -2, s_atkImpOff = -2, s_atkMomOff = -2, s_atkStructSz = 0;
    uintptr_t comp = g_robotComp;
    if (!comp || !IsObject(comp)) return false;
    if (comp == s_cachedComp && s_cachedDmg > 1.0f) {
        outDamage = s_cachedDmg;
        outDamageType = s_cachedDt;
        outMomentum = s_cachedMom;
        return true;
    }
    if (s_mmOff == -2) {
        s_mmOff = PropOffset("TransGame.TnRobotForm._MeleeManager");
        s_msetOff = PropOffset("TransGame.TnMeleeManager._MeleeSet");
        s_atkArrOff = PropOffset("TransGame.TnMeleeSet.Attacks");
        s_atkDmgOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.Damage");
        s_atkDtOff  = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.DamageType");
        s_atkImpOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.Impulse");
        s_atkMomOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.HitMomentum");
        uintptr_t atkStruct = FindObject("TransGame.TnMeleeSet.TnMeleeAttack");
        s_atkStructSz = atkStruct ? (int)(ReadU32(atkStruct + 0x34) & 0xFFFF) : 0;
    }
    if (s_mmOff <= 0 || s_msetOff <= 0 || s_atkArrOff <= 0 || s_atkDmgOff < 0 || s_atkStructSz < 16 || s_atkStructSz > 512)
        return false;
    uintptr_t form = ObjOuter(comp);
    if (!form || !IsObject(form)) return false;
    uintptr_t mm = ReadU32(form + s_mmOff);
    uintptr_t mset = (mm && IsObject(mm)) ? ReadU32(mm + s_msetOff) : 0;
    if (!mset || !IsObject(mset)) return false;
    uintptr_t aData = ReadU32(mset + s_atkArrOff);
    uint32_t aNum = ReadU32(mset + s_atkArrOff + 4);
    float dmg = 0.0f, mom = 0.0f;
    uintptr_t dtCls = 0;
    for (uint32_t ai = 0; aData >= 0x10000 && ai < aNum && ai < 16; ++ai) {
        uintptr_t elem = aData + ai * s_atkStructSz;
        uint32_t u = ReadU32(elem + s_atkDmgOff);
        float d = 0.0f;
        memcpy(&d, &u, 4);
        if (isfinite(d) && d > 5.0f && d < 5000.0f) {
            dmg = d;
            if (s_atkDtOff >= 0) {
                uintptr_t dt = ReadU32(elem + s_atkDtOff);
                if (dt && IsObject(dt)) dtCls = dt;
            }
            if (s_atkMomOff >= 0) {
                float mv[3] = {};
                for (int k = 0; k < 3; ++k) { uint32_t mu = ReadU32(elem + s_atkMomOff + k * 4); memcpy(&mv[k], &mu, 4); }
                float ml = sqrtf(mv[0] * mv[0] + mv[1] * mv[1] + mv[2] * mv[2]);
                if (isfinite(ml) && ml > 10.0f && ml < 500000.0f) mom = ml;
            }
            if (mom < 10.0f && s_atkImpOff >= 0) {
                uint32_t iu = ReadU32(elem + s_atkImpOff);
                float iv = 0.0f; memcpy(&iv, &iu, 4);
                if (isfinite(iv) && iv > 10.0f && iv < 500000.0f) mom = iv;
            }
            break;
        }
    }
    if (dmg > 5.0f) {
        s_cachedComp = comp;
        s_cachedDmg = dmg;
        s_cachedDt = dtCls;
        s_cachedMom = mom;
        char msn[96] = "?", dtn[96] = "-";
        ObjName(mset, msn, sizeof msn);
        if (dtCls) ObjName(dtCls, dtn, sizeof dtn);
        Log("body: vanilla melee attack for %s (%s): dmg=%.0f dt=%s (%08X) mom=%.0f",
            g_charName[0] ? g_charName : "?", msn, dmg, dtn, (unsigned)dtCls, mom);
        outDamage = dmg;
        outDamageType = dtCls;
        outMomentum = mom;
        return true;
    }
    return false;
}

static float BodyVanillaMeleeDamage()
{
    float d = 0.0f, m = 0.0f;
    uintptr_t dt = 0;
    return BodyVanillaMeleeAttack(d, dt, m) ? d : 0.0f;
}

bool BodyGrimlockDashOrBashAttack(float& outDamage, uintptr_t& outDamageType, float& outMomentum)
{
    outDamage = 75.0f;
    outMomentum = 106066.0f;
    static uintptr_t s_dtShieldPush = 0, s_dtMelee = 0;
    if (!s_dtShieldPush || !IsLiveObject(s_dtShieldPush)) s_dtShieldPush = FindObject("TransGame.TnDamageTypeShieldPush");
    if (!s_dtMelee || !IsLiveObject(s_dtMelee)) s_dtMelee = FindObject("TransGame.TnDamageTypeMelee");
    outDamageType = s_dtShieldPush ? s_dtShieldPush : s_dtMelee;

    static int s_mmOff = -2, s_msetOff = -2, s_atkArrOff = -2, s_atkDmgOff = -2, s_atkDtOff = -2, s_atkAnimOff = -2, s_atkMomOff = -2, s_atkImpOff = -2, s_atkStructSz = 0;
    uintptr_t comp = g_robotComp;
    if (!comp || !IsLiveObject(comp)) return true;
    if (s_mmOff == -2) {
        s_mmOff = PropOffset("TransGame.TnRobotForm._MeleeManager");
        s_msetOff = PropOffset("TransGame.TnMeleeManager._MeleeSet");
        s_atkArrOff = PropOffset("TransGame.TnMeleeSet.Attacks");
        s_atkDmgOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.Damage");
        s_atkDtOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.DamageType");
        s_atkAnimOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.AnimName");
        s_atkMomOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.HitMomentum");
        s_atkImpOff = PropOffset("TransGame.TnMeleeSet.TnMeleeAttack.Impulse");
        uintptr_t atkStruct = FindObject("TransGame.TnMeleeSet.TnMeleeAttack");
        s_atkStructSz = atkStruct ? (int)(ReadU32(atkStruct + 0x34) & 0xFFFF) : 0;
    }
    uintptr_t form = ObjOuter(comp);
    if (form && IsLiveObject(form) && s_mmOff > 0 && s_msetOff > 0 && s_atkArrOff > 0 && s_atkDmgOff >= 0 && s_atkStructSz >= 16 && s_atkStructSz <= 512) {
        uintptr_t mm = ReadU32(form + s_mmOff);
        uintptr_t mset = (mm && IsLiveObject(mm)) ? ReadU32(mm + s_msetOff) : 0;
        if (mset && IsLiveObject(mset)) {
            uintptr_t aData = ReadU32(mset + s_atkArrOff);
            uint32_t aNum = ReadU32(mset + s_atkArrOff + 4);
            for (uint32_t ai = 0; aData >= 0x10000 && ai < aNum && ai < 16; ++ai) {
                uintptr_t elem = aData + ai * s_atkStructSz;
                char an[64] = "";
                if (s_atkAnimOff >= 0) FNameStr(ReadU32(elem + s_atkAnimOff), an, sizeof an);
                if (!ContainsCI(an, "Bash") && !ContainsCI(an, "Shield") && !ContainsCI(an, "Dash") && !ContainsCI(an, "Ram")) continue;
                uint32_t u = ReadU32(elem + s_atkDmgOff);
                float d = 0.0f; memcpy(&d, &u, 4);
                if (isfinite(d) && d > 5.0f && d < 2000.0f) {
                    outDamage = d;
                    if (s_atkDtOff >= 0) {
                        uintptr_t dt = ReadU32(elem + s_atkDtOff);
                        if (dt && IsObject(dt)) outDamageType = dt;
                    }
                    if (s_atkMomOff >= 0) {
                        float mv[3] = {};
                        for (int k = 0; k < 3; ++k) { uint32_t mu = ReadU32(elem + s_atkMomOff + k * 4); memcpy(&mv[k], &mu, 4); }
                        float ml = sqrtf(mv[0] * mv[0] + mv[1] * mv[1] + mv[2] * mv[2]);
                        if (isfinite(ml) && ml > 10.0f && ml < 500000.0f) outMomentum = ml;
                    }
                    break;
                }
            }
        }
    }
    return true;
}

int BodyGetBossHitCapsules(BodyBossCapsule* out, int maxCaps, uintptr_t& outPawn)
{
    outPawn = 0;
    if (!out || maxCaps <= 0) return 0;
    AcquireSRWLockShared(&g_bossCapLock);
    const bool fresh = (g_bossCapPawn != 0 && g_bossCapCount > 0 && (GetTickCount() - g_bossCapTick) <= 250u);
    int take = 0;
    if (fresh) {
        outPawn = g_bossCapPawn;
        take = (g_bossCapCount < maxCaps) ? g_bossCapCount : maxCaps;
        memcpy(out, g_bossCaps, (size_t)take * sizeof(BodyBossCapsule));
    }
    ReleaseSRWLockShared(&g_bossCapLock);
    return take;
}

int BodyClassifyBossHitZone(uintptr_t bossPawn, const float hitPos[3], float& outDist)
{
    outDist = 1e9f;
    if (!bossPawn || !hitPos) return -99;
    BodyBossCapsule caps[kMaxBossHitCaps];
    int cnt = 0;
    Vec3 fwdW = { 1.0f, 0.0f, 0.0f }, chestW = {};
    AcquireSRWLockShared(&g_bossCapLock);
    const bool fresh = (g_bossCapPawn == bossPawn && g_bossCapCount > 0 && (GetTickCount() - g_bossCapTick) <= 350u);
    if (fresh) {
        cnt = (g_bossCapCount < kMaxBossHitCaps) ? g_bossCapCount : kMaxBossHitCaps;
        memcpy(caps, g_bossCaps, (size_t)cnt * sizeof(BodyBossCapsule));
        fwdW = g_bossCapFwdW;
        chestW = g_bossCapChestW;
    }
    ReleaseSRWLockShared(&g_bossCapLock);
    if (!fresh || cnt <= 0) return -99;

    const Vec3 P = V3(hitPos);
    int bestZone = -99;
    float bestScore = 1e9f;
    float bestRawDist = 1e9f;
    for (int i = 0; i < cnt; ++i) {
        const Vec3 A = V3(caps[i].a), B = V3(caps[i].b);
        Vec3 ab = Sub(B, A);
        float ab2 = Dot(ab, ab);
        float u = (ab2 > 1e-6f) ? Dot(Sub(P, A), ab) / ab2 : 0.0f;
        u = fminf(fmaxf(u, 0.0f), 1.0f);
        Vec3 closest = Add(A, Scl(ab, u));
        float dist = Len(Sub(P, closest));
        float surfDist = dist - caps[i].r;
        // Favor unarmored Head (-1) slightly on upper neck/shoulder overlap so clean headshots always register
        float score = surfDist - (caps[i].zone == -1 && dist <= caps[i].r + 12.0f ? 10.0f : 0.0f);
        if (score < bestScore) {
            bestScore = score;
            bestRawDist = dist;
            bestZone = caps[i].zone;
        }
    }
    // Check tolerance: within capsule radius + 24 uu margin
    if (bestScore > 24.0f) return -99;
    if (bestZone >= 0 && bestZone <= 2) {
        // Rear torso hit behind spine centerline has no front chest armor plate
        if (Dot(Sub(P, chestW), fwdW) < -30.0f) bestZone = -2;
    }
    outDist = bestRawDist;
    return bestZone;
}
