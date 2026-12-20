// [VR] The designator (VR_DESIGN stage 2, "a laser pointer": taken from the hip with the grip - the beam and its dot are
// seen; the trigger calls the strike there - Metroplex, artillery, an air strike; put back on the hip or the grip let
// go - put away). The game's own call: a TnAbilityControlArtillery ability (Optimus' Metroplex in chapter II,
// TnAbilityControlMetroplex) started with RB takes the pad (TnAbilityInputOverride.InputOverrideActive) and shows a
// TnArtilleryMarker where the player aims - A calls the strike there, B cancels. Its beam is the marker's
// _LaserParticleComponent (MarkTargetLaser_FX), attached at the head's SkillSocket_Primary: from the robot's head,
// which first person shrinks to nothing (0.001) - the beam came out of the eyes, thin as a hair.
//
// Here (game thread, each camera update): the ability is found among the player's (its class), whether it is ready
// (its resource) and on (InputOverrideActive), and that goes to vr.cpp (VRSetDesignator), which has the designator on
// the left hip, takes it with the grip (RB: the ability on), the left trigger A (the strike), the grip let go B (off).
// While it is in the hand and on, vr.cpp aims the game from its tip along the hand (the marker follows it: the game
// traces from the view point the mod gives it) and the beam's start is put there: the laser component made absolute
// (translation, rotation, scale: the head bone's 0.001 scale no longer shrinks it) and its Translation the tip's world
// point. Put away (or the marker gone), the component's own bits and translation go back.
#include "common.h"
#include <math.h>
#include <string.h>

namespace {

// a class or property in TransContent or TransGame (TnAbilityControlArtillery is TransContent's, the marker TransGame's)
uintptr_t FindClass(const char* name)
{
    char path[160];
    sprintf_s(path, "TransContent.%s", name);
    if (uintptr_t c = FindObject(path)) return c;
    sprintf_s(path, "TransGame.%s", name);
    return FindObject(path);
}

int Prop(const char* name, uint32_t* mask = nullptr)
{
    char path[160];
    sprintf_s(path, "TransContent.%s", name);
    int o = PropOffset(path, mask);
    if (o >= 0) return o;
    sprintf_s(path, "TransGame.%s", name);
    return PropOffset(path, mask);
}

struct {
    bool baseOk, ok;
    int tries;
    DWORD at;
    uintptr_t cls;   // TransGame.TnAbilityControlArtillery
    int manager, abilities, managerOwner, owner, resource, resourceData, required;
    int active; uint32_t activeMask;     // TnAbilityInputOverride.InputOverrideActive
    int marker, laser;                   // TnAbilityControlArtillery._ArtilleryMarker, TnArtilleryMarker._LaserParticleComponent
    int absT, absR, absS; uint32_t absTMask, absRMask, absSMask;
    int translation;
} g;

// Cheap base offsets resolved once (no full GObjects scan on maps without artillery).
bool ResolveBase()
{
    if (g.baseOk) return true;
    static bool tried;
    if (tried) return false;
    tried = true;
    g.manager = PropOffset("TransGame.TnPawn.AbilityManager");
    g.abilities = PropOffset("TransGame.TnAbilityManager.Abilities");
    g.managerOwner = PropOffset("TransGame.TnAbilityManager.OwnerPawn");
    g.owner = PropOffset("TransGame.TnAbility.OwnerPawn");
    g.baseOk = g.manager > 0 && g.abilities > 0 && g.managerOwner > 0 && g.owner > 0;
    return g.baseOk;
}

// Resolve artillery-specific offsets ONLY when the pawn actually owns an artillery/Metroplex ability.
bool Resolve()
{
    if (g.ok) return true;
    DWORD now = GetTickCount();
    if (g.at && now - g.at < 3000u) return false;
    g.at = now;
    g.tries++;
    g.cls = FindClass("TnAbilityControlArtillery");
    g.resource = PropOffset("TransGame.TnAbility.CurrentResource");
    g.resourceData = PropOffset("TransGame.TnAbility.CurrentResourceData");
    g.required = PropOffset("TransGame.TnAbility.AbilityResourceData.ResourceRequired");
    g.active = Prop("TnAbilityInputOverride.InputOverrideActive", &g.activeMask);
    g.marker = Prop("TnAbilityControlArtillery._ArtilleryMarker");
    g.laser = Prop("TnArtilleryMarker._LaserParticleComponent");
    g.absT = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &g.absTMask);
    g.absR = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &g.absRMask);
    g.absS = PropOffset("Engine.PrimitiveComponent.AbsoluteScale", &g.absSMask);
    g.translation = PropOffset("Engine.PrimitiveComponent.Translation");
    g.ok = g.baseOk && g.resource > 0 && g.resourceData > 0 &&
           g.required >= 0 && g.active > 0 && g.activeMask && g.marker > 0 && g.laser > 0 && g.absT > 0 && g.absR > 0 &&
           g.absS > 0 && g.translation > 0;
    Log("designator: %s (%u ms, try %d) - InputOverrideActive +0x%X/%X, _ArtilleryMarker +0x%X, _LaserParticleComponent +0x%X, "
        "Absolute +0x%X/%X +0x%X/%X +0x%X/%X, Translation +0x%X", g.ok ? "ready" : "offsets missing - off",
        GetTickCount() - now, g.tries, g.active, g.activeMask, g.marker, g.laser, g.absT, g.absTMask, g.absR, g.absRMask, g.absS,
        g.absSMask, g.translation);

    return g.ok;
}

float ReadF(uintptr_t a, bool* ok)
{
    uint32_t bits = ReadU32(a, ok);
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

// Fast O(4) check on the pawn's own abilities: avoids scanning 70k UObjects on chapters without Metroplex.
uintptr_t FindAbility(uintptr_t pawn, float& current, float& required)
{
    static uintptr_t s_cPawn = 0, s_cData = 0, s_cAbil = 0;
    static unsigned s_cCount = 0;
    static DWORD s_cCheckAt = 0;
    DWORD nowD = GetTickCount();
    if (pawn == s_cPawn && !s_cAbil && s_cCheckAt && (nowD - s_cCheckAt) < 400u) return 0;
    if (!ResolveBase() || !pawn || !IsLiveObject(pawn) || EngineIsMultiplayer(pawn)) return 0;
    uintptr_t m = ReadU32(pawn + g.manager);
    if (!m || !IsLiveObject(m) || ReadU32(m + g.managerOwner) != pawn) return 0;
    uintptr_t data = ReadU32(m + g.abilities);
    unsigned count = ReadU32(m + g.abilities + 4), capacity = ReadU32(m + g.abilities + 8);
    if (!data || count > capacity || capacity > 64) return 0;
    uintptr_t found = 0;
    if (pawn == s_cPawn && data == s_cData && count == s_cCount) {
        if (!s_cAbil) { s_cCheckAt = nowD ? nowD : 1u; return 0; }
        if (IsLiveObject(s_cAbil) && ReadU32(s_cAbil + g.owner) == pawn) found = s_cAbil;
    }
    if (!found) {
        for (unsigned i = 0; i < count; i++) {
            uintptr_t a = ReadU32(data + i * 4);
            if (!a || !IsLiveObject(a) || ReadU32(a + g.owner) != pawn) continue;
            char name[96];
            bool match = ObjName(ObjClass(a), name, sizeof name) &&
                         (strstr(name, "ControlMetroplex") || strstr(name, "ControlArtillery"));
            if (!match && !(g.cls && IsLiveObject(g.cls) && IsA(a, g.cls))) continue;
            found = a;
            break;
        }
        s_cPawn = pawn; s_cData = data; s_cCount = count; s_cAbil = found; s_cCheckAt = nowD ? nowD : 1u;
    }
    if (!found || !Resolve()) return 0;
    bool ok1 = false, ok2 = false;
    current = ReadF(found + g.resource, &ok1);
    required = ReadF(found + g.resourceData + g.required, &ok2);
    if (!ok1 || !ok2 || !isfinite(current) || !isfinite(required)) current = required = 0.0f;
    return found;
}

// the laser component moved: its own bits and translation, to put back
struct {
    uintptr_t comp, cls;
    uint32_t bits[3];
    float t[3];
} g_moved;

void Restore(const char* why)
{
    if (!g_moved.comp) return;
    const uintptr_t c = g_moved.comp;
    if (IsLiveObject(c) && ObjClass(c) == g_moved.cls) {
        const int off[3] = { g.absT, g.absR, g.absS };
        const uint32_t mask[3] = { g.absTMask, g.absRMask, g.absSMask };
        for (int i = 0; i < 3; i++) {   // (only these bits: the rest of the word is the engine's)
            volatile uint32_t* w = (volatile uint32_t*)(c + off[i]);
            *w = (ReadU32(c + off[i]) & ~mask[i]) | (g_moved.bits[i] & mask[i]);
        }
        memcpy((void*)(c + g.translation), g_moved.t, sizeof g_moved.t);
        Log("designator: the beam's start back on the head (%s)", why);
    }
    g_moved = {};
}

void MoveBeam(uintptr_t comp, const float w[3])
{
    if (g_moved.comp != comp) {
        Restore("another beam");
        g_moved.comp = comp;
        g_moved.cls = ObjClass(comp);
        g_moved.bits[0] = ReadU32(comp + g.absT);
        g_moved.bits[1] = ReadU32(comp + g.absR);
        g_moved.bits[2] = ReadU32(comp + g.absS);
        memcpy(g_moved.t, (const void*)(comp + g.translation), sizeof g_moved.t);
        char n[96] = "?";
        ObjName(comp, n, sizeof n);
        Log("designator: the beam (%s) comes out of the designator in the hand: %.0f %.0f %.0f", n, w[0], w[1], w[2]);
    }
    *(volatile uint32_t*)(comp + g.absT) = ReadU32(comp + g.absT) | g.absTMask;
    *(volatile uint32_t*)(comp + g.absR) = ReadU32(comp + g.absR) | g.absRMask;
    *(volatile uint32_t*)(comp + g.absS) = ReadU32(comp + g.absS) | g.absSMask;
    memcpy((void*)(comp + g.translation), w, 12);
}

}   // namespace

void DesignatorUpdate(uintptr_t pawn)
{
    static uintptr_t lastAbility;
    static int lastState = -1;
    bool has = false, ready = false, active = false;
    uintptr_t ability = 0, comp = 0;
    float current = 0.0f, required = 0.0f;
    if (pawn && g_cfg.designator && !CameraSceneOn() && !WeaponsVehicleForm()) {
        ability = FindAbility(pawn, current, required);
        if (ability) {
            has = true;
            ready = current >= required && (current > 0.0f || required > 0.0f);
            active = (ReadU32(ability + g.active) & g.activeMask) != 0;
            uintptr_t marker = active ? ReadU32(ability + g.marker) : 0;
            if (marker && IsLiveObject(marker)) {
                uintptr_t c = ReadU32(marker + g.laser);
                if (c && IsLiveObject(c)) comp = c;
            }
        }
    }
    VRSetDesignator(has, ready, active);
    const int state = (has ? 1 : 0) | (ready ? 2 : 0) | (active ? 4 : 0) | (comp ? 8 : 0);
    if (state != lastState || ability != lastAbility) {
        char n[96] = "-";
        if (ability) ObjName(ability, n, sizeof n);
        Log("designator: %s%s%s%s (resource %.2f of %.2f)", has ? n : "no artillery ability", has ? (ready ? ", ready" : ", not ready") : "",
            active ? ", on (the pad is the ability's)" : "", comp ? ", its beam there" : "", current, required);
        lastState = state;
        lastAbility = ability;
    }
    float tip[3], w[3];
    if (comp && VRDesignatorTip(tip) && CameraVRToWorld(tip, w)) MoveBeam(comp, w);
    else Restore(!comp ? "no beam" : "the designator not in the hand");
}
