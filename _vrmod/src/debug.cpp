// Debug automation: commands written to tfocvr_cmd.txt (next to the DLL) drive a virtual gamepad and probe the engine.
// Lines:
//   press <A|B|X|Y|START|BACK|LB|RB|LS|RS|UP|DOWN|LEFT|RIGHT|LT|RT> <ms>
//   stick <LX|LY|RX|RY> <-1..1> <ms>       pad <LX> <LY> <RX> <RY> <LT 0..1> <RT 0..1> <ms>
//   wait <ms>                               release
//   watch <hex> | watchrw <hex> | watchseq <hex> <n> | watchseqw <hex> <n> | unwatch   (hardware data breakpoint)
//   dump <hex> <bytes>                      objs <ClassName> [max]     find <name or Pkg.Outer.Name>
//   countexec <hex> | countlog              members <Pkg.Class>   grep <text in object paths> [max]
//   probe <hex> <nargs 0..4> [calls]   a thiscall function's calls: ecx, args, return (+ what they point to)   unprobe
//   poke <hex> <hex dword>                  setbits <hex> <hex mask>      (a write: for experiments)
//   state                                   the player: level, place, yaw, health, view, weapon, objective
//   pos                                     one line: place, velocity, physics, the actor it stands on
//   near <m> [filter|*filter|-] [max]       actors around the player, nearest first (* = static ones too)
//   tp <x> <y> <z> | step <m> [m right] | goto <actor> [m short] | face <actor | x y | <deg>d>   (the player moves)
//   markers                                 objective markers ("shown": the HUD's)     kismet <0|1>   log the Kismet ops run
//   op <name|hex>                           a Kismet op: its outputs (-> ops), variables, the ops that lead to it
//   ops <text> [max]                        Kismet ops by name / class / comment / remote event name     opsof <actor>   the ops using it
//   props <obj> [filter]                    an object's field values (all classes)    what <hex> [n]   the object(s) there
//   triggers <m> [filter]                   Kismet events that can still fire, by their actor's distance (where to go)
//   scopeany <0|1>                          the sniper's LT lens with any gun (the test saves own no sniper rifle)
//   god <0|1>                               test runs: keeps the player's health at its value when turned on
//   tech [fill]                             the T.E.C.H. abilities (d-pad left / right): class, resource, required;
//                                           fill: each one's resource set to what it needs (a write: test runs)
//   tech fake <bits>                        the pockets take these slots as full (1 offensive, 2 defensive; 0 off)
//   tech icon <slot> <name|->               the pocket (0 offensive, 1 defensive) shows the game's icon AbilityIcon<..>
//                                           (or the one an ability class name finds; "-": its own item's again)
// The exe is ASLR-relocated: hex addresses are absolute; "exe+<hex>" is accepted too.
#include "common.h"
#include "vrkeyboard.h"
#include "voice.h"
#include "textchat.h"
#include "progression.h"
#include "sdk_mods.h"
#include "serverbrowser.h"
#include "customchar.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <vector>
#include <mutex>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <intrin.h>
#include <tlhelp32.h>
#include "MinHook.h"

static std::mutex g_dbgMutex;
static XINPUT_GAMEPAD g_dbgPad;
static bool g_dbgActive;
static uintptr_t g_exeLo, g_exeHi;

// ---- Lightweight QPC per-phase frame-time profiler (zero cost when off; debug `perflog <sec> [csv]`) ----
volatile long g_perfActive = 0;
struct PerfFrameRow {
    double timeS;
    double totalMs;
    double phaseMs[kPerfCount];
};
static std::mutex g_perfMutex;
static std::vector<PerfFrameRow> g_perfRows;
static double g_perfAccumUs[kPerfCount];
static LARGE_INTEGER g_perfFreq, g_perfStart, g_perfLastFrame;
static double g_perfDurS = 0.0;
static std::wstring g_perfCsvPath;
static std::string g_perfCsvLogPath;

static void PerfFlushLocked()
{
    g_perfActive = 0;
    if (g_perfRows.empty()) {
        Log("perf: finished (0 frames recorded)");
        return;
    }
    static const char* const kNames[kPerfCount] = {
        "view", "weapons", "pull_gren", "ui", "gfx", "body", "eye0", "eye1", "xr_wait", "xr_end"
    };
    FILE* f = _wfopen(g_perfCsvPath.c_str(), L"w");
    if (f) {
        fprintf(f, "frame,time_s,total_ms,view_ms,weapons_ms,pull_gren_ms,ui_ms,gfx_ms,body_ms,eye0_ms,eye1_ms,xr_wait_ms,xr_end_ms,hitch\n");
        for (size_t i = 0; i < g_perfRows.size(); ++i) {
            const auto& r = g_perfRows[i];
            fprintf(f, "%zu,%.4f,%.3f", i, r.timeS, r.totalMs);
            for (int p = 0; p < kPerfCount; ++p) fprintf(f, ",%.3f", r.phaseMs[p]);
            fprintf(f, ",%d\n", r.totalMs > 11.11 ? 1 : 0);
        }
        fclose(f);
    }
    std::vector<double> totals;
    totals.reserve(g_perfRows.size());
    double sumTot = 0.0, maxTot = 0.0;
    int hitches11 = 0, hitches16 = 0;
    double pSum[kPerfCount] = {}, pMax[kPerfCount] = {};
    for (const auto& r : g_perfRows) {
        if (r.totalMs > 0.0) {
            totals.push_back(r.totalMs);
            sumTot += r.totalMs;
            if (r.totalMs > maxTot) maxTot = r.totalMs;
            if (r.totalMs > 11.11) hitches11++;
            if (r.totalMs > 16.67) hitches16++;
        }
        for (int p = 0; p < kPerfCount; ++p) {
            pSum[p] += r.phaseMs[p];
            if (r.phaseMs[p] > pMax[p]) pMax[p] = r.phaseMs[p];
        }
    }
    std::sort(totals.begin(), totals.end());
    auto pct = [&](double q) -> double {
        if (totals.empty()) return 0.0;
        size_t idx = (size_t)(q * (double)(totals.size() - 1));
        return totals[idx];
    };
    double avgTot = totals.empty() ? 0.0 : sumTot / (double)totals.size();
    Log("perf: %zu frames -> %s | avg %.2f ms, p50 %.2f, p95 %.2f, p99 %.2f, max %.2f ms | >11.1ms: %d, >16.7ms: %d",
        g_perfRows.size(), g_perfCsvLogPath.c_str(), avgTot, pct(0.50), pct(0.95), pct(0.99), maxTot, hitches11, hitches16);
    char buf[512] = "";
    int len = 0;
    const double nf = (double)g_perfRows.size();
    for (int p = 0; p < kPerfCount; ++p) {
        int k = _snprintf_s(buf + len, sizeof buf - len, _TRUNCATE, "%s%s=%.2f(max %.2f)", p ? ", " : "", kNames[p], pSum[p] / nf, pMax[p]);
        if (k > 0) len += k;
        else break;
    }
    Log("perf: phases avg(max) ms: %s", buf);
    g_perfRows.clear();
}

static void PerfBegin(float seconds, const char* csvPath = nullptr)
{
    std::lock_guard<std::mutex> lock(g_perfMutex);
    if (seconds <= 0.0f) {
        if (g_perfActive) PerfFlushLocked();
        return;
    }
    QueryPerformanceFrequency(&g_perfFreq);
    QueryPerformanceCounter(&g_perfStart);
    g_perfLastFrame.QuadPart = 0;
    memset(g_perfAccumUs, 0, sizeof g_perfAccumUs);
    g_perfRows.clear();
    g_perfRows.reserve((size_t)(seconds * 150.0f) + 64);
    g_perfDurS = (double)seconds;
    if (csvPath && *csvPath) {
        int wn = MultiByteToWideChar(CP_UTF8, 0, csvPath, -1, nullptr, 0);
        g_perfCsvPath.assign(wn > 1 ? (size_t)(wn - 1) : 0, 0);
        if (wn > 1) MultiByteToWideChar(CP_UTF8, 0, csvPath, -1, &g_perfCsvPath[0], wn);
        g_perfCsvLogPath = csvPath;
    } else {
        g_perfCsvPath = ModDir() + L"tfocvr_perf.csv";
        int cn = WideCharToMultiByte(CP_UTF8, 0, g_perfCsvPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
        g_perfCsvLogPath.assign(cn > 1 ? (size_t)(cn - 1) : 0, 0);
        if (cn > 1) WideCharToMultiByte(CP_UTF8, 0, g_perfCsvPath.c_str(), -1, &g_perfCsvLogPath[0], cn, nullptr, nullptr);
    }
    g_perfActive = 1;
    Log("perf: recording %.1f s -> %s", seconds, g_perfCsvLogPath.c_str());
}

void PerfAddUs(PerfPhase phase, double us)
{
    if (!g_perfActive || phase < 0 || phase >= kPerfCount) return;
    std::lock_guard<std::mutex> lock(g_perfMutex);
    if (!g_perfActive) return;
    g_perfAccumUs[phase] += us;
}

void PerfEndFrame()
{
    if (!g_perfActive) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    std::lock_guard<std::mutex> lock(g_perfMutex);
    if (!g_perfActive || !g_perfFreq.QuadPart) return;
    double elapsedS = (now.QuadPart - g_perfStart.QuadPart) / (double)g_perfFreq.QuadPart;
    double totMs = g_perfLastFrame.QuadPart ? (now.QuadPart - g_perfLastFrame.QuadPart) * 1000.0 / (double)g_perfFreq.QuadPart : 0.0;
    g_perfLastFrame = now;
    PerfFrameRow row = {};
    row.timeS = elapsedS;
    row.totalMs = totMs;
    for (int p = 0; p < kPerfCount; ++p) {
        row.phaseMs[p] = g_perfAccumUs[p] * 0.001;
        g_perfAccumUs[p] = 0.0;
    }
    g_perfRows.push_back(row);
    if (elapsedS >= g_perfDurS) PerfFlushLocked();
}

static void StereoAuditDump()
{
    long dofCalls = 0, dofZeroed = 0, mbBlk = 0, mbProxyBlk = 0;
    EnginePostProcessStats(dofCalls, dofZeroed, mbBlk, mbProxyBlk);
    Log("stereoaudit: cfg MotionBlur=%d DepthOfField=%d | hooks dofCalls=%ld dofZeroed=%ld mbShownBlocked=%ld mbProxyBlocked=%ld",
        g_cfg.motionBlur, g_cfg.depthOfField, dofCalls, dofZeroed, mbBlk, mbProxyBlk);
    uintptr_t lpCls = FindObject("Engine.LocalPlayer");
    int ppChainOff = PropOffset("Engine.LocalPlayer.PlayerPostProcess");
    int curPPOff = PropOffset("Engine.LocalPlayer.CurrentPPInfo");
    int ovPPOff = PropOffset("Engine.LocalPlayer.bOverridePostProcessSettings");
    int mbOnOff = PropOffset("Engine.PostProcessVolume.PostProcessSettings.bEnableMotionBlur");
    int mbAmtOff = PropOffset("Engine.PostProcessVolume.PostProcessSettings.MotionBlur_Amount");
    int dofOnOff = PropOffset("Engine.PostProcessVolume.PostProcessSettings.bEnableDOF");
    int bloomOnOff = PropOffset("Engine.PostProcessVolume.PostProcessSettings.bEnableBloom");
    int effArrOff = PropOffset("Engine.PostProcessChain.Effects");
    uint32_t showMask = 0;
    int showOff = PropOffset("Engine.PostProcessEffect.bShowInGame", &showMask);
    Log("stereoaudit: LP.PlayerPostProcess +%X, CurrentPPInfo +%X, bOverride +%X | PPSettings mbOn +%X mbAmt +%X dof +%X bloom +%X | Chain.Effects +%X bShow +%X/%X",
        ppChainOff, curPPOff, ovPPOff, mbOnOff, mbAmtOff, dofOnOff, bloomOnOff, effArrOff, showOff, showMask);
    if (!lpCls || ppChainOff < 0) return;
    for (uint32_t i = 0, n = ObjCount(); i < n; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || !IsA(o, lpCls)) continue;
        char on[128] = "";
        ObjName(o, on, sizeof on);
        if (!strncmp(on, "Default__", 9)) continue;
        uintptr_t chain = ReadU32(o + ppChainOff);
        char cn[160] = "-";
        if (chain) ObjPath(chain, cn, sizeof cn);
        Log("stereoaudit: LocalPlayer %08X (%s) chain=%08X (%s)", (unsigned)o, on, (unsigned)chain, cn);
        if (chain && effArrOff >= 0) {
            uint32_t data = ReadU32(chain + effArrOff), cnt = ReadU32(chain + effArrOff + 4);
            for (uint32_t k = 0; k < cnt && k < 24 && data; ++k) {
                uintptr_t e = ReadU32(data + k * 4);
                if (!e) continue;
                char en[160] = "", ec[64] = "";
                ObjPath(e, en, sizeof en);
                ObjName(ObjClass(e), ec, sizeof ec);
                int sh = (showOff >= 0 && showMask) ? ((ReadU32(e + showOff) & showMask) ? 1 : 0) : -1;
                Log("stereoaudit:   effect[%u] %s (%s) bShowInGame=%d", k, en, ec, sh);
            }
        }
    }
}

bool DebugGetPad(XINPUT_GAMEPAD& out)
{
    std::lock_guard<std::mutex> lock(g_dbgMutex);
    out = g_dbgPad;
    return g_dbgActive;
}

static void SetPad(const XINPUT_GAMEPAD& p, bool active)
{
    std::lock_guard<std::mutex> lock(g_dbgMutex);
    g_dbgPad = p;
    g_dbgActive = active;
}

static WORD ButtonBit(const char* n)
{
    struct { const char* n; WORD b; } map[] = {
        { "A", XINPUT_GAMEPAD_A }, { "B", XINPUT_GAMEPAD_B }, { "X", XINPUT_GAMEPAD_X }, { "Y", XINPUT_GAMEPAD_Y },
        { "START", XINPUT_GAMEPAD_START }, { "BACK", XINPUT_GAMEPAD_BACK }, { "LB", XINPUT_GAMEPAD_LEFT_SHOULDER },
        { "RB", XINPUT_GAMEPAD_RIGHT_SHOULDER }, { "LS", XINPUT_GAMEPAD_LEFT_THUMB }, { "RS", XINPUT_GAMEPAD_RIGHT_THUMB },
        { "UP", XINPUT_GAMEPAD_DPAD_UP }, { "DOWN", XINPUT_GAMEPAD_DPAD_DOWN }, { "LEFT", XINPUT_GAMEPAD_DPAD_LEFT },
        { "RIGHT", XINPUT_GAMEPAD_DPAD_RIGHT },
    };
    for (auto& m : map) if (!_stricmp(m.n, n)) return m.b;
    return 0;
}

static uintptr_t ParseAddr(const char* s)
{
    if (!_strnicmp(s, "exe+", 4)) return g_exeLo + strtoul(s + 4, nullptr, 16);
    return strtoul(s, nullptr, 16);
}

static bool InExe(uintptr_t v) { return v >= g_exeLo && v < g_exeHi; }

// Return addresses into the exe found on the stack, as exe-relative offsets. Read with ReadProcessMemory:
// no faulting reads in this process (dgVoodoo's vectored handler would see them first).
static int StackTrace(uintptr_t esp, int words, int maxHits, char* out, int n)
{
    uintptr_t buf[400];
    if (words > 400) words = 400;
    SIZE_T got = 0;
    ReadProcessMemory(GetCurrentProcess(), (LPCVOID)esp, buf, words * 4, &got);
    int len = 0, k = 0;
    out[0] = 0;
    for (int i = 0; i < (int)(got / 4) && k < maxHits && len < n - 12; i++)
        if (InExe(buf[i])) { len += sprintf_s(out + len, n - len, " %X", (unsigned)(buf[i] - g_exeLo)); k++; }
    return k;
}

// ---- Hardware data breakpoints: who writes (or reads) an address ----
static volatile long g_watchHits;
static uintptr_t g_watchSeen[32];
static volatile long g_watchSeq;

static LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(e->ContextRecord->Dr6 & 0xF))
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = e->ContextRecord;
    c->Dr6 = 0;
    uintptr_t eip = c->Eip;
    char stack[512];
    if (InterlockedDecrement(&g_watchSeq) >= 0) {
        // Sequence mode: every access in order, with the caller chain, until the budget runs out.
        StackTrace(c->Esp, 96, 6, stack, sizeof stack);
        Log("seq: exe+%X thread %lu stack:%s", (unsigned)(eip - g_exeLo), GetCurrentThreadId(), stack);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    InterlockedExchange(&g_watchSeq, 0);
    long cur = g_watchHits;
    for (long i = 0; i < cur && i < 32; i++) if (g_watchSeen[i] == eip) return EXCEPTION_CONTINUE_EXECUTION;
    long idx = InterlockedIncrement(&g_watchHits) - 1;
    if (idx >= 0 && idx < 32) {
        g_watchSeen[idx] = eip;
        StackTrace(c->Esp, 400, 40, stack, sizeof stack);
        Log("watch: access by exe+%X (EIP %08X) ecx=%08X esi=%08X edi=%08X ebx=%08X stack:%s", (unsigned)(eip - g_exeLo),
            (unsigned)eip, c->Ecx, c->Esi, c->Edi, c->Ebx, stack);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void SetWatch(uintptr_t addr, bool readWrite = false)
{
    static PVOID veh;
    if (!veh) veh = AddVectoredExceptionHandler(1, WatchHandler);
    g_watchHits = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = { sizeof(te) };
    int count = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        SuspendThread(t);
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(t, &c)) {
            c.Dr0 = addr;
            c.Dr7 = addr ? (1 | ((readWrite ? 3 : 1) << 16) | (3 << 18)) : 0;   // L0, write or read/write, 4 bytes
            c.Dr6 = 0;
            if (SetThreadContext(t, &c)) count++;
        }
        ResumeThread(t);
        CloseHandle(t);
    }
    CloseHandle(snap);
    Log("watch: %08X set on %d threads", (unsigned)addr, count);
}

// ---- countexec: how often a code address runs ----
static void* g_countTramp;
static volatile long g_countExec;
__declspec(naked) static void CountStub()
{
    __asm {
        lock inc dword ptr [g_countExec]
        jmp dword ptr [g_countTramp]
    }
}

static void Dump(uintptr_t base, int bytes)
{
    for (int o = 0; o < bytes; o += 16) {
        uint32_t d[4];
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(base + o), d, 16, &got) || got != 16) {
            Log("dump %08X+%03X: unreadable", (unsigned)base, o);
            return;
        }
        Log("dump %08X+%03X: %08X %08X %08X %08X | %g %g %g %g", (unsigned)base, o, d[0], d[1], d[2], d[3],
            *(float*)&d[0], *(float*)&d[1], *(float*)&d[2], *(float*)&d[3]);
    }
}

// "texprobe <texture>": a Texture2D's texels as the mod reads them (GameTexturePixels: its resource's D3D9 texture,
// locked read-only) - size, how much of it is opaque, its mean colour. (The T.E.C.H. pockets show the game's icons.)
static void TexProbe(const char* name)
{
    uintptr_t t = FindObject(name, FindObject("Texture2D"));
    if (!t) { Log("texprobe: no Texture2D %s", name); return; }
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    if (!GameTexturePixels(t, px, w, h)) { Log("texprobe: %s %08X - its texels not read", name, (unsigned)t); return; }
    double r = 0, g = 0, b = 0, n = 0;
    for (uint32_t c : px)
        if (c >> 24 > 16) { r += c & 255; g += c >> 8 & 255; b += c >> 16 & 255; n++; }
    Log("texprobe: %s %08X: %d x %d, %.0f%% opaque, mean colour %.0f %.0f %.0f", name, (unsigned)t, w, h,
        100.0 * n / std::max<size_t>(px.size(), 1), n ? r / n : 0, n ? g / n : 0, n ? b / n : 0);
}

// All objects of a class (by class name), with their path.
static void ListObjects(const char* cls, int max)
{
    uintptr_t c = FindObject(cls, FindObject("Class"));
    if (!c) { Log("objs: no class %s", cls); return; }
    int n = 0;
    char path[512];
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        uintptr_t o = ObjAt(i);
        if (!o || ObjClass(o) != c) continue;
        if (n++ < max) {
            ObjPath(o, path, sizeof path);
            Log("objs: %s #%u %08X %s", cls, i, (unsigned)o, path);
        }
    }
    Log("objs: %d of class %s", n, cls);
}

// Debug navigation: each objective marker action (SeqAct_TnObjectiveMarker) of the level, how often Kismet ran it, its
// actors, where they are and how far from the player. `goto <actor>` then moves the player there (pull.cpp).
static void ListMarkers()
{
    uintptr_t c = FindObject("SeqAct_TnObjectiveMarker", FindObject("Class"));
    int arr = PropOffset("TransGame.SeqAct_TnObjectiveMarker.MarkerActors");
    int loc = PropOffset("Engine.Actor.Location");
    int act = PropOffset("Engine.SequenceOp.ActivateCount");
    if (!c || arr < 0 || loc < 0) { Log("markers: not found (%d %d)", arr, loc); return; }
    auto rd = [](uintptr_t a) { uint32_t u = ReadU32(a); float f; memcpy(&f, &u, 4); return f; };
    uintptr_t pawn = CameraPlayerPawn();
    float p[3] = {};
    if (pawn) for (int k = 0; k < 3; k++) p[k] = rd(pawn + loc + 4 * k);
    Log("markers: player %08X at %.0f %.0f %.0f", (unsigned)pawn, p[0], p[1], p[2]);
    char path[256], an[128];
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        uintptr_t o = ObjAt(i);
        if (!o || ObjClass(o) != c) continue;
        ObjName(o, path, sizeof path);
        uintptr_t data = ReadU32(o + arr);
        int n = (int)ReadU32(o + arr + 4);
        Log("markers: %s activated %d, %d actors", path, act >= 0 ? (int)ReadU32(o + act) : -1, n);
        for (int j = 0; j < n && j < 8; j++) {
            uintptr_t a = ReadU32(data + 4 * j);
            if (!a) continue;
            ObjName(a, an, sizeof an);
            float x = rd(a + loc), y = rd(a + loc + 4), z = rd(a + loc + 8);
            float d = sqrtf((x - p[0]) * (x - p[0]) + (y - p[1]) * (y - p[1]) + (z - p[2]) * (z - p[2]));
            Log("markers:   %08X %s at %.0f %.0f %.0f, %.1f m", (unsigned)a, an, x, y, z, d / 100.0f);
        }
    }
    // The markers the HUD shows (ActivateCount above only counts Add and Remove runs): each level's objective
    // manager keeps them in LocalObjectiveMarkers (ObjectiveMarkerData, 0x1C each: MarkerBase +0x0C, MarkerTypeClass +0x14).
    uintptr_t mc = FindObject("TnObjectiveManager", FindObject("Class"));
    int lom = PropOffset("TransGame.TnObjectiveManager.LocalObjectiveMarkers");
    if (!mc || lom < 0) return;
    char tn[96];
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        uintptr_t o = ObjAt(i);
        if (!o || ObjClass(o) != mc) continue;
        uintptr_t data = ReadU32(o + lom);
        int n = (int)ReadU32(o + lom + 4);
        for (int j = 0; data && j < n && j < 32; j++) {
            uintptr_t e = data + 0x1C * j, a = ReadU32(e + 0x0C), t = ReadU32(e + 0x14);
            if (!a) continue;
            ObjName(a, an, sizeof an);
            if (t) ObjName(t, tn, sizeof tn); else strcpy_s(tn, "-");
            float x = rd(a + loc), y = rd(a + loc + 4), z = rd(a + loc + 8);
            float d = sqrtf((x - p[0]) * (x - p[0]) + (y - p[1]) * (y - p[1]) + (z - p[2]) * (z - p[2]));
            Log("markers: shown %s %s at %.0f %.0f %.0f, %.1f m", tn, an, x, y, z, d / 100.0f);
        }
    }
}

// The fields and functions declared in a class or struct (objects whose outer it is): a property's offset, element
// size and, for a bool, its bit mask (UProperty +0x30 packs ArrayDim/ElementSize/Offset, the BitMask is at +0x40).
static void ListMembers(const char* owner)
{
    uintptr_t c = FindObject(owner);
    if (!c) { Log("members: no %s", owner); return; }
    char name[256], cn[128];
    int n = 0;
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        uintptr_t o = ObjAt(i);
        if (!o || ObjOuter(o) != c) continue;
        ObjName(o, name, sizeof name);
        ObjName(ObjClass(o), cn, sizeof cn);
        n++;
        if (strstr(cn, "Property")) {
            uint32_t packed = ReadU32(o + 0x30);
            if (!strcmp(cn, "BoolProperty"))
                Log("members: +%03X %-14s %s mask %X", packed >> 20, cn, name, ReadU32(o + 0x40));
            else
                Log("members: +%03X %-14s %s (size %X, dim %u)", packed >> 20, cn, name, (packed >> 10) & 0x3FF,
                    packed & 0x3FF);
        } else {
            Log("members: %08X %-14s %s", (unsigned)o, cn, name);
        }
    }
    Log("members: %d in %s", n, owner);
}

// Objects whose path contains a text (case-insensitive), with their class.
static void GrepObjects(const char* text, int max)
{
    char path[512], cn[128], low[512], key[256];
    int k = 0;
    for (; text[k] && k < 255; k++) key[k] = (char)tolower((unsigned char)text[k]);
    key[k] = 0;
    int n = 0;
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        uintptr_t o = ObjAt(i);
        if (!o || !ObjPath(o, path, sizeof path)) continue;
        int j = 0;
        for (; path[j]; j++) low[j] = (char)tolower((unsigned char)path[j]);
        low[j] = 0;
        if (!strstr(low, key)) continue;
        if (n++ < max) {
            ObjName(ObjClass(o), cn, sizeof cn);
            Log("grep: %08X %-14s %s", (unsigned)o, cn, path);
        }
    }
    Log("grep: %d objects match %s", n, text);
}

// debug "projscan": perspective matrices in the game's memory ([a 0 0 0][0 b 0 0][0 0 c 1][0 0 d 0]); d = -near
static void ProjScan()
{
    int found = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t p = 0x10000; p < 0x7FFF0000 && found < 40; p += mbi.RegionSize) {
        if (!VirtualQuery((void*)p, &mbi, sizeof mbi)) break;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY))) continue;
        const float* f = (const float*)mbi.BaseAddress;
        size_t n = mbi.RegionSize / 4;
        __try {
            for (size_t i = 0; i + 16 <= n && found < 40; i++) {
                if (f[i + 11] != 1.0f || f[i + 15] != 0.0f || f[i + 1] != 0.0f || f[i + 4] != 0.0f || f[i + 12] != 0.0f ||
                    f[i + 13] != 0.0f || f[i + 3] != 0.0f || f[i + 7] != 0.0f) continue;
                float a = f[i], b = f[i + 5], d = f[i + 14];
                if (!(a > 0.3f && a < 5.0f && b > 0.3f && b < 5.0f && d < -0.01f && d > -1000.0f)) continue;
                found++;
                Log("projscan: %08X a %.3f b %.3f m20 %.3f m21 %.3f c %.5f d %.3f", (unsigned)(uintptr_t)(f + i), a, b, f[i + 8],
                    f[i + 9], f[i + 10], d);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    Log("projscan: %d found", found);
}

// ---- Text views of the game for tests: the player, what is around, the Kismet actions run ----
bool ActorAlive(uintptr_t a);                                   // pull.cpp
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx);
float CameraAimHitMeters();

static float RdF(uintptr_t a) { uint32_t u = ReadU32(a); float f; memcpy(&f, &u, 4); return f; }
static int OffLoc() { static int o = PropOffset("Engine.Actor.Location"); return o; }
static int OffRot() { static int o = PropOffset("Engine.Actor.Rotation"); return o; }
static int OffHealth() { static int o = PropOffset("Engine.Pawn.health"); return o; }   // (a float in TFOC)
static bool ActorXYZ(uintptr_t a, float p[3])
{
    bool ok = false;
    int l = OffLoc();
    if (!a || l < 0) return false;
    ReadU32(a + l, &ok);
    for (int k = 0; k < 3; k++) p[k] = RdF(a + l + 4 * k);
    return ok;
}
// an actor by address (hex) or object name ("TnInteractFuseBox_557", "Level.Name")
static uintptr_t ActorArg(const char* s)
{
    if (strchr(s, '_') || strchr(s, '.')) return FindObject(s);
    return ParseAddr(s);
}

static void FStr(uintptr_t at, char* out, int n);
static std::mutex g_kisMutex;
static char g_lastObjective[512];   // the last string an objective-like Kismet action ran with

// One line: the player's place, velocity, physics mode and what it stands on (rides: a lift...)
static void Pos()
{
    static int oPhys = PropOffset("Engine.Actor.physics"), oBase = PropOffset("Engine.Actor.Base"),
        oVel = PropOffset("Engine.Actor.Velocity");
    uintptr_t pawn = CameraPlayerPawn();
    float p[3] = {}, b[3] = {};
    if (!pawn || !ActorXYZ(pawn, p)) { Log("pos: no player"); return; }
    uintptr_t base = oBase >= 0 ? ReadU32(pawn + oBase) : 0;
    char bn[96] = "none";
    if (base) { ObjName(base, bn, sizeof bn); ActorXYZ(base, b); }
    Log("pos: %.0f %.0f %.0f, velocity %.0f %.0f %.0f, physics %d, on %s (%.0f %.0f %.0f)", p[0], p[1], p[2],
        oVel >= 0 ? RdF(pawn + oVel) : 0.0f, oVel >= 0 ? RdF(pawn + oVel + 4) : 0.0f, oVel >= 0 ? RdF(pawn + oVel + 8) : 0.0f,
        oPhys >= 0 ? (int)(ReadU32(pawn + oPhys) & 0xFF) : -1, bn, b[0], b[1], b[2]);
}

static void State()
{
    uintptr_t pawn = CameraPlayerPawn();
    char path[256] = "-", cn[96] = "-", hand[96] = "";
    float p[3] = {};
    if (pawn) { ObjPath(pawn, path, sizeof path); ObjName(ObjClass(pawn), cn, sizeof cn); ActorXYZ(pawn, p); }
    int yaw = pawn && OffRot() >= 0 ? (int)ReadU32(pawn + OffRot() + 4) : 0;
    float hp = pawn && OffHealth() >= 0 ? RdF(pawn + OffHealth()) : -1.0f;
    WeaponsInHandName(hand, sizeof hand);
    Log("state: pawn %08X %s (%s)", (unsigned)pawn, path, cn);
    Log("state: at %.0f %.0f %.0f, pawn yaw %.1f, body yaw %.1f, health %.0f", p[0], p[1], p[2],
        (float)(yaw & 0xFFFF) * 360.0f / 65536.0f, CameraBodyYawDeg(), hp);
    float er[3], ea[3][3];
    if (pawn && CameraHeadPose(er, ea)) {   // the eyes in the pawn's own yaw frame (a vehicle's seat: forward right up)
        float y = (float)(yaw & 0xFFFF) * 6.2831853f / 65536.0f, c = cosf(y), s = sinf(y);
        Log("state: the eyes %.0f forward, %.0f right, %.0f up from the pawn (its yaw); its pitch %.1f", er[0] * c + er[1] * s,
            -er[0] * s + er[1] * c, er[2], (float)(short)(uint16_t)(ReadU32(pawn + OffRot()) & 0xFFFF) * 360.0f / 65536.0f);
    }
    Log("state: first person %d, scene %d, menu has the pad %d, in hand \"%s\", aim hits %.1f m, T.E.C.H. %u (1 offensive, 2 defensive)",
        CameraFirstPersonPawn() != 0, CameraSceneOn(), UIMenuCapturesInput(), hand, CameraAimHitMeters(), WeaponsEquipmentSlots());
    static int descOff = PropOffset("TransGame.SeqAct_TnSetCurrentObjective.Description");
    static int actOff = PropOffset("Engine.SequenceOp.ActivateCount");
    uintptr_t oc = FindObject("SeqAct_TnSetCurrentObjective", FindObject("Class"));
    char d[256], on[96];
    for (uint32_t i = 0, cnt = ObjCount(); oc && descOff >= 0 && actOff >= 0 && i < cnt; i++) {
        uintptr_t o = ObjAt(i);
        if (!o || ObjClass(o) != oc) continue;
        int n = (int)ReadU32(o + actOff);
        if (n <= 0) continue;
        FStr(o + descOff, d, sizeof d);
        ObjName(o, on, sizeof on);
        Log("state: objective set by Kismet: \"%s\" (%s, %d times)", d, on, n);
    }
    std::lock_guard<std::mutex> lock(g_kisMutex);
    Log("state: last objective-like Kismet string \"%s\"", g_lastObjective);
}

struct NearHit { float d; uintptr_t a; };
struct NearCtx { float p[3], r2; const char* filter; bool all; std::vector<NearHit> hits; uintptr_t self; };
static bool ContainsI(const char* s, const char* key)
{
    for (; *s; s++) {
        int k = 0;
        while (key[k] && tolower((unsigned char)s[k]) == tolower((unsigned char)key[k])) k++;
        if (!key[k]) return true;
    }
    return false;
}
static bool NearOne(uintptr_t a, void* c)
{
    NearCtx& x = *(NearCtx*)c;
    if (a == x.self) return true;
    bool ok = false;
    uint32_t flags = ReadU32(a + 0x84, &ok);
    if (!ok || (!x.all && (flags & 1))) return true;   // bStatic: level geometry, lights...
    float q[3];
    if (!ActorXYZ(a, q)) return true;
    float d2 = (q[0] - x.p[0]) * (q[0] - x.p[0]) + (q[1] - x.p[1]) * (q[1] - x.p[1]) + (q[2] - x.p[2]) * (q[2] - x.p[2]);
    if (d2 > x.r2 || !ActorAlive(a)) return true;
    if (x.filter[0]) {
        char n[128] = "", cn[128] = "";
        ObjName(a, n, sizeof n);
        ObjName(ObjClass(a), cn, sizeof cn);
        if (!ContainsI(n, x.filter) && !ContainsI(cn, x.filter)) return true;
    }
    if (x.hits.size() < 20000) x.hits.push_back({ sqrtf(d2), a });
    return true;
}
// near <metres> [filter|*] [max]: the movable actors around the player, nearest first ("*": static ones too)
static void Near(float metres, const char* filter, int max)
{
    uintptr_t pawn = CameraPlayerPawn();
    NearCtx x;
    if (!pawn || !ActorXYZ(pawn, x.p)) { Log("near: no player"); return; }
    float r = metres * g_cfg.worldScale;
    x.r2 = r * r;
    x.all = filter[0] == '*';
    x.filter = x.all ? filter + 1 : filter;
    x.self = pawn;
    ForEachActor(NearOne, &x);
    std::sort(x.hits.begin(), x.hits.end(), [](const NearHit& a, const NearHit& b) { return a.d < b.d; });
    float body = CameraBodyYawDeg();
    char n[128], cn[128], extra[48];
    for (int i = 0; i < (int)x.hits.size() && i < max; i++) {
        uintptr_t a = x.hits[i].a;
        float q[3];
        ActorXYZ(a, q);
        ObjName(a, n, sizeof n);
        ObjName(ObjClass(a), cn, sizeof cn);
        float bearing = atan2f(q[1] - x.p[1], q[0] - x.p[0]) * 57.29578f - body;
        while (bearing > 180) bearing -= 360;
        while (bearing < -180) bearing += 360;
        extra[0] = 0;
        if (strstr(cn, "Pawn") && OffHealth() >= 0) sprintf_s(extra, " health %.0f", RdF(a + OffHealth()));
        Log("near: %5.1f m %+4.0f deg %+5.1f up  %08X %-28s %s%s", x.hits[i].d / g_cfg.worldScale, bearing,
            (q[2] - x.p[2]) / g_cfg.worldScale, (unsigned)a, cn, n, extra);
    }
    Log("near: %d within %.0f m (%s; + deg = right of the body)", (int)x.hits.size(), metres, filter[0] ? filter : "all movable");
}

// ---- Kismet: each sequence op whose ActivateCount changes, with its strings (an objective's text...) ----
struct KisOp { uintptr_t op, cls; int count, logged; };
static std::vector<KisOp> g_kisOps;
static DWORD WINAPI KismetThread(LPVOID);
static DWORD WINAPI GodThread(LPVOID);
static void EnsureKismetThread()
{
    static volatile long s_started = 0;
    if (!InterlockedExchange(&s_started, 1))
        CloseHandle(CreateThread(nullptr, 0, KismetThread, nullptr, 0, nullptr));
}
static void EnsureGodThread()
{
    static volatile long s_started = 0;
    if (!InterlockedExchange(&s_started, 1))
        CloseHandle(CreateThread(nullptr, 0, GodThread, nullptr, 0, nullptr));
}

static volatile long g_kisOn;
static volatile float g_godHp;   // god: the health kept (0 = off)

static void FStr(uintptr_t at, char* out, int n)
{
    out[0] = 0;
    uintptr_t data = ReadU32(at);
    int num = (int)ReadU32(at + 4);
    if (!data || num <= 1 || num > 2048) return;
    wchar_t w[512] = {};
    int take = std::min(num, 511);
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)data, w, take * 2, &got)) return;
    w[take] = 0;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, nullptr, nullptr);
    out[n - 1] = 0;
    for (char* c = out; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
}

static void KismetWatch()
{
    static std::unordered_map<uintptr_t, int> isOp;              // class -> 1 an op class (by name), 0 not
    static std::unordered_map<uintptr_t, std::vector<int>> strs;  // class -> its own StrProperty offsets
    static std::unordered_map<uintptr_t, int> mutedClass;         // class -> lines logged
    static uint32_t builtCount;
    static DWORD builtAt;
    static int actOff = -1, commentOff = -1;
    uint32_t cnt = ObjCount();
    DWORD now = GetTickCount();
    if (actOff < 0) {
        actOff = PropOffset("Engine.SequenceOp.ActivateCount");
        commentOff = PropOffset("Engine.SequenceObject.ObjComment");
        if (actOff < 0) return;
    }
    if (cnt != builtCount && now - builtAt > 8000) {   // (re)build the op list
        builtCount = cnt;
        builtAt = now;
        uintptr_t strProp = FindObject("StrProperty", FindObject("Class"));
        std::unordered_map<uintptr_t, int> known, logged;
        for (auto& k : g_kisOps) { known[k.op] = k.count; logged[k.op] = k.logged; }
        std::vector<KisOp> ops;
        strs.clear();
        const uint32_t kRun = 4096;
        static uintptr_t objs[kRun];
        static uint16_t ids[kRun];
        char cn[128];
        for (uint32_t first = 0; first < cnt;) {
            uint32_t got = ObjRun(first, kRun, objs, ids);
            if (!got) break;
            first += got;
            for (uint32_t i = 0; i < got; i++) {
                if (!objs[i] || ids[i] == 0xFFFF) continue;
                uintptr_t c = ClassById(ids[i]);
                if (!c) continue;
                if (c == strProp) { strs[ObjOuter(objs[i])].push_back((int)(ReadU32(objs[i] + 0x30) >> 20)); continue; }
                auto it = isOp.find(c);
                if (it == isOp.end()) {
                    cn[0] = 0;
                    ObjName(c, cn, sizeof cn);
                    bool op = strstr(cn, "SeqAct_") || strstr(cn, "SeqEvent_") || strstr(cn, "SeqCond_");
                    // (ambience that runs all the time: not logged)
                    static const char* quiet[] = { "SeqAct_PlaySound", "SeqAct_Delay", "SeqAct_CameraShake", "SeqAct_Reverb",
                        "SeqAct_AmbientAudioZone", "SeqAct_PlayPlayerPositionalSound", "SeqAct_RandomSwitch", "SeqAct_Toggle",
                        "SeqAct_Gate", "TnSeqAct_AiUseInteract", "SeqAct_SetPostProcessChain" };
                    for (const char* q : quiet) if (!strcmp(cn, q)) op = false;
                    it = isOp.emplace(c, op ? 1 : 0).first;
                }
                if (!it->second) continue;
                char on[64];
                if (ObjName(objs[i], on, sizeof on) && !strncmp(on, "Default__", 9)) continue;
                auto k = known.find(objs[i]);
                auto lg = logged.find(objs[i]);
                ops.push_back({ objs[i], c, k != known.end() ? k->second : (int)ReadU32(objs[i] + actOff),
                                lg != logged.end() ? lg->second : 0 });
            }
        }
        if (ops.size() != g_kisOps.size()) Log("kismet: watching %d sequence ops", (int)ops.size());
        g_kisOps.swap(ops);
    }
    int lines = 0;
    for (auto& k : g_kisOps) {
        bool ok = false;
        int c = (int)ReadU32(k.op + actOff, &ok);
        if (!ok || c == k.count) continue;
        int was = k.count;
        k.count = c;
        if (ObjClass(k.op) != k.cls || !ObjOuter(k.op)) { k.logged = 99; continue; }   // freed (its memory reused)
        if (c < was || k.logged >= 5 || lines >= 40) continue;
        int& mc = mutedClass[k.cls];
        if (mc >= 60) continue;
        char cn[96] = "?", on[96] = "?", outer[96] = "?", text[1024] = "", s[512];
        // a level streamed out: its ops' memory is reused by objects of the same class before the list is rebuilt
        // (a count like an address, an outer that is no Sequence)
        ObjName(ObjClass(ObjOuter(k.op)), outer, sizeof outer);
        if (c > 1000000 || !strstr(outer, "Sequence")) { k.logged = 99; continue; }
        ObjName(k.cls, cn, sizeof cn);
        ObjName(k.op, on, sizeof on);
        ObjName(ObjOuter(k.op), outer, sizeof outer);
        int len = 0;
        if (commentOff >= 0) {
            FStr(k.op + commentOff, s, sizeof s);
            if (s[0]) {
                int k2 = _snprintf_s(text + len, sizeof text - len, _TRUNCATE, " //%s", s);
                if (k2 > 0) len += k2;
            }
        }
        // the class's own strings (the parent classes' are not found: the class chain is not decoded)
        auto st = strs.find(k.cls);
        bool objective = ContainsI(cn, "Objective") || ContainsI(cn, "Hint") || ContainsI(cn, "Tutorial");
        if (st != strs.end())
            for (int off : st->second) {
                FStr(k.op + off, s, sizeof s);
                if (!s[0] || len >= (int)sizeof text - 80) continue;
                int k2 = _snprintf_s(text + len, sizeof text - len, _TRUNCATE, " \"%s\"", s);
                if (k2 > 0) len += k2;
                if (objective) { std::lock_guard<std::mutex> lock(g_kisMutex); strcpy_s(g_lastObjective, s); }
            }
        k.logged++;
        mc++;
        Log("kismet: %s %s in %s ran (%d)%s%s", cn, on, outer, c, text, k.logged >= 5 || mc >= 60 ? " [muted now]" : "");
        lines++;
    }
}

static DWORD WINAPI KismetThread(LPVOID)
{
    for (;;) {
        Sleep(500);
        if (g_kisOn) KismetWatch();
    }
}

// ---- The Kismet graph: what a level script waits for ("op", "ops", "opsof")
// A struct's size: UScriptStruct +0x34 (low word; found by the dump of SeqOpOutputLink = 0x30, SeqVarLink = 0x38).
static int StructSize(const char* path) { uintptr_t s = FindObject(path); return s ? (int)(ReadU32(s + 0x34) & 0xFFFF) : 0; }

static uintptr_t ClassNamed(const char* n) { return FindObject(n, FindObject("Class")); }

// A class's parent: UStruct.SuperField, its offset found once from a known pair (SeqVar_Player -> SeqVar_Object).
// (engine.cpp's IsA goes through the Default__ objects: a name lookup per step, far too slow for scans)
static int SuperOff()
{
    static int superOff = -2;
    if (superOff == -2) {
        superOff = -1;
        uintptr_t child = ClassNamed("SeqVar_Player"), parent = ClassNamed("SeqVar_Object");
        for (int off = 0x20; child && parent && off <= 0x80; off += 4)
            if (ReadU32(child + off) == parent) { superOff = off; break; }
        Log("debug: class parent at +%X", superOff);
    }
    return superOff;
}
static bool ClassIsA(uintptr_t c, uintptr_t cls)
{
    int so = SuperOff();
    for (int g = 0; c && g < 64; g++) {
        if (c == cls) return true;
        if (so < 0) return false;
        c = ReadU32(c + so);
    }
    return false;
}
static bool ObjIsA(uintptr_t o, uintptr_t cls) { return o && ClassIsA(ObjClass(o), cls); }

// "what <hex> [n]": the object at an address (or n pointers from there): class and path
static void What(uintptr_t a, int n)
{
    for (int i = 0; i < std::max(n, 1) && i < 64; i++) {
        uintptr_t o = n > 0 ? ReadU32(a + i * 4) : a;
        char cn[96] = "?", path[256] = "?";
        if (o) { ObjName(ObjClass(o), cn, sizeof cn); ObjPath(o, path, sizeof path); }
        Log("what: %08X %s %s", (unsigned)o, cn, o ? path : "null");
    }
}

// "subclasses <Class> [max]": every loaded class under a class (the game's ability classes: TnAbility), each with its
// parent - script classes are all loaded at start, so any level lists them all
static void ListSubclasses(const char* name, int max)
{
    uintptr_t base = ClassNamed(name), meta = FindObject("Class");
    int so = SuperOff();
    if (!base || so < 0) { Log("subclasses: no class %s", name); return; }
    int n = 0;
    char cn[128], pn[128];
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        uintptr_t o = ObjAt(i);
        if (!o || o == base || ObjClass(o) != meta || !ClassIsA(o, base)) continue;
        if (n++ >= max) continue;
        uintptr_t p = ReadU32(o + so);
        ObjName(o, cn, sizeof cn);
        strcpy_s(pn, "-");
        if (p) ObjName(p, pn, sizeof pn);
        Log("subclasses: %s < %s", cn, pn);
    }
    Log("subclasses: %d under %s", n, name);
}

// "tech [fill]": the pawn's abilities (the T.E.C.H. items at kBaseEquipmentIndex 4 / 5: d-pad left / right), their resource and what
// they need; fill sets the resource to that (at least 1) so a test has both T.E.C.H. items.
static void Tech(bool fill)
{
    static const int manager = PropOffset("TransGame.TnPawn.AbilityManager");
    static const int abilities = PropOffset("TransGame.TnAbilityManager.Abilities");
    static const int resource = PropOffset("TransGame.TnAbility.CurrentResource");
    static const int resourceData = PropOffset("TransGame.TnAbility.CurrentResourceData");
    static const int required = PropOffset("TransGame.TnAbility.AbilityResourceData.ResourceRequired");
    uintptr_t pawn = CameraFirstPersonPawn();
    if (!pawn || manager <= 0 || abilities <= 0 || resource <= 0 || resourceData <= 0 || required < 0) {
        Log("tech: no pawn / offsets"); return;
    }
    uintptr_t m = ReadU32(pawn + manager), data = m ? ReadU32(m + abilities) : 0;
    unsigned count = m ? ReadU32(m + abilities + 4) : 0;
    Log("tech: manager %08X, %u abilities", (unsigned)m, count);
    for (unsigned i = 0; data && i < count && i < 8; i++) {
        uintptr_t a = ReadU32(data + i * 4);
        char cn[96] = "-", an[96] = "-";
        if (a) { ObjName(ObjClass(a), cn, sizeof cn); ObjName(a, an, sizeof an); }
        uint32_t cb = a ? ReadU32(a + resource) : 0, rb = a ? ReadU32(a + resourceData + required) : 0;
        float cur, req;
        memcpy(&cur, &cb, 4); memcpy(&req, &rb, 4);
        Log("tech: [%u] %08X %s (%s): resource %.2f, needs %.2f", i, (unsigned)a, cn, an, cur, req);
        if (fill && a && (i == 0 || i == kBaseEquipmentIndex || i == kBaseEquipmentIndex + 1) && cur < std::max(req, 1.0f)) {
            float f = std::max(req, 1.0f);
            SIZE_T put = 0;
            bool ok = WriteProcessMemory(GetCurrentProcess(), (LPVOID)(a + resource), &f, 4, &put) && put == 4;
            Log("tech: [%u] resource -> %.2f %s", i, f, ok ? "" : "FAILED");
        }
    }
    Log("tech: slots %u (1 offensive, 2 defensive)", WeaponsEquipmentSlots());
}

// "smcs [filter] [max]": the StaticMeshComponents (and subclasses) loaded, no class defaults - each with its owner, its
// mesh and whether it is hidden; the filter matches the component's, its owner's or its mesh's name (T.E.C.H.: is
// there one to borrow for an item's own model)
static void ListMeshComponents(const char* filter, int max)
{
    static const int meshOff = PropOffset("Engine.StaticMeshComponent.StaticMesh");
    static const int ownerOff = PropOffset("Engine.ActorComponent.Owner");
    static uint32_t hgMask;
    static const int hgOff = PropOffset("Engine.PrimitiveComponent.HiddenGame", &hgMask);
    uintptr_t base = FindObject("StaticMeshComponent", FindObject("Class"));
    int so = SuperOff();
    if (!base || so < 0 || meshOff <= 0 || ownerOff <= 0) { Log("smcs: no StaticMeshComponent / offsets"); return; }
    int n = 0, all = 0;
    char cn[96], on[128], mp[256], own[128];
    for (uint32_t i = 0, cnt = ObjCount(); i < cnt; i++) {
        uintptr_t o = ObjAt(i);
        if (!o) continue;
        uintptr_t c = ObjClass(o);
        int up = 0;
        while (c && c != base && up++ < 8) c = ReadU32(c + so);
        if (c != base) continue;
        if (!ObjName(o, on, sizeof on) || !strncmp(on, "Default__", 9)) continue;
        all++;
        uintptr_t owner = ReadU32(o + ownerOff), mesh = ReadU32(o + meshOff);
        strcpy_s(mp, "-"); strcpy_s(own, "-"); cn[0] = 0;
        if (mesh) ObjPath(mesh, mp, sizeof mp);
        if (owner) ObjName(owner, own, sizeof own);
        ObjName(ObjClass(o), cn, sizeof cn);
        if (filter && filter[0] && !ContainsI(on, filter) && !ContainsI(own, filter) && !ContainsI(mp, filter)) continue;
        if (n++ >= max) continue;
        bool hidden = hgOff > 0 && (ReadU32(o + hgOff) & hgMask);
        Log("smcs: %08X %s %s owner %08X %s mesh %s%s", (unsigned)o, cn, on, (unsigned)owner, own, mp, hidden ? " HIDDEN" : "");
    }
    Log("smcs: %d shown of %d matching, %d in all", std::min(n, max), n, all);
}

// "props <obj> [filter]": an object's property values, its class's own first, then the parents'. The fields of a
// UStruct: Children at SuperField + 8, each UField's Next at +0x2C (found by dumping SeqOpOutputLink).
static void Props(uintptr_t o, const char* filter)
{
    int so = SuperOff();
    if (!o || so < 0) { Log("props: no object %08X", (unsigned)o); return; }
    int shown = 0;
    char cn[96], pn[96], tn[64], val[300];
    for (uintptr_t c = ObjClass(o); c && shown < 200; c = ReadU32(c + so)) {
        ObjName(c, cn, sizeof cn);
        int g = 0;
        for (uintptr_t p = ReadU32(c + so + 8); p && g < 3000 && shown < 200; p = ReadU32(p + 0x2C), g++) {
            tn[0] = 0;
            ObjName(ObjClass(p), tn, sizeof tn);
            if (!strstr(tn, "Property")) continue;
            ObjName(p, pn, sizeof pn);
            if (filter && filter[0] && !ContainsI(pn, filter)) continue;
            uint32_t pk = ReadU32(p + 0x30);
            int off = (int)(pk >> 20), size = (int)((pk >> 10) & 0x3FF);
            uintptr_t at = o + off;
            val[0] = 0;
            if (!strcmp(tn, "BoolProperty")) sprintf_s(val, "%d", (ReadU32(at) & ReadU32(p + 0x40)) ? 1 : 0);
            else if (!strcmp(tn, "IntProperty")) sprintf_s(val, "%d", (int)ReadU32(at));
            else if (!strcmp(tn, "FloatProperty")) sprintf_s(val, "%g", RdF(at));
            else if (!strcmp(tn, "ByteProperty")) sprintf_s(val, "%u", ReadU32(at) & 0xFF);
            else if (!strcmp(tn, "NameProperty")) FNameStr(ReadU32(at), val, sizeof val);
            else if (!strcmp(tn, "StrProperty")) { val[0] = '"'; FStr(at, val + 1, sizeof val - 2); strcat_s(val, "\""); }
            else if (strstr(tn, "ObjectProperty") || !strcmp(tn, "ComponentProperty") || !strcmp(tn, "ClassProperty")) {
                uintptr_t v = ReadU32(at);
                char vn[128] = "none";
                if (v) ObjName(v, vn, sizeof vn);
                sprintf_s(val, "%08X %s", (unsigned)v, vn);
            } else if (!strcmp(tn, "ArrayProperty")) sprintf_s(val, "data %08X num %d", ReadU32(at), (int)ReadU32(at + 4));
            else if (!strcmp(tn, "StructProperty") && size == 12) sprintf_s(val, "(%g %g %g | %d %d %d)", RdF(at), RdF(at + 4),
                RdF(at + 8), (int)ReadU32(at), (int)ReadU32(at + 4), (int)ReadU32(at + 8));
            else sprintf_s(val, "size %d", size);
            Log("props: +%03X %s.%s %s = %s", off, cn, pn, tn, val);
            shown++;
        }
    }
    Log("props: %d shown", shown);
}

// Calls fn for each object whose class is (a subclass of) cls; the class test is cached per class.
template <class F> static void ForEachObjOf(uintptr_t cls, F fn)
{
    static std::unordered_map<uintptr_t, std::unordered_map<uintptr_t, bool>> cache;
    auto& isA = cache[cls];
    const uint32_t kRun = 4096;
    static uintptr_t objs[kRun];
    static uint16_t ids[kRun];
    char on[16];
    for (uint32_t first = 0, cnt = ObjCount(); first < cnt;) {
        uint32_t got = ObjRun(first, kRun, objs, ids);
        if (!got) break;
        first += got;
        for (uint32_t i = 0; i < got; i++) {
            if (!objs[i] || ids[i] == 0xFFFF) continue;
            uintptr_t c = ClassById(ids[i]);
            if (!c) continue;
            auto it = isA.find(c);
            if (it == isA.end()) it = isA.emplace(c, ClassIsA(c, cls)).first;
            if (!it->second) continue;
            if (ObjName(objs[i], on, sizeof on) && !strncmp(on, "Default_", 8)) continue;
            if (!fn(objs[i])) return;
        }
    }
}



static void VarText(uintptr_t v, char* out, int n)
{
    static int oObj = PropOffset("Engine.SeqVar_Object.ObjValue"), oInt = PropOffset("Engine.SeqVar_Int.IntValue"),
        oFlt = PropOffset("Engine.SeqVar_Float.FloatValue"), oStr = PropOffset("Engine.SeqVar_String.StrValue"),
        oBool = PropOffset("Engine.SeqVar_Bool.bValue"), oNamed = PropOffset("Engine.SeqVar_Named.FindVarName");
    static uintptr_t cObj = ClassNamed("SeqVar_Object");
    char cn[64] = "?", s[200] = "";
    ObjName(ObjClass(v), cn, sizeof cn);
    if (cObj && oObj >= 0 && ObjIsA(v, cObj)) {
        uintptr_t o = ReadU32(v + oObj);
        if (o) ObjName(o, s, sizeof s); else strcpy_s(s, "none");
    } else if (!strcmp(cn, "SeqVar_Int") && oInt >= 0) sprintf_s(s, "%d", (int)ReadU32(v + oInt));
    else if (!strcmp(cn, "SeqVar_Float") && oFlt >= 0) sprintf_s(s, "%.2f", RdF(v + oFlt));
    else if (!strcmp(cn, "SeqVar_Bool") && oBool >= 0) sprintf_s(s, "%d", (int)ReadU32(v + oBool));
    else if (!strcmp(cn, "SeqVar_String") && oStr >= 0) { s[0] = '"'; FStr(v + oStr, s + 1, sizeof s - 2); strcat_s(s, "\""); }
    else if (!strcmp(cn, "SeqVar_Named") && oNamed >= 0) { s[0] = '@'; FNameStr(ReadU32(v + oNamed), s + 1, sizeof s - 1); }
    _snprintf_s(out, n, _TRUNCATE, "%s=%s", cn + (strncmp(cn, "SeqVar_", 7) ? 0 : 7), s);
}

static void OpShort(uintptr_t op, char* out, int n)
{
    static int oAct = PropOffset("Engine.SequenceOp.ActivateCount"), oCom = PropOffset("Engine.SequenceObject.ObjComment");
    char on[96] = "?", cn[64] = "?", com[160] = "";
    ObjName(op, on, sizeof on);
    ObjName(ObjClass(op), cn, sizeof cn);
    if (oCom >= 0) FStr(op + oCom, com, sizeof com);
    _snprintf_s(out, n, _TRUNCATE, "%08X %s (%s) ran %d%s%s", (unsigned)op, on, cn, oAct >= 0 ? (int)ReadU32(op + oAct) : -1,
                com[0] ? " //" : "", com);
}

// Each link of an op's outputs -> fn(output index, the output link element, the linked op, its input index)
template <class F> static void OutLinks(uintptr_t op, F fn)
{
    static int oOut = PropOffset("Engine.SequenceOp.OutputLinks"), sOut = StructSize("Engine.SequenceOp.SeqOpOutputLink"),
        sOI = StructSize("Engine.SequenceOp.SeqOpOutputInputLink");
    if (oOut < 0 || sOut <= 0 || sOI <= 0) return;
    uintptr_t data = ReadU32(op + oOut);
    int n = (int)ReadU32(op + oOut + 4);
    for (int j = 0; data && j < n && j < 32; j++) {
        uintptr_t el = data + j * sOut, ld = ReadU32(el);
        int m = (int)ReadU32(el + 4);
        for (int k = 0; ld && k < m && k < 64; k++) fn(j, el, ReadU32(ld + k * sOI), (int)ReadU32(ld + k * sOI + 4));
    }
}

static void OpDump(uintptr_t op)
{
    static int oIn = PropOffset("Engine.SequenceOp.InputLinks"), sIn = StructSize("Engine.SequenceOp.SeqOpInputLink"),
        oInDesc = PropOffset("Engine.SequenceOp.SeqOpInputLink.LinkDesc"),
        oOutDesc = PropOffset("Engine.SequenceOp.SeqOpOutputLink.LinkDesc"),
        oVar = PropOffset("Engine.SequenceOp.VariableLinks"), sVar = StructSize("Engine.SequenceOp.SeqVarLink"),
        oVarDesc = PropOffset("Engine.SequenceOp.SeqVarLink.LinkDesc"), oVarList = PropOffset("Engine.SequenceOp.SeqVarLink.LinkedVariables"),
        oOrig = PropOffset("Engine.SequenceEvent.Originator"), oTrig = PropOffset("Engine.SequenceEvent.TriggerCount"),
        oMaxTrig = PropOffset("Engine.SequenceEvent.MaxTriggerCount");
    static uint32_t enMask;
    static int oEn = PropOffset("Engine.SequenceEvent.bEnabled", &enMask);
    static uintptr_t cOp = ClassNamed("SequenceOp"), cEvent = ClassNamed("SequenceEvent");
    if (!op || !cOp || !ObjIsA(op, cOp)) { Log("op: %08X is not a sequence op", (unsigned)op); return; }
    char line[1024], s[256], outer[96] = "?";
    OpShort(op, line, sizeof line);
    ObjName(ObjOuter(op), outer, sizeof outer);
    Log("op: %s in %s", line, outer);
    if (cEvent && ObjIsA(op, cEvent)) {
        uintptr_t org = oOrig >= 0 ? ReadU32(op + oOrig) : 0;
        s[0] = 0;
        if (org) ObjName(org, s, sizeof s);
        Log("op:   event of %s, triggered %d of max %d, enabled %d", org ? s : "-", oTrig >= 0 ? (int)ReadU32(op + oTrig) : -1,
            oMaxTrig >= 0 ? (int)ReadU32(op + oMaxTrig) : -1, oEn >= 0 ? (int)((ReadU32(op + oEn) & enMask) != 0) : -1);
    }
    uintptr_t d = oIn >= 0 ? ReadU32(op + oIn) : 0;
    int n = oIn >= 0 ? (int)ReadU32(op + oIn + 4) : 0;
    int len = _snprintf_s(line, sizeof line, _TRUNCATE, "op:   in:");
    if (len < 0) len = 0;
    for (int j = 0; d && sIn > 0 && j < n && j < 16; j++) {
        FStr(d + j * sIn + (oInDesc >= 0 ? oInDesc : 0), s, sizeof s);
        int k2 = _snprintf_s(line + len, sizeof line - len, _TRUNCATE, " [%d]\"%s\"", j, s);
        if (k2 > 0) len += k2;
        else break;
    }
    Log("%s", line);
    int outs = 0;
    OutLinks(op, [&](int, uintptr_t el, uintptr_t to, int idx) {
        char t[512];
        FStr(el + (oOutDesc >= 0 ? oOutDesc : 0xC), s, sizeof s);
        OpShort(to, t, sizeof t);
        Log("op:   out \"%s\" -> [%d] %s", s, idx, t);
        outs++;
    });
    if (!outs) Log("op:   no outputs linked");
    d = oVar >= 0 ? ReadU32(op + oVar) : 0;
    n = oVar >= 0 ? (int)ReadU32(op + oVar + 4) : 0;
    for (int j = 0; d && sVar > 0 && oVarList >= 0 && j < n && j < 16; j++) {
        uintptr_t el = d + j * sVar, lv = ReadU32(el + oVarList);
        int m = (int)ReadU32(el + oVarList + 4);
        FStr(el + (oVarDesc >= 0 ? oVarDesc : 0x10), s, sizeof s);
        len = sprintf_s(line, "op:   var \"%s\":", s);
        for (int k = 0; lv && k < m && k < 12 && len < (int)sizeof line - 220; k++) {
            char vt[200];
            VarText(ReadU32(lv + k * 4), vt, sizeof vt);
            len += sprintf_s(line + len, sizeof line - len, " %s", vt);
        }
        Log("%s", line);
    }
    // the ops whose outputs lead here
    int from = 0;
    ForEachObjOf(cOp, [&](uintptr_t o) {
        OutLinks(o, [&](int, uintptr_t el, uintptr_t to, int idx) {
            if (to != op || from >= 24) return;
            char t[512];
            FStr(el + (oOutDesc >= 0 ? oOutDesc : 0xC), s, sizeof s);
            OpShort(o, t, sizeof t);
            Log("op:   from %s \"%s\" -> [%d]", t, s, idx);
            from++;
        });
        return true;
    });
}

// ops whose name, class or comment contain a text
static void OpsFind(const char* text, int max)
{
    static uintptr_t cOp = ClassNamed("SequenceOp");
    static int oCom = PropOffset("Engine.SequenceObject.ObjComment");
    static int oSend = PropOffset("Engine.SeqAct_ActivateRemoteEvent.EventName"),
        oRecv = PropOffset("Engine.SeqEvent_RemoteEvent.EventName");
    int found = 0;
    if (!cOp) return;
    ForEachObjOf(cOp, [&](uintptr_t o) {
        char on[96] = "", cn[64] = "", com[200] = "", ev[96] = "", line[512];
        ObjName(o, on, sizeof on);
        ObjName(ObjClass(o), cn, sizeof cn);
        if (oCom >= 0) FStr(o + oCom, com, sizeof com);
        // a remote event's name too (the sender and the receiver of "OpenElevatorTopHatch")
        int oEv = !strcmp(cn, "SeqAct_ActivateRemoteEvent") ? oSend : !strcmp(cn, "SeqEvent_RemoteEvent") ? oRecv : -1;
        if (oEv >= 0) FNameStr(ReadU32(o + oEv), ev, sizeof ev);
        if (!ContainsI(on, text) && !ContainsI(cn, text) && !ContainsI(com, text) && !ContainsI(ev, text)) return true;
        OpShort(o, line, sizeof line);
        if (ev[0]) Log("ops: %s  event \"%s\"", line, ev);
        else Log("ops: %s", line);
        return ++found < max;
    });
    Log("ops: %d shown (%s)", found, text);
}

// ops that use an actor: an event it originates, or a variable holding it
static void OpsOf(uintptr_t actor)
{
    static uintptr_t cOp = ClassNamed("SequenceOp"), cObj = ClassNamed("SeqVar_Object"), cEvent = ClassNamed("SequenceEvent");
    static int oObj = PropOffset("Engine.SeqVar_Object.ObjValue"), oOrig = PropOffset("Engine.SequenceEvent.Originator"),
        oVar = PropOffset("Engine.SequenceOp.VariableLinks"), sVar = StructSize("Engine.SequenceOp.SeqVarLink"),
        oVarList = PropOffset("Engine.SequenceOp.SeqVarLink.LinkedVariables");
    if (!actor || !cOp || !cObj || oObj < 0 || oVarList < 0) { Log("opsof: nothing (%08X)", (unsigned)actor); return; }
    std::vector<uintptr_t> vars;
    ForEachObjOf(cObj, [&](uintptr_t v) { if (ReadU32(v + oObj) == actor) vars.push_back(v); return true; });
    int found = 0;
    ForEachObjOf(cOp, [&](uintptr_t o) {
        bool uses = cEvent && oOrig >= 0 && ReadU32(o + oOrig) == actor && ObjIsA(o, cEvent);
        uintptr_t d = oVar >= 0 ? ReadU32(o + oVar) : 0;
        int n = oVar >= 0 ? (int)ReadU32(o + oVar + 4) : 0;
        for (int j = 0; !uses && d && sVar > 0 && j < n && j < 16; j++) {
            uintptr_t lv = ReadU32(d + j * sVar + oVarList);
            int m = (int)ReadU32(d + j * sVar + oVarList + 4);
            for (int k = 0; lv && k < m && k < 32; k++)
                if (std::find(vars.begin(), vars.end(), (uintptr_t)ReadU32(lv + k * 4)) != vars.end()) { uses = true; break; }
        }
        if (!uses) return true;
        char line[512];
        OpShort(o, line, sizeof line);
        Log("opsof: %s", line);
        return ++found < 40;
    });
    Log("opsof: %d ops use it (%d variables hold it)", found, (int)vars.size());
}

// Kismet events that can still fire (enabled, triggered below their max) whose originator is an actor within
// <m> of the player, nearest first: where the level waits for the player (a touch volume, a use, a death...).
// Each with the ops its outputs lead to.
// A volume's place is its pivot, which can sit far from its brush: use the brush's bounds centre when it has one.
static bool TriggerXYZ(uintptr_t org, float* q)
{
    static int oBrush = PropOffset("Engine.Brush.BrushComponent"), oBounds = PropOffset("Engine.PrimitiveComponent.Bounds");
    static uintptr_t cBrush = ClassNamed("Brush");
    if (!ActorXYZ(org, q)) return false;
    if (oBrush < 0 || oBounds < 0 || !ObjIsA(org, cBrush)) return true;
    uintptr_t c = ReadU32(org + oBrush);
    float b[3] = { c ? RdF(c + oBounds) : 0, c ? RdF(c + oBounds + 4) : 0, c ? RdF(c + oBounds + 8) : 0 };
    if (c && (b[0] || b[1] || b[2])) { q[0] = b[0]; q[1] = b[1]; q[2] = b[2]; }
    return true;
}

static void Triggers(float metres, const char* filter)
{
    static uintptr_t cEvent = ClassNamed("SequenceEvent");
    static int oOrig = PropOffset("Engine.SequenceEvent.Originator"), oTrig = PropOffset("Engine.SequenceEvent.TriggerCount"),
        oMaxTrig = PropOffset("Engine.SequenceEvent.MaxTriggerCount");
    static uint32_t enMask;
    static int oEn = PropOffset("Engine.SequenceEvent.bEnabled", &enMask);
    uintptr_t pawn = CameraPlayerPawn();
    float p[3];
    if (!cEvent || oOrig < 0 || !pawn || !ActorXYZ(pawn, p)) { Log("triggers: no player or no events"); return; }
    struct Hit { uintptr_t ev, org; float d; };
    std::vector<Hit> hits;
    float r = metres * g_cfg.worldScale;
    ForEachObjOf(cEvent, [&](uintptr_t e) {
        uintptr_t org = ReadU32(e + oOrig);
        float q[3];
        if (!org || org == pawn || !TriggerXYZ(org, q)) return true;
        if (oEn >= 0 && !(ReadU32(e + oEn) & enMask)) return true;
        int t = oTrig >= 0 ? (int)ReadU32(e + oTrig) : 0, mx = oMaxTrig >= 0 ? (int)ReadU32(e + oMaxTrig) : 0;
        if (mx > 0 && t >= mx) return true;
        float d = sqrtf((q[0] - p[0]) * (q[0] - p[0]) + (q[1] - p[1]) * (q[1] - p[1]) + (q[2] - p[2]) * (q[2] - p[2]));
        if (d > r) return true;
        if (filter[0]) {
            char en[96] = "", cn[64] = "", on[96] = "";
            ObjName(e, en, sizeof en);
            ObjName(ObjClass(org), cn, sizeof cn);
            ObjName(org, on, sizeof on);
            if (!ContainsI(en, filter) && !ContainsI(cn, filter) && !ContainsI(on, filter)) return true;
        }
        hits.push_back({ e, org, d });
        return true;
    });
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.d < b.d; });
    float body = CameraBodyYawDeg();
    for (int i = 0; i < (int)hits.size() && i < 16; i++) {
        float q[3];
        TriggerXYZ(hits[i].org, q);
        float bearing = atan2f(q[1] - p[1], q[0] - p[0]) * 57.29578f - body;
        while (bearing > 180) bearing -= 360;
        while (bearing < -180) bearing += 360;
        char en[96] = "?", on[96] = "?", line[600];
        ObjName(hits[i].ev, en, sizeof en);
        ObjName(hits[i].org, on, sizeof on);
        int len = _snprintf_s(line, _TRUNCATE, "triggers: %5.1f m %+4.0f deg %+5.1f up  %s of %s (%.0f %.0f %.0f) ->",
                              hits[i].d / g_cfg.worldScale, bearing, (q[2] - p[2]) / g_cfg.worldScale, en, on, q[0], q[1], q[2]);
        int outs = 0;
        OutLinks(hits[i].ev, [&](int, uintptr_t, uintptr_t to, int) {
            char tn[96] = "?";
            if (outs++ >= 3 || len < 0 || len > (int)sizeof line - 100) return;
            ObjName(to, tn, sizeof tn);
            int k = _snprintf_s(line + len, sizeof line - len, _TRUNCATE, " %s", tn);
            if (k > 0) len += k;
        });
        Log("%s", line);
    }
    Log("triggers: %d events can fire within %.0f m (%s)", (int)hits.size(), metres, filter[0] ? filter : "all");
}

// ---- probe: a thiscall function's calls - ecx, the arguments, the return value and the 3 dwords it points to ----
struct Probe { void* at; void* orig; volatile long left; };
static Probe g_probe[4];

static void ProbeLog(int s, uintptr_t ecx, const uintptr_t* a, int n, uintptr_t ret)
{
    if (InterlockedDecrement(&g_probe[s].left) < 0) { g_probe[s].left = 0; return; }
    char line[400];
    int l = _snprintf_s(line, sizeof line, _TRUNCATE, "probe: exe+%X ecx=%08X", (unsigned)((uintptr_t)g_probe[s].at - g_exeLo), (unsigned)ecx);
    if (l < 0) l = 0;
    for (int i = 0; i < n; i++) {
        int k = _snprintf_s(line + l, sizeof line - l, _TRUNCATE, " a%d=%08X", i + 1, (unsigned)a[i]);
        if (k > 0) l += k; else { l = -1; break; }
    }
    uint32_t d[3];
    SIZE_T got = 0;
    if (l >= 0) {
        int k = _snprintf_s(line + l, sizeof line - l, _TRUNCATE, " ret=%08X", (unsigned)ret);
        if (k > 0) l += k; else l = -1;
    }
    if (l >= 0 && ReadProcessMemory(GetCurrentProcess(), (LPCVOID)ret, d, 12, &got) && got == 12) {
        int k = _snprintf_s(line + l, sizeof line - l, _TRUNCATE, " [ret] %g %g %g (%d %d %d)", *(float*)&d[0], *(float*)&d[1],
                            *(float*)&d[2], (int)d[0], (int)d[1], (int)d[2]);
        if (k > 0) l += k; else l = -1;
    }
    if (l >= 0 && n > 0 && a[0] != ret && ReadProcessMemory(GetCurrentProcess(), (LPCVOID)a[0], d, 12, &got) && got == 12)
        _snprintf_s(line + l, sizeof line - l, _TRUNCATE, " [a1] %g %g %g (%d %d %d)", *(float*)&d[0], *(float*)&d[1],
                    *(float*)&d[2], (int)d[0], (int)d[1], (int)d[2]);
    Log("%s", line);
}

typedef uintptr_t(__thiscall* Fn0)(uintptr_t);
typedef uintptr_t(__thiscall* Fn1)(uintptr_t, uintptr_t);
typedef uintptr_t(__thiscall* Fn2)(uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t(__thiscall* Fn3)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t(__thiscall* Fn4)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
template <int S> uintptr_t __fastcall PH0(uintptr_t c, uintptr_t)
{ uintptr_t r = ((Fn0)g_probe[S].orig)(c); ProbeLog(S, c, nullptr, 0, r); return r; }
template <int S> uintptr_t __fastcall PH1(uintptr_t c, uintptr_t, uintptr_t a1)
{ uintptr_t r = ((Fn1)g_probe[S].orig)(c, a1); uintptr_t a[] = { a1 }; ProbeLog(S, c, a, 1, r); return r; }
template <int S> uintptr_t __fastcall PH2(uintptr_t c, uintptr_t, uintptr_t a1, uintptr_t a2)
{ uintptr_t r = ((Fn2)g_probe[S].orig)(c, a1, a2); uintptr_t a[] = { a1, a2 }; ProbeLog(S, c, a, 2, r); return r; }
template <int S> uintptr_t __fastcall PH3(uintptr_t c, uintptr_t, uintptr_t a1, uintptr_t a2, uintptr_t a3)
{ uintptr_t r = ((Fn3)g_probe[S].orig)(c, a1, a2, a3); uintptr_t a[] = { a1, a2, a3 }; ProbeLog(S, c, a, 3, r); return r; }
template <int S> uintptr_t __fastcall PH4(uintptr_t c, uintptr_t, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4)
{ uintptr_t r = ((Fn4)g_probe[S].orig)(c, a1, a2, a3, a4); uintptr_t a[] = { a1, a2, a3, a4 }; ProbeLog(S, c, a, 4, r); return r; }

template <int S> static void* ProbeHook(int n)
{
    void* h[] = { (void*)PH0<S>, (void*)PH1<S>, (void*)PH2<S>, (void*)PH3<S>, (void*)PH4<S> };
    return h[n];
}

// probe <hex> <nargs 0..4> [calls]: logs the next calls (default 10); the same address again re-arms it
static void ProbeSet(uintptr_t at, int n, int calls)
{
    if (n < 0 || n > 4 || !InExe(at)) { Log("probe: %08X / %d args not usable (exe code, 0..4 args)", (unsigned)at, n); return; }
    for (auto& p : g_probe) if (p.at == (void*)at) { p.left = calls; Log("probe: exe+%X re-armed (%d calls)", (unsigned)(at - g_exeLo), calls); return; }
    for (int s = 0; s < 4; s++) {
        if (g_probe[s].at) continue;
        void* hook = s == 0 ? ProbeHook<0>(n) : s == 1 ? ProbeHook<1>(n) : s == 2 ? ProbeHook<2>(n) : ProbeHook<3>(n);
        g_probe[s].left = calls;
        if (MH_CreateHook((void*)at, hook, &g_probe[s].orig) != MH_OK || MH_EnableHook((void*)at) != MH_OK) {
            Log("probe: hooking exe+%X failed", (unsigned)(at - g_exeLo));
            return;
        }
        g_probe[s].at = (void*)at;
        Log("probe: exe+%X hooked (%d args, %d calls)", (unsigned)(at - g_exeLo), n, calls);
        return;
    }
    Log("probe: all 4 slots used (unprobe)");
}

static void ProbeOffAll()
{
    for (auto& p : g_probe) if (p.at) { p.left = 0; MH_DisableHook(p.at); MH_RemoveHook(p.at); p = {}; }
    Log("probe: all removed");
}

// ---- dmgspy <ms>: temporary/diagnostic trace of ProcessEvent + AActor::TakeDamage ----
static volatile DWORD g_dmgSpyUntil = 0;
typedef void(__thiscall* DmgSpyVoidFn)(void* ecx);
static DmgSpyVoidFn g_origDmgSpySpawnNext = nullptr;
typedef void*(__thiscall* DmgSpySpawnExpFn)(void* ecx, const float* off, uint32_t bSpec, float delay);
static DmgSpySpawnExpFn g_origDmgSpySpawnExp = nullptr;
typedef void(__thiscall* DmgSpyExplodeFn)(void* ecx, const float* hitLoc, const float* hitNorm);
static DmgSpyExplodeFn g_origDmgSpyExplode = nullptr;
typedef void(__thiscall* DmgSpyTDFn)(
    void* targetVfs, float damage, void* instigatorVfs, const float* hitLocation,
    const float* momentum, void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs);
struct DmgSpyTDSlot { uintptr_t fnAddr; DmgSpyTDFn orig; };
static DmgSpyTDSlot g_dmgSpyTD[6] = {};
static DmgSpyTDFn g_dmgSpyTDPrimary = nullptr;
static const char* ModuleAt(const void* p, char* buf, size_t n);

static void __fastcall HookDmgSpySpawnNext(void* ecx, void* /*edx*/)
{
    DWORD until = g_dmgSpyUntil;
    if (until && (int)(until - GetTickCount()) > 0 && ecx) {
        uintptr_t vfs = (uintptr_t)ecx;
        uintptr_t uobj = vfs - 0x10;
        int cnt = (int)ReadU32(uobj + 0x14C);
        float firstD = 0.0f, spD = 0.0f;
        ReadMem(uobj + 0x138, &firstD, 4);
        ReadMem(uobj + 0x134, &spD, 4);
        char on[96] = "?", st[256] = "";
        ObjName(uobj, on, sizeof on);
        StackTrace((uintptr_t)&ecx - 4, 240, 20, st, sizeof st);
        Log("dmgspy: SpawnNextExplosion on %s (%08X) cnt=%d firstD=%.3f spD=%.3f stack:%s",
            on, (unsigned)uobj, cnt, firstD, spD, st);
    }
    if (g_origDmgSpySpawnNext) g_origDmgSpySpawnNext(ecx);
}

static void* __fastcall HookDmgSpySpawnExp(void* ecx, void* /*edx*/, const float* off, uint32_t bSpec, float delay)
{
    void* r = g_origDmgSpySpawnExp ? g_origDmgSpySpawnExp(ecx, off, bSpec, delay) : nullptr;
    DWORD until = g_dmgSpyUntil;
    if (until && (int)(until - GetTickCount()) > 0) {
        float ox = off ? off[0] : 0.0f, oy = off ? off[1] : 0.0f, oz = off ? off[2] : 0.0f;
        char on[96] = "?";
        if (ecx) ObjName((uintptr_t)ecx - 0x10, on, sizeof on);
        Log("dmgspy: SpawnExp on %s off=(%.0f %.0f %.0f) spec=%u delay=%.3f -> ret=%p",
            on, ox, oy, oz, bSpec, delay, r);
    }
    return r;
}

static void __fastcall HookDmgSpyExplode(void* ecx, void* /*edx*/, const float* hitLoc, const float* hitNorm)
{
    DWORD until = g_dmgSpyUntil;
    if (until && (int)(until - GetTickCount()) > 0 && ecx) {
        uintptr_t proj = (uintptr_t)ecx - 0x10;
        char pn[96] = "?", dn[64] = "?", mn[64] = "?", st[384] = "";
        ObjName(proj, pn, sizeof pn);
        uintptr_t pData = ReadU32(proj + 0x1D4);
        uintptr_t mData = ReadU32(proj + 0x24C);
        if (pData) ObjName(pData, dn, sizeof dn);
        if (mData) ObjName(mData, mn, sizeof mn);
        float loc[3] = {}, fuse[2] = {};
        ReadMem(proj + 0xE4, loc, 12);
        if (mData) ReadMem(mData + 0x90, fuse, 8);
        float fuseSp[2] = {};
        if (pData) ReadMem(pData + 0x90, fuseSp, 8);
        float hlx = hitLoc ? hitLoc[0] : 0.0f, hly = hitLoc ? hitLoc[1] : 0.0f, hlz = hitLoc ? hitLoc[2] : 0.0f;
        float fuseMax = 0.0f, lifeSpan = 0.0f;
        ReadMem(proj + 0x264, &fuseMax, 4);
        ReadMem(proj + 0xA8, &lifeSpan, 4);
        StackTrace((uintptr_t)&hitLoc - 4, 300, 28, st, sizeof st);
        Log("dmgspy: EXPLODE %s (%08X) pos=(%.0f %.0f %.0f) hit=(%.0f %.0f %.0f) data=%s(fuse=%.3f,%.3f) mpData=%s(fuse=%.3f,%.3f) fuseMax=%.3f life=%.3f stack:%s",
            pn, (unsigned)proj, loc[0], loc[1], loc[2], hlx, hly, hlz,
            dn, fuseSp[0], fuseSp[1], mn, fuse[0], fuse[1], fuseMax, lifeSpan, st);
    }
    if (g_origDmgSpyExplode) g_origDmgSpyExplode(ecx, hitLoc, hitNorm);
}

template <int I>
static void __fastcall HookDmgSpyTD(
    void* targetVfs, void* /*edx*/,
    float damage, void* instigatorVfs, const float* hitLocation, const float* momentum,
    void* damageTypeClassVfs, const void* traceHitInfo, void* damageCauserVfs)
{
    DWORD until = g_dmgSpyUntil;
    if (until && (int)(until - GetTickCount()) > 0 && damage > 0.0f) {
        uintptr_t target = ((uintptr_t)targetVfs >= 0x10000) ? ((uintptr_t)targetVfs - 0x10) : 0;
        uintptr_t causer = ((uintptr_t)damageCauserVfs >= 0x10000) ? ((uintptr_t)damageCauserVfs - 0x10) : 0;
        uintptr_t dt = ((uintptr_t)damageTypeClassVfs >= 0x10000) ? ((uintptr_t)damageTypeClassVfs - 0x10) : 0;
        char tCls[64] = "?", tName[64] = "?", dtName[64] = "?", cName[64] = "?";
        if (target) { ObjName(ObjClass(target), tCls, sizeof tCls); ObjName(target, tName, sizeof tName); }
        if (dt) ObjName(dt, dtName, sizeof dtName);
        if (causer) ObjName(causer, cName, sizeof cName);
        char mod[64] = "?", stack[384] = "";
        ModuleAt(_ReturnAddress(), mod, sizeof mod);
        StackTrace((uintptr_t)&damage - 4, 300, 28, stack, sizeof stack);
        Log("dmgspy: TD target=%s.%s (%08X) dmg=%.1f dt=%s causer=%s (%08X) ret=%s stack:%s",
            tCls, tName, (unsigned)target, damage, dtName, cName, (unsigned)causer, mod, stack);
    }
    if (g_dmgSpyTD[I].orig)
        g_dmgSpyTD[I].orig(targetVfs, damage, instigatorVfs, hitLocation, momentum, damageTypeClassVfs, traceHitInfo, damageCauserVfs);
}

static void ArmDmgSpy(DWORD ms)
{
    static bool s_hooksDone = false;
    if (!s_hooksDone) {
        s_hooksDone = true;
        auto hkFn = [](uintptr_t rva, void* hk, void** orig, const char* nm) {
            void* tg = (void*)(g_exeLo + rva);
            MH_STATUS st = MH_CreateHook(tg, hk, orig);
            if (st == MH_OK) st = MH_EnableHook(tg);
            Log("dmgspy: hook %s (exe+%X) -> st=%d", nm, (unsigned)rva, (int)st);
        };
        hkFn(0x1E00D0u, (void*)&HookDmgSpySpawnNext, (void**)&g_origDmgSpySpawnNext, "SpawnNextExplosion");
        hkFn(0x5DDED0u, (void*)&HookDmgSpySpawnExp, (void**)&g_origDmgSpySpawnExp, "SpawnExpAtOffset");
        hkFn(0x8B00A0u, (void*)&HookDmgSpyExplode, (void**)&g_origDmgSpyExplode, "Explode");
    }
    static const char* const kTdClasses[] = {
        "TransGame.Default__TnHtnAiPawn",
        "TransGame.Default__TnPlayerPawn",
        "TransGame.Default__TnPawn",
        "Engine.Default__Actor"
    };
    for (const char* cname : kTdClasses) {
        uintptr_t o = FindObject(cname);
        if (!o) continue;
        uintptr_t vt = ReadU32(o + 0x10);
        if (vt < g_exeLo || vt >= g_exeHi) continue;
        uintptr_t fn = ReadU32(vt + 0x14C);
        if (!InExe(fn)) continue;
        bool seen = false;
        for (const auto& s : g_dmgSpyTD) if (s.fnAddr == fn) { seen = true; break; }
        if (seen) continue;
        for (int i = 0; i < 6; ++i) {
            if (g_dmgSpyTD[i].fnAddr) continue;
            void* hk = (i == 0) ? (void*)&HookDmgSpyTD<0> : (i == 1) ? (void*)&HookDmgSpyTD<1> :
                       (i == 2) ? (void*)&HookDmgSpyTD<2> : (i == 3) ? (void*)&HookDmgSpyTD<3> :
                       (i == 4) ? (void*)&HookDmgSpyTD<4> : (void*)&HookDmgSpyTD<5>;
            if (MH_CreateHook((void*)fn, hk, (void**)&g_dmgSpyTD[i].orig) == MH_OK &&
                MH_EnableHook((void*)fn) == MH_OK) {
                g_dmgSpyTD[i].fnAddr = fn;
                if (!g_dmgSpyTDPrimary) g_dmgSpyTDPrimary = g_dmgSpyTD[i].orig;
                Log("dmgspy: hooked TakeDamage[%d] for %s at exe+%X", i, cname, (unsigned)(fn - g_exeLo));
            } else {
                Log("dmgspy: hook TakeDamage skipped/already hooked for %s (exe+%X)", cname, (unsigned)(fn - g_exeLo));
            }
            break;
        }
    }
    g_dmgSpyUntil = GetTickCount() + (ms ? ms : 8000);
    Log("dmgspy: armed for %lu ms", (unsigned long)(ms ? ms : 8000));
}

static void RunLine(const char* line)
{
    char cmd[32] = {}, a[256] = {};
    float v = 0, ms = 0, s[6] = {};
    unsigned u = 0, w = 0;
    XINPUT_GAMEPAD p = {};
    Log("debug: %s", line);
    if (!strncmp(line, "skipmovie", 9)) { MovieSkip(); return; }   // skipmovie: skip the playing movie
    if (!strncmp(line, "weaponaudit", 11)) { BodyWeaponAuditLog(); return; }
    if (!strncmp(line, "wrist", 5)) { VRDebugWrist(line + 5); return; }
    if (!strncmp(line, "armwidth ", 9)) {
        float aw = 0.0f;
        if (sscanf(line + 9, "%f", &aw) == 1 && isfinite(aw) && aw >= 0.15f && aw <= 1.8f) {
            g_cfg.armWidth = aw;
            g_cfg.upperArmWidth = aw;
            Log("debug: in-memory ArmWidth/UpperArmWidth set to %.2f", aw);
        }
        return;
    }
    if (sscanf_s(line, "press %31s %f", a, 32u, &ms) == 2) {
        if (!_stricmp(a, "LT")) p.bLeftTrigger = 255;
        else if (!_stricmp(a, "RT")) p.bRightTrigger = 255;
        else p.wButtons = ButtonBit(a);
        SetPad(p, true);
        Sleep((DWORD)ms);
        SetPad({}, true);
        Sleep(100);
    } else if (sscanf_s(line, "stick %31s %f %f", a, 32u, &v, &ms) == 3) {
        SHORT sv = (SHORT)(v * 32767.0f);
        if (!_stricmp(a, "LX")) p.sThumbLX = sv;
        else if (!_stricmp(a, "LY")) p.sThumbLY = sv;
        else if (!_stricmp(a, "RX")) p.sThumbRX = sv;
        else if (!_stricmp(a, "RY")) p.sThumbRY = sv;
        SetPad(p, true);
        Sleep((DWORD)ms);
        SetPad({}, true);
    } else if (sscanf_s(line, "pad %f %f %f %f %f %f %f", &s[0], &s[1], &s[2], &s[3], &s[4], &s[5], &ms) == 7) {
        p.sThumbLX = (SHORT)(s[0] * 32767.0f); p.sThumbLY = (SHORT)(s[1] * 32767.0f);
        p.sThumbRX = (SHORT)(s[2] * 32767.0f); p.sThumbRY = (SHORT)(s[3] * 32767.0f);
        p.bLeftTrigger = (BYTE)(s[4] * 255.0f); p.bRightTrigger = (BYTE)(s[5] * 255.0f);
        SetPad(p, true);
        Sleep((DWORD)ms);
        SetPad({}, true);
    } else if (sscanf_s(line, "watchseqw %31s %f", a, 32u, &v) == 2) {   // before "watchseq": same prefix
        g_watchSeq = (long)v;
        SetWatch(ParseAddr(a), false);
    } else if (sscanf_s(line, "watchseq %31s %f", a, 32u, &v) == 2) {
        g_watchSeq = (long)v;
        SetWatch(ParseAddr(a), true);
    } else if (sscanf_s(line, "watchrw %31s", a, 32u) == 1) {
        g_watchSeq = 0;
        SetWatch(ParseAddr(a), true);
    } else if (sscanf_s(line, "watch %31s", a, 32u) == 1) {
        g_watchSeq = 0;
        SetWatch(ParseAddr(a));
    } else if (sscanf_s(line, "probe %31s %f %u", a, 32u, &v, &u) >= 2) {
        ProbeSet(ParseAddr(a), (int)v, u ? (int)u : 10); v = 0; u = 0;
    } else if (!strncmp(line, "unprobe", 7)) {
        ProbeOffAll();
    } else if (sscanf_s(line, "dmgspy %f", &v) == 1) {
        ArmDmgSpy((DWORD)(v > 0 ? v : 8000));
    } else if (!strncmp(line, "unwatch", 7)) {
        SetWatch(0);
    } else if (sscanf_s(line, "poke %31s %x", a, 32u, &u) == 2 || sscanf_s(line, "setbits %31s %x", a, 32u, &u) == 2) {
        uintptr_t at = ParseAddr(a);
        bool ok;
        uint32_t was = ReadU32(at, &ok);
        uint32_t now = line[0] == 'p' ? u : was | u;
        SIZE_T put = 0;
        ok = ok && WriteProcessMemory(GetCurrentProcess(), (LPVOID)at, &now, 4, &put) && put == 4;
        Log("debug: %08X: %08X -> %08X %s", (unsigned)at, was, now, ok ? "" : "FAILED");
    } else if (sscanf_s(line, "dump %31s %f", a, 32u, &v) == 2) {
        Dump(ParseAddr(a), (int)v);
    } else if (!strncmp(line, "smcs", 4)) {   // smcs [filter] [max]
        a[0] = 0; v = 0;
        sscanf_s(line + 4, "%255s %f", a, 256u, &v);
        ListMeshComponents(a, v > 0 ? (int)v : 40);
    } else if (sscanf_s(line, "subclasses %255s %f", a, 256u, &v) >= 1) {
        ListSubclasses(a, v > 0 ? (int)v : 200);
    } else if (sscanf_s(line, "objs %255s %f", a, 256u, &v) >= 1) {
        ListObjects(a, v > 0 ? (int)v : 20);
    } else if (!strncmp(line, "markers", 7)) {
        ListMarkers();
    } else if (sscanf_s(line, "boostlead %f", &v) == 1) {   // boostlead <s>: BoostSteerLead now (a test)
        g_cfg.boostSteerLead = v;
        Log("boostlead: %.2f s", v);
        v = 0;
    } else if (sscanf_s(line, "tech icon %f %255s", &v, a, 256u) == 2) {   // tech icon <slot> <AbilityIcon...|class|->
        WeaponsFakeEquipmentIcon((int)v, a);
        v = 0;
    } else if (sscanf_s(line, "tech fake %f", &v) == 1) {   // tech fake <bits> [k0 k1]: slots taken as full (1 off.,
        int k0 = -1, k1 = -1;                                 // 2 def.), shown as kinds k0 / k1 (0 cube, 1 drone,
        sscanf_s(line, "tech fake %*f %d %d", &k0, &k1);      // 2 mine, 3 barrier, 4 sentry)
        WeaponsFakeEquipment((unsigned)v, k0, k1);
        Log("tech: fake slots %u, kinds %d %d", (unsigned)v & 3, k0, k1);
        v = 0;
    } else if (!strncmp(line, "tech", 4)) {   // tech [fill]: the T.E.C.H. abilities (fill: give both)
        Tech(strstr(line, "fill") != nullptr);
    } else if (sscanf_s(line, "props %255s %31s", a, 256u, cmd, 32u) >= 1) {   // props <obj> [filter]: its field values
        Props(ActorArg(a), cmd);
    } else if (sscanf_s(line, "what %255s %f", a, 256u, &v) >= 1) {   // what <hex> [n]: the object there / n pointers
        What(ParseAddr(a), (int)v);
        v = 0;
    } else if (sscanf_s(line, "triggers %f %255s", &v, a, 256u) >= 1) {   // triggers <m> [filter]: events that can fire
        Triggers(v, a);
        v = 0;
    } else if (sscanf_s(line, "opsof %255s", a, 256u) == 1) {   // opsof <actor>: the Kismet ops that use it
        OpsOf(ActorArg(a));
    } else if (sscanf_s(line, "ops %255s %f", a, 256u, &v) >= 1) {   // ops <text> [max]: by name / class / comment
        OpsFind(a, v > 0 ? (int)v : 30);
    } else if (sscanf_s(line, "op %255s", a, 256u) == 1) {   // op <name|hex>: its links, variables, where it is run from
        OpDump(ActorArg(a));
    } else if (!strncmp(line, "state", 5)) {
        State();
    } else if (!strncmp(line, "pos", 3)) {
        Pos();
    } else if (sscanf_s(line, "near %f %255s %f", &v, a, 256u, &ms) >= 1) {   // near <m> [filter|*filter|-] [max]
        Near(v, a[0] == '-' ? "" : a, ms > 0 ? (int)ms : 30);
        ms = 0;
    } else if (sscanf_s(line, "tp %f %f %f", &s[0], &s[1], &s[2]) == 3) {   // tp <x> <y> <z>: onto the floor there
        PullDebugMove(s[0], s[1], s[2], 0);
    } else if (sscanf_s(line, "step %f %f", &s[0], &s[1]) >= 1) {   // step <m forward> [m right]: along the body's yaw
        float p[3], y = CameraBodyYawDeg() / 57.29578f, sc = g_cfg.worldScale;
        if (ActorXYZ(CameraPlayerPawn(), p))
            PullDebugMove(p[0] + (cosf(y) * s[0] - sinf(y) * s[1]) * sc, p[1] + (sinf(y) * s[0] + cosf(y) * s[1]) * sc, p[2], 0);
    } else if (sscanf_s(line, "goto %255s %f", a, 256u, &v) >= 1) {   // goto <actor> [m short of it]: there, facing it
        uintptr_t t = ActorArg(a);
        float p[3], q[3], back = (v > 0 ? v : 2.0f) * g_cfg.worldScale;
        if (!ActorXYZ(t, q) || !ActorXYZ(CameraPlayerPawn(), p)) {
            Log("goto: no actor %s or no player", a);
        } else {
            float dx = p[0] - q[0], dy = p[1] - q[1], l = sqrtf(dx * dx + dy * dy);
            if (l < 1.0f) { dx = 1; dy = 0; l = 1; }
            PullDebugMove(q[0] + dx / l * back, q[1] + dy / l * back, q[2], t);
        }
    } else if (!strncmp(line, "face ", 5) && (isdigit((unsigned char)line[5]) || line[5] == '-') && sscanf_s(line, "face %f %f", &s[0], &s[1]) == 2) {
        float p[3];   // face <x> <y>
        if (ActorXYZ(CameraPlayerPawn(), p)) CameraFaceYaw((int)(atan2f(s[1] - p[1], s[0] - p[0]) * 32768.0f / 3.14159265f));
    } else if (sscanf_s(line, "face %255s", a, 256u) == 1) {   // face <actor> | face <degrees>d
        float p[3], q[3];
        size_t al = strlen(a);
        if (al > 1 && a[al - 1] == 'd') CameraFaceYaw((int)(atof(a) * 65536.0f / 360.0f));
        else if (ActorXYZ(ActorArg(a), q) && ActorXYZ(CameraPlayerPawn(), p))
            CameraFaceYaw((int)(atan2f(q[1] - p[1], q[0] - p[0]) * 32768.0f / 3.14159265f));
        else Log("face: no actor %s", a);
    } else if (sscanf_s(line, "god %f", &v) == 1) {   // god <0|1>: the player's health is kept (test runs only)
        uintptr_t pawn = CameraPlayerPawn();
        float hp = pawn && OffHealth() >= 0 ? RdF(pawn + OffHealth()) : 0.0f;
        g_godHp = v && hp > 0 ? hp : 0.0f;
        if (g_godHp > 0.0f) EnsureGodThread();
        Log("debug: god %s (health %.0f)", g_godHp > 0 ? "on" : "off", g_godHp);
    } else if (sscanf_s(line, "kismet %f", &v) == 1) {
        g_kisOn = (long)v;
        if (g_kisOn) EnsureKismetThread();
        Log("kismet: watch %s", v ? "on" : "off");
    } else if (sscanf_s(line, "members %255s", a, 256u) == 1) {
        ListMembers(a);
    } else if (sscanf_s(line, "grep %255s %f", a, 256u, &v) >= 1) {
        GrepObjects(a, v > 0 ? (int)v : 50);
    } else if (!strncmp(line, "gfx", 3)) {
        GfxQueue(line);
    } else if (!_stricmp(line, "ui")) {
        int flOff = PropOffset("GFxUI.GFxMoviePlayer.bMovieIsOpen");
        int miOff = PropOffset("GFxUI.GFxMoviePlayer.MovieInfo");
        if (miOff <= 0) miOff = 0x90;
        uintptr_t base = FindObject("GFxUI.GFxMoviePlayer", FindObject("Class"));
        auto tracked = UIMoviePlayers();
        Log("uidump: flOff=+%X miOff=+%X tracked=%u gfxDrawn=%d gfxView=%p",
            flOff, miOff, (unsigned)tracked.size(), GfxIsCustomCharMovieDrawn() ? 1 : 0, GfxCustomCharView());
        for (uint32_t i = 0, n = ObjCount(); base && i < n; i++) {
            uintptr_t o = ObjAt(i);
            if (!o || !IsA(o, base)) continue;
            char nm[96] = "", cn[64] = "", mn[96] = "", path[256] = "";
            if (ObjName(o, nm, sizeof nm) && !strncmp(nm, "Default__", 9)) continue;
            ObjName(ObjClass(o), cn, sizeof cn);
            ObjPath(o, path, sizeof path);
            if (strstr(path, "Default__")) continue;
            uint32_t f = (flOff > 0) ? ReadU32(o + flOff) : 0;
            uintptr_t mi = ReadU32(o + miOff);
            if (mi && IsLiveObject(mi)) ObjName(mi, mn, sizeof mn);
            uintptr_t mv = ReadU32(o + 0x30);
            uintptr_t vw = mv ? ReadU32(mv + 0x34) : 0;
            bool inTrk = false;
            for (uintptr_t t : tracked) if (t == o) { inTrk = true; break; }
            Log("uidump: %08X cls=%s trk=%d flags=%08X movie=%s view=%08X path=%s",
                (unsigned)o, cn, inTrk ? 1 : 0, f, mn[0] ? mn : "-", (unsigned)vw, path);
        }
    } else if (!strncmp(line, "vrkb ", 5) || !_stricmp(line, "vrkb") ||
               !strncmp(line, "voice ", 6) || !_stricmp(line, "voice") ||
               !strncmp(line, "chat ", 5) || !strncmp(line, "xp ", 3) || !_stricmp(line, "xp")) {
        if (!strncmp(line, "vrkb", 4)) VrKeyboardDebugCmd(line[4] == ' ' ? line + 5 : "");
        else if (!strncmp(line, "voice", 5)) VoiceDebugCmd(line[5] == ' ' ? line + 6 : "");
        else if (!strncmp(line, "chat ", 5)) TextChatDebugCmd(line + 5);
        else ProgressionDebugCmd(line[2] == ' ' ? line + 3 : "");
    } else if (CustomCharDebugCommand(line)) {
        // handled by customchar.cpp
    } else if (!strncmp(line, "mp ", 3) || !_stricmp(line, "mp")) {
        NetHandleCommand(line + (strlen(line) >= 3 ? 3 : 2));
    } else if (sscanf_s(line, "switchlevel %255s", a, 256u) == 1) {
        GfxQueueSwitchLevel(a);
    } else if (!strncmp(line, "console ", 8) && line[8]) {
        GfxQueueConsoleCommand(line + 8);
    } else if (sscanf_s(line, "checkpoint %255s", a, 256u) == 1) {
        GfxQueueCheckpoint(a);
    } else if (sscanf_s(line, "causeevent %255s", a, 256u) == 1) {
        GfxQueueCauseEvent(a);
    } else if (sscanf_s(line, "playanim %255s", a, 256u) == 1) {
        BodyDebugPlayAnim(a);
    } else if (!strncmp(line, "kick", 4)) {
        VRDebugKick();
    } else if (!strncmp(line, "meleecd", 7)) {
        int mh = 1, mms = 1200;
        sscanf_s(line + 7, "%d %d", &mh, &mms);
        VRDebugMeleeCd(mh, mms);
    } else if (!strncmp(line, "physloc", 7)) {
        CameraDebugPhysLoc(line + 7);
    } else if (!strncmp(line, "xformmode", 9)) {
        int m = atoi(line + 9);
        if (m >= 0 && m <= 2) g_cfg.transformMode = m;
        Log("debug: TransformMode = %d (0=Classic, 1=1P Limbs, 2=3P Orbit)", g_cfg.transformMode);
    } else if (!strncmp(line, "projscan", 8)) {
        ProjScan();
    } else if (sscanf_s(line, "fakeleverscene %f %f %255s %31s", &s[0], &s[1], a, 256u, cmd, 32u) >= 3) {
        // fakeleverscene <lever s> <view s> <actor> [actor2]: a by-hand lever's pull with the game's camera on <actor>,
        // then the scene it sets off (<actor>, from its half <actor2>), then the pawn's view (camera.cpp, item 23)
        extern volatile DWORD g_fakeLeverUntil, g_fakeLeverViewUntil, g_fakeLeverCutAt;
        extern volatile uintptr_t g_fakeLeverCam, g_fakeLeverCam2;
        uintptr_t c1 = ActorArg(a), c2 = cmd[0] ? ActorArg(cmd) : 0;
        DWORD n = GetTickCount();
        g_fakeLeverUntil = n + (DWORD)(s[0] * 1000.0f);
        g_fakeLeverViewUntil = g_fakeLeverUntil + (DWORD)(s[1] * 1000.0f);
        g_fakeLeverCutAt = g_fakeLeverUntil + (DWORD)(s[1] * 500.0f);
        g_fakeLeverCam2 = c2;
        g_fakeLeverCam = c1;
        Log("debug: fakeleverscene - the lever %.1f s, its scene %.1f s on %08X then %08X", s[0], s[1], (unsigned)c1, (unsigned)c2);
    } else if (sscanf_s(line, "fakescene %f", &v) == 1) {
        extern volatile DWORD g_fakeSceneUntil;
        g_fakeSceneUntil = GetTickCount() + (DWORD)(v * 1000.0f);
    } else if (sscanf_s(line, "framelog %f", &v) == 1) {   // framelog <s>: the pawn and the view every frame
        extern volatile DWORD g_frameLogUntil;
        g_frameLogUntil = GetTickCount() + (DWORD)(v * 1000.0f);
    } else if (sscanf_s(line, "physsub %f", &v) == 1) {   // physsub <n>: PhysicsMaxSubSteps (0 = the game's)
        g_cfg.physicsMaxSubSteps = (int)v;
    } else if (sscanf_s(line, "stall %f", &v) == 1) {   // stall <ms>: the game thread sleeps once (a hitch)
        extern volatile LONG g_dbgStallMs;
        InterlockedExchange(&g_dbgStallMs, (LONG)v);
    } else if (sscanf_s(line, "drawlog %f", &v) == 1) {   // drawlog <s>: the eyes, the robot and its hands at the draw
        extern volatile DWORD g_drawLogUntil;
        g_drawLogUntil = GetTickCount() + (DWORD)(v * 1000.0f);
    } else if (sscanf_s(line, "legslog %f", &v) == 1) {   // legslog 1: the legs-kept line every 200 ms (0: every 10 s)
        extern bool g_legsLogFast;
        g_legsLogFast = v != 0.0f;
    } else if (sscanf_s(line, "poslog %f", &v) == 1) {
        extern volatile DWORD g_posLogUntil;
        g_posLogUntil = GetTickCount() + (DWORD)(v * 1000.0f);
    } else if (sscanf_s(line, "panocap %63s %f %f %f %f", a, 64u, &s[0], &s[1], &s[2], &s[3]) >= 1) {
        // panocap <prefix> [x y z yawDeg]: capture 6 cubemap faces cleanly for VR menu rooms
        int got = sscanf_s(line, "panocap %63s %f %f %f %f", a, 64u, &s[0], &s[1], &s[2], &s[3]);
        CameraQueuePanoCap(a, got >= 4, got >= 4 ? s[0] : 0.0f, got >= 4 ? s[1] : 0.0f, got >= 4 ? s[2] : 0.0f, got >= 5 ? s[3] : 0.0f);
    } else if (!strncmp(line, "armparts", 8)) {
        BodyDebugParts();
    } else if (!strncmp(line, "composelog", 10)) {
        BodyDebugComposeLog();
    } else if (sscanf_s(line, "refs %31s %x %f", a, 32u, &u, &v) >= 1) {   // refs <addr|pawn> [bytes hex] [depth]
        BodyDebugRefs(strcmp(a, "pawn") ? ParseAddr(a) : 0, u ? (int)u : 0x1000, (int)v);
    } else if (sscanf_s(line, "find %255s", a, 256u) == 1) {
        uintptr_t o = FindObject(a);
        char cn[128] = "?";
        ObjName(ObjClass(o), cn, sizeof cn);
        Log("find: %s = %08X (class %s)", a, (unsigned)o, cn);
    } else if (sscanf_s(line, "countexec %31s", a, 32u) == 1) {
        static void* prev;
        void* target = (void*)ParseAddr(a);
        if (prev) { MH_DisableHook(prev); MH_RemoveHook(prev); prev = nullptr; }
        g_countExec = 0;
        bool ok = MH_CreateHook(target, (void*)CountStub, &g_countTramp) == MH_OK && MH_EnableHook(target) == MH_OK;
        if (ok) prev = target;
        Log("debug: countexec %p %s", target, ok ? "installed" : "FAILED");
    } else if (!strncmp(line, "countlog", 8)) {
        Log("debug: countexec hits %ld", g_countExec);
    } else if (sscanf_s(line, "vpsub %x", &u) == 1) {   // GetCameraViewPoint from this return rva -> the aim
        void CameraDebugViewPointSub(uint32_t rva);
        CameraDebugViewPointSub(u);
    } else if (sscanf_s(line, "vpsteer %x", &u) == 1) {   // GetPlayerViewPoint from this return rva -> the steering aim
        void CameraDebugSteerCaller(uint32_t rva);
        CameraDebugSteerCaller(u);
    } else if (!strncmp(line, "vpcallers", 9)) {   // vpcallers [reset]: the view point callers so far
        void CameraDebugCallers(bool reset);
        CameraDebugCallers(strstr(line, "reset") != nullptr);
    } else if (!strncmp(line, "headstack ", 10)) {   // headstack <slot> <ret> [<rva> ...]: that stack -> the head
        void CameraDebugHeadStack(int i, const uint32_t sig[4]);
        int slot = 0;
        uint32_t sig[4] = {};
        if (sscanf_s(line + 10, "%d %x %x %x %x", &slot, &sig[0], &sig[1], &sig[2], &sig[3]) >= 1)
            CameraDebugHeadStack(slot, sig);
    } else if (sscanf_s(line, "bones %x %x %f", &u, &w, &v) == 3) {   // bones <SkeletalMesh> <array offset> <stride>
        BodyDebugBones(u, (int)w, (int)v);
    } else if (sscanf_s(line, "reftable %f %x", &v, &u) == 2) {   // reftable <index> <bone count hex>
        BodyDebugRefTable((int)v, (int)u);
    } else if (sscanf_s(line, "gunskel %x", &u) == 1) {   // gunskel <weapon>: the gun's meshes and their bones
        BodyDebugGunSkel(u);
    } else if (!strncmp(line, "skel", 4)) {
        BodyDebugSkel();
    } else if (sscanf_s(line, "walldbg %f", &v) == 1) {   // walldbg <0|1>: log the hands stopped at walls
        extern void CameraWallDebug(int on);
        CameraWallDebug((int)v);
    } else if (sscanf_s(line, "shotdbg %f", &v) == 1) {   // shotdbg <0|1>: log the player's long traces (its shots)
        extern int g_shotDbg;
        g_shotDbg = (int)v;
        Log("debug: shotdbg %d", g_shotDbg);
    } else if (sscanf_s(line, "shotmove %f", &v) == 1) {   // shotmove <0|1|-1>: shots from the hand off / on / ini
        extern int g_shotMove;
        g_shotMove = (int)v;
        Log("debug: shotmove %d", g_shotMove);
    } else if (sscanf_s(line, "scopeany %f", &v) == 1) {   // scopeany <0|1>: the sniper's LT lens with any gun
        VRDebugScopeAnyWeapon(v != 0);
    } else if (sscanf_s(line, "pairsame %f", &v) == 1) {
        CameraDebugPairSame((int)v);
    } else if (!strncmp(line, "texprobe ", 9)) {
        TexProbe(line + 9);
    } else if (sscanf_s(line, "hidescale %f", &v) == 1) {   // what hidden bones shrink to (1e-4)
        BodyDebugHideScale(v);
    } else if (sscanf_s(line, "hidebones %f %f", &v, &ms) == 2) {
        BodyDebugHide((int)v, (int)ms);
        ms = 0;
    } else if (sscanf_s(line, "pull %f", &v) == 1) {   // 1 list, 2 pull the nearest, 4 log the aim, 5 flick
        PullDebug((int)v);
    } else if (sscanf_s(line, "calibok %f", &v) == 1) {   // the grip adjustment: A, saves (3: Y, back to how it was)
        VRDebugCalib(1, (int)v);
    } else if (sscanf_s(line, "tpose %f", &v) == 1) {     // T-Pose body/arm auto-calibration: 1 open, 2 capture, 0 cancel
        VRDebugTPose((int)v);
    } else if (!strncmp(line, "calib", 5)) {   // the grip adjustment: Menu + B
        VRDebugCalib(0, 0);
    } else if (!strncmp(line, "binds", 5)) {
        CameraDumpBindings(strstr(line, "all") != nullptr);   // binds [all]: also the keyboard / mouse ones
    } else if (sscanf_s(line, "rttrace %f", &v) == 1) {   // rttrace <n>: the next n render target binds and their callers
        extern volatile long g_rtTrace;
        g_rtTrace = (long)v;
    } else if (sscanf_s(line, "hudwatch %f", &v) == 1) {   // hudwatch <n>: the panel (and the reticle layer) saved every 30 pairs, n times
        extern volatile long g_hudWatch;
        g_hudWatch = (long)v;
    } else if (!strncmp(line, "hudsave", 7)) {
        extern volatile long g_hudSave;
        g_hudSave = 1;
    } else if (sscanf_s(line, "wheel %f %f", &v, &ms) == 2) {   // open the weapon wheel of a hand on a slot (hand -1: choose)
        VRDebugWheel((int)v, (int)ms);
        ms = 0;
    } else if (!strncmp(line, "settings ", 9)) {
        int a = 0, b = -1, c = -1;
        int n = sscanf_s(line + 9, "%d %d %d", &a, &b, &c);
        if (n == 3 && a) VRDebugSettingsTabView(b, c);
        else if (n == 2 && a) VRDebugSettingsTab(b);
        else if (n >= 1) VRDebugSettings(a);
    } else if (!strncmp(line, "sdk ", 4)) {
        SdkDebugCommand(line + 4);
    } else if (!strcmp(line, "sdk")) {
        SdkDebugCommand("status");
    } else if (!strcmp(line, "sbkeypad")) {
        ServerBrowserToggleKeypad();
    } else if (!strncmp(line, "flatshot ", 9)) {
        const char* p = line + 9;
        while (*p == ' ') ++p;
        VRDebugFlatShot(p);
    } else if (sscanf_s(line, "legsunder %f", &v) == 1) {   // [VR] LegsUnderHead on / off [LegsStrideHold]
        float hold = -1.0f;
        sscanf_s(line, "legsunder %*f %f", &hold);
        g_cfg.legsUnderHead = (int)v;
        if (hold >= 0.0f) g_cfg.legsStrideHold = hold;
        Log("debug: LegsUnderHead %d, LegsStrideHold %.2f", g_cfg.legsUnderHead, g_cfg.legsStrideHold);
    } else if (sscanf_s(line, "plantcfg %f", &v) == 1) {   // [Input] PlantByHand on / off [PlantGameMesh]
        float gm = -1.0f;
        sscanf_s(line, "plantcfg %*f %f", &gm);
        g_cfg.plantByHand = (int)v;
        if (gm >= 0.0f) g_cfg.plantGameMesh = (int)gm;
        Log("debug: PlantByHand %d, PlantGameMesh %d", g_cfg.plantByHand, g_cfg.plantGameMesh);
    } else if (sscanf_s(line, "showbody %f", &v) == 1) {
        BodyDebugShowBody((int)v);
    } else if (sscanf_s(line, "vrik3p %f", &v) == 1) {
        g_dbgVrik3P = (int)v;
        Log("debug: vrik3p %d", g_dbgVrik3P);
    } else if (sscanf_s(line, "motionblur %f", &v) == 1) {
        g_cfg.motionBlur = v != 0.0f ? 1 : 0;
        Log("debug: MotionBlur %d", g_cfg.motionBlur);
    } else if (sscanf_s(line, "dof %f", &v) == 1) {
        g_cfg.depthOfField = v != 0.0f ? 1 : 0;
        Log("debug: DepthOfField %d", g_cfg.depthOfField);
    } else if (!strncmp(line, "perflog", 7)) {
        float secs = 5.0f;
        char csv[260] = "";
        sscanf_s(line + 7, "%f %259s", &secs, csv, 260u);
        PerfBegin(secs, csv[0] ? csv : nullptr);
    } else if (!strncmp(line, "stereoaudit", 11)) {
        StereoAuditDump();
    } else if (!strncmp(line, "cprops ", 7)) {
        char clsN[128] = "", filt[128] = "";
        int np = sscanf_s(line + 7, "%127s %127s", clsN, 128u, filt, 128u);
        if (np >= 1) {
            uintptr_t cObj = FindObject(clsN);
            EngineDumpClassProps(cObj, np >= 2 ? filt : "");
        }
    } else if (!strncmp(line, "gcrefs ", 7)) {
        char pfx[64] = "";
        if (sscanf_s(line + 7, "%63s", pfx, 64u) == 1 && *pfx) {
            const size_t pfxLen = strlen(pfx);
            const uint32_t total = ObjCount();
            std::unordered_set<uintptr_t> targets;
            targets.reserve(4096);
            int rooted = 0;
            uintptr_t objs[256];
            uint16_t cids[256];
            for (uint32_t i = 0; i < total; ) {
                uint32_t got = ObjRun(i, 256, objs, cids);
                if (!got) { i += 256; continue; }
                for (uint32_t k = 0; k < got; ++k) {
                    uintptr_t o = objs[k];
                    if (!o || !IsLiveObject(o)) continue;
                    char path[192] = "";
                    if (!ObjPath(o, path, sizeof path) || _strnicmp(path, pfx, pfxLen) != 0) continue;
                    targets.insert(o);
                    char clsN[64] = "";
                    ObjName(ObjClass(o), clsN, sizeof clsN);
                    uint32_t f1 = 0, f2 = 0;
                    ReadMem(o + 8, &f1, 4);
                    ReadMem(o + 12, &f2, 4);
                    if (!strcmp(clsN, "World") || !strcmp(clsN, "Level") || !strcmp(clsN, "Package")) {
                        Log("gcrefs: KEY %s (%s) %08X flags=%08X:%08X", path, clsN, (unsigned)o, f1, f2);
                    }
                    if (f1 & 0x4000u) {
                        if (rooted < 30) Log("gcrefs: ROOTED %s (%s) %08X flags=%08X:%08X", path, clsN, (unsigned)o, f1, f2);
                        ++rooted;
                    }
                }
                i += got;
            }
            int direct = 0, tarray = 0;
            std::vector<uint8_t> buf;
            for (uint32_t i = 0; i < total; ) {
                uint32_t got = ObjRun(i, 256, objs, cids);
                if (!got) { i += 256; continue; }
                for (uint32_t k = 0; k < got; ++k) {
                    uintptr_t o = objs[k];
                    if (!o || !IsLiveObject(o) || targets.count(o)) continue;
                    char hPath[160] = "", hCls[64] = "";
                    if (!ObjPath(o, hPath, sizeof hPath) || _strnicmp(hPath, "Transient.", 10) != 0) continue;
                    uintptr_t cls = ObjClass(o);
                    uint32_t propSize = 0x400;
                    if (cls) {
                        uint32_t ps = 0;
                        if (ReadMem(cls + 0x34, &ps, 4)) {
                            ps &= 0xFFFFu;
                            if (ps >= 0x30 && ps <= 0x4000) propSize = ps;
                        }
                    }
                    buf.resize(propSize);
                    if (!ReadMem(o, buf.data(), propSize)) continue;
                    ObjName(cls, hCls, sizeof hCls);
                    for (uint32_t off = 0x28; off + 4 <= propSize; off += 4) {
                        uint32_t val = 0;
                        memcpy(&val, &buf[off], 4);
                        if (val >= 0x10000 && (val & 3) == 0 && targets.count(val)) {
                            if (direct < 200) {
                                char tPath[160] = "";
                                ObjPath(val, tPath, sizeof tPath);
                                Log("gcrefs: DIRECT %s (%s) +%X -> %s", hPath, hCls, off, tPath);
                            }
                            ++direct;
                        }
                        if (off + 12 <= propSize) {
                            uint32_t data = 0, num = 0, mx = 0;
                            memcpy(&data, &buf[off], 4);
                            memcpy(&num, &buf[off + 4], 4);
                            memcpy(&mx, &buf[off + 8], 4);
                            if (data >= 0x10000 && (data & 3) == 0 && num > 0 && num <= 2048 && mx >= num && mx <= 8192) {
                                std::vector<uint32_t> elems(num);
                                if (ReadMem(data, elems.data(), num * 4)) {
                                    for (uint32_t ei = 0; ei < num; ++ei) {
                                        if (elems[ei] >= 0x10000 && (elems[ei] & 3) == 0 && targets.count(elems[ei])) {
                                            if (tarray < 200) {
                                                char tPath[160] = "";
                                                ObjPath(elems[ei], tPath, sizeof tPath);
                                                Log("gcrefs: TARRAY %s (%s) +%X[%u] -> %s", hPath, hCls, off, ei, tPath);
                                            }
                                            ++tarray;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                i += got;
            }
            Log("gcrefs: prefix \"%s\" summary: targets=%zu rooted=%d direct=%d tarray=%d", pfx, targets.size(), rooted, direct, tarray);
        }
    } else if (sscanf_s(line, "eyes %f %f", &v, &ms) == 2) {   // first-person eye height / forward (Unreal units)
        CameraSetEyes(v, ms);
        ms = 0;
    } else if (sscanf_s(line, "trexjaw %f", &v) == 1) {
        BodyDebugForceTRexJawCam(v != 0.0f);
        ms = 0;
    } else if (sscanf_s(line, "wait %f", &ms) == 1) {
        Sleep((DWORD)ms);
    } else if (sscanf_s(line, "%31s", cmd, 32u) == 1 && !_stricmp(cmd, "release")) {
        SetPad({}, false);
    }
}

// god: tops the living player pawn's health up to the value it had at "god 1", every 5 ms (at 100 ms a heavy enemy's
// burst killed a player held at 50 - the low-health test)
static DWORD WINAPI GodThread(LPVOID)
{
    for (;;) {
        float keep = g_godHp;
        Sleep(keep > 0.0f ? 5 : 250);
        uintptr_t pawn = keep > 0.0f ? CameraPlayerPawn() : 0;
        if (!pawn || !IsLiveObject(pawn) || OffHealth() < 0) continue;
        uintptr_t at = pawn + OffHealth();
        float hp = RdF(at);
        if (hp > 0 && hp < keep) WriteProcessMemory(GetCurrentProcess(), (LPVOID)at, &keep, 4, nullptr);
    }
}

static DWORD WINAPI DebugThread(LPVOID)
{
    wchar_t cmdEnv[MAX_PATH] = {};
    DWORD nCmd = GetEnvironmentVariableW(L"TFOCVR_CMD_FILE", cmdEnv, MAX_PATH);
    std::wstring path = ModDir() + ((nCmd > 0 && nCmd < MAX_PATH && cmdEnv[0]) ? std::wstring(cmdEnv) : L"tfocvr_cmd.txt");
    for (;;) {
        Sleep(200);
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        FILE* f = _wfopen(path.c_str(), L"r");
        if (!f) continue;
        std::vector<std::string> lines;
        char buf[512];
        while (fgets(buf, sizeof(buf), f)) {
            buf[strcspn(buf, "\r\n")] = 0;
            if (buf[0] && buf[0] != '#') lines.push_back(buf);
        }
        fclose(f);
        _wremove(path.c_str());
        // The game checks for a newly connected pad only now and then: the virtual pad is plugged in a moment before
        // the first command and stays connected (idle) afterwards, so short presses are not missed.
        if (!g_dbgActive) { SetPad({}, true); g_kisOn = 1; EnsureKismetThread(); Sleep(1500); }   // (a test run: the Kismet log too)
        for (auto& l : lines) RunLine(l.c_str());
        SetPad({}, true);
        Log("debug: script done");
    }
}

// ---- Why the game ended, when it ends by itself ----
static const char* ModuleAt(const void* p, char* buf, size_t n)
{
    HMODULE m = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m))
        GetModuleFileNameA(m, path, MAX_PATH);
    const char* base = strrchr(path, '\\');
    sprintf_s(buf, n, "%s+%X", base ? base + 1 : path, (unsigned)((const char*)p - (const char*)m));
    return buf;
}

static void LogMemory(const char* when)
{
    MEMORYSTATUSEX ms = { sizeof(ms) };
    GlobalMemoryStatusEx(&ms);
    SIZE_T largest = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (const char* p = nullptr; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi);) {
        if (mbi.State == MEM_FREE && mbi.RegionSize > largest) largest = mbi.RegionSize;
        const char* next = (const char*)mbi.BaseAddress + mbi.RegionSize;
        if (next <= p) break;
        p = next;
    }
    Log("mem: %s: %u of %u MB of the address space in use, the largest free block %u MB", when,
        (unsigned)((ms.ullTotalVirtual - ms.ullAvailVirtual) >> 20), (unsigned)(ms.ullTotalVirtual >> 20),
        (unsigned)(largest >> 20));
}

static void LogException(const char* what, EXCEPTION_POINTERS* e)
{
    CONTEXT* c = e->ContextRecord;
    char stack[512], at[MAX_PATH + 16];
    StackTrace(c->Esp, 400, 24, stack, sizeof stack);
    Log("%s: code %08X at %s (EIP %08X, addr %08X, thread %lu) eax=%08X ecx=%08X edx=%08X esi=%08X edi=%08X exe stack:%s",
        what, (unsigned)e->ExceptionRecord->ExceptionCode, ModuleAt((void*)c->Eip, at, sizeof(at)), (unsigned)c->Eip,
        (unsigned)(e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0),
        GetCurrentThreadId(), c->Eax, c->Ecx, c->Edx, c->Esi, c->Edi, stack);
}

static LONG WINAPI CrashLogger(EXCEPTION_POINTERS* e)
{
    LogException("CRASH", e);
    return EXCEPTION_CONTINUE_SEARCH;
}

// The first few distinct exceptions, as they are raised (before any handler; the engine may swallow a crash and quit).
static LONG CALLBACK ExceptionTrace(EXCEPTION_POINTERS* e)
{
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    DWORD code = r->ExceptionCode;
    if (code == DBG_PRINTEXCEPTION_C || code == 0x4001000A || code == 0x406D1388 || code == DBG_CONTROL_C ||
        code == EXCEPTION_SINGLE_STEP || code == 0xE06D7363)   // debug output, thread names, watchpoints, C++ throws
        return EXCEPTION_CONTINUE_SEARCH;
    static uintptr_t seen[12];
    static volatile long count;
    uintptr_t key = (uintptr_t)r->ExceptionAddress;
    for (long i = 0; i < count && i < 12; i++)
        if (seen[i] == key) return EXCEPTION_CONTINUE_SEARCH;
    long i = InterlockedIncrement(&count) - 1;
    if (i >= 12) return EXCEPTION_CONTINUE_SEARCH;
    seen[i] = key;
    LogException("exception", e);
    return EXCEPTION_CONTINUE_SEARCH;
}

typedef VOID(WINAPI* PFN_ExitProcess)(UINT);
static PFN_ExitProcess g_origExitProcess;

static VOID WINAPI ExitProcessHook(UINT code)
{
    char at[MAX_PATH + 16];
    Log("exit: ExitProcess(%u) called from %s", code, ModuleAt(_ReturnAddress(), at, sizeof(at)));
    LogMemory("at the exit");
    NetShutdown();
    TerminateProcess(GetCurrentProcess(), code);
    g_origExitProcess(code);
}

// Closing the game while its pause menu is open (user log 2026-11-27 01:26:33: C0000005 at TFOC.exe+74ED93 reading
// 0x148, then a jump to 0): the menu's unpause runs in the exit teardown after the viewport client is detached, and its
// native (exe+0x737B90) calls TnGameViewportClient's pause-effect end (exe+0x74ED90, __thiscall, no arguments,
// this = viewport client + 0x10) through PC.Player.ViewportClient == NULL with no check - this = 0x10. With no viewport
// client there is no pause effect to end: skip the call.
typedef void(__fastcall* PFN_EndPauseEffect)(void* self, void* edx);
static PFN_EndPauseEffect g_origEndPauseEffect;

static void __fastcall EndPauseEffectHook(void* self, void* edx)
{
    if ((uintptr_t)self < 0x10000) {
        static volatile long once;
        if (!InterlockedExchange(&once, 1))
            Log("exit: the pause menu's unpause found no viewport client (the game is closing) - pause effect end skipped");
        return;
    }
    g_origEndPauseEffect(self, edx);
}

void DebugInstallExitGuards()
{
    uint8_t* exe = (uint8_t*)GetModuleHandleW(nullptr);
    if (!exe) return;
    auto nt = (IMAGE_NT_HEADERS*)(exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    // push edi; mov edi, ecx; mov eax, [edi+0x138]; add eax, 0x10; cmp eax, 0x10
    static const uint8_t sig[] = { 0x57, 0x8B, 0xF9, 0x8B, 0x87, 0x38, 0x01, 0x00, 0x00, 0x83, 0xC0, 0x10, 0x83, 0xF8, 0x10 };
    void* f = exe + 0x74ED90;
    if (nt->FileHeader.TimeDateStamp == 1347326875u && (uintptr_t)f >= g_exeLo && (uintptr_t)f + sizeof sig <= g_exeHi &&
        !memcmp(f, sig, sizeof sig) && MH_CreateHook(f, (void*)EndPauseEffectHook, (void**)&g_origEndPauseEffect) == MH_OK &&
        MH_EnableHook(f) == MH_OK)
        Log("debug: exit guard on the pause effect end (no viewport client at exit) installed");
    else
        Log("debug: pause effect end not found - no exit guard");
}

// From DllMain (MinHook must be initialised before).
void DebugStart()
{
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    g_exeLo = (uintptr_t)base;
    g_exeHi = g_exeLo + nt->OptionalHeader.SizeOfImage;
    AddVectoredExceptionHandler(0, ExceptionTrace);
    SetUnhandledExceptionFilter(CrashLogger);
    void* ep = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "ExitProcess");
    if (!(ep && MH_CreateHook(ep, (void*)ExitProcessHook, (void**)&g_origExitProcess) == MH_OK && MH_EnableHook(ep) == MH_OK))
        Log("debug: exit hook failed");
    CloseHandle(CreateThread(nullptr, 0, DebugThread, nullptr, 0, nullptr));
}
