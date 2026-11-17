// The game's Scaleform movies driven from the mod (port of TWFC-VR's gfx.cpp): ActionScript variables read and
// written by path in a movie's view. The movies are the GFxMoviePlayer objects ui.cpp finds; a player's pMovie
// (+0x30) is the native FGFxMovie, which holds the GFxMovieView.
#include "common.h"
#include "MinHook.h"
#include <string>
#include <vector>
#include <mutex>
#include <stdlib.h>
#include <stdio.h>
#include <algorithm>

extern volatile long g_rtTrace;   // hud.cpp: debug "rttrace <n>"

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
    if (!g_exeLo) {
        g_exeLo = (uintptr_t)GetModuleHandleW(nullptr);
        auto nt = (IMAGE_NT_HEADERS*)(g_exeLo + ((IMAGE_DOS_HEADER*)g_exeLo)->e_lfanew);
        g_exeHi = g_exeLo + nt->OptionalHeader.SizeOfImage;
    }
    return a >= g_exeLo && a < g_exeHi;
}

// the player's HUD movie: PlayerController.myHUD (a TnHUD).HudMovie
uintptr_t HudPlayer()
{
    static int hudOff = -1, movieOff = -1;
    static DWORD triedAt;
    if ((hudOff <= 0 || movieOff <= 0) && (!triedAt || GetTickCount() - triedAt > 2000)) {   // (none before the classes load)
        triedAt = GetTickCount() | 1;
        hudOff = PropOffset("Engine.PlayerController.myHUD");
        movieOff = PropOffset("TransGame.TnHUD.HudMovie");
        if (hudOff > 0 && movieOff > 0) Log("gfx: PlayerController.myHUD +%X, TnHUD.HudMovie +%X", hudOff, movieOff);
    }
    uintptr_t pc = CameraPlayerController();
    if (!pc || hudOff <= 0 || movieOff <= 0) return 0;
    bool ok = true;
    uintptr_t hud = ReadU32(pc + hudOff, &ok);
    if (!ok || !hud) return 0;
    uintptr_t m = ReadU32(hud + movieOff, &ok);
    return ok ? m : 0;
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
    if (!hud) return;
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
    __try {
        return (v.type & 0x40) ? *(const wchar_t**)v.p : v.w;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void Release(GFxValue& v)
{
    if ((v.type & 0x40) && v.iface) {
        __try {
            ((ReleaseFn)((uintptr_t)GetModuleHandleW(nullptr) + kRvaReleaseValue))(v.iface, nullptr, &v, v.p);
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

void Run(const std::string& line)
{
    char cmd[16] = {}, target[256] = {};
    int used = 0;
    if (!strncmp(line.c_str(), "gfxmovies", 9)) { LogMovies(); return; }
    if (sscanf_s(line.c_str(), "gfxview %x", &used) == 1) { g_viewOff = used; Log("gfx: view at FGFxMovie+%X", used); return; }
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

// Decorations can disappear when the movie changes timeline frames. The layer roots and
// the crosshair must exist, but an absent decoration has nothing to hide in any pass.
bool RequiredClip(int i)
{
    return i == cMarkers || i == cHud || i == cMidCenter || i == cCrossGroup || i == cCross;
}

bool FindClips(void* view)
{
    if (view == g_clipsView) return true;
    if (g_clipsFailedAt && GetTickCount() - g_clipsFailedAt < 2000) return false;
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

// the views drawn lately (the store's movie player is not among ui.cpp's)
struct { void* view; DWORD at; } g_drawn[8];

void* FindDrawnStoreView()
{
    for (auto& d : g_drawn) {
        if (!d.view || GetTickCount() - d.at > 500) continue;
        GFxValue f = {};
        bool has = CallGet(d.view, "_global.buttonCloseStore", &f) && (f.type & 0xF) >= 6;
        Release(f);
        if (has) return d.view;
    }
    return nullptr;
}

void NoteDrawn(void* view)
{
    DWORD now = GetTickCount();
    int slot = 0;
    for (int i = 0; i < 8; i++) {
        if (g_drawn[i].view == view) { g_drawn[i].at = now; return; }
        if (now - g_drawn[i].at > now - g_drawn[slot].at) slot = i;
    }
    g_drawn[slot] = { view, now };
}

void __fastcall HookDisplay(void* view, void* edx)
{
    NoteDrawn(view);
    if (g_rtTrace > 0)
        Log("gfx: display %p (the HUD's %p) eye %d, split %d", view, ViewOf(HudPlayer()), VRDrawEye(), (int)HudSplitActive());
    if (!HudSplitActive()) { g_origDisplay(view, edx); return; }
    void* hud = ViewOf(HudPlayer());
    if (view != hud || !FindClips(view)) {
        HudSetLayer(kHudPanel);
        g_origDisplay(view, edx);
        return;
    }
    bool orig[kClips] = {}, cur[kClips] = {};
    DWORD now = GetTickCount();
    bool retryOptional = now - g_optionalRetryAt >= 500;
    if (retryOptional) g_optionalRetryAt = now;
    for (int i = 0; i < kClips; i++) {
        GFxValue v = {};
        auto getVisible = [&] {
            return !g_visPath[i].empty() && CallGet(view, g_visPath[i].c_str(), &v) && (v.type & 0xF) == 2;
        };
        bool found = getVisible();
        if (!found && retryOptional && !RequiredClip(i) && !kClipDef[i].name) {
            Release(v);
            auto path = ClipAtDepth(view, g_clipPath[kClipDef[i].parent], kClipDef[i].depth - 16384);
            g_visPath[i] = path.empty() ? "" : path + "._visible";
            found = getVisible();
        }
        if (!found) {
            Release(v);
            if (!RequiredClip(i)) continue;
            g_clipsView = nullptr;
            HudSetLayer(kHudPanel);
            g_origDisplay(view, edx);
            return;
        }
        orig[i] = cur[i] = v.b;
    }
    auto setVisible = [&](int i, bool on) {
        if (cur[i] == on) return;
        GFxValue v = {};
        v.type = 2;
        v.b = on;
        CallSet(view, g_visPath[i].c_str(), &v);
        cur[i] = on;
    };
    // draws the movie into a layer with these parts hidden (the others as the game has them)
    auto pass = [&](int layer, const std::vector<int>& hidden) {
        bool hide[kClips] = {};
        for (int i : hidden) hide[i] = true;
        for (int i = 0; i < kClips; i++) setVisible(i, orig[i] && !hide[i]);
        HudSetLayer(layer);
        g_origDisplay(view, edx);
    };
    bool player = CameraInGameplay();
    bool minimal = g_cfg.hudMinimal && player;
    bool eyes = g_cfg.hudMarkersInEyes && player;
    if (eyes) {
        struct SavedTransform { std::string path; GFxValue value; };
        std::vector<SavedTransform> saved;
        const auto& root = g_clipPath[cMarkers];
        int next = std::min(NextHighestDepth(view, root), 128);
        for (int depth = 0; depth < next; depth++) {
            auto marker = ClipAtDepth(view, root, depth);
            if (marker.empty()) continue;
            for (const char* prop : { "._xscale", "._yscale", "._rotation" }) {
                auto path = marker + prop;
                GFxValue value = {};
                if (CallGet(view, path.c_str(), &value) && (value.type & 0xF) == 3) {
                    GFxValue adjusted = value;
                    adjusted.n = prop[2] == 'r' ? value.n - CameraDrawRollDegrees() : value.n * 0.7;
                    if (CallSet(view, path.c_str(), &adjusted)) saved.push_back({ path, value });
                }
                Release(value);
            }
        }
        pass(kHudEyes, { cHud });
        for (const auto& transform : saved) CallSet(view, transform.path.c_str(), &transform.value);
    }
    // The scope needs its own weapon-aligned layer; the HUD panel is head-aligned.
    std::vector<int> panelHidden = { cCentre1, cCentre2, cCross, cReloading, cScope };
    if (eyes || minimal) panelHidden.push_back(cMarkers);
    if (minimal)
        for (int i : { cDamageDir, cRightBelow, cLeftAbove, cRightAbove }) panelHidden.push_back(i);
    if (minimal && !g_cfg.hudPrompts)
        for (int i : { cHint1, cHint2 }) panelHidden.push_back(i);
    pass(kHudPanel, panelHidden);
    if (VRNativeScope())
        pass(kHudReticle, { cMarkers, cModal, cTopLeft, cBottomLeft, cTopRight, cBottomRight, cMidCenter,
                            cHudFirst, cTopCenter, cMidLeft, cMidRight, cBottomCenter, cGlowRight, cGlowLeft, cHudLast });
    else if (g_cfg.reticleStyle == 1 && player)
        pass(kHudReticle, { cMarkers, cModal, cScope, cTopLeft, cBottomLeft, cTopRight, cBottomRight, cDamageDir,
                            cHint1, cRightBelow, cHint2, cLeftAbove, cRightAbove, cHudFirst, cTopCenter, cMidLeft,
                            cMidRight, cBottomCenter, cGlowRight, cGlowLeft, cHudLast });
    for (int i = 0; i < kClips; i++) setVisible(i, orig[i]);
    HudSetLayer(kHudPanel);
}

}  // namespace

void GfxInstall()
{
    static bool done;
    if (done || !g_cfg.vrHud) return;
    done = true;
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

void GfxQueue(const char* line)
{
    std::lock_guard<std::mutex> g(g_lock);
    g_queue.push_back(line);
}

// game thread, each camera update: the queued gfx commands
void GfxTick()
{
    if (g_cfg.vrHud) HoldHudPostProcessOff();
    std::vector<std::string> q;
    {
        std::lock_guard<std::mutex> g(g_lock);
        if (g_queue.empty()) return;
        q.swap(g_queue);
    }
    for (auto& l : q) Run(l);
}
