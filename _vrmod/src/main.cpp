// Entry point: log file, module info, start of the engine scan.
#include "common.h"
#include <share.h>
#include <stdio.h>
#include <stdarg.h>
#include <mutex>

static HINSTANCE g_self;
static FILE* g_log;
static std::mutex g_logLock;

std::wstring ModDir()
{
    static std::wstring s_dir;
    if (s_dir.empty()) {
        wchar_t p[MAX_PATH];
        GetModuleFileNameW(g_self, p, MAX_PATH);
        std::wstring s(p);
        s_dir = s.substr(0, s.find_last_of(L"\\/") + 1);
    }
    return s_dir;
}

void Log(const char* fmt, ...)
{
    if (!g_log) return;
    std::lock_guard<std::mutex> lk(g_logLock);
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

static void LogModule()
{
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    Log("exe: %ls", exe);
    Log("exe base %p (preferred %08X), size %08X, PE timestamp %u, LAA %d", base, nt->OptionalHeader.ImageBase,
        nt->OptionalHeader.SizeOfImage, nt->FileHeader.TimeDateStamp,
        (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) ? 1 : 0);
    if (nt->FileHeader.TimeDateStamp != 1347326875) Log("WARNING: unknown TFOC.exe build");
}

// UE3 starts its render thread in FEngineLoop::PreInit (exe+776E5C): mov [GUseThreadedRendering], ebp (=1);
// call StartRenderingThread - unless -ONETHREAD. With SingleThreadRender those 11 bytes are skipped (as -ONETHREAD
// would): the game thread draws and presents each frame itself, so every image is drawn exactly for the eye
// (and head pose) the game frame was set up for, and a frame can be drawn twice (both eyes).
static const uint32_t kStartRenderThreadRva = 0x776E5C, kUseThreadedRenderingRva = 0x15F6D20;

bool GameSingleThreadRender()
{
    static const uint8_t* const s_exe = (const uint8_t*)GetModuleHandleW(nullptr);
    return s_exe && *(volatile uint32_t*)(s_exe + kUseThreadedRenderingRva) == 0;
}

// Called on the game thread from Direct3DCreate9 (d3d9modes.cpp): the engine is running by then (code changed from
// DllMain made the game end at once - its startup checks the exe), and its render thread is not started yet.
static volatile long g_engineUp;   // Direct3DCreate9 was called: the startup check of the exe's code is over

void SingleThreadPatch()
{
    g_engineUp = 1;
    static bool done;
    if (done) return;
    done = true;
    NetEarlyPatches();
    if (!g_cfg.vrEnabled || !g_cfg.singleThreadRender) { Log("render: the engine's render thread is kept"); return; }
    uint8_t* p = (uint8_t*)GetModuleHandleW(nullptr) + kStartRenderThreadRva;
    if (p[0] != 0x89 || p[1] != 0x2D || p[6] != 0xE8) {
        Log("render: render thread start not found (%02X %02X .. %02X) - SingleThreadRender off", p[0], p[1], p[6]);
        g_cfg.singleThreadRender = 0;
        return;
    }
    DWORD old;
    VirtualProtect(p, 11, PAGE_EXECUTE_READWRITE, &old);
    memset(p, 0x90, 11);
    VirtualProtect(p, 11, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 11);
    Log("render: single-thread rendering (the render thread is not started)%s",
        GameSingleThreadRender() ? "" : " - TOO LATE, it already runs");
}

static DWORD WINAPI InitThread(LPVOID)
{
    EngineScanStart();
    MovieInstall();   // (binkw32.dll's code, not the exe's: before the logos)
    VRStart();
    // The hooks and patches below change the exe's code: done while the game's startup still checked it, they made it
    // crash in its first 0.2 s now and then (an access violation in MSVCR100 memcpy, then at exe+363ED2)
    for (int i = 0; i < 3000 && !g_engineUp; i++) Sleep(10);
    if (!g_engineUp) Log("init: no Direct3DCreate9 after 30 s - patching the code anyway");
    CameraStart();
    DebugInstallExitGuards();
    EngineInstallTravelGuards();
    EngineInstallPostProcessHooks();
    BodyStart();
    XInputInstallEngineGuards();
    InputBlockInstall();
    NetStart();
    return 0;
}

// The last headset session's log is kept as tfocvr_headset.log: each start truncates tfocvr.log, and the MockXR test
// runs (tools/vrstart.sh) start many times between two headset sessions. (The runtime's name is ~3 KB in.)
static void KeepHeadsetLog()
{
    std::wstring log = ModDir() + L"tfocvr.log";
    FILE* f = _wfsopen(log.c_str(), L"rb", _SH_DENYNO);
    if (!f) return;
    static char head[64 * 1024];
    size_t n = fread(head, 1, sizeof head - 1, f);
    fclose(f);
    head[n] = 0;
    const char* rt = strstr(head, "vr: runtime ");
    if (rt && strncmp(rt + 12, "MockXR", 6)) CopyFileW(log.c_str(), (ModDir() + L"tfocvr_headset.log").c_str(), FALSE);
}

static void BypassSingleInstanceForTest()
{
    wchar_t env[8] = {};
    if (GetEnvironmentVariableW(L"TFOCVR_ALLOW_MULTI", env, 8) == 0 || env[0] != L'1') return;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    if (!base) return;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 1347326875u) return;
    uint8_t* p = base + 0x00363E2Au;
    static const uint8_t expect[7] = { 0x3D, 0xB7, 0x00, 0x00, 0x00, 0x74, 0x22 };
    if (memcmp(p, expect, sizeof(expect)) != 0) {
        Log("main: multi-instance patch skipped (unexpected bytes at +0x363E2A)");
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(p + 5, 2, PAGE_EXECUTE_READWRITE, &old)) return;
    p[5] = 0x90;
    p[6] = 0x90;
    VirtualProtect(p + 5, 2, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p + 5, 2);
    Log("main: multi-instance check bypassed (TFOCVR_ALLOW_MULTI=1)");
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        wchar_t logEnv[MAX_PATH] = {};
        DWORD nLog = GetEnvironmentVariableW(L"TFOCVR_LOG_FILE", logEnv, MAX_PATH);
        const bool customLog = (nLog > 0 && nLog < MAX_PATH && logEnv[0]);
        if (!customLog) KeepHeadsetLog();
        // Deny writers so a second game instance cannot clobber this log; it gets its own file instead.
        std::wstring logName = customLog ? std::wstring(logEnv) : L"tfocvr.log";
        g_log = _wfsopen((ModDir() + logName).c_str(), L"w", _SH_DENYWR);
        if (!g_log && !customLog) g_log = _wfsopen((ModDir() + L"tfocvr_2.log").c_str(), L"w", _SH_DENYWR);
        Log("TFOC VR mod loaded (build %s %s)", __DATE__, __TIME__);
        LogModule();
        BypassSingleInstanceForTest();
        LoadConfig();
        {
            wchar_t flatEnv[16] = {};
            const wchar_t* cmdLine = GetCommandLineW();
            bool flatArg = cmdLine && (wcsstr(cmdLine, L"-flat") || wcsstr(cmdLine, L"-novr"));
            bool flatEnvSet = (GetEnvironmentVariableW(L"TFOCVR_FLAT", flatEnv, 16) > 0 && flatEnv[0] == L'1');
            if (flatArg || flatEnvSet) {
                g_cfg.vrEnabled = 0;
                Log("config: flatscreen PC mode requested (-flat / TFOCVR_FLAT=1)");
            }
        }
        Log("config: vr=%d mode=%d camera=%d aim=%d stereoPerFrame=%d singleThread=%d render %dx%d scale %.2f max %d "
            "worldScale %.0f eyes %.0f/%.0f controllers %d",
            g_cfg.vrEnabled, g_cfg.vrMode, g_cfg.cameraMode, g_cfg.aimMode, g_cfg.stereoPerFrame, g_cfg.singleThreadRender,
            g_cfg.renderWidth, g_cfg.renderHeight, g_cfg.renderScale, g_cfg.maxRenderSize, g_cfg.worldScale, g_cfg.eyeHeight,
            g_cfg.eyeForward, g_cfg.vrControllers);
        if (!g_cfg.vrEnabled) {
            g_cfg.renderWidth = g_cfg.renderHeight = 0;
            g_cfg.vrControllers = 0;
            g_cfg.blockMouseKeyboard = 0;
            g_cfg.singleThreadRender = 0;
            g_cfg.stereoPerFrame = 0;
            wchar_t multiEnv[8] = {};
            if (GetEnvironmentVariableW(L"TFOCVR_ALLOW_MULTI", multiEnv, 8) > 0 && multiEnv[0] == L'1') {
                g_cfg.alwaysFocused = 1;
            }
        }
        // Render size is queried lazily outside DllMain via VREnsureRuntimeRenderSize().
        RegistryInstallHooks();   // initialises MinHook
        NetInstallEarlyHooks();   // hooks ws2_32!WSAStartup before FEngineLoop::PreInit calls InitBdNet
        D3D9ModesInstall();
        DebugStart();
        FocusStart();
        CloseHandle(CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr));
    }
    return TRUE;
}
