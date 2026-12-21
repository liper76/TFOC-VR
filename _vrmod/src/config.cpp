// tfocvr.ini: written with TWFC-VR's options and values on the first start, read at startup and again when edited.
#include "common.h"
#include "default_ini.h"
#include <stdio.h>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <wctype.h>

Config g_cfg;

namespace {
struct IniDoc {
    std::unordered_map<std::wstring, std::unordered_map<std::wstring, std::wstring>> sec;

    static std::wstring Lower(const std::wstring& s) {
        std::wstring r = s;
        for (wchar_t& c : r) c = (wchar_t)towlower(c);
        return r;
    }
    static std::wstring Trim(const std::wstring& s) {
        size_t a = 0, b = s.size();
        while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
        while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
        return s.substr(a, b - a);
    }
    void Load(const std::wstring& path) {
        sec.clear();
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER sz = {};
        if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 4 * 1024 * 1024) { CloseHandle(h); return; }
        std::vector<uint8_t> raw((size_t)sz.QuadPart);
        DWORD got = 0;
        bool ok = ReadFile(h, raw.data(), (DWORD)raw.size(), &got, nullptr) && got == raw.size();
        CloseHandle(h);
        if (!ok) return;

        std::wstring text;
        if (raw.size() >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
            size_t wc = (raw.size() - 2) / 2;
            text.resize(wc);
            if (wc) memcpy(&text[0], raw.data() + 2, wc * 2);
        } else {
            size_t off = (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) ? 3 : 0;
            int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)raw.data() + off, (int)(raw.size() - off), nullptr, 0);
            UINT cp = CP_UTF8;
            if (n <= 0) {
                cp = CP_ACP;
                n = MultiByteToWideChar(CP_ACP, 0, (const char*)raw.data() + off, (int)(raw.size() - off), nullptr, 0);
            }
            if (n > 0) {
                text.resize((size_t)n);
                MultiByteToWideChar(cp, 0, (const char*)raw.data() + off, (int)(raw.size() - off), &text[0], n);
            }
        }

        std::wstring curSec;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t nl = text.find(L'\n', pos);
            if (nl == std::wstring::npos) nl = text.size();
            std::wstring line = Trim(text.substr(pos, nl - pos));
            pos = (nl < text.size()) ? nl + 1 : nl;
            if (line.empty() || line[0] == L';' || line[0] == L'#') continue;
            if (line.front() == L'[') {
                size_t rb = line.find(L']');
                if (rb != std::wstring::npos) curSec = Lower(Trim(line.substr(1, rb - 1)));
                continue;
            }
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) continue;
            std::wstring k = Lower(Trim(line.substr(0, eq)));
            std::wstring v = Trim(line.substr(eq + 1));
            if (v.size() >= 2 && ((v.front() == L'"' && v.back() == L'"') || (v.front() == L'\'' && v.back() == L'\'')))
                v = v.substr(1, v.size() - 2);
            if (!k.empty()) sec[curSec][k] = v;
        }
    }
    const std::wstring* Get(const wchar_t* s, const wchar_t* k) const {
        if (!s || !k) return nullptr;
        auto sit = sec.find(Lower(s));
        if (sit == sec.end()) return nullptr;
        auto kit = sit->second.find(Lower(k));
        if (kit == sit->second.end() || kit->second.empty()) return nullptr;
        return &kit->second;
    }
};
thread_local const IniDoc* g_tlsIni = nullptr;
}

static float IniFloat(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, float def)
{
    if (g_tlsIni) {
        const std::wstring* v = g_tlsIni->Get(sec, key);
        return v ? (float)_wtof(v->c_str()) : def;
    }
    wchar_t buf[64];
    GetPrivateProfileStringW(sec, key, L"", buf, 64, ini.c_str());
    return buf[0] ? (float)_wtof(buf) : def;
}

// [VR] Headset feedback 2026-11-17, item 19 ("every calibration - the body's sizes, the camera on the vehicle - except
// the weapon's is each character's own"): these [VR] keys are read from [Character.<name>] (the player's character,
// body.cpp: e.g. [Character.Vortex]) first, else from [VR] - the shared value every character starts with; the VR menu
// writes them to the character's own section. The weapon grips stay per weapon ([Weapon.<class>]); the player's own
// sizes (UserArmSpan, UserEyeHeight) and the preferences stay shared. The vehicle seat / chase camera: camera.cpp
// ([Vehicle.<form>@<name>]).
static const wchar_t* const kCharKeys[] = {
    L"WorldScale", L"FirstPersonEyeHeight", L"FirstPersonEyeForward", L"TurretEyeUp",
    L"LimbThickness", L"LegThickness", L"ArmSize", L"ArmLength", L"ShoulderWidth", L"ShoulderDrop", L"ArmWidth",
    L"UpperArmWidth", L"HandScale", L"WeaponScale", L"HandOffsetForward", L"HandOffsetRight", L"HandOffsetUp",
    L"VehicleWorldScale", L"VehicleHeadLeash", L"VehicleEyeHeight", L"VehicleEyeForward", L"ChaseDistance", L"ChaseHeight",
};
bool ConfigCharacterKey(const wchar_t* key)
{
    for (const wchar_t* k : kCharKeys) if (!_wcsicmp(k, key)) return true;
    return false;
}
static std::mutex g_cfgCharMutex;
static std::wstring g_cfgCharSec;   // the section the character's values were read from
std::wstring ConfigCharacterSection()
{
    std::lock_guard<std::mutex> lock(g_cfgCharMutex);
    return g_cfgCharSec;
}
// a per-character key: the character's own, else the shared [VR] one, else the built-in default (never the value a
// character before had)
static float CharFloat(const std::wstring& ini, const std::wstring& csec, const wchar_t* key, float def)
{
    if (!csec.empty()) {
        if (g_tlsIni) {
            if (const std::wstring* v = g_tlsIni->Get(csec.c_str(), key)) return (float)_wtof(v->c_str());
        } else {
            wchar_t buf[64];
            GetPrivateProfileStringW(csec.c_str(), key, L"", buf, 64, ini.c_str());
            if (buf[0]) return (float)_wtof(buf);
        }
    }
    return IniFloat(ini, L"VR", key, def);
}

static float CharFloatBruticus(const std::wstring& ini, const std::wstring& csec, const wchar_t* key, float brutDef, float def)
{
    if (!csec.empty()) {
        if (g_tlsIni) {
            if (const std::wstring* v = g_tlsIni->Get(csec.c_str(), key)) return (float)_wtof(v->c_str());
        } else {
            wchar_t buf[64];
            GetPrivateProfileStringW(csec.c_str(), key, L"", buf, 64, ini.c_str());
            if (buf[0]) return (float)_wtof(buf);
        }
        if (!_wcsicmp(csec.c_str(), L"Character.Bruticus")) return brutDef;
    }
    return IniFloat(ini, L"VR", key, def);
}

static std::mutex g_cfgReloadMu;

static void LoadConfigInto(Config& cfg)
{
    std::wstring ini = ModDir() + L"tfocvr.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        FILE* f = _wfopen(ini.c_str(), L"w");
        if (f) {
            fputs(kDefaultIni, f);
            fputs(kDefaultIniPresets, f);
            fclose(f);
        }
    }
    IniDoc doc;
    doc.Load(ini);
    struct TlsGuard { const IniDoc* prev; explicit TlsGuard(const IniDoc* p) : prev(g_tlsIni) { g_tlsIni = p; } ~TlsGuard() { g_tlsIni = prev; } } tlsGuard(&doc);
    static const Config kDef;
    std::wstring csec;
    {
        char who[48];
        BodyCharacterName(who, sizeof who);
        if (who[0]) {
            csec = L"Character.";
            for (const char* c = who; *c; c++) csec += (wchar_t)(unsigned char)*c;
        }
        std::lock_guard<std::mutex> lock(g_cfgCharMutex);
        g_cfgCharSec = csec;
    }
    cfg.fpsLimit = IniFloat(ini, L"General", L"FpsLimit", kDef.fpsLimit);
    cfg.vrFpsLimit = IniFloat(ini, L"General", L"VRFpsLimit", kDef.vrFpsLimit);
    cfg.physicsVariableStep = IniFloat(ini, L"General", L"PhysicsVariableStep", kDef.physicsVariableStep ? 1.0f : 0.0f) != 0.0f;
    cfg.physicsMaxSubSteps = (int)IniFloat(ini, L"General", L"PhysicsMaxSubSteps", (float)kDef.physicsMaxSubSteps);
    cfg.shotFromHand = (int)IniFloat(ini, L"VR", L"ShotFromHand", (float)kDef.shotFromHand);
    cfg.handsStopAtWalls = (int)IniFloat(ini, L"VR", L"HandsStopAtWalls", (float)kDef.handsStopAtWalls);
    cfg.wallGunLength = IniFloat(ini, L"VR", L"WallGunLength", kDef.wallGunLength);
    cfg.wallHandLength = IniFloat(ini, L"VR", L"WallHandLength", kDef.wallHandLength);
    cfg.texturePoolMB = IniFloat(ini, L"General", L"TexturePoolMB", kDef.texturePoolMB);
    cfg.debugDumps = (int)IniFloat(ini, L"Debug", L"Dumps", 0.0f);
    cfg.vrEnabled = (int)IniFloat(ini, L"VR", L"Enabled", (float)kDef.vrEnabled);
    cfg.vrMode = (int)IniFloat(ini, L"VR", L"Mode", (float)kDef.vrMode);
    cfg.worldScale = CharFloatBruticus(ini, csec, L"WorldScale", 660.0f, kDef.worldScale);
    cfg.floorMatchScale = (int)IniFloat(ini, L"VR", L"FloorMatchScale", (float)kDef.floorMatchScale);
    cfg.playerHeight = IniFloat(ini, L"VR", L"PlayerHeight", kDef.playerHeight);
    cfg.trexFirstPerson = (int)IniFloat(ini, L"VR", L"TRexFirstPerson", (float)kDef.trexFirstPerson);
    cfg.transformMode = (int)IniFloat(ini, L"VR", L"TransformMode", (float)kDef.transformMode);
    if (cfg.transformMode < 0) cfg.transformMode = 0;
    if (cfg.transformMode > 3) cfg.transformMode = 3;
    cfg.recoilScale = IniFloat(ini, L"Input", L"RecoilScale", kDef.recoilScale);
    cfg.stickCrouch = (int)IniFloat(ini, L"Input", L"StickCrouch", (float)kDef.stickCrouch);
    cfg.physLocomotion = (int)IniFloat(ini, L"Input", L"PhysLocomotion", (float)kDef.physLocomotion);
    cfg.physClimb = (int)IniFloat(ini, L"Input", L"PhysClimb", (float)kDef.physClimb);
    cfg.bonelabSprint = (int)IniFloat(ini, L"Input", L"BonelabSprint", (float)kDef.bonelabSprint);
    cfg.physPushback = (int)IniFloat(ini, L"Input", L"PhysPushback", (float)kDef.physPushback);
    cfg.physWeight = IniFloat(ini, L"Input", L"PhysWeight", kDef.physWeight);
    cfg.fovScale = IniFloat(ini, L"VR", L"FovScale", kDef.fovScale);
    cfg.levelView = (int)IniFloat(ini, L"VR", L"LevelView", (float)kDef.levelView);
    cfg.renderWidth = (int)IniFloat(ini, L"VR", L"RenderWidth", (float)kDef.renderWidth);
    cfg.renderHeight = (int)IniFloat(ini, L"VR", L"RenderHeight", (float)kDef.renderHeight);
    cfg.renderScale = IniFloat(ini, L"VR", L"RenderScale", kDef.renderScale);
    cfg.maxRenderSize = (int)IniFloat(ini, L"VR", L"MaxRenderSize", (float)kDef.maxRenderSize);
    cfg.cameraMode = (int)IniFloat(ini, L"VR", L"CameraMode", (float)kDef.cameraMode);
    cfg.aimMode = (int)IniFloat(ini, L"VR", L"AimMode", (float)kDef.aimMode);
    cfg.vrHud = (int)IniFloat(ini, L"HUD", L"FloatingHud", (float)kDef.vrHud);
    cfg.hudDistance = IniFloat(ini, L"HUD", L"Distance", kDef.hudDistance);
    cfg.hudWidth = IniFloat(ini, L"HUD", L"Width", kDef.hudWidth);
    cfg.hudFollowSpeed = IniFloat(ini, L"HUD", L"FollowSpeed", kDef.hudFollowSpeed);
    cfg.hudMinimal = (int)IniFloat(ini, L"HUD", L"Minimal", (float)kDef.hudMinimal);
    cfg.subtitleScale = IniFloat(ini, L"HUD", L"SubtitleScale", kDef.subtitleScale);
    cfg.hudPrompts = (int)IniFloat(ini, L"HUD", L"Prompts", (float)kDef.hudPrompts);
    cfg.reticle = (int)IniFloat(ini, L"VR", L"Reticle", (float)kDef.reticle);
    cfg.reticleDistance = IniFloat(ini, L"VR", L"ReticleDistance", kDef.reticleDistance);
    cfg.syncEyeTime = (int)IniFloat(ini, L"VR", L"SyncEyeTime", (float)kDef.syncEyeTime);
    cfg.stereoPerFrame = (int)IniFloat(ini, L"VR", L"StereoPerFrame", (float)kDef.stereoPerFrame);
    cfg.rightViewState = (int)IniFloat(ini, L"VR", L"RightViewState", (float)kDef.rightViewState);
    cfg.singleThreadRender = (int)IniFloat(ini, L"VR", L"SingleThreadRender", (float)kDef.singleThreadRender);
    cfg.syncEyeTimeVehicle = (int)IniFloat(ini, L"VR", L"SyncEyeTimeVehicle", (float)kDef.syncEyeTimeVehicle);
    cfg.autoScale = 0;   // the T-pose scale is off (the user asked: it misjudged); WorldScale is set by hand
    cfg.userArmSpan = IniFloat(ini, L"VR", L"UserArmSpan", kDef.userArmSpan);
    cfg.userEyeHeight = IniFloat(ini, L"VR", L"UserEyeHeight", kDef.userEyeHeight);
    cfg.heldFrameTime = IniFloat(ini, L"VR", L"HeldFrameTime", (float)kDef.heldFrameTime);
    cfg.handIK = (int)IniFloat(ini, L"VR", L"HandIK", (float)kDef.handIK);
    cfg.meleeGesture = (int)IniFloat(ini, L"Input", L"MeleeGesture", (float)kDef.meleeGesture);
    cfg.meleeSpeed = IniFloat(ini, L"Input", L"MeleeSpeed", kDef.meleeSpeed);
    cfg.throwGesture = (int)IniFloat(ini, L"Input", L"ThrowGesture", (float)kDef.throwGesture);
    cfg.throwSpeed = IniFloat(ini, L"Input", L"ThrowSpeed", kDef.throwSpeed);
    cfg.throwAssist = (int)IniFloat(ini, L"Input", L"ThrowAssist", (float)kDef.throwAssist);
    cfg.grenadeGrab = (int)IniFloat(ini, L"Input", L"GrenadeGrab", (float)kDef.grenadeGrab);
    cfg.tech3DHolo = (int)IniFloat(ini, L"Input", L"Tech3DHolo", (float)kDef.tech3DHolo);
    cfg.holoWeaponSelect = (int)IniFloat(ini, L"Input", L"HoloWeaponSelect", (float)kDef.holoWeaponSelect);
    cfg.wristMenu = (int)IniFloat(ini, L"Input", L"WristMenu", (float)kDef.wristMenu);
    cfg.techArm = (int)IniFloat(ini, L"Input", L"TechArm", (float)kDef.techArm);
    cfg.techSound = (int)IniFloat(ini, L"Input", L"TechSound", (float)kDef.techSound);
    cfg.techSoundVolume = IniFloat(ini, L"Input", L"TechSoundVolume", kDef.techSoundVolume);
    cfg.zoneHaptics = (int)IniFloat(ini, L"Input", L"ZoneHaptics", (float)kDef.zoneHaptics);
    cfg.weaponHaptics = (int)IniFloat(ini, L"Input", L"WeaponHaptics", (float)kDef.weaponHaptics);
    cfg.weaponHapticsStrength = IniFloat(ini, L"Input", L"WeaponHapticsStrength", kDef.weaponHapticsStrength);
    cfg.hitHaptics = (int)IniFloat(ini, L"Input", L"HitHaptics", (float)kDef.hitHaptics);
    cfg.hitHapticsStrength = IniFloat(ini, L"Input", L"HitHapticsStrength", kDef.hitHapticsStrength);
    cfg.gameRumble = (int)IniFloat(ini, L"Input", L"GameRumble", (float)kDef.gameRumble);
    cfg.gameRumbleStrength = IniFloat(ini, L"Input", L"GameRumbleStrength", kDef.gameRumbleStrength);
    cfg.grenadeThrowScale = IniFloat(ini, L"Input", L"GrenadeThrowScale", kDef.grenadeThrowScale);
    cfg.grenadeGravity = IniFloat(ini, L"Input", L"GrenadeGravity", kDef.grenadeGravity);
    cfg.grenadeBelt = (int)IniFloat(ini, L"Input", L"GrenadeBelt", (float)kDef.grenadeBelt);
    cfg.grenadeScale = IniFloat(ini, L"Input", L"GrenadeScale", kDef.grenadeScale);
    cfg.cutscenes3D = (int)IniFloat(ini, L"VR", L"Cutscenes3D", (float)kDef.cutscenes3D);
    cfg.cutsceneExitGlide = (int)IniFloat(ini, L"VR", L"CutsceneExitGlide", (float)kDef.cutsceneExitGlide);
    cfg.immersiveHeadRot = 0; // Removed per user preference (level VR horizon always)
    cfg.immersiveVehicle = (int)IniFloat(ini, L"VR", L"ImmersiveVehicle", (float)kDef.immersiveVehicle);
    cfg.immersiveTiltAngle = IniFloat(ini, L"VR", L"ImmersiveTiltAngle", kDef.immersiveTiltAngle);
    cfg.motionBlur = (int)IniFloat(ini, L"VR", L"MotionBlur", (float)kDef.motionBlur);
    cfg.depthOfField = (int)IniFloat(ini, L"VR", L"DepthOfField", (float)kDef.depthOfField);
    cfg.cutsceneFirstPerson = (int)IniFloat(ini, L"VR", L"CutsceneFirstPerson", (float)kDef.cutsceneFirstPerson);
    {
        // CutsceneGameCamera: package name starts (a comma list; empty = none); no line = the default (L04)
        wchar_t b[200] = {};
        GetPrivateProfileStringW(L"VR", L"CutsceneGameCamera", L"\x01", b, 200, ini.c_str());
        if (b[0] != 1) {
            int i = 0;
            for (; b[i] && i < (int)sizeof cfg.cutsceneGameCamera - 1; i++) cfg.cutsceneGameCamera[i] = b[i] < 128 ? (char)b[i] : '?';
            cfg.cutsceneGameCamera[i] = 0;
        }
    }
    {
        wchar_t b[256] = {};
        GetPrivateProfileStringW(L"VR", L"CutsceneForceFirstPerson", L"\x01", b, 256, ini.c_str());
        if (b[0] != 1) {
            int i = 0;
            for (; b[i] && i < (int)sizeof cfg.cutsceneForceFirstPerson - 1; i++) cfg.cutsceneForceFirstPerson[i] = b[i] < 128 ? (char)b[i] : '?';
            cfg.cutsceneForceFirstPerson[i] = 0;
        }
    }
    cfg.cutsceneTurnTime = IniFloat(ini, L"VR", L"CutsceneTurnTime", kDef.cutsceneTurnTime);
    cfg.cutsceneHideChest = (int)IniFloat(ini, L"VR", L"CutsceneHideChest", (float)kDef.cutsceneHideChest);
    cfg.cutsceneFollowBody = (int)IniFloat(ini, L"VR", L"CutsceneFollowBody", (float)kDef.cutsceneFollowBody);
    cfg.cutsceneFollowAngle = IniFloat(ini, L"VR", L"CutsceneFollowAngle", kDef.cutsceneFollowAngle);
    cfg.cutsceneEyes = (int)IniFloat(ini, L"VR", L"CutsceneEyes", (float)kDef.cutsceneEyes);
    cfg.followSpecialMoves = (int)IniFloat(ini, L"VR", L"FollowSpecialMoves", (float)kDef.followSpecialMoves);
    cfg.cutsceneLockHead = (int)IniFloat(ini, L"VR", L"CutsceneLockHead", (float)kDef.cutsceneLockHead);
    cfg.reticleSize = IniFloat(ini, L"VR", L"ReticleSize", kDef.reticleSize);
    cfg.reticleStyle = (int)IniFloat(ini, L"VR", L"ReticleStyle", (float)kDef.reticleStyle);
    cfg.scope = (int)IniFloat(ini, L"VR", L"Scope", (float)kDef.scope);
    cfg.scopeZoom = IniFloat(ini, L"VR", L"ScopeZoom", kDef.scopeZoom);
    cfg.scopeSize = IniFloat(ini, L"VR", L"ScopeSize", kDef.scopeSize);
    cfg.scopeForward = IniFloat(ini, L"VR", L"ScopeForward", kDef.scopeForward);
    cfg.scopeUp = IniFloat(ini, L"VR", L"ScopeUp", kDef.scopeUp);
    cfg.scopeHideGun = (int)IniFloat(ini, L"VR", L"ScopeHideGun", (float)kDef.scopeHideGun);
    cfg.hudMarkersInEyes = (int)IniFloat(ini, L"HUD", L"MarkersInEyes", (float)kDef.hudMarkersInEyes);
    cfg.vrPrompts = (int)IniFloat(ini, L"HUD", L"VRPrompts", (float)kDef.vrPrompts);
    cfg.meleeIndicator = (int)IniFloat(ini, L"HUD", L"MeleeIndicator", (float)kDef.meleeIndicator);
    {
        wchar_t b[96];
        GetPrivateProfileStringW(L"Input", L"BeltOffset", L"", b, 96, ini.c_str());
        float o[3];
        if (swscanf_s(b, L"%f,%f,%f", &o[0], &o[1], &o[2]) == 3) memcpy(cfg.beltOffset, o, sizeof(o));
    }
    cfg.designator = (int)IniFloat(ini, L"Input", L"Designator", (float)kDef.designator);
    {
        wchar_t b[96];
        GetPrivateProfileStringW(L"Input", L"DesignatorOffset", L"", b, 96, ini.c_str());
        float o[3];
        if (swscanf_s(b, L"%f,%f,%f", &o[0], &o[1], &o[2]) == 3) memcpy(cfg.designatorOffset, o, sizeof(o));
    }
    cfg.fingerPoses = (int)IniFloat(ini, L"VR", L"FingerPoses", (float)kDef.fingerPoses);
    cfg.fingerPalmSign = (int)IniFloat(ini, L"VR", L"FingerPalmSign", (float)kDef.fingerPalmSign);
    cfg.pull = (int)IniFloat(ini, L"Input", L"Pull", (float)kDef.pull);
    cfg.pullRange = IniFloat(ini, L"Input", L"PullRange", kDef.pullRange);
    cfg.pullConeDeg = IniFloat(ini, L"Input", L"PullCone", kDef.pullConeDeg);
    cfg.pullSpeed = IniFloat(ini, L"Input", L"PullSpeed", kDef.pullSpeed);
    cfg.pullAutoTake = (int)IniFloat(ini, L"Input", L"PullAutoTake", (float)kDef.pullAutoTake);
    cfg.pullTrace = (int)IniFloat(ini, L"Input", L"PullTrace", (float)kDef.pullTrace);
    cfg.pullMark = (int)IniFloat(ini, L"Input", L"PullMark", (float)kDef.pullMark);
    cfg.plantByHand = (int)IniFloat(ini, L"Input", L"PlantByHand", (float)kDef.plantByHand);
    cfg.plantNear = IniFloat(ini, L"Input", L"PlantNear", kDef.plantNear);
    cfg.plantSnap = IniFloat(ini, L"Input", L"PlantSnap", kDef.plantSnap);
    cfg.plantReach = IniFloat(ini, L"Input", L"PlantReach", kDef.plantReach);
    cfg.plantGameMesh = (int)IniFloat(ini, L"Input", L"PlantGameMesh", (float)kDef.plantGameMesh);
    cfg.plantBombSize = IniFloat(ini, L"Input", L"PlantBombSize", kDef.plantBombSize);
    {
        wchar_t b[96];
        GetPrivateProfileStringW(L"Input", L"PlantBombAt", L"", b, 96, ini.c_str());
        float o[3];
        if (swscanf_s(b, L"%f,%f,%f", &o[0], &o[1], &o[2]) == 3) memcpy(cfg.plantBombAt, o, sizeof(o));
    }
    cfg.transformGesture = (int)IniFloat(ini, L"Input", L"TransformGesture", (float)kDef.transformGesture);
    cfg.turretGrips = (int)IniFloat(ini, L"Input", L"TurretGrips", (float)kDef.turretGrips);
    cfg.leverByHand = (int)IniFloat(ini, L"Input", L"LeverByHand", (float)kDef.leverByHand);
    cfg.leverNear = IniFloat(ini, L"Input", L"LeverNear", kDef.leverNear);
    cfg.leverRadius = IniFloat(ini, L"Input", L"LeverRadius", kDef.leverRadius);
    cfg.leverGrabStart = (int)IniFloat(ini, L"Input", L"LeverGrabStart", (float)kDef.leverGrabStart);
    cfg.gripUse = (int)IniFloat(ini, L"Input", L"GripUse", (float)kDef.gripUse);
    cfg.twoHanded = (int)IniFloat(ini, L"Input", L"TwoHanded", (float)kDef.twoHanded);
    cfg.swapHands = (int)IniFloat(ini, L"Input", L"SwapHands", (float)kDef.swapHands);
    cfg.twoHandReach = IniFloat(ini, L"Input", L"TwoHandReach", kDef.twoHandReach);
    cfg.twoHandRadius = IniFloat(ini, L"Input", L"TwoHandRadius", kDef.twoHandRadius);
    cfg.gunstock = (int)IniFloat(ini, L"Input", L"Gunstock", (float)kDef.gunstock);
    cfg.weaponSmoothing = IniFloat(ini, L"Input", L"WeaponSmoothing", kDef.weaponSmoothing);
    cfg.autoAlignWeapons = (int)IniFloat(ini, L"VR", L"AutoAlignWeapons", (float)kDef.autoAlignWeapons);
    cfg.elbowInGun[0] = IniFloat(ini, L"Input", L"ElbowInGunForward", kDef.elbowInGun[0]);   // (temporary)
    cfg.elbowInGun[1] = IniFloat(ini, L"Input", L"ElbowInGunUp", kDef.elbowInGun[1]);
    cfg.elbowInGun[2] = IniFloat(ini, L"Input", L"ElbowInGunOut", kDef.elbowInGun[2]);
    {   // (optional: StockShoulder, StockButt, StockSight - x,y,z metres)
        const wchar_t* keys[3] = { L"StockShoulder", L"StockButt", L"StockSight" };
        float* dst[3] = { cfg.stockShoulder, cfg.stockButt, cfg.stockSight };
        for (int k = 0; k < 3; k++) {
            wchar_t b[96];
            GetPrivateProfileStringW(L"Input", keys[k], L"", b, 96, ini.c_str());
            float o[3];
            if (swscanf_s(b, L"%f,%f,%f", &o[0], &o[1], &o[2]) == 3) memcpy(dst[k], o, sizeof(o));
        }
    }
    cfg.physicalAim = (int)IniFloat(ini, L"Input", L"PhysicalAim", (float)kDef.physicalAim);
    cfg.gripAbilities = (int)IniFloat(ini, L"Input", L"GripAbilities", (float)kDef.gripAbilities);
    cfg.wheelSize = IniFloat(ini, L"Input", L"WheelSize", kDef.wheelSize);
    cfg.leftWheel = (int)IniFloat(ini, L"Input", L"LeftWheel", (float)kDef.leftWheel);
    cfg.skipHold = IniFloat(ini, L"Input", L"SkipHold", kDef.skipHold);
    cfg.forceSkipScenes = (int)IniFloat(ini, L"Input", L"ForceSkipScenes", (float)kDef.forceSkipScenes);
    cfg.handOffset[0] = CharFloat(ini, csec, L"HandOffsetForward", 0.0f);
    cfg.handOffset[1] = CharFloat(ini, csec, L"HandOffsetRight", 0.0f);
    cfg.handOffset[2] = CharFloat(ini, csec, L"HandOffsetUp", 0.0f);
    {
        // GunGrip / Foregrip: set in the headset (hold the menu button), comma separated numbers
        wchar_t buf[200] = {};
        float v[7];
        GetPrivateProfileStringW(L"VR", L"GunGrip", L"", buf, 200, ini.c_str());
        if (!buf[0]) GetPrivateProfileStringW(L"Input", L"GunGrip", L"", buf, 200, ini.c_str());
        if (swscanf_s(buf, L"%f,%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7) memcpy(cfg.gunGrip, v, sizeof(v));
        GetPrivateProfileStringW(L"VR", L"EmptyGripR", L"", buf, 200, ini.c_str());   // the empty right hand (setup)
        if (swscanf_s(buf, L"%f,%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7) memcpy(cfg.emptyGripR, v, sizeof(v));
        GetPrivateProfileStringW(L"VR", L"Foregrip", L"", buf, 200, ini.c_str());
        if (!buf[0]) GetPrivateProfileStringW(L"Input", L"Foregrip", L"", buf, 200, ini.c_str());
        cfg.foregripSet = swscanf_s(buf, L"%f,%f,%f", &v[0], &v[1], &v[2]) == 3 &&
                            v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > 0.05f * 0.05f;   // not on the right hand itself
        if (cfg.foregripSet) memcpy(cfg.foregrip, v, 3 * sizeof(float));
    }
    cfg.abilityYield = IniFloat(ini, L"VR", L"AbilityAnimation", kDef.abilityYield);
    cfg.noNearFade = IniFloat(ini, L"VR", L"NoNearFade", kDef.noNearFade);
    cfg.nearClip = IniFloat(ini, L"VR", L"NearClip", kDef.nearClip);
    cfg.showBody = (int)IniFloat(ini, L"VR", L"ShowBody", (float)kDef.showBody);
    cfg.limbThickness = CharFloat(ini, csec, L"LimbThickness", kDef.limbThickness);
    cfg.legThickness = CharFloat(ini, csec, L"LegThickness", kDef.legThickness);
    cfg.armSize = CharFloat(ini, csec, L"ArmSize", kDef.armSize);
    cfg.armFit = (int)IniFloat(ini, L"VR", L"ArmFit", (float)kDef.armFit);
    // Special colossal characters (Bruticus, Grimlock) keep their own natural proportions rather than inheriting
    // standard humanoid arm/hand/weapon defaults from [VR].
    const bool colossalChar = wcsstr(csec.c_str(), L"Bruticus") != nullptr || wcsstr(csec.c_str(), L"Grimlock") != nullptr;
    cfg.armLength = colossalChar ? IniFloat(ini, csec.c_str(), L"ArmLength", 0.0f) : CharFloat(ini, csec, L"ArmLength", kDef.armLength);
    cfg.shoulderWidth = CharFloat(ini, csec, L"ShoulderWidth", kDef.shoulderWidth);
    cfg.shoulderDrop = CharFloat(ini, csec, L"ShoulderDrop", kDef.shoulderDrop);
    cfg.armWidth = colossalChar ? IniFloat(ini, csec.c_str(), L"ArmWidth", 0.90f) : CharFloat(ini, csec, L"ArmWidth", kDef.armWidth);
    cfg.upperArmWidth = colossalChar ? IniFloat(ini, csec.c_str(), L"UpperArmWidth", 0.90f) : CharFloat(ini, csec, L"UpperArmWidth", kDef.upperArmWidth);
    cfg.armJoin = (int)IniFloat(ini, L"VR", L"ArmJoin", (float)kDef.armJoin);
    cfg.handScale = colossalChar ? IniFloat(ini, csec.c_str(), L"HandScale", 0.85f) : CharFloat(ini, csec, L"HandScale", kDef.handScale);
    cfg.weaponScale = colossalChar ? IniFloat(ini, csec.c_str(), L"WeaponScale", 0.90f) : CharFloat(ini, csec, L"WeaponScale", kDef.weaponScale);
    cfg.crouchLegs = (int)IniFloat(ini, L"VR", L"CrouchLegs", (float)kDef.crouchLegs);
    cfg.legsUnderHead = (int)IniFloat(ini, L"VR", L"LegsUnderHead", (float)kDef.legsUnderHead);
    cfg.legsKeep = (int)IniFloat(ini, L"VR", L"LegsKeep", (float)kDef.legsKeep);
    cfg.legsStrideHold = IniFloat(ini, L"VR", L"LegsStrideHold", kDef.legsStrideHold);
    cfg.muzzleFlashScale = IniFloat(ini, L"VR", L"MuzzleFlashScale", kDef.muzzleFlashScale);
    cfg.damageVignette = (int)IniFloat(ini, L"VR", L"DamageVignette", (float)kDef.damageVignette);
    cfg.handCollision = (int)IniFloat(ini, L"VR", L"HandCollision", (float)kDef.handCollision);
    cfg.tightWallApproach = (int)IniFloat(ini, L"VR", L"TightWallApproach", (float)kDef.tightWallApproach);
    {
        // the mod's own text (VR menu, weapon wheel): en / ru, or auto = Russian for a Russian, Ukrainian or
        // Belarusian Windows, English otherwise
        wchar_t b[16] = {};
        GetPrivateProfileStringW(L"General", L"Language", L"auto", b, 16, ini.c_str());
        LANGID ui = PRIMARYLANGID(GetUserDefaultUILanguage());
        bool ru = !_wcsicmp(b, L"ru") || (_wcsicmp(b, L"en") && (ui == LANG_RUSSIAN || ui == LANG_UKRAINIAN || ui == LANG_BELARUSIAN));
        cfg.english = ru ? 0 : 1;
    }
    cfg.bodyFollowHead = (int)IniFloat(ini, L"VR", L"BodyFollowHead", (float)kDef.bodyFollowHead);
    cfg.bodyFacesHead = (int)IniFloat(ini, L"VR", L"BodyFacesHead", (float)kDef.bodyFacesHead);
    cfg.vehicleCamera = (int)IniFloat(ini, L"VR", L"VehicleCamera", (float)kDef.vehicleCamera);
    cfg.chaseDistance = CharFloat(ini, csec, L"ChaseDistance", kDef.chaseDistance);
    cfg.chaseHeight = CharFloat(ini, csec, L"ChaseHeight", kDef.chaseHeight);
    cfg.vehicleWorldScale = CharFloat(ini, csec, L"VehicleWorldScale", kDef.vehicleWorldScale);
    cfg.vehicleHeadLeash = CharFloat(ini, csec, L"VehicleHeadLeash", kDef.vehicleHeadLeash);
    cfg.vehicleSeatOnMesh = (int)IniFloat(ini, L"VR", L"VehicleSeatOnMesh", (float)kDef.vehicleSeatOnMesh);
    cfg.menuInWorld = (int)IniFloat(ini, L"VR", L"MenuInWorld", (float)kDef.menuInWorld);
    cfg.storeScreen = (int)IniFloat(ini, L"VR", L"StoreScreen", (float)kDef.storeScreen);
    {
        wchar_t b[96];
        GetPrivateProfileStringW(L"VR", L"StoreScreenAt", L"", b, 96, ini.c_str());
        float o[4];
        if (swscanf_s(b, L"%f,%f,%f,%f", &o[0], &o[1], &o[2], &o[3]) == 4) memcpy(cfg.storeScreenAt, o, sizeof(o));
    }
    cfg.menuRoomMode = (int)IniFloat(ini, L"VR", L"MenuRoomMode", (float)kDef.menuRoomMode);
    if (cfg.menuRoomMode < 0) cfg.menuRoomMode = 0;
    if (cfg.menuRoomMode > 1) cfg.menuRoomMode = 1;
    cfg.menuRoomTheme = (int)IniFloat(ini, L"VR", L"MenuRoomTheme", (float)kDef.menuRoomTheme);
    if (cfg.menuRoomTheme < 0) cfg.menuRoomTheme = 0;
    if (cfg.menuRoomTheme > 2) cfg.menuRoomTheme = 2;
    cfg.menuCurved = (int)IniFloat(ini, L"VR", L"MenuCurved", (float)kDef.menuCurved);
    cfg.menuScreenDist = IniFloat(ini, L"VR", L"MenuScreenDist", kDef.menuScreenDist);
    cfg.menuScreenWidth = IniFloat(ini, L"VR", L"MenuScreenWidth", kDef.menuScreenWidth);
    cfg.menuCurveDeg = IniFloat(ini, L"VR", L"MenuCurveDeg", kDef.menuCurveDeg);
    cfg.pauseScreenDist = IniFloat(ini, L"VR", L"PauseScreenDist", kDef.pauseScreenDist);
    cfg.pauseScreenWidth = IniFloat(ini, L"VR", L"PauseScreenWidth", kDef.pauseScreenWidth);
    cfg.pauseCurveDeg = IniFloat(ini, L"VR", L"PauseCurveDeg", kDef.pauseCurveDeg);
    cfg.vehicleRoofClamp = (int)IniFloat(ini, L"VR", L"VehicleRoofClamp", (float)kDef.vehicleRoofClamp);
    cfg.chaseCollide = (int)IniFloat(ini, L"VR", L"ChaseCollide", (float)kDef.chaseCollide);
    cfg.chaseAutoFirstPerson = (int)IniFloat(ini, L"VR", L"ChaseAutoFirstPerson", (float)kDef.chaseAutoFirstPerson);
    cfg.vehicleHeadAim = (int)IniFloat(ini, L"VR", L"VehicleHeadAim", (float)kDef.vehicleHeadAim);
    cfg.boostSteerLead = IniFloat(ini, L"VR", L"BoostSteerLead", kDef.boostSteerLead);
    cfg.vehicleEyeHeight = CharFloat(ini, csec, L"VehicleEyeHeight", kDef.vehicleEyeHeight);
    cfg.vehicleEyeForward = CharFloat(ini, csec, L"VehicleEyeForward", kDef.vehicleEyeForward);
    cfg.moveByHead = (int)IniFloat(ini, L"Input", L"MoveByHead", (float)kDef.moveByHead);
    cfg.dashAlongHead = (int)IniFloat(ini, L"Input", L"DashAlongHead", (float)kDef.dashAlongHead);
    cfg.eyeHeight = CharFloatBruticus(ini, csec, L"FirstPersonEyeHeight", 520.0f, kDef.eyeHeight);
    cfg.eyeForward = CharFloatBruticus(ini, csec, L"FirstPersonEyeForward", 85.0f, kDef.eyeForward);
    cfg.turretEyeUp = CharFloat(ini, csec, L"TurretEyeUp", kDef.turretEyeUp);
    // Old shipped default (0.35 m) placed eyes behind the turret shield; lift untouched INIs in-memory without touching disk.
    if (fabsf(cfg.turretEyeUp - 0.35f) < 0.005f) cfg.turretEyeUp = kDef.turretEyeUp;
    cfg.keepStickPitch = (int)IniFloat(ini, L"VR", L"KeepStickPitch", (float)kDef.keepStickPitch);
    cfg.snapTurnDeg = (int)IniFloat(ini, L"Input", L"SnapTurnDegrees", (float)kDef.snapTurnDeg);
    cfg.smoothTurnDegPerSec = IniFloat(ini, L"Input", L"SmoothTurnSpeed", kDef.smoothTurnDegPerSec);
    cfg.ownTurning = (int)IniFloat(ini, L"Input", L"VRTurning", (float)kDef.ownTurning);
    cfg.screenDistance = IniFloat(ini, L"VR", L"ScreenDistance", kDef.screenDistance);
    cfg.screenWidth = IniFloat(ini, L"VR", L"ScreenWidth", kDef.screenWidth);
    cfg.screenHeight = IniFloat(ini, L"VR", L"ScreenHeight", 0.0f);
    cfg.vrControllers = (int)IniFloat(ini, L"Input", L"VRControllers", (float)kDef.vrControllers);
    cfg.stickDeadzone = IniFloat(ini, L"Input", L"StickDeadzone", kDef.stickDeadzone);
    cfg.stickOuterDeadzone = IniFloat(ini, L"Input", L"StickOuterDeadzone", kDef.stickOuterDeadzone);
    cfg.alwaysFocused = (int)IniFloat(ini, L"Input", L"AlwaysFocused", (float)kDef.alwaysFocused);
    cfg.blockMouseKeyboard = (int)IniFloat(ini, L"Input", L"BlockMouseKeyboard", (float)kDef.blockMouseKeyboard);
    cfg.buttonHints = (int)IniFloat(ini, L"HUD", L"ButtonHints", (float)kDef.buttonHints);
    cfg.debugAutomation = (int)IniFloat(ini, L"Debug", L"Automation", 0.0f);
    cfg.logFps = (int)IniFloat(ini, L"Debug", L"LogFps", 0.0f);
    cfg.probeCamera = (int)IniFloat(ini, L"Debug", L"ProbeCamera", 0.0f);
    cfg.fakeHmd = (int)IniFloat(ini, L"Debug", L"FakeHmd", 0.0f);
    cfg.netUseTcpDriver = (int)IniFloat(ini, L"Network", L"NetUseTcpDriver", (float)kDef.netUseTcpDriver);
    cfg.netSteamAppId = (int)IniFloat(ini, L"Network", L"NetSteamAppId", (float)kDef.netSteamAppId);
    cfg.netGamePort = (int)IniFloat(ini, L"Network", L"NetGamePort", (float)kDef.netGamePort);
    cfg.netTunnelPort = (int)IniFloat(ini, L"Network", L"NetTunnelPort", (float)kDef.netTunnelPort);
    cfg.netControlPort = (int)IniFloat(ini, L"Network", L"NetControlPort", (float)kDef.netControlPort);
    cfg.netQueryPort = (int)IniFloat(ini, L"Network", L"NetQueryPort", (float)kDef.netQueryPort);
    cfg.netPosePort = (int)IniFloat(ini, L"Network", L"NetPosePort", (float)kDef.netPosePort);
    cfg.netBridgePosePort = (int)IniFloat(ini, L"Network", L"NetBridgePosePort", (float)kDef.netBridgePosePort);
    {
        if (const std::wstring* v = doc.Get(L"Network", L"NetDirectAddr")) {
            WideCharToMultiByte(CP_UTF8, 0, v->c_str(), -1, cfg.netDirectAddr, sizeof cfg.netDirectAddr, nullptr, nullptr);
        }
        if (const std::wstring* v = doc.Get(L"Network", L"PlayerName")) {
            WideCharToMultiByte(CP_UTF8, 0, v->c_str(), -1, cfg.playerName, sizeof cfg.playerName, nullptr, nullptr);
        }
        cfg.playerNameCustom = (int)IniFloat(ini, L"Network", L"PlayerNameCustom", (float)kDef.playerNameCustom);
    }
    cfg.voiceEnabled = (int)IniFloat(ini, L"Voice", L"Enabled", (float)kDef.voiceEnabled);
    if (const std::wstring* v = doc.Get(L"Voice", L"Device")) {
        WideCharToMultiByte(CP_UTF8, 0, v->c_str(), -1, cfg.voiceDevice, sizeof cfg.voiceDevice, nullptr, nullptr);
    }
    cfg.voiceProxOpen = (int)IniFloat(ini, L"Voice", L"ProxOpen", (float)kDef.voiceProxOpen);
    cfg.voiceVolume = (int)IniFloat(ini, L"Voice", L"Volume", (float)kDef.voiceVolume);
    cfg.voiceMicGain = (int)IniFloat(ini, L"Voice", L"MicGain", (float)kDef.voiceMicGain);
    cfg.voiceVad = (int)IniFloat(ini, L"Voice", L"Vad", (float)kDef.voiceVad);
    cfg.voiceRadioFx = (int)IniFloat(ini, L"Voice", L"RadioFx", (float)kDef.voiceRadioFx);
    cfg.voiceMuted = (int)IniFloat(ini, L"Voice", L"Muted", (float)kDef.voiceMuted);
}

void ConfigWriteKey(const wchar_t* sec, const wchar_t* key, const wchar_t* val)
{
    std::lock_guard<std::mutex> reloadLk(g_cfgReloadMu);
    std::wstring ini = ModDir() + L"tfocvr.ini";
    WritePrivateProfileStringW(sec, key, val, ini.c_str());
}

void LoadConfig()
{
    std::lock_guard<std::mutex> reloadLk(g_cfgReloadMu);
    Config next;
    LoadConfigInto(next);
    g_cfg = next;
}

void ConfigReloadIfChanged()
{
    std::lock_guard<std::mutex> reloadLk(g_cfgReloadMu);
    static FILETIME last;
    static int whoVer;   // (0: no character yet - as at startup's LoadConfig)
    WIN32_FILE_ATTRIBUTE_DATA a;
    std::wstring ini = ModDir() + L"tfocvr.ini";
    if (!GetFileAttributesExW(ini.c_str(), GetFileExInfoStandard, &a)) return;
    if (!last.dwLowDateTime && !last.dwHighDateTime) last = a.ftLastWriteTime;
    char who[48];
    int ver = BodyCharacterName(who, sizeof who);
    bool whoNew = ver != whoVer;
    if (CompareFileTime(&a.ftLastWriteTime, &last) == 0 && !whoNew) return;
    last = a.ftLastWriteTime;
    whoVer = ver;
    // Startup-only values (render size) keep their original effect; everything else applies live.
    Config keep = g_cfg;
    Config next;
    LoadConfigInto(next);
    next.renderWidth = keep.renderWidth;
    next.renderHeight = keep.renderHeight;
    next.renderScale = keep.renderScale;
    next.maxRenderSize = keep.maxRenderSize;
    next.vrEnabled = keep.vrEnabled;
    next.vrMode = keep.vrMode;
    next.singleThreadRender = keep.singleThreadRender;
    next.stereoPerFrame = keep.stereoPerFrame;
    if (!next.vrEnabled) {
        next.vrControllers = 0;
        next.blockMouseKeyboard = 0;
        next.singleThreadRender = 0;
        next.stereoPerFrame = 0;
    }
    {
        wchar_t multiEnv[8] = {};
        if (GetEnvironmentVariableW(L"TFOCVR_ALLOW_MULTI", multiEnv, 8) > 0 && multiEnv[0] == L'1') {
            next.alwaysFocused = 1;
        }
    }
    g_cfg = next;
    Log("config reloaded: worldScale %.0f eyeHeight %.0f camera %d aim %d snap %d", g_cfg.worldScale,
        g_cfg.eyeHeight, g_cfg.cameraMode, g_cfg.aimMode, g_cfg.snapTurnDeg);
    if (whoNew) {
        std::wstring csec = ConfigCharacterSection();
        wchar_t own[1024] = {};
        if (!csec.empty()) GetPrivateProfileSectionW(csec.c_str(), own, 1024, ini.c_str());
        std::string list;
        for (const wchar_t* p = own; *p; p += wcslen(p) + 1) {
            if (!list.empty()) list += ", ";
            for (const wchar_t* c = p; *c; c++) list += *c < 128 ? (char)*c : '?';
        }
        Log("config: the character %s - its own values [%ls]: %s; the rest shared ([VR])", who[0] ? who : "-", csec.c_str(),
            list.empty() ? "none yet" : list.c_str());
    }
}
