// Shared declarations of the Fall of Cybertron VR mod (xinput1_3.dll proxy).
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <vector>
#include <xinput.h>
#include <stdint.h>
#include <string>

// config.cpp: tfocvr.ini (the same options as TWFC-VR's twfcvr.ini)
struct Config {
    float fpsLimit = 0.0f;          // 0 = leave game default
    bool physicsVariableStep = true;
    int physicsMaxSubSteps = 0;      // the physics' substeps a frame at most (0 = the game's 5: a longer frame is cut)
    int shotFromHand = 1;
    int handsStopAtWalls = 1;            // hands and the gun stop at walls (camera.cpp WallStop)
    float wallGunLength = 45.0f;         // cm from the gun hand's grip to the barrel's end, for the walls
    float wallHandLength = 12.0f;        // cm from a free hand's grip to the fingertips                // the player's hitscan shots start at the gun hand (camera.cpp)   // the PhysX scene steps every frame (WorldInfo.PhysicsSceneTiming)
    float vrFpsLimit = 0.0f;        // cap while the headset session runs (the headset paces the game)
    float texturePoolMB = 0.0f;     // texture streaming budget written into the engine (game: 250 at most); 0 = leave it
    int   debugDumps = 0;           // write the name / object tables (tfocvr_names.txt, tfocvr_objects.txt) at start and after 60 s
    int   vrEnabled = 1;
    int   vrMode = 1;               // 0 = theater (virtual screen) always, 1 = stereo 3D in gameplay
    float worldScale = 200.0f;       // Unreal units per real metre for head movement
    float fovScale = 1.0f;          // >1 renders a wider frustum than the headset needs
    int   levelView = 1;            // the game draws the eyes without the head's roll (names and markers stay level)
    int   renderWidth = 1800;       // game resolution override for VR (0 = game setting)
    int   renderHeight = 1800;
    float renderScale = 1.0f;       // >0: the render size follows the headset's recommended one, times this (startup)
    int   maxRenderSize = 2560;     // ... and is at most this (0 = no limit)
    int   aimMode = 1;              // 0 = aim where you look, 1 = aim with the right controller
    int   vrHud = 1;                // game HUD on a floating panel instead of painted into the eyes
    float hudDistance = 1.6f;       // metres
    float hudWidth = 1.5f;          // metres
    float hudFollowSpeed = 3.0f;    // how fast the panel catches up with the gaze (1/s)
    int   hudMinimal = 1;           // HUD panel shows only health, abilities, weapon, ammo and grenades
    float subtitleScale = 2.0f;     // subtitles (the engine's canvas text) on the panel: x their size, about the bottom centre
    int   hudPrompts = 1;           // ... and the button hints ("Hold X for ...") below the centre
    int   reticle = 1;              // VR crosshair along the controller ray
    float reticleDistance = 8.0f;   // metres
    float reticleSize = 0.2963f;       // the ring's size (x the default, ~3 degrees; the game's crosshair: x its own size)
    int   reticleStyle = 1;         // 1 = the game's own crosshair on the VR reticle, 0 = a plain ring
    int   scope = 0;                // the sniper's LT: 0 the game's scope picture on the reticle layer (the user's choice, 2026-11-17), 1 a magnifying lens on the gun
    float scopeZoom = 4.0f;         // the lens' magnification until the game's own zoom has been seen
    float scopeSize = 0.07f;        // the lens' diameter (m)
    float scopeForward = 0.10f;     // its place: metres ahead of the gun's aim point ([Weapon.<class>] Scope: its own)
    float scopeUp = 0.05f;          //   and above the barrel
    int   scopeHideGun = 1;         // the gun's model shrunk away while the lens shows (it covers the aim in the eye image)
    float beltOffset[3] = { -0.1463f, -0.5878f, 0.0817f };   // grenade pouch from the eyes: right, up, forward (m)
    int   designator = 1;          // the artillery ability (Metroplex) by hand: a designator on the left hip (VR_DESIGN stage 2)
    float designatorOffset[3] = { -0.08f, -0.02f, -0.16f };   // ... its place from the left pocket: right, up, forward (m)
    int   rightViewState = 1;      // stereo per frame: the right eye keeps its own scene view state (motion blur, occlusion)
    int   stereoPerFrame = 1;      // stereo: each game frame is drawn twice, once per eye (0 = one eye per frame, alternating)
    int   syncEyeTime = 1;          // alternating stereo: the right-eye frame shows the same moment as the left
    int   syncEyeTimeVehicle = 1;   // ... also in vehicle form
    double heldFrameTime = 0.001;   // the game time a held (right-eye) frame still advances, seconds
    int   autoScale = 0;            // WorldScale from the robot's arm span and the player's (T-pose in the setup)
    float userArmSpan = 1.4917f;      // the player's arm span, wrist to wrist (metres; 0 = not calibrated)
    float emptyGripR[7] = { 0, 0, 0, 1, 0, 0, 0 };   // the empty right hand on the controller (setup; qx qy qz qw tx ty tz)
    float userEyeHeight = 1.2425f;    // the player's eye height standing (metres; T-pose; 0 = not calibrated)
    int   singleThreadRender = 1; // the engine renders on the game thread: each image is matched to its eye exactly
    int   handIK = 1;               // first person: the robot's arms and weapon follow the controllers
    int   meleeGesture = 1;         // a fast swing of a hand is a melee attack
    float meleeSpeed = 3.0f;        // hand speed (m/s) that counts as a swing
    int   throwGesture = 1;         // a throw with the free left hand throws a grenade
    float throwSpeed = 2.5f;        // hand speed (m/s) that counts as a throw
    int   plantByHand = 1;         // grip near the placement ghost to equip a charge and move it into place
    float plantNear = 5.0f;        // metres: the ghost comes out within this of its spot
    int   transformGesture = 1;    // both grips squeezed together at the chest and the hands spread apart = transform (the left stick click too)
    int   turretGrips = 1;         // a mounted turret: two handles taken with the grips turn it, both let go = get off
    int   leverByHand = 1;         // the game's levers pulled back by the hand (not the stick)
    float leverNear = 3.5f;        // metres: a lever this near, the gun away = the lever is held
    float leverRadius = 0.35f;     // metres: a lever taken - the hand tilts it about a point this far under the hand
    int   leverGrabStart = 1;      // a lever is taken by a squeeze at its crossbar (or reached out to it), not the use button
    float plantSnap = 0.5f;        // metres from the ghost to commit placement
    float plantBombAt[3] = { -0.20f, -0.36f, 0.42f };   // the det-pack floating by the player: right, up, forward from the eyes (m)
    float plantReach = 0.22f;      // metres: a grip this near the floating det-pack takes it
    int   plantGameMesh = 1;       // the det-pack drawn with the game's own mesh (0: the mod's flat picture)
    float plantBombSize = 0.32f;   // metres across: the game's det-pack by the player (never bigger than its own; its own at the ghost)
    int   gripUse = 1;              // a free hand's grip away from the body = the game's use button (X)
    int   zoneHaptics = 1;         // a light buzz when the free hand comes to an equipment zone (chest / belt, head)
    int   grenadeGrab = 1;         // grenades taken from the body with the left hand, armed, thrown (replaces the gesture)
    int   techArm = 1;             // the T.E.C.H. item in the hand is armed / disarmed by the left trigger, thrown armed = used
    int   techSound = 1;           // the mod's own sounds for the T.E.C.H. items (reveal, take, arm, disarm, throw, gone)
    float techSoundVolume = 0.5f;  // their volume (0..1)
    float grenadeThrowScale = 3.0f; // thrown grenade speed = hand speed x this
    float grenadeGravity = 1.0f;    // a thrown grenade falls (x 9.8 m/s²; the game's own fly almost straight)
    int   hudMarkersInEyes = 1;     // the HUD's markers (waypoints, names, lock-on marks) drawn into the eyes
    int   cutsceneHideChest = 1;    // first-person scenes: the chest and shoulder pads under the eyes are hidden
    int   cutsceneFollowBody = 1;   // first-person scenes: a turn inside the animation (the face, else the pelvis) turns the view
    float cutsceneFollowAngle = 35.0f;   // ... once the face looks this far (degrees) from where the view was turned last
    int   cutsceneEyes = 1;         // first-person scenes: 1 = the robot's own eyes (its eyelids), 0 = the head bone + the play offset
    int   followSpecialMoves = 1; // a kill in the game's cinematic mode (the pawn still the view target): the eyes follow the animated head
    int   cutsceneLockHead = 1;     // first-person scenes: walking round the room does not move the eyes out of the head
    float cutsceneTurnTime = 0.5f;  // ... the view turns to the scene's direction over this long (seconds; 0 = at once)
    int   cutsceneFirstPerson = 1;  // scripted views with the player's robot near: from its head
    char  cutsceneGameCamera[200] = "L04";   // ... but not where the level's or the scene's package starts so (a comma list)
    int   cutscenes3D = 1;          // 1 = in-engine cutscenes in 3D around you (0 = on the virtual screen)
    int   grenadeBelt = 1;          // a grenade is seen on the belt (where they are taken from) while there are any
    float grenadeScale = 0.5f;      // size of the grenade on the belt and in the hand (1 = the game's thrown one)
    int   fingerPoses = 1;          // robot fingers follow yours on the controller (trigger, grip, thumb on the buttons)
    int   fingerPalmSign = 1;       // -1 = fingers bend the other way (if a robot's hand bends them backwards)
    int   pull = 1;                 // point the free left hand at a pickup and jerk it back: it flies to you
    float pullRange = 12.0f;        // metres
    float pullConeDeg = 15.0f;      // degrees around the free hand's ray
    float pullSpeed = 0.0f;         // m/s of a jerk back that also pulls (0 = off: point and squeeze the grip)
    int   pullAutoTake = 1;         // a pulled weapon is taken (the interact button held for it) when it arrives
    int   pullTrace = 1;            // only pickups in sight (not through walls)
    int   pullMark = 1;             // a ring around the pickup a squeeze of the grip would pull
    int   twoHanded = 1;            // left grip near the weapon's front = hold it with both hands
    int   swapHands = 1;            // the gun in the left hand (the game's ChangeHandedness): the controllers swap roles -
                                    // the gun hand's trigger fires and aims, the other hand's trigger is the fine aim
    float twoHandReach = 0.25f;     // metres in front of the right controller where the left hand grabs
    float twoHandRadius = 0.15f;    // how close the left hand must be to that point
    int   gunstock = 2;             // held two-handed, a virtual stock: 0 none, 1 at the shoulder, 2 about the front hand
    float weaponSmoothing = 3.0f;   // the gun's turn filtered: 0 off .. 10 most (fast flicks less)
    float elbowInGun[3] = { 0.90f };       // TEMPORARY (calibration): where the gun arm's elbow goes into the gun, moved
                                    // forward, up, out along the gun - in drawn forearm lengths
    float stockShoulder[3] = { 0.145f, -0.21f, 0.04f };   // the gun hand's shoulder from the eyes: aside, up, back (m)
    float stockButt[3] = { 0.0f, 0.02f, 0.24f };          // the virtual butt from the gun hand's grip (m, aim axes)
    float stockSight[3] = { 0.0f, 0.075f, -0.08f };       // the sights from the grip (m, aim axes: x right, y up, -z forward)
    int   physicalAim = 0;          // weapon held two-handed and raised to the eyes = aiming (the game's FineAim)
    int   gripAbilities = 0;        // 1 = old layout: grips are the ability buttons (LB/RB), Y = next weapon
    float wheelSize = 0.30f;        // weapon wheel diameter (metres)
    float skipHold = 0.5f;          // a face button held this long skips a movie / a scene (seconds; 0 = a press)
    int   forceSkipScenes = 1;      // the scene skip jumps the playing scenes to their end (0: the game's own skip)
    int   leftWheel = 1;            // Y held opens the weapon wheel on the left hand (a Y tap = the game's B)
    float handOffset[3] = { 0, 0, 0 };   // robot hands moved by this (cm, body frame: forward, right, up)
    float gunGrip[7] = { 0, 0, 0, 1, 0, 0, 0 };   // the gun in the right hand: turn (quaternion) and shift (m), aim axes
    float foregrip[3] = { 0, 0, 0 };     // two-handed: the left hand's place, relative to the right grip (m, aim axes)
    int   foregripSet = 0;               // 0 = taken from the gun's model
    float abilityYield = 0.0f;     // seconds the arms play the animation after an ability button (0 = never)
    float noNearFade = 600.0f;      // first person: robots closer than this (Unreal units) are not faded out (0 = game fades)
    float nearClip = 30.0f;         // near clipping plane (Unreal units; game uses 100 = 0.5 m at VR scale)
    int   showBody = 1;             // first person: 0 = arms only, 1 = arms + legs (torso hidden), 2 = whole body
    float limbThickness = 0.65f;     // first person: upper arms drawn thinner (1 = original), on top of armSize
    int   armJoin = 2;               // thinner arms: 2 = full length, each piece drawn in towards the arm's line; 1 = the arm
                                     // shorter as a whole, joined at elbow and wrist (it comes off at the shoulder)
    int   armFit = 1;                // first person: the arms fitted to the player's (shoulders where the player's are, from the
                                     // headset; the arm as long as the player's, its thickness in proportion); 0 = the robot's own
    float armLength = 0.0f;          // armFit: shoulder to the controller's grip (metres; 0 = from UserArmSpan)
    float shoulderWidth = 0.36f;     // armFit: between the two shoulder joints (metres)
    float shoulderDrop = 0.21f;      // armFit: the shoulders below the eyes, looking straight ahead (metres)
    float armWidth = 0.75f;          // armFit: thickness of the fitted arm (1 = the robot's arm in proportion to its new length)
    float upperArmWidth = 0.8f;      // armFit: the upper arm thinner still (1 = as the forearm), on top of armWidth
    float armSize = 0.65f;           // first person: thickness of the whole arms - forearms, armour, arm shell (1 = original)
    float legThickness = 0.65f;     // first person: legs drawn thinner (1 = original)
    float handScale = 0.65f;         // first person: size of the robot's hands
    float weaponScale = 0.65f;       // first person: size of the held weapon
    int   crouchLegs = 1;            // first person: crouching for real lowers the body and bends its legs
    int   legsUnderHead = 1;         // first person: walking keeps the pelvis where it stands under the eyes (no lean ahead)
    float legsStrideHold = 0.65f;    // LegsUnderHead holds the stride's centre: 0 the pelvis, 1 the feet (their mix)
    int   legsKeep = 1;              // first person, standing: the legs not turned by the game's turn in place (the aim's turns)
    float muzzleFlashScale = 0.35f; // first person: size of the weapon's muzzle flash effects
    int   english = 1;              // the mod's own text: 1 English, 0 Russian ([General] Language=auto|en|ru)
    int   bodyFollowHead = 1;       // first person: the body stays under the head when you walk around the room
    int   bodyFacesHead = 1;        // first person: the body faces where the head looks (steps round past 50 deg), not the gun's aim
    int   moveByHead = 1;           // left stick moves where the head looks (0 = where the right controller aims)
    int   dashAlongHead = 1;        // the dash (right stick click) goes where the head looks, not the controller
    int   vehicleCamera = 1;        // vehicle form: 0 = driver's seat, 1 = chase camera behind and above
    float chaseDistance = 651.1461f;   // chase camera: distance behind (Unreal units)
    float chaseHeight = 358.5327f;     // chase camera: height above the vehicle origin
    float vehicleWorldScale = 140.0f; // vehicle form: Unreal units per metre (0 = WorldScale); smaller = the drive feels faster
    float vehicleHeadLeash = 0.15f; // vehicle form: the head may lean this far (m) from the seat; walking in the room drags the seat along
    int vehicleSeatOnMesh = 1;      // vehicle form: the seat rides on the vehicle's body (its tilt): 0 off, 1 flying forms, 2 all
    int menuInWorld = 1;            // a menu pausing the game (the store, the pause menu): the frozen world in stereo, the menu on the panel
    int storeScreen = 1;            // ... and the store's menu on the Teletraan's console (StoreScreenAt), not before the eyes
    float storeScreenAt[4] = { 30.0f, 0.0f, -25.0f, 1.4f };   // its place: UU before the console's surface, UU right, UU up from the eyes; its width (m)
    float vehicleViewFollow = 0.3f; // vehicle form: the view eases to the vehicle's heading, s (0 = no follow)
    float vehicleViewReturn = 2.5f; // ... and the right stick's look aside eases back to it this many s after the stick
    int   vehicleRoofClamp = 1;     // the vehicle's eyes / chase pivot come down under a low roof (narrow tunnels)
    int   chaseCollide = 1;         // the chase camera stops at walls and ceilings (pulled in towards the vehicle)
    int   chaseAutoFirstPerson = 1; // ... and goes to the driver's seat while it is pulled in under 40% of its distance
    int   vehicleHeadAim = 0;       // (no longer used: in vehicle form the head steers, the right controller shoots)
    float boostSteerLead = 0.25f;   // vehicle boost: seconds of the vehicle's own turn counted ahead when it steers to the arrow
    float vehicleEyeHeight = 154.6557f;  // vehicle form: eye height above the pawn origin
    float vehicleEyeForward = 20.9122f; // vehicle form: eye offset forward (negative = behind)
    int   cameraMode = 1;       // 0 = third person (game camera), 1 = first person (at the pawn's eyes)
    float eyeHeight = 190.0f;     // first person: eye height above the pawn origin (Unreal units)
    float eyeForward = 30.0f;       // first person: eye offset forward of the pawn origin
    float turretEyeUp = 0.35f;      // on a mounted turret: eyes (and body) raised by this much (metres, real) to see over it
    int   keepStickPitch = 0;       // 1 = keep the game camera pitch under the head pitch
    int   snapTurnDeg = 0;              // >0 = snap turn by this many degrees, 0 = smooth turn
    float smoothTurnDegPerSec = 225.0f;
    int   ownTurning = 1;               // main mode: the mod turns the body (game turning/aim assist cannot move the view)
    unsigned menuCameraVTable = 0x1293D590;   // view target class of the main menu backdrop
    float screenDistance = 3.0f;    // metres
    float screenWidth = 4.0f;       // metres
    float screenHeight = 1.6f;      // metres above floor/eye origin offset
    int   vrControllers = 1;        // feed VR controllers into XInput
    float stickDeadzone = 0.15f;
    int   alwaysFocused = 1;        // game keeps input/rendering when its window is not in front
    int   blockMouseKeyboard = 1;   // headset on: the game gets no mouse/keyboard
    int   buttonHints = 1;          // UI hints show pad glyphs (camera.cpp ReadBoolHook)
    int   debugAutomation = 0;      // twfcvr_cmd.txt drives a virtual pad
    int   logFps = 0;
    int   probeCamera = 0;
    int   fakeHmd = 0;              // synthetic head pose for testing without a headset
    int   logCameraSeq = 0;         // debug: mark N camera updates in the log
};
extern Config g_cfg;
void LoadConfig();
void ConfigReloadIfChanged();   // the ini edited while the game runs (or the character changed): applied live
bool ConfigCharacterKey(const wchar_t* key);   // a [VR] calibration kept per character ([Character.<name>] first)
std::wstring ConfigCharacterSection();          // L"Character.<name>" the values in use came from ("": no character yet)
int  BodyCharacterName(char* out, int n);       // body.cpp: the player's character ("Vortex"; "" not known yet), a version that changes with it

void Log(const char* fmt, ...);
std::wstring ModDir();            // folder of this DLL (BinariesVR\), with a trailing backslash

// engine.cpp: finds the engine's global tables (the exe is ASLR-relocated, so nothing is at a fixed address)
void EngineScanStart();
uint32_t ObjCount();
uintptr_t ObjAt(uint32_t index);
uintptr_t ObjClass(uintptr_t obj);
uintptr_t ObjOuter(uintptr_t obj);
uintptr_t ObjArchetype(uintptr_t obj);
uint32_t ObjRun(uint32_t first, uint32_t count, uintptr_t* objs, uint16_t* classIds);   // a run of GObjects + class ids
uintptr_t ClassById(uint16_t id);
bool ObjName(uintptr_t obj, char* out, int n);
bool ObjPath(uintptr_t obj, char* out, int n);          // "Package.Outer.Name"
uintptr_t FindObject(const char* pathOrName, uintptr_t cls = 0);
bool IsA(uintptr_t obj, uintptr_t cls);
int PropOffset(const char* path, uint32_t* boolMask = nullptr);   // "Engine.Camera.PCOwner" -> byte offset, -1 if absent
uint32_t ReadU32(uintptr_t addr, bool* ok = nullptr);             // safe read (false / 0 for a bad pointer)
bool FNameStr(uint32_t fname, char* out, int n);                   // an FName value (index << 14 | number) as text

#pragma pack(push, 4)
struct TPOV {
    float x, y, z;              // Location (Unreal units, +X forward, +Y right, +Z up)
    int pitch, yaw, roll;       // Rotation (65536 = 360 degrees)
    float fov;                  // horizontal FOV in degrees
};
#pragma pack(pop)

// vr.cpp: OpenXR output from a hook on the D3D11 Present that dgVoodoo calls: theater screen, or stereo
void VRStart();
struct VRHandPose {
    bool valid;
    float px, py, pz;            // LOCAL space (OpenXR, metres)
    float qx, qy, qz, qw;
};
struct VREyeView {
    int eye;                     // 0 = left, 1 = right
    float px, py, pz;            // eye position in LOCAL space (OpenXR, metres)
    float qx, qy, qz, qw;        // eye orientation (OpenXR)
    float renderFovDeg;          // horizontal FOV the game must render with
    float headX, headY, headZ;   // midpoint at the same predicted display time
    VRHandPose aim[2], grip[2];  // the controllers at the same time (0 = left, 1 = right)
    VRHandPose shot;             // the gun hand's shot ray: aim[1] turned by the gun's AimTurn (aim[1] without one)
};
bool VRBeginGameFrame(VREyeView& out);   // game thread: locates the eye this game frame is drawn for (alternating)
bool VRBeginStereoPair(VREyeView& left, VREyeView& right);   // game thread: both eyes, the frame is drawn twice
void VRSetDrawEye(int eye);              // the viewport drawing under way is for this eye (-1: not a stereo pair)
bool VRGetPad(XINPUT_GAMEPAD& out);      // the VR controllers as an Xbox pad; false while their input is not running
void VRSetRumble(float left, float right);   // the game's pad rumble (0..1) -> controller haptics
int VRDrawEye();                         // the eye of the stereo pair drawing under way (-1: none)

// hud.cpp: the game's Scaleform movies drawn into a layer of their own (the floating HUD panel) in stereo gameplay
struct ID3D11Device;
struct ID3D11ShaderResourceView;
void HudInstall(ID3D11Device* dev);
ID3D11ShaderResourceView* HudEndFrame(UINT bbW, UINT bbH);   // at each present: the frame's HUD layer (or null)
ID3D11ShaderResourceView* HudSubtitleLayer();  // ... and its subtitles' layer, or null
ID3D11ShaderResourceView* HudReticleLayer();   // ... and its reticle layer (the game's crosshair), or null
enum { kHudEyes, kHudPanel, kHudReticle };
bool HudSplitActive();                     // the HUD's drawing goes to our layers just now (game thread)
void HudSetLayer(int layer);               // where the HUD's coming draws go
void D3D9Flush();                        // d3d9modes.cpp: the D3D9 draws issued so far reach D3D11 now
struct IDirect3DDevice9;
IDirect3DDevice9* D3D9Device();            // d3d9modes.cpp: the game's D3D9 device (dgVoodoo's)
bool GameTexturePixels(uintptr_t texture2D, std::vector<uint32_t>& rgba, int& w, int& h);   // game thread: straight RGBA

// camera.cpp: the head pose applied to the game's final view
void CameraStart();
long CameraUpdates();
bool CameraInGameplay();                 // a level's camera was updated just now (not the menus' theater screen)
float CameraDrawRollDegrees();            // roll of the eye currently being drawn
bool UIMenuCapturesInput();
std::vector<uintptr_t> UIMoviePlayers();   // ui.cpp: the live GFxMoviePlayer objects
void GfxQueue(const char* line);           // gfx.cpp: a gfx debug command, run on the game thread
void GfxTick();
void GfxInstall();                         // gfx.cpp: the HUD movie drawn in layers (markers, panel, crosshair)              // ui.cpp: a Scaleform menu over gameplay takes the pad (the store...)
void UIScanStep();                       // ui.cpp: game thread, each camera update
void CameraSetTurnInput(float x);        // the right stick's x (-1..1): turns the VR body in first person
bool CameraOwnsTurning();                // first person: the game must not turn with the right stick
float CameraMoveYawDelta();              // radians to turn the left stick by (MoveByHead=0: walk where the controller aims)
void CameraDebugPairSame(int on);        // debug: both drawings of a stereo pair get the left eye's view
void CameraSetEyes(float up, float forward);   // debug: first-person eye base above / ahead of the pawn
uintptr_t CameraFirstPersonPawn();       // the pawn first person is drawn for (0: none just now)
bool CameraHandPose(int hand, float rel[3], float axes[3][3]);   // grip: world offset from the pawn, axes[0..2] = fwd/right/up
void CameraDumpBindings(bool all = false);               // debug "binds": the active gamepad bindings to the log
void VRFingerCurls(int hand, float out[4]); // index, middle, ring, thumb bend (0..1) from the controller
uintptr_t CameraPlayerController();      // the player's controller the aim was last set for (0: none yet)
uintptr_t CameraPlayerPawn();            // the player's pawn while the game camera runs (any view)
bool BodyHeadWorld(float out[3]);       // body.cpp: the robot's head bone in the world (fresh: true)
void BodyWantPuppet();                   // body.cpp: a cinematic plays far from the pawn - track the player's puppet
bool BodyPuppetHead(const float at[3], float maxDist, float head[3], float* meshYaw, float eye[3] = nullptr,
                    float face[3] = nullptr);   // its head (nearest to `at`); its eyes and face (0 0 0: unknown)
bool BodyHeadFace(float eye[3], float face[3]);   // the robot's eyes (its eyelids' middle), its face's forward (flat, unit; fresh: true)
bool BodyRobotMeshYaw(float* yaw);       // the pawn's robot mesh yaw (Unreal units, fresh: true)
float CameraVehicleSteer();              // vehicle form: right stick x (-1..1) that turns it towards the aim
float CameraWorldScale();                // Unreal units per metre now (vehicle form: VehicleWorldScale)
bool CameraHeadPose(float rel[3], float axes[3][3]);   // first person: the middle of the eyes, world offset from the pawn, axes fwd/right/up
bool CameraEyeForward(float* yawUU, float* fwd);   // first person: the eyes' forward offset from the pawn and its yaw
bool CameraHeadYaw(float* uu);            // first person: the head's world yaw (Unreal rotator units) this frame
float CameraHeadDrop();                  // first person: how far (Unreal units) the head is below its start height
bool CameraAimRotation(int& pitch, int& yaw);   // the controller aim (first person)
bool CameraReticlePoint(float local[3]);          // vehicle / turret: where the shots go, headset LOCAL space (m)
float CameraAimHitMeters();                     // how far the controller's ray hits something (metres; 0 = unknown)
bool CameraGameZoom(float& magnification);                // the game zooms (the sniper's LT): how much (its FOVs' tangent ratio)

// body.cpp
void BodyInstallHooks();                 // after MH_Initialize, once the engine scan is done
void BodyStart();                        // keeps the own body solid in first person
void BodyDebugSkel();
void BodyDebugGunSkel(uintptr_t weapon);
void BodyDebugComposeLog();
void BodyDebugParts();                   // debug "armparts": the robot's body parts
void BodyDebugRefs(uintptr_t obj, int bytes, int depth);   // obj 0: the first-person pawn
void BodyDebugRefTable(int index, int count);
void BodyDebugBones(uintptr_t skelMesh, int off, int stride);
void BodyDebugHide(int lo, int hi);
void BodyDebugHideScale(float s);
void BodyDebugShowBody(int v);

// registry.cpp: the game reads Fullscreen:0 (windowed); its writes of ScreenResolution are dropped
void RegistryInstallHooks();
void D3D9ModesInstall();                 // d3d9modes.cpp: the square VR render size is in the adapter's mode list
void VRRenderSizeStart();                // vr.cpp: render size from the last headset (tfocvr_headset.txt), DllMain
void SingleThreadPatch();               // main.cpp: from Direct3DCreate9
bool GameSingleThreadRender();           // main.cpp: the engine renders on the game thread (no render thread)
void LogDeepStack(const char* tag, const void* sp);   // camera.cpp: the exe return addresses on a stack

// debug.cpp: tfocvr_cmd.txt script commands (virtual pad, watchpoints, object lookup) and crash logging
void DebugStart();
void FocusStart();
bool DebugGetPad(XINPUT_GAMEPAD& out);   // true while a script drives the pad
void LogMemory(const char* when);

// weapons.cpp: the player's weapons for the VR weapon wheel
struct WeaponList {
    int count = 0;
    int current = -1;                  // the one in hand, or -1
    wchar_t name[8][40] = {};
};
void WeaponsUpdate(uintptr_t pawn);    // game thread, first person
int  BodyGunSide();                    // body.cpp: the hand the game holds the gun in (0 left, 1 right; 1 when unknown)
bool VRHandsSwapped();                 // vr.cpp: the controllers' roles are swapped (index 1 = the left controller, the gun hand)
bool BodyRightHandFree();              // body.cpp: no gun in the right hand (none given yet)
void GrenadesUpdate(uintptr_t pawn);   // grenades.cpp: game thread, first person
void GrenadeGrab();                    // ... the left hand took one at the body
void GrenadeArm();                     // ... its trigger
void GrenadeRelease();                 // ... let go (armed: thrown)
bool GrenadeHeld();
bool GrenadeWantPress();               // ... the game's equipment button, once
bool VRTwoHanded();                    // vr.cpp: the left hand holds the right hand's gun too
bool VRRightEmpty();                   // vr.cpp: the wheel's "empty hand" (the gun put away), robot form
int WeaponsInHandName(char* out, int n);   // weapons.cpp: the class in hand ("" none); a number that changes with it
int WeaponsVehicleFormName(char* out, int n);   // weapons.cpp: the vehicle form's name ("" robot); changes with it
// camera.cpp: the vehicle view (the seat, or the chase camera when that is in view) set by hand - vr.cpp's seat
// adjustment. v = forward, up, right (uu from the vehicle's origin, along the body's yaw).
bool CameraVehicleViewBegin(float v[3], int* chase, char* form, int n);   // false: not in vehicle form
void CameraVehicleViewSet(const float v[3]);
void CameraVehicleViewEnd(bool save);   // save: this form's own ([Vehicle.<form>] Seat / Chase), in use at once
bool CameraVehicleViewReset();          // this form's own seat and chase camera removed (the global ones again)
enum { kTechGeneric, kTechDrone, kTechMine, kTechBarrier, kTechSentry, kTechDesignator, kTechKinds };   // a T.E.C.H. item's look (the designator: vr.cpp's own)
int WeaponsEquipmentKind(int slot);       // slot 0 offensive / 1 defensive: its item's kind (kTech...)
unsigned WeaponsEquipmentSlots();         // bit 0 offensive, bit 1 defensive
bool WeaponsEquipmentIcon(int slot, unsigned& version, std::vector<uint32_t>& rgba, int& size);   // a new icon: copied
void WeaponsFakeEquipmentIcon(int slot, const char* name);   // debug: the pocket shows this AbilityIcon ("-": its own)
void WeaponsFakeEquipment(unsigned slots, int kind0 = -1, int kind1 = -1);   // debug: these slots (bit 0 / 1) taken as full
const unsigned kBaseEquipmentIndex = 4;   // TnAbility.kBaseEquipmentIndex: the T.E.C.H. items' place in Abilities
bool VRSprinting();
bool CameraSceneStick(float& x, float& y);   // camera.cpp: a scripted view that looks around - the right stick for the head                    // vr.cpp: run / dash held or just let go (the aim yields to the head)
bool VRIsRunning();                    // vr.cpp: the OpenXR session is running
void MovieInstall();                   // movie.cpp: the Bink movies' hooks (which plays, the skip)
bool MoviePlaying();                   // a skippable Bink movie (a logo, a story video) is playing
bool MovieAnyPlaying();                // any Bink movie (a loading screen's too)
void MovieSkip();                      // jump the playing skippable movie to its end
void InputBlockInstall();              // inputblock.cpp: no DirectInput mouse/keyboard while it is
bool GfxStoreCall(const char* fn);    // gfx.cpp: a button function of the store movie (game thread)
bool GfxCloseStore();                  // gfx.cpp: the store menu's Close (game thread)
bool GfxStoreUpgradeView();            // gfx.cpp: the store shows a weapon's upgrade nodes (game thread)
bool GfxStoreBuyNode();                // gfx.cpp: buys the selected upgrade node if it can be bought (game thread)
DWORD VRMeleeAt();                      // vr.cpp: GetTickCount of the last melee punch (0: none yet)
void WeaponsGetList(WeaponList& out);  // any thread (empty when first person is not running)
void WeaponsSelect(int index);         // switch to a weapon of the list (the game's "next weapon" until it is in hand)
bool WeaponsWantPress();               // VR input: a "next weapon" press is wanted now (taken once)
float WeaponsBodyWeight();               // weapons.cpp: how much of the first-person body edits apply (0 vehicle .. 1 robot; fades in a transformation)
bool WeaponsTransforming();              // weapons.cpp: a transformation is playing
bool CameraVehicleSeatNow(float rel[3]);  // camera.cpp: the driver's seat in use, from the pawn (world axes, uu)
bool BodyVehicleSeatShift(float out[3]);  // body.cpp: the seat's move with the vehicle's tilt (world axes, uu)
bool BodyVehicleSeatDefault(float v[3]);  // body.cpp: this vehicle's own seat when the ini has none (forward up right)
bool WeaponsVehicleForm();               // weapons.cpp: vehicle form in first person
bool WeaponsNitro();                     // weapons.cpp: the car's nitro is on (TnCarForm._Boosting; true if not known; never a flyer)
bool WeaponsFlyingForm();                // weapons.cpp: the vehicle form flies (TnPlaneForm: jets, the Vortex helicopter)
bool WeaponsMountedTurret(uintptr_t pawn); // weapons.cpp: the gun in hand is a fixed turret's (the turret turns with the pawn)
bool WeaponsTurretAim(uintptr_t pawn, int& pitch, int& yaw); // weapons.cpp: where the mounted turret points
bool WeaponsTurretMuzzle(uintptr_t pawn, float out[3]);      // weapons.cpp: the mounted turret's barrel tips (their middle)
bool WeaponsIsTurretPart(uintptr_t pawn, uintptr_t actor);   // weapons.cpp: the actor is the mounted turret or its gun
// camera.cpp: the look input that turns a mounted turret towards the aim (xinput_proxy.cpp passes it on); 0 = not on one
extern volatile float g_turretStickX, g_turretStickY;
bool WeaponsRobotForm();               // first person in robot form (TnPawn._CurrentForm)
void VRDebugWheel(int hand, int hot);  // vr.cpp, debug "wheel <hand> <slot>" (hand -1 = choose and close)
void VRDebugSettings(int open);
// pull.cpp: pickups pulled from a distance with a free hand (point, squeeze the grip)
void PullDebugMove(float x, float y, float z, uintptr_t face);   // debug: the player onto the floor at x y z (next PullUpdate), facing face
bool WorldLineHit(uintptr_t source, const float a[3], const float b[3], float hit[3], uintptr_t* actor, unsigned flags = 0x2287u);
void CameraFaceYaw(int yaw);           // debug: turn the first-person body to this yaw (rotator units)
float CameraBodyYawDeg();
bool CameraSceneOn();
bool CameraSpecialMove();               // a special move (a stealth kill) plays: the eyes on the animated head, the arms the game's
bool BodyBoneYawDelta(bool puppet, float* d);
bool CameraCinematic();
void CameraAskSceneSkip();              // the scene skip asked: the playing scenes made skippable (ForceSkipScenes)                 // the game's cinematic mode (a Matinee scene the game's B skips)
void PullUpdate(uintptr_t pawn);       // game thread, each camera update (0: no first-person pawn)
bool PullGrab(int hand);               // VR input: a new squeeze of the hand's grip - true when it pulls something
bool PullWantInteract();
void PlantUpdate(uintptr_t pawn);      // plant.cpp: game thread, each camera update
void DesignatorUpdate(uintptr_t pawn); // designator.cpp: game thread, each camera update (the artillery ability by hand)
void VRSetDesignator(bool has, bool ready, bool active);   // vr.cpp: the player's artillery ability - there, ready, on
bool VRDesignatorTip(float local[3]);  // vr.cpp: the designator in the hand, its ability on: the beam's start (headset local, m)
bool PlantBlocksUse();                 // a det-pack spot is near: no plain grip-use
void VRSetPlantSite(bool on, const float local[3]);   // vr.cpp: the det-pack spot (headset local space, metres)
bool VRPlantPlaced();                  // vr.cpp: the det-pack reached its spot (once)
bool CameraWorldToVR(const float w[3], float local[3]);   // camera.cpp: a world point in the headset's local space
bool CameraVRToWorld(const float local[3], float w[3], bool point = true);   // camera.cpp: the other way (point = false: a direction)
bool VRPlantBomb(float at[3], float fwd[3], float up[3], int* hand);   // vr.cpp: where the det-pack is (local space), held by hand (-1: floating)
void VRSetPlantBomb(float radius, bool gameMesh);   // vr.cpp: the det-pack's size (m) and whether the game's own mesh is drawn
bool CameraHeldPair();                 // camera.cpp: a menu paused the game, its frozen world drawn in stereo ([VR] MenuInWorld)
bool CameraStoreScreen(float w[3]);    // camera.cpp: where the store's screen stands in that world (Unreal units)
bool StoreInUseAt(float loc[3], int& yaw);   // pull.cpp: the store in use - its place (Unreal units) and its turn (65536 = 360 deg)
bool CameraGrappleTarget(float local[3], uintptr_t& move);
void LeverUpdate(uintptr_t pawn);      // lever.cpp: game thread, each camera update
void VRSetLever(uintptr_t lever, const float a[3], const float b[3], bool bar, int state);   // vr.cpp: the lever's crossbar (its ends; headset local space, metres); state: 2 the game's pull is on, 1 the game taking it, 0 one the hand may take
bool LeverWantInteract();             // vr.cpp: a hand reached for a lever - the game's X held until its pull starts
bool VRLeverHand(uintptr_t lever, int& hand);   // vr.cpp: the hand holding that lever (a grip squeezed at it)
bool LeverHandPose(int hand, float world[3], float axes[3][3]);
bool LeverInteractionActive();
bool LeverWantsPush();
float LeverHeldProgress();             // lever.cpp: the held lever's travel (0..1), -1 when none is held
float LeverHeldStrain();               // lever.cpp: the held lever's way behind the hand (travel, + the hand ahead)
void VRSetTurret(bool on, float seatYaw, float seatPitch, int tp, int ty);   // vr.cpp: on a turret (seat: headset local yaw + = left, pitch; radians; the turret's aim UU)
bool VRTurretGripAim(int& pitch, int& yaw);   // vr.cpp: the aim the held turret handles give (UU), false while none is held   // vr.cpp: the held lever (headset local space, metres)
bool PlantWantInteract();              // a det-pack was put on its spot: hold the interact button (X)               // a pulled pickup arrived: hold the interact button (X)
bool PullMarkWorld(float centre[3], float& radius);   // the pickup a squeeze would pull (world, Unreal units)
void PullDebug(int what);
void VRDebugCalib(int confirm, int left);   // vr.cpp, debug: the grip adjustment (Menu + B / A, 3: Y)
bool StoreInUse();                     // pull.cpp: the player is at a Teletraan-1 store (its menu)              // debug "pull <n>"
void VRSetPullMark(bool on, const float local[3], float radiusM);   // vr.cpp: the dot on that pickup (LOCAL space)       // vr.cpp, debug "settings <1|0>": open / close the VR settings menu

bool VRVehicleBoostSteering(); // true while vehicle boost steering is active
bool VRGrappleHandOffset(int hand, float offset[3]); // local tracking-space visual offset for grapple tension
bool VRSniperScopeActive(); // the sniper rifle in hand, LT held (gameplay)
enum { kSndReveal, kSndTake, kSndArm, kSndDisarm, kSndBeep, kSndThrow, kSndPop, kSndBack, kSndCount };
void VRSound(int kind);     // sound.cpp: one of the mod's short sounds (played by a thread of its own; [Input] TechSound)
bool VRNativeScope();
void VRDebugScopeAnyWeapon(bool on);
bool VRScopeHidesGun();   // the lens shows and ScopeHideGun: the gun's model is shrunk away (body.cpp)   // debug: the sniper's LT lens with any gun       // ... with Scope=0: the game's scope picture drawn on the weapon-directed layer
