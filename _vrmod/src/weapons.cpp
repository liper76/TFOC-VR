// The player's weapons for the VR weapon wheel (TWFC-VR's weapons.cpp: the list and the switch).
//
// Weapons: Pawn.InvManager's inventory chain (Inventory.Inventory links them). The wheel lists the ones the game's
// "next weapon" button cycles through; choosing one presses that button until it is the weapon in hand (works
// whatever order the game uses). The offsets come from the engine's reflection (PropOffset).
#include "common.h"
#include <mutex>
#include <wctype.h>
#include <algorithm>
#include <math.h>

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
// abilities that are weapons in this game (sentries, drones, jammers...) and vehicle weapons.
bool OffWheelClass(const char* cls)
{
    static const char* const kinds[] = { "Grenade", "Empty", "Axe", "Sword", "Club", "Hammer", "Maul", "Mace", "Staff",
                                         "Dagger", "Spear", "Blade", "Melee", "CarryObject", "Ability", "Sentry", "Drone",
                                         "Vehicle", "Plane", "Jammer", "Data" };
    // (TnWeaponGrenadeLauncher is a gun - a heavy one, _WeaponType 2 - the thrown grenades are the GrenadeBag)
    if (strstr(cls, "GrenadeLauncher") && !strstr(cls, "Vehicle")) return false;
    for (const char* k : kinds)
        if (strstr(cls, k)) return true;
    return false;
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
void* g_pressFrom;
volatile long g_pressNext;         // a "next weapon" press wanted by the game thread (read by VR input)
DWORD g_seenAt;
bool g_formsKnown;                 // TnPawn._CurrentForm / _RobotForm read
volatile bool g_robot;             // the pawn is in robot form (TnPawn._CurrentForm is its _RobotForm)
std::mutex g_equipmentMutex;
uintptr_t g_equipmentPawn;
DWORD g_equipmentTick;
unsigned g_equipmentSlots;

unsigned ReadEquipmentSlots(uintptr_t pawn)
{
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

    // TnPlayerController.DPadLeft / DPadRight pass ability indices 2 / 3.
    unsigned slots = 0;
    for (unsigned slot = 0; slot < 2; ++slot) {
        unsigned index = 2 + slot;
        if (index >= count) break;
        uintptr_t ability = ReadU32(data + index * sizeof(uint32_t));
        if (!ability || ReadU32(ability + owner) != pawn) continue;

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

// The weapon in hand: Pawn.Weapon, or (it can stay empty in this game) the robot form's
// TnRobotForm._ArmAttachmentManager._CurrentWeapon - the gun the body code sees in the hand.
void* CurrentWeapon(uintptr_t pawn)
{
    if (uint32_t w = ReadU32(pawn + g_o.weapon)) return (void*)(uintptr_t)w;
    static int robotForm = -2, aam, cur;
    if (robotForm == -2) {
        robotForm = PropOffset("TransGame.TnPawn._RobotForm");
        aam = PropOffset("TransGame.TnRobotForm._ArmAttachmentManager");
        cur = PropOffset("TransGame.TnArmAttachmentManager._CurrentWeapon");
    }
    if (robotForm <= 0 || aam <= 0 || cur <= 0) return nullptr;
    uint32_t form = ReadU32(pawn + robotForm);
    uint32_t m = form ? ReadU32(form + aam) : 0;
    return m ? (void*)(uintptr_t)ReadU32(m + cur) : nullptr;
}


void UpdateList(uintptr_t pawn)
{
    void* cur = CurrentWeapon(pawn);
    uintptr_t inv = ReadU32(pawn + g_o.invManager);
    void* live[17] = {};
    int n = 0;
    for (uintptr_t w = inv ? ReadU32(inv + g_o.chain) : 0; w && n < 16; w = ReadU32(w + g_o.next)) live[n++] = (void*)w;
    if (cur && n < 16 && !Contains(live, n, cur)) live[n++] = cur;   // (the gun in hand is always on the wheel's list)
    // a new weapon picked up (or one dropped): every one is tried again
    static uintptr_t chainSum;
    uintptr_t sum = n;
    for (int i = 0; i < n; i++) sum = sum * 31 + (uintptr_t)live[i];
    if (sum != chainSum) { chainSum = sum; memset(g_unreachable, 0, sizeof g_unreachable); }
    if (n) Prune(g_unreachable, live, n);
    WeaponList l;
    void* ptrs[8] = {};
    char text[512] = {}, left[512] = {};
    for (int i = 0; i < n && l.count < 8; i++) {
        char cls[128];
        if (!ClassName((uintptr_t)live[i], cls, sizeof cls)) continue;
        if (OffWheelClass(cls) || Unreachable(live[i])) {
            if (strlen(left) + strlen(cls) + 3 < sizeof left) { if (left[0]) strcat_s(left, ", "); strcat_s(left, cls); }
            continue;
        }
        if (live[i] == cur) l.current = l.count;
        DisplayName(cls, l.name[l.count], 40);
        ptrs[l.count++] = live[i];
        if (strlen(text) + strlen(cls) + 3 < sizeof text) { if (text[0]) strcat_s(text, ", "); strcat_s(text, cls); }
    }
    memcpy(g_listWeapon, ptrs, sizeof ptrs);
    static char shown[1100];
    char all[1100];
    sprintf_s(all, "%s%s%s (in hand: %s)", text[0] ? text : "nothing", left[0] ? "; left out: " : "", left,
              cur ? "a weapon" : "nothing");
    if (strcmp(all, shown)) {
        strcpy_s(shown, all);
        Log("weapons: the wheel lists %s", all);
    }
    std::lock_guard<std::mutex> lock(g_listMutex);
    g_list = l;
}

void UpdateSwitch(uintptr_t pawn, DWORD now)
{
    long wi = InterlockedExchange(&g_wantIndex, -1);
    if (wi >= 0 && wi < 8 && g_listWeapon[wi]) {
        g_want = g_listWeapon[wi];
        g_tries = 10;
        g_pressAt = 0;
    }
    void* want = g_want;
    if (!want) return;
    void* cur = CurrentWeapon(pawn);
    if (cur == want) { g_want = nullptr; return; }
    if (g_formsKnown && !g_robot) { g_pressAt = 0; return; }   // (not in robot form: the presses would be lost - wait, no try counted)
    // back where we started (a whole round of "next weapon") or out of tries: that weapon cannot be reached this
    // way - stop, and leave it out of the wheel from now on
    if (g_tries <= 0 || (g_pressAt && cur == g_switchStart && cur != g_pressFrom)) {
        MarkUnreachable(want);
        char cls[128] = "?";
        ClassName((uintptr_t)want, cls, sizeof cls);
        Log("weapons: cannot switch to %s (%d presses) - left out of the wheel for 15 s", cls, 10 - g_tries);
        g_want = nullptr;
        return;
    }
    if (!g_pressAt) g_switchStart = cur;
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

// ---- the muzzle flash: a particle effect right at the gun's muzzle, in front of the eyes ----
// The flash is a HmParticleSystemComponent spawned under the pawn by its HmParticleEffectManagerComponent (it is in
// none of the actor's component arrays); its Template (+0x1E4) is named "...MuzzleFlash...". Found by a sliced scan of
// the object list (a few objects per camera update) and scaled once - the component keeps the scale.
static void FlashScan(uintptr_t pawn)
{
    if (g_cfg.muzzleFlashScale <= 0.0f || fabsf(g_cfg.muzzleFlashScale - 1.0f) < 0.01f) return;
    static int tmplOff = -2, scaleOff = -2;
    static uintptr_t cls;
    static DWORD foundAt;
    if (tmplOff == -2) {
        tmplOff = PropOffset("Engine.ParticleSystemComponent.Template");
        scaleOff = PropOffset("Engine.PrimitiveComponent.Scale");
        if (tmplOff <= 0) tmplOff = 0x1E4;
        if (scaleOff <= 0) scaleOff = 0x1A8;
        Log("weapons: muzzle flash: Template +%X, Scale +%X", tmplOff, scaleOff);
    }
    if (GetTickCount() - foundAt < 30000) return;   // (one found: nothing new for a while)
    if (!cls && !(cls = FindObject("HM_Engine.HmParticleSystemComponent"))) return;
    static uint32_t cursor;
    static uintptr_t lastPawn;
    if (pawn != lastPawn) { lastPawn = pawn; cursor = 0; }   // (a new pawn or level: from the start)
    uint32_t n = ObjCount();
    for (int k = 0; k < 128 && cursor < n; k++, cursor++) {   // (a slice: the object list in ~15 s)
        uintptr_t o = ObjAt(cursor);
        if (!o || ObjClass(o) != cls || ObjOuter(o) != pawn) continue;
        uintptr_t t = ReadU32(o + tmplOff);
        char name[128] = "";
        if (!t || !ObjName(t, name, sizeof name)) continue;
        if (!strstr(name, "Muzzle") && !strstr(name, "Flash")) continue;
        float was = *(float*)(o + scaleOff);
        *(float*)(o + scaleOff) = fminf(fmaxf(g_cfg.muzzleFlashScale, 0.05f), 2.0f);
        foundAt = GetTickCount();
        Log("weapons: muzzle flash %s: scale %.2f -> %.2f", name, was, *(float*)(o + scaleOff));
        return;
    }
    if (cursor >= n) cursor = 0;
}

// The transformation (TnPawn._CurrentTransformation, a TnTransformation): FoC plays the morph on the robot's mesh, so
// the first-person edits (the head and torso shrunk away, the arms on the controllers, the gun's size) made the car
// come out with parts missing and the arms hang in the air till the end. g_bodyWeight says how much of them to apply:
// 1 in robot form, 0 in vehicle form; robot -> vehicle it fades out over the first 0.25 s of the morph, vehicle ->
// robot it fades in over its last 0.35 s.
static volatile float g_bodyWeight = 1.0f;
static volatile bool g_transforming;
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
            else if (robotFormObj && target == robotFormObj) want = std::min(std::max((0.35f - rem) / 0.35f, 0.0f), 1.0f);   // -> robot
            else want = 1.0f - std::min(std::max((dur - rem) / 0.25f, 0.0f), 1.0f);                                         // -> vehicle
            static DWORD told;
            if (now - told > 400) { told = now; Log("weapons: transforming to %s, %.2f of %.2f s left, body edits x%.2f", target == robotFormObj ? "robot" : "vehicle", rem, dur, want); }
        }
    }
    if (active != g_transforming) Log("weapons: transformation %s", active ? "started" : "over");
    g_transforming = active;
    // (smoothed: no pop at either end)
    static DWORD at;
    float dt = at ? std::min((now - at) / 1000.0f, 0.1f) : 0.1f;
    at = now;
    float w = g_bodyWeight;
    w += (want - w) * std::min(dt / 0.06f, 1.0f);
    if (fabsf(w - want) < 0.01f) w = want;
    g_bodyWeight = w;
}
float WeaponsBodyWeight() { return GetTickCount() - g_seenAt < 500 ? g_bodyWeight : 1.0f; }
bool WeaponsTransforming() { return g_transforming && GetTickCount() - g_seenAt < 500; }

// Game thread, once per eye pair while first person runs.
void WeaponsUpdate(uintptr_t pawn)
{
    if (!pawn || !Resolve()) return;
    DWORD now = GetTickCount();
    g_seenAt = now;
    static int curForm = -2, robotForm;
    if (curForm == -2) {
        curForm = PropOffset("TransGame.TnPawn._CurrentForm");
        robotForm = PropOffset("TransGame.TnPawn._RobotForm");
        Log("weapons: TnPawn._CurrentForm +%X, _RobotForm +%X", curForm, robotForm);
    }
    bool robot = curForm > 0 && robotForm > 0 && ReadU32(pawn + robotForm) && ReadU32(pawn + curForm) == ReadU32(pawn + robotForm);
    if (robot) FlashScan(pawn);   // (the flash particles in front of the eyes: MuzzleFlashScale)
    g_formsKnown = curForm > 0 && robotForm > 0 && ReadU32(pawn + robotForm);
    if (robot != g_robot) Log("weapons: %s form", robot ? "robot" : "vehicle");
    g_robot = robot;
    unsigned equipment = robot ? ReadEquipmentSlots(pawn) : 0;
    {
        std::lock_guard<std::mutex> lock(g_equipmentMutex);
        g_equipmentSlots = equipment;
        g_equipmentPawn = pawn;
        g_equipmentTick = now;
    }
    TransformUpdate(pawn, robot, robotForm > 0 ? ReadU32(pawn + robotForm) : 0, now);
    UpdateList(pawn);
    UpdateSwitch(pawn, now);
    // the class in hand (its grip section)
    static void* handOf = (void*)1;
    void* cur = CurrentWeapon(pawn);
    if (cur != handOf) {
        handOf = cur;
        char cls[128] = {};
        if (cur) ClassName((uintptr_t)cur, cls, sizeof cls);
        {
            std::lock_guard<std::mutex> lock(g_handMutex);
            strcpy_s(g_handName, cls);
            g_handVersion++;
        }
        Log("weapons: in hand %s", cls[0] ? cls : "nothing");
    }
}

void WeaponsGetList(WeaponList& out)
{
    std::lock_guard<std::mutex> lock(g_listMutex);
    out = GetTickCount() - g_seenAt < 500 ? g_list : WeaponList();
}

void WeaponsSelect(int index) { g_wantIndex = index; }

// robot form in first person (first person runs: the list is fresh)
bool WeaponsRobotForm() { return g_robot && GetTickCount() - g_seenAt < 500; }

unsigned WeaponsEquipmentSlots()
{
    std::lock_guard<std::mutex> lock(g_equipmentMutex);
    return GetTickCount() - g_equipmentTick < 250 && g_equipmentPawn == CameraFirstPersonPawn() ? g_equipmentSlots : 0;
}

// The gun in hand is a mounted turret's weapon (TnWeaponMountedHeavyIonBlaster...): such a turret turns with the
// pawn's rotation (TnMountableTurretBase.DesiredAimRotation), not with the player controller's.
bool WeaponsMountedTurret(uintptr_t pawn)
{
    char cls[128] = "";
    if (!pawn || !ClassName((uintptr_t)CurrentWeapon(pawn), cls, sizeof cls)) return false;
    return !strncmp(cls, "TnWeaponMounted", 15);
}
// ---- the fixed turret the player is mounted on (TnMountableTurretBase) ----
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx);   // pull.cpp
static int g_mountWeaponOff = -2, g_desiredAimOff;

static void ResolveTurretOffsets()
{
    if (g_mountWeaponOff != -2) return;
    g_mountWeaponOff = PropOffset("TransGame.TnMountableTurretBase.MountedWeapon");
    g_desiredAimOff = PropOffset("TransGame.TnMountableTurretBase.DesiredAimRotation");
    if (g_mountWeaponOff <= 0) g_mountWeaponOff = 0x384;
    if (g_desiredAimOff <= 0) g_desiredAimOff = 0x394;
    Log("weapons: turret MountedWeapon +%X, DesiredAimRotation +%X", g_mountWeaponOff, g_desiredAimOff);
}

// the turret whose MountedWeapon is the gun in hand (found by a scan; cached by the caller)
static uintptr_t FindTurret(uintptr_t weapon)
{
    struct Ctx { uintptr_t weapon, found; } c = { weapon, 0 };
    ForEachActor([](uintptr_t a, void* v) -> bool {
        Ctx& c = *(Ctx*)v;
        char cls[128];
        if (!ClassName(a, cls, sizeof cls) || !strstr(cls, "TnMountable")) return true;
        if (ReadU32(a + g_mountWeaponOff) == (uint32_t)c.weapon) { c.found = a; return false; }
        return true;
    }, &c);
    return c.found;
}

// Where the mounted turret points (TnMountableTurretBase.DesiredAimRotation: pitch, yaw in UT rotator units).
// false when the player is not on a turret.
bool WeaponsTurretAim(uintptr_t pawn, int& pitch, int& yaw)
{
    ResolveTurretOffsets();
    if (!WeaponsMountedTurret(pawn)) return false;
    static uintptr_t turret;
    static DWORD at;
    if (!turret || GetTickCount() - at > 1000) {
        turret = FindTurret((uintptr_t)CurrentWeapon(pawn));
        at = GetTickCount();
    }
    if (!turret) return false;
    pitch = (int)(short)(uint16_t)ReadU32(turret + g_desiredAimOff);
    yaw = (int)(short)(uint16_t)ReadU32(turret + g_desiredAimOff + 4);
    return true;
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
// vehicle form in first person (the forms were told apart)
bool WeaponsVehicleForm() { return g_formsKnown && !g_robot && GetTickCount() - g_seenAt < 500; }

// vr.cpp: the class of the weapon in hand (its grip section); returns a number that changes with it
int WeaponsInHandName(char* out, int n)
{
    std::lock_guard<std::mutex> lock(g_handMutex);
    strcpy_s(out, n, g_handName);
    return g_handVersion;
}

bool WeaponsWantPress() { return InterlockedExchange(&g_pressNext, 0) != 0; }
