#include "wristhud.h"
#include "common.h"
#include <algorithm>
#include <math.h>
#include <string.h>

namespace {

inline float Clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

float SdCircle(float x, float y, float cx, float cy, float r)
{
    return hypotf(x - cx, y - cy) - r;
}

float SdSeg(float x, float y, float ax, float ay, float bx, float by, float w)
{
    float px = x - ax, py = y - ay, dx = bx - ax, dy = by - ay;
    float d2 = dx * dx + dy * dy;
    float h = d2 > 1e-6f ? (px * dx + py * dy) / d2 : 0.0f;
    h = h < 0.0f ? 0.0f : h > 1.0f ? 1.0f : h;
    return hypotf(px - dx * h, py - dy * h) - w;
}

float SdBox(float x, float y, float cx, float cy, float hx, float hy, float r)
{
    float qx = fabsf(x - cx) - hx + r;
    float qy = fabsf(y - cy) - hy + r;
    return hypotf(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
}

float SdHex(float x, float y, float r, bool pointy)
{
    if (pointy) std::swap(x, y);
    const float kx = -0.866025404f, ky = 0.5f, kz = 0.577350269f;
    x = fabsf(x);
    y = fabsf(y);
    float d = 2.0f * std::min(kx * x + ky * y, 0.0f);
    x -= d * kx;
    y -= d * ky;
    x -= std::max(-kz * r, std::min(x, kz * r));
    y -= r;
    return hypotf(x, y) * (y < 0.0f ? -1.0f : 1.0f);
}

struct WristTheme {
    float r, g, b;   // 0..1 primary accent color
};

WristTheme ActionTheme(WristAction act)
{
    switch (act) {
    case kWristActTechOff: return { 1.00f, 0.72f, 0.28f };   // Warm Cybertronian amber accent
    case kWristActTechDef: return { 0.34f, 0.86f, 1.00f };   // Arkham holographic ice-cyan
    default:               return { 0.34f, 0.86f, 1.00f };
    }
}

uint32_t PackPremul(float r255, float g255, float b255, float a01, bool rgba)
{
    auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)(v + 0.5f); };
    uint32_t R = cl(r255 * a01), G = cl(g255 * a01), B = cl(b255 * a01), A = cl(255.0f * a01);
    return (rgba ? (R | (G << 8) | (B << 16)) : (B | (G << 8) | (R << 16))) | (A << 24);
}

void BlendOverPixel(uint32_t& dst, bool rgba, float ir255, float ig255, float ib255, float ia01)
{
    ia01 = Clamp01(ia01);
    if (ia01 < 0.005f) return;
    float da = ((dst >> 24) & 255) / 255.0f;
    float dr = (float)(rgba ? (dst & 255) : ((dst >> 16) & 255));
    float dg = (float)((dst >> 8) & 255);
    float db = (float)(rgba ? ((dst >> 16) & 255) : (dst & 255));
    float outA = ia01 + da * (1.0f - ia01);
    float outR = ir255 * ia01 + dr * (1.0f - ia01);
    float outG = ig255 * ia01 + dg * (1.0f - ia01);
    float outB = ib255 * ia01 + db * (1.0f - ia01);
    auto cl = [](float v) -> uint32_t { return v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)(v + 0.5f); };
    dst = (rgba ? (cl(outR) | (cl(outG) << 8) | (cl(outB) << 16))
                : (cl(outB) | (cl(outG) << 8) | (cl(outR) << 16))) | (cl(outA * 255.0f) << 24);
}

void BlitHoloIcon(std::vector<uint32_t>& px, int W, int H, bool rgba,
                  WristAction act, int techKind, int cx, int cy, int iconBox, bool hov, float alphaMul,
                  const std::vector<uint32_t> (&iconPx)[2], const int iconS[2])
{
    const int ix0 = cx - iconBox / 2, iy0 = cy - iconBox / 2;
    const int gameSlot = (act == kWristActTechOff) ? 0 : 1;
    const bool hasGameIcon = (iconS[gameSlot] > 0 &&
                              iconPx[gameSlot].size() == (size_t)iconS[gameSlot] * (size_t)iconS[gameSlot]);
    const WristTheme th = ActionTheme(act);

    if (hasGameIcon) {
        const int S = iconS[gameSlot];
        const auto& ipx = iconPx[gameSlot];
        int minX = S, maxX = -1, minY = S, maxY = -1;
        for (int y = 0; y < S; y++)
            for (int x = 0; x < S; x++)
                if (((ipx[(size_t)y * S + x] >> 24) & 255) > 18) {
                    if (x < minX) minX = x; if (x > maxX) maxX = x;
                    if (y < minY) minY = y; if (y > maxY) maxY = y;
                }
        if (maxX <= minX || maxY <= minY) { minX = 0; maxX = S - 1; minY = 0; maxY = S - 1; }
        const int bw = maxX - minX + 1, bh = maxY - minY + 1;
        const int bsz = std::max(bw, bh);
        const float u0 = (minX + maxX + 1) * 0.5f - bsz * 0.5f;
        const float v0 = (minY + maxY + 1) * 0.5f - bsz * 0.5f;

        auto sample = [&](float fx, float fy, float& or_, float& og_, float& ob_, float& oa_) {
            int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
            float tx = fx - x0, ty = fy - y0;
            auto at = [&](int x, int y, float w) {
                if (x < 0 || x >= S || y < 0 || y >= S) return;
                uint32_t c = ipx[(size_t)y * S + x];
                float a = ((c >> 24) & 255) / 255.0f;
                or_ += (float)(c & 255) * a * w;
                og_ += (float)((c >> 8) & 255) * a * w;
                ob_ += (float)((c >> 16) & 255) * a * w;
                oa_ += a * w;
            };
            or_ = og_ = ob_ = oa_ = 0.0f;
            at(x0, y0, (1.0f - tx) * (1.0f - ty));
            at(x0 + 1, y0, tx * (1.0f - ty));
            at(x0, y0 + 1, (1.0f - tx) * ty);
            at(x0 + 1, y0 + 1, tx * ty);
        };

        for (int dy = 0; dy < iconBox; dy++) {
            int py = iy0 + dy;
            if (py < 0 || py >= H) continue;
            float fy = v0 + ((dy + 0.5f) / iconBox) * bsz - 0.5f;
            for (int dx = 0; dx < iconBox; dx++) {
                int pxX = ix0 + dx;
                if (pxX < 0 || pxX >= W) continue;
                float fx = u0 + ((dx + 0.5f) / iconBox) * bsz - 0.5f;
                float ir, ig, ib, ia;
                sample(fx, fy, ir, ig, ib, ia);
                if (ia < 0.03f) continue;
                // Authentic original in-game Texture2D colors & shape (subtle brightness lift on hover only)
                float gain = hov ? 1.10f : 1.0f;
                float nr = Clamp01((ir / (255.0f * ia)) * gain);
                float ng = Clamp01((ig / (255.0f * ia)) * gain);
                float nb = Clamp01((ib / (255.0f * ia)) * gain);
                BlendOverPixel(px[(size_t)py * W + pxX], rgba, nr * 255.0f, ng * 255.0f, nb * 255.0f, ia * alphaMul);
            }
        }
        return;
    }
    (void)techKind;
    (void)th;
}

void ScaleAlphaPremul(std::vector<uint32_t>& px, float alphaScale)
{
    if (alphaScale >= 0.995f) return;
    alphaScale = Clamp01(alphaScale);
    const uint32_t q = (uint32_t)(alphaScale * 256.0f + 0.5f);
    for (uint32_t& c : px) {
        if (!c) continue;
        uint32_t c0 = ((c & 255u) * q) >> 8;
        uint32_t c1 = (((c >> 8) & 255u) * q) >> 8;
        uint32_t c2 = (((c >> 16) & 255u) * q) >> 8;
        uint32_t c3 = (((c >> 24) & 255u) * q) >> 8;
        c = c0 | (c1 << 8) | (c2 << 16) | (c3 << 24);
    }
}

void DrawChamferPoly(HDC dc, int x0, int y0, int x1, int y1, int c, COLORREF fill, COLORREF border, int penW)
{
    POINT pts[8] = {
        { x0 + c, y0 }, { x1 - c, y0 }, { x1, y0 + c }, { x1, y1 - c },
        { x1 - c, y1 }, { x0 + c, y1 }, { x0, y1 - c }, { x0, y0 + c }
    };
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pn = penW > 0 ? CreatePen(PS_SOLID, penW, border) : (HPEN)GetStockObject(NULL_PEN);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
    Polygon(dc, pts, 8);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(br);
    if (penW > 0) DeleteObject(pn);
}

void DrawTextAutoFit(HDC dc, const wchar_t* text, const RECT& rc, int maxPx, int minPx, int weight, COLORREF col)
{
    int availW = std::max(10, (int)(rc.right - rc.left));
    HFONT f = nullptr;
    for (int sz = maxPx; sz >= minPx; sz -= 2) {
        HFONT cand = CreateFontW(-sz, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0,
                                 L"Bahnschrift SemiBold Condensed");
        HGDIOBJ prev = SelectObject(dc, cand);
        SIZE ext = {};
        GetTextExtentPoint32W(dc, text, (int)wcslen(text), &ext);
        SelectObject(dc, prev);
        if (ext.cx <= availW || sz == minPx) {
            f = cand;
            break;
        }
        DeleteObject(cand);
    }
    if (!f) return;
    HGDIOBJ oldF = SelectObject(dc, f);
    SetTextColor(dc, col);
    RECT r = rc;
    DrawTextW(dc, text, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, oldF);
    DeleteObject(f);
}

void DrawTextWrapped(HDC dc, const wchar_t* text, const RECT& rc, int maxPx, int minPx, int weight, COLORREF col)
{
    const int availW = std::max(16, (int)(rc.right - rc.left));
    const int availH = std::max(16, (int)(rc.bottom - rc.top));
    HFONT f = nullptr;
    for (int sz = maxPx; sz >= minPx; sz -= 1) {
        HFONT cand = CreateFontW(-sz, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0,
                                 L"Segoe UI");
        HGDIOBJ prev = SelectObject(dc, cand);
        RECT calcR = { 0, 0, availW, availH };
        int h = DrawTextW(dc, text, -1, &calcR, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_CALCRECT);
        SelectObject(dc, prev);
        if (h <= availH || sz == minPx) {
            f = cand;
            break;
        }
        DeleteObject(cand);
    }
    if (!f) return;
    HGDIOBJ oldF = SelectObject(dc, f);
    SetTextColor(dc, col);
    RECT r = rc;
    DrawTextW(dc, text, -1, &r, DT_LEFT | DT_TOP | DT_WORDBREAK);
    SelectObject(dc, oldF);
    DeleteObject(f);
}

bool HasSubstrCI(const char* hay, const char* needle)
{
    if (!hay || !hay[0] || !needle || !needle[0]) return false;
    const size_t nlen = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        if (_strnicmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

void CardTextFor(WristAction act, int techKind, const char* techId, bool en,
                 const wchar_t*& outCat, const wchar_t*& outTitle, const wchar_t*& outDesc)
{
    outCat = (act == kWristActTechOff)
        ? (en ? L"ASSAULT T.E.C.H." : L"\u0411\u041E\u0415\u0412\u041E\u0419 T.E.C.H.")
        : (en ? L"UTILITY T.E.C.H." : L"\u0417\u0410\u0429\u0418\u0422\u041D\u042B\u0419 T.E.C.H.");

    // Exact match against game localization strings (TransGame\Localization\Cooked\PC\Coalesced.RUS / Coalesced.int)
    if (HasSubstrCI(techId, "MinePooper") || HasSubstrCI(techId, "Mine") || techKind == kTechMine) {
        outTitle = en ? L"THERMO MINE PAYLOAD"
                      : L"\u041D\u0410\u0411\u041E\u0420 \u0422\u0415\u0420\u041C\u041E-\u0413\u0420\u0410\u041D\u0410\u0422";
        outDesc  = en ? L"Activates an arsenal of heat seeking mines."
                      : L"\u0410\u043A\u0442\u0438\u0432\u0438\u0440\u0443\u0435\u0442 \u043D\u0430\u0431\u043E\u0440 \u0433\u0440\u0430\u043D\u0430\u0442 \u0441 \u0442\u0435\u043F\u043B\u043E\u0432\u044B\u043C \u043D\u0430\u0432\u0435\u0434\u0435\u043D\u0438\u0435\u043C.";
        return;
    }
    if (HasSubstrCI(techId, "SpawnDrone") || HasSubstrCI(techId, "Drone") || techKind == kTechDrone) {
        outTitle = en ? L"C.L.U.T.C.H."
                      : L"\u0417.\u0410.\u0425.\u0412.\u0410.\u0422.";
        outDesc  = en ? L"Attack drone. The Cybertronian Linked Ultra Tactical Combat Helper dutifully accompanies its user into the heat of battle."
                      : L"\u0411\u043E\u0435\u0432\u043E\u0439 \u0434\u0440\u043E\u043D. \u041A\u0438\u0431\u0435\u0440\u0442\u0440\u043E\u043D\u0441\u043A\u0430\u044F \u0431\u043E\u0435\u0432\u0430\u044F \u0442\u0430\u043A\u0442\u0438\u0447\u0435\u0441\u043A\u0430\u044F \u0443\u043B\u044C\u0442\u0440\u0430\u0441\u0438\u0441\u0442\u0435\u043C\u0430 \u043F\u043E\u0434\u0434\u0435\u0440\u0436\u043A\u0438 \u0441 \u0434\u0438\u0441\u0442\u0430\u043D\u0446\u0438\u043E\u043D\u043D\u044B\u043C \u0443\u043F\u0440\u0430\u0432\u043B\u0435\u043D\u0438\u0435\u043C, \u043A\u043E\u0442\u043E\u0440\u0430\u044F \u0441\u043E\u043F\u0440\u043E\u0432\u043E\u0436\u0434\u0430\u0435\u0442 \u0441\u0432\u043E\u0435\u0433\u043E \u0432\u043B\u0430\u0434\u0435\u043B\u044C\u0446\u0430 \u0438 \u043F\u043E\u043C\u043E\u0433\u0430\u0435\u0442 \u0435\u043C\u0443 \u0432 \u0431\u043E\u044E.";
        return;
    }
    if (HasSubstrCI(techId, "RollerSphere") || HasSubstrCI(techId, "GravityAura") || HasSubstrCI(techId, "Decimator")) {
        outTitle = en ? L"DIMENSIONAL DECIMATOR"
                      : L"\u041F\u0420\u041E\u0421\u0422\u0420\u0410\u041D\u0421\u0422\u0412\u0415\u041D\u041D\u042B\u0419 \u0414\u0415\u0426\u0418\u041C\u0410\u0422\u041E\u0420";
        outDesc  = en ? L"Destructive gravitational bomb tears a hole in the fabric of space and time. Stuns larger enemies."
                      : L"\u0420\u0430\u0437\u0440\u0443\u0448\u0438\u0442\u0435\u043B\u044C\u043D\u0430\u044F \u0433\u0440\u0430\u0432\u0438\u0442\u0430\u0446\u0438\u043E\u043D\u043D\u0430\u044F \u0431\u043E\u043C\u0431\u0430, \u0440\u0430\u0437\u0440\u044B\u0432\u0430\u044E\u0449\u0430\u044F \u0441\u0442\u0440\u0443\u043A\u0442\u0443\u0440\u0443 \u043F\u0440\u043E\u0441\u0442\u0440\u0430\u043D\u0441\u0442\u0432\u0430 \u0438 \u0432\u0440\u0435\u043C\u0435\u043D\u0438. \u041E\u0433\u043B\u0443\u0448\u0430\u0435\u0442 \u043A\u0440\u0443\u043F\u043D\u044B\u0445 \u0432\u0440\u0430\u0433\u043E\u0432.";
        return;
    }
    if (HasSubstrCI(techId, "OrbitalRecon") || HasSubstrCI(techId, "Beacon")) {
        outTitle = en ? L"MARK-0 ORBITAL BEACON"
                      : L"\u041E\u0420\u0411\u0418\u0422\u0410\u041B\u042C\u041D\u042B\u0419 \u041C\u0410\u042F\u041A \u041C\u0410\u0420\u041A-0";
        outDesc  = en ? L"Tags nearby enemies and weakens their armor for a brief time."
                      : L"\u041F\u043E\u0440\u0430\u0436\u0430\u0435\u0442 \u0431\u043B\u0438\u0436\u0430\u0439\u0448\u0438\u0445 \u043F\u0440\u043E\u0442\u0438\u0432\u043D\u0438\u043A\u043E\u0432 \u0438 \u043D\u0435\u043D\u0430\u0434\u043E\u043B\u0433\u043E \u043E\u0441\u043B\u0430\u0431\u043B\u044F\u0435\u0442 \u0438\u0445 \u0431\u0440\u043E\u043D\u044E.";
        return;
    }
    if (HasSubstrCI(techId, "Barrier") || techKind == kTechBarrier) {
        outTitle = en ? L"DIFFRACTION BARRIER"
                      : L"\u041F\u0420\u0415\u041B\u041E\u041C\u041B\u042F\u042E\u0429\u0418\u0419 \u0411\u0410\u0420\u042C\u0415\u0420";
        outDesc  = en ? L"Deployable Barrier. User can shoot through it while protected from all incoming fire."
                      : L"\u0420\u0430\u0437\u0432\u0435\u0440\u0442\u044B\u0432\u0430\u0435\u043C\u044B\u0439 \u0431\u0430\u0440\u044C\u0435\u0440. \u0412\u043B\u0430\u0434\u0435\u043B\u0435\u0446 \u043C\u043E\u0436\u0435\u0442 \u0441\u0442\u0440\u0435\u043B\u044F\u0442\u044C \u0441\u043A\u0432\u043E\u0437\u044C \u0431\u0430\u0440\u044C\u0435\u0440, \u0431\u0443\u0434\u0443\u0447\u0438 \u0437\u0430\u0449\u0438\u0449\u0435\u043D\u043D\u044B\u043C \u043E\u0442 \u0432\u0440\u0430\u0436\u0435\u0441\u043A\u0438\u0445 \u0441\u043D\u0430\u0440\u044F\u0434\u043E\u0432.";
        return;
    }
    if (HasSubstrCI(techId, "FastAbilityCooldown") || HasSubstrCI(techId, "Intercooler")) {
        outTitle = en ? L"INTERCOOLER"
                      : L"\u0418\u041D\u0422\u0415\u0420\u041A\u0423\u041B\u0415\u0420";
        outDesc  = en ? L"Temporarily speeds up cooldown time for your special Ability and increases footspeed."
                      : L"\u0412\u0440\u0435\u043C\u0435\u043D\u043D\u043E \u0443\u0441\u043A\u043E\u0440\u044F\u0435\u0442 \u0437\u0430\u0440\u044F\u0434\u043A\u0443 \u043E\u0441\u043E\u0431\u044B\u0445 \u0443\u043C\u0435\u043D\u0438\u0439 \u0438 \u0443\u0432\u0435\u043B\u0438\u0447\u0438\u0432\u0430\u0435\u0442 \u0441\u043A\u043E\u0440\u043E\u0441\u0442\u044C \u043F\u0435\u0440\u0435\u0434\u0432\u0438\u0436\u0435\u043D\u0438\u044F \u0432 \u0444\u043E\u0440\u043C\u0435 \u0440\u043E\u0431\u043E\u0442\u0430.";
        return;
    }
    if (HasSubstrCI(techId, "HealthRegen") || HasSubstrCI(techId, "Recharger")) {
        outTitle = en ? L"ENERGON RECHARGER"
                      : L"\u042D\u041D\u0415\u0420\u0413\u041E\u041D-\u0410\u041A\u041A\u0423\u041C\u0423\u041B\u042F\u0422\u041E\u0420";
        outDesc  = en ? L"Temporarily boosts health regeneration making the user nearly indestructible."
                      : L"\u0412\u0440\u0435\u043C\u0435\u043D\u043D\u043E \u0443\u0441\u043A\u043E\u0440\u044F\u0435\u0442 \u0432\u043E\u0441\u0441\u0442\u0430\u043D\u043E\u0432\u043B\u0435\u043D\u0438\u0435 \u0437\u0434\u043E\u0440\u043E\u0432\u044C\u044F, \u0434\u0435\u043B\u0430\u044F \u0432\u043B\u0430\u0434\u0435\u043B\u044C\u0446\u0430 \u043F\u0440\u0430\u043A\u0442\u0438\u0447\u0435\u0441\u043A\u0438 \u043D\u0435\u0441\u043E\u043A\u0440\u0443\u0448\u0438\u043C\u044B\u043C.";
        return;
    }
    if (HasSubstrCI(techId, "SpawnAmmoCrate") || HasSubstrCI(techId, "AmmoCrate") || HasSubstrCI(techId, "PowerCore")) {
        outTitle = en ? L"ULTRA-POWER CORE"
                      : L"\u042F\u0414\u0420\u041E \u0423\u041B\u042C\u0422\u0420\u0410-\u0421\u0418\u041B\u042B";
        outDesc  = en ? L"A timed, stationary beacon that replenishes ammo and increases armor by 50% while the user stays within its active zone."
                      : L"\u0421\u0442\u0430\u0446\u0438\u043E\u043D\u0430\u0440\u043D\u044B\u0439 \u043C\u0430\u044F\u043A, \u0432\u043E\u0441\u0441\u0442\u0430\u043D\u0430\u0432\u043B\u0438\u0432\u0430\u044E\u0449\u0438\u0439 \u0431\u043E\u0435\u043F\u0440\u0438\u043F\u0430\u0441\u044B \u0438 \u0443\u0432\u0435\u043B\u0438\u0447\u0438\u0432\u0430\u044E\u0449\u0438\u0439 \u043D\u0430 50% \u0431\u0440\u043E\u043D\u044E \u0438\u0433\u0440\u043E\u043A\u0430, \u043F\u043E\u043A\u0430 \u043E\u043D \u043D\u0430\u0445\u043E\u0434\u0438\u0442\u0441\u044F \u0432 \u0437\u043E\u043D\u0435 \u0434\u0435\u0439\u0441\u0442\u0432\u0438\u044F.";
        return;
    }
    if (HasSubstrCI(techId, "SpawnRocketTurret")) {
        outTitle = en ? L"NUCLEON SHOCK CANNON"
                      : L"\u0410\u041D\u0422\u0418\u042F\u0414\u0415\u0420\u041D\u0410\u042F \u041F\u0423\u0428\u041A\u0410";
        outDesc  = en ? L"Heavy deployable rocket cannon."
                      : L"\u0422\u044F\u0436\u0435\u043B\u0430\u044F \u0440\u0430\u0437\u0432\u0435\u0440\u0442\u044B\u0432\u0430\u0435\u043C\u0430\u044F \u0440\u0430\u043A\u0435\u0442\u043D\u0430\u044F \u043F\u0443\u0448\u043A\u0430.";
        return;
    }
    if (HasSubstrCI(techId, "SpawnSentry") || HasSubstrCI(techId, "Sentry") || HasSubstrCI(techId, "Turret") || techKind == kTechSentry) {
        outTitle = en ? L"BATTLE SENTRY"
                      : L"\u0411\u041E\u0415\u0412\u0410\u042F \u0423\u0421\u0422\u0410\u041D\u041E\u0412\u041A\u0410";
        outDesc  = en ? L"Deploys an automated combat turret that fires on nearby enemies."
                      : L"\u0420\u0430\u0437\u0432\u0435\u0440\u0442\u044B\u0432\u0430\u0435\u0442 \u0430\u0432\u0442\u043E\u043C\u0430\u0442\u0438\u0447\u0435\u0441\u043A\u0443\u044E \u0442\u0443\u0440\u0435\u043B\u044C, \u0432\u0435\u0434\u0443\u0449\u0443\u044E \u043E\u0433\u043E\u043D\u044C \u043F\u043E \u0431\u043B\u0438\u0436\u0430\u0439\u0448\u0438\u043C \u043F\u0440\u043E\u0442\u0438\u0432\u043D\u0438\u043A\u0430\u043C.";
        return;
    }

    if (act == kWristActTechOff) {
        outTitle = en ? L"ASSAULT T.E.C.H." : L"\u0411\u041E\u0415\u0412\u041E\u0419 T.E.C.H.";
        outDesc  = en ? L"Activate equipped offensive tactical equipment."
                      : L"\u0410\u043A\u0442\u0438\u0432\u0430\u0446\u0438\u044F \u0431\u043E\u0435\u0432\u043E\u0433\u043E \u0442\u0430\u043A\u0442\u0438\u0447\u0435\u0441\u043A\u043E\u0433\u043E \u043E\u0431\u043E\u0440\u0443\u0434\u043E\u0432\u0430\u043D\u0438\u044F.";
    } else {
        outTitle = en ? L"UTILITY T.E.C.H." : L"\u0417\u0410\u0429\u0418\u0422\u041D\u042B\u0419 T.E.C.H.";
        outDesc  = en ? L"Activate equipped defensive tactical equipment."
                      : L"\u0410\u043A\u0442\u0438\u0432\u0430\u0446\u0438\u044F \u0437\u0430\u0449\u0438\u0442\u043D\u043E\u0433\u043E \u0442\u0430\u043A\u0442\u0438\u0447\u0435\u0441\u043A\u043E\u0433\u043E \u043E\u0431\u043E\u0440\u0443\u0434\u043E\u0432\u0430\u043D\u0438\u044F.";
    }
}

} // namespace

void WristEvalTechShape(int kind, float x, float y, float& body, float& line, float& spot)
{
    const float kFar = 1e6f;
    line = spot = kFar;
    switch (kind) {
    case kTechDrone: {
        body = SdCircle(x, y, 0, 6, 22);
        for (int s = -1; s <= 1; s += 2) {
            body = std::min(body, SdSeg(x, y, 0, 6, 40.0f * s, -14, 4));
            body = std::min(body, fabsf(SdCircle(x, y, 40.0f * s, -18, 13)) - 2.5f);
        }
        body = std::min(body, std::min(SdSeg(x, y, 0, 26, 0, 40, 2), SdCircle(x, y, 0, 42, 3.5f)));
        line = SdSeg(x, y, -15, 14, 15, 14, 1.5f);
        spot = SdCircle(x, y, 0, 3, 7);
        break;
    }
    case kTechMine: {
        body = SdCircle(x, y, 0, 0, 26);
        for (int i = 0; i < 8; i++) {
            float a = i * 0.785398163f, c = cosf(a), s = sinf(a);
            body = std::min(body, SdSeg(x, y, 24 * c, 24 * s, 44 * c, 44 * s, 4));
        }
        line = fabsf(SdCircle(x, y, 0, 0, 15)) - 1.5f;
        spot = SdCircle(x, y, 0, 0, 7);
        break;
    }
    case kTechBarrier:
        body = SdHex(x, y, 42, false);
        line = std::min(fabsf(SdHex(x, y, 24, false)) - 1.5f, fabsf(SdHex(x, y, 10, false)) - 1.5f);
        spot = SdCircle(x, y, 0, 0, 4);
        break;
    case kTechSentry: {
        body = std::min(SdBox(x, y, -4, 10, 24, 15, 6), SdSeg(x, y, 16, 14, 50, 14, 5));
        body = std::min(body, std::min(SdSeg(x, y, 0, -6, -30, -44, 4), SdSeg(x, y, 0, -6, 30, -44, 4)));
        body = std::min(body, std::min(SdSeg(x, y, 0, -6, 0, -48, 4), SdCircle(x, y, 0, -6, 8)));
        line = SdSeg(x, y, -22, 2, 14, 2, 1.5f);
        spot = SdCircle(x, y, -10, 14, 5);
        break;
    }
    case kTechDesignator:
        body = std::min(SdBox(x, y, -5, 8, 35, 8, 4), std::min(SdSeg(x, y, -20, 0, -28, -30, 7), SdCircle(x, y, 34, 8, 9)));
        line = std::min(SdSeg(x, y, 44, 8, 62, 8, 1.5f), SdSeg(x, y, -30, 12, 10, 12, 1.5f));
        spot = SdCircle(x, y, 34, 8, 4);
        break;
    default:
        body = SdHex(x, y, 40, true);
        line = std::min(SdSeg(x, y, 0, 0, 0, 46, 1.5f),
                        std::min(SdSeg(x, y, 0, 0, -40, -23, 1.5f), SdSeg(x, y, 0, 0, 40, -23, 1.5f)));
        spot = SdCircle(x, y, 0, 0, 4);
        break;
    }
}

const char* WristActionLogName(WristAction act, int techKind)
{
    if (act == kWristActTechOff) {
        switch (techKind) {
        case kTechDrone:      return "off_drone";
        case kTechMine:       return "off_mine";
        case kTechBarrier:    return "off_barrier";
        case kTechSentry:     return "off_sentry";
        case kTechDesignator: return "off_designator";
        default:              return "off_tech";
        }
    }
    switch (techKind) {
    case kTechDrone:      return "def_drone";
    case kTechMine:       return "def_mine";
    case kTechBarrier:    return "def_barrier";
    case kTechSentry:     return "def_sentry";
    case kTechDesignator: return "def_designator";
    default:              return "def_tech";
    }
}

bool WristRenderStrip(std::vector<uint32_t>& px, bool wantRgba, const WristStripDesc& d,
                      const std::vector<uint32_t> (&iconPx)[2], const int iconS[2])
{
    const int W = (int)kWristStripW, H = (int)kWristStripH;
    px.assign((size_t)W * (size_t)H, 0u);
    if (d.count <= 0) return true;

    const float cy = (float)H * 0.5f;

    // Arkham Knight VR-style minimalist floating icons with soft radial glow & crosshair reticle on hover (NO dark hex boxes!)
    for (int i = 0; i < d.count; i++) {
        const auto& it = d.items[i];
        const bool hov = (i == d.hoverIdx);
        const bool dimOther = (d.hoverIdx >= 0 && !hov);
        const float flash = (i == d.flashIdx && d.flashU > 0.01f) ? d.flashU : 0.0f;
        const float iconAlpha = dimOther ? 0.45f : 1.0f;
        const WristTheme th = ActionTheme(it.action);
        const float ar = th.r * 255.0f, ag = th.g * 255.0f, ab = th.b * 255.0f;
        const float wr = 230.0f, wg = 248.0f, wb = 255.0f;

        const float ringR = hov ? 68.0f : 60.0f;
        const float outerR = 78.0f;
        const int span = 88;
        const int x0 = std::max(0, (int)(it.cxPx - span));
        const int x1 = std::min(W - 1, (int)(it.cxPx + span));
        const int y0 = std::max(0, (int)(cy - span));
        const int y1 = std::min(H - 1, (int)(cy + span));

        for (int y = y0; y <= y1; y++) {
            const float dy = y + 0.5f - cy;
            for (int x = x0; x <= x1; x++) {
                const float dx = x + 0.5f - it.cxPx;
                const float r = hypotf(dx, dy);
                if (r > (float)span) continue;

                // Soft airy holographic ambient glow under the floating icon
                float glowA = expf(-(r * r) / (hov ? 1900.0f : 1150.0f)) * (hov ? 0.28f : 0.16f) * iconAlpha;

                float ringA = 0.0f;
                if (hov || flash > 0.05f) {
                    const float dRing = fabsf(r - ringR);
                    const float dOuter = fabsf(r - outerR);
                    ringA = Clamp01(1.3f - dRing / 1.4f) * 0.92f;
                    // Subtle outer arc broken into 4 tactical ticks (top/bottom/left/right)
                    float ang = atan2f(dy, dx);
                    float c4 = fabsf(cosf(2.0f * ang));
                    if (c4 > 0.92f && r >= ringR + 4.0f && r <= outerR + 6.0f) {
                        float tickD = fminf(fabsf(dx), fabsf(dy));
                        float tickA = Clamp01(1.3f - tickD / 1.1f) * 0.85f;
                        ringA = std::max(ringA, tickA);
                    }
                    if (c4 < 0.82f) {
                        ringA = std::max(ringA, Clamp01(1.0f - dOuter / 0.9f) * 0.36f);
                    }
                    ringA = std::min(1.0f, ringA + flash * 0.45f * Clamp01(1.8f - dRing / 3.0f));
                } else {
                    // Ultra-subtle dashed circular halo in idle (no opaque fill!)
                    float ang = atan2f(dy, dx);
                    float dash = sinf(ang * 12.0f);
                    if (dash > 0.15f) {
                        ringA = Clamp01(1.0f - fabsf(r - ringR) / 1.0f) * 0.24f * iconAlpha;
                    }
                }

                if (glowA > 0.01f) {
                    BlendOverPixel(px[(size_t)y * W + x], wantRgba, ar, ag, ab, glowA);
                }
                if (ringA > 0.01f) {
                    const float mixW = hov ? 0.55f : 0.25f;
                    float rr = ar * (1.0f - mixW) + wr * mixW + 140.0f * flash;
                    float gg = ag * (1.0f - mixW) + wg * mixW + 140.0f * flash;
                    float bb = ab * (1.0f - mixW) + wb * mixW + 140.0f * flash;
                    BlendOverPixel(px[(size_t)y * W + x], wantRgba,
                                   std::min(255.0f, rr), std::min(255.0f, gg), std::min(255.0f, bb), ringA);
                }
            }
        }

        const int iconBox = hov ? 114 : 92;
        BlitHoloIcon(px, W, H, wantRgba, it.action, it.techKind, (int)it.cxPx, (int)cy, iconBox,
                     hov || flash > 0.1f, iconAlpha, iconPx, iconS);
    }

    // Crisp minimalist cursor dot when pointing at forearm
    if (d.curX >= 0 && d.curY >= 0 && d.curX < W && d.curY < H) {
        const int cr = 10;
        for (int y = std::max(0, d.curY - cr); y <= std::min(H - 1, d.curY + cr); y++) {
            for (int x = std::max(0, d.curX - cr); x <= std::min(W - 1, d.curX + cr); x++) {
                float dist = hypotf((float)(x - d.curX), (float)(y - d.curY));
                float dot = Clamp01(2.8f - dist);
                float ring = Clamp01(1.3f - fabsf(dist - 7.5f));
                float ca = std::max(dot, ring * 0.72f);
                if (ca > 0.03f) BlendOverPixel(px[(size_t)y * W + x], wantRgba, 240.0f, 250.0f, 255.0f, ca);
            }
        }
    }

    ScaleAlphaPremul(px, d.alpha);
    return true;
}

bool WristRenderCard(std::vector<uint32_t>& px, bool wantRgba, const WristCardDesc& d,
                     const std::vector<uint32_t> (&iconPx)[2], const int iconS[2])
{
    const int W = (int)kWristCardW, H = (int)kWristCardH;
    const WristTheme th = ActionTheme(d.action);
    const BYTE ar = (BYTE)std::min(255.0f, th.r * 255.0f);
    const BYTE ag = (BYTE)std::min(255.0f, th.g * 255.0f);
    const BYTE ab = (BYTE)std::min(255.0f, th.b * 255.0f);
    const BYTE lr = (BYTE)std::min(255.0f, (th.r + (1.0f - th.r) * 0.58f) * 255.0f);
    const BYTE lg = (BYTE)std::min(255.0f, (th.g + (1.0f - th.g) * 0.58f) * 255.0f);
    const BYTE lb = (BYTE)std::min(255.0f, (th.b + (1.0f - th.b) * 0.58f) * 255.0f);

    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return false; }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * (size_t)H * 4);

    // Sleek translucent Arkham Knight holographic glass panel
    const int x0 = 8, y0 = 8, x1 = W - 8, y1 = 308, cut = 12;
    const COLORREF bgCol = RGB(6, 16, 26);
    const COLORREF brdCol = d.flashU > 0.1f ? RGB(255, 252, 232) : RGB(ar, ag, ab);
    DrawChamferPoly(dc, x0, y0, x1, y1, cut, bgCol, RGB(ar / 2, ag / 2, ab / 2), 1);

    // Corner holographic L-brackets + subtle thin header divider + slim bottom stem line
    {
        HPEN bp = CreatePen(PS_SOLID, 2, brdCol);
        HGDIOBJ op = SelectObject(dc, bp);
        // Top-left L
        MoveToEx(dc, x0 + cut, y0, nullptr); LineTo(dc, x0 + cut + 28, y0);
        MoveToEx(dc, x0, y0 + cut, nullptr); LineTo(dc, x0, y0 + cut + 24);
        // Top-right L
        MoveToEx(dc, x1 - cut - 28, y0, nullptr); LineTo(dc, x1 - cut, y0);
        MoveToEx(dc, x1, y0 + cut, nullptr); LineTo(dc, x1, y0 + cut + 24);
        // Bottom-left L
        MoveToEx(dc, x0 + cut, y1, nullptr); LineTo(dc, x0 + cut + 28, y1);
        MoveToEx(dc, x0, y1 - cut - 24, nullptr); LineTo(dc, x0, y1 - cut);
        // Bottom-right L
        MoveToEx(dc, x1 - cut - 28, y1, nullptr); LineTo(dc, x1 - cut, y1);
        MoveToEx(dc, x1, y1 - cut - 24, nullptr); LineTo(dc, x1, y1 - cut);

        // Slim vertical tether stem down toward hovered forearm icon
        MoveToEx(dc, W / 2, y1 + 1, nullptr); LineTo(dc, W / 2, H - 7);
        SelectObject(dc, op);
        DeleteObject(bp);

        HBRUSH dmB = CreateSolidBrush(RGB(lr, lg, lb));
        POINT dm[4] = { { W / 2, H - 10 }, { W / 2 + 5, H - 5 }, { W / 2, H - 1 }, { W / 2 - 5, H - 5 } };
        HGDIOBJ ob = SelectObject(dc, dmB), op2 = SelectObject(dc, GetStockObject(NULL_PEN));
        Polygon(dc, dm, 4);
        SelectObject(dc, op2); SelectObject(dc, ob); DeleteObject(dmB);

        HPEN dp = CreatePen(PS_SOLID, 1, RGB(ar * 2 / 3, ag * 2 / 3, ab * 2 / 3));
        HGDIOBJ op3 = SelectObject(dc, dp);
        MoveToEx(dc, 200, 56, nullptr); LineTo(dc, W - 26, 56);
        MoveToEx(dc, 200, 264, nullptr); LineTo(dc, W - 26, 264);
        SelectObject(dc, op3);
        DeleteObject(dp);
    }

    SetBkMode(dc, TRANSPARENT);
    const bool en = (d.english != 0);
    const wchar_t* cat = nullptr;
    const wchar_t* title = nullptr;
    const wchar_t* desc = nullptr;
    CardTextFor(d.action, d.techKind, d.techId, en, cat, title, desc);

    // Top category caption
    RECT rcCat = { 200, 20, W - 26, 52 };
    DrawTextAutoFit(dc, cat, rcCat, 20, 15, FW_BOLD, RGB(lr, lg, lb));

    // Authentic in-game gadget title
    RECT rcTitle = { 200, 62, W - 26, 114 };
    DrawTextAutoFit(dc, title, rcTitle, 36, 20, FW_BOLD, RGB(246, 252, 255));

    // Full word-wrapped authentic in-game gadget description
    RECT rcDesc = { 200, 120, W - 26, 258 };
    DrawTextWrapped(dc, desc, rcDesc, 21, 14, FW_NORMAL, RGB(204, 236, 250));

    // Minimalist bottom deploy prompt
    const bool flashing = d.flashU > 0.08f;
    const wchar_t* hintStr = en ? L"TAP OR TRIGGER \u2014 DEPLOY"
                                : L"\u041A\u0410\u0421\u0410\u041D\u0418\u0415 \u0418\u041B\u0418 \u041A\u0423\u0420\u041E\u041A \u2014 \u041F\u0423\u0421\u041A";
    HFONT fHint = CreateFontW(-19, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0,
                              L"Bahnschrift SemiBold Condensed");
    HGDIOBJ oldF = SelectObject(dc, fHint);
    SetTextColor(dc, flashing ? RGB(255, 248, 206) : RGB(lr, lg, lb));
    RECT rcHint = { 200, 268, W - 26, 298 };
    DrawTextW(dc, hintStr, -1, &rcHint, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // Subtle status label under left Arkham radial ring
    const wchar_t* statusStr = flashing
        ? (en ? L"ACTIVE" : L"\u0410\u041A\u0422\u0418\u0412\u041D\u041E")
        : (en ? L"READY"  : L"\u0413\u041E\u0422\u041E\u0412\u041E");
    HFONT fStat = CreateFontW(-20, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0,
                              L"Bahnschrift SemiBold Condensed");
    SelectObject(dc, fStat);
    SetTextColor(dc, flashing ? RGB(255, 248, 206) : RGB(lr, lg, lb));
    RECT rcStat = { 22, 232, 186, 268 };
    DrawTextW(dc, statusStr, -1, &rcStat, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    GdiFlush();
    px.assign((size_t)W * (size_t)H, 0u);
    const uint32_t* src = (const uint32_t*)bits;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint32_t c = src[(size_t)y * W + x];
            if ((c & 0x00FFFFFF) == 0) continue;
            float r0 = (float)((c >> 16) & 0xFF);
            float g0 = (float)((c >> 8) & 0xFF);
            float b0 = (float)(c & 0xFF);
            float lum = (0.299f * r0 + 0.587f * g0 + 0.114f * b0) / 255.0f;
            float tBright = Clamp01((lum - 0.08f) / 0.28f);
            // Airy translucent holographic glass background (0.44) + crisp luminous text/lines (0.96)
            float a = 0.44f + 0.52f * tBright;
            float scan = (y & 2) ? (0.95f + 0.04f * tBright) : 1.0f;
            float fl = d.flashU * (1.0f - tBright) * 50.0f;
            px[(size_t)y * W + x] = PackPremul(std::min(255.0f, r0 * scan + fl),
                                               std::min(255.0f, g0 * scan + fl),
                                               std::min(255.0f, b0 * scan + fl), a, wantRgba);
        }
    }

    SelectObject(dc, oldF);
    DeleteObject(fHint);
    DeleteObject(fStat);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);

    // Slim 24-segment Arkham Knight VR radial reticle around the icon on the left side
    const float rcx = 104.0f, rcy = 148.0f;
    const float rMid = 62.0f, rHalf = 2.6f;
    const float haloR = 72.0f;
    const int nSeg = 24;
    const float stepA = 6.283185307f / (float)nSeg;
    const float gapHalfRad = 0.042f;
    const float cr = th.r * 255.0f, cg = th.g * 255.0f, cb = th.b * 255.0f;
    const float hr = lr, hg = lg, hb = lb;

    for (int y = (int)(rcy - 82.0f); y <= (int)(rcy + 82.0f); y++) {
        if (y < 0 || y >= H) continue;
        float dy = y + 0.5f - rcy;
        for (int x = (int)(rcx - 82.0f); x <= (int)(rcx + 82.0f); x++) {
            if (x < 0 || x >= W) continue;
            float dx = x + 0.5f - rcx;
            float r = hypotf(dx, dy);
            float dRing = fabsf(r - rMid) - rHalf;
            float dHalo = fabsf(r - haloR) - 0.7f;

            float ang = atan2f(dy, dx);
            if (ang < 0.0f) ang += 6.283185307f;
            float cell = fmodf(ang + 0.5f * stepA, stepA) - 0.5f * stepA;
            float dGap = (gapHalfRad - fabsf(cell)) * r;
            float sdSeg = std::max(dRing, dGap);

            float segAlpha = Clamp01(1.1f - sdSeg) * 0.90f;
            float glowAlpha = sdSeg > 0.0f ? expf(-sdSeg / 3.4f) * 0.28f : 0.0f;
            float haloAlpha = Clamp01(1.0f - dHalo) * 0.36f;
            if (fabsf(cosf(2.0f * ang)) > 0.94f && r >= rMid + 4.0f && r <= haloR + 4.0f) {
                float tickD = fminf(fabsf(dx), fabsf(dy));
                haloAlpha = std::max(haloAlpha, Clamp01(1.2f - tickD / 0.9f) * 0.78f);
            }
            float totalA = std::max(segAlpha, std::max(glowAlpha, haloAlpha));
            if (totalA > 0.015f) {
                float mixBright = segAlpha * (0.45f + 0.55f * d.flashU);
                float outR = cr * (1.0f - mixBright) + hr * mixBright;
                float outG = cg * (1.0f - mixBright) + hg * mixBright;
                float outB = cb * (1.0f - mixBright) + hb * mixBright;
                BlendOverPixel(px[(size_t)y * W + x], wantRgba, outR, outG, outB, totalA);
            }
        }
    }

    BlitHoloIcon(px, W, H, wantRgba, d.action, d.techKind, (int)rcx, (int)rcy, 84, true, 1.0f, iconPx, iconS);
    ScaleAlphaPremul(px, d.alpha);
    return true;
}
