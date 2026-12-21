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
    int   floorMatchScale = 1;       // 1 = automatically scale VR so real physical floor matches in-game floor at character's feet
    float playerHeight = 0.0f;       // standing eye height above real floor in metres (0 = auto from OpenXR STAGE floor, fallback 1.65 m)
    float fovScale = 1.0f;          // >1 renders a wider frustum than the headset needs
    int   levelView = 1;            // the game draws the eyes without the head's roll (names and markers stay level)
    int   renderWidth = 1800;       // game resolution override for VR (0 = game setting)
    int   renderHeight = 1800;
    float renderScale = 1.0f;       // >0: the render size follows the OpenXR runtime's recommended one, times this (startup)
    int   maxRenderSize = 2560;     // ... and is at most this (safe 32-bit D3D9/VDXR VA limit; 0 = manual ceiling up to 4096)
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
    float userArmSpan = 1.63f;      // the player's arm span, wrist to wrist (metres; 0 = not calibrated)
    float emptyGripR[7] = { 0, 0, 0, 1, 0, 0, 0 };   // the empty right hand on the controller (setup; qx qy qz qw tx ty tz)
    float userEyeHeight = 1.2425f;    // the player's eye height standing (metres; T-pose; 0 = not calibrated)
    int   singleThreadRender = 1; // the engine renders on the game thread: each image is matched to its eye exactly
    int   handIK = 1;               // first person: the robot's arms and weapon follow the controllers
    int   meleeGesture = 1;         // a fast swing of a hand is a melee attack
    float meleeSpeed = 3.0f;        // hand speed (m/s) that counts as a swing
    int   throwGesture = 0;         // a throw with the free left hand throws a grenade
    float throwSpeed = 2.5f;        // hand speed (m/s) that counts as a throw
    int   throwAssist = 1;          // thrown things lean towards the enemy you look at (direction and speed)
    int   plantByHand = 1;         // grip near the placement ghost to equip a charge and move it into place
    float plantNear = 5.0f;        // metres: the ghost comes out within this of its spot
    int   transformGesture = 0;    // both grips squeezed together at the chest and the hands spread apart = transform (the left stick click too)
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
    int   weaponHaptics = 1;       // gunfire recoil haptics: 0 = off, 1 = gun hand (auto both on 2H / turret / vehicle), 2 = always both
    float weaponHapticsStrength = 1.0f; // gunfire recoil haptic strength (0..1)
    int   hitHaptics = 1;          // crisp high-frequency confirmation click on hitting enemies
    float hitHapticsStrength = 1.0f;    // enemy hit confirmation haptic strength (0..1)
    int   gameRumble = 1;          // forward game XInput rumble (explosions, hits, boost) to OpenXR with priority yielding
    float gameRumbleStrength = 1.0f;    // forwarded game rumble strength (0..1)
    int   grenadeGrab = 0;         // grenades taken from the body with the left hand, armed, thrown (replaces the gesture)
    int   tech3DHolo = 0;          // 3D translucent Cybertronian hologram models in T.E.C.H. pockets, palm, and flight
    int   holoWeaponSelect = 1;    // glove-style 3D holographic weapon selection over empty hand (0 = classic wheel)
    int   wristMenu = 1;           // wrist-mounted holographic button & quick-activate dock for T.E.C.H. & abilities
    int   techArm = 0;             // the T.E.C.H. item in the hand is armed / disarmed by the left trigger, thrown armed = used
    int   techSound = 0;           // the mod's own sounds for the T.E.C.H. items (reveal, take, arm, disarm, throw, gone)
    float techSoundVolume = 0.5f;  // their volume (0..1)
    float grenadeThrowScale = 3.0f; // thrown grenade speed = hand speed x this
    float grenadeGravity = 1.0f;    // a thrown grenade falls (x 9.8 m/s²; the game's own fly almost straight)
    int   hudMarkersInEyes = 1;     // the HUD's markers (waypoints, names, lock-on marks) drawn into the eyes
    int   vrPrompts = 1;            // rewrite in-game gamepad tutorials & HUD button hints into VR controls/gestures
    int   meleeIndicator = 0;       // disabled (3D hand-mounted melee cooldown indicator removed)
    int   damageVignette = 1;       // red peripheral vignette in eyes on damage / low health
    int   handCollision = 1;        // Alyx-style physical hand collision with walls & world objects + haptic touch
    int   tightWallApproach = 1;    // tighter pawn cylinder in VR robot form so you can walk up until your head meets a wall
    int   cutsceneHideChest = 1;    // first-person scenes: the chest and shoulder pads under the eyes are hidden
    int   cutsceneFollowBody = 1;   // first-person scenes: minimum-rotation auto-turn when torso/gaze leaves comfort cone (0 = off)
    float cutsceneFollowAngle = 60.0f;   // ... minimum rotation threshold (degrees, 0 = off): ignores smaller turns, applies minimal turn past it
    int   cutsceneEyes = 1;         // first-person scenes: 1 = the robot's own eyes (its eyelids), 0 = the head bone + the play offset
    int   followSpecialMoves = 1; // a kill in the game's cinematic mode (the pawn still the view target): the eyes follow the animated head
    int   cutsceneLockHead = 1;     // first-person scenes: walking round the room does not move the eyes out of the head
    float cutsceneTurnTime = 0.9f;  // ... smooth duration (seconds; capped <= 75 deg/s) for large cutscene body turns
    int   cutsceneFirstPerson = 1;  // scripted views with the player's robot near: from its head
    char  cutsceneGameCamera[200] = "L04";   // ... but not where the level's or the scene's package starts so (a comma list)
    char  cutsceneForceFirstPerson[256] = ""; // per-scene VR menu override: always keep these cutscene packages 1st-person
    int   cutscenes3D = 1;          // 1 = in-engine cutscenes in 3D around you (0 = on the virtual screen)
    int   cutsceneExitGlide = 1;    // 1 = smooth cinematic fly-in into the character's head/body after cutscenes (0 = instant)
    int   immersiveHeadRot = 0;     // 1 = immersive full 3D head/body tilt & flips (Jazz somersaults, cutscenes, transforms, aircraft rolls); 0 = comfort level horizon
    int   immersiveVehicle = 0;     // 1 = camera smoothly tilts pitch & roll with vehicle slopes/dives/banks; 0 = level horizon
    float immersiveTiltAngle = 30.0f; // minimum tilt angle (deg, 0..75) before immersive camera follows head/body tilt (ignores small head bob)
    int   motionBlur = 0;           // 0 = disable UE3 screen-space motion blur in VR for sharper stereo & lower GPU cost; 1 = game default
    int   depthOfField = 0;         // 0 = disable UE3 Depth-of-Field (DOF) near & far blur in VR; 1 = game default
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
    int   autoAlignWeapons = 1;     // 1 = auto-align held weapons & bullet origin from native muzzle sockets (TWFC-style)
    float recoilScale = 1.0f;       // physical VR weapon recoil strength (0 = off, 1 = default; damped by two-handed hold)
    int   stickCrouch = 1;          // Boneworks/Bonelab right-stick up/down smooth virtual crouch (1 = on, 0 = weapon flick)
    int   physLocomotion = 1;       // Boneworks/Bonelab physical robot locomotion (telescopic capsule, leg-tuck jump, weight/momentum)
    int   physClimb = 1;            // physical hand climbing & ledge mantling (0 = off, 1 = ledges/edges/crates, 2 = sandbox free-climb)
    int   bonelabSprint = 1;        // Bonelab progressive sprint (full forward stick / double-flick / arm-pump); R3 = pure crisp Dash
    int   physPushback = 1;         // whole-body pushback when hands/weapons press solid walls & physical body-shove on Havok props
    float physWeight = 1.0f;        // robot mass/inertia & landing knee-spring compression (0 = arcade, 1.0 = Cybertronian weight)
    int   trexFirstPerson = 1;      // Grimlock T-Rex form: 1 = 1st-person dino VR (default), 0 = 3rd-person diorama
    int   transformMode = 2;        // VR transformation style: 0 = Classic (head hidden), 1 = 1P Limbs, 2 = 3P Orbit, 3 = 1P Cockpit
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
    float nearClip = 4.0f;         // near clipping plane (Unreal units; game uses 100 = 0.5 m at VR scale)
    int   showBody = 1;             // first person: 0 = arms only, 1 = arms + legs (torso hidden), 2 = whole body
    float limbThickness = 0.60f;     // first person: upper arms drawn thinner (1 = original), on top of armSize
    int   armJoin = 2;               // thinner arms: 2 = full length, each piece drawn in towards the arm's line; 1 = the arm
                                     // shorter as a whole, joined at elbow and wrist (it comes off at the shoulder)
    int   armFit = 1;                // first person: the arms fitted to the player's (shoulders where the player's are, from the
                                     // headset; the arm as long as the player's, its thickness in proportion); 0 = the robot's own
    float armLength = 0.63f;         // armFit: shoulder to the controller's grip (metres; 0 = from UserArmSpan)
    float shoulderWidth = 0.36f;     // armFit: between the two shoulder joints (metres)
    float shoulderDrop = 0.21f;      // armFit: the shoulders below the eyes, looking straight ahead (metres)
    float armWidth = 0.75f;          // armFit: thickness of the fitted arm (1 = the robot's arm in proportion to its new length)
    float upperArmWidth = 0.70f;     // armFit: the upper arm thinner still (1 = as the forearm), on top of armWidth
    float armSize = 0.70f;           // first person: thickness of the whole arms - forearms, armour, arm shell (1 = original)
    float legThickness = 0.65f;     // first person: legs drawn thinner (1 = original)
    float handScale = 0.65f;         // first person: size of the robot's hands
    float weaponScale = 0.60f;       // first person: size of the held weapon
    int   crouchLegs = 1;            // first person: crouching for real lowers the body and bends its legs
    int   legsUnderHead = 1;         // first person: walking keeps the pelvis where it stands under the eyes (no lean ahead)
    float legsStrideHold = 0.0f;    // LegsUnderHead holds the stride's centre: 0 the pelvis, 1 the feet (their mix)
    int   legsKeep = 1;              // first person, standing: the legs not turned by the game's turn in place (the aim's turns)
    float muzzleFlashScale = 0.35f; // first person: size of the weapon's muzzle flash effects
    int   english = 1;              // the mod's own text: 1 English, 0 Russian ([General] Language=auto|en|ru)
    int   bodyFollowHead = 1;       // first person: the body stays under the head when you walk around the room
    int   bodyFacesHead = 1;        // first person: the body faces where the head looks (steps round past 50 deg), not the gun's aim
    int   moveByHead = 1;           // left stick moves where the head looks (0 = where the right controller aims)
    int   dashAlongHead = 1;        // the dash (right stick click) goes where the head looks, not the controller
    int   vehicleCamera = 0;        // vehicle form: 0 = driver's seat, 1 = chase camera behind and above
    float chaseDistance = 650.0f;   // chase camera: distance behind (Unreal units)
    float chaseHeight = 300.0f;     // chase camera: height above the vehicle origin
    float vehicleWorldScale = 140.0f; // vehicle form: Unreal units per metre (0 = WorldScale); smaller = the drive feels faster
    float vehicleHeadLeash = 0.35f; // vehicle form: the head may lean this far (m) from the seat; walking in the room drags the seat along
    int vehicleSeatOnMesh = 2;      // vehicle form: the seat rides on the vehicle's body (its tilt): 0 off, 1 flying forms, 2 all
    int menuInWorld = 1;            // a menu pausing the game (the store, the pause menu): the frozen world in stereo, the menu on the panel
    int storeScreen = 1;            // ... and the store's menu on the Teletraan's console (StoreScreenAt), not before the eyes
    float storeScreenAt[4] = { 30.0f, 0.0f, -25.0f, 1.4f };   // its place: UU before the console's surface, UU right, UU up from the eyes; its width (m)
    int   menuRoomMode = 1;         // 0 = D3D11 VR room always, 1 = Hybrid (live UE3 hangar in Main Menu + D3D11 on loading/fallback)
    int   menuRoomTheme = 0;        // 0 = Ark Hangar (UI_CustomCharacter_m), 1 = Ark Bridge (L01), 2 = Cybertron Deck (L02a)
    int   menuCurved = 1;           // 1 = curved 16:9 cylinder (quad fallback), 0 = flat 16:9 quad
    float menuScreenDist = 2.4f;    // Main Menu screen distance (m)
    float menuScreenWidth = 2.6f;   // Main Menu screen arc width (m)
    float menuCurveDeg = 40.0f;     // Main Menu curve angle (deg)
    float pauseScreenDist = 1.6f;   // Pause Menu screen distance (m)
    float pauseScreenWidth = 1.7f;  // Pause Menu screen arc width (m)
    float pauseCurveDeg = 30.0f;    // Pause Menu curve angle (deg)
    int   vehicleRoofClamp = 1;     // the vehicle's eyes / chase pivot come down under a low roof (narrow tunnels)
    int   chaseCollide = 1;         // the chase camera stops at walls and ceilings (pulled in towards the vehicle)
    int   chaseAutoFirstPerson = 1; // ... and goes to the driver's seat while it is pulled in under 40% of its distance
    int   vehicleHeadAim = 0;       // (no longer used: in vehicle form the head steers, the right controller shoots)
    float boostSteerLead = 0.25f;   // vehicle boost: seconds of the vehicle's own turn counted ahead when it steers to the arrow
    float vehicleEyeHeight = 90.0f;  // vehicle form: eye height above the pawn origin
    float vehicleEyeForward = 30.0f; // vehicle form: eye offset forward (negative = behind)
    int   cameraMode = 1;       // 0 = third person (game camera), 1 = first person (at the pawn's eyes)
    float eyeHeight = 190.0f;     // first person: eye height above the pawn origin (Unreal units)
    float eyeForward = 30.0f;       // first person: eye offset forward of the pawn origin
    float turretEyeUp = 0.70f;      // on a mounted turret: eyes (and body) raised by this much (metres, real) to see over it
    int   keepStickPitch = 0;       // 1 = keep the game camera pitch under the head pitch
    int   snapTurnDeg = 0;              // >0 = snap turn by this many degrees, 0 = smooth turn
    float smoothTurnDegPerSec = 225.0f;
    int   ownTurning = 1;               // main mode: the mod turns the body (game turning/aim assist cannot move the view)
    float screenDistance = 3.0f;    // metres
    float screenWidth = 4.0f;       // metres
    float screenHeight = 0.0f;      // metres above floor/eye origin offset
    int   vrControllers = 1;        // feed VR controllers into XInput
    float stickDeadzone = 0.15f;
    float stickOuterDeadzone = 0.85f; // radial outer threshold where stick reaches 100% (circular gates / worn sticks)
    int   alwaysFocused = 1;        // game keeps input/rendering when its window is not in front
    int   blockMouseKeyboard = 1;   // headset on: the game gets no mouse/keyboard
    int   buttonHints = 1;          // UI hints show pad glyphs (camera.cpp ReadBoolHook)
    int   debugAutomation = 0;      // twfcvr_cmd.txt drives a virtual pad
    int   logFps = 0;
    int   probeCamera = 0;
    int   fakeHmd = 0;              // synthetic head pose for testing without a headset
    // [Network] Multiplayer & Escalation (runtime IpDrv.TcpNetDriver + Steam Spacewar sidecar)
    int   netUseTcpDriver = 1;      // 1 = runtime IpDrv.TcpNetDriver (UDP 7777), 0 = vanilla Demonware/Warehouse
    int   netSteamAppId = 480;      // Steam AppID for bridge sidecar (480 = Spacewar)
    int   netGamePort = 7777;       // UE3 UTcpNetDriver UDP port
    int   netTunnelPort = 27778;    // local client UDP tunnel port for Steam P2P
    int   netControlPort = 27770;   // localhost UDP control channel to tfocvr_steam_bridge.exe
    int   netQueryPort = 27779;     // UDP LAN/direct server browser query beacon port
    int   netPosePort = 27780;      // UDP LAN/VPN remote VR IK pose sync port
    int   netBridgePosePort = 27771;// localhost UDP port to steam_bridge VR pose channel 2
    char  netDirectAddr[96] = "127.0.0.1:7777";
    char  playerName[64] = "";      // custom/offline player nickname (UTF-8)
    int   playerNameCustom = 0;     // 1 = user explicitly overrode Steam nickname
    // [Voice] Proximity Voice Chat & Chest Radio PTT
    int   voiceEnabled = 1;         // 1 = voice chat enabled
    char  voiceDevice[128] = "";    // WASAPI capture device friendly name ("" = system default)
    int   voiceProxOpen = 1;        // 1 = proximity open mic (VAD), 0 = radio PTT only
    int   voiceVolume = 100;        // 0..150 (%)
    int   voiceMicGain = 100;       // 50..200 (%)
    int   voiceVad = 1;             // 0 = low, 1 = medium, 2 = high noise gate
    int   voiceRadioFx = 1;         // 1 = bandpass + squelch click on chest radio
    int   voiceMuted = 0;           // 1 = mic muted
};
extern Config g_cfg;
void LoadConfig();
void ConfigReloadIfChanged();   // the ini edited while the game runs (or the character changed): applied live
void ConfigWriteKey(const wchar_t* sec, const wchar_t* key, const wchar_t* val);
bool ConfigCharacterKey(const wchar_t* key);   // a [VR] calibration kept per character ([Character.<name>] first)
std::wstring ConfigCharacterSection();          // L"Character.<name>" the values in use came from ("": no character yet)
int  BodyCharacterName(char* out, int n);       // body.cpp: the player's character ("Vortex"; "" not known yet), a version that changes with it

void Log(const char* fmt, ...);
std::wstring ModDir();            // folder of this DLL (BinariesVR\), with a trailing backslash

// engine.cpp: finds the engine's global tables (the exe is ASLR-relocated, so nothing is at a fixed address)
void EngineScanStart();
void EngineInstallTravelGuards();
void EngineInstallPostProcessHooks();
void EnginePostProcessStats(long& dofProxyCalls, long& dofZeroed, long& mbBlocked, long& mbProxyBlocked);
uint32_t ObjCount();
uintptr_t ObjAt(uint32_t index);
uintptr_t ObjClass(uintptr_t obj);
bool IsLiveObject(uintptr_t obj);
bool SameLiveObject(uintptr_t obj, uintptr_t cls, uint32_t name04, uint32_t idx18);
uintptr_t ObjOuter(uintptr_t obj);
uintptr_t ObjArchetype(uintptr_t obj);
uint32_t ObjRun(uint32_t first, uint32_t count, uintptr_t* objs, uint16_t* classIds);   // a run of GObjects + class ids
uintptr_t ClassById(uint16_t id);
uintptr_t ClassByIdFast(uint16_t id);
bool ReadMem(uintptr_t addr, void* dst, size_t n);
bool ObjName(uintptr_t obj, char* out, int n);
bool ObjPath(uintptr_t obj, char* out, int n);          // "Package.Outer.Name"
uintptr_t FindObject(const char* pathOrName, uintptr_t cls = 0);
bool IsA(uintptr_t obj, uintptr_t cls);
int PropOffset(const char* path, uint32_t* boolMask = nullptr);   // "Engine.Camera.PCOwner" -> byte offset, -1 if absent
uint32_t ReadU32(uintptr_t addr, bool* ok = nullptr);             // safe read (false / 0 for a bad pointer)
bool FNameStr(uint32_t fname, char* out, int n);                   // an FName value (index << 14 | number) as text
bool EngineProcessEvent(uintptr_t obj, uintptr_t func, void* parms);
bool EngineProcessEventResult(uintptr_t obj, uintptr_t func, void* parms, void* result);
uint16_t EngineFuncParmsSize(uintptr_t func);
int EngineFuncParamOffset(uintptr_t func, const char* paramName, uint32_t* boolMask = nullptr);
int EngineFindPropOnClass(uintptr_t cls, const char* nameSubstr, const char* typeSubstr = nullptr,
                          char* outName = nullptr, int outCap = 0);
void EngineDumpClassProps(uintptr_t cls, const char* filter = nullptr);
bool EngineHurtRadius(uintptr_t causer, uintptr_t controller, float baseDamage, float radius,
                      uintptr_t damageTypeClass, float momentum, const float origin[3],
                      uintptr_t ignoredActor, bool fullDamage = true);
bool EngineTriggerMeleeReaction(uintptr_t victimPawn, uintptr_t attackerPawn, uintptr_t damageTypeClass);
bool EngineTakeDamage(uintptr_t targetActor, uintptr_t instigatorCtrl, uintptr_t damageCauser,
                      uintptr_t hitComp, const float hitPos[3], const float momentum[3],
                      float damage, uintptr_t damageTypeClass);
bool EngineSetCurrentWeapon(uintptr_t invManager, uintptr_t desiredWeapon);
bool EngineSwitchLevel(uintptr_t pc, const char* url);
bool EngineClientTravel(uintptr_t pc, const char* url);
bool EngineInjectStreamingLevel(uintptr_t worldInfo, const wchar_t* levelPkgName);
bool EngineServerTravel(uintptr_t pc, const char* url, bool bAbsolute = false, bool bSkipGameNotify = false);
bool EngineInServerTravel();
bool EngineConsoleCommand(uintptr_t pc, const char* cmd);
bool EngineCauseEvent(uintptr_t pc, const char* evName);
bool EngineCheckpoint(const char* arg);
bool EngineStartMeleeAttack(uintptr_t meleeMgr, uintptr_t target, uint8_t meleeType);
float EnginePlaySlotAnim(uintptr_t animNodeSlot, uint32_t animFName, float rate = 1.0f, float blendIn = 0.12f,
                         float blendOut = 0.20f, bool looping = false, bool overrideAnim = true, bool interruptible = true);
bool EngineStopSlotAnim(uintptr_t animNodeSlot, float blendOut = 0.15f);
bool EngineFindPawnAnimSlot(uintptr_t pawn, uintptr_t& outComp, uintptr_t& outSlot);
uint32_t EngineFindAnimFName(uintptr_t skelMeshComp, const char* animName);
bool EngineSetCylinderSize(uintptr_t cylComp, float newRadius, float newHeight);
bool EngineSetPawnCollisionSize(uintptr_t pawn, float newRadius, float newHeight);
void EngineFlushPendingCylinderRB();
void CameraKickThump(float strength = 1.0f);
bool EngineRBIsDynamic(uintptr_t primComp, uint32_t boneName = 0);
bool EngineRBWake(uintptr_t primComp, uint32_t boneName = 0);
bool EngineRBWakeAll(uintptr_t primComp);
bool EngineRBSetPosition(uintptr_t primComp, const float posUU[3], uint32_t boneName = 0);
bool EngineRBSetRotation(uintptr_t primComp, const float quatXYZW[4], uint32_t boneName = 0);
bool EngineRBSetLinearVelocity(uintptr_t primComp, const float velUU[3], uint32_t boneName = 0);
bool EngineRBSetAngularVelocity(uintptr_t primComp, const float angVelRad[3], uint32_t boneName = 0);
bool EngineRBGetVelocities(uintptr_t primComp, float linVelUU[3], float angVelRad[3], uint32_t boneName = 0);
bool EngineRBSetAllBodiesVel(uintptr_t primComp, const float velUU[3], bool addToCurrent = false);
bool EngineRBSetGravityFactor(uintptr_t primComp, float factor, bool allBodies = false);
bool EngineRBGetBoneWorldPos(uintptr_t skelComp, uint32_t boneFName, float outPos[3]);
bool EngineFindClosestRBBone(uintptr_t skelComp, const float handWorld[3], uint32_t& outBoneFName,
                             float outBoneWorld[3], float outBoneQuat[4], char* outName = nullptr, int outNameCap = 0);
int  EngineSkelBoneCount(uintptr_t skelComp);
uint32_t EngineSkelBoneFName(uintptr_t skelComp, int idx, char* outName = nullptr, int outNameCap = 0);
int  EngineSkelBoneParent(uintptr_t skelComp, int idx);   // -1: none / unreadable
bool EngineSkelBoneComp(uintptr_t skelComp, int idx, float outComp[3]);
bool EngineCompLocalToWorld(uintptr_t primComp, float outL2W[16]);
int  EngineWorldNetMode(uintptr_t actor);
int  EngineActorRole(uintptr_t actor);
int  EngineActorRemoteRole(uintptr_t actor);
bool EngineIsMultiplayer(uintptr_t actor);
bool EngineIsNetworkClient(uintptr_t actor);
bool EngineIsPvpFreeForAll(uintptr_t actor);
bool EngineReadPawnHealth(uintptr_t pawn, float& outHp, float* outShield = nullptr);
bool EnginePawnIsRemoteHuman(uintptr_t pawn, uintptr_t localPawn);
uint32_t EnginePawnPlayerNameHash(uintptr_t pawn);
bool EngineDisableNetDownloads();
uintptr_t EngineSpawnSkeletalMeshActor(uintptr_t contextActor, uintptr_t skelMesh, const float loc[3],
                                       const int rot[3], float drawScale, uintptr_t& outSkelComp,
                                       bool startHidden = false);
uintptr_t EngineSpawnDebrisProxy(uintptr_t contextActor, const float loc[3], const int rot[3], float drawScale);
bool EngineGetActorVisualMesh(uintptr_t actor, uint32_t& outMeshPathHash, uint8_t& outMeshKind, float outScale3D[3]);
uintptr_t EngineSpawnPropProxyByMesh(uintptr_t contextActor, uint32_t meshPathHash, uint8_t meshKind,
                                     const float loc[3], const int rot[3], const float scale3D[3], float boundsRad,
                                     char* outMeshName = nullptr, int outMeshCap = 0);
void EngineDestroyActor(uintptr_t actor);
bool EngineFindOpenSpot(const float extent[3], float inOutLoc[3]);

void WeaponsOnWorldUnload();
void FuseOnWorldUnload();
void LeverOnWorldUnload();
void UIOnWorldUnload();

// net.cpp: Multiplayer & Escalation session manager (IpDrv.TcpNetDriver + Steam Spacewar sidecar)
void NetStart();
void NetEarlyPatches();
void NetInstallEarlyHooks();
void NetNoteVoluntaryLeave();
void NetProtectLobbyEntry(uint32_t durationMs = 25000);
void NetShutdown();
bool NetSetTcpDriver(bool enable);
void NetHandleCommand(const char* args);

#pragma pack(push, 4)
struct TPOV {
    float x, y, z;              // Location (Unreal units, +X forward, +Y right, +Z up)
    int pitch, yaw, roll;       // Rotation (65536 = 360 degrees)
    float fov;                  // horizontal FOV in degrees
};
#pragma pack(pop)

// net.cpp / bossmode.cpp / flatscreen PC helpers
bool EnginePreloadBruticus(bool applyBossBalance);
bool EngineBruticusLoaded();
void GfxQueueBruticusPreload(bool applyBossBalance);
bool VRFlatSettingsOpen();
bool VRFlatSettingsWndMsg(UINT msg, WPARAM w, LPARAM l);
bool VRFlatSettingsHandleGamepad(XINPUT_GAMEPAD& pad);
void VRCloseOverlaysOnTravel();
void VRDebugFlatShot(const char* path);

// vr.cpp: OpenXR output from a hook on the D3D11 Present that dgVoodoo calls: theater screen, or stereo
void VRStart();
struct VRHandPose {
    bool valid;
    float px, py, pz;            // LOCAL space (OpenXR, metres)
    float qx, qy, qz, qw;
    float linVel[3] = {};        // LOCAL space linear velocity (m/s)
    float angVel[3] = {};        // LOCAL space angular velocity (rad/s)
    bool velValid = false;
};
struct VREyeView {
    int eye;                     // 0 = left, 1 = right
    float px, py, pz;            // eye position in LOCAL space (OpenXR, metres)
    float qx, qy, qz, qw;        // eye orientation (OpenXR)
    float renderFovDeg;          // horizontal FOV the game must render with
    float headX, headY, headZ;   // midpoint at the same predicted display time
    VRHandPose aim[2], grip[2];  // the controllers at the same time (0 = left, 1 = right; right has GunGrip calibration)
    VRHandPose rawAim[2], rawGrip[2]; // uncalibrated physical controllers (for arm/forearm IK and melee)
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
void HudInstallSetRtHook();
ID3D11ShaderResourceView* HudEndFrame(UINT bbW, UINT bbH);   // at each present: the frame's HUD layer (or null)
ID3D11ShaderResourceView* HudSubtitleLayer();  // ... and its subtitles' layer, or null
ID3D11ShaderResourceView* HudReticleLayer();   // ... and its reticle layer (the game's crosshair), or null
enum { kHudEyes, kHudPanel, kHudReticle };
bool HudSplitActive();                     // the HUD's drawing goes to our layers just now (game thread)
void HudSetLayer(int layer);               // where the HUD's coming draws go
void D3D9Flush();                        // d3d9modes.cpp: the D3D9 draws issued so far reach D3D11 now
void D3D9BeforeReset();
void D3D9AfterReset();
struct IDirect3DDevice9;
IDirect3DDevice9* D3D9Device();            // d3d9modes.cpp: the game's D3D9 device (dgVoodoo's)
bool GameTexturePixels(uintptr_t texture2D, std::vector<uint32_t>& rgba, int& w, int& h);   // game thread: straight RGBA
bool GameTextureWriteRGBA(uintptr_t texture2D, const uint32_t* rgba, int w, int h);    // game thread: overwrite D3D9 texture & mips

// camera.cpp: the head pose applied to the game's final view
void CameraStart();
bool CameraInGameplay();                 // a level's camera was updated just now (not the menus' theater screen)
bool CameraCutsceneAllowsQTE();          // true only during QTE / look-around / giant scenes (never *_VIG_m)
bool CameraCutsceneMoveLocked();         // true during cutscene exit transition (~0.95s) until VR IK & VR locomotion take over
bool CameraPhysLandRecent(DWORD maxAgeMs = 1200u); // true right after a landing spring impact
float CameraDrawRollDegrees();            // roll of the eye currently being drawn
bool UIMenuCapturesInput();
std::vector<uintptr_t> UIMoviePlayers();   // ui.cpp: the live GFxMoviePlayer objects
void GfxQueue(const char* line);           // gfx.cpp: a gfx debug command, run on the game thread
void GfxQueueSwitchLevel(const char* url); // gfx.cpp: switch campaign/level map safely on game thread
void GfxQueueClientTravel(const char* url);
void GfxQueueServerTravel(const char* url);
void GfxQueueConsoleCommand(const char* cmd);
void GfxQueueCheckpoint(const char* arg);
void GfxQueueCauseEvent(const char* evName);
void GfxTick();
void GfxInstall();                         // gfx.cpp: the HUD movie drawn in layers (markers, panel, crosshair)              // ui.cpp: a Scaleform menu over gameplay takes the pad (the store...)
void UIScanStep();                       // ui.cpp: game thread, each camera update
void UINoteMoviePlayer(uintptr_t m);     // ui.cpp: instant game-thread registration when a menu opens
void CameraSetTurnInput(float x);        // the right stick's x (-1..1): turns the VR body in first person
bool CameraOwnsTurning();                // first person: the game must not turn with the right stick
float CameraMoveYawDelta();              // radians to turn the left stick by (MoveByHead=0: walk where the controller aims)
void CameraDebugPairSame(int on);        // debug: both drawings of a stereo pair get the left eye's view
void CameraSetEyes(float up, float forward);   // debug: first-person eye base above / ahead of the pawn
uintptr_t CameraFirstPersonPawn();       // the pawn first person is drawn for (0: none just now)
bool CameraHandPose(int hand, float rel[3], float axes[3][3]);   // grip: world offset from the pawn, axes[0..2] = fwd/right/up
bool CameraRawHandPose(int hand, float rel[3], float axes[3][3]); // uncalibrated controller pose (for forearm IK & melee)
bool CameraHandWallContact(int hand, float normalWorld[3], float& pressDepthM); // Alyx wall contact surface normal & press depth
void CameraDumpBindings(bool all = false);               // debug "binds": the active gamepad bindings to the log
void VRFingerCurls(int hand, float out[4]); // index, middle, ring, thumb bend (0..1) from the controller
uintptr_t CameraPlayerController();      // the player's controller the aim was last set for (0: none yet)
uintptr_t CameraCurrentActor();          // the current ACamera actor in FillCameraCache (0: none yet)
uintptr_t CameraPlayerPawn();            // the player's pawn while the game camera runs (any view)
bool CameraGetDrawPov(float pos[3], int rot[3], float& fov, float& nearClip);
bool BodyHeadWorld(float out[3]);       // body.cpp: the robot's head bone in the world (fresh: true)
bool BodyHeadRot(float out[9]);         // body.cpp: full 3x3 world rotation of robot's head (cols = fwd, right, up; row-major m[row*3+col])
bool BodyPuppetHeadRot(float out[9]);   // body.cpp: full 3x3 world rotation of active cinematic puppet's head
bool BodyVehicleSeatRot(float out[9]);  // body.cpp: full 3x3 vehicle hull pitch/roll rotation relative to level rest
void BodyWantPuppet();                   // body.cpp: a cinematic plays far from the pawn - track the player's puppet
bool BodyPuppetHead(const float at[3], float maxDist, float head[3], float* meshYaw, float eye[3] = nullptr,
                    float face[3] = nullptr, bool claimForEyes = true);   // its head (nearest to `at`); its eyes and face (0 0 0: unknown)
bool BodyHeadFace(float eye[3], float face[3]);   // the robot's eyes (its eyelids' middle), its face's forward (flat, unit; fresh: true)
bool BodyRobotMeshYaw(float* yaw);       // the pawn's robot mesh yaw (Unreal units, fresh: true)
bool BodyVRBodyYaw(float* yawUU);        // the player's smoothed VR torso/pelvis yaw (Unreal units, fresh: true)
float CameraVehicleSteer();              // vehicle form: right stick x (-1..1) that turns it towards the aim
float CameraWorldScale();                // Unreal units per metre now (vehicle form: VehicleWorldScale)
bool CameraHeadPose(float rel[3], float axes[3][3]);   // first person: the middle of the eyes, world offset from the pawn, axes fwd/right/up
bool CameraEyeForward(float* yawUU, float* fwd);   // first person: the eyes' forward offset from the pawn and its yaw
bool CameraHeadYaw(float* uu);            // first person: the head's world yaw (Unreal rotator units) this frame
float CameraHeadDrop();                  // first person: how far (Unreal units) the head is below its start height
bool CameraAimRotation(int& pitch, int& yaw);   // the controller aim (first person)
bool CameraVehicleShotRotation(int& pitch, int& yaw);   // vehicle/T-Rex independent right-controller shot rotation
bool CameraReticlePoint(float local[3]);          // vehicle / turret: where the shots go, headset LOCAL space (m)
float CameraAimHitMeters();                     // how far the controller's ray hits something (metres; 0 = unknown)
bool CameraGameZoom(float& magnification);                // the game zooms (the sniper's LT): how much (its FOVs' tangent ratio)

// body.cpp
void BodyStart();                        // starts/initializes body state (ticked on game thread via BodyTickGameThread)
void BodyTickGameThread();               // game-thread 100ms update for DisablePawnTransparency & character detection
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
bool BodyIsBruticus();
bool BodyIsBruticusFiringFlame(float outOrigin[3] = nullptr, float outDir[3] = nullptr);
bool BodyGetRemoteBruticusFlamePose(float outOrigin[3], float outDir[3]);
uint8_t BodyBruticusKickSeq();
bool VRBruticusShieldActive();
bool BodyIsGrimlock();
float BodyCurrentVRBodyYaw();
bool BodyNoVrMelee();
bool BodyVrIkActive();
bool BodyPawnNativeCrouching(uintptr_t pawn);
int  BodyPlayerPuppetCount();
bool BodyDamagedPlayerPuppetActive();
void BodyClearPuppetUsed();
bool BodyGrimlockDashOrBashAttack(float& outDamage, uintptr_t& outDamageType, float& outMomentum);
bool BodyNativeMeleeBusy(float& progress01);
void BodyTriggerNativeKick();
void BodyTriggerKickNotify(bool impact);
void BodyRefreshDrawnPose(uintptr_t pawn);
void BodyDebugPlayAnim(const char* name);
void BodyTickNativeAnims();
DWORD BodyGrimSlamImpactMs();
bool BodyTRexExecutionJawCam(float eyeW[3], float headRotW[9]);
void BodyDebugForceTRexJawCam(bool on);
void VRDebugKick();
void VRDebugMeleeCd(int hand, int durationMs);
void VRDebugSettings(int open);
void VRDebugSettingsTab(int tab);
void VRDebugSettingsTabView(int tab, int subView);
constexpr int kVRMenuNetTab = 6;   // the VR settings menu's ONLINE tab, its last (vr.cpp kMenuTabRu)
struct WeaponCollider {
    bool valid;
    float halfFwd, halfBack, halfSide, halfUp;   // Unreal units from grip in aim frame
    float localCenter[3];                        // offset from grip in aim frame (uu)
    float minX, maxX, minY, maxY, minZ, maxZ;    // true asymmetric 3D model bounds in aim frame relative to grip (uu)
};
bool BodyWeaponCollider(WeaponCollider& out);
bool BodyGrimSwordBlade(float dir[3], float* lenUU);   // Grimlock's sword blade axis in the calibrated right controller frame
void BodyRegisterArmorChunk(uintptr_t actor, uintptr_t skelComp, int plateIdx, int tier, uint32_t propId);
void BodyClearArmorChunks(bool destroyActors);
void BodyPruneArmorChunks();
void BodyOnWorldUnload();
void PullOnWorldUnload();
void BossModeOnWorldUnload();
bool BodyGetRemoteBruticusShieldPose(float outOrigin[3], float outDir[3]);
void BodyTriggerRemoteBruticusKickFX(uintptr_t bossPawn);
uintptr_t EngineFindParticleSystem(const char* nameSubstr);
uintptr_t EngineSpawnNativeEmitter(uintptr_t refActor, uintptr_t particleSystem, const float pos[3], const int rot[3], bool loopPersistent, uintptr_t& outPsc);
void EngineUpdateNativeEmitter(uintptr_t emitterAct, uintptr_t psc, const float pos[3], const int rot[3], bool active, bool& wasActive, bool& reattached);
void EngineDestroyNativeEmitter(uintptr_t& emitterAct, uintptr_t& psc);
bool BodyIsArmorChunkActor(uintptr_t actor);
uint32_t BodyArmorChunkPropId(uintptr_t actor);
uintptr_t BodyFindArmorChunkByPropId(uint32_t propId);
bool BodyGetBruticusPlateWorldPos(int plateIdx, int tier, float outWorldPos[3], uintptr_t& outSkelMesh);
struct BodyBossCapsule {
    float a[3];
    float b[3];
    float r;
    int8_t zone;   // -2 unarmored limb/back/foot, -1 unarmored head/neck (crit), 0..6 armor plate
};
int BodyGetBossHitCapsules(BodyBossCapsule* out, int maxCaps, uintptr_t& outPawn);
int BodyClassifyBossHitZone(uintptr_t bossPawn, const float hitPos[3], float& outDist);

// registry.cpp: the game reads Fullscreen:0 (windowed); its writes of ScreenResolution are dropped
void RegistryInstallHooks();
void D3D9ModesInstall();                 // d3d9modes.cpp: the square VR render size is in the adapter's mode list
void VREnsureRuntimeRenderSize();      // vr.cpp: live OpenXR render size outside DllMain (fallback: tfocvr_headset.txt / ini)
void SingleThreadPatch();               // main.cpp: from Direct3DCreate9
bool GameSingleThreadRender();           // main.cpp: the engine renders on the game thread (no render thread)

// debug.cpp: tfocvr_cmd.txt script commands (virtual pad, watchpoints, object lookup) and crash logging
void DebugStart();
void DebugInstallExitGuards();   // InitThread, once the exe's code is final (after CameraStart)
void FocusStart();
void FocusReleaseClipCursor();
void FocusEnsureSubclassHwnd(HWND h);
bool DebugGetPad(XINPUT_GAMEPAD& out);   // true while a script drives the pad

// engine.cpp: held/impaled actor pawn-collision suppression & pure VR destructible grab trigger
struct SavedActorCollision {
    uintptr_t actor = 0;
    bool saved = false;
    uint32_t origActorBlock = 0;
    uint32_t origActorBlockRB = 0;
    int compCount = 0;
    struct CompState {
        uintptr_t comp = 0;
        uint32_t origCompBlock = 0;
        uint32_t origCompNonZero = 0;
        uint32_t origRBChans = 0;
    } comps[12];
};
bool EngineSuppressActorPawnCollision(uintptr_t actor, uintptr_t pawn, SavedActorCollision& outSaved);
void EngineRestoreActorPawnCollision(SavedActorCollision& saved);
bool EngineIsPawnInVehicleForm(uintptr_t pawn);
bool EngineSetActorPhysics(uintptr_t actor, uint8_t newPhysics);
bool EngineWakePawnVehicle(uintptr_t pawn);
bool EngineTriggerDestructibleGrab(uintptr_t pedestalActor, uintptr_t pawn, uintptr_t hitComp,
                                   const float pos[3], uintptr_t& outSpawned);

// weapons.cpp: the player's weapons for the VR weapon wheel
struct WeaponList {
    bool known = false;                // InvManager resolved for this pawn (distinguishes 0 weapons from unknown)
    int count = 0;
    int current = -1;                  // the one in hand, or -1
    wchar_t name[8][40] = {};
    uint8_t weaponType[8] = {};        // TnWeapon._WeaponType: 1 = Primary (blue), 2 = Heavy (yellow), 0 = unknown
};
void WeaponsUpdate(uintptr_t pawn);    // game thread, first person
int  BodyGunSide();                    // body.cpp: the hand the game holds the gun in (0 left, 1 right; 1 when unknown)
bool VRHandsSwapped();                 // vr.cpp: the controllers' roles are swapped (index 1 = the left controller, the gun hand)
bool BodyRightHandFree();
bool BodyWeaponMuzzleOffset(float outRightUpFwdM[3]);              // body.cpp: auto-aligned muzzle offset in hand frame
bool BodyWeaponAutoForegrip(float outFg[3]);                       // body.cpp: auto-computed foregrip position from gun muzzle/bounds
bool BodyWeaponMuzzleWorld(float outWorld[3]);
bool BodyWeaponMuzzleWorldTransform(float outPos[3], int outRot[3], float outAxes[9]);
bool BodyWeaponMuzzleInHand(float outHandLocal[3]);
void BodyWeaponAuditLog();
void BodySetPredictedMuzzleWorld(const float pos[3], const float axes[9]);
bool BodyIsManagedWeaponFX(uintptr_t psc);                     // body.cpp: exact live 3D world muzzle tip of posed gun
bool BodyExecutionAnimActive(uintptr_t pawn); // body.cpp: true while Grimlock/robot plays a native Grapple_Execution/Assassinate custom anim
bool BodyIsStrictExecutionAnim(uintptr_t pawn); // body.cpp: true ONLY on real Execution/Assassinate/Finisher anims (not door interacts)
void BodyTriggerSwordHitStop(float durationSec, float drag01 = 0.18f); // body.cpp: brief blade-bite hit-stop on Grimlock sword hit
float CameraHealthFraction();          // camera.cpp: player health / max health (0..1, 1.0 when unknown/full)
DWORD CameraLastDamageTick();          // camera.cpp: GetTickCount() when player last took damage
float CameraLastDamageFrac();          // camera.cpp: fraction of max health lost in last hit (0..1)
void VRDamageHaptic(float intensity);  // vr.cpp: crisp haptic jolt on both controllers when taking damage
void VRBuzz(int hand, float amplitude, float seconds);  // vr.cpp: controller haptic pulse
void VRHapticEx(int hand, float amplitude, float seconds, float frequency); // vr.cpp: high-priority pulse with frequency (Hz)
void VRHapticShot(const char* cls, bool heavyType, bool vehicle, bool turret); // vr.cpp: per-weapon recoil haptic
void VRHapticHit();                    // vr.cpp: crisp 320 Hz enemy hit confirmation click (deferred ~55 ms after hitscan shot)
void GrenadesUpdate(uintptr_t pawn);   // grenades.cpp: game thread, first person
void GrenadeGrab();                    // ... the left hand took one at the body
void GrenadeArm();                     // ... its trigger
void GrenadeRelease();                 // ... let go (armed: thrown)
bool GrenadeHeld();
bool GrenadeWantPress();               // ... the game's equipment button, once
bool VRTwoHanded();                    // vr.cpp: the left hand holds the right hand's gun too
bool VRRightEmpty();                   // vr.cpp: the wheel's "empty hand" (the gun put away), robot form
void VRClearRightEmpty();              // vr.cpp: exit empty-hand mode (e.g. player picked up a weapon)
int WeaponsInHandName(char* out, int n);   // weapons.cpp: the class in hand ("" none); a number that changes with it
unsigned WeaponsShotCount(bool* isHeavy = nullptr);   // weapons.cpp: increments when held gun consumes ammo (real shot fired)
bool WeaponsAnimActive();   // weapons.cpp: true during active shot/reload window (prevents FreezeGunShape from sampling mid-anim)
bool WeaponsReloading();    // weapons.cpp: true while active WeaponReloaded timer is running on held weapon
float BodyGunMorph();       // body.cpp: 1.0 while weapon mesh/unequip anim active in right hand, 0.0 when empty
bool CameraGrappleActive();                           // camera.cpp: true while grapple hook/tether is active
bool CameraGrappleAirborne();                         // camera.cpp: true during airborne ledge/swing grapple flight
int WeaponsVehicleFormName(char* out, int n);   // weapons.cpp: the vehicle form's name ("" robot); changes with it
// camera.cpp: the vehicle view (the seat, or the chase camera when that is in view) set by hand - vr.cpp's seat
// adjustment. v = forward, up, right (uu from the vehicle's origin, along the body's yaw).
bool CameraVehicleViewBegin(float v[3], int* chase, char* form, int n);   // false: not in vehicle form
void CameraVehicleViewSet(const float v[3]);
void CameraVehicleViewEnd(bool save);   // save: this form's own ([Vehicle.<form>] Seat / Chase), in use at once
bool CameraVehicleViewReset();          // this form's own seat and chase camera removed (the global ones again)
enum { kTechGeneric, kTechDrone, kTechMine, kTechBarrier, kTechSentry, kTechDesignator, kTechKinds };   // a T.E.C.H. item's look (the designator: vr.cpp's own)
int WeaponsEquipmentKind(int slot);       // slot 0 offensive / 1 defensive: its item's kind (kTech...)
bool WeaponsEquipmentId(int slot, char* out, int cap);   // exact ability class/archetype name for slot 0/1
unsigned WeaponsEquipmentSlots();         // bit 0 offensive, bit 1 defensive
bool WeaponsMainAbilityReady();           // true when primary character ability (RB) has enough resource / is off cooldown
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
void XInputInstallEngineGuards();      // xinput_proxy.cpp: keep UE3 Joysticks[0] on XInput user 0 and AllowJoystickInput enabled in VR
bool GfxStoreCall(const char* fn);    // gfx.cpp: a button function of the store movie (game thread)
bool GfxCloseStore();                  // gfx.cpp: the store menu's Close (game thread)
bool GfxStoreUpgradeView();            // gfx.cpp: the store shows a weapon's upgrade nodes (game thread)
bool GfxIsModalPromptDrawn();
bool GfxAutoConfirmModalActive();
void GfxNoteMeleePrompt();
bool GfxMeleePromptActive();
void* GfxMovieView(uintptr_t player);
bool GfxMovieNumber(void* view, const char* path, double& outVal);
bool GfxMovieBool(void* view, const char* path, bool& outVal);
bool GfxMovieText(void* view, const char* path, char* outBuf, int maxLen);
bool GfxMovieInvoke(void* view, const char* method);
bool GfxMovieSetBool(void* view, const char* path, bool val);
bool CameraIsL01BridgeLookAround();
bool CameraIsL01ControlConfirmContext();
bool GfxStoreBuyNode();                // gfx.cpp: buys the selected upgrade node if it can be bought (game thread)
DWORD VRMeleeAt();                      // vr.cpp: GetTickCount of the last melee punch (0: none yet)
void WeaponsGetList(WeaponList& out);  // any thread (empty when first person is not running)
void WeaponsSelect(int index);         // switch to a weapon of the list (the game's "next weapon" until it is in hand)
bool WeaponsWantPress();               // VR input: a "next weapon" press is wanted now (taken once)
float WeaponsBodyWeight();               // weapons.cpp: how much of the first-person body edits apply (0 vehicle .. 1 robot; fades in a transformation)
bool WeaponsTransforming();              // weapons.cpp: a transformation is playing
float WeaponsTransformProgress();        // weapons.cpp: 0..1 progress through active transformation (smoothly held at 1 during post-swap decay)
float WeaponsTransformEnvelope();        // weapons.cpp: 0..1 smooth active envelope (0.18 s tail after _IsActive ends -> zero pop)
bool WeaponsTransformToVehicle();        // weapons.cpp: true when transforming robot -> vehicle/T-Rex, false when returning to robot
float WeaponsTransformDuration();        // weapons.cpp: transformation duration in seconds
bool CameraLiveEyeWorld(float eyeW[3], float fwdW[3]); // camera.cpp: current VR stereo eye midpoint & forward dir in world UU
bool CameraTransform3POutside();         // camera.cpp: true when transformation 3P pull-back is outside the character's head
bool CameraVehicleChase();               // camera.cpp: true when vehicle / T-Rex is currently in 3P chase view
bool CameraVehicleSeatNow(float rel[3]);  // camera.cpp: the driver's seat in use, from the pawn (world axes, uu)
bool BodyVehicleSeatShift(float out[3]);  // body.cpp: the seat's move with the vehicle's tilt (world axes, uu)
bool BodyVehicleSeatDefault(float v[3]);  // body.cpp: this vehicle's own seat when the ini has none (forward up right)
bool WeaponsVehicleForm();               // weapons.cpp: vehicle form in first person (excludes Grimlock T-Rex)
bool WeaponsTRexForm();                  // weapons.cpp: Grimlock T-Rex dino form (1st-person dino VR)
bool WeaponsSwordDuel();                 // weapons.cpp: L09 final Optimus vs Megatron sword duel (both sides)
bool VRDuelBlocking();                   // vr.cpp: actively holding LT sword block in the L09 final duel
bool WeaponsNitro();                     // weapons.cpp: the car's nitro is on (TnCarForm._Boosting; true if not known; never a flyer/tank)
bool WeaponsFlyingForm();                // weapons.cpp: the vehicle form flies (TnPlaneForm: jets, the Vortex helicopter)
bool WeaponsHeliForm();                  // weapons.cpp: helicopter flight (Vortex)
bool WeaponsJetForm();                   // weapons.cpp: fixed-wing jet flight (Starscream, Jetfire)
bool WeaponsTankForm();                  // weapons.cpp: the vehicle form is a tank/siege tank (aim/steer follows right hand)
bool WeaponsTurretIsShipTurret(uintptr_t pawn); // weapons.cpp: true on transport/ship turrets (stick LB/RB steering)
bool WeaponsTurretIsLocked(uintptr_t pawn);     // weapons.cpp: true on cutscene-locked turrets (no dismount)
extern volatile int g_dbgVrik3P;         // camera.cpp / body.cpp: debug external 3rd-person orbit while keeping 1st-person VRIK live (0 = off, 1 = rear-right, 2 = front-left)
bool WeaponsMountedTurret(uintptr_t pawn); // weapons.cpp: the gun in hand is a fixed turret's (the turret turns with the pawn)
bool WeaponsTurretMounting(uintptr_t pawn);
bool WeaponsTurretReady(uintptr_t pawn);
bool WeaponsTurretEntering(uintptr_t pawn);
bool WeaponsTurretAim(uintptr_t pawn, int& pitch, int& yaw); // weapons.cpp: where the mounted turret points
bool WeaponsTurretSeat(uintptr_t pawn, float outEyePos[3], int& outPitch, int& outYaw);
bool WeaponsTurretMuzzle(uintptr_t pawn, float out[3]);      // weapons.cpp: the mounted turret's barrel tips (their middle)
bool WeaponsIsTurretPart(uintptr_t pawn, uintptr_t actor);   // weapons.cpp: the actor is the mounted turret or its gun
// camera.cpp: the look input that turns a mounted turret towards the aim (xinput_proxy.cpp passes it on); 0 = not on one
extern volatile float g_turretStickX, g_turretStickY;
bool WeaponsRobotForm();               // first person in robot form (TnPawn._CurrentForm)
void VRDebugWheel(int hand, int hot);  // vr.cpp, debug "wheel <hand> <slot>" (hand -1 = choose and close)
// pull.cpp: pickups pulled from a distance with a free hand (point, squeeze the grip)
void PullDebugMove(float x, float y, float z, uintptr_t face);   // debug: the player onto the floor at x y z (next PullUpdate), facing face
bool ActorsReady(uintptr_t pawn);
bool ActorAlive(uintptr_t a);
bool ActorPos(uintptr_t a, float out[3]);
void ForEachActor(bool (*fn)(uintptr_t actor, void* ctx), void* ctx);
bool HandWorldPose(uintptr_t pawn, int h, float pos[3], float fwd[3]);
bool WorldLineClear(uintptr_t source, const float a[3], const float b[3], bool pawns = false);
bool WorldLineHit(uintptr_t source, const float a[3], const float b[3], float hit[3], uintptr_t* actor, unsigned flags = 0x2287u);
bool WorldWallHit(uintptr_t source, const float a[3], const float b[3], float* t, uintptr_t* actor = nullptr);
bool ActorMoveTo(uintptr_t a, const float p[3]);
bool ActorMoveChecked(uintptr_t a, const float p[3]);
bool VRDesignatorOn();
void CameraFaceYaw(int yaw);           // debug: turn the first-person body to this yaw (rotator units)
float CameraBodyYawDeg();
bool CameraSceneOn();
bool CameraSceneShooting();
bool CameraSceneHandsOn();
bool CameraLeverViewActive();
bool CameraSceneFreeWalk();
void CameraNotifyDashButton(bool pressed);
bool CameraInCutscene();
bool CameraTurretGlideOutside();
bool CameraRawHandVel(int hand, float linVelBodyM[3], float angVelBody[3]);
bool CameraPawnHorizVel(float velXY[2]);
bool CameraCutsceneGlideOutside();      // true during post-cutscene fly-in while camera is still outside character's head (keep head intact!)
float CameraCutsceneGlideBodyWeight();  // 0 while outside head, smoothly ramps 0 -> 1 over 0.24 s upon entering visor
bool CameraSpecialMove();               // a special move (a stealth kill) plays: the eyes on the animated head, the arms the game's
bool BodyBoneYawDelta(bool puppet, float* d);
bool CameraCinematic();
void CameraAskSceneSkip();
bool CameraCutsceneSkipBlocked();              // the scene skip asked: the playing scenes made skippable (ForceSkipScenes)
bool CameraCutsceneStatus(char* pkgOut, int n, int& modeOut);   // mode: 0=Auto, 1=Force 1P, 2=Force 3P
int  CameraCycleCutsceneMode();                                 // cycles current/last cutscene package override & saves to ini
uintptr_t PullWorld();                 // pull.cpp: current GWorld pointer (0 if unavailable)
void PullUpdate(uintptr_t pawn);       // game thread, each camera update (0: no first-person pawn)
bool PullEnsureLevelArrays(uintptr_t anyLevelActor); // pull.cpp: init GWorld->Levels->Actors for flatscreen/client scans
void PullApplyRemoteProps();           // pull.cpp: apply replicated MP VR pickup / PhysX prop states
bool PullGrab(int hand);               // VR input: a new squeeze of the hand's grip - true when it pulls something
bool PullHoldingProp(int hand);        // true while hand is physically holding a map prop / debris / NPC
uintptr_t PullHeldActor(int hand);       // currently held prop actor for hand (0 if none)
bool PullCanGrabProp(int hand);        // true when free hand is right next to a physically grabbable map prop
bool PullWantInteract();
bool PullActive();
bool PullHeldHandPose(int hand, float outSurfNWorld[3], float outCurl[4], float& outPalmPadUU);
enum VRGrabHintKind {
    kHintNone = 0,
    kHintBreakRip = 1,   // Breakable destructible wall/cover -> Grip & pull to rip chunk off
    kHintGrabProp = 2,   // Loose chunk / explosive canister / prop -> Grip to pick up
    kHintGrabEnemy = 3,  // Live enemy or corpse part -> Grip to grab part
    kHintClimb = 4       // Solid climbable wall/ledge -> Grip to climb
};
struct VRGrabHint {
    bool active = false;
    int kind = 0;
    float posLocal[3] = {};
    float normLocal[3] = {};
    float radiusM = 0.05f;
};
bool PullHoverHintWorld(int hand, int& outKind, float outPosW[3], float outNormW[3], float& outRadUU);
void VRSetGrabHint(int hand, const VRGrabHint& h);
void PlantResetSites(bool forceIfActive = false);
bool PullMeleeCooldown(int hand, float& progress01, bool& earlySwing);
void PullBodyShoveProps(uintptr_t pawn, const float pawnLoc[3], const float pawnVel[3], float radiusUU, float massScale);
void PullLaunchArmorChunk(uintptr_t actor, uintptr_t bossPawn, const float pos[3], const float vel[3], const float angVel[3], bool publishNet = true);
bool PullIsActorHeldLiveEnemy(uintptr_t actor);
// Boneworks / Bonelab physical locomotion cross-module bridges (vr.cpp <-> camera.cpp <-> body.cpp)
float VRBonelabSprint01();
float VRGripValue(int hand);
bool  VRCombatSlow();
bool  VRGrimlockBlocking();
bool  VRClimbGripHeld(int hand);
void  VRGetLeftStick(float& x, float& y);
bool  VRIsRightAimingADS();
float CameraLegTuck01();
float CameraLandDipUU();
float CameraCylCenterDeltaUU();
bool  CameraClimbHandActive(int hand);
bool  CameraIsClimbing();
bool  CameraTightWallActive();
void  CameraSyncRemotePawnState(uintptr_t remotePawn, bool wantTightCol, bool climbing, bool inVehicle, const float remoteLoc[3]);
void  CameraPruneRemotePawnStates();
void  CameraDebugPhysLoc(const char* arg);
bool WorldWallSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                    float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor = nullptr);
bool WorldHandSweep(uintptr_t source, const float a[3], const float b[3], float halfExtent,
                    float hitPos[3], float hitNormal[3], float* hitTime, uintptr_t* actor = nullptr);
void PlantNoteActor(uintptr_t actor);
void LeverNoteActor(uintptr_t actor);
void FuseNoteActor(uintptr_t actor);
bool  VRPhysPropGrip(int hand);         // vr.cpp: free-hand grip eligible for physical map prop grabbing
bool  VRAnyGripHeld(int hand);          // vr.cpp: raw physical grip held on hand 0/1 (for holding pulled pickups)
bool  BodyVanillaMeleeAttack(float& outDamage, uintptr_t& outDamageType, float& outMomentum);
void PlantUpdate(uintptr_t pawn);       // plant.cpp: game thread, each camera update
bool PlantBusy();                       // plant.cpp: true while holding or actively planting a det-pack (blocks wall climb)
void DesignatorUpdate(uintptr_t pawn); // designator.cpp: game thread, each camera update (the artillery ability by hand)
void VRSetDesignator(bool has, bool ready, bool active);   // vr.cpp: the player's artillery ability - there, ready, on
bool VRDesignatorTip(float local[3]);  // vr.cpp: the designator in the hand, its ability on: the beam's start (headset local, m)
bool PlantBlocksUse();                 // a det-pack spot is near: no plain grip-use
void VRSetPlantSite(bool on, const float local[3]);   // vr.cpp: the det-pack spot (headset local space, metres)
bool VRPlantPlaced();                  // vr.cpp: the det-pack reached its spot (once)
bool CameraWorldToVR(const float w[3], float local[3]);   // camera.cpp: a world point in the headset's local space
bool CameraWorldDirToVR(const float wDir[3], float localDir[3]);   // camera.cpp: world unit direction -> headset local space
bool CameraVRToWorld(const float local[3], float w[3], bool point = true);   // camera.cpp: the other way (point = false: a direction)
bool BodyWristWatchFrame(int physHand, float axisW[3], float normW[3]);    // body.cpp: exact robot forearm axis & dorsal cuff normal
float BodyWristSurfaceOffsetMeters(int physHand);    // body.cpp: auto-fitted forearm dorsal surface offset + clearance (m)
bool VRPlantBomb(float at[3], float fwd[3], float up[3], int* hand);   // vr.cpp: where the det-pack is (local space), held by hand (-1: floating)
void VRSetPlantBomb(float radius, bool gameMesh);   // vr.cpp: the det-pack's size (m) and whether the game's own mesh is drawn
bool CameraHeldPair();                 // camera.cpp: a menu paused the game, its frozen world drawn in stereo ([VR] MenuInWorld)
void MenuPointer(float uFull, float vFull, bool pressed, float wheelDelta, bool active);
bool GfxMenuPointerHover();
bool GfxIsCustomCharMovieDrawn();
void* GfxCustomCharView();
void GfxBeginFrame();
void CameraQueuePanoCap(const char* prefix, bool hasPos, float x, float y, float z, float yawDeg);
bool CameraLiveMenuRoomActive();
bool CameraIsLobbyOrCustomMap();
bool CameraIsMenuMap();
bool CameraPawnIsProne();
float CameraSceneArmBlend();
void VRStartPanoCap(const char* prefix);
void HudEnsureResetHook(void* dev9);
bool VRPanoCapHideOverlay();
bool CameraStoreScreen(float w[3]);    // camera.cpp: where the store's screen stands in that world (Unreal units)
bool StoreInUseAt(float loc[3], int& yaw);   // pull.cpp: the store in use - its place (Unreal units) and its turn (65536 = 360 deg)
bool CameraGrappleTarget(float local[3], uintptr_t& move);
bool CameraGrappleTargetEx(float local[3], uintptr_t& move, bool& isLedge, bool& isPull);
void LeverUpdate(uintptr_t pawn);      // lever.cpp: game thread, each camera update
void FuseUpdate(uintptr_t pawn);      // fuse.cpp: reads the native Use candidate on the game thread
bool WeaponsHoldingFuse();
uintptr_t WeaponsHolsteredWeapon();             // weapons.cpp: true when player natively holds TnWeaponFuse
bool FuseNearby();
bool FuseHolding();
bool FuseInput(bool eligible, const bool fresh[2], const bool down[2], const VRHandPose& head,
               const VRHandPose hands[2], bool& use, int& feedbackHand);
bool FuseVisual(int& heldHand, float socket[3]);
void VRSetLever(uintptr_t lever, const float a[3], const float b[3], bool bar, int state);   // vr.cpp: the lever's crossbar (its ends; headset local space, metres); state: 2 the game's pull is on, 1 the game taking it, 0 one the hand may take
uintptr_t VRLeverGrabRequest();       // vr.cpp: actor selected by a currently held grip
bool LeverUseReady(uintptr_t actor);  // lever.cpp: native Use accepts the selected lever
bool VRLeverHand(uintptr_t lever, int& hand);   // vr.cpp: the hand holding that lever (a grip squeezed at it)
bool LeverHandPose(int hand, float world[3], float axes[3][3]);
bool LeverInteractionActive();
bool LeverNearPlayer();        // lever.cpp: true whenever a usable lever is within hand-reach of the player (blocks climb hijack)
bool LeverIconNearPlayer();    // lever.cpp: true whenever a usable lever is within 6.5 m (for GRIP icon swap)
bool LeverPromptHideActive();  // lever.cpp: true while pulling or near a lever without another useable interact
bool LeverWantsPush();
float LeverHeldProgress();             // lever.cpp: the held lever's travel (0..1), -1 when none is held
float LeverNativeProgress();           // lever.cpp: raw native pull progress (0..1), -1 when inactive
float LeverHeldStrain();               // lever.cpp: the held lever's way behind the hand (travel, + the hand ahead)
void VRSetTurret(bool on, float seatYaw, float seatPitch, int tp, int ty);   // vr.cpp: on a turret (seat: headset local yaw + = left, pitch; radians; the turret's aim UU)
void VRTurretAddBodyYawTurn(float turnUU);                                   // vr.cpp: rotate mounted turret aim along with right-stick turn
bool VRFloorCalibration(float& standingEyeM, float& stageBiasM);             // vr.cpp: real standing eye height above physical floor & STAGE->LOCAL vertical bias (m)
void CameraSnapFloorScale();                                                 // camera.cpp: snap floor probe & world scale immediately on calibration/character change
float VRCrouchStickAxis();                                                   // vr.cpp: Boneworks/Bonelab right-stick vertical crouch input (-1 down .. +1 up)
bool VRTurretGripAim(int& pitch, int& yaw);   // vr.cpp: the aim the held turret handles give (UU), false while none is held   // vr.cpp: the held lever (headset local space, metres)
bool PlantWantInteract();              // a det-pack was put on its spot: hold the interact button (X)               // a pulled pickup arrived: hold the interact button (X)
bool PullMarkWorld(float centre[3], float& radius);   // the pickup a squeeze would pull (world, Unreal units)
void PullDebug(int what);
void VRDebugCalib(int confirm, int left);   // vr.cpp, debug: the grip adjustment (Menu + B / A, 3: Y)
void VRDebugTPose(int action);              // vr.cpp, debug: 1 = open T-Pose body calib, 2 = capture now, 0 = cancel
void VRDebugWrist(const char* args);        // vr.cpp, debug "wrist preview [slot] | off | log [0|1]"
bool StoreInUse();                     // pull.cpp: the player is at a Teletraan-1 store (its menu)              // debug "pull <n>"
void VRSetPullMark(bool on, const float local[3], float radiusM);   // vr.cpp: the dot on that pickup (LOCAL space)       // vr.cpp, debug "settings <1|0>": open / close the VR settings menu

bool VRVehicleBoostSteering(); // true while vehicle boost steering is active
bool VRGrappleHandOffset(int hand, float offset[3]); // local tracking-space visual offset for grapple tension
bool VRGrappleHandFeedback(int hand, float offset[3], float cableDirXR[3], float& alignWeight);
float VRGrappleTension01();
bool VRSniperScopeActive(); // the sniper rifle in hand, LT held (gameplay)
enum { kSndReveal, kSndTake, kSndArm, kSndDisarm, kSndBeep, kSndThrow, kSndPop, kSndBack, kSndMeleeReady, kSndWristHover, kSndWristActivate,
       kSndGrappleFire, kSndGrappleLatch, kSndGrappleRatchet, kSndGrappleSnap,
       kSndLandHeavy, kSndReloadClick, kSndBladeClash, kSndCount };
void VRSound(int kind);     // sound.cpp: one of the mod's short sounds (played by a thread of its own; [Input] TechSound)
bool VRNativeScope();
void VRDebugScopeAnyWeapon(bool on);
bool VRScopeHidesGun();   // the lens shows and ScopeHideGun: the gun's model is shrunk away (body.cpp)   // debug: the sniper's LT lens with any gun       // ... with Scope=0: the game's scope picture drawn on the weapon-directed layer

// Active OpenXR controller hardware family (detected via xrGetCurrentInteractionProfile + systemName).
enum VRControllerKind {
    kVRCtrlQuest = 0, // Meta/Oculus Quest & Touch (A/B right, X/Y left, sticks)
    kVRCtrlIndex,     // Valve Index Knuckles (A/B on BOTH hands, squeeze, sticks)
    kVRCtrlVive,      // HTC Vive Wands (trackpads, menu, grip)
    kVRCtrlPico,      // Pico Neo / Pico 4 (Touch-like layout, circle Menu button)
    kVRCtrlWmr,       // Windows Mixed Reality (thumbstick + trackpad + menu)
    kVRCtrlCount
};
VRControllerKind VRControllerType();
const char*      VRControllerTypeName(VRControllerKind k);
void             VRSetDebugControllerType(int k); // <0 = auto (OpenXR), 0..kVRCtrlCount-1 = forced override

// Shared lightweight helpers & engine queries
inline bool StrContainsCI(const char* hay, const char* needle)
{
    if (!needle || !*needle) return true;
    if (!hay) return false;
    for (const char* p = hay; *p; ++p) {
        const char* a = p;
        const char* b = needle;
        while (*a && *b) {
            unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
            if (ca >= 'A' && ca <= 'Z') ca += 32;
            if (cb >= 'A' && cb <= 'Z') cb += 32;
            if (ca != cb) break;
            ++a; ++b;
        }
        if (!*b) return true;
    }
    return false;
}

inline bool WriteMemSafe(uintptr_t addr, const void* src, size_t n)
{
    if (addr < 0x10000u || !src || n == 0) return false;
    __try { memcpy((void*)addr, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline std::wstring Utf8ToWide(const char* s)
{
    if (!s || !*s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring out((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &out[0], n);
    return out;
}

bool EngineInExe(uintptr_t addr);
bool EngineRefSkeleton(uintptr_t skelMesh, uintptr_t& outRef, uint32_t& outCount);
bool EngineIsKnownTfocExe(uintptr_t* outBase = nullptr);

// Lightweight QPC per-phase frame-time profiler (zero cost when inactive; toggled via debug `perflog <sec> [csv]`)
enum PerfPhase {
    kPerfView = 0, kPerfWeapons, kPerfPullGren, kPerfUi, kPerfGfx,
    kPerfBody, kPerfEye0, kPerfEye1, kPerfXrWait, kPerfXrEnd, kPerfCount
};
extern volatile long g_perfActive;
void PerfAddUs(PerfPhase phase, double us);
void PerfEndFrame();
struct PerfScope {
    PerfPhase phase;
    LARGE_INTEGER t0;
    bool on;
    explicit PerfScope(PerfPhase p) : phase(p), on(g_perfActive != 0) {
        if (on) QueryPerformanceCounter(&t0);
    }
    ~PerfScope() {
        if (!on) return;
        LARGE_INTEGER t1, fq;
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&fq);
        if (fq.QuadPart) PerfAddUs(phase, (t1.QuadPart - t0.QuadPart) * 1e6 / (double)fq.QuadPart);
    }
};
