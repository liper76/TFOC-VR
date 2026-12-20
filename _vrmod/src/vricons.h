#pragma once
// Procedural 2x-supersampled SDF vector VR gesture & controller icon renderer for TFOC-VR.
// Produces crisp, high-contrast Cybertronian tactical icons (straight RGBA) for UE3 Texture2D patching
// (UI_GFxButtonIcons_p, UI_GFxGamepadButtons_p, UI_GFxHud_p, UI_GFxStore_p) and debug contact sheets.
#include <stdint.h>
#include <math.h>
#include <vector>
#include <algorithm>
#include <windows.h>

enum VRIconKind {
    kVRIcoButtonA = 0,
    kVRIcoSwing,
    kVRIcoSwordSlash,
    kVRIcoFistSmash,
    kVRIcoGripX,
    kVRIcoWeaponArc,
    kVRIcoExecuteY,
    kVRIcoChestTransform,
    kVRIcoDashR3,
    kVRIcoStompKick,
    kVRIcoAimScopeLT,
    kVRIcoBoostSteerLT,
    kVRIcoShieldLT,
    kVRIcoRotorShieldLT,
    kVRIcoTriggerFireRT,
    kVRIcoGrabRT,
    kVRIcoAbilityB,
    kVRIcoGroundSlamB,
    kVRIcoDodgeB,
    kVRIcoBeltLeft,
    kVRIcoBeltRight,
    kVRIcoWristWatch,
    kVRIcoStickMove,
    kVRIcoStickTurn,
    kVRIcoTurretSteerL,
    kVRIcoTurretSteerR,
    kVRIcoMenuStart,
    kVRIcoMenuBack,
    kVRIcoLaserStore,
    kVRIcoGripHold,
    kVRIcoHidden,
    kVRIcoCount
};

namespace vricon {

struct RGB { float r, g, b; };

inline float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

// Signed distance primitives in normalized coords (u right, v down)
inline float SdCircle(float x, float y, float cx, float cy, float r) {
    float dx = x - cx, dy = y - cy;
    return sqrtf(dx * dx + dy * dy) - r;
}

inline float SdBox(float x, float y, float cx, float cy, float hx, float hy, float rad = 0.0f) {
    float dx = fabsf(x - cx) - (hx - rad);
    float dy = fabsf(y - cy) - (hy - rad);
    float qx = dx > 0.0f ? dx : 0.0f, qy = dy > 0.0f ? dy : 0.0f;
    return sqrtf(qx * qx + qy * qy) + fminf(fmaxf(dx, dy), 0.0f) - rad;
}

inline float SdSeg(float x, float y, float ax, float ay, float bx, float by, float r) {
    float pax = x - ax, pay = y - ay, bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = denom > 1e-6f ? Clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    float dx = pax - bax * h, dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy) - r;
}

// Tapered capsule segment from A(r0) to B(r1)
inline float SdTaperSeg(float x, float y, float ax, float ay, float bx, float by, float r0, float r1) {
    float pax = x - ax, pay = y - ay, bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = denom > 1e-6f ? Clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    float dx = pax - bax * h, dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy) - (r0 + (r1 - r0) * h);
}

// Regular hexagon SDF (pointy-top or flat-top)
inline float SdHex(float x, float y, float cx, float cy, float r) {
    float px = fabsf(x - cx), py = fabsf(y - cy);
    // Pointy-top hex
    float k0 = -0.8660254f, k1 = 0.5f, k2 = 0.5773503f;
    float dot = px * k0 + py * k1;
    if (dot < 0.0f) { px -= 2.0f * dot * k0; py -= 2.0f * dot * k1; }
    px -= Clamp01((px + k2 * r) / (2.0f * k2 * r)) * (2.0f * k2 * r) - k2 * r;
    py -= r;
    float d = sqrtf(px * px + py * py);
    return py < 0.0f ? -d : d;
}

// Curved arc SDF centered at (cx, cy), radius rad, spanning angles [a0, a1] (radians, standard atan2(y,x)), thickness r
inline float SdArc(float x, float y, float cx, float cy, float rad, float a0, float a1, float r0, float r1) {
    float dx = x - cx, dy = y - cy;
    float ang = atan2f(dy, dx);
    // Normalize ang into [a0 - pi, a0 + pi] relative to arc midpoint
    float mid = 0.5f * (a0 + a1);
    float half = 0.5f * (a1 - a0);
    float dAng = ang - mid;
    while (dAng > 3.14159265f) dAng -= 6.2831853f;
    while (dAng < -3.14159265f) dAng += 6.2831853f;
    float clamped = dAng < -half ? -half : (dAng > half ? half : dAng);
    float t = half > 1e-4f ? (clamped + half) / (2.0f * half) : 0.5f;
    float ca = mid + clamped;
    float px = cx + cosf(ca) * rad, py = cy + sinf(ca) * rad;
    float d = sqrtf((x - px) * (x - px) + (y - py) * (y - py));
    return d - (r0 + (r1 - r0) * t);
}

// Filled triangle SDF (CCW or CW)
inline float SdTri(float px, float py, float ax, float ay, float bx, float by, float cx, float cy) {
    auto edge = [&](float x0, float y0, float x1, float y1, float& s) {
        float ex = x1 - x0, ey = y1 - y0;
        float wx = px - x0, wy = py - y0;
        float denom = ex * ex + ey * ey;
        float h = denom > 1e-6f ? Clamp01((wx * ex + wy * ey) / denom) : 0.0f;
        float dx = wx - ex * h, dy = wy - ey * h;
        s = ex * wy - ey * wx;
        return dx * dx + dy * dy;
    };
    float s0, s1, s2;
    float d0 = edge(ax, ay, bx, by, s0);
    float d1 = edge(bx, by, cx, cy, s1);
    float d2 = edge(cx, cy, ax, ay, s2);
    float d = sqrtf(fminf(d0, fminf(d1, d2)));
    float sign = ((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0)) ? -1.0f : 1.0f;
    return sign * d;
}

// Arrowhead pointing in direction (dx, dy) with tip at (tx, ty)
inline float SdArrowHead(float x, float y, float tx, float ty, float dx, float dy, float len, float halfW) {
    float l = sqrtf(dx * dx + dy * dy);
    if (l < 1e-5f) return 10.0f;
    dx /= l; dy /= l;
    float nx = -dy, ny = dx;
    float bx = tx - dx * len, by = ty - dy * len;
    return SdTri(x, y, tx, ty, bx + nx * halfW, by + ny * halfW, bx - nx * halfW, by - ny * halfW);
}

// Chevron pointing in direction (dx, dy) with apex at (tx, ty)
inline float SdChevron(float x, float y, float tx, float ty, float dx, float dy, float arm, float thick) {
    float l = sqrtf(dx * dx + dy * dy);
    if (l < 1e-5f) return 10.0f;
    dx /= l; dy /= l;
    float nx = -dy, ny = dx;
    float ax = tx - dx * arm + nx * arm * 0.85f, ay = ty - dy * arm + ny * arm * 0.85f;
    float bx = tx - dx * arm - nx * arm * 0.85f, by = ty - dy * arm - ny * arm * 0.85f;
    return fminf(SdSeg(x, y, tx, ty, ax, ay, thick), SdSeg(x, y, tx, ty, bx, by, thick));
}

// Evaluate icon SDF layers: dMain (primary bright white-tinted core), dAccent (glowing accent secondary detail)
inline void EvalIconSDF(VRIconKind kind, float u, float v, float& dMain, float& dAccent) {
    dMain = 10.0f;
    dAccent = 10.0f;
    switch (kind) {
    case kVRIcoButtonA: {
        // Upward jump chevron + crisp circular jump pad
        dMain = SdChevron(u, v, 0.0f, -0.58f, 0.0f, -1.0f, 0.42f, 0.095f);
        dAccent = SdChevron(u, v, 0.0f, -0.14f, 0.0f, -1.0f, 0.30f, 0.065f);
        dAccent = fminf(dAccent, SdSeg(u, v, -0.34f, 0.46f, 0.34f, 0.46f, 0.055f));
        break;
    }
    case kVRIcoSwing: {
        // Dynamic sweeping hand-swing swoosh arc + fist/impact arrowhead
        // Primary bold curved swoosh from bottom-left sweeping up-right
        dAccent = SdArc(u, v, -0.05f, 0.35f, 0.72f, -2.55f, -0.58f, 0.025f, 0.145f);
        // Secondary inner speed arc
        dAccent = fminf(dAccent, SdArc(u, v, -0.05f, 0.35f, 0.46f, -2.40f, -0.78f, 0.015f, 0.065f));
        // Arrowhead + impact fist at leading edge of arc
        dMain = SdArrowHead(u, v, 0.68f, -0.02f, 0.65f, 0.72f, 0.36f, 0.24f);
        // Fist silhouette trailing slightly behind tip
        dMain = fminf(dMain, SdBox(u, v, 0.25f, -0.30f, 0.20f, 0.16f, 0.08f));
        // Impact sparks
        dMain = fminf(dMain, SdSeg(u, v, 0.56f, -0.56f, 0.74f, -0.70f, 0.035f));
        dMain = fminf(dMain, SdSeg(u, v, 0.70f, -0.35f, 0.86f, -0.40f, 0.035f));
        break;
    }
    case kVRIcoSwordSlash: {
        // Glowing diagonal Energon Sword / Dark Star Saber + bright sweeping slash arc
        // Sweeping outer slash trail
        dAccent = SdArc(u, v, -0.12f, 0.25f, 0.78f, -2.55f, -0.25f, 0.02f, 0.13f);
        dAccent = fminf(dAccent, SdArc(u, v, -0.12f, 0.25f, 0.54f, -2.35f, -0.45f, 0.015f, 0.055f));
        // Diagonal glowing sword blade (from bottom-left hilt to top-right tip)
        dMain = SdTaperSeg(u, v, -0.32f, 0.30f, 0.58f, -0.60f, 0.085f, 0.025f);
        // Crossguard
        dMain = fminf(dMain, SdSeg(u, v, -0.48f, 0.10f, -0.12f, 0.46f, 0.055f));
        // Hilt
        dMain = fminf(dMain, SdSeg(u, v, -0.32f, 0.30f, -0.58f, 0.56f, 0.06f));
        break;
    }
    case kVRIcoFistSmash: {
        // Heavy giant fist + radial shockwave burst lines (Bruticus melee)
        dMain = SdBox(u, v, 0.0f, -0.02f, 0.34f, 0.28f, 0.10f);
        // Knuckle ridges
        for (int i = -1; i <= 1; i++)
            dAccent = fminf(dAccent, SdCircle(u, v, i * 0.18f, -0.26f, 0.095f));
        // Impact shockwave rays
        dAccent = fminf(dAccent, SdSeg(u, v, -0.55f, -0.42f, -0.78f, -0.60f, 0.045f));
        dAccent = fminf(dAccent, SdSeg(u, v, 0.55f, -0.42f, 0.78f, -0.60f, 0.045f));
        dAccent = fminf(dAccent, SdSeg(u, v, -0.60f, 0.10f, -0.82f, 0.15f, 0.045f));
        dAccent = fminf(dAccent, SdSeg(u, v, 0.60f, 0.10f, 0.82f, 0.15f, 0.045f));
        dAccent = fminf(dAccent, SdSeg(u, v, 0.0f, -0.54f, 0.0f, -0.78f, 0.045f));
        break;
    }
    case kVRIcoGripHold:
    case kVRIcoGripX: {
        // VR controller grip handle in center + closing squeeze arrows on left & right
        dMain = SdBox(u, v, 0.0f, 0.02f, 0.15f, 0.44f, 0.09f);
        // Top controller tracking ring
        dMain = fminf(dMain, fabsf(SdCircle(u, v, 0.0f, -0.42f, 0.24f)) - 0.055f);
        // Side grip button highlight
        dAccent = SdBox(u, v, 0.17f, 0.05f, 0.055f, 0.17f, 0.03f);
        dAccent = fminf(dAccent, SdBox(u, v, -0.17f, 0.05f, 0.055f, 0.17f, 0.03f));
        // Inward squeeze arrows
        dAccent = fminf(dAccent, SdArrowHead(u, v, -0.32f, 0.05f, 1.0f, 0.0f, 0.28f, 0.20f));
        dAccent = fminf(dAccent, SdArrowHead(u, v, 0.32f, 0.05f, -1.0f, 0.0f, 0.28f, 0.20f));
        break;
    }
    case kVRIcoWeaponArc: {
        // 3-slot glowing holographic curved fan arc over hand
        dAccent = SdArc(u, v, 0.0f, 0.56f, 0.78f, -2.42f, -1.90f, 0.085f, 0.085f);
        dMain   = SdArc(u, v, 0.0f, 0.56f, 0.78f, -1.80f, -1.34f, 0.105f, 0.105f);
        dAccent = fminf(dAccent, SdArc(u, v, 0.0f, 0.56f, 0.78f, -1.24f, -0.72f, 0.085f, 0.085f));
        // Small emitter hand dot below
        dMain = fminf(dMain, SdCircle(u, v, 0.0f, 0.36f, 0.13f));
        break;
    }
    case kVRIcoExecuteY: {
        // Bold crossed finisher blades / X-execution star
        dMain = SdTaperSeg(u, v, -0.58f, 0.48f, 0.56f, -0.56f, 0.055f, 0.095f);
        dMain = fminf(dMain, SdTaperSeg(u, v, 0.58f, 0.48f, -0.56f, -0.56f, 0.055f, 0.095f));
        // Center finisher diamond
        dAccent = fabsf(SdCircle(u, v, 0.0f, -0.04f, 0.44f)) - 0.05f;
        break;
    }
    case kVRIcoChestTransform: {
        // Center Cybertronian Autobot/core diamond + twin outward-spreading arrows (chest transform gesture!)
        dMain = SdBox(u * 0.7071f - v * 0.7071f, u * 0.7071f + v * 0.7071f, 0.0f, 0.0f, 0.17f, 0.17f, 0.03f);
        // Left & right spreading shafts + arrowheads
        dAccent = SdSeg(u, v, -0.26f, 0.0f, -0.58f, 0.0f, 0.075f);
        dAccent = fminf(dAccent, SdSeg(u, v, 0.26f, 0.0f, 0.58f, 0.0f, 0.075f));
        dMain = fminf(dMain, SdArrowHead(u, v, -0.86f, 0.0f, -1.0f, 0.0f, 0.34f, 0.28f));
        dMain = fminf(dMain, SdArrowHead(u, v, 0.86f, 0.0f, 1.0f, 0.0f, 0.34f, 0.28f));
        break;
    }
    case kVRIcoDashR3: {
        // Triple forward glowing speed chevrons >>>
        dAccent = SdChevron(u, v, -0.26f, 0.0f, 1.0f, 0.0f, 0.38f, 0.075f);
        dMain   = SdChevron(u, v,  0.18f, 0.0f, 1.0f, 0.0f, 0.42f, 0.085f);
        dMain   = fminf(dMain, SdChevron(u, v, 0.62f, 0.0f, 1.0f, 0.0f, 0.42f, 0.09f));
        break;
    }
    case kVRIcoStompKick: {
        // Heavy armored boot stomping down onto ground shockwave arcs
        dMain = SdBox(u, v, -0.10f, -0.34f, 0.20f, 0.32f, 0.06f);        // shin
        dMain = fminf(dMain, SdBox(u, v, 0.10f, 0.02f, 0.36f, 0.15f, 0.06f)); // heavy boot sole
        // Shockwave impact lines underneath
        dAccent = SdSeg(u, v, -0.68f, 0.34f, 0.68f, 0.34f, 0.055f);
        dAccent = fminf(dAccent, SdSeg(u, v, -0.45f, 0.52f, -0.78f, 0.64f, 0.045f));
        dAccent = fminf(dAccent, SdSeg(u, v, 0.45f, 0.52f, 0.78f, 0.64f, 0.045f));
        break;
    }
    case kVRIcoAimScopeLT: {
        // Crisp holographic tactical sight ring + 4 ticks + center dot
        dMain = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.48f)) - 0.055f;
        dAccent = SdCircle(u, v, 0.0f, 0.0f, 0.10f);
        dMain = fminf(dMain, SdSeg(u, v, -0.78f, 0.0f, -0.34f, 0.0f, 0.055f));
        dMain = fminf(dMain, SdSeg(u, v,  0.34f, 0.0f,  0.78f, 0.0f, 0.055f));
        dMain = fminf(dMain, SdSeg(u, v,  0.0f, -0.78f, 0.0f, -0.34f, 0.055f));
        dMain = fminf(dMain, SdSeg(u, v,  0.0f,  0.34f, 0.0f,  0.78f, 0.055f));
        break;
    }
    case kVRIcoBoostSteerLT: {
        // Twin upward turbo boost chevrons + curved steering ring
        dMain = SdChevron(u, v, 0.0f, -0.58f, 0.0f, -1.0f, 0.42f, 0.09f);
        dMain = fminf(dMain, SdChevron(u, v, 0.0f, -0.10f, 0.0f, -1.0f, 0.42f, 0.085f));
        dAccent = SdArc(u, v, 0.0f, 0.15f, 0.64f, -2.75f, -0.39f, 0.04f, 0.04f);
        break;
    }
    case kVRIcoShieldLT: {
        // Glowing Cybertronian hexagonal energy shield + inner hex grid
        float hOut = SdHex(u, v, 0.0f, 0.0f, 0.62f);
        float hIn  = SdHex(u, v, 0.0f, 0.0f, 0.34f);
        dMain = fabsf(hOut) - 0.07f;
        dAccent = fminf(fabsf(hIn) - 0.045f, fmaxf(hOut, -hIn - 0.5f) + 0.18f);
        // Center energy bar
        dMain = fminf(dMain, SdSeg(u, v, 0.0f, -0.34f, 0.0f, 0.34f, 0.06f));
        break;
    }
    case kVRIcoRotorShieldLT: {
        // Spinning 4-blade Vortex helicopter rotor shield
        dAccent = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.66f)) - 0.055f;
        dMain = SdTaperSeg(u, v, 0.0f, 0.0f,  0.54f, -0.24f, 0.05f, 0.10f);
        dMain = fminf(dMain, SdTaperSeg(u, v, 0.0f, 0.0f, -0.54f,  0.24f, 0.05f, 0.10f));
        dMain = fminf(dMain, SdTaperSeg(u, v, 0.0f, 0.0f,  0.24f,  0.54f, 0.05f, 0.10f));
        dMain = fminf(dMain, SdTaperSeg(u, v, 0.0f, 0.0f, -0.24f, -0.54f, 0.05f, 0.10f));
        dMain = fminf(dMain, SdCircle(u, v, 0.0f, 0.0f, 0.14f));
        break;
    }
    case kVRIcoTriggerFireRT: {
        // Curved VR trigger silhouette + muzzle spark star
        dMain = SdBox(u, v, -0.22f, -0.22f, 0.34f, 0.16f, 0.07f);
        dMain = fminf(dMain, SdArc(u, v, -0.32f, 0.14f, 0.30f, -0.75f, 1.25f, 0.085f, 0.07f));
        // Muzzle burst star on the right
        dAccent = SdSeg(u, v, 0.28f, -0.22f, 0.78f, -0.22f, 0.055f);
        dAccent = fminf(dAccent, SdSeg(u, v, 0.42f, -0.48f, 0.72f, -0.62f, 0.045f));
        dAccent = fminf(dAccent, SdSeg(u, v, 0.42f,  0.04f, 0.72f,  0.18f, 0.045f));
        break;
    }
    case kVRIcoGrabRT: {
        // Open grabbing claw / palm closing inward
        dMain = SdBox(u, v, 0.0f, 0.20f, 0.26f, 0.20f, 0.09f);
        // 3 grabbing fingers curving upward
        dMain = fminf(dMain, SdSeg(u, v, -0.22f, 0.04f, -0.30f, -0.44f, 0.065f));
        dMain = fminf(dMain, SdSeg(u, v,  0.00f, 0.00f,  0.00f, -0.54f, 0.065f));
        dMain = fminf(dMain, SdSeg(u, v,  0.22f, 0.04f,  0.30f, -0.44f, 0.065f));
        // Grip energy ring
        dAccent = fabsf(SdCircle(u, v, 0.0f, -0.18f, 0.56f)) - 0.045f;
        break;
    }
    case kVRIcoAbilityB: {
        // 4-point glowing Cybertronian power star + energy ring
        dMain = SdTri(u, v, 0.0f, -0.68f, -0.18f, 0.0f, 0.18f, 0.0f);
        dMain = fminf(dMain, SdTri(u, v, 0.0f,  0.68f, -0.18f, 0.0f, 0.18f, 0.0f));
        dMain = fminf(dMain, SdTri(u, v, -0.68f, 0.0f, 0.0f, -0.18f, 0.0f, 0.18f));
        dMain = fminf(dMain, SdTri(u, v,  0.68f, 0.0f, 0.0f, -0.18f, 0.0f, 0.18f));
        dAccent = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.46f)) - 0.045f;
        break;
    }
    case kVRIcoGroundSlamB: {
        // Twin downward slam arrows/fists hitting ground shockwave (Bruticus Shockwave)
        dMain = SdSeg(u, v, -0.32f, -0.62f, -0.32f, -0.04f, 0.085f);
        dMain = fminf(dMain, SdSeg(u, v, 0.32f, -0.62f, 0.32f, -0.04f, 0.085f));
        dMain = fminf(dMain, SdArrowHead(u, v, -0.32f, 0.24f, 0.0f, 1.0f, 0.28f, 0.22f));
        dMain = fminf(dMain, SdArrowHead(u, v,  0.32f, 0.24f, 0.0f, 1.0f, 0.28f, 0.22f));
        dAccent = SdSeg(u, v, -0.74f, 0.44f, 0.74f, 0.44f, 0.06f);
        break;
    }
    case kVRIcoDodgeB: {
        // Fast evasive side-step arrow + twin speed trails (L09 Duel Dodge)
        dMain = SdArrowHead(u, v, 0.76f, 0.0f, 1.0f, 0.0f, 0.40f, 0.34f);
        dMain = fminf(dMain, SdSeg(u, v, -0.10f, 0.0f, 0.44f, 0.0f, 0.12f));
        dAccent = SdSeg(u, v, -0.74f, -0.24f, -0.22f, -0.24f, 0.06f);
        dAccent = fminf(dAccent, SdSeg(u, v, -0.82f, 0.0f, -0.30f, 0.0f, 0.065f));
        dAccent = fminf(dAccent, SdSeg(u, v, -0.74f, 0.24f, -0.22f, 0.24f, 0.06f));
        break;
    }
    case kVRIcoBeltLeft:
    case kVRIcoBeltRight: {
        // Cybertronian waist belt + highlighted left or right pocket + upward draw arrow
        const float px = (kind == kVRIcoBeltLeft) ? -0.34f : 0.34f;
        dAccent = SdSeg(u, v, -0.78f, 0.28f, 0.78f, 0.28f, 0.07f);
        // Active pouch hexagon
        dMain = SdBox(u, v, px, 0.28f, 0.24f, 0.22f, 0.07f);
        // Inactive other pouch outline
        dAccent = fminf(dAccent, fabsf(SdBox(u, v, -px, 0.28f, 0.18f, 0.16f, 0.05f)) - 0.03f);
        // Upward draw arrow from active pouch
        dMain = fminf(dMain, SdSeg(u, v, px, -0.04f, px, -0.44f, 0.07f));
        dMain = fminf(dMain, SdArrowHead(u, v, px, -0.68f, 0.0f, -1.0f, 0.28f, 0.22f));
        break;
    }
    case kVRIcoWristWatch: {
        // Wrist strap + glowing circular Cybertronian holo watch dial
        dAccent = SdBox(u, v, 0.0f, 0.0f, 0.76f, 0.22f, 0.08f);
        dMain = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.44f)) - 0.075f;
        // Watch hands / scan bars inside
        dMain = fminf(dMain, SdSeg(u, v, 0.0f, 0.0f, 0.0f, -0.26f, 0.055f));
        dMain = fminf(dMain, SdSeg(u, v, 0.0f, 0.0f, 0.22f, 0.08f, 0.055f));
        break;
    }
    case kVRIcoStickMove: {
        // Thumbstick cap + 4 directional movement arrows
        dMain = SdCircle(u, v, 0.0f, 0.0f, 0.26f);
        dAccent = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.40f)) - 0.04f;
        dMain = fminf(dMain, SdArrowHead(u, v,  0.0f, -0.78f,  0.0f, -1.0f, 0.22f, 0.18f));
        dMain = fminf(dMain, SdArrowHead(u, v,  0.0f,  0.78f,  0.0f,  1.0f, 0.22f, 0.18f));
        dMain = fminf(dMain, SdArrowHead(u, v, -0.78f,  0.0f, -1.0f,  0.0f, 0.22f, 0.18f));
        dMain = fminf(dMain, SdArrowHead(u, v,  0.78f,  0.0f,  1.0f,  0.0f, 0.22f, 0.18f));
        break;
    }
    case kVRIcoStickTurn: {
        // Thumbstick cap + left/right turn arrows + vertical crouch indicator
        dMain = SdCircle(u, v, 0.0f, 0.0f, 0.24f);
        dMain = fminf(dMain, SdArrowHead(u, v, -0.78f, 0.0f, -1.0f, 0.0f, 0.28f, 0.22f));
        dMain = fminf(dMain, SdArrowHead(u, v,  0.78f, 0.0f,  1.0f, 0.0f, 0.28f, 0.22f));
        dAccent = SdArrowHead(u, v, 0.0f, 0.72f, 0.0f, 1.0f, 0.20f, 0.16f);
        dAccent = fminf(dAccent, SdArrowHead(u, v, 0.0f, -0.72f, 0.0f, -1.0f, 0.20f, 0.16f));
        break;
    }
    case kVRIcoTurretSteerL: {
        // Bold left banking double chevron << + stick dot
        dMain = SdChevron(u, v, -0.62f, 0.0f, -1.0f, 0.0f, 0.42f, 0.095f);
        dAccent = SdChevron(u, v, -0.14f, 0.0f, -1.0f, 0.0f, 0.40f, 0.08f);
        dMain = fminf(dMain, SdCircle(u, v, 0.46f, 0.0f, 0.18f));
        break;
    }
    case kVRIcoTurretSteerR: {
        // Bold right banking double chevron >> + stick dot
        dMain = SdChevron(u, v, 0.62f, 0.0f, 1.0f, 0.0f, 0.42f, 0.095f);
        dAccent = SdChevron(u, v, 0.14f, 0.0f, 1.0f, 0.0f, 0.40f, 0.08f);
        dMain = fminf(dMain, SdCircle(u, v, -0.46f, 0.0f, 0.18f));
        break;
    }
    case kVRIcoMenuStart: {
        // 3 crisp horizontal menu bars
        dMain = SdSeg(u, v, -0.46f, -0.34f, 0.46f, -0.34f, 0.085f);
        dMain = fminf(dMain, SdSeg(u, v, -0.46f,  0.00f, 0.46f,  0.00f, 0.085f));
        dMain = fminf(dMain, SdSeg(u, v, -0.46f,  0.34f, 0.46f,  0.34f, 0.085f));
        break;
    }
    case kVRIcoMenuBack: {
        // Focus eye / tactical scan diamond
        dMain = fabsf(SdCircle(u, v, 0.0f, 0.0f, 0.30f)) - 0.065f;
        dAccent = SdCircle(u, v, 0.0f, 0.0f, 0.11f);
        dAccent = fminf(dAccent, SdArc(u, v, 0.0f,  0.55f, 0.78f, -2.28f, -0.86f, 0.055f, 0.055f));
        dAccent = fminf(dAccent, SdArc(u, v, 0.0f, -0.55f, 0.78f,  0.86f,  2.28f, 0.055f, 0.055f));
        break;
    }
    case kVRIcoLaserStore: {
        // VR laser ray hitting a glowing UI button
        dMain = SdBox(u, v, 0.24f, -0.18f, 0.36f, 0.24f, 0.07f);
        dAccent = SdSeg(u, v, -0.74f, 0.64f, 0.18f, -0.14f, 0.055f);
        dMain = fminf(dMain, SdCircle(u, v, 0.18f, -0.14f, 0.12f));
        break;
    }
    default: break;
    }
}

inline RGB AccentForKind(VRIconKind kind) {
    switch (kind) {
    case kVRIcoButtonA:        return {  76, 238, 122 };   // Emerald green
    case kVRIcoSwing:
    case kVRIcoSwordSlash:
    case kVRIcoFistSmash:
    case kVRIcoGroundSlamB:
    case kVRIcoStompKick:      return { 255,  96,  56 };   // Plasma orange-red
    case kVRIcoExecuteY:       return { 255,  72,  92 };   // Finisher crimson
    case kVRIcoTriggerFireRT:
    case kVRIcoGrabRT:
    case kVRIcoBoostSteerLT:
    case kVRIcoBeltLeft:       return { 255, 190,  56 };   // Cybertronian amber-gold
    case kVRIcoShieldLT:
    case kVRIcoRotorShieldLT:
    case kVRIcoDodgeB:
    case kVRIcoBeltRight:      return {  72, 196, 255 };   // Energon shield blue
    case kVRIcoMenuStart:
    case kVRIcoMenuBack:       return { 220, 240, 255 };   // Cool white-cyan
    default:                   return {  56, 238, 255 };   // Tactical cyan
    }
}

// Render crisp anti-aliased Cybertronian VR pictogram icon into straight RGBA (R=low byte, A=high byte).
// For w >= 48 (64x64): icon in upper 66% + crisp localized label in bottom 30%.
// For w < 48 (32x32): bold full-bleed vector pictogram + compact short badge (1-3 chars max) if provided.
inline bool RenderVRIconRGBA(int w, int h, VRIconKind kind, const wchar_t* labelLarge, const wchar_t* labelSmall,
                             std::vector<uint32_t>& out) {
    if (w < 16 || h < 16 || w > 512 || h > 512) return false;
    out.assign((size_t)w * h, 0);
    const RGB acc = AccentForKind(kind);
    const bool large = (h >= 48);
    const wchar_t* txt = large ? labelLarge : labelSmall;
    const bool hasTxt = txt && *txt;

    // Icon center and scale in pixel space
    const float fw = (float)w, fh = (float)h;
    const float icoCy = (large && hasTxt) ? (fh * 0.39f) : (fh * 0.50f);
    const float icoScale = (large && hasTxt) ? (fminf(fw, fh) * 0.30f) : (fminf(fw, fh) * 0.37f);

    // Outer Cybertronian chamfered badge plate params
    const float pad = fminf(fw, fh) * 0.055f;
    const float bx = fw * 0.5f - pad, by = fh * 0.5f - pad;
    const float rad = fminf(bx, by) * 0.34f;
    const float rim = fmaxf(1.6f, fminf(fw, fh) * 0.048f);

    // 2x2 supersampled SDF rasterization
    static const float kOff[4][2] = { { 0.25f, 0.25f }, { 0.75f, 0.25f }, { 0.25f, 0.75f }, { 0.75f, 0.75f } };
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f, covSum = 0.0f;
            for (int s = 0; s < 4; s++) {
                const float px = (float)x + kOff[s][0];
                const float py = (float)y + kOff[s][1];
                // Plate SDF
                float dx = fabsf(px - fw * 0.5f) - (bx - rad);
                float dy = fabsf(py - fh * 0.5f) - (by - rad);
                float qx = dx > 0.0f ? dx : 0.0f, qy = dy > 0.0f ? dy : 0.0f;
                float dPlate = sqrtf(qx * qx + qy * qy) + fminf(fmaxf(dx, dy), 0.0f) - rad;
                float plateCov = Clamp01(0.55f - dPlate);
                if (plateCov <= 0.001f) continue;

                // Subtle vertical gradient dark armor plate + glowing Cybertronian rim
                float gy = Clamp01(py / fh);
                float r = 10.0f + 10.0f * (1.0f - gy);
                float g = 22.0f + 16.0f * (1.0f - gy);
                float b = 38.0f + 22.0f * (1.0f - gy);
                float a = 232.0f;

                float edge = Clamp01(1.0f - fabsf(dPlate + rim * 0.55f) / (rim * 0.85f));
                float innerGlow = Clamp01(1.0f + dPlate / (rim * 3.0f)) * 0.22f;
                float rimMix = Clamp01(edge + innerGlow);
                r += (acc.r - r) * rimMix;
                g += (acc.g - g) * rimMix;
                b += (acc.b - b) * rimMix;
                a = fmaxf(a, 255.0f * edge);

                // Vector pictogram SDF
                float u = (px - fw * 0.5f) / icoScale;
                float v = (py - icoCy) / icoScale;
                float dMain = 10.0f, dAcc = 10.0f;
                EvalIconSDF(kind, u, v, dMain, dAcc);
                float pixUnit = 1.0f / icoScale;

                // Soft glow around pictogram
                float dMin = fminf(dMain, dAcc);
                if (dMin < 0.35f) {
                    float glow = expf(-fmaxf(dMin, 0.0f) * 6.5f) * 0.42f;
                    r = fminf(255.0f, r + acc.r * glow);
                    g = fminf(255.0f, g + acc.g * glow);
                    b = fminf(255.0f, b + acc.b * glow);
                }

                // Accent layer (vibrant saturated accent color)
                float accCov = Clamp01((0.55f * pixUnit - dAcc) / (1.1f * pixUnit));
                if (accCov > 0.0f) {
                    float ar = acc.r * 0.88f + 30.0f, ag = acc.g * 0.88f + 30.0f, ab = acc.b * 0.88f + 30.0f;
                    r = r * (1.0f - accCov) + fminf(255.0f, ar) * accCov;
                    g = g * (1.0f - accCov) + fminf(255.0f, ag) * accCov;
                    b = b * (1.0f - accCov) + fminf(255.0f, ab) * accCov;
                    a = fmaxf(a, 255.0f * accCov);
                }

                // Main layer (crisp bright white with slight accent tint)
                float mainCov = Clamp01((0.55f * pixUnit - dMain) / (1.1f * pixUnit));
                if (mainCov > 0.0f) {
                    float mr = 236.0f + acc.r * 0.07f, mg = 244.0f + acc.g * 0.04f, mb = 250.0f + acc.b * 0.02f;
                    r = r * (1.0f - mainCov) + fminf(255.0f, mr) * mainCov;
                    g = g * (1.0f - mainCov) + fminf(255.0f, mg) * mainCov;
                    b = b * (1.0f - mainCov) + fminf(255.0f, mb) * mainCov;
                    a = fmaxf(a, 255.0f * mainCov);
                }

                sr += r * plateCov;
                sg += g * plateCov;
                sb += b * plateCov;
                sa += a * plateCov;
                covSum += plateCov;
            }
            if (covSum > 0.004f) {
                int ri = (int)fminf(255.0f, fmaxf(0.0f, sr / covSum));
                int gi = (int)fminf(255.0f, fmaxf(0.0f, sg / covSum));
                int bi = (int)fminf(255.0f, fmaxf(0.0f, sb / covSum));
                int ai = (int)fminf(255.0f, fmaxf(0.0f, sa * 0.25f));
                out[(size_t)y * w + x] = (uint32_t)ri | ((uint32_t)gi << 8) | ((uint32_t)bi << 16) | ((uint32_t)ai << 24);
            }
        }
    }

    // Optional crisp bottom label (64x64) or compact corner tag (32x32)
    if (hasTxt) {
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC hdc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = hdc ? CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        if (bmp && bits) {
            HGDIOBJ oldB = SelectObject(hdc, bmp);
            memset(bits, 0, (size_t)w * h * 4);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(255, 255, 255));
            const int len = (int)wcslen(txt);
            int fontPx = large ? (len <= 3 ? (int)(fh * 0.26f) : len <= 4 ? (int)(fh * 0.23f) : len <= 5 ? (int)(fh * 0.20f) : len <= 6 ? (int)(fh * 0.18f) : len <= 7 ? (int)(fh * 0.16f) : (int)(fh * 0.145f))
                               : (len <= 2 ? (int)(fh * 0.40f) : (int)(fh * 0.31f));
            int weight = (large && len >= 6) ? FW_BOLD : FW_HEAVY;
            HFONT fnt = CreateFontW(-fontPx, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                    DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            HGDIOBJ oldF = fnt ? SelectObject(hdc, fnt) : nullptr;
            RECT rc = large ? RECT{ 5, (int)(fh * 0.65f), w - 5, (int)(fh * 0.93f) }
                            : RECT{ 1, (int)(fh * 0.50f), w - 1, h - 1 };
            DrawTextW(hdc, txt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            if (oldF) SelectObject(hdc, oldF);
            if (fnt) DeleteObject(fnt);
            GdiFlush();
            const uint32_t* mask = (const uint32_t*)bits;
            // Subtle dark outline behind text on small icons so label stays readable over the pictogram
            if (!large) {
                for (int y = rc.top; y < h; y++) {
                    for (int x = 0; x < w; x++) {
                        int maxN = 0;
                        for (int oy = -1; oy <= 1; oy++) {
                            int ny = y + oy; if (ny < 0 || ny >= h) continue;
                            for (int ox = -1; ox <= 1; ox++) {
                                int nx = x + ox; if (nx < 0 || nx >= w) continue;
                                int l = (int)(mask[ny * w + nx] & 255);
                                if (l > maxN) maxN = l;
                            }
                        }
                        if (maxN > 24) {
                            float dk = ((float)maxN / 255.0f) * 0.78f;
                            uint32_t dst = out[(size_t)y * w + x];
                            int r = (int)((dst & 255) * (1.0f - dk) + 6.0f * dk);
                            int g = (int)(((dst >> 8) & 255) * (1.0f - dk) + 12.0f * dk);
                            int b = (int)(((dst >> 16) & 255) * (1.0f - dk) + 22.0f * dk);
                            int a = (int)fmaxf((float)((dst >> 24) & 255), 240.0f * dk);
                            out[(size_t)y * w + x] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
                        }
                    }
                }
            }
            for (int i = 0; i < w * h; i++) {
                uint32_t m = mask[i];
                int lum = (int)fmaxf((float)(m & 255), fmaxf((float)((m >> 8) & 255), (float)((m >> 16) & 255)));
                if (lum > 10) {
                    float k = (float)lum / 255.0f;
                    uint32_t dst = out[i];
                    int r = (int)((dst & 255) * (1.0f - k) + 250.0f * k);
                    int g = (int)(((dst >> 8) & 255) * (1.0f - k) + 253.0f * k);
                    int b = (int)(((dst >> 16) & 255) * (1.0f - k) + 255.0f * k);
                    int a = (int)fmaxf((float)((dst >> 24) & 255), 255.0f * k);
                    out[i] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
                }
            }
            SelectObject(hdc, oldB);
            DeleteObject(bmp);
        }
        if (hdc) DeleteDC(hdc);
    }
    return true;
}

inline float Smoothstep(float e0, float e1, float x) {
    float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline uint32_t PackRGBA(float r, float g, float b, float a) {
    uint32_t R = (uint32_t)(Clamp01(r) * 255.0f + 0.5f);
    uint32_t G = (uint32_t)(Clamp01(g) * 255.0f + 0.5f);
    uint32_t B = (uint32_t)(Clamp01(b) * 255.0f + 0.5f);
    uint32_t A = (uint32_t)(Clamp01(a) * 255.0f + 0.5f);
    return R | (G << 8) | (B << 16) | (A << 24);
}

// Area-averaged (box-filter) RGBA sampler for crisp high-res PNG -> 64x64 / 32x32 downscaling.
inline void SampleAreaRGBA(const uint32_t* src, int sw, int sh,
                           float x0, float y0, float x1, float y1,
                           float& outR, float& outG, float& outB, float& outA) {
    int ix0 = (int)floorf(x0), iy0 = (int)floorf(y0);
    int ix1 = (int)ceilf(x1) - 1, iy1 = (int)ceilf(y1) - 1;
    if (ix1 < ix0) ix1 = ix0;
    if (iy1 < iy0) iy1 = iy0;
    float sumR = 0, sumG = 0, sumB = 0, sumA = 0, sumW = 0;
    for (int iy = iy0; iy <= iy1; iy++) {
        if (iy < 0 || iy >= sh) continue;
        float wy = fminf((float)(iy + 1), y1) - fmaxf((float)iy, y0);
        if (wy <= 0.0f) continue;
        for (int ix = ix0; ix <= ix1; ix++) {
            if (ix < 0 || ix >= sw) continue;
            float wx = fminf((float)(ix + 1), x1) - fmaxf((float)ix, x0);
            if (wx <= 0.0f) continue;
            float w = wx * wy;
            uint32_t c = src[(size_t)iy * sw + ix];
            float a = (float)((c >> 24) & 255) / 255.0f;
            float r = (float)(c & 255) / 255.0f;
            float g = (float)((c >> 8) & 255) / 255.0f;
            float b = (float)((c >> 16) & 255) / 255.0f;
            sumR += r * a * w;
            sumG += g * a * w;
            sumB += b * a * w;
            sumA += a * w;
            sumW += w;
        }
    }
    if (sumW > 1e-6f && sumA > 1e-6f) {
        outA = Clamp01(sumA / sumW);
        outR = Clamp01(sumR / sumA);
        outG = Clamp01(sumG / sumA);
        outB = Clamp01(sumB / sumA);
    } else {
        outR = outG = outB = outA = 0.0f;
    }
}

// Renders a crisp hardware controller PNG glyph centered on a dark Cybertronian chamfered badge.
inline bool RenderHardwareBadgeRGBA(int w, int h, VRIconKind kind,
                                    const uint32_t* glyphPx, int gw, int gh,
                                    std::vector<uint32_t>& out) {
    if (w < 8 || h < 8 || w > 512 || h > 512 || !glyphPx || gw <= 0 || gh <= 0) return false;
    out.assign((size_t)w * h, 0u);
    const RGB accRaw = AccentForKind(kind);
    const float accR = accRaw.r / 255.0f, accG = accRaw.g / 255.0f, accB = accRaw.b / 255.0f;
    const float fw = (float)w, fh = (float)h;
    const float pxSize = 2.0f / fminf(fw, fh);
    const float aa = pxSize * 1.15f;

    // 1. Cybertronian dark chamfered badge + glowing rim
    for (int y = 0; y < h; y++) {
        float ny = ((float)y + 0.5f) / fh * 2.0f - 1.0f;
        for (int x = 0; x < w; x++) {
            float nx = ((float)x + 0.5f) / fw * 2.0f - 1.0f;
            float dPlate = SdBox(nx, ny, 0.0f, 0.0f, 0.90f, 0.90f, 0.24f);
            if (dPlate > aa * 2.5f) continue;
            float alpha = 1.0f - Smoothstep(-aa, aa, dPlate);
            float grad = Clamp01(0.55f - ny * 0.45f);
            float radLen = sqrtf(nx * nx + ny * ny);
            float r = 0.035f + 0.045f * grad + accR * 0.07f * (1.0f - Clamp01(radLen));
            float g = 0.055f + 0.065f * grad + accG * 0.07f * (1.0f - Clamp01(radLen));
            float b = 0.095f + 0.095f * grad + accB * 0.09f * (1.0f - Clamp01(radLen));
            float rim = 1.0f - Smoothstep(0.0f, aa * 1.8f, fabsf(dPlate + 0.032f) - 0.020f);
            float glow = (1.0f - Smoothstep(-0.02f, 0.14f, fabsf(dPlate + 0.02f))) * 0.28f * alpha;
            r += accR * (rim * 0.85f + glow);
            g += accG * (rim * 0.85f + glow);
            b += accB * (rim * 0.85f + glow);
            out[(size_t)y * w + x] = PackRGBA(r, g, b, alpha * 0.94f);
        }
    }

    // 2. Composite area-averaged hardware PNG glyph at 74% of badge size with subtle drop shadow
    const float scale = 0.74f;
    const float dstW = fw * scale, dstH = fh * scale;
    const float ox = (fw - dstW) * 0.5f, oy = (fh - dstH) * 0.5f;
    const float sxPerPx = (float)gw / dstW;
    const float syPerPx = (float)gh / dstH;
    const float shOff = fmaxf(1.0f, fh * 0.025f);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            // Subtle drop shadow
            float sfx = ((float)x - ox - shOff) * sxPerPx;
            float sfy = ((float)y - oy - shOff) * syPerPx;
            if (sfx + sxPerPx > 0.0f && sfx < (float)gw && sfy + syPerPx > 0.0f && sfy < (float)gh) {
                float sr, sg, sb, sa;
                SampleAreaRGBA(glyphPx, gw, gh, sfx, sfy, sfx + sxPerPx, sfy + syPerPx, sr, sg, sb, sa);
                if (sa > 0.02f) {
                    float dk = sa * 0.55f;
                    uint32_t d = out[(size_t)y * w + x];
                    float dr = (float)(d & 255) / 255.0f * (1.0f - dk);
                    float dg = (float)((d >> 8) & 255) / 255.0f * (1.0f - dk);
                    float db = (float)((d >> 16) & 255) / 255.0f * (1.0f - dk);
                    float da = fmaxf((float)((d >> 24) & 255) / 255.0f, dk);
                    out[(size_t)y * w + x] = PackRGBA(dr, dg, db, da);
                }
            }
            // Main glyph
            float fx = ((float)x - ox) * sxPerPx;
            float fy = ((float)y - oy) * syPerPx;
            if (fx + sxPerPx <= 0.0f || fx >= (float)gw || fy + syPerPx <= 0.0f || fy >= (float)gh) continue;
            float gr, gg, gb, ga;
            SampleAreaRGBA(glyphPx, gw, gh, fx, fy, fx + sxPerPx, fy + syPerPx, gr, gg, gb, ga);
            if (ga <= 0.01f) continue;
            uint32_t d = out[(size_t)y * w + x];
            float dr = (float)(d & 255) / 255.0f;
            float dg = (float)((d >> 8) & 255) / 255.0f;
            float db = (float)((d >> 16) & 255) / 255.0f;
            float da = (float)((d >> 24) & 255) / 255.0f;
            float outA = ga + da * (1.0f - ga);
            float outR = (gr * ga + dr * da * (1.0f - ga)) / fmaxf(outA, 1e-4f);
            float outG = (gg * ga + dg * da * (1.0f - ga)) / fmaxf(outA, 1e-4f);
            float outB = (gb * ga + db * da * (1.0f - ga)) / fmaxf(outA, 1e-4f);
            out[(size_t)y * w + x] = PackRGBA(outR, outG, outB, outA);
        }
    }
    return true;
}

// Overlays a small circular hardware glyph mini-badge in the bottom-right corner of a VR gesture pictogram.
inline void OverlayCornerGlyphRGBA(int w, int h, VRIconKind kind,
                                   const uint32_t* glyphPx, int gw, int gh,
                                   std::vector<uint32_t>& out) {
    if (w < 24 || h < 24 || !glyphPx || gw <= 0 || gh <= 0 || out.size() != (size_t)w * h) return;
    const RGB accRaw = AccentForKind(kind);
    const float accR = accRaw.r / 255.0f, accG = accRaw.g / 255.0f, accB = accRaw.b / 255.0f;
    const float fw = (float)w, fh = (float)h;
    const float rad = fminf(fw, fh) * 0.21f;
    const float cx = fw - rad - fmaxf(1.5f, fw * 0.03f);
    const float cy = rad + fmaxf(1.5f, fh * 0.03f);
    const float gSize = rad * 1.56f;
    const float ox = cx - gSize * 0.5f, oy = cy - gSize * 0.5f;
    const float sxPerPx = (float)gw / gSize;
    const float syPerPx = (float)gh / gSize;

    int y0 = std::max(0, (int)floorf(cy - rad - 2.0f));
    int y1 = std::min(h - 1, (int)ceilf(cy + rad + 2.0f));
    int x0 = std::max(0, (int)floorf(cx - rad - 2.0f));
    int x1 = std::min(w - 1, (int)ceilf(cx + rad + 2.0f));

    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float dx = ((float)x + 0.5f) - cx;
            float dy = ((float)y + 0.5f) - cy;
            float dist = sqrtf(dx * dx + dy * dy);
            float bgA = 1.0f - Smoothstep(rad - 1.1f, rad + 0.6f, dist);
            if (bgA <= 0.01f) continue;
            float rim = 1.0f - Smoothstep(0.0f, 1.4f, fabsf(dist - (rad - 1.0f)));
            float br = 0.05f + accR * rim * 0.85f;
            float bg = 0.07f + accG * rim * 0.85f;
            float bb = 0.11f + accB * rim * 0.85f;
            float ba = bgA * 0.94f;

            uint32_t d = out[(size_t)y * w + x];
            float dr = (float)(d & 255) / 255.0f;
            float dg = (float)((d >> 8) & 255) / 255.0f;
            float db = (float)((d >> 16) & 255) / 255.0f;
            float da = (float)((d >> 24) & 255) / 255.0f;
            float curA = ba + da * (1.0f - ba);
            float curR = (br * ba + dr * da * (1.0f - ba)) / fmaxf(curA, 1e-4f);
            float curG = (bg * ba + dg * da * (1.0f - ba)) / fmaxf(curA, 1e-4f);
            float curB = (bb * ba + db * da * (1.0f - ba)) / fmaxf(curA, 1e-4f);

            float fx = ((float)x - ox) * sxPerPx;
            float fy = ((float)y - oy) * syPerPx;
            if (fx + sxPerPx > 0.0f && fx < (float)gw && fy + syPerPx > 0.0f && fy < (float)gh) {
                float gr, gg, gb, ga;
                SampleAreaRGBA(glyphPx, gw, gh, fx, fy, fx + sxPerPx, fy + syPerPx, gr, gg, gb, ga);
                if (ga > 0.01f) {
                    float fA = ga + curA * (1.0f - ga);
                    curR = (gr * ga + curR * curA * (1.0f - ga)) / fmaxf(fA, 1e-4f);
                    curG = (gg * ga + curG * curA * (1.0f - ga)) / fmaxf(fA, 1e-4f);
                    curB = (gb * ga + curB * curA * (1.0f - ga)) / fmaxf(fA, 1e-4f);
                    curA = fA;
                }
            }
            out[(size_t)y * w + x] = PackRGBA(curR, curG, curB, curA);
        }
    }
}

}  // namespace vricon
