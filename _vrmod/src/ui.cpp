// In-game menus that take the pad while the gameplay camera stays on: the Teletraan-1 store (TnInteractStore's
// ChoiceUIMovieHandle) and the like are Scaleform movies (GFxMoviePlayer) open with bCaptureInput. While one is open
// the VR controllers must work as the plain pad (B = back, Y, the bumpers), not the gameplay layout (vr.cpp).
//
// The movie players are found by a scan of GObjects on the game thread (a slice of at most ~1 ms per camera update, a
// new round 0.5 s after the last; engine.cpp's object helpers are not for other threads); their flags are read on every
// call (any thread). (Whole slices of 20000 objects cost ~70 ms each: a 240 ms freeze every 1.5 s.)
#include "common.h"
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <vector>

namespace {

struct MovieEntry {
    uintptr_t ptr;
    uintptr_t cls;
};

std::mutex g_mutex;
std::vector<uintptr_t> g_movies;        // live validated movie players (for UIMoviePlayers)
std::vector<MovieEntry> g_movieEntries; // game-thread-only tracked movie players with class verification
std::vector<MovieEntry> g_notedEntries; // directly-noted players (e.g. PauseMenu_GFX on open) kept across sweeps
std::atomic<bool> g_capturesInput{ false };
std::unordered_map<uintptr_t, bool> g_isMovieClass;
DWORD g_scanAt;
std::atomic<int> g_flags{ -2 };                       // GFxMoviePlayer's bool dword (bMovieIsOpen 1, bCaptureInput 0x400)
uintptr_t g_shown;                      // the capturing movie last logged

// Validate tracked GFxMoviePlayer instances on the game thread every tick (zero cross-thread UAF!).
// Any object freed or recycled by UE3 GC is pruned immediately; real Scaleform bool dwords only use low bits
// (e.g. 0x0000049B), never high garbage/float bits (e.g. 0xC3E28EEF).
void RefreshLiveCaptureState()
{
    const int flagsOff = g_flags.load(std::memory_order_relaxed);
    if (flagsOff <= 0) {
        g_capturesInput.store(false, std::memory_order_relaxed);
        return;
    }
    bool pruned = false;
    uintptr_t capPtr = 0;
    uint32_t capFlags = 0;
    char capMovieName[128] = "";
    static int s_movieInfoOff = -2;
    if (s_movieInfoOff == -2) {
        s_movieInfoOff = PropOffset("GFxUI.GFxMoviePlayer.MovieInfo");
        if (s_movieInfoOff <= 0) s_movieInfoOff = 0x90;
    }
    for (size_t i = 0; i < g_movieEntries.size(); ) {
        const MovieEntry& e = g_movieEntries[i];
        if (!IsLiveObject(e.ptr) || ObjClass(e.ptr) != e.cls) {
            g_movieEntries.erase(g_movieEntries.begin() + i);
            pruned = true;
            continue;
        }
        bool ok = false;
        uint32_t f = ReadU32(e.ptr + flagsOff, &ok);
        if (ok && (f & 0xFFFF0000u) == 0 && (f & 0x401u) == 0x401u && !capPtr) {
            capPtr = e.ptr;
            capFlags = f;
            if (e.ptr != g_shown && s_movieInfoOff > 0) {
                uintptr_t mi = ReadU32(e.ptr + s_movieInfoOff);
                if (mi && IsLiveObject(mi)) ObjName(mi, capMovieName, sizeof capMovieName);
            }
        }
        ++i;
    }
    if (pruned) {
        std::vector<uintptr_t> live;
        live.reserve(g_movieEntries.size());
        for (const auto& e : g_movieEntries) live.push_back(e.ptr);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_movies = std::move(live);
    }
    if (capPtr) {
        if (capPtr != g_shown) {
            Log("ui: a menu takes the pad (%08X, flags %X, movie=%s)", (unsigned)capPtr, capFlags,
                capMovieName[0] ? capMovieName : "?");
            g_shown = capPtr;
        }
        g_capturesInput.store(true, std::memory_order_relaxed);
    } else {
        if (g_shown) {
            Log("ui: no menu takes the pad");
            g_shown = 0;
        }
        g_capturesInput.store(false, std::memory_order_relaxed);
    }
}

// class -> parent class, from the class defaults (Default__X's archetype is Default__<parent of X>); engine.cpp's
// IsA looks each default up by name, far too slow for every class of a full scan
// Time-sliced parent class table build (<= 0.9 ms per tick via batched ObjRun) — never stalls the game thread!
std::unordered_map<uintptr_t, uintptr_t> g_parent;
bool g_parentBuilding = false;
uint32_t g_parentCursor = 0;

bool StepBuildParents(LARGE_INTEGER freq, LARGE_INTEGER start, LONGLONG budget)
{
    uint32_t n = ObjCount();
    if (!g_parentBuilding) {
        g_parentBuilding = true;
        g_parentCursor = 0;
    }
    static uintptr_t pObjs[512];
    static uint16_t pIds[512];
    char name[128];
    LARGE_INTEGER now;
    while (g_parentCursor < n) {
        uint32_t got = ObjRun(g_parentCursor, 512, pObjs, pIds);
        if (!got) { g_parentCursor = n; break; }
        for (uint32_t k = 0; k < got; k++) {
            uintptr_t o = pObjs[k];
            if (!o || !ObjName(o, name, sizeof name) || strncmp(name, "Default__", 9)) continue;
            uintptr_t arch = ObjArchetype(o);
            if (uintptr_t c = ClassById(pIds[k])) g_parent[c] = arch ? ObjClass(arch) : 0;
        }
        g_parentCursor += got;
        QueryPerformanceCounter(&now);
        if (now.QuadPart - start.QuadPart >= budget) return false;
    }
    g_parentBuilding = false;
    g_parentCursor = 0;
    return true;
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

    static uint32_t g_uiCursor = 0;
    static bool g_uiBuilt = false;
    static std::vector<uintptr_t> g_uiFound;
    static uintptr_t g_uiIdClass[0x2000];
    static int8_t g_uiIdMovie[0x2000];
    static uint16_t g_uiIdRound[0x2000];
    static uint16_t g_uiRound = 0;
    static uint32_t g_uiLastScanObjCount = 0;
}  // namespace

// Game thread, on each camera update: the next slice of the scan for movie players.
void UIScanStep()
{
    uint32_t& cursor = g_uiCursor;
    bool& built = g_uiBuilt;
    std::vector<uintptr_t>& found = g_uiFound;
    static DWORD flagsAt;
    if (g_flags.load(std::memory_order_relaxed) <= 0 && GetTickCount() - flagsAt > 5000) {   // (the GFxUI package may come later)
        flagsAt = GetTickCount();
        int f = PropOffset("GFxUI.GFxMoviePlayer.bMovieIsOpen");
        if (f > 0) Log("ui: GFxMoviePlayer.bMovieIsOpen +%X", f);
        g_flags.store(f, std::memory_order_relaxed);
    }
    const int flagsOff = g_flags.load(std::memory_order_relaxed);
    if (flagsOff <= 0) { g_capturesInput.store(false, std::memory_order_relaxed); return; }
    // Always validate currently tracked movie players right now on the game thread (even between 500 ms rescans!)
    RefreshLiveCaptureState();
    // class id -> is a movie player, checked once per round against the class table (ids are reused after loads)
    uintptr_t (&idClass)[0x2000] = g_uiIdClass;
    int8_t (&idMovie)[0x2000] = g_uiIdMovie;
    uint16_t (&idRound)[0x2000] = g_uiIdRound;
    uint16_t& round = g_uiRound;
    uint32_t& s_lastScanObjCount = g_uiLastScanObjCount;
    const bool fastL01Prompt = CameraIsL01ControlConfirmContext();
    if (!cursor) {
        const DWORD interval = fastL01Prompt ? 100u : (CameraInGameplay() ? 2500u : 500u);
        const uint32_t curObjN = ObjCount();
        const DWORD age = GetTickCount() - g_scanAt;
        const bool allowEarlyObjChange = fastL01Prompt ? (age >= 80u) : (!CameraInGameplay() && age >= 250u);
        if (age < interval && !(allowEarlyObjChange && curObjN != s_lastScanObjCount)) return;
        if (!MovieBase()) return;
        g_scanAt = GetTickCount();
        s_lastScanObjCount = curObjN;
        found.clear();
        if (!++round) { memset(idRound, 0, sizeof idRound); round = 1; }
    }
    uintptr_t base = MovieBase();
    char name[256];
    uint32_t n = ObjCount();
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER start, now;
    QueryPerformanceCounter(&start);
    const LONGLONG budget = fastL01Prompt ? (freq.QuadPart / 250) : (freq.QuadPart / 1000);   // 4 ms in L01 prompt window, else 1 ms
    if (g_parentBuilding) {
        if (!StepBuildParents(freq, start, budget)) return;
        built = true;
    }
    static uintptr_t objs[512];
    static uint16_t ids[512];
    while (cursor < n) {
        uint32_t got = ObjRun(cursor, 512, objs, ids);
        if (!got) { cursor = n; break; }
        for (uint32_t k = 0; k < got; k++) {
            uint16_t id = ids[k];
            if (id >= 0x2000) continue;
            if (idRound[id] != round) {
                idRound[id] = round;
                uintptr_t c = ClassById(id);
                if (c != idClass[id] || !idMovie[id]) {
                    idClass[id] = c;
                    if (!c) idMovie[id] = -1;
                    else {
                        auto it = g_isMovieClass.find(c);
                        if (it == g_isMovieClass.end()) {
                            if (!g_parent.count(c)) {
                                if (!StepBuildParents(freq, start, budget)) {
                                    // Resume parent table next tick without losing this class ID
                                    idRound[id] = 0;
                                    cursor += k;
                                    return;
                                }
                                built = true;
                                for (auto mit = g_isMovieClass.begin(); mit != g_isMovieClass.end(); ) {
                                    if (!mit->second) mit = g_isMovieClass.erase(mit);
                                    else ++mit;
                                }
                            }
                            it = g_isMovieClass.emplace(c, DerivesFrom(c, base)).first;
                        }
                        idMovie[id] = it->second ? 1 : -1;
                    }
                }
            }
            if (idMovie[id] <= 0) continue;
            uintptr_t o = objs[k];
            if (ObjName(o, name, sizeof name) && !strncmp(name, "Default__", 9)) continue;
            // a class default's own movie (the checkpoint fade-in: Default__CheckpointManager.FadeInMovie0) is no menu
            uintptr_t outer = ObjOuter(o);
            if (outer && ObjName(outer, name, sizeof name) && !strncmp(name, "Default__", 9)) continue;
            found.push_back(o);
        }
        cursor += got;
        QueryPerformanceCounter(&now);
        if (now.QuadPart - start.QuadPart > budget) break;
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
        if (!IsLiveObject(m)) continue;
        uint32_t f = ReadU32(m + flagsOff);
        if ((f & 0xFFFF0000u) == 0 && (f & 0x401u) == 0x401u && m != told) {
            char path[256] = "";
            ObjPath(m, path, sizeof path);
            Log("ui: %08X is %s", (unsigned)m, path);
            told = m;
        }
    }
    g_movieEntries.clear();
    g_movieEntries.reserve(found.size());
    std::vector<uintptr_t> live;
    live.reserve(found.size());
    for (uintptr_t m : found) {
        if (!IsLiveObject(m)) continue;
        uintptr_t c = ObjClass(m);
        if (!c) continue;
        g_movieEntries.push_back({ m, c });
        live.push_back(m);
    }
    for (size_t ni = 0; ni < g_notedEntries.size(); ) {
        const MovieEntry& ne = g_notedEntries[ni];
        if (!IsLiveObject(ne.ptr) || ObjClass(ne.ptr) != ne.cls) {
            g_notedEntries.erase(g_notedEntries.begin() + ni);
            continue;
        }
        bool dup = false;
        for (const auto& ge : g_movieEntries) if (ge.ptr == ne.ptr) { dup = true; break; }
        if (!dup) {
            g_movieEntries.push_back(ne);
            live.push_back(ne.ptr);
        }
        ++ni;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_movies = std::move(live);
    }
    RefreshLiveCaptureState();
}

void UINoteMoviePlayer(uintptr_t m)
{
    if (!m || !IsLiveObject(m)) return;
    if (g_flags.load(std::memory_order_relaxed) <= 0) {
        int f = PropOffset("GFxUI.GFxMoviePlayer.bMovieIsOpen");
        if (f > 0) g_flags.store(f, std::memory_order_relaxed);
    }
    uintptr_t c = ObjClass(m);
    if (!c) return;
    auto addUnique = [&](std::vector<MovieEntry>& vec) {
        for (auto& e : vec) {
            if (e.ptr == m) { e.cls = c; return; }
        }
        vec.push_back({ m, c });
    };
    addUnique(g_notedEntries);
    addUnique(g_movieEntries);
    {
        std::vector<uintptr_t> live;
        live.reserve(g_movieEntries.size());
        for (const auto& e : g_movieEntries) live.push_back(e.ptr);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_movies = std::move(live);
    }
    RefreshLiveCaptureState();
}


// the live movie players found by the last scan (any thread)
std::vector<uintptr_t> UIMoviePlayers()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_movies;
}

// A Scaleform menu that captures the pad is open (any thread, lock-free & UAF-safe).
bool UIMenuCapturesInput()
{
    if (g_flags.load(std::memory_order_relaxed) <= 0) return false;
    return g_capturesInput.load(std::memory_order_relaxed);
}

void UIOnWorldUnload()
{
    g_uiCursor = 0;
    g_uiBuilt = false;
    g_uiFound.clear();
    memset(g_uiIdClass, 0, sizeof g_uiIdClass);
    memset(g_uiIdMovie, 0, sizeof g_uiIdMovie);
    memset(g_uiIdRound, 0, sizeof g_uiIdRound);
    g_uiRound = 0;
    g_uiLastScanObjCount = 0;
    g_isMovieClass.clear();
    g_parent.clear();
    g_parentBuilding = false;
    g_parentCursor = 0;
    g_movieEntries.clear();
    g_notedEntries.clear();
    g_shown = 0;
    g_capturesInput.store(false, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_movies.clear();
}
