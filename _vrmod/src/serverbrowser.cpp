// CS 1.6-style Cybertronian Server Browser for TWFC-VR native Find Game UI.
// All Cyrillic literals use \u04XX escapes for MSVC code-page safety.
#include "common.h"
#include "net.h"
#include "netui.h"
#include "serverbrowser.h"
#include "sdk_mods.h"
#include "vricons.h"
#include "vrprompts.h"
#include <algorithm>
#include <atomic>
#include <ctype.h>
#include <math.h>
#include <mutex>
#include <stdio.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <wincodec.h>

// Defined in netui.cpp: reports JoinWatch's 25s pending/timeout state & cancel helper.
bool NativeUiIsJoinPending(std::wstring& whoOut, bool& failedOut);
void NativeUiBeginJoinWatch(const std::wstring& who);
void NativeUiCancelJoin();

namespace {

// Lightweight WIC loader for Kenney button PNGs in BinariesVR\vr_icons\<ctrl>\ (cached per ctrl/name)
struct SbGlyph { int w = 0, h = 0; std::vector<uint32_t> rgba; bool ok = false; };
std::unordered_map<std::string, SbGlyph> g_sbGlyphs;
bool g_sbComInit = false;

bool LoadSbPng(const wchar_t* path, int& outW, int& outH, std::vector<uint32_t>& outRGBA)
{
    if (!g_sbComInit) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) g_sbComInit = true;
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
        if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 512 && h <= 512) {
            outRGBA.resize((size_t)w * h);
            if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, (UINT)(w * h * 4), (BYTE*)outRGBA.data()))) {
                outW = (int)w; outH = (int)h; ok = true;
            }
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    fac->Release();
    return ok;
}

const SbGlyph* GetSbGlyph(VRControllerKind ctrl, const char* name)
{
    if (!name || !*name) return nullptr;
    const char* cdir = VRControllerTypeName(ctrl);
    std::string key = std::string(cdir) + "/" + name;
    auto it = g_sbGlyphs.find(key);
    if (it != g_sbGlyphs.end()) return it->second.ok ? &it->second : nullptr;
    SbGlyph g;
    wchar_t modDir[MAX_PATH] = {};
    HMODULE hm = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&GetSbGlyph, &hm);
    GetModuleFileNameW(hm, modDir, MAX_PATH);
    if (wchar_t* sl = wcsrchr(modDir, L'\\')) *sl = 0;
    wchar_t wc[32] = {}, wn[64] = {}, path[MAX_PATH] = {};
    MultiByteToWideChar(CP_UTF8, 0, cdir, -1, wc, 32);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wn, 64);
    _snwprintf_s(path, _TRUNCATE, L"%s\\vr_icons\\%s\\%s.png", modDir, wc, wn);
    if (LoadSbPng(path, g.w, g.h, g.rgba)) g.ok = true;
    else {
        _snwprintf_s(path, _TRUNCATE, L"%s\\vr_icons\\common\\%s.png", modDir, wn);
        if (LoadSbPng(path, g.w, g.h, g.rgba)) g.ok = true;
    }
    auto res = g_sbGlyphs.emplace(key, std::move(g));
    return res.first->second.ok ? &res.first->second : nullptr;
}

void BlitSbGlyphPremul(uint32_t* buf, int bw, int bh, int dx, int dy, int sz, const SbGlyph* gl)
{
    if (!gl || !gl->ok || gl->w <= 0 || gl->h <= 0 || sz <= 0) return;
    for (int y = 0; y < sz; y++) {
        int ty = dy + y;
        if (ty < 0 || ty >= bh) continue;
        int sy = (y * gl->h) / sz;
        for (int x = 0; x < sz; x++) {
            int tx = dx + x;
            if (tx < 0 || tx >= bw) continue;
            int sx = (x * gl->w) / sz;
            uint32_t c = gl->rgba[(size_t)sy * gl->w + sx];
            uint32_t sr = c & 255, sg = (c >> 8) & 255, sb = (c >> 16) & 255, sa = (c >> 24) & 255;
            if (!sa) continue;
            uint32_t& dst = buf[(size_t)ty * bw + tx];
            uint32_t db = dst & 255, dg = (dst >> 8) & 255, dr = (dst >> 16) & 255, da = (dst >> 24) & 255;
            uint32_t inv = 255 - sa;
            uint32_t outB = (sb * sa + db * inv) / 255;
            uint32_t outG = (sg * sa + dg * inv) / 255;
            uint32_t outR = (sr * sa + dr * inv) / 255;
            uint32_t outA = std::min(255u, sa + (da * inv) / 255);
            dst = outB | (outG << 8) | (outR << 16) | (outA << 24);
        }
    }
}

constexpr int W = kServerBrowserW;
constexpr int H = kServerBrowserH;

// Layout geometry on 1120 x 620 canvas
constexpr int kPadX      = 20;
constexpr int kHdrY0     = 0,   kHdrY1     = 54;
constexpr int kTabY0     = 58,  kTabY1     = 94;
constexpr int kColY0     = 98,  kColY1     = 130;
constexpr int kRowY0     = 132, kRowH      = 36, kVisRows = 9;
constexpr int kListY1    = kRowY0 + kRowH * kVisRows; // 456
constexpr int kScrollX0  = 1082, kScrollX1 = 1098;
constexpr int kTableX0   = kPadX, kTableX1 = 1076;
constexpr int kDetY0     = 464, kDetY1     = 522;
constexpr int kFootY0    = 532, kFootY1    = 596;

// Column X boundaries (6 columns inside [kTableX0..kTableX1])
constexpr int kColX[7] = { 20, 96, 432, 622, 848, 948, 1076 };

struct RectI {
    int x0, y0, x1, y1;
    bool Hit(int x, int y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
    int W() const { return x1 - x0; }
    int H() const { return y1 - y0; }
};

enum HitKind {
    kHitNone = 0,
    kHitTcpPill,
    kHitTab0, kHitTab1, kHitTab2, kHitTab3,
    kHitModFilter,
    kHitModeFilter,
    kHitCol0, kHitCol1, kHitCol2, kHitCol3, kHitCol4, kHitCol5,
    kHitRow,
    kHitScroll,
    kHitIpBox,
    kHitBtnSaveIp,
    kHitBtnJoinIp,
    kHitBtnRefresh,
    kHitBtnConnect,
    kHitBtnBack,
    kHitKeypadBase, // 16 keys: 0..15
};
constexpr int kKeypadKeys = 16;

enum PendingActKind {
    kActNone = 0,
    kActRefresh,
    kActConnectId,
    kActDirectJoin,
    kActSaveIp,
    kActToggleTcp,
    kActCancelJoin,
};

struct PendingAct {
    PendingActKind kind = kActNone;
    std::string arg;
    std::wstring who;
};

struct DisplayRow {
    NetServerEntry srv;
    std::wstring hostW;
    std::wstring modeW;
    std::wstring mapW;
    bool missingMap = false;
    bool missingMod = false;
    int modeGroup = 0; // 1=Esc, 2=PvP, 3=Boss
};

std::mutex g_mu;
std::atomic<bool> g_open{ false };
std::atomic<bool> g_demo{ false };
std::atomic<bool> g_closeReq{ false };
std::atomic<bool> g_hoverAny{ false };

// Browser state (guarded by g_mu)
int g_tab = 0;          // 0=All, 1=Steam, 2=LAN, 3=Saved
int g_modFilter = 0;    // 0=All, 1=Vanilla, 2=Modded
int g_modeFilter = 0;   // 0=All, 1=Escalation, 2=PvP, 3=Bruticus 1v4
int g_sortCol = 4;      // 0=Src, 1=Name, 2=Mode, 3=Map, 4=Players, 5=Ping
bool g_sortAsc = false; // default: Players desc (online first)
int g_selIdx = 0;
std::string g_selId;
int g_scroll = 0;
bool g_ipFocused = false;
bool g_keypadOpen = false;
std::string g_ipText;
bool g_ipInited = false;
DWORD g_lastClickTick = 0;
int g_lastClickRow = -1;
bool g_scrollDragging = false;
int g_scrollDragOff = 0;

// Pointer state
float g_vpU0 = kServerBrowserU0, g_vpV0 = kServerBrowserV0, g_vpU1 = kServerBrowserU1, g_vpV1 = kServerBrowserV1;
int g_ptrX = -1, g_ptrY = -1;
bool g_ptrActive = false;
bool g_ptrDown = false;
bool g_drawCursor = false;
HitKind g_hoverKind = kHitNone;
int g_hoverRow = -1;

// Auto-refresh & dirty tracking
DWORD g_autoRefreshAt = 0;
uint32_t g_lastNetVer = 0xFFFFFFFFu;
uint64_t g_renderHash = 0;
std::vector<PendingAct> g_acts;

// Gamepad & flatscreen input dedupe state
WORD g_prevButtons = 0;
int g_prevStickDir = 0;
DWORD g_repNext = 0;
DWORD g_sbLastWmClickTick = 0;
DWORD g_sbLastPollClickTick = 0;
DWORD g_sbLastWmKeyTick = 0;
DWORD g_sbLastPollKeyTick = 0;
WPARAM g_sbLastWmKey = 0;
WPARAM g_sbLastPollKey = 0;
bool g_sbPollPrevLmb = false;
bool g_sbPollPrevNav[8] = {};

std::wstring Utf8ToW(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

std::wstring ClipW(const std::wstring& s, size_t n)
{
    if (s.size() <= n) return s;
    return n <= 3 ? s.substr(0, n) : s.substr(0, n - 3) + L"...";
}

std::wstring StripParens(const std::wstring& s)
{
    if (s.empty() || s.back() != L')') return s;
    size_t p = s.rfind(L" (");
    return (p == std::wstring::npos || p == 0) ? s : s.substr(0, p);
}

int ClassifyModeGroup(const std::string& tag)
{
    if (!_stricmp(tag.c_str(), "SV") || !_stricmp(tag.c_str(), "ESC")) return 1;
    if (!_stricmp(tag.c_str(), "BRUT") || !_stricmp(tag.c_str(), "BOSS")) return 3;
    if (!tag.empty()) return 2;
    return 0;
}

std::wstring FormatModeShort(const std::string& tag, bool en)
{
    if (tag.empty()) return en ? L"Unknown" : L"\x041D\x0435\x0438\x0437\x0432.";
    int idx = NetUiModeByTag(tag.c_str());
    if (idx >= 0) return StripParens(NetModeLabel(idx, en));
    return Utf8ToW(tag);
}

std::wstring FormatMapShort(const std::string& modeTag, const std::string& mapPkg, const std::string& fallbackAddr, bool en)
{
    if (mapPkg.empty() || mapPkg == "?") {
        if (!fallbackAddr.empty()) return Utf8ToW(fallbackAddr);
        return L"---";
    }
    int midx = NetUiModeByTag(modeTag.c_str());
    if (midx >= 0) {
        int mc = NetUiMapCount(midx);
        for (int i = 0; i < mc; i++) {
            if (!_stricmp(NetMapPackage(midx, i).c_str(), mapPkg.c_str()))
                return StripParens(NetMapLabel(midx, i, en));
        }
    }
    // Search all modes if tag didn't match (including custom SDK modes)
    const int modeCount = NetUiModeCount();
    for (int m = 0; m < modeCount; m++) {
        int mc = NetUiMapCount(m);
        for (int i = 0; i < mc; i++) {
            if (!_stricmp(NetMapPackage(m, i).c_str(), mapPkg.c_str()))
                return StripParens(NetMapLabel(m, i, en));
        }
    }
    return Utf8ToW(mapPkg);
}

void EnsureIpInitLocked()
{
    if (!g_ipInited) {
        g_ipInited = true;
        g_ipText = g_cfg.netDirectAddr[0] ? g_cfg.netDirectAddr : "127.0.0.1:7777";
    }
}

NetUiState GetEffectiveState()
{
    if (!g_demo.load(std::memory_order_relaxed))
        return NetGetUiState();

    NetUiState st;
    st.bridgeOnline = true;
    st.busy = false;
    st.appId = 480;
    st.tcpDriver = true;
    st.steamName = "OptimusVR";
    st.countSteam = 3;
    st.countLan = 2;
    st.countSaved = 1;
    st.version = 9999;

    auto add = [&](NetServerSource src, const char* id, const char* name, const char* mode, const char* map,
                   const char* addr, int pl, int mx, int ping, bool online, bool self) {
        NetServerEntry e;
        e.source = src; e.id = id; e.name = name; e.mode = mode; e.map = map; e.address = addr;
        e.players = pl; e.maxPlayers = mx; e.pingMs = ping; e.online = online; e.isLocalSelf = self;
        st.servers.push_back(e);
    };
    add(kSrvSteam, "steam:1001", "Cybertron Escalation EU", "SV",   "ESC_Ark_BASE_m",       "", 3, 4, 28, true, false);
    add(kSrvSteam, "steam:1002", "Bruticus 1v4 Boss Arena", "BRUT", "MP_Array_BASE_m",      "", 4, 5, 44, true, false);
    st.servers.back().modId = "cybertron_sky_arena";
    add(kSrvLan,   "lan:192.168.1.42:7777", "Local LAN Escalation", "SV", "ESC_Temple_BASE_m", "192.168.1.42:7777", 2, 4, 4, true, true);
    add(kSrvSteam, "steam:1003", "Iacon TDM 24/7 [RU/EN]", "TDM",  "MP_Convoy_BASE_m",     "", 10, 10, 92, true, false);
    add(kSrvLan,   "lan:192.168.1.55:7777", "Conquest Cybertron", "DOM", "MP_Bowels_BASE_m", "192.168.1.55:7777", 4, 10, 12, true, false);
    add(kSrvSaved, "saved:95.216.10.5:7777", "Dedicated EU Mirror", "CTF", "MP_Custom_Missing_m", "95.216.10.5:7777", 0, 10, 165, true, false);
    return st;
}

std::vector<DisplayRow> BuildFilteredSortedRows(const NetUiState& st, bool en, int tab, int modeFilter, int sortCol, bool sortAsc, int outCounts[4])
{
    outCounts[0] = outCounts[1] = outCounts[2] = outCounts[3] = 0;
    std::vector<DisplayRow> out;
    const bool demo = g_demo.load(std::memory_order_relaxed);
    for (const NetServerEntry& s : st.servers) {
        int mg = ClassifyModeGroup(s.mode);
        if (modeFilter != 0 && mg != modeFilter) continue;
        if (g_modFilter == 1 && !s.modId.empty()) continue;
        if (g_modFilter == 2 && s.modId.empty()) continue;
        outCounts[0]++;
        if (s.source == kSrvSteam) outCounts[1]++;
        else if (s.source == kSrvLan) outCounts[2]++;
        else if (s.source == kSrvSaved) outCounts[3]++;

        if (tab == 1 && s.source != kSrvSteam) continue;
        if (tab == 2 && s.source != kSrvLan) continue;
        if (tab == 3 && s.source != kSrvSaved) continue;

        DisplayRow r;
        r.srv = s;
        r.modeGroup = mg;
        r.hostW = Utf8ToW(s.name.empty() ? s.address : s.name);
        r.modeW = FormatModeShort(s.mode, en);
        r.mapW = FormatMapShort(s.mode, s.map, s.address, en);
        if (demo) {
            r.missingMap = (s.map == "MP_Custom_Missing_m");
            r.missingMod = false;
        } else {
            r.missingMap = !s.map.empty() && s.map != "?" && !NetHasMapPackage(s.map.c_str());
            r.missingMod = !s.modId.empty() && !SdkHasMod(s.modId, s.modHash);
        }
        out.push_back(std::move(r));
    }

    auto cmp = [&](const DisplayRow& a, const DisplayRow& b) -> bool {
        if (a.srv.online != b.srv.online) return a.srv.online > b.srv.online;
        int d = 0;
        switch (sortCol) {
        case 0: d = (int)a.srv.source - (int)b.srv.source; break;
        case 1: d = _wcsicmp(a.hostW.c_str(), b.hostW.c_str()); break;
        case 2: d = _wcsicmp(a.modeW.c_str(), b.modeW.c_str()); break;
        case 3: d = _wcsicmp(a.mapW.c_str(), b.mapW.c_str()); break;
        case 4: d = a.srv.players - b.srv.players; break;
        case 5: {
            int pa = a.srv.pingMs >= 0 ? a.srv.pingMs : 9999;
            int pb = b.srv.pingMs >= 0 ? b.srv.pingMs : 9999;
            d = pa - pb;
            break;
        }
        }
        if (d == 0) d = _wcsicmp(a.hostW.c_str(), b.hostW.c_str());
        return sortAsc ? (d < 0) : (d > 0);
    };
    std::stable_sort(out.begin(), out.end(), cmp);
    return out;
}

// Button rects
RectI RcTcpPill()    { return { 968, 12, 1098, 42 }; }
RectI RcTab(int i)   { return { 20 + i * 168, kTabY0, 20 + i * 168 + 160, kTabY1 }; }
RectI RcModFilter()  { return { 694, kTabY0 + 2, 836, kTabY1 - 2 }; }
RectI RcModeFilter() { return { 844, kTabY0 + 2, 1098, kTabY1 - 2 }; }
RectI RcKeypadBox()  { return { 56, kFootY0 - 224, 396, kFootY0 - 8 }; }
RectI RcKeypadKey(int idx) {
    int col = idx % 4, row = idx / 4;
    int x0 = 66 + col * 81;
    int y0 = (kFootY0 - 214) + row * 49;
    return { x0, y0, x0 + 75, y0 + 43 };
}
RectI RcCol(int i)   { return { kColX[i], kColY0, kColX[i + 1], kColY1 }; }
RectI RcScroll()     { return { kScrollX0, kRowY0, kScrollX1, kListY1 }; }
RectI RcIpBox()      { return { 56, kFootY0 + 10, 316, kFootY1 - 10 }; }
RectI RcBtnSaveIp()  { return { 324, kFootY0 + 10, 412, kFootY1 - 10 }; }
RectI RcBtnJoinIp()  { return { 420, kFootY0 + 10, 506, kFootY1 - 10 }; }
RectI RcBtnRefresh() { return { 548, kFootY0 + 8, 720, kFootY1 - 8 }; }
RectI RcBtnConnect() { return { 732, kFootY0 + 8, 938, kFootY1 - 8 }; }
RectI RcBtnBack()    { return { 950, kFootY0 + 8, 1098, kFootY1 - 8 }; }

HitKind HitTest(int x, int y, int rowCount, int scroll, int& outRow)
{
    outRow = -1;
    if (x < 0 || y < 0 || x >= W || y >= H) return kHitNone;
    if (g_keypadOpen && RcKeypadBox().Hit(x, y)) {
        for (int i = 0; i < kKeypadKeys; ++i)
            if (RcKeypadKey(i).Hit(x, y)) return (HitKind)((int)kHitKeypadBase + i);
        return kHitNone;
    }
    if (RcTcpPill().Hit(x, y)) return kHitTcpPill;
    for (int i = 0; i < 4; i++) if (RcTab(i).Hit(x, y)) return (HitKind)(kHitTab0 + i);
    if (RcModFilter().Hit(x, y)) return kHitModFilter;
    if (RcModeFilter().Hit(x, y)) return kHitModeFilter;
    for (int i = 0; i < 6; i++) if (RcCol(i).Hit(x, y)) return (HitKind)(kHitCol0 + i);
    if (RcScroll().Hit(x, y)) return kHitScroll;
    if (x >= kTableX0 && x < kTableX1 && y >= kRowY0 && y < kListY1) {
        int r = scroll + (y - kRowY0) / kRowH;
        if (r >= 0 && r < rowCount) { outRow = r; return kHitRow; }
        return kHitNone;
    }
    if (RcIpBox().Hit(x, y)) return kHitIpBox;
    if (RcBtnSaveIp().Hit(x, y)) return kHitBtnSaveIp;
    if (RcBtnJoinIp().Hit(x, y)) return kHitBtnJoinIp;
    if (RcBtnRefresh().Hit(x, y)) return kHitBtnRefresh;
    if (RcBtnConnect().Hit(x, y)) return kHitBtnConnect;
    if (RcBtnBack().Hit(x, y)) return kHitBtnBack;
    return kHitNone;
}

void ClampSelectionLocked(const std::vector<DisplayRow>& rows)
{
    if (rows.empty()) {
        g_selIdx = -1;
        g_scroll = 0;
        return;
    }
    if (!g_selId.empty()) {
        for (int i = 0; i < (int)rows.size(); i++) {
            if (rows[i].srv.id == g_selId) { g_selIdx = i; break; }
        }
    }
    if (g_selIdx < 0) g_selIdx = 0;
    if (g_selIdx >= (int)rows.size()) g_selIdx = (int)rows.size() - 1;
    g_selId = rows[g_selIdx].srv.id;
    int maxScroll = std::max(0, (int)rows.size() - kVisRows);
    if (g_scroll < 0) g_scroll = 0;
    if (g_scroll > maxScroll) g_scroll = maxScroll;
}

void EnsureSelVisibleLocked(int totalRows)
{
    if (g_selIdx < 0) return;
    if (g_selIdx < g_scroll) g_scroll = g_selIdx;
    else if (g_selIdx >= g_scroll + kVisRows) g_scroll = g_selIdx - kVisRows + 1;
    int maxScroll = std::max(0, totalRows - kVisRows);
    if (g_scroll < 0) g_scroll = 0;
    if (g_scroll > maxScroll) g_scroll = maxScroll;
}

void QueueConnectSelectedLocked(const std::vector<DisplayRow>& rows)
{
    if (g_selIdx < 0 || g_selIdx >= (int)rows.size()) return;
    const DisplayRow& r = rows[g_selIdx];
    if (r.missingMap || r.missingMod || r.srv.isLocalSelf) { VRSound(kSndBeep); return; }
    VRSound(kSndTake);
    g_acts.push_back({ kActConnectId, r.srv.id, r.hostW });
}

void HandleClickLocked(int x, int y, bool isDblClick)
{
    const NetUiState st = GetEffectiveState();
    const bool en = g_cfg.english != 0;
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, en, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
    ClampSelectionLocked(rows);

    int row = -1;
    HitKind hk = HitTest(x, y, (int)rows.size(), g_scroll, row);
    if (hk != kHitNone) {
        Log("sb: click (%d,%d) hk=%d row=%d tab=%d rows=%d", x, y, (int)hk, row, g_tab, (int)rows.size());
    }
    if ((int)hk >= (int)kHitKeypadBase && (int)hk < (int)kHitKeypadBase + kKeypadKeys) {
        static const char* const kPadVal[kKeypadKeys] = {
            "7","8","9","BS",
            "4","5","6","CLR",
            "1","2","3","LOC",
            "0",".",":","OK"
        };
        const char* v = kPadVal[(int)hk - (int)kHitKeypadBase];
        EnsureIpInitLocked();
        VRSound(kSndPop);
        if (!strcmp(v, "BS")) { if (!g_ipText.empty()) g_ipText.pop_back(); }
        else if (!strcmp(v, "CLR")) { g_ipText.clear(); }
        else if (!strcmp(v, "LOC")) { g_ipText = "127.0.0.1:7777"; }
        else if (!strcmp(v, "OK")) { g_keypadOpen = false; g_ipFocused = false; }
        else if (g_ipText.size() < 48) { g_ipText.push_back(v[0]); }
        return;
    }
    if (hk == kHitIpBox) {
        g_ipFocused = true;
        g_keypadOpen = !g_keypadOpen;
    } else {
        g_ipFocused = false;
        g_keypadOpen = false;
    }

    std::wstring jWho; bool jFail = false;
    const bool joining = NativeUiIsJoinPending(jWho, jFail) && !jFail;

    switch (hk) {
    case kHitTcpPill:
        VRSound(kSndBeep);
        g_acts.push_back({ kActToggleTcp, "", L"" });
        break;
    case kHitTab0: case kHitTab1: case kHitTab2: case kHitTab3:
        g_tab = (int)(hk - kHitTab0);
        g_scroll = 0;
        VRSound(kSndBeep);
        break;
    case kHitModFilter:
        g_modFilter = (g_modFilter + 1) % 3;
        g_scroll = 0;
        VRSound(kSndBeep);
        break;
    case kHitModeFilter:
        g_modeFilter = (g_modeFilter + 1) % 4;
        g_scroll = 0;
        VRSound(kSndBeep);
        break;
    case kHitCol0: case kHitCol1: case kHitCol2: case kHitCol3: case kHitCol4: case kHitCol5: {
        int col = (int)(hk - kHitCol0);
        if (g_sortCol == col) g_sortAsc = !g_sortAsc;
        else { g_sortCol = col; g_sortAsc = (col != 4); }
        VRSound(kSndBeep);
        break;
    }
    case kHitRow: {
        DWORD now = GetTickCount();
        bool dbl = isDblClick || (row == g_lastClickRow && now - g_lastClickTick <= 420u);
        g_selIdx = row;
        g_selId = rows[row].srv.id;
        g_lastClickRow = row;
        g_lastClickTick = now;
        if (dbl) QueueConnectSelectedLocked(rows);
        else VRSound(kSndPop);
        break;
    }
    case kHitScroll: {
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        if (maxScroll > 0) {
            float t = (float)(y - kRowY0) / (float)std::max(1, kListY1 - kRowY0);
            g_scroll = std::max(0, std::min(maxScroll, (int)roundf(t * maxScroll)));
            g_scrollDragging = true;
        }
        break;
    }
    case kHitIpBox:
        VRSound(kSndBeep);
        break;
    case kHitBtnSaveIp:
        EnsureIpInitLocked();
        if (!g_ipText.empty()) {
            VRSound(kSndTake);
            g_acts.push_back({ kActSaveIp, g_ipText, L"" });
        }
        break;
    case kHitBtnJoinIp:
        EnsureIpInitLocked();
        if (!g_ipText.empty()) {
            VRSound(kSndTake);
            g_acts.push_back({ kActDirectJoin, g_ipText, Utf8ToW(g_ipText) });
        }
        break;
    case kHitBtnRefresh:
        VRSound(kSndBeep);
        g_acts.push_back({ kActRefresh, "", L"" });
        break;
    case kHitBtnConnect:
        if (joining) {
            VRSound(kSndBeep);
            g_acts.push_back({ kActCancelJoin, "", L"" });
        } else {
            QueueConnectSelectedLocked(rows);
        }
        break;
    case kHitBtnBack:
        VRSound(kSndBeep);
        if (g_demo.load(std::memory_order_relaxed)) {
            g_demo.store(false, std::memory_order_relaxed);
            g_open.store(false, std::memory_order_relaxed);
        } else {
            g_closeReq.store(true, std::memory_order_relaxed);
            g_open.store(false, std::memory_order_relaxed);
        }
        FocusReleaseClipCursor();
        break;
    default:
        break;
    }
}

// ---- Software premultiplied BGRA drawing primitives ----
inline uint32_t PackPremulBGRA(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (a == 255) return (uint32_t)b | ((uint32_t)g << 8) | ((uint32_t)r << 16) | 0xFF000000u;
    if (a == 0) return 0;
    uint32_t pr = ((uint32_t)r * a + 127) / 255;
    uint32_t pg = ((uint32_t)g * a + 127) / 255;
    uint32_t pb = ((uint32_t)b * a + 127) / 255;
    return pb | (pg << 8) | (pr << 16) | ((uint32_t)a << 24);
}

inline void BlendPx(uint32_t& dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa)
{
    if (sa == 0) return;
    if (sa == 255) { dst = PackPremulBGRA(sr, sg, sb, 255); return; }
    uint32_t inv = 255 - sa;
    uint32_t db = dst & 0xFF, dg = (dst >> 8) & 0xFF, dr = (dst >> 16) & 0xFF, da = (dst >> 24) & 0xFF;
    uint32_t pr = ((uint32_t)sr * sa + dr * inv + 127) / 255;
    uint32_t pg = ((uint32_t)sg * sa + dg * inv + 127) / 255;
    uint32_t pb = ((uint32_t)sb * sa + db * inv + 127) / 255;
    uint32_t pa = sa + (da * inv + 127) / 255;
    if (pr > 255) pr = 255; if (pg > 255) pg = 255; if (pb > 255) pb = 255; if (pa > 255) pa = 255;
    dst = pb | (pg << 8) | (pr << 16) | (pa << 24);
}

void FillRectGrad(uint32_t* buf, int x0, int y0, int x1, int y1,
                  uint8_t r0, uint8_t g0, uint8_t b0, uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a, int chamfer = 0)
{
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    int h = std::max(1, y1 - y0 - 1);
    for (int y = cy0; y < cy1; y++) {
        float t = (float)(y - y0) / (float)h;
        uint8_t r = (uint8_t)(r0 + (r1 - r0) * t);
        uint8_t g = (uint8_t)(g0 + (g1 - g0) * t);
        uint8_t b = (uint8_t)(b0 + (b1 - b0) * t);
        int cutL = 0, cutR = 0;
        if (chamfer > 0) {
            if (y - y0 < chamfer) { cutL = chamfer - (y - y0); cutR = cutL; }
            else if (y1 - 1 - y < chamfer) { cutL = chamfer - (y1 - 1 - y); cutR = cutL; }
        }
        int rx0 = std::max(cx0, x0 + cutL);
        int rx1 = std::min(cx1, x1 - cutR);
        uint32_t* row = buf + (size_t)y * W;
        for (int x = rx0; x < rx1; x++) BlendPx(row[x], r, g, b, a);
    }
}

void FillRectGradH(uint32_t* buf, int x0, int y0, int x1, int y1,
                   uint8_t r0, uint8_t g0, uint8_t b0, uint8_t a0,
                   uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a1, int chamfer = 0)
{
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    int w = std::max(1, x1 - x0 - 1);
    for (int y = cy0; y < cy1; y++) {
        int cutL = 0, cutR = 0;
        if (chamfer > 0) {
            if (y - y0 < chamfer) { cutL = chamfer - (y - y0); cutR = cutL; }
            else if (y1 - 1 - y < chamfer) { cutL = chamfer - (y1 - 1 - y); cutR = cutL; }
        }
        int rx0 = std::max(cx0, x0 + cutL);
        int rx1 = std::min(cx1, x1 - cutR);
        uint32_t* row = buf + (size_t)y * W;
        for (int x = rx0; x < rx1; x++) {
            float t = (float)(x - x0) / (float)w;
            uint8_t r = (uint8_t)(r0 + (r1 - r0) * t);
            uint8_t g = (uint8_t)(g0 + (g1 - g0) * t);
            uint8_t b = (uint8_t)(b0 + (b1 - b0) * t);
            uint8_t a = (uint8_t)(a0 + (a1 - a0) * t);
            BlendPx(row[x], r, g, b, a);
        }
    }
}

void DrawHexMesh(uint32_t* buf, int x0, int y0, int x1, int y1, int cx, int cy, float maxRad,
                 uint8_t r, uint8_t g, uint8_t b, uint8_t maxA)
{
    int ix0 = std::max(0, x0), iy0 = std::max(0, y0), ix1 = std::min(W, x1), iy1 = std::min(H, y1);
    const float rad = 11.0f;
    const float rowH = 16.5f;
    const float colW = 19.0f;
    for (int y = iy0; y < iy1; y++) {
        float dyc = (float)(y - cy);
        if (fabsf(dyc) > maxRad) continue;
        int ri = (int)floorf((float)y / rowH);
        float fy = (float)y - ri * rowH;
        uint32_t* row = buf + (size_t)y * W;
        for (int x = ix0; x < ix1; x++) {
            float dxc = (float)(x - cx);
            float dist = sqrtf(dxc * dxc + dyc * dyc);
            if (dist >= maxRad) continue;
            float ox = (ri & 1) ? (colW * 0.5f) : 0.0f;
            float fx = fmodf((float)x + ox, colW);
            if (fx < 0.0f) fx += colW;
            float lx = fabsf(fx - colW * 0.5f);
            float ly = fabsf(fy - rowH * 0.5f);
            // Distance to pointy-top hex border approximation
            float dHex = std::max(lx * 1.1547f, lx * 0.57735f + ly);
            if (fabsf(dHex - rad * 0.86f) < 0.85f) {
                float fall = 1.0f - (dist / maxRad);
                uint8_t a = (uint8_t)(maxA * fall * fall);
                if (a > 1) BlendPx(row[x], r, g, b, a);
            }
        }
    }
}

void DrawRectBorder(uint32_t* buf, int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a, int chamfer = 0)
{
    auto px = [&](int x, int y) {
        if (x >= 0 && x < W && y >= 0 && y < H) BlendPx(buf[(size_t)y * W + x], r, g, b, a);
    };
    for (int x = x0 + chamfer; x < x1 - chamfer; x++) { px(x, y0); px(x, y1 - 1); }
    for (int y = y0 + chamfer; y < y1 - chamfer; y++) { px(x0, y); px(x1 - 1, y); }
    for (int i = 0; i <= chamfer; i++) {
        px(x0 + chamfer - i, y0 + i);
        px(x1 - 1 - chamfer + i, y0 + i);
        px(x0 + chamfer - i, y1 - 1 - i);
        px(x1 - 1 - chamfer + i, y1 - 1 - i);
    }
}

void DrawTextMasked(HDC dc, uint32_t* maskBits, uint32_t* dst, HFONT font, const wchar_t* txt,
                    int x0, int y0, int x1, int y1, UINT fmt, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255)
{
    if (!txt || !*txt || x1 <= x0 || y1 <= y0) return;
    int cx0 = std::max(0, x0), cy0 = std::max(0, y0), cx1 = std::min(W, x1), cy1 = std::min(H, y1);
    for (int y = cy0; y < cy1; y++)
        memset(maskBits + (size_t)y * W + cx0, 0, (size_t)(cx1 - cx0) * 4);
    HGDIOBJ of = SelectObject(dc, font);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT rc = { x0, y0, x1, y1 };
    DrawTextW(dc, txt, -1, &rc, fmt | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, of);
    GdiFlush();
    for (int y = cy0; y < cy1; y++) {
        const uint32_t* m = maskBits + (size_t)y * W;
        uint32_t* d = dst + (size_t)y * W;
        for (int x = cx0; x < cx1; x++) {
            uint32_t v = m[x];
            if (!(v & 0x00FFFFFF)) continue;
            uint32_t lum = (v & 0xFF);
            uint8_t ea = (uint8_t)((lum * a + 127) / 255);
            if (ea > 2) BlendPx(d[x], r, g, b, ea);
        }
    }
}

void DrawTextGlow(HDC dc, uint32_t* maskBits, uint32_t* dst, HFONT font, const wchar_t* txt,
                  int x0, int y0, int x1, int y1, UINT fmt,
                  uint8_t r, uint8_t g, uint8_t b, uint8_t gr, uint8_t gg, uint8_t gb, uint8_t ga)
{
    static const int kOff[8][2] = { {-2,0},{2,0},{0,-2},{0,2},{-1,-1},{1,-1},{-1,1},{1,1} };
    uint8_t subA = (uint8_t)std::max(10, (int)ga / 3);
    for (int i = 0; i < 8; i++)
        DrawTextMasked(dc, maskBits, dst, font, txt, x0 + kOff[i][0], y0 + kOff[i][1], x1 + kOff[i][0], y1 + kOff[i][1], fmt, gr, gg, gb, subA);
    DrawTextMasked(dc, maskBits, dst, font, txt, x0, y0, x1, y1, fmt, r, g, b, 255);
}

void DrawPingBars(uint32_t* buf, int x, int y, int pingMs, bool online, bool onBrightBg = false)
{
    int bars = 0;
    uint8_t r = 96, g = 148, b = 154;
    if (!online) { bars = 0; }
    else if (pingMs < 0) { bars = 3; r = onBrightBg ? 10 : 74; g = onBrightBg ? 92 : 228; b = onBrightBg ? 104 : 222; }
    else if (pingMs < 60) { bars = 3; r = onBrightBg ? 12 : 76; g = onBrightBg ? 114 : 232; b = onBrightBg ? 68 : 162; }
    else if (pingMs < 140) { bars = 2; r = onBrightBg ? 132 : 232; g = onBrightBg ? 92 : 204; b = onBrightBg ? 14 : 92; }
    else { bars = 1; r = onBrightBg ? 168 : 244; g = onBrightBg ? 34 : 96; b = onBrightBg ? 32 : 90; }
    const int hs[3] = { 6, 10, 14 };
    uint8_t offR = onBrightBg ? 92 : 34, offG = onBrightBg ? 148 : 66, offB = onBrightBg ? 152 : 74;
    for (int i = 0; i < 3; i++) {
        int bx = x + i * 5;
        int by0 = y + (14 - hs[i]);
        bool on = i < bars;
        FillRectGrad(buf, bx, by0, bx + 3, y + 14, on ? r : offR, on ? g : offG, on ? b : offB,
                     on ? r : offR, on ? g : offG, on ? b : offB, on ? 245 : 150);
    }
}

void DrawFlatCursor(uint32_t* buf, int cx, int cy)
{
    if (cx < 0 || cy < 0 || cx >= W || cy >= H) return;
    static const char* kCur[16] = {
        "X...............",
        "XX..............",
        "X.X.............",
        "X..X............",
        "X...X...........",
        "X....X..........",
        "X.....X.........",
        "X......X........",
        "X.......X.......",
        "X........X......",
        "X.....XXXXX.....",
        "X..X..X.........",
        "X.X.X..X........",
        "XX..X..X........",
        "X....X..X.......",
        ".....XXXX.......",
    };
    for (int y = 0; y < 16; y++) {
        int py = cy + y; if (py < 0 || py >= H) continue;
        bool inside = false;
        for (int x = 0; x < 16; x++) {
            int px = cx + x; if (px < 0 || px >= W) continue;
            char c = kCur[y][x];
            if (c == 'X') {
                BlendPx(buf[(size_t)py * W + px], 86, 244, 236, 255);
                inside = !inside;
            } else if (inside && y < 11) {
                BlendPx(buf[(size_t)py * W + px], 242, 255, 254, 255);
            }
        }
    }
}

// Render full 1120x620 premultiplied BGRA canvas
void RenderCanvas(std::vector<uint32_t>& out)
{
    out.assign((size_t)W * H, 0);
    uint32_t* buf = out.data();

    NetUiState st;
    int tab, modeFilter, modFilter, sortCol, selIdx, scroll, ptrX, ptrY, hoverRow;
    bool sortAsc, ipFocused, drawCursor, keypadOpen;
    HitKind hoverKind;
    std::string ipText;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureIpInitLocked();
        tab = g_tab; modeFilter = g_modeFilter; modFilter = g_modFilter; sortCol = g_sortCol; sortAsc = g_sortAsc;
        selIdx = g_selIdx; scroll = g_scroll; ipFocused = g_ipFocused; ipText = g_ipText;
        ptrX = g_ptrX; ptrY = g_ptrY; hoverKind = g_hoverKind; hoverRow = g_hoverRow;
        drawCursor = g_drawCursor && g_ptrActive;
        keypadOpen = g_keypadOpen;
    }
    st = GetEffectiveState();
    const bool en = g_cfg.english != 0;
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, en, tab, modeFilter, sortCol, sortAsc, counts);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ClampSelectionLocked(rows);
        selIdx = g_selIdx;
        scroll = g_scroll;
    }

    std::wstring joinWho; bool joinFailed = false;
    const bool joinActive = NativeUiIsJoinPending(joinWho, joinFailed);
    const bool joiningNow = joinActive && !joinFailed;

    // 1. Main TFOC Teletraan-1 smoked petrol-teal holographic chassis
    FillRectGrad(buf, 0, 0, W, H, 16, 40, 44, 9, 22, 26, 236, 14);
    // Subtle Teletraan-1 hexagonal honeycomb mesh behind header & left spine
    DrawHexMesh(buf, 4, 4, 420, 320, 150, 70, 240.0f, 48, 222, 212, 34);
    // Subtle fine horizontal hologram scanlines
    for (int y = 2; y < H - 2; y += 2) {
        uint32_t* row = buf + (size_t)y * W;
        for (int x = 14; x < W - 14; x++) {
            uint32_t p = row[x];
            if (!(p >> 24)) continue;
            uint32_t b = ((p & 0xFF) * 246) >> 8;
            uint32_t g = (((p >> 8) & 0xFF) * 246) >> 8;
            uint32_t r = (((p >> 16) & 0xFF) * 246) >> 8;
            row[x] = b | (g << 8) | (r << 16) | (p & 0xFF000000u);
        }
    }
    DrawRectBorder(buf, 0, 0, W, H, 46, 114, 122, 235, 14);
    DrawRectBorder(buf, 2, 2, W - 2, H - 2, 78, 226, 218, 105, 13);
    // Signature TFOC tiny horizontal mint-aqua structural tick dashes
    auto drawTick = [&](int x, int y) {
        FillRectGrad(buf, x, y, x + 10, y + 2, 68, 242, 228, 68, 242, 228, 230);
    };
    drawTick(6, kHdrY1 - 1); drawTick(W - 16, kHdrY1 - 1);
    drawTick(6, kListY1);    drawTick(W - 16, kListY1);
    drawTick(6, kFootY0);    drawTick(W - 16, kFootY0);

    // Prepare GDI text mask DIB
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return; }
    HGDIOBJ ob = SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);
    uint32_t* mask = (uint32_t*)bits;

    HFONT fTitle = CreateFontW(-26, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT fTab   = CreateFontW(-18, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT fCol   = CreateFontW(-15, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");
    HFONT fRow   = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fSmall = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fBtn   = CreateFontW(-19, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift SemiBold Condensed");

    // 2. Header Bar (TFOC Teletraan-1: glowing white title + aqua hairline fade)
    FillRectGrad(buf, 4, 4, W - 4, kHdrY1, 18, 46, 52, 12, 30, 35, 235, 10);
    FillRectGradH(buf, 20, kHdrY1 - 2, W - 20, kHdrY1, 88, 242, 234, 210, 36, 110, 118, 60);
    DrawTextGlow(dc, mask, buf, fTitle,
                 en ? L"SERVER BROWSER" : L"\u0411\u0420\u0410\u0423\u0417\u0415\u0420 \u0421\u0415\u0420\u0412\u0415\u0420\u041E\u0412",
                 24, 6, 330, 38, DT_LEFT | DT_VCENTER, 255, 255, 255, 48, 226, 214, 85);
    DrawTextMasked(dc, mask, buf, fSmall, L"TELETRAAN 1", 24, 34, 240, 50, DT_LEFT | DT_VCENTER, 64, 232, 216, 220);

    // Header right: Steam status + counts + TCP toggle pill
    int totalPlayers = 0;
    for (const auto& r : rows) totalPlayers += r.srv.players;
    wchar_t hdrStat[192] = L"";
    if (st.busy) {
        swprintf_s(hdrStat, en ? L"%s  \x00B7  SCANNING..." : L"%s  \x00B7  \u041F\u041E\u0418\u0421\u041A...",
                   st.bridgeOnline ? (L"STEAM: " + ClipW(Utf8ToW(st.steamName), 14)).c_str() : L"LAN / IP");
    } else {
        swprintf_s(hdrStat, en ? L"%s  \x00B7  SERVERS: %d  \x00B7  PLAYERS: %d"
                               : L"%s  \x00B7  \u0421\u0415\u0420\u0412\u0415\u0420\u041E\u0412: %d  \x00B7  \u0418\u0413\u0420\u041E\u041A\u041E\u0412: %d",
                   st.bridgeOnline ? (L"STEAM: " + ClipW(Utf8ToW(st.steamName), 14)).c_str() : L"LAN / IP",
                   (int)rows.size(), totalPlayers);
    }
    DrawTextMasked(dc, mask, buf, fSmall, hdrStat, 360, 12, 956, 42, DT_RIGHT | DT_VCENTER,
                   st.bridgeOnline ? 122 : 164, st.bridgeOnline ? 240 : 206, st.bridgeOnline ? 228 : 212);

    RectI rcTcp = RcTcpPill();
    bool tcpHov = (hoverKind == kHitTcpPill);
    FillRectGrad(buf, rcTcp.x0, rcTcp.y0, rcTcp.x1, rcTcp.y1,
                 st.tcpDriver ? (tcpHov ? 28 : 20) : (tcpHov ? 78 : 64),
                 st.tcpDriver ? (tcpHov ? 72 : 52) : (tcpHov ? 32 : 24),
                 st.tcpDriver ? (tcpHov ? 80 : 58) : (tcpHov ? 34 : 26),
                 st.tcpDriver ? 14 : 44, st.tcpDriver ? 38 : 16, st.tcpDriver ? 44 : 18, 235, 2);
    DrawRectBorder(buf, rcTcp.x0, rcTcp.y0, rcTcp.x1, rcTcp.y1,
                   st.tcpDriver ? 68 : 232, st.tcpDriver ? 220 : 88, st.tcpDriver ? 214 : 84, 220, 2);
    DrawTextMasked(dc, mask, buf, fCol,
                   st.tcpDriver ? (en ? L"TCP: ON" : L"TCP: \u0412\u041A\u041B")
                                : (en ? L"TCP: OFF" : L"TCP: \u0412\u042B\u041A\u041B"),
                   rcTcp.x0, rcTcp.y0, rcTcp.x1, rcTcp.y1, DT_CENTER | DT_VCENTER,
                   st.tcpDriver ? 198 : 255, st.tcpDriver ? 252 : 188, st.tcpDriver ? 248 : 184);

    // 3. CS 1.6 Source Tabs + Mode Filter (TFOC luminous white-aqua active beam)
    const wchar_t* kTabNamesRu[4] = { L"\u0412\u0421\u0415", L"STEAM", L"LAN", L"\u0418\u0417\u0411\u0420\u0410\u041D\u041D\u041E\u0415" };
    const wchar_t* kTabNamesEn[4] = { L"ALL", L"STEAM", L"LAN", L"FAVORITES" };
    for (int i = 0; i < 4; i++) {
        RectI rc = RcTab(i);
        bool act = (tab == i);
        bool hov = (hoverKind == (HitKind)(kHitTab0 + i));
        if (act) {
            FillRectGradH(buf, rc.x0, rc.y0, rc.x1, rc.y1, 232, 255, 252, 245, 128, 232, 224, 235, 2);
            FillRectGrad(buf, rc.x0, rc.y0 + 2, rc.x0 + 3, rc.y1 - 2, 255, 255, 255, 255, 255, 255, 255);
            DrawRectBorder(buf, rc.x0, rc.y0, rc.x1, rc.y1, 148, 250, 244, 235, 2);
        } else {
            FillRectGrad(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                         hov ? 26 : 18, hov ? 66 : 44, hov ? 74 : 50,
                         hov ? 18 : 13, hov ? 48 : 32, hov ? 54 : 38, 235, 2);
            DrawRectBorder(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                           hov ? 78 : 44, hov ? 216 : 98, hov ? 212 : 106, 225, 2);
        }
        wchar_t lbl[64];
        swprintf_s(lbl, L"%s (%d)", en ? kTabNamesEn[i] : kTabNamesRu[i], counts[i]);
        DrawTextMasked(dc, mask, buf, fTab, lbl, rc.x0, rc.y0 + 1, rc.x1, rc.y1, DT_CENTER | DT_VCENTER,
                       act ? 10 : (hov ? 208 : 98), act ? 26 : (hov ? 252 : 228), act ? 30 : (hov ? 248 : 216));
    }

    const wchar_t* kModFiltRu[3] = {
        L"\x041C\x041E\x0414\x042B: \x0412\x0421\x0415",
        L"\x041C\x041E\x0414\x042B: \x041D\x0415\x0422",
        L"\x041C\x041E\x0414\x042B: \x0414\x0410"
    };
    const wchar_t* kModFiltEn[3] = { L"MODS: ALL", L"MODS: VANILLA", L"MODS: MODDED" };
    RectI rcModF = RcModFilter();
    bool modHov = (hoverKind == kHitModFilter);
    FillRectGrad(buf, rcModF.x0, rcModF.y0, rcModF.x1, rcModF.y1, modHov ? 28 : 18, modHov ? 70 : 46, modHov ? 78 : 54, 12, 32, 38, 235, 2);
    DrawRectBorder(buf, rcModF.x0, rcModF.y0, rcModF.x1, rcModF.y1,
                   modFilter ? 240 : (modHov ? 78 : 48), modFilter ? 196 : (modHov ? 216 : 108), modFilter ? 84 : (modHov ? 212 : 116), 225, 2);
    DrawTextMasked(dc, mask, buf, fCol, en ? kModFiltEn[modFilter] : kModFiltRu[modFilter],
                   rcModF.x0 + 6, rcModF.y0, rcModF.x1 - 6, rcModF.y1, DT_CENTER | DT_VCENTER,
                   modFilter ? 255 : 154, modFilter ? 228 : 234, modFilter ? 132 : 228);

    const wchar_t* kModeFiltRu[4] = {
        L"\u0420\u0415\u0416\u0418\u041C: \u0412\u0421\u0415",
        L"\u0420\u0415\u0416\u0418\u041C: \u042D\u0421\u041A\u0410\u041B\u0410\u0426\u0418\u042F",
        L"\u0420\u0415\u0416\u0418\u041C: PvP",
        L"\u0420\u0415\u0416\u0418\u041C: \u0411\u0420\u0423\u0422\u0418\u041A\u0423\u0421 1v4"
    };
    const wchar_t* kModeFiltEn[4] = { L"MODE: ALL", L"MODE: ESCALATION", L"MODE: PVP", L"MODE: BRUTICUS 1v4" };
    RectI rcMf = RcModeFilter();
    bool mfHov = (hoverKind == kHitModeFilter);
    FillRectGrad(buf, rcMf.x0, rcMf.y0, rcMf.x1, rcMf.y1, mfHov ? 28 : 18, mfHov ? 70 : 46, mfHov ? 78 : 54, 12, 32, 38, 235, 2);
    DrawRectBorder(buf, rcMf.x0, rcMf.y0, rcMf.x1, rcMf.y1,
                   modeFilter ? 76 : (mfHov ? 78 : 48), modeFilter ? 224 : (mfHov ? 216 : 108), modeFilter ? 218 : (mfHov ? 212 : 116), 225, 2);
    DrawTextMasked(dc, mask, buf, fCol, en ? kModeFiltEn[modeFilter] : kModeFiltRu[modeFilter],
                   rcMf.x0 + 8, rcMf.y0, rcMf.x1 - 8, rcMf.y1, DT_CENTER | DT_VCENTER,
                   modeFilter ? 216 : 154, modeFilter ? 255 : 234, modeFilter ? 250 : 228);

    // 4. Sortable Column Headers
    FillRectGrad(buf, kTableX0, kColY0, kScrollX1, kColY1, 16, 42, 48, 12, 32, 38, 240);
    DrawRectBorder(buf, kTableX0, kColY0, kScrollX1, kColY1, 46, 112, 120, 220);
    const wchar_t* kColsRu[6] = {
        L"\u0418\u0421\u0422.",
        L"\u0421\u0415\u0420\u0412\u0415\u0420 / \u0425\u041E\u0421\u0422",
        L"\u0420\u0415\u0416\u0418\u041C",
        L"\u041A\u0410\u0420\u0422\u0410",
        L"\u0418\u0413\u0420\u041E\u041A\u0418",
        L"\u041F\u0418\u041D\u0413"
    };
    const wchar_t* kColsEn[6] = { L"SRC", L"SERVER / HOST", L"MODE", L"MAP", L"PLAYERS", L"PING" };
    for (int i = 0; i < 6; i++) {
        RectI rc = RcCol(i);
        bool act = (sortCol == i);
        bool hov = (hoverKind == (HitKind)(kHitCol0 + i));
        if (act || hov) FillRectGrad(buf, rc.x0 + 1, rc.y0 + 1, rc.x1 - 1, rc.y1 - 1, 24, 64, 72, 16, 44, 52, 220);
        if (i > 0) FillRectGrad(buf, rc.x0, rc.y0 + 5, rc.x0 + 1, rc.y1 - 5, 46, 112, 120, 46, 112, 120, 175);
        std::wstring hdr = en ? kColsEn[i] : kColsRu[i];
        if (act) hdr += sortAsc ? L" \x25B2" : L" \x25BC";
        UINT align = (i == 0 || i == 4) ? DT_CENTER : (i == 5 ? DT_RIGHT : DT_LEFT);
        DrawTextMasked(dc, mask, buf, fCol, hdr.c_str(), rc.x0 + 8, rc.y0, rc.x1 - 8, rc.y1, align | DT_VCENTER,
                       act ? 248 : 104, act ? 255 : 224, act ? 255 : 216);
    }

    // 5. Scrollable Server List Viewport
    FillRectGrad(buf, kTableX0, kRowY0, kTableX1, kListY1, 10, 24, 29, 8, 18, 22, 240);
    DrawRectBorder(buf, kTableX0, kRowY0, kTableX1, kListY1, 38, 92, 100, 215);

    if (rows.empty()) {
        const wchar_t* emptyMsg = st.busy
            ? (en ? L"Scanning Steam, LAN and saved servers..."
                  : L"\u041F\u043E\u0438\u0441\u043A \u0441\u0435\u0440\u0432\u0435\u0440\u043E\u0432 Steam, LAN \u0438 \u0438\u0437\u0431\u0440\u0430\u043D\u043D\u044B\u0445...")
            : (en ? L"No servers found  \x00B7  Press Refresh (F5 / X) or connect via Direct IP below"
                  : L"\u0421\u0435\u0440\u0432\u0435\u0440\u044B \u043D\u0435 \u043D\u0430\u0439\u0434\u0435\u043D\u044B  \x00B7  \u041D\u0430\u0436\u043C\u0438\u0442\u0435 \u00AB\u041E\u0431\u043D\u043E\u0432\u0438\u0442\u044C\u00BB (F5 / X) \u0438\u043B\u0438 \u0432\u0432\u0435\u0434\u0438\u0442\u0435 IP \u043D\u0438\u0436\u0435");
        DrawTextMasked(dc, mask, buf, fRow, emptyMsg, kTableX0 + 24, kRowY0, kTableX1 - 24, kListY1,
                       DT_CENTER | DT_VCENTER, 134, 212, 210);
    } else {
        for (int vi = 0; vi < kVisRows; vi++) {
            int ri = scroll + vi;
            if (ri >= (int)rows.size()) break;
            const DisplayRow& r = rows[ri];
            int y0 = kRowY0 + vi * kRowH;
            int y1 = y0 + kRowH;
            bool isSel = (ri == selIdx);
            bool isHov = (hoverKind == kHitRow && hoverRow == ri);

            if (isSel) {
                // TFOC signature luminous ice-white -> pale-aqua horizontal light beam
                FillRectGradH(buf, kTableX0 + 1, y0 + 1, kTableX1 - 1, y1 - 1, 242, 255, 254, 248, 152, 238, 230, 236);
                FillRectGrad(buf, kTableX0 + 1, y0 + 1, kTableX0 + 5, y1 - 1, 255, 255, 255, 255, 255, 255, 255);
                DrawRectBorder(buf, kTableX0 + 1, y0 + 1, kTableX1 - 1, y1 - 1, 188, 255, 250, 200);
            } else if (isHov) {
                FillRectGrad(buf, kTableX0 + 1, y0 + 1, kTableX1 - 1, y1 - 1, 24, 68, 76, 18, 48, 56, 230);
                FillRectGrad(buf, kTableX0 + 1, y0 + 2, kTableX0 + 4, y1 - 2, 88, 246, 238, 88, 246, 238, 235);
            } else if (vi & 1) {
                FillRectGrad(buf, kTableX0 + 1, y0, kTableX1 - 1, y1, 14, 34, 40, 14, 34, 40, 210);
            }
            if (!isSel) FillRectGrad(buf, kTableX0 + 2, y1 - 1, kTableX1 - 2, y1, 24, 58, 66, 24, 58, 66, 160);

            // Col 0: Source pill (STM / LAN / IP)
            const wchar_t* srcLbl = (r.srv.source == kSrvSteam) ? L"STM" : (r.srv.source == kSrvLan ? L"LAN" : L"IP");
            uint8_t sr = (r.srv.source == kSrvSteam) ? 56 : (r.srv.source == kSrvLan ? 62 : 136);
            uint8_t sg = (r.srv.source == kSrvSteam) ? 206 : (r.srv.source == kSrvLan ? 214 : 188);
            uint8_t sb = (r.srv.source == kSrvSteam) ? 214 : (r.srv.source == kSrvLan ? 152 : 204);
            if (isSel) {
                FillRectGrad(buf, kColX[0] + 12, y0 + 7, kColX[1] - 12, y1 - 7, 14, 44, 50, 10, 32, 38, 235, 2);
                DrawRectBorder(buf, kColX[0] + 12, y0 + 7, kColX[1] - 12, y1 - 7, 24, 86, 92, 235, 2);
                DrawTextMasked(dc, mask, buf, fSmall, srcLbl, kColX[0] + 12, y0 + 6, kColX[1] - 12, y1 - 6, DT_CENTER | DT_VCENTER,
                               232, 255, 252);
            } else {
                FillRectGrad(buf, kColX[0] + 12, y0 + 7, kColX[1] - 12, y1 - 7, sr / 4, sg / 4, sb / 4, sr / 5, sg / 5, sb / 5, 225, 2);
                DrawRectBorder(buf, kColX[0] + 12, y0 + 7, kColX[1] - 12, y1 - 7, sr, sg, sb, 200, 2);
                DrawTextMasked(dc, mask, buf, fSmall, srcLbl, kColX[0] + 12, y0 + 6, kColX[1] - 12, y1 - 6, DT_CENTER | DT_VCENTER,
                               (uint8_t)std::min(255, sr + 55), (uint8_t)std::min(255, sg + 40), (uint8_t)std::min(255, sb + 40));
            }

            // Col 1: Server / Host name + tags
            std::wstring nm = r.hostW;
            if (r.srv.isLocalSelf) nm += en ? L" (you)" : L" (\u0432\u044B)";
            if (!r.srv.modId.empty()) {
                nm += r.missingMod
                    ? (en ? L" [NO MOD]" : L" [\x041D\x0415\x0422 \x041C\x041E\x0414\x0410]")
                    : (L" [MOD:" + Utf8ToW(r.srv.modId) + L"]");
            }
            if (r.missingMap) nm += en ? L" [NO MAP]" : L" [\u041D\u0415\u0422 \u041A\u0410\u0420\u0422\u042B]";
            const bool badEntry = r.missingMap || r.missingMod;
            uint8_t nr = isSel ? (badEntry ? 148 : 10) : (badEntry ? 246 : (!r.srv.modId.empty() ? 255 : 234));
            uint8_t ng = isSel ? (badEntry ? 22 : 26) : (badEntry ? 112 : (!r.srv.modId.empty() ? 228 : 252));
            uint8_t nb = isSel ? (badEntry ? 22 : 30) : (badEntry ? 106 : (!r.srv.modId.empty() ? 132 : 250));
            DrawTextMasked(dc, mask, buf, fRow, nm.c_str(), kColX[1] + 8, y0, kColX[2] - 8, y1,
                           DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, nr, ng, nb);

            // Col 2: Mode (signature TFOC mint-turquoise when unselected, dark near-black when selected)
            DrawTextMasked(dc, mask, buf, fRow, r.modeW.c_str(), kColX[2] + 8, y0, kColX[3] - 8, y1,
                           DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS,
                           isSel ? 12 : 86, isSel ? 34 : 230, isSel ? 38 : 214);

            // Col 3: Map
            DrawTextMasked(dc, mask, buf, fRow, r.mapW.c_str(), kColX[3] + 8, y0, kColX[4] - 8, y1,
                           DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS,
                           isSel ? (r.missingMap ? 148 : 12) : (r.missingMap ? 246 : 174),
                           isSel ? (r.missingMap ? 22 : 32) : (r.missingMap ? 112 : 236),
                           isSel ? (r.missingMap ? 22 : 36) : (r.missingMap ? 106 : 234));

            // Col 4: Players
            wchar_t plBuf[32] = L"---";
            if (r.srv.maxPlayers > 0) swprintf_s(plBuf, L"%d / %d", r.srv.players, r.srv.maxPlayers);
            bool full = (r.srv.maxPlayers > 0 && r.srv.players >= r.srv.maxPlayers);
            uint8_t pr = isSel ? (full ? 156 : 10) : (full ? 246 : (r.srv.players > 0 ? 92 : 122));
            uint8_t pg = isSel ? (full ? 24 : 28) : (full ? 108 : (r.srv.players > 0 ? 236 : 166));
            uint8_t pb = isSel ? (full ? 24 : 32) : (full ? 102 : (r.srv.players > 0 ? 174 : 172));
            DrawTextMasked(dc, mask, buf, fRow, plBuf, kColX[4] + 4, y0, kColX[5] - 4, y1, DT_CENTER | DT_VCENTER, pr, pg, pb);

            // Col 5: Ping bars + ms
            DrawPingBars(buf, kColX[5] + 10, y0 + 11, r.srv.pingMs, r.srv.online, isSel);
            wchar_t pngBuf[32];
            uint8_t qr = 128, qg = 178, qb = 184;
            if (!r.srv.online) { wcscpy_s(pngBuf, L"---"); }
            else if (r.srv.pingMs < 0) { wcscpy_s(pngBuf, L"P2P"); qr = 84; qg = 232; qb = 226; }
            else {
                swprintf_s(pngBuf, en ? L"%d ms" : L"%d \u043C\u0441", r.srv.pingMs);
                if (r.srv.pingMs < 60) { qr = 88; qg = 236; qb = 168; }
                else if (r.srv.pingMs < 140) { qr = 234; qg = 212; qb = 104; }
                else { qr = 248; qg = 104; qb = 98; }
            }
            if (isSel) { qr = 10; qg = 28; qb = 32; }
            DrawTextMasked(dc, mask, buf, fRow, pngBuf, kColX[5] + 30, y0, kColX[6] - 10, y1, DT_RIGHT | DT_VCENTER, qr, qg, qb);
        }
    }

    // Vertical Scrollbar
    FillRectGrad(buf, kScrollX0, kRowY0, kScrollX1, kListY1, 11, 28, 34, 11, 28, 34, 235);
    DrawRectBorder(buf, kScrollX0, kRowY0, kScrollX1, kListY1, 38, 92, 100, 200);
    {
        int total = std::max(1, (int)rows.size());
        int trackH = kListY1 - kRowY0 - 4;
        int thumbH = total <= kVisRows ? trackH : std::max(28, (trackH * kVisRows) / total);
        int maxScr = std::max(1, total - kVisRows);
        int thumbY = kRowY0 + 2 + (total <= kVisRows ? 0 : ((trackH - thumbH) * scroll) / maxScr);
        bool scHov = (hoverKind == kHitScroll) || g_scrollDragging;
        FillRectGrad(buf, kScrollX0 + 2, thumbY, kScrollX1 - 2, thumbY + thumbH,
                     scHov ? 176 : 66, scHov ? 252 : 204, scHov ? 248 : 200,
                     scHov ? 112 : 42, scHov ? 228 : 148, scHov ? 224 : 152, 240, 1);
    }

    // 6. Selected Server Detail & Connection Status Strip
    FillRectGrad(buf, kTableX0, kDetY0, kScrollX1, kDetY1, 14, 36, 42, 10, 26, 32, 238, 2);
    DrawRectBorder(buf, kTableX0, kDetY0, kScrollX1, kDetY1,
                   joiningNow ? 92 : (joinFailed ? 238 : 50),
                   joiningNow ? 246 : (joinFailed ? 92 : 126),
                   joiningNow ? 238 : (joinFailed ? 86 : 134), 220, 2);
    if (joiningNow) {
        std::wstring msg = (en ? L"CONNECTING TO: " : L"\u041F\u041E\u0414\u041A\u041B\u042E\u0427\u0415\u041D\u0418\u0415 \u041A: ") + joinWho + L"...";
        DrawTextMasked(dc, mask, buf, fTab, msg.c_str(), kTableX0 + 16, kDetY0 + 6, kScrollX1 - 16, kDetY0 + 32,
                       DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, 238, 255, 254);
        DrawTextMasked(dc, mask, buf, fSmall,
                       en ? L"Waiting for server response (timeout 25s). Click CANCEL to abort."
                          : L"\u041E\u0436\u0438\u0434\u0430\u043D\u0438\u0435 \u043E\u0442\u0432\u0435\u0442\u0430 \u0441\u0435\u0440\u0432\u0435\u0440\u0430 (\u0442\u0430\u0439\u043C\u0430\u0443\u0442 25 \u0441). \u041D\u0430\u0436\u043C\u0438\u0442\u0435 \u00AB\u041E\u0422\u041C\u0415\u041D\u0410\u00BB \u0434\u043B\u044F \u0441\u0431\u0440\u043E\u0441\u0430.",
                       kTableX0 + 16, kDetY0 + 30, kScrollX1 - 16, kDetY1 - 4, DT_LEFT | DT_VCENTER, 134, 224, 220);
    } else if (joinFailed) {
        std::wstring msg = (en ? L"NO ANSWER: " : L"\u041D\u0415\u0422 \u041E\u0422\u0412\u0415\u0422\u0410: ") + joinWho;
        DrawTextMasked(dc, mask, buf, fTab, msg.c_str(), kTableX0 + 16, kDetY0 + 6, kScrollX1 - 16, kDetY0 + 32,
                       DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, 255, 118, 112);
        DrawTextMasked(dc, mask, buf, fSmall,
                       en ? L"Server did not reply within 25s; connection cancelled."
                          : L"\u0421\u0435\u0440\u0432\u0435\u0440 \u043D\u0435 \u043E\u0442\u0432\u0435\u0442\u0438\u043B \u0437\u0430 25 \u0441; \u043F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435 \u043E\u0442\u043C\u0435\u043D\u0435\u043D\u043E.",
                       kTableX0 + 16, kDetY0 + 30, kScrollX1 - 16, kDetY1 - 4, DT_LEFT | DT_VCENTER, 232, 180, 176);
    } else if (selIdx >= 0 && selIdx < (int)rows.size()) {
        const DisplayRow& r = rows[selIdx];
        std::wstring line1 = (en ? L"HOST: " : L"\u0425\u041E\u0421\u0422: ") + r.hostW + L"   \x00B7   " + r.modeW + L" \x2014 " + r.mapW;
        std::wstring line2 = r.srv.address.empty()
            ? std::wstring(en ? L"Connection: Steam P2P Lobby" : L"\u041F\u043E\u0434\u043A\u043B\u044E\u0447\u0435\u043D\u0438\u0435: Steam P2P")
            : std::wstring(en ? L"Address: " : L"\u0410\u0434\u0440\u0435\u0441: ") + Utf8ToW(r.srv.address);
        if (r.missingMap) {
            line2 += (en ? L"   \x00B7   MISSING MAP: " : L"   \x00B7   \u041D\u0415\u0422 \u0424\u0410\u0419\u041B\u0410 \u041A\u0410\u0420\u0422\u042B: ") + Utf8ToW(r.srv.map) + L".xxx";
        }
        DrawTextMasked(dc, mask, buf, fRow, line1.c_str(), kTableX0 + 14, kDetY0 + 5, kScrollX1 - 14, kDetY0 + 30,
                       DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, 236, 254, 252);
        DrawTextMasked(dc, mask, buf, fSmall, line2.c_str(), kTableX0 + 14, kDetY0 + 29, kScrollX1 - 14, kDetY1 - 4,
                       DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS,
                       r.missingMap ? 250 : 122, r.missingMap ? 124 : 214, r.missingMap ? 116 : 212);
    } else {
        DrawTextMasked(dc, mask, buf, fSmall,
                       en ? L"Select a server to view details or double-click to connect. Use LB/RB to switch tabs."
                          : L"\u0412\u044B\u0431\u0435\u0440\u0438\u0442\u0435 \u0441\u0435\u0440\u0432\u0435\u0440 \u0434\u043B\u044F \u043F\u043E\u0434\u0440\u043E\u0431\u043D\u043E\u0441\u0442\u0435\u0439 \u0438\u043B\u0438 \u0434\u0432\u0430\u0436\u0434\u044B \u043A\u043B\u0438\u043A\u043D\u0438\u0442\u0435 \u0434\u043B\u044F \u0432\u0445\u043E\u0434\u0430. LB/RB \u2014 \u0432\u043A\u043B\u0430\u0434\u043A\u0438.",
                       kTableX0 + 14, kDetY0, kScrollX1 - 14, kDetY1, DT_LEFT | DT_VCENTER, 118, 202, 200);
    }

    // 7. Bottom Footer: Direct IP + TFOC Petrol-Teal Action Buttons
    FillRectGrad(buf, 4, kFootY0, W - 4, H - 4, 12, 32, 38, 9, 22, 28, 238, 10);
    FillRectGradH(buf, 20, kFootY0, W - 20, kFootY0 + 1, 82, 232, 224, 195, 36, 104, 112, 70);

    // Direct IP label + input box
    DrawTextMasked(dc, mask, buf, fCol, L"IP:", 22, kFootY0 + 10, 54, kFootY1 - 10, DT_LEFT | DT_VCENTER, 112, 226, 218);
    RectI rcIp = RcIpBox();
    FillRectGrad(buf, rcIp.x0, rcIp.y0, rcIp.x1, rcIp.y1, 8, 20, 25, 6, 15, 20, 245, 2);
    DrawRectBorder(buf, rcIp.x0, rcIp.y0, rcIp.x1, rcIp.y1,
                   ipFocused ? 92 : (hoverKind == kHitIpBox ? 76 : 46),
                   ipFocused ? 246 : (hoverKind == kHitIpBox ? 208 : 108),
                   ipFocused ? 238 : (hoverKind == kHitIpBox ? 206 : 116), 235, 2);
    std::wstring ipDisp = Utf8ToW(ipText);
    if (ipFocused && ((GetTickCount() / 450u) & 1u)) ipDisp += L"|";
    DrawTextMasked(dc, mask, buf, fRow, ipDisp.c_str(), rcIp.x0 + 10, rcIp.y0, rcIp.x1 - 8, rcIp.y1,
                   DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS, 232, 254, 252);

    auto drawSmallBtn = [&](RectI rc, const wchar_t* lbl, bool hov, bool accent) {
        FillRectGrad(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                     hov ? 34 : (accent ? 26 : 22),
                     hov ? 86 : (accent ? 66 : 54),
                     hov ? 96 : (accent ? 74 : 62),
                     16, 40, 48, 240, 2);
        DrawRectBorder(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                       hov ? 104 : (accent ? 74 : 54),
                       hov ? 242 : (accent ? 208 : 124),
                       hov ? 236 : (accent ? 204 : 134), 225, 2);
        DrawTextMasked(dc, mask, buf, fCol, lbl, rc.x0, rc.y0, rc.x1, rc.y1, DT_CENTER | DT_VCENTER,
                       hov ? 244 : 182, hov ? 255 : 244, hov ? 254 : 240);
    };
    drawSmallBtn(RcBtnSaveIp(), en ? L"+ SAVE" : L"+ \u0418\u0417\u0411\u0420.", hoverKind == kHitBtnSaveIp, false);
    drawSmallBtn(RcBtnJoinIp(), en ? L"JOIN IP" : L"\u041F\u041E IP", hoverKind == kHitBtnJoinIp, true);

    // Main action buttons with Kenney VR icons (VR) or key hints (flat)
    const bool showVrGlyphs = g_cfg.vrEnabled && VRIsRunning();
    const VRControllerKind ctrl = VRControllerType();

    auto drawMainBtn = [&](RectI rc, const wchar_t* lbl, const wchar_t* keyHint, const char* glyphName,
                           bool hov, bool primary, bool danger, bool disabled) {
        uint8_t br, bg, bb;
        const bool brightBar = primary && !disabled && !danger;
        if (disabled) {
            FillRectGrad(buf, rc.x0, rc.y0, rc.x1, rc.y1, 16, 30, 34, 12, 22, 26, 235, 2);
            br = 38; bg = 66; bb = 72;
        } else if (danger) {
            FillRectGrad(buf, rc.x0, rc.y0, rc.x1, rc.y1, hov ? 190 : 166, hov ? 52 : 42, hov ? 54 : 46, 112, 24, 28, 242, 2);
            br = 248; bg = 112; bb = 106;
        } else if (brightBar) {
            // TFOC luminous ice-white -> pale-aqua primary action beam
            FillRectGradH(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                          hov ? 250 : 234, 255, hov ? 255 : 253, 248,
                          hov ? 172 : 142, hov ? 246 : 236, hov ? 240 : 228, 240, 2);
            FillRectGrad(buf, rc.x0, rc.y0 + 2, rc.x0 + 4, rc.y1 - 2, 255, 255, 255, 255, 255, 255, 255);
            br = 186; bg = 255; bb = 250;
        } else {
            FillRectGrad(buf, rc.x0, rc.y0, rc.x1, rc.y1,
                         hov ? 36 : 22, hov ? 92 : 54, hov ? 102 : 62,
                         hov ? 24 : 16, hov ? 64 : 40, hov ? 72 : 48, 242, 2);
            br = hov ? 104 : 54; bg = hov ? 242 : 124; bb = hov ? 236 : 134;
        }
        DrawRectBorder(buf, rc.x0, rc.y0, rc.x1, rc.y1, br, bg, bb, disabled ? 140 : 235, 2);

        int textLeft = rc.x0 + 10;
        const SbGlyph* gl = (showVrGlyphs && glyphName) ? GetSbGlyph(ctrl, glyphName) : nullptr;
        if (gl) {
            BlitSbGlyphPremul(buf, W, H, rc.x0 + 10, rc.y0 + (rc.H() - 28) / 2, 28, gl);
            textLeft = rc.x0 + 42;
        } else if (keyHint && *keyHint) {
            if (brightBar) {
                FillRectGrad(buf, rc.x0 + 8, rc.y0 + 11, rc.x0 + 46, rc.y1 - 11, 14, 42, 48, 10, 30, 36, 235, 2);
                DrawRectBorder(buf, rc.x0 + 8, rc.y0 + 11, rc.x0 + 46, rc.y1 - 11, 24, 82, 88, 220, 2);
                DrawTextMasked(dc, mask, buf, fSmall, keyHint, rc.x0 + 8, rc.y0 + 10, rc.x0 + 46, rc.y1 - 10,
                               DT_CENTER | DT_VCENTER, 232, 255, 252);
            } else {
                FillRectGrad(buf, rc.x0 + 8, rc.y0 + 11, rc.x0 + 46, rc.y1 - 11, 10, 24, 30, 8, 18, 24, 215, 2);
                DrawRectBorder(buf, rc.x0 + 8, rc.y0 + 11, rc.x0 + 46, rc.y1 - 11, br, bg, bb, 150, 2);
                DrawTextMasked(dc, mask, buf, fSmall, keyHint, rc.x0 + 8, rc.y0 + 10, rc.x0 + 46, rc.y1 - 10,
                               DT_CENTER | DT_VCENTER, disabled ? 96 : 196, disabled ? 124 : 244, disabled ? 128 : 240);
            }
            textLeft = rc.x0 + 50;
        }
        DrawTextMasked(dc, mask, buf, fBtn, lbl, textLeft, rc.y0, rc.x1 - 8, rc.y1, DT_CENTER | DT_VCENTER,
                       disabled ? 98 : (brightBar ? 10 : (danger ? 255 : 192)),
                       disabled ? 126 : (brightBar ? 26 : (danger ? 248 : 246)),
                       disabled ? 132 : (brightBar ? 30 : (danger ? 248 : 242)));
    };

    const bool canConnect = !joiningNow && selIdx >= 0 && selIdx < (int)rows.size() && !rows[selIdx].missingMap && !rows[selIdx].missingMod && !rows[selIdx].srv.isLocalSelf;
    drawMainBtn(RcBtnRefresh(), en ? L"REFRESH" : L"\u041E\u0411\u041D\u041E\u0412\u0418\u0422\u042C", L"F5", "btn_x",
                hoverKind == kHitBtnRefresh, false, false, false);
    drawMainBtn(RcBtnConnect(),
                joiningNow ? (en ? L"CANCEL" : L"\u041E\u0422\u041C\u0415\u041D\u0410")
                           : (en ? L"CONNECT" : L"\u041F\u041E\u0414\u041A\u041B\u042E\u0427\u0418\u0422\u042C\u0421\u042F"),
                L"ENT", "btn_a", hoverKind == kHitBtnConnect, !joiningNow, joiningNow, !joiningNow && !canConnect);
    drawMainBtn(RcBtnBack(), en ? L"BACK" : L"\u041D\u0410\u0417\u0410\u0414", L"ESC", "btn_b",
                hoverKind == kHitBtnBack, false, false, false);

    // 8. Virtual IP Keypad Popup (VR laser + Flatscreen click)
    if (keypadOpen) {
        RectI kp = RcKeypadBox();
        FillRectGrad(buf, kp.x0, kp.y0, kp.x1, kp.y1, 14, 38, 44, 8, 22, 26, 250, 6);
        DrawRectBorder(buf, kp.x0, kp.y0, kp.x1, kp.y1, 112, 246, 240, 245, 6);
        static const wchar_t* const kPadLbl[kKeypadKeys] = {
            L"7", L"8", L"9", L"\x232B",
            L"4", L"5", L"6", L"CLR",
            L"1", L"2", L"3", L"127..",
            L"0", L".", L":", L"OK"
        };
        for (int ki = 0; ki < kKeypadKeys; ++ki) {
            RectI kr = RcKeypadKey(ki);
            bool kh = (hoverKind == (HitKind)((int)kHitKeypadBase + ki));
            bool isOk = (ki == 15);
            if (isOk) {
                FillRectGradH(buf, kr.x0, kr.y0, kr.x1, kr.y1, kh ? 248 : 228, 255, kh ? 255 : 252, 245, 138, 236, 228, 238, 2);
                DrawRectBorder(buf, kr.x0, kr.y0, kr.x1, kr.y1, 186, 255, 250, 240, 2);
            } else {
                FillRectGrad(buf, kr.x0, kr.y0, kr.x1, kr.y1, kh ? 36 : 20, kh ? 96 : 52, kh ? 106 : 60, 14, 34, 40, 242, 2);
                DrawRectBorder(buf, kr.x0, kr.y0, kr.x1, kr.y1, kh ? 120 : 56, kh ? 248 : 138, kh ? 242 : 146, 230, 2);
            }
            DrawTextMasked(dc, mask, buf, fTab, kPadLbl[ki], kr.x0, kr.y0, kr.x1, kr.y1, DT_CENTER | DT_VCENTER,
                           isOk ? 10 : (kh ? 248 : 206), isOk ? 28 : (kh ? 255 : 246), isOk ? 32 : (kh ? 254 : 242));
        }
    }

    if (drawCursor) DrawFlatCursor(buf, ptrX, ptrY);

    DeleteObject(fTitle); DeleteObject(fTab); DeleteObject(fCol);
    DeleteObject(fRow); DeleteObject(fSmall); DeleteObject(fBtn);
    SelectObject(dc, ob); DeleteObject(bmp); DeleteDC(dc);
}

uint64_t ComputeRenderHash()
{
    NetUiState st = GetEffectiveState();
    std::wstring jw; bool jf = false;
    bool ja = NativeUiIsJoinPending(jw, jf);
    std::lock_guard<std::mutex> lk(g_mu);
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    mix(st.version); mix(st.busy ? 1 : 0); mix(st.tcpDriver ? 1 : 0);
    mix((uint64_t)g_tab); mix((uint64_t)g_modFilter); mix((uint64_t)g_modeFilter); mix((uint64_t)g_sortCol); mix(g_sortAsc ? 1 : 0);
    mix((uint64_t)(g_selIdx + 2)); mix((uint64_t)g_scroll); mix(g_ipFocused ? 1 : 0); mix(g_keypadOpen ? 1 : 0);
    mix((uint64_t)g_hoverKind); mix((uint64_t)(g_hoverRow + 2));
    mix(g_cfg.english ? 1 : 0); mix((uint64_t)VRControllerType());
    mix(ja ? 1 : 0); mix(jf ? 1 : 0);
    if (g_ipFocused) mix(GetTickCount() / 450u);
    if (g_drawCursor && g_ptrActive) { mix((uint64_t)(g_ptrX + 10)); mix((uint64_t)(g_ptrY + 10)); }
    for (char c : g_ipText) mix((uint8_t)c);
    return h;
}

} // namespace

bool ServerBrowserIsOpen() { return g_open.load(std::memory_order_relaxed); }
bool ServerBrowserIsDemoMode() { return g_demo.load(std::memory_order_relaxed); }

void ServerBrowserSetOpen(bool open)
{
    bool prev = g_open.exchange(open, std::memory_order_relaxed);
    if (open && !prev) {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureIpInitLocked();
        g_closeReq.store(false, std::memory_order_relaxed);
        g_ipFocused = false;
        g_keypadOpen = false;
        g_scrollDragging = false;
        g_renderHash = 0;
        g_autoRefreshAt = GetTickCount() + 15000u;
        if (!g_demo.load(std::memory_order_relaxed))
            g_acts.push_back({ kActRefresh, "", L"" });
        Log("netui: CS-style Server Browser opened");
        FocusReleaseClipCursor();
    } else if (!open && prev) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ipFocused = false;
        g_keypadOpen = false;
        g_scrollDragging = false;
        g_hoverAny.store(false, std::memory_order_relaxed);
        Log("netui: CS-style Server Browser closed");
        FocusReleaseClipCursor();
    }
}

void ServerBrowserSetDemoMode(bool on)
{
    g_demo.store(on, std::memory_order_relaxed);
    ServerBrowserSetOpen(on);
    std::lock_guard<std::mutex> lk(g_mu);
    g_renderHash = 0;
}

bool ServerBrowserConsumeCloseRequest()
{
    return g_closeReq.exchange(false, std::memory_order_relaxed);
}

void ServerBrowserGameTick()
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::vector<PendingAct> todo;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        todo.swap(g_acts);
        DWORD now = GetTickCount();
        if (!g_demo.load(std::memory_order_relaxed) && g_autoRefreshAt && (int)(now - g_autoRefreshAt) >= 0) {
            g_autoRefreshAt = now + 15000u;
            if (!NetGetUiState().busy) todo.push_back({ kActRefresh, "", L"" });
        }
    }
    for (const PendingAct& a : todo) {
        switch (a.kind) {
        case kActRefresh:
            NetUiRefreshServers();
            break;
        case kActConnectId:
            NativeUiBeginJoinWatch(a.who);
            NetUiConnectServer(a.arg);
            break;
        case kActDirectJoin:
            strncpy_s(g_cfg.netDirectAddr, sizeof(g_cfg.netDirectAddr), a.arg.c_str(), _TRUNCATE);
            NativeUiBeginJoinWatch(a.who);
            NetUiDirectJoin();
            break;
        case kActSaveIp:
            NetUiAddSavedServer(a.arg, a.arg);
            break;
        case kActToggleTcp:
            NetSetTcpDriver(!NetGetUiState().tcpDriver);
            break;
        case kActCancelJoin:
            NativeUiCancelJoin();
            break;
        default: break;
        }
    }
}

void ServerBrowserSetViewportNorm(float u0, float v0, float u1, float v1)
{
    if (u1 <= u0 + 0.05f || v1 <= v0 + 0.05f) return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_vpU0 = u0; g_vpV0 = v0; g_vpU1 = u1; g_vpV1 = v1;
}

void ServerBrowserPointer(float u, float v, bool pressed, float wheelDelta, bool active, bool drawCursor)
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_ptrActive = active;
    g_drawCursor = drawCursor;
    if (!active || u < 0.0f || v < 0.0f) {
        g_ptrX = g_ptrY = -1;
        g_hoverKind = kHitNone;
        g_hoverRow = -1;
        g_ptrDown = false;
        g_scrollDragging = false;
        g_hoverAny.store(false, std::memory_order_relaxed);
        return;
    }
    int cx = (int)((u - g_vpU0) / (g_vpU1 - g_vpU0) * (float)W);
    int cy = (int)((v - g_vpV0) / (g_vpV1 - g_vpV0) * (float)H);
    g_ptrX = cx; g_ptrY = cy;

    NetUiState st = GetEffectiveState();
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
    ClampSelectionLocked(rows);

    if (fabsf(wheelDelta) > 0.01f) {
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        g_scroll = std::max(0, std::min(maxScroll, g_scroll + (wheelDelta > 0.0f ? -1 : 1)));
    }

    int hr = -1;
    HitKind hk = HitTest(cx, cy, (int)rows.size(), g_scroll, hr);
    g_hoverKind = hk;
    g_hoverRow = hr;
    g_hoverAny.store(hk != kHitNone, std::memory_order_relaxed);

    if (pressed && !g_ptrDown) {
        HandleClickLocked(cx, cy, false);
    } else if (pressed && g_scrollDragging) {
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        if (maxScroll > 0) {
            float t = (float)(cy - kRowY0) / (float)std::max(1, kListY1 - kRowY0);
            g_scroll = std::max(0, std::min(maxScroll, (int)roundf(t * maxScroll)));
        }
    } else if (!pressed) {
        g_scrollDragging = false;
    }
    g_ptrDown = pressed;
}

static bool HandleNavKeyLocked(WPARAM vk, const std::vector<DisplayRow>& rows)
{
    if (vk == VK_ESCAPE) {
        if (g_keypadOpen || g_ipFocused) { g_keypadOpen = false; g_ipFocused = false; return true; }
        if (g_demo.load(std::memory_order_relaxed)) { g_demo.store(false); }
        else { g_closeReq.store(true); }
        g_open.store(false);
        FocusReleaseClipCursor();
        return true;
    }
    if (g_ipFocused && vk == VK_RETURN && !g_ipText.empty()) {
        g_acts.push_back({ kActDirectJoin, g_ipText, Utf8ToW(g_ipText) });
        return true;
    }
    if (vk == VK_UP && !rows.empty()) {
        g_selIdx = std::max(0, g_selIdx - 1); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true;
    }
    if (vk == VK_DOWN && !rows.empty()) {
        g_selIdx = std::min((int)rows.size() - 1, g_selIdx + 1); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true;
    }
    if (vk == VK_PRIOR && !rows.empty()) {
        g_selIdx = std::max(0, g_selIdx - kVisRows); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true;
    }
    if (vk == VK_NEXT && !rows.empty()) {
        g_selIdx = std::min((int)rows.size() - 1, g_selIdx + kVisRows); g_selId = rows[g_selIdx].srv.id; EnsureSelVisibleLocked((int)rows.size()); return true;
    }
    if (vk == VK_F5) { g_acts.push_back({ kActRefresh, "", L"" }); return true; }
    if (vk == VK_RETURN) {
        std::wstring jw; bool jf = false;
        if (NativeUiIsJoinPending(jw, jf) && !jf) { g_acts.push_back({ kActCancelJoin, "", L"" }); }
        else { QueueConnectSelectedLocked(rows); }
        return true;
    }
    if (vk == VK_TAB) { g_tab = (g_tab + 1) % 4; g_scroll = 0; return true; }
    return false;
}

void ServerBrowserPollCursor(float u, float v, bool active)
{
    ServerBrowserPollFlatInput(u, v, active, false);
}

void ServerBrowserPollFlatInput(float u, float v, bool active, bool fgOk)
{
    if (!g_open.load(std::memory_order_relaxed)) {
        g_sbPollPrevLmb = false;
        memset(g_sbPollPrevNav, 0, sizeof(g_sbPollPrevNav));
        return;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    const DWORD now = GetTickCount();
    g_ptrActive = active;
    // Unified top-most D3D11 arrow cursor is drawn in FlatOverlayPresent; avoid duplicate software cursor.
    g_drawCursor = false;
    int cx = -1, cy = -1;
    NetUiState st = GetEffectiveState();
    int counts[4] = {};
    auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
    ClampSelectionLocked(rows);

    if (!active || u < 0.0f || v < 0.0f) {
        g_ptrX = g_ptrY = -1;
        g_hoverKind = kHitNone;
        g_hoverRow = -1;
        g_hoverAny.store(false, std::memory_order_relaxed);
    } else {
        cx = (int)((u - g_vpU0) / (g_vpU1 - g_vpU0) * (float)W);
        cy = (int)((v - g_vpV0) / (g_vpV1 - g_vpV0) * (float)H);
        g_ptrX = cx; g_ptrY = cy;
        int hr = -1;
        HitKind hk = HitTest(cx, cy, (int)rows.size(), g_scroll, hr);
        g_hoverKind = hk;
        g_hoverRow = hr;
        g_hoverAny.store(hk != kHitNone, std::memory_order_relaxed);
    }

    if (!fgOk) {
        g_sbPollPrevLmb = false;
        memset(g_sbPollPrevNav, 0, sizeof(g_sbPollPrevNav));
        g_ptrDown = false;
        g_scrollDragging = false;
        return;
    }

    const bool lmbDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    if (lmbDown && !g_sbPollPrevLmb && active && cx >= 0 && cy >= 0) {
        if ((now - g_sbLastWmClickTick) >= 120u) {
            g_sbLastPollClickTick = now;
            g_ptrDown = true;
            HandleClickLocked(cx, cy, false);
        }
    } else if (lmbDown && g_scrollDragging && active && cy >= 0) {
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        if (maxScroll > 0) {
            float t = (float)(cy - kRowY0) / (float)std::max(1, kListY1 - kRowY0);
            g_scroll = std::max(0, std::min(maxScroll, (int)roundf(t * maxScroll)));
        }
    } else if (!lmbDown && g_sbPollPrevLmb) {
        g_ptrDown = false;
        g_scrollDragging = false;
    }
    g_sbPollPrevLmb = lmbDown;

    static constexpr WPARAM kNavKeys[8] = {
        VK_UP, VK_DOWN, VK_PRIOR, VK_NEXT, VK_RETURN, VK_ESCAPE, VK_TAB, VK_F5
    };
    for (int i = 0; i < 8; ++i) {
        const WPARAM vk = kNavKeys[i];
        const bool down = (GetAsyncKeyState((int)vk) & 0x8000) != 0;
        if (g_ipFocused && vk != VK_RETURN && vk != VK_ESCAPE) {
            g_sbPollPrevNav[i] = down;
            continue;
        }
        if (down && !g_sbPollPrevNav[i]) {
            const bool deduped = (g_sbLastWmKey == vk && (now - g_sbLastWmKeyTick) < 120u);
            if (!deduped) {
                g_sbLastPollKey = vk;
                g_sbLastPollKeyTick = now;
                HandleNavKeyLocked(vk, rows);
                if (!g_open.load(std::memory_order_relaxed)) {
                    g_sbPollPrevNav[i] = true;
                    break;
                }
            }
        }
        g_sbPollPrevNav[i] = down;
    }
}

bool ServerBrowserPointerHover()
{
    return g_open.load(std::memory_order_relaxed) && g_hoverAny.load(std::memory_order_relaxed);
}

bool ServerBrowserHandleWndMsg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (!g_open.load(std::memory_order_relaxed)) return false;

    auto clientToUV = [&](int& outX, int& outY) -> bool {
        RECT cr = {};
        if (!GetClientRect(hwnd, &cr) || cr.right <= 0 || cr.bottom <= 0) return false;
        float px = (float)(short)LOWORD(lParam);
        float py = (float)(short)HIWORD(lParam);
        POINT pt = {};
        if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) &&
            pt.x >= 0 && pt.x <= cr.right && pt.y >= 0 && pt.y <= cr.bottom) {
            px = (float)pt.x;
            py = (float)pt.y;
        }
        float u = px / (float)cr.right;
        float v = py / (float)cr.bottom;
        float u0, v0, u1, v1;
        { std::lock_guard<std::mutex> lk(g_mu); u0 = g_vpU0; v0 = g_vpV0; u1 = g_vpU1; v1 = g_vpV1; }
        outX = (int)((u - u0) / (u1 - u0) * (float)W);
        outY = (int)((v - v0) / (v1 - v0) * (float)H);
        return true;
    };

    switch (msg) {
    case WM_SETCURSOR:
        SetCursor(nullptr);
        return true;
    case WM_INPUT:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_KEYUP:
        return true;
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        return false;
    case WM_MOUSEMOVE: {
        RECT cr = {};
        if (GetClientRect(hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
            float u = (float)(short)LOWORD(lParam) / (float)cr.right;
            float v = (float)(short)HIWORD(lParam) / (float)cr.bottom;
            ServerBrowserPointer(u, v, (wParam & MK_LBUTTON) != 0, 0.0f, true, false);
        }
        return true;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        int cx = 0, cy = 0;
        if (clientToUV(cx, cy)) {
            std::lock_guard<std::mutex> lk(g_mu);
            const DWORD now = GetTickCount();
            g_ptrActive = true; g_drawCursor = false; g_ptrX = cx; g_ptrY = cy; g_ptrDown = true;
            if (msg == WM_LBUTTONDBLCLK || (now - g_sbLastPollClickTick) >= 120u) {
                g_sbLastWmClickTick = now;
                HandleClickLocked(cx, cy, msg == WM_LBUTTONDBLCLK);
            }
        }
        return true;
    }
    case WM_LBUTTONUP: {
        std::lock_guard<std::mutex> lk(g_mu);
        g_ptrDown = false;
        g_scrollDragging = false;
        return true;
    }
    case WM_MOUSEWHEEL: {
        short delta = GET_WHEEL_DELTA_WPARAM(wParam);
        std::lock_guard<std::mutex> lk(g_mu);
        NetUiState st = GetEffectiveState();
        int counts[4] = {};
        auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
        int maxScroll = std::max(0, (int)rows.size() - kVisRows);
        g_scroll = std::max(0, std::min(maxScroll, g_scroll + (delta > 0 ? -1 : 1)));
        return true;
    }
    case WM_KEYDOWN: {
        if (wParam == VK_F9) return false;
        std::lock_guard<std::mutex> lk(g_mu);
        const DWORD now = GetTickCount();
        EnsureIpInitLocked();
        NetUiState st = GetEffectiveState();
        int counts[4] = {};
        auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
        ClampSelectionLocked(rows);

        const bool pollDup = (g_sbLastPollKey == wParam && (now - g_sbLastPollKeyTick) < 120u);
        if (g_ipFocused) {
            if (wParam == VK_ESCAPE) {
                if (!pollDup) {
                    g_sbLastWmKey = wParam; g_sbLastWmKeyTick = now;
                    HandleNavKeyLocked(VK_ESCAPE, rows);
                }
                return true;
            }
            if (wParam == VK_BACK && !g_ipText.empty()) { g_ipText.pop_back(); return true; }
            if (wParam == VK_RETURN && !g_ipText.empty()) {
                if (!pollDup) {
                    g_sbLastWmKey = wParam; g_sbLastWmKeyTick = now;
                    g_acts.push_back({ kActDirectJoin, g_ipText, Utf8ToW(g_ipText) });
                }
                return true;
            }
            if (wParam == 'V' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                if (OpenClipboard(hwnd)) {
                    HANDLE hData = GetClipboardData(CF_TEXT);
                    if (const char* s = hData ? (const char*)GlobalLock(hData) : nullptr) {
                        for (; *s && g_ipText.size() < 48; s++)
                            if ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '.' || *s == ':' || *s == '-')
                                g_ipText.push_back(*s);
                        GlobalUnlock(hData);
                    }
                    CloseClipboard();
                }
                return true;
            }
            return true;
        }
        if (!pollDup) {
            g_sbLastWmKey = wParam; g_sbLastWmKeyTick = now;
            HandleNavKeyLocked(wParam, rows);
        }
        return true;
    }
    case WM_CHAR: {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_ipFocused) return true;
        wchar_t ch = (wchar_t)wParam;
        if (ch >= 32 && ch < 127 && g_ipText.size() < 48) {
            char c = (char)ch;
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == ':' || c == '-')
                g_ipText.push_back(c);
        }
        return true;
    }
    default:
        return false;
    }
}

bool ServerBrowserHandleGamepad(XINPUT_GAMEPAD& pad)
{
    if (!g_open.load(std::memory_order_relaxed)) return false;
    const WORD btn = pad.wButtons;
    const WORD pressed = btn & ~g_prevButtons;
    g_prevButtons = btn;

    int stickDir = (pad.sThumbLY > 16000) ? -1 : (pad.sThumbLY < -16000 ? 1 : 0);
    if (btn & XINPUT_GAMEPAD_DPAD_UP) stickDir = -1;
    else if (btn & XINPUT_GAMEPAD_DPAD_DOWN) stickDir = 1;

    DWORD now = GetTickCount();
    int move = 0;
    if (stickDir != 0) {
        if (stickDir != g_prevStickDir) { move = stickDir; g_repNext = now + 320u; }
        else if ((int)(now - g_repNext) >= 0) { move = stickDir; g_repNext = now + 95u; }
    }
    g_prevStickDir = stickDir;

    bool closeBrowser = false;
    if (move != 0 || pressed != 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        NetUiState st = GetEffectiveState();
        int counts[4] = {};
        auto rows = BuildFilteredSortedRows(st, g_cfg.english != 0, g_tab, g_modeFilter, g_sortCol, g_sortAsc, counts);
        ClampSelectionLocked(rows);

        if (move != 0 && !rows.empty()) {
            g_selIdx = std::max(0, std::min((int)rows.size() - 1, g_selIdx + move));
            g_selId = rows[g_selIdx].srv.id;
            EnsureSelVisibleLocked((int)rows.size());
            VRSound(kSndPop);
        }
        if (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) { g_tab = (g_tab + 3) % 4; g_scroll = 0; VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) { g_tab = (g_tab + 1) % 4; g_scroll = 0; VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_Y) { g_modeFilter = (g_modeFilter + 1) % 4; g_scroll = 0; VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_X) { g_acts.push_back({ kActRefresh, "", L"" }); VRSound(kSndBeep); }
        if (pressed & XINPUT_GAMEPAD_A) {
            std::wstring jw; bool jf = false;
            if (NativeUiIsJoinPending(jw, jf) && !jf) { g_acts.push_back({ kActCancelJoin, "", L"" }); VRSound(kSndBeep); }
            else { QueueConnectSelectedLocked(rows); }
        }
        if (pressed & XINPUT_GAMEPAD_B) {
            VRSound(kSndBeep);
            if (g_keypadOpen || g_ipFocused) { g_keypadOpen = false; g_ipFocused = false; }
            else {
                if (g_demo.load(std::memory_order_relaxed)) { g_demo.store(false); }
                else { g_closeReq.store(true); }
                closeBrowser = true;
            }
        }
    }
    if (closeBrowser) ServerBrowserSetOpen(false);

    // Swallow all gamepad inputs so hidden Scaleform playlists never react
    pad.wButtons = 0;
    pad.bLeftTrigger = pad.bRightTrigger = 0;
    pad.sThumbLX = pad.sThumbLY = pad.sThumbRX = pad.sThumbRY = 0;
    return true;
}

bool ServerBrowserRenderPixels(std::vector<uint32_t>& outBgra, int& outW, int& outH, bool& outChanged)
{
    outW = W; outH = H; outChanged = false;
    if (!g_open.load(std::memory_order_relaxed)) return false;
    uint64_t h = ComputeRenderHash();
    if (h == g_renderHash && outBgra.size() == (size_t)W * H) return true;
    RenderCanvas(outBgra);
    g_renderHash = h;
    outChanged = true;
    return true;
}

void ServerBrowserSetTab(int tab)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_tab = std::max(0, std::min(3, tab));
    g_scroll = 0;
    g_renderHash = 0;
}

void ServerBrowserSetSort(int col)
{
    std::lock_guard<std::mutex> lk(g_mu);
    col = std::max(0, std::min(5, col));
    if (g_sortCol == col) g_sortAsc = !g_sortAsc;
    else { g_sortCol = col; g_sortAsc = (col != 4); }
    g_renderHash = 0;
}

bool ServerBrowserDumpBmp(const char* path)
{
    if (!path || !*path) return false;
    std::vector<uint32_t> px;
    RenderCanvas(px);
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    const uint32_t rowStride = (W * 3 + 3) & ~3u;
    const uint32_t imgBytes = rowStride * H;
    BITMAPFILEHEADER bfh = {};
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + imgBytes;
    BITMAPINFOHEADER bih = {};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = W;
    bih.biHeight = -H;
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = imgBytes;
    fwrite(&bfh, sizeof(bfh), 1, f);
    fwrite(&bih, sizeof(bih), 1, f);
    std::vector<uint8_t> row(rowStride, 0);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint32_t c = px[(size_t)y * W + x];
            uint32_t a = (c >> 24) & 0xFF;
            uint32_t inv = 255 - a;
            // Composite over dark Cybertron backdrop (12, 18, 26)
            row[x * 3 + 0] = (uint8_t)std::min<uint32_t>(255, (c & 0xFF) + (26 * inv) / 255);
            row[x * 3 + 1] = (uint8_t)std::min<uint32_t>(255, ((c >> 8) & 0xFF) + (18 * inv) / 255);
            row[x * 3 + 2] = (uint8_t)std::min<uint32_t>(255, ((c >> 16) & 0xFF) + (12 * inv) / 255);
        }
        fwrite(row.data(), 1, rowStride, f);
    }
    fclose(f);
    return true;
}

void ServerBrowserToggleKeypad()
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_keypadOpen = !g_keypadOpen;
    g_ipFocused = g_keypadOpen;
}
