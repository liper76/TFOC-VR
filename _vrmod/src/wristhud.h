// Holographic forearm wrist HUD renderer & SDF icon geometry (Batman Arkham Knight VR T.E.C.H.-only style).
#pragma once
#include <stdint.h>
#include <vector>

enum WristAction {
    kWristActTechOff = 0,
    kWristActTechDef = 1
};

struct WristSlotItem {
    WristAction action = kWristActTechOff;
    int techKind = 0;       // kTech... fallback when techId has no exact match
    char techId[96] = {};   // "class|archetype|name" for authentic localized title & description
    float cxPx = 256.0f;    // center X in 512x192 strip pixels
    float cxM = 0.0f;       // center X in strip-local metres
};

static constexpr unsigned kWristStripW = 512;
static constexpr unsigned kWristStripH = 192;
static constexpr float    kWristStripWorldW = 0.172f;   // 17.2 cm along forearm (1-2 T.E.C.H. icons)
static constexpr float    kWristStripWorldH = 0.064f;   // 6.4 cm across forearm

static constexpr unsigned kWristCardW = 640;
static constexpr unsigned kWristCardH = 340;
static constexpr float    kWristCardWorldW = 0.176f;    // 17.6 cm
static constexpr float    kWristCardWorldH = 0.094f;    // 9.4 cm

struct WristStripDesc {
    WristSlotItem items[2] = {};
    int count = 0;
    int hoverIdx = -1;
    int curX = -1;
    int curY = -1;
    int flashIdx = -1;
    float flashU = 0.0f;
    float alpha = 1.0f;
    int english = 1;
    unsigned techIconGen = 0;
};

struct WristCardDesc {
    WristAction action = kWristActTechOff;
    int techKind = 0;
    char techId[96] = {};
    float flashU = 0.0f;
    float alpha = 1.0f;
    int english = 1;
    unsigned techIconGen = 0;
};

// Shared SDF shape evaluator for T.E.C.H. items ([-54..+54] icon space, y up).
void WristEvalTechShape(int kind, float x, float y, float& body, float& line, float& spot);

// Renders transparent forearm holographic floating icons (kWristStripW x kWristStripH, premultiplied RGBA/BGRA).
bool WristRenderStrip(std::vector<uint32_t>& px, bool wantRgba, const WristStripDesc& desc,
                      const std::vector<uint32_t> (&iconPx)[2], const int iconS[2]);

// Renders translucent Arkham-style holographic gadget info card (kWristCardW x kWristCardH, premultiplied RGBA/BGRA).
bool WristRenderCard(std::vector<uint32_t>& px, bool wantRgba, const WristCardDesc& desc,
                     const std::vector<uint32_t> (&iconPx)[2], const int iconS[2]);

const char* WristActionLogName(WristAction act, int techKind);
