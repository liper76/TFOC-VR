// In-game menus that take the pad while the gameplay camera stays on: the Teletraan-1 store (TnInteractStore's
// ChoiceUIMovieHandle) and the like are Scaleform movies (GFxMoviePlayer) open with bCaptureInput. While one is open
// the VR controllers must work as the plain pad (B = back, Y, the bumpers), not the gameplay layout (vr.cpp).
//
// The movie players are found by a scan of GObjects on the game thread (a slice per camera update, a new round every
// 1.5 s; engine.cpp's object helpers are not for other threads); their flags are read on every call (any thread).
#include "common.h"
#include <unordered_map>
#include <mutex>
#include <algorithm>
#include <vector>

namespace {

std::mutex g_mutex;
std::vector<uintptr_t> g_movies;    // live movie players (not class defaults)
std::unordered_map<uintptr_t, bool> g_isMovieClass;
DWORD g_scanAt;
int g_flags = -2;                   // GFxMoviePlayer's bool dword (bMovieIsOpen 1, bCaptureInput 0x400)
uintptr_t g_shown;                  // the capturing movie last logged

// class -> parent class, from the class defaults (Default__X's archetype is Default__<parent of X>); engine.cpp's
// IsA looks each default up by name, far too slow for every class of a full scan
std::unordered_map<uintptr_t, uintptr_t> g_parent;

void BuildParents()
{
    g_parent.clear();
    char name[256];
    for (uint32_t i = 0, n = ObjCount(); i < n; i++) {
        uintptr_t o = ObjAt(i);
        if (!o || !ObjName(o, name, sizeof name) || strncmp(name, "Default__", 9)) continue;
        uintptr_t arch = ObjArchetype(o);
        if (uintptr_t c = ObjClass(o)) g_parent[c] = arch ? ObjClass(arch) : 0;
    }
}

bool DerivesFrom(uintptr_t c, uintptr_t base)
{
    for (int g = 0; c && g < 64; g++) {
        if (c == base) return true;
        auto it = g_parent.find(c);
        if (it == g_parent.end()) return false;
        c = it->second;
    }
    return false;
}

uintptr_t MovieBase()
{
    static uintptr_t base;
    static DWORD triedAt;
    if (!base && GetTickCount() - triedAt > 5000) {
        triedAt = GetTickCount();
        base = FindObject("GFxUI.GFxMoviePlayer", FindObject("Class"));
        if (!base) Log("ui: no GFxUI.GFxMoviePlayer class yet");
    }
    return base;
}

}  // namespace

// Game thread, on each camera update: the next slice of the scan for movie players.
void UIScanStep()
{
    static uint32_t cursor;
    static bool built;
    static std::vector<uintptr_t> found;
    static DWORD flagsAt;
    if (g_flags <= 0 && GetTickCount() - flagsAt > 5000) {   // (the GFxUI package may come later)
        flagsAt = GetTickCount();
        int f = PropOffset("GFxUI.GFxMoviePlayer.bMovieIsOpen");
        if (f > 0) Log("ui: GFxMoviePlayer.bMovieIsOpen +%X", f);
        g_flags = f;
    }
    if (g_flags <= 0) return;
    if (!cursor) {
        if (GetTickCount() - g_scanAt < 1500) return;
        if (!MovieBase()) return;
        g_scanAt = GetTickCount();
        found.clear();
        built = false;
    }
    uintptr_t base = MovieBase();
    char name[256];
    uint32_t n = ObjCount(), end = std::min(n, cursor + 20000);
    for (; cursor < end; cursor++) {
        uintptr_t o = ObjAt(cursor);
        if (!o) continue;
        uintptr_t c = ObjClass(o);
        if (!c) continue;
        auto it = g_isMovieClass.find(c);
        bool movie;
        if (it != g_isMovieClass.end()) movie = it->second;
        else {
            if (!built) { BuildParents(); built = true; }   // a class not seen yet (a level was loaded)
            movie = DerivesFrom(c, base);
            g_isMovieClass[c] = movie;
        }
        if (!movie) continue;
        if (ObjName(o, name, sizeof name) && !strncmp(name, "Default__", 9)) continue;
        // a class default's own movie (the checkpoint fade-in: Default__CheckpointManager.FadeInMovie0) is no menu
        uintptr_t outer = ObjOuter(o);
        if (outer && ObjName(outer, name, sizeof name) && !strncmp(name, "Default__", 9)) continue;
        found.push_back(o);
    }
    if (cursor < n) return;
    cursor = 0;
    static size_t shown = (size_t)-1;
    if (found.size() != shown) {
        shown = found.size();
        Log("ui: %u movie players", (unsigned)shown);
    }
    for (uintptr_t m : found) {   // (the names of the menus that take the pad, for the log)
        static uintptr_t told;
        uint32_t f = ReadU32(m + g_flags);
        if ((f & 1) && (f & 0x400) && m != told) {
            char path[256] = "";
            ObjPath(m, path, sizeof path);
            Log("ui: %08X is %s", (unsigned)m, path);
            told = m;
        }
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_movies = found;
}


// the live movie players found by the last scan (any thread)
std::vector<uintptr_t> UIMoviePlayers()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_movies;
}

// A Scaleform menu that captures the pad is open (any thread).
bool UIMenuCapturesInput()
{
    if (g_flags <= 0) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (uintptr_t m : g_movies) {
        bool ok = false;
        uint32_t f = ReadU32(m + g_flags, &ok);
        if (ok && (f & 1) && (f & 0x400)) {
            if (m != g_shown) { Log("ui: a menu takes the pad (%08X, flags %X)", (unsigned)m, f); g_shown = m; }
            return true;
        }
    }
    if (g_shown) { Log("ui: no menu takes the pad"); g_shown = 0; }
    return false;
}
