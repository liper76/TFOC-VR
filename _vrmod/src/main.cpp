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
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(g_self, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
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

static DWORD WINAPI InitThread(LPVOID)
{
    EngineScanStart();
    VRStart();
    CameraStart();
    BodyStart();
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        // Deny writers so a second game instance cannot clobber this log; it gets its own file instead.
        g_log = _wfsopen((ModDir() + L"tfocvr.log").c_str(), L"w", _SH_DENYWR);
        if (!g_log) g_log = _wfsopen((ModDir() + L"tfocvr_2.log").c_str(), L"w", _SH_DENYWR);
        Log("TFOC VR mod loaded (build %s %s)", __DATE__, __TIME__);
        LogModule();
        RegistryInstallHooks();   // initialises MinHook
        DebugStart();
        FocusStart();
        CloseHandle(CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr));
    }
    return TRUE;
}
