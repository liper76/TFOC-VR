// VR Virtual Keyboard (EN QWERTY + RU YCUKEN) for Nickname entry & Text Chat.
#include "common.h"
#include "vrkeyboard.h"
#include "net.h"
#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <algorithm>
#include <string.h>

// Forward hook for Milestone 3 Text Chat submission (weak/stubbed until textchat.cpp links or provided by net.cpp)
void NetOnChatSubmitted(const std::string& utf8Text, bool teamOnly);
void VRHapticEx(int hand, float amp, float durSec, float freqHz);
static bool NetUiUseEnglish() { return g_cfg.english != 0; }

namespace {

constexpr int kKbW = 1024;
constexpr int kKbH = 460;

struct KeyRect {
    int x, y, w, h;
    std::wstring label;
    std::wstring insert; // empty for special keys
    int special;         // 0=normal, 1=bksp, 2=shift, 3=lang, 4=space, 5=clear, 6=ok, 7=cancel, 8=steam, 9=teamToggle
};

std::mutex g_kbMu;
std::atomic<int> g_mode{ kKbNone };
bool g_mandatory = false;
bool g_teamOnly = false;
bool g_ruLayout = true;
bool g_shift = false;
std::wstring g_text;
std::vector<KeyRect> g_keys;
int g_hoverIdx = -1;
bool g_prevPressed = false;
bool g_dirty = true;
bool g_layoutDirty = true;

// GDI offscreen DIB for crisp Unicode Cyrillic + Latin rendering
HBITMAP g_dib = nullptr;
HDC     g_hdc = nullptr;
uint32_t* g_bits = nullptr;
HFONT   g_fontTitle = nullptr;
HFONT   g_fontInput = nullptr;
HFONT   g_fontKey = nullptr;
HFONT   g_fontSmall = nullptr;

std::string WToU8(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring U8ToW(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

void EnsureGdi()
{
    if (g_hdc && g_dib && g_bits) return;
    if (!g_hdc) {
        HDC scr = GetDC(nullptr);
        g_hdc = CreateCompatibleDC(scr);
        ReleaseDC(nullptr, scr);
    }
    if (!g_hdc) return;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = kKbW;
    bi.bmiHeader.biHeight = -kKbH; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    if (!g_dib) g_dib = CreateDIBSection(g_hdc, &bi, DIB_RGB_COLORS, (void**)&g_bits, nullptr, 0);
    if (!g_dib || !g_bits) return;
    SelectObject(g_hdc, g_dib);
    SetBkMode(g_hdc, TRANSPARENT);
    if (!g_fontTitle) g_fontTitle = CreateFontW(24, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_fontInput) g_fontInput = CreateFontW(28, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_fontKey)   g_fontKey   = CreateFontW(24, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_fontSmall) g_fontSmall = CreateFontW(18, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

void RebuildLayout()
{
    g_keys.clear();
    const bool ru = g_ruLayout;
    const bool sh = g_shift;
    const int mode = g_mode.load(std::memory_order_relaxed);

    // Row 0: digits
    const wchar_t* r0 = sh ? L"!@#$%^&*()_+" : L"1234567890-_";
    // Rows 1..3: RU YCUKEN or EN QWERTY
    const wchar_t* r1 = ru ? (sh ? L"\x0419\x0426\x0423\x041A\x0415\x041D\x0413\x0428\x0429\x0417\x0425\x042A"
                                 : L"\x0439\x0446\x0443\x043A\x0435\x043D\x0433\x0448\x0449\x0437\x0445\x044A")
                           : (sh ? L"QWERTYUIOP[]" : L"qwertyuiop[]");
    const wchar_t* r2 = ru ? (sh ? L"\x0424\x042B\x0412\x0410\x041F\x0420\x041E\x041B\x0414\x0416\x042D"
                                 : L"\x0444\x044B\x0432\x0430\x043F\x0440\x043E\x043B\x0434\x0436\x044D")
                           : (sh ? L"ASDFGHJKL;'" : L"asdfghjkl;'");
    const wchar_t* r3 = ru ? (sh ? L"\x042F\x0427\x0421\x041C\x0418\x0422\x042C\x0411\x042E."
                                 : L"\x044F\x0447\x0441\x043C\x0438\x0442\x044C\x0431\x044E.")
                           : (sh ? L"ZXCVBNM,.?" : L"zxcvbnm,./");

    auto addRow = [&](const wchar_t* chars, int y, int startX, int keyW, int keyH, int gap) {
        int x = startX;
        for (const wchar_t* p = chars; *p; ++p) {
            std::wstring s(1, *p);
            g_keys.push_back({ x, y, keyW, keyH, s, s, 0 });
            x += keyW + gap;
        }
    };

    const int gap = 7;
    const int kh = 54;
    // Row 0: 12 keys + Backspace
    addRow(r0, 128, 22, 68, kh, gap);
    g_keys.push_back({ 22 + 12 * (68 + gap), 128, 86, kh, L"<-", L"", 1 });

    // Row 1: 12 keys
    addRow(r1, 190, 22, 76, kh, gap);

    // Row 2: 11 keys centered
    addRow(r2, 252, 56, 76, kh, gap);

    // Row 3: Shift + 10 keys + Clear
    g_keys.push_back({ 22, 314, 96, kh, sh ? L"SHIFT*" : L"SHIFT", L"", 2 });
    addRow(r3, 314, 126, 72, kh, gap);
    g_keys.push_back({ 126 + 10 * (72 + gap), 314, 88, kh, L"CLR", L"", 5 });

    // Row 4: RU/EN, optional Steam/Team toggle, Space, Cancel, OK
    const bool enUi = NetUiUseEnglish();
    g_keys.push_back({ 22, 378, 108, 60, ru ? L"RU / EN" : L"EN / RU", L"", 3 });
    if (mode == kKbChat) {
        g_keys.push_back({ 138, 378, 140, 60,
            g_teamOnly ? (enUi ? L"TEAM" : L"\x041A\x041E\x041C\x0410\x041D\x0414\x0410")
                       : (enUi ? L"ALL"  : L"\x0412\x0421\x0415\x041C"), L"", 9 });
        g_keys.push_back({ 286, 378, 370, 60, L"SPACE", L" ", 4 });
    } else {
        NetUiState st = NetGetUiState();
        if (!st.steamName.empty()) {
            g_keys.push_back({ 138, 378, 140, 60, L"STEAM", L"", 8 });
            g_keys.push_back({ 286, 378, 370, 60, L"SPACE", L" ", 4 });
        } else {
            g_keys.push_back({ 138, 378, 518, 60, L"SPACE", L" ", 4 });
        }
    }
    if (!g_mandatory) {
        g_keys.push_back({ 664, 378, 150, 60, enUi ? L"CANCEL" : L"\x041E\x0422\x041C\x0415\x041D\x0410", L"", 7 });
    }
    g_keys.push_back({ g_mandatory ? 664 : 822, 378, g_mandatory ? 338 : 180, 60,
                       mode == kKbChat ? (enUi ? L"SEND" : L"\x041E\x0422\x041F\x0420\x0410\x0412\x0418\x0422\x042C") : L"OK", L"", 6 });

    g_layoutDirty = false;
}

void FillRectColor(int x, int y, int w, int h, uint32_t bgra)
{
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(kKbW, x + w), y1 = std::min(kKbH, y + h);
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = g_bits + py * kKbW;
        for (int px = x0; px < x1; ++px) row[px] = bgra;
    }
}

void StrokeRect(int x, int y, int w, int h, uint32_t bgra, int t = 2)
{
    FillRectColor(x, y, w, t, bgra);
    FillRectColor(x, y + h - t, w, t, bgra);
    FillRectColor(x, y, t, h, bgra);
    FillRectColor(x + w - t, y, t, h, bgra);
}

void DrawTextBox(const std::wstring& s, int x, int y, int w, int h, HFONT font, COLORREF rgb, UINT fmt)
{
    SelectObject(g_hdc, font);
    SetTextColor(g_hdc, rgb);
    RECT rc = { x, y, x + w, y + h };
    DrawTextW(g_hdc, s.c_str(), (int)s.size(), &rc, fmt | DT_SINGLELINE | DT_VCENTER);
    // Fix GDI zeroing alpha channel on drawn glyphs
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(kKbW, x + w), y1 = std::min(kKbH, y + h);
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = g_bits + py * kKbW;
        for (int px = x0; px < x1; ++px) row[px] |= 0xFF000000u;
    }
}

void Redraw()
{
    EnsureGdi();
    if (!g_hdc || !g_dib || !g_bits) return;
    if (g_layoutDirty) RebuildLayout();
    const int mode = g_mode.load(std::memory_order_relaxed);
    const bool en = NetUiUseEnglish();

    // Dark translucent Cybertronian Teletraan-1 panel background
    FillRectColor(0, 0, kKbW, kKbH, 0xEC091522u);
    StrokeRect(0, 0, kKbW, kKbH, 0xFF28B8E8u, 3);
    FillRectColor(3, 3, kKbW - 6, 46, 0xF5102840u);

    // Title
    std::wstring title;
    if (mode == kKbNickname) {
        title = en ? L"ENTER PLAYER NICKNAME (Steam / Offline)" : L"\x0412\x0412\x0415\x0414\x0418\x0422\x0415 \x041D\x0418\x041A\x041D\x0415\x0419\x041C \x0418\x0413\x0420\x041E\x041A\x0410";
    } else {
        title = g_teamOnly
            ? (en ? L"TEAM CHAT" : L"\x0427\x0410\x0422 (\x041A\x041E\x041C\x0410\x041D\x0414\x0415)")
            : (en ? L"ALL CHAT"  : L"\x0427\x0410\x0422 (\x0412\x0421\x0415\x041C)");
    }
    DrawTextBox(title, 20, 6, kKbW - 40, 40, g_fontTitle, RGB(120, 230, 255), DT_LEFT);

    // Input box
    FillRectColor(22, 60, kKbW - 44, 54, 0xFF050D16u);
    StrokeRect(22, 60, kKbW - 44, 54, 0xFF42D4FFu, 2);
    std::wstring disp = g_text + L"_";
    DrawTextBox(disp, 34, 62, kKbW - 68, 50, g_fontInput, RGB(255, 245, 210), DT_LEFT);

    // Keys
    for (int i = 0; i < (int)g_keys.size(); ++i) {
        const KeyRect& k = g_keys[i];
        const bool hov = (i == g_hoverIdx);
        uint32_t bg = 0xFF132638u;
        uint32_t bd = 0xFF2A7FA8u;
        COLORREF fg = RGB(225, 245, 255);
        if (k.special == 6) { bg = 0xFF194B38u; bd = 0xFF3EF0A0u; fg = RGB(220, 255, 235); }
        else if (k.special == 7) { bg = 0xFF441B1Eu; bd = 0xFFE85A5Au; }
        else if (k.special == 9 && g_teamOnly) { bg = 0xFF4B3712u; bd = 0xFFFFB838u; fg = RGB(255, 230, 150); }
        else if (k.special == 2 && g_shift) { bg = 0xFF204868u; bd = 0xFF60E0FFu; }
        if (hov) { bg = 0xFF24658Au; bd = 0xFFFFD050u; fg = RGB(255, 255, 255); }
        FillRectColor(k.x, k.y, k.w, k.h, bg);
        StrokeRect(k.x, k.y, k.w, k.h, bd, hov ? 3 : 2);
        DrawTextBox(k.label, k.x + 2, k.y + 2, k.w - 4, k.h - 4,
                    k.label.size() > 3 ? g_fontSmall : g_fontKey, fg, DT_CENTER);
    }
    g_dirty = false;
}

void SubmitLocked()
{
    const int mode = g_mode.load(std::memory_order_relaxed);
    std::string u8 = WToU8(g_text);
    // Trim leading/trailing spaces
    while (!u8.empty() && u8.front() == ' ') u8.erase(u8.begin());
    while (!u8.empty() && u8.back() == ' ') u8.pop_back();
    if (mode == kKbNickname) {
        if (u8.empty()) return; // don't accept empty nickname
        NetSetPlayerName(u8, true);
        g_mode.store(kKbNone, std::memory_order_release);
        g_mandatory = false;
    } else if (mode == kKbChat) {
        if (!u8.empty()) NetOnChatSubmitted(u8, g_teamOnly);
        g_mode.store(kKbNone, std::memory_order_release);
    }
    g_dirty = true;
}

void ActivateKeyLocked(const KeyRect& k)
{
    const int mode = g_mode.load(std::memory_order_relaxed);
    const size_t maxLen = (mode == kKbNickname) ? 24 : 140;
    switch (k.special) {
        case 0:
        case 4:
            if (g_text.size() < maxLen) g_text += k.insert;
            if (g_shift && k.special == 0) { g_shift = false; g_layoutDirty = true; }
            break;
        case 1: // backspace
            if (!g_text.empty()) g_text.pop_back();
            break;
        case 2: // shift
            g_shift = !g_shift;
            g_layoutDirty = true;
            break;
        case 3: // RU/EN
            g_ruLayout = !g_ruLayout;
            g_layoutDirty = true;
            break;
        case 5: // clear
            g_text.clear();
            break;
        case 6: // OK / Send
            SubmitLocked();
            break;
        case 7: // Cancel
            if (!g_mandatory) g_mode.store(kKbNone, std::memory_order_release);
            break;
        case 8: // Use Steam nickname
            {
                NetUiState st = NetGetUiState();
                if (!st.steamName.empty()) {
                    NetSetPlayerName(st.steamName, false);
                    g_mode.store(kKbNone, std::memory_order_release);
                    g_mandatory = false;
                }
            }
            break;
        case 9: // All / Team toggle
            g_teamOnly = !g_teamOnly;
            g_layoutDirty = true;
            break;
    }
    g_dirty = true;
}

} // namespace

void VrKeyboardOpenNickname(bool mandatory)
{
    std::lock_guard<std::mutex> lk(g_kbMu);
    g_mandatory = mandatory;
    g_text = U8ToW(NetGetPlayerName());
    if (g_text.size() > 24) g_text.resize(24);
    g_ruLayout = !NetUiUseEnglish();
    g_shift = false;
    g_hoverIdx = -1;
    g_prevPressed = true; // require fresh press
    g_mode.store(kKbNickname, std::memory_order_release);
    g_layoutDirty = true;
    g_dirty = true;
    Log("vrkb: opened nickname prompt (mandatory=%d, cur='%s')", (int)mandatory, NetGetPlayerName().c_str());
}

void VrKeyboardOpenChat(bool teamOnly)
{
    std::lock_guard<std::mutex> lk(g_kbMu);
    g_mandatory = false;
    g_teamOnly = teamOnly;
    g_text.clear();
    g_ruLayout = !NetUiUseEnglish();
    g_shift = false;
    g_hoverIdx = -1;
    g_prevPressed = true;
    g_mode.store(kKbChat, std::memory_order_release);
    g_layoutDirty = true;
    g_dirty = true;
    Log("vrkb: opened chat keyboard (team=%d)", (int)teamOnly);
}

void VrKeyboardClose()
{
    std::lock_guard<std::mutex> lk(g_kbMu);
    g_mode.store(kKbNone, std::memory_order_release);
    g_mandatory = false;
    g_dirty = true;
}

bool VrKeyboardIsOpen() { return g_mode.load(std::memory_order_acquire) != kKbNone; }
VrKbMode VrKeyboardMode() { return (VrKbMode)g_mode.load(std::memory_order_acquire); }
bool VrKeyboardChatTeamOnly() { std::lock_guard<std::mutex> lk(g_kbMu); return g_teamOnly; }
void VrKeyboardSetChatTeamOnly(bool teamOnly)
{
    std::lock_guard<std::mutex> lk(g_kbMu);
    if (g_teamOnly != teamOnly) { g_teamOnly = teamOnly; g_layoutDirty = true; g_dirty = true; }
}

bool VrKeyboardPointer(float u, float v, bool valid, bool pressed)
{
    if (!VrKeyboardIsOpen()) return false;
    std::lock_guard<std::mutex> lk(g_kbMu);
    if (g_layoutDirty) RebuildLayout();
    int newHov = -1;
    if (valid && u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
        int px = (int)(u * kKbW);
        int py = (int)(v * kKbH);
        for (int i = 0; i < (int)g_keys.size(); ++i) {
            const KeyRect& k = g_keys[i];
            if (px >= k.x && px < k.x + k.w && py >= k.y && py < k.y + k.h) {
                newHov = i;
                break;
            }
        }
    }
    if (newHov != g_hoverIdx) {
        g_hoverIdx = newHov;
        g_dirty = true;
    }
    if (pressed && !g_prevPressed && g_hoverIdx >= 0 && g_hoverIdx < (int)g_keys.size()) {
        VRHapticEx(0, 0.20f, 0.018f, 240.0f);
        VRHapticEx(1, 0.20f, 0.018f, 240.0f);
        ActivateKeyLocked(g_keys[g_hoverIdx]);
    }
    g_prevPressed = pressed;
    return valid && u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f;
}

bool VrKeyboardHandleChar(wchar_t ch)
{
    if (!VrKeyboardIsOpen()) return false;
    std::lock_guard<std::mutex> lk(g_kbMu);
    if (ch < 32) return true; // control chars handled in KeyDown
    const int mode = g_mode.load(std::memory_order_relaxed);
    const size_t maxLen = (mode == kKbNickname) ? 24 : 140;
    if (g_text.size() < maxLen) {
        g_text.push_back(ch);
        g_dirty = true;
    }
    return true;
}

bool VrKeyboardHandleKeyDown(uint32_t vk, bool ctrlDown)
{
    if (!VrKeyboardIsOpen()) return false;
    std::lock_guard<std::mutex> lk(g_kbMu);
    if (vk == VK_BACK) {
        if (!g_text.empty()) { g_text.pop_back(); g_dirty = true; }
        return true;
    }
    if (vk == VK_RETURN) {
        SubmitLocked();
        return true;
    }
    if (vk == VK_ESCAPE) {
        if (!g_mandatory) { g_mode.store(kKbNone, std::memory_order_release); g_dirty = true; }
        return true;
    }
    if (ctrlDown && vk == 'V') {
        if (OpenClipboard(nullptr)) {
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (h) {
                const wchar_t* p = (const wchar_t*)GlobalLock(h);
                if (p) {
                    const size_t maxLen = (g_mode.load() == kKbNickname) ? 24 : 140;
                    for (; *p && g_text.size() < maxLen; ++p)
                        if (*p >= 32) g_text.push_back(*p);
                    GlobalUnlock(h);
                    g_dirty = true;
                }
            }
            CloseClipboard();
        }
        return true;
    }
    return true;
}

const uint32_t* VrKeyboardPixels(int& outW, int& outH, bool& outDirty)
{
    std::lock_guard<std::mutex> lk(g_kbMu);
    outW = kKbW;
    outH = kKbH;
    outDirty = g_dirty || g_layoutDirty || !g_bits;
    if (outDirty) Redraw();
    return g_bits;
}

void VrKeyboardDebugCmd(const char* args)
{
    if (!args || !*args) return;
    if (!_stricmp(args, "open nick")) { VrKeyboardOpenNickname(false); return; }
    if (!_stricmp(args, "open nickreq")) { VrKeyboardOpenNickname(true); return; }
    if (!_stricmp(args, "open chat")) { VrKeyboardOpenChat(false); return; }
    if (!_stricmp(args, "submit")) { std::lock_guard<std::mutex> lk(g_kbMu); SubmitLocked(); return; }
    if (!_stricmp(args, "cancel")) { VrKeyboardClose(); return; }
    if (!_stricmp(args, "lang")) { std::lock_guard<std::mutex> lk(g_kbMu); g_ruLayout = !g_ruLayout; g_layoutDirty = true; g_dirty = true; return; }
    if (!_strnicmp(args, "type ", 5)) {
        std::lock_guard<std::mutex> lk(g_kbMu);
        std::wstring w = U8ToW(args + 5);
        const size_t maxLen = (g_mode.load() == kKbNickname) ? 24 : 140;
        g_text = w.substr(0, maxLen);
        g_dirty = true;
        Log("vrkb: typed '%s'", args + 5);
        return;
    }
}
