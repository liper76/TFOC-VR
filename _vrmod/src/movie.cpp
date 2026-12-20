// Bink movies (the startup logos, the story videos): which one plays, and a skip. TFOC on PC skips none of them by any
// pad button (SkipMatinee is for real-time scenes only), so the VR controllers' skip (vr.cpp: a face button held
// [Input] SkipHold) jumps the playing movie to its last frame: Bink reports it done and the game goes on as if it had
// played out. The loading screens' movies (they loop until the level is in) are never skipped.
#include "common.h"
#include "MinHook.h"
#include <string.h>

typedef void*(__stdcall* BinkOpenFn)(const char* name, unsigned flags);
typedef int(__stdcall* BinkDoFrameFn)(void* bink);
typedef void(__stdcall* BinkCloseFn)(void* bink);
static BinkOpenFn g_origOpen;
static BinkDoFrameFn g_origDoFrame;
static BinkCloseFn g_origClose;

static const int kBinkFrames = 0x08, kBinkFrameNum = 0x0C;   // BINK: Width, Height, Frames, FrameNum (Bink 1.x)
static const int kMaxMovies = 8;
static struct { void* bink; char name[64]; bool skippable; bool fullscreen; } g_mv[kMaxMovies];
static CRITICAL_SECTION g_cs;
static volatile DWORD g_movieTick;      // a skippable movie decoded a frame then
static volatile DWORD g_anyMovieTick;   // any movie (a loading screen's too)
static volatile LONG g_skip;            // the skip asked for: done in the next frame step of the movie

static bool Skippable(const char* n)
{
    // the loading screens (they loop until the level is in), the menu's background, the blank filler
    return _strnicmp(n, "TF_LoadingScreen", 16) && _strnicmp(n, "TF_InitialStartup", 17) && _strnicmp(n, "BG_", 3) &&
           _strnicmp(n, "Blank", 5) && n[0];
}

static int Find(void* bink)
{
    for (int i = 0; i < kMaxMovies; i++) if (g_mv[i].bink == bink) return i;
    return -1;
}

static void* __stdcall HookOpen(const char* name, unsigned flags)
{
    void* b = g_origOpen(name, flags);
    if (!b) return b;
    InterlockedExchange(&g_skip, 0);
    char base[64] = "";
    if (!(flags & 0x00800000u)) {   // (BINKFILEHANDLE: name is a file handle)
        __try {
            const char* s = name;
            for (const char* p = name; *p; p++) if (*p == '\\' || *p == '/') s = p + 1;
            int k = 0;
            for (; s[k] && s[k] != '.' && k < 63; k++) base[k] = s[k];
            base[k] = 0;
            for (int j = 0; j < k; j++) if (base[j] < 32 || base[j] > 126) { base[0] = 0; break; }   // (from memory)
        } __except (1) { base[0] = 0; }
    }
    EnterCriticalSection(&g_cs);
    int i = Find(nullptr);
    if (i < 0) i = 0;
    g_mv[i].bink = b;
    strcpy_s(g_mv[i].name, base);
    g_mv[i].skippable = Skippable(base);
    g_mv[i].fullscreen = base[0] && _strnicmp(base, "BG_", 3) != 0 && _stricmp(base, "Blank") != 0;
    LeaveCriticalSection(&g_cs);
    Log("movie: %s opened, %u frames%s", base[0] ? base : "(no file name)", *(unsigned*)((char*)b + kBinkFrames),
        Skippable(base) ? "" : " (not skippable)");
    return b;
}

static int __stdcall HookDoFrame(void* bink)
{
    DWORD now = GetTickCount();
    EnterCriticalSection(&g_cs);
    int i = Find(bink);
    bool skippable = i >= 0 && g_mv[i].skippable;
    bool fullscreen = i >= 0 && g_mv[i].fullscreen;
    char mvName[64] = "";
    if (i >= 0) strcpy_s(mvName, g_mv[i].name);
    LeaveCriticalSection(&g_cs);
    if (fullscreen) g_anyMovieTick = now;
    if (skippable) g_movieTick = now;
    int r = g_origDoFrame(bink);
    // the skip: the frame just decoded counts as the last one - the game's player sees the movie at its end and
    // closes it (no seek: BinkGoto under the game's own streaming crashed in binkw32)
    if (skippable && g_skip) {
        InterlockedExchange(&g_skip, 0);
        unsigned* f = (unsigned*)((char*)bink + kBinkFrames);
        Log("movie: %s skipped at frame %u of %u", mvName, f[1], f[0]);
        if (f[0] > 1) f[1] = f[0];
    }
    return r;
}

static void __stdcall HookClose(void* bink)
{
    EnterCriticalSection(&g_cs);
    int i = Find(bink);
    if (i >= 0) {
        Log("movie: %s closed", g_mv[i].name);
        g_mv[i].bink = nullptr;
        g_mv[i].skippable = false;
        g_mv[i].fullscreen = false;
    }
    bool anyFull = false, anySkip = false;
    for (int j = 0; j < kMaxMovies; ++j) {
        if (g_mv[j].bink) {
            if (g_mv[j].fullscreen) anyFull = true;
            if (g_mv[j].skippable) anySkip = true;
        }
    }
    LeaveCriticalSection(&g_cs);
    if (!anyFull) g_anyMovieTick = 0;
    if (!anySkip) g_movieTick = 0;
    g_origClose(bink);
}

bool MoviePlaying() { DWORD t = g_movieTick; return t != 0 && GetTickCount() - t < 300; }
bool MovieAnyPlaying() { DWORD t = g_anyMovieTick; return t != 0 && GetTickCount() - t < 300; }
void MovieSkip()
{
    if (!MoviePlaying()) return;
    InterlockedExchange(&g_skip, 1);
    Log("movie: skip asked");
}

void MovieInstall()
{
    InitializeCriticalSection(&g_cs);
    HMODULE m = GetModuleHandleW(L"binkw32.dll");
    if (!m) m = LoadLibraryW(L"binkw32.dll");
    if (!m) { Log("movie: no binkw32.dll"); return; }
    void* open = (void*)GetProcAddress(m, "_BinkOpen@8");
    void* doFrame = (void*)GetProcAddress(m, "_BinkDoFrame@4");
    void* close = (void*)GetProcAddress(m, "_BinkClose@4");
    bool ok = open && doFrame && close;
    ok = ok && MH_CreateHook(open, (void*)HookOpen, (void**)&g_origOpen) == MH_OK;
    ok = ok && MH_CreateHook(doFrame, (void*)HookDoFrame, (void**)&g_origDoFrame) == MH_OK;
    ok = ok && MH_CreateHook(close, (void*)HookClose, (void**)&g_origClose) == MH_OK;
    ok = ok && MH_EnableHook(open) == MH_OK && MH_EnableHook(doFrame) == MH_OK &&
         MH_EnableHook(close) == MH_OK;
    Log("movie: Bink hooks %s", ok ? "installed (skip: a face button held)" : "FAILED");
}
