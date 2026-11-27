// tfocvr.ini: written with TWFC-VR's options and values on the first start, read at startup and again when edited.
#include "common.h"
#include "default_ini.h"
#include <stdio.h>
#include <mutex>

Config g_cfg;

static float IniFloat(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, float def)
{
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
        wchar_t buf[64];
        GetPrivateProfileStringW(csec.c_str(), key, L"", buf, 64, ini.c_str());
        if (buf[0]) return (float)_wtof(buf);
    }
    return IniFloat(ini, L"VR", key, def);
}

static float CharFloatBruticus(const std::wstring& ini, const std::wstring& csec, const wchar_t* key, float brutDef, float def)
{
    if (!csec.empty()) {
        wchar_t buf[64];
        GetPrivateProfileStringW(csec.c_str(), key, L"", buf, 64, ini.c_str());
        if (buf[0]) return (float)_wtof(buf);
        if (!_wcsicmp(csec.c_str(), L"Character.Bruticus")) return brutDef;
    }
    return IniFloat(ini, L"VR", key, def);
}

void LoadConfig()
{
    std::wstring ini = ModDir() + L"tfocvr.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        FILE* f = _wfopen(ini.c_str(), L"w");
        if (f) {
            fputs(kDefaultIni, f);
            fclose(f);
        }
    }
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
    g_cfg.fpsLimit = IniFloat(ini, L"General", L"FpsLimit", g_cfg.fpsLimit);
    g_cfg.vrFpsLimit = IniFloat(ini, L"General", L"VRFpsLimit", g_cfg.vrFpsLimit);
    g_cfg.physicsVariableStep = IniFloat(ini, L"General", L"PhysicsVariableStep", g_cfg.physicsVariableStep ? 1.0f : 0.0f) != 0.0f;
    g_cfg.physicsMaxSubSteps = (int)IniFloat(ini, L"General", L"PhysicsMaxSubSteps", (float)g_cfg.physicsMaxSubSteps);
    g_cfg.shotFromHand = (int)IniFloat(ini, L"VR", L"ShotFromHand", (float)g_cfg.shotFromHand);
    g_cfg.handsStopAtWalls = (int)IniFloat(ini, L"VR", L"HandsStopAtWalls", (float)g_cfg.handsStopAtWalls);
    g_cfg.wallGunLength = IniFloat(ini, L"VR", L"WallGunLength", g_cfg.wallGunLength);
    g_cfg.wallHandLength = IniFloat(ini, L"VR", L"WallHandLength", g_cfg.wallHandLength);
    g_cfg.texturePoolMB = IniFloat(ini, L"General", L"TexturePoolMB", g_cfg.texturePoolMB);
    g_cfg.debugDumps = (int)IniFloat(ini, L"Debug", L"Dumps", 0.0f);
    g_cfg.vrEnabled = (int)IniFloat(ini, L"VR", L"Enabled", (float)g_cfg.vrEnabled);
    g_cfg.vrMode = (int)IniFloat(ini, L"VR", L"Mode", (float)g_cfg.vrMode);
    g_cfg.worldScale = CharFloatBruticus(ini, csec, L"WorldScale", 660.0f, kDef.worldScale);
    g_cfg.floorMatchScale = (int)IniFloat(ini, L"VR", L"FloorMatchScale", (float)g_cfg.floorMatchScale);
    g_cfg.playerHeight = IniFloat(ini, L"VR", L"PlayerHeight", g_cfg.playerHeight);
    g_cfg.trexFirstPerson = (int)IniFloat(ini, L"VR", L"TRexFirstPerson", (float)g_cfg.trexFirstPerson);
    g_cfg.transformMode = (int)IniFloat(ini, L"VR", L"TransformMode", (float)g_cfg.transformMode);
    if (g_cfg.transformMode < 0) g_cfg.transformMode = 0;
    if (g_cfg.transformMode > 2) g_cfg.transformMode = 2;
    g_cfg.recoilScale = IniFloat(ini, L"Input", L"RecoilScale", g_cfg.recoilScale);
    g_cfg.stickCrouch = (int)IniFloat(ini, L"Input", L"StickCrouch", (float)g_cfg.stickCrouch);
    g_cfg.physLocomotion = (int)IniFloat(ini, L"Input", L"PhysLocomotion", (float)g_cfg.physLocomotion);
    g_cfg.physClimb = (int)IniFloat(ini, L"Input", L"PhysClimb", (float)g_cfg.physClimb);
    g_cfg.bonelabSprint = (int)IniFloat(ini, L"Input", L"BonelabSprint", (float)g_cfg.bonelabSprint);
    g_cfg.physPushback = (int)IniFloat(ini, L"Input", L"PhysPushback", (float)g_cfg.physPushback);
    g_cfg.physWeight = IniFloat(ini, L"Input", L"PhysWeight", g_cfg.physWeight);
    g_cfg.fovScale = IniFloat(ini, L"VR", L"FovScale", g_cfg.fovScale);
    g_cfg.levelView = (int)IniFloat(ini, L"VR", L"LevelView", (float)g_cfg.levelView);
    g_cfg.renderWidth = (int)IniFloat(ini, L"VR", L"RenderWidth", (float)g_cfg.renderWidth);
    g_cfg.renderHeight = (int)IniFloat(ini, L"VR", L"RenderHeight", (float)g_cfg.renderHeight);
    g_cfg.renderScale = IniFloat(ini, L"VR", L"RenderScale", g_cfg.renderScale);
    g_cfg.maxRenderSize = (int)IniFloat(ini, L"VR", L"MaxRenderSize", (float)g_cfg.maxRenderSize);
    g_cfg.cameraMode = (int)IniFloat(ini, L"VR", L"CameraMode", (float)g_cfg.cameraMode);
    g_cfg.aimMode = (int)IniFloat(ini, L"VR", L"AimMode", (float)g_cfg.aimMode);
    g_cfg.vrHud = (int)IniFloat(ini, L"HUD", L"FloatingHud", (float)g_cfg.vrHud);
    g_cfg.hudDistance = IniFloat(ini, L"HUD", L"Distance", g_cfg.hudDistance);
    g_cfg.hudWidth = IniFloat(ini, L"HUD", L"Width", g_cfg.hudWidth);
    g_cfg.hudFollowSpeed = IniFloat(ini, L"HUD", L"FollowSpeed", g_cfg.hudFollowSpeed);
    g_cfg.hudMinimal = (int)IniFloat(ini, L"HUD", L"Minimal", (float)g_cfg.hudMinimal);
    g_cfg.subtitleScale = IniFloat(ini, L"HUD", L"SubtitleScale", g_cfg.subtitleScale);
    g_cfg.hudPrompts = (int)IniFloat(ini, L"HUD", L"Prompts", (float)g_cfg.hudPrompts);
    g_cfg.reticle = (int)IniFloat(ini, L"VR", L"Reticle", (float)g_cfg.reticle);
    g_cfg.reticleDistance = IniFloat(ini, L"VR", L"ReticleDistance", g_cfg.reticleDistance);
    g_cfg.syncEyeTime = (int)IniFloat(ini, L"VR", L"SyncEyeTime", (float)g_cfg.syncEyeTime);
    g_cfg.stereoPerFrame = (int)IniFloat(ini, L"VR", L"StereoPerFrame", (float)g_cfg.stereoPerFrame);
    g_cfg.rightViewState = (int)IniFloat(ini, L"VR", L"RightViewState", (float)g_cfg.rightViewState);
    g_cfg.singleThreadRender = (int)IniFloat(ini, L"VR", L"SingleThreadRender", (float)g_cfg.singleThreadRender);
    g_cfg.syncEyeTimeVehicle = (int)IniFloat(ini, L"VR", L"SyncEyeTimeVehicle", (float)g_cfg.syncEyeTimeVehicle);
    g_cfg.autoScale = 0;   // the T-pose scale is off (the user asked: it misjudged); WorldScale is set by hand
    g_cfg.userArmSpan = IniFloat(ini, L"VR", L"UserArmSpan", g_cfg.userArmSpan);
    g_cfg.userEyeHeight = IniFloat(ini, L"VR", L"UserEyeHeight", g_cfg.userEyeHeight);
    g_cfg.heldFrameTime =IniFloat(ini, L"VR", L"HeldFrameTime", (float)g_cfg.heldFrameTime);
    g_cfg.handIK = (int)IniFloat(ini, L"VR", L"HandIK", (float)g_cfg.handIK);
    g_cfg.meleeGesture = (int)IniFloat(ini, L"Input", L"MeleeGesture", (float)g_cfg.meleeGesture);
    g_cfg.meleeSpeed = IniFloat(ini, L"Input", L"MeleeSpeed", g_cfg.meleeSpeed);
    g_cfg.throwGesture = (int)IniFloat(ini, L"Input", L"ThrowGesture", (float)g_cfg.throwGesture);
    g_cfg.throwSpeed = IniFloat(ini, L"Input", L"ThrowSpeed", g_cfg.throwSpeed);
    g_cfg.throwAssist = (int)IniFloat(ini, L"Input", L"ThrowAssist", (float)g_cfg.throwAssist);
    g_cfg.grenadeGrab = (int)IniFloat(ini, L"Input", L"GrenadeGrab", (float)g_cfg.grenadeGrab);
    g_cfg.tech3DHolo = (int)IniFloat(ini, L"Input", L"Tech3DHolo", (float)g_cfg.tech3DHolo);
    g_cfg.holoWeaponSelect = (int)IniFloat(ini, L"Input", L"HoloWeaponSelect", (float)g_cfg.holoWeaponSelect);
    g_cfg.wristMenu = (int)IniFloat(ini, L"Input", L"WristMenu", (float)g_cfg.wristMenu);
    g_cfg.techArm = (int)IniFloat(ini, L"Input", L"TechArm", (float)g_cfg.techArm);
    g_cfg.techSound = (int)IniFloat(ini, L"Input", L"TechSound", (float)g_cfg.techSound);
    g_cfg.techSoundVolume = IniFloat(ini, L"Input", L"TechSoundVolume", g_cfg.techSoundVolume);
    g_cfg.zoneHaptics = (int)IniFloat(ini, L"Input", L"ZoneHaptics", (float)g_cfg.zoneHaptics);
    g_cfg.weaponHaptics = (int)IniFloat(ini, L"Input", L"WeaponHaptics", (float)g_cfg.weaponHaptics);
    g_cfg.weaponHapticsStrength = IniFloat(ini, L"Input", L"WeaponHapticsStrength", g_cfg.weaponHapticsStrength);
    g_cfg.hitHaptics = (int)IniFloat(ini, L"Input", L"HitHaptics", (float)g_cfg.hitHaptics);
    g_cfg.hitHapticsStrength = IniFloat(ini, L"Input", L"HitHapticsStrength", g_cfg.hitHapticsStrength);
    g_cfg.gameRumble = (int)IniFloat(ini, L"Input", L"GameRumble", (float)g_cfg.gameRumble);
    g_cfg.gameRumbleStrength = IniFloat(ini, L"Input", L"GameRumbleStrength", g_cfg.gameRumbleStrength);
    g_cfg.grenadeThrowScale = IniFloat(ini, L"Input", L"GrenadeThrowScale", g_cfg.grenadeThrowScale);
    g_cfg.grenadeGravity = IniFloat(ini, L"Input", L"GrenadeGravity", g_cfg.grenadeGravity);
    g_cfg.grenadeBelt = (int)IniFloat(ini, L"Input", L"GrenadeBelt", (float)g_cfg.grenadeBelt);
    g_cfg.grenadeScale = IniFloat(ini, L"Input", L"GrenadeScale", g_cfg.grenadeScale);
    g_cfg.cutscenes3D = (int)IniFloat(ini, L"VR", L"Cutscenes3D", (float)g_cfg.cutscenes3D);
    g_cfg.cutsceneExitGlide = (int)IniFloat(ini, L"VR", L"CutsceneExitGlide", (float)g_cfg.cutsceneExitGlide);
    g_cfg.immersiveHeadRot = 0; // Removed per user preference (level VR horizon always)
    g_cfg.immersiveVehicle = (int)IniFloat(ini, L"VR", L"ImmersiveVehicle", (float)g_cfg.immersiveVehicle);
    g_cfg.immersiveTiltAngle = IniFloat(ini, L"VR", L"ImmersiveTiltAngle", g_cfg.immersiveTiltAngle);
    g_cfg.motionBlur = (int)IniFloat(ini, L"VR", L"MotionBlur", (float)g_cfg.motionBlur);
    g_cfg.cutsceneFirstPerson = (int)IniFloat(ini, L"VR", L"CutsceneFirstPerson", (float)g_cfg.cutsceneFirstPerson);
    {
        // CutsceneGameCamera: package name starts (a comma list; empty = none); no line = the default (L04)
        wchar_t b[200] = {};
        GetPrivateProfileStringW(L"VR", L"CutsceneGameCamera", L"\x01", b, 200, ini.c_str());
        if (b[0] != 1) {
            int i = 0;
            for (; b[i] && i < (int)sizeof g_cfg.cutsceneGameCamera - 1; i++) g_cfg.cutsceneGameCamera[i] = b[i] < 128 ? (char)b[i] : '?';
            g_cfg.cutsceneGameCamera[i] = 0;
        }
    }
    {
        wchar_t b[256] = {};
        GetPrivateProfileStringW(L"VR", L"CutsceneForceFirstPerson", L"\x01", b, 256, ini.c_str());
        if (b[0] != 1) {
            int i = 0;
            for (; b[i] && i < (int)sizeof g_cfg.cutsceneForceFirstPerson - 1; i++) g_cfg.cutsceneForceFirstPerson[i] = b[i] < 128 ? (char)b[i] : '?';
            g_cfg.cutsceneForceFirstPerson[i] = 0;
        }
    }
    g_cfg.cutsceneTurnTime = IniFloat(ini, L"VR", L"CutsceneTurnTime", g_cfg.cutsceneTurnTime);
    g_cfg.cutsceneHideChest = (int)IniFloat(ini, L"VR", L"CutsceneHideChest", (float)g_cfg.cutsceneHideChest);
    g_cfg.cutsceneFollowBody = (int)IniFloat(ini, L"VR", L"CutsceneFollowBody", (float)g_cfg.cutsceneFollowBody);
    g_cfg.cutsceneFollowAngle = IniFloat(ini, L"VR", L"CutsceneFollowAngle", g_cfg.cutsceneFollowAngle);
    g_cfg.cutsceneEyes = (int)IniFloat(ini, L"VR", L"CutsceneEyes", (float)g_cfg.cutsceneEyes);
    g_cfg.followSpecialMoves = (int)IniFloat(ini, L"VR", L"FollowSpecialMoves", (float)g_cfg.followSpecialMoves);
    g_cfg.cutsceneLockHead = (int)IniFloat(ini, L"VR", L"CutsceneLockHead", (float)g_cfg.cutsceneLockHead);
    g_cfg.reticleSize = IniFloat(ini, L"VR", L"ReticleSize", g_cfg.reticleSize);
    g_cfg.reticleStyle = (int)IniFloat(ini, L"VR", L"ReticleStyle", (float)g_cfg.reticleStyle);
    g_cfg.scope = (int)IniFloat(ini, L"VR", L"Scope", (float)g_cfg.scope);
    g_cfg.scopeZoom = IniFloat(ini, L"VR", L"ScopeZoom", g_cfg.scopeZoom);
    g_cfg.scopeSize = IniFloat(ini, L"VR", L"ScopeSize", g_cfg.scopeSize);
    g_cfg.scopeForward = IniFloat(ini, L"VR", L"ScopeForward", g_cfg.scopeForward);
    g_cfg.scopeUp = IniFloat(ini, L"VR", L"ScopeUp", g_cfg.scopeUp);
    g_cfg.scopeHideGun = (int)IniFloat(ini, L"VR", L"ScopeHideGun", (float)g_cfg.scopeHideGun);
    g_cfg.hudMarkersInEyes = (int)IniFloat(ini, L"HUD", L"MarkersInEyes", (float)g_cfg.hudMarkersInEyes);
    g_cfg.vrPrompts = (int)IniFloat(ini, L"HUD", L"VRPrompts", (float)g_cfg.vrPrompts);
    g_cfg.meleeIndicator = (int)IniFloat(ini, L"HUD", L"MeleeIndicator", (float)g_cfg.meleeIndicator);
    {
        wchar_t b[96];
        GetPrivateProfileStringW(L"Input", L"BeltOffset", L"", b, 96, ini.c_str());
        float o[3];
        if (swscanf_s(b, L"%f,%f,%f", &o[0], &o[1], &o[2]) == 3) memcpy(g_cfg.beltOffset, o, sizeof(o));
    }
    g_cfg.designator = (int)IniFloat(ini, L"Input", L"Designator", (float)g_cfg.designator);
    {
        wchar_t b[96];
        GetPrivateProfileStringW(L"Input", L"DesignatorOffset", L"", b, 96, ini.c_str());
        float o[3];
        if (swscanf_s(b, L"%f,%f,%f", &o[0], &o[1], &o[2]) == 3) memcpy(g_cfg.designatorOffset, o, sizeof(o));
    }
    g_cfg.fingerPoses = (int)IniFloat(ini, L"VR", L"FingerPoses", (float)g_cfg.fingerPoses);
    g_cfg.fingerPalmSign = (int)IniFloat(ini, L"VR", L"FingerPalmSign", (float)g_cfg.fingerPalmSign);
    g_cfg.pull = (int)IniFloat(ini, L"Input", L"Pull", (float)g_cfg.pull);
    g_cfg.pullRange = IniFloat(ini, L"Input", L"PullRange", g_cfg.pullRange);
    g_cfg.pullConeDeg = IniFloat(ini, L"Input", L"PullCone", g_cfg.pullConeDeg);
    g_cfg.pullSpeed = IniFloat(ini, L"Input", L"PullSpeed", g_cfg.pullSpeed);
    g_cfg.pullAutoTake = (int)IniFloat(ini, L"Input", L"PullAutoTake", (float)g_cfg.pullAutoTake);
    g_cfg.pullTrace = (int)IniFloat(ini, L"Input", L"PullTrace", (float)g_cfg.pullTrace);
    g_cfg.pullMark = (int)IniFloat(ini, L"Input", L"PullMark", (float)g_cfg.pullMark);
    g_cfg.plantByHand = (int)IniFloat(ini, L"Input", L"PlantByHand", (float)g_cfg.plantByHand);
    g_cfg.plantNear = IniFloat(ini, L"Input", L"PlantNear", g_cfg.plantNear);
    g_cfg.plantSnap = IniFloat(ini, L"Input", L"PlantSnap", g_cfg.plantSnap);
    g_cfg.plantReach = IniFloat(ini, L"Input", L"PlantReach", g_cfg.plantReach);
    g_cfg.plantGameMesh = (int)IniFloat(ini, L"Input", L"PlantGameMesh", (float)g_cfg.plantGameMesh);
    g_cfg.plantBombSize = IniFloat(ini, L"Input", L"PlantBombSize", g_cfg.plantBombSize);
    {
        wchar_t b[96];
        GetPrivateProfileStringW(L"Input", L"PlantBombAt", L"", b, 96, ini.c_str());
        float o[3];
        if (swscanf_s(b, L"%f,%f,%f", &o[0], &o[1], &o[2]) == 3) memcpy(g_cfg.plantBombAt, o, sizeof(o));
    }
    g_cfg.transformGesture = (int)IniFloat(ini, L"Input", L"TransformGesture", (float)g_cfg.transformGesture);
    g_cfg.turretGrips = (int)IniFloat(ini, L"Input", L"TurretGrips", (float)g_cfg.turretGrips);
    g_cfg.leverByHand = (int)IniFloat(ini, L"Input", L"LeverByHand", (float)g_cfg.leverByHand);
    g_cfg.leverNear = IniFloat(ini, L"Input", L"LeverNear", g_cfg.leverNear);
    g_cfg.leverRadius = IniFloat(ini, L"Input", L"LeverRadius", g_cfg.leverRadius);
    g_cfg.leverGrabStart = (int)IniFloat(ini, L"Input", L"LeverGrabStart", (float)g_cfg.leverGrabStart);
    g_cfg.gripUse = (int)IniFloat(ini, L"Input", L"GripUse", (float)g_cfg.gripUse);
    g_cfg.twoHanded = (int)IniFloat(ini, L"Input", L"TwoHanded", (float)g_cfg.twoHanded);
    g_cfg.swapHands = (int)IniFloat(ini, L"Input", L"SwapHands", (float)g_cfg.swapHands);
    g_cfg.twoHandReach = IniFloat(ini, L"Input", L"TwoHandReach", g_cfg.twoHandReach);
    g_cfg.twoHandRadius = IniFloat(ini, L"Input", L"TwoHandRadius", g_cfg.twoHandRadius);
    g_cfg.gunstock = (int)IniFloat(ini, L"Input", L"Gunstock", (float)g_cfg.gunstock);
    g_cfg.weaponSmoothing = IniFloat(ini, L"Input", L"WeaponSmoothing", g_cfg.weaponSmoothing);
    g_cfg.elbowInGun[0] = IniFloat(ini, L"Input", L"ElbowInGunForward", g_cfg.elbowInGun[0]);   // (temporary)
    g_cfg.elbowInGun[1] = IniFloat(ini, L"Input", L"ElbowInGunUp", g_cfg.elbowInGun[1]);
    g_cfg.elbowInGun[2] = IniFloat(ini, L"Input", L"ElbowInGunOut", g_cfg.elbowInGun[2]);
    {   // (optional: StockShoulder, StockButt, StockSight - x,y,z metres)
        const wchar_t* keys[3] = { L"StockShoulder", L"StockButt", L"StockSight" };
        float* dst[3] = { g_cfg.stockShoulder, g_cfg.stockButt, g_cfg.stockSight };
        for (int k = 0; k < 3; k++) {
            wchar_t b[96];
            GetPrivateProfileStringW(L"Input", keys[k], L"", b, 96, ini.c_str());
            float o[3];
            if (swscanf_s(b, L"%f,%f,%f", &o[0], &o[1], &o[2]) == 3) memcpy(dst[k], o, sizeof(o));
        }
    }
    g_cfg.physicalAim = (int)IniFloat(ini, L"Input", L"PhysicalAim", (float)g_cfg.physicalAim);
    g_cfg.gripAbilities = (int)IniFloat(ini, L"Input", L"GripAbilities", (float)g_cfg.gripAbilities);
    g_cfg.wheelSize = IniFloat(ini, L"Input", L"WheelSize", g_cfg.wheelSize);
    g_cfg.leftWheel = (int)IniFloat(ini, L"Input", L"LeftWheel", (float)g_cfg.leftWheel);
    g_cfg.skipHold = IniFloat(ini, L"Input", L"SkipHold", g_cfg.skipHold);
    g_cfg.forceSkipScenes = (int)IniFloat(ini, L"Input", L"ForceSkipScenes", (float)g_cfg.forceSkipScenes);
    g_cfg.handOffset[0] = CharFloat(ini, csec, L"HandOffsetForward", 0.0f);
    g_cfg.handOffset[1] = CharFloat(ini, csec, L"HandOffsetRight", 0.0f);
    g_cfg.handOffset[2] = CharFloat(ini, csec, L"HandOffsetUp", 0.0f);
    {
        // GunGrip / Foregrip: set in the headset (hold the menu button), comma separated numbers
        wchar_t buf[200] = {};
        float v[7];
        GetPrivateProfileStringW(L"VR", L"GunGrip", L"", buf, 200, ini.c_str());
        if (swscanf_s(buf, L"%f,%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7) memcpy(g_cfg.gunGrip, v, sizeof(v));
        GetPrivateProfileStringW(L"VR", L"EmptyGripR", L"", buf, 200, ini.c_str());   // the empty right hand (setup)
        if (swscanf_s(buf, L"%f,%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7) memcpy(g_cfg.emptyGripR, v, sizeof(v));
        GetPrivateProfileStringW(L"VR", L"Foregrip", L"", buf, 200, ini.c_str());
        g_cfg.foregripSet = swscanf_s(buf, L"%f,%f,%f", &v[0], &v[1], &v[2]) == 3 &&
                            v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > 0.05f * 0.05f;   // not on the right hand itself
        if (g_cfg.foregripSet) memcpy(g_cfg.foregrip, v, 3 * sizeof(float));
    }
    g_cfg.abilityYield = IniFloat(ini, L"VR", L"AbilityAnimation", g_cfg.abilityYield);
    g_cfg.noNearFade = IniFloat(ini, L"VR", L"NoNearFade", g_cfg.noNearFade);
    g_cfg.nearClip = IniFloat(ini, L"VR", L"NearClip", g_cfg.nearClip);
    g_cfg.showBody = (int)IniFloat(ini, L"VR", L"ShowBody", (float)g_cfg.showBody);
    g_cfg.limbThickness = CharFloat(ini, csec, L"LimbThickness", kDef.limbThickness);
    g_cfg.legThickness = CharFloat(ini, csec, L"LegThickness", kDef.legThickness);
    g_cfg.armSize = CharFloat(ini, csec, L"ArmSize", kDef.armSize);
    g_cfg.armFit = (int)IniFloat(ini, L"VR", L"ArmFit", (float)g_cfg.armFit);
    // Special colossal characters (Bruticus, Grimlock) keep their own natural proportions rather than inheriting
    // standard humanoid arm/hand/weapon defaults from [VR].
    const bool colossalChar = wcsstr(csec.c_str(), L"Bruticus") != nullptr || wcsstr(csec.c_str(), L"Grimlock") != nullptr;
    g_cfg.armLength = colossalChar ? IniFloat(ini, csec.c_str(), L"ArmLength", 0.0f) : CharFloat(ini, csec, L"ArmLength", kDef.armLength);
    g_cfg.shoulderWidth = CharFloat(ini, csec, L"ShoulderWidth", kDef.shoulderWidth);
    g_cfg.shoulderDrop = CharFloat(ini, csec, L"ShoulderDrop", kDef.shoulderDrop);
    g_cfg.armWidth = colossalChar ? IniFloat(ini, csec.c_str(), L"ArmWidth", 0.90f) : CharFloat(ini, csec, L"ArmWidth", kDef.armWidth);
    g_cfg.upperArmWidth = colossalChar ? IniFloat(ini, csec.c_str(), L"UpperArmWidth", 0.90f) : CharFloat(ini, csec, L"UpperArmWidth", kDef.upperArmWidth);
    g_cfg.armJoin = (int)IniFloat(ini, L"VR", L"ArmJoin", (float)g_cfg.armJoin);
    g_cfg.handScale = colossalChar ? IniFloat(ini, csec.c_str(), L"HandScale", 0.85f) : CharFloat(ini, csec, L"HandScale", kDef.handScale);
    g_cfg.weaponScale = colossalChar ? IniFloat(ini, csec.c_str(), L"WeaponScale", 0.90f) : CharFloat(ini, csec, L"WeaponScale", kDef.weaponScale);
    g_cfg.crouchLegs = (int)IniFloat(ini, L"VR", L"CrouchLegs", (float)g_cfg.crouchLegs);
    g_cfg.legsUnderHead = (int)IniFloat(ini, L"VR", L"LegsUnderHead", (float)g_cfg.legsUnderHead);
    g_cfg.legsKeep = (int)IniFloat(ini, L"VR", L"LegsKeep", (float)g_cfg.legsKeep);
    g_cfg.legsStrideHold = IniFloat(ini, L"VR", L"LegsStrideHold", g_cfg.legsStrideHold);
    g_cfg.muzzleFlashScale = IniFloat(ini, L"VR", L"MuzzleFlashScale", g_cfg.muzzleFlashScale);
    g_cfg.damageVignette = (int)IniFloat(ini, L"VR", L"DamageVignette", (float)g_cfg.damageVignette);
    g_cfg.handCollision = (int)IniFloat(ini, L"VR", L"HandCollision", (float)g_cfg.handCollision);
    g_cfg.tightWallApproach = (int)IniFloat(ini, L"VR", L"TightWallApproach", (float)g_cfg.tightWallApproach);
    {
        // the mod's own text (VR menu, weapon wheel): en / ru, or auto = Russian for a Russian, Ukrainian or
        // Belarusian Windows, English otherwise
        wchar_t b[16] = {};
        GetPrivateProfileStringW(L"General", L"Language", L"auto", b, 16, ini.c_str());
        LANGID ui = PRIMARYLANGID(GetUserDefaultUILanguage());
        bool ru = !_wcsicmp(b, L"ru") || (_wcsicmp(b, L"en") && (ui == LANG_RUSSIAN || ui == LANG_UKRAINIAN || ui == LANG_BELARUSIAN));
        g_cfg.english = ru ? 0 : 1;
    }
    g_cfg.bodyFollowHead = (int)IniFloat(ini, L"VR", L"BodyFollowHead", (float)g_cfg.bodyFollowHead);
    g_cfg.bodyFacesHead = (int)IniFloat(ini, L"VR", L"BodyFacesHead", (float)g_cfg.bodyFacesHead);
    g_cfg.vehicleCamera = (int)IniFloat(ini, L"VR", L"VehicleCamera", (float)g_cfg.vehicleCamera);
    g_cfg.chaseDistance = CharFloat(ini, csec, L"ChaseDistance", kDef.chaseDistance);
    g_cfg.chaseHeight = CharFloat(ini, csec, L"ChaseHeight", kDef.chaseHeight);
    g_cfg.vehicleWorldScale = CharFloat(ini, csec, L"VehicleWorldScale", kDef.vehicleWorldScale);
    g_cfg.vehicleHeadLeash = CharFloat(ini, csec, L"VehicleHeadLeash", kDef.vehicleHeadLeash);
    g_cfg.vehicleSeatOnMesh = (int)IniFloat(ini, L"VR", L"VehicleSeatOnMesh", (float)g_cfg.vehicleSeatOnMesh);
    g_cfg.menuInWorld = (int)IniFloat(ini, L"VR", L"MenuInWorld", (float)g_cfg.menuInWorld);
    g_cfg.storeScreen = (int)IniFloat(ini, L"VR", L"StoreScreen", (float)g_cfg.storeScreen);
    {
        wchar_t b[96];
        GetPrivateProfileStringW(L"VR", L"StoreScreenAt", L"", b, 96, ini.c_str());
        float o[4];
        if (swscanf_s(b, L"%f,%f,%f,%f", &o[0], &o[1], &o[2], &o[3]) == 4) memcpy(g_cfg.storeScreenAt, o, sizeof(o));
    }
    g_cfg.menuRoomMode = (int)IniFloat(ini, L"VR", L"MenuRoomMode", (float)g_cfg.menuRoomMode);
    if (g_cfg.menuRoomMode < 0) g_cfg.menuRoomMode = 0;
    if (g_cfg.menuRoomMode > 1) g_cfg.menuRoomMode = 1;
    g_cfg.menuRoomTheme = (int)IniFloat(ini, L"VR", L"MenuRoomTheme", (float)g_cfg.menuRoomTheme);
    if (g_cfg.menuRoomTheme < 0) g_cfg.menuRoomTheme = 0;
    if (g_cfg.menuRoomTheme > 2) g_cfg.menuRoomTheme = 2;
    g_cfg.menuCurved = (int)IniFloat(ini, L"VR", L"MenuCurved", (float)g_cfg.menuCurved);
    g_cfg.menuScreenDist = IniFloat(ini, L"VR", L"MenuScreenDist", g_cfg.menuScreenDist);
    g_cfg.menuScreenWidth = IniFloat(ini, L"VR", L"MenuScreenWidth", g_cfg.menuScreenWidth);
    g_cfg.menuCurveDeg = IniFloat(ini, L"VR", L"MenuCurveDeg", g_cfg.menuCurveDeg);
    g_cfg.pauseScreenDist = IniFloat(ini, L"VR", L"PauseScreenDist", g_cfg.pauseScreenDist);
    g_cfg.pauseScreenWidth = IniFloat(ini, L"VR", L"PauseScreenWidth", g_cfg.pauseScreenWidth);
    g_cfg.pauseCurveDeg = IniFloat(ini, L"VR", L"PauseCurveDeg", g_cfg.pauseCurveDeg);
    g_cfg.vehicleRoofClamp = (int)IniFloat(ini, L"VR", L"VehicleRoofClamp", (float)g_cfg.vehicleRoofClamp);
    g_cfg.chaseCollide = (int)IniFloat(ini, L"VR", L"ChaseCollide", (float)g_cfg.chaseCollide);
    g_cfg.chaseAutoFirstPerson = (int)IniFloat(ini, L"VR", L"ChaseAutoFirstPerson", (float)g_cfg.chaseAutoFirstPerson);
    g_cfg.vehicleHeadAim = (int)IniFloat(ini, L"VR", L"VehicleHeadAim", (float)g_cfg.vehicleHeadAim);
    g_cfg.boostSteerLead = IniFloat(ini, L"VR", L"BoostSteerLead", g_cfg.boostSteerLead);
    g_cfg.vehicleEyeHeight = CharFloat(ini, csec, L"VehicleEyeHeight", kDef.vehicleEyeHeight);
    g_cfg.vehicleEyeForward = CharFloat(ini, csec, L"VehicleEyeForward", kDef.vehicleEyeForward);
    g_cfg.moveByHead = (int)IniFloat(ini, L"Input", L"MoveByHead", (float)g_cfg.moveByHead);
    g_cfg.dashAlongHead = (int)IniFloat(ini, L"Input", L"DashAlongHead", (float)g_cfg.dashAlongHead);
    g_cfg.eyeHeight = CharFloatBruticus(ini, csec, L"FirstPersonEyeHeight", 520.0f, kDef.eyeHeight);
    g_cfg.eyeForward = CharFloatBruticus(ini, csec, L"FirstPersonEyeForward", 85.0f, kDef.eyeForward);
    g_cfg.turretEyeUp = CharFloat(ini, csec, L"TurretEyeUp", kDef.turretEyeUp);
    g_cfg.keepStickPitch = (int)IniFloat(ini, L"VR", L"KeepStickPitch", (float)g_cfg.keepStickPitch);
    g_cfg.snapTurnDeg = (int)IniFloat(ini, L"Input", L"SnapTurnDegrees", (float)g_cfg.snapTurnDeg);
    g_cfg.smoothTurnDegPerSec = IniFloat(ini, L"Input", L"SmoothTurnSpeed", g_cfg.smoothTurnDegPerSec);
    g_cfg.ownTurning = (int)IniFloat(ini, L"Input", L"VRTurning", (float)g_cfg.ownTurning);
    g_cfg.screenDistance = IniFloat(ini, L"VR", L"ScreenDistance", g_cfg.screenDistance);
    g_cfg.screenWidth = IniFloat(ini, L"VR", L"ScreenWidth", g_cfg.screenWidth);
    g_cfg.screenHeight = IniFloat(ini, L"VR", L"ScreenHeight", 0.0f);
    g_cfg.vrControllers = (int)IniFloat(ini, L"Input", L"VRControllers", (float)g_cfg.vrControllers);
    g_cfg.stickDeadzone = IniFloat(ini, L"Input", L"StickDeadzone", g_cfg.stickDeadzone);
    g_cfg.alwaysFocused = (int)IniFloat(ini, L"Input", L"AlwaysFocused", (float)g_cfg.alwaysFocused);
    g_cfg.blockMouseKeyboard = (int)IniFloat(ini, L"Input", L"BlockMouseKeyboard", (float)g_cfg.blockMouseKeyboard);
    g_cfg.buttonHints = (int)IniFloat(ini, L"HUD", L"ButtonHints", (float)g_cfg.buttonHints);
    g_cfg.debugAutomation = (int)IniFloat(ini, L"Debug", L"Automation", 0.0f);
    g_cfg.logFps = (int)IniFloat(ini, L"Debug", L"LogFps", 0.0f);
    g_cfg.probeCamera = (int)IniFloat(ini, L"Debug", L"ProbeCamera", 0.0f);
    g_cfg.fakeHmd = (int)IniFloat(ini, L"Debug", L"FakeHmd", 0.0f);
    g_cfg.netUseTcpDriver = (int)IniFloat(ini, L"Network", L"NetUseTcpDriver", (float)g_cfg.netUseTcpDriver);
    g_cfg.netSteamAppId = (int)IniFloat(ini, L"Network", L"NetSteamAppId", (float)g_cfg.netSteamAppId);
    g_cfg.netGamePort = (int)IniFloat(ini, L"Network", L"NetGamePort", (float)g_cfg.netGamePort);
    g_cfg.netTunnelPort = (int)IniFloat(ini, L"Network", L"NetTunnelPort", (float)g_cfg.netTunnelPort);
    g_cfg.netControlPort = (int)IniFloat(ini, L"Network", L"NetControlPort", (float)g_cfg.netControlPort);
    g_cfg.netQueryPort = (int)IniFloat(ini, L"Network", L"NetQueryPort", (float)g_cfg.netQueryPort);
    g_cfg.netPosePort = (int)IniFloat(ini, L"Network", L"NetPosePort", (float)g_cfg.netPosePort);
    g_cfg.netBridgePosePort = (int)IniFloat(ini, L"Network", L"NetBridgePosePort", (float)g_cfg.netBridgePosePort);
    {
        wchar_t waddr[96] = {};
        GetPrivateProfileStringW(L"Network", L"NetDirectAddr", L"", waddr, 96, ini.c_str());
        if (waddr[0]) WideCharToMultiByte(CP_UTF8, 0, waddr, -1, g_cfg.netDirectAddr, sizeof g_cfg.netDirectAddr, nullptr, nullptr);
    }
}

void ConfigReloadIfChanged()
{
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
    LoadConfig();
    g_cfg.renderWidth = keep.renderWidth;
    g_cfg.renderHeight = keep.renderHeight;
    g_cfg.renderScale = keep.renderScale;
    g_cfg.maxRenderSize = keep.maxRenderSize;
    g_cfg.vrEnabled = keep.vrEnabled;
    g_cfg.vrMode = keep.vrMode;
    g_cfg.singleThreadRender = keep.singleThreadRender;
    g_cfg.stereoPerFrame = keep.stereoPerFrame;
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
