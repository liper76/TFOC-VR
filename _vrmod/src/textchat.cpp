// Multiplayer Text Chat (All & Team channels, Lobby + In-Match) + Voice Speaker HUD badge.
#include "common.h"
#include "textchat.h"
#include "net.h"
#include "voice.h"
#include <windows.h>
#include <atomic>
#include <mutex>
#include <deque>
#include <string>
#include <vector>
#include <algorithm>
#include <string.h>

namespace {

constexpr int kChatW = 640;
constexpr int kChatH = 240;
constexpr DWORD kChatFadeMs = 8500;

struct ChatMsg {
    DWORD tick;
    std::wstring sender;
    std::wstring text;
    bool teamOnly;
    bool isSystem;
};

std::mutex g_chatMu;
std::deque<ChatMsg> g_msgs;
std::atomic<uint16_t> g_chatSeq{ 0 };
bool g_dirty = true;
DWORD g_lastDrawMs = 0;

HBITMAP g_dib = nullptr;
HDC     g_hdc = nullptr;
uint32_t* g_bits = nullptr;
HFONT   g_font = nullptr;
HFONT   g_fontBold = nullptr;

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
    bi.bmiHeader.biWidth = kChatW;
    bi.bmiHeader.biHeight = -kChatH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    if (!g_dib) g_dib = CreateDIBSection(g_hdc, &bi, DIB_RGB_COLORS, (void**)&g_bits, nullptr, 0);
    if (!g_dib || !g_bits) return;
    SelectObject(g_hdc, g_dib);
    SetBkMode(g_hdc, TRANSPARENT);
    if (!g_font)     g_font     = CreateFontW(20, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!g_fontBold) g_fontBold = CreateFontW(20, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

void FillRectC(int x, int y, int w, int h, uint32_t bgra)
{
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(kChatW, x + w), y1 = std::min(kChatH, y + h);
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = g_bits + py * kChatW;
        for (int px = x0; px < x1; ++px) row[px] = bgra;
    }
}

void DrawLine(const std::wstring& s, int x, int y, int w, int h, HFONT font, COLORREF rgb)
{
    SelectObject(g_hdc, font);
    SetTextColor(g_hdc, rgb);
    RECT rc = { x, y, x + w, y + h };
    DrawTextW(g_hdc, s.c_str(), (int)s.size(), &rc, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(kChatW, x + w), y1 = std::min(kChatH, y + h);
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = g_bits + py * kChatW;
        for (int px = x0; px < x1; ++px) row[px] |= 0xFF000000u;
    }
}

} // namespace

void TextChatInit()
{
}

void TextChatSendLocal(const std::string& utf8Text, bool teamOnly)
{
    if (utf8Text.empty()) return;
    std::string myName = NetGetPlayerName();
    if (myName.empty()) myName = "Player";

    float hp[3], hr[3]; int teamId = 255; bool inLobby = false;
    NetGetLocalVoiceContext(hp, hr, teamId, inLobby);

    VrNetTextPkt pkt = {};
    pkt.magic = kVrTextMagic;
    pkt.flags = teamOnly ? 1u : 0u;
    pkt.teamId = (uint8_t)std::max(0, std::min(255, teamId));
    pkt.seq = g_chatSeq.fetch_add(1, std::memory_order_relaxed) + 1u;
    strncpy_s(pkt.senderName, myName.c_str(), _TRUNCATE);
    strncpy_s(pkt.text, utf8Text.c_str(), _TRUNCATE);
    NetQueueTextPkt(pkt);

    {
        std::lock_guard<std::mutex> lk(g_chatMu);
        g_msgs.push_back({ GetTickCount(), U8ToW(myName), U8ToW(utf8Text), teamOnly, false });
        while (g_msgs.size() > 32) g_msgs.pop_front();
        g_dirty = true;
    }
    Log("chat: [TX %s] %s: %s", teamOnly ? "TEAM" : "ALL", myName.c_str(), utf8Text.c_str());
}

void TextChatPushSystem(const std::string& utf8Text)
{
    if (utf8Text.empty()) return;
    std::lock_guard<std::mutex> lk(g_chatMu);
    g_msgs.push_back({ GetTickCount(), L"", U8ToW(utf8Text), false, true });
    while (g_msgs.size() > 32) g_msgs.pop_front();
    g_dirty = true;
}

void TextChatOnRemotePacket(const VrNetTextPkt& pkt)
{
    bool teamOnly = (pkt.flags & 1u) != 0;
    if (teamOnly) {
        float hp[3], hr[3]; int localTeam = 255; bool inLobby = false;
        NetGetLocalVoiceContext(hp, hr, localTeam, inLobby);
        if (!inLobby && (localTeam == 255 || pkt.teamId != (uint8_t)localTeam)) return;
    }
    std::string nm = pkt.senderName[0] ? std::string(pkt.senderName) : NetLookupPeerName(pkt.senderId);
    {
        std::lock_guard<std::mutex> lk(g_chatMu);
        g_msgs.push_back({ GetTickCount(), U8ToW(nm), U8ToW(pkt.text), teamOnly, false });
        while (g_msgs.size() > 32) g_msgs.pop_front();
        g_dirty = true;
    }
    Log("chat: [RX %s] %s: %s", teamOnly ? "TEAM" : "ALL", nm.c_str(), pkt.text);
}

const uint32_t* TextChatPixels(int& outW, int& outH, bool& outDirty, bool forceVisible)
{
    if (!NetIsMultiplayerSession()) {
        std::lock_guard<std::mutex> lk(g_chatMu);
        if (!g_msgs.empty()) { g_msgs.clear(); g_dirty = true; }
        outW = kChatW; outH = kChatH; outDirty = false;
        return nullptr;
    }
    DWORD now = GetTickCount();
    auto speakers = VoiceGetActiveSpeakers();
    bool localRadio = NetIsMultiplayerSession() && VoiceIsRadioPtt() && g_cfg.voiceEnabled && !g_cfg.voiceMuted;

    std::lock_guard<std::mutex> lk(g_chatMu);
    std::vector<const ChatMsg*> vis;
    for (int i = (int)g_msgs.size() - 1; i >= 0 && (int)vis.size() < 6; --i) {
        if (forceVisible || (now - g_msgs[i].tick) < kChatFadeMs) {
            vis.push_back(&g_msgs[i]);
        }
    }
    if (vis.empty() && speakers.empty() && !localRadio) {
        outW = kChatW; outH = kChatH; outDirty = false;
        return nullptr;
    }
    std::reverse(vis.begin(), vis.end());

    outW = kChatW; outH = kChatH;
    bool needDraw = g_dirty || !g_bits || (now - g_lastDrawMs > 250);
    outDirty = needDraw;
    if (!needDraw) return g_bits;

    EnsureGdi();
    if (!g_hdc || !g_dib || !g_bits) { outDirty = false; return nullptr; }
    memset(g_bits, 0, (size_t)kChatW * (size_t)kChatH * 4u);

    int y = 6;
    // Top bar: active voice speakers / local chest radio TX indicator
    if (localRadio || !speakers.empty()) {
        std::wstring sLine;
        if (localRadio) sLine += L"[\x0420\x0410\x0426\x0418\x042F TX] ";
        for (size_t i = 0; i < speakers.size() && i < 3; ++i) {
            if (!sLine.empty()) sLine += L"  ";
            sLine += speakers[i].isRadio ? L"[\x0420\x0410\x0426\x0418\x042F] " : L"[\x0420\x042F\x0414\x041E\x041C] ";
            sLine += U8ToW(speakers[i].name);
        }
        FillRectC(4, y, kChatW - 8, 28, localRadio ? 0xD84A2E0Au : 0xCC0A2638u);
        DrawLine(sLine, 12, y, kChatW - 24, 28, g_fontBold, localRadio ? RGB(255, 220, 120) : RGB(120, 240, 255));
        y += 32;
    }

    // Chat messages
    if (!vis.empty()) {
        int boxH = (int)vis.size() * 28 + 10;
        FillRectC(4, y, kChatW - 8, boxH, 0xB807131Eu);
        // Subtle cyan left accent bar
        FillRectC(4, y, 4, boxH, 0xFF28C8F0u);
        y += 5;
        for (const ChatMsg* m : vis) {
            std::wstring line;
            COLORREF col = RGB(230, 245, 255);
            if (m->isSystem) {
                line = L"* " + m->text;
                col = RGB(140, 220, 255);
            } else {
                if (m->teamOnly) {
                    line = L"[\x041A\x041E\x041C\x0410\x041D\x0414\x0410] ";
                    col = RGB(255, 215, 110);
                }
                line += m->sender + L": " + m->text;
            }
            DrawLine(line, 14, y, kChatW - 24, 26, g_font, col);
            y += 28;
        }
    }

    g_dirty = false;
    g_lastDrawMs = now;
    return g_bits;
}

void TextChatDebugCmd(const char* args)
{
    if (!args || !*args) return;
    if (!_strnicmp(args, "team ", 5)) {
        TextChatSendLocal(args + 5, true);
    } else {
        TextChatSendLocal(args, false);
    }
}
