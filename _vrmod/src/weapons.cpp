// The player's weapons for the VR weapon wheel (TWFC-VR's weapons.cpp: the list and the switch).
//
// Weapons: Pawn.InvManager's inventory chain (Inventory.Inventory links them). The wheel lists the ones the game's
// "next weapon" button cycles through; choosing one presses that button until it is the weapon in hand (works
// whatever order the game uses). The offsets come from the engine's reflection (PropOffset).
#include "common.h"
#include "vrmath.h"
#include <atomic>
#include <mutex>
#include <wctype.h>
#include <algorithm>
#include <math.h>

bool BodyIsBruticus();   // body.cpp
bool BodyIsGrimlock();   // body.cpp

bool WeaponsNearMountableTurret(uintptr_t pawn);

namespace {

struct {
    bool tried, ok;
    int invManager, weapon, chain, next;
} g_o;

bool Resolve()
{
    if (g_o.tried) return g_o.ok;
    g_o.tried = true;
    g_o.invManager = PropOffset("Engine.Pawn.InvManager");
    g_o.weapon = PropOffset("Engine.Pawn.weapon");   // (the FName is lower case in this build);
    g_o.chain = PropOffset("Engine.InventoryManager.InventoryChain");
    g_o.next = PropOffset("Engine.Inventory.Inventory");
    g_o.ok = g_o.invManager > 0 && g_o.weapon > 0 && g_o.chain > 0 && g_o.next > 0;
    Log("weapons: Pawn.InvManager +%X, Pawn.Weapon +%X, InventoryChain +%X, Inventory.Inventory +%X", g_o.invManager,
        g_o.weapon, g_o.chain, g_o.next);
    return g_o.ok;
}

bool ClassName(uintptr_t o, char* out, int n)
{
    out[0] = 0;
    uintptr_t c = o ? ObjClass(o) : 0;
    return c && ObjName(c, out, n);
}

// "TnWeaponAssaultRifle" -> "Assault Rifle"
void DisplayName(const char* cls, wchar_t* out, size_t n)
{
    const char* s = cls;
    if (!strncmp(s, "TnWeapon", 8) && s[8]) s += 8;
    size_t k = 0;
    for (size_t i = 0; s[i] && k + 2 < n; i++) {
        if (s[i] == '_') { if (k && out[k - 1] != L' ') out[k++] = L' '; continue; }
        if (i && isupper((unsigned char)s[i]) && !isupper((unsigned char)s[i - 1]) && k && out[k - 1] != L' ') out[k++] = L' ';
        out[k++] = (wchar_t)(unsigned char)s[i];
    }
    out[k] = 0;
}

// Never on the wheel: grenades (their own button), melee weapons, the game's "no weapon", carried objects, the
// abilities that are weapons in this game (sentries, drones, jammers...). In vehicle form we allow Plane/Vehicle weapons.
bool OffWheelClass(const char* cls, bool vehicle)
{
    static const char* const kinds[] = { "Grenade", "Empty", "Axe", "Sword", "Club", "Hammer", "Maul", "Mace", "Staff",
                                         "Dagger", "Spear", "Blade", "Melee", "CarryObject", "Ability", "Sentry", "Drone",
                                         "Jammer", "Data", "Equipment", "KillStreak", "Killstreak" };
    // (TnWeaponGrenadeLauncher is a gun - a heavy one, _WeaponType 2 - the thrown grenades are the GrenadeBag)
    if (strstr(cls, "GrenadeLauncher") && (vehicle || !strstr(cls, "Vehicle"))) return false;
    for (const char* k : kinds)
        if (strstr(cls, k)) return true;
    if (!vehicle && (strstr(cls, "Vehicle") || strstr(cls, "Plane"))) return true;
    return false;
}

bool IsExplicitVehicleWeapon(const char* cls)
{
    return cls && (strstr(cls, "Plane") || strstr(cls, "Vehicle") || strstr(cls, "Car") || strstr(cls, "Tank"));
}

bool Contains(void* const* arr, int n, void* v) { for (int i = 0; i < n; i++) if (arr[i] == v) return true; return false; }
void Remember(void** arr, void* v)
{
    if (!v || Contains(arr, 16, v)) return;
    for (int i = 0; i < 16; i++) if (!arr[i]) { arr[i] = v; return; }
    memmove(arr, arr + 1, 15 * sizeof(void*));
    arr[15] = v;
}
void Prune(void** arr, void* const* live, int n)
{
    for (int i = 0; i < 16; i++) if (arr[i] && !Contains(live, n, arr[i])) arr[i] = nullptr;
}

std::mutex g_listMutex;
WeaponList g_list;
void* g_listWeapon[8];             // game objects behind g_list (game thread)
void* g_unreachable[16];           // weapons the "next weapon" button did not reach (for 15 s, or until the inventory
DWORD g_unreachableUntil[16];      // changes: a heavy weapon left out for good after one failed switch went missing)
bool Unreachable(void* v)
{
    DWORD now = GetTickCount();
    for (int i = 0; i < 16; i++)
        if (g_unreachable[i] == v && v) { if ((int)(g_unreachableUntil[i] - now) > 0) return true; g_unreachable[i] = nullptr; }
    return false;
}
void MarkUnreachable(void* v)
{
    Remember(g_unreachable, v);
    for (int i = 0; i < 16; i++) if (g_unreachable[i] == v) g_unreachableUntil[i] = GetTickCount() + 15000;
}
void* g_switchStart;               // weapon in hand when the switch began
void* volatile g_want;             // weapon to switch to (game thread)
volatile long g_wantIndex = -1;    // ... asked for by the wheel (list index; any thread)
int g_tries;
DWORD g_pressAt;
DWORD g_directAt;                  // time of native EngineSetCurrentWeapon attempt
void* g_pressFrom;
volatile long g_pressNext;         // a "next weapon" press wanted by the game thread (read by VR input)
bool g_holsterOwned;               // mod activated native TnInventoryManager.ForceNoWeapon for Empty Hand
uintptr_t g_holsterPawn;
void* g_holsterWeapon;
DWORD g_seenAt;
bool g_formsKnown;                 // TnPawn._CurrentForm / _RobotForm read
volatile bool g_robot;             // the pawn is in robot form (TnPawn._CurrentForm is its _RobotForm)
static volatile int g_nitro = -1;  // the car's nitro is on (TnCarForm._Boosting); -1 = not known (no car form / field)
static volatile bool g_flying;     // the vehicle form flies (a TnPlaneForm: the jets, the Vortex helicopter)
static volatile bool g_heli;       // helicopter flight (Vortex)
static volatile bool g_tank;       // the vehicle form is a tank / siege tank (TnTankForm)
static volatile bool g_trex;       // Grimlock's T-Rex dino form (TnTRexForm: 1st-person giant dino VR, not a vehicle)
static volatile bool g_swordDuel;  // L09 final sword duel (TnWeaponOptimusPrimeSword / TnWeaponMegatronSword)
std::mutex g_equipmentMutex;
uintptr_t g_equipmentPawn;
DWORD g_equipmentTick;
unsigned g_equipmentSlots;
int g_equipmentKind[2];            // the two T.E.C.H. items' kinds (kTech...; vr.cpp draws each its own hologram)
std::vector<uint32_t> g_equipmentIcon[2];   // ... and their icons from the game (straight RGBA, square; empty: none)
int g_equipmentIconSize[2];
unsigned g_equipmentIconVersion[2];
std::atomic<bool> g_mainAbilityReady{ true };
static uintptr_t g_techKnown[2];   // the ability each slot's kind and icon were found for
static char g_techId[2][96];       // exact class|archetype|name for slot 0/1 (for authentic wrist HUD titles & descriptions)

// The game's own icons of the T.E.C.H. items (item 11 of 2026-11-17: "take the items' icons from the game itself - the
// store shows them"): the HUD's Texture2Ds UI_GFxHud_p.AbilityIcon<Name>, 64x64, always loaded. Listed by one pass
// over the objects (a class id each), kept by name and checked before use.
struct GameIcon { char name[64]; uintptr_t tex; };
static std::vector<GameIcon> g_gameIcons;
static uint32_t g_gameIconsObjs = 0;
static void ListGameIcons(bool force = false)
{
    static uintptr_t texClass = FindObject("Texture2D", FindObject("Class"));
    uint32_t total = ObjCount();
    if (!texClass || !total) return;
    // Never re-scan all 150k objects back-to-back within the same level unless forced!
    if (!force && g_gameIconsObjs && (total > g_gameIconsObjs ? (total - g_gameIconsObjs) : (g_gameIconsObjs - total)) < 4000) return;
    g_gameIconsObjs = total;
    g_gameIcons.clear();
    DWORD t0 = GetTickCount();
    static uintptr_t objs[4096];
    static uint16_t ids[4096];
    uint16_t texId = 0xFFFF;
    for (uint32_t first = 0, n; first < total && (n = ObjRun(first, 4096, objs, ids)); first += n)
        for (uint32_t i = 0; i < n; i++) {
            if (ids[i] == 0xFFFF || (texId != 0xFFFF ? ids[i] != texId : ClassById(ids[i]) != texClass)) continue;
            texId = ids[i];
            GameIcon g = {};
            if (!ObjName(objs[i], g.name, sizeof g.name)) continue;
            if (strncmp(g.name, "AbilityIcon", 11) && strncmp(g.name, "ItemThumb", 9) && strncmp(g.name, "Icon_Ability", 12))
                continue;
            g.tex = objs[i];
            g_gameIcons.push_back(g);
        }
    Log("weapons: %zu of the game's ability/thumb icons listed (%lu ms)", g_gameIcons.size(), GetTickCount() - t0);
}

static bool KeyContainsCI(const char* hay, const char* needle)
{
    if (!hay || !hay[0] || !needle || !needle[0]) return false;
    const size_t nlen = strlen(needle);
    for (const char* p = hay; *p; ++p)
        if (!_strnicmp(p, needle, nlen)) return true;
    return false;
}

// The icon for an ability: explicit map for all TFOC T.E.C.H. gadgets first (preferring UI_GFxHud_p.AbilityIcon*),
// then longest prefix/substring match against AbilityIcon* / ItemThumb* / Icon_Ability*. 0 if none.
static uintptr_t GameIconFor(const char* const keys[], int nkeys, char* name, size_t nn)
{
    auto findByExactName = [&](const char* target) -> const GameIcon* {
        const GameIcon* fallback = nullptr;
        for (const GameIcon& g : g_gameIcons) {
            if (_stricmp(g.name, target)) continue;
            char path[160] = "";
            if (ObjPath(g.tex, path, sizeof path) && !_strnicmp(path, "UI_GFxHud_p", 11))
                return &g;
            if (!fallback) fallback = &g;
        }
        return fallback;
    };

    struct ExplicitRule { const char* keySub; const char* cands[3]; };
    static const ExplicitRule kRules[] = {
        { "MinePooper",               { "AbilityIconMinePooper", "ItemThumbMinePooper", nullptr } },
        { "KamikazeMine",             { "AbilityIconMinePooper", "ItemThumbMinePooper", nullptr } },
        { "SpawnDrone",               { "AbilityIconSpawnDrone", "ItemThumbSpawnDrone", nullptr } },
        { "Drone",                    { "AbilityIconSpawnDrone", "ItemThumbSpawnDrone", nullptr } },
        { "RollerSphere",             { "AbilityIconRollerSphereGravityAura", "ItemThumbRollerSphereGravityAura", nullptr } },
        { "GravityAura",              { "AbilityIconRollerSphereGravityAura", "ItemThumbRollerSphereGravityAura", nullptr } },
        { "Decimator",                { "AbilityIconRollerSphereGravityAura", "ItemThumbRollerSphereGravityAura", nullptr } },
        { "OrbitalRecon",             { "AbilityIconOrbitalRecon", "ItemThumbOrbitalRecon", nullptr } },
        { "Beacon",                   { "AbilityIconOrbitalRecon", "ItemThumbOrbitalRecon", nullptr } },
        { "Barrier",                  { "AbilityIconBarrier", "ItemThumbBarrier", nullptr } },
        { "FastAbilityCooldown",      { "AbilityIconFastAbilityCooldown", nullptr, nullptr } },
        { "Intercooler",              { "AbilityIconFastAbilityCooldown", nullptr, nullptr } },
        { "DecreaseHealthRegenDelay", { "ItemThumbDecreaseHealthRegenDelay", "AbilityIconHealthRegen", nullptr } },
        { "HealthRegen",              { "AbilityIconHealthRegen", "ItemThumbHealthRegen", nullptr } },
        { "Recharger",                { "AbilityIconHealthRegen", "ItemThumbHealthRegen", nullptr } },
        { "UltraPowerCore",           { "AbilityIconUltraPowerCore", "AbilityIconSpawnAmmoCrate", nullptr } },
        { "PowerCore",                { "AbilityIconUltraPowerCore", "AbilityIconSpawnAmmoCrate", nullptr } },
        { "SpawnAmmoCrate",           { "AbilityIconSpawnAmmoCrate", "AbilityIconUltraPowerCore", "ItemThumbSpawnAmmoCrate" } },
        { "AmmoCrate",                { "AbilityIconSpawnAmmoCrate", "AbilityIconUltraPowerCore", "ItemThumbSpawnAmmoCrate" } },
        { "SpawnSentry",              { "AbilityIconSpawnSentry", "ItemThumbSpawnSentry", "Icon_AbilitySpawnSentry" } },
        { "RocketTurret",             { "AbilityIconSpawnSentry", "ItemThumbSpawnSentry", "Icon_AbilitySpawnSentry" } },
        { "Sentry",                   { "AbilityIconSpawnSentry", "ItemThumbSpawnSentry", "Icon_AbilitySpawnSentry" } },
        { "Turret",                   { "AbilityIconSpawnSentry", "ItemThumbSpawnSentry", "Icon_AbilitySpawnSentry" } },
        { "Mine",                     { "AbilityIconMinePooper", "ItemThumbMinePooper", nullptr } },
    };

    for (int pass = 0; pass < 2; pass++) {
        if (pass || g_gameIcons.empty()) ListGameIcons(pass > 0);
        const GameIcon* best = nullptr;
        size_t bestScore = 0;

        // 1) Explicit T.E.C.H. gadget map (handles class/archetype mismatches and ItemThumb* textures)
        for (const ExplicitRule& r : kRules) {
            bool matched = false;
            for (int k = 0; k < nkeys && !matched; k++)
                if (KeyContainsCI(keys[k], r.keySub)) matched = true;
            if (!matched) continue;
            for (const char* c : r.cands) {
                if (!c) break;
                if (const GameIcon* g = findByExactName(c)) {
                    char now[64] = "";
                    if (ObjName(g->tex, now, sizeof now) && !strcmp(now, g->name)) {
                        strcpy_s(name, nn, g->name);
                        return g->tex;
                    }
                }
            }
        }

        // 2) Fallback: longest prefix/substring match against AbilityIcon* / ItemThumb* / Icon_Ability*
        for (int k = 0; k < nkeys; k++) {
            const char* x = keys[k];
            if (!_strnicmp(x, "Default__", 9)) x += 9;
            for (const char* pre : { "TnAbility", "TnKillstreak", "Tn" })
                if (!_strnicmp(x, pre, strlen(pre))) { x += strlen(pre); break; }
            for (const GameIcon& g : g_gameIcons) {
                size_t prefLen = !strncmp(g.name, "AbilityIcon", 11) ? 11
                               : !strncmp(g.name, "ItemThumb", 9) ? 9 : 12;
                const char* s = g.name + prefLen;
                size_t l = strlen(s);
                if (l < 3 || !_stricmp(s, "None") || !_stricmp(s, "Unknown")) continue;
                bool prefixOk = !_strnicmp(x, s, l);
                bool subOk = !prefixOk && l >= 5 && KeyContainsCI(x, s);
                if (!prefixOk && !subOk) continue;
                size_t score = l * 4 + (prefLen == 11 ? 2 : 0) + (prefixOk ? 1 : 0);
                if (score > bestScore) {
                    best = &g;
                    bestScore = score;
                }
            }
        }
        if (!best) return 0;
        char now[64] = "";
        if (ObjName(best->tex, now, sizeof now) && !strcmp(now, best->name)) {   // (still that texture)
            strcpy_s(name, nn, best->name);
            return best->tex;
        }
    }
    return 0;
}

// a slot's icon from a texture (0: none - no procedural fallback on wrist HUD)
static void SetEquipmentIcon(unsigned slot, uintptr_t tex, const char* name)
{
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    if (tex && !GameTexturePixels(tex, px, w, h)) {
        Log("weapons: the icon %s not read (%d x %d)", name, w, h);
        px.clear();
        w = h = 0;
    } else if (tex && w > 0 && h > 0 && w != h) {
        // Fit rectangular game icons centered inside a transparent square
        const int sz = std::max(w, h);
        std::vector<uint32_t> sq((size_t)sz * (size_t)sz, 0u);
        const int ox = (sz - w) / 2;
        const int oy = (sz - h) / 2;
        for (int y = 0; y < h; y++)
            memcpy(&sq[(size_t)(y + oy) * (size_t)sz + (size_t)ox], &px[(size_t)y * (size_t)w], (size_t)w * 4);
        px = std::move(sq);
        w = h = sz;
    }
    std::lock_guard<std::mutex> lock(g_equipmentMutex);
    g_equipmentIcon[slot & 1] = std::move(px);
    g_equipmentIconSize[slot & 1] = w;
    g_equipmentIconVersion[slot & 1]++;
}

}  // namespace

bool WeaponsEquipmentIcon(int slot, unsigned& version, std::vector<uint32_t>& rgba, int& size)
{
    std::lock_guard<std::mutex> lock(g_equipmentMutex);
    slot &= 1;
    if (version == g_equipmentIconVersion[slot]) return false;
    version = g_equipmentIconVersion[slot];
    rgba = g_equipmentIcon[slot];
    size = g_equipmentIconSize[slot];
    return true;
}

bool WeaponsEquipmentId(int slot, char* out, int cap)
{
    if (slot < 0 || slot > 1 || !out || cap <= 0) return false;
    std::lock_guard<std::mutex> lock(g_equipmentMutex);
    strncpy_s(out, (size_t)cap, g_techId[slot], _TRUNCATE);
    return out[0] != '\0';
}

// debug "tech icon <slot> <AbilityIcon...|->": the slot shows that icon (test runs; "-": its own item's again)
void WeaponsFakeEquipmentIcon(int slot, const char* name)
{
    slot &= 1;
    if (!strcmp(name, "-")) { g_techKnown[slot] = 0; SetEquipmentIcon(slot, 0, ""); return; }
    if (g_gameIcons.empty()) ListGameIcons();
    uintptr_t tex = 0;
    for (const GameIcon& g : g_gameIcons) if (!_stricmp(g.name, name)) tex = g.tex;
    if (!tex) {   // (a name from the item's class, as an ability would find it)
        char found[64] = "";
        const char* keys[1] = { name };
        tex = GameIconFor(keys, 1, found, sizeof found);
        name = tex ? found : name;
    }
    Log("weapons: debug: the %s pocket shows %s (%08X)", slot ? "defensive" : "offensive", name, (unsigned)tex);
    SetEquipmentIcon(slot, tex, name);
}

static std::atomic<bool> g_holdingFuse{ false };
bool WeaponsHoldingFuse() { return g_holdingFuse.load(std::memory_order_relaxed) || FuseHolding(); }
uintptr_t WeaponsHolsteredWeapon()
{
    return (g_holsterOwned && g_holsterWeapon && IsLiveObject((uintptr_t)g_holsterWeapon)) ? (uintptr_t)g_holsterWeapon : 0;
}

bool WeaponsNearMountableTurret(uintptr_t pawn);

namespace {

// What a T.E.C.H. item is, by its ability's class / archetype / name: the drone, a mine, a barrier or shield, a sentry
// turret, or something else (a cube). Logged once per ability.
static int TechKind(uintptr_t ability, unsigned slot)
{
    uintptr_t* known = g_techKnown;
    static int kinds[2];
    if (slot < 2 && ability == known[slot]) return kinds[slot];
    char cls[128] = "", arch[128] = "", name[128] = "";
    ClassName(ability, cls, sizeof cls);
    uintptr_t a = ObjArchetype(ability);
    if (a) ObjName(a, arch, sizeof arch);
    ObjName(ability, name, sizeof name);
    auto has = [&](const char* key) {
        const char* s[3] = { cls, arch, name };
        for (const char* t : s)
            for (const char* p = t; *p; p++)
                if (!_strnicmp(p, key, strlen(key))) return true;
        return false;
    };
    int kind = has("Drone") ? kTechDrone : has("Mine") ? kTechMine : has("Sentry") || has("Turret") ? kTechSentry :
               has("Barrier") || has("Shield") || has("Wall") ? kTechBarrier : kTechGeneric;
    if (slot < 2) {
        known[slot] = ability;
        kinds[slot] = kind;
        std::lock_guard<std::mutex> lock(g_equipmentMutex);
        snprintf(g_techId[slot], sizeof g_techId[slot], "%s|%s|%s", cls, arch, name);
    }
    const char* keys[3] = { cls, arch, name };
    char icon[64] = "";
    uintptr_t tex = slot < 2 ? GameIconFor(keys, 3, icon, sizeof icon) : 0;
    static const char* names[kTechKinds] = { "a cube", "the drone", "a mine", "a barrier", "a sentry", "the designator" };
    Log("weapons: T.E.C.H. %s item %s (%s, %s) - shown as %s", slot ? "defensive" : "offensive", name, cls,
        arch[0] ? arch : "-", tex ? icon : names[kind]);
    if (slot < 2) SetEquipmentIcon(slot, tex, icon);
    return kind;
}

unsigned ReadEquipmentSlots(uintptr_t pawn, int kinds[2])
{
    if (BodyIsBruticus()) return 0;
    static const int manager = PropOffset("TransGame.TnPawn.AbilityManager");
    static const int abilities = PropOffset("TransGame.TnAbilityManager.Abilities");
    static const int managerOwner = PropOffset("TransGame.TnAbilityManager.OwnerPawn");
    static const int owner = PropOffset("TransGame.TnAbility.OwnerPawn");
    static const int resource = PropOffset("TransGame.TnAbility.CurrentResource");
    static const int resourceData = PropOffset("TransGame.TnAbility.CurrentResourceData");
    static const int required = PropOffset("TransGame.TnAbility.AbilityResourceData.ResourceRequired");
    if (manager <= 0 || abilities <= 0 || managerOwner <= 0 || owner <= 0 || resource <= 0 ||
        resourceData <= 0 || required < 0) return 0;

    uintptr_t m = ReadU32(pawn + manager);
    if (!m || ReadU32(m + managerOwner) != pawn) return 0;
    uintptr_t data = ReadU32(m + abilities);
    unsigned count = ReadU32(m + abilities + 4);
    unsigned capacity = ReadU32(m + abilities + 8);
    if (!data || count > capacity || capacity > 64) return 0;

    // The equipment sits at TnAbility.kBaseEquipmentIndex (the game's constant, read: "4") and the next one - the
    // offensive item (d-pad left), then the defensive one (d-pad right). [0..2] are the character's ability, sprint
    // and the vehicle form's ability (Jazz: Grapple, Sprint, CarNitro; Vortex: Shockwave, Sprint, PlaneDash): reading
    // 2 / 3 (until 2026-11-16) took the vehicle's ability for the offensive item and found no defensive one ever.
    unsigned slots = 0;
    for (unsigned slot = 0; slot < 2; ++slot) {
        unsigned index = kBaseEquipmentIndex + slot;
        if (index >= count) break;
        uintptr_t ability = ReadU32(data + index * sizeof(uint32_t));
        if (!ability || ReadU32(ability + owner) != pawn) {
            std::lock_guard<std::mutex> lock(g_equipmentMutex);
            g_techId[slot][0] = '\0';
            continue;
        }
        kinds[slot] = TechKind(ability, slot);

        bool readCurrent, readRequired;
        uint32_t currentBits = ReadU32(ability + resource, &readCurrent);
        uint32_t requiredBits = ReadU32(ability + resourceData + required, &readRequired);
        float current, minimum;
        memcpy(&current, &currentBits, sizeof current);
        memcpy(&minimum, &requiredBits, sizeof minimum);
        if (readCurrent && readRequired && current > 0 && minimum >= 0 && current >= minimum)
            slots |= 1u << slot;
    }
    return slots;
}

static bool ContainsNoCase(const char* hay, const char* needle)
{
    if (!hay || !needle || !needle[0]) return false;
    const size_t nlen = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        if (_strnicmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static bool ReadMainAbilityReady(uintptr_t pawn)
{
    static int manager = -2, abilities = -1, managerOwner = -1, owner = -1, resource = -1, resourceData = -1, required = -1;
    static int isActOff = -1;
    static uint32_t isActMask = 0;
    if (manager == -2) {
        manager = PropOffset("TransGame.TnPawn.AbilityManager");
        abilities = PropOffset("TransGame.TnAbilityManager.Abilities");
        managerOwner = PropOffset("TransGame.TnAbilityManager.OwnerPawn");
        owner = PropOffset("TransGame.TnAbility.OwnerPawn");
        resource = PropOffset("TransGame.TnAbility.CurrentResource");
        resourceData = PropOffset("TransGame.TnAbility.CurrentResourceData");
        required = PropOffset("TransGame.TnAbility.AbilityResourceData.ResourceRequired");
        isActOff = PropOffset("TransGame.TnAbility._IsActive", &isActMask);
        if (isActOff < 0 || !isActMask) isActOff = PropOffset("TransGame.TnAbility.bIsActive", &isActMask);
    }
    if (manager <= 0 || abilities <= 0 || managerOwner <= 0 || owner <= 0 || resource <= 0 ||
        resourceData <= 0 || required < 0)
        return true;

    uintptr_t m = ReadU32(pawn + manager);
    if (!m || ReadU32(m + managerOwner) != pawn) return true;
    uintptr_t data = ReadU32(m + abilities);
    unsigned count = ReadU32(m + abilities + 4);
    unsigned capacity = ReadU32(m + abilities + 8);
    if (!data || count == 0 || count > capacity || capacity > 64) return true;

    const unsigned scanN = count < 4u ? count : 4u;
    const bool isBrut = BodyIsBruticus();
    uintptr_t chosen = 0;
    unsigned chosenIdx = 0;
    char chosenCls[96] = "";
    for (unsigned idx = 0; idx < scanN; ++idx) {
        uintptr_t ab = ReadU32(data + idx * sizeof(uint32_t));
        if (!ab || ReadU32(ab + owner) != pawn) continue;
        char cls[96] = "", nm[96] = "";
        ClassName(ab, cls, sizeof cls);
        ObjName(ab, nm, sizeof nm);
        if (!chosen) {
            chosen = ab;
            chosenIdx = idx;
            strcpy_s(chosenCls, cls[0] ? cls : nm);
        }
        if (isBrut && (ContainsNoCase(cls, "Shockwave") || ContainsNoCase(cls, "GroundSlam") ||
                       ContainsNoCase(nm, "Shockwave") || ContainsNoCase(nm, "GroundSlam"))) {
            chosen = ab;
            chosenIdx = idx;
            strcpy_s(chosenCls, cls[0] ? cls : nm);
            break;
        }
    }
    if (!chosen) return true;

    bool readCurrent = false, readRequired = false;
    uint32_t currentBits = ReadU32(chosen + resource, &readCurrent);
    uint32_t requiredBits = ReadU32(chosen + resourceData + required, &readRequired);
    float current = 0.0f, minimum = 0.0f;
    memcpy(&current, &currentBits, sizeof current);
    memcpy(&minimum, &requiredBits, sizeof minimum);
    bool activeNow = false;
    if (isActOff > 0 && isActMask) {
        bool okAct = false;
        uint32_t abits = ReadU32(chosen + isActOff, &okAct);
        if (okAct && (abits & isActMask)) activeNow = true;
    }

    const bool ready = (!readCurrent || !readRequired || minimum < 0.0f)
        ? true
        : (!activeNow && current >= minimum - 1e-3f);

    static uintptr_t s_logPawn = 0, s_logAb = 0;
    static bool s_logReady = true;
    if (pawn != s_logPawn || chosen != s_logAb) {
        s_logPawn = pawn;
        s_logAb = chosen;
        s_logReady = ready;
        Log("weapons: main ability [%u] %s (res=%.1f req=%.1f active=%d ready=%d)",
            chosenIdx, chosenCls[0] ? chosenCls : "?", current, minimum, activeNow ? 1 : 0, ready ? 1 : 0);
    } else if (isBrut && ready != s_logReady) {
        s_logReady = ready;
        Log("weapons: Bruticus main ability %s (res=%.1f req=%.1f active=%d)",
            ready ? "READY" : "COOLDOWN", current, minimum, activeNow ? 1 : 0);
    }
    return ready;
}

// The weapon in hand: Pawn.Weapon, or (it can stay empty in this game) the robot form's
// TnRobotForm._ArmAttachmentManager._CurrentWeapon - the gun the body code sees in the hand.
void* CurrentWeapon(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return nullptr;
    if (uint32_t w = ReadU32(pawn + g_o.weapon)) {
        if (IsLiveObject(w)) return (void*)(uintptr_t)w;
    }
    static int robotForm = -2, aam, cur;
    if (robotForm == -2) {
        robotForm = PropOffset("TransGame.TnPawn._RobotForm");
        aam = PropOffset("TransGame.TnRobotForm._ArmAttachmentManager");
        cur = PropOffset("TransGame.TnArmAttachmentManager._CurrentWeapon");
    }
    if (robotForm <= 0 || aam <= 0 || cur <= 0) return nullptr;
    uint32_t form = ReadU32(pawn + robotForm);
    uint32_t m = (form && IsLiveObject(form)) ? ReadU32(form + aam) : 0;
    uint32_t w = (m && IsLiveObject(m)) ? ReadU32(m + cur) : 0;
    return (w && IsLiveObject(w)) ? (void*)(uintptr_t)w : nullptr;
}


void UpdateList(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn)) return;
    static int weaponTypeOff = -2;
    if (weaponTypeOff == -2) {
        weaponTypeOff = PropOffset("TransGame.TnWeapon._WeaponType");
        Log("weapons: TnWeapon._WeaponType +%X", weaponTypeOff);
    }
    void* cur = CurrentWeapon(pawn);
    {
        bool isFuse = false;
        if (cur && IsLiveObject((uintptr_t)cur)) {
            char fCls[128] = "";
            if (ClassName((uintptr_t)cur, fCls, sizeof fCls) && strstr(fCls, "Fuse")) isFuse = true;
            else if (weaponTypeOff > 0 && (ReadU32((uintptr_t)cur + weaponTypeOff) & 0xFF) == 5) isFuse = true;
        }
        g_holdingFuse.store(isFuse, std::memory_order_relaxed);
    }
    uintptr_t rawInv = ReadU32(pawn + g_o.invManager);
    uintptr_t inv = (rawInv && IsLiveObject(rawInv)) ? rawInv : 0;
    void* live[17] = {};
    int n = 0;
    for (uintptr_t w = inv ? ReadU32(inv + g_o.chain) : 0; w && IsLiveObject(w) && n < 16; w = ReadU32(w + g_o.next))
        live[n++] = (void*)w;
    if (cur && IsLiveObject((uintptr_t)cur) && n < 16 && !Contains(live, n, cur)) live[n++] = cur;   // (the gun in hand is always on the wheel's list)
    if (g_holsterOwned && g_holsterWeapon && IsLiveObject((uintptr_t)g_holsterWeapon) && n < 16 && !Contains(live, n, g_holsterWeapon))
        live[n++] = g_holsterWeapon;
    // a new weapon picked up (or one dropped): every one is tried again
    static uintptr_t chainSum;
    const bool vehicle = g_formsKnown && !g_robot;
    uintptr_t sum = (uintptr_t)n ^ (vehicle ? 0x55AAu : 0u);
    for (int i = 0; i < n; i++) sum = sum * 31 + (uintptr_t)live[i];
    if (sum != chainSum) { chainSum = sum; memset(g_unreachable, 0, sizeof g_unreachable); }
    if (n) Prune(g_unreachable, live, n);
    auto getWT = [&](void* w) -> uint8_t {
        return (weaponTypeOff > 0 && w) ? (uint8_t)(ReadU32((uintptr_t)w + weaponTypeOff) & 0xFF) : 0;
    };
    bool hasExplicitVeh = false;
    if (vehicle) {
        for (int i = 0; i < n; i++) {
            char cls[128];
            uint8_t wt = getWT(live[i]);
            if (ClassName((uintptr_t)live[i], cls, sizeof cls) && !OffWheelClass(cls, true) &&
                (IsExplicitVehicleWeapon(cls) || wt == 6)) {
                hasExplicitVeh = true;
                break;
            }
        }
    }
    WeaponList l;
    l.known = (inv != 0 && IsLiveObject(inv));
    void* ptrs[8] = {};
    char text[512] = {}, left[512] = {};
    for (int i = 0; i < n && l.count < 8; i++) {
        char cls[128];
        if (!ClassName((uintptr_t)live[i], cls, sizeof cls)) continue;
        uint8_t wt = getWT(live[i]);
        bool skip = OffWheelClass(cls, vehicle) || Unreachable(live[i]);
        // In robot form, exclude vehicle/mounted weapons (wt >= 3, e.g. TnWeaponSwindleRockets t6, turrets t8) unless actively held
        if (!skip && !vehicle && wt >= 3 && live[i] != cur) skip = true;
        if (!skip && vehicle && hasExplicitVeh && !IsExplicitVehicleWeapon(cls) && wt != 6 && live[i] != cur) skip = true;
        if (skip) {
            if (strlen(left) + strlen(cls) + 3 < sizeof left) { if (left[0]) strcat_s(left, ", "); strcat_s(left, cls); }
            continue;
        }
        if (live[i] == cur) l.current = l.count;
        l.weaponType[l.count] = wt;
        DisplayName(cls, l.name[l.count], 40);
        ptrs[l.count++] = live[i];
        char tag[160];
        sprintf_s(tag, "%s(t%u)", cls, (unsigned)wt);
        if (strlen(text) + strlen(tag) + 3 < sizeof text) { if (text[0]) strcat_s(text, ", "); strcat_s(text, tag); }
    }
    memcpy(g_listWeapon, ptrs, sizeof ptrs);
    static char shown[1100];
    char all[1100];
    sprintf_s(all, "%s%s%s (in hand: %s%s)", text[0] ? text : "nothing", left[0] ? "; left out: " : "", left,
              cur ? "a weapon" : "nothing", vehicle ? ", vehicle" : "");
    if (strcmp(all, shown)) {
        strcpy_s(shown, all);
        Log("weapons: the wheel lists %s", all);
    }
    std::lock_guard<std::mutex> lock(g_listMutex);
    g_list = l;
}

static bool IsMountedTurretWeaponClass(const char* cls)
{
    if (!cls || !cls[0]) return false;
    return !strncmp(cls, "TnWeaponMounted", 15) ||
           strstr(cls, "MetroplexTurret") != nullptr ||
           strstr(cls, "MountableTurret") != nullptr ||
           strstr(cls, "TurretWeapon") != nullptr;
}

static uintptr_t WeaponsTurretInInventory(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn) || g_o.invManager <= 0) return 0;
    uintptr_t inv = ReadU32(pawn + g_o.invManager);
    if (!inv || !IsLiveObject(inv)) return 0;
    int guard = 0;
    for (uintptr_t w = ReadU32(inv + g_o.chain); w && IsLiveObject(w); w = ReadU32(w + g_o.next)) {
        char cls[128] = "";
        if (ClassName(w, cls, sizeof cls) && IsMountedTurretWeaponClass(cls)) return w;
        if (++guard > 64) break;
    }
    return 0;
}

void UpdateEmptyHand(uintptr_t pawn, bool robot, DWORD now)
{
    static int forceOff = -2;
    static uint32_t forceMask;
    if (forceOff == -2) {
        forceOff = PropOffset("TransGame.TnInventoryManager.ForceNoWeapon", &forceMask);
        Log("weapons: TnInventoryManager.ForceNoWeapon +%X/%X", forceOff, forceMask);
    }
    if (!pawn || !IsLiveObject(pawn) || forceOff <= 0 || !forceMask) return;
    uintptr_t inv = (pawn && g_o.invManager > 0) ? ReadU32(pawn + g_o.invManager) : 0;
    if (!inv || !IsLiveObject(inv)) { g_holsterOwned = false; g_holsterWeapon = nullptr; return; }
    // Bruticus's flamethrower, Grimlock's sword/shield, L09 sword duel, and mounted turrets do not use standard
    // TnArmAttachmentManager holstering; drive native game holster/draw for all standard Cybertronians!
    void* cur = CurrentWeapon(pawn);
    if (!VRRightEmpty() && !g_holsterOwned && cur) return;
    char curCls[96] = "", charNm[64] = "";
    if (cur && IsLiveObject((uintptr_t)cur)) ClassName((uintptr_t)cur, curCls, sizeof curCls);
    BodyCharacterName(charNm, sizeof charNm);
    const bool specialChar = BodyIsBruticus() || BodyIsGrimlock() ||
                             strstr(charNm, "Bruticus") || strstr(charNm, "Grimlock") ||
                             strstr(curCls, "Bruticus") || strstr(curCls, "Grimlock");
    const bool curIsFuse = curCls[0] && strstr(curCls, "Fuse") != nullptr;
    const bool curIsTurret = curCls[0] && strstr(curCls, "Turret") != nullptr;
    const uintptr_t invTurretWep = WeaponsTurretInInventory(pawn);
    const bool nearTurret = WeaponsNearMountableTurret(pawn);
    const bool holdingFuseNow = WeaponsHoldingFuse() || curIsFuse;
    static uintptr_t s_seenPawn = 0;
    static DWORD s_seenPawnAt = 0;
    if (pawn != s_seenPawn) {
        s_seenPawn = pawn;
        s_seenPawnAt = now;
    }
    const bool pawnJustSpawned = (now - s_seenPawnAt) < 250u;
    bool wantEmpty = robot && !specialChar && !WeaponsSwordDuel() &&
                     !WeaponsMountedTurret(pawn) && !WeaponsTurretMounting(pawn) && !curIsTurret &&
                     !invTurretWep && !nearTurret &&
                     !WeaponsTransforming() && !CameraSceneOn() && !CameraCinematic() &&
                     !CameraGrappleActive() && !holdingFuseNow && VRRightEmpty() &&
                     !(pawnJustSpawned && !g_holsterOwned);
    if (g_holsterOwned && pawn != g_holsterPawn) {
        g_holsterOwned = false;
        g_holsterWeapon = nullptr;
    }
    static DWORD s_reholsterAt = 0;
    if (wantEmpty && !g_holsterOwned) {
        bool okB = false;
        uint32_t bits = ReadU32(inv + forceOff, &okB);
        if (okB && !(bits & forceMask)) {
            g_holsterOwned = true;
            g_holsterPawn = pawn;
            g_holsterWeapon = (cur && IsLiveObject((uintptr_t)cur)) ? cur : nullptr;
            *(volatile uint32_t*)(inv + forceOff) = bits | forceMask;
            if (g_holsterWeapon) EngineSetCurrentWeapon(inv, 0);
            Log("weapons: native empty-hand holster ON (saved %08X)", (unsigned)(uintptr_t)g_holsterWeapon);
        }
    } else if (wantEmpty && g_holsterOwned) {
        bool okB = false;
        uint32_t bits = ReadU32(inv + forceOff, &okB);
        const bool curLive = cur && IsLiveObject((uintptr_t)cur);
        if (okB && (!(bits & forceMask) || curLive)) {
            if (curLive && g_holsterWeapon && cur != g_holsterWeapon && !curIsFuse && !curIsTurret) {
                *(volatile uint32_t*)(inv + forceOff) = bits & ~forceMask;
                VRClearRightEmpty();
                g_holsterOwned = false;
                g_holsterWeapon = nullptr;
                Log("weapons: new weapon %08X picked up while empty-hand -> auto-equipped", (unsigned)(uintptr_t)cur);
            } else {
                if (!(bits & forceMask)) *(volatile uint32_t*)(inv + forceOff) = bits | forceMask;
                if (curLive && (now - s_reholsterAt) >= 120u) {
                    s_reholsterAt = now;
                    if (!g_holsterWeapon || !IsLiveObject((uintptr_t)g_holsterWeapon)) g_holsterWeapon = cur;
                    EngineSetCurrentWeapon(inv, 0);
                    Log("weapons: native empty-hand re-holstered %08X (post-scene/script override)", (unsigned)(uintptr_t)cur);
                }
            }
        }
    } else if (!wantEmpty && g_holsterOwned) {
        bool okB = false;
        uint32_t bits = ReadU32(inv + forceOff, &okB);
        if (okB) *(volatile uint32_t*)(inv + forceOff) = bits & ~forceMask;
        void* restore = g_want ? g_want : g_holsterWeapon;
        const bool pauseForOverride = VRRightEmpty() && !g_want &&
            (CameraSceneOn() || CameraCinematic() || WeaponsMountedTurret(pawn) || WeaponsTurretMounting(pawn) ||
             curIsTurret || invTurretWep != 0 || nearTurret || holdingFuseNow || WeaponsTransforming() || CameraGrappleActive());
        const bool curAlreadyEquipped = !g_want && cur && IsLiveObject((uintptr_t)cur);
        if (!pauseForOverride && !curAlreadyEquipped && robot && restore && IsLiveObject((uintptr_t)restore)) {
            if (EngineSetCurrentWeapon(inv, (uintptr_t)restore)) {
                g_directAt = now;
                g_pressAt = now;
                g_pressFrom = CurrentWeapon(pawn);
            }
        }
        Log("weapons: native empty-hand holster OFF (%s %08X)",
            pauseForOverride ? "override pause, no draw" : curAlreadyEquipped ? "kept newly equipped weapon, skip" : "restoring",
            (unsigned)(uintptr_t)restore);
        g_holsterOwned = false;
        g_holsterWeapon = nullptr;
    }
    if (robot && !WeaponsTransforming() && !CameraCinematic() && !CameraSceneOn() && invTurretWep && !cur) {
        static DWORD s_turReequipAt = 0;
        bool okB = false;
        uint32_t bits = ReadU32(inv + forceOff, &okB);
        if (okB && (bits & forceMask)) *(volatile uint32_t*)(inv + forceOff) = bits & ~forceMask;
        if (now - s_turReequipAt >= 250u) {
            s_turReequipAt = now;
            if (EngineSetCurrentWeapon(inv, invTurretWep)) {
                Log("weapons: re-equipped holstered turret weapon %08X after boarding", (unsigned)invTurretWep);
            }
        }
    }
}

void UpdateSwitch(uintptr_t pawn, DWORD now)
{
    void* want = g_want;
    if (!want || !pawn || !IsLiveObject(pawn)) return;
    if (!IsLiveObject((uintptr_t)want)) { g_want = nullptr; g_directAt = 0; return; }
    void* cur = CurrentWeapon(pawn);
    if (cur == want) { g_want = nullptr; g_directAt = 0; return; }
    // back where we started (a whole round of "next weapon") or out of tries: that weapon cannot be reached this
    // way - stop, and leave it out of the wheel from now on
    if (g_tries <= 0 || (g_pressAt && !g_directAt && cur == g_switchStart && cur != g_pressFrom)) {
        MarkUnreachable(want);
        char cls[128] = "?";
        ClassName((uintptr_t)want, cls, sizeof cls);
        Log("weapons: cannot switch to %s (%d presses) - left out of the wheel for 15 s", cls, 10 - g_tries);
        g_want = nullptr;
        g_directAt = 0;
        return;
    }
    if (!g_pressAt) {
        g_switchStart = cur;
        // Try native Engine.InventoryManager.SetCurrentWeapon directly first for an instant single-step switch
        // with the game's full authentic Cybertronian transformation animation.
        uintptr_t inv = ReadU32(pawn + g_o.invManager);
        if (inv && IsLiveObject(inv) && ObjClass(inv) && EngineSetCurrentWeapon(inv, (uintptr_t)want)) {
            g_directAt = now;
            g_pressAt = now;
            g_pressFrom = cur;
            return;
        }
    }
    // Wait up to 650 ms for direct SetCurrentWeapon's equip/unequip animation before falling back to Y pulse.
    if (g_directAt) {
        if (now - g_directAt < 650) return;
        g_directAt = 0;
        if (cur != g_pressFrom) { g_pressFrom = cur; g_pressAt = now; return; }
    }
    // one press at a time: wait until the weapon has changed (or a second has passed)
    if (g_pressAt && cur == g_pressFrom && now - g_pressAt < 2000) return;
    if (g_pressAt && now - g_pressAt < 250) return;
    g_pressNext = 1;
    g_pressAt = now;
    g_pressFrom = cur;
    g_tries--;
}

}  // namespace

static std::mutex g_handMutex;
static char g_handName[128];     // the class of the weapon in hand ("" none)
static int g_handVersion;        // changes with it
static char g_formName[160];     // the vehicle form ("<class>" or "<class>.<archetype>"; "" in robot form)
static int g_formVersion;        // changes with it

static void CallFlashUpdateTransformSafe(uintptr_t utAddr, uintptr_t primComp)
{
    __try {
        typedef void(__thiscall* PFN_UpdateTransform)(void* primComp);
        ((PFN_UpdateTransform)utAddr)((void*)primComp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static uintptr_t GetFlashUpdateTransformAddr()
{
    static int checked = 0;
    static uintptr_t addr = 0;
    if (!checked) {
        checked = 1;
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        uintptr_t ut = base ? (base + 0x337770u) : 0;
        const uint8_t kUtSig[6] = { 0x83, 0xEC, 0x1C, 0x56, 0x8B, 0xF1 };
        if (ut && memcmp((const void*)ut, kUtSig, sizeof kUtSig) == 0) addr = ut;
    }
    return addr;
}

// ---- the muzzle flash: a particle effect right at the gun's muzzle, in front of the eyes ----
// The flash is a HmParticleSystemComponent spawned under the pawn by its HmParticleEffectManagerComponent (it is in
// none of the actor's component arrays); its Template (+0x1E4) is named "...MuzzleFlash...". Discovered once and
// pinned strictly to BodyWeaponMuzzleWorldTransform on EVERY frame (AbsoluteTranslation|Rotation + LocalToWorld +
// UpdateTransform) so muzzle flashes ALWAYS appear right at the 3D gun barrel tip!
static void FlashScan(uintptr_t pawn, bool robot, uintptr_t formObj)
{
    static int tmplOff = -2, scaleOff = -2, transOff = -1, rotOff = -1, l2wOff = -1;
    static int absTOff = -1, absROff = -1, reattOff = -1;
    static uint32_t absTMask = 0, absRMask = 0, reattMask = 0;
    static uintptr_t cls;
    if (tmplOff == -2) {
        tmplOff  = PropOffset("Engine.ParticleSystemComponent.Template");
        scaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
        transOff = PropOffset("Engine.PrimitiveComponent.Translation");
        rotOff   = PropOffset("Engine.PrimitiveComponent.Rotation");
        l2wOff   = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
        absTOff  = PropOffset("Engine.PrimitiveComponent.AbsoluteTranslation", &absTMask);
        absROff  = PropOffset("Engine.PrimitiveComponent.AbsoluteRotation", &absRMask);
        reattOff = PropOffset("Engine.ActorComponent.bNeedsReattach", &reattMask);
        if (tmplOff <= 0) tmplOff = 0x1E4;
        if (scaleOff <= 0) scaleOff = 0x1A8;
        Log("weapons: muzzle flash: Template +%X, Scale +%X, Trans +%X, Rot +%X, L2W +%X",
            tmplOff, scaleOff, transOff, rotOff, l2wOff);
    }
    static DWORD s_clsTryAt = 0;
    if (!cls) {
        DWORD now = GetTickCount();
        if (s_clsTryAt && now - s_clsTryAt < 10000) return;
        s_clsTryAt = now ? now : 1;
        cls = FindObject("HM_Engine.HmParticleSystemComponent");
        if (!cls) return;
    }
    static uint32_t cursor;
    static uintptr_t lastPawn, s_lastScanWep;
    static DWORD s_scanUntil = 0;
    const DWORD now = GetTickCount();
    uintptr_t curWep = (uintptr_t)CurrentWeapon(pawn);
    if (pawn != lastPawn) { lastPawn = pawn; cursor = 0; s_lastScanWep = curWep; s_scanUntil = now + 3000; }
    else if (curWep != s_lastScanWep) { s_lastScanWep = curWep; s_scanUntil = now + 3000; }

    const bool applyScale = (g_cfg.muzzleFlashScale > 0.0f && fabsf(g_cfg.muzzleFlashScale - 1.0f) >= 0.01f);
    const float targetRobot = applyScale ? fminf(fmaxf(g_cfg.muzzleFlashScale, 0.05f), 2.0f) : 1.0f;
    // Vehicle / Swindle turret flashes sit close to the seat/hood and blind in VR: cap them aggressively
    const float targetScale = robot ? targetRobot : fminf(targetRobot, 0.18f);

    float muzP[3] = {}, muzAxes[9] = {};
    int muzR[3] = {};
    const bool haveMuz = robot && BodyWeaponMuzzleWorldTransform(muzP, muzR, muzAxes);
    const uintptr_t utAddr = GetFlashUpdateTransformAddr();

    struct CachedFlash {
        uintptr_t comp = 0;
        uint32_t origAbsT = 0, origAbsR = 0;
        float origScale = 1.0f;
        bool saved = false;
    };
    static uintptr_t loggedT[16];
    static int loggedN = 0;
    static CachedFlash cachedComps[32];
    static int cachedN = 0;
    static uintptr_t s_lastCachePawn = 0;
    static bool s_lastCacheRobot = true;
    auto restoreFlashComp = [&](const CachedFlash& cf) {
        if (!cf.saved || !cf.comp || !IsLiveObject(cf.comp) || ObjClass(cf.comp) != cls) return;
        if (absTOff > 0 && absTMask)
            *(volatile uint32_t*)(cf.comp + absTOff) = (ReadU32(cf.comp + absTOff) & ~absTMask) | (cf.origAbsT & absTMask);
        if (absROff > 0 && absRMask)
            *(volatile uint32_t*)(cf.comp + absROff) = (ReadU32(cf.comp + absROff) & ~absRMask) | (cf.origAbsR & absRMask);
        if (scaleOff > 0 && isfinite(cf.origScale) && cf.origScale > 0.01f && cf.origScale < 20.0f)
            *(volatile float*)(cf.comp + scaleOff) = cf.origScale;
    };
    auto isAttachedComp = [](uintptr_t comp) -> bool {
        if (!comp || !IsLiveObject(comp)) return false;
        bool okS = false, okF = false;
        uint32_t sc = ReadU32(comp + 0x30, &okS);
        uint32_t fl = ReadU32(comp + 0x38, &okF);
        return okS && okF && sc >= 0x10000u && (fl & 1u) != 0u;
    };
    auto pinFlashComp = [&](CachedFlash& cf, bool firstSeen) {
        uintptr_t o = cf.comp;
        if (!o || !IsLiveObject(o)) return;
        if (!cf.saved) {
            cf.origAbsT = (absTOff > 0) ? ReadU32(o + absTOff) : 0;
            cf.origAbsR = (absROff > 0) ? ReadU32(o + absROff) : 0;
            float s0 = 1.0f;
            if (scaleOff > 0) ReadMem(o + scaleOff, &s0, 4);
            cf.origScale = (isfinite(s0) && s0 > 0.01f && s0 < 20.0f) ? s0 : 1.0f;
            cf.saved = true;
        }
        float curScale = 1.0f;
        if (scaleOff > 0) ReadMem(o + scaleOff, &curScale, 4);
        if (applyScale || !robot) {
            if (scaleOff > 0 && fabsf(curScale - targetScale) > 0.02f) WriteMemSafe(o + scaleOff, &targetScale, 4);
        } else if (cf.saved && scaleOff > 0 && fabsf(curScale - cf.origScale) > 0.02f) {
            WriteMemSafe(o + scaleOff, &cf.origScale, 4);
        }
        if (BodyIsManagedWeaponFX(o)) return;
        if (haveMuz && transOff > 0 && rotOff > 0 && l2wOff > 0) {
            float effSc = 1.0f;
            if (scaleOff <= 0 || !ReadMem(o + scaleOff, &effSc, 4) || !isfinite(effSc) || !(effSc > 0.01f && effSc < 10.0f)) effSc = targetScale;
            float tipP[3] = {
                muzP[0] + muzAxes[0] * 4.0f,
                muzP[1] + muzAxes[1] * 4.0f,
                muzP[2] + muzAxes[2] * 4.0f
            };
            if (absTOff > 0 && absTMask) {
                bool okAT = false;
                uint32_t av = ReadU32(o + absTOff, &okAT);
                if (okAT) *(volatile uint32_t*)(o + absTOff) = av | absTMask;
            }
            if (absROff > 0 && absRMask) {
                bool okAR = false;
                uint32_t av = ReadU32(o + absROff, &okAR);
                if (okAR) *(volatile uint32_t*)(o + absROff) = av | absRMask;
            }
            WriteMemSafe(o + transOff, tipP, 12);
            WriteMemSafe(o + rotOff, muzR, 12);
            float l2w[16] = {
                muzAxes[0] * effSc, muzAxes[1] * effSc, muzAxes[2] * effSc, 0.0f,
                muzAxes[3] * effSc, muzAxes[4] * effSc, muzAxes[5] * effSc, 0.0f,
                muzAxes[6] * effSc, muzAxes[7] * effSc, muzAxes[8] * effSc, 0.0f,
                tipP[0],            tipP[1],            tipP[2],            1.0f
            };
            WriteMemSafe(o + l2wOff, l2w, sizeof l2w);
            if (isAttachedComp(o)) {
                if (utAddr) CallFlashUpdateTransformSafe(utAddr, o);
                else if (firstSeen && reattOff > 0 && reattMask) {
                    bool okR = false;
                    uint32_t rv = ReadU32(o + reattOff, &okR);
                    if (okR) *(volatile uint32_t*)(o + reattOff) = rv | reattMask;
                }
            }
        }
    };

    if (pawn != s_lastCachePawn || robot != s_lastCacheRobot) {
        for (int ci = 0; ci < cachedN; ++ci) restoreFlashComp(cachedComps[ci]);
        s_lastCachePawn = pawn;
        s_lastCacheRobot = robot;
        cachedN = 0;
        loggedN = 0;
    }
    auto isFlashTemplate = [&](const char* name) -> bool {
        bool fl = (strstr(name, "Muzzle") || strstr(name, "Flash")) &&
                  !strstr(name, "Tracer") && !strstr(name, "Hit") && !strstr(name, "Impact") && !strstr(name, "Explosion");
        if (!fl && !robot)
            fl = strstr(name, "Turret") || strstr(name, "Tracer") || strstr(name, "Auto") ||
                 strstr(name, "Cannon") || strstr(name, "Fire");
        return fl;
    };
    // Keep EVERY previously discovered pooled muzzle flash component pinned to the barrel tip on EVERY frame,
    // while evicting & restoring recycled HmParticleEffectManagerComponent slots immediately if their Template/Outer changed!
    int wr = 0;
    for (int ci = 0; ci < cachedN; ci++) {
        CachedFlash cf = cachedComps[ci];
        uintptr_t o = cf.comp;
        if (!o || !IsLiveObject(o) || ObjClass(o) != cls) continue;
        uintptr_t outer = ObjOuter(o);
        if (outer != pawn && (!curWep || outer != curWep) && (!formObj || outer != formObj)) {
            restoreFlashComp(cf);
            continue;
        }
        uintptr_t t = ReadU32(o + tmplOff);
        char tmplNm[128] = "";
        if (!t || !IsLiveObject(t) || !ObjName(t, tmplNm, sizeof tmplNm) || !isFlashTemplate(tmplNm)) {
            restoreFlashComp(cf);
            continue;
        }
        cachedComps[wr] = cf;
        pinFlashComp(cachedComps[wr], false);
        wr++;
    }
    cachedN = wr;

    static unsigned s_lastFlashShot = 0;
    XINPUT_GAMEPAD flPad = {};
    unsigned curFlashShot = WeaponsShotCount();
    const bool shotFired = (curFlashShot != s_lastFlashShot);
    s_lastFlashShot = curFlashShot;
    if ((VRGetPad(flPad) && flPad.bRightTrigger > 20) || shotFired) s_scanUntil = now + 2000;
    static uintptr_t s_scanWep = 0;
    static bool s_scanRobot = true;
    static bool s_oneShotDone = false;
    if (curWep != s_scanWep || robot != s_scanRobot) {
        s_scanWep = curWep;
        s_scanRobot = robot;
        s_oneShotDone = false;
        cursor = 0;
    }
    const bool wantScan = WeaponsAnimActive() || (s_scanUntil && (int)(s_scanUntil - now) > 0) || (!s_oneShotDone && cachedN == 0);
    if (!wantScan) return;
    uint32_t n = ObjCount();
    const int budget = WeaponsAnimActive() ? 512 : 256;
    for (int k = 0; k < budget && cursor < n; k++, cursor++) {
        uintptr_t o = ObjAt(cursor);
        if (!o || !IsLiveObject(o) || ObjClass(o) != cls) continue;
        uintptr_t outer = ObjOuter(o);
        if (outer != pawn && (!curWep || outer != curWep) && (!formObj || outer != formObj)) continue;
        uintptr_t t = ReadU32(o + tmplOff);
        char name[128] = "";
        if (!t || !IsLiveObject(t) || !ObjName(t, name, sizeof name)) continue;
        if (!isFlashTemplate(name)) continue;
        int idx = -1;
        for (int ci = 0; ci < cachedN; ci++) if (cachedComps[ci].comp == o) { idx = ci; break; }
        bool known = (idx >= 0);
        if (!known && cachedN < 32) {
            idx = cachedN++;
            cachedComps[idx] = {};
            cachedComps[idx].comp = o;
        }
        if (idx < 0) continue;
        float was = 1.0f;
        ReadMem(o + scaleOff, &was, sizeof was);
        pinFlashComp(cachedComps[idx], !known);
        bool seen = false;
        for (int li = 0; li < loggedN; li++) if (loggedT[li] == t) { seen = true; break; }
        if (!seen && loggedN < 16) {
            loggedT[loggedN++] = t;
            Log("weapons: muzzle flash %s (%s) pinned to barrel tip (scale %.2f -> %.2f)",
                name, robot ? "robot" : "vehicle", was, targetScale);
        }
    }
    if (cursor >= n) { cursor = 0; s_oneShotDone = true; }
}

// The transformation (TnPawn._CurrentTransformation, a TnTransformation): FoC plays the morph on the robot's mesh, so
// the first-person edits (the head and torso shrunk away, the arms on the controllers, the gun's size) made the car
// come out with parts missing and the arms hang in the air till the end. g_bodyWeight says how much of them to apply:
// 1 in robot form, 0 in vehicle form; robot -> vehicle it fades out over the first 0.25 s of the morph, vehicle ->
// robot it fades in over its last 0.35 s.
static volatile float g_bodyWeight = 1.0f;
static volatile bool g_transforming;
static std::atomic<float> g_xformProg{ 0.0f };
static std::atomic<float> g_xformEnv{ 0.0f };
static std::atomic<bool>  g_xformToVeh{ false };
static std::atomic<float> g_xformDur{ 1.0f };
static void TransformUpdate(uintptr_t pawn, bool robot, uint32_t robotFormObj, DWORD now)
{
    static int curT = -2, activeOff, durOff, remOff, targetOff;
    static uint32_t activeMask;
    if (curT == -2) {
        curT = PropOffset("TransGame.TnPawn._CurrentTransformation");
        activeOff = PropOffset("TransGame.TnTransformation._IsActive", &activeMask);
        durOff = PropOffset("TransGame.TnTransformation._Duration");
        remOff = PropOffset("TransGame.TnTransformation._RemainingTime");
        targetOff = PropOffset("TransGame.TnTransformation._TargetForm");
        Log("weapons: TnPawn._CurrentTransformation +%X; TnTransformation _IsActive +%X/%X _Duration +%X _RemainingTime +%X _TargetForm +%X",
            curT, activeOff, activeMask, durOff, remOff, targetOff);
    }
    float want = robot ? 1.0f : 0.0f;
    bool active = false;
    float prog = 0.0f;
    float durVal = g_xformDur.load(std::memory_order_relaxed);
    bool toVeh = g_xformToVeh.load(std::memory_order_relaxed);
    uint32_t t = curT > 0 ? ReadU32(pawn + curT) : 0;
    if (t && activeOff > 0 && durOff > 0 && remOff > 0 && targetOff > 0) {
        bool ok1 = false, ok2 = false, ok3 = false;
        uint32_t act = ReadU32(t + activeOff, &ok1), db = ReadU32(t + durOff, &ok2), rb = ReadU32(t + remOff, &ok3);
        uint32_t target = ReadU32(t + targetOff);
        active = ok1 && ok2 && ok3 && (act & (activeMask ? activeMask : 1)) != 0;
        if (active) {
            float dur, rem;
            memcpy(&dur, &db, 4); memcpy(&rem, &rb, 4);
            if (!(dur > 0.0f && dur < 30.0f) || !(rem >= 0.0f && rem <= dur + 0.01f)) active = false;
            else {
                durVal = dur;
                prog = std::min(std::max((dur - rem) / dur, 0.0f), 1.0f);
                toVeh = !(robotFormObj && target == robotFormObj);
                if (!toVeh) want = std::min(std::max((0.35f - rem) / 0.35f, 0.0f), 1.0f);   // -> robot
                else want = 1.0f - std::min(std::max((dur - rem) / 0.25f, 0.0f), 1.0f);     // -> vehicle
            }
            static DWORD told;
            if (active && now - told > 400) {
                told = now;
                Log("weapons: transforming to %s, %.2f of %.2f s left (p=%.2f), body edits x%.2f",
                    toVeh ? "vehicle" : "robot", rem, dur, prog, want);
            }
        }
    }
    if (active != g_transforming) Log("weapons: transformation %s (mode=%d, to=%s)", active ? "started" : "over", g_cfg.transformMode, toVeh ? "vehicle" : "robot");
    g_transforming = active;
    // (smoothed: no pop at either end)
    static DWORD at;
    float dt = at ? std::min((now - at) / 1000.0f, 0.1f) : 0.016f;
    at = now;
    float w = g_bodyWeight;
    w += (want - w) * std::min(dt / 0.06f, 1.0f);
    if (fabsf(w - want) < 0.01f) w = want;
    g_bodyWeight = w;

    // Smooth transformation progress & release envelope so bone cutout, NearClip, camera arc, and visor never pop!
    float env = g_xformEnv.load(std::memory_order_relaxed);
    if (active) {
        env = std::min(env + dt / 0.08f, 1.0f);
        g_xformProg.store(prog, std::memory_order_relaxed);
        g_xformToVeh.store(toVeh, std::memory_order_relaxed);
        g_xformDur.store(durVal, std::memory_order_relaxed);
    } else if (env > 0.0f) {
        env = std::max(env - dt / 0.18f, 0.0f);
        g_xformProg.store(1.0f, std::memory_order_relaxed);
    } else {
        g_xformProg.store(0.0f, std::memory_order_relaxed);
    }
    g_xformEnv.store(env, std::memory_order_relaxed);
}
float WeaponsBodyWeight() { return GetTickCount() - g_seenAt < 500 ? g_bodyWeight : 1.0f; }
bool WeaponsTransforming() { return g_transforming && GetTickCount() - g_seenAt < 500; }
float WeaponsTransformProgress() { return GetTickCount() - g_seenAt < 500 ? g_xformProg.load(std::memory_order_relaxed) : 0.0f; }
float WeaponsTransformEnvelope() { return GetTickCount() - g_seenAt < 500 ? g_xformEnv.load(std::memory_order_relaxed) : 0.0f; }
bool WeaponsTransformToVehicle() { return g_xformToVeh.load(std::memory_order_relaxed); }
float WeaponsTransformDuration() { return g_xformDur.load(std::memory_order_relaxed); }

static volatile LONG g_shotSeq = 0;
static volatile LONG g_shotHeavy = 0;
static std::atomic<DWORD> g_liveAnimUntil{0};
static std::atomic<bool> g_reloadingNow{false};

unsigned WeaponsShotCount(bool* isHeavy)
{
    if (isHeavy) *isHeavy = (InterlockedCompareExchange(&g_shotHeavy, 0, 0) != 0);
    return (unsigned)InterlockedCompareExchange(&g_shotSeq, 0, 0);
}

bool WeaponsReloading()
{
    return g_reloadingNow.load(std::memory_order_relaxed);
}

bool WeaponsAnimActive()
{
    if (g_reloadingNow.load(std::memory_order_relaxed)) return true;
    const DWORD u = g_liveAnimUntil.load(std::memory_order_relaxed);
    return u != 0 && (int)(u - GetTickCount()) > 0;
}

// Game thread, once per eye pair while first person runs.
void WeaponsUpdate(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn) || !Resolve()) return;
    DWORD now = GetTickCount();
    g_seenAt = now;
    static int curForm = -2, robotForm;
    if (curForm == -2) {
        curForm = PropOffset("TransGame.TnPawn._CurrentForm");
        robotForm = PropOffset("TransGame.TnPawn._RobotForm");
        Log("weapons: TnPawn._CurrentForm +%X, _RobotForm +%X", curForm, robotForm);
    }
    bool robot = curForm > 0 && robotForm > 0 && ReadU32(pawn + robotForm) && ReadU32(pawn + curForm) == ReadU32(pawn + robotForm);
    FlashScan(pawn, robot, curForm > 0 ? ReadU32(pawn + curForm) : 0);
    g_formsKnown = curForm > 0 && robotForm > 0 && ReadU32(pawn + robotForm);
    if (robot != g_robot) Log("weapons: %s form", robot ? "robot" : "vehicle");
    g_robot = robot;
    // [VR] the nitro (user, 2026-11-15: "the car sometimes does not turn"): the boost lasts its NitroDuration (5 s),
    // not as long as the left trigger is held - held on, the car was steered as if boosting and did not turn
    static int boostOff = -2;
    static uint32_t boostMask;
    static uintptr_t carForm;
    if (boostOff == -2) {
        boostOff = PropOffset("TransGame.TnCarForm._Boosting", &boostMask);
        carForm = FindObject("TransGame.TnCarForm");
        Log("weapons: TnCarForm._Boosting +%X mask %X, class %08X", boostOff, boostMask, (unsigned)carForm);
    }
    int nitro = -1;
    if (!robot && boostOff > 0 && boostMask && carForm && curForm > 0) {
        uintptr_t form = ReadU32(pawn + curForm);
        bool ok = false;
        uint32_t bits = form && IsLiveObject(form) && IsA(form, carForm) ? ReadU32(form + boostOff, &ok) : 0;
        if (ok) nitro = (bits & boostMask) ? 1 : 0;
    }
    if (nitro != g_nitro && (nitro >= 0 || g_nitro > 0)) Log("weapons: nitro %s", nitro > 0 ? "on" : nitro == 0 ? "off" : "not known");
    g_nitro = nitro;
    {   // the vehicle form's name (camera.cpp: its own seat and chase camera)
        static uintptr_t formOf = 1;
        uintptr_t form = !robot && curForm > 0 ? ReadU32(pawn + curForm) : 0;
        if (form != formOf) {
            formOf = form;
            char cls[96] = "", arch[96] = "", name[160] = "";
            if (form) {
                ClassName(form, cls, sizeof cls);
                uintptr_t a = ObjArchetype(form);
                if (a && ObjName(a, arch, sizeof arch) && strncmp(arch, "Default__", 9)) sprintf_s(name, "%s.%s", cls, arch);
                else strcpy_s(name, cls);
            }
            {
                std::lock_guard<std::mutex> lock(g_handMutex);
                strcpy_s(g_formName, name);
                g_formVersion++;
            }
            static uintptr_t planeCls = FindObject("TransGame.TnPlaneForm");
            static uintptr_t tankCls = FindObject("TransGame.TnTankForm");
            static uintptr_t trexCls = FindObject("TransGame.TnTRexForm");
            g_flying = form && planeCls && IsA(form, planeCls);
            g_heli = g_flying && (StrContainsCI(name, "Vortex") || StrContainsCI(name, "Heli") || StrContainsCI(cls, "Heli") || StrContainsCI(arch, "Heli"));
            g_tank = form && ((tankCls && IsA(form, tankCls)) || strstr(cls, "Tank") != nullptr);
            g_trex = form && ((trexCls && IsA(form, trexCls)) || strstr(cls, "TRex") != nullptr);
            if (form) Log("weapons: the alt form is %s (class %s, archetype %s)%s", name, cls, arch[0] ? arch : "?",
                g_trex ? " [GRIMLOCK T-REX]" : g_heli ? " [HELI]" : g_flying ? " [JET]" : g_tank ? " [TANK]" : "");
        }
    }
    int kinds[2] = { kTechGeneric, kTechGeneric };
    unsigned equipment = robot ? ReadEquipmentSlots(pawn, kinds) : 0;
    g_mainAbilityReady.store(robot ? ReadMainAbilityReady(pawn) : true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_equipmentMutex);
        g_equipmentSlots = equipment;
        if (robot) { g_equipmentKind[0] = kinds[0]; g_equipmentKind[1] = kinds[1]; }
        g_equipmentPawn = pawn;
        g_equipmentTick = now;
    }
    TransformUpdate(pawn, robot, robotForm > 0 ? ReadU32(pawn + robotForm) : 0, now);
    UpdateList(pawn);
    {
        long wi = InterlockedExchange(&g_wantIndex, -1);
        if (wi >= 0 && wi < 8 && g_listWeapon[wi]) {
            g_want = g_listWeapon[wi];
            g_tries = 10;
            g_pressAt = 0;
            g_directAt = 0;
        }
    }
    UpdateEmptyHand(pawn, robot, now);
    UpdateSwitch(pawn, now);
    // the class in hand (its grip section)
    static void* handOf = (void*)1;
    static int s_ammoOff = -2, s_wtypeOff = -2;
    static int s_flashOff = -2, s_flashLocOff = -2;
    static void* s_ammoWep = nullptr;
    static int s_prevAmmo = -1;
    static uintptr_t s_firePawn = 0;
    static void* s_fireWep = nullptr;
    static bool s_fireRobot = false, s_fireVeh = false;
    static uint8_t s_prevFlash = 0;
    static int s_prevFireClip = -1;
    static float s_prevFlashLoc[3] = {};
    static DWORD s_lastFirePulse = 0;
    static int s_fireLogN = 0;
    void* cur = CurrentWeapon(pawn);
    if (cur && !IsLiveObject((uintptr_t)cur)) cur = nullptr;
    char curCls[128] = {};
    if (cur) ClassName((uintptr_t)cur, curCls, sizeof curCls);
    if (cur != handOf) {
        handOf = cur;
        {
            std::lock_guard<std::mutex> lock(g_handMutex);
            strcpy_s(g_handName, curCls);
            g_handVersion++;
        }
        bool duel = (strstr(curCls, "OptimusPrimeSword") != nullptr || strstr(curCls, "MegatronSword") != nullptr);
        if (duel != g_swordDuel) {
            g_swordDuel = duel;
            Log("weapons: L09 final sword duel mode %s (%s)", duel ? "ON" : "OFF", curCls[0] ? curCls : "none");
        }
        Log("weapons: in hand %s", curCls[0] ? curCls : "nothing");
    }
    if (s_flashOff == -2) {
        s_flashOff = PropOffset("Engine.Pawn.FlashCount");
        s_flashLocOff = PropOffset("Engine.Pawn.FlashLocation");
        if (s_flashLocOff <= 0) s_flashLocOff = PropOffset("Engine.Pawn.FlashImpact");
        s_wtypeOff = PropOffset("TransGame.TnWeapon._WeaponType");
        Log("weapons: fire haptics props FlashCount +%X, FlashLoc +%X, _WeaponType +%X",
            s_flashOff, s_flashLocOff, s_wtypeOff);
    }
    if (cur && s_ammoOff == -2) {
        int directOff = PropOffset("HM_Engine.HmWeapon._AmmoClipCount");
        if (directOff <= 0) directOff = PropOffset("TransGame.TnWeapon._AmmoClipCount");
        if (directOff > 0) {
            s_ammoOff = directOff;
            Log("weapons: recoil shot tracker using HmWeapon._AmmoClipCount +0x%X", s_ammoOff);
        } else {
            s_ammoOff = -1;
            uintptr_t wCls = ObjClass((uintptr_t)cur);
            char propNm[96] = "";
            int off = EngineFindPropOnClass(wCls, "_AmmoClipCount", "IntProperty", propNm, sizeof propNm);
            if (off < 0) off = EngineFindPropOnClass(wCls, "ClipCount", "IntProperty", propNm, sizeof propNm);
            if (off < 0) off = EngineFindPropOnClass(wCls, "Ammo", "IntProperty", propNm, sizeof propNm);
            if (off < 0) off = EngineFindPropOnClass(wCls, "Clip", "IntProperty", propNm, sizeof propNm);
            if (off > 0) {
                s_ammoOff = off;
                Log("weapons: recoil shot tracker using %s +0x%X", propNm, off);
            } else {
                Log("weapons: recoil shot tracker: no IntProperty ammo on class (using FlashCount/FlashImpact)");
            }
        }
    }
    // Unified shot detector for VR weapon haptics (robot guns, vehicle guns, mounted turrets):
    // watches APawn::FlashCount, TnWeapon::_AmmoClipCount, and APawn::FlashImpact/FlashLocation;
    // resets cleanly on pawn/weapon/form changes and ignores reloads (ammo increase) and melee/grenade classes.
    {
        const bool vehicle = g_formsKnown && !robot && !g_trex;
        const bool turret = cur && IsMountedTurretWeaponClass(curCls);
        const bool emptyHand = robot && VRRightEmpty();
        if (!cur || emptyHand || g_transforming || g_cfg.weaponHaptics <= 0 || g_cfg.weaponHapticsStrength <= 0.0f) {
            s_firePawn = 0;
            s_fireWep = nullptr;
            s_prevFireClip = -1;
        } else {
            uint8_t flash = s_flashOff > 0 ? (uint8_t)(ReadU32(pawn + s_flashOff) & 0xFF) : 0;
            int clip = -1;
            if (s_ammoOff > 0) {
                bool okC = false;
                int a = (int)ReadU32((uintptr_t)cur + s_ammoOff, &okC);
                if (okC && a >= 0 && a < 9999) clip = a;
            }
            float fl[3] = {};
            bool flOk = false;
            if (s_flashLocOff > 0) {
                uint32_t raw[3] = {};
                bool ok0 = false, ok1 = false, ok2 = false;
                raw[0] = ReadU32(pawn + s_flashLocOff, &ok0);
                raw[1] = ReadU32(pawn + s_flashLocOff + 4, &ok1);
                raw[2] = ReadU32(pawn + s_flashLocOff + 8, &ok2);
                if (ok0 && ok1 && ok2) {
                    memcpy(fl, raw, sizeof fl);
                    flOk = isfinite(fl[0]) && isfinite(fl[1]) && isfinite(fl[2]);
                }
            }
            if (pawn != s_firePawn || cur != s_fireWep || robot != s_fireRobot || vehicle != s_fireVeh) {
                s_firePawn = pawn;
                s_fireWep = cur;
                s_fireRobot = robot;
                s_fireVeh = vehicle;
                s_prevFlash = flash;
                s_prevFireClip = clip;
                memcpy(s_prevFlashLoc, fl, sizeof s_prevFlashLoc);
            } else {
                const bool skip = !curCls[0] || (!turret && OffWheelClass(curCls, vehicle));
                const bool byFlash = !skip && s_flashOff > 0 && flash != 0 && flash != s_prevFlash;
                const bool byClip = !skip && clip >= 0 && s_prevFireClip > 0 && clip < s_prevFireClip &&
                                    (s_prevFireClip - clip) <= 10;
                float dfx = fl[0] - s_prevFlashLoc[0], dfy = fl[1] - s_prevFlashLoc[1], dfz = fl[2] - s_prevFlashLoc[2];
                const bool flNonZero = flOk && (fl[0] * fl[0] + fl[1] * fl[1] + fl[2] * fl[2]) > 1.0f;
                const bool byLoc = !skip && flNonZero && (dfx * dfx + dfy * dfy + dfz * dfz) > 1.0f;
                s_prevFlash = flash;
                s_prevFireClip = clip;
                if (flOk) memcpy(s_prevFlashLoc, fl, sizeof s_prevFlashLoc);
                if ((byFlash || byClip || byLoc) && now - s_lastFirePulse >= 35) {
                    s_lastFirePulse = now;
                    bool heavy = false;
                    if (s_wtypeOff > 0) {
                        uint8_t wt = (uint8_t)(ReadU32((uintptr_t)cur + s_wtypeOff) & 0xFF);
                        heavy = (wt == 2);
                    }
                    if (g_cfg.logFps || s_fireLogN < 30) {
                        s_fireLogN++;
                        Log("weapons: fire %s (veh=%d tur=%d heavy=%d flash=%d[%u] clip=%d[%d] loc=%d)",
                            curCls, vehicle ? 1 : 0, turret ? 1 : 0, heavy ? 1 : 0,
                            byFlash ? 1 : 0, (unsigned)flash, byClip ? 1 : 0, clip, byLoc ? 1 : 0);
                    }
                    VRHapticShot(curCls, heavy, vehicle, turret);
                }
            }
        }
    }
    // Track actual shots fired from ammo consumption on TnWeapon (physical weapon recoil & anim guard)
    if (cur && robot) {
        if (s_ammoOff > 0) {
            bool okA = false;
            int ammo = (int)ReadU32((uintptr_t)cur + s_ammoOff, &okA);
            if (okA && ammo >= 0 && ammo < 9999) {
                const DWORD nowW = GetTickCount();
                if (cur == s_ammoWep && s_prevAmmo > ammo && s_prevAmmo - ammo <= 10) {
                    bool heavy = false;
                    if (s_wtypeOff > 0) {
                        uint8_t wt = (uint8_t)(ReadU32((uintptr_t)cur + s_wtypeOff) & 0xFF);
                        heavy = (wt == 2);
                    }
                    InterlockedExchange(&g_shotHeavy, heavy ? 1 : 0);
                    InterlockedIncrement(&g_shotSeq);
                    g_liveAnimUntil.store(nowW + 450, std::memory_order_relaxed);
                } else if (cur == s_ammoWep && ammo > s_prevAmmo && s_prevAmmo >= 0) {
                    g_liveAnimUntil.store(nowW + 500, std::memory_order_relaxed);
                }
                s_ammoWep = cur;
                s_prevAmmo = ammo;
            }
        }
        // Protect FreezeGunShape from sampling mid-fire / mid-reload poses:
        // TFOC drives reloads via Actor.Timers ('WeaponReloaded') rather than CachedReloadTimer.
        {
            static int s_fireOff = -2, s_relTimerOff = -2;
            static int s_timersOff = -2, s_tmFuncOff = -2, s_tmRateOff = -2, s_tmCountOff = -2, s_tmSz = 0;
            static uint32_t s_fireMask = 0;
            if (s_fireOff == -2) {
                s_fireOff = PropOffset("TransGame.TnWeapon.bIsFiring", &s_fireMask);
                s_relTimerOff = PropOffset("TransGame.TnWeapon.CachedReloadTimer");
                s_timersOff = PropOffset("Engine.Actor.Timers");
                s_tmFuncOff = PropOffset("Engine.Actor.TimerData.FuncName");
                s_tmRateOff = PropOffset("Engine.Actor.TimerData.Rate");
                s_tmCountOff = PropOffset("Engine.Actor.TimerData.Count");
                uintptr_t tdStruct = FindObject("Engine.Actor.TimerData");
                s_tmSz = tdStruct ? (int)(ReadU32(tdStruct + 0x34) & 0xFFFF) : 0;
                Log("weapons: reload tracker Timers+%X (sz=%d FuncName+%X Rate+%X Count+%X)",
                    s_timersOff, s_tmSz, s_tmFuncOff, s_tmRateOff, s_tmCountOff);
            }
            bool firingNow = s_fireOff > 0 && s_fireMask && (ReadU32((uintptr_t)cur + s_fireOff) & s_fireMask) != 0;
            float relT = 0.0f;
            if (s_relTimerOff > 0) {
                uint32_t u = ReadU32((uintptr_t)cur + s_relTimerOff);
                memcpy(&relT, &u, sizeof relT);
            }
            bool reloadTimerNow = (isfinite(relT) && relT > 0.0f && relT < 30.0f);
            char relFn[64] = "";
            if (s_timersOff > 0 && s_tmFuncOff >= 0 && s_tmSz >= 16 && s_tmSz <= 128) {
                uintptr_t tData = ReadU32((uintptr_t)cur + s_timersOff);
                uint32_t tNum = ReadU32((uintptr_t)cur + s_timersOff + 4);
                if (tData >= 0x10000 && tNum > 0 && tNum <= 32) {
                    for (uint32_t ti = 0; ti < tNum; ++ti) {
                        uintptr_t elem = tData + ti * s_tmSz;
                        float rate = 1.0f;
                        if (s_tmRateOff >= 0) {
                            uint32_t ru = ReadU32(elem + s_tmRateOff);
                            memcpy(&rate, &ru, 4);
                        }
                        if (!isfinite(rate) || rate <= 0.0f) continue;
                        uint32_t fnVal = ReadU32(elem + s_tmFuncOff);
                        char fnStr[64] = "";
                        if (!fnVal || !FNameStr(fnVal, fnStr, sizeof fnStr)) continue;
                        bool hasReload = !_stricmp(fnStr, "WeaponReloaded");
                        if (!hasReload) {
                            char low[64] = "";
                            for (size_t k = 0; fnStr[k] && k + 1 < sizeof low; ++k) {
                                low[k] = (char)tolower((unsigned char)fnStr[k]);
                                low[k + 1] = 0;
                            }
                            hasReload = (strstr(low, "reload") != nullptr);
                        }
                        if (hasReload) {
                            reloadTimerNow = true;
                            strcpy_s(relFn, fnStr);
                            break;
                        }
                    }
                }
            }
            static bool s_wasReloading = false;
            static void* s_reloadWep = nullptr;
            if (reloadTimerNow != s_wasReloading) {
                if (reloadTimerNow) {
                    s_reloadWep = cur;
                } else if (cur == s_reloadWep && g_robot && !WeaponsVehicleForm() && !WeaponsTRexForm()) {
                    VRHapticEx(VRHandsSwapped() ? 0 : 1, 0.42f, 0.032f, 275.0f);
                    VRSound(kSndReloadClick);
                    g_liveAnimUntil.store(GetTickCount() + 900, std::memory_order_relaxed);
                }
                s_wasReloading = reloadTimerNow;
                Log("weapons: reload %s (timer=%s)", reloadTimerNow ? "started" : "finished", relFn[0] ? relFn : "-");
            }
            g_reloadingNow.store(reloadTimerNow, std::memory_order_relaxed);
            static int s_sawBladesOff = -2;
            static uintptr_t s_sawCls = 0;
            static DWORD s_sawTriedAt = 0;
            const DWORD nowSaw = GetTickCount();
            if (s_sawBladesOff == -2) {
                s_sawBladesOff = PropOffset("TransContent.TnWeaponSawblade._NumberOfBlades");
                s_sawCls = FindObject("TransContent.TnWeaponSawblade");
                s_sawTriedAt = nowSaw;
            } else if ((!s_sawCls || !IsLiveObject(s_sawCls)) && (nowSaw - s_sawTriedAt >= 3000u)) {
                s_sawCls = FindObject("TransContent.TnWeaponSawblade");
                s_sawTriedAt = nowSaw;
            }
            const bool sawChargingNow = (s_sawCls && s_sawBladesOff > 0 && IsA((uintptr_t)cur, s_sawCls) &&
                                         (ReadU32((uintptr_t)cur + s_sawBladesOff) & 0xFF) != 0);
            if (firingNow || reloadTimerNow || sawChargingNow) {
                g_liveAnimUntil.store(GetTickCount() + 750, std::memory_order_relaxed);
            }
        }
    } else {
        g_reloadingNow.store(false, std::memory_order_relaxed);
        s_ammoWep = nullptr;
        s_prevAmmo = -1;
    }
}


void WeaponsGetList(WeaponList& out)
{
    std::lock_guard<std::mutex> lock(g_listMutex);
    out = GetTickCount() - g_seenAt < 500 ? g_list : WeaponList();
}

void WeaponsSelect(int index) { g_wantIndex = index; }

// robot form in first person (first person runs: the list is fresh)
bool WeaponsRobotForm() { return g_robot && (CameraHeldPair() || GetTickCount() - g_seenAt < 500); }
bool WeaponsSwordDuel() { return g_swordDuel && g_robot && GetTickCount() - g_seenAt < 500; }

static volatile unsigned g_equipmentFake;   // debug "tech fake <bits> [kind kind]": these slots taken as full (test runs)
static volatile int g_equipmentFakeKind[2] = { -1, -1 };   // ... and shown as these kinds (-1: the real item's)
void WeaponsFakeEquipment(unsigned slots, int kind0, int kind1)
{
    g_equipmentFake = slots & 3;
    g_equipmentFakeKind[0] = kind0 >= 0 && kind0 < kTechKinds ? kind0 : -1;
    g_equipmentFakeKind[1] = kind1 >= 0 && kind1 < kTechKinds ? kind1 : -1;
}

int WeaponsEquipmentKind(int slot)
{
    slot &= 1;
    if (g_equipmentFakeKind[slot] >= 0 && (g_equipmentFake & (1u << slot))) return g_equipmentFakeKind[slot];
    std::lock_guard<std::mutex> lock(g_equipmentMutex);
    return g_equipmentKind[slot];
}

unsigned WeaponsEquipmentSlots()
{
    std::lock_guard<std::mutex> lock(g_equipmentMutex);
    return GetTickCount() - g_equipmentTick < 250 && g_equipmentPawn == CameraFirstPersonPawn() && g_robot
               ? g_equipmentSlots | g_equipmentFake : 0;
}

bool WeaponsMainAbilityReady()
{
    return g_mainAbilityReady.load(std::memory_order_relaxed);
}

// The gun in hand is a mounted turret's weapon (TnWeaponMountedHeavyIonBlaster...): such a turret turns with the
// pawn's rotation (TnMountableTurretBase.DesiredAimRotation), not with the player controller's.
bool WeaponsMountedTurret(uintptr_t pawn)
{
    if (!pawn) return false;
    uintptr_t cur = (uintptr_t)CurrentWeapon(pawn);
    if (!cur) return false;
    static uintptr_t s_mtPawn = 0, s_mtWep = 0;
    static DWORD s_mtTick = 0;
    static bool s_mtVal = false;
    const DWORD now = GetTickCount();
    if (pawn == s_mtPawn && cur == s_mtWep && (now - s_mtTick) < 32u) return s_mtVal;
    char cls[128] = "";
    bool val = ClassName(cur, cls, sizeof cls) && IsMountedTurretWeaponClass(cls);
    s_mtPawn = pawn; s_mtWep = cur; s_mtTick = now; s_mtVal = val;
    return val;
}
// ---- the fixed turret the player is mounted on (TnMountableTurretBase) ----
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx);   // pull.cpp
static int g_mountWeaponOff = -2, g_desiredAimOff;
static int g_turInUseOff = -1, g_turAbleOff = -1, g_turAimAllowOff = -1, g_turUsersOff = -1;
static uint32_t g_turInUseMask = 0, g_turAbleMask = 0, g_turAimAllowMask = 0;

static void ResolveTurretOffsets()
{
    if (g_mountWeaponOff != -2) return;
    g_mountWeaponOff = PropOffset("TransGame.TnMountableTurretBase.MountedWeapon");
    g_desiredAimOff = PropOffset("TransGame.TnMountableTurretBase.DesiredAimRotation");
    if (g_mountWeaponOff <= 0) g_mountWeaponOff = 0x384;
    if (g_desiredAimOff <= 0) g_desiredAimOff = 0x394;
    g_turInUseOff = PropOffset("TransGame.TnMountableTurretBase.TurretInUse", &g_turInUseMask);
    g_turAbleOff = PropOffset("TransGame.TnMountableTurretBase.AbleToFire", &g_turAbleMask);
    g_turAimAllowOff = PropOffset("TransGame.TnMountableTurretBase.IsAimingAllowed", &g_turAimAllowMask);
    g_turUsersOff = PropOffset("TransGame.TnMountableTurretBase.Users");
    Log("weapons: turret MountedWeapon +%X DesiredAim +%X InUse +%X/%X Able +%X/%X AimAllow +%X/%X Users +%X",
        g_mountWeaponOff, g_desiredAimOff,
        g_turInUseOff, g_turInUseMask, g_turAbleOff, g_turAbleMask,
        g_turAimAllowOff, g_turAimAllowMask, g_turUsersOff);
}

static uintptr_t s_turActors[16] = {};
static int s_turN = 0;

// the turret whose MountedWeapon is the gun in hand (checks cached turrets first, then fallback scan)
static uintptr_t FindTurret(uintptr_t weapon)
{
    for (int i = 0; i < s_turN; ++i) {
        uintptr_t a = s_turActors[i];
        if (a && IsLiveObject(a) && ReadU32(a + g_mountWeaponOff) == (uint32_t)weapon) return a;
    }
    struct Ctx { uintptr_t weapon, found; } c = { weapon, 0 };
    ForEachActor([](uintptr_t a, void* v) -> bool {
        Ctx& c = *(Ctx*)v;
        char cls[128];
        if (!ClassName(a, cls, sizeof cls) || (!strstr(cls, "TnMountable") && !strstr(cls, "MetroplexTurret"))) return true;
        if (ReadU32(a + g_mountWeaponOff) == (uint32_t)c.weapon) { c.found = a; return false; }
        return true;
    }, &c);
    return c.found;
}

// the turret the player is mounted on (its scan cached for a second), 0 when none
static uintptr_t MountedTurretActor(uintptr_t pawn)
{
    ResolveTurretOffsets();
    static uintptr_t turret;
    static DWORD at;
    if (!WeaponsMountedTurret(pawn)) { turret = 0; return 0; }
    uintptr_t curWep = (uintptr_t)CurrentWeapon(pawn);
    char cls[128] = "";
    bool valid = turret && IsLiveObject(turret) && ClassName(turret, cls, sizeof cls) &&
                 (strstr(cls, "TnMountable") || strstr(cls, "MetroplexTurret")) &&
                 ReadU32(turret + g_mountWeaponOff) == (uint32_t)curWep;
    if (!valid) {
        turret = FindTurret(curWep);
        at = GetTickCount();
    }
    return turret;
}

bool WeaponsTurretReady(uintptr_t pawn)
{
    uintptr_t t = MountedTurretActor(pawn);
    if (!t) return false;
    bool inUse = (g_turInUseOff <= 0 || !g_turInUseMask || (ReadU32(t + g_turInUseOff) & g_turInUseMask) != 0);
    bool able = (g_turAbleOff <= 0 || !g_turAbleMask || (ReadU32(t + g_turAbleOff) & g_turAbleMask) != 0);
    bool aimAllow = (g_turAimAllowOff <= 0 || !g_turAimAllowMask || (ReadU32(t + g_turAimAllowOff) & g_turAimAllowMask) != 0);
    return inUse && able && aimAllow;
}

bool WeaponsTurretEntering(uintptr_t pawn)
{
    return WeaponsMountedTurret(pawn) && !WeaponsTurretReady(pawn);
}

static void RefreshTurretActorsCache(uintptr_t pawn, DWORD now)
{
    static DWORD s_turScanAt = 0;
    static uintptr_t s_turPawn = 0, s_turWorld = 0;
    static uintptr_t s_turCidCls[0x2000] = {};
    static int8_t s_turCidMatch[0x2000] = {};
    uintptr_t curWorld = PullWorld();
    if (pawn != s_turPawn || curWorld != s_turWorld || (now - s_turScanAt) >= 5000u) {
        s_turPawn = pawn;
        s_turWorld = curWorld;
        s_turScanAt = now;
        s_turN = 0;
        struct ScanCtx { uintptr_t* out; int* n; uintptr_t* cidCls; int8_t* cidMatch; } ctx = {
            s_turActors, &s_turN, s_turCidCls, s_turCidMatch
        };
        ForEachActor([](uintptr_t a, void* v) -> bool {
            ScanCtx& c = *(ScanCtx*)v;
            if (*c.n >= 16 || a < 0x10000 || (a & 3)) return *c.n < 16;
            uint16_t cid = (uint16_t)(ReadU32(a + 0x14) & 0x1FFFu);
            uintptr_t cls = ClassByIdFast(cid);
            if (!cls) return true;
            if (c.cidCls[cid] != cls) {
                char nm[128] = {};
                c.cidMatch[cid] = (ObjName(cls, nm, sizeof nm) && (strstr(nm, "TnMountable") || strstr(nm, "MetroplexTurret"))) ? 1 : 0;
                c.cidCls[cid] = cls;
            }
            if (c.cidMatch[cid] == 1) c.out[(*c.n)++] = a;
            return *c.n < 16;
        }, &ctx);
    }
}

bool WeaponsNearMountableTurret(uintptr_t pawn)
{
    if (!pawn || !IsLiveObject(pawn) || !g_robot) return false;
    static int oLoc = -2;
    if (oLoc == -2) oLoc = PropOffset("Engine.Actor.Location");
    if (oLoc < 0) return false;
    float pLoc[3] = {};
    if (!ReadMem(pawn + oLoc, pLoc, 12)) return false;
    RefreshTurretActorsCache(pawn, GetTickCount());
    for (int i = 0; i < s_turN; ++i) {
        uintptr_t a = s_turActors[i];
        if (!a || !IsLiveObject(a)) continue;
        float tLoc[3] = {};
        if (!ReadMem(a + oLoc, tLoc, 12)) continue;
        float dx = tLoc[0] - pLoc[0], dy = tLoc[1] - pLoc[1], dz = tLoc[2] - pLoc[2];
        if (dx * dx + dy * dy + dz * dz <= 500.0f * 500.0f) return true;
    }
    return false;
}

bool WeaponsTurretMounting(uintptr_t pawn)
{
    if (WeaponsMountedTurret(pawn)) return true;
    if (WeaponsTurretInInventory(pawn) != 0) return true;
    if (WeaponsTransforming() || WeaponsVehicleForm() || BodyIsBruticus() || BodyIsGrimlock() || WeaponsTRexForm()) return false;
    if (!pawn || !IsLiveObject(pawn)) return false;
    ResolveTurretOffsets();
    if (g_turInUseOff <= 0 || !g_turInUseMask) return false;
    const DWORD now = GetTickCount();
    static uintptr_t s_resPawn = 0;
    static DWORD s_resTick = 0;
    static bool s_resVal = false;
    if (pawn == s_resPawn && now == s_resTick) return s_resVal;
    static int oLoc = -2;
    if (oLoc == -2) oLoc = PropOffset("Engine.Actor.Location");
    if (oLoc < 0) return false;
    float pLoc[3] = {};
    if (!ReadMem(pawn + oLoc, pLoc, 12)) return false;

    RefreshTurretActorsCache(pawn, now);

    static int oOwner = -2;
    if (oOwner == -2) oOwner = PropOffset("Engine.Actor.Owner");
    bool hit = false;
    for (int i = 0; i < s_turN; ++i) {
        uintptr_t a = s_turActors[i];
        if (!a || !IsLiveObject(a)) continue;
        if ((ReadU32(a + g_turInUseOff) & g_turInUseMask) == 0) continue;
        uintptr_t mw = ReadU32(a + g_mountWeaponOff);
        if (mw && oOwner > 0 && IsLiveObject(mw) && ReadU32(mw + oOwner) == pawn) {
            hit = true;
            break;
        }
        float tLoc[3] = {};
        if (!ReadMem(a + oLoc, tLoc, 12)) continue;
        char tCls[64] = "";
        const bool isMetro = ClassName(a, tCls, sizeof tCls) && strstr(tCls, "Metroplex") != nullptr;
        const float maxR = isMetro ? 1500.0f : 600.0f;
        float dx = tLoc[0] - pLoc[0], dy = tLoc[1] - pLoc[1], dz = tLoc[2] - pLoc[2];
        if (dx * dx + dy * dy + dz * dz <= maxR * maxR) { hit = true; break; }
    }
    s_resPawn = pawn;
    s_resTick = now;
    s_resVal = hit;
    return hit;
}

// [VR] the muzzle (user, 2026-11-15: the turret's shots must leave the barrels, along them). The barrel tips are
// sockets on the skeletal meshes of the turret and of its gun, named for the muzzle (or the barrel / the fire FX);
// with several of the best name (twin barrels) their middle. Every socket of both is logged once per turret, so a
// turret whose sockets go by other names shows them. A socket's place: the bone's pose (SpaceBases) and the
// component's LocalToWorld, as lever.cpp's handle.
bool WeaponsNearMountableTurret(uintptr_t pawn);

namespace {
struct MuzzleSocket { uintptr_t comp, socket; int bone, rank; };
MuzzleSocket g_muzzles[8];
int g_muzzleN;
uintptr_t g_muzzlesOf;
MuzzleSocket g_screenSock;
MuzzleSocket g_userAttachSock;
bool g_hasScreenSock;
bool g_hasUserAttachSock;

bool ReadFloatsW(uintptr_t a, float* out, int n)
{
    for (int i = 0; i < n; i++) {
        bool ok;
        uint32_t w = ReadU32(a + i * 4, &ok);
        memcpy(&out[i], &w, 4);
        if (!ok || !isfinite(out[i])) return false;
    }
    return true;
}

int MuzzleRank(const char* name)
{
    char low[64];
    int i = 0;
    for (; name[i] && i < 63; i++) low[i] = (char)tolower((unsigned char)name[i]);
    low[i] = 0;
    if (strstr(low, "muzzle")) return 3;
    if (strstr(low, "barrel") || strstr(low, "fire") || strstr(low, "flash") || strstr(low, "tip")) return 2;
    return 0;
}

int SocketBone(uintptr_t mesh, uintptr_t socket)
{
    static const int boneName = PropOffset("Engine.SkeletalMeshSocket.BoneName");
    uintptr_t table = ReadU32((uintptr_t)GetModuleHandleW(nullptr) + 0x1601A60);   // (the reference skeletons, body.cpp)
    unsigned index = ReadU32(mesh + 0x68);
    if (boneName < 0 || !table || index > 4096) return -1;
    uintptr_t entry = table + index * 0x20, ref = ReadU32(entry + 8);
    unsigned count = ReadU32(entry + 12);
    uint32_t wanted = ReadU32(socket + boneName);
    if (!ref || count > 400) return -1;
    for (unsigned k = 0; k < count; k++)
        if (ReadU32(ref + k * 0x30 + 0x20) == wanted) return (int)k;
    return -1;
}

bool SocketWorld(const MuzzleSocket& s, float out[3])
{
    static const int location = PropOffset("Engine.SkeletalMeshSocket.RelativeLocation");
    static const int bases = PropOffset("Engine.SkeletalMeshComponent.SpaceBases");
    static const int l2w = PropOffset("Engine.PrimitiveComponent.LocalToWorld");
    if (location < 0 || bases < 0 || l2w < 0 || s.bone < 0) return false;
    uintptr_t atoms = ReadU32(s.comp + bases);
    unsigned count = ReadU32(s.comp + bases + 4);
    float atom[8], offset[3], m[16];
    if (!atoms || count > 400 || (unsigned)s.bone >= count || !ReadFloatsW(atoms + s.bone * 0x20, atom, 8) ||
        !ReadFloatsW(s.socket + location, offset, 3) || !ReadFloatsW(s.comp + l2w, m, 16)) return false;
    Vec3 p = Mul(QuatToMat(atom[0], atom[1], atom[2], atom[3]), Vec3{ offset[0] * atom[7], offset[1] * atom[7], offset[2] * atom[7] });
    p.x += atom[4]; p.y += atom[5]; p.z += atom[6];
    for (int i = 0; i < 3; i++) out[i] = m[12 + i] + p.x * m[i] + p.y * m[4 + i] + p.z * m[8 + i];
    return isfinite(out[0]) && isfinite(out[1]) && isfinite(out[2]);
}

void ScanMuzzles(uintptr_t turret, uintptr_t gun)
{
    static const int components = PropOffset("Engine.Actor.Components");
    static const int meshOff = PropOffset("Engine.SkeletalMeshComponent.SkeletalMesh");
    static const int sockets = PropOffset("Engine.SkeletalMesh.Sockets");
    static const int socketName = PropOffset("Engine.SkeletalMeshSocket.SocketName");
    g_muzzleN = 0;
    g_muzzlesOf = turret;
    g_screenSock = {};
    g_userAttachSock = {};
    g_hasScreenSock = false;
    g_hasUserAttachSock = false;
    if (components < 0 || meshOff < 0 || sockets < 0 || socketName < 0) return;
    MuzzleSocket all[64];
    int n = 0, best = 1;
    uintptr_t actors[2] = { turret, gun };
    for (uintptr_t actor : actors) {
        if (!actor) continue;
        uintptr_t data = ReadU32(actor + components);
        unsigned count = ReadU32(actor + components + 4);
        char an[64] = "?";
        ObjName(actor, an, sizeof an);
        Log("weapons: muzzle scan: %s, %u components", an, data ? count : 0);
        if (!data || count > 64) continue;
        for (unsigned i = 0; i < count; i++) {
            uintptr_t comp = ReadU32(data + i * 4);
            char cc[64];
            if (!comp || !ClassName(comp, cc, sizeof cc) || !strstr(cc, "SkeletalMeshComponent")) continue;
            uintptr_t mesh = ReadU32(comp + meshOff);
            char mn[80] = "-";
            if (mesh) ObjName(mesh, mn, sizeof mn);
            uintptr_t sd = mesh ? ReadU32(mesh + sockets) : 0;
            unsigned sn = mesh ? ReadU32(mesh + sockets + 4) : 0;
            Log("weapons: muzzle scan:   %s %08X mesh %s, %u sockets", cc, (unsigned)comp, mn, sd ? sn : 0);
            if (!sd || sn > 64) continue;
            for (unsigned j = 0; j < sn && n < 64; j++) {
                uintptr_t socket = ReadU32(sd + j * 4);
                char nm[64] = "?";
                if (!socket || !FNameStr(ReadU32(socket + socketName), nm, sizeof nm)) continue;
                MuzzleSocket s = { comp, socket, SocketBone(mesh, socket), MuzzleRank(nm) };
                float w[3] = {};
                bool placed = SocketWorld(s, w);
                Log("weapons: muzzle scan:     socket %s, bone %d, %s %.0f %.0f %.0f, rank %d", nm, s.bone,
                    placed ? "at" : "no place", w[0], w[1], w[2], s.rank);
                if (placed) {
                    if (!_stricmp(nm, "ScreenSocket")) { g_screenSock = s; g_hasScreenSock = true; }
                    else if (!_stricmp(nm, "UserAttachSocket")) { g_userAttachSock = s; g_hasUserAttachSock = true; }
                }
                if (!placed || !s.rank) continue;
                all[n++] = s;
                if (s.rank > best) best = s.rank;
            }
        }
    }
    for (int i = 0; i < n && g_muzzleN < 8; i++)
        if (all[i].rank == best) g_muzzles[g_muzzleN++] = all[i];
    Log("weapons: muzzle: %d socket(s) of rank %d (screen=%d user=%d)",
        g_muzzleN, best, g_hasScreenSock ? 1 : 0, g_hasUserAttachSock ? 1 : 0);
}
}

// The mounted turret's muzzle in the world (the middle of its barrel tips); false when it has none found.
bool WeaponsTurretMuzzle(uintptr_t pawn, float out[3])
{
    uintptr_t turret = MountedTurretActor(pawn);
    if (!turret) return false;
    if (turret != g_muzzlesOf) ScanMuzzles(turret, (uintptr_t)CurrentWeapon(pawn));
    float sum[3] = {};
    int k = 0;
    for (int i = 0; i < g_muzzleN; i++) {
        float w[3];
        if (!SocketWorld(g_muzzles[i], w)) continue;
        for (int j = 0; j < 3; j++) sum[j] += w[j];
        k++;
    }
    if (!k) return false;
    for (int j = 0; j < 3; j++) out[j] = sum[j] / k;
    return true;
}

// Where the mounted turret points (TnMountableTurretBase.DesiredAimRotation: pitch, yaw in UT rotator units).
// false when the player is not on a turret.
bool WeaponsTurretAim(uintptr_t pawn, int& pitch, int& yaw)
{
    uintptr_t turret = MountedTurretActor(pawn);
    if (!turret) return false;
    pitch = (int)(short)(uint16_t)ReadU32(turret + g_desiredAimOff);
    yaw = (int)(short)(uint16_t)ReadU32(turret + g_desiredAimOff + 4);
    return true;
}

bool WeaponsTurretSeat(uintptr_t pawn, float outEyePos[3], int& outPitch, int& outYaw)
{
    uintptr_t turret = MountedTurretActor(pawn);
    if (!turret) return false;
    if (turret != g_muzzlesOf) ScanMuzzles(turret, (uintptr_t)CurrentWeapon(pawn));
    outPitch = (int)(short)(uint16_t)ReadU32(turret + g_desiredAimOff);
    outYaw = (int)(short)(uint16_t)ReadU32(turret + g_desiredAimOff + 4);

    const float u2r = 6.2831853f / 65536.0f;
    float p = (float)outPitch * u2r, y = (float)outYaw * u2r;
    float cp = cosf(p), sp = sinf(p), cy = cosf(y), sy = sinf(y);
    float aimFwd[3] = { cp * cy, cp * sy, sp };

    float anchor[3] = {};
    bool haveAnchor = false;
    bool fromScreen = false;
    if (g_hasScreenSock && SocketWorld(g_screenSock, anchor)) {
        haveAnchor = true;
        fromScreen = true;
    } else if (g_hasUserAttachSock && SocketWorld(g_userAttachSock, anchor)) {
        haveAnchor = true;
    } else {
        float muz[3] = {};
        if (WeaponsTurretMuzzle(pawn, muz)) {
            anchor[0] = muz[0] - aimFwd[0] * 140.0f;
            anchor[1] = muz[1] - aimFwd[1] * 140.0f;
            anchor[2] = muz[2] - aimFwd[2] * 140.0f;
            haveAnchor = true;
        }
    }
    if (!haveAnchor) return false;

    const float ws = CameraWorldScale();
    const float extraUp = fmaxf(g_cfg.turretEyeUp - 0.35f, 0.0f) * ws;
    char tClsSeat[64] = "";
    ClassName(turret, tClsSeat, sizeof tClsSeat);
    const bool isTallShieldTurret = fromScreen || StrContainsCI(tClsSeat, "Metroplex") || StrContainsCI(tClsSeat, "HeavyIon");
    float backDist = fromScreen ? 55.0f : 35.0f;
    float upDist = isTallShieldTurret ? (fromScreen ? (195.0f + extraUp) : (275.0f + extraUp)) : (165.0f + extraUp);
    outEyePos[0] = anchor[0] - cy * backDist;
    outEyePos[1] = anchor[1] - sy * backDist;
    outEyePos[2] = anchor[2] + upDist;

    // Guarantee clear sightline above turret shield/screen and barrels even when aiming down at tanks
    float muzW[3] = {};
    bool haveMuz = WeaponsTurretMuzzle(pawn, muzW);
    float clearZ = anchor[2] + (isTallShieldTurret ? 165.0f : 115.0f) + extraUp;
    const float muzClear = isTallShieldTurret ? 145.0f : 85.0f;
    if (haveMuz && muzW[2] + muzClear + extraUp > clearZ) clearZ = muzW[2] + muzClear + extraUp;
    if (outEyePos[2] < clearZ) outEyePos[2] = clearZ;

    static uintptr_t s_loggedTurret = 0;
    if (turret != s_loggedTurret) {
        s_loggedTurret = turret;
        char tCls[64] = "?";
        ClassName(turret, tCls, sizeof tCls);
        Log("weapons: turret seat %s fromScreen=%d anchorZ=%.0f muzZ=%.0f(ok=%d) -> eyeZ=%.0f (turretEyeUp=%.2f)",
            tCls, (int)fromScreen, anchor[2], haveMuz ? muzW[2] : 0.0f, (int)haveMuz, outEyePos[2], g_cfg.turretEyeUp);
    }
    return isfinite(outEyePos[0]) && isfinite(outEyePos[1]) && isfinite(outEyePos[2]);
}
// An actor the aim's trace met is the mounted turret itself: the turret, its gun, or any other mountable / mounted piece.
bool WeaponsIsTurretPart(uintptr_t pawn, uintptr_t actor)
{
    if (!actor || !pawn) return false;
    if (actor == (uintptr_t)CurrentWeapon(pawn)) return true;
    char cls[128] = "";
    if (!ClassName(actor, cls, sizeof cls)) return false;
    return strstr(cls, "Mountable") || strstr(cls, "TnWeaponMounted") || strstr(cls, "Turret");
}
bool WeaponsTurretIsShipTurret(uintptr_t pawn)
{
    uintptr_t t = MountedTurretActor(pawn);
    char cls[128] = "";
    if (t && ClassName(t, cls, sizeof cls) &&
        (StrContainsCI(cls, "Transport") || StrContainsCI(cls, "Ship") || StrContainsCI(cls, "Shuttle") ||
         StrContainsCI(cls, "Combaticon") || StrContainsCI(cls, "LockUser") || StrContainsCI(cls, "RocketTurret")))
        return true;
    uintptr_t w = pawn ? (uintptr_t)CurrentWeapon(pawn) : 0;
    if (w && ClassName(w, cls, sizeof cls) &&
        (StrContainsCI(cls, "Transport") || StrContainsCI(cls, "Ship") || StrContainsCI(cls, "Shuttle") ||
         StrContainsCI(cls, "LockUser") || StrContainsCI(cls, "RocketTurret")))
        return true;
    return false;
}
bool WeaponsTurretIsLocked(uintptr_t pawn)
{
    if (WeaponsTurretIsShipTurret(pawn)) return true;
    uintptr_t t = MountedTurretActor(pawn);
    char cls[128] = "";
    return t && ClassName(t, cls, sizeof cls) && StrContainsCI(cls, "LockUser");
}
// vehicle form in first person (the forms were told apart; excludes Grimlock T-Rex which uses dedicated 1st-person dino VR)
bool WeaponsVehicleForm() { return g_formsKnown && !g_robot && !g_trex && GetTickCount() - g_seenAt < 500; }
bool WeaponsTRexForm() { return g_formsKnown && !g_robot && g_trex && GetTickCount() - g_seenAt < 500; }
// the car's nitro is on (or, not known, the left trigger is taken for it)
bool WeaponsNitro() { return WeaponsVehicleForm() && g_nitro != 0 && !g_flying && !g_tank; }
bool WeaponsFlyingForm() { return WeaponsVehicleForm() && g_flying; }
bool WeaponsHeliForm() { return WeaponsVehicleForm() && g_flying && g_heli; }
bool WeaponsJetForm() { return WeaponsVehicleForm() && g_flying && !g_heli; }
bool WeaponsTankForm() { return WeaponsVehicleForm() && g_tank; }

// vr.cpp: the class of the weapon in hand (its grip section); returns a number that changes with it
int WeaponsInHandName(char* out, int n)
{
    std::lock_guard<std::mutex> lock(g_handMutex);
    strcpy_s(out, n, g_handName);
    return g_handVersion;
}

// camera.cpp: the vehicle form's name ("" in robot form); returns a number that changes with it
int WeaponsVehicleFormName(char* out, int n)
{
    std::lock_guard<std::mutex> lock(g_handMutex);
    strcpy_s(out, n, g_formName);
    return g_formVersion;
}

bool WeaponsWantPress() { return InterlockedExchange(&g_pressNext, 0) != 0; }

void WeaponsOnWorldUnload()
{
    g_seenAt = 0;
    g_robot = true;
    g_formsKnown = false;
    g_transforming = false;
    g_bodyWeight = 1.0f;
    g_xformProg.store(0.0f, std::memory_order_relaxed);
    g_xformEnv.store(0.0f, std::memory_order_relaxed);
    g_reloadingNow.store(false, std::memory_order_relaxed);
    g_liveAnimUntil.store(0, std::memory_order_relaxed);
    g_want = nullptr;
    g_tries = 0;
    {
        std::lock_guard<std::mutex> lock(g_handMutex);
        g_handName[0] = '\0';
        g_formName[0] = '\0';
        g_handVersion++;
        g_formVersion++;
    }
    {
        std::lock_guard<std::mutex> lock(g_equipmentMutex);
        g_equipmentSlots = 0;
        g_equipmentPawn = 0;
        g_equipmentTick = 0;
    }
}
