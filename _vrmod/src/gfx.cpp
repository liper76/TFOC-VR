// The game's Scaleform movies driven from the mod (port of TWFC-VR's gfx.cpp): ActionScript variables read and
// written by path in a movie's view. The movies are the GFxMoviePlayer objects ui.cpp finds; a player's pMovie
// (+0x30) is the native FGFxMovie, which holds the GFxMovieView.
#include "common.h"
#include "serverbrowser.h"
#include "netui.h"
#include "bossmode.h"
#include "sdk_mods.h"
#include "vricons.h"
#include "vrprompts.h"
#include "vrkeyboard.h"
#include "customchar.h"
#include "MinHook.h"
#include <string>
#include <vector>
#include <mutex>
#include <stdlib.h>
#include <stdio.h>
#include <algorithm>
#include <math.h>
#include <wctype.h>
#include <atomic>
#include <unordered_map>
#include <wincodec.h>

extern volatile long g_rtTrace;   // hud.cpp: debug "rttrace <n>"
void GfxIconsCommand(const char* arg);
void LogCursorCheck();

namespace {

const int kPlayerMovie = 0x30;             // GFxMoviePlayer.pMovie: FGFxMovie*
const int kPlayerInfo = 0x90;              // GFxMoviePlayer.MovieInfo: the SwfMovie (Hud_GFX, ...)
int g_viewOff = 0x34;                      // FGFxMovie: GFxMovieView* (GFx 3.3; "gfxview" overrides)
const int kVtSetVariable = 0x40;           // GFxMovieView vtable (GFx 3.3): SetVariable(path, const GFxValue&, setType) ret 0xC
const int kVtGetVariable = 0x44;           // GetVariable(GFxValue* out, path) ret 8
const int kVtInvoke = 0x5C;                // Invoke(method path, GFxValue* result, const GFxValue* args, n) ret 0x10 (+0x58: the varargs one)
const uintptr_t kRvaReleaseValue = 0xBD98F0;   // ObjectInterface::ObjectRelease(GFxValue*, data), thiscall

// GFx 3.3 GFxValue: the object interface (managed values), the type, the value
struct GFxValue {
    void* iface;
    unsigned type;
    union { double n; bool b; const char* s; const wchar_t* w; void* p; };
};
static_assert(sizeof(GFxValue) == 16, "GFxValue");
typedef GFxValue GFxArg;
typedef bool(__fastcall* SetVariableFn)(void* view, void* edx, const char* path, const GFxValue* v, int setType);
typedef bool(__fastcall* GetVariableFn)(void* view, void* edx, GFxValue* out, const char* path);
typedef bool(__fastcall* InvokeFn)(void* view, void* edx, const char* method, GFxValue* result, const GFxArg* args, unsigned n);
typedef void(__fastcall* ReleaseFn)(void* iface, void* edx, GFxValue* v, void* data);

std::mutex g_lock;
std::vector<std::string> g_queue;
uintptr_t g_exeLo, g_exeHi;

bool InExe(uintptr_t a)
{
    return EngineInExe(a);
}

// the player's HUD movie: PlayerController.myHUD (a TnHUD).HudMovie
uintptr_t HudPlayer()
{
    static int hudOff = -1, movieOff = -1;
    static uintptr_t gfxCls = 0;
    static DWORD triedAt;
    if ((hudOff <= 0 || movieOff <= 0 || !gfxCls) && (!triedAt || GetTickCount() - triedAt > 2000)) {   // (none before the classes load)
        triedAt = GetTickCount() | 1;
        if (hudOff <= 0) hudOff = PropOffset("Engine.PlayerController.myHUD");
        if (movieOff <= 0) movieOff = PropOffset("TransGame.TnHUD.HudMovie");
        if (!gfxCls) gfxCls = FindObject("GFxMoviePlayer", FindObject("Class"));
        if (hudOff > 0 && movieOff > 0) Log("gfx: PlayerController.myHUD +%X, TnHUD.HudMovie +%X", hudOff, movieOff);
    }
    uintptr_t pc = CameraPlayerController();
    if (!pc || hudOff <= 0 || movieOff <= 0) return 0;
    static uintptr_t s_lastPc = 0, s_lastHud = 0, s_lastMovie = 0, s_lastMovieCls = 0;
    if (pc == s_lastPc && s_lastMovie && IsLiveObject(s_lastMovie) && ObjClass(s_lastMovie) == s_lastMovieCls) {
        return s_lastMovie;
    }
    if (!IsLiveObject(pc)) { s_lastPc = s_lastHud = s_lastMovie = s_lastMovieCls = 0; return 0; }
    bool ok = true;
    uintptr_t hud = ReadU32(pc + hudOff, &ok);
    if (!ok || !hud || !IsLiveObject(hud)) { s_lastPc = s_lastHud = s_lastMovie = s_lastMovieCls = 0; return 0; }
    uintptr_t m = ReadU32(hud + movieOff, &ok);
    if (!ok || !m || !IsLiveObject(m)) { s_lastPc = s_lastHud = s_lastMovie = s_lastMovieCls = 0; return 0; }
    if (gfxCls && !IsA(m, gfxCls)) return 0;
    s_lastPc = pc;
    s_lastHud = hud;
    s_lastMovie = m;
    s_lastMovieCls = ObjClass(m);
    return m;
}

// The HUD movie's post-process chains (Hud_GFX's SwfMovie.PostProcessChains: [0] the low-health tunnel,
// UI_GFxHud_p.LowHealth.LowHealthScreenEffect, [1] the static discharge): when the game turns one on
// (GFxMoviePlayer.ActivatePostProcessChain, its CurrentPostProcessChainIndex), the movie is drawn into a texture of
// its own (exe+97E33A binds it) and the chain's material puts it on the frame afterwards (exe+6AC986) - past the
// HUD's layer redirect (hud.cpp), so in the headset the whole HUD went into the eye image at full size (the big
// crosshair over the view) and the HUD's panel was empty (the user's item 9 of 2026-11-17; the effect's
// bShowInGame, cleared before, did not stop the texture path). The index is held at -1: the HUD is drawn as at full
// health, onto its panel; its own health bar still shows the low health. Game thread, each camera update.
void HoldHudPostProcessOff()
{
    static int off = -1;
    static DWORD triedAt, loggedAt;
    static int held;
    if (off <= 0 && (!triedAt || GetTickCount() - triedAt > 2000)) {   // (none before the classes load)
        triedAt = GetTickCount() | 1;
        off = PropOffset("GFxUI.GFxMoviePlayer.CurrentPostProcessChainIndex");
    }
    uintptr_t hud = off > 0 ? HudPlayer() : 0;
    if (!hud || !IsLiveObject(hud)) return;
    bool ok = true;
    int32_t idx = (int32_t)ReadU32(hud + off, &ok);
    if (!ok || idx == -1) return;
    __try {
        *reinterpret_cast<int32_t*>(hud + off) = -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    held++;
    DWORD now = GetTickCount();
    if (!loggedAt || now - loggedAt > 5000) {   // (how often the game turns it back on: once, or each frame)
        loggedAt = now;
        Log("gfx: the HUD's post-process chain %d held off (%d times since the last line) - the HUD stays on its panel", idx, held);
        held = 0;
    }
}

// the movie player whose SwfMovie is named so
uintptr_t FindPlayer(const char* name)
{
    char n[256];
    if (!_stricmp(name, "Hud_GFX") || !_stricmp(name, "hud")) return HudPlayer();
    for (uintptr_t m : UIMoviePlayers()) {
        uintptr_t info = ReadU32(m + kPlayerInfo);
        if (info && ObjName(info, n, sizeof n) && !_stricmp(n, name)) return m;
    }
    return 0;
}

void* ViewOf(uintptr_t player)
{
    if (!player || g_viewOff < 0) return nullptr;
    uintptr_t mv = ReadU32(player + kPlayerMovie);
    return mv ? (void*)(uintptr_t)ReadU32(mv + g_viewOff) : nullptr;
}

// a string value's text (managed strings hold a const char**)
const char* Str(const GFxValue& v)
{
    if ((v.type & 0xF) != 4 || !v.p) return nullptr;
    __try {
        return (v.type & 0x40) ? *(const char**)v.p : v.s;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

const wchar_t* WStr(const GFxValue& v)
{
    if ((v.type & 0xF) != 5 || !v.p) return nullptr;
    // In Scaleform GFx 3.3, BOTH unmanaged (0x05) and managed (0x45) VT_StringW store const wchar_t* directly in v.w
    // (managed VT_StringW places the GASStringNode* 4 bytes BEFORE the wide string buffer at ((void**)v.p)[-1]).
    return v.w;
}

void Release(GFxValue& v)
{
    if ((v.type & 0x40) && v.iface) {
        static const uintptr_t s_exe = (uintptr_t)GetModuleHandleW(nullptr);
        __try {
            ((ReleaseFn)(s_exe + kRvaReleaseValue))(v.iface, nullptr, &v, v.p);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    v = {};
}

bool CallGet(void* view, const char* path, GFxValue* out)
{
    __try {
        auto fn = (GetVariableFn)(*(uintptr_t**)view)[kVtGetVariable / 4];
        return fn(view, nullptr, out, path);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallSet(void* view, const char* path, const GFxValue* v)
{
    __try {
        auto fn = (SetVariableFn)(*(uintptr_t**)view)[kVtSetVariable / 4];
        return fn(view, nullptr, path, v, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallInvoke(void* view, const char* method, GFxValue* result, const GFxArg* args, unsigned n)
{
    __try {
        auto fn = (InvokeFn)(*(uintptr_t**)view)[kVtInvoke / 4];
        return fn(view, nullptr, method, result, args, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ParseValue(const char* text, unsigned* type, double* n, bool* b, const char** s)
{
    char* end = nullptr;
    double d = strtod(text, &end);
    if (!_stricmp(text, "true") || !_stricmp(text, "false")) { *type = 2; *b = !_stricmp(text, "true"); }
    else if (*text && end && !*end) { *type = 3; *n = d; }
    else { *type = 4; *s = text; }
}

void Describe(const GFxValue& v, char* out, size_t n)
{
    __try {
        switch (v.type & 0xF) {
        case 0: _snprintf_s(out, n, _TRUNCATE, "undefined"); break;
        case 1: _snprintf_s(out, n, _TRUNCATE, "null"); break;
        case 2: _snprintf_s(out, n, _TRUNCATE, "bool %s", v.b ? "true" : "false"); break;
        case 3: _snprintf_s(out, n, _TRUNCATE, "number %g", v.n); break;
        case 4: _snprintf_s(out, n, _TRUNCATE, "string \"%.200s\"", Str(v) ? Str(v) : ""); break;
        case 5: _snprintf_s(out, n, _TRUNCATE, "wstring \"%.200ls\"", WStr(v) ? WStr(v) : L""); break;
        default: _snprintf_s(out, n, _TRUNCATE, "type %u (%p)", v.type, v.p); break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        _snprintf_s(out, n, _TRUNCATE, "type %u (unreadable)", v.type);
    }
}

std::string ClipAtDepth(void* view, const std::string& parent, int depth)
{
    GFxArg a = {};
    a.type = 3;
    a.n = depth;
    GFxValue r = {};
    if (!CallInvoke(view, (parent + ".getInstanceAtDepth").c_str(), &r, &a, 1)) return "";
    std::string p;
    if (Str(r)) {
        p = Str(r);
    } else if ((r.type & 0xF) >= 6) {
        // a clip object: park it in a variable and read its slash path ("/hud_mc/x")
        CallSet(view, "_root.__vrclip", &r);
        GFxValue t = {};
        if (CallGet(view, "_root.__vrclip._target", &t) && Str(t)) {
            p = "_root";
            for (const char* c = Str(t); *c; c++) p += *c == '/' ? '.' : *c;
            if (p == "_root.") p = "_root";
        }
        Release(t);
        GFxValue u = {};
        u.type = 0;
        CallSet(view, "_root.__vrclip", &u);
    }
    Release(r);
    if (!strncmp(p.c_str(), "_level0.", 8)) p = "_root." + p.substr(8);
    return p;
}

int NextHighestDepth(void* view, const std::string& clip)
{
    GFxValue r = {};
    if (!CallInvoke(view, (clip + ".getNextHighestDepth").c_str(), &r, nullptr, 0) || (r.type & 0xF) != 3) return -1;
    return (int)r.n;
}

void LogKids(void* view, const char* path, int timeline)
{
    int next = NextHighestDepth(view, path);
    Log("gfx: clips in %s (next highest depth %d):", path, next);
    auto one = [&](int depth, int shown) {
        std::string p = ClipAtDepth(view, path, depth);
        if (p.empty()) return;
        char vis[64], x[64], y[64], alpha[64];
        GFxValue v = {};
        CallGet(view, (p + "._visible").c_str(), &v); Describe(v, vis, sizeof(vis)); Release(v);
        CallGet(view, (p + "._x").c_str(), &v); Describe(v, x, sizeof(x)); Release(v);
        CallGet(view, (p + "._y").c_str(), &v); Describe(v, y, sizeof(y)); Release(v);
        CallGet(view, (p + "._alpha").c_str(), &v); Describe(v, alpha, sizeof(alpha)); Release(v);
        Log("gfx:   depth %d: %s  visible %s, x %s, y %s, alpha %s", shown, p.c_str(), vis, x, y, alpha);
    };
    for (int d = 1; d <= timeline; d++) one(d - 16384, d);
    for (int d = 0; d < next && d < 2000; d++) one(d, d);
    for (int d = std::max(2000, next - 200); d < next; d++) one(d, d);
}

// "gfxmovies": the movie players, their SwfMovie and FGFxMovie, and the FGFxMovie's pointers to objects with a
// vtable in the exe (the view's candidates)
void LogMovies()
{
    char n[256], p[256];
    for (uintptr_t m : UIMoviePlayers()) {
        uintptr_t info = ReadU32(m + kPlayerInfo), mv = ReadU32(m + kPlayerMovie);
        ObjPath(m, p, sizeof p);
        if (!info || !ObjName(info, n, sizeof n)) strcpy_s(n, "?");
        Log("gfx: player %08X %s movie %s FGFxMovie %08X flags %X", (unsigned)m, p, n, (unsigned)mv, ReadU32(m + 0x94));
        for (int k = 0; mv && k < 0x80; k += 4) {
            bool ok = false;
            uintptr_t q = ReadU32(mv + k, &ok);
            uintptr_t vt = ok && q ? ReadU32(q, &ok) : 0;
            if (ok && InExe(vt))
                Log("gfx:   +%02X %08X vtable exe+%X (+0x38 exe+%X, +0x94 exe+%X)", k, (unsigned)q, (unsigned)(vt - g_exeLo),
                    (unsigned)(ReadU32(vt + 0x38) - g_exeLo), (unsigned)(ReadU32(vt + 0x94) - g_exeLo));
        }
    }
}

void* FindDrawnStoreView();
std::atomic<bool> g_dbgShowCursor{ false };

void Run(const std::string& line)
{
    char cmd[16] = {}, target[256] = {};
    int used = 0;
    if (!strncmp(line.c_str(), "gfxmovies", 9)) { LogMovies(); return; }
    if (!strncmp(line.c_str(), "gfxicons", 8)) { ::GfxIconsCommand(line.c_str() + 8); return; }
    if (sscanf_s(line.c_str(), "gfxview %x", &used) == 1) { g_viewOff = used; Log("gfx: view at FGFxMovie+%X", used); return; }
    if (!strncmp(line.c_str(), "gfx showcursor", 14)) {
        g_dbgShowCursor = (atoi(line.c_str() + 14) != 0);
        Log("gfx: dbgShowCursor = %d", g_dbgShowCursor.load() ? 1 : 0);
        return;
    }
    if (!strncmp(line.c_str(), "gfx cursorcheck", 15)) {
        ::LogCursorCheck();
        return;
    }
    if (sscanf_s(line.c_str(), "%15s %255s %n", cmd, (unsigned)sizeof(cmd), target, (unsigned)sizeof(target), &used) < 2) return;
    const char* value = line.c_str() + used;
    char movie[64] = "Hud_GFX";
    const char* path = target;
    if (const char* c = strchr(target, ':')) {
        sprintf_s(movie, "%.*s", (int)(c - target), target);
        path = c + 1;
    }
    uintptr_t player = FindPlayer(movie);
    void* view = ViewOf(player);
    if (!view && !_stricmp(movie, "Store_GFX")) view = FindDrawnStoreView();
    Log("gfx: %s player %08X view %p", movie, (unsigned)player, view);
    if (!view) { Log("gfx: no movie %s (view at +%X)", movie, g_viewOff); return; }
    GFxValue v = {};
    char desc[300];
    if (!_stricmp(cmd, "gfxget")) {
        bool ok = CallGet(view, path, &v);
        Describe(v, desc, sizeof(desc));
        Log("gfx: %s %s = %s%s", movie, path, desc, ok ? "" : " (failed)");
        Release(v);
    } else if (!_stricmp(cmd, "gfxset")) {
        ParseValue(value, &v.type, &v.n, &v.b, &v.s);
        bool ok = CallSet(view, path, &v);
        Describe(v, desc, sizeof(desc));
        Log("gfx: %s %s := %s%s", movie, path, desc, ok ? "" : " (failed)");
    } else if (!_stricmp(cmd, "gfxcall")) {
        std::vector<std::string> words;
        char buf[256];
        for (const char* p = value; sscanf_s(p, "%255s %n", buf, (unsigned)sizeof(buf), &used) == 1; p += used)
            words.push_back(buf);
        GFxArg args[8] = {};
        unsigned n = 0;
        for (; n < words.size() && n < 8; n++) ParseValue(words[n].c_str(), &args[n].type, &args[n].n, &args[n].b, &args[n].s);
        bool ok = CallInvoke(view, path, &v, args, n);
        Describe(v, desc, sizeof(desc));
        Log("gfx: %s %s(%u args) -> %s%s", movie, path, n, desc, ok ? "" : " (failed)");
        Release(v);
    } else if (!_stricmp(cmd, "gfxkids")) {
        LogKids(view, path, atoi(value) > 0 ? atoi(value) : 64);
    }
}

// ---- the HUD movie drawn in layers (TWFC-VR's) ----
// While hud.cpp has the HUD's drawing on its layers (HudSplitActive), the HUD movie is drawn up to three times, each
// time with only the parts of that layer visible (their _visible set before and given back after; nothing of the
// game runs in between):
// - kHudEyes: the markers (waypoints, names) - into the eye image, drawn by the game for each eye's view;
// - kHudPanel: the rest but the crosshair - the floating panel; Minimal: without the marks around the crosshair and
//   the damage direction marks, Prompts: with the button hints below the crosshair;
// - kHudReticle: the crosshair - the VR reticle (ReticleStyle=1).
// The parts are found by name or, unnamed (instanceN is numbered at run time), by their depth in the timeline.
// Other movies go on the panel.
const uintptr_t kRvaDisplay = 0xC49350;   // GFxMovieView::Display (vtable +0x98; +0x94 is Advance)
typedef void(__fastcall* DisplayFn)(void* view, void* edx);
DisplayFn g_origDisplay;

enum {
    cMarkers, cHud, cModal, cScope, cTopLeft, cBottomLeft, cTopRight, cBottomRight, cMidCenter,
    cCrossGroup, cDamageDir,
    cHint1, cRightBelow, cHint2, cCentre1, cLeftAbove, cRightAbove, cCentre2, cCross, cReloading,
    cHudFirst, cTopCenter, cMidLeft, cMidRight, cBottomCenter, cGlowRight, cGlowLeft, cHudLast,
    kClips
};
const struct { int parent; const char* name; int depth; } kClipDef[kClips] = {
    { -1, "markers_mc", 0 },                 // waypoints, names
    { -1, "hud_mc", 0 },
    { cHud, "modalHudManager_mc", 0 },
    { cHud, "scopeManager_mc", 0 },          // the scope overlay of zoomed aiming
    { cHud, "topLeft_mc", 0 },
    { cHud, "bottomLeft_mc", 0 },            // health
    { cHud, "topRight_mc", 0 },
    { cHud, "bottomRight_mc", 0 },
    { cHud, "midCenter_mc", 0 },
    { cMidCenter, nullptr, 1 },              // the crosshair's group: the crosshair and the anchors around it
    { cMidCenter, nullptr, 19 },             // damage and missile direction marks
    { cCrossGroup, nullptr, 1 },             // below the crosshair (y 140): button hints
    { cCrossGroup, nullptr, 3 },             // (40, 20)
    { cCrossGroup, nullptr, 5 },             // (0, 140)
    { cCrossGroup, nullptr, 7 },             // at the crosshair: hit marks
    { cCrossGroup, nullptr, 9 },             // (-40, -20)
    { cCrossGroup, nullptr, 11 },            // (40, -20)
    { cCrossGroup, nullptr, 13 },            // at the crosshair
    { cCrossGroup, "crosshairAnchor_mc", 0 },
    { cCrossGroup, "reloading_mc", 0 },
    // (the rest of hud_mc: none of it belongs on the reticle)
    { cHud, nullptr, 1 },                    // instance21 (centred, empty so far)
    { cHud, "topCenter_mc", 0 },
    { cHud, "midLeft_mc", 0 },
    { cHud, "midRight_mc", 0 },
    { cHud, "bottomCenter_mc", 0 },          // the pickup / tutorial hints ("Hold X to pick up ...")
    { cHud, "lowGlowBottomRight_mc", 0 },
    { cHud, "lowGlowBottomLeft_mc", 0 },
    { cHud, nullptr, 125 },                  // instance22 (0, -70)
};
std::string g_clipPath[kClips];
std::string g_visPath[kClips];   // "<clip>._visible"
void* g_clipsView;               // the HUD view they were found in
DWORD g_clipsFailedAt;
DWORD g_optionalRetryAt;

// Track dynamically attached hitmarker clips in cCrossGroup / cCentre1 for VR hit-confirmation haptics
// (works identically with FloatingHud=1 and FloatingHud=0).
void* g_hitView;
std::vector<std::string> g_seenHitClips;
int g_hitClipLogN;

bool ContainsAsciiCI(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    size_t nl = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) ++i;
        if (i == nl) return true;
    }
    return false;
}

bool IsHitMarkerClipPath(const std::string& p)
{
    return ContainsAsciiCI(p.c_str(), "causeDamage") || ContainsAsciiCI(p.c_str(), "hitMark") ||
           ContainsAsciiCI(p.c_str(), "hitConfirm") || ContainsAsciiCI(p.c_str(), "hitInd") ||
           ContainsAsciiCI(p.c_str(), "damageMark");
}

void ScanCrosshairHitMarks(void* view)
{
    if (!g_cfg.hitHaptics || !CameraInGameplay() || !view) return;
    static void* s_lastNextView = nullptr;
    static int s_lastNextCross = -1, s_lastNextCentre = -1;
    int nextCross = g_clipPath[cCrossGroup].empty() ? 0 : NextHighestDepth(view, g_clipPath[cCrossGroup]);
    int nextCentre = g_clipPath[cCentre1].empty() ? 0 : NextHighestDepth(view, g_clipPath[cCentre1]);
    if (view == s_lastNextView && nextCross == s_lastNextCross && nextCentre == s_lastNextCentre && g_seenHitClips.empty())
        return;
    s_lastNextView = view;
    s_lastNextCross = nextCross;
    s_lastNextCentre = nextCentre;

    std::vector<std::string> cur;
    auto scanParent = [&](const std::string& parent, int next) {
        if (parent.empty() || next <= 0) return;
        for (int d = std::max(0, next - 32); d < next; d++) {
            std::string p = ClipAtDepth(view, parent, d);
            if (!p.empty() && IsHitMarkerClipPath(p)) cur.push_back(std::move(p));
        }
    };
    scanParent(g_clipPath[cCrossGroup], nextCross);
    scanParent(g_clipPath[cCentre1], nextCentre);
    if (view != g_hitView) {
        g_hitView = view;
        g_seenHitClips = std::move(cur);
        return;   // suppress on initial scan when entering a level / view
    }
    if (cur.empty() && g_seenHitClips.empty()) return;
    bool hit = false;
    for (const auto& p : cur) {
        bool known = false;
        for (const auto& old : g_seenHitClips) if (old == p) { known = true; break; }
        if (!known) {
            if (g_cfg.logFps || g_hitClipLogN < 30) {
                g_hitClipLogN++;
                Log("gfx: hit mark %s", p.c_str());
            }
            hit = true;
        }
    }
    g_seenHitClips = std::move(cur);
    if (hit) VRHapticHit();
}

// Only hud_mc is strictly required for the HUD split; markers_mc and crosshair clips are split whenever present
// so turret/vehicle HUD timeline frames that omit crosshairAnchor_mc never abort kHudEyes or kHudPanel.
bool RequiredClip(int i)
{
    return i == cHud;
}

bool FindClips(void* view)
{
    if (view == g_clipsView) return true;
    if (g_clipsFailedAt && GetTickCount() - g_clipsFailedAt < 150) return false;
    std::string path[kClips];
    for (int i = 0; i < kClips; i++) {
        const std::string parent = kClipDef[i].parent < 0 ? "_root" : path[kClipDef[i].parent];
        path[i] = kClipDef[i].name ? parent + "." + kClipDef[i].name : ClipAtDepth(view, parent, kClipDef[i].depth - 16384);
        GFxValue v = {};
        if (path[i].empty() || !CallGet(view, (path[i] + "._visible").c_str(), &v) || (v.type & 0xF) != 2) {
            Release(v);
            if (!RequiredClip(i)) continue;
            if (!g_clipsFailedAt) Log("gfx: HUD part %d (%s) not found: no layers", i, path[i].c_str());
            g_clipsFailedAt = GetTickCount() | 1;
            return false;
        }
    }
    for (int i = 0; i < kClips; i++) {
        g_clipPath[i] = path[i];
        g_visPath[i] = path[i].empty() ? "" : path[i] + "._visible";
    }
    g_clipsView = view;
    g_clipsFailedAt = 0;
    Log("gfx: HUD layers: markers %s, crosshair %s", path[cMarkers].c_str(), path[cCross].c_str());
    return true;
}

// the views drawn lately (tracks draw order per frame so topmost modals receive laser input, plus hides NewCursor)
enum : uint8_t { kViewInteractive = 0, kViewHud = 1, kViewCursor = 2, kViewSkip = 3 };
struct DrawnEntry {
    void* view;
    DWORD at;
    DWORD classifiedAt;
    uint32_t frameSeq;
    uint32_t drawOrder;
    uint8_t kind;
    uint8_t menuTag;
};
DrawnEntry g_drawn[16];
uint32_t g_gfxFrameSeq = 1;
uint32_t g_gfxLastOrderSeq = 0;
uint32_t g_gfxDrawOrder = 0;
std::atomic<uint32_t> g_modalDrawnSeq{ 0 };
std::atomic<DWORD> g_meleePromptAt{ 0 };
std::atomic<DWORD> g_meleePromptVisAt{ 0 };
std::atomic<uint32_t> g_customCharDrawnSeq{ 0 };
std::atomic<void*> g_customCharView{ nullptr };
std::atomic<bool> g_menuPtrActive{ false };
std::atomic<bool> g_gfxMenuHover{ false };
bool g_loggedCursorHide = false;

uint8_t ClassifyDrawnView(void* view, uint8_t* outMenuTag = nullptr)
{
    if (outMenuTag) *outMenuTag = 0;
    if (!view) return kViewSkip;
    if (view == ViewOf(HudPlayer())) return kViewHud;
    char n[128] = "";
    for (uintptr_t m : UIMoviePlayers()) {
        if (!m || !IsLiveObject(m)) continue;
        if (ViewOf(m) != view) continue;
        uintptr_t info = ReadU32(m + kPlayerInfo);
        if (info && IsLiveObject(info) && ObjName(info, n, sizeof n)) {
            if (outMenuTag) {
                if (strstr(n, "MessagePrompt") || strstr(n, "TextPrompt") ||
                    strstr(n, "Inversion") || strstr(n, "Confirm")) *outMenuTag = 3;
                else if (strstr(n, "CustomTransformers") || strstr(n, "CustomChar")) *outMenuTag = 1;
            }
            if (strstr(n, "Cursor") || !_stricmp(n, "NewCursor")) return kViewCursor;
            if (strstr(n, "Saving") || strstr(n, "Loading") || strstr(n, "LoadScreen") ||
                strstr(n, "MovieLoader") || strstr(n, "Fade") || strstr(n, "Notifies") ||
                strstr(n, "Notify") || strstr(n, "SafeFrame") || !_stricmp(n, "Hud_GFX"))
                return strstr(n, "Hud") ? kViewHud : kViewSkip;
        }
        break;
    }
    GFxValue v = {};
    bool hasCursorMc = CallGet(view, "_root.cursor_mc", &v) && (v.type & 0xF) >= 6;
    Release(v);
    if (hasCursorMc) return kViewCursor;
    GFxValue sv = {};
    bool hasSaving = CallGet(view, "_root.saving_mc", &sv) && (sv.type & 0xF) >= 6;
    Release(sv);
    if (hasSaving) return kViewSkip;
    return kViewInteractive;
}

std::mutex g_drawnMu;

DrawnEntry NoteDrawn(void* view)
{
    std::lock_guard<std::mutex> dlk(g_drawnMu);
    DWORD now = GetTickCount();
    if (g_gfxLastOrderSeq != g_gfxFrameSeq) {
        g_gfxLastOrderSeq = g_gfxFrameSeq;
        g_gfxDrawOrder = 0;
    }
    uint32_t order = ++g_gfxDrawOrder;
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < 16; i++) {
        if (g_drawn[i].view == view) { slot = i; break; }
        if (now - g_drawn[i].at > now - g_drawn[oldest].at) oldest = i;
    }
    if (slot < 0) {
        slot = oldest;
        g_drawn[slot].view = view;
        g_drawn[slot].kind = ClassifyDrawnView(view, &g_drawn[slot].menuTag);
        g_drawn[slot].classifiedAt = now;
    } else {
        const bool gapRestart = (now - g_drawn[slot].at > 200u);
        const DWORD recheckInt = (g_drawn[slot].menuTag == 0) ? (CameraIsL01ControlConfirmContext() ? 100u : 120u) : 250u;
        const bool recheckInteractive = (g_drawn[slot].kind == kViewInteractive && now - g_drawn[slot].classifiedAt > recheckInt);
        if (gapRestart || recheckInteractive) {
            g_drawn[slot].kind = ClassifyDrawnView(view, &g_drawn[slot].menuTag);
            g_drawn[slot].classifiedAt = now;
        } else if (g_drawn[slot].kind == kViewInteractive && view == ViewOf(HudPlayer())) {
            g_drawn[slot].kind = kViewHud;
        }
    }
    if (g_drawn[slot].menuTag == 3) g_modalDrawnSeq.store(g_gfxFrameSeq, std::memory_order_relaxed);
    if (g_drawn[slot].menuTag == 1) {
        g_customCharDrawnSeq.store(g_gfxFrameSeq, std::memory_order_relaxed);
        g_customCharView.store(view, std::memory_order_release);
    }
    g_drawn[slot].at = now;
    g_drawn[slot].frameSeq = g_gfxFrameSeq;
    g_drawn[slot].drawOrder = order;
    return g_drawn[slot];
}

bool IsViewRecentlyDrawn(void* view, DWORD maxAgeMs)
{
    if (!view) return false;
    std::lock_guard<std::mutex> dlk(g_drawnMu);
    DWORD now = GetTickCount();
    for (const auto& d : g_drawn)
        if (d.view == view && now - d.at <= maxAgeMs) return true;
    return false;
}

void* FindDrawnStoreView()
{
    std::lock_guard<std::mutex> dlk(g_drawnMu);
    DWORD now = GetTickCount();
    for (auto& d : g_drawn) {
        if (!d.view || d.kind != kViewInteractive || now - d.at > 500) continue;
        GFxValue f = {};
        bool has = CallGet(d.view, "_global.buttonCloseStore", &f) && (f.type & 0xF) >= 6;
        Release(f);
        if (has) return d.view;
    }
    return nullptr;
}

static bool IsPauseMenuOpenFast()
{
    static int oInfo = -2, oOpen = -1;
    if (oInfo == -2) {
        oInfo = PropOffset("GFxUI.GFxMoviePlayer.MovieInfo");
        oOpen = PropOffset("GFxUI.GFxMoviePlayer.bMovieIsOpen");
    }
    if (oInfo <= 0 || oOpen <= 0) return false;
    for (uintptr_t m : UIMoviePlayers()) {
        if (!m || !IsLiveObject(m)) continue;
        if ((ReadU32(m + oOpen) & 1u) == 0) continue;
        uintptr_t info = ReadU32(m + oInfo);
        if (!info || !IsLiveObject(info)) continue;
        char n[96] = "";
        if (ObjName(info, n, sizeof n) && strstr(n, "PauseMenu")) return true;
    }
    return false;
}

void __fastcall HookDisplay(void* view, void* edx)
{
    if (VRPanoCapHideOverlay()) return;
    DrawnEntry entry = NoteDrawn(view);
    CustomCharInspectFlash(view);
    if (CustomCharSuppressMovie(view)) return;
    if (g_cfg.vrEnabled && VRIsRunning() && entry.menuTag == 3 && CameraIsL01ControlConfirmContext() && !IsPauseMenuOpenFast()) {
        static DWORD s_supLogAt = 0;
        DWORD nowS = GetTickCount();
        if (nowS - s_supLogAt > 1500) {
            s_supLogAt = nowS;
            Log("gfx: suppressing & auto-confirming L01 control prompt (%p)", view);
        }
        return;
    }
    if (entry.kind == kViewCursor && (g_menuPtrActive.load() || ServerBrowserIsOpen() || VRFlatSettingsOpen() || VrKeyboardIsOpen()) && !g_dbgShowCursor.load()) {
        if (!g_loggedCursorHide) { g_loggedCursorHide = true; Log("gfx: hiding native flash mouse cursor while VR laser or overlay is active"); }
        return;
    }
    HoldHudPostProcessOff();
    if (g_rtTrace > 0)
        Log("gfx: display %p (the HUD's %p, kind %u, order %u) eye %d, split %d",
            view, ViewOf(HudPlayer()), (unsigned)entry.kind, entry.drawOrder, VRDrawEye(), (int)HudSplitActive());
    if (!HudSplitActive()) {
        if (g_cfg.hitHaptics && CameraInGameplay()) {
            void* hud = ViewOf(HudPlayer());
            if (view == hud && FindClips(view)) ScanCrosshairHitMarks(view);
        }
        g_origDisplay(view, edx);
        return;
    }
    void* hud = ViewOf(HudPlayer());
    if (view != hud || !FindClips(view)) {
        HudSetLayer(kHudPanel);
        g_origDisplay(view, edx);
        return;
    }
    const bool skipPanelOnEye0 = (g_cfg.stereoPerFrame != 0 && VRDrawEye() == 0);
    bool orig[kClips] = {}, cur[kClips] = {};
    static uint32_t s_cachedVisSeq = 0;
    static void* s_cachedVisView = nullptr;
    static bool s_cachedOrig[kClips] = {};
    DWORD now = GetTickCount();
    bool retryOptional = now - g_optionalRetryAt >= 500;
    if (retryOptional) g_optionalRetryAt = now;
    if (s_cachedVisSeq == g_gfxFrameSeq && s_cachedVisView == view) {
        memcpy(orig, s_cachedOrig, sizeof orig);
        memcpy(cur, s_cachedOrig, sizeof cur);
    } else {
        for (int i = 0; i < kClips; i++) {
            GFxValue v = {};
            auto getVisible = [&] {
                return !g_visPath[i].empty() && CallGet(view, g_visPath[i].c_str(), &v) && (v.type & 0xF) == 2;
            };
            bool found = getVisible();
            if (!found && retryOptional && !RequiredClip(i) && !kClipDef[i].name) {
                Release(v);
                auto path = ClipAtDepth(view, g_clipPath[kClipDef[i].parent], kClipDef[i].depth - 16384);
                g_clipPath[i] = path;
                g_visPath[i] = path.empty() ? "" : path + "._visible";
                found = getVisible();
            }
            if (!found) {
                Release(v);
                if (!RequiredClip(i)) {
                    orig[i] = cur[i] = false;
                    continue;
                }
                g_clipsView = nullptr;
                g_hitView = nullptr;
                g_seenHitClips.clear();
                HudSetLayer(kHudPanel);
                g_origDisplay(view, edx);
                return;
            }
            orig[i] = cur[i] = v.b;
        }
        s_cachedVisSeq = g_gfxFrameSeq;
        s_cachedVisView = view;
        memcpy(s_cachedOrig, orig, sizeof orig);
    }
    if (!g_cfg.stereoPerFrame || VRDrawEye() == 0) ScanCrosshairHitMarks(view);
    auto setVisible = [&](int i, bool on) {
        if (cur[i] == on) return;
        GFxValue v = {};
        v.type = 2;
        v.b = on;
        CallSet(view, g_visPath[i].c_str(), &v);
        cur[i] = on;
    };
    static_assert(kClips <= 32, "kClips must fit in uint32_t bitmask");
    auto bit = [](int c) -> uint32_t { return 1u << c; };
    // draws the movie into a layer with these parts hidden (the others as the game has them)
    auto pass = [&](int layer, uint32_t hideMask) {
        for (int i = 0; i < kClips; i++) setVisible(i, orig[i] && !(hideMask & bit(i)));
        HudSetLayer(layer);
        g_origDisplay(view, edx);
    };
    bool player = CameraInGameplay() && !CameraInCutscene();
    bool minimal = g_cfg.hudMinimal && player;
    bool hasMarkers = !g_visPath[cMarkers].empty() && orig[cMarkers];
    bool hasCross = !g_visPath[cCross].empty() && orig[cCross];
    bool eyes = g_cfg.hudMarkersInEyes && player && hasMarkers;
    if (player && (!hasMarkers || !hasCross)) {
        static DWORD s_missLogAt = 0;
        if (now - s_missLogAt > 5000u) {
            s_missLogAt = now;
            Log("gfx: split partial in gameplay (markers=%d cross=%d midCenter=%d crossGroup=%d)",
                hasMarkers ? 1 : 0, hasCross ? 1 : 0, orig[cMidCenter] ? 1 : 0, orig[cCrossGroup] ? 1 : 0);
        }
    }
    if (eyes) {
        static uint32_t s_markerCacheSeq = 0;
        static void* s_markerCacheView = nullptr;
        static std::vector<std::string> s_markerPaths;
        if (s_markerCacheSeq != g_gfxFrameSeq || s_markerCacheView != view) {
            s_markerPaths.clear();
            const auto& root = g_clipPath[cMarkers];
            int next = std::min(NextHighestDepth(view, root), 128);
            for (int depth = 0; depth < next; depth++) {
                auto marker = ClipAtDepth(view, root, depth);
                if (!marker.empty()) s_markerPaths.push_back(std::move(marker));
            }
            s_markerCacheSeq = g_gfxFrameSeq;
            s_markerCacheView = view;
        }
        const float rollDeg = CameraDrawRollDegrees();
        const bool needRoll = fabsf(rollDeg) >= 0.05f;
        struct SavedTransform { std::string path; GFxValue value; };
        std::vector<SavedTransform> saved;
        saved.reserve(s_markerPaths.size() * (needRoll ? 3 : 2));
        for (const auto& marker : s_markerPaths) {
            for (int pi = 0; pi < (needRoll ? 3 : 2); ++pi) {
                static const char* const kProps[3] = { "._xscale", "._yscale", "._rotation" };
                auto path = marker + kProps[pi];
                GFxValue value = {};
                if (CallGet(view, path.c_str(), &value) && (value.type & 0xF) == 3) {
                    GFxValue adjusted = value;
                    adjusted.n = (pi == 2) ? (value.n - rollDeg) : (value.n * 0.7);
                    if (CallSet(view, path.c_str(), &adjusted)) saved.push_back({ path, value });
                }
                Release(value);
            }
        }
        pass(kHudEyes, bit(cHud));
        for (const auto& transform : saved) CallSet(view, transform.path.c_str(), &transform.value);
    }
    if (!skipPanelOnEye0) {
        // The scope needs its own weapon-aligned layer; the HUD panel is head-aligned.
        // On mounted turrets, unify the entire center reticle + power/charge/heat HUD onto kHudReticle
        // instead of splitting part of it onto the head-locked floating panel.
        const bool onTurret = player && WeaponsMountedTurret(CameraFirstPersonPawn());
        static const uint32_t kTurretReticleClips =
            bit(cMidCenter) | bit(cDamageDir) | bit(cHint1) | bit(cHint2) |
            bit(cRightBelow) | bit(cLeftAbove) | bit(cRightAbove) |
            bit(cMidLeft) | bit(cMidRight) | bit(cHudFirst) | bit(cHudLast);
        static bool s_loggedTurretClips = false;
        if (onTurret && !s_loggedTurretClips) {
            s_loggedTurretClips = true;
            char list[512] = "";
            size_t len = 0;
            for (int ci = 0; ci < kClips; ci++) {
                if (!orig[ci]) continue;
                int w = _snprintf_s(list + len, sizeof(list) - len, _TRUNCATE, "%s%d(%s)",
                                    len ? "," : "", ci, kClipDef[ci].name ? kClipDef[ci].name : "?");
                if (w > 0) len += (size_t)w;
            }
            Log("gfx: turret visible HUD clips: %s", list);
        } else if (!onTurret) {
            s_loggedTurretClips = false;
        }
        uint32_t panelHide = bit(cCentre1) | bit(cCentre2) | bit(cCross) | bit(cReloading) | bit(cScope);
        if (onTurret) panelHide |= kTurretReticleClips;
        if (eyes || minimal) panelHide |= bit(cMarkers);
        if (minimal) panelHide |= bit(cDamageDir) | bit(cRightBelow) | bit(cLeftAbove) | bit(cRightAbove);
        if (minimal && !g_cfg.hudPrompts) panelHide |= bit(cHint1) | bit(cHint2);
        const bool leverHideHints = player && (LeverInteractionActive() || LeverPromptHideActive());
        if (leverHideHints) panelHide |= bit(cHint1) | bit(cHint2) | bit(cBottomCenter);
        if (g_meleePromptAt.load(std::memory_order_relaxed) != 0) {
            if (!player) {
                g_meleePromptAt.store(0, std::memory_order_relaxed);
            } else if (orig[cHint1] || orig[cHint2] || orig[cBottomCenter]) {
                g_meleePromptVisAt.store(now ? now : 1, std::memory_order_relaxed);
            } else if ((now - g_meleePromptVisAt.load(std::memory_order_relaxed)) > 600u &&
                       (now - g_meleePromptAt.load(std::memory_order_relaxed)) > 4500u) {
                g_meleePromptAt.store(0, std::memory_order_relaxed);
            }
        }
        pass(kHudPanel, panelHide);
        static const uint32_t kScopeHide =
            bit(cMarkers) | bit(cModal) | bit(cTopLeft) | bit(cBottomLeft) | bit(cTopRight) | bit(cBottomRight) |
            bit(cMidCenter) | bit(cHudFirst) | bit(cTopCenter) | bit(cMidLeft) | bit(cMidRight) | bit(cBottomCenter) |
            bit(cGlowRight) | bit(cGlowLeft) | bit(cHudLast);
        static const uint32_t kReticleHide =
            bit(cMarkers) | bit(cModal) | bit(cScope) | bit(cTopLeft) | bit(cBottomLeft) | bit(cTopRight) |
            bit(cBottomRight) | bit(cDamageDir) | bit(cHint1) | bit(cRightBelow) | bit(cHint2) | bit(cLeftAbove) |
            bit(cRightAbove) | bit(cHudFirst) | bit(cTopCenter) | bit(cMidLeft) | bit(cMidRight) | bit(cBottomCenter) |
            bit(cGlowRight) | bit(cGlowLeft) | bit(cHudLast);
        const uint32_t retHide = onTurret
            ? (kReticleHide & ~kTurretReticleClips)
            : kReticleHide;
        if (VRNativeScope()) pass(kHudReticle, kScopeHide);
        else if (g_cfg.reticleStyle == 1 && player && (hasCross || onTurret) && !WeaponsHoldingFuse()) pass(kHudReticle, retHide);
    }
    for (int i = 0; i < kClips; i++) setVisible(i, orig[i]);
    HudSetLayer(kHudPanel);
}

}  // namespace

void GfxBeginFrame()
{
    g_gfxFrameSeq++;
    g_gfxDrawOrder = 0;
}

bool GfxMenuPointerHover()
{
    return g_gfxMenuHover.load();
}

bool GfxIsModalPromptDrawn()
{
    uint32_t s = g_modalDrawnSeq.load(std::memory_order_relaxed);
    return s != 0 && (g_gfxFrameSeq - s) <= 2u;
}

bool GfxIsCustomCharMovieDrawn()
{
    uint32_t s = g_customCharDrawnSeq.load(std::memory_order_relaxed);
    if (s != 0 && (g_gfxFrameSeq - s) <= 4u && IsViewRecentlyDrawn(g_customCharView.load(std::memory_order_relaxed), 400))
        return true;
    return false;
}

void* GfxCustomCharView()
{
    return GfxIsCustomCharMovieDrawn() ? g_customCharView.load(std::memory_order_relaxed) : nullptr;
}

bool GfxAutoConfirmModalActive()
{
    return GfxIsModalPromptDrawn() && CameraIsL01ControlConfirmContext() && !IsPauseMenuOpenFast();
}

void GfxNoteMeleePrompt()
{
    if (!CameraInGameplay() || UIMenuCapturesInput()) return;
    DWORD now = GetTickCount();
    g_meleePromptAt.store(now ? now : 1, std::memory_order_relaxed);
    g_meleePromptVisAt.store(now ? now : 1, std::memory_order_relaxed);
}

bool GfxMeleePromptActive()
{
    if (!CameraInGameplay() || UIMenuCapturesInput()) return false;
    DWORD at = g_meleePromptAt.load(std::memory_order_relaxed);
    if (!at) return false;
    DWORD now = GetTickCount();
    if ((now - at) >= 25000u) return false;
    DWORD vis = g_meleePromptVisAt.load(std::memory_order_relaxed);
    return (now - at) < 4500u || (vis != 0 && (now - vis) < 600u);
}

void* GfxMovieView(uintptr_t player)
{
    return ViewOf(player);
}

bool GfxMovieNumber(void* view, const char* path, double& outVal)
{
    if (!view || !path || !path[0]) return false;
    GFxValue v = {};
    bool ok = CallGet(view, path, &v) && (v.type & 0xF) == 3;
    if (ok) outVal = v.n;
    Release(v);
    return ok;
}

bool GfxMovieBool(void* view, const char* path, bool& outVal)
{
    if (!view || !path || !path[0]) return false;
    GFxValue v = {};
    if (!CallGet(view, path, &v)) {
        Release(v);
        return false;
    }
    const unsigned t = v.type & 0xFu;
    bool ok = false;
    if (t == 2) {
        outVal = (v.b != 0);
        ok = true;
    } else if (t == 3) {
        outVal = (v.n != 0.0);
        ok = true;
    }
    Release(v);
    return ok;
}

bool GfxMovieText(void* view, const char* path, char* outBuf, int maxLen)
{
    if (!view || !path || !path[0] || !outBuf || maxLen <= 1) return false;
    GFxValue v = {};
    bool ok = false;
    if (CallGet(view, path, &v)) {
        const unsigned t = (v.type & 0xF);
        if (t == 4) {
            const char* s = Str(v);
            if (s && s[0]) { snprintf(outBuf, maxLen, "%s", s); ok = true; }
        } else if (t == 5) {
            const wchar_t* ws = WStr(v);
            if (ws && ws[0]) {
                WideCharToMultiByte(CP_UTF8, 0, ws, -1, outBuf, maxLen, nullptr, nullptr);
                outBuf[maxLen - 1] = '\0';
                ok = outBuf[0] != '\0';
            }
        }
    }
    Release(v);
    return ok;
}

bool GfxMovieInvoke(void* view, const char* method)
{
    if (!view || !method || !method[0]) return false;
    GFxValue r = {};
    bool ok = CallInvoke(view, method, &r, nullptr, 0);
    Release(r);
    return ok;
}

bool GfxMovieSetBool(void* view, const char* path, bool val)
{
    if (!view || !path || !path[0]) return false;
    GFxValue v = {};
    v.type = 2; // VT_Boolean
    v.b = val ? 1 : 0;
    return CallSet(view, path, &v);
}

void InstallValue2ASValueHook();
void InstallGFxTranslateHook();

void GfxInstall()
{
    static bool done;
    if (done) return;
    done = true;
    InstallValue2ASValueHook();
    InstallGFxTranslateHook();
    // push ebp; mov ebp, esp; sub esp, 0x1A8
    static const uint8_t sig[] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xA8, 0x01, 0x00, 0x00 };
    uint8_t* fn = (uint8_t*)GetModuleHandleW(nullptr) + kRvaDisplay;
    bool ok = !memcmp(fn, sig, sizeof sig) && MH_CreateHook(fn, (void*)HookDisplay, (void**)&g_origDisplay) == MH_OK &&
              MH_EnableHook(fn) == MH_OK;
    Log("gfx: HUD movie layers %s", ok ? "installed" : "NOT FOUND - the whole HUD on the panel");
}

// The store's Close (its PC hint button, a mouse click otherwise): _global.buttonCloseStore in the Store_GFX movie,
// found among the views drawn lately (its player is not among ui.cpp's). Game thread (the pad poll).
bool GfxStoreCall(const char* fn)
{
    if (void* view = FindDrawnStoreView()) {
        GFxValue r = {};
        bool ok = CallInvoke(view, fn, &r, nullptr, 0);
        Release(r);
        Log("gfx: store %s in view %p: %s", fn, view, ok ? "called" : "FAILED");
        return ok;
    }
    Log("gfx: store: no drawn movie for %s", fn);
    return false;
}

bool GfxCloseStore() { return GfxStoreCall("_global.buttonCloseStore"); }

// The store's two views (the movie's storeContainer_mc.ViewMode): "shell" (the item list) and "upgrade" (X: a weapon's
// upgrade nodes, the first one focused, the stick moves the focus; the movie's own buttons there are A = buy the node,
// Back = back to the list)
namespace { const char kStoreBox[] = "_root.shellAnchor_mc.shell_mc.storeContainer_mc"; }
bool GfxStoreUpgradeView()
{
    void* view = FindDrawnStoreView();
    if (!view) return false;
    GFxValue v = {};
    bool up = CallGet(view, (std::string(kStoreBox) + ".ViewMode").c_str(), &v) && Str(v) && !strcmp(Str(v), "upgrade");
    Release(v);
    return up;
}
// A in the upgrade view: the selected node bought (the movie's buttonUpgradeSelectedNode) only while it can be - its
// upgradeStatus 0 (1 bought already, 2 locked behind the node before it): the movie's buy looks only at the money (too
// little: it flashes the credits) and would buy a locked node or the same one again
bool GfxStoreBuyNode()
{
    void* view = FindDrawnStoreView();
    if (!view) { Log("gfx: store: no drawn movie for the node buy"); return false; }
    const std::string node = std::string(kStoreBox) + ".SelectedUpgradeNode";
    GFxValue s = {}, id = {}, price = {};
    CallGet(view, (node + ".upgradeStatus").c_str(), &s);
    CallGet(view, (node + ".upgradeId").c_str(), &id);
    CallGet(view, (node + ".upgradePurchasePrice").c_str(), &price);
    int status = (s.type & 0xF) == 3 ? (int)s.n : -1;
    char what[96];
    _snprintf_s(what, _TRUNCATE, "%s (%g credits)", Str(id) ? Str(id) : "?", (price.type & 0xF) == 3 ? price.n : -1.0);
    Release(s); Release(id); Release(price);
    if (status == 0) {
        Log("gfx: store: buying the node %s", what);
        return GfxStoreCall("_global.buttonUpgradeSelectedNode");
    }
    Log("gfx: store: the node %s is %s", what, status == 1 ? "bought already" : status == 2 ? "locked" : "not selected");
    return false;
}

namespace {
struct MenuPointerSample {
    float u, v;
    bool pressed;
    float wheel;
    bool active;
    DWORD at;
};
std::vector<MenuPointerSample> g_menuPointer;
constexpr size_t kHandleEvent = 0xB4 / sizeof(void*);
constexpr size_t kNotifyMouseState = 0xBC / sizeof(void*);
constexpr size_t kHitTest = 0xC0 / sizeof(void*);
constexpr size_t kSetMouseCursorCount = 0xE0 / sizeof(void*);
constexpr size_t kGetMouseCursorCount = 0xE4 / sizeof(void*);
constexpr uintptr_t kRvaHandleEvent = 0xC45A80;
constexpr uintptr_t kRvaNotifyMouseState = 0xC45EF0;
constexpr uintptr_t kRvaHitTest = 0xC46070;

struct GFxMouseEvent {
    uint32_t Type;
    float x;
    float y;
    float ScrollDelta;
    uint32_t Button;
    uint32_t MouseIndex;
};
using HandleEventFn = bool(__thiscall*)(void*, const GFxMouseEvent*);
using NotifyMouseStateFn = void(__thiscall*)(void*, float, float, unsigned, unsigned);
using HitTestFn = bool(__thiscall*)(void*, float, float, int, unsigned);
using SetMouseCursorCountFn = void(__thiscall*)(void*, unsigned);
using GetMouseCursorCountFn = unsigned(__thiscall*)(void*);

struct MenuMouseState {
    void* view;
    bool cursorEnabledHere;
    bool pressed;
    bool loggedVp;
    bool hasOpenUv;
    bool movedSinceOpen;
    float openU, openV;
    float pressU, pressV;
    DWORD pressAt;
    float lastU, lastV;
    float lastVpX, lastVpY;
    float lastStageX, lastStageY;
    bool lastHover;
};
MenuMouseState g_menuMouse;

bool IsReadablePtr(const void* p, size_t sz)
{
    if (!p || (uintptr_t)p < 0x10000u) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(p, &mbi, sizeof mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xFF;
    if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD)) return false;
    const uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    return (uintptr_t)p + sz <= end;
}

bool IsValidMenuMovie(void* view)
{
    if (!view || view == ViewOf(HudPlayer()) || !IsReadablePtr(view, 0x100)) return false;
    __try {
        void** vtable = *reinterpret_cast<void***>(view);
        if (!IsReadablePtr(vtable, (kGetMouseCursorCount + 1) * sizeof(void*))) return false;
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        if (reinterpret_cast<uintptr_t>(vtable[kNotifyMouseState]) != base + kRvaNotifyMouseState)
            return false;
        const float* viewport = reinterpret_cast<const float*>(static_cast<const char*>(view) + 0x78);
        return viewport[0] > 0.0f && viewport[1] > 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* FindTargetMenuView(bool storeActive)
{
    const DWORD now = GetTickCount();
    static int oFlags = -2;
    if (oFlags == -2) oFlags = PropOffset("GFxUI.GFxMoviePlayer.bMovieIsOpen");
    const std::vector<uintptr_t> players = UIMoviePlayers();
    auto viewCapturesInput = [&](void* view) -> bool {
        if (!view || oFlags < 0) return false;
        for (uintptr_t m : players) {
            if (!m || !IsLiveObject(m) || ViewOf(m) != view) continue;
            uint32_t fl = ReadU32(m + oFlags);
            if ((fl & 0x401u) == 0x401u) return true; // bMovieIsOpen | bCaptureInput
        }
        return false;
    };
    void* bestCap = nullptr;
    uint32_t bestCapFrame = 0, bestCapOrder = 0;
    void* best = nullptr;
    uint32_t bestFrame = 0, bestOrder = 0;
    DrawnEntry drawnSnap[16];
    {
        std::lock_guard<std::mutex> dlk(g_drawnMu);
        memcpy(drawnSnap, g_drawn, sizeof drawnSnap);
    }
    for (const auto& d : drawnSnap) {
        if (!d.view || d.kind != kViewInteractive || now - d.at > 300) continue;
        if (!IsValidMenuMovie(d.view)) continue;
        if (viewCapturesInput(d.view)) {
            if (!bestCap || d.frameSeq > bestCapFrame || (d.frameSeq == bestCapFrame && d.drawOrder > bestCapOrder)) {
                bestCap = d.view;
                bestCapFrame = d.frameSeq;
                bestCapOrder = d.drawOrder;
            }
        }
        if (!best || d.frameSeq > bestFrame || (d.frameSeq == bestFrame && d.drawOrder > bestOrder)) {
            best = d.view;
            bestFrame = d.frameSeq;
            bestOrder = d.drawOrder;
        }
    }
    if (bestCap) return bestCap;
    if (best) return best;
    return storeActive ? FindDrawnStoreView() : nullptr;
}

double MovieNumber(void* view, const char* path)
{
    GFxValue value = {};
    const bool ok = CallGet(view, path, &value) && (value.type & 0xF) == 3;
    const double number = ok ? value.n : 0;
    Release(value);
    return number;
}

bool NotifyMenuMouse(void* view, float u, float v, bool pressed, float wheelDelta, bool resetCursor,
                     float* outStageX = nullptr, float* outStageY = nullptr, bool* outHover = nullptr)
{
    if (outHover) *outHover = false;
    __try {
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        void** vtable = *reinterpret_cast<void***>(view);
        auto notify = reinterpret_cast<NotifyMouseStateFn>(vtable[kNotifyMouseState]);
        if (reinterpret_cast<uintptr_t>(notify) != base + kRvaNotifyMouseState)
            return false;
        auto setCount = reinterpret_cast<SetMouseCursorCountFn>(vtable[kSetMouseCursorCount]);
        auto getCount = reinterpret_cast<GetMouseCursorCountFn>(vtable[kGetMouseCursorCount]);
        if (!InExe(reinterpret_cast<uintptr_t>(setCount)) || !InExe(reinterpret_cast<uintptr_t>(getCount)))
            return false;
        const int* vp = reinterpret_cast<const int*>(static_cast<const char*>(view) + 0x40);
        const float* viewport = reinterpret_cast<const float*>(static_cast<const char*>(view) + 0x78);
        if (!(viewport[0] > 0.0f && viewport[1] > 0.0f)) return false;
        if (!g_menuMouse.loggedVp) {
            g_menuMouse.loggedVp = true;
            Log("gfx: menu view %p GViewport buf=%dx%d rect=(%d,%d %dx%d) stageXform=(%.3f,%.3f %.1f,%.1f)",
                view, vp[0], vp[1], vp[2], vp[3], vp[4], vp[5], viewport[0], viewport[1], viewport[2], viewport[3]);
        }
        if (!getCount(view) && !resetCursor) {
            setCount(view, 1);
            g_menuMouse.cursorEnabledHere = true;
        }
        float x = -1.0f, y = -1.0f;
        if (u >= 0.0f && v >= 0.0f) {
            if (vp[0] > 0 && vp[0] <= 16384 && vp[1] > 0 && vp[1] <= 16384) {
                x = u * (float)vp[0] - (float)vp[2];
                y = v * (float)vp[1] - (float)vp[3];
            } else {
                const float width = (float)MovieNumber(view, "Stage.width");
                const float height = (float)MovieNumber(view, "Stage.height");
                if (width <= 0.0f || height <= 0.0f) return false;
                x = (u * width - viewport[2]) / viewport[0];
                y = (v * height - viewport[3]) / viewport[1];
            }
        }
        g_menuMouse.lastU = u;
        g_menuMouse.lastV = v;
        g_menuMouse.lastVpX = x;
        g_menuMouse.lastVpY = y;
        g_menuMouse.lastStageX = x >= 0.0f ? (x * viewport[0] + viewport[2]) : -1.0f;
        g_menuMouse.lastStageY = y >= 0.0f ? (y * viewport[1] + viewport[3]) : -1.0f;
        if (outStageX) *outStageX = g_menuMouse.lastStageX;
        if (outStageY) *outStageY = g_menuMouse.lastStageY;
        if (getCount(view)) {
            notify(view, x, y, pressed ? 1u : 0u, 0);
            if (x >= 0.0f && y >= 0.0f) {
                if (fabsf(wheelDelta) > 0.01f && reinterpret_cast<uintptr_t>(vtable[kHandleEvent]) == base + kRvaHandleEvent) {
                    auto handleEvent = reinterpret_cast<HandleEventFn>(vtable[kHandleEvent]);
                    GFxMouseEvent ev = { 4u, x, y, wheelDelta, 0u, 0u };
                    handleEvent(view, &ev);
                }
                if (outHover && reinterpret_cast<uintptr_t>(vtable[kHitTest]) == base + kRvaHitTest) {
                    auto hitTest = reinterpret_cast<HitTestFn>(vtable[kHitTest]);
                    *outHover = hitTest(view, x, y, 3, 0);
                    g_menuMouse.lastHover = *outHover;
                }
            }
        }
        if (resetCursor && g_menuMouse.cursorEnabledHere) setCount(view, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void MenuMouseTick(const std::vector<MenuPointerSample>& samples)
{
    if (samples.empty() && !g_menuMouse.view) return;
    bool anyActive = false;
    for (const auto& s : samples) if (s.active) { anyActive = true; break; }
    const bool storeActive = StoreInUse() && CameraHeldPair();
    const bool menuActive = storeActive || CameraHeldPair() || !CameraInGameplay() || anyActive;
    void* view = menuActive ? FindTargetMenuView(storeActive) : nullptr;
    if (!menuActive || !view || view != g_menuMouse.view) {
        // Only reset a view that is still alive and drew within the last 120 ms (avoids UAF on freed movies!)
        if (g_menuMouse.view && IsViewRecentlyDrawn(g_menuMouse.view, 120) && IsValidMenuMovie(g_menuMouse.view)) {
            if (g_menuMouse.pressed) NotifyMenuMouse(g_menuMouse.view, -1.0f, -1.0f, true, 0.0f, false);
            NotifyMenuMouse(g_menuMouse.view, -1.0f, -1.0f, false, 0.0f, true);
        }
        g_menuMouse = {};
        g_gfxMenuHover = false;
        if (!menuActive || !view) return;
        g_menuMouse.view = view;
    }
    if (!view || samples.empty()) return;

    const DWORD now = GetTickCount();
    for (const auto& sample : samples) {
        if (now - sample.at > 500) continue;
        if (!sample.active) {
            if (g_menuMouse.pressed) NotifyMenuMouse(view, -1.0f, -1.0f, true, 0.0f, false);
            NotifyMenuMouse(view, -1.0f, -1.0f, false, 0.0f, true);
            g_menuMouse.pressed = false;
            g_menuMouse.hasOpenUv = false;
            g_menuMouse.movedSinceOpen = false;
            g_gfxMenuHover = false;
            continue;
        }
        const bool inside = sample.u >= 0.0f && sample.v >= 0.0f;
        float u = inside ? sample.u : -1.0f;
        float v = inside ? sample.v : -1.0f;
        if (!g_menuMouse.hasOpenUv) {
            g_menuMouse.hasOpenUv = true;
            if (!inside) {
                g_menuMouse.movedSinceOpen = true;
            } else {
                g_menuMouse.openU = u;
                g_menuMouse.openV = v;
            }
        }
        if (!g_menuMouse.movedSinceOpen && inside) {
            const float du = u - g_menuMouse.openU;
            const float dv = v - g_menuMouse.openV;
            if (du * du + dv * dv > 0.008f * 0.008f || sample.pressed || fabsf(sample.wheel) > 0.01f)
                g_menuMouse.movedSinceOpen = true;
            else
                continue;
        }
        if (!inside && g_menuMouse.pressed) NotifyMenuMouse(view, u, v, true, 0.0f, false);
        const bool pressed = inside && sample.pressed;
        if (pressed && !g_menuMouse.pressed) {
            g_menuMouse.pressU = u;
            g_menuMouse.pressV = v;
            g_menuMouse.pressAt = now;
        } else if (pressed && g_menuMouse.pressed && (now - g_menuMouse.pressAt < 90)) {
            float du = u - g_menuMouse.pressU, dv = v - g_menuMouse.pressV;
            if (du * du + dv * dv < 0.018f * 0.018f) {
                u = g_menuMouse.pressU;
                v = g_menuMouse.pressV;
            }
        }
        float stageX = -1.0f, stageY = -1.0f;
        bool hover = false;
        if (NotifyMenuMouse(view, u, v, pressed, sample.wheel, false, &stageX, &stageY, &hover)) {
            g_gfxMenuHover = hover;
            if (g_menuMouse.pressed != pressed)
                Log("gfx: menu ray %s at stage %.1f %.1f (uv %.3f %.3f hover=%d)",
                    pressed ? "press" : "release", stageX, stageY, u, v, hover ? 1 : 0);
            g_menuMouse.pressed = pressed;
        }
    }
}
}

void LogCursorCheck()
{
    void* view = g_menuMouse.view ? g_menuMouse.view : FindTargetMenuView(StoreInUse());
    if (!view || !IsValidMenuMovie(view)) {
        Log("gfx: cursorcheck no active menu view");
        return;
    }
    const double xm = MovieNumber(view, "_root._xmouse");
    const double ym = MovieNumber(view, "_root._ymouse");
    const float* xf = reinterpret_cast<const float*>(static_cast<const char*>(view) + 0x78);
    // In Stage coordinates, _root._xmouse aligns with vpX * xf[0] + xf[2] (or root local)
    double injX = g_menuMouse.lastStageX;
    double injY = g_menuMouse.lastStageY;
    Log("gfx: cursorcheck uv=(%.4f,%.4f) vp=(%.1f,%.1f) xform=(%.3f,%.3f,%.1f,%.1f) injectedStage=(%.1f,%.1f) actualMouse=(%.1f,%.1f) delta=(%.2f,%.2f) hover=%d",
        g_menuMouse.lastU, g_menuMouse.lastV, g_menuMouse.lastVpX, g_menuMouse.lastVpY,
        xf[0], xf[1], xf[2], xf[3],
        injX, injY, xm, ym, xm - injX, ym - injY, g_menuMouse.lastHover ? 1 : 0);
}

void MenuPointer(float uFull, float vFull, bool pressed, float wheelDelta, bool active)
{
    g_menuPtrActive = active;
    static float lastU = -1.0f, lastV = -1.0f;
    static bool wasPressed = false, wasActive = false;
    bool wheelNow = fabsf(wheelDelta) > 0.01f;
    if (active == wasActive && pressed == wasPressed && !wheelNow &&
        fabsf(uFull - lastU) <= 0.0003f && fabsf(vFull - lastV) <= 0.0003f)
        return;
    std::lock_guard<std::mutex> lock(g_lock);
    const MenuPointerSample sample = { uFull, vFull, pressed, wheelDelta, active, GetTickCount() };
    if (pressed == wasPressed && active == wasActive && !wheelNow &&
        !g_menuPointer.empty() && g_menuPointer.back().pressed == pressed &&
        g_menuPointer.back().active == active && fabsf(g_menuPointer.back().wheel) <= 0.01f)
        g_menuPointer.back() = sample;
    else
        g_menuPointer.push_back(sample);
    lastU = uFull;
    lastV = vFull;
    wasPressed = pressed;
    wasActive = active;
}

void GfxQueue(const char* line)
{
    std::lock_guard<std::mutex> g(g_lock);
    g_queue.push_back(line);
}

// ---- VR adaptation of ALL in-game HUD prompts, tutorials, store & button icons ----
// Universal Scaleform GFx 3.3 choke-point: GFxMovieRoot::GFxValue2ASValue (RVA 0xBD8E20) is called by
// SetVariable, SetVariableArray, Invoke, ObjectInterface::SetMember, SetElement, PushBack, Invoke —
// catching 100% of strings pushed from Unreal Engine 3 (ContextualCommands, Tutorials, Store, Pause, Minigames).
static const uintptr_t kRvaValue2ASValue = 0xBD8E20;
typedef void(__fastcall* Value2ASValueFn)(void* movieRoot, void* edx, const GFxValue* src, void* dst);
Value2ASValueFn g_origValue2ASValue = nullptr;
bool g_value2ASInstalled = false;
SetVariableFn g_origSetVar = nullptr;
InvokeFn g_origInvoke = nullptr;
bool g_promptHooksInstalled = false;
thread_local bool g_inPromptHook = false;
static volatile long g_promptTrace = 0;

static bool ContainsCstrCI(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    const size_t nl = strlen(needle);
    for (const char* p = hay; *p; p++) {
        size_t j = 0;
        while (j < nl && p[j] && tolower((unsigned char)p[j]) == tolower((unsigned char)needle[j])) j++;
        if (j == nl) return true;
    }
    return false;
}

static void LogAdaptedPrompt(const char* srcKind, const std::string& before, const std::string& after)
{
    static int logged = 0;
    if (logged < 60 || g_promptTrace > 0) {
        logged++;
        Log("gfx: VR prompt [%s]: %.120s -> %.160s", srcKind, before.c_str(), after.c_str());
    }
}

void __fastcall HookValue2ASValue(void* movieRoot, void* edx, const GFxValue* src, void* dst)
{
    if (!g_inPromptHook && g_cfg.vrPrompts && src) {
        const unsigned t = src->type & 0x8F;
        if (t == 4) {
            const char* s = Str(*src);
            if (s && *s) {
                if (g_promptTrace > 0 && (strchr(s, '{') || strstr(s, "<img") || vrprompt::NeedsCheckA(s))) {
                    InterlockedDecrement(&g_promptTrace);
                    Log("gfx: trace A (t=%X): %.160s", src->type, s);
                }
                if (vrprompt::NeedsCheckA(s)) {
                    std::string adapted;
                    if (vrprompt::RewritePromptUtf8(s, adapted)) {
                        LogAdaptedPrompt("A", s, adapted);
                        GFxValue nv = {};
                        nv.type = 4;
                        nv.s = adapted.c_str();
                        g_inPromptHook = true;
                        g_origValue2ASValue(movieRoot, edx, &nv, dst);
                        g_inPromptHook = false;
                        return;
                    }
                }
            }
        } else if (t == 5) {
            const wchar_t* ws = WStr(*src);
            if (ws && *ws) {
                if (g_promptTrace > 0 && (wcschr(ws, L'{') || wcsstr(ws, L"<img") || vrprompt::NeedsCheckW(ws))) {
                    char brief[180] = {};
                    WideCharToMultiByte(CP_UTF8, 0, ws, -1, brief, sizeof brief, nullptr, nullptr);
                    InterlockedDecrement(&g_promptTrace);
                    Log("gfx: trace W (t=%X): %.160s", src->type, brief);
                }
                if (vrprompt::NeedsCheckW(ws)) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
                    if (n > 1) {
                        std::string u8((size_t)(n - 1), 0);
                        WideCharToMultiByte(CP_UTF8, 0, ws, -1, &u8[0], n, nullptr, nullptr);
                        std::string adapted;
                        if (vrprompt::RewritePromptUtf8(u8, adapted)) {
                            if (adapted.empty()) {
                                LogAdaptedPrompt("W", u8, "<hidden>");
                                GFxValue nv = {};
                                nv.type = 5;
                                nv.w = L"";
                                g_inPromptHook = true;
                                g_origValue2ASValue(movieRoot, edx, &nv, dst);
                                g_inPromptHook = false;
                                return;
                            }
                            int wn = MultiByteToWideChar(CP_UTF8, 0, adapted.c_str(), -1, nullptr, 0);
                            if (wn > 1) {
                                std::wstring wa((size_t)(wn - 1), 0);
                                MultiByteToWideChar(CP_UTF8, 0, adapted.c_str(), -1, &wa[0], wn);
                                LogAdaptedPrompt("W", u8, adapted);
                                GFxValue nv = {};
                                nv.type = 5;
                                nv.w = wa.c_str();
                                g_inPromptHook = true;
                                g_origValue2ASValue(movieRoot, edx, &nv, dst);
                                g_inPromptHook = false;
                                return;
                            }
                        }
                    }
                }
            }
        }
    }
    g_origValue2ASValue(movieRoot, edx, src, dst);
}

void InstallValue2ASValueHook()
{
    if (g_value2ASInstalled) return;
    // push ebp; mov ebp, esp; mov eax, [ebp+8]; sub esp, 0x10; push esi
    static const uint8_t sig[] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x83, 0xEC, 0x10, 0x56 };
    uint8_t* fn = (uint8_t*)GetModuleHandleW(nullptr) + kRvaValue2ASValue;
    bool ok = !memcmp(fn, sig, sizeof sig) &&
              MH_CreateHook(fn, (void*)&HookValue2ASValue, (void**)&g_origValue2ASValue) == MH_OK &&
              MH_EnableHook(fn) == MH_OK;
    g_value2ASInstalled = ok;
    Log("gfx: universal GFxValue2ASValue VR prompt hook %s (RVA +0x%X)", ok ? "installed" : "SKIPPED", (unsigned)kRvaValue2ASValue);
}

static const uintptr_t kRvaGFxTranslate = 0x7F04F0u;
static const uintptr_t kRvaGFxSetResult = 0xBD2D20u;
typedef void(__fastcall* GFxTranslateFn)(void* translator, void* edx, void* pinfo);
typedef void(__fastcall* GFxSetResultFn)(void* pinfo, void* edx, const wchar_t* presult, size_t len);
static GFxTranslateFn g_origGFxTranslate = nullptr;
static GFxSetResultFn g_gfxSetResult = nullptr;
static bool g_gfxTranslateInstalled = false;

static void __fastcall HookGFxTranslate(void* translator, void* edx, void* pinfo)
{
    if (pinfo && g_gfxSetResult) {
        const wchar_t* key = *(const wchar_t* const*)pinfo;
        if (key && key[0] == L'$') {
            const wchar_t* lang = (const wchar_t*)((uintptr_t)GetModuleHandleW(nullptr) + 0x14D0650u);
            bool isRu = lang && !_wcsicmp(lang, L"RUS");
            const wchar_t* repl = nullptr;
            if (!_wcsicmp(key, L"$UIText.Lobby.HostPrivateMatch") ||
                !_wcsicmp(key, L"$UIText.Lobby.PrivateMatch") ||
                !_wcsicmp(key, L"$UIText.Lobby.HostPrivateGame")) {
                repl = isRu ? L"\x0421\x043E\x0437\x0434\x0430\x0442\x044C \x0441\x0435\x0440\x0432\x0435\x0440"
                            : L"Create Server";
            } else if (!_wcsicmp(key, L"$UIText.Lobby.PrivateDesc")) {
                repl = isRu ? L"\x0421\x043E\x0437\x0434\x0430\x0439\x0442\x0435 \x0441\x0432\x043E\x0439 \x0441\x0435\x0440\x0432\x0435\x0440 \x0441 \x0432\x044B\x0431\x043E\x0440\x043E\x043C \x0440\x0435\x0436\x0438\x043C\x0430 \x0438 \x043A\x0430\x0440\x0442\x044B."
                            : L"Create your own server with custom mode and map selection.";
            }
            if (repl) {
                g_gfxSetResult(pinfo, nullptr, repl, wcslen(repl));
                return;
            }
        }
    }
    g_origGFxTranslate(translator, edx, pinfo);
}

void InstallGFxTranslateHook()
{
    if (g_gfxTranslateInstalled) return;
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    uint8_t* fn = base + kRvaGFxTranslate;
    uint8_t* setRes = base + kRvaGFxSetResult;
    static const uint8_t setSig[] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x56, 0x8B, 0xF1 };
    bool ok = fn[0] == 0x6A && fn[1] == 0xFF && fn[2] == 0x68 &&
              !memcmp(setRes, setSig, sizeof setSig) &&
              MH_CreateHook(fn, (void*)&HookGFxTranslate, (void**)&g_origGFxTranslate) == MH_OK &&
              MH_EnableHook(fn) == MH_OK;
    if (ok) g_gfxSetResult = (GFxSetResultFn)setRes;
    g_gfxTranslateInstalled = ok;
    Log("gfx: FGFxTranslator::Translate hook %s (RVA +0x%X)", ok ? "installed" : "SKIPPED", (unsigned)kRvaGFxTranslate);
}

bool __fastcall HookSetVariable(void* view, void* edx, const char* path, const GFxValue* v, int setType)
{
    if (!g_value2ASInstalled && !g_inPromptHook && g_cfg.vrPrompts && v && path) {
        const unsigned t = v->type & 0xF;
        if (t == 4) {
            const char* s = Str(*v);
            if (s && vrprompt::NeedsCheckA(s)) {
                std::string adapted;
                if (vrprompt::RewritePromptUtf8(s, adapted)) {
                    GFxValue nv = {}; nv.type = 4; nv.s = adapted.c_str();
                    g_inPromptHook = true;
                    bool r = g_origSetVar(view, edx, path, &nv, setType);
                    g_inPromptHook = false;
                    return r;
                }
            }
        } else if (t == 5) {
            const wchar_t* ws = WStr(*v);
            if (ws && vrprompt::NeedsCheckW(ws)) {
                int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
                if (n > 1) {
                    std::string u8((size_t)(n - 1), 0);
                    WideCharToMultiByte(CP_UTF8, 0, ws, -1, &u8[0], n, nullptr, nullptr);
                    std::string adapted;
                    if (vrprompt::RewritePromptUtf8(u8, adapted)) {
                        if (adapted.empty()) {
                            GFxValue nv = {}; nv.type = 5; nv.w = L"";
                            g_inPromptHook = true;
                            bool r = g_origSetVar(view, edx, path, &nv, setType);
                            g_inPromptHook = false;
                            return r;
                        }
                        int wn = MultiByteToWideChar(CP_UTF8, 0, adapted.c_str(), -1, nullptr, 0);
                        if (wn > 1) {
                            std::wstring wa((size_t)(wn - 1), 0);
                            MultiByteToWideChar(CP_UTF8, 0, adapted.c_str(), -1, &wa[0], wn);
                            GFxValue nv = {}; nv.type = 5; nv.w = wa.c_str();
                            g_inPromptHook = true;
                            bool r = g_origSetVar(view, edx, path, &nv, setType);
                            g_inPromptHook = false;
                            return r;
                        }
                    }
                }
            }
        }
    }
    return g_origSetVar(view, edx, path, v, setType);
}

bool __fastcall HookInvoke(void* view, void* edx, const char* method, GFxValue* result, const GFxArg* args, unsigned n)
{
    if (!g_inPromptHook && g_cfg.hitHaptics && CameraInGameplay() && method &&
        (!_stricmp(method, "_global.CausedDamage") || ContainsAsciiCI(method, "CausedDamage") ||
         ContainsAsciiCI(method, "CauseDamage") || ContainsAsciiCI(method, "HitMark") ||
         ContainsAsciiCI(method, "HitConfirm")) &&
        view == ViewOf(HudPlayer())) {
        {
            static int s_hitInvLogN = 0;
            if (g_cfg.logFps || s_hitInvLogN < 30) {
                s_hitInvLogN++;
                Log("gfx: hit invoke %s (n=%u)", method, n);
            }
            VRHapticHit();
        }
    }
    if (!g_value2ASInstalled && !g_inPromptHook && g_cfg.vrPrompts && args && n > 0 && n <= 16) {
        bool any = false;
        for (unsigned i = 0; i < n; i++) {
            unsigned t = args[i].type & 0xF;
            if (t == 4 && vrprompt::NeedsCheckA(Str(args[i]))) { any = true; break; }
            if (t == 5 && vrprompt::NeedsCheckW(WStr(args[i]))) { any = true; break; }
        }
        if (any) {
            GFxArg copy[16];
            std::string u8s[16];
            std::wstring ws2[16];
            bool changed = false;
            for (unsigned i = 0; i < n; i++) {
                copy[i] = args[i];
                unsigned t = args[i].type & 0xF;
                if (t == 4) {
                    const char* s = Str(args[i]);
                    if (s && vrprompt::RewritePromptUtf8(s, u8s[i])) {
                        copy[i].iface = nullptr; copy[i].type = 4; copy[i].s = u8s[i].c_str(); changed = true;
                    }
                } else if (t == 5) {
                    const wchar_t* ws = WStr(args[i]);
                    if (ws && vrprompt::NeedsCheckW(ws)) {
                        int sz = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
                        if (sz > 1) {
                            std::string u8((size_t)(sz - 1), 0);
                            WideCharToMultiByte(CP_UTF8, 0, ws, -1, &u8[0], sz, nullptr, nullptr);
                            std::string adapted;
                            if (vrprompt::RewritePromptUtf8(u8, adapted)) {
                                if (adapted.empty()) {
                                    copy[i].iface = nullptr; copy[i].type = 5; copy[i].w = L"";
                                    changed = true;
                                    continue;
                                }
                                int wn = MultiByteToWideChar(CP_UTF8, 0, adapted.c_str(), -1, nullptr, 0);
                                if (wn > 1) {
                                    ws2[i].resize((size_t)(wn - 1));
                                    MultiByteToWideChar(CP_UTF8, 0, adapted.c_str(), -1, &ws2[i][0], wn);
                                    copy[i].iface = nullptr; copy[i].type = 5; copy[i].w = ws2[i].c_str();
                                    changed = true;
                                }
                            }
                        }
                    }
                }
            }
            if (changed) {
                g_inPromptHook = true;
                bool r = g_origInvoke(view, edx, method, result, copy, n);
                g_inPromptHook = false;
                return r;
            }
        }
    }
    return g_origInvoke(view, edx, method, result, args, n);
}

// ---- Dynamic context-aware VR vector/pictogram Texture2D icon patcher ----
// Discovers UI_GFxButtonIcons_p.*, UI_GFxGamepadButtons_p.*, UI_GFxHud_p.MarkerAssassinate*, UI_GFxStore_p.categoryIconDPad*
// in <= 0.8 ms time-slices, caches pointers + dimensions, and hot-swaps context-sensitive icons (<0.25 ms total)
// whenever the player switches form/character (Robot / Vehicle / Turret / Bruticus / Grimlock / T-Rex / Sword Duel).
// ---- Hardware controller PNG glyph loader (WIC, cached per controller + glyph stem; supports N*H x H anim strips) ----
struct CachedGlyphPng {
    int w = 0, h = 0, frameCount = 1;
    std::vector<std::vector<uint32_t>> frames;
    bool ok = false;
};
static std::unordered_map<std::string, CachedGlyphPng> g_glyphPngCache;
static bool g_glyphComInit = false;

static bool LoadPngFileRGBA(const wchar_t* path, int& outW, int& outH, std::vector<uint32_t>& outRGBA)
{
    if (!g_glyphComInit) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) g_glyphComInit = true;
    }
    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) || !fac)
        return false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    bool ok = false;
    if (SUCCEEDED(fac->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) &&
        SUCCEEDED(fac->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        UINT w = 0, h = 0;
        if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 2048 && h <= 512) {
            outRGBA.resize((size_t)w * h);
            if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, (UINT)(w * h * 4), (BYTE*)outRGBA.data()))) {
                outW = (int)w;
                outH = (int)h;
                ok = true;
            }
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    fac->Release();
    return ok;
}

static const CachedGlyphPng* LoadGlyphPngCached(VRControllerKind ctrl, const char* name)
{
    if (!name || !*name) return nullptr;
    const char* ctrlDir = VRControllerTypeName(ctrl);
    std::string key = std::string(ctrlDir) + "/" + name;
    auto it = g_glyphPngCache.find(key);
    if (it != g_glyphPngCache.end()) return it->second.ok ? &it->second : nullptr;

    CachedGlyphPng entry;
    wchar_t modDir[MAX_PATH] = {};
    HMODULE hm = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&LoadGlyphPngCached, &hm);
    GetModuleFileNameW(hm, modDir, MAX_PATH);
    if (wchar_t* sl = wcsrchr(modDir, L'\\')) *sl = 0;

    wchar_t wCtrl[32] = {}, wName[64] = {};
    MultiByteToWideChar(CP_UTF8, 0, ctrlDir, -1, wCtrl, 32);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wName, 64);

    int rawW = 0, rawH = 0;
    std::vector<uint32_t> raw;
    wchar_t path[MAX_PATH] = {};
    _snwprintf_s(path, _TRUNCATE, L"%s\\vr_icons\\%s\\%s.png", modDir, wCtrl, wName);
    bool loaded = LoadPngFileRGBA(path, rawW, rawH, raw);
    if (!loaded) {
        _snwprintf_s(path, _TRUNCATE, L"%s\\vr_icons\\common\\%s.png", modDir, wName);
        loaded = LoadPngFileRGBA(path, rawW, rawH, raw);
    }
    if (loaded && rawW > 0 && rawH > 0) {
        if (rawW > rawH && (rawW % rawH) == 0) {
            entry.frameCount = rawW / rawH;
            entry.w = rawH;
            entry.h = rawH;
            entry.frames.resize((size_t)entry.frameCount);
            for (int f = 0; f < entry.frameCount; f++) {
                auto& dst = entry.frames[(size_t)f];
                dst.resize((size_t)rawH * rawH);
                for (int y = 0; y < rawH; y++) {
                    memcpy(&dst[(size_t)y * rawH], &raw[(size_t)y * rawW + (size_t)f * rawH], (size_t)rawH * 4);
                }
            }
        } else {
            entry.frameCount = 1;
            entry.w = rawW;
            entry.h = rawH;
            entry.frames.push_back(std::move(raw));
        }
        entry.ok = true;
    }
    auto res = g_glyphPngCache.emplace(key, std::move(entry));
    return res.first->second.ok ? &res.first->second : nullptr;
}

struct BakedSlotFrames {
    std::vector<std::vector<uint32_t>> frames;
};
static std::unordered_map<std::string, BakedSlotFrames> g_bakedIconCache;

static const BakedSlotFrames* GetBakedSlotFrames(int w, int h, VRBtnSlot slot, VRIconProfile prof, bool en, VRControllerKind ctrl)
{
    char keyBuf[96];
    _snprintf_s(keyBuf, _TRUNCATE, "%d/%d/%d/%d/%d/%d", (int)ctrl, (int)prof, en ? 1 : 0, (int)slot, w, h);
    auto it = g_bakedIconCache.find(keyBuf);
    if (it != g_bakedIconCache.end()) return it->second.frames.empty() ? nullptr : &it->second;

    const VRIconSpec sp = SpecForSlot(slot, prof, en);
    const CachedGlyphPng* mainG = sp.glyphName ? LoadGlyphPngCached(ctrl, sp.glyphName) : nullptr;
    const CachedGlyphPng* cornerG = sp.cornerGlyphName ? LoadGlyphPngCached(ctrl, sp.cornerGlyphName) : nullptr;
    const int nFrames = (mainG && mainG->frameCount > 1) ? mainG->frameCount : 1;

    BakedSlotFrames baked;
    baked.frames.reserve((size_t)nFrames);
    for (int f = 0; f < nFrames; f++) {
        std::vector<uint32_t> out;
        bool ok = false;
        if (sp.kind == kVRIcoHidden) {
            out.assign((size_t)w * h, 0u);
            ok = true;
        } else if (mainG && f < (int)mainG->frames.size()) {
            ok = vricon::RenderHardwareBadgeRGBA(w, h, sp.kind, mainG->frames[(size_t)f].data(), mainG->w, mainG->h, out);
        } else {
            ok = vricon::RenderVRIconRGBA(w, h, sp.kind, sp.labelLarge, sp.labelSmall, out);
        }
        if (!ok) continue;
        if (cornerG && !cornerG->frames.empty()) {
            vricon::OverlayCornerGlyphRGBA(w, h, sp.kind, cornerG->frames[0].data(), cornerG->w, cornerG->h, out);
        }
        baked.frames.push_back(std::move(out));
    }
    auto res = g_bakedIconCache.emplace(keyBuf, std::move(baked));
    return res.first->second.frames.empty() ? nullptr : &res.first->second;
}

struct CachedVRIconTex {
    uintptr_t tex;
    int w, h;
    VRBtnSlot slot;
    VRIconKind lastKind;
    int lastEn;
    int lastCtrl;
    int animFrames;
    int lastAnimFrame;
    char path[128];
};
static CachedVRIconTex g_iconCache[96] = {};
static int g_iconCacheN = 0;
static int g_lastIconProfile = -1;
static int g_lastIconEnglish = -1;
static int g_lastIconCtrl = -1;
static bool g_forceIconRefresh = false;

static bool WriteCachedIcon(CachedVRIconTex& c, VRIconProfile prof, bool en, VRControllerKind ctrl, bool logIt)
{
    if (!c.tex || c.slot == kSlotNone) return false;
    const VRIconSpec sp = SpecForSlot(c.slot, prof, en);
    if (!g_forceIconRefresh && c.lastKind == sp.kind && c.lastEn == (en ? 1 : 0) && c.lastCtrl == (int)ctrl) return false;
    const BakedSlotFrames* baked = GetBakedSlotFrames(c.w, c.h, c.slot, prof, en, ctrl);
    if (!baked || baked->frames.empty()) return false;
    bool wrote = GameTextureWriteRGBA(c.tex, baked->frames[0].data(), c.w, c.h);
    if (wrote) {
        c.lastKind = sp.kind;
        c.lastEn = en ? 1 : 0;
        c.lastCtrl = (int)ctrl;
        c.animFrames = (int)baked->frames.size();
        c.lastAnimFrame = 0;
    }
    if (logIt)
        Log("gfx: VR icon patched %s (%dx%d, kind=%d, prof=%d, ctrl=%s, glyph=%s, frames=%d) -> %s",
            c.path, c.w, c.h, (int)sp.kind, (int)prof, VRControllerTypeName(ctrl),
            sp.glyphName ? sp.glyphName : "proc", c.animFrames, wrote ? "ok" : "FAIL");
    return wrote;
}

static void PatchButtonIconTextures()
{
    if (!g_cfg.vrPrompts) return;
    static bool s_initialDone = false;
    static bool s_scanning = false;
    static uint32_t s_cursor = 0;
    static DWORD lastScanAt = 0;
    static uint32_t lastObjCount = 0;
    static uintptr_t s_texClass = 0;
    static DWORD s_texTryAt = 0;
    const DWORD now = GetTickCount();
    const uint32_t n = ObjCount();
    if (!n) return;

    if (!s_texClass) {
        if (s_texTryAt && now - s_texTryAt < 5000) return;
        s_texTryAt = now ? now : 1;
        s_texClass = FindObject("Engine.Texture2D");
        if (!s_texClass) return;
    }

    // Check if previously cached textures were invalidated by a map reload (throttled to 500 ms or PC change)
    static DWORD s_lastIconValidAt = 0;
    static uintptr_t s_lastIconPc = 0;
    uintptr_t curPc = CameraPlayerController();
    if (g_iconCacheN > 0 && (curPc != s_lastIconPc || now - s_lastIconValidAt >= 500u)) {
        s_lastIconValidAt = now;
        s_lastIconPc = curPc;
        bool anyDead = false;
        for (int i = 0; i < g_iconCacheN; i++) {
            if (!IsLiveObject(g_iconCache[i].tex) || ObjClass(g_iconCache[i].tex) != s_texClass) {
                anyDead = true;
                break;
            }
        }
        if (anyDead) {
            g_iconCacheN = 0;
            s_initialDone = false;
            s_scanning = false;
            g_lastIconProfile = -1;
        }
    }

    // Never hot-swap or scan D3D9 UI textures while tearing down a level / without a live player & controller
    if (!CameraInGameplay() || !CameraPlayerPawn() || !CameraPlayerController()) return;

    const VRIconProfile curProf = ActiveVRIconProfile();
    const bool curEn = g_cfg.english != 0;
    const VRControllerKind curCtrl = VRControllerType();

    // Fast dynamic hot-swap on form / character / language / controller switch (zero GObjects scan, <0.25 ms!)
    if (g_iconCacheN > 0 && (g_forceIconRefresh || (int)curProf != g_lastIconProfile ||
                             (curEn ? 1 : 0) != g_lastIconEnglish || (int)curCtrl != g_lastIconCtrl)) {
        int swapped = 0;
        for (int i = 0; i < g_iconCacheN; i++) {
            if (!IsLiveObject(g_iconCache[i].tex) || ObjClass(g_iconCache[i].tex) != s_texClass) continue;
            if (WriteCachedIcon(g_iconCache[i], curProf, curEn, curCtrl, false)) swapped++;
        }
        g_lastIconProfile = (int)curProf;
        g_lastIconEnglish = curEn ? 1 : 0;
        g_lastIconCtrl = (int)curCtrl;
        g_forceIconRefresh = false;
        if (swapped > 0)
            Log("gfx: VR icons hot-swapped %d/%d textures for profile=%d (%s, ctrl=%s)",
                swapped, g_iconCacheN, (int)curProf, curEn ? "EN" : "RU", VRControllerTypeName(curCtrl));
    }

    // Lightweight live ~10.5 FPS animation ticker for pre-baked multi-frame VR gesture icons (<= 0.45 ms budget)
    if (g_iconCacheN > 0) {
        static LARGE_INTEGER s_animFreq;
        if (!s_animFreq.QuadPart) QueryPerformanceFrequency(&s_animFreq);
        LARGE_INTEGER at0, at1;
        QueryPerformanceCounter(&at0);
        const LONGLONG animBudget = (s_animFreq.QuadPart * 45) / 100000; // 0.45 ms
        const int animTick = (int)(now / 95);
        for (int i = 0; i < g_iconCacheN; i++) {
            CachedVRIconTex& c = g_iconCache[i];
            if (c.animFrames <= 1) continue;
            const int f = animTick % c.animFrames;
            if (f == c.lastAnimFrame) continue;
            if (!IsLiveObject(c.tex) || ObjClass(c.tex) != s_texClass) continue;
            const BakedSlotFrames* baked = GetBakedSlotFrames(c.w, c.h, c.slot, curProf, curEn, curCtrl);
            if (baked && f < (int)baked->frames.size()) {
                GameTextureWriteRGBA(c.tex, baked->frames[(size_t)f].data(), c.w, c.h);
                c.lastAnimFrame = f;
            }
            QueryPerformanceCounter(&at1);
            if (at1.QuadPart - at0.QuadPart >= animBudget) break;
        }
    }

    if (!s_scanning) {
        if (s_initialDone && g_iconCacheN >= 42 && IsLiveObject(g_iconCache[0].tex) && ObjClass(g_iconCache[0].tex) == s_texClass) return;
        const uint32_t diff = n > lastObjCount ? (n - lastObjCount) : (lastObjCount - n);
        if (s_initialDone) {
            if (diff <= 5000 || (now - lastScanAt < 15000)) return;
        } else {
            if (lastScanAt && (now - lastScanAt < 2500)) return;
        }
        lastScanAt = now;
        lastObjCount = n;
        s_cursor = 0;
        s_scanning = true;
    }

    // Time-sliced <= 0.8 ms per game tick so discovering UI textures NEVER hitches!
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    const LONGLONG budget = (freq.QuadPart * 8) / 10000;   // 0.8 ms

    std::vector<uint32_t> px;
    static uintptr_t objs[512];
    static uint16_t cids[512];
    static uint16_t s_texCid = 0xFFFF;
    if (s_texCid < 0x2000 && ClassById(s_texCid) != s_texClass) s_texCid = 0xFFFF;

    while (s_cursor < n) {
        const uint32_t got = ObjRun(s_cursor, std::min(512u, n - s_cursor), objs, cids);
        if (!got) { s_cursor = n; break; }
        for (uint32_t k = 0; k < got; k++) {
            const uintptr_t o = objs[k];
            if (!o) continue;
            if (s_texCid != 0xFFFF) {
                if (cids[k] != s_texCid) continue;
            } else {
                if (ClassById(cids[k]) != s_texClass) continue;
                s_texCid = cids[k];
            }
            bool already = false;
            for (int j = 0; j < g_iconCacheN; j++) if (g_iconCache[j].tex == o) { already = true; break; }
            if (already) continue;
            char nm[96] = {};
            if (!ObjName(o, nm, sizeof nm)) continue;
            if (!ContainsCstrCI(nm, "Gamepad") && !ContainsCstrCI(nm, "Xbox") && !ContainsCstrCI(nm, "Button") &&
                !ContainsCstrCI(nm, "Assassinate") && !ContainsCstrCI(nm, "DPad") && !ContainsCstrCI(nm, "Hud_GFX_I"))
                continue;
            char path[256] = {};
            ObjPath(o, path, sizeof path);
            if (!ContainsCstrCI(path, "ButtonIcons") && !ContainsCstrCI(path, "GFxButton") &&
                !ContainsCstrCI(path, "GFxGamepadButtons") && !ContainsCstrCI(path, "MarkerAssassinate") &&
                !ContainsCstrCI(path, "categoryIconDPad") && !ContainsCstrCI(path, "UI_GFxHud_p.Hud_GFX_I") &&
                !(ContainsCstrCI(path, "UI_") && (ContainsCstrCI(path, "Gamepad") || ContainsCstrCI(path, "Xbox360"))))
                continue;
            VRBtnSlot slot = vrprompt::SlotForTexturePath(path);
            if (slot == kSlotNone) continue;
            int w = 0, h = 0;
            if (!GameTexturePixels(o, px, w, h)) continue;
            if (g_iconCacheN < (int)(sizeof g_iconCache / sizeof g_iconCache[0])) {
                CachedVRIconTex& c = g_iconCache[g_iconCacheN++];
                c.tex = o;
                c.w = w;
                c.h = h;
                c.slot = slot;
                c.lastKind = (VRIconKind)-1;
                c.lastEn = -1;
                c.lastCtrl = -1;
                _snprintf_s(c.path, _TRUNCATE, "%s", path);
                WriteCachedIcon(c, curProf, curEn, curCtrl, true);
            }
        }
        s_cursor += got;
        QueryPerformanceCounter(&t1);
        if (t1.QuadPart - t0.QuadPart >= budget) return;
    }
    s_scanning = false;
    s_initialDone = true;
    g_lastIconProfile = (int)curProf;
    g_lastIconEnglish = curEn ? 1 : 0;
    g_lastIconCtrl = (int)curCtrl;
}

// Debug helper: writes an uncompressed 32-bit BGRA BMP contact sheet of all 20 VR button slots (64x64 + 32x32)
// for the currently active VRControllerType() and VRIconProfile().
static bool DumpVRIconContactSheet(const char* outPath)
{
    if (!outPath || !*outPath) return false;
    static const VRBtnSlot kSlots[] = {
        kSlotA, kSlotB, kSlotX, kSlotY,
        kSlotLB, kSlotRB, kSlotLT, kSlotRT,
        kSlotL3, kSlotR3, kSlotLS, kSlotRS,
        kSlotDUp, kSlotDDown, kSlotDLeft, kSlotDRight,
        kSlotStart, kSlotBack, kSlotAssassinate, kSlotStoreDPad
    };
    const int count = (int)(sizeof kSlots / sizeof kSlots[0]);
    const int cols = 5;
    const int rows = (count + cols - 1) / cols;
    const int cellW = 112, cellH = 84;
    const int W = cols * cellW + 16, H = rows * cellH + 16;
    std::vector<uint32_t> img((size_t)W * H, 0xFF141A24u); // dark slate BGRA

    auto blit = [&](const std::vector<uint32_t>& src, int sw, int sh, int ox, int oy) {
        for (int y = 0; y < sh; y++) {
            for (int x = 0; x < sw; x++) {
                uint32_t c = src[(size_t)y * sw + x];
                uint32_t sr = c & 255, sg = (c >> 8) & 255, sb = (c >> 16) & 255, sa = (c >> 24) & 255;
                if (!sa) continue;
                uint32_t& dst = img[(size_t)(oy + y) * W + (ox + x)];
                uint32_t db = dst & 255, dg = (dst >> 8) & 255, dr = (dst >> 16) & 255;
                uint32_t r = (dr * (255 - sa) + sr * sa) / 255;
                uint32_t g = (dg * (255 - sa) + sg * sa) / 255;
                uint32_t b = (db * (255 - sa) + sb * sa) / 255;
                dst = b | (g << 8) | (r << 16) | 0xFF000000u;
            }
        }
    };

    const VRIconProfile prof = ActiveVRIconProfile();
    const bool en = g_cfg.english != 0;
    const VRControllerKind ctrl = VRControllerType();
    for (int i = 0; i < count; i++) {
        int col = i % cols, row = i / cols;
        int bx = 8 + col * cellW, by = 8 + row * cellH;
        if (const BakedSlotFrames* b64 = GetBakedSlotFrames(64, 64, kSlots[i], prof, en, ctrl)) {
            int f = std::min(3, (int)b64->frames.size() - 1);
            blit(b64->frames[(size_t)f], 64, 64, bx + 4, by + 10);
        }
        if (const BakedSlotFrames* b32 = GetBakedSlotFrames(32, 32, kSlots[i], prof, en, ctrl)) {
            int f = std::min(3, (int)b32->frames.size() - 1);
            blit(b32->frames[(size_t)f], 32, 32, bx + 74, by + 26);
        }
    }

    FILE* f = fopen(outPath, "wb");
    if (!f) return false;
    const uint32_t pixelBytes = (uint32_t)(W * H * 4);
    const uint32_t fileBytes = 54 + pixelBytes;
    uint8_t hdr[54] = {};
    hdr[0] = 'B'; hdr[1] = 'M';
    *(uint32_t*)(hdr + 2) = fileBytes;
    *(uint32_t*)(hdr + 10) = 54;
    *(uint32_t*)(hdr + 14) = 40;
    *(int32_t*)(hdr + 18) = W;
    *(int32_t*)(hdr + 22) = -H; // top-down
    *(uint16_t*)(hdr + 26) = 1;
    *(uint16_t*)(hdr + 28) = 32;
    *(uint32_t*)(hdr + 34) = pixelBytes;
    fwrite(hdr, 1, 54, f);
    fwrite(img.data(), 1, pixelBytes, f);
    fclose(f);
    return true;
}

// Diagnostic helper: dumps all UI_GFxHud_p.Hud_GFX_I*, TargetIcon, and UI_HudMarkers_p.* Texture2Ds to a contact sheet BMP.
static bool DumpHudGfxTextures(const char* outPath)
{
    if (!outPath || !*outPath) return false;
    uintptr_t texClass = FindObject("Engine.Texture2D");
    if (!texClass) return false;
    struct Item { std::string name; int w, h; std::vector<uint32_t> px; };
    std::vector<Item> items;
    const uint32_t n = ObjCount();
    for (uint32_t i = 0; i < n; i++) {
        uintptr_t o = 0; uint16_t cid = 0;
        if (!ObjRun(i, 1, &o, &cid) || !o || ClassById(cid) != texClass) continue;
        char path[256] = {};
        ObjPath(o, path, sizeof path);
        if (!ContainsCstrCI(path, "UI_GFxHud_p.Hud_GFX_I") &&
            !ContainsCstrCI(path, "UI_GFxHud_p.TargetIcon") &&
            !ContainsCstrCI(path, "UI_HudMarkers_p."))
            continue;
        Item it;
        if (!GameTexturePixels(o, it.px, it.w, it.h) || it.w <= 0 || it.h <= 0) continue;
        const char* dot = strrchr(path, '.');
        it.name = dot ? (dot + 1) : path;
        Log("gfx: huddump [%u] %s (%dx%d)", (unsigned)items.size(), path, it.w, it.h);
        items.push_back(std::move(it));
    }
    if (items.empty()) return false;
    const int cols = 12, cellW = 84, cellH = 88;
    const int rows = ((int)items.size() + cols - 1) / cols;
    const int W = cols * cellW + 16, H = rows * cellH + 16;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC hdc = CreateCompatibleDC(nullptr);
    HBITMAP hbm = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hbm || !bits) { if (hdc) DeleteDC(hdc); return false; }
    HGDIOBJ oldB = SelectObject(hdc, hbm);
    uint32_t* img = (uint32_t*)bits;
    for (int i = 0; i < W * H; i++) img[i] = 0xFF1A2230u;
    for (size_t idx = 0; idx < items.size(); idx++) {
        const Item& it = items[idx];
        int col = (int)idx % cols, row = (int)idx / cols;
        int bx = 8 + col * cellW, by = 8 + row * cellH;
        const int tw = 64, th = 64;
        for (int y = 0; y < th; y++) {
            int sy = (y * it.h) / th;
            for (int x = 0; x < tw; x++) {
                int sx = (x * it.w) / tw;
                uint32_t c = it.px[(size_t)sy * it.w + sx];
                uint32_t sr = c & 255, sg = (c >> 8) & 255, sb = (c >> 16) & 255, sa = (c >> 24) & 255;
                if (!sa) continue;
                uint32_t& dst = img[(size_t)(by + y) * W + (bx + 10 + x)];
                uint32_t db = dst & 255, dg = (dst >> 8) & 255, dr = (dst >> 16) & 255;
                uint32_t r = (dr * (255 - sa) + sr * sa) / 255;
                uint32_t g = (dg * (255 - sa) + sg * sa) / 255;
                uint32_t b = (db * (255 - sa) + sb * sa) / 255;
                dst = b | (g << 8) | (r << 16) | 0xFF000000u;
            }
        }
    }
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(220, 230, 245));
    HFONT fnt = CreateFontA(-10, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, "Segoe UI");
    HGDIOBJ oldF = fnt ? SelectObject(hdc, fnt) : nullptr;
    for (size_t idx = 0; idx < items.size(); idx++) {
        int col = (int)idx % cols, row = (int)idx / cols;
        int bx = 8 + col * cellW, by = 8 + row * cellH;
        RECT rc = { bx, by + 66, bx + cellW, by + cellH };
        DrawTextA(hdc, items[idx].name.c_str(), -1, &rc, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    if (oldF) SelectObject(hdc, oldF);
    if (fnt) DeleteObject(fnt);
    GdiFlush();
    FILE* f = fopen(outPath, "wb");
    bool ok = false;
    if (f) {
        const uint32_t pixelBytes = (uint32_t)(W * H * 4);
        uint8_t hdr[54] = {};
        hdr[0] = 'B'; hdr[1] = 'M';
        *(uint32_t*)(hdr + 2) = 54 + pixelBytes;
        *(uint32_t*)(hdr + 10) = 54;
        *(uint32_t*)(hdr + 14) = 40;
        *(int32_t*)(hdr + 18) = W;
        *(int32_t*)(hdr + 22) = -H;
        *(uint16_t*)(hdr + 26) = 1;
        *(uint16_t*)(hdr + 28) = 32;
        *(uint32_t*)(hdr + 34) = pixelBytes;
        fwrite(hdr, 1, 54, f);
        fwrite(img, 1, pixelBytes, f);
        fclose(f);
        ok = true;
    }
    SelectObject(hdc, oldB);
    DeleteObject(hbm);
    DeleteDC(hdc);
    return ok;
}

static void RunVRPromptSelfTest()
{
    static const char* const kSamples[] = {
        "\xD0\x98\xD1\x81\xD0\xBF\xD0\xBE\xD0\xBB\xD1\x8C\xD0\xB7\xD1\x83\xD0\xB9\xD1\x82\xD0\xB5 {RStick} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xBE\xD1\x81\xD0\xBC\xD0\xBE\xD1\x82\xD1\x80\xD0\xB5\xD1\x82\xD1\x8C\xD1\x81\xD1\x8F",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonR3} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xBD\xD0\xB0\xD0\xBD\xD0\xB5\xD1\x81\xD1\x82\xD0\xB8 \xD1\x83\xD0\xB4\xD0\xB0\xD1\x80",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonL1} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD1\x81\xD0\xBE\xD0\xB2\xD0\xB5\xD1\x80\xD1\x88\xD0\xB8\xD1\x82\xD1\x8C \xD1\x80\xD1\x8B\xD0\xB2\xD0\xBE\xD0\xBA",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonL3} \xD0\xB4\xD0\xBB\xD1\x8F \xD1\x82\xD1\x80\xD0\xB0\xD0\xBD\xD1\x81\xD1\x84\xD0\xBE\xD1\x80\xD0\xBC\xD0\xB0\xD1\x86\xD0\xB8\xD0\xB8",
        "\xD0\xA3\xD0\xB4\xD0\xB5\xD1\x80\xD0\xB6\xD0\xB8\xD0\xB2\xD0\xB0\xD0\xB9\xD1\x82\xD0\xB5 {ButtonL2} \xD0\xB4\xD0\xBB\xD1\x8F \xD1\x83\xD1\x81\xD0\xBA\xD0\xBE\xD1\x80\xD0\xB5\xD0\xBD\xD0\xB8\xD1\x8F",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonX} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xBF\xD0\xBE\xD1\x82\xD1\x8F\xD0\xBD\xD1\x83\xD1\x82\xD1\x8C \xD1\x80\xD1\x8B\xD1\x87\xD0\xB0\xD0\xB3",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {DpadLeft}, \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xB1\xD1\x80\xD0\xBE\xD1\x81\xD0\xB8\xD1\x82\xD1\x8C \xD0\xB2\xD0\xBE \xD0\xB2\xD1\x80\xD0\xB0\xD0\xB3\xD0\xB0 \xD0\x9F\xD1\x80\xD0\xBE\xD1\x81\xD1\x82\xD1\x80\xD0\xB0\xD0\xBD\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5\xD0\xBD\xD0\xBD\xD1\x8B\xD0\xB9 \xD0\xB4\xD0\xB5\xD1\x86\xD0\xB8\xD0\xBC\xD0\xB0\xD1\x82\xD0\xBE\xD1\x80",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonL1} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xBE\xD1\x82\xD0\xBA\xD0\xBB\xD0\xBE\xD0\xBD\xD0\xB8\xD1\x82\xD1\x8C\xD1\x81\xD1\x8F \xD0\xB2\xD0\xBB\xD0\xB5\xD0\xB2\xD0\xBE, \xD0\xB8\xD0\xBB\xD0\xB8 {ButtonR1} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xBE\xD1\x82\xD0\xBA\xD0\xBB\xD0\xBE\xD0\xBD\xD0\xB8\xD1\x82\xD1\x8C\xD1\x81\xD1\x8F \xD0\xB2\xD0\xBF\xD1\x80\xD0\xB0\xD0\xB2\xD0\xBE",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonB} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD1\x83\xD0\xB4\xD0\xB0\xD1\x80\xD0\xB8\xD1\x82\xD1\x8C. \xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonR2} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xB8\xD1\x81\xD0\xBF\xD0\xBE\xD0\xBB\xD1\x8C\xD0\xB7\xD0\xBE\xD0\xB2\xD0\xB0\xD1\x82\xD1\x8C \xD0\xBE\xD0\xB3\xD0\xBD\xD0\xB5\xD0\xBC\xD0\xB5\xD1\x82",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonB} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xBD\xD0\xB0\xD0\xBD\xD0\xB5\xD1\x81\xD1\x82\xD0\xB8 \xD0\xBB\xD0\xB5\xD0\xB3\xD0\xBA\xD0\xB8\xD0\xB9 \xD1\x83\xD0\xB4\xD0\xB0\xD1\x80. \xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonY} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xBD\xD0\xB0\xD0\xBD\xD0\xB5\xD1\x81\xD1\x82\xD0\xB8 \xD1\x81\xD0\xB8\xD0\xBB\xD1\x8C\xD0\xBD\xD1\x8B\xD0\xB9 \xD1\x83\xD0\xB4\xD0\xB0\xD1\x80",
        "\xD0\xA3\xD0\xB4\xD0\xB5\xD1\x80\xD0\xB6\xD0\xB8\xD0\xB2\xD0\xB0\xD0\xB9\xD1\x82\xD0\xB5 {ButtonX} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xB2\xD0\xB7\xD1\x8F\xD1\x82\xD1\x8C \xD0\x9B\xD0\xB8\xD0\xBD\xD0\xB5\xD0\xB9\xD0\xBD\xD1\x8B\xD0\xB9 \xD0\xB1\xD0\xBB\xD0\xB0\xD1\x81\xD1\x82\xD0\xB5\xD1\x80",
        "\xD0\x9D\xD0\xB0\xD0\xB6\xD0\xBC\xD0\xB8\xD1\x82\xD0\xB5 {ButtonX} \xD1\x87\xD1\x82\xD0\xBE\xD0\xB1\xD1\x8B \xD0\xBF\xD0\xB5\xD1\x80\xD0\xB5\xD0\xB7\xD0\xB0\xD1\x80\xD1\x8F\xD0\xB4\xD0\xB8\xD1\x82\xD1\x8C \xD0\xBE\xD1\x80\xD1\x83\xD0\xB6\xD0\xB8\xD0\xB5",
        "\xD0\x94\xD0\xBB\xD1\x8F \xD0\xBF\xD0\xB5\xD1\x80\xD0\xB5\xD0\xBC\xD0\xB5\xD1\x89\xD0\xB5\xD0\xBD\xD0\xB8\xD1\x8F \xD0\xB8\xD1\x81\xD0\xBF\xD0\xBE\xD0\xBB\xD1\x8C\xD0\xB7\xD1\x83\xD0\xB9\xD1\x82\xD0\xB5 {ls}, \xD0\xB0 \xD0\xB4\xD0\xBB\xD1\x8F \xD0\xBE\xD0\xB1\xD0\xB7\xD0\xBE\xD1\x80\xD0\xB0 - {rs}."
    };
    Log("gfx: VR prompt self-test (English=%d, cachedIcons=%d, profile=%d):", g_cfg.english, g_iconCacheN, (int)ActiveVRIconProfile());
    for (size_t i = 0; i < sizeof kSamples / sizeof kSamples[0]; i++) {
        std::string out;
        bool ok = vrprompt::RewritePromptUtf8(kSamples[i], out);
        Log("gfx:   [%u] %s => %s", (unsigned)i, ok ? "REWRITTEN" : "KEEP", ok ? out.c_str() : kSamples[i]);
    }
}

void GfxIconsCommand(const char* arg)
{
    while (arg && *arg == ' ') arg++;
    if (!arg || !*arg) {
        Log("gfx: gfxicons cached=%d profile=%d ctrl=%s hook2AS=%d trace=%ld", g_iconCacheN, (int)ActiveVRIconProfile(),
            VRControllerTypeName(VRControllerType()), g_value2ASInstalled ? 1 : 0, g_promptTrace);
        return;
    }
    if (!strncmp(arg, "dump ", 5)) {
        bool ok = DumpVRIconContactSheet(arg + 5);
        Log("gfx: gfxicons dump '%s' (ctrl=%s) -> %s", arg + 5, VRControllerTypeName(VRControllerType()), ok ? "ok" : "FAIL");
    } else if (!strncmp(arg, "huddump ", 8)) {
        bool ok = DumpHudGfxTextures(arg + 8);
        Log("gfx: gfxicons huddump '%s' -> %s", arg + 8, ok ? "ok" : "FAIL");
    } else if (!strncmp(arg, "ctrl ", 5)) {
        const char* c = arg + 5;
        while (*c == ' ') c++;
        if (!_stricmp(c, "auto"))       VRSetDebugControllerType(-1);
        else if (!_stricmp(c, "quest")) VRSetDebugControllerType(kVRCtrlQuest);
        else if (!_stricmp(c, "index")) VRSetDebugControllerType(kVRCtrlIndex);
        else if (!_stricmp(c, "vive"))  VRSetDebugControllerType(kVRCtrlVive);
        else if (!_stricmp(c, "pico"))  VRSetDebugControllerType(kVRCtrlPico);
        else if (!_stricmp(c, "wmr"))   VRSetDebugControllerType(kVRCtrlWmr);
        g_glyphPngCache.clear();
        g_bakedIconCache.clear();
        g_forceIconRefresh = true;
    } else if (!strncmp(arg, "test", 4)) {
        RunVRPromptSelfTest();
    } else if (!strncmp(arg, "refresh", 7)) {
        g_glyphPngCache.clear();
        g_bakedIconCache.clear();
        g_forceIconRefresh = true;
        Log("gfx: gfxicons refresh queued");
    } else if (!strncmp(arg, "trace", 5)) {
        int n = atoi(arg + 5);
        InterlockedExchange(&g_promptTrace, n > 0 ? n : 40);
        Log("gfx: gfxicons trace=%ld", g_promptTrace);
    }
}

void EnsurePromptHooks()
{
    if (!g_value2ASInstalled) InstallValue2ASValueHook();
    if (!g_gfxTranslateInstalled) InstallGFxTranslateHook();
    if (g_promptHooksInstalled) return;
    void* view = ViewOf(HudPlayer());
    if (!view) return;
    uintptr_t vt = ReadU32((uintptr_t)view);
    if (!vt) return;
    void* fnSet = (void*)(uintptr_t)ReadU32(vt + kVtSetVariable);
    void* fnInv = (void*)(uintptr_t)ReadU32(vt + kVtInvoke);
    if (!fnSet || !fnInv) return;
    bool ok1 = !g_value2ASInstalled && MH_CreateHook(fnSet, (void*)&HookSetVariable, (void**)&g_origSetVar) == MH_OK && MH_EnableHook(fnSet) == MH_OK;
    bool ok2 = MH_CreateHook(fnInv, (void*)&HookInvoke, (void**)&g_origInvoke) == MH_OK && MH_EnableHook(fnInv) == MH_OK;
    g_promptHooksInstalled = true;
    Log("gfx: VR prompt adaptation hooks installed (Value2AS %s, SetVariable %s, Invoke %s)",
        g_value2ASInstalled ? "ok" : "skip", ok1 ? "ok" : "skip", ok2 ? "ok" : "skip");
}

static std::string g_pendingSwitchLevel;
static std::string g_pendingClientTravel;
static std::string g_pendingServerTravel;
static std::vector<std::string> g_pendingConsoleCmds;
static std::vector<std::string> g_pendingCheckpoints;
static std::vector<std::string> g_pendingCauseEvents;
static int g_pendingBrutPreload = 0;   // 0=none, 1=preload, 2=preload+boss balance

void GfxQueueBruticusPreload(bool applyBossBalance)
{
    std::lock_guard<std::mutex> g(g_lock);
    int want = applyBossBalance ? 2 : 1;
    if (want > g_pendingBrutPreload) g_pendingBrutPreload = want;
}

void GfxQueueSwitchLevel(const char* url)
{
    if (!url || !*url) return;
    VRCloseOverlaysOnTravel();
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingSwitchLevel = url;
}

void GfxQueueClientTravel(const char* url)
{
    if (!url || !*url) return;
    VRCloseOverlaysOnTravel();
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingClientTravel = url;
}

void GfxQueueServerTravel(const char* url)
{
    if (!url || !*url) return;
    VRCloseOverlaysOnTravel();
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingServerTravel = url;
}

void GfxQueueConsoleCommand(const char* cmd)
{
    if (!cmd || !*cmd) return;
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingConsoleCmds.push_back(cmd);
}

void GfxQueueCheckpoint(const char* arg)
{
    if (!arg || !*arg) return;
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingCheckpoints.push_back(arg);
}

void GfxQueueCauseEvent(const char* evName)
{
    if (!evName || !*evName) return;
    std::lock_guard<std::mutex> g(g_lock);
    g_pendingCauseEvents.push_back(evName);
}

// game thread, each camera update / viewport draw: the queued gfx commands and VR laser pointer
void GfxTick()
{
    if (EngineInServerTravel()) return;
    static uint32_t s_lastAuxSeq = 0;
    if (s_lastAuxSeq != g_gfxFrameSeq) {
        s_lastAuxSeq = g_gfxFrameSeq;
        BodyTickGameThread();
        BodyTickNativeAnims();
        CustomCharTickGfx();
        if (ServerBrowserIsOpen()) ServerBrowserGameTick();
        if (g_cfg.vrEnabled) {
            if (g_cfg.vrHud) HoldHudPostProcessOff();
            EnsurePromptHooks();
            PatchButtonIconTextures();
        }
    }
    static uintptr_t s_lastPc = 0;
    uintptr_t curPcNow = CameraPlayerController();
    if (curPcNow != s_lastPc) {
        s_lastPc = curPcNow;
        {
            std::lock_guard<std::mutex> dlk(g_drawnMu);
            memset(g_drawn, 0, sizeof g_drawn);
        }
        g_clipsView = nullptr;
        g_hitView = nullptr;
        g_menuMouse = {};
        g_loggedCursorHide = false;
    }
    std::vector<std::string> q;
    std::vector<MenuPointerSample> pointer;
    std::string switchUrl, travelUrl, serverTravelUrl;
    std::vector<std::string> consoleCmds, checkpoints, causeEvents;
    int brutPreload = 0;
    {
        std::lock_guard<std::mutex> g(g_lock);
        q.swap(g_queue);
        pointer.swap(g_menuPointer);
        switchUrl.swap(g_pendingSwitchLevel);
        travelUrl.swap(g_pendingClientTravel);
        serverTravelUrl.swap(g_pendingServerTravel);
        consoleCmds.swap(g_pendingConsoleCmds);
        checkpoints.swap(g_pendingCheckpoints);
        causeEvents.swap(g_pendingCauseEvents);
        brutPreload = g_pendingBrutPreload;
        g_pendingBrutPreload = 0;
    }
    const bool travelPending = !switchUrl.empty() || !travelUrl.empty() || !serverTravelUrl.empty();
    if (brutPreload > 0) EnginePreloadBruticus(brutPreload >= 2);
    for (const auto& cp : checkpoints) EngineCheckpoint(cp.c_str());
    if (travelPending || !consoleCmds.empty() || !causeEvents.empty()) {
        uintptr_t pc = CameraPlayerController();
        if (!pc) {
            // Fast O(1)-style fallback: read LocalPlayer.Actor (Engine.Player.Actor)
            static int s_actorOff = -2;
            if (s_actorOff == -2) s_actorOff = PropOffset("Engine.Player.Actor");
            if (s_actorOff >= 0) {
                uintptr_t lpCls = FindObject("TransGame.TnLocalPlayer");
                if (!lpCls) lpCls = FindObject("Engine.LocalPlayer");
                const uint32_t cnt = ObjCount();
                uintptr_t objs[256]; uint16_t cids[256];
                for (uint32_t base = 0; lpCls && base < cnt && !pc; base += 256) {
                    uint32_t take = (cnt - base < 256) ? (cnt - base) : 256;
                    ObjRun(base, take, objs, cids);
                    for (uint32_t k = 0; k < take; k++) {
                        uintptr_t o = objs[k];
                        if (!o || !IsA(o, lpCls)) continue;
                        char nm[64] = "";
                        if (!ObjName(o, nm, sizeof nm) || !strncmp(nm, "Default__", 9)) continue;
                        uintptr_t act = ReadU32(o + s_actorOff);
                        if (act && IsLiveObject(act)) { pc = act; break; }
                    }
                }
            }
        }
        if (!pc) {
            uintptr_t pcCls = FindObject("Engine.PlayerController");
            const uint32_t cnt = ObjCount();
            uintptr_t objs[256]; uint16_t cids[256];
            for (uint32_t base = 0; base < cnt && !pc; base += 256) {
                uint32_t take = (cnt - base < 256) ? (cnt - base) : 256;
                ObjRun(base, take, objs, cids);
                for (uint32_t k = 0; k < take; k++) {
                    uintptr_t o = objs[k];
                    if (!o) continue;
                    bool match = pcCls ? IsA(o, pcCls) : false;
                    if (!match) {
                        char cn[64] = "";
                        uintptr_t c = ObjClass(o);
                        if (c && ObjName(c, cn, sizeof cn) && strstr(cn, "PlayerController")) match = true;
                    }
                    if (!match) continue;
                    char nm[64] = "";
                    if (ObjName(o, nm, sizeof nm) && strncmp(nm, "Default__", 9) != 0) { pc = o; break; }
                }
            }
        }
        static DWORD s_noPcSince = 0;
        if (pc) {
            s_noPcSince = 0;
            for (const auto& ev : causeEvents) EngineCauseEvent(pc, ev.c_str());
            for (const auto& cc : consoleCmds) EngineConsoleCommand(pc, cc.c_str());
            if (!serverTravelUrl.empty()) EngineServerTravel(pc, serverTravelUrl.c_str(), true);
            if (!travelUrl.empty()) {
                const bool isRemoteAddr = (strchr(travelUrl.c_str(), ':') != nullptr) ||
                                          (travelUrl[0] >= '0' && travelUrl[0] <= '9');
                if (isRemoteAddr) NativeUiCancelStalePendingBeforeTravel();
                EngineClientTravel(pc, travelUrl.c_str());
            }
            if (!switchUrl.empty()) EngineSwitchLevel(pc, switchUrl.c_str());
        } else {
            DWORD nowT = GetTickCount();
            if (!s_noPcSince) s_noPcSince = nowT ? nowT : 1;
            if (travelPending && (nowT - s_noPcSince) < 3000u) {
                // Re-queue pending travel for up to 3s while level/PC finishes initializing
                std::lock_guard<std::mutex> g(g_lock);
                if (!travelUrl.empty() && g_pendingClientTravel.empty()) g_pendingClientTravel = travelUrl;
                if (!serverTravelUrl.empty() && g_pendingServerTravel.empty()) g_pendingServerTravel = serverTravelUrl;
                if (!switchUrl.empty() && g_pendingSwitchLevel.empty()) g_pendingSwitchLevel = switchUrl;
            } else {
                s_noPcSince = 0;
                if (!switchUrl.empty()) Log("gfx: switchlevel \"%s\" failed (no PlayerController)", switchUrl.c_str());
                if (!travelUrl.empty()) Log("gfx: clienttravel \"%s\" failed (no PlayerController)", travelUrl.c_str());
                if (!serverTravelUrl.empty()) Log("gfx: servertravel \"%s\" failed (no PlayerController)", serverTravelUrl.c_str());
                for (const auto& ev : causeEvents) Log("gfx: causeevent \"%s\" failed (no PlayerController)", ev.c_str());
                for (const auto& cc : consoleCmds) Log("gfx: console \"%s\" failed (no PlayerController)", cc.c_str());
            }
        }
    }
    if (!travelPending) { BossModeTick(); SdkTick(); }
    MenuMouseTick(pointer);
    for (auto& l : q) Run(l);
}
