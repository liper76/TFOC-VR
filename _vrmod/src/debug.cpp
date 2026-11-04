// Debug automation: commands written to tfocvr_cmd.txt (next to the DLL) drive a virtual gamepad and probe the engine.
// Lines:
//   press <A|B|X|Y|START|BACK|LB|RB|LS|RS|UP|DOWN|LEFT|RIGHT|LT|RT> <ms>
//   stick <LX|LY|RX|RY> <-1..1> <ms>       pad <LX> <LY> <RX> <RY> <LT 0..1> <RT 0..1> <ms>
//   wait <ms>                               release
//   watch <hex> | watchrw <hex> | watchseq <hex> <n> | watchseqw <hex> <n> | unwatch   (hardware data breakpoint)
//   dump <hex> <bytes>                      objs <ClassName> [max]     find <name or Pkg.Outer.Name>
//   countexec <hex> | countlog              members <Pkg.Class>   grep <text in object paths> [max]
//   poke <hex> <hex dword>                  setbits <hex> <hex mask>      (a write: for experiments)
// The exe is ASLR-relocated: hex addresses are absolute; "exe+<hex>" is accepted too.
#include "common.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <vector>
#include <mutex>
#include <intrin.h>
#include <tlhelp32.h>
#include "MinHook.h"

static std::mutex g_dbgMutex;
static XINPUT_GAMEPAD g_dbgPad;
static bool g_dbgActive;
static uintptr_t g_exeLo, g_exeHi;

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
static uintptr_t g_watchAddr;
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
    if (g_watchSeq > 0) {
        // Sequence mode: every access in order, with the caller chain, until the budget runs out.
        g_watchSeq--;
        StackTrace(c->Esp, 96, 6, stack, sizeof stack);
        Log("seq: exe+%X thread %lu stack:%s", (unsigned)(eip - g_exeLo), GetCurrentThreadId(), stack);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    long n = g_watchHits;
    for (long i = 0; i < n && i < 32; i++) if (g_watchSeen[i] == eip) return EXCEPTION_CONTINUE_EXECUTION;
    if (n < 32) {
        g_watchSeen[n] = eip;
        g_watchHits = n + 1;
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
    g_watchAddr = addr;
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

static void RunLine(const char* line)
{
    char cmd[32] = {}, a[256] = {};
    float v = 0, ms = 0, s[6] = {};
    unsigned u = 0, w = 0;
    XINPUT_GAMEPAD p = {};
    Log("debug: %s", line);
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
    } else if (sscanf_s(line, "objs %255s %f", a, 256u, &v) >= 1) {
        ListObjects(a, v > 0 ? (int)v : 20);
    } else if (sscanf_s(line, "members %255s", a, 256u) == 1) {
        ListMembers(a);
    } else if (sscanf_s(line, "grep %255s %f", a, 256u, &v) >= 1) {
        GrepObjects(a, v > 0 ? (int)v : 50);
    } else if (!strncmp(line, "gfx", 3)) {
        GfxQueue(line);
    } else if (!strncmp(line, "projscan", 8)) {
        ProjScan();
    } else if (sscanf_s(line, "fakescene %f", &v) == 1) {
        extern volatile DWORD g_fakeSceneUntil;
        g_fakeSceneUntil = GetTickCount() + (DWORD)(v * 1000.0f);
    } else if (sscanf_s(line, "poslog %f", &v) == 1) {
        extern volatile DWORD g_posLogUntil;
        g_posLogUntil = GetTickCount() + (DWORD)(v * 1000.0f);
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
    } else if (!strncmp(line, "skel", 4)) {
        BodyDebugSkel();
    } else if (sscanf_s(line, "pairsame %f", &v) == 1) {
        CameraDebugPairSame((int)v);
    } else if (sscanf_s(line, "hidebones %f %f", &v, &ms) == 2) {
        BodyDebugHide((int)v, (int)ms);
        ms = 0;
    } else if (sscanf_s(line, "pull %f", &v) == 1) {   // 1 list, 2 pull the nearest, 4 log the aim, 5 flick
        PullDebug((int)v);
    } else if (sscanf_s(line, "calibok %f", &v) == 1) {   // the grip adjustment: the trigger (1: the left grip on the gun)
        VRDebugCalib(1, (int)v);
    } else if (!strncmp(line, "calib", 5)) {   // the grip adjustment: Menu + B
        VRDebugCalib(0, 0);
    } else if (!strncmp(line, "melee", 5)) {   // log the robots the fists can hit
        MeleeDebug();
    } else if (!strncmp(line, "binds", 5)) {
        CameraDumpBindings();
    } else if (!strncmp(line, "hudsave", 7)) {
        extern volatile long g_hudSave;
        g_hudSave = 1;
    } else if (sscanf_s(line, "wheel %f %f", &v, &ms) == 2) {   // open the weapon wheel of a hand on a slot (hand -1: choose)
        VRDebugWheel((int)v, (int)ms);
        ms = 0;
    } else if (sscanf_s(line, "settings %f", &v) == 1) {   // open (1) / close (0) the VR settings menu
        VRDebugSettings((int)v);
    } else if (sscanf_s(line, "showbody %f", &v) == 1) {
        BodyDebugShowBody((int)v);
    } else if (sscanf_s(line, "eyes %f %f", &v, &ms) == 2) {   // first-person eye height / forward (Unreal units)
        CameraSetEyes(v, ms);
        ms = 0;
    } else if (sscanf_s(line, "wait %f", &ms) == 1) {
        Sleep((DWORD)ms);
    } else if (sscanf_s(line, "%31s", cmd, 32u) == 1 && !_stricmp(cmd, "release")) {
        SetPad({}, false);
    }
}

static DWORD WINAPI DebugThread(LPVOID)
{
    std::wstring path = ModDir() + L"tfocvr_cmd.txt";
    for (;;) {
        Sleep(200);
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
        if (!g_dbgActive) { SetPad({}, true); Sleep(1500); }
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

void LogMemory(const char* when)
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
    Log("exit: the game ends its process (code %u), called from %s", code, ModuleAt(_ReturnAddress(), at, sizeof(at)));
    LogMemory("at the exit");
    g_origExitProcess(code);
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
