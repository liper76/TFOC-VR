# TFOC-VR handoff notes

## ACTIVE HANDOFF — Overnight Bugfix, Regression Review & Autonomous Verification, 2026-11-27 (01:42 MSK)

> **2026-11-27 07:30, Claude**: Grimlock / Bruticus gameplay and throw physics pass done and pushed (MockXR only),
> see the last bullet of section 0. Gesture abilities are dropped (user request); the B tap stays.
>
> **2026-11-27 04:10, Claude**: tasks 1-6, 8 and the exit crash done and pushed (MockXR only); task 7 hardened and
> logged on the client, cause unconfirmed (needs a real 2-PC match). Waiting for the headset test.
>
> **HANDOFF STATUS (old)**: Paused at user's request (`"Стой. Пропиши все задачи в handoff. Я временно передам задачу другой нейросети."`). All background subagents have been stopped cleanly; no game/bridge processes are running; no uncompiled edits are sitting in `_vrmod\src\` relative to the `00:58:08` build below.

### 0. Status (Claude, 2026-11-27; MockXR only, nothing seen in the headset yet)
- **Task 1 done** (`7ef9f04`): `RefreshSkelAttachments` syncs a part to the root only when its `ParentAnimComponent` is the
  root and it has `bTransformFromAnimParent` - the sword and shield are back on their sockets (MockXR L08b: sword in
  the right hand, shield on the left arm, idle and blocking).
- **Task 3 done** (`7ef9f04`): `SolveVRArm`, the `ArmsIK` calls and `SizeLimbs` are the 2026-11-26 23:07 version again.
- **Task 2 done** (`3e81d13`): the empty-hand gun block no longer fights the Grimlock block over the sword every frame;
  `IsThrowableCanisterActor` / `IsExplosiveGrabCanister` cached per actor and class. MockXR perflog 30 s: avg 11.96 ms,
  pull_gren max 3.15 ms. Fight check 04:08 (L08b `Checkpoint_8067` "G18 - Bug Royale Round 2", god 1, insecticons
  attacking, sword swings): perflog 60 s avg 15.85 ms, p99 19.7, pull_gren avg 1.68 / max 5.77 ms, no "slow mod step";
  pause -> unpause (the user's 201 ms spike came right after a menu) then 20 s: none either. The ~225 ms hitch every
  ~7 s is MockXR's BMP dump. (The user's spikes repeated every ~2 s; worth a look in the next headset log.)
- **Task 4 done** (this commit): `ApplyBruticusFlamethrowerBarrel` (body.cpp, after `SizeLimbs` in `RunRobotVRIK`, both
  the compose and the live-draw refresh). The barrel bones (88 collar, 86 nozzle and everything under them) are turned
  rigidly about the wrist from the forearm's direction onto the right controller's aim (`g_brutRightCtrlRot`, the raw
  aim taken in `ArmsIK`; bend capped at 100 deg) and moved forward off the wrist by `kBrutBarrelAdvance` 20 +
  `kBrutBarrelAdvanceBent` 12 x sin(bend) bind uu x the forearm's length scale, blended in by the flamethrower morph
  (empty hand = fist, untouched). The fire FX already followed the aim (`AlignBruticusFlamethrowerFX`, after it now).
  The bone listing under the right elbow is logged once per mesh ("forearm bone"). MockXR L04c checkpoint 3023,
  vrik3p 2: the nozzle ring turns with aim pitch 50 and yaw 40; the advance (how far onto the controller) is for the
  headset to judge.
- **Task 5 done**: most of it was already in the 00:58 build (`BodyVehicleSeatDefault` gave every flying form 170 / 100,
  camera.cpp skips the shared `[Vehicle.TnPlaneForm] Seat` >= 380 for anyone but Vortex). Added: Swoop's pterodactyl
  (mesh or character `Swoop` / `Ptero`) gets no own seat (the `[VR]` VehicleEyeForward / VehicleEyeHeight); the
  helicopter by mesh `Vortex` / `Heli`; the last skeleton read is used only while it is this vehicle's mesh (before,
  the character decides), and a log line names the choice ("body: the vehicle's own seat: ..."). MockXR
  `L09_FinalFight_BASE_m`, `checkpoint Jetfire` (tag "04 - Jetfire"): `VH_Jetfire_SKEL` -> the jet canopy, `state`
  shows the eyes 170 forward / 100 up. (Final Fight checkpoints: `checkpoint list`; a playable jet is only there.)
- **Task 6 done** (`7367ad1`): two causes. (1) `AWorldInfo::ServerTravel` (exe+0x80BD30 -> inner exe+0x7840F0)
  returns at once while `GameInfo.bHasNetworkError` is set (test at exe+0x78436B, GameInfo+0x1D0 mask 0x2000000);
  offline Demonware sets it a few seconds into every listen match, so the host's switch AND boss mode's next-round
  auto-travel did nothing. `EngineServerTravel` clears it first (logged). (2) "Host" pressed during a live listen match
  ran the old restart path (back to the menu): `NetUiHost` now applies the new mode/map in place through
  `NetUiUpdateServer` when `InListenMpMap()` (net mode 2 and the PC in an `MP_` map). Not from `UI_Lobby_m` (the
  post-match lobby is net mode 2 too; a ServerTravel from there left no PC and no map) - there the old path stays.
  MockXR: BRUT Desolation -> TDM Array in place, TDM Array -> BRUT Convoy (Bruticus spawned), boss timeout -> next
  round. The lobby case is guarded by logic only (it needs a full 6-minute match to reach).
- **Task 8 done** (`c62353b`): `TnJumpPad.HandleTouch` does store `_JumpPadTargetLocation` / `_JumpPadTime` on
  Bruticus, but the launch goes through `TnAcrobaticsManager.Jump`, which refuses him (CanJump false). The host's
  `BossJumpPadLaunch` consumes the time and, from PHYS_Walking, launches the boss pawn on a ballistic arc to the
  target (aim Z + half height - 100, the world's gravity x GravityScale, speed cap 20000). MockXR: two Desolation pads,
  host only - a remote boss player's client is corrected by the server (jitter possible, untested).
- **Task 7 partly** (`c62353b`): clients had nothing re-applying the host's visibility fix. `BossModeClientTick`
  (network clients, once a second while the host's boss packet says a boss match is on) runs `EnsureBruticusVisible`
  on the Bruticus pawn (only a real Bruticus pawn: the boss player's normal pawn found by name hash is only logged -
  the fix clears every component's hidden flag and would show a normal transformer's vehicle form) and logs once per
  pawn what robot mesh it has ("boss: client sees the boss pawn ..."). The cause of the invisibility is not found:
  a client cannot be run in MockXR. If it happens again, that client's log line says whether the mesh was there.
- **Task 9**: exit crash `C0000005 at TFOC.exe+74ED93` (`a21e5e4`): closing the game while the pause menu is open.
  The menu's unpause runs in the exit teardown after the viewport client is detached; its native (exe+0x737B90) calls
  TnGameViewportClient's pause-effect end (exe+0x74ED90, `PauseMaterialEffect` / `PauseEffectActive`) through
  `PC.Player.ViewportClient == NULL` with no check (this = 0x10 -> reads 0x148). `DebugInstallExitGuards` (debug.cpp,
  from InitThread after CameraStart) hooks it and skips the call with no viewport client. MockXR: pause + WM_CLOSE
  hit the guard ("exit: the pause menu's unpause found no viewport client"), the game ended with code 0 and no
  exception; a normal pause / unpause still works. The second exception in the user's log (EIP 0) followed from the first.
  Review of every diff since 00:58 done: one fix in it (the Task 7 name-hash match, above).

- **Grimlock / Bruticus gameplay + throw physics pass** (2026-11-27 07:30; MockXR only). The user dropped gesture
  abilities (B tap stays) and asked for Grimlock / Bruticus polish and a throw physics recheck. All in pull.cpp:
  - Kick gate: the impact side wanted 5500 ms between kicks in MP, Grimlock's input cooldown is 4500 - a kick the HUD
    showed as ready was dropped. Now the same per-character cooldown as vr.cpp minus 400 ms.
  - `EndThrown`: every way a thrown entry ends (6.5 s timeout, slot eviction, settle) lands a live NPC properly
    (PHYS_Falling, zero velocity, upright) and gives an RB its gravity factor 1.0 back. Before, the timeout and the
    eviction left the NPC in PHYS_None (frozen mid-air) and the RB at 1.35g. A thrown NPC that died is let go (ragdoll).
  - Thrown-NPC impact damage follows the release speed (`ThrownObj::launchSpd`; fall speed counts up to +150 uu/s):
    opening the hand on a grabbed insecticon without throwing hit the floor at ~1100 uu/s for the full 450 (one-shot a
    345 HP insecticon). Now a drop does nothing; a real throw still slams for 450 (Grimlock) / 2500 (Bruticus).
  - "Other hand smashed HELD enemy" needs the other hand itself moving into the enemy (closing speed > 0, own speed
    > 1.2 m/s): a throw wind-up swinging the held enemy past the still sword hand counted as a punch (rel 4.5-5.3 m/s).
  - Grimlock damage: thrown objects / pickups scale with impact speed (0.13 x uu/s, 110-420) instead of a flat 110; the
    sword on enemies is 165 + up to 170 by swing speed (1.8 -> 4.0 m/s); destructibles unchanged.
  - Pickup throws solve with the pickup's own flight gravity (`PickupFlightGravity`: Bruticus 1.35g, Grimlock 1.65g,
    others <= 1.45g) instead of 1.35g for all, so the 28% ballistic target blend aims where the pickup really lands.
  - Rip catch logs when its 500 ms window catches nothing. The L08b G9 ExSmPods take the 2500 but never fracture or
    spawn chunks (`ReplicatedPieceStates` stays 0) - nothing to catch there, not a mod bug.
  - MockXR: L08b `Checkpoint_6152` (Bug Royale): sword 4.9 m/s -> dmg 335; left grab + throw at 6.5 m/s -> |v| 3400,
    16-17 m flight, slam 450; drop -> no damage, the NPC walks again; kick fires, a press 2.7 s later is refused by the
    4.5 s cooldown, the next fires (2 targets each). L04c `Checkpoint_3023` Bruticus: remote pull (1419 uu) -> caught ->
    thrown at 4079 uu/s, slam kills; drop -> 150/150 HP, walks. Scripts: `/c/tmp_vr/grabthrow.sh <hand> [m/s]` (`GY=`
    grab height), `grabdrop.sh`, `swing.sh`. The throw uses the OpenXR controller velocity: a MockXR throw without
    `vel_<hand>` lines gives |v| = 0 (a drop), that is the test tool, not the mod.

- **Grimlock sword impale + giants' grab in the fist** (2026-11-27 10:30; MockXR only). The user asked for a sword
  impale and for grabbed enemies to lie in the fist like the original game's grab, not be caught from the air next to them.
  - Blade axis (body.cpp): `RB_Grimlock_SKEL` has no bones under `R_Weapon01_Wpn_XW` - the whole sword is skinned to
    that bone, so the blade runs along one of its own axes (Z: 0.26 0.20 0.94 in the controller frame, logged as
    "Grimlock sword bone axes ... -> the blade along Z"). pull.cpp's thrust / impale use it instead of the aim.
  - Impale (pull.cpp `SwordImpale`): a thrust within ~39 deg of the blade into a small live enemy (bounds <= 1.70 ws,
    max HP <= 1500, single player, more than 0.20 ws out along the blade, a stab that would not kill) skewers it; it plays
    `Grapple_Held_Loop` and rides the blade until flung off (fast swing across), pulled out (hand drawn back), slammed
    into floor / wall, taken by the left hand, killed, or after 6 s. Log "Grimlock sword thrust ... -> IMPALED".
  - Grab: a giant's fist closes around the enemy's torso bone (`PickGripBone`: chest > spine / lumbar > hips > neck /
    head; robo / cloud / weapon / gun / IK / cam / socket / root / fx / jet / wing skipped), the victim plays
    `Grapple_Grab_Victim` (1.07 s) -> `Grapple_Held_Loop`, is turned upright facing the player, and the held update
    re-solves the actor location from that bone's animated pose every frame (it blends in over 140 ms).
  - No remote pull of live enemies (`allowRemoteNpc = false`); debris chunks still come to a pointing Bruticus hand.
  - Touch test (`NearestSkelBoneDist`): every body bone is a capsule from its parent joint (`EngineSkelBoneParent`,
    FMeshBone +0x28) to its own; thickness 0.20 x size round the core (spine / chest / hips / neck / head), 0.065 x size
    round limbs (size = bounds radius, capped at 1 ws); decorative tips (`*Robo*`, `*_XT`) and helper bones are not
    body. A grip counts when the fingertips or palm are within a fist (Grimlock 0.10 ws, Bruticus 0.08) of that surface;
    a limb counts only with the torso bone within 0.55 ws (Bruticus 0.45) of the palm, so a passing foot does not yank
    the whole enemy into the fist. Before: a point-to-joint test with a flat reach - Grimlock took an Insecticon by the
    air 0.26 ws off its horn tip, Bruticus a soldier 0.28 ws off his gun.
  - Log per grip: "pull: <hand> grip at enemy ...: body surface X ws off at bone 'B' (axis F fwd R right U up from the
    palm; ...) -> touch / miss (air) / miss (a limb far from the body)"; "(walked into the fist)" for a touch in the
    200 ms after the grip press; "grip closed on nothing" names the nearest enemy and where it is.
  - MockXR: L08b `Checkpoint_6152` Grimlock: thorax touch at -0.04 / 0.09 ws -> grabbed by `C_Spine02_Thoracic01_XB`
    (moves 0.24-0.29 ws into the fist); misses at 0.15 (knee), 0.33, 0.47, 0.52, 0.89 ws. L04c `Checkpoint_3023`
    Bruticus: neck touch 0.00 -> grabbed by `C_Spine02_Lumbar02_XB` (0.14 ws); misses at 0.14 (head), 0.19 (hand).
    Screens (gitignored): `_vrmod/screens/impale_v1.png`, `grab_held.png`, `bruticus_grab_held.png`.
  - Test scripts in `_vrmod/tools` (how-to: the `tfoc-test` skill, `_vrmod/skills/tfoc-test`): `grabat.sh <hand> x y z [hold]` (head-relative pose, grip, lift, release),
    `grabloop.sh` / `grabseek.sh <hand> <enemy> [tries]` (read `near`, step closer, grip; grabseek moves the hand by the
    log's axis after a miss; `OX/OY/OZ` offset it for air tests), `stabnear.sh`, `thrust.sh`. `near` distances are 3D
    in uu / `[VR] WorldScale` (200) - for Bruticus uu / 660; the camera's ws is 436 (Grimlock) / 897 (Bruticus). Eyes:
    Grimlock 45 fwd 335 up, Bruticus 85 fwd 520 up. Pitfalls: a wrong `switchlevel` name drops to the front end and
    the next `switchlevel` from there crashes the engine (restart instead); `console playersonly` does nothing here.
- **Throw aim review** (2026-11-27, analysis; the proposal is done, see "Throw aim assist" below). Model:
  `_vrmod/tools/throwsim.py` (`--mc` hit rates, `--mode off|old|new|splash`) mirrors `ComputeThrowVel` + the thrown-NPC
  flight; the flight matches old MockXR logs to 0.1% (6A21F000: launch 3242 uu/s at 29 deg -> slam 1.417 s later at
  2850 uu/s, model 2850). In player units (ws): Grimlock out speed 1.28x hand, cap at 6.1 m/s of hand, gravity
  3.0 m/s^2; Bruticus 0.98x, cap 5.9 m/s, 1.5 m/s^2. Good: XR velocity, 85 ms pre-release window, no homing.
  Weak: (1) the assist block runs only when the throw is within 26 deg of the gaze and the ballistic part within
  20 deg of the target, so an arced throw (needed past ~5 ws) gets no help at all - Grimlock now hits like real-life
  physics (model, VR scatter +-15% speed / 5 deg: 91 / 61 / 37 / 19% at 3 / 5 / 8 / 12 ws); (2) the assist corrects
  direction only, depth comes from the hand speed (range ~ v^2: 10% speed = 20% range); (3) Bruticus' soldiers are
  0.46 ws, so +-2 deg sideways at 8 ws (49 / 21 / 10 / 5%), and a ground landing beside them does nothing
  (`BruticusApplySmash` only on a body hit). Proposed (not done): gate the assist by the horizontal angle only, blend
  the speed 50% towards the arc that lands on the locked target (within 0.6-1.6x) -> Grimlock 99 / 97 / 84 / 60%; plus
  a ground-landing splash (Bruticus 1.0 ws, Grimlock 0.45) -> Bruticus 98 / 95 / 81 / 61%.
- **Throw aim assist** (2026-11-27; MockXR only). User: do the proposal, but the throw assist must be a menu toggle.
  - Toggle: VR menu tab 4 ACTIONS (was tab 3 before the 11-27 menu reorder) "Доводка бросков к цели" / "Throw aim assist" = `[Input] ThrowAssist` (default 1,
    `g_cfg.throwAssist`, default_ini.h). Off: the throw flies exactly as the hand threw it (only the overhand lift
    +6 / +9 deg stays); no gaze pull, no target blend, no speed change. The splash below is not part of the toggle.
  - `ComputeThrowVel` (on): 18% of the heading to the gaze within 24 deg (as before). Target from `g_brutNear`: an
    enemy (a destructible only when no enemy qualifies) 2.5..45 ws out, within 16 deg of the gaze horizontally and
    35 deg of its pitch, thrown -20..+60 deg off the straight line to it, in reach at 1.3x this speed (the most the
    speed blend gives), within 20 deg of the throw's heading, the line clear (`LineClear` traces no pawns; a blocked
    trace is retried from 1.2 ws towards the target, for a fist pressed into a wall). Then 28% of the heading and of
    the elevation go to the target's arc at this speed (the low or high one, whichever is nearer the throw: a flat
    throw stays flat, a lob a lob) and half the missing speed is made up when it needs 0.6..1.6x (capped at the body's
    max). Log: `pull: throw assist -> enemy <addr> X ws out, Y ws up: heading .., elevation a -> b deg (its arc c),
    speed s0 -> s1 uu/s (lands at need; g ..; N in view, M traced past the hand)` or `throw assist: no target (N in
    view: x off the throw's arc or reach, y off its heading, z blocked; ...)`, then `throw assist: enemies by the gaze
    (...)`: up to 5 enemies within 30 deg of the gaze with distance, gaze offsets, arc, heading off the throw and why
    each was or was not taken (range / gaze / gaze pitch / arc / out of reach / heading / blocked / ok) - read this
    first when a headset log says the assist missed an enemy.
  - Landing splash `ThrowGroundSplash` (pull.cpp, after `BruticusApplySmash`): a thrown NPC / object whose first
    ground contact (dmg speed over 500 Bruticus / 360) is not on an enemy, or a thrown rigid-body chunk's first contact
    (the CCD guard or a sharp velocity turn), hits every enemy within r (Bruticus 1.0 ws, Grimlock 0.45 ws, other
    bodies none) with 3/4 of the impact damage; `g_smashSkip` keeps the thrown NPC out of its own splash. Log (only
    within 3 ws of an enemy): `pull: thrown NPC <addr> landed X ws from the nearest enemy -> splash (r .., dmg ..)
    hit|missed`. Physical pickups get no splash (a plain drop is fast enough to trigger one; they keep no launch speed).
  - Limit: `g_brutNear` holds max(14 ws, 2600 uu) round a giant (6.5 ws / 650 uu otherwise), so neither the target
    nor the splash sees past that; the scan radius was left alone (cost per frame).
  - Model (`throwsim.py --mc`, VR scatter, 3 / 5 / 8 / 12 ws): Grimlock off 91 / 61 / 37 / 19% -> on 97 / 96 / 82 /
    59%, + splash 98 / 97 / 89 / 71%; Bruticus off 49 / 21 / 10 / 5% -> on 91 / 61 / 36 / 20%, + splash 98 / 92 / 77
    / 57%. 16 ws (past the list) unchanged.
  - MockXR (L08b `Checkpoint_6152`, `/c/tmp_vr/assisttest.sh <hand> <grab enemy> <throw-at enemy> [m/s] [up m/s]`):
    - Runs 1-2: the assist took a destructible out of reach over the enemy beyond it -> enemies first, then the 1.3x
      reach gate. The splash fired and logged (`landed 1.20 ws from the nearest enemy -> splash ... missed`). Grab
      misses there were the script's (fixed with grabseek's retry along the grip log's axis).
    - Run 3 (5 m/s): `throw assist -> enemy 36D30000 3.4 ws out, -1.2 ws up: heading 6.4 deg off, elevation 22.5 ->
      12.8 deg (its arc -12.1), speed 2880 -> 2880 uu/s (lands at 1355; ...)`: the elevation blend as designed, no
      speed change (it needs 0.47x; a fast throw at a near target is not slowed). The body hit another Insecticon in
      the line 0.4 ws out. Throws b-e found no target: the Insecticons closed to melee (< 2.5 ws, the assist's floor)
      since the script's back-step had an awk bug (fixed). `landed 2.80 ws ... splash (r 0.45 ws, dmg 338) missed`.
    - Run 4 (back-step working; B 14 / 20 near-m out, 3.5..6.5 m/s, one lob): no target in all three. The Insecticons
      charge (up to ~3 ws/s: 7.2 -> 1.7 ws in 2 s) and turn off the gaze in the ~2 s between the script's `face` and
      the release: `enemies by the gaze ...: 34FEDC00 4.1ws gaze 23/-20 arc +46 throw 23 gaze;` and `34FEDC00 1.7ws
      gaze 28/-32 arc +51 throw 28 range;`. The gates did what they say; the speed blend was not reached in MockXR (a
      charging target needs a live face; a headset player tracks it). If headset logs show `gaze` rejections around
      16-25 deg, widen the 16 deg gaze gate first.
- **VR settings menu reorder** (2026-11-27; built, not seen in game: the other agent's WFC was running and the two
  games do not start together, so TFOC was not launched). User: put the menu in order, logically and conveniently.
  - Before: 5 tabs that mixed things up (MAIN held presets, menu room, vehicle, cutscenes and graphics; COMBAT and
    CONTROLS overlapped; `@tpose` was listed twice). Now 7 tabs, each split by section titles. Keys, defaults and
    ranges did not change, so `tfocvr.ini` is untouched. Only two labels changed: `FirstPersonEyeHeight` /
    `FirstPersonEyeForward` are now "Глаза робота: высота / вперёд" ("Robot eyes: height / forward").
  - 0 ОСНОВНОЕ/MAIN: Quick setup (`@preset`, `@lang`, `@tpose`); Height & scale (FloorMatchScale, PlayerHeight,
    WorldScale, the two robot-eye rows).
  - 1 ТЕЛО/BODY: Body visibility (ShowBody, HandIK, FingerPoses, CrouchLegs); Collisions (HandCollision, PhysPushback,
    TightWallApproach); Proportions (ArmLength, ArmWidth, UpperArmWidth, HandScale, LegThickness).
  - 2 ДВИЖЕНИЕ/MOVEMENT: Walking & turning (MoveByHead, SmoothTurnSpeed, SnapTurnDegrees, StickDeadzone, StickCrouch);
    Body physics (PhysLocomotion, BonelabSprint, PhysClimb, PhysWeight); Transformation (TransformGesture,
    TransformMode, TRexFirstPerson); Vehicle (VehicleCamera, VehicleWorldScale, VehicleHeadLeash, `@seat`, `@seatreset`).
  - 3 ОРУЖИЕ/WEAPONS: Grip (`@weapon`, `@weaponreset`, TwoHanded, Gunstock, WeaponSmoothing, WeaponScale); Shooting
    (RecoilScale, Reticle, ReticleSize, MuzzleFlashScale); Weapon select (HoloWeaponSelect, LeftWheel, WheelSize);
    Haptics (WeaponHaptics, WeaponHapticsStrength, HitHaptics, GameRumble).
  - 4 ДЕЙСТВИЯ/ACTIONS: Grab & throw (GripUse, LeverByHand, TurretGrips, ThrowAssist); Melee (MeleeGesture, MeleeSpeed);
    T.E.C.H. & abilities (GrenadeGrab, TechArm, ThrowGesture, ThrowSpeed, ZoneHaptics, WristMenu, Tech3DHolo, TechSound,
    TechSoundVolume).
  - 5 ЭКРАН/DISPLAY: Image (FovScale, RenderScale, NearClip, MotionBlur, DamageVignette); HUD (FloatingHud, Minimal,
    MarkersInEyes, VRPrompts, Distance, Width); Cutscenes (CutsceneFirstPerson, CutsceneFollowAngle, CutsceneExitGlide,
    `@cutscenemode`); Game menu (MenuRoomTheme, MenuRoomMode, MenuCurved).
  - 6 СЕТЬ/ONLINE: as before (`@net_*`, NetUseTcpDriver, no section titles). Its index is now `kVRMenuNetTab` (common.h).
    vr.cpp and net.cpp use that constant, and a `static_assert` keeps it the last tab. **Debug: the net tab is now
    `settings 1 6` (was 4).** `net tab/servers/hostview/myserver` follow it on their own. Older entries below that
    say "Tab 0..3" mean the old layout.
  - Section titles are `kSettings` rows with key `"#"` and `sec` nullptr (`IsHeader`). They are drawn as an amber
    caption in the tab font with a rule after it. The pointer hover, A, left/right and `SettingChange` skip them.
    The stick up/down jumps over them (`SelSkip`, which wraps). `SelInView` scrolls so the title above a section's
    first row stays in view. `SettingsSetTab` selects the first real row.
  - Checked without the game: the build is clean (no warnings in vr.cpp, net.cpp or common.h). The widest tab label
    is 76 px ("ДВИЖЕНИЕ", Bahnschrift SemiBold Condensed 21 px, measured with PIL). A tab is 96 px with 8 px chamfers.
    To check in game: `settings 1 <tab>` + `flatshot`, every tab, scroll through WEAPONS / DISPLAY (21-22 rows).

### 0b. Status (Claude, 2026-11-29; MockXR only): our netplay inside the game's own Scaleform front end (`netui.cpp`)
- **Goal**: the native main menu Multiplayer / Escalation, the Teletraan lobby and its menus drive our netplay (no
  overlay, no repacked .xxx). Everything goes through the menus' ActionScript bindings (`*ActionScriptBinding`), each a
  `ProcessEvent` that net.cpp's hook hands to `NativeUiProcessEvent` first; a handled call never reaches Demonware.
- **Done and checked in MockXR**: Multiplayer opens `UI_Lobby_m` (TnLobbyGame) without the "connecting to Teletraan 1"
  wait. Find Game (`<TnMenuItems:Playlists>`) lists our servers plus three rows: 0 Refresh ("Поиск серверов..." while
  it runs), 1 Direct IP, 2 source filter (all / Steam / LAN). Private Game lists the modes plus Deathmatch and Bruticus
  1v4; its settings screen's map row picks our map, Create Game = `NetUiHost`. Invite = `NetUiInvite`.
- **Live redraw of Find Game**: when the rows change (`NetUiVersion`), `FindGameWatch` closes the menu and calls
  `findGame_mc.onClick()` to build it anew, then puts the focus back on the row it was on. Two things made this work:
  - The lobby's `GFxMoviePlayer` is taken from the outer of the binding that `GetCollectionRowCount` came on
    (`MovieInfo` name `MPLobby_GFX`), not from ui.cpp's `UIMoviePlayers` scan (that finds the lobby only after ~50 s,
    so `GfxQueue("gfxcall MPLobby_GFX:...")` is no use there). netui calls GFx `Invoke` / `SetVariable` itself.
  - The calls must not run inside ActionScript. This UE3 has no `PlayerController.PlayerTick`; `mp nui petrace 1000`
    in the lobby showed the actor timers `TnPlayerReplicationInfo.UpdateHeadset` (20/s) and `Actor.Timer` (2/s), so
    the watch runs on those. The new menu's frame script resets the focus to row 0 on the next Advance, so the focus
    is set on the tick after `GetCollectionRowCount` (`g_fgCounted`), 2 s at most.
- **Debug** (`mp nui ...`): `rows`, `swfdump <name|*> [dir]` (the movies' .gfx for an AS2 disassembly), `petrace <ms>`.
- **Escalation** (checked in MockXR): the main menu's Escalation opens the same lobby with `?GameTeamStatus=2` in the
  URL (3 for team modes; the GTS ReadValue fallback stays for an URL without it). Its Find Game (`PlayPlaylist(7)`,
  `g_escFind`) shows our server list filtered to SV; Host Game's settings show the game's own map row ("Карта",
  LEFT/RIGHT picks an ESC map), Create Game hosts `ESC_<map>_BASE_m?Game=TransContent.TnSurvivalGame?...?listen`.
  `GetDataStoreFields("TnGameSettings")` gets `,MapSelectionMethod` appended in our edit mode when the game's list
  lacks it (`kFnStoreFields`; Escalation's already has it, so no log line there).
- **Row descriptions**: Find Game / Private Game rows carry a `desc` shown under the selected row (Refresh, Direct IP:
  "Подключиться к адресу из tfocvr.ini ([Network] NetDirectAddr).", a server's address, the modes' rules).
- **Joins that get no answer** (`JoinWatch`, checked with Direct IP to a closed 127.0.0.1:7777): ClientTravel leaves
  `GameEngine.GPendingLevel` (+0x5A8, a NetPendingLevel) set; the engine itself gives up only after ~60 s, silently.
  The row that started the join reads "Подключение: <addr>..." while it waits; after 25 s netui runs the `cancel`
  console command, the row reads "Нет ответа: <addr>" with "Сервер не ответил за 25 с: подключение отменено." for
  20 s, and net.cpp's status note says so (`NetJoinFailed`). net.cpp's 4 join sites call `NativeUiNoteJoin()`.
- **Console commands**: this shipping build has **no `Engine.Actor.ConsoleCommand`** (nor PlayerController's), so
  `EngineConsoleCommand` (and `vrcmd console ...`) never ran anything. It now falls back to
  `EngineDebugConsoleCommand`: `TransGame.TnDebugActionScriptBinding.ConsoleCommand(Cmd)` on a live binding (each menu
  movie has one; not one under a `Default__` object). `cancel` through it drops the pending level at once.
- **Steam bridge backoff**: a bridge that quits within 5 s of its start 3 times in a row is not restarted for a minute
  (log "steam bridge quit right after start 3 times"); before, every refresh / host started one more.
- **Teletraan lobby, stage 2** (checked in MockXR unless noted):
  - **Game view**: Private Game's Create Game (and Escalation's Host Game) opens the lobby movie's own game view
    (`ShowGameView`: mode title / icon, map picture, Start Game) instead of hosting at once. `<CurrentGame:GameMode*>`,
    `MapSelectionMethod` (1) and `MapCompatibilityTag` (our mode's; DM uses the TDM maps) are answered for
    it, so its map row lists our mode's maps (`TnDataProvider_MapInfo` mapid <-> package); a pick
    (`SetSelectedMapID`) is the map we host. Start Game (`BeginLobbyExitCountdown`) counts down 5 s on the movie's own
    "starting in N" (the GRI's `CurrentCountdown`), then `NetUiHost`.
  - **Lobby watch**: the lobby GRI's `TnGameReplicationInfoLobby.RefreshLobbyDataStores` (a 1 s timer) tells netui it
    is on a lobby map it didn't travel to (a match quit from its pause menu, the post-match lobby), so the menus
    work there too. The lobby game's class is looked up each time (a match's travel unloads TransContent and the old
    class pointer went stale).
  - **Escalation quit**: the game sends every pause-menu quit (`HandleOnlineDisconnect` reason 0) to `UI_Lobby_m`;
    after a quit from an `ESC_` map (`NativeUiNoteQuit`) netui travels on to the Escalation lobby.
  - **Switch team** (X in the game lobby, `TnOnlineActionScriptBinding.SwitchTeam`, which does nothing offline):
    toggles Autobots / Decepticons (`NetSetTeamPref`); net.cpp adds `?Team=N` to the host URL and to Steam / LAN /
    saved joins of TDM / DOM / CTF / HH (the game mode's Login reads it). `<PlayerOwner:TeamID>` reads the pick (the
    lobby PRI's is 255). Checked: a host after X is TeamID 1, `TnFactionTeamDecepticons`. The lobby screen shows no
    team of its own for one player (only the click sound), and a client's `?Team` is untested (needs 2 instances).
  - **"ТРЕВОГА: Для участия в сетевых играх необходимо войти..."** after leaving the lobby (B, "Покинуть приемную"):
    not an engine error string (`GameEngine.CurrentErrorTitle/Message` are empty) nor ActionScript, but the front
    end PC's native login sequence (`TnPlayerControllerFrontEnd.LoginSequenceStatus` +0x800, enum
    `EOnlineLoginSequenceStatus`, 4 after the alert) restarted by `QuitToMainMenu` -> `OnOpenFrontEnd`. Not fixed.
  - **Bruticus map row**: the tag is "BRUT", which no map's `CompatibleGameTypes` has; netui reads that field
    (`<TnMenuItems:Maps>`) and, for a row whose `mapid` is one of our 6 Bruticus maps, appends ",BRUT", so the row
    lists only those 6 (Array, Convoy, Tempest, Launch, Desolation, Corrosion), in the game's order.
  - **Escalation difficulty** is the game's own and needs nothing: the game view's "Уровень сложности" row calls
    `TnGameActionScriptBinding.SetSurvivalDifficulty` (0 easy .. 2 hard), and in the match the host's
    `TnPlayerControllerSurvival._SurvivalDifficulty` is the pick (checked: 2). A client sends its own through
    `ServerUpdateSurvivalDifficulty` (untested). The game lobby's Settings item opens the game's own options (works).
  - **Crash fix, leaving a listen lobby**: after a match quit the game's `UI_Lobby_m` is a listen server (netMode 2);
    leaving its game view ("Выйти из игры" -> "Да") crashed (C0000005 at +0x39A6B0): the party
    `TnReservationBeacon`'s cleanup (+0x39A630) looks up the named session "Party" in GEngine's sessions and uses
    it without a null check, and offline there is none. net.cpp hooks it and skips the call when the session isn't
    there (`net: skipped the session registrant update ...`). Then the game goes back to the party lobby (its own
    behaviour on a listen lobby); B there goes to the main menu.
- **Stage 3 (2026-11-29, MockXR only): the Network tab's options and server admin in the native menus**
  - **Find Game is the server list**: row 0 is the status (the old tab's "Steam / Network status": "Steam: в сети как
    <name>" or "Steam недоступен: только LAN и IP", then "найдено серверов: N (Steam a, LAN b, IP c)" or "поиск
    серверов..."; its description has the game port, LAN query port and AppID). Then the servers themselves, one row
    each (mode, map, players, ping; "(ваш сервер)" / "(не проверен)"; the description under the selected row: host,
    players, ping, address or "через Steam"), or one "Серверов не найдено" row; then Refresh, Direct IP, the source
    filter (all / Steam / LAN / saved IPs) and the TCP net driver toggle (this run only; nothing is written to the
    ini). Refresh fills the rows in place (the live redraw above).
  - **Private Game's settings screen** has our rows under the map row: max players (2..the mode's max), access (for
    all: Steam, LAN, IP / no Steam: LAN, IP / IP only) and a server info row (UDP game / LAN query ports). Their reads
    run on the map row's field (`StrSwap`, the data store has no field of ours); WriteValue on Create sets
    `NetHostOptions` (`OptOf` / `OptLabel` / `OptCurrent`).
  - **Pause menu (ESC in a match on a server)**: `PauseMenu_GFX`'s `openRootMenu` reads its title
    (`<Strings:UIText.Pause.Paused>`); inside that ReadValue netui puts one item before Quit into the anchor's
    `MultiplayerMenuProvider` / `CampaignMenuProvider`: "Управление сервером" (host) / "Сервер" (client), a submenu
    built from the menu's own item objects (`<arr>.slice(0,0)` kept at `<anchor>.vrsrv_<n>`). An item with a
    `subMenuProvider` opens a submenu; an action item is the menu's own `callback "debugConsoleCommand"` +
    `debugCommand "vrsrv ..."` + `closeMenu`, which arrives as `HmExternalInterface.Debug.ConsoleCommand` and netui
    takes ("vrsrv" only) into `SrvQueue`; an item with neither is an info row. Host: mode + map, "Игроки: n из m",
    "Администратор: вы (хост)", players on the server, kick, ban, unban (n), server settings (mode, map, max players,
    access, restart the match, net driver, ports, Steam lobby), invite a Steam friend, stop the server (to the main
    menu). Client: players (n of m), the server address, the player list (the host marked), disconnect. Checked in MockXR as host on MP_Array TDM: the item and
    submenus show (Cyrillic renders), "Макс. игроков" -> 8 went through ConsoleCommand (`vrsrv max 8`, the
    GameInfo's MaxPlayers set), access, restart (the map reloads, a new controller) and stop (back to the main menu).
  - **Commands are run by the pump** (`SrvDrain`) on an actor timer event (`UpdateHeadset` / `Actor.Timer`) or after
    1.5 s, never while the target controller / pawn is the object being processed. `mp nui srv [list | kick <id> |
    ban <id> | unban | max <n> | access <0-2> | map <i> | mode <2-6> | restart | invite | stop | leave]` is the same
    from the debug console. `SrvWatch` (once a second) gives the LAN beacon the human count and kicks banned names.
  - **Kick in TFOC**: the cooked script has no `AccessControl.KickPlayer`, `GameInfo.PreLogin`,
    `GetPlayerNetworkAddress` or a `Destroy` function object, and `Engine.Actor` has no `Owner`. Players are matched to
    controllers through `WorldInfo.ControllerList` (+0x430) -> `Controller.NextController` (+0x1DC) and
    `Controller.PlayerReplicationInfo`; "remote" = a PlayerController whose `Player` is a NetConnection. `SrvKick`
    does what KickPlayer does: the pawn's `Suicide`, the controller's `ClientWasKicked` (a client RPC; our client
    hooks it, shows "Вас выгнали с сервера" in Find Game's status row and leaves 0.3 s later), then
    `Actor.LifeSpanExpired` (= `Destroy()`: for a remote PlayerController UE3 closes the connection's control
    channel) with `LifeSpan` 0.001 as a fallback. A kicked controller still there 3 s later is logged.
  - **Bans are by player name** for this game session: every Steam join comes through the bridge from 127.0.0.1 and
    there is no PreLogin to refuse a login, so a banned name is kicked again as soon as it is in (`SrvWatch`).
  - **Not checked**: kick / ban on a real second client (no second instance here); whether the destroyed
    PlayerController really drops the remote connection. Admin hand-over when the host leaves: done as host
    migration, stage 4 below.
- **Stage 4 (2026-11-29, MockXR only): host migration - the server and its admin go to a random player when the host
  leaves**
  - **The listen server can't outlive its host**, so a hand-over is a new server: a random other player hosts the same
    mode / map / options (max players, access, time limit, points), and the others reconnect to it. Match progress
    (scores, time) is lost: the map starts over.
  - **Packets** (`VrNetMigrPkt`, 96 bytes, magic `TVRM`, net.h) go over the VR pose UDP port (27780, or the bridge's
    pose relay for Steam players): each client in a match sends a heartbeat (`kMigrBeat`) every 1 s; the host keeps the
    live senders (4 s), picks a successor at random (kept while its heartbeat goes on) and sends everyone its plan
    (`kMigrPlan`) every 1 s: the server token, the successor's id and LAN IP, mode, map and the host options.
  - **One token per server lineage**: a host makes a token; the successor hosts with the token it got
    (`g_migAdoptToken`). The host's LAN beacon answers `migr=<token>` and its Steam lobby gets the `migr` tag
    (bridge `MIGR <tok>`, `CmdList` shows `migr=`) - only once the host's own map has loaded, so a seeking client never
    joins a front end.
  - **The host leaves** (pause menu "Покинуть сервер (он перейдёт другому игроку)", `NetUiLeave`, `mp nui srv leave`,
    a direct join to another server): the plan goes 3 times in 120 ms with `kMigrNow`. "Остановить сервер для всех"
    (`NetUiStopServer`, `mp nui srv stop`) sends `kMigrClosed` instead: no hand-over. With no other player the pause
    menu shows the old "stop the server" item only.
  - **A client** keeps the plan only while in a match (`g_migInMatchTick`, 3 s) and not within 15 s after leaving /
    being kicked itself (`ignoreUntil`). It acts on `kMigrNow` or 6 s without a plan (the host's game died):
    the successor itself hosts (`MigrBecomeHost`: the mode / map checked against our lists, options clamped); the
    others seek (`MigrStartSeek`: `MIGR_SEEK` = a refresh with the token and the probe IPs = the successor's LAN IP and
    the old server's IP, every 3 s, 90 s at most), join the server whose `migr` is the token (non-Steam preferred;
    `ConnectServerEntry(srv, migrating=true)`), and if no match 45 s after the join seek again. `NetMigrNote()` shows
    the state (seeking / joining / "теперь вы хост и админ" / not found / the host stopped the server) in the pause
    menus and Find Game's status row.
  - **Debug**: `mp migr` (state), `mp migr fakeplan self|other [now]` (a plan as if from a host: self = this game
    becomes the host, other = it seeks a successor 0x1234 at 127.0.0.1).
  - **Checked in MockXR** (one game + a python fake client that sends heartbeats to 27780 and prints the plans): the
    host marks the server up when MP_Array loads, picks the fake client as successor and sends it plans; the pause
    menu's server control shows the two new items; `srv leave` -> 3 plans with NOW; `fakeplan self now` -> this game
    hosts with the adopted token, its beacon answers `migr=<token>`, it picks its own successor; `srv stop` -> 3
    plans with CLOSED; `fakeplan other now` -> a seek every 3 s and "not found" at 90 s.
  - **Not checked / limits**: two real games (only one instance here): the client's travel to the new server and the
    Steam path (the new bridge exe with `MIGR` and the TVRM relay isn't deployed while another session's bridge runs).
    Bans aren't handed over. A successor reached by IP over the internet needs its game port forwarded. A crashed
    host is noticed only after 6 s without a plan.
- **Seen, not touched**: the Steam bridge can't start while another session's bridge holds ctrl port 27770 (`HOST`
  answers `ERR reason=unauthorized`); the lobby shows the player name as "По умолчанию"; Host Game's map row clips a
  long name ("Зажигание (Gladiato").

### 0c. Multiplayer fixes, 2026-11-30 (Claude; MockXR plus a real Steam selftest)
- **Spacewar never showed in Steam / no Steam servers** (user: entering the game doesn't show Spacewar in Steam).
  Cause: orphan `tfocvr_steam_bridge.exe` processes from earlier games (one from a killed test, pid 29572) held ctrl
  port 27770, so every new bridge failed to bind and quit within a second (exit 1): Steam saw Spacewar start and stop.
  Fix: net.cpp `KillOrphanBridges()` at NetThread start ends bridges whose parent game is gone; each bridge goes into
  a Job Object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` (it dies with the game, even when the game is killed); the
  bridge gets `--parent <pid>` and quits once that process is gone (steam_bridge.cpp). The bridge now starts with
  NetThread (game start), not on the first refresh / host, so Steam shows Spacewar as soon as the game runs.
- **Bridge selftest**: `tfocvr_steam_bridge.exe --appid 480 --selftest` (cwd `BinariesVR\steam_bridge`) inits Steam,
  creates a lobby, finds it in the lobby list (with retries) and logs PASS (exit 0) or FAIL (exit 2/3/4). PASS here.
- **Test caveat**: processes started from Claude's shell read a stale HKCU (`Valve\Steam\ActiveProcess` pid=0), so
  the test game's bridge can't init Steam (pause menu "Лобби Steam: нет") - a test artifact, not a product bug. Run
  Steam checks outside that process tree: a hidden .vbs (`WScript.Shell.Run ..., 0, True`) started by `explorer.exe`.
- **LAN servers not listed**: the LAN query went only to 255.255.255.255, which Windows sends out of one interface -
  here Radmin VPN - so the real LAN never got it. Fix: `SubnetBroadcasts()` (WSAIoctl `SIO_GET_INTERFACE_LIST`) adds
  each up adapter's directed broadcast (e.g. 192.168.1.255) to the query in `RunUnifiedRefresh`. Checked: `mp refresh`
  found the listen server (lan=1).
- **Text past the button borders** (Find Game, host settings). Limits measured in the MockXR overlay dump (1000 px):
  a row shows ~38 characters (netui `kRowMax` = 36, `Clip()` cuts with "..."); the description under the selected
  row 3 lines of ~35 characters (a 4th runs over the next row); the settings' value column ~19; the pause menu 60+.
  Server rows read `[Steam] TDM - Радар  3/10  45 мс` (map without its "(Array)"; host name, full mode / map and
  address go to the description; the rows' font has no "·", it drew a gap, so rows and the pause menu use "-").
  The settings' map row shows a name over 19 characters by its English part only ("Gladiator", "Desolation",
  "Corrosion"): ASCII, so the map setter still matches it on any code page. The status row is `Steam: <name, 12 chars>  |  серверов: N` (per-source counts,
  ports and AppID in its description); a server note or the host migration state takes the row while it lasts.
  Shorter empty-list, Direct IP ("Вход по IP: ") and TCP texts; access values "Steam, LAN и IP" / "Только LAN и IP" /
  "Только по IP"; the settings' last row "Порты UDP: 7777 и 27779"; host migration notes cut to <= 32 characters.
- **Menu dumps**: the front end is drawn into `mockxr_<n>_overlay1.bmp`, not the eye dumps.
- **Checked in MockXR**: Find Game's status / empty / server rows and their descriptions (2 servers from a python fake
  LAN responder on UDP 27779 answering `TFOCVR_Q` with `TFOCVR_A tok=.. sid=.. name=".." mode=TDM map=MP_.._BASE_m
  players=3 max=10 port=..`, one with a 43-character host name), TDM's host settings. Not checked: a real second PC.

### 1. Exact Workspace, Build, Save & Log Snapshot
- **Current deployed DLL**: `BinariesVR\xinput1_3.dll` (`2,061,312 B`, `2026-11-27 15:32:26`, MD5 `601F189D0483ED6BE79FD1A5EFA9968A`; menu reorder).
- **Build command**: `cmd /c "_vrmod\build.bat"` (PowerShell 5.1 does not support `&&`; build outputs `BUILD OK` and deploys directly to `BinariesVR\xinput1_3.dll`).
- **Pre-overhaul clean source checkpoint** (good arm-sizing baseline before the `23:22` / `00:33` regressions):
  - `_vrmod\backup\before_throw_physics_20261126_230714\src\`
  - Files modified since that backup: `body.cpp`, `bossmode.cpp`, `camera.cpp`, `common.h`, `engine.cpp`, `gfx.cpp`, `net.cpp`, `plant.cpp`, `pull.cpp`, `vr.cpp`, `vrprompts.h`, `weapons.cpp`.
- **Current live user config & saves — CRITICAL PROTECTION RULE**:
  - `BinariesVR\tfocvr.ini` (`11,076 B`, `2026-11-27 01:19:52`, MD5 `7A0FCBD9BA1DAEC40A1DC6E5663B6F55`)
  - `TransGame\SaveData\LIP.checkpoint0.sav` (`382 B`, `2026-11-27 01:25:00`, MD5 `62A7B606A017D50B1D434494C7A37F43`)
  - `TransGame\SaveData\LIP.transprofile` (`596 B`, `2026-11-27 01:18:16`, MD5 `23CA39EA0975884BA3F46CDCB08D06A6` — **Chapters I–XIII unlocked**, including Grimlock Ch. XII and Final Fight Ch. XIII; pre-unlock backup is in `_vrmod\backup\saves_before_unlock_20261127\`).
  - **NEVER run `scratch\verify_boss_mode.py` as-is or restore `_vrmod\backup\saves_user_20261126_clean\`!** That old `00:54` backup only has Chapters I–X unlocked and overwrote the user's Grimlock save earlier. Before running ANY MockXR/FlatPC test, **always snapshot the current live `TransGame\SaveData\*` and `BinariesVR\tfocvr.ini` to a fresh timestamped folder and restore THAT exact snapshot in `finally:`** (verifying MD5 match).
- **Preserved live VR playtest logs (analyze BEFORE launching `TFOC.exe`, which overwrites `tfocvr.log`)**:
  - `BinariesVR\tfocvr.log` (`1,400,592 B`, `2026-11-27 01:26:34`, MD5 `1AC7B757F40B4EE78B6FE8DA88BC057D`) — User's live **Grimlock (`L08b_GrimlockSmash_BASE_m`) + Bruticus** playtest capturing the Grimlock freezes (`slow mod step pull / grenades 32–201 ms`), Grimlock sword/shield state, and exit crash `C0000005` at `TFOC.exe+74ED93`.
  - `BinariesVR\tfocvr_headset.log` (`237,277 B`, `2026-11-27 01:08:16`, MD5 `F24247752F7862DCAE02F0E423141404`) — User's live **Shockwave (`ESC_Ark_BASE_m` jet transform at `01:00:23`) + Bruticus MP** playtest.

### 2. Already Implemented & Deployed in `00:58:08` Build (Keep Unless Noted)
- **Shooting / Flamethrower / Escalation / Boss-Spawn / Travel freeze fixes**:
  - `camera.cpp`: `UpdatePlayerProjectileRoll` gated strictly on `pad.bRightTrigger > 20` (no LT-only trigger), skips `BruticusFlameThrower`/`Shotgun`, 60 ms scan throttle + 1-cycle `classId` `[0x2000]` cache; `s_lookAroundCls` negative-cached and gated on `ObjCount()` + external `viewTarget`.
  - `weapons.cpp`: `WeaponsTurretMounting` cached (`400 ms` refresh via `classId` cache + same-tick cache + early-out on transform/Bruticus/Grimlock/T-Rex).
  - `engine.cpp`: `SyncObjIndex` 32 ms / `(t.data, t.num)` guard; `ClassParent` cap raised to `32768`; `EngineDisableNetDownloads` & `EnginePreloadBruticus` (`TnBlockControllerData`) switched to batched `ObjRun` + `classId` cache.
  - `bossmode.cpp`: `FindOpenBossSpawnSpot` switched from 122k `GObjects` 5× `IsA` loop to `ForEachActor` + 1-cycle `classId` `[0x2000]` cache.
  - `pull.cpp`: `IsThrowableCanisterActor` negative-cached by `classId`/`ObjCount()`, `IsExplosiveGrabCanister` cached in 32-slot `(actor, cls)` ring.
  - `body.cpp`: `IsSkelMeshCompFast` `classId` cache, flush dedup across `RefreshSkelAttachments`, `hasAtt` guard before `CallUpdateAttachmentsSafe`, 500 ms fallback rebuild interval (NOTE: see **Task 1** below for the pre-existing `bTransformFromAnimParent` bug inside `RefreshSkelAttachments`!).
- **Escalation remote pickup pull disabled** (`pull.cpp`): `IsEscalation()` (`g_inEscalation`), `Purchasable` excluded in `KindOfClass` & `BrutKindOf`, early-outs `StartFlight`/`PullGrab`/`PullMarkWorld` while keeping shop/levers/detpacks/fuseboxes and `X`/Grip-Use buying intact.
- **Visible VR HUD stomp-kick cooldown timer + MP cooldown fix** (`vr.cpp`): fixed `EngineIsMultiplayer(0)` -> `EngineIsMultiplayer(CameraPlayerPawn())`; added `RenderKickHudPixels` + `BuildKickCooldownHud` head-locked lower-center HUD pill (`xr.viewSpace`) with live numeric countdown, progress bar, early-press pulse, and ready fade.
- **Throw physics overhaul & outgoing projectile tilt calibration** (`pull.cpp`, `vr.cpp`, `camera.cpp`): `AimTurn` 3rd float (`yaw, pitch, roll`) + cyan crossbar in Mode 1/2 + `UpdatePlayerProjectileRoll`.

---

### 3. Open Tasks to Implement & Verify (Prioritized P0 → P2)

#### Task 1 [P0] — Grimlock Sword Spawns at Body Center & Shield Does Not Render
- **User report**: *"Гримлок поломан: когда я беру меч, он спавнится просто по центру моего тела. ... Щита даже не отображается."*
- **Forensic smoking gun found (subagent `6b3230ec`)**:
  - In `TransGame\CookedPC\Engine.xxx`: `Default__SkeletalMeshComponent.bTransformFromAnimParent` (`+0x1F4 & 0x100`) defaults to **`1`**!
  - In `TransGame\CookedPC\TransGame.xxx`: Grimlock uses `ShieldSocket_L` (on `L_Arm03_Elbow_XB`), `WeaponSocket_Melee` (on `R_Weapon01_Wpn_XW`), `ShieldMeshTemplate`, and `TnRobotBlockController`.
  - In `_vrmod\src\body.cpp:6630-6642` (`RefreshSkelAttachments`), the condition is:
    ```cpp
    if ((animFlags & 0x100u) || parentAnim == rootComp)
    ```
    Because `Default__SkeletalMeshComponent` has `bTransformFromAnimParent == 1` (`0x100`) even when `ParentAnimComponent` (`+0x298`) is **`NULL`**, that `||` disjunction fires on **every socket-attached `SkeletalMeshComponent`** (including Grimlock's `TnWeaponEnergoSword` and `ShieldMesh`) and **overwrites its `ParentToWorld` (`+0x150`) with `rootComp->LocalToWorld` (the pawn's body center!) and calls `UpdateTransform`**, snapping the sword straight to body center and misplacing/breaking the shield!
- **What to check & fix**:
  1. Fix `RefreshSkelAttachments` (`body.cpp:6630-6642`): require `parentAnim == rootComp` (NEVER copy `rootComp->LocalToWorld` onto socket-attached children where `parentAnim == 0` / `parentAnim != rootComp`!). Also audit `RefreshSkelAttachments` + `BodyRefreshDrawnPose` (`s_flushCache`, `s_wepRoots`, `CallUpdateAttachmentsSafe`) to make sure `UpdateAttachments(0/1)` properly updates `WeaponSocket_Melee` and `ShieldSocket_L` after `RunRobotVRIK`.
  2. Audit Grimlock's sword & shield across `body.cpp`, `weapons.cpp`, and `vr.cpp`: `DuelBlockAnimActive` (`oBlkCtrl`, `g_grimShieldComp`, `g_grimShieldOk`, `g_grimShieldComposeAt`), `HookCompose` (shield compose/hide logic), `g_grimSwordMorph`, `SizeLimbs` (`isGrimSwordBone`), `TakeGunPieces`, `SetEmptyHandWeaponHidden`, `HiddenGame` flags on `ShieldMesh` and `TnWeaponEnergoSword`. Verify both **sword in right hand** (with empty-hand toggle) and **shield visibly rendered on left arm** (both idle and blocking) in MockXR screenshots on `L08b_GrimlockSmash_BASE_m`.
  - Partial forensic transcript: `C:\Users\LIP\.gemini\antigravity\brain\6b3230ec-24b0-4f16-b83b-dc313f25dd11\.system_generated\logs\transcript.jsonl`.

#### Task 2 [P0] — Severe Freezes When Playing Grimlock
- **User report**: *"Невероятные фризы, когда я играю за Гримлока."*
- **Forensic evidence (`BinariesVR\tfocvr.log`, `01:20:09..01:23:31`)**:
  - Recurring `frame: slow mod step pull / grenades` spikes of **32–201 ms** (`01:20:09` 75 ms, `01:20:11` 76 ms, `01:20:13` 77 ms, `01:22:02` 32 ms, `01:22:06` 39 ms, `01:22:08` 107 ms, `01:22:17` 201 ms, `01:22:19` 107 ms, `01:22:22` 90 ms, `01:22:24` 68 ms, `01:23:11` 40 ms, `01:23:16` 36 ms), plus `slow mod step view 40–66 ms` and `slow mod step gfx 152 / 273 / 2115 ms`.
  - Subagent `6b3230ec` noted spikes cluster at rhythmic intervals during high combat actor counts on `L08b_GrimlockSmash_BASE_m` inside `pull.cpp` (around lines `4040–4420` hand-push / physical grab / destructible scans & `EngineFindPropOnClass` / `ForEachActor` / `IsA` loops).
- **What to check & fix**:
  - Read `BinariesVR\tfocvr.log` (`01:19..01:26`) completely, resolve any `watchdog: frame stalled` addresses via `_vrmod\build\xinput1_3.map`, inspect `pull.cpp` (`PullUpdate`, `Scan`, `BruticusUpdate` / Grimlock physical melee/grab/canister/wall-rip loops, `EngineFindPropOnClass` caching), `grenades.cpp`, `camera.cpp`, and `gfx.cpp` (why `slow mod step gfx 2115 ms` occurred on transition). Eliminate all per-frame/periodic stalls and verify smooth frame times on `L08b_GrimlockSmash_BASE_m`.

#### Task 3 [P0] — Revert Broken `00:33` Arm-Resizing Change (Restore `before_throw_physics_20261126_230714` Proportions)
- **User report**: *"Размер рук изначально был выставлен неправильно. До твоего последнего фикса с выставлением размера рук было лучше. Верни ту версию, потому что после того, как ты восстановил изменение размера рук, почти на всех персонажей это стало хуже."*
- **Complete root cause & exact C++ fix (subagent `3424b735`)**:
  - Full transcript: `C:\Users\LIP\.gemini\antigravity\brain\3424b735-4890-48e1-9f48-f845438b342e\.system_generated\logs\transcript.jsonl`.
  - Why it broke: Built-in/INI `ArmWidth=0.65, UpperArmWidth=0.70` were originally radial multipliers guarded by `before_throw_physics_20261126_230714`'s safety floors (`A.shoulder/A.elbow [1.00..1.15]`, standard `[0.78/0.72..1.35]`, Bruticus `[0.85..1.15]`, non-compounded `upperW`). The `23:22` edit removed the floors and compounded `baseW * upperW = 0.455`; the `00:33` edit then passed `k1 = 0.455*f, k2 = 0.65*f` directly into `SolveVRArm` with a `needL1` reach bridge and uniform `ShrinkBone` — producing stubby 60–70% forearms and rubber-ballooning upper arms across almost all characters!
  - **Exact revert in `_vrmod\src\body.cpp`** (matching `_vrmod\backup\before_throw_physics_20261126_230714\src\body.cpp` while keeping `CameraSpecialMove()`, `DuelBlockAnimActive`, `isGrimSwordBone`, and Bruticus right-fist morph):
    1. `SolveVRArm` (`body.cpp:872-929`): remove `k1Full`, `l1Max`, `bendLimit`/`needL1`, and `minTri` shoulder pushback; restore exact `(k1, k2)` solver with `protract = min(rawDist - reach, (l1 + l2) * 0.16f)`.
    2. `ArmsIK` (`body.cpp:2585-2601`): pass `f, f` in the `armFit` branch, and `if (g_cfg.armJoin != 1) k1 = k2 = 1.0f;` in the `else` branch.
    3. `SizeLimbs` (`body.cpp:2954-3053`): restore `backup_26_2307:2792-2883` (`handEff = hand * (g_isBruticus ? fLenS : 1.0f)`, `wUpper = min(uLenS * upperW, uLenS * 1.15f)` for `show < 2`, `A.shoulder/A.elbow` clamped `[1.00..1.15]`, Bruticus `[0.85..1.15]`, standard `[0.78/0.72..1.35]`, axial `t * segLenS` + radial `radK`).
    4. Also verify initial defaults in `common.h` / `config.cpp` / `default_ini.h` without touching the user's `BinariesVR\tfocvr.ini`.

#### Task 4 [P0] — Bruticus Flamethrower 3D Barrel/Mesh Must Follow Right Wrist/Controller
- **User report**: *"Я хочу, чтобы когда я выбираю огнемёт вместо руки, огнемёт сдвигался на уровень расположения контроллера и следовал за контроллером. Огнемёт, который был раньше перед кистью, становится самой кистью."* / *"Направление огнемёта должно следовать за кистью. А сейчас у нас только струя огня следует за кистью."*
- **Complete binary ground truth & exact C++ design (subagent `3424b735`)**:
  - Verified from `RB_Bruticus_SKEL` (138 bones) in `L04c_FlyingFortress_BASE_m.xxx` (elbow-local coordinates where `Elbow=0, Wrist=-128.1`):
    - `66: R_Arm03_Elbow_XB` (0 verts) owns forearm cuff **`87: R_CloudA_ElbowRobo11_XT`** (`190 verts`, ends at `X=-108.5`, `19.6 uu` behind wrist) AND the 2 coaxial cylindrical flamethrower barrel bones:
      - **`88: R_CloudA_ElbowRobo12_XT`** (`145 verts`, `X=[-121.6..-84.2]`, barrel collar/shroud)
      - **`86: R_CloudA_ElbowRobo10_XT`** (`53 verts`, `X=[-129.0..-105.6]`, emitter nozzle tip sitting on `WeaponSocket_Primary`)
    - Previous `flameAimW` failed because hijacking elbow `E` stretched the entire Blast Off forearm like rubber; previous `brutFlameTrack` failed because it sampled live animated `natHandRR` and used mismatched half-scale `0.48` between `[88]` and `[86]`.
  - **Exact rigid bind-pose wrist-turret design (`_vrmod\src\body.cpp`)**:
    1. Keep pure `backup_26_2307` 2-bone wrist-continuity VRIK on Bruticus's right arm (zero forearm stretching, zero elbow-in-face).
    2. Cache `g_brutRightCtrlRot = rawCtrl` (`g_brutRightCtrlOk = true`) in `ArmsIK` (`s == 1`, both compose and `liveDrawRefresh`); reset in `BodyResetOnMeshLost()`.
    3. Add `BrutFlameBarrelCache` + `EnsureBruticusFlameBarrel()` (computed ONCE per mesh from pure `BindPose()` — 0 animation drift): build `fBind = Frame(fDir, fPerp)`, pivot `pivRef = eP + 0.76f * l2 * fDir` (`X=-97.4`), store `inBindR[k] = Tr(fBind) * bR[k]` and `inBindP[k] = Tr(fBind) * (bP[k] - pivRef)` for `k=0` (`86`) and `k=1` (`88`).
    4. Add `ApplyBruticusFlamethrowerBarrel(float* a, int n)` called in `RunRobotVRIK` right after `SizeLimbs(a, n)` (runs in BOTH `HookCompose` AND `BodyRefreshDrawnPose` for 0-frame lag):
       - Use identical `barrelScale = max(a[colIdx * 8 + 7], 0.05f)` for both `[88]` and `[86]` (0.000 uu internal seam error).
       - Deploy forward onto controller with angle-adaptive cuff tuck: `sinAng = sqrtf(max(0, 1 - cosAng*cosAng))`, `P_deploy = W - foreDir * ((11.0f + 8.5f * sinAng) * fLenS)` — advances `+5.4 cm` onto `rawGrip` at 0° (replacing the hidden fist) while keeping the collar's rear skirt seated inside cuff `[87]` up to 90° bend.
       - Transform both bones rigidly into `ctrlFrame = Frame(ctrlFwd, ctrlUp)` (`tgtR = ctrlFrame * inBindR[k]`, `tgtP = P_deploy + barrelScale * (ctrlFrame * inBindP[k])`), and smoothly NLERP/lerp from holstered pose by `brutSmooth` (`0` = empty hand/fist, `1` = flamethrower active).
    5. Run `AlignBruticusFlamethrowerFX(comp, a, n, s_brutFlameNozzleBone, liveDrawRefresh)` **immediately after** `ApplyBruticusFlamethrowerBarrel` (skip `BodyCompFrameNow`, 250 ms PSC rescan, and logging when `liveDrawRefresh == true`) so both the 3D barrel and fire FX track the right wrist 1:1 with 0-frame lag.

#### Task 5 [P1] — Shockwave Jet Camera Perspective for All Fixed-Wing Planes (Except Helicopters & Pterodactyl)
- **User report**: *"мне понравилось, как выглядит камера-расположение на самолете у Шоквейва. Я бы хотел, чтобы так было на всех самолетах, за исключением вертолетов по типу Вортекса и, может быть, за исключением Птеродактиля."*
- **Complete verified C++ design (subagent `29ea8325`)**:
  - Full transcript: `C:\Users\LIP\.gemini\antigravity\brain\29ea8325-b3f5-4f44-a83b-1cb9deb7df70\.system_generated\logs\transcript.jsonl`.
  - Shockwave's liked perspective (`tfocvr_headset.log:660-689`): `VehicleCamera=0` (1P cockpit), `VehicleSeatOnMesh=1`, seat **`{ 170.0f, 100.0f, 0.0f }`** (canopy view; all 10 FOC fixed-wing jet meshes — Shockwave, Starscream, Jetfire, AirRaid, BlastOff, Silverbolt, FlyerAut/Dec, SoldierJetAut/Dec — have `C_Body_XB` at `-60..-63` fwd vs Vortex helicopter's `+159`).
  - **5 gaps to close**: (1) Exclude Pterodactyl (`TR_Swoop_VEH_p` / `Swoolock`); (2) Fix MP Customizer robot-vs-chassis mismatch (e.g., Vortex robot parts on a jet chassis currently loads `[Vehicle.TnPlaneForm@Vortex] Seat=460` onto a jet!); (3) Fix 86 ms early-transform race & `VehicleSeatOnMesh <= 0` skip in `BodyVehicleSeatDefault`; (4) Reset `g_vsk` in `BodyResetOnMeshLost()` and on `g_vehComp` change; (5) Match `!strncmp(f, "TnPlaneForm", 11)` in `camera.cpp`.
  - **Exact C++ changes**:
    - `common.h`: export `enum FlyingVehicleKind { kFlyNone = 0, kFlyJet = 1, kFlyHelicopter = 2, kFlyPterodactyl = 3 };`, `int BodyFlyingVehicleKind();`, `int BodyVehicleMeshVersion();`.
    - `body.cpp`: extend `g_vsk` with `meshPath[160]`, `isHeli`, `isPtero`, `g_vskVer`; classify in `ResolveVehicleSkeleton` (heli: `Vortex`/`Heli`/`Chopper` or `Rotor`/`Heliblade`/`Propeller` bones; ptero: `Swoop`/`Swoolock`/`Ptero`); reset `g_vsk` in `BodyResetOnMeshLost()` and `SolidBodyThread` on vehicle comp loss/change; implement `BodyFlyingVehicleKind()` (with early-transform `BodyCharacterName` fallback) and update `BodyVehicleSeatDefault()` (remove `vehicleSeatOnMesh <= 0 || !g_vsk.n` gate; return `{170,100,0}` for `kFlyJet`, `{460,75,0}` for `kFlyHelicopter` and `kFlyPterodactyl`).
    - `camera.cpp`: track `vehMeshVersion` in `g_vv`, refresh when `BodyVehicleMeshVersion()` changes, and gate INI `[Vehicle.TnPlaneForm]` / `[Vehicle.TnPlaneForm@Vortex]` `Seat >= 380` skip on `flyKind == kFlyJet` (and `< 300` skip on `flyKind == kFlyHelicopter`).

#### Task 6 [P1] — MP Server "Применить / Обновить" Still Doesn't Switch Map
- **User report**: *"всё ещё когда я нажимаю применить/обновить, если я сменил карту, она не меняется. Нужно, чтобы когда я нажимаю обновить/применить, сервер перезапускался и применял новые настройки, которые я задал"* (without kicking connected players).
- **Where to look**: `_vrmod\src\net.cpp`, `_vrmod\src\gfx.cpp`, `_vrmod\src\engine.cpp`, `_vrmod\src\vr.cpp`, plus partial research in transcripts:
  - `C:\Users\LIP\.gemini\antigravity\brain\7b9809e6-15d4-4a21-b2e9-0e03749b83a3\.system_generated\logs\transcript.jsonl`
  - `C:\Users\LIP\.gemini\antigravity\brain\ecd346db-c871-465e-bde4-ff8c43deade2\.system_generated\logs\transcript.jsonl`
- Verify why the UI button "Применить / Обновить" (`vr.cpp` -> `net.cpp` -> `GfxQueueServerTravel` / `EngineServerTravel` / `ServerTravel` console cmd / `bUseSeamlessTravel` / `NextSwitchCountdown` / `WorldInfo.ServerTravel`) fails to switch map in a live hosted match (check whether `GfxQueueServerTravel` uses the wrong map URL, whether `WorldInfo.ServerTravel` vs `ClientTravel`/`open` is blocked on `TnVersusGame`/`TnSurvivalGame`, or whether `vr.cpp`'s UI button isn't passing the newly selected map index into `NetUpdateHostedServer`!). Test live in MockXR Host: create server on `MP_Array` -> select `MP_Convoy` -> press UI Apply/Update -> confirm actual travel to `MP_Convoy` while keeping the Steam lobby alive!

#### Task 7 [P1] — MP Bruticus Occasional Invisible Spawn
- **User report**: *"По поводу Брутикуса в мультиплеере: всё ещё иногда спавнит невидимым."*
- **Where to look**: `_vrmod\src\bossmode.cpp`, `_vrmod\src\engine.cpp` (`EnginePreloadBruticus` / `AddToRoot` / `TransformerMeshSet` / `MeshParts` / `Materials`), `_vrmod\src\body.cpp` (`BodyResetOnMeshLost`, `ShowBody`, `HideRobot`, `RefreshSkelAttachments`), and transcripts `7b9809e6` / `ecd346db`.
- Note: Also speed up the `EnginePreloadBruticus` rooting loop (`engine.cpp:2427-2436`, which still iterates 122k `ObjAt`+`ObjPath`) using batched `GObjects` reads / package-outer checks while guaranteeing EVERY Bruticus mesh, material, animset, and texture stays rooted across GC and map travels (`ServerTravel`), and ensure `bHidden`/`HiddenGame`/`Mesh` attachment & `OnTransformerChanged` replication complete reliably on every single respawn (test 5+ consecutive spawns / map travels in MockXR!).

#### Task 8 [P1] — MP Bruticus Jump Pads Interaction
- **User report**: *"Брутикус в мультиплеере сейчас не может взаимодействовать с джампадами. Надо, чтобы он мог."*
- **Forensic breakthrough already found (subagents `7b9809e6` & `ecd346db`)**:
  - Disassembly of `TFOC.exe`:
    - `ATnJumpPad::Touch` (`0x00617740`) -> `TnJumpPad.PostTouch` -> `TnJumpPad.HandleTouch(TnPawn)` -> `ATnRobotForm::Jump` (`0x008373B0`) -> `UTnAcrobaticsManager::Jump` (`0x004FFCE0`).
    - At `0x008373B0` (`ATnRobotForm::Jump`), the engine checks **`dword ptr [ecx+60h]`** (`test al, 4` AND `test al, 1`, i.e., `bCanJump` capability bitfield) and **immediately returns (`ret 0Ch`) if unset!**
    - Two root causes suppress jumping on Bruticus:
      1. Bruticus's `TnAcrobaticsManager` blueprint defines **`MaxJumpHeight == 0`** (causing `TnRobotForm` init to clear jump capability flags in `[ecx+60h]`).
      2. Bruticus's `TnWeaponBruticusFlameThrower` weapon data sets **`DisableJumping`**!
    - Also inspect `ATnJumpPad::Touch` (`0x00617740..0x00617800`) where `[edi+288h]` and `[edi+28Ch]` array check `[ebp+5Ch]` (`Physics` / pawn state byte) and check `TnJumpPad.HandleTouch` bytecode (in transcript `ecd346db`) to verify whether Bruticus's `bCanJump` / `MaxJumpHeight` / `DisableJumping` + cylinder collision allows full native jump-pad launch in MP!
- **What to fix**: Patch Bruticus's jump-pad capability cleanly in MP (`bossmode.cpp` / `engine.cpp`, without breaking normal Bruticus grounded stomp or SP balance unless desired) and verify Bruticus actually launches off a real jump pad on an MP map (`MP_Array` / `MP_Convoy` / `MP_Corrosion`) in MockXR!

#### Task 9 [P2] — Full Regression Review & Autonomous Verification
- Audit ALL diffs against `_vrmod\backup\before_throw_physics_20261126_230714\src\` and investigate the exit crash in `BinariesVR\tfocvr.log` (`[01:26:33.942] exception: code C0000005 at TFOC.exe+74ED93`).
- Build `_vrmod\build.bat` -> `BUILD OK` (`0` errors).
- Snapshot live `TransGame\SaveData\*` and `BinariesVR\tfocvr.ini` BEFORE testing, then run thorough MockXR + visual screenshot + log verification across:
  1. **Grimlock (`L08b_GrimlockSmash_BASE_m`)**: sword in right hand (NOT body center), empty-hand toggle, shield visible in left hand (idle + block), zero `slow mod step` freezes, smooth FPS.
  2. **Bruticus (`L04c_FlyingFortress_BASE_m` & `MP_Array` Boss Mode)**: 3D flamethrower barrel (`[88]+[86]`) rotates 1:1 with right wrist/controller + fire FX aligned + retracts cleanly on empty hand; HUD kick cooldown timer visible; visible mesh across repeated spawns; launches off MP jump pad.
  3. **Normal characters + Arm proportions**: verified reverted `backup_26_2307` arm proportions (zero stubby forearm / ballooning upper arm).
  4. **Planes / Jets**: Shockwave / Starscream / Jetfire get `{170, 100, 0}` cockpit view; Vortex helicopter keeps `{460, 75, 0}`; Swoop pterodactyl excluded from `{170, 100, 0}`.
  5. **Escalation (`ESC_Ark_BASE_m`)**: zero shooting freezes; remote pickup pull disabled on `Purchasable` while `X`/Grip-Use buying works.
  6. **MP Server Apply/Update**: live host switches map via UI Apply/Update without kicking players / dropping lobby.
- Restore the live user `TransGame\SaveData\*` and `BinariesVR\tfocvr.ini` snapshot, verify `TFOC` & `tfocvr_steam_bridge` processes = `0`, verify MD5s match snapshot.

---

## Cybertronian Stylized Turret Handles & Floating Holographic Gunner HUD, 2026-11-25

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `C79F3CA1D0885412C35507F9096D7B447347D32F015C099EA3EA1D73EA4C3E56`).

- **Stylized Cybertronian Mechanical Turret Handles ([vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp))**:
  - Replaced the two stretched `64×64` dots (`g_turretDot`) with mirrored high-resolution `128×256` procedural Cybertronian gunner grips (`CreateTurretHandleChain`, left/right mirrored × 3 states: idle / hover / gripped), featuring chamfered gunmetal top hood with glowing thumb-fire LED, 5 metallic finger ribs, recessed Energon power conduits, outer curved armored knuckle-guard, mounting collar, and angled corner lock brackets, oriented in the turret seat frame with subtle `±10°` ergonomic inward cant (`0.088 × 0.176 m`).
  - Automatic faction color palette via `IsDecepticonFaction()`: Decepticon Energon Violet/Purple → Hot Crimson-Orange overdrive on grip; Autobot Energon Cyan → Hot Amber-Gold overdrive on grip.
- **Floating Holographic Gunner HUD & Sight ([vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp))**:
  - Added a 3rd OpenXR quad layer (`DrawTurretHud`, `512×320`, `0.45 × 0.28 m` hovering cleanly between and slightly above the handles with a 100% transparent central glass window): live scrolling top azimuth compass + heading readout (`ty`), left/right curved elevation arcs with live pitch carets (`tp`), segmented L/R grip-lock bars, central Cybertronian octagonal sight with firing recoil/pulse flash (`LT`/`RT`), live rangefinder (`CameraAimHitMeters()`), and localized RU/EN status/controls bar.
- **Verified live in MockXR** on `L04c` `checkpoint 4418` Swindle Dropship Rocket Turret (idle, hover, both grips locked + firing; all `128×256` handle and `512×320` HUD overlays visually inspected). Clean end-state verified (`TFOC_PROCS=0`, `CameraMode=1`, exact clean save MD5s restored).

## Multi-Round QA & Regression Hardening (Swindle Turret 180° Reverse-Facing Fix, Critical `FMallocBinned::Free` UAF Crash Elimination on Level/Checkpoint Transitions, Det-Pack Handoff Safety, Bruticus Slam Cancel Hygiene & Anti-Prop-Surfing Guard), 2026-11-25

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `9D5372DC634F1C387ED0E8990DA7AE659661A5EFD439977A0A8F8D4D3DE7D874`).

1. **Swindle Dropship Turret 180° Reverse-Facing Fixed + Roomscale Spawn/Cutscene Alignment ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp))**:
   - Root cause: Mounting a turret set `g_bodyYaw = ty` (and recentered `g_bodyYaw` toward bare `ty`) without subtracting the player's physical OpenXR roomscale head yaw `hy`; similarly `!g_bodyInit` initialized `g_bodyYaw = pov->yaw` without subtracting `hy0`. Standing rotated in roomscale (`hy = ±180°`) spun the player's eyes `180°` backwards away from the turret barrels.
   - Fix: On turret mount (`!s_turPrevValid`), record `s_turHeadOff = (-hyT) & 0xFFFF`, align `g_bodyYaw = (ty + s_turHeadOff) & 0xFFFF`, and recenter toward `ty + s_turHeadOff` (also subtract `hy0` on `!g_bodyInit`).
   - Verified visually in MockXR on `L04c` `checkpoint 4418` (`18 Flying - Dropship Turret Assault`) with `head 0 0 0 180 0` (`qa_final_turret_180deg.png`, log `camera: turret mounted -> aligned eyes straight along barrels (turretYaw=90.0 deg, roomHead=-180.0 deg)`): eyes point 100% straight down the twin rocket barrels.
2. **Critical Use-After-Free (`FMallocBinned::Free` `0xC0000005` at `TFOC.exe+78639C / +7863BD`) Eliminated Across All Restore Paths ([engine.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/engine.cpp), [common.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/common.h), [camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [lever.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/lever.cpp), [body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [weapons.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/weapons.cpp))**:
   - Multi-level QA caught two `FMallocBinned::Free` crashes (`edi=0xC371999A` = `-241.6f` from `lever.cpp` `SpotRestore`, and `edi=0x469C4000` = `20000.0f` from `camera.cpp` `restorePawnMove`): after GC freed an old pawn/lever on `SwitchLevel`/`SkipToCheckpoint`, UE3 reused the heap address for a new `UObject`, and bare `ObjClass(ptr)`/`ActorAlive(ptr)` checks passed — overwriting a `TArray::Data` pointer with saved floats!
   - Fix: Added `IsLiveObject(uintptr_t o)` (`GObjects` index validation) and enforced strict `(IsLiveObject, ObjClass, FName Index+Number)` identity checks in `restorePawnMove`, `UpdateTightWallCollision`, `SpotRestore`, `SetLeverCollider`, `SetLeverConditions`, `SetEmptyHandWeaponHidden` (`IsA(c, s_primCls)`), and `MountedTurretActor`.
3. **Additional QA Polish ([plant.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/plant.cpp), [pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp))**:
   - Gated `plant.cpp` `IgnoreMoveInput = 0` to `g_show.holdDone` so walking away immediately after sticking the bomb can never abort the initial 0.4 s attachment handoff.
   - Widened anti-prop-surfing horizontal capsule guard (`safeR = 320 / 150 / 90 uu`) so even oversized Bruticus chunks cannot wedge under feet while crouching.
   - Cancelled `g_brutSlamAimOn` cleanly on `SettingsIsOpen() || UIMenuCapturesInput()` and consumed `Y` on cancel.
4. **Full Regression Pass & Clean End-State**:
   - Stress-tested `L04c Turret (180° roomscale) -> L04c Lever 3086 -> L06 Megatron Tank (1P Limbs transform + drive + return) -> L08b Grimlock -> L09 Final Fight` plus `L08a SS5` Jet transform, `L04c` climb/hanging legs (`standW=0.00 airW=1.00 spine y=0.0`), empty hand (`ArmLoR` + `ArmUpR`, zero clone), and Bruticus destructible chop/crouch: **0 gameplay exceptions, 0 crashes**.
   - `TFOC_PROCS=0`, `CameraMode=1` in `BinariesVR\tfocvr.ini`, clean user saves restored & verified (`LIP.checkpoint0.sav` MD5 `B8B9879C9FBA950D278BD8467AC90D22`, `LIP.transprofile` MD5 `7D37F6BDC03438F022BC00D03586701D`).

## Real-Headset Playtest Round 5 Overhaul (14 Comprehensive Fixes: Melee 2-Hit & Vanilla Impact, Empty Hand Full Arm & Weapon Animations, Lever `classTab` Slot-Reuse Bug & Native Stiffness, Bruticus Rotor Shield Idle/Active Orientation, High-Lift Stomp-Kick, 2-Step Holographic Ground-Slam, Anti-Prop-Surfing/Heavier Gravity/Live Held Combat, 1P Limb-Morph Transform & Cut Immersive Mode, Det-Pack No Freeze, Turret Turn Sync & Code Audit), 2026-11-25

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `CFDDC7DC3DED281420CACB7EF70933B1E390C928D780C1FE8ECE0389F33C8572`).

1. **Bruticus Vortex Rotor Shield — Idle Folded Wings & Zero-90° Active Shield ([body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp))**:
   - Excluded `L_ClavRobo01` from `padTree` (`group == 1`) hiding and `SizeLimbs` squashing on Bruticus so Vortex's 4 folded helicopter blades remain visible on his left arm when idle.
   - Live MockXR side-by-side audit (`vrik3p 3` pure vanilla non-VR vs `vrik3p 2` VRIK) proved `L_ClavRobo01_XT` mounts at `dSh = 0` on `L_Arm02_Shoulder_XB` (upper arm) in vanilla idle, and faces straight forward (`roX = fwd`, `roY = right`, `roZ = up`) during `LT` shield — previously anchoring it to `L_Arm03_Elbow_XB` flipped it 90° vertically over his head when the VR forearm pointed forward.
   - Fix: Anchor `L_ClavRobo01_XT` to `L_Arm02_Shoulder_XB` in idle (`r5_fix2_brut_3p_idle.png` matches `r5_vanilla_brut_idle.png`), and smoothly blend (`~0.14 s`) onto the left forearm aligned 1:1 with the left controller's forward aim (`g_brutLeftCtrlRot`) on `LT` (`r5_fix2_brut_3p_shield.png` & `r5_fix2_brut_1p_shield.png` match `r5_vanilla_brut_shield.png` with zero 90° twist).
2. **Bruticus 2-Step Holographic Ground-Slam (`B`) & High-Lift Right-Leg Stomp-Kick (`R3`) ([vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp), [body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp))**:
   - Ground-Slam (`B` / `RB`) reworked into 2-step holographic aim: Tap `B` -> projects animated premultiplied-alpha Decepticon purple/amber ground shockwave corridor (`BuildBruticusSlamHolo`, `128×256` flat on floor along head yaw); Tap `B` again or `RT` -> confirms & fires shockwave; `Y` or 8 s cancels (`vr: Bruticus ground-slam holographic aim ON -> CONFIRMED / CANCELLED`).
   - Stomp-Kick (`R3` / `L3`) bypasses pelvis-shifting `Melee_Combo3b` and runs a dramatic procedural right-leg high hoist (`0..42%`: `+0.58 * legLen` up, `+0.36` fwd) -> violent downward stomp (`42..58%`, synced with `PullKickImpulse()` + heavy dual haptics at `580 ms`) after `Crouch()`. Verified visually in `r5_fix2_brut_3p_kick.png`.
   - Bruticus flamethrower reticle doubled in size (`0.068f -> 0.135f`).
3. **Bruticus & General Held/Thrown Physics — Anti-Prop-Surfing, Heavier Gravity, No Mid-Air Spin & Live Held Combat ([pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp))**:
   - Anti-prop-surfing capsule footprint clamp (`safeR = 260 uu` Bruticus / `78 uu` normal, floor clearance `+85 / +22 uu`, clears `pawn->Base` if standing on held actor) eliminates HL2-style crouch-under-feet sky launches.
   - Gravity raised (`1450 -> 4400 uu/s²` Bruticus, `980 -> 2250 uu/s²` normal) + Havok extra downward pull (`1900 / 850 uu/s²`), angular velocity clamped `<= 5.5 rad/s`, and ballistic fallback syncs `EngineRBSetPosition/Velocity/AngularVelocity` to stop mid-air spinning/hovering.
   - Live held-enemy & weaponized-prop combat: active Vortex rotor shield slices held enemies & chunks without releasing; clapping two held enemies together explodes both; smashing a held enemy with the other hand/weapon or into walls/floors damages/kills them; swinging held steel beams/chunks bashes enemies & destructibles live.
4. **Melee 2-Hit & Vanilla Impact ([pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp))**:
   - Fixed `PawnReadHealth` (UE3 `Engine.Pawn.Health` / `HealthMax` are `IntProperty`, not float). Hit #1 on fresh full-HP enemies (`> 58% hpMax`) caps damage at `45% hpMax` + ensures `_CanPlayHitReaction = 1` + applies crisp grounded knockback shove (`420–620 uu/s`), Hit #2 sends full vanilla `75 dmg` to finish.
5. **Empty Hand Full Arm + Weapon Animations Restored ([body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [weapons.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/weapons.cpp), [common.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/common.h))**:
   - Removed `ArmUp` skip in `ShowFreeArm` — restores full forearm (`ArmUpR` + `ArmLoR`, verified in log `the right arm's own 2 meshes shown: ArmLoR ArmUpR`) with zero left-hand weapon clone (`skipped 2 already-hidden off-hand comp(s)`).
   - Added `WeaponsAnimActive()` (live shot/reload detection) and passed `_Cloud` animations through whenever `_IsPlayingAnimation == 1` OR `WeaponsAnimActive()` (restores ALL fire, reload, swap, empty-hand, and wrist-dock `0.26 s` morph animations while keeping walk/run/idle rigid).
6. **Lever `classTab` Slot-Reuse Bug (Code Audit!), Non-Hijack & Vanilla Stiffness ([lever.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/lever.cpp), [plant.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/plant.cpp), [fuse.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/fuse.cpp), [grenades.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/grenades.cpp), [pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp), [camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp))**:
   - Fixed stale `cid & 0x1FFF` class cache bug across ALL 5 modules (`lever`, `plant`, `fuse`, `grenades`, `pull`) by validating `UClass*` pointer identity per slot — prevents checkpoint/streaming `classTab` slot reuse from filling `g_levers[]` with random actors.
   - Added `LeverNearPlayer()` blocking climb grabs near levers; restored exact vanilla `PullDuration` heaviness (`rate = 1.0f / dur`, finish at `0.96f`, slow pre-attach stiffness).
7. **Climbing Polish, Removed Push-Up Vault, Bruticus No-Climb, Hanging Legs Locked Under Head, Det-Pack No Freeze & Turret Turn Sync ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [plant.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/plant.cpp), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp))**:
   - Removed Section E bare-hand push-up vault (caused violent vertical jitter), disabled climbing & pushback for Bruticus/Grimlock, rejected interactive/volume/prop climb targets (`isForbiddenClimbActor`), and added `1.2 cm` hand deadzone + smooth damping for jitter-free grip-climbing.
   - Locked hanging/climbing legs strictly under `headW.xy` & `headYawRad` (`effAirW = 1.0f`, zero spine `targetYaw`) so swinging the right hand never pulls legs sideways.
   - Cleared `PlayerController.IgnoreMoveInput` immediately after det-pack placement (`plant.cpp`) to eliminate post-plant movement freeze; synced mounted turret right-stick turn 1:1 with the turret's actual mechanical yaw delta `dTy` (`±15°` clamp).
8. **1P Limb-Morph Transformation & Immersive Mode Removed ([body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp), [config.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/config.cpp), [debug.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/debug.cpp), [default_ini.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/default_ini.h))**:
   - Cut Immersive Visor (`BuildTransformVisor`) and Immersive Camera (`ImmersiveHeadRot` / `ImmersiveTiltAngle` / `Immersion` preset) completely.
   - Default `TransformMode = 1` (**`1P Конечности` / `1P Limbs`**): stays in 1P (no fly-out, no visor), hides ONLY torso/chest/head via `HideRobotTorsoKeepLimbs` while keeping arms & legs visible as they fold, and smoothly deploys the vehicle chassis over `p = 0.45..0.92` (`r5_swin_xform_mid1.png` -> `r5_swin_xform_mid2.png` -> `r5_swin_xform_veh.png`). Modes: `0 = Классика`, `1 = 1P Конечности`, `2 = 3P Обзор`.
9. **Multi-Level Verification & Clean End-State**:
   - Verified across `L04c` (Swindle + Bruticus), `L06_Megatron_BASE_m`, and `L08b_GrimlockSmash_BASE_m`: 0 crashes, 0 exceptions.
   - `TFOC_PROCS=0`, `CameraMode=1` in `BinariesVR\tfocvr.ini`, clean user saves restored & verified (`LIP.checkpoint0.sav` MD5 `B8B9879C9FBA950D278BD8467AC90D22`, `LIP.transprofile` MD5 `7D37F6BDC03438F022BC00D03586701D`).

## Real-Headset Playtest Round 4 Regression Triage (5 Critical Fixes: Left-Hand Weapon Clone, `TFOC.exe+375CF2` GC Crash, Floor Clipping / Ledge Grapple Drop, Broken Checkpoints/Triggers & 1:1 Bare-Hand Push-Up Vaulting), 2026-11-24

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `B583BFB0F042693C058EB6A5AE3999BFE6C6457685D6F2F38B2A36B250EC6828`).

1. **Duplicate Weapon Appearing Inside Left Hand After Hovering Wrist Dock ([body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp))**:
   - Root cause: `HmWeapon._WeaponMeshes` holds TWO meshes (`[0]` = active right-hand weapon with `HiddenGame=0`, `[1]` = game-hidden left-hand shoulder-swap copy with `HiddenGame=1`). In `SetEmptyHandWeaponHidden`, `s_hidWepComps[s_hidWepN++] = wc[ci]` ran *outside* `if (!(hv & s_wHidMask))`, so exiting wrist-dock empty-hand cleared `HiddenGame=0` on BOTH meshes — spawning a copy of the gun inside the left forearm/hand!
   - Fix: Track and restore ONLY components that were actually visible (`!(hv & s_wHidMask)`) before empty-hand hid them.
   - Verified live in MockXR on `L04c` Swindle (`fix5_01_during_wrist_hover.png`, `fix5_02_after_wrist_both_hands.png`, log `body: empty hand hid 1 visible weapon comp(s) (skipped 1 already-hidden off-hand comp(s))`): left hand stays 100% empty and clean after hovering & leaving the left wrist dock.
2. **Game Crash (`0xC0000005` at `TFOC.exe+375CF2` / `0xC0000409`) & Static `bFixed=1` Havok Corruption ([engine.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/engine.cpp), [camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp))**:
   - Root cause (x86 disassembly of `TFOC.exe+375CF2`, `+5CBC60`, `+5C18D0`, `+788730`): `UCylinderComponent::InitComponentRBPhys(1)` (`+788730`) destroyed the pawn's live `BodyInstance`, allocated an unrooted `bFixed=1` `URB_BodyInstance` mid-render, corrupted floor/trigger physics, and crashed `FArchiveRealtimeGC` during `CollectGarbage` (3 identical crashes in Windows Event Log). Meanwhile `UTnCylinderComponent::SetCylinderSize` (`+5CBC60` -> `+5C18D0`) ALREADY updates the native Havok cylinder shape inside `APawn::SetCollisionSize`!
   - Fix: Completely removed `InitComponentRBPhys(1)` from `EngineRebuildCylinderRB` / `EngineFlushPendingCylinderRB`; `setCylFor` now uses a single clean `EngineSetPawnCollisionSize(pawn, r, h)` call.
   - Verified live across 3× consecutive Swindle↔Bruticus `SkipToCheckpoint` jumps on `L04c` + full level transition `L04c -> L06_Megatron_BASE_m -> L04c` + Megatron `TnTankForm` transform & drive (13,800+ frame pairs at exact floor `Z=1986.9`): 0 crashes, 0 exceptions.
3. **Floor Clipping & Ledge Grapple Void-Drop (`Z=-53397`) ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp))**:
   - Root causes: (a) `TnLedgeGrappleMove` interpolates with `Velocity == 0`, so the speed heuristic (`spd < 120`) prematurely called `Deactivate()` mid-air (`landedFlag=0, d2=161`) and dropped the player into the void; (b) `UpdateTightWallCollision` inflated `CollisionRadius 28 -> 175` mid-grapple when `CameraSpecialMove()` became active; (c) Section B Telescopic Capsule called `SetCollisionSize` + `FarMoveActor` every frame on micro-jitter and expanded `newH` BEFORE moving the pawn upward (jamming feet beneath floor geometry).
   - Fix: Require strict `landedFlag == 1` for `TnLedgeGrappleMove` unlock; added `g_anyGrappleActive` so hitbox never inflates mid-grapple; gated ground telescopic shrink to genuine deep crouch (`crouchDropUU >= 0.30*ws` with `14 uu` hysteresis) and enforced safe resize order (**move UP first** before expanding `newH` when standing; **shrink first** then clamp `dstZ >= groundHitZ + newH + 2.0f` when crouching).
   - Verified live on `L04c` with 3× rapid deep crouches + stand-ups + corridor walk (`fix5_03_after_crouch_walk.png`): rock-solid deck Z, zero floor clips.
4. **Checkpoints & Triggers Not Firing When Walking Through Them ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [engine.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/engine.cpp))**:
   - Root cause: Per-frame `APawn::SetCollisionSize` (`+0x64F7E0`) & `FarMoveActor` spam in Section B continuously cleared/rebuilt `pawn->Touching` every frame, preventing `TriggerVolume` / `Checkpoint` `Touch()` events from firing (compounded by `InitComponentRBPhys(1)`).
   - Fix: Eliminating per-frame Section B resize jitter and removing `InitComponentRBPhys(1)` restored native UE3 `Touching` tracking.
   - Verified live walking down `L04c` `Checkpoint_9905` corridor: `kismet: SeqAct_SetActiveCheckpoint SeqAct_SetActiveCheckpoint_6680 in L04_CHECKPOINTS ran (1)` and `SWINDLEFALLS_GRAPPLEBACKUP` triggered cleanly on walk-through.
5. **1:1 Boneworks Bare-Hand Push-Up Vaulting (Without Grips) ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp))**:
   - Root cause: Previous ramp-fix had nerfed push-up to `1.5 uu/tick` while still in `PHYS_Falling` (immediately canceled by `-3200 uu/s²` gravity!), and `WallStop`'s diagonal `head -> target` ray hit vertical crate fronts instead of crate tops when pressing palms downward.
   - Fix: Kept top-surface normal in `WallStop` (`hn.z > bestN.z`); added **Method 2 vertical top-support probe** (horizontal clearance check above crate lip -> vertical downward sweep `topStartZ -> wantHandW[h]` covering up to `78 cm` full arm stroke for BOTH bare left hand and right weapon hand, rejecting ramps `< 0.62/0.68`, ceilings, and own floor) + true **`PHYS_Flying` palm weight support** (`pushUpPhysActive` with unconditional `PHYS_Falling` restore on release/exit) and `1:1` upward lift strictly capped at `supportPos.z + 22 uu` (zero ramp sky-rocket).
   - Verified live on `L04c` `Checkpoint_9905` yellow waist-high pipe (`fix5_15_pipe_flush_before.png` -> `fix5_16_pipe_pushup_peak.png` -> `fix5_17_pipe_released.png`): pressing hand downward WITHOUT grip lifted Swindle `+246 uu` over the pipe top (`feetToTop 383 -> 137`, `physloc: bare-hand push-up vault active`), and lifting the hand returned cleanly to `PHYS_Falling` (`landing spring impact (fall=1125 uu/s)`).
- **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1` in `BinariesVR\tfocvr.ini`, live user saves restored & verified (`LIP.checkpoint0.sav` MD5 `B8B9879C9FBA950D278BD8467AC90D22`, `LIP.transprofile` MD5 `7D37F6BDC03438F022BC00D03586701D`).

## VR Transformation Overhaul (`[VR] TransformMode` 0–3: 1P Cockpit / 1P Pure / 3P Orbit / Classic), 2026-11-24

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `604E59109944209DAD0CB8D30DC4230EB7E93810F774C3744B8CCE9D3B92AE6A`).

1. **Root Cause Eliminated ([body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [weapons.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/weapons.cpp))**:
   - Previously `WeaponsBodyWeight()` dropped to `0.0` in the first `0.25 s` of transforming and `HookCompose` returned early on `bw <= 0`, un-hiding the robot's head/neck/chest directly inside the lenses while `g_robotComp` and `g_vehComp` performed a mid-air origami somersault through eye level.
   - Fixed `bw <= 0` so head/neck/chest remain hidden whenever transforming in 1P, and added atomic transformation telemetry (`WeaponsTransformProgress()`, `WeaponsTransformEnvelope()` with `0.08 s` rise / `0.18 s` tail, `WeaponsTransformToVehicle()`, `WeaponsTransformDuration()`).
2. **4 Switchable VR Modes (`[VR] TransformMode = 0 | 1 | 2 | 3`, default `1`, live VR Settings Menu Tab 0 Page 1 + `xformmode [0..3]` debug cmd) ([config.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/config.cpp), [default_ini.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/default_ini.h), [debug.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/debug.cpp), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp))**:
   - **`1` = `1P Кокпит` / `1P Cockpit` (DEFAULT)**: Uniform topology-preserving **Origami-Retract** on both `g_robotComp` and `g_vehComp` (`p = 0.00..0.08` smooth retract below chin/floor, `0.08..0.82` 100% clear view with zero stretched triangles or wheels in view, `0.82..1.00` smooth deploy of vehicle hood / robot arms), ceiling-safe **1P upper/forward eye arc** (`+0.24 m` up, `+0.12 m` fwd), synchronized **`NearClip` breathing pulse** (`30 -> ~105 uu -> 30`), head-locked **`256×256` Peripheral Cybertronian Optical-Switch Visor** (`xr.viewSpace`, central ~68% strictly 100% transparent, Energon Cyan brackets Robot→Vehicle / Amber-Gold brackets Vehicle→Robot + 7-segment lateral lock-in progress ticks + horizon anchor notches), and **3-Phase Mechanical Servo Haptics** (joint unlock click -> alternating L/R hydraulic cascade -> heavy lock-in thump scaled for Grimlock/Bruticus).
   - **`2` = `1P Чистый` / `1P Pure`**: Identical clean 1P origami-retract + eye arc + `NearClip` pulse + 3-phase servo haptics, with **zero visor overlay**.
   - **`3` = `3P Обзор` / `3P Orbit`**: Smooth level-horizon 3P pull-back (`2.95 m` behind, `+0.78 m` up; scaled to `3.40 m / 0.90 m` for Grimlock T-Rex and `5.00 m / 1.35 m` for Bruticus; wall-collision safe via `WorldWallSweep`) over `t = 0..0.26`, holds full stereo-3D view of the complete transforming robot/vehicle (full head & torso visible!) over `t = 0.26..0.74`, then flies smoothly back into 1P over `t = 0.74..1.00` + 3-phase haptics.
   - **`0` = `Классика` / `Classic`**: Original camera behavior with the `bw == 0` head-hide bug fixed.
3. **Live MockXR Visual Verification**:
   - Verified on **Swindle (`L04c`, Car)** and **Megatron (`L06`, Hover-Tank)**: `1P Кокпит` (`v2_02`, `v2_03`, `v2_09`) and `1P Чистый` (`v2_04`) confirmed 100% unobstructed central view with zero wheels or polygon shards, Energon Cyan (`v2_02`, `v2_09`) and Amber-Gold (`t1`) peripheral visors verified crisp, `3P Обзор` (`v2_05` Swindle Car, `v2_10` Megatron Tank→Robot) verified full stereo-3D character transformation & clean return to 1P, and VR Settings Menu Tab 0 Page 1 (`v2_01`) verified `Трансформация (VR режим)` (`◂ 1P Кокпит ▸`) immediately visible without scrolling.
- **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1` in `BinariesVR\tfocvr.ini`, live user saves restored & verified (`LIP.checkpoint0.sav` MD5 `B8B9879C9FBA950D278BD8467AC90D22`, `LIP.transprofile` MD5 `7D37F6BDC03438F022BC00D03586701D`).

## Autonomous Overnight Polish & Live MockXR Audit (7 Extra Fixes on Top of Round 3), 2026-11-24 (02:00)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `1665854E68926B35E6A6BCACE90D00AB7306BEB48CF06636B0A59BF79AE8B9CC`).

1. **Melee Double-Hit, Teleport Velocity Spike, Corpse-Beating & Friendly-Fire Fixed ([pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp))**:
   - Live MockXR testing on `150 HP` enemies caught why single punches could still 1-shot (`150 -> 0` and `-150`): both hands fired `1 ms` apart (`75 + 75 = 150`), yaw/teleport jumps spiked hand velocity to `8.7 m/s`, and dead/friendly pawns were not filtered.
   - Added a **580 ms per-target hit-reaction lock** for standard Cybertronians, teleport/snap-turn velocity spike guard (`pJump > 0.65*ws`, `yJump > 0.28 rad`, `stepLocal > 0.45*ws`), `PawnIsDead()` (`Engine.Pawn.health <= 0`), and `IsFriendlyPawn()` (`PlayerReplicationInfo -> Team -> TeamIndex`).
   - Verified live on `L08a` `SS1B` hostile `TnHtnAiPawn_11856` (`150 HP`): Punch #1 dealt exact vanilla `75` (`150 -> 75`, enemy stayed alive and fought back!), Punch #2 `649 ms` later finished it (`75 -> 0`), and Punch #3 on the dead body dealt `0` (zero corpse beating).
2. **Bare-Hand Push-Up Vaulting Slope Sky-Rocket Fixed & Wired to Telescopic Capsule ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp))**:
   - Live MockXR walking up a sloped `BlockingVolume` (`N=(0.80, -0.27, 0.54)`) caught an elevator feedback loop (`Z: 1282 -> 3191`). Restricted bare-hand push-up strictly to genuine horizontal top surfaces (`wallN.z >= 0.68`, downward-dominant `wp.z > 0.045*ws && wp.z > 0.85*wpXY`, `pos.z <= headZ - 0.10*ws`), capped vertical lift at crate top (`pawnBottomZ < supportPos.z + 14 uu`), removed free `+70..+700` upward velocity injection, and wired `g_pl.pushUpTuck` into Section B bottom-up capsule leg tuck. Verified live on `L06`: walking 6.5 s into walls/ramps triggers zero false lift; pressing bare palm onto flat crate tops still vaults smoothly.
3. **Bruticus Strain-to-Rip-Off (`TnDamageTypeBruticusMelee` `2500 dmg`) & Ballistic Throw Fallback ([pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp))**:
   - Surgical Strain-to-Rip-Off previously passed `isTitan=false` without `overrideDamageType`, sending `TnDamageTypeMelee` (`950 dmg`) which heavy Bruticus steel destructibles ignored. Passed `overrideDamageType = BruticusMeleeDamageType(true, false)` and `2500 dmg` (still single-target, no AoE splash), and raised Havok slow-RB ballistic fallback ratio `0.12 -> 0.28`.
   - Verified live on `L04c` `checkpoint 3023` (`TnStaticDestructibleActor_207`): `TakeDamage dmg=2500 dt=TnDamageTypeBruticusMelee -> caught ripped chunk 36996900 (rb=1) in 20 ms -> threw at 3591 uu/s (ratio=0.78)`. Also confirmed rigid 1:1 chunk follow (`-23° -> +23°` exact mirrored tracking).
4. **Singularity-Free Hanging Legs (`±85°` Gaze), Direct Floor Pickup Grab, Cutscene Hitbox Stability & Clean Log ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp))**:
   - Made `CameraHeadYaw()` singularity-free at extreme vertical pitch via `rightPerp = (ry, -rx)` blending and aligned hanging `kneePoleW` to `hangFwdW` (`mock_hang_lookup85.png` / `mock_hang_lookdown85.png` verified identical calm tucked legs at `±85°`).
   - Added direct close-range floor hand-grab (`<= 0.38*ws`) for settled physical pickups (`picked up physical pickup 579D2300 directly from floor with hand 0 -> released -> settled & frozen on floor`).
   - Verified end-to-end chest-flush (`0.3 m`) `L04c` Det-Pack plant (`checkpoint 9905`: `took 0.3 s -> attached to TnPlayerPawn 0.4 s -> back on site 1.2 s -> detonated -> 1P CINE_SwindleDoorBlast -> gameplay 1P`, zero climb hijack, zero `attach timeout`), edge-triggered wall climb (pre-held Grip ignored -> fresh press grabs), Bonelab sprint cancel on `RT`/`LT`, and cross-level regression sweep across `L01`, `L02a`, `L04b`, `L04c`, `L05`, `L06`, `L08a`, `L08b` (Grimlock), and `L09` (Final Fight) with zero crashes and zero `stereo PP` log spam (`g_bodyInit` added to `wantTight`/`canPhysLoc`, DOF clamp logged once per level/scene).
- **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1` in `BinariesVR\tfocvr.ini`, live user saves restored & verified (`LIP.checkpoint0.sav` MD5 `B8B9879C9FBA950D278BD8467AC90D22`, `LIP.transprofile` MD5 `7D37F6BDC03438F022BC00D03586701D`).

## Real-Headset Playtest Round 3 (17 Fixes: Megatron Tank P0 + Thread-Safe Havok RB, 1P/3P Cutscene & Close-DOF Polish, Mounted Turret Stick Turn, Native Melee Reactions, Swindle Empty Hand & Wrist Dock, Bare-Hand Push-Up Vault, Edge-Triggered Climbing, Hanging Legs, Weapon Swap Anim, Sprint Cancel, Det-Pack Plant, Bruticus Native Shield/Flamethrower/1:1 Grabs, Physical Full-HP Pickups, No Melee Indicator), 2026-11-24 (01:20)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `58E8B0C0FC94F4899D69C9E4A6810F0A8A4AD9CEB642C68E11A0F7592327598D`).

1. **P0 Megatron Tank Physics & Thread-Safe Post-Tick Havok RB Rebuild (`camera.cpp`, `engine.cpp`, `common.h`)**:
   - Root cause of `TnTankForm` launching into the ceiling (`5809 uu/s`): leaving tight hitbox already inside `WeaponsVehicleForm()` overwrote `TnTankForm`'s hover-tank collider back to robot `175×250 uu` cylinder; additionally calling `UCylinderComponent::InitComponentRBPhys` synchronously inside `HookFillCameraCache` (`TickGroup_DuringAsyncWork`) raced Havok's async worker threads (`C0000005` in `hkFreeListAllocator::blockFree` / `EIP=DEDEDEDE`).
   - Excluded `WeaponsTransforming()` from both `wantTight` and `canPhysLoc`, skipped robot cylinder restore when already in `WeaponsVehicleForm()`, and deferred `InitComponentRBPhys` into `EngineFlushPendingCylinderRB()` at the top of `HookViewportDraw` (strictly post-`UWorld::FinishPhysics()`, when Havok is idle). Verified live in MockXR on `L06_Megatron_BASE_m`: drove 5,025 uu and boosted cleanly at exact floor Z (`237 -> 229 -> 154 -> 158`) with zero launch, zero ceiling hit, and 4 consecutive `SkipToCheckpoint` jumps on `L04c` with zero crashes.
2. **Self-Body Collision Disabled, Wristwatch Dock Overlap & Swindle Empty Hand Parts/FX (`camera.cpp`, `body.cpp`, `vr.cpp`)**:
   - Disabled self-body & hand-to-hand collision (`ResetSelfBody()`), letting hands pass cleanly through each other and the torso.
   - Added atomic gun ↔ `ArmLoR` visibility swap in `ArmsIK`, wrist dock dwell hysteresis (`60 ms` on / `180 ms` off), full hiding of all `weapon->Components` + gun-side `ParticleSystemComponent`s on `robotComp->Attachments`, and continuous `_Cloud` collapse using `rawWeapon` while `putAway` is active. Verified visually on Swindle (`mock_swindle_after_wrist.png`, `mock_swindle_empty_hand.png`): zero weapon-over-hand overlap and spotless Empty Hand.
3. **Boneworks Bare-Hand Push-Up Vaulting, Edge-Triggered Climbing & Hanging Legs Orientation (`camera.cpp`, `body.cpp`)**:
   - Lowered bare-hand upward press threshold (`0.028 * ws`, `wallN.z >= 0.35`, excluding standing floor), detached `Actor.Base` + `PHYS_Walking -> PHYS_Falling` with upward boost + forward ledge glide + leg tuck so players can push up onto crates/ledges without holding grips.
   - Wall/ledge climb grab now strictly requires a fresh Grip edge (`<= 180 ms`) and is blocked/released whenever `PlantBusy()` is active.
   - Hanging/climbing legs stay tightly aligned beneath the head (`bodyYaw` within `±18°` of head, `hangLen=0.62`, zero `PHYS_Flying` velocity spin or spine wobble).
4. **Authentic Native NPC Melee Reactions, Restored Weapon Swap Anim & Sprint Cancel on Fire/ADS (`pull.cpp`, `body.cpp`, `vr.cpp`)**:
   - Added `BodyVanillaMeleeAttack(dmg, dt, mom)` reading live `TnMeleeSet.Attacks[0]` (`dmg=75`, `TnDamageTypeMelee`, `mom=106066`) and ensured `TnPawn._CanPlayHitReaction=1`; standard Cybertronians call `EngineTakeDamage` directly with full vanilla momentum and NO artificial airborne `LaunchActor`, so NPCs play native stagger/knockback/flip/fall reactions (`L04c` hostile `TnHtnAiPawn_11870`: `50 -> -25`, `-75` exact vanilla damage + `1.1 m` native knockback).
   - Restored Cybertronian fold/unfold weapon swap animation via `VRWeaponSwapAt()` + `s_wepSwapAt` while keeping idle/walk/jump rigid.
   - Firing (`RT > 45`) or aiming (`LT > 90`) immediately drops Bonelab sprint back to normal walk speed (`0.05 s` decay).
5. **1P/3P Cutscene Calibration, Zero Close-DOF Blur, Mounted Turret Right-Stick Turn & Det-Pack Plant (`camera.cpp`, `vr.cpp`, `plant.cpp`)**:
   - Added `pcViewPlay` (eliminates 1 s 3P running gap after `L04c` det-pack), expanded `nearCam`/`BodyPuppetHead` to `4500/6500 uu` (fixes `2505 uu` 3P flicker on Swindle turret mount), added `320 ms` 1P handoff grace across pawn ↔ puppet swaps (`L05_Starscream_VIG_m`), removed `totalCuts >= 4`, and protected `vig`/`design`/`starscream`/`shockwave`/`soundwave`/`swindle` scenes from auto-3P.
   - Guarded `RightEyeLocalPlayer()` & `UpdateStereoPostProcess()` against pre-`GObjects` boot caching, zeroed `DOF_MaxNearBlurAmount` (`1.00 -> 0.00`) every frame and disabled cutscene DOF (`bEnableDOF=0`, `DOFEffect.MaxNearBlurAmount=0`).
   - Wired right-stick turning on mounted turrets to `VRTurretAddBodyYawTurn(turn)` + `±25°` body-yaw / `±35°` aimY mechanical-stop clamping (`L04c` Dropship Rocket Turret turned `90.0° -> 99.6°` right cleanly without over-spinning body).
   - Fixed `L04c` Det-Pack `attach timeout`: `PlantBusy()` blocks wall-climbing with zero 1-frame gap, `Placed()` resets accidental `PHYS_Flying -> PHYS_Falling`, and `HoldUpdate()` checks the true wall plane at `g_show.spot` (`inFront > 8 uu`, `tw = p` fallback) for chest-flush Boneworks standing distance.
6. **Bruticus Native Vortex Rotor Shield, Flamethrower After Empty Hand, 1:1 Chunk Grabs, Physical Full-HP Pickups & No Melee Indicator (`body.cpp`, `pull.cpp`, `vr.cpp`, `common.h`, `default_ini.h`)**:
   - Reverted Bruticus Vortex Propeller Shield to exact native forearm placement & native scale (`L_ClavRobo01_XT` pre-IK local pose restored at `1.0×` arm scale, `Heliblade_Shield_FX` `AbsoluteScale=0, Scale=1.0`, `mock_bruticus_shield_active.png`) with clean left-arm IK.
   - `AlignBruticusFlamethrowerFX` scans live `comp->Attachments` every frame instead of sticking to a stale pooled PSC (`mock_bruticus_flame_after_empty.png`: 1:1 VR aim preserved after Empty Hand round-trip).
   - Added `ProtectChunk(actor, holding)` (`LifeSpan`, `bDestroyOnImpact=0`, `CanBeDeleted=0`, `CurrentDeresTime=0`), `500 ms` `isRipCatch` chunk-catch window, reach-speed smash guard (`< 3.6 m/s`), and crisp 1:1 rigid hand tracking (`L04c` Bruticus verified: `gripped destructible -> caught ripped chunk 4F99A100 (rb=1) into left hand`).
   - Added 16-slot `PickupProp` physics pool: pulled full-HP/ammo pickups stay held 1:1 while Grip is held, drop & bounce under swept gravity, remain re-pickable, and freeze/sleep once settled for 0 CPU (`L06` Megatron verified: `became physical prop -> settled & frozen on floor -> re-pulled off floor`).
   - Removed 3D melee cooldown indicator arcs, menu row, and early-swing buzz (`MeleeIndicator=0`).
- **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1` in `BinariesVR\tfocvr.ini`, live user saves intact (`LIP.checkpoint0.sav` MD5 `B8B9879C9FBA950D278BD8467AC90D22`, `LIP.transprofile` MD5 `7D37F6BDC03438F022BC00D03586701D`).

## Real-Headset Playtest Round 2 (True Boneworks Hitbox via APawn::SetCollisionSize + Havok RB, Weapon-Aim Grapple Hook, Rigid Weapon Lock, Empty Hand + No-ADS, Rock-Solid Climbing, Vanilla Melee Parity, Pickup Flight Arc, Upright Wristwatch & Bruticus Overhaul), 2026-11-23 (23:35)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `B9426862B4D639C417E0F456417E82B5FB1FCCA1A43B0E8152AB257C2C6AF89B`).

1. **P0 True Boneworks Wall-Flush Hitbox (`engine.cpp`, `camera.cpp`, `common.h`)**:
   - Disassembly of `UWorld::MoveActor` (`0098A00D`) & `UWorld::FarMoveActor` (`00867288`) proved both read cached int32 fields `pawn+0x220` (`GetCollisionRadius`, `fild dword ptr [ecx+0x220]`) and `pawn+0x21C` (`GetCollisionHeight`) rather than `UCylinderComponent->CollisionRadius` alone.
   - Added SEH-protected `EngineSetPawnCollisionSize(pawn, r, h)` calling `APawn::SetCollisionSize` (`vt+0x17C`, RVA `0x7DF3F0`) + syncing `pawn+0x220/+0x21C`, paired with `EngineRebuildCylinderRB(cylComp)` (`UpdateBounds` `vt+0x1E4` + `InitComponentRBPhys(1)` `vt+0x138`, RVA `0x788730`) to rebuild the Havok `hkpCylinderShape`.
   - Shrunk live movement + Havok radii: standard Cybertronians `175 → 28 uu` (~11 cm), Grimlock `→ 55 uu`, Bruticus `650 → 95 uu` (~10.4 cm). Verified live in MockXR: Megatron walked nose-to-wall down to **`0.1 m`** (`megatron_wall_flush.png`), Bruticus walked flush to deck bulkhead (`0.2 m`, `bruticus_bridge_walk90.png`) and right up to the **Deck Bridge** (`0.6 m`, `bruticus_at_bridge.png`).
   - Deepened crouch floor reach (`-0.72 * standHeightM`), fixed Bruticus `savedHeight` (`>= 1000 uu` -> floor-matched scale `911 uu/m`, arm reach `546 uu`), and expanded floor prop/debris grab reach (`pull.cpp`, `0.62..0.95 * ws`).
2. **True Weapon-Aim Grapple Hook (`camera.cpp`)**:
   - Disassembled `UTnGrappler::Update` (`00A012E0`) -> `UTnGrappler::FindBestGrappleTarget` (`exe+0x208C50`), proving it reads `PC->Location` (`+0xE4`) & `PC->Rotation` (`+0xF0`) directly (head gaze from `HookSetFromPOV`) instead of `GetCameraViewPoint`.
   - Hooked `UTnGrappler::FindBestGrappleTarget` (`exe+0x208C50`) to temporarily substitute `g_aimPov` for `PC->Location/Rotation` strictly during target search and restore immediately. Verified live on Swindle (`L04c tag:13A`, `verify_round2c.log`): `HEAD=+55° / GUN=0°` stays **LOCKED** (`TnLedgeGrappleTargetComponent_5830`); `HEAD=0° / GUN=-55°` **CLEARS** (`00000000`).
3. **Zero Hand/Weapon Jitter, Instant Empty Hand + No ADS Scope, Climbing, Vanilla Melee, Pull Arc & Upright Wristwatch (`camera.cpp`, `body.cpp`, `weapons.cpp`, `vr.cpp`, `pull.cpp`)**:
   - `WallStop` switched from world-space smoothing to controller-relative `pushOff` (strictly zero in free air), and `PlaceGunPieces` rigidly locks weapon cloud pieces to `g_gunShape` outside genuine `<700 ms` swaps -> zero walking hand jitter and zero weapon animation/lag during jumps.
   - Removed broken `ForceNoWeapon` toggle (`weapons.cpp`), enabled instant `0 ms` Empty Hand (`body.cpp` `PrimitiveComponent.HiddenGame` + bone shrink with clean restore on leaving 1P), and suppressed `bLeftTrigger` ADS scope when `VRRightEmpty()` (`empty_hand_lt_clean.png`).
   - Stabilized climbing (`PHYS_Flying` + cleared `Actor.Base` + zeroed vel/accel + guaranteed `PHYS_Falling` restore watchdog; `+131 uu` climb with zero ground-snap) and disabled climbing on Bruticus & Grimlock (`climbing=0(0,0)`).
   - Exact vanilla melee balance (`BodyVanillaMeleeDamage()` reading live `TnMeleeSet.Attacks[0].Damage` + single-target `TransGame.TnDamageTypeMelee` in `pull.cpp`, never using `TnDamageTypeBruticusMelee` on normal characters).
   - Restored visible distance-pull flight arc (`MoveActor` along quintic curve, hiding only pedestal `baseMeshes`).
   - Fixed upside-down wristwatch (`BuildWristDock`: `wU = wN x wR` with `dot(wU, headUp) < 0` 180° roll guard).
4. **Bruticus Polish (`body.cpp`, `vr.cpp`, `pull.cpp`)**:
   - Flamethrower hides right hand & fingers smoothly (`IsUnder(i, A.hand)`) and launches `FlamethrowerTorch_FX` / `FlameSocketLocation` cleanly from the forearm barrel tip (`~419 uu` ahead of wrist, `bruticus_flame_fixed.png`), restoring the silver hand on Empty Hand (`bruticus_empty_hand.png`).
   - Massive outer-forearm Vortex Propeller Shield (`shieldAim = Nrm(-0.94*hrC + 0.34*hfC)`, blade roots welded to `hubScale`, `bladeScale=1.70`, `Heliblade_Shield_FX=3.85`, wider `0.95*ws` rotor chop pad, improved left-arm shield IK in `SolveVRArm`, `bruticus_shield_welded.png`).
   - Slower, heavier stomp-kick (`Melee_Combo3b` at `0.72x`, `3.66 s`) with seismic `CameraKickThump(1.35f)` & underfoot shockwave (`1380 ms`) synced within `19 ms` of `Shield_Slam_Brute_FX` (`1415 ms`).
- **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1` in `BinariesVR\tfocvr.ini`, original saves intact (`C1BDD62B8AC38CCF9252BE161EF2386B`, `DA93A74E31C7D96EB46058AEE5F4407F`).

## Real-Headset Playtest Overhaul (14 Fixes: Bruticus P0 Crash, Self-Body & Hand-to-Hand Physics, Wall Proximity & Stability, 360° Climbing, Jump Inertia, Grapple Weapon Aim, Ship Turret View/Lock, Distance Pull, Crouch Speed/Persistence, Melee Balance, Forearm Wristwatch, Boost Orb), 2026-11-23 (21:49)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `A4EACD48BC3D0F744AD9279DC3519FFDBC5DB0590AAA3C6B76AD0C75735DE4E6`).

1. **P0 Bruticus Crash Fixed ([body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp))**:
   - Diagnosed live Quest 3 crash `0xC0000005` at `TFOC.exe+110831` (`UAnimNodeSequence::IssueNotifies`, reading `[ecx+0x10]` with `ecx=0`): nulling `FAnimNotifyEvent.Notify` left NULL elements that still dereferenced on Bruticus's first walk step. Replaced with in-place `memmove` compaction + `nNum--` on `TArray<FAnimNotifyEvent>`. Verified zero crashes across both `L04c` Bruticus checkpoints (`Deck Engines` & `Deck Bridge`) walking, strafing, kicking (`R3`), and firing flamethrower (`neutralized 117 TnAnimNotify_ImpactDamageSweep`).
2. **Physical Self-Body & Hand-to-Hand Collision ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [common.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/common.h))**:
   - Added analytical zero-glitch `SolveSelfBodyCollision` (tapered chest/abdomen ellipsoid aligned to `BodyVRBodyYaw`, helmet sphere skipped during ADS/scope, symmetric 50/50 bare hand-to-hand collision with clap haptics, bare left hand vs right weapon OBB skipped during `VRTwoHanded()`, bare hand vs opposite forearm capsule, wall-sweep safety clamp, zero pawn velocity coupling, decoupled from `g_wallPush`, and `CameraHandWallContact` palm flattening & finger splay onto chest/hands). Verified live: `selfCol=chest/10.0`, `selfCol=gun/22.8`, symmetric `selfCol=hand/8.9,hand/8.9` (`selfcol_1p.png`).
3. **Close-Wall Proximity (`CollisionRadius 12 uu`), Zero-Jitter Wall Hands & Debounced Haptics ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp))**:
   - Tightened standard `CollisionRadius` to `12.0 uu` (`75` Grimlock, `160` Bruticus) synchronized across `CollisionComponent`, `Pawn.CylinderComponent (+0x3EC)`, `TnPawn._CollisionController (+0x5AC)->_PawnCylinderComponent (+0x2C)`, and `Pawn.CrouchRadius (+0x200)`. Started roomscale anti-wall-clip sweep from guaranteed wall-free pawn XY (`8–11 uu` head skin) and restricted `PhysPushback` strictly to deliberate firm bare-hand pushes (`> 14 cm`).
   - Rewrote `WallStop` to deterministic `head -> target` MoveAndSlide with capped `<= 32°` weapon deflection, critically-damped surface stabilization (`tau=22 ms`, `1.8 mm` resting deadzone), `75 ms` contact hysteresis, and debounced impact haptics (`240 ms` cooldown, `>= 0.45 m/s` approach) eliminating wall jitter & controller vibration.
4. **360° Two-Hand Climbing & Boneworks Jump Inertia ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp), [common.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/common.h))**:
   - Enabled both hands to climb (right hand auto-holsters gun via `CameraClimbHandActive(1)` in `VRRightEmpty()`), expanded `probeClimb` to generous 360° `32 cm` magnetic multi-ray + downward `+18..-32 cm` probe with `48 cm` lip auto-snap allowing grabbing crate sides/ledges/rails/walls, smoother auto-mantle, and `880 uu/s` release fling.
   - Added takeoff horizontal velocity carry (`+16%` sprint-jump carry, `88%` mid-air momentum conservation yielding immediately to Double-Jump/Dash/Hover/walls), IRL stand-up + crouch spring charge-jump up to `1.38× JumpZ`, and weightier landing knee-spring (`82 uu` max dip, `0.68×` eye dip).
5. **Fast Right-Stick Crouch & Cross-Scene Height Persistence ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp))**:
   - Increased stick crouch/stand speed to `1.95× standHeight/s` (`~0.32 s` full travel) and preserved `g_stickCrouchM` across cutscenes, interactions, turrets, vehicles, jumps, and pawn swaps. Verified live: `stick=-1.035 m` preserved 100% through vehicle transform and back, standing up in `0.28 s`.
6. **Grapple Weapon Aim, Distance Pull Fix, Normal Melee Balance ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp))**:
   - Routed `ATnPlayerController::UpdateFocusables` callers (`+1B10E5`, `+45189C`) in `HookGetViewPoint` to weapon `g_aimPov` so grapple target scoring follows gun direction instead of gaze.
   - Fixed `pull.cpp:Scan()` loop bug (`g_round.level++, g_round.actor = 0` paired with `g_round.level--` prevented ever finishing a scan -> `g_count == 0` forever). Verified live: `10 pickups in 6 levels` (`L05`) and `48 pickups in 10 levels` (`L04c`).
   - Rebalanced normal-character physical melee against enemies from `160..420` down to `52..85` (`340 ms` normal cooldown, preventing 1-hit kills on Easy/Normal; Bruticus/Grimlock/Final Duel untouched).
7. **Ship Turret View Height + Handle Lock, Forearm-Aligned Wristwatch, Controller-Centered Boost Orb ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp))**:
   - Raised mounted turret camera (`+0.55 m` up over default `0.35 m`, `+0.15 m` fwd) cleanly above the `L04c` dropship armored shield (`turret_fixed_1p.png`) and locked turret aim (`look stick 0.00 0.00`) until player grips the handles.
   - Exported `BodyWristWatchFrame` (`A.elbow -> A.hand` forearm bone axis + orthogonalized dorsal cuff normal) + `CameraWorldDirToVR` so wristwatch aligns `0.00°` dead-parallel to robot forearm instead of tilted `28°`.
   - Centered vehicle boost 3D gyro-orb directly at the left controller (`grip.position + 1.5 cm Y`) instead of `17 cm` out in front.
- **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1` in `BinariesVR\tfocvr.ini`, original user saves verified (`C1BDD62B8AC38CCF9252BE161EF2386B`, `DA93A74E31C7D96EB46058AEE5F4407F`).

## Boneworks / Bonelab Physical Robot Locomotion & SLZ Marrow Heptabody 7-Point Full-Body VRIK, 2026-11-23 (16:56)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `9E8E53564FB17D42A7E900885D233EF53333CC8613F92154B405687B0E67898D`).

1. **Bonelab Progressive Sprint + Crisp `R3` Dash & 100% Native Movement Ability Preservation ([vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp), [camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [vrprompts.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vrprompts.h))**:
   - Replaced held-`R3` sprint with `[Input] BonelabSprint=1`: activates smoothly after holding left stick fully forward (`>= 0.45 s`), instantly via double-flick forward, or boosted by rhythmic arm-pumping while moving forward; scales real `Pawn.GroundSpeed` (`+0x2EC`) by `+26%..40%` with collision-safe velocity assist and subtle footstep micro-haptics, cancelling immediately on ADS/turn-back/stop.
   - `R3` now always fires a pure crisp `150 ms` `LB` dash (`TnAbilitySprint`) with zero stuck-held sprint; preserves Double-Jump (`TnBuffAllowDoubleJump`), Hover (`TnAbilityHover`), Grapple (`TnAbilityGrapple`), Dodge (`TnAbilityDodge`), Cloak (`TnAbilityCloaking`), Grimlock Stampede, Bruticus Stomp-Kick, Turrets, and Transform.
2. **Telescopic Capsule, Charge-Jump, Landing Knee-Spring, Hand Climbing & Wall Pushback ([camera.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/camera.cpp), [pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp), [common.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/common.h))**:
   - **Telescopic `CollisionHeight` (`EngineSetCylinderSize`)**: top-down crouch compression with overhead ceiling-clearance guard + zero-drift measured `cylDelta` (tracks actual `pawn.Location.z` shift against calibrated standing floor height so full crouch drops eyes 1:1 with zero pop), plus bottom-up mid-air/climbing leg-tuck lifting the cylinder bottom clear of ledges.
   - **Charge-Jump & Landing Knee-Spring**: pressing `A` from crouch imparts a Bonelab spring boost (`+110..275 uu/s` capped at `1.32x JumpZ`), while fall impacts trigger a critically-damped knee-spring dip scaled by character weight class (`Agile 0.78x`, `Standard 1.00x`, `Colossal 1.38x`) and `[Input] PhysWeight`.
   - **Physical Hand Climbing & Auto-Mantling (`[Input] PhysClimb=0/1/2`)**: gripping solid ledges/crates/rails (`1`) or any climbable wall (`2`) locks VRIK hand to the 3D anchor (`CameraClimbHandWorld`), auto-tucks legs (`0.88`), pulls the pawn via checked movement while neutralizing gravity without `PHYS_Flying` soft-locks, suppresses stray `X`/transform gestures while climbing, and imparts clamped release fling momentum on let-go.
   - **Physical Presence (`[Input] PhysPushback=1`)**: hand/weapon wall pushback, roomscale anti-wall-clip, and Havok `PullBodyShoveProps` (`EngineRBSetLinearVelocity`) shoving loose debris/props smoothly out of the legs.
3. **SLZ Marrow / Heptabody-Grade 7-Point Full-Body Procedural VR IK ([body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp))**:
   - Replaced legacy `BendLeg`/`Crouch` with full 7-point procedural rig (`Head` + `3-Bone Spine C_Spine01..03` + `Pelvis` + `2 Arms/Clavicles` + `2 Feet/Knees`):
     - `FindLegs()` bind-pose calibration & singularity-free sagittal plane-locked 2-bone `SolveVRLeg()` eliminating outward combat-stance hip twist and sideways frog/crab knee splay across `0°..165°`.
     - World-space planted feet (`g_foot[2]`) with alternating parabolic Bonelab stepping on turns/roomscale motion (zero foot-sliding), anchored under standing COM during squat counterbalance (`22%` hip pullback).
     - Per-foot `WorldWallSweep` terrain grounding with `±25°` slope ankle alignment and uneven-ground pelvis dip; straight-forward mid-air/climbing leg-tuck and airborne dangle.
     - Multi-bone procedural spine (`C_Spine01..03`) coupling head-over-feet lean, crouch/sprint/landing pitch, AND Marrow Heptabody hand-to-chest reach coupling (twisting/pitching chest toward active hands & gaze), plus clavicle elevation/protraction (`L/R_Arm01_Clav_XB`) on overhead climbing & forward reach.
4. **Config, VR Menu & Debug Command ([config.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/config.cpp), [default_ini.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/default_ini.h), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp), [debug.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/debug.cpp))**:
   - Added 5 `[Input]` settings (`PhysLocomotion=1`, `PhysClimb=1`, `BonelabSprint=1`, `PhysPushback=1`, `PhysWeight=1.0`) exposed in VR Settings Menu Tab 3 and debug command `physloc [status|sprint|tuck|crouch|land|climb|reset]`.
- **MockXR Verified (`scratch/verify_bonelab_locomotion.log`, `scratch/bonelab_loc_verify/*.png`)**:
  - Live UE3 offsets resolved (`col +168 rad +1E8 h +1E4 Vel +FC Phys +6C GroundSpeed +2EC AccelRate +2FC JumpZ +300`).
  - **Bonelab Sprint**: `1231.5 uu` walk vs `1694.8 uu` sprint over `850 ms` (**`1.376x` = `+37.6%`**); `R3` Dash (`LB 150 ms`) = `1673.0 uu` burst.
  - **Telescopic Crouch (`0.85`)**: `cylH=108.0/200.0`, `cylDelta=0.0`, exact full eye drop (`190 → -18 up`), deep parallel-knee Bonelab squat verified in `2_crouch_cyl_3p.png` & `2b_crouch_front_3p.png`.
  - **Charge-Jump & Landing Spring**: `velZ 1580 → 1830` (`+250 uu/s`), automatic landing impact (`fall=1692 uu/s, massW=1.00, hAmp=0.58`).
  - **Hand Climbing**: ledge anchor `(-57439 52441 -576)`, `+194 uu` vertical lift (`Z -809 → -615`), `cylH=116.0/200.0`, `cylDelta=84.0`, `tuck=0.88`, clean landing restore (`4_climb_pull_3p.png`, `3b_air_tuck_front_3p.png`).
  - **Jazz Agile Profile & Double-Jump (`L03b`)**: `GroundSpeed=1350 JumpZ=1955 cylH=155.0`, `massW=0.78`, double-jump landing `fall=1949 uu/s`.
  - **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1`, original saves intact (`C1BDD62B8AC38CCF9252BE161EF2386B`, `DA93A74E31C7D96EB46058AEE5F4407F`).

## Diegetic 3D Cybertronian Melee Cooldown Indicator, Ready Flash, Haptic Click & Audio Cue, 2026-11-23 (15:06)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `E6E38921EA181AE8B15ED6D0E6286B06B72F75F7ED65084A3FC453DFF9E65A18`).

1. **Unified Multi-Source Melee Cooldown Tracking ([pull.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/pull.cpp), [body.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/body.cpp), [vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp), [common.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/common.h))**:
   - Tracks all 5 melee lockout sources lock-free per hand: physical contact strikes (`PullMeleeCooldown`: `175 ms` Bruticus/Grimlock, `220 ms` standard/duel, plus fast early-swing warning + `0.14` dull haptic), Final Sword Duel `DuelSwordSwing` (`280 ms` + `g_duelEarlyAt` early-swing warning) & `R-Grip` attacks, live UE3 `TnMeleeManager._AttackCompleted` recovery (`BodyNativeMeleeBusy`, active even when `ShowBody=0`), Bruticus stomp-kick (`560 ms`), and Bruticus 2-hand ground slam (`1500 ms` both hands).
2. **Diegetic Hand-Mounted 3D Cybertronian Radial Arc + Tactile & Audio Ready Feedback ([vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp), [sound.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/sound.cpp))**:
   - `DrawMeleeCooldownArc` & `BuildMeleeCooldownArcs`: `128×128` premultiplied-alpha OpenXR composition quad (`8.4 cm`, billboarded `5.8 cm` above the dorsal wrist/hand, **100% invisible when ready** = zero HUD clutter).
   - **Recharging (`0% → 100%`)**: 12-segment clockwise Amber→Gold radial ring with additive white-gold plasma spark and sculpted SDF robotic gauntlet fist emblem (or tapered Energon Sword emblem on right hand for Grimlock & Final Sword Duel).
   - **Early-Swing Warning**: Pulses Crimson-Red (`9.2 cm`) + low dull controller vibration (`0.14f, 0.02s`) if the player swings again before cooldown expires.
   - **Ready Transition**: Blazing Energon Cyan full-ring flash (`280 ms` hold-then-fade with expanding cyan shock-halo, `10.2 cm`), crisp ready-tick haptic pulse (`0.24f, 0.026s`) on that exact hand, and subtle synthesized metallic Energon chime (`kSndMeleeReady` in `sound.cpp`, respecting `[Input] TechSound` & `TechSoundVolume`).
3. **Config, VR Menu & Debug Command ([config.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/config.cpp), [default_ini.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/default_ini.h), [debug.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/debug.cpp))**:
   - Added `[HUD] MeleeIndicator=1` (toggleable in VR Settings Menu Tab 2) and debug command `meleecd [hand] [ms]` (negative `ms` previews early-swing warning).
- **MockXR Verified (`verify_melee_indicator.log`, `scratch/melee_cd_verify/preview_polished.png`)**: Confirmed `0` quads at rest, crisp Amber→Gold recharging arc (`0.084 m`), Crimson early-swing warning (`0.092 m`), blazing Energon Cyan ready flash (`0.102 m`), clean return to `0` quads post-flash, `0` `TFOC.exe` running, `CameraMode=1`, original saves intact (`C1BDD62B8AC38CCF9252BE161EF2386B`, `DA93A74E31C7D96EB46058AEE5F4407F`).

## Full-Game VR Prompts, Tutorials & 29 Procedural Cybertronian Vector Gesture Icons Overhaul, 2026-11-23 (14:49)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `FC4B889AEB80B004DBB9FCC57AB1BC7B6B80BE3A390FE260F2295B7342528E17`).

1. **Procedural 2×-Supersampled Cybertronian SDF VR Icon Engine ([vricons.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vricons.h))**:
   - Replaces plain text pills with 29 glowing, anti-aliased Cybertronian SDF vector pictograms rendered natively into `64×64` (icon + crisp RU/EN bottom label) and `32×32` (bold full-frame icon + compact key tag) RGBA buffers: Hand Swing Swoosh (`ВЗМАХ`), Energon/Star Saber Slash (`МЕЧ`), Heavy Fist Smash (`УДАР`), Chest-Spread Transform (`ГРУДЬ/L3`), VR Controller Grip (`ГРИП / X`), Holo Weapon Arc (`ДУГА B/Y`), Execute Finisher (`ДОБИТЬ Y`), Triple-Chevron Dash (`РЫВОК R3`), Bruticus Stomp Boot (`ПИНОК R3`), Tactical Scope / Turbo Boost+Steer / Hex Shield / Vortex Rotor Shield (`LT`), VR Trigger Fire / Grab Claw (`RT`), Ability Star / 2-Hand Ground Slam / Side-Step Dodge (`B`), Left & Right Belt Pockets (`ПОЯС L/R`), Holo Wristwatch (`ЧАСЫ`), Left/Right Thumbsticks, Ship Turret Bank L/R, Menu, Focus, and Teletraan-1 VR Laser (`UI_GFxStore_p.categoryIconDPadXBOX`).
2. **Universal Scaleform String Interception & Complete Campaign Prompt Rewriter ([vrprompts.h](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vrprompts.h), [gfx.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/gfx.cpp))**:
   - Discovered why legacy `SetVariable`/`Invoke` hooks missed HUD prompts: UE3 pushes contextual/tutorial strings via `ObjectInterface::SetMember` and `TnInputCommandToBindingMapper` emits `{ButtonA}..{ButtonBack}` / `{LStick}` / `{RStick}` / `{Dpad*}` (and lowercase `{a}..{dup}` in `[Tutorials]`), NOT `<img Gamepad_*>`.
   - Hooked the single universal Scaleform 3.3 funnel `GFxMovieRoot::GFxValue2ASValue` (`RVA +0xBD8E20`, called by all 10 Scaleform string write paths), fixed `WStr()` for managed `VT_StringW` (`0x45`), and added a `<15 ns` zero-alloc pre-filter.
   - Rewrites all 250 `[ContextualCommands]` (`L01–L09`), `[Tutorials]`, interactions (levers, fuses, detpacks, turrets, ship steering, pickups, Teletraan-1, stealth kills, T.E.C.H. belt, artillery designator, Bruticus, Grimlock/T-Rex, Final Sword Duel, The Choice) in both RU and EN using 100% Flash-font-native glyphs while keeping inline `{Button*}` tokens so custom VR icons appear inside every HUD sentence.
   - Added live context-aware texture hot-swapping across all 38 cached `Texture2D` assets (`UI_GFxButtonIcons_p.*`, `UI_GFxGamepadButtons_p.*`, `UI_GFxHud_p.MarkerAssassinate*`, `UI_GFxStore_p.categoryIconDPad*`) whenever switching between Robot / Vehicle / Turret / Bruticus / Grimlock / T-Rex / Sword Duel or toggling `English` (`gfxicons dump/test/trace/refresh`).
3. **Grimlock & T-Rex Input Parity ([vr.cpp](file:///c:/Program%20Files%20(x86)/Steam/steamapps/common/Transformers%20Fall%20of%20Cybertron/_vrmod/src/vr.cpp))**:
   - Wired `Y` → `XINPUT_GAMEPAD_Y` (`Execute`) and `R-Grip` → `XINPUT_GAMEPAD_B` (`Melee` / `Bite` / `Shield Bash` alongside physical sword swings) on Grimlock & T-Rex, matching the Final Sword Duel and Grimlock tutorials 100%.
- **MockXR Verified**: All 29 icons visually verified in `scratch/vr_prompts_verify/vricons_sheet.png`; live rewritten Russian tutorial + inline custom VR icon verified in `scratch/vr_prompts_live/L01_tut2_mockxr_7661_overlay1.png`; live Vehicle (`profile=1`), Robot (`profile=0`), and Sword Duel (`profile=6`) icon hot-swaps verified in `lever_hud_mockxr_4979_overlay1.png` and `verify_vr_prompts_live.log`; `0` `TFOC.exe` running, `CameraMode=1`, original saves intact (`C1BDD62B8AC38CCF9252BE161EF2386B`, `DA93A74E31C7D96EB46058AEE5F4407F`).

## Wave 2 (Blocks 1–3: Pause/Main Menu VR Launcher, Aligned Wristwatch, 3D Boost Gyro-Orb, QPC Frame Profiler & 600x FindObject Hitch Elimination, Stereo Audit & MotionBlur=0, Comfort Presets & ImmersiveTiltAngle, Full L01–L09 Campaign Audit & Native VR Final Duel Rewrite), 2026-11-23 (13:52)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `1C217F6453124383C70E9409FDA4892BDB0177D378047932358D28256E0D995F`).

1. **Block 1 — Pause/Main Menu VR Launcher, Wristwatch Alignment & 3D Vehicle Boost Gyro-Compass (`vr.cpp`)**:
   - **B1.1**: Removed the `МЕНЮ VR` strip from the wristwatch to eliminate misclicks. Added a docked interactive Cybertronian **«НАСТРОЙКИ VR [Y]»** button directly inside the real Pause Menu and Main Menu (clickable with cyan VR laser + trigger, or via `Y` hotkey); closes cleanly via `Menu`/`B` (verified in `verify_wave2_b1.log`, `pause_btn_mockxr_5121_overlay2.png`).
   - **B1.2**: Re-anchored the wristwatch onto `aimSpace[freeH]` aligned flush to `body.cpp:1971`'s exact dorsal wrist normal (`{ backSign * 0.9578, +0.2873, 0 }`) (verified in `wrist_mockxr_5437_overlay8.png`).
   - **B1.3**: Replaced the flat 2D vehicle boost arrow (`vr.cpp:BuildBoostArrow`) with a 5-quad 3D Holographic Cybertronian Gyro-Compass Sphere (Fresnel shell + 2 counter-rotating amber-tick rings + crossed 3D double chevron) (verified in `boost_orb_mockxr_5786_overlay2..6.png`).
2. **Block 2 — Performance Profiler, Hitch Elimination, Stereo Audit & Comfort Presets (`engine.cpp`, `designator.cpp`, `camera.cpp`, `vr.cpp`, `body.cpp`, `config.cpp`, `default_ini.h`, `debug.cpp`)**:
   - **B2.1**: Added built-in QPC per-phase frame-time profiler (`perflog <sec> [csv]` + `scratch/plot_perf.py`) and eliminated `125–562 ms` `FindObject` hitches via an incremental `FName -> GObjects` index in `engine.cpp` (`designator: 562 ms -> 0 ms`, Pause `StorePostProcess: 125 ms -> 0 ms`, first transform: `146 ms -> 1 ms`; total mod overhead `~0.1–1.2 ms/frame`, verified in `perf_b2_clean_graph.png`).
   - **B2.2**: Completed stereo graphics audit (`stereoaudit` debug command + Left/Right eye anaglyph inspection confirming zero vertical disparity and separate `FSceneViewState`). Added `[VR] MotionBlur=0` (default OFF) disabling `MotionBlurEffect.bShowInGame` in `LocalPlayer.PlayerPostProcess` to remove boost smear and save GPU frame time.
   - **B2.3**: Added 1-click Comfort Presets (`@preset` in Tab 0: «Комфорт / Стандарт / Иммерсия»), `[VR] ImmersiveTiltAngle` (`0°..75°`, default `25°` smooth deadzone for `ImmersiveHeadRot=1`), fixed a 1 ms timer underflow on menu close in `SettingsUpdate`, and synced `default_ini.h` (verified in `b2_menu_tab0_mockxr_5591_overlay3.png`).
3. **Block 3 — End-to-End Campaign Audit (`L01`, `L03a`, `L05`, `L06`, `L08a`, `L09`) & Native VR Rewrite of Final Duel (`common.h`, `engine.cpp`, `camera.cpp`, `body.cpp`, `weapons.cpp`, `vr.cpp`, `pull.cpp`, `gfx.cpp`, `debug.cpp`)**:
   - **Fast checkpoint jumping (`engine.cpp`, `debug.cpp`)**: Added `EngineCheckpoint` using `TransGame.TnCheatManager.SkipToCheckpoint(tag)` (`checkpoint list`, `checkpoint tag:<sub_no_space>`, `checkpoint path:<sub_no_space>`, `checkpoint obj:<sub_no_space>`, `< 5 ms`).
   - **B3.1 (`L05` & `L09` Soundwave)**: Verified 1P operating-slab `Trigger_LOS`, VRIK, and live Rumble/Frenzy cassette deployment (`RB`) in `L09_FinalFight_BASE_m` with zero camera jank (`L05_soundwave_1p.png`, `L09_soundwave_live.png`).
   - **B3.2 (`L01`, `L03a`, `L06`, `L08a`)**:
     - Fixed Bumblebee's under-floor void clip during the lying-down Ark bridge wake-up cutscene in `L01_TheExodus_BASE_m` (`camera.cpp`, `L01_floorfix.png`).
     - Verified `L03a` Cliffjumper + auto rapid-cut 3P (`L03a_cliffjumper_1p.png`) and `L06` Megatron VRIK, Fusion Cannon & Hover-Tank (`L06_megatron_1p.png`, `L06_megatron_tank.png`).
     - Fixed the 51-bone `RB_NpcAi_SKEL` detached right hand on `L08a`'s intro trooper (`body.cpp`, `L08a_trooper_fixed_1p.png`); verified playable Starscream (`SS1B` / `SS5`), `TnAbilityCloaking` cloak (`14.00 -> 11.05`), and unobstructed 1P Seeker Jet cockpit (`VH_StarScream_A_SKELMESH`, `TnPlaneForm`) (`L08a_ss_1p.png`, `L08a_ss5_cloak.png`, `L08a_ss5_jet_1p.png`).
   - **B3.3 (`L09` Jetfire, `12 - The Choice`, and Native VR Rewrite of `L09_FinalFight_OptiMegs` for BOTH Optimus Prime & Megatron)**:
     - Verified `04 - Jetfire` (`VH_Jetfire_SKEL`, `TnPlaneForm`) and `12 - The Choice` (`LT`/`RT` → `ChooseOption1`/`ChooseOption2`, `L09_the_choice.png`).
     - Added `WeaponsSwordDuel()` (`weapons.cpp`, detecting `TnWeaponOptimusPrimeSword*` & `TnWeaponMegatronSword*`) disabling empty weapon wheel, two-hand gun grip, recoil, belt pockets, wristwatch dock, and transform gestures during the duel.
     - Direct zero-delay mapping of all 8 native duel actions (`vr.cpp`): physical right-hand `DuelSwordSwing()` (with position-delta fallback) or `R-Grip` = 3-hit Sword Combo (`B`), swept 3D sword blade contact slicing + clash haptics (`body.cpp`, `pull.cpp`), `LT` = Sword Block (`VRDuelBlocking()`), `RT` = Heavy Strike / Grab / Choice Right, `B` = instant `TnAbilityDodge` (`RB`), `Y` = direct `Execute` finisher (`Y`), `X` = Clash/Counter (`X`), `R3` = `TnAbilitySprint` (`LB`), `A` = Jump, plus context-aware RU/EN HUD prompts (`gfx.cpp`).
     - Added `DuelBlockAnimActive()` in `body.cpp` reading `TnRobotForm._BlockController (+0xB4)` → `TnBlockController.Blocking (+0x40 mask 1)` and `TnBlockController.ShieldMesh (+0x44)` (`TnWeaponMesh`) → `AnimatedMesh (+0x74)` → `Mesh (+0x30)` (`SkeletalMeshComponent`): hides encroaching shoulder pads (`show = 1`) during 1P `LT` block and scales the forearm energy shield's `SpaceBases` bones to `0.42x` cleanly inside `HookCompose` (turning the blinding 3P wall into a crisp 1P forearm buckler with zero component writes and zero crashes; verified on both Optimus & Megatron in `verify_b3_duel_and_jetfire.log`, `duel_meg_block_fixed.png`, `duel_opt_combat.png`).
4. **Deferred Next Phase (Block 4)**: Multiplayer & Escalation (`ESC_*`, `B4.1` in `ROADMAP.md`) — intentionally untouched until user tests single-player and requests it.
- **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1` in `BinariesVR\tfocvr.ini`, original user saves verified (`C1BDD62B8AC38CCF9252BE161EF2386B`, `DA93A74E31C7D96EB46058AEE5F4407F`).

## 7-Stage Boneworks / Half-Life: Alyx VR Overhaul (Zero Freezes, Seamless VRIK Wrists/Knees & T-Pose Auto-Calibration, Asymmetric 3D Weapon Collision & Physical VR Recoil, Bruticus Perfection, Pavlov/Alyx Turrets + Ship Left-Stick Steering, Grimlock Robot + T-Rex 1P, 1st-Person Priority Cutscenes + Live Override), 2026-11-23 (01:48)

Deployed `BinariesVR\xinput1_3.dll` (`BUILD OK`, SHA256 `838F2706A99EA79E711B33A4037AD769190DA173434F0A85CD66FFFB2AB51B30`).

1. **Stage 1 — Zero Continuous Game-Thread Freezes (`< 5 ms` budget)**:
   - Time-sliced `PatchButtonIconTextures` (`<= 0.8 ms/frame`, `gfx.cpp`), `UIScanStep::BuildParents` (`<= 1.0 ms/frame`, `ui.cpp`), `pull.cpp:Scan` (`0.8 ms`), and double-buffered `RefreshBrutNear` (`1.0 ms`, removed synchronous `force=true` scans on kick & grip edge that caused `236 ms` spikes).
   - Fixed a critical per-frame 25,000-actor scan in `fuse.cpp` (`35 ms/frame` whenever no fusebox was nearby) and added 1-cycle `classId` caches (`*(uint32_t*)(actor + 0x14) & 0x1FFF`) across `lever.cpp`, `plant.cpp`, `fuse.cpp`, and `grenades.cpp` (`35–43 ms -> ~0.2 ms`).
   - Replaced slow `PropOffset` ammo probes (`910 ms` spawn stall) with `0.02 ms` UClass `UStruct::Children` walk (`EngineFindPropOnClass` / `EngineDumpClassProps` in `engine.cpp`, debug command `cprops <class> [filter]`); stopped 3 s `GetHoloMesh` retries (`vr.cpp`) and redundant `ListGameIcons` / `FlashScan` rescans (`weapons.cpp`).
   - **MockXR verified (`verify_zero_hitch.log`)**: **0** continuous `slow mod step` warnings across Bruticus (`L04c`, including live stomp-kick) and Swindle (`L04c`).
2. **Stage 2 — Seamless VRIK Wrists & Knees, Floor-to-Floor Scale & T-Pose Auto-Calibration (`body.cpp`, `vr.cpp`, `config.cpp`, `debug.cpp`)**:
   - Fixed detached knees at `LegThickness < 1` across all characters (`SizeLimbs` preserves structural `Thigh_XB`/`Knee_XB`/`Ankle_XB`/`Toes_XL2` at `1.0x`, only slimming decorative `*Robo*`/`*_Cloud*` shells).
   - Fixed forearm-to-wrist gaps at narrow `ArmWidth` / mid `ArmLength` and Bruticus's Blast Off right wrist gap (`A.elbow` at `1.00 * segLenS`, radial `_Cloud*` tuck down to `0.15x` with uniform piece scale `>= 0.68 * segLenS`, `vrik3p` respects `show=2`).
   - Added one-button VRChat/Boneworks **T-Pose Auto-Calibration** (`@tpose` in VR menu Tab 1, hold arms out + pull both triggers `LT+RT`, debug `tpose 1/2/0`) auto-measuring `PlayerHeight`, `ArmLength`, `ShoulderWidth`, `ShoulderDrop` (`verify_batchD1.log`: `span=1.56 m -> ArmLength=0.61 m, ShoulderWidth=0.34 m, ShoulderDrop=0.18 m`), with `FloorMatchScale=1` default + Seated toggle.
3. **Stage 3 — Asymmetric 3D Weapon Model Collision & Physical VR Recoil (`body.cpp`, `camera.cpp`, `weapons.cpp`, `vr.cpp`, `common.h`)**:
   - Upgraded `WeaponCollider` to exact per-weapon asymmetric `[minX..maxX, minY..maxY, minZ..maxZ]` 3D bounds + lateral doorway push-out + Grimlock Energon Sword blade collider (`TnWeaponHeavyPistol`: `X[-46.7..65.7] Y[-32.1..32.1] Z[-37.9..40.8] uu`; `TnWeaponAssaultRifle`: `X[-48.2..21.1] Y[-33.1..18.0] Z[-39.2..6.8] uu`).
   - Added spring-damped physical VR weapon recoil (`[Input] RecoilScale`, default `1.0`) driven by real ammo consumption (`HmWeapon._AmmoClipCount +0x2C4`) with **two-hand stabilization (`0.38x` pitch, `0.55x` kickback, `1.6x` recovery)** + front-hand haptic thump (`verify_batchD4.log`: `physical recoil #2..#8, src=ammo`).
4. **Stage 4 — Bruticus Perfection (`body.cpp`, `vr.cpp`, `pull.cpp`)**:
   - **Passive walk-crush disabled**: neutralized 117 `TnAnimNotify_ImpactDamageSweep` notifies on locomotion sequences (`Bruticus_ROBO_3_ANM`); walking over cover/props breaks nothing (`0` chunks).
   - **Real in-game combo leg-stomp on `R3`/`L3`**: audited all 6 Bruticus melee anims visually (`Melee_Combo1a..3b`, `Melee_SPW`) and wired **`Melee_Combo3b` at `1.45x`** with a single synchronized `560 ms` underfoot smash (`Shield_Slam_Brute_FX` at `R_Leg04_Toes_XL2`, verified shattering 8 deck props in `bd3_brut_kick_1p.png`).
   - **Forearm-mounted wrist-steered `0.0°` Vortex Rotor Shield (`LT` button-only — NO arm-raise gesture)**: initialized to measured `RB_Bruticus_SKEL` spin axis `(0.472, 0.500, 0.726)` for dead-straight vertical `0.0°` blades from frame 0 (`bd3_brut_shield_1p.png`, `bd3_brut_shield_3p.png`).
   - **Giant haptics**: suppressed vanilla gamepad footstep rumble during Bruticus walking (`vr.cpp`), removed constant shield idle hum, added heavy jump/fall landing thump (`pull.cpp`), preserving strong impulses on shield hit, stomp-kick, landing, and breaking debris.
5. **Stage 5 — Turret Rework (Variant A — Pavlov/Alyx) & Ship Steering (`vr.cpp`)**:
   - Removed 0.5 s `exitPulse` / `freeSince` auto-exit completely (dismount strictly by `X`). Replaced spherical head-orbit math with direct `aimSpace` gun aiming (1 hand direct, 2 hands 70/30 orientation + handlebar steering blend, either trigger fires). Mapped **Left Stick Left/Right → `LB`/`RB`** on mounted turrets for Combaticons ship steering.
6. **Stage 6 — Grimlock Robot + T-Rex (`body.cpp`, `camera.cpp`, `vr.cpp`, `config.cpp`, `common.h`)**:
   - Floor-matched Robot VR (`339–446 uu/m`), solid legs/knees/arms verified in `bd4_grim_fp.png` & `bd4_grim_3p.png`, Energon Sword 3D blade collider, shield strictly on `LT` (no gesture), free-hand grab/throw.
   - `TnTRexForm` defaults to 1st-person Dino VR (skull hidden only in 1P, visible in `vrik3p`) with live VR menu toggle **`[VR] TRexFirstPerson`** (`1` = 1st-person, `0` = 3rd-person diorama).
7. **Stage 7 — Strict 1st-Person Priority Cutscenes & Live Per-Scene Override (`camera.cpp`, `vr.cpp`, `config.cpp`, `common.h`)**:
   - Tightened auto-classifier (`>= 3` sharp cuts `> 260 uu / 50°` in `6.5 s`) so close scenes default to 1st-person and only flyovers / rapid-cut montages switch to 3rd-person without flicker.
   - Added VR menu Tab 0 action **`@cutscenemode`** (`Auto -> Force 1P -> Force 3P`, persisted to `tfocvr.ini` via `CutsceneForceFirstPerson` / `CutsceneGameCamera`).
   - **Combaticons cutscene visual audit (`verify_batchD4.log`)**: `L04a_Canyon_IntroCine_m` (`bd4_cutscene_L04a.png`) → `3RD-PERSON`; `L04b_Road_Vig_m` (`bd4_cutscene_L04b.png`) → starts 1P then smoothly auto-switches to `3RD-PERSON` on the `81601 uu` canyon montage jump; `L04c_TransLower_Vig_m` (`bd4_cutscene_L04c.png`) → stays cleanly in `1ST-PERSON` straight into Swindle gameplay.
8. **Boneworks / Bonelab Right-Stick Virtual Crouch (`vr.cpp`, `camera.cpp`, `config.cpp`, `common.h`)**:
   - Added `[Input] StickCrouch=1` (default ON, toggle in VR menu Tab 3): on foot, pushing the right thumbstick Down/Up smoothly lowers/raises eyes, hands, aim, and VRIK leg bend (`body.cpp:Crouch`) between a minimum crouch height (`38%` of standing eye-to-floor height, `~0.63 m` in player scale — hands reach floor with zero ground clipping) and `100%` maximum standing height (`0.0 m`).
   - Strictly caps height at `100%` standing ceiling (`clampedRelM <= 0.0f`) both when pushing stick Up and when physically standing up IRL (including rising from a chair after using stick Up, pulling back positive stick offset with zero dead slack). Suppresses unwanted horizontal turn while pushing vertically; preserves vehicle weapon switching on right stick Up/Down.
   - **MockXR verified (`verify_stick_crouch.log`, `crouch_1_stand_3p.png`, `crouch_2_min_1p.png`, `crouch_2_min_3p.png`)**: standing `190 up` → stick down `-57 up` (`154/399 uu` above floor, deep VRIK squat, 0° yaw drift) → stick up `190 up` → physical stand `+0.45 m` capped at `190 up` → hybrid seated `-0.50 m` + stick up `190 up` + physical stand `190 up` + immediate crouch response.
9. **Minimum-Rotation Comfort Deadzone in 1P & 3P Cutscenes (`camera.cpp`, `common.h`, `vr.cpp`)**:
   - Implemented minimum-rotation threshold (`[VR] CutsceneFollowAngle`, default `60°`, VR menu Tab 0 slider `0°` off .. `120°` step `10°`) across both **1st-person cutscenes** (`FirstPerson`) and **3rd-person cutscenes** (`CalmCutscene3PYaw` inside `ApplyHead`):
     - **1P cutscenes**: ignores all turns smaller than `CutsceneFollowAngle` (`60°` torso; secondary safety net `>= max(limit+25, 85)°` for extreme sustained gaze turns when bound/seated), waits `0.45 s` (`0.65 s` for gaze) with a `1.5 s` cooldown, and applies **only the minimal turn** needed to return the scene into the comfort cone (`err - 0.45 * limitDeg`, capped at `<= 65 deg/s`) — preventing back-and-forth oscillation and repeated head spins. Preserves `0°` jump on `pawn <-> puppet` transitions and minimal entry alignment.
     - **3P cutscenes**: snaps cleanly on hard camera cuts (`> 120 uu` or `> 35°/frame`), while holding a continuous-shot deadzone (`45%` of `CutsceneFollowAngle`, `15..45°`) that absorbs small camera pans/shake and pulls only by the minimal excess past the deadzone.
   - **MockXR verified (`verify_cutscene_calm.log`, Optimus `L02a_DriveIntro1_VIG_m`)**: when Optimus turned `-65° > 60°` toward the Ark crew, applied a single smooth minimal turn of `-38°` (`view 68° → 30°`), then remained rock-steady (`30° → 30° → 30°`) through all subsequent face/body motion (`-42°..-55°`) until gameplay.
10. **Immersive 3D Head & Flip Camera Mode (`[VR] ImmersiveHeadRot`, `vrmath.h`, `common.h`, `config.cpp`, `body.cpp`, `camera.cpp`, `vr.cpp`, `debug.cpp`)**:
    - Added separate toggle **`[VR] ImmersiveHeadRot`** (default `0` = comfort level horizon; `1` = full 3D flips, somersaults, cutscene head tilts, and vehicle hull pitch/roll) in VR Settings Menu Tab 0 (**«Иммерсивная камера (сальто, наклоны)»**) + live debug command `immersive <0|1>`.
    - Exported full 3×3 world head orientation (`BodyHeadRot`, `BodyPuppetHeadRot`) and vehicle hull rotation (`BodyVehicleSeatRot`, extended to cars/tanks/planes with bind-axis protection) from `body.cpp`, plus pole-singularity protection at `±90°` pitch in `vrmath.h:MatToRotator`.
    - Implemented continuous world-Z Swing-Twist decomposition (`camera.cpp:UpdateImmersiveTilt`) that strips stationary/aim yaw 1:1 while upright (`U.z >= 0.18`, up to `80°` tilt — zero phantom yaw whip on jumps/aiming) and locks twist past `80°` (`U.z < 0.18`) for singularity-free 360° upside-down flips; smoothstep deadzone (`8..18°` on foot, `2..6°` in 1P cutscenes, `1..3°` in vehicles) removes walking bob while locking 1:1 on flips/transforms; keeps room/STAGE head offset level while rotating stereo IPD, hands, and aim ray around the head, rides the head arc (`spOff`) during flips/transforms, and preserves native pitch+roll in 3P cutscenes (`ApplyHead`).
    - **MockXR verified (`verify_immersive.log`, `imm_jazz_cutscene_flip.png`, `imm_jazz_jump_1p.png`, `imm_jazz_jump_3p.png`)**: `ImmersiveHeadRot=0` produces `0` tilt lines; `ImmersiveHeadRot=1` on Jazz (`L03b_CutAndRun_BASE_m`) stays rock-steady during idle/walk (`0` tilt lines), smoothly executes full inverted somersaults in Jazz's intro cutscene (`peak 179.9°`, `uz=-1.00`, `r=177.8°`), double-jump flips (`peak 179.0°`, `y=0.0..1.4°` on jumps), and car↔robot transforms (`peak 175.6°`), recovering cleanly to `0°` on landing with zero crashes or continuous hitches.
11. **Smooth Post-Cutscene Fly-In Into Character Body (`[VR] CutsceneExitGlide`, `common.h`, `config.cpp`, `camera.cpp`, `body.cpp`, `vr.cpp`)**:
    - Added `[VR] CutsceneExitGlide=1` (default ON, toggle in VR menu Tab 0 **«Плавный влёт в тело после катсцены»** / `Smooth fly-in after cutscenes`).
    - Records the exact final eye-center & yaw of both 3rd-person cutscenes (`NoteCutscene3PFrame` when `pawn && vt && vt != pawn`, never on menu/loading screens) and 1st-person cutscenes (`NoteCutscene1PFrame`).
    - On transition back to gameplay, glides smoothly along a C2 smootherstep curve (`0.45..1.35 s` scaled by distance, easing yaw along shortest arc for 3P exits, with wall-checked `WorldWallHit` rear-swoop fallback when a montage/flyover ended `> 3200 uu` away or behind solid walls).
    - While flying in from a 3P cutscene outside the head (`CameraCutsceneGlideOutside()`, `dist > 65 uu`), keeps the character's head & native body intact (zero headless robot!), then hides the head cleanly on visor entry and blends VRIK arms smoothly over `0.24 s` via `CameraCutsceneGlideBodyWeight()`.
    - **MockXR verified (`verify_cutscene_glide.log`, `glide_3p_midflight.png`, `glide_3p_arrived.png`)**: `0` false triggers on initial save load (`FALSE_GLIDE_ON_BOOT=0`); smooth `1P` exit on Jazz `L03b_BurialGround_VIG_M` (`37 uu` over `0.52 s`, `dYaw 0°`); smooth `3P` rear-swoop exit on Combaticons `L04a_Canyon_IntroCine_m` (`rawDist 23719 uu` → `434 uu` over `0.77 s` → `entered visor` at `83%` → `complete`), zero crashes/hitches.
- **Clean end-state**: `0` `TFOC.exe` running, `CameraMode=1` in `BinariesVR\tfocvr.ini`, original user saves restored & MD5 verified (`C1BDD62B8AC38CCF9252BE161EF2386B`, `DA93A74E31C7D96EB46058AEE5F4407F`).

## Headset feedback round 10 (Zero grapple lock, 3D weapon collider + Boneworks barrel deflection, grapple prompt stability, true free levers, Bruticus proportions + Vortex rotor shield `L_ClavRobo01_XT` + `Heliblade_Shield_FX`, deliberate-only smash + Stomp-Kick, Havok rigid-body physics & Strain-to-Rip-Off, no invisible walls), 2026-11-22 (22:50)

1. **Removed 1s post-grapple movement lock & flicker ([camera.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/camera.cpp))**:
   - Uses `PlayerController.bIgnoreMoveInput` (`+0x381`), `TnLedgeGrappleMove._HasLanded`/`_IsTakingOff`, `Deactivate` ProcessEvent, and `TnGrappler._GrappleTraceSkipsPawns = 1` (`+0x50`) so landing restores movement immediately without input stalls or pawn-trace prompt flicker.
   - `HookGetViewPoint` / `HookPlayerViewPoint` return `g_headPov` cleanly when `VRRightEmpty()`.
2. **True 3D weapon-mesh wall collision & barrel deflection ([body.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/body.cpp), [camera.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/camera.cpp))**:
   - `BodyWeaponCollider` exports per-frame weapon extents (`fwd=32.0 back=50.0 side=36.0 up=48.0 uu` on `TnWeaponAssaultRifle` / `TnWeaponBurstRifle`); `WallStop` sweeps a 5-ray 3D weapon envelope across 3 passes, skips held props (`PullHeldActor`), and deflects `g_hand[1].rot`, `aim`, and reticle via Rodrigues rotation along the wall plane (`walls: Alyx hand 1 barrel slide=24 uu`).
3. **Removed invisible walls (`UpdateTightWallCollision`) ([engine.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/engine.cpp), [camera.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/camera.cpp))**:
   - Implemented `EngineSetCylinderSize` (vtable `+0x240`), shrinking `CylinderComponent.CollisionRadius` to **`18.0 uu`** on standard Cybertronians (`175 -> 18 uu` on Swindle) and **`220.0 uu`** on Bruticus (`650 -> 220 uu`, preserving `CollisionHeight=1000.0`).
4. **True free Boneworks/Alyx VR levers ([lever.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/lever.cpp), [vr.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/vr.cpp))**:
   - Relaxes `TnInteractConditionAngleToUser` and neutralizes `TnInteractActionWalkUserToInteractLocation` (`DesiredSpeed = 0` at `+92`) + `AdjustUser`, tracks exact stance `(lx, ly, relYaw)` without XY pinning or X button activation, and grabs/pulls the crossbar directly by Grip (`model off 0..1 uu`, zero player position shift).
5. **Bruticus proportions, Flamethrower ↔ Empty Hand, & REAL in-game Vortex Rotor Shield ([body.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/body.cpp), [vr.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/vr.cpp))**:
   - Deleted the placeholder 512×512 quad (`CreateVortexRotorShield`/`BuildBruticusRotorShield`) and raised `StereoActive()` timeout to `1500 ms`.
   - Scaled `R_Arm04_Hand_XB`/fingers proportionally via `ArmFit` (`handFit`, `handEff`) and cleanly separated Flamethrower (`R_Arm04_Hand_XB`/fingers retracted inside Blast Off's forearm + `g_reticleFlame` quad) from Empty Hand (`R_Arm04_Hand_XB`/fingers open on connected `R_CloudA_ElbowRobo*` forearm + reticle hidden).
   - Preserved `L_ClavRobo01_XT` (`bone 49`) + `L_CloudA_PadRobo01..05_XT` unhidden on `LT`, carried onto `L_Arm03_Elbow_XB` at `g_armFit[0]` scale, and added stall-free `UpdateBruticusHelibladeFX` (`SkeletalMeshComponent.Attachments` + 256-entry sliced scan + `bOwnerNoSee=0`/`bNeedsReattach=1` + compensated `Scale`) driving real `Heliblade_Shield_FX` (`bndR=1466..1487`).
6. **Havok Rigid-Body Physics, No Accidental Breaking, Stomp-Kick & Strain-to-Rip-Off ([engine.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/engine.cpp), [pull.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/pull.cpp), [vr.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/vr.cpp))**:
   - Implemented `EngineRBGetBody`, `EngineRBIsDynamic`, `EngineRBWake`, `EngineRBSetPosition`, `EngineRBSetRotation`, `EngineRBSetLinearVelocity`, `EngineRBSetAngularVelocity`, and `EngineRBApplyLinearImpulse`.
   - Uses body-local hand velocity + 6-sample rolling buffer (`minSpd >= 1.75 m/s`, `intoDot >= 0.35`, `ACCIDENTAL_SMASH_DELTA=0` on walk/turn), dedicated under-foot Stomp-Kick on `R3/L3`, Havok PD-spring holding (`Actor.Physics = 10` preserved on release/throw with `s_needReGrip` snag protection), and Strain-to-Rip-Off for attached destructibles.
- **Verification**:
  - `cmd /c "_vrmod\build.bat"` -> `BUILD OK` (`0` errors).
  - Live MockXR runs & visual screenshots verified across **Bruticus** (`verify_bruticus.log`, `brut_flamethrower.png`, `brut_empty.png`, `brut_shield.png`), **Swindle** (`verify_swindle.log`, `swindle_wall.png`), and **OBJ06 Lever** (`verify_lever.log`, `lever_grab.png`); clean saves restored identically (`c1bdd62b8ac38ccf9252be161ef2386b`, `da93a74e31c7d96eb46058aee5f4407f`), zero `TFOC.exe` running, `CameraMode=1`.

## Headset feedback round 9 (Disappearing arms fix, lever activation fix, zero grapple landing lock, Bruticus wheel/shield/physical swing/grab-throw/kick, pickup pull reliability, Megatron tank boost steering, wristwatch calibration, standard character arm/weapon defaults), 2026-11-21 (04:14)

1. **Fixed Swindle's disappearing left arm (even in cutscenes) & weapon arm disappearing in auto-holster scenes ([body.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/body.cpp))**:
   - Root cause: Round 8's `ShowFreeArm` wrote `PrimitiveComponent.Scale = 0.0f` when hiding attachment meshes and `s_gunMorph` triggered `ShowFreeArm` on ordinary weapon draws/swaps; when the game later unhid `ArmLoL`/`ArmLoR`/`ArmUp` (hand switch, auto-holster scene, or cutscene), `Scale` remained `0.0f`.
   - `ShowFreeArm` no longer zeroes `Scale` or hides `ArmUp`, runs only on actual `putAway` (wristwatch/wheel empty hand) transitions, and heals any visible attachment mesh in both `_LeftArmAttachments` and `_RightArmAttachments` whose `Scale < 0.05f` back to `1.0f` with `bNeedsReattach`.
2. **Fixed lever staying still while the hand moved along its arc ([lever.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/lever.cpp))**:
   - Root cause: `SpotHold` set `DesiredLocationOffset` too close (`-22 uu`) / sideways (`±110 uu`) and `s_pinPos` pinned the pawn while `pull == 0`, preventing UE3's `TnInteractBase::CanUse` from starting `Users.Num -> 1` and `PlayerPull`.
   - Restricted `SpotHold` to UE3's valid corridor (`[-45..g_spot.x, -105]`, `|Y| <= 45`) with automatic `SpotRestore()` fallback after `350 ms`, pulsed `g_useReady` (`220 ms on / 120 ms off`), and pinned `s_pinPos` only after native `pull` starts.
3. **Removed 0.5–1.0 s movement lock after grapple hook landing ([camera.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/camera.cpp))**:
   - When `TnLedgeGrappleMove` / `TnEnvironmentGrappleMove` lands near `_TargetLocation` (`dist < 160 uu`, `speed < 65 uu/s`), clears `Controller.IgnoreMoveInput` and steps the pawn immediately on left-stick movement (with `WorldLineClear` wall check).
4. **Bruticus VR enhancements ([vr.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/vr.cpp), [body.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/body.cpp), [pull.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/pull.cpp))**:
   - **Flamethrower ↔ Empty Hand wheel**: holding `B` (> 0.35 s) opens the weapon wheel on Bruticus (short tap `B` = Shockwave) to toggle right hand between Flamethrower and Empty Hand (`VRRightEmpty()` folds Blast Off's forearm panels and frees the right hand for grabbing).
   - **Vortex rotor shield visual & activation**: `BruticusShieldGuard` now activates on either raising the left forearm OR holding `LT`, sends both `LT` and `LB`, and `SizeLimbs` visibly expands and spins `L_CloudA_ElbowRobo*` rotor blades around the left forearm axis.
   - **Physical hand swings without canned animation**: `BruticusMeleePunch` (`220 ms` cooldown) keeps full VRIK hand tracking while `MeleeHold` freezes body recoil and `PullBruticusSwing` launches nearby enemy NPCs/debris in the exact 3D direction of the hand swing.
   - **Grab & throw NPCs / debris**: squeezing grip on a free Bruticus hand (left hand without shield, or empty right hand) grabs nearby enemy `TnPawn` / `KActor` / `FracturedStaticMeshPart` into the palm and throws it along controller velocity on release.
   - **Blade & Sorcery style Kick**: pressing Right Stick Click (`R3`, or `L3` on Bruticus) performs a `0.42 s` animated forward right-leg kick (`BendLeg` in `body.cpp`) + `PullKickImpulse` launching enemies forward/upward + melee impact.
5. **Fixed distance pickup pull stopping mid-level ([pull.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/pull.cpp))**:
   - Root cause: `g_list[64]` filled up with the first 64 distant pickups at the start of large levels (`L04c`/`L05`), discarding nearby pickups, and `g_kindById` only invalidated when `levels.Num` changed.
   - Increased capacity to `128`, filtered `Scan` by distance from `pawn` (`<= 45 m`), and hashed `levels[]` pointers to detect sublevel swaps.
6. **Fixed Megatron tank (`TnTankForm`) boost steering with left controller ([camera.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/camera.cpp))**:
   - Excluded `Tank` forms from pinning `aim.yaw = pawnYaw` during `WeaponsNitro()`, allowing hover-tanks to steer smoothly toward the left controller during boost.
7. **Calibrated wristwatch size & orientation from Quest 3 screenshot ([vr.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/vr.cpp))**:
   - Enlarged watch by +55% (`0.168 m × 0.082 m`), aligned dorsal normal `{ backSign * 0.96, -0.22, -0.14 }` flush with the robot hand plate, and oriented `+wR` wrist→fingers with `+wU = wN × wR` so text sits level and `МЕНЮ VR` sits cleanly at the bottom edge.
8. **Standardized default arm/hand/weapon dimensions across normal characters ([common.h](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/common.h), [config.cpp](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/config.cpp), [default_ini.h](file:///c:/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/src/default_ini.h))**:
   - Set `[VR]` defaults to Megatron/Swindle baseline (`ArmLength=0.76`, `ArmWidth=0.65`, `UpperArmWidth=0.70`, `HandScale=0.55`, `WeaponScale=0.60`), excluding colossal characters (`Bruticus`, `Grimlock`).
- **Build**: `cmd /c _vrmod\build.bat` -> `BUILD OK` (`BinariesVR\xinput1_3.dll`).

## Headset feedback round 8 (Wristwatch 90°, detached arm fix + Cybertronian weapon morph, zero-lag legs & standing freeze, det-pack -90°, VRIK wristwatch elbow, pure-VR contact lever, Teletraan-1 laser & cursor alignment, ship rocket turret), 2026-11-21 (02:17)

1. **Rotated left-hand wristwatch UI by 90° (`vr.cpp` `BuildWristDock`)**:
   - Locked the watch's bottom (`-wU`, where `МЕНЮ VR` sits) to the distal/right side of the outer left hand (`QRot(gFree.orientation, {0, 0, -1})`, so `+wU` projects `{0, 0, +1}` onto `wN` and `+wR = wU × wN`), and removed the head-dependent `dot(wR, hRight) < 0` 180° flip.
2. **Fixed floating detached arm/hand piece left behind in the world + Smooth 38-piece Cybertronian morph animation (`body.cpp` `ShowFreeArm`, `PlaceGunPieces`, `SizeGun`, `ArmsIK`)**:
   - **Root cause of floating piece**: UE3 only reads `UPrimitiveComponent::HiddenGame` (`+0x11C`) when a scene proxy is attached (`bNeedsReattach`) and stops updating `LocalToWorld` on hidden components, so clearing and re-setting `HiddenGame` without `bNeedsReattach` or zeroing `Scale` left `RB_Swindle_CHARSKEL_ArmLoR` / `ArmUpR`'s render proxy frozen at the world position where the watch was hovered while still reading live bone rotations via `ParentAnimComponent`.
   - `ShowFreeArm` now keeps `ArmUp` hidden when `ShowBody < 2`, syncs `LocalToWorld` from `g_robotComp` every frame, zeroes `PrimitiveComponent.Scale` (`+0x1A8`) whenever hidden, and sets `ActorComponent.bNeedsReattach` (`+0x38/2`) on state transitions.
   - Added continuous morph state `s_gunMorph` (`0..1` over `0.22 s`) both when hovering/leaving the wristwatch or opening the weapon wheel AND when switching weapons (`weapon != s_lastMorphWeapon`): `PlaceGunPieces` cascades all 38 `_Cloud*_ElbowRobo##_XT` panels between their folded forearm pose on `A.elbow` and their unfolded gun pose on `A.weapon`, while blending the wrist/fingers and weapon mesh scale.
3. **Fixed legs walking ahead of the player on stick movement + legs twitching when moving the right hand (`body.cpp` `ApplyVRBodyFrame`)**:
   - **Root cause of legs walking ahead**: `feetSmooth` was low-passed in world space (`0.25 s`, and skipped on sub-15 ms `GetTickCount()` frames where `dt == 0`), lagging `150..300 uu` behind the pawn during stick movement in any direction and pulling `strideW` behind the player so `slide = targetW - strideW` pushed all bones `+90..176 uu` ahead (`ArmsIK` overwrote the upper body afterwards, leaving only the legs shifted ahead).
   - Removed `feetSmooth` and switched `ApplyVRBodyFrame` to high-resolution `QueryPerformanceCounter` timing, centering the component root `cf.pos` directly under `targetW` with zero velocity lag in any movement direction.
   - Added canonical (`bodyYaw = 0`) pelvis-relative standing pose caching for the lower body (`legRoot[i] >= 0 || group[i] == 2`): while standing still (`!walking && !stepping`), UE3's `TnAnimNodeTurnInPlace` leg-shuffling animation triggered by right-hand `pawnYaw` rotation is frozen out completely, and blends smoothly (`0.09..0.14 s`) into live leg animation on walk/jump/step.
4. **Fixed det-pack 90° rotation direction (`plant.cpp` `ShowStart`)**:
   - `F = spot - home` points into the wall; changed `if (Dot3(ay, F) < 0.0f)` to `if (Dot3(ay, F) > 0.0f)` so `AP_DetPack_SKEL`'s front normal `ax` points along `-F` (out of the wall, facing the player).
5. **Improved VRIK elbow & forearm orientation in "checking wristwatch" pose (`body.cpp` `SolveVRArm`, `ArmsIK`)**:
   - Added wrist-continuity pole vector `wristBack = -ctrlFwd` (`-rawCtrl.col(0)`, clamped against inward chest cross-over along `out`) weighted by `1.15f` plus ulnar cue `-0.55f * ctrlUp`, and increased forearm pronation/supination twist inheritance from `0.45f` to `0.82f` (`±1.83 rad`) so turning the hand sideways swings the elbow and forearm naturally behind the hand.
6. **Pure-VR lever interaction — direct contact grab without grip activation, entry animation, or position snapping (`lever.cpp`, `vr.cpp`)**:
   - `LeverStart` & `LeverPull` (`vr.cpp`) now grab the crossbar automatically on physical hand proximity (`d <= 0.28 m` without requiring any button/grip press) and keep it held along the pull arc (`d <= 0.62 m` or grip held); `VRLeverHand` returns `true` immediately during `startHand` so `lever.cpp` attaches the hand on frame 1.
   - `SpotHold` (`lever.cpp`) allows `xMax = -22.0f` (removing the `-216.6 uu` backward clamp that forced the player to walk backward `1 m`), `LeverUpdate` pins the pawn's XY position `s_pinPos` while held so the player's position never shifts, and `WriteBarBone` drives the lever's crossbar bone `C_Robo05_XT` in `SpaceBases` immediately on frame 1 even before `PlayerPull` finishes initializing.
7. **Teletraan-1 store cursor alignment & 3D laser pointer ray (`gfx.cpp`, `vr.cpp`)**:
   - **Root cause of cursor offset**: `GFxMovieRoot::NotifyMouseState` (`0xC45EF0`) takes viewport pixel coordinates `(x, y)` and applies `stage = xy * [view + 0x78..0x7C] + [view + 0x80..0x84]` (which maps the `2392×2392` 1:1 `g_hudChain` viewport to the letterboxed `1280×720` 16:9 Flash stage, where `viewport[3] = -280.0`). The old `NotifyStoreMouse` inverted `viewport[0..3]` on `(u * 1280, v * 720)`, bypassing the 16:9-in-1:1 letterbox offset (`~124 px` vertical error).
   - `NotifyStoreMouse` now reads `GViewport` (`Left, Top, Width, Height` at `view + 0x48..0x54`) and passes actual viewport pixels `(Left + u * Width, Top + v * Height)` directly to `NotifyMouseState`.
   - Replaced the holographic floating hand/forearm rectangles in `BuildPausedStoreHands` (`vr.cpp`) with a 3D cyan laser beam (`MakeLineChain`) from the aiming controller straight to the cursor dot on the Teletraan-1 screen.
8. **Fixed ship mounted rocket turret before Bruticus shooting itself (`camera.cpp` `FirstPerson`, `HookLineCheck`, `HookPlayerViewPoint`)**:
   - **Triple root cause uncovered from `tfocvr.log:3322-3445`**: (a) `HookPlayerViewPoint` (`camera.cpp:2663`) had `!WeaponsMountedTurret(g_playerPawn)`, causing non-render `GetPlayerViewPoint` calls on a turret to return `g_headPov` (the eyes inside the back of the turret cockpit!) instead of `g_aimPov`; (b) when `mz[2] < g_headPov.z - 120.0f` rejected `mz` on `TnMountableTurretLockUserRocket`, `g_aimPov` fell back to `eyeP + 400 uu` (`Y = -195277`), which was `90 uu` **behind** the rocket pods (`Y = -195187`) inside the turret's collision box, and `WorldWallHit` (`0x2286u`) only traced static world geometry (missing dynamic turret actors); (c) `HookLineCheck` bypassed mounted turrets completely.
   - Removed `!WeaponsMountedTurret(g_playerPawn)` from `HookPlayerViewPoint`, preserved `mz`'s forward distance along `bd` with `>= 440 uu` clearance ahead of the barrel tips, stepped `g_aimPov` past any `WeaponsIsTurretPart` hit using weapon trace flags `0x228bfu`, and added turret self-hit stepping in `HookLineCheck`.

## Headset feedback round 7 (Ground-up VRIK rewrite, Bruticus VR adaptation, det-pack 90°, weapon wheel & 1st-person grapples), 2026-11-21 (01:02)

1. **Ground-up VRIK Body & Arm IK rewrite — zero right-hand leg rotation, hidden shoulders fixed, singularity-free `ArmLength` (`body.cpp`, `common.h`, `default_ini.h`, `tfocvr.ini`)**:
   - Replaced legacy conflicting `LegsUnderHead` + `TurnBodyToHead` + `LegsKeep` passes with a unified VRIK full-body root solver **`ApplyVRBodyFrame(comp, a, n)`**:
     - Computes `bodyYaw` (`g_vrBodyYaw`) strictly from headset yaw (`±42°` standing deadzone, `±65°` max clamp, smooth alignment on walk) — never from `aimYaw` or `pawnYaw`.
     - Measures actual live pelvis/legs world facing directly from the hip thigh sockets (`L_Leg01_Thigh_XB -> R_Leg01_Thigh_XB` × world Up × bind-verified `hipFwdSign`), and rotates the entire skeleton around the pelvis pivot by `WrapUU(bodyYaw - actualWorldYawUU)` (`LegsKeep=1` default in `common.h`, `default_ini.h`, and `BinariesVR/tfocvr.ini`). Verified in MockXR on both Bruticus and Swindle: when the right controller sweeps `±55..60°` (causing UE3 `hips_pre` to swing `+48.3° .. -46.0°`), **`hips_post` remains `0.0°` across every sample**.
     - Centers the pelvis/stride root (`0.65 * pelvis + 0.35 * ankleMid` while walking) horizontally under the VR headset (`bodyFollowHead`, clamped to `220 uu * BodyScaleRatio()`).
   - Fixed hidden upper-shoulder pauldrons popping into view (`ShoulderRobo`): added `"ShoulderRobo"` to `torso[]` (`group = 1`) in `ResolveSkeleton`, propagated `group = 1` through all `ClavRobo` / `PadRobo` / `ShoulderRobo` subtrees (`padTree`), and enforced `a[i * 8 + 7] = g_hideScale` (`1e-4f`) both in `SizeLimbs` and in a final post-IK pass in `HookCompose` whenever `ShowBody < 2`.
   - Replaced `SolveArm` with singularity-free **`SolveVRArm`**:
     - Fixed the 90° elbow-bend forearm gimbal flip (`uUp || fDir` in the old projection `Sub(uUp, Scl(fDir, Dot(uUp, fDir)))`, which vanished at 90° and flipped 180° at acute bends when `ArmLength` was increased). Both `uUp = Nrm(Cross(uDir, planeN))` and `fUp = Nrm(Cross(fDir, planeN))` are now constructed from the IK bend-plane normal `planeN = Nrm(Cross(dir, perp))`, staying unit-length and continuous across `0°..180°`.
     - Anchored virtual VR shoulders (`fitShoulder`) to torso `g_vrBodyYaw`, decoupled upper-arm thickness (`wUpper` capped at `f * 0.78f` when `ShowBody < 2`) from `ArmLength`, and widened the `ArmFit` scale range to `[0.30, 1.45]` (`ArmLength` slider `0.0..1.2 m`). Verified live `ArmLength=0.50` and `0.85` reloads in MockXR (`x 0.39 = 288 uu` -> `x 0.71 = 519 uu`).
2. **All grapples/hooks returned to 1st-person (`camera.cpp`)**:
   - Disabled `autoGrapple` (`autoGrapple = false`) in `FirstPerson` so all grapple moves (`TnEnvironmentGrappleMove`, `TnLedgeGrappleMove`, and fall-recovery hooks) remain in 1st-person.
3. **Removed phantom rocket launcher (`TnWeaponSwindleRockets`) from robot weapon slot 2 (`weapons.cpp`)**:
   - `UpdateList` now reads `TnWeapon._WeaponType` (`+0x353`) before filtering: in robot form (`!vehicle`), any non-current weapon with `wt >= 3` (`TnWeaponSwindleRockets` `wt == 6`, mounted turrets `wt == 8`) is excluded; in vehicle form (`vehicle`), `wt == 6` is treated as an explicit vehicle weapon (`hasExplicitVeh = true`).
   - Verified in MockXR on Swindle (`L04c`): robot form lists **only** `TnWeaponAssaultRifle(t1); left out: TnWeaponSwindleRockets, TnWeaponSwindleSentryControl`, and vehicle form lists `TnWeaponSwindleRockets(t6)`.
4. **Fixed det-pack 90° horizontal rotation both floating and placed on wall (`plant.cpp`)**:
   - `AP_DetPack_STAT` (`ghost` / `BaseMesh`) has its wall normal along local `+Y` while `AP_DetPack_SKEL` (`AttachedMeshes[1]` on `FX_Socket`) has its wall normal along local `+X` (`+90°` yaw around Z).
   - `ShowStart` now prefers `AttachedMeshes[1]`'s native `own` transform when already perpendicular to the wall (`|Dot3(ownX, F)| > 0.5`), and whenever `!useBase` (`AttachedMeshes[1]`) has `|Dot3(ax, F)| < 0.5` (taken from `ghost`), rotates `ax` by `+90°` around `az` (`ay = Cross3(az, ax)` aligned with `+F`) before computing `nrot` and `cx`/`cz`. This aligns `AP_DetPack_SKEL` to face the player directly when floating and sit flush (`0°`) against the wall when placed. *(Awaits live headset visual check on det-pack wall.)*
5. **Full Bruticus VR adaptation (`body.cpp`, `config.cpp`, `camera.cpp`, `vr.cpp`, `gfx.cpp`)**:
   - **Character & skeleton detection**: `SolidBodyThread` falls back to `Outermost(rc->SkeletalMesh)` when `_MeshAttachments` is empty (Bruticus has `0` attachments), setting `BodyCharacterName` = `"Bruticus"` (`[Character.Bruticus]`); `ResolveSkeleton` detects `RB_Bruticus_SKEL` (`BodyIsBruticus()`, `BodyScaleRatio()` = `3.15`).
   - **Colossal WorldScale & head-level EyeHeight**: `CharFloatBruticus` (`config.cpp`) and `FirstPerson` (`camera.cpp`) default Bruticus to **`WorldScale = 660.0 uu/m`** (`3.3×` normal `200`, making Autobots knee-high miniatures with giant stereo depth), **`FirstPersonEyeHeight = 520.0 uu`** (true head bone height `~528.5 uu` instead of `190 uu` belly height), **`FirstPersonEyeForward = 85.0 uu`**, **`NearClip >= 55.0 uu`**, native giant collision cylinder (`UpdateTightWallCollision` skipped on Bruticus), and `wallHandLength` (`12 cm`) in `WallStop`. At `660 uu/m`, Bruticus's `730 uu` arms fit naturally at **`f = 0.45` (`332 uu`)** without hitting the floor clamp. Widened VR menu sliders (`WorldScale` `100..1000`, `FirstPersonEyeHeight` `50..700`, `FirstPersonEyeForward` `-100..200`).
   - **Bruticus flamethrower (`TnWeaponBruticusFlameThrower`)**: `ArmsIK` detects `Pawn.weapon` on Bruticus so `g_rightGun = true` while keeping Blast Off's integrated right arm free of detachable gun-mesh stripping; `HookLineCheck` (`camera.cpp`) scales `maxFromPawn` with `kWorldScale / 200.0f` (`1320 uu`) and lowers `minLen` to `600 uu` on Bruticus. Verified in MockXR: `shotdbg: flags 28bf len 3000 ... along aim 1.000`.
   - **Physical Both-Hand Smashing (`BruticusMeleePunch`)**: in Control Mode 4, Bruticus's melee is bound to **`XboxTypeS_B` (`0x2000`)** (`XboxTypeS_RightThumbstick` is unbound!). Swinging **either** the left or right hand (`>= 2.0 m/s` open, `>= 1.65 m/s` with grip clenched, forward/side/downward) pulses `XINPUT_GAMEPAD_B` + heavy punch haptics (`0.95, 110 ms`), while `MeleeHold` leaves both VR arms free. Verified in MockXR for both left and right hands (`vr: Bruticus melee smash (left/right hand) -> pad buttons 2000`).
   - **Physical Two-Handed Ground Slam (`BruticusGroundSlam`)**: slamming both hands downward (`velL.y < -1.8 && velR.y < -1.8 m/s`) triggers **`XINPUT_GAMEPAD_RIGHT_SHOULDER`** (`Ability0` = `TnAbilityExplosionPathBruticus` shockwave) + dual haptics (`1.0, 180 ms`). Single-tap `B` also triggers Shockwave directly (`Y` triggers Melee), with weapon wheel, wrist watch, belt pockets, pickup pull, and transform gesture disabled on Bruticus. Verified in MockXR (`vr: Bruticus ground slam`).
   - **Physical VR Rotor Shield Guard (`BruticusShieldGuard`)**: raising the left forearm across the chest/face automatically holds **`p.bLeftTrigger = 255`** (`Block` -> spins up Vortex's 19 left-forearm rotor blades `L_CloudA_ElbowRobo01..19_XT`, kept at full proportional scale `f` in `SizeLimbs`) with `180 ms` hysteresis, deploy/retract haptics, and rotor hum. Verified in MockXR (`vr: Bruticus shield on` / `vr: Bruticus shield off`).
   - **VR tutorial prompts (`gfx.cpp`)**: adapted Bruticus button hints for `B` (`Взмах любой рукой / Y`), `LT` (`Подними левую руку (щит) / LT`), and `RB` (`Удар двумя руками вниз / B`).
6. **Verification**:
   - `build.bat` -> `BUILD OK` (0 errors, 0 warnings -> `BinariesVR\xinput1_3.dll`).
   - `verify_bruticus_ik.sh` -> **20/20 checks verified across Suite A (Bruticus), Suite B (Swindle), and Suite C (OBJ06 lever)**; original `TransGame\SaveData` MD5 verified identical before and after (`8f0cee2d64d05134291dd77341b41e9e`, `a6259cce39148915e73ee50a70082ac6`).

## Headset feedback round 6 (12 fixes), 2026-11-20 (21:16)

1. **Simpler weapon arc + Primary (blue) / Heavy (yellow) sorting (`common.h`, `weapons.cpp`, `vr.cpp`)**:
   - `WheelTrack` & `RenderWeaponHoloArc` now position the selector directly above the hand (`fwd * 0.025 + up * 0.068`, ignoring `lz`) so switching only needs a slight upward + left/right hand motion.
   - `UpdateList` reads `TransGame.TnWeapon._WeaponType` (+0x353, e.g. `1` = Primary / Assault Rifle, `6` = Swindle Rockets; `WeaponIsHeavySlot` matches `2`/`6` + heavy weapon keywords) and orders Primary (blue) left vs Heavy (yellow) right in both robot and vehicle forms.
2. **Vehicle form weapon selector & turret flash cap (`weapons.cpp`, `vr.cpp`)**:
   - Holding `Y` (250 ms) in vehicle form opens `WheelOpenHand(0)` and `UpdateSwitch` cycles vehicle weapons too, while holding `B` keeps sending `XINPUT_GAMEPAD_RIGHT_SHOULDER` for vehicle turret/auto-aim fire.
   - `FlashScan` now runs in both robot and vehicle forms across `pawn`/`curWep`/`formObj`, capping vehicle muzzle/turret particle scales to `0.18` (verified in MockXR `TnTruckForm`: `SwindleRockets_New_MuzzleFlash_FX (vehicle): scale 1.00 -> 0.18`).
3. **Dorsal outer-wrist T.E.C.H. watch + auto-holster (`vr.cpp`)**:
   - Rewrote `BuildWristDock` for outer/dorsal wrist orientation (`{-0.94/0.94, 0.34, 0}`) with strict backface cull (`faceDot >= 0.55`) and multi-point forearm/other-hand occlusion checks so the watch never shines through the arm/palm.
   - Approaching the active hand within `< 0.19 m` (release `> 0.24 m`) sets `g_wristEmptyRight` so `VRRightEmpty()` temporarily holsters the right-hand gun into an empty hand to avoid accidental shots and keep the fingertip visible (verified in MockXR: `vr: wrist watch holster on/off`).
4. **In-game UI/HUD VR button icon textures & prompt hooks (`d3d9modes.cpp`, `gfx.cpp`, `common.h`)**:
   - Added `GameTextureWriteRGBA` (`EncodeDxtBlock` + mip chain + `D3DPOOL_SYSTEMMEM`/`UpdateTexture` fallback) and `PatchButtonIconTextures()` in `gfx.cpp`. Verified **37/37** button icons (`UI_GFxButtonIcons_p.*`, `UI_GFxGamepadButtons_p.*`, `UI_GFxHud_p.MarkerAssassinateXbox360`) patched cleanly (`-> ok`, `0 unmapped`), alongside case-insensitive `HasPromptGlyphA/W` in `HookSetVariable`/`HookInvoke`.
5. **Zero-button pure-VR lever grab (`lever.cpp`)**:
   - `SpotHold` preserves authored `g_spot.yaw` and clamps `wantX` (`xMax = fminf(g_spot.x + 25.0f, -60.0f)`); `LeverUpdate` falls back to restored spot/collider + brief X rising-edge pulse at `>= 900 ms` while grip stays squeezed. Verified **OBJ06 `TnInteractLever_4173` PASS** in `vr_autotest.sh`. *(Vortex `TnInteractLever_540` awaits live mission headset check.)*
6. **`ArmLength` IK & armor scaling (`body.cpp`)**:
   - Clamped `f` to `[0.38, 1.35]`, kept structural joint bones (`A.shoulder`, `A.elbow`) at exact `f` scale while gently clamping child armor pieces (`[0.65f, 1.15f]`), and capped `SolveArm` shoulder protraction at `0.16 * (l1 + l2)` with up to `1.30x` proportional limb reach. Verified live `ArmLength=0.48` & `0.80` reloads in MockXR (`arm 0.48 m`, `arm 0.80 m`).
7. **Medkit / pickup pull without moving pedestal (`pull.cpp`)**:
   - `StartFlight` & `Fly` resolve `Engine.PickupFactory.PickupMesh` (`+0x1E4`), animate only `PickupMesh` (`AbsoluteTranslation` + `Translation` + `bNeedsReattach`) into the palm (`WritePickupMeshPos`), briefly hide `baseMeshes` during the same-frame touch at landing (`TouchFactoryAt`), and restore via `RestorePickupMesh` while keeping the factory actor anchored at `home`. *(Awaits live pickup factory test in headset/save with health cube.)*
8. **Det-pack orientation, head teleport & ship softlock fixes (`plant.cpp`)**:
   - `ShowStart` prefers live `ghost` `LocalToWorld` over stale/identity `AttachedMeshes[1]`; `HoldUpdate` checks `sameSide` + `WorldLineClear`; `ShowAt` skips `ActorMoveTo` once `placedAt != 0`; `Placed` adds a 2.5 s `HoldEnd` attach watchdog (`attach timeout` at 6 s) and keeps wall-locked `drawSpot` (tracking `curPos - home` for moving ships) until detonation instead of calling `PutBack(false)` back to the player's hand/head socket. *(Awaits live det-pack mission check on Swindle's ship.)*
9. **Swindle grapple camera (`camera.cpp`)**:
   - Tracks per-move `moveStartVelZ` on `TnPawn._Grappler._ActiveMove`: keeps both `TnEnvironmentGrappleMove` and manual `TnLedgeGrappleMove` 1st-person, triggering 3rd-person recovery only for non-manual grapple classes or `TnLedgeGrappleMove` without `_Input` or starting mid-fall (`moveStartVelZ < -650.0f`). *(Awaits live Swindle grapple check in headset.)*
10. **Verification**:
   - `build.bat` -> `BUILD OK` (0 errors, 0 warnings -> `BinariesVR\xinput1_3.dll`).
   - `vr_autotest.sh` -> **12 PASSED, 0 FAILED** (also updated Suite 1 initial `PAWN` retry loop when `00000000` on early load).
   - `verify_round6.sh` -> **14 PASSED, 0 FAILED** (button icons 37/37, `PickupMesh +0x1E4`, holo slot 0 pick, dorsal watch holster on/off, `TnTruckForm` vehicle wheel + muzzle flash `0.18` clamp, live `ArmLength=0.48`/`0.80`, `TransGame\SaveData` restored identically via MD5).

## Glove-style 3D holo weapon selector, Alyx hand collision, tight wall approach & Cybertronian VR menu, 2026-11-20 (11:44)

1. **After-The-Fall style holographic fan-arc weapon selector (`vr.cpp`, `common.h`, `config.cpp`, `default_ini.h`, `[Input] HoloWeaponSelect=1`)**:
   - Holding the weapon-select button immediately transforms the gun hand into an empty hand (`VRRightEmpty()`) and spawns a translucent `512×320` cyan/amber neon holographic fan-arc (`RenderWeaponHoloArc`) with a bottom status pill (`Assault Rifle` / `EMPTY HAND`) directly in front of the hand.
   - Each sector displays the weapon's crisp native in-game icon read directly from `UI_GFxHud_p.GameMessageIcon*` via `GameTexturePixels` (auto-cropped, tilted along the arc, rendered as a single `512×320` OpenXR layer). Moving the empty hand into a sector lights it amber-gold with a tactile click (`haptic 0.72`); releasing inside transforms the hand into that weapon (`haptic 0.85`), releasing outside leaves the hand empty.
2. **Half-Life: Alyx physical hand collision & haptics (`camera.cpp`, `[VR] HandCollision=1`)**:
   - Upgraded `WallStop` with crisp contact haptic impulse (`0.28, 32 ms`) on first touch of walls/objects and continuous surface-slide micro-haptics (`0.08–0.18`) when sliding a hand along geometry.
3. **Tight wall approach — no invisible wall (`camera.cpp`, `[VR] TightWallApproach=1`)**:
   - `UpdateTightWallCollision(pawn)` tightens `TnPlayerPawn.CollisionComponent.CollisionRadius` in robot form (verified in MockXR on Swindle: **`175.0 -> 22.0 uu`**!) so the player can walk right up to walls, railings, and levers until their VR head meets the wall; automatically restores the original radius in vehicle form / cutscenes / on disable.
4. **Cybertronian VR settings menu redesign (`vr.cpp`)**:
   - Chamfered 8-sided `760×540` translucent holo-panel with scanlines, amber tech corner brackets, 4 logical category tabs (`MAIN` / `BODY & HANDS` / `COMBAT & HUD` / `CONTROLS`, clickable by ray or right stick left/right), top-right `✕ EXIT` button, neon `ON/OFF` toggle switches, and progress-bar sliders. Verified in MockXR across tabs + `hologlove` capture; original saves restored.
5. **VR adaptation of in-game HUD button hints & tutorials (`gfx.cpp`, `common.h`, `config.cpp`, `vr.cpp`, `[HUD] VRPrompts=1`)**:
   - Hooked `GFxMovieView::SetVariable` (`+0x40`) and `Invoke` (`+0x5C`) to contextually rewrite `<img ...Gamepad...>` hints into colored VR controller/gesture instructions (Russian/English, respecting active VR gesture settings: transform chest-spread, melee swing, lever grip & pull, turret two-hand grips, belt T.E.C.H. grab/arm/throw, holo weapon arc, boost steering, etc.). Verified **12/12 PASS** in `_vrmod\tools\vr_autotest.sh`.
6. **Direct-touch cybertronian wristwatch T.E.C.H. interface (`vr.cpp`, `common.h`, `config.cpp`, `default_ini.h`, `[Input] WristMenu=1`)**:
   - High-DPI (`640×312`, `12.0 × 5.85 cm`) translucent display mounted flat on the outer/dorsal wrist (`+Y` normal facing up out of the wrist along the forearm like a real watch) with backface culling (`faceDot > 0.20`) so it never shines through the robot's hand or forearm.
   - Displays **two stylized glowing hexagons** (offensive = orange, defensive = cyan; centered when only 1 is held) with real in-game Teletraan-1 / HUD icons (`UI_GFxHud_p.AbilityIcon*`, auto-cropped, bilinearly filtered, tone-mapped to prevent highlight blowout). Class ability (`RB`) is excluded (uses single-tap `B`).
   - Empty state shows **«НЕТ АКТИВНЫХ ПРЕДМЕТОВ» / "NO ACTIVE ITEMS"** in a hexagonal banner; a subtle low-profile hexagonal **`МЕНЮ VR` / `VR MENU`** strip sits at the bottom.
   - **Direct touch activation** (no extra popup step): hovering a hex lights it up with a subtle haptic tick; pressing/touching activates the T.E.C.H. item or VR settings immediately. Verified cleanly (`BUILD OK`, deployed to `BinariesVR\xinput1_3.dll`).

## 3D T.E.C.H. holograms, VR UI polish & 11/11 MockXR regression suite, 2026-11-20 (01:35)

1. **3D translucent Cybertronian hologram models from real in-game `UStaticMesh` assets (`vr.cpp`, `common.h`, `config.cpp`, `default_ini.h`)**:
   - Added `LoadGameStaticMeshHolo` reading real UE3 `UStaticMesh` geometry directly from game memory (`UStaticMesh + 0x28` `LODModels[0]` → `PositionVertexBuffer` `+0x50/+0x54/+0x58` + `IndexBuffer` `+0xCC/+0xD0`), normalizing bounds, extracting sharp/silhouette edges (merging split normals), and rendering at `160×160` (`RenderTechHolo3D` + `UploadChainDynamic`) with true 3D VR view-parallax, Fresnel-shaded translucent faces, scanlines, moving vertical scan-wave, and emitter flares.
   - Mapped directly to the game's real pickup/crate 3D meshes (`MP_Pickup_AttackDrone_STAT`, `WEP_KamikazeMinePickUp_STAT` / `MP_Pickup_KamikazeMine_STAT`, `MP_Pickup_Barrier_STAT`, `MP_Pickup_AmmoCrate_STAT` / `MP_Pickup_Intercooler_STAT`, `MP_Pickup_ORB_STAT`, `PROP_NEU_EnergonCube_STAT` / `MP_Pickup_EnergonRecharger_STAT`), with procedural fallback if a package isn't loaded yet. Verified in MockXR: `MP_Pickup_AttackDrone_STAT (1898 verts, 390/1558 tris, 240 sharp edges)`.
   - **Animations & feel**:
     - Idle filled pockets float a subtle rotating mini 3D hologram inside the hip ring so you can glance down and see what's equipped.
     - Hovering a pocket expands the ring and sweeps a bright rising holographic materialization beam across the 3D model.
     - Arming (left trigger) shifts into overdrive: rapid spin, pulsing crimson-gold color shift, initial scale pop, and an expanding holographic activation shock-ring every 0.55 s.
     - Throwing tumbles the 3D hologram in full 3D before bursting into the flash + shockwave ring.
   - Configurable via `[Input] Tech3DHolo=1` (0 = fallback to 2D icons) and exposed in the VR settings menu (`3D голограммы в карманах` / `3D pocket holograms`).
2. **VR UI materialization & gesture polish (`vr.cpp`)**:
   - Weapon wheel (`BuildWheel`) and VR settings panel (`BuildSettings`) smoothly ease-out scale in (`0.78 -> 1.0` / `0.82 -> 1.0` over `110 ms`) like native Cybertronian holo-UI.
   - `TransformGesture` now fires a subtle chest-latch haptic tick (`0.22`, `25 ms`) on both controllers when both hands lock into the chest ready zone before spreading.
3. **Startup bug caught & fixed by `vr_autotest.sh` (`camera.cpp`)**:
   - `UpdateHealth` previously queried `PropOffset("Engine.Pawn.health")` on the title screen (`pawn == 0`) before `Engine.Pawn` was loaded, permanently caching `-1` and disabling the damage vignette/haptics for the whole session. Fixed to resolve offsets only once a live `pawn` exists.
4. **Automated VR-player regression suite (`_vrmod\tools\vr_autotest.sh`) — 11/11 PASS**:
   - Verified in MockXR (Swindle Continue save + OBJ06 lever save, original saves cleanly restored):
     - First-person boot & Swindle IK bind-pose (`bind ok`)
     - Damage hit & haptics (`-160 HP`), low-health eye vignette ON (`40/200`) and OFF on heal (`200/200`)
     - Physical VR melee swing (`vel_right 0 0 -4.5` -> `vr: melee swing`)
     - Left-hand mirror on `Y` swap (`mirrored from the right hand`)
     - 3D T.E.C.H. hologram renderer active (`128x128`) + pocket grab & arm (`tech fake 3` + left hip grip/trigger)
     - Pure VR lever grab with zero buttons (`native pull started`), pull to `4/4`, and post-lever 1st-person continuity.

## VR immersion & polish pack (MockXR verified), 2026-11-20 (00:58)

1. **Eye-level red peripheral damage & low-health vignette (`camera.cpp`, `vr.cpp`, `common.h`, `config.cpp`, `default_ini.h`)**:
   - `UpdateHealth(pawn)` reads `Engine.Pawn.health` (+0x350) / `Engine.Pawn.HealthMax` (+0x354) each frame.
   - `BuildDamageVignette` submits a head-locked (`xr.viewSpace`) 128x128 radial peripheral crimson vignette (clear center, smooth cubic outer fade) on hit-flash (380 ms decay) and low health (<40%, with subtle heartbeat pulse <25%); zero layers submitted at normal health.
   - Configurable via `[VR] DamageVignette=1` (0 = off) and exposed in the VR settings menu.
2. **Damage haptics on both controllers (`camera.cpp`, `vr.cpp`)**:
   - `VRDamageHaptic(dmgFrac)` fires a proportional crisp haptic thump (0.25–0.75, 70 ms) on both controllers whenever health drops.
3. **MockXR verification (`L04c_FlyingFortress_BASE_m`, Swindle)**:
   - Poked `Pawn.health` `200 -> 40` -> logged `camera: damage taken -160 (health 40 / 200, 20%)`, `camera: low-health eye vignette on (health 40 / 200)`, and created/submitted `vr: swapchain 128x128` within 11 ms.
   - Restored `40 -> 200` -> logged `camera: low-health eye vignette off (health 200 / 200)`. Original saves restored and diff-verified.

## Autonomous fixes & MockXR verification, 2026-11-20 (00:50)

Verified in MockXR (`L04c_FlyingFortress_BASE_m` Swindle + `L02a_DefendTheArk_BASE_m` OBJ06 `saves_20261108_221857`); original saves restored and verified.
1. **Levers — pure VR hand grab & pull verified in MockXR (`lever.cpp`, `camera.cpp`)**:
   - MockXR OBJ06 (`TnInteractLever_4173`): walking up (`1.2 m`), squeezing left grip on the crossbar with **zero buttons** -> immediately took the lever (pawn moved 6 uu, yaw held at 264.2 deg), pulled `0.08 -> 0.42 -> 0.67 -> 0.91 -> 1.00`, finished cleanly, and stayed 1st-person through the post-lever scripted view (`CameraActor_6884`, grace window raised `1500 -> 4000 ms`).
2. **Swindle's ship rocket turret (`camera.cpp`)**:
   - In the headset log, `AP_TurretNoBase_SKEL`'s muzzle socket was 257 uu below the eyes (inside the ship deck!). Added a vertical guard (`mz[2] < g_headPov.z - 120.0f` falls back to `g_headPov + 30 uu Z`) plus a `WorldWallHit` hull-occlusion guard that steps `g_aimPov` 3.5 m ahead along the barrel line so rockets never hit the turret/ship hull.
3. **Swindle's vehicle auto-aim gun (`vr.cpp`)**:
   - In vehicle form (`WeaponsVehicleForm()`), holding `B` now directly holds `XINPUT_GAMEPAD_RIGHT_SHOULDER` (`RB` — secondary vehicle weapon / Swindle's auto-aim turret) instead of opening the robot weapon wheel; flicking right stick up/down in vehicle form directly pulses `XINPUT_GAMEPAD_Y` to cycle vehicle weapons.
4. **Det-packs (`plant.cpp`)**:
   - Fixed premature release on ship/wall: added `g_show.sawPawn` so `PutBack(false, "attached back to site")` only runs AFTER the det-pack actually attached to `TnPlayerPawn` and then returned to `g_show.actor` (never jumps into the right hand, and releases to native wall/ship orientation afterward).
5. **Melee (`body.cpp`)**:
   - `PlaceGunPieces` keeps housing-consensus alignment active during melee so the weapon housing never shifts/drops while relative blade bones animate.
6. **Left-hand weapon mirroring on `Y` (`vr.cpp`, `tfocvr_guns.txt`)**:
   - Reverted double-negation (`g_handsSwapped` already tracks `BodyGunSide() == 0`) and removed stale `@L` entries from `BinariesVR/tfocvr_guns.txt`. Verified in MockXR L04c Swindle: `TnWeaponAssaultRifle@L` mirrors cleanly (`25.9 -18.7 -14.0` vs `-25.9 18.7 14.0`).
7. **Ground vehicle seat fixed to vehicle hull (`camera.cpp`)**:
   - `vseat` now applies to all vehicles (`vehicle && !chase && pawnYawOk`), not only flyers, so turning your real head in a car/truck keeps your calibrated seat locked to the vehicle's hull yaw.
8. **Combaticons cutscenes & Jazz fall-off-map grapple (`camera.cpp`)**:
   - For level-wide `CutsceneGameCamera` entries like `L04`, only actual cinematics (`Cine`, `Intro`, `Outro`, `Ending`) stay 3rd-person; in-level `Design`/`Vig` scenes stay 1st-person.
   - Automatic fall-off-map grapple recovery (`TnPawn._Grappler._ActiveMove` active without `TnEnvironmentGrappleMove._Input`, e.g. Jazz) returns `false` from `FirstPerson` so it uses 3rd-person game camera just like Swindle's.

## Headset test round 4 fixes, 2026-11-20 (00:19)

From `BinariesVR/tfocvr.log` (00:15):
1. **Levers grabbed directly by hand with zero buttons (`lever.cpp`)**: removed `SetLeverConditions` (`bDisabled = 1` on `TnInteractConditionWithinDistance` / `WithinAngle` caused `CanUse()` to return false on every grip squeeze, whereas pressing X without it immediately set `Users.Num -> 1`). With `SetLeverCollider` + `SpotHold` active, walking up and squeezing either grip on the crossbar now triggers `Use` directly.
2. **Swindle's ship rocket turret (`camera.cpp`)**:
   - Increased muzzle aim-origin step-out `out` from `0.2f * kWorldScale` (40 uu) to `1.2f * kWorldScale` (240 uu) so rockets clear `TnMountableTurretLockUserRocket` / ship hull collision instead of exploding on the turret itself.
   - Fixed `g_turretStickX/Y` gain from `/ 8.0f` (20x too weak, below deadzone) to `/ 0.45f` so the turret turns responsively where the player aims.
3. **Det-pack wall orientation & Swindle ship soft-lock (`plant.cpp`)**: once the game re-attaches `AttachedMeshes[1]` back to `g_show.actor` after the 0.8 s hand-plant animation, immediately call `PutBack(false, "attached back to site")` so the det-pack uses its exact native wall/ship orientation (no 90° tilt), moves with the ship, and never times out/hides at 15 s.
4. **Melee blade & no weapon jump (`body.cpp`)**:
   - `ArmsIK` keeps `A.weapon` on the calibrated grip during melee (no jumping away).
   - `MeleeHold` skips the weapon arm's shoulder subtree and `PlaceGunPieces` passes live `_Cloud` bones through during `MeleeAttacking` so the Energon melee blade/axe unfolds and animates in hand.
5. **Auto-mirrored left-hand weapon calibration on `Y` hand swap (`body.cpp`, `common.h`, `vr.cpp`)**: added `BodyGunInLeftHand()`; `GripAdjust`, `ForegripFor`, and `ShotPose` now automatically mirror `GunGrip`, `Foregrip`, and `AimTurn` whenever `g_handsSwapped != BodyGunInLeftHand()`.

## Headset test round 3 fixes, 2026-11-19 (23:42)

From `BinariesVR/tfocvr.log` (23:37:49):
1. **Flying vehicle cockpit pitch tracking (`body.cpp`, `tfocvr.ini`)**:
   - Raised `VehicleSeatCompose` `Len(sh)` sanity cap from `300 uu` to `1000 uu` (at 450 uu nose distance, pitching >35° exceeded 300 uu and snapped the camera back to horizontal while the nose pitched down).
   - `g_seatRest` now strips initial pitch/roll on capture and only adapts when the vehicle is level (<6° pitch/roll), so hovering while looking down never erases cockpit pitch tracking.
   - Default flyer cockpit seat set to `460, 75, 0` (canopy/nose top).
2. **Lever collider & instant walk-up grab (`lever.cpp`)**:
   - `SetLeverCollider` relaxes `bBlockActors` / `CollisionComponent.BlockActors` on the nearby offered `TnInteractLever` (restored on leave/off) so the player can walk right up to the crossbar with no invisible collider wall.
   - `SpotHold` holds `DesiredLocationOffset` 5 uu ahead of the player at the player's own yaw (no walk-to-spot animation); `Offer` now also checks `TnInteractBase.Users.Num > 0` for `taking` and logs `Users.Num` transitions.
3. **Doubled/flickering legs (`default_ini.h`, `tfocvr.ini`)**: disabled `LegsKeep=0` (its partial hips rotation fought with root-parented leg bones/attachments).

## Headset test round 2 fixes, 2026-11-19 (22:55)

From fresh headset log `BinariesVR/tfocvr.log` (22:55:03):
1. **3s / 15s periodic freeze eliminated (`designator.cpp`)**: removed the timed `FindClass("TnAbilityControlArtillery")` full-GObjects scan (which scanned 70k+ UObjects every 3 s for 60 s, then every 15 s). `FindAbility` now checks only the pawn's own 1–4 `Abilities` by class name (0.001 ms) and resolves artillery offsets once when actually present.
2. **Lever soft-lock fixed (`lever.cpp`, `vr.cpp`)**:
   - `SpotHold` no longer moves `DesiredLocationOffset` closer than the authored `-X` (which pushed the spot inside `TnInteractLever_540`'s collision) or far off to the side, and auto-restores the authored spot (`SpotRestore`) if a grab request is held >500 ms without starting.
   - `LeverPull` no longer auto-cancels with `B` when no hand is on the lever (e.g. started natively with `X`), eliminating soft-locks.
3. **Legs turning with gun hand (`default_ini.h`, `tfocvr.ini`)**: restored `LegsKeep=1` (had been flipped to `0`).
4. **Forearm, muzzle FX & melee blade independent of weapon calibration (`common.h`, `vr.cpp`, `camera.cpp`, `body.cpp`)**:
   - `VREyeView` now carries uncalibrated `rawAim`/`rawGrip` (`CameraRawHandPose`).
   - Gun-hand forearm/wrist (`SolveArm`) always tracks the uncalibrated physical controller regardless of `GunGrip` calibration.
   - `A.weapon` bone scale is set to `WeaponScale / cf.scale` so sockets attached to `A.weapon` (muzzle flash, tracers) sit at the scaled barrel; during `MeleeAttacking`, `A.weapon` uses the raw controller pose so the melee blade stays in the real hand.
5. **Flying vehicle nose seat (`body.cpp`, `tfocvr.ini`)**: fixed `[Vehicle.TnPlaneForm@Vortex]` (which had `Own=1` before `Seat=300 70 17`) to `Seat=450.0 40.0 0.0` and updated `BodyVehicleSeatDefault` to `450, 40, 0`.
6. **OpenXR overlay return body-ahead drift (`body.cpp`)**: `TurnBodyToHead` skips `slide` on `dt < 0` frames (returning from overlay/pause) and clamps `slide` to 220 uu.

## VR IK overhaul & headset feedback fixes, 2026-11-19

Based on headset session `BinariesVR/tfocvr_headset.log` (2026-11-18 22:52) and user feedback. Built cleanly with 0 warnings (`xinput1_3.dll` SHA256 `3C06FAFFFBF06C88C1DCC1980E751A56B5DFED7639B93516A2E590896A5AFDD4`, deployed to `BinariesVR\`). Backup: `_vrmod/backup/before_ik_and_fixes_20261119_221106`.

1. **Character Arm IK overhauled (`body.cpp`: `FindArms`, `SolveArm`)**:
   - Cached exact bind-pose bone lengths (`l1Ref`, `l2Ref`) and local orientation frames (`uRefFrameT`, `fRefFrameT`, `hFromE`) per skeleton mesh so game walk/run/draw/reload animations never stretch the arms or inject random twist/sway into shoulders and elbows.
   - Analytical 2-bone IK builds upper-arm and forearm orientations cleanly in the IK plane with a natural VR elbow pole (down, slightly back, outward).
   - Added forearm pronation/supination wrist-twist distribution (45% of wrist twist applied to the forearm, clamped to ±70°), eliminating twisted wrists when rotating VR controllers.
2. **Weapon animations & lock to controller (`body.cpp`: `PlaceGunPieces`, `ArmsIK`)**:
   - Replaced `FreezeGunShape` / fragile UE3 firing-property checks with fast strided housing-consensus alignment (`PlaceGunPieces`, O(8×N) per frame): cancels 100% of rigid walk/run/fine-aim housing tilt while preserving all relative sub-part animations (recoil, spinning barrels, slides, reload animations) automatically for every weapon.
   - `SaveGunMap` now only persists clean poses (`fine` or stationary `worst >= 0.85`), preventing crooked mid-animation maps from overwriting `tfocvr_guns.txt`. Removed corrupted `TnWeaponHeavyMG` entry from `BinariesVR/tfocvr_guns.txt`.
3. **Torso hiding (`body.cpp`, `default_ini.h`)**:
   - `C_Spine01` and `Lumbar01Robo` moved into hidden `torso[]`, leaving only `HipsRobo` (pelvis/belt) visible in `waist[]`; `LegsKeep=0` default.
4. **Vehicles & flying nose camera (`camera.cpp`, `body.cpp`, `vr.cpp`, `tfocvr.ini`)**:
   - Removed `VehicleViewFollow` / `VehicleViewReturn` / `g_vehLook` so right stick turns room-forward directly and vehicle steering follows gaze (and boost arrow under LT) cleanly without the arrow drifting.
   - Flying vehicle default seat moved forward to the nose/cockpit (`430, 45, 0` in `BodyVehicleSeatDefault` and updated `[Vehicle.TnPlaneForm]` / `[Vehicle.TnPlaneForm@Vortex]` in `BinariesVR/tfocvr.ini`) so rotors/fuselage stay clear of the eyes when diving.
   - Vehicle seat calibration (`@seat`, `@seatreset`) sits at the top of the VR settings menu (`vr.cpp` `kSettings[]`); fixed C4305 double->float warnings.
5. **Aim calibration, Metroplex designator, levers, Teletraan, doors**:
   - Removed ±45° clamp on `AimTurn` (`vr.cpp`).
   - Metroplex designator (`designator.cpp`): matches `TnAbilityControlMetroplex` by class name and retries across L02a->L02b package reloads.
   - Levers (`lever.cpp`, `vr.cpp`): temporarily relaxes native Use conditions (`SetLeverConditions`) while grabbing so the first squeeze registers reliably; door-rip gesture removed as requested (doors remain on button).
   - Teletraan (`gfx.cpp`, `vr.cpp`): compiled GFx ray-mouse (`StorePointer` / `StoreMouseTick`) and live hand markers (`BuildPausedStoreHands`) into the deployed DLL.

Headset checks: verify arm IK & forearm twist, firing/reload animations on multiple guns, ground & flying vehicle steering + nose camera, Teletraan ray-mouse, Metroplex designator on left hip, and lever grab.

## Stage 3 door prototype, 2026-11-18 (reverted 2026-11-19: doors stay on button)

Continued from cfb85e4 (Metroplex designator). The local name table contains TnInteractDoorRipOpen, TnInteractDoorRipOpenLong, TnInteractOptimusDoorRipOpen and TnInteractOptimusDoorRipOpenLong. The existing chapter III probe did not locate a live instance. Both mission locations and their native completion inputs still need headset validation.

With LeverByHand enabled, lever.cpp discovers those exact door actor classes during its existing level scan. Stand within 2 m of the actor, reach both hands toward the seam (within 75 cm horizontally of the actor centre), squeeze both grips and spread by 30 cm total, moving each hand at least 10 cm. Both controllers pulse on capture. The gesture sends one native Use pulse. While reaching, it suppresses ordinary grip-use, pickup pulling and the spread-to-transform gesture. Face-button use remains available. No scripted progress or saved game state is overwritten. The actor origin and horizontal spread are provisional until the actual prompts and handle positions are observed. Continuous door animation control is pending.

Build deployed and installed DLL hash compared with build output. No game launched. Backup: _vrmod/backup/before_doors_20261118_175958. Headset checks: Optimus inside Metroplex before awakening, then Grimlock. Record whether grab haptics occur, whether the door reacts, and any subsequent input prompt. Diagnostic log after stroke: `hands spread at rip door`.

MockXR 2026-11-18. From test checkpoint 10330 we streamed the MetroCorTrans design and art packages and moved Optimus to the actual door TnInteractOptimusDoorRipOpen_4684. On the opposite side the gesture emitted X but the door ignored it. From (-55568, 1842, 1233), facing yaw 180, spreading both held grips emitted one X pulse (0x4000). The door registered one user, ran Begin Use and End Use once each, and released the user. Visual opening, passage into the next room, haptics in a headset and the Grimlock encounter remain unverified. Original saves restored and compared. Log in _vrmod/backup/mockxr_door_20261118.log.

## Headset feedback 2026-11-17 (first priority; status here as each is done)
1. Moving the gun hand: the other arm no longer follows it, but the legs still turn after the gun.
   DONE 2026-11-18 (MockXR): the game's turn in place swings the hips (and the legs on them) 10-40 deg in the
   component at each turn of the aim (Vortex: hand turned in 20 deg steps -> hips -49 .. -111 deg); body.cpp
   TurnBodyToHead now turns the lower body (the hips and all on them but the spine, C_Spine01_Lumbar01_XB up) back
   to the hips' yaw of a straight walk, learned while walking straight (until then the hips' yaw at the start),
   standing only - walking fades it out (0.3 s), the gait is the game's. MockXR: the hips stay at the learned yaw
   through the sweep. `[VR] LegsKeep=1` (0 = the game's legs); debug `legslog 1` logs it every 200 ms.
2. Looking down where the body is hidden: tiny bits left of the body model, on almost every character.
   DONE 2026-11-18 (MockXR): the hidden parts (the torso, the clavicles' armour, the head) were shrunk to 0.01 at
   their own bones - a 100 uu chest plate stayed a 1 uu speck where its bone is, and every hidden bone left one,
   floating under the eyes. Now they shrink to 1e-4 (body.cpp `g_hideScale`). MockXR L03b, looking down (pitch -85,
   `/c/tmp_vr/look_cmds.sh`): at debug `hidescale 0.05` the pieces show beside the belt, at 0.01 (the old value) a
   dark speck is still there, at 1e-4 nothing. Debug: `hidescale <s>`; `hidebones <lo> <hi>` hides a bone range.
3. The empty hand equipped: the crosshair should go (the last gun's crosshair stays now).
   DONE 2026-11-18 (MockXR): vr.cpp BuildReticle draws no reticle while the gun hand is empty (VRRightEmpty: the
   wheel's empty slot, robot form; a turret still has its reticle). Log: "vr: reticle hidden: the gun hand is empty"
   / "vr: reticle back: a gun in hand". MockXR L04a: `wheel 1 <last>` + `wheel -1 0` -> hidden, the rifle -> back.
4. Weapon calibration: also the aim's own direction, apart from the model's (some guns' aim is off the gun), saved.
   DONE 2026-11-18 (MockXR; the speed and the lines' look are for the headset): `[Weapon.<class>] AimTurn=<right>,<up>`
   (degrees, +-45) turns the shot ray off the gun's aim pose - the reticle, the shots (camera.cpp: VREyeView.shot,
   the robot form's shot ray), the "raised" check and the scope lens all follow it; the gun model keeps its own turn
   (GunGrip). Mirrored when the gun is in the left hand (VR Y, the game's hand swap). In the grip calibration (the
   same menu entry) the right stick click switches the sticks between the gun and the aim: in aim mode the right
   stick turns the aim at 8 deg/s at full tilt, a red line shows the shot ray and a white one the gun's own aim (the
   red one is always shown while calibrating), the hint panel's line 5 says which (red text in aim mode). A saves it
   with the grip (AimTurn deleted when under 0.05 deg), Y reverts it, the weapon's settings reset deletes it too.
   Debug: `calibok 4` = the right stick click. MockXR L03b, the assault rifle (aim pose yaw -20): the stick 16.3 right
   8.4 up -> the red line 36.2 deg right 8 up vs the white 20; the reticle quad at 36.3 / 8.4 from the hand; saved
   AimTurn=12.38,-6.75 -> the reticle 32.4 right -6.8 up outside calibration; swapped to the left hand 7.6 right (the
   mirror: 20 - 12.4), -6.8 up.
5. The pause menu in the world: first it shows full screen, the world and the menu before the eyes only 1-2 s
   later - it should come up that way at once.
   DONE 2026-11-18 (MockXR): the hold (camera.cpp, MenuInWorld) waited for the UI scan (ui.cpp) to find the pause
   menu's movie - a new one each time, found 1.1-1.3 s after Menu in the user's headset log; until then the paused
   frame went to the flat screen. Now the game's pause itself (WorldInfo.Pauser, set with the menu) starts the hold
   ("camera: the game paused - held before its menu is found"). And the menus' post-process chains (MenuLookOff) are
   kept from the last hold, not looked up by a scan of all objects at each menu (125 ms each, a 250 ms hitch at the
   start). MockXR L04a (`/c/tmp_vr/pause_cycle.sh`, DELAY=15 past the opening scene): Menu -> the hold 310-350 ms
   later (the game's own pause takes that), the menu found 0.2-1.0 s after that; no lookup after the first.
6. Walking with the stick (any direction): the body falls behind the controllers and the head; standing still,
   however the arms move, it is fine. It came with "the body as in Boneworks".
   DONE 2026-11-18 (MockXR; the feel is for the headset): not a lag in time - the user's walk check lines show the
   hands on the controllers to the same 4 cm walking and standing, the pose's frame 0.00 off the drawn one. What
   trails is the legs: LegsUnderHead (2026-11-16, against "the body goes ahead of you") held the pelvis at its
   standing place, but the walk / run poses lean - the pelvis ahead, the feet back - so the strides went behind the
   eyes. MockXR L03b (`/c/tmp_vr/walk_hips.sh` + `hips_sum.sh`, cm from the eyes along the head; standing: pelvis
   -24, ankles -25): walking forward the ankles at -50 on average (-24..-62), strafing right 13 cm to the left.
   Now the held point is the stride's centre - the pelvis and the feet's middle (low-passed over 0.3 s) mixed by
   `[VR] LegsStrideHold=0.65` (0 = the pelvis alone, as before; 1 = the feet alone): forward the ankles at -33
   (-21..-46) and the pelvis at -8 (under the eyes, not ahead of them), back -28 / -18, right -11 aside. If the legs
   still trail: LegsStrideHold up (the pelvis then goes ahead - the belt into view looking down, the 2026-11-16
   complaint); `LegsUnderHead=0` is the game's poses as they are. Debug: `legsunder <0|1> [hold]`.
7. Vehicles: hitting things sometimes throws the vehicle very hard.
   NOT REPRODUCED (MockXR, 2026-11-18). The user's headset log (tfocvr_headset.log): 72 game frames/s (144 Hz
   presents), the physics variable step; in vehicle form hitches of 137-313 ms, nearly all at a transformation.
   Probe (`/c/tmp_vr/ram7.sh`, `ram7b.sh`, L03b Jazz's car at boost into the wall at y 85257, debug `framelog`):
   the car at 1630 u/s stops dead at the wall (no bounce, z within -22..+34). A long frame is cut to 5 substeps of
   1/60 s (a 226 ms frame moved the car 134 units = 83 ms of travel), so a hitch gives no big physics step. A train
   of 300 ms hitches (debug `stall 300`) through the impact: no throw; held against the wall the car climbs 13-34
   units and settles back. With the substeps raised to 24 (the whole frame simulated, debug `physsub 24`,
   `[General] PhysicsMaxSubSteps`, 0 = the game's 5) it climbs to +73 - worse, so the game's 5 stays.
   Not seen: rams into enemies / destructibles / other vehicles, or at a transformation by a wall. Ask the user
   what was hit and when (boosting? just transformed?); then `framelog` + `ram7.sh` on that.
8. The sniper scope: "it worked fine" - bring back the old one (the lens of 2026-11-16 is not wanted).
   DONE 2026-11-18: `[Input] Scope=0` is the default again - the game's own scope picture on the reticle layer, as
   before 2026-11-16 (the lens stays as Scope=1). MockXR: `scopeany 1` + LT shows no lens (the native picture needs
   the real sniper rifle - check it in the headset).
9. Low health: the big crosshair over the whole view and the HUD gone - still.
   DONE 2026-11-18 (MockXR): the cause is the HUD movie's post-process chain, not the tunnel effect's material
   (cleared before, it did not help). At low health the game calls GFxMoviePlayer.ActivatePostProcessChain on the HUD
   (Hud_GFX's SwfMovie.PostProcessChains: [0] the low-health tunnel, [1] the static discharge; the HUD player's
   CurrentPostProcessChainIndex, +0x110): the movie is then drawn into a texture of its own (exe+97E33A binds it, via
   57CEE1) and the chain's material puts it on the frame afterwards (exe+6AC986) - past hud.cpp's panel redirect, so
   the whole HUD (the big crosshair) went into the eye image at full size and the HUD's panel was empty. gfx.cpp
   HoldHudPostProcessOff holds the index at -1 (each camera update): the HUD draws as at full health, onto its
   panel; its own health bar still shows the low health. Log: "gfx: the HUD's post-process chain N held off".
   MockXR L04a at health 50 and 60 under a brute's fire (`tp -106496 131500 -3950`, `god 1`, `poke` the health):
   chain 1 held off, the HUD's Display stays split, `hudsave` shows the HUD with the red health bar on the panel.
   Debug: `rttrace <n>` also logs each target's size ("hud: rt -> WxH fmt") and each HUD Display ("gfx: display
   ... split"); `god 1` tops health up every 5 ms (100 ms let a heavy burst kill a player held at 50).
10. The machine gun still changes its place in the hand at random during play.
   DONE 2026-11-18 (MockXR): the gun's place in the palm (the hold, body.cpp `holdRot` / `holdPos`) was taken at
   the first frame the weapon bone came near the hand - in the user's log twice right after VR Y (the game's B,
   the hand swap) and back, in the middle of the swap's animation: -12.6 37.6 3.0 and -11.6 34.5 2.7 from the
   wrist instead of the hip's -25.9 18.7 14.0, and the gun sat so until the next draw; once -24.3 18.7 14.0 in a
   transformation back to the robot (the draw also scales the hand from ~0 to 1 as the gun comes out of the arm);
   once 0 0 0 (the gun hidden for the sniper's lens). Now: a hold kept for this robot mesh and gun (`@L` for the
   left hand) is taken at once; else the weapon bone's reference pose under the hand when the live one is turned as
   it (0.0 deg for every gun in the right hand: the hip pose is exactly the reference); else the live one is
   followed until it holds still 0.4 s at the hand's full size, not in fine aim, and kept (the left hand: its
   reference is turned 180 deg; it settles at 25.8 -18.6 -13.9). MockXR (`/c/tmp_vr/swap_hand.sh`, the Jazz save,
   VR Y there and back 2-3 times): right -25.9 18.7 14.0 (the reference pose, then "kept"), left "followed until it
   holds still" then 25.8 -18.6 -13.9, then "kept" both ways; L02a's start (the hand at 0.185 of its size then):
   -25.9 18.7 14.0. Log: "body: the gun in the hand (<gun>, the reference pose | held still 0.4 s | kept)".
11. Pockets: no yellow / blue dots - only the circles, and what is in them shows when the hand comes over; inside
    not small icons but the small translucent 3D models from the weapon cases on the maps, or the game's own icons
    of the items (seen in the store).
   DONE 2026-11-18 (MockXR): the game's own icons. Each pocket is a ring (orange offensive, blue defensive, 6 cm
   across) and nothing else; the left hand over one, the ring opens to 12 cm in 0.2 s and shows the item inside it
   on a dark see-through disc; taken, the same icon sits in the palm (cyan ring, red and pulsing once armed), flies
   off when thrown, shrinks back into its pocket when let go in place. The icons are the HUD's / store's
   `UI_GFxHud_p.AbilityIcon<Name>` (65 of them, always loaded; listed once, 47 ms): the item's ability class /
   archetype / name with "Default__", "TnAbility", "TnKillstreak", "Tn" taken off -> the longest icon name that
   starts it (TnAbilitySpawnDrone -> AbilityIconSpawnDrone, TnKillstreakMinePooper -> MinePooper, TnAbilityBarrier
   -> Barrier, TnKillstreakFastAbilityCooldown -> FastAbilityCooldown). Its texels: Texture2D `Resource` (+0x60) ->
   FTexture2DResource, +0x14 its RHI texture, the IDirect3DTexture9 at rhi-4 (dgVoodoo's, DXT5 64x64, managed:
   LockRect read-only works) - d3d9modes.cpp `GameTexturePixels` decodes DXT1/3/5 and A8R8G8B8 on the game thread
   (it renders there); weapons.cpp hands the pixels to vr.cpp's quad layers. No icon found: the hologram of its
   kind, as before. Not done: the 3D models of the weapon cases (an icon reads at 60 cm; a model would need the
   game to draw it in the eyes' pass). MockXR (L03b, `tech fake 3` + `tech icon`): idle - two rings 0.075; over
   the right pocket - its ring 0.15 + disc + the barrier icon 0.10; grip - disc, ring, icon in the palm, that
   pocket's ring gone. Debug: `tech icon <slot> <AbilityIcon...|class|->`, `texprobe <Texture2D>` (size, opaque
   share, mean colour as the mod reads it). Headset: whether 6 / 12 cm is right.
12. After the store sometimes no HUD (Menu and back brings it).
   DONE 2026-11-18 (MockXR): the user's headset log (23:18:41) shows the store closed and play back, but "camera:
   the held world let go" only 28 s later, when the pause menu came - meanwhile "vr: the store's screen at ..." went
   on: the menu hold (camera.cpp, MenuInWorld) stayed on in play, so vr.cpp drew the HUD as the store's screen at the
   console (behind the player) and no reticle or marks. The hold was looked at only on frames with no stereo pair,
   and after the store such a frame does not always come (hence "sometimes"; the pause menu makes one). Now
   HookViewportDraw also looks at it when a pair of play is ready while held: it lets go at once ("camera: the held
   world let go (a pair of play came)"). MockXR chapter II (`/c/tmp_vr/store_cycle.sh`, N rounds, UPG=1 through the
   upgrades): 7 closes, each let go 20 ms after "pull: no store in use", no store screen after it.
13. The dash (the stick click) must go where the head looks, not where the right hand points ("asked countless times").
   DONE 2026-11-18 (MockXR): LB reached the game in the same poll that turned the aim to the head, so the game
   started the dash along the old aim - the hand. vr.cpp now holds LB back 60 ms after the click's press in robot
   form (DashAlongHead) while the aim is already the head's; a click shorter than that still sends LB (150 ms).
   MockXR L04a: the hand 120 deg off the head, walking along the head 1350 uu/s, the click -> 2700 uu/s along the
   head (269.4, the view's), the hand's way (29.4) never. (The earlier test's head yaw was never applied: the
   script wrote it single-quoted.)
14. Levers: walk up, take it with the hand and pull - no sticking to the spot as in the game; nothing moves the
    player; let go any time and walk off; no lock while it runs.
    Done (MockXR, chapter II OBJ06, TnInteractLever_4173): the game walks the robot to the lever's own spot
    (TnInteractBase.DesiredLocationOffset, 2.4 m out) and turns it (DesiredRotationOffset) before the pull. A player in
    front of the lever (within 60 deg of its -X, past 50 uu) now has that spot held at their own place, 5 uu towards
    the lever (at the very place or behind it the game never starts the pull), and the turn at their own yaw; the
    lever's own back when it is offered no more (lever.cpp SpotHold / SpotRestore). The take from 265 / 280 / 300 out,
    40 / 50 to the side, yaw 255..285: the pawn moves 5 uu, the yaw stays. Let go by the hand, or the left stick
    pushed (walk off), mid-pull -> the game's own B cancels the pull where it is (vr.cpp LeverPull / LeverCancelB; B
    only while the pull is on - outside one B swaps the gun's hand): the gun back in the right hand, no hand swap; the
    stick held off 1.5 s so the walk does not pull it. Let go past 0.9: the game finishes it. A pull on with no hand on
    it (the hand let go as the game took it) is cancelled the same way. The reach: the crossbar within 1.9 m (was 2.4:
    nobody is walked to its spot now). The game keeps its CameraActor as the view target 0.5-1 s after the pull: the
    first person stays in the player's eyes through it (camera.cpp, 2.5 s grace on that camera) - no scene look that
    turned the player 7-10 deg. Log: "lever: its spot held at the player's", "the game's B cancels its pull".
15. First-person scenes: touching the stick by accident turns the head right without end; some scenes worse than
    before; in many places better than the old binding, with some issues.
    Done (MockXR, `/c/tmp_vr/t15.sh`, L04a, debug `fakescene <s>` = the player's own view treated as a scripted one).
    The cause: in a first-person scene FirstPerson writes no aim, so HookSetFromPOV gave the PC the camera's POV -
    the head's view. A pawn the player still drives faces the PC, and the scene's view yaw is the pawn's (+ the
    face's turn, the line-up, the player's own stick turn): pawn -> view -> PC -> pawn, for ever, at about the
    gap / CutsceneTurnTime (a touch of the stick: ~280 deg/s). Now the PC gets the game's own camera in a
    first-person scene (camera.cpp g_sceneGamePov, as without the mod; log "the PC takes the game's own camera").
    A second loop is guarded too: where the scene stick (SceneLook, turning the game's camera to the gaze) turns
    what the view follows (the pawn, the face), the gap never closes - watched in 0.6 s windows: the stick pushed,
    the game's camera turned and the view (the player's own turns taken off) turned with it -> the scene stick's
    yaw is left alone for the rest of the scene (log "the stick turns what the view follows"); pushed two windows
    with the gap not closing -> that axis off 5 s ("does not come nearer"). A 1/s log "scene yaw - pawn + face +
    line-up + own turn = target, the body" shows what the view is made of. MockXR: the stick touched 0.3 s in the
    scene -> own turn 77 deg, then pawn and view steady 7 s (before: spinning on).
16. Det-packs: doubled; not planted on the first try; not the real det-pack's look (the user's picture: the game's,
    purple with the Decepticon mark and two pods, over ours, a grey box with two cylinders).
    Done (MockXR), "Det-pack by hand v4" below: the grey box was the site's BaseMesh (the hidden anim parent); the
    real look is AttachedMeshes[1], which the game showed in the hand on its own - the double. Now [1] is the one
    carried, and nothing else. First try: the site's WithinDistance 300 / WithinAngle 45 are off while the
    det-pack is put on (the player at the wall facing it has the site's origin behind them), the use is held again
    at 2.5 s, put back to be taken again only at 6 s.
17. Vehicles' view: the follow of the vehicle's heading was not to be removed - wanted: the right stick turns the
    view while driving and some seconds later it eases back to the vehicle's heading (as in GTA).
    Done (MockXR, `/c/tmp_vr/veh17.sh`): the view (camera.cpp g_bodyYaw) eases to the vehicle's heading again
    (`[VR] VehicleViewFollow=0.3` s; 0 = no follow); the right stick adds a look aside on top of it (g_vehLook),
    which `VehicleViewReturn=2.5` s after the stick eases back (0.4 s). Both in the VR menu. A look aside never
    steers: the aim the game steers by has the look taken off it, the boost arrow is read against the heading.
    Steering by the gaze / the boost arrow is then a held turn: off the heading it keeps turning (the view after
    it), ahead it goes straight - the rate is ~ the angle / VehicleViewFollow, up to the vehicle's own most (car,
    arrow 30 deg: ~78 deg/s; Vortex 40 deg: ~130 deg/s - if too twitchy in the headset: a dead zone or a softer
    gain). MockXR L03b: the stick 0.6 s -> the view 150 deg aside, held ~2 s, back in ~1.5 s; against a wall the
    look did not turn the car; boost with the arrow 30 deg right -> turning 264 -> 108 deg in 2 s, the view
    25-38 deg behind; the arrow ahead -> straight. Debug `state` also logs the eyes in the pawn's frame and its pitch.
18. Flying vehicles: steered by the left hand too - now it tries to follow the left hand's turn while held, and
    pitch (up / down) cannot be done.
    Done (MockXR, `/c/tmp_vr/fly18.sh`, L04a Vortex): the boost steering (LT) in a flyer (weapons.cpp g_flying: the
    form IsA TnPlaneForm; `WeaponsFlyingForm()`) no longer pins the aim to the heading with a synthetic stick (the
    car's way, `WeaponsNitro()` now cars only): the aim is the arrow's yaw AND pitch, the game flies there. Without
    LT the gaze steers as before (up 25 -> pitch ~27-30, climbing). LT, the arrow 30 up -> pitch 30, climbing ~1100
    u/s; 30 down -> pitch -30, descending; 40 left -> turning ~130 deg/s; ahead -> straight.
19. Every calibration except the weapon's (body sizes, the camera on the vehicle, ...) is per character.
    Done (MockXR, `/c/tmp_vr/t19.sh`, L04a Vortex). The character is the player pawn's package (body.cpp
    `BodyCharacterName`: TR_Vortex_p -> "Vortex", "TR_", "_p", "_ROBO" cut; log "body: the player's character ..").
    config.cpp kCharKeys - WorldScale, FirstPersonEyeHeight / Forward, TurretEyeUp, LimbThickness, LegThickness,
    ArmSize, ArmLength, ShoulderWidth / Drop, ArmWidth, UpperArmWidth, HandScale, WeaponScale, HandOffset*,
    VehicleWorldScale, VehicleHeadLeash, VehicleEyeHeight / Forward, ChaseDistance / Height - are read from
    `[Character.<name>]` first, else from `[VR]` (the shared value every character starts with), else the built-in
    default (never the previous character's). The weapon grips stay per weapon (`[Weapon.<class>]`); the player's own
    sizes (UserArmSpan, UserEyeHeight) and preferences stay shared. The VR menu writes these keys to the character's
    section ("vr: menu: [Character.Vortex] WorldScale = 210"; [VR] untouched) and shows whose they are in its title
    ("НАСТРОЙКИ VR · Vortex"). A character change reloads the config (ConfigReloadIfChanged: "config: the character
    .. - its own values [..]: .."). The vehicle seat / chase camera (Menu + B in vehicle form) is saved in
    `[Vehicle.<form>@<name>]`; a character with none of its own uses the shared `[Vehicle.<form>]` (the ones set
    before this) - log "camera: vehicle form .., character .. - the seat the character's own / the shared / the
    global one". The menu's "reset this vehicle's seat" empties the character's own and writes `Own=1` there: the
    global ones for this character, the shared section left for the others. MockXR: WorldScale +10 in the menu ->
    [Character.Vortex] 210, the reload worldScale 210; the helicopter first "the shared" (Seat 400), with
    [Vehicle.TnPlaneForm@Vortex] Seat=300 -> "the character's own", the eyes 299 forward; reset -> Own=1, "the global
    one". Not tested: a second character (needs chapter select) - its log line should say "none yet" and [VR]'s values.
20. Flying vehicles: the camera at the nose (the cockpit), not the body's middle - turning right, the nose comes
    into the face.
    Done (MockXR): the seat was read along the view's yaw - with the view turned off the heading the eyes swung
    around the vehicle's middle. Now the seat (camera.cpp, vseat) is along the vehicle's own heading (eased in /
    out 0.25 s at a transformation): Vortex, the seat base 400 forward - the view turned by the stick (body yaw 2 vs
    the pawn's 271 deg), the eyes stayed 400 forward / ~0 right of the pawn. The seat's place itself is the per-
    vehicle seat calibration (Menu + B in vehicle form) - put it at the nose there if it is not.
21. Det-pack: when it is planted a model shows in the right hand and the det-pack goes where the right hand is, not
    on the marker.
    Done (MockXR): the game's plant attaches [1] to the player's hand socket and plays its arm; [1] is kept on its
    own wall spot (absolute transform) through it until the game hides it (6 s), and the pawn is not walked to the
    site's origin (its walk target held at the player's, as for levers). Nothing in the hand, the wall blows.
22. Levers: the game's long pull must stay - a heavy lever follows the hand slowly, with a big lag; it must not be
    done at once.
    Done (MockXR): the hand's angle is where the lever wants to go; the lever goes there no faster than the game's own
    pull (all of it in the pull's _InputDuration: 2.0 s at OBJ06, longer for a heavier one), easing its speed in and
    out (lever.cpp kHeavyGap 0.25 of the travel at full speed, kHeavyEase 0.15 s); the gap between the hand and the
    lever buzzes in the hand (a strain haptic every 90 ms, 0.08 + 0.3 x the gap). The hand at the half at once: the
    lever 0.04 -> 0.27 -> 0.49 over ~1 s; a slow glide to the end lags behind the hand, at 0.90 the game finishes it.
    Log: "lever: the hand at .. wants .. -> .. at +0.50/s".
23. Vortex's scene (he pulls the lever that drops the bridge's supports): the camera must not leave Vortex's head.
    Done (MockXR, simulated - `/c/tmp_vr/t23.sh`). The headset log: the pull's end cut to the game's camera on what
    it did - CameraActor_8844 (L04a_Ridge_Design_m) for 2.2 s after the ridge's lever TnInteractLever_540, a 52 s
    cinematic (view target 4AF03F00, skipped twice) after the bridge's TnInteractLever_1092 - and the L04
    `CutsceneGameCamera` rule gave both to the game's camera ("first person off"). Now (camera.cpp FirstPerson) a
    scripted view that is on when a by-hand lever's interaction ends, or comes within 1.5 s of it, is the lever's own
    scene: the player's own eyes through all its cuts ("camera: the lever's scene cut to ..."), until the view target
    is the pawn again (at most 2 min, then the scripted views' own rules); one such scene per lever end. In the game's
    cinematic mode the eyes follow the robot's animated head (the special-move path), the arms the game's. The L04
    rule stays for every other scene. Not reproduced with the real lever: at the Continue save (checkpoint 06) Kismet
    keeps TnInteractLever_1092 hidden and uncollidable until later objectives (SeqEvent_RemoteEvent_13170 / _4924,
    "Started_Checkpoint_06A/06B" from GameplayStarted, then the objectives' events), and poking bHidden /
    bCollideActors does not make the game take it. Debug `fakeleverscene <lever s> <view s> <actor> [actor2]` writes
    the camera's ViewTarget: a by-hand lever's pull with the game's camera on <actor>, then its scene (<actor>, from
    its half <actor2>), then the pawn. MockXR L04a: `fakeleverscene 3 8 CameraActor_3814 CameraActor_4651` (both in
    L04a_Bridge_Vig_m) -> "kept in first person", "the scene its pull set off: still the player's own eyes", the cut
    to 4651 kept, "over" at the pawn's view, no "first person off", the pawn's yaw 270 throughout; the control
    `fakeleverscene 0 5 CameraActor_3814` (no lever) -> "the game's camera (CutsceneGameCamera)", first person off
    for 5 s as before. Headset: pull the bridge's lever and watch the supports fall from Vortex's eyes; the log
    should show "the scene its pull set off".
Then: "Next, after the user's headset test" below.

## Next, after the user's headset test (the user's message of 2026-11-17)
The user tests everything in "What to check in the headset" below first; these two come after that, not before.
(2026-11-17: tested - the feedback above comes first.)
1. Stage 2, the Metroplex designator. Now: the ability is activated (RB; B tapped in VR) and a beam appears - it goes
   from the head. Wanted: the beam comes out of an item carried on the belt, as in Contractors Showdown: take the
   item (grip), its beam comes out of it, aim it, the trigger fires the call. (VR_DESIGN.md: the left hip; put away by
   letting go / back on the hip.) Lead, not checked: the ability is likely `TnAbilityMarkAreaBase` (a
   `TnAbilityInputOverride`) from the `subclasses TnAbility` list below - find what draws the beam and where it
   takes the aim from (the camera / the head), and feed it the item's ray instead.
   DONE 2026-11-18 (MockXR only; the hip spot, the feel and the beam's look are for the headset):
   - The game's call: `TnAbilityControlMetroplex` < `TnAbilityControlArtillery` (TransContent, not TransGame) <
     MarkAreaBase < InputOverride, the player's Abilities[0] in L02b (resource 15 of 15; the game spends it when the
     call comes on, gives it back on B, keeps it spent after a strike). On (RB): `InputOverrideActive` (+12C, the pad is
     the ability's: A = the strike there, B = off), a `TnArtilleryMarker` (`_ArtilleryMarker` +14C) where the game's
     aim hits; its beam is the marker's `_LaserParticleComponent` (+1E4, MarkTargetLaser_FX) on the head's
     SkillSocket_Primary - first person shrinks the head to nothing, so the beam came out of the eyes.
   - designator.cpp (game thread, each camera update): finds the ability (its class among the pawn's
     AbilityManager.Abilities), ready (resource >= needed) and on, tells vr.cpp (`VRSetDesignator`); while the
     designator is in the hand and on, the beam's component is made absolute (AbsoluteTranslation / Rotation / Scale
     bits - the head bone's 0.001 no longer shrinks it) with its Translation the designator's tip in the world
     (`CameraVRToWorld`); put away, its own bits and translation go back. Log: "designator: ..." on each change.
   - vr.cpp: the designator sits on the left hip (`DesignatorAt`: the belt's frame, `[Input] BeltOffset` +
     `DesignatorOffset=-0.08,-0.02,-0.16` m), shown when the player has the ability (a 6 cm ring, green ready / grey
     not yet; the free left hand near it (0.15 m, `LeftHipItem`: the nearest of it and the grenade pockets) - the ring
     grows, the icon rises, a tick). The left grip takes it (the icon to the palm; ready: RB, the call on - if the game
     lets that RB pass, as just after a load, RB again a second later, at most 3). In the hand and on: the game's aim
     (eye.shot in LocateEyes) is the designator's ray (the left aim pose, from 6 cm ahead of it) - the marker and the
     reticle follow the hand; a pulsing green ring in the palm. The left trigger: A (the strike there; A is no longer
     held once the call is off - no jump); not on but ready: RB; not ready: a light buzz. Let go / out of robot form /
     the transform gesture / the ability gone: back on the hip (B if the call is on and no strike was called; a call
     asked under 1.5 s ago gets its B when it comes on). Menus and scenes drop it silently. The pocket grab, levers
     and the left use ignore a left hand holding it. `[Input] Designator=1` (0 = off; the call by B tap as before).
   - MockXR L02b (`saves_L02b_cp7362`; /c/tmp_vr/tdesig.sh .. tdesig4.sh): shown (ready) -> taken -> on, the beam
     from the left hand (dump: a thick red beam from the fist to the marker); the hand 30 deg left -> the marker
     30 deg left, 10 deg down -> on the ground 15 m out; let go -> B, the resource back (15); taken, the trigger -> A,
     the strike called, no jump (the pawn's z steady); 69 m out: nothing hurt; 10 m out: Optimus dies 5 s later
     (god 1 does not save him - the game's own strike, as with the pad); after a strike: shown grey, taken "not
     ready yet", the trigger a buzz. The quads (MockXR logs them, not in the eye dump): 2 at the hip (ring 0.12,
     icon 0.09), 2 in the hand. The first RB after the load was let pass twice of 3 runs -> the RB retry.
   - Headset: the hip spot (DesignatorOffset), whether the beam's start sits at the fist, the strike's reach.
2. Stage 3, doors opened by hand: in Optimus's chapter, inside Metroplex before he wakes it, and again later in
   Grimlock's chapter. Needs a save or the chapter select at those places; find the door's actor / Kismet (likely a
   use-prompt + matinee like the levers, `lever.cpp`) and do it the lever's way - the hand takes it, no button.
- Not doing: the flight yoke (VR_DESIGN "Полёт") - the steering wheel was removed by the user's feedback of
  2026-11-14 (the head steers, the left controller under boost); only if the user asks for it again.
- Recon for stage 5 (abilities by gesture, the list goes to the user for approval): `subclasses TnAbility` (new
  debug command, `subclasses <Class> [max]`: every loaded class under a class, with its parent) lists 51 classes.
  The player's: Sprint, Dodge, Shockwave (Vortex's [0] in L04a; [1] Sprint, [2] PlaneDash), Grapple (Jazz),
  Cloaking (Cliffjumper), Disguise, Shield, Barrier, Hover, MoonJump, RageTransform / GrimlockStampede (Grimlock),
  Whirlwind (< Melee), HardLock, Aoe / AoeHeal, HealBeamBase, MarkAreaBase (< InputOverride), SpawnDrone /
  SpawnSentryBase / SpawnProjectile / SpawnInventory / CreateInventory / Poke, ExplosionPath, RollerSphere
  (+ GravityAura), TruckRam, TankSpin / TankNitro, CarNitro / CarBarrelRoll, PlaneDash / PlaneBarrelRoll; the AI
  ones (CloakingAi, HoverAI, ShockwaveAi, ShockwaveOptimusPrimeAi, SpawnMinionsBase) and the multiplayer kill
  streaks (TnKillstreak* / TnKillStreak*) are not the player's. Which character has which is not mapped yet.

## Session 2026-11-16: the user's list (status here as each is done)
1. Scenes from the head: "in some scenes the camera's direction does not match the position and direction of the
   character's head". Done (MockXR): "Scenes: the robot's face and eyes".
2. The helicopter / plane view: the model flies into the camera or covers the view when the head moves. Done
   (MockXR): "The seat on the vehicle's body". The user's advice: "don't work with the mesh, move the camera and fix
   it at a better place, relative to a fitting part of the mesh".
3. The Teletraan: the upgrades menu opened, but buying an upgrade did not work. Done (MockXR): "The store's
   upgrades".
4. The Teletraan's screen on the Teletraan itself, the world staying (and the game's pause menu); at most a slight dim.
   Done (MockXR): "Menus in the world".
5. Wall bombs: today only a button. Wanted: near the spot the game's translucent marker of where it goes, the game's
   bomb on the belt; take it from the belt into the hand, carry it into the marker, and it is planted in place.
   (Later: "only near the site, maybe not on the belt, seen and lit so the player knows what to do".) Done (MockXR):
   "Det-pack by hand v3" (in "Video feedback: the belt, ..." below).
6. The gun calibration as in the old WFC mod (`C:\Games\Transformers - War for Cybertron`). Done (MockXR): "Weapon
   calibration as in TWFC-VR".
7. T.E.C.H. pockets as in Half-Life: Alyx: the hand over a pocket -> a smooth animation shows the item / ability in it
   (its game model, small); taken out, it stays in the hand; arming and disarming marked by a look, a vibration and
   a sound; thrown -> it activates, seen flying, and vanishes with an animation (not just gone from the hand). Done
   (MockXR): "T.E.C.H. pockets as in Half-Life: Alyx".
8. A full list of what to check in the headset (the user tests later). Done: "What to check in the headset" below.
9. The lever: "no button to start it - walk up in the game and pull it with the hand". Done (MockXR): "The lever
   taken by the hand".

### What to check in the headset (item 8; all of it is MockXR-only so far)
Everything built since the last headset session (2026-11-15 evening), newest first within each part. Each line:
what to do -> what should happen; in brackets what to change if it is off. Every real-runtime session's log is kept
as `BinariesVR/tfocvr_headset.log` (MockXR runs no longer wipe it) - send it with the notes; most lines below have
a log line of their own (in the sections named). Settings: `BinariesVR/tfocvr.ini` (most also in the settings menu).

Scenes and menus
1. A first-person scene (any chapter) -> the view looks where the robot's head looks, from its eyes, and follows the
   head's turns; the eye height like in play (follows too much / too little: `[VR] CutsceneFollowAngle=35` up /
   down; the play height: `CutsceneEyes=0`). "Scenes: the robot's face and eyes".
2. The Combaticons' scenes (L04a's opening, its later ones, L04b, L04c) -> the game's own fly-by camera, not stuck to
   a robot; name any scene of another chapter that should go on that list. "The Combaticons' scenes".
3. Scenes in general (rolled back to how they worked before the other AI's round) -> no jump when a scene comes back
   within 3 s, the right stick still picks weapons in scenes. "Scenes as before the other AI".
4. The Teletraan store -> its screen stands on the console, the frozen world around the head in stereo, readable
   with no dim (place / size: `[VR] StoreScreenAt=30,0,-25,1.4` = UU before the console, UU right, UU up from the eyes,
   width m; the old flat screen: `MenuInWorld=0`). The pause menu (Menu) -> the same held world, its panel before
   the eyes. "Menus in the world".
5. The store's upgrade view -> the nodes seen, the stick moves through them, A buys the selected node (the game's
   purchase sound), B back to the list, B again closes the store. "The store's upgrades".

Vehicles
6. The Vortex helicopter / a jet in flight, turns and dives -> the hull never comes into the eyes, the horizon stays
   level while the hull tips; the rotor blades at the top in fast flight bother or not (Menu + B in vehicle form: the
   seat by hand). "The seat on the vehicle's body".
7. The seat by hand: Menu + B in vehicle form, a grip pulls the world (the hand towards you = you forward), A saves,
   Y back, B cancels -> 1:1 in direction and speed; the chase camera's adjustment the same (not tried in MockXR).
   "The vehicle seat by hand".
8. The jet / helicopter form -> the game at full frame rate (it was 8 fps). "Low fps in the jet / helicopter form".
9. The car -> steers where the head looks; under boost (LT) it turns to the left controller's blue arrow at once, no
   delay (the gain: full lock at 25 deg off). "The car steers by the head, the arrow under boost".

Hands, guns, the body
10. Weapon calibration: Menu + B in robot form (or the menu's "Adjust the weapon's grip") -> the gun hand's grip held
    keeps the gun still in the room, the hand moved under it and let go takes the grip there (B: the hand's turn
    too); the orange dot where the hand really is, dots to the white grip point; the left grip moves the green front
    grip cube; A saves and exits (also while held), Y undoes, Menu + B cancels; nothing ends without A. The feel, the
    dot's size, the panel's lines fitting, the left-handed gun. "Weapon calibration as in TWFC-VR".
11. The gun walking and standing -> the same along the aim, always. "The gun rigid in the hand".
12. Walking with the stick, the head turned in the room -> the hands do not trail or lead the view, the body does not
    go ahead of you (the walk check lines in the log). "The body ahead of you on the left stick", "Walking lag",
    "Walking offset, again".
13. Jumping -> the crosshair whole (its top prong not cut off) and sharp. "The crosshair's top prong cut off in jumps".
14. The sniper rifle, LT held -> the round zoom lens on the gun: its place and size, the sniper's own zoom, the
    sharpness, whether the gun should be hidden then. "The sniper's lens".
15. The weapon wheel's empty hand (slot 0) -> the arm the game draws unarmed, no flicker into the gun and back; other
    characters, a left-handed gun. "The wheel's empty hand".
16. A turret -> the shots (and the beam) out of the barrels, along the barrels, not out of the hand. "Turret shots
    from the barrel".

Levers, grapple, det-packs, T.E.C.H.
17. A lever: walk up, reach out (0.25 m ahead of the head, the crossbar within 1.9 m) and squeeze -> the game takes
    it, no button, where you stand (not walked to its spot, not turned), and that hand holds the crossbar at once;
    its tilt is the hand's about a point 0.35 m under it (`[Input] LeverRadius`), heavy: it follows the hand slowly,
    buzzing while behind it; let go or walk off mid-pull -> cancelled, you walk away; let go near its end -> the game
    finishes it; the left hand too, other levers (the old way: `LeverGrabStart=0`). "The lever taken by the hand",
    "The lever: the tilt is the hand's", "The lever by hand", items 14 / 22 above.
18. Jazz's grapple after a skipped scene (the Cliffjumper one) -> by hand as ever; if it wants the stick again, the
    log's grapple lines say which condition failed. "The grapple after a skipped scene".
19. A wall bomb site -> near it the game's det-pack floats by you, lit, the game's translucent ghost on the wall; take
    it, it grows to the ghost's size and turn in the hand, let go on the ghost -> planted, the wall blows. Is it
    noticed, is 0.32 m right (`[Input] PlantBombSize`), with the body turned away. "Det-pack by hand v3".
20. T.E.C.H. (an item bought in a store - no test save has one): the free hand over the left hip (offensive) / right
    hip (defensive) pocket -> the item rises out as a hologram with a shimmer and a buzz; take it (left grip) -> it
    stays in the palm; the left trigger arms it (red, beeps, a buzz) and disarms it; let go armed (a throw) -> the
    game uses it, the hologram flies, then a flash; let go unarmed -> back into its pocket. Check: the item in the
    right pocket (the game's slot order is inferred), its kind's name in the log ("weapons: T.E.C.H. ... shown as
    ..." - is the drone a drone), the size by the belt and in the palm, the throw's flight against where the game's
    real item lands, the sounds' volume (`[Input] TechSoundVolume=0.5`, `TechSound=0`), the left-handed setup, the
    pockets' place on the body (`BeltOffset`); the old way with no arming: `TechArm=0`. "T.E.C.H. pockets as in
    Half-Life: Alyx", "T.E.C.H. belt pockets".

Still open from before: the det-pack in the hand and the empty arm's forearm were never confirmed; the L03b scene
before Jazz takes the sniper rifle (the user's item 3 of 2026-11-15) was not tested, as asked.

### Done 2026-11-16
- **Scenes: the robot's face and eyes** (item 1). Before: a first-person scene looked from the head bone + the play
  eyes' offset turned by the pawn's yaw, its forward lined up with the game's camera (a shot of the robot from the
  front turned the view round) and turned only when the pelvis turned 45 deg. Now (body.cpp `ResolveFace` /
  `FaceWorld`): the face is the eyelid bones under the head (`L_/R_Face02_EyelidUp`, `..03_EyelidDn` - 4 in
  Optimus' skeleton, 23 apart, 19 forward and 24 up from the head bone in the bind pose); the eyes = their middle,
  the face's forward = (left eyelids -> right ones) x up, held in the head bone's frame (a nod leaves it; rolled on
  its side: the nose). Kept per frame for the player's mesh (`BodyHeadFace`) and each puppet (`BodyPuppetHead`'s
  eye / face). camera.cpp: `[VR] CutsceneEyes=1` (new) - the scene's eyes are the robot's own eyes (0 = the head
  bone + the play offset, now turned with the face); the line-up puts the head's forward on the face's
  ("scripted view lined up with the robot's face (pawn yaw + N deg; the game's camera looks M deg from it)");
  `CutsceneFollowBody` follows the face's turn (`[VR] CutsceneFollowAngle=35` deg, new; the pelvis' 45 when no
  face), a switch between the two keeps the view where it is. In play the face is checked against the pawn (300
  frames: "in play the robot's face looks N deg from the pawn"; over 120 deg = another skeleton's L/R swapped: the
  face is turned round) and the play eyes against the robot's own. MockXR (`C:/tmp_vr/face_test.sh`, chapter II from
  the chapter select, Optimus): the opening scene (`L02a_DriveIntro1_VIG_m`) "lined up with the robot's face (pawn
  yaw + 0; the game's camera 1 deg from it)", "the scene turns the robot's face -35 deg - the view follows" (the
  head turning to the Ark's crew), the eye dump from the eyes over the hands at the console; in play the face 2 deg
  from the pawn, the play eyes (MockXR's head at 0) 21 back and 28 lower than the robot's own. Headset: whether the
  scenes now look where the head looks, whether following its turns is too much (CutsceneFollowAngle higher) or
  too little, the eye height in scenes vs play (CutsceneEyes=0 for the play height).
- **The seat on the vehicle's body** (item 2). Why the model flew into the eyes: the seat was a point off the pawn's
  place and yaw, but the drawn vehicle moves on its own - MockXR, the Vortex helicopter (`TR_Vortex_VEH_p.VH_Vortex_SKEL`,
  75 bones, its own actor and mesh component; the form is a `TnPlaneForm`): its body bone `C_Body_XB` (bone 1, 158
  forward / 16 right / -30 up from the pawn at rest) goes 110-130 uu forward and pitches -13 deg in forward flight,
  56 back / +9 in backward flight, and the whole vehicle tips to where you look (looking down: -23 deg pitch, the
  seat 118 lower). Now (`[VR] VehicleSeatOnMesh=1`, new; 0 off, 1 flying forms, 2 every vehicle): body.cpp
  `VehicleSeatCompose` (in the vehicle mesh's compose) takes the seat's rest on that bone 400 ms after the vehicle
  settles ("the seat's rest on the vehicle taken ..."; refined while standing still), then each frame moves the seat
  as the bone moves it, position only (`BodyVehicleSeatShift`, world uu; off in scenes, transformations, the chase
  view and the seat's hand edit) - the eyes ride on the drawn hull, the horizon stays level. The vehicle's frame and
  the pawn's place are the ones read at the last draw (`g_vehDrawn`: the mesh origin from the pawn was the same
  168 / 12 / -145 drawn and read now, no frame lead). camera.cpp adds the shift to the seat, glided in and out over
  0.3 s ("camera: the seat base ..."), before the head leash. The Vortex's own seat (`BodyVehicleSeatDefault`, when
  the ini has no `[Vehicle.<form>]` seat): 300 forward, 70 up, 17 right - over the nose's top, in front of the mast,
  well under the rotor's disc (blades at 133-141 up). MockXR eye dumps (`C:/tmp_vr/fly_seat.sh`): 250 / 88 had a
  blade over the top third of a hover; 300 / 70: a hover clean, looking down 40 deg shows the nose's tip, looking up
  the rotor overhead, head 15 cm down and 30 cm back still over the hull, forward flight: a blade over the top of the
  view when the disc tips forward with the body (dumps freeze the rotor; in the headset the blades sweep there).
  The old `VehicleHideNear` (hiding the parts near the eyes) is gone. Menu + B still moves the seat by hand (saved
  per form; the body's move is added to an own seat too). Not checked: the jets (another chapter), the Vortex's
  blade sweep in motion. Headset: whether the hull still comes into the eyes in flight, turns and dives; whether
  the blades at the top in fast flight bother (Menu + B lower / forward); the horizon level while the hull tips.
- **The store's upgrades** (item 3). Why it failed: X opened the upgrade view, but the mod's store buttons stayed
  the item list's - A called `buttonEquipSelectedItem` (nothing for a node), B closed the whole store. The store
  movie's ActionScript (dumped from the running game's memory, read-only: `C:/tmp_vr/gfxdump.py <pid> <dir> <word>`,
  then `as2dis.py`; the movie is not in `UI_GFxStore_p.xxx`, that has only its textures) has two views,
  `_root.shellAnchor_mc.shell_mc.storeContainer_mc.ViewMode` = "shell" / "upgrade"; in the upgrade view the first
  node is focused, the stick moves the focus (`SelectedUpgradeNode`: `upgradeId`, `upgradeStatus` 0 can be bought /
  1 bought / 2 locked behind the node before it, `upgradePurchasePrice`), its own buttons are A =
  `buttonUpgradeSelectedNode`, Back = `buttonBack`. Its buy looks only at the money (too little: the credits flash)
  - it would buy a locked node or the same one again. Now (`xinput_proxy.cpp` `Merged`, gfx.cpp
  `GfxStoreUpgradeView` / `GfxStoreBuyNode`): in the upgrade view A buys the selected node only with status 0
  ("gfx: store: buying the node X (N credits)", else "... is bought already / locked"), B goes back to the list, X
  and Y / grips do nothing; the item list is as before. MockXR (`C:/tmp_vr/store_up5.sh`, the chapter II save
  `saves_20261111_120236`, `TnInteractStore_1865`, VR buttons through vrpose): X -> "upgrade", the first node
  `AssaultRifleReserveAmmo` (1600); A bought it (credits 2175 -> 575, status 1); A again: "bought already"; the stick
  down to `AssaultRifleMeleeDamage` (locked, 8000), A: "locked", no money gone; B -> "shell"; B closed the store.
  Headset: the upgrade view's nodes seen and moved through with the stick, the purchase sound, B back then B close.
- **Menus in the world** (item 4). Before: a menu that pauses the game (the Teletraan store, the pause menu) stopped
  the camera updates and with them the stereo pairs - the whole back buffer went to the flat theater screen, the
  world gone. Now (`[VR] MenuInWorld=1`, camera.cpp `HeldPairWanted` / `HeldPov`): the frozen world is drawn on in
  stereo from the moving head - the eye base and the body's turn as the last pair left them, the head live - only
  straight from first-person play (a pair less than 3 s before) and never in a scene ("camera: a menu paused the
  game: the world held in stereo around the head" / "the held world let go"); vr.cpp's present skips the hands' and
  HUD marks then. The menu is the HUD panel: the store's on its console (`[VR] StoreScreen=1`,
  `StoreScreenAt=30,0,-25,1.4`: camera.cpp `PlaceStoreScreen` traces from the eyes towards the store - pull.cpp
  `StoreInUseAt` - 25 UU below eye height, the panel 30 UU before the first surface hit, turned to the player, 1.4 m
  wide; vr.cpp `BuildStoreScreen`), the other menus before the eyes as before. The menus' own look of the world
  (made for the flat screen): the game turns on `LocalPlayer.bOverridePostProcessSettings` (a depth of field with a
  64 kernel and focus 0: all blurred) and puts its chain's `MaterialEffect_3407` (dark outlines;
  `UI_GFxStore_p.StorePostProcess`, `UI_GFxPause_p.PauseMenuPostProcess`) into the player's chain - not its own
  chain's DOF, that one is not drawn. While held the override is cleared every frame (left to the game when the
  hold ends - it clears it as the menu closes) and the two materials' bShowInGame is off (put back after). No dim:
  the player chain's SceneMultiplier changed nothing in the image, and the user's "at most a slight dim" allows
  none. MockXR (`C:/tmp_vr/store_view2.sh`, `saves_20261111_120236`, the store opened with vrpose's right grip): "the
  store's screen 280 UU from the eyes (a surface 310 away; the store 663)", "vr: the store's screen at 0.00 -0.12
  -1.40 (local), turned -0 deg, 1.40 m wide", "the menu's post-process override (its blur) off", "the menus' look of
  the world off (2 materials)"; the eye dumps sharp and without outlines under the store and the pause menu (B
  closes the store, Menu opens / closes the pause; held -> let go each time), the override 0 after both. Headset:
  the store's screen place on the console (StoreScreenAt: distance, height, width), whether it reads well over the
  world without a dim, the world held still around the head with the menus open, the pause menu's panel.
- **The lever taken by the hand** (item 9; `[Input] LeverGrabStart=1`, new; 0 = as before: the grip anywhere is the
  use button, then reach out). Before: the game's pull began only with X (the grip squeezed anywhere), then the hand
  reached out to the crossbar. Now: lever.cpp offers the nearest lever within LeverNear that the player could take
  (its pull action not `_Succeeded`; `Offer`, log "lever: <name> offered to the hand: its crossbar N m ahead of the
  eyes ...", and "lever: its pull action there / the player's / input on / ..." as it changes) - its crossbar's ends
  go to vr.cpp (`VRSetLever(..., state)`: 0 offered, 1 the game taking it, 2 its pull on). vr.cpp `LeverStart`
  (before the grip-use): with an offered crossbar within 2.4 m (flat) of the eyes a NEW squeeze takes it if the hand
  is at the crossbar (0.30 m) or reached out towards it (0.25 m ahead of the head, flat, within 0.5 m of the head ->
  crossbar line, not under 0.8 m below the eyes) - "vr: a squeeze by the lever: the right hand N m from its crossbar
  ... - reached for it / not at it". Taken: a tick in the hand and the mod holds the game's X (`LeverWantInteract`)
  while that grip stays squeezed until the game's pull is on (the game stands the robot at the lever as ever; given
  up after 4 s with no pull: "the game did not take the lever ... squeeze again"); then that same hand holds the
  crossbar at once ("vr: the game took the lever - in the right hand that reached for it"), no second reach. A grip
  elsewhere with a lever that near is no use button (nothing happens); farther, or a lever already pulled, the grips
  are the use button as ever. MockXR (`C:/tmp_vr/lever_grab_test.sh`, OBJ06 `TnInteractLever_4173`, from the usual
  approach 2.2 m from the crossbar): the right grip low at the side - "not at it", no X, not taken; the hand reached
  out 0.55 m and squeezed - X held, the game's pull on 1.7 s later, held by that hand, pulled along the hand's way to
  a quarter, a half, the end - the game finished it ("native interaction ended"); the grip again by the pulled lever:
  no offer, X as ever. (A first try let go of X after 2 s - the pull came at 1.7-2 s and was missed once: now 4 s.)
  Headset: the reach from where you stand (2.4 m, 0.25 m out), whether the take snapping you to the lever's spot
  feels right, the left hand too, other levers.
- **T.E.C.H. pockets as in Half-Life: Alyx** (item 7; builds on "T.E.C.H. belt pockets" below - the same two pockets,
  the same left grip to take; `[Input] TechArm=1`, `TechSound=1`, `TechSoundVolume=0.5`, new, all three also in the
  settings menu after ZoneHaptics). vr.cpp `g_tech` (UpdateInput) and `BuildEquipmentMarks` (the frame), sound.cpp
  (new). What happens now:
  - The free hand over a pocket with an item: the item rises out of it in 0.2 s (eased), 4.5 cm up, bobbing and
    swaying a little, in a cyan ring, the pocket's dot shrinking under it; a soft rising shimmer and (ZoneHaptics) a
    light buzz - "vr: T.E.C.H. offensive item (drone) shown over the left pocket". The hand away: it sinks in 0.15 s.
  - Taken (the left grip there): it comes from where it had risen into the palm in 0.12 s and stays there (3.5 cm to
    the palm's side, 3 cm ahead of the grip; mirrored when the hands are swapped), a thump and a click - "...taken
    from the left pocket (left hand): the drone - the left trigger arms it".
  - Armed / disarmed by the left trigger (on at 0.6, off under 0.35; a trigger already squeezed when the grip took it
    does not arm): armed - the icon red, flashing bigger at first, a red ring pulsing, two rising beeps and a 50 ms
    buzz (0.5), then a short high beep and a tick every 0.5 s; disarmed - the orange / blue icon in the cyan ring
    again, two falling beeps and a lighter buzz.
  - Let go armed: used (the game's own item, as before - d-pad left / right), and the hologram flies off the hand with
    the hand's speed (12 m/s at most, gravity), spinning and growing, 0.5 s (a whoosh and a chirp), then goes in a
    flash with a white ring widening, 0.4 s (a pop) - "...used: the drone let go armed (hand moved 0.47 m, 5.1 m/s)
    - flying, then gone", "vr: T.E.C.H. drone gone (the end of its flight)".
  - Let go not armed: not used - it goes back into its pocket in 0.25 s, shrinking (a low click) - "vr: equipment put
    back (let go not armed: back into its pocket)". Transforming does the same; a menu taking the input drops it
    silently. `TechArm=0`: as before (used when let go 0.25 m away or thrown forward), with the same look.
  - Why holograms and not the item's game model: the item meshes are not loaded in every level (none for the drone /
    barrier in Jazz's L03b: debug `smcs [filter] [max]` lists the StaticMeshComponents loaded, with owner and mesh)
    and the mod cannot create mesh components. Each kind is a 128 px glowing outline drawn by the mod (scan-lined
    fill, rim, a light): the drone (a round body, two rotor arms, an antenna, an eye), a mine (a
    disc with eight spikes), a barrier (a hexagonal shield), a sentry (a turret on three legs), anything else a cube.
    The kind comes from the ability's class / archetype / name ("Drone", "Mine", "Sentry" / "Turret", "Barrier" /
    "Shield" / "Wall"), logged once: "weapons: T.E.C.H. offensive item <name> (<class>, <archetype>) - shown as the
    drone". Orange offensive, blue defensive, red armed. sound.cpp: the sounds synthesized once into in-memory WAVs,
    played by PlaySound on a thread of their own (a new one cuts the one playing).
  - Each mark is a quad layer (up to 4 for the pockets); the runtime's limit is read now ("vr: headset found: <name>
    (N layers at most)"), a frame with more leaves the last marks out ("vr: N marks left out ...", 5 s apart).
  - Debug: `tech fake <bits> [k0 k1]` - the kinds shown for the faked slots (0 cube, 1 drone, 2 mine, 3 barrier,
    4 sentry).
  MockXR (L03b, `tech fake 3 1 3`; `C:/tmp_vr/tech_alyx_test.sh`, the look from the per-quad dumps
  `C:/tmp_vr/tech_look_test.sh`): over the left pocket - the dot 0.04 m, ring 0.09 and drone 0.06 risen 5 cm; taken
  - ring 0.10 and drone 0.08 at the palm; armed / disarmed / armed - the ring red 0.12-0.13; thrown (5 m/s ahead, 1 up)
  - the drone 0.10 at 0.85 m out, then at 0.5 s 2.5 m out and 0.7 m down the flash 0.56 and the ring 0.68, gone at
  0.9 s; the right pocket's barrier taken and let go unarmed - back to the pocket (0.06 shrinking), "put back"; the
  trigger squeezed before the grip - not armed. The drone, mine, barrier, sentry and cube outlines all read and stand
  upright. The flash's first core was a speck at 2-3 m: made broader (core 0.22, halo 0.85, 24 rays) - checked in an
  offline render of the texture, not yet in MockXR. Headset: the look and size by the belt and in the palm, where it
  sits in the hand, the arm / beep feel and the sounds' volume, the throw's flight against where the game's real
  item lands, the kinds' names with bought items (no save owns one), the left-handed setup.

## Session 2026-11-15: where things stand, the user's answers, the plan
The other AI's last round (2026-11-14 20:39, deployed 20:40, backup `backup/before_regressions_20261114_203904`) was
never run in the headset. What it changed:
- body.cpp `TurnBodyToHead`: `turn = WrapUU(bodyYaw - pawnYaw)`, the mesh-yaw calibration removed.
- vr.cpp: a B tap while `CameraGrappleTarget` is valid sends the game's Y (`yPulse`); the grapple tension keeps its
  state 500 ms through a tracking loss.
- camera.cpp: the head / hands hidden in scenes and special moves (hands kept for a lever, the left one for the
  grapple); boost: aim pitch 0, yaw = the pawn's, `g_vehicleSteer` from the left controller's forward yaw in body
  axes (3 deg dead zone, /42 deg); a late latch moves both eyes by the pawn's location change before drawing (robot
  form, no scene / special / turret); the targeting hook uses `g_vehicleShot` / `g_aimPov` off a turret.
- The cutscene comfort blink (`cutscene_blink.h` + its test) is deleted (the user reverted it).

The user's answers (poll, 2026-11-15; the headset log of 2026-11-14 20:23-20:38 was the build before that round):
- Works: the transform by spreading the hands, Jazz's grapple by hand. The body following the right hand is not
  reported any more.
- Broken: walking with the stick - the hands lag behind the view (the view itself is fine); the turret - shots come
  from the hand (they should come from the barrel, along the barrel); the lever - the hand disappears, is not on
  the handle, the handle does not follow the hand.
- Boost steering: "wrong way". Wanted: the vehicle drives where the blue arrow over the left controller points
  (a world direction: turn until the heading matches, then straight on), not a stick-like turn rate.
- T.E.C.H.: the user did not know how to reach the second one. Wanted: two pockets on the belt - left hip = slot 1
  (offensive, d-pad left), right hip = slot 2 (defensive, d-pad right), both visible, each used by taking it and
  throwing it (as slot 1 works now). The head zone goes. Done 2026-11-16 (MockXR): "T.E.C.H. belt pockets".
- The grapple: in one mission, after skipping the Cliffjumper scene, the grapple wants the stick, not the hand.
- The sniper: a TWFC-style zoom lens (a round magnified cut of the eye image around the aim, only under LT).
  Done 2026-11-16 (MockXR, with another gun standing in for the sniper): "The sniper's lens".
- Combaticons first-person cutscenes: the camera should fly through the scene (the game's own fly-by), but it
  sticks to one of the characters - out of the body, facing the wrong way. Fix scene by scene.
  Done 2026-11-16 (MockXR, the L04a opening): "The Combaticons' scenes: the game's camera".
- Not confirmed yet: the det-pack in the hand, the empty arm's forearm.
- Order: walking -> turret -> lever -> boost -> grapple after the skip -> T.E.C.H. pockets -> sniper lens ->
  cutscenes.

### Done 2026-11-15
- **Walking lag (the hands trailing the view)** - body.cpp `BodyCompFrameNow` / `BodyNoteDrawn`. Measured in
  MockXR (a temporary diagnostic, removed): when ComposeSpaceBases runs, the pawn has moved already (its Location
  then = at the camera update = at the draw), but the robot component's LocalToWorld is still the last frame's - it
  trails the pawn by exactly that frame's step, and matches it (offset 0 0 -155) by the draw. ArmsIK put the hand
  targets into component space through that stale frame, so the drawn hands were a frame's step (and turn) off
  the view, jumping with the uneven steps. Now ArmsIK and TurnBodyToHead use the frame as it will be drawn: the
  one drawn last (noted in camera.cpp HookViewportDraw), moved and turned (yaw) as the pawn has since - only while
  the component still holds exactly that drawn frame (else the game has updated it). Log (1/s for 30 lines, then
  1/30 s, only while moving): `body: the drawn frame: the pose's frame X off it (the game's own was Y off)`.
  MockXR L03b: walking, strafing, walking + turning: 0.00 off every time; the game's own frame was 2-36 units off.
- **Walking offset, again** (user, 2026-11-15 late: "pushing the stick, the hands are a little ahead of the
  controllers and the body goes ahead of you - forward, back, left and right alike"; maybe a build before the fix
  above). Not reproduced in MockXR: at the draw (after the eyes' late latch) the eyes, the robot's frame, its hands,
  the IK's grip targets and the shoulders keep their places to 0.1 cm standing and walking 13-35 cm a frame, forward,
  back and sideways (VR stick and debug stick); the latch moved nothing; dumps looking down: the hands in the same
  place. So for the headset:
  - The drawn frame is noted on every gameplay draw (also AFR / no stereo pair - the pair path alone noted it, and a
    draw outside it left the next pose on the stale frame), and the head bone (`NoteHead`: the scene eyes and their
    calibration) goes through the foreseen frame too.
  - **Walk check** (always on, camera.cpp HookViewportDraw -> body.cpp `BodyDrawLog` / `WalkCheck`): while walking,
    1 line a second for 20 lines (then 1 in 30 s, 60 at most), and a `standing` line after each walk:
    `body: walk check walking: step <f r> cm | pose frame <foreseen | already new | no drawn frame | ...> | rhand <f
    r u> lhand <f r u> cm (controller axes) | latch ...` - the drawn hand bone against the controller where the
    player sees it (the eyes + the hand's offset from the head), in the controller's axes: it must be the same
    walking and standing (MockXR: rhand -3.9 5.2 -2.3, lhand -4.0 0 0 in all of them). A difference along the
    step = the offset the user sees, and the `pose frame` field says whether the foresight ran.
  - main.cpp `KeepHeadsetLog`: at start a `tfocvr.log` from a real runtime (its `vr: runtime` line not MockXR) is
    copied to `BinariesVR/tfocvr_headset.log` - the MockXR runs no longer wipe the last headset session's log.
  - debug `drawlog <s>`: the full numbers each 2nd frame (eyes, robot, hands, grip targets in the pawn's axes).
    Test `C:/tmp_vr/walk_check.sh` (L03b, VR stick 4 ways), `walk_offset_vr.sh` (drawlog).
- **The gun rigid in the hand** (user, 2026-11-15: "the gun sometimes points along the aim, sometimes not - it
  moves; tie the model to the hand, nothing may move it"). Cause: the gun's body (the arm's `_Cloud` pieces) is
  placed from a frozen shape on the weapon bone (b0db7fe), and a frozen shape the game's pose kept 15 deg off for 1 s
  was taken again - the walking / running poses turn the body 22-27 deg against the weapon bone and the blades, so
  each walk re-froze it (MockXR L03b: `taken again` 3 times in 5 s, 37 of 38 pieces). Now (body.cpp
  `FreezeGunShape`): the shape is taken only standing still (`PawnMoving`: the pawn's Velocity under 40 uu/s), 0.6 s
  after the draw, the pose still for 3 frames, and is then **final** - nothing the game's pose does takes it again.
  Walking on from the draw: after 2.5 s a provisional shape, taken once more at the first still stand. The one
  retake left is b0db7fe's guard against a fold-out freeze: in the first 5 s after a freeze, once, standing still,
  not fine-aiming, most pieces 15 deg off for 1 s. The final shapes are kept per robot mesh, gun class and hand
  (16): a gun drawn again unfolds live and takes its kept shape after 0.6 s (`gun: the kept shape again`). Logs:
  `gun: shape frozen from the game's still pose (... ) - final` / `- provisional, taken again standing still`.
  MockXR (2026-11-16) `C:/tmp_vr/gun_rigid_test.sh` (L03b rifle) and `gun_rigid_test2.sh` (chapter II, BurstRifle):
  one final freeze 0.8 / 1.0 s after the draw, none again over four walks and LT. Not exercised: the kept shape on a
  redraw (both saves have one gun). Headset: the gun the same along the aim walking and standing.
- **Turret shots from the barrel, along the barrel** - weapons.cpp `WeaponsTurretMuzzle`, camera.cpp turret branch.
  The turret's (and its gun's) skeletal mesh sockets are scanned once per turret (log `weapons: muzzle scan:`); the
  best named ones (muzzle 3 > barrel / fire / flash / tip 2, at least 2) are averaged in world space (SpaceBases
  atom + socket offset + LocalToWorld). On the ion turret (AP_Turret_SKEL) that is MuzzleFlash01/02_L/_R - both
  barrels. The shot (g_aimPov) starts 0.2 m out from there along the turret's own rotation (+ the 3 deg lead), and
  the PC's POV (SetFromPOV) and the targeting view point both use it now, not the hand / the eyes. No muzzle socket:
  the eyes + 1.5 m along the barrel. Log every 3 s: `camera: turret shots from the muzzle ... along pitch/yaw`.
  MockXR OBJ06 (TnMountableTurretIonicDisplacer_12106): straight with the hand at the chest and 0.7 m low, 40 deg
  left, far right and down past the stops: the origin follows the barrels each time (0.7 m ahead of the eyes, under
  them), along the turret's rotation; the muzzle flash fires. The ion blaster hits instantly (no projectile actor),
  so the path itself is not seen in MockXR - headset check: the beam out of the barrels, not out of the hand.
- **The lever by hand** (user: "the hand disappears, it is not on the handle, the handle does not follow the hand")
  - lever.cpp (rewritten), vr.cpp `LeverPull`, camera.cpp lever view. `[Input] LeverPull` is gone. (Taking and the
    tilt redone after the evening feedback, item 2 below: no lean, the tilt follows the hand about a pivot.)
  - The crossbar: AP_InteractLever_SKEL bone C_Robo04_XT is the hinge (still), C_Robo05_XT the crossbar's middle (the
    only bone the pull moves); mesh local Y along the crossbar, -X towards the player. Its path over the pull (angle
    from straight up, distance from the hinge) is a 7-point table measured at OBJ06 (`kPathT/kPathAngle/kPathRadius`;
    it eases in: -24.3 deg at 0..0.05, -13.9 at 0.25, 63.6 at the end). The model matches the live bone within 1 uu.
  - Taking it: the grip (use, X) takes the lever natively; vr.cpp then gets the crossbar as a segment (its ends 70 uu
    either side of the middle, `VRSetLever(lever, a, b, bar)`). The game stands the robot 1.4 m from the crossbar
    (its long arm reaches it); the player is not moved. A squeezed grip reached out towards it (`kLeverTakeAhead`
    0.2 m ahead of the head, flat, along the head -> crossbar line; the farthest-out hand) takes it (log `lever: taken
    by the ... hand ... it turns about a point N m under the hand`); until then `vr: the lever's crossbar N m ahead,
    the ... hand N m out - reach out to it`.
  - Held: the tilt follows the hand (`[Input] LeverRadius`, 0.35 m). Taken, a pivot is set LeverRadius from the hand
    along the crossbar's direction from its hinge at the current travel; the lever's angle is then the hand's angle
    about that pivot in the plane across the hinge (`AngleOf`, mesh X/Z), mapped back to the travel through the path
    table (`PathTravel`), set at once - no rate limit. Pushed on past the lever's start the pivot slides with the hand
    (no dead way back); the hand under the pivot (over 120 deg either way) or nearer than 5 cm to it keeps the lever
    where it is. From 0.9 the game finishes the pull itself (the stick held back). The robot's hand IK holds the
    crossbar (`LeverHandPose`). No head calibration at a lever (`LeverInteractionActive`).
  - The lever's own scripted view (~1.5 s after the take) is kept in first person (log `camera: the lever's scripted
    view kept in first person`) - it had hidden the hands like a scene.
  - Log every 500 ms while held: `lever: pull ... (model off N uu; X m ahead of the eyes, Y m under)` and `lever: the
    hand at A deg about the pivot (D m from it), wants T`; at the take and after a slide `lever: the hand's way: 0.25
    at x y z; ...` (headset local metres).
  - Test: `C:/tmp_vr/lever_angle_test.sh` (OBJ06, TnInteractLever_4173; the hand at the side first - not taken -
    then reached out, then along `the hand's way` to a quarter, a half, back, all the way; `NODUMP=1` skips dumps).
  - MockXR OBJ06 (2026-11-15, evening): the hand at the side (0.10 m out) - not taken; reached out to 0.45 m ahead -
    taken, the pivot slid with the hand to the start; the crossbar stays 1.41 m ahead of the eyes, 0.29 m under. The
    hand along the logged way (0.25 at 0.20 -0.28 -0.39 ... 1.00 at 0.20 -0.46 0.01): -13.9 deg -> 0.25 (pull
    0.26), 14.2 deg -> 0.50 (0.51), back -> 0.25, all the way -> from 0.91 the game finished it, the interaction
    ended. The dumps: the robot's hand on the crossbar, the view in front of the lever (not in it). After the finish
    the game's own end animation takes the crossbar past the table (model off up to 76 uu); the hand goes with the
    live bone. Headset: the arc's feel (LeverRadius) and other levers' meshes.
- **Boost steers to the arrow** (user: "wrong way"; wanted: the vehicle goes where the arrow points)
  - camera.cpp vehicle branch, `boostSteer` (LT held in vehicle form): the arrow's forward (the physical left
    controller's aim, through the body's yaw: `Mul(body, ...)`) is a world yaw; `g_vehicleSteer` = (the arrow's yaw -
    the vehicle's) / 25 deg, clamped - the gain of the gaze steering. The vehicle turns until it heads where the arrow
    points, then goes straight; straight back keeps the side the turn began on. Was: a turn rate from the
    controller's yaw in the room's axes (3 deg dead zone, /42 deg) - it kept turning whenever the arrow was not along
    the room's forward axis, though it pointed ahead of the player.
  - The view no longer follows the vehicle (`VehicleViewFollow` gone from the default ini and the menu; an old ini's
    line is ignored): both steering modes aim at a world direction (the gaze, or the arrow under boost) - turning
    the view with the vehicle turned that direction with it, so a held glance or a held arrow turned the vehicle
    forever. The right stick still turns the view (and the gaze and the arrow with it).
  - Log every 500 ms under boost: `camera: boost - the arrow A deg, the vehicle V deg: D deg off, steer S`.
  - Test: `C:/tmp_vr/boost_test.sh` (the last checkpoint, L03b: from the start facing 263 - the one way with room,
    ~2200 uu to a wall - the car with LT held, the arrow 45 deg left / 30 deg right / straight).
  - MockXR (2026-11-15): the arrow 45 deg left (-142 deg): the car -97 -> -105 -> -128 -> -134, steer -1.00 -> -0.55
    -> -0.33, then the wall threw it about; 30 deg right (-67): -92 -> -76, steer 0.98 -> 0.37, then the wall;
    straight: steer 0.00, the yaw steady. Against a wall the car squares up to it and does not turn (no speed).
    Headset: the gain (full lock at 25 deg off) and the feel.
- **The grapple after a skipped scene** (user: "after skipping the Cliffjumper scene the grapple wants the stick") -
  not reproduced; the log now says why the hand does not pull a grapple:
  - camera.cpp: each grapple move on the pawn, once per change: `camera: grapple move <addr> <class>: active N,
    input <obj>, scene N, vehicle N, view target the pawn / another - the hand pulls it / not the hand's` (the hand
    needs: no scene, robot form, a `TnEnvironmentGrappleMove`, active, with its `_Input` and target).
  - vr.cpp `GrapplePull`: a grapple the hand would pull but held off - `vr: a grapple held off the hand: gameplay N,
    a menu has the pad N, store N, movie N` (every 2 s).
  - Test: `C:/tmp_vr/grapple_test.sh` (title -> Campaign -> chapter V, every scene skipped by the VR B held, as the
    player does, until OBJ1 in first person; then TnEnvironmentGrappleActor_11706: a B tap, the right hand back).
  - MockXR (2026-11-15): the opening scene (SeqAct_Interp_15187, 14 s) skipped at 5.3 s, OBJ1; the B tap ->
    `grapple move ... TnEnvironmentGrappleMove: active 1, input ..., scene 0 - the hand pulls it`, the pull started at
    0.24 m, the destructible came down (SeqAct_TnActivateDestructible). Headset: when the stick is wanted again,
    those two lines in `tfocvr.log` say which condition failed (and which scene came before).

### Headset feedback 2026-11-15 (evening) - the list
1. Boost: the car sometimes does not turn to the left controller's arrow at once - "sometimes a very big delay".
2. Lever: its tilt must match the controller exactly; starting it puts the player inside the lever.
3. L03b: before Jazz takes the sniper rifle the scene does not start, movement is off - a jump and a dash start it
   (the user suspects the other AI's first-person scene fix; backups in `backup/`).
4. The gun sometimes points along the aim, sometimes elsewhere.
5. Weapon calibration must not end without a confirmation - only when everything is set.
6. Vehicles: the head steers, not the right controller; under boost the left controller (the arrow).
7. Vehicle seat calibration: no numbers - move yourself relative to the vehicle with the grips, then save.

- **Scenes as before the other AI** (item 3; user: "don't test the Jazz scene, restore how scenes worked from the
  backup"): the scene parts of the other AI's first-person scene round (`backup/before_codex_20261114_011241` ->
  `before_lever_20261114_014753`) are rolled back to `before_codex`: `leftAt` is no longer cleared when the scripted
  view ends (back in a scene within 3 s keeps the line-up again, no new jump), no `boneCalm` resets, `sceneTurn`
  cleared out of a scene again, the menu-camera branch no longer zeroes `g_gameplayTick` / `g_fpTick` / the pair,
  `StereoActive()` is the stereo tick only (not `CameraInGameplay()`), and the right stick's flick picks weapons in
  scenes too (vr.cpp). Kept: the scene lock on the head's middle (`eye.headX`, the same idea), the lever's view, the
  grapple by hand, the turret, vehicle steering, B = the ability in a cinematic (Vortex), the robot facing the head
  (`HookSetFromPOV`, a later round). The Jazz scene not tested (as asked); MockXR smoke only: first person, the pair drawn.

- **The lever: the tilt is the hand's, no lean** (item 2): the "inside the lever" was the LeverReach lean (the eyes
  moved 0.9 m towards the crossbar) - gone, with `CameraLeverLean` / `CameraUnleanedBase` / `LeverReach`. Reaching
  out (0.2 m ahead) takes the crossbar; its angle is the hand's about a pivot LeverRadius (0.35 m) under the hand,
  at once, no rate limit (see "The lever by hand" above).

- **The car steers by the head, the arrow under boost** (items 1, 6):
  - Cause 1 (the right controller steered): in vehicle form `HookPlayerViewPoint` gave every non-render caller the
    right hand's shot (`g_vehicleShot`). One of them, `+376A6A` (the PC function exe+376A30), writes the view point
    back into PC.Rotation after `SetFromPOV` - and the car (not boosting) heads along PC.Rotation, at once. So the car
    went where the right hand pointed; the gaze aim (`g_aimPov`) was overwritten every frame. Now that caller gets
    the steering aim (`g_pvpSteer = 0x376A6A`; `vpsteer <rva>` changes it, `vpcallers [reset]` lists the callers -
    in vehicle form only +376A6A and +659843 ask). The shots still go from the right hand (the targeting view
    point `kTargetingViewPointRet` gives `g_vehicleShot`).
  - Cause 2 (the delay): the nitro lasts its `NitroDuration` (5 s, `TnAbilityCarNitro`) and stops on hits, not as
    long as LT is held; the mod took LT for the nitro - it pinned the aim to the car's own yaw and fed the right
    stick (ignored without the nitro), so after the nitro the car did not turn at all (the user's log: 11 s of LT,
    1.5 s at steer +1 -> 2 deg). weapons.cpp reads `TnCarForm._Boosting` (+1F4 mask 2; `weapons: nitro on/off`);
    `WeaponsNitro()`: only with the nitro on the stick steers and the aim is pinned; else the car steers natively to
    the aim = the arrow's way.
  - The boost steer leads the car's own turn: `BoostSteerLead=0.25` (s; `boostlead <s>` debug) - the steer aims at
    the heading that far ahead at the car's yaw rate (filtered ~80 ms), so it straightens out before it overshoots.
  - `VehicleHeadAim` is gone from the menu and the default ini (an old ini's line is ignored): the head always steers.
  - Test `C:/tmp_vr/steer_test.sh` (the Jazz save `--from saves_20261115_192057`, facing 218 from 54806 87434).
    MockXR (2026-11-15): (A) the head ahead, the right controller 45 deg left: yaw 218 throughout (was 173 at once);
    (B) the head 45 deg left: 173 at once; (S) standing, firing with the right hand 45 deg left: the shot traces
    (flags 228bf) 45 deg off the steering aim, i.e. along the hand; (C) LT, the arrow 45 deg left: 218 -> 208 ->
    194 -> 188 -> 186 under the nitro, 173 when it went off; (D) after `tech fill` the same. Headset: the feel.

- **The wheel's empty hand: the arm the game draws unarmed** (user: "the arm is invisible, or it keeps turning
  into the gun and back - no character shows it right"; in the scenes where the game itself puts the gun away -
  chapter I Optimus meeting Ratchet, Cliffjumper on the stairs - the arm is right):
  - What draws an arm: the robot form's `TnArmAttachmentManager` (`TnRobotForm._ArmAttachmentManager`, +E4) has
    `_RightArmAttachments` (+108) / `_LeftArmAttachments` (+120), each a `TnArmAttachmentContainer`
    {`SearchStrings` (+0, "ArmLoR", "ArmUpR"), `Meshes` (+C)}: Jazz `RB_Jazz_CHARSKEL_ArmLoR`, `ArmUpR` and a wheel
    `StaticMeshComponent`; Optimus `RB_OptimusPrime_CHARSKEL_ArmLoR` / `ArmUpR`. Skinned on the robot's own mesh
    (`ParentAnimComponent`). With the gun in a hand that side's meshes are `HiddenGame` and the gun's own meshes
    (`...R_SKEL`) draw the whole arm - so shrinking the gun took the arm with it, and the old bone-hiding left
    pieces of gun armour.
  - Now (body.cpp `ShowFreeArm`): while the empty hand is chosen the gun stays the game's current weapon (vr.cpp
    keeps its trigger off); that arm's attachment meshes get `HiddenGame` cleared every frame and the gun's meshes
    are scaled to 0.001 (`SizeGun`). Over: the meshes hidden again if the gun is still in that hand (else left to
    the game), the gun's scale restored. The native holster (`TnWeapon._IsHolstered`, `[Input] EmptyHandHolster`)
    is gone - the game took the gun out again at once (the endless transform). A bone mirror was tried first and
    dropped: with the gun out the arm's `_Cloud` bones are already posed as the free arm's (0.2 deg).
  - Log: `body: the empty hand: the right arm's own N meshes shown, the gun's shrunk away: <meshes>`, `body: the
    empty hand over: the arm's N meshes hidden again (the gun in that hand)`.
  - Test `C:/tmp_vr/empty_hand_test2.sh` (Jazz, `--from saves_20261115_192057`) and `empty_hand_test.sh` (chapter
    II OBJ06, Optimus' BurstRifle), env `HAND` / `LEFT` poses. MockXR (2026-11-15): both - the gun -> the empty
    hand: a plain forearm (Jazz's dark one as the left arm, Optimus' red one with the fist), the same in two dumps
    (no transform cycle); slot 0 -> the gun transforms back. Headset: other characters, a left-handed gun.

- **Weapon calibration as in TWFC-VR** (item 6 of the 2026-11-16 list; supersedes "marks you move" below; user: "I
  liked the weapon calibration in the old WFC mod", and before: "the old mod showed the two-handed hold's place and
  where the hand is as you move it against the gun - now it is blind", "it must not end without a confirmation").
  TWFC-VR's way (its `GripCalib`: the right grip held freezes the gun, release takes the hand's place) in vr.cpp
  `GripCalibUpdate` / `CalibRelease` / `CalibLocate` / `GripCalibRotate`, `GripApply`, `BuildGripMarks`:
  - Menu + B (or the menu's "Adjust the weapon's grip") as before. The gun hand's grip held (0.6 on, 0.35 off): the gun
    stays still in the room - `GripApply` gives the game the adjusted poses frozen at the squeeze (`g_calib.frozenAim`
    / `frozenGrip`, under `g_wgMutex`); move the hand under it and let go: `s = inv(rawAim.q) * (frozenGrip.pos -
    rawGrip.pos)` - the gun's grip point stays where it was held; its turn stays the hand's as before, or with B on
    (`g_calib.rotate`, "the hand's turn too") `gq = inv(rawAim.q) * frozenAim.q` - the gun keeps its held turn too.
  - Marks (`BuildGripMarks`, up to 5): green - the front grip (yellow and bigger at the left hand / held), white - the
    grip point (where the game's hand holds the gun); while held still orange - where the hand really is now (the raw
    controller), two small orange dots from it to the grip point. The muzzle / barrel / blue marks are gone.
  - The left grip (a new squeeze within 12 cm of the green cube, in the gun's frame) takes the front grip and moves it
    on the gun, also while the gun is held still (re-based when that changes). The sticks turn it finely (nothing
    held, not held still), as before.
  - B: the turn too ON / OFF (the panel's line redrawn, `HintPanelRedraw`); A saves and ends (with the gun still held:
    the hand's place taken first); Y back to how it started (and not held still); Menu + B cancels. B no longer
    cancels; nothing ends it but A, Menu + B, the gun gone from the hand or the hands swapped. The panel: 8 lines
    (the right grip held, the orange / white dots, the green cube, B ON / OFF, the sticks, Y / Menu + B, "A - save and
    exit (nothing is saved without A)").
  - Log: `vr: grip adjustment marks (LOCAL m): the grip ..., front grip ..., the controller ..., the left hand ...`
    (once), `the gun held still (the gun hand's grip) ...`, `the hand moved under the gun N cm[, turned too] - turn
    ... shift ...`, `B - the hand's turn taken too ... / only where the hand is ...`, `the left grip takes the front
    grip (N cm from it)` / `takes nothing (the green cube N cm away)`, `the front grip let go - ...`, `saved (A)`,
    `cancelled - nothing saved`. Debug: `calib`, `calibok` (A), `calibok 2` (B), `calibok 3` (Y).
  - Test `C:/tmp_vr/calib4_test.sh` (`--from saves_20261115_192057`, Jazz, TnWeaponAssaultRifle; the ini and
    headset backed up and put back). MockXR (2026-11-16): the green cube taken (0.0 cm), 5 cm on -> front grip
    0 0 -0.300; away from it -> takes nothing (42.4 cm); held, the hand 8 cm right, let go -> shift -0.080 0 0; B ->
    the turn too (not cancelled); held, the hand turned 20 deg -> turn 20.0 deg, shift -0.075 0 -0.027; the sticks do
    nothing while held, the right stick 1 s -> 47 deg; Y -> 0; held, 5 cm down, A while held -> the move taken,
    `[Weapon.TnWeaponAssaultRifle] GunGrip=0,0,0,1,0,0.0500,0`; Menu + B while held -> cancelled, the ini unchanged;
    nothing reached the game meanwhile. The quads at the dump (mockxr.log, held, the hand 8 cm right): orange 0.04 at
    the controller (0.23), the dots 0.01 at 0.20 / 0.18, white 0.03 at the held grip (0.15), green 0.05 at the front
    grip, the panel 0.64; the reticle follows the held gun. (MockXR's eye dumps hold no quads.) Two exceptions while
    loading (TFOC.exe+98D71F, +15432C) are in the earlier runs' logs too.
  - Headset: the feel of holding the gun still and moving the hand under it, the orange dot's size, the panel's
    lines fitting, the turn too (B), the left-handed gun.

- **Weapon calibration: marks you move, then a confirmation** - superseded the same day by "Weapon calibration as in
  TWFC-VR" above (item 5; user, 2026-11-16: "I liked it better when we
  placed markers - place them, confirm, done; now you have to put the hand there yourself and it does not always
  land right"; look at other VR games). Others: FRIK (Fallout 4 VR) moves and turns the weapon's offset with the
  sticks and saves only on a save - leaving discards
  ([guide](https://github.com/rollingrock/Fallout-4-VR-Body/blob/main/docs/weapon-adjustment-guide.md)); UEVR
  attaches the weapon to the other hand to move it, then a save, with fine sliders
  ([docs](https://praydog.github.io/uevr-docs/usage/adding_6dof.html)). Now (vr.cpp `GripCalibToggle` /
  `GripCalibUpdate` / `GripCalibSave` / `GripCalibUndo`, `BuildGripMarks`):
  - Menu + B (or the menu's "Adjust the weapon's grip"): the gun stays live in the hand, drawn with the grip as it is
    being set (`g_calib.edit` / `fore`: `GripFor` / `ForegripFor` give them while adjusting; nothing frozen).
  - 6 marks: orange - the grip (where the game's hand holds it); white - the muzzle 0.40 m along the barrel and two
    small dots between; green - the front grip; blue - the controller. What the left grip would take is yellow and
    bigger (held: bigger still).
  - The left grip (a new squeeze; a mark within 7 cm, else the barrel within 12 cm) takes and moves while held: the
    muzzle - the barrel turns about the grip towards the hand; the grip - shifted, not turned; the front grip - moved
    on the gun; the barrel - the whole gun goes and turns with the hand. The sticks (nothing held): the right one
    turns left-right / up-down, the left one rolls about the barrel, 25 deg/s.
  - A saves (`[Weapon.<class>] GunGrip`, `Foregrip` once the front grip was moved; in use at once), Y goes back to
    how it started, B or Menu + B cancels: nothing is written without A. Nothing reaches the game meanwhile
    (triggers, sticks, A, X, Y, stick clicks); the grips stay off for use / turret / melee until both are let go.
  - Log: `vr: grip adjustment marks (LOCAL m): ...` (once), `vr: grip adjustment: the left grip takes <what> (<d> cm
    from it)`, `... <what> let go - turn ... shift ... front grip ...`, `saved (A)`, `cancelled - nothing saved`.
    Debug: `calib` = Menu + B, `calibok` = A, `calibok 3` = Y.
  - Tests `C:/tmp_vr/calib_test.sh`, `calib_test_front.sh` (L03b, the ini backed up and put back; the pose file
    written through a rename - MockXR read a half-written one and the grip "let go"). MockXR (2026-11-16): the muzzle
    10 cm right -> 14.0 deg (atan 0.1/0.4); the grip 5 cm down -> shift y -0.050; the barrel, the hand 3 cm up and
    turned 20 deg -> the gun 20 deg on, about the hand; the front grip 3 cm right, 5 cm on -> 0.030 0 -0.300; the
    right stick 1 s -> 26 deg; Y -> 0; A -> `[Weapon.TnWeaponAssaultRifle] GunGrip=0,-0.1222,0,0.9925,...`; B after
    a move -> the ini unchanged. Headset: the feel, the marks' look.

- **The body ahead of you on the left stick, found** (user, 2026-11-16: "the body goes ahead of you only when the
  left stick moves the character, any way - not the hands, not walking in the room; it did not before the Boneworks
  body"). Cause (camera.cpp eye base / body.cpp `TurnBodyToHead`): the eyes sit `FirstPersonEyeForward` (30 uu, 15 cm)
  ahead of the pawn along the ROOM's forward (`g_bodyYaw`, the right stick's turn), the robot's head as far ahead along
  the body's own facing. BodyFacesHead turned the skeleton to the head about the pawn's location: a head turned θ in
  the room (the player not facing the play area's forward) left the body 15 (1 - cos θ) cm ahead of the eyes and
  15 sin θ cm aside, and walking - the body squares up to the head at once, standing it lags up to 50 deg - brought it
  out whichever way the stick pointed (MockXR, head 60 deg: the pelvis -17 -12 cm from the eyes in the head's axes
  against -24.6 0 at 0 deg; `eye-pawn 7.5 13.0` = exactly 15 (1 - cos 60), 15 sin 60). Before BodyFacesHead the body
  faced the aim, which walking does not turn. Now:
  - `TurnBodyToHead` slides the turned skeleton by `fwd (dir(room yaw) - dir(body yaw))` (`CameraEyeForward`: the
    camera's `g_bodyYaw`, `g_baseFwd`): the head's upright line is the eyes' again, the body turns about it as a body
    turns under its head. MockXR head 60 deg: the pelvis -24.1 -1.1 standing, -24.6 1.1 walking forward, -24.9 1.5
    back (log `body: turned to the head's way: -60 deg from the aim's, slid 30.0 uu under the eyes`).
  - `LegsUnderHead` (body.cpp, before the turn): the game's walk / run poses carry the pelvis ~7 cm ahead (-25 ->
    -17.7 cm from the eyes, MockXR); walking, the pelvis is held where it stood (all bones moved back, 60 uu at most,
    flat; standing it glides to the pose in 0.4 s); the strides still play. `[VR] LegsUnderHead=1` switches both.
  - debug `drawlog` now gives the body in the HEAD's axes ("ahead of you" = where you look); the walk check keeps
    the pawn's. Test `C:/tmp_vr/walk_hips.sh` (`HEADYAW=60`). Headset: walking with the head turned in the room.

- **The crosshair's top prong cut off in jumps** (user, 2026-11-16: "when jumping the top of the reticle sometimes
  leaves the frame"). vr.cpp `UpdateGameReticle` cut `kReticleCut` = 0.2 of the HUD's width around the centre of the
  crosshair layer for the VR reticle. The game's crosshair is a tripod: the top prong at the full spread radius, the
  side ones at 0.87 of it across and half of it below, so a spread past 0.1 of the width loses the top prong first.
  MockXR L03b, the assault rifle (hudwatch, `C:/tmp_vr/jump_reticle.sh` + `reticle_extent.py`): the top prong 135 px of
  2392 standing, up to 165 in jumps, the cut's edge at 239 - wider-spread guns go past it. Now 0.4 (out to 0.2 of the
  width), the reticle chain 1024 px (was 768); the quad's size follows `kReticleCut`, so the crosshair keeps its
  angular size (MockXR: the quad 3.70 m at 11.9 m, was half). Headset: the crosshair whole in jumps, still sharp.
- **Low fps in the jet / helicopter form** (user, 2026-11-16: "in the aircraft form the game runs at very low FPS";
  headset log: 8 game frames a second, `slow mod step weapons 104 ms` all the time in vehicle form). engine.cpp `IsA`
  walked the class chain one parent at a time, each step a `FindObject("Default__<class>")` over all objects; weapons.cpp
  asks every frame whether the vehicle form is the car's (`IsA(form, carForm)`, the nitro), and the plane's and the
  helicopter's forms are not, so their whole chains were walked every frame. Now each class's parent is looked up once
  and kept (`ClassParent`, keyed by the class's address and checked against its FName at each use). MockXR, the user's
  L04a save (Vortex, `C:/tmp_vr/jet_fps.sh`): before, weapons 107-114 ms a frame, 8.1 game fps in the helicopter form;
  now 81-83 game fps in both forms, no slow steps (one 203 ms step at the first transformation into the robot:
  `ReadEquipmentSlots`' first property lookups). The other `IsA` users (body.cpp, camera.cpp) gain from the same cache.
- **The vehicle seat by hand** (item 7: "no numbers - move yourself relative to the vehicle with the grips, then save"):
  Menu + B in vehicle form (or the settings menu's "Adjust the vehicle seat") starts the seat adjustment for the view in
  use - the driver's seat, or the chase camera when that is on. The vehicle stands (nothing reaches the game); a grip
  squeezed (either hand, the other let go) takes hold of the world and pulls it: the eyes' base on the vehicle goes
  against the hand, so the world point in the hand stays in it - the hand towards you moves you forward, down moves you
  up, sideways aside (new: a side offset, `g_baseSide`). A saves, Y goes back to how it was, B cancels; nothing is saved
  without A; out of vehicle form it ends unsaved. The instructions panel ("SEAT ADJUSTMENT" / "CHASE CAMERA ADJUSTMENT")
  is the grip adjustment's. Kept per vehicle form: weapons.cpp names the form (`WeaponsVehicleFormName`: its class, with
  the archetype when that is not `Default__`), camera.cpp keeps `[Vehicle.<form>] Seat` / `Chase` = forward up right
  uu along the vehicle's yaw (chase forward negative), read when the form changes; a form with none uses the global
  `VehicleEyeForward` / `VehicleEyeHeight` / `ChaseDistance` / `ChaseHeight` (still in the ini, no longer in the menu:
  their four number rows are now "Adjust the vehicle seat" and "Reset this vehicle's seat"). The roof clamp, the chase
  collision trace and the chase shots' depth use the form's own values. MockXR, the user's L04a save (Vortex, the
  helicopter: `TnPlaneForm`; `C:/tmp_vr/seat_test.sh`, the ini backed up and put back): the right grip 0.2 m towards
  you -> 30 -> 58 forward (scale 140 uu/m: +28); the left grip 0.1 m down and 0.1 m right -> 90 -> 104 up, 0 -> -14
  right; Y -> 30 / 90 / 0; A -> `[Vehicle.TnPlaneForm] Seat=58.0 90.0 0.0`; again with B -> the ini unchanged.
  Headset: whether the pull feels right (direction and speed 1:1), the chase camera's adjustment (not in MockXR).
- **T.E.C.H. belt pockets** ("the second one could not be reached"; wanted: left hip = slot 1, right hip = slot 2):
  two pockets at the belt - `BeltOffset` (right, up, forward from the eyes) is the left one, the offensive item (d-pad
  left); its mirror the right one, the defensive item (d-pad right). The left grip squeezed at a pocket takes its
  item (within 0.2 m, the nearer one with an item); let go with the hand brought >= 0.25 m away (or thrown forward)
  uses it, let go in place puts it back. A dot at each pocket with an item (orange offensive, blue defensive), a tick
  when the hand comes to one (ZoneHaptics). The head zone (defensive at once) is gone; Menu + the left stick left /
  right stays as the button double. **The real cause of "only one slot works": the item slots were read at the
  wrong place.** `ReadEquipmentSlots` took `TnAbilityManager.Abilities[2]` / `[3]` (an older guess from
  `DPadLeft`); [0..2] are the character's ability, sprint and the vehicle form's ability (Jazz: Grapple, Sprint,
  CarNitro; Vortex: Shockwave, Sprint, PlaneDash), so the "offensive" slot was always the vehicle ability (full most
  of the time) and the defensive one never existed. The game's own constant `TnAbility.kBaseEquipmentIndex` is "4"
  (read from the UConst's value, +0x30 FString): the items are at [4] (offensive) and [5] (defensive) -
  `kBaseEquipmentIndex` in common.h. Which of 4 / 5 is offensive is inferred (base + 0 = d-pad left), not seen: none
  of the test saves owns an item (the L04a stores are in a part not streamed in yet: `tp` finds no floor; no
  `TnEquipmentPickup` near the L03b start). Debug: `tech` lists the abilities and the slots, `tech fake <bits>` takes
  slots as full for a test (1 offensive, 2 defensive). MockXR, L03b (Jazz, `C:/tmp_vr/pocket_test3.sh`): the real
  slots 0 (CarNitro no longer counted), a squeeze at the left pocket takes nothing; `tech fake 3`: the left pocket ->
  "offensive equipment used (hand moved 0.47 m)", the right one -> "defensive equipment used", taken and let go in
  place -> "equipment put back"; `tech fake 2`: the left pocket takes nothing. Headset: with a bought item - does it
  show in the right pocket (the [4] / [5] order), and the pockets' place on the body. (2026-11-16: drawn and armed
  as in Half-Life: Alyx - see "T.E.C.H. pockets as in Half-Life: Alyx".)
- **The sniper's lens** (the wish list: "a TWFC-style zoom lens, only under LT"; it supersedes "Scope lens: removed"):
  the sniper rifle in hand and LT held (`VRSniperScopeActive`), `[VR] Scope=1`: a round lens on the gun shows the part
  of the right eye's image around where the shot lands (the aim ray's hit point, `CameraAimHitMeters`, else 50 m out),
  cut into its own 512 px chain (vr.cpp `UpdateScope`, from `StorePairEye` / `TakeEyeImage` for eye 1) and drawn
  round with a thin crosshair and a black rim (the blit shader's `scope` branch) on a quad at the gun (`BuildScope`):
  `ScopeUp` 0.05 m above and `ScopeForward` 0.10 m ahead of the aim point, `ScopeSize` 0.07 m across (or
  `[Weapon.<class>] Scope=right,up,forward,size`), facing back along the barrel, kept upright to the head. It
  magnifies as much as the game's own zoom does: camera.cpp keeps the game's FOV from before VR replaces it - the
  normal one while the lens is not wanted, the zoomed one under LT, each once it has settled (the game eases into its
  zoom) - and `CameraGameZoom` gives the ratio of their tangents; the lens shows its angle from the eye divided by
  that (the last zoom seen; `ScopeZoom` 4 before the first). `ScopeHideGun=1`: the gun's model is shrunk away while
  the lens shows (`VRScopeHidesGun` -> body.cpp `SizeGun`, as for the empty hand), as the game hides it in its own
  scope view - held at the eye, the model covers the aim in the eye image (MockXR: the first cut showed the back of
  the gun). `Scope=0`: the game's scope picture on the reticle layer as before (`VRNativeScope`). Debug `scopeany 1`:
  any gun counts as the sniper rifle (no test save owns one; `TnWeaponSniper_8530` in L03b is an enemy sniper's).
  MockXR, L03b (Jazz, the assault rifle with `scopeany 1`, `C:/tmp_vr/lens_test.sh`): LT -> "scope lens shown",
  the game's FOV 80 -> 55 ("the game zooms ... x1.61"), the cut at 0.500 0.500 of the right eye, 0.044 of its width
  across (the lens 38 cm from the eye), "the gun hidden for the lens" and back on release; the scene behind the gun
  in the cut; a 240 ms dump hitch (the pad stale, LT seemingly let go) no longer resets the normal FOV; RT under the
  lens: the shots on the aim ray ("moved to the hand", along aim 1.000). MockXR's dumps hold only the eye images, not
  the quad layers: the lens' place on the gun is not seen. Headset: its place and size on the sniper rifle, the
  sniper's own zoom (not seen yet), the sharpness (a cut of the eye image - a few dozen pixels magnified), whether
  the hidden gun is wanted.
- **The Combaticons' scenes: the game's camera** (the wish list: "the camera should fly through the scene (the
  game's own fly-by), but it sticks to one of the characters - out of the body, facing the wrong way"). The cause, in
  the user's headset log (L04a, the opening): the game's cinematic is a fly-by montage, its view target another
  CameraActor every second or so (20 cuts in 22 s); the pawn hidden and 220 m away, so each cut went to the player's
  cinematic puppet (`TnMeshSetActorMAT` with `RB_Vortex_MESHSET`, 9 m from the game's camera) - the eyes in Vortex's
  head, lined up anew at every cut (body yaw 365, 7, 357, 162, 154, 169, 305 ...). `[VR] CutsceneGameCamera` (camera.cpp
  `SceneKeepsGameCamera`): a scripted view whose level (the pawn's package, `L04a_BridgeAssault_BASE_m`) or scene (the
  view target's package, `L04a_Canyon_IntroCine_m` for that montage's CameraActors) starts with one of the listed names
  (comma separated, any case) is never seen from a robot's head or a puppet - the game's camera, looked round with the
  head (as a cutscene far from the pawn always was). Default `L04` = the whole Combaticons chapter (L04a / L04b /
  L04c); no line in an old ini = that default, an empty value = none. Each new scene package is logged ("camera:
  scripted views in <package> (<view target>, the level <level>): the game's camera (CutsceneGameCamera)" or "from the
  robot's head when it is near"), so another chapter's broken scene can be listed by its package (scene by scene)
  without turning off the rest. B in the cinematic (the ability, `CameraCinematic`) and the levers' / stealth kills'
  views are not affected. MockXR (`C:/tmp_vr/gamecam_test.sh`: chapter VI from the chapter select, the saves backed up
  and put back): the opening played whole, 14 `SeqAct_Interp`s over 104 s, one "scripted views in
  L04a_Canyon_IntroCine_m ... the game's camera" and no "seen from the robot's head" (before: a switch at every cut);
  the eye dump showed the canyon from the game's camera; after it the plane form (`TnWeaponPlaneHeavyMachineGun`).
  Not seen in MockXR: L04a's later scenes, L04b, L04c (covered by the level's name). Headset: the opening and the
  later Combaticon scenes, and whether a scene of another chapter should go on the list.


## Headset feedback round 3 (2026-11-13) - the list (status in the sections below as they are done)
1. Transform gesture: both grips squeezed in front of the chest, then the hands spread apart sideways (not thrown down).
2. Vehicle, first person: walking in the room walks you off the vehicle - the vehicle should follow, or you stay bound to it.
3. Vehicle: the steering may follow the head, but the shots and the reticle should follow the hand.
4. Steering: the view should turn with the vehicle (turning left while still looking the old way is wrong).
5. The steering wheel should be shown when taken (a hologram or so).
6. Reticle depth: on the floor it comes near, on a wall it stays far - it misses walls and some surfaces.
7. Bug: turning the right hand turns the whole body after it. The body should follow the head only.
8. Bug: moving (most visible going round in a circle with the stick) the head and controllers lag behind the body.
9. Wheel with one hand: steer with one, shoot with the other.
10. No settings entry for calibrating the camera position in a vehicle.
11. Not fixed: the empty hand equipped shows only the hand, nothing of the arm.
12. Lever: full control - the lever turns as far as the hand moves it, seen moving, the hand stays where it took it;
    a heavy scripted lever moves slowly.
13. Low health: the reticle fills the screen and the HUD goes, until health comes back / the shield.
    (2026-11-18: the real cause found and fixed - the HUD movie's post-process chain; see item 9 of the
    2026-11-17 feedback at the top.)
14. First-person cutscenes: do not block turning with the right stick.
15. First-person cutscenes: the head does not always look where it should.
16. The sniper rifle's scope does not work.
17. After minimizing the window a few times the UI breaks: the main menu's Teletraan UI doubles in the eyes.
18. Jazz's grapple ("hold LS to pull the object", RB grapple points): pull it physically with the hand instead of the
    stick; the hand matches the controller during the animation; the game's effort felt in the hand.
19. Level UI (rocket lock-on, next-objective markers): smaller, not tied to the head's tilt.
20. The separate-slot devices work, but need a visual sign that you have them and where to take them from.
21. The Combaticons start (Vortex) is very bad; a softlock where he must use his ability.
    (2026-11-16: the scenes - see "The Combaticons' scenes: the game's camera"; the ability: B in a cinematic.)
22. The bomb: the thermal charge put onto the translucent ghost - it appears in the hand and the hand only moves it
    to that place (the attached charge model: a purple-banded cylinder).

## Latest headset corrections (2026-11-14, 20:19 onward)

User confirmed Vortex mandatory ability softlock FIXED in headset. Turret still untested. User reports transient body/other-arm following of moving right hand, walking offset/lag, post-scene arm recovery delay, lever hand disappearing/misaligned, scope square frame/depth/shot mismatch.

Changes in current build (headset verification pending):
- Body orientation corrects actual mesh LocalToWorld yaw with a calibrated mesh-axis offset, rather than assuming pawn yaw and rendered component yaw match during motion. Removed broad hand substitution from non-render PlayerViewPoint queries; explicit targeting hook remains. Walking lag root cause is not conclusively established.
- Restored head steering without boost. Removed vehicle-follow loop in this mode to prevent self-sustaining turns. Boost retains physical-left aim. During boost, right-stick movement delays view recentering for 1.5 s, then follows vehicle smoothly (minimum .6 s time constant). A wholly separate free-look/control frame is not implemented; user must check steering while stick-looking and arrow agreement.
- Head/hand IK remains available when first-person cinematic camera has ended even if native special-move flag remains. Lever pose uses controller role after swap and bypasses weapon-grip mapping. Native lever socket remains the anchor; exact controller/handle alignment needs headset check.
- Scope now uses hit depth and aim-point placement, matching ordinary reticle path. On-foot aim publishes its actual world trace origin/direction for reticle placement. Added a circular, feathered alpha mask to scope capture only (preserves black inside the optic; removes square corners). No independent optical zoom.
- User instruction remains: no live game or MockXR runs; compile and bounded code checks only. Build/deploy passed. Backup `_vrmod/backup/before_feedback_20261114_201954`.

## Sniper aiming layer (2026-11-14, latest build)

- Implemented native sniper scope artwork on the weapon-directed reticle layer instead of the head/HUD panel. `VRSniperScopeActive` requires TnWeaponSniperRifle, LT and gameplay, and excludes menus, scenes, empty hand and weapon/settings wheels.
- GFx draws scopeManager_mc separately from HP/abilities/markers and the ordinary crosshair. Native scope visibility is preserved. The renderer captures the full layer width for the scope (ordinary crosshair still uses 20% crop), and presents it 1 m along the equipped hand aim, 0.55 m square. Works independently of ReticleStyle and ordinary Reticle toggle. Capture mode matching prevents an old scope image appearing as the normal crosshair on release.
- Build/deploy and diff whitespace check passed; no game/MockXR run per user. No separate magnified scene rendering was added. Native scope appearance, visibility, aspect and aiming need headset confirmation; do not claim optical zoom is implemented.
- User checks: equip sniper, hold LT; scope should follow gun while head turns independently, HP panel must not contain scope, release LT/change weapon opens normal crosshair, shots should coincide with scope centre. Prior fixes are retained for the same test session.
- Backup: `_vrmod/backup/before_sniper_20261114_195540`.

## Current build: priority headset fixes (2026-11-14)

User explicitly requests NO live game/MockXR runs; user performs headset acceptance. Build/deploy passed; runtime correctness is NOT confirmed.
- camera.cpp: native on-foot Controller POV now follows the head instead of hand. Weapon-view queries retain hand aim. Existing skeletal correction remains; test body and opposite arm while rotating/moving gun hand, including shooting and moving.
- Vehicle: without boost, steering aim holds vehicle heading rather than head/right-hand direction. Under boost physical-left steering remains. This removes the head-aim/view-follow feedback loop. Test looking around with and without boost.
- Turret: keep native Controller POV and targeting origin; exclude mounted weapons from hand-origin line-check rewriting. Removed hand-ray clearance workaround. Turret look steering stays. Test firing with hand below/above barrel; native barrel start needs headset verification.
- vr.cpp: cinematic short B release now sends character ability RB; long hold keeps skip. Weapon wheel cannot open during cinematic. Test Vortex mandatory ability tutorial.
- Lever: choose nearest held tracked hand; remove strict 0.45 m socket gate once the native interaction is already active. Animated socket IK remains. Test grip activation, partial stroke, reverse, full completion, either hand.
- gfx.cpp: removed incorrect sniper scope from HP HUD. Proper weapon-aligned scope NOT implemented yet; remains open.
- TECH: both DPAD_LEFT and DPAD_RIGHT already mapped. Current fallback: hold Menu and push left stick left/right for offensive/defensive slot; left grip at head invokes defensive device. User's second-slot failure remains open pending distinction between binding and game availability; no claim of fix. (2026-11-16: the slots were read at Abilities[2] / [3] instead of [4] / [5] - see "T.E.C.H. belt pockets"; the head zone is gone.)
- Broad Combaticon cinematic conversion review remains open. No game sessions or save modifications in this round. Black blink remains removed.

## Latest headset feedback and priorities (2026-11-14, evening)

User report overrides earlier MockXR-only success claims. Do not mark these fixed without addressing the new reproduction.

1. HIGH: rotating/moving the right hand rotates the body and moves the other arm. Body orientation must depend only on the head; weapon aim remains independent. Open, investigation started.
2. HIGH: levers cannot be grabbed/pulled physically in headset. Earlier intermediate version moved but did not attach the hand. Open. Review found vr.cpp chooses left first when both grips are held, even if only right is near; socket proximity gate is 0.45 m. Hand anchoring requires exact AP_InteractLever_SKEL/Socket_FX1 binding and fresh VR target. Redone 2026-11-15 (see "Done 2026-11-15"): the crossbar's bones, the hand takes it, the lever turns to the hand.
3. Vehicle steering is liked, but turning the head causes endless vehicle rotation in either direction, across vehicle types. Open: investigate head-aim and view-follow feedback. Preserve physical-left-controller steering under boost.
4. Sniper scope appears on the HP/abilities HUD plane. It must be aligned to weapon direction on the appropriate world/weapon aiming layer. Earlier HUD re-enable is NOT a fix. Open.
5. Purchased/looted T.E.C.H. devices have two slots; only one slot can currently be activated. This is NOT the character ability. Open: test both slot bindings and pickup/store availability.
6. HIGH: Vortex/Combaticon opening flight tutorial waits for a gamepad ability input during a cinematic, but VR ability button is blocked there; progression softlocks. Earlier airplane deferral is superseded for this bug by the user's explicit priority. Open.
7. Review Vortex/Combaticon first-person cutscenes; user suggests disabling most first-person animation conversions because nearly all are broken. Open; prefer a chapter/scene-specific treatment over disabling all cinematics globally.
   (2026-11-16: chapter-specific - `CutsceneGameCamera=L04`; see "The Combaticons' scenes: the game's camera".)
8. HIGH: mounted turret projectiles originate at the hand, collide with the turret when hand is low, and only fly freely if hand is above it. Must retain native barrel/muzzle origin while controlling aim. Open.
9. User rejected teleport blink. Camera hold and black-overlay integration REMOVED from source; rebuild/deploy pending as of this entry. The section below is historical, not active behavior. Pure helper/tests remain unused for reference.

Backup before this round: `_vrmod/backup/before_headset_fixes_20261114_194633`. Preserve all earlier uncommitted work. Delegate bounded work to GPT-6.1 Terra per latest user preference. Track source changes, build/deployment and actual headset results separately.

## REVERTED by user: cutscene teleport comfort blink (2026-11-14)

- Abrupt translation of the game-controlled camera anchor during cinematic mode (or within 0.5 s of leaving it) starts a full-screen black blink. Detection requires >0.75 m in one update and >8 m/s, excluding tracked head motion. Both first-person cinematic head anchors and ordinary scripted camera anchors are covered. Rotation-only cuts are not a trigger.
- During 100 ms smooth closure the prior camera anchor and its orientation are held, while current headset movement/rotation remains live. Relocation happens at full black, followed by at least 60 ms black and 240 ms smooth reveal. Both eyes use the same state; the view-space veil is drawn over the HUD too. A new jump during closure retains the original held anchor; a jump during reveal closes again from the current darkness. Menus and stale/invalid tracking samples reset the state.
- Pure state-machine tests cover normal movement, hold/switch/reveal, repeated jumps, leaving cinematic mode, invalid input and skipped deadlines at low frame rates. MSVC x86 tests and DLL build pass. MockXR at the opening of `L03b_CutAndRun` detected three native anchor cuts and created the black veil with no xrEndFrame failures. Subsequent review added rotation retention, first-stereo allocation of the veil and the guaranteed-black late-frame transition; these have build/unit coverage. Headset comfort and the user's other cutscene locations remain unverified.
- Backup: `_vrmod/backup/before_cutscene_blink_20261114_151149`. Evidence: `_vrmod/backup/mockxr_cutscene_blink.log`. Test process stopped and original saves restored. No changes to the cinematic scripts or game progression.

## Latest feedback: grapple tension and controller driving (2026-11-14)

This supersedes the wheel and exact-controller-follow grapple behavior described below.
- Boost direction indicator: a translucent blue arrow (32 cm long, 10 cm wide, 55% opacity) appears at the physical left aim pose while boosting. Crossed double-sided fins keep it visible from above and either side. Hidden without tracking, outside vehicle gameplay, or in menus/settings. Build and quaternion direction checks passed; headset appearance has not been checked. Backup: `_vrmod/backup/before_boost_arrow_20261114_150154`.
- The virtual steering wheel is removed, including its grip capture, trigger remapping, hologram, and settings. The weapon selection wheel remains.
- (Superseded 2026-11-15: no view follow, the head always steers outside boost - see "Headset feedback 2026-11-15".) While holding vehicle boost (LT / left trigger in the usual layout), the physical left controller supplies the steering direction. The view follows vehicle yaw (`VehicleViewFollow=0.3`). Outside boost the existing VehicleHeadAim setting still applies. Shots and reticle keep the equipped-hand direction during boost; the existing projectile-weapon limitation remains.
- Jazz's environment grapple now applies a spring-like visual resistance towards the hook to the equipped hand's IK. Raw controller travel still drives the native pull input, independently of the visual offset. Beyond 2.5 cm slack, 65% of the pull becomes hand/controller separation, capped at 22 cm and smoothed over 60 ms. The native interaction controls completion; this is simulated tension, not a measurement of native object mass.
- Attaching gives a short pulse; sustained tension supplies its own load-dependent vibration and preserves stronger native rumble. Feedback clears on menu, target loss, tracking loss, and completion. Hand roles already account for SwapHands, so the grapple always uses pose slot 1.
- Pre-edit backup: `_vrmod/backup/before_grapple_steering_20261114_145047` (mod, BinariesVR and saves). Build and all four existing shell-tool suites passed. MockXR in `L03b_CutAndRun` confirmed B attach to `TnEnvironmentGrappleActor_11706`, a 0.38 m pull, visual-offset requests rising from 0.049 to 0.220 m and haptic amplitudes 0.24 to 0.77. Native completion `SeqAct_Interp_14878` ran and cinematic mode ended. MockXR's haptic API is a no-op, so this confirms command generation, not tactile output.
- Car check: with boost held, head straight and right controller pointing opposite the left, left-controller yaw +25 degrees changed vehicle yaw 357.6 -> 336.2 (left); reversing the left controller to -25 changed yaw to 57.0 (right). Body/view yaw followed (344.4 / 32.9). This confirms physical-left steering in both directions. Headset feel, projected-weapon aim, and physical rumble remain unverified.
- Evidence: `_vrmod/backup/mockxr_grapple_tension_left_steering.log`. Test process stopped; original saves restored and SHA-256 checked.

## Round 3 implementation and MockXR checks (2026-11-14)

| Item | Status |
| --- | --- |
| 1. Transform by spreading both hands | MockXR confirmed both directions with Jazz's car, plus plane → robot in the earlier run. |
| 2. Stay seated while walking in the room | The vehicle camera uses the head leash. Needs a measured room-scale pass in a car. |
| 3. Steer with gaze, fire and aim with the hand | Implemented for known hitscan traces. Tested shots with the one-hand wheel on Vortex's machine gun. Projectile weapons are open. |
| 4. Camera follows steering | MockXR confirmed the view following vehicle yaw with the wheel held. |
| 5. Visible wheel | Cancelled by latest user feedback: virtual steering wheel and its hologram removed. |
| 6. Reticle depth against walls | Trace uses the weapon's collision mask. A wall-by-wall comparison is pending. |
| 7. Body turns with head | Existing robot skeleton correction enabled by BodyFacesHead. Logs confirm correction is applied. Headset report still needs reproduction. |
| 8. Head and hands lag on stick movement | Open. The shared predicted head midpoint fixes frame consistency, but does not establish the cause of the movement lag. |
| 9. One-hand steering and fire | Superseded: physical left controller steers while boost is held; equipped hand aims and fires. |
| 10. Vehicle camera calibration | Seat height/forward and chase height/distance available in VR settings. |
| 11. Empty hand keeps arm | Redone 2026-11-15: the arm's own attachment meshes shown, the gun's shrunk (see "Done 2026-11-15"). Headset check. |
| 12. Physical lever angle and attached hand | Redone 2026-11-15 (see "Done 2026-11-15": the crossbar's bones, the lean, the travel to the hand); 2026-11-16 no button to start it - squeeze at the crossbar or reached out to it (`LeverGrabStart=1`, "The lever taken by the hand"). Headset feel and other lever meshes still need checking. |
| 13. HUD on low health | MockXR debug check at 20/200 health with zero shield retained the HUD and reticle clips. Combat-triggered damage and headset presentation still need testing. (2026-11-18: under fire the HUD movie's post-process chain took the HUD off its panel - fixed, see item 9 of the 2026-11-17 feedback at the top.) |
| 14. Stick turning in first-person scenes | Implemented for smooth and snap turns. Needs a controlled check in a real scene. |
| 15. First-person scene orientation | Reset animated turn tracking when the scene aligns or begins a new pelvis turn. The reported shot remains unidentified. |
| 16. Sniper scope | Enabled the original sniper HUD under LT. Magnification and presentation still need a sniper checkpoint. |
| 17. Theater UI doubles after minimizing | Clear cached eye images on minimize/restore and stop using the level's stereo pair when the front-end camera takes over. MockXR showed one theater layer after three minimize/restore cycles. Headset check pending. |
| 18. Physical Jazz grapple | MockXR confirmed VR B → grapple → 0.37 m arm pull → normal completion without the stick. Hand appearance and rumble pending in headset. |
| 19. Smaller upright mission markers | Scales marker clip art around its anchor and compensates for eye roll. Rocket-lock display still needs checking. |
| 20. Equipment slot indicators | MockXR submitted the belt marker with slot 2 charged and slot 3 absent. The shoulder marker still needs a loaded defensive device. |
| 21. Vortex ability softlock | Deferred per user. |
| 22. Det-pack in hand | 2026-11-16: the game's own det-pack (PlantGameMesh=1) floats by the player near the site, grows to the ghost's size and turn in the hand, put on the ghost the game plants it (MockXR L03a; see "Det-pack by hand v3"). Headset feel still to check. |

- Both grips at the chest, then both hands outward, sends the same Transform input as the left stick click. MockXR in `L03b_CutAndRun` confirmed robot → car → robot. The earlier `L04a_BridgeAssault` run confirmed plane → robot and that lowering both hands did not trigger it. The aircraft tutorial was set aside.
- A vehicle's wheel can be held with either hand or both. The free trigger fires with one hand on the wheel, the wheel has a cyan OpenXR layer, and the view follows vehicle yaw while it is held. The vehicle eye offsets and chase settings are in the VR settings menu. For tested hitscan traces, steering and firing use separate directions. MockXR saw left-hand steering, right-hand fire and the camera following the turn on Vortex's machine gun. Projectile weapons and headset appearance remain unverified.
- Both eyes now share one predicted head midpoint for the vehicle leash and scene translation lock. Reticle depth uses the collision filter of the game's hitscan trace. During first-person scenes the right stick can turn the view, including diagonal deflections, and a new animated pelvis turn resets the calm counter. The reported on-foot movement lag, exact first-person cinematic alignment, and behavior after minimizing still need reproduction.
- Empty Hand retains the forearm armor after native holster clears the weapon. MockXR logged that transition and re-equipping the rifle. The low-health tunnel material was disabled on the loaded maps, HUD splitting tolerates missing optional decorations, and the compositor crop is smaller. The sniper HUD is enabled under LT for `TnWeaponSniperRifle`. Screen-space world marker artwork scales around its anchor and compensates for eye roll. The actual low-health case, sniper scope, and rocket-lock presentation still need testing.
- Jazz's environment grapple follows the live `TnGrappler._ActiveMove`. After attaching with a tap of B, pull the gun hand away from the target. The game still controls duration, the matinee, and rumble. The hand uses controller IK during the move. The B tap now sends RB for 150 ms. MockXR at `TnEnvironmentGrappleActor_11706` confirmed an attach from the VR B action, a 0.37 m hand pull without the stick, completion matinee `SeqAct_Interp_14878`, and the end of cinematic mode. Tactile feel and arm appearance still need a headset check.
- Near the placement ghost, a grip now equips the det-pack directly. Entering its snap range commits placement through the game's use input. The visible charge is a procedural purple-banded cylinder in an OpenXR quad. This needs a live det-pack checkpoint. Vortex's reported ability softlock remains open.

### Lever travel and hand attachment (superseded 2026-11-15: see "Done 2026-11-15", the lever by hand)

- The lever's own `_InteractivePullAction._Pawn` and `_Input` confirm that the player has grabbed it. The grip then latches near `Socket_FX1` on `AP_InteractLever_SKEL`. The animated socket position and rotation drive the robot hand's IK. The physical controller continues to supply the requested stroke.
- Forward travel uses the native pull speed. A partial stroke limits native progress and both animation nodes. Moving the controller back towards its starting point lowers the target. The final portion is reserved for a full stroke so a partial grasp cannot accidentally complete the interaction. Releasing the grip returns control to the game's left stick. The `LeverPull` setting controls the travel after the initial 3 cm.
- MockXR at `TnInteractLever_8411`: enabled the grip interaction from approximately `(-34320, 54768, 5880)`, facing 0 degrees. A partial physical stroke held 48%, a shorter stroke returned to 20%, and a full stroke climbed from 58% to 100% at the native rate. The socket moved with the animation. `_Succeeded=1`, the platform sequences and checkpoint ran, and the level reached OBJ22.

## Development update (2026-11-12)

### Stage 4: the steering wheel (`[Input] SteeringWheel`, `WheelTurn`; vr.cpp `UpdateSteeringWheel`, camera.cpp vehicle branch)
- In vehicle form both grips squeezed with both hands in front (0.05 - 0.7 m under the eyes, 0.15 - 0.75 m out flat,
  0.2 - 0.9 m apart) hold a wheel; either grip let go drops it. Ticks: both hands on taking, one at each quarter lock.
- Its turn: the tilt of the left -> right hand line from where it was taken (3 deg dead), WheelTurn (90) deg = a full
  lock, right hand lower = right.
- camera.cpp: on taking, the wheel's yaw starts at the last aim yaw; while held it turns by steer x 90 deg/s and is
  the aim's yaw (the game steers a vehicle towards its aim, the shots go along it); the pitch is the head's; the
  reticle ray goes along it from the eyes. Boost (LT) steers the right stick from the same aim.
- The first try aimed at Actor.Rotation + steer x 30 deg: in vehicle form Rotation follows the aim - it fed back and
  spun the vehicle (MockXR), and a level wheel held body yaw + 180.
- Grips in vehicle form: no pickup pull. The transform gesture still works from the wheel (hands thrown down).
- MockXR (L03a): no jump on taking; level -> heading held exactly; 0.38 steer -> +34 deg/s right, mirror -> -34 deg/s;
  let go -> back on the right controller's aim; in robot form no wheel.
- Known: a turned wheel turns the vehicle standing still too (the aim keeps turning); "shots where the head looks"
  is only the pitch - FoC's vehicle steers and fires along one aim. Not drawn (the hands are the wheel). The flight
  yoke is not done: no flying vehicle form found to test yet.

### Stage 4: transform by gesture (`[Input] TransformGesture`, vr.cpp `TransformGesture`)
- Both grips squeezed with both hands at the chest (0.1 - 0.6 m under the eyes, within 0.45 m flat), then both thrown
  down at least 0.2 m within 0.3 s: an 8-frame left stick click (FoC's transform). Measured against the head, so a
  crouch is no throw. Once per 1.5 s; a grip let go starts it again. A tick in both hands.
- What the grips started at the chest is dropped, not used: the left-hand equipment is put back, the two-hand hold
  ends. Melee is skipped while both grips are down. Not on a turret or with the weapon wheel open.
- The left stick click still transforms.
- MockXR (L03a): robot -> vehicle and back (hands 0.30 m down at once); 0.05 m steps every 0.4 s and one grip only
  do not fire; no equipment used, no melee.
- Known: in robot form the right grip's use (X) is held while it is squeezed for the gesture (its normal binding) -
  next to a usable thing the gesture's squeeze would use it.

### Stage 3: levers by hand (`lever.cpp`, `[Input] LeverByHand`), zone haptics, no weapon slots
- How the game's levers work (TnInteractLever "GrabLever", probed on TnInteractLever_8411, L03a OBJ21):
  - the use button (X, the VR grip) takes it: the player is snapped to Location + DesiredLocationOffset (-181 uu X)
    facing it, the gun goes away;
  - then the left stick held back pulls it (TnInteractActionInteractiveLeverPull -> TnInteractivePull ->
    TnInputOverrideModuleStickPull, `_IsPullingOnLeft`) until `_PercentComplete` 1;
  - B cancels; X alone does nothing more.
  - The earlier "the lever does not work" was the test pulling from the checkpoint, 53 m away, with no stick.
- LeverByHand:
  - lever.cpp, game thread: an enabled lever within LeverNear (3.5 m) and no gun in the hand = held. Its place goes
    to vr.cpp (`VRSetLever`).
  - (2026-11-15: replaced - the hand takes the crossbar and the lever turns to it; see "Done 2026-11-15".) Was:
    vr.cpp `LeverPull`, the hand pulled back flat along lever -> head as the left stick back (LeverPull 0.25 m).
  - The stick still works while no grip is held.
- MockXR: right grip -> taken, hand moved 0.30 m back -> 1/4 .. 4/4, `_PercentComplete` 1, the platform moves,
  OBJ21 -> OBJ22, without the stick. Holding X with the grip did not disturb anything.
- Known limits:
  - "held" is not read from the game's pull state. It is "near + gun away", and in that probe it was already true on
    arrival. So a grip near an enabled lever with no gun would turn the hand pull into a short step back.
  - (2026-11-15: known now - C_Robo05_XT is the crossbar, C_Robo04_XT the hinge; Socket_FX1 hangs on the hinge bone, so it does not move with the bar.)
- ZoneHaptics (`[Input]`, on): a light tick in the left hand once per visit to the chest / belt (offensive
  equipment) or the head (defensive). (2026-11-16: the head zone is gone; it is the buzz as the hand comes to a
  pocket with an item and the item rises out of it.)
- No weapon slots on the body (user, VR_DESIGN.md): the gun is the arm transforming; switching stays on the wheel
  and the stick. The left-hip laser pointer stays deferred: FoC has no designator (the Metroplex call is RB).
  (2026-11-17, the user: the Metroplex call is the designator - its beam goes from the head now, it should come from
  an item on the belt; see "Next, after the user's headset test" at the top.)
- Next in stage 3: doors (if any are hand-held in FoC). (2026-11-17, the user: there are - Optimus inside Metroplex
  before waking it, and Grimlock's chapter; see the top.)

### Stage 3: turret handles (`[Input] TurretGrips`, vr.cpp `UpdateTurretGrips` / `BuildTurretGrips`)
- On a mounted turret, camera.cpp's turret branch calls `VRSetTurret`. It passes the turret's yaw relative to the
  body (headset local, + = left), its pitch, and DesiredAimRotation.
- Two handles (TWFC-VR's places) sit at the head position from mounting time + (±0.18, -0.30, -0.40) m and turn with
  the turret about that point.
  - Drawn as upright stretched dots: dim blue, bright with a hand at it, orange when held.
  - The layer array is now 20.
- Taking a handle: a squeeze within 0.10 m horizontally / 0.13 m vertically.
- Aim: the held handles turn the turret by how far the hands went round the anchor (both: the mean) from where it
  pointed when they took hold, so taking hold does not move it. `VRTurretGripAim` replaces the controller aim before
  the existing servo + 3 deg lead.
- At a stop (aim > 15 deg off for 0.5 s) the hands' start slips.
- While a handle is held, either trigger is RT and LT is 0.
- On a turret, grip-use (X), pull, equipment, the two-hand hold and zone haptics are off.
- Both let go (after one was held) for 0.5 s gives an X pulse: off the turret. The left controller's X still works.
- The view is not turned by the turret: the room keeps the body yaw, as before.
- MockXR (chapter II OBJ06, TnMountableTurretIonicDisplacer_12106):
  - no jump on taking hold;
  - hands 30 deg clockwise -> yaw -16384 -> -10919 (+30 deg, right);
  - hands 0.15 m up -> pitch +15.5 deg;
  - `left_trigger` on a handle -> the mounted gun's bIsFiring 1;
  - both let go -> X, off, the burst rifle back in hand.
  - MockXR does not draw quads into its eye dumps: the handles were seen only as submitted layers in mockxr.log.
- Tooling: `tools\test_start_obj06.bat` writes neither `backup/test_pid` nor `backup/test_saves`. Write them from
  `backup/test_start.out`, or vrstop.sh cannot kill the game or restore the saves.


### Video feedback: the belt, the empty arm, stealth kills, the det-pack, vehicles

- **Vehicles:** `[VR] VehicleViewFollow` now defaults to 0. The head no longer turns with the vehicle; turn with the stick.
- **Belt and leg joint:** at ShowBody=1 only the torso (group 1) is hidden again. The root, the yaw bone and the waist stay visible, so the belt joins the legs. The user wants the belt and pelvis seen.
- **Empty hand without an arm:** SizeLimbs ArmFit no longer shrinks the upper-arm pieces whose bones start near the shoulder (`t < 0.15*Len`). Their origins sit at the shoulder, so the cut removed the whole upper arm, leaving only the hand. The clavicle pieces are still shrunk at ShowBody<2.
- **Stealth kill (`[VR] FollowSpecialMoves=1`):**
  - X behind an enemy turns on the controller's bCinematicMode, but the view target stays the pawn, so it was not treated as a scene.
  - While first person, not a scene, not a vehicle or turret, and CameraCinematic(), the eyes glide onto the robot's animated head (head bone + R(pawnYaw)*g_headCal; τ 0.1 s in, 0.25 s out).
  - VR head and hand tracking are off, so ArmsIK leaves the arms to the game's animation. BodyFacesHead and the head calibration are skipped.
  - `CameraSpecialMove()` tells body.cpp. The log shows "camera: a special move ... - the eyes follow the robot's head" / "over".
- **Det-pack by hand v2 (`PlantByHand`):** the user wants the white ghost to stay on the wall and a separate bomb at the belt that glows.
  - plant.cpp no longer moves the actor. It finds the nearest armed TnInteractDetpack within PlantNear and gives its place to vr.cpp each frame (`CameraWorldToVR` → `VRSetPlantSite`, headset local space).
  - vr.cpp `BombGrip` runs in the input thread. The bomb floats 0.32 m ahead, 0.24 m left and 0.55 m below the eyes by the head's yaw, outside the grenade zone.
  - A new grip squeeze within 0.16 m takes it, and it follows the hand.
  - Let go within PlantSnap (0.5 m) of the ghost → `VRPlantPlaced` → plant.cpp holds X 1.5 s for the game. Let go elsewhere, it floats back.
  - That grip is no use, equipment, pull or two-handed hold. Haptics fire when the hand reaches the bomb, on grab, near the spot and on plant.
  - `BuildPlantMarks`: a procedural 128² det-pack (dark box, straps, red light, cyan glow), pulsing, larger when a hand is at it. While held, a dot shows on the ghost (cyan, green within snap).
  - `UploadChain` is shared with `MakeDotChain`.
  - Windows `near` is a macro: don't use it as a name.
- **Det-pack by hand v3, the game's own det-pack (2026-11-16, `[Input] PlantGameMesh=1`, PlantBombSize=0.32,
  PlantBombAt, PlantReach=0.22, PlantSnap=0.5):** the user wants the game's det-pack, visible and highlighted,
  appearing only near the site, carried onto the game's translucent ghost.
  - The det-pack shown is the site's BaseMesh (+0x2E4, AP_DetPack_SKEL skeletal, hidden by the game till planted; owner
    +0x3C = the site). Only that component is moved: absolute translation and rotation bits (+0x120 /4000 /8000),
    Translation +0x190, Rotation +0x19C, Scale +0x1A8, then ActorMoveTo on the site's own spot. Shown = HiddenGame
    (+0x11C/4) cleared; hidden again = HiddenGame set **and** bNeedsReattach (+0x38/2) - without that it stays
    drawn (SceneInfo +0x60 stays non-zero). The flat picture of v2 is the fallback (PlantGameMesh=0).
  - Size and turn: by the player it is shrunk to PlantBombSize m across (the det-pack is ~0.65 m; its Bounds +0x44
    are loose, ~1.9x2.7x1.1 m, so the size is a constant), turned with the head; on the last 0.6 m to the ghost it
    grows to the ghost's size (ghost L2W row length / own row length, x1.00 here) and turns to the ghost's turn
    (yaw -16384). Let go within PlantSnap: put on the ghost exactly, X held for the game; when the ghost goes (the
    game planted) its fields go back as the game had them, shown; ghost still there 4.5 s on -> hidden again.
  - **The ghost hangs on the det-pack** (AttachedMeshes +0x2E8 [0], StaticMeshComponent, its own fields 0 0 0 /
    0 0 0, absolute 00321825 - most likely on a bone or socket of the skeletal BaseMesh): moving the BaseMesh moved
    the ghost too, which put every earlier "spot" 1.5 m off. Its L2W (+0x70, origin 12795 42838 11295, yaw -16384)
    is read once, on the fresh show; while the det-pack is the player's the ghost is pinned there (abs T/R/S bits,
    Translation = that origin, Rotation = that turn, `PinGhost` before each ActorMoveTo); `PutBack` restores its
    fields. Log: "plant: the ghost (... StaticMeshComponent) at ..., its own fields ..., absolute ...", every 3 s
    "... its spot local ...; the ghost at ... x1.00".
  - `CameraVRToWorld` (camera.cpp) is the inverse of CameraWorldToVR; the hand's local place -> world.
  - MockXR L03a (saves_20261112_012159, tests C:/tmp_vr/bomb_v7.sh, reference bomb_v10.sh): the ghost stays at
    12795 42838 11295 while carried; held on it the det-pack is at 12794 42838 11295 x1.00 turned -16309 and covers
    the ghost exactly; let go -> "put on the ghost" -> "planted by the game" 1.8 s later (the pawn walks to the
    site's spot) -> OBJ33, the wall blows. The beige triangles on the rock just after the plant are the game's own:
    the same with PlantGameMesh=0 (the mod never touching the det-pack).
  - Headset: is it noticed by the belt (no glow of its own on the real mesh; the ring of BuildPlantMarks pulses
    about it); is 0.32 m right; does it feel right growing in the hand; the facing check with the body turned away.
  - Test note: LoadConfig keeps a value when its key is absent, so a test sets keys back explicitly
    (PlantSnap=0.5), not by restoring the ini mid-run.
- **Det-pack by hand v4 (2026-11-18, headset items 16 / 21):** the det-pack carried is the site's AttachedMeshes[1]
  (+0x2E8 data+8, entries 8 bytes; SkeletalMeshComponent, tan plate, purple Decepticon mark, two pods; natively hidden
  0CC04206 on BaseMesh's FX_Socket exactly at the ghost). BaseMesh (the grey box of v3) is never shown now.
  - Carried with absolute T/R/S (+0x120 /4000 /8000 + scale bit), Scale = world scale x k / Scale3D; its own place is
    its native L2W (cached once per site in Site.nat: abs T clear, within 800 of the site, within 60 of the ghost);
    in the hand it shows the side the wall shows (its axes in the wall's frame, `cx` / `cz`).
  - The game's own plant (TnInteractDetpack): X held -> it attaches [1] to the player's hand socket (Owner +0x3C ->
    the pawn, 0.4 s), back to the site (1.2 s), hides it (HiddenGame, 6 s), the wall blows. `Placed` keeps [1] on its
    wall spot every frame through that (the absolute bits ignore the socket), then restores its fields as the game has
    them. The Owner change is "the game took it" (`Kept()` checks [1] is still the site's slot, not its Owner).
  - `HoldUpdate`: while Users num (+4) is 0 the site's DesiredLocationOffset is the player's place 5 uu ahead (in the
    site's axes) and DesiredRotationOffset yaw the player's, so the game's walk to its spot does not move the pawn;
    its WithinDistance / WithinAngle conditions (TnInteractCondition.bDisabled) are off; all back at the plant's end.
  - MockXR L03a (C:/tmp_vr/dp18_test.sh <pawn x> <name>): at the wall (12546) and 3 m back (12260): put on its spot
    -> taken 0.4 s later, the pawn stays (12546 / 12265), [1] stays at 12795 42838 11295 till the game hides it at
    6 s, nothing in the right hand, the wall blown. Floating by the player it is the real look (darker, in the rock's
    shadow), the ghost on the wall. Debug: `plantcfg <byhand> [gamemesh]`.
  - Headset: is it lit enough by the belt; the plant without walking feels right; the 6 s with the arm's own anim.

### Grip adjustment marks (vr.cpp `BuildGripMarks`) - superseded 2026-11-16: marks you move, see "Weapon calibration"

Headset feedback: TWFC-VR showed the front-grip zone and the real hand while the grip was adjusted; here the gun
and the game's hand freeze (Menu + B) and the real hand was placed blind. Now, while adjusting, compositor dots over
the scene (MakeDotChain, head-facing): white - the frozen gun's grip and a small one 8 cm along its aim; orange - the
same pair for the real right controller (pairs met = the grip unchanged, so both the place and the turn show);
green - the front grip on the frozen gun as LeftAtForegrip finds it (Foregrip, else TwoHandReach), brighter and
bigger with the left hand within TwoHandRadius; yellow-green - the left hand while its grip is squeezed (the trigger
saves the front grip there). The instructions panel has two more lines on the colours. The stereo layer array went
from 8 to 16. MockXR: the quad positions checked in mockxr.log (frozen grip, real hand, 0.25 m front, left hand), the
colours in the overlay dumps, the marks gone after a cancel; headset check pending.

### Arm IK rework (`[VR] ArmFit`, on by default)

Headset feedback: the arm longer than the player's, too wide (it covered the view unless ArmSize/LimbThickness were
tuned), a piece of the waist in the view with the body off. Causes: the arm was the robot's full length (ArmJoin=2),
hung from the robot's animated shoulder (~50 uu under, 26 behind and 22 beside the eyes) - UserArmSpan was read but
never used; the width was the stock robot arm; ShowBody<2 still drew the pelvis (bone 1) and the root (bone 0), and
the clavicle's shoulder armour stood just under the eyes.

Research basis (VRArmIK, Lone Echo, Final IK armLengthMlp, Boneworks/Bonelab, Alyx, VRChat head chop): the shoulders
come from the headset, the hand is 1:1 on the controller, the arm is the player's length, the body parts at the eyes
are hidden. Now (body.cpp ArmsIK / SizeLimbs, camera.cpp CameraHeadPose):
- shoulders: neck pivot 8 cm behind and 10 cm under the eyes (turning with the head), the shoulders ShoulderWidth
  (0.36) apart on the head's heading, ShoulderDrop (0.21) under the eyes; the clavicle subtree is moved there
  (ShowBody=2 keeps the robot's own shoulders, the length fit only);
- length: shoulder to grip = ArmLength, or 0 = (UserArmSpan - ShoulderWidth) / 2; the robot's shoulder - wrist is
  scaled by f (log `body: left arm fitted: ... x 0.76`; MockXR with span 1.49: f 0.72-0.76);
- width: every arm piece f of its place along its segment, ArmWidth (0.75) x f from the segment's line, the upper
  arm x UpperArmWidth (0.8) on top; VR menu: ArmWidth, UpperArmWidth, ArmLength;
- elbow pole: 0.7 of the body's heading + 0.3 of the controller's (a hand turned down no longer swings the elbow
  up to the face);
- hidden with ShowBody<2: the clavicle pieces, the upper arm's pad at the shoulder (first 15 % of the segment), the
  pelvis/root bones; ShowBody=0 hides all but the arms.
ArmFit=0 is the old path (ArmSize, LimbThickness, ArmJoin). MockXR only: hands out at reach land on the controller,
the look down shows no shoulder armour; headset check pending.

### Headset feedback round 2, part 1: skipping movies and scenes, the head held still in scenes

- **Movies and logos** (`src/movie.cpp`, new): TFOC on PC skips no Bink movie with any button (SkipMatinee is for
  real-time scenes only). Hooks on binkw32 `_BinkOpen@8 / _BinkDoFrame@4 / _BinkNextFrame@4 / _BinkClose@4` keep a
  name per movie; a face button (A/B/X/Y) held `[Input] SkipHold` (0.5 s) while a skippable movie plays writes
  FrameNum (+0x0C) = Frames (+0x08) after the decoded frame, so the game sees the end and closes it. `BinkGoto` from
  the game's movie thread crashed in binkw32 - not used. Never skipped: TF_LoadingScreen*, TF_InitialStartup* (it
  covers the load), BG_*, Blank*, movies opened from memory (no printable name). Debug `skipmovie`. MockXR: the
  logos HighMoon -> Activision -> Hasbro -> Mercenary each skip on a held B, the front end comes right after.
- **Matinee scenes** (`camera.cpp` SceneSkipStep, `vr.cpp`): in `PlayerController.bCinematicMode` B or Y held
  SkipHold asks the skip (no wheel, no ability meanwhile). The game's own B (SkipMatinee) did nothing even with
  bIsSkippable set on the playing SeqAct_Interps (all chapter II scenes have it 0), so with `[Input]
  ForceSkipScenes=1` the game thread writes `Position` (+C8) = `InterpData.InterpLength` (+34) - 0.02 for every
  playing, non-looping SeqAct_Interp (`bLooping` ones are ambience): its next step ends it as played out, Kismet
  goes on from its Completed output. Not by the scene's age: the level's first cinematic plays from the load, long
  before cinematic mode is seen. ForceSkipScenes=0 sends the game's B instead. MockXR, chapter II first scene: the
  cinematic ends 27 ms after the hold (4.4 s early), the level goes on to the next scene. The object walk takes
  ~0.35 s once (a hitch at the skip); `IsA` is called once per class (it scans all objects).
- **The head held still in scenes** (`[VR] CutsceneLockHead=1`): in a scene shown in first person the head's
  position tracking is cancelled (the eye pair's middle is kept at the scene camera), only the rotation is
  tracked, so leaning does not move the view out of the scripted shot.
- **The chest hidden in scenes** (`[VR] CutsceneHideChest=1`, body.cpp): the cinematic puppet the eyes are in also
  shrinks its torso group (C_Spine02/03, Lumbar02Robo, ClavRobo, PadRobo - scale only, the arms stay); the pawn in a
  scene hides it even with ShowBody=2. Not checked in a dump yet.
- **The view follows a turn inside the animation** (`[VR] CutsceneFollowBody=1`): the pelvis bone's yaw in its
  component (`C_Spine00_Hips_XB`, bone 1 of RB_Iconic_SKEL; the game's pose, before the VR edits) is low-passed in
  play as the calibration; in a scene its difference (the pawn's, or the chosen puppet's) joins the pawn yaw once it
  is 45 deg from the last followed value, until it is calm for 30 frames. The turn glide smooths it. A switch between
  the pawn and a puppet lines the scene up again. MockXR chapter II first scene: sways of 20-25 deg were seen (below
  the 45), no real turn there; the 180 deg turn the user saw is not located yet.
- **(Superseded 2026-11-15, see "Done 2026-11-15": the arm the game draws unarmed.) The wheel's empty hand, the
  game's way** (`[Input] EmptyHandHolster=1`, body.cpp): while the empty hand is
  chosen `TnWeapon._IsHolstered` (+310, mask 0x40) of the gun is set every frame (the game clears it within a frame
  otherwise); the game then holsters it - `_ArmAttachmentManager._CurrentWeapon` goes none, `Pawn.Weapon` stays the
  gun. Setting `TnPawn._InteractWeaponHolster` / `_WeaponEquipEnabled` (+5D0, 0x2000 / 0x800) alone did nothing
  lasting. The holstered gun's meshes still show on the arm, so the gun's bones are hidden at the wrist as before
  (putAway is now held or holstered). Choosing a weapon again clears the bit once and the game takes the gun out.
  MockXR L03a: empty hand chosen -> the open hand, no rifle in the dump; slot 0 chosen -> the rifle back in 10 ms.
- **The gun body off the aim while its blades are on it** (body.cpp FreezeGunShape / PlaceGunPieces): the gun's body
  is the arm's _Cloud pieces, placed from a frozen shape; the blades hang under the weapon bone (on the aim). The
  shape could freeze in the fold-out right after a draw (kept for good), or never with a real controller (1 deg still
  frames needed; the pieces then stayed along the IK forearm). Now: not before 0.6 s after the draw, 2 deg a frame
  counts as still, after 2.5 s it freezes anyway (not while fine-aiming); until then the live pieces are placed on
  the weapon bone; a frozen shape the hip pose stays 15 deg off for 1 s is taken again (logged). MockXR L03a rifle:
  "shape frozen ... 1.1 s after the draw, out to 151 uu"; hip and LT dumps show the gun the same, along the aim.
  MockXR's still poses cannot show the jitter case; the headset log should show "shape frozen" once per draw.
- **The dash along the gaze** (`[Input] DashAlongHead=1`, vr.cpp): the head-yaw override (VRSprinting, the aim on the
  head for 0.8 s) was keyed to the left stick click - WFC's sprint, Transform in FOC - so it never ran on a dash
  (LB, Ability1, the right stick click) and swung the aim on every transform. Now the right stick click sets it, in
  robot form only (LB in vehicle form is the car's ability). MockXR L03a, head at -6 deg, right controller turned
  40 deg: the dash went 2300 uu at -11 deg ("run / dash - along the head" ... "over" 1.1 s later).
  (vrpose/MockXR pose lines are `x y z yaw pitch roll`.)
- **The heavy weapon missing from the wheel** (weapons.cpp): `TnWeaponGrenadeLauncher` is a gun (`_WeaponType` 2,
  the heavy one - the rifle is 1; clip 3, reserve 6; the thrown grenades are the GrenadeBag), but OffWheelClass left
  out every class with "Grenade". Now on the wheel (MockXR L03a: 3 slots, slot 1 -> the launcher in hand in 20 ms,
  a trigger pull 3 -> 2 in the clip). Also: a weapon "next weapon" does not reach is left out 15 s (not for good),
  every mark is cleared when the inventory changes, the gun in hand is always on the list, a press waits 2 s for
  the weapon to change, presses out of robot form are not counted; the failure log names the class.
- The gun shape's re-freeze (above) needs more than half the pieces 15 deg off: the launcher's idle animation turns
  one piece up to 180 deg every ~10-20 s, which re-froze the shape from the idle pose over and over ("N of M pieces
  moved off the frozen shape - kept" is logged instead).
- **Vehicles: the view follows the vehicle, the chase camera stops at walls** (camera.cpp, MockXR L03a):
  - `[VR] VehicleViewFollow=1.0` (s): in vehicle form the body yaw glides after the vehicle's yaw, for the part past
    20 deg only. The vehicle steers to the hand's yaw in the body frame, so a hand held 60 deg off keeps it turning
    (~55 deg/s, like a held stick) and a hand held straight stops it; before, a turn faded once the vehicle faced
    the hand and long turns took the whole body. Without the 20 deg dead zone MockXR's resting hand spun it in place.
  - `[VR] ChaseCollide=1`: a trace from the vehicle's top (VehicleEyeHeight) to the full chase point; on a hit the
    chase eyes come in at once (30 uu short of the hit), back out with the 0.15 s glide. Backed into a wall: pulled
    in to 48%, the car seen from just behind it ("the chase camera pulled in to N%" every 5 s). The tall L03a tunnel
    is not the one from the headset report: that was the narrow car-sized ones (a white-blue half circle round the
    exit), see VehicleRoofClamp.
  - `[VR] VehicleRoofClamp=1`: the seat eyes and the chase pivot sat VehicleEyeHeight (1.5 m) over the vehicle's
    middle - in a car-sized tunnel in or above the roof, so the chase trace started inside the rock and missed it
    (the car hidden). Now a trace up from the vehicle's middle; on a hit both come 30 uu under it (at once, back up
    over 0.3 s), and the chase trace from there hits the low roof -> ChaseAutoFirstPerson. Logged "a low roof over
    the vehicle - the eyes down to N uu". MockXR: VehicleEyeHeight=3000 in the det-pack hall -> 2125 (the ceiling);
    at 154 nothing in the open. The narrow tunnel itself was not reached in MockXR (the shore near L03a's Shore
    Access Tunnel did not stream in after teleports, tools/vrch4.sh); not seen in a headset yet.
  - `[VR] ChaseAutoFirstPerson=1`: under 40% for 0.3 s -> the driver's seat until 1.5 s over 80% (logged both ways).
    Not seen triggered in MockXR yet.
  - `[VR] VehicleWorldScale=140` (uu per metre in vehicle form, 0 = WorldScale; glided over 0.3 s on a transform):
    the 1500 uu/s top speed was 27 km/h at 200, it reads 39 km/h at 140 (the player smaller in the world). MockXR:
    the head 0.5 m up moved the eyes 100 uu on foot, 70 uu in vehicle form. Both new keys are in the VR menu.
    Not felt in a headset yet; the real speed is unchanged (TnVehicle's speed fields are not known).
  - Still open from the headset list: the bounce (needs ProcessEvent).
- **The det-pack plant by hand** (plant.cpp, `[Input] PlantByHand=1`, PlantNear=5, PlantSnap=0.5; MockXR L03a, the
  user's save at OBJ33 "Plant a Det-Pack on the Tomb Cave In"):
  - The game's TnInteractDetpack_9875 (12560 42864 11083) shows a white ghost of the det-pack on the rock
    (AttachedMeshes[0], StaticMeshComponent AP_DetPack_STAT at the actor's origin; the real AP_DetPack_SKEL is
    hidden until the plant) and plants it on X within 3 m, facing it (UseConditions: NotMeleeing, WithinDistance 300,
    WithinAngle 45, Downed, VehicleForm, NotJumping). It is _Disabled (+0x2E0 mask 2) and bHidden until the level
    script turns it on: a tp straight to it from the checkpoint found it off; ~15 s later (or by walking) it is on.
  - Within PlantNear of an enabled one the mod moves the actor (the ghost) to the player's front-left, a hand below
    the eyes (follows the head's yaw, 0.25 s glide). A grip with that hand within 0.35 m takes it into the palm; let
    go within PlantSnap of the spot (pulled towards it inside that) -> back on the spot and X held 1.5 s -> the game's
    own plant (TnActivateDestructible_6567, Interp_6372 - the same as the plain grip). Let go elsewhere: it floats
    back. Plain grip-use is off while it floats (no plant from afar). Walking 2 m past PlantNear, a transform or no
    first-person pawn puts it back on the rock. Ghost still shown 4 s after the plant -> it can be taken again.
  - MockXR: taken with the right hand 0.01 m off, carried, let go 0.00 m off -> planted. The X held while the game's
    facing check needs the pawn within 45 deg of it: fine with MockXR's straight aim; not tried with the body turned
    away in a headset.
- **The other hand followed the gun hand** (body.cpp TurnBodyToHead, `[VR] BodyFacesHead=1`): the pawn turns with
  the right controller's aim, so the whole skeleton (the other arm's shoulder and elbow too) swung round with the gun
  hand. Before the arms are solved, every bone is now turned about the pawn's upright line to a body yaw that follows
  the head, as in TWFC-VR: it stays while the head looks round, steps round once the head is 50 deg off (6/s,
  10/s while walking), and is never more than 90 deg off the head. The gun hand's IK aim is turned with it
  (g_bodyTurn). It is skipped in scenes and on a mounted turret. MockXR L03a, left controller held still, right controller
  turned yaw 0 -> -60: "turned to the head's way: -62 deg"; the left arm stays where it was. With the option off,
  the left arm swung into the middle of the view. Not tried in a headset yet.

### Stage 1, part 1: shots from the gun hand, the Megatron cinematic in first person

- **Shots (old open item "shots from the head"):** measured with the new debug `shotdbg 1` (MockXR, head yaw 0,
  controller yaw 40, chapter II, HeavyPistol).
  - The player's hitscan shot is a `UWorld::SingleLineCheck` (exe+5C7B0) by the pawn, flags 228bf, length 30000.
    It already ran along the controller ray but started ~43 units behind the hand on that ray.
  - The game's targeting (what is under the crosshair) reads `GetCameraViewPoint` from exe+2B4F30 (return
    +2B4FC5) and traced from the head. On foot it now gets the gun hand's aim (`HookGetViewPoint`), so its 29900
    trace runs along the aim (along 1.000).
  - `HookLineCheck` (camera.cpp) moves a long player trace (> 5000, along the aim > 0.995, start < 400 from the
    pawn) to the hand when its start is off the ray or behind the hand. The mod's own traces call the original
    (pull.cpp `LineCheck()`).
  - Result: 5 shots, all along 1.000, "moved to the hand", hit the same wall as the targeting (5.1-5.3k).
  - `[VR] ShotFromHand=1` (0 = the game's own). Debug `shotmove 0|1|-1` overrides it.
  - Open: two 15.5k traces (flags 28bf) start at the hand but run along the head (along 0.76 = cos 40); their
    reader is unknown (aim assist?). Projectile weapons (bazooka) not checked.
- **The Megatron cinematic (L02b, `L02b_MegatronDeath_CINE_m`) is first person** (user: the scene before the
  switch to the giant must be first person).
  - The cinematic plays the characters as puppets (`TnMeshSetActorMAT`, `MeshSet` = `RB_OptimusPrime_MESHSET`,
    ...), ~100 m from the pawn. The old scene gate wanted the game camera within 2500 of the pawn, so it fell back
    to the game camera.
  - body.cpp: the player's character package is the outermost package of the robot form's `_MeshAttachments`
    meshes (`TR_OptimusPrime_ROBO_p`). While camera.cpp asks (`BodyWantPuppet`), `HookCompose` notes every shown
    puppet with the robot skeleton whose MeshSet comes from that package: head bone, mesh yaw.
  - camera.cpp: a scripted view that fails the pawn gate takes the nearest such puppet's head within 2500 of the
    game camera (`BodyPuppetHead`); its head bones shrink away. The yaw is the puppet's mesh yaw minus the pawn's
    mesh - pawn yaw offset (seen in play; -90 deg until then).
  - MockXR: "the eyes are in the cinematic puppet TnMeshSetActorMAT_3691", the view walks the corridor from
    Optimus' head; the "command Metroplex" wait (`TnLookAroundCameraActor`) stays in his head; the B tap goes on to
    Metroplex, which is the game camera + head again (as before).
  - Check in the headset: the eye height in the puppet (no head calibration for puppets), the view in the pinned
    moment (it looked down at his own chest).

### Stage 1, part 2: the empty hand keeps its arm, hands and gun stop at walls

- **The wheel's empty hand hid the whole arm.** Debug `armparts` lists the robot form's `_MeshAttachments`:
  Chest, Head, Legs, CapR, CapL and 6 wheels, with no arm parts. The arms are in the gun meshes
  (`WEP_HeavyPistol_p.SkelMesh.RB_HeavyPistolR_SKEL` / `...L_SKEL`), which are skinned on the whole robot
  skeleton. `SizeGun` scaled those components to 0.001, so the arm went with the gun.
  - Now `HideGunPieces` (body.cpp) shrinks only the gun's bones to nothing at the wrist: the weapon bone
    (`R/L_Weapon01_Wpn_XW`) with everything under it, plus the gun side's `_Cloud` pieces.
  - The components keep their size (`SizeGun(weapon, 1)`). The empty hand gets the finger poses.
  - MockXR (chapter II, `wheel 1 1`): the open hand is seen without the gun; `wheel 1 0` brings the gun back.
- **Hands and the gun stop at walls (`WallStop`, camera.cpp).** Per hand, every frame on foot (not in a scene, a
  vehicle or on a turret):
  - a trace from the eyes to the hand; a hit puts the hand 4 uu short of the wall;
  - then a trace along the aim for the barrel (`WallGunLength=45` cm; a free hand `WallHandLength=12`). A hit backs
    the hand off along the aim, then it is checked against the eyes line again.
  - The push moves `g_hand` (the arms' IK reaches the stopped hand) and the gun hand's aim origin (the shots).
  - Traces: `WorldWallHit` (pull.cpp), the world only (flags 0x2286, no pawns).
  - `HookLineCheck`: the game starts its targeting trace ~100 uu ahead along the ray. When a wall is between the
    aim origin and that start, the trace starts at the hand, so the barrel at a wall shoots the wall.
  - The reticle's trace (`UpdateAimHit`) starts 2 uu ahead of the hand, not 40.
  - MockXR (chapter II courtyard, the arm 1 m forward into a machine box): the hand is moved 106-108 uu and the gun
    stays in front of the box. The targeting hits the box at 94 uu; two shots (228bf) hit it at 103-104 uu. Walking
    in the open with the arm out gave no stops.
  - `[VR] HandsStopAtWalls=1`; debug `walldbg 1` logs each stop with the wall's actor.
  - Not done: the arm's elbow can still pass through a wall (only the hand and barrel are checked); no smoothing,
    so a hand at a wall's edge may flicker.
- **Not done in stage 1:** the body turning after the head. `BodyFollowHead` is read in config.cpp but used
  nowhere; TWFC-VR's ik.cpp has the pelvis and chest yaw to port.

## Development update (2026-11-11)

### Late night: VR mechanics plan (`VR_DESIGN.md`), stage 0 blockers fixed

- **The plan:** `_vrmod/VR_DESIGN.md` (the user's interview answers). It covers the gesture for every mechanic, body
  slots, the laser pointer, wheel and yoke, and turrets, and sets the stage order. Stage 0 (the blockers) is done
  here; stage 1 is next.
- **Melee is the gun hand's swing** (`MeleePunch`, vr.cpp): hand index 1, the right role, so with the hands swapped
  it is the left controller. The free hand's swing does nothing. Speed > `MeleeSpeed`, along the view > 0.3.
- **The chapter II end (L02b, Megatron) soft-lock is fixed.**
  - Scene flow: Optimus is pinned ("UseInteract" struggle, runs by itself), then "Press RB to command Metroplex"
    (the B tap, works), then "Press RS to destroy Megatron" (`DisplayMessage_7992` "Melee").
  - That moment is third person (`CameraFirstPersonPawn()` 0). `WeaponsRobotForm()` is only updated in first
    person, so the swing was gated off. Now `meleeForm = WeaponsRobotForm() || !CameraFirstPersonPawn()`.
  - The `!gameplay` pad branch (scenes, not over a menu or the store) also turns the swing into RS (`scenePunch`).
  - MockXR: 3 swings gave 3 Metroplex punches (`SeqAct_Switch_1445` ran 1-3), then `TnSeqAct_MissionComplete`.
  - After the mission end the swing still sends RS (the end screen is not seen as a menu); harmless so far.
- **The vehicle "choppy 60" is fixed.**
  - Cause: `WorldInfo.PhysicsSceneTiming` (PhysXTiming at +50C: bFixedTimeStep 1, TimeStep 1/60, MaxSubSteps 5,
    RemainingTime) is a fixed step. Above 60 frames/s some frames get no step.
  - New debug `framelog <s>` logs the pawn and the view every frame. At ~80 frames/s the vehicle's place repeated
    every 3rd-4th frame while the view moved every frame.
  - Fix: `ApplyPhysicsStep()` (vr.cpp, every 500 ms, through the pawn's `Actor.WorldInfo` +A4) clears
    bFixedTimeStep. The engine then steps each frame by its own time, in substeps of TimeStep at most.
  - `[General] PhysicsVariableStep=1` (0 = the game's fixed step).
  - The lookup waits for a pawn: at the title menu `PropOffset` still returns -1.
  - MockXR: 16.1 units every frame at 90 frames/s, no repeats, the same top speed (~1450 u/s).
- **Wall knock-backs** (user: hits threw the car back hard, sometimes up): partly the same cause.
  - Held against a wall with the fixed step, the car shook up to 11 units a frame and climbed ~80. With the
    variable step it rested (max 1.8 units a frame).
  - One ram at speed gave a 118-unit jump with +47 up in both modes, at the same spot (y ~-75190, L02a start road):
    likely a ledge there. Check in the headset.

### Night: headset feedback round (13 items) and the real frame cap

Built, MockXR only, not seen in the headset, not committed. Game stopped, saves restored, guns/headset txt put back.

- **The 60 fps lock is gone (item 7).** `UGameEngine::GetMaxTickRate` (GameEngine vtable RVA 0x13532A8, slot +0x148,
  code RVA 0x845B50: `fld dword [.rdata 0x1111ED0]; ret 8`) returns a constant 60 and ignores
  `MaxSmoothedFrameRate` / `bSmoothFrameRate` (writing 90 or 40 there changed nothing). The end-of-frame wait
  (RVA ~0x2C8700) sleeps to 1/that rate with `appSleep(0.0005)` spins. The constant is shared .rdata (also read by
  other code with `subss`): not patched. `vr.cpp` `ApplyFpsCap` hooks the function (only one vtable points at it):
  `VRFpsLimit` with the headset (0 = the headset's refresh), `FpsLimit` without it (0 = the game's 60). Live from the
  ini. MockXR at 90 Hz: 58 -> 81-89 game frames/s (the rest is MockXR's BMP dump hitches).
- **Vehicle physics at 90 vs 60 (MockXR, L02a start, the same drive): the same.** Top speed 1500 u/s
  (velocity -618 1367 at both), the wall at ~(129950, -9240) stops it dead (velocity ~0) at both; past the wall the
  route drops ~20 m to the ground (z 2250 -> 300) for the robot form too, so that is the level, not a fly-off.
  TWFC-VR's fly-off came from its held right-eye frame (dt 1e-5, 1/dt in the vehicle code, fixed there by
  `HeldFrameTime=0.001`); TFOC has no held frames (one game frame = one stereo pair) and PhysX keeps fixed 1/60 s
  substeps (WorldInfo MaxPhysicsDeltaTime +508). Not tested above 90 (MockXR paces at 90 Hz) - check 120 Hz in the
  headset; if vehicles misbehave there, cap the vehicle form or clamp MaxPhysicsDeltaTime.
- Other items done this round: the transform eye glide 0.3 s (0.12 s otherwise, `camera.cpp`); the body mesh blended
  back toward the game's pose by `WeaponsBodyWeight()` (`body.cpp` HookCompose, the head stays hidden); the weapon
  wheel on the left hand (`[Input] LeftWheel=1`: Y held 350 ms opens it, a Y tap = the game's B; B keeps the right
  hand's wheel); Menu + left stick left/right = equipment / defensive, Menu + right stick click = melee; the
  `fps:` log line counts presents and game frames (`g_viewportDraws`).
- Still open from the list: shots from the head (port TWFC's after-draw aim write), the empty hand hiding the arm,
  the low-HP HUD/crosshair (`gfx.cpp` whitelist), physical levers/doors, the body following the head (TWFC
  `ik.cpp`), IK.

### Evening: pad glyphs in the UI hints (`[HUD] ButtonHints`)

Built, MockXR only, not seen in the headset, not committed. Game stopped, saves restored, guns/headset txt put back.

- **The HUD hints showed keyboard keys ("F") although the mod forces `bUsingGamepad` / `PrefersGamepad` - fixed.**
  The Scaleform movies don't ask TnPlayerInput: they call
  `HmExternalInterface.DataStores.ReadBoolValue("<OnlinePlayerData:ProfileData.PreferGamepad>")`, i.e. the saved
  profile (hud reload/tech/ability hints, button icon clips). `camera.cpp` `HookPreferGamepadRead` (first camera frame)
  replaces the native pointer of the UFunction `HM_Engine.HmDataStoreActionScriptBinding.ReadBoolValue` (UFunction
  +0x68 = Func; script functions share exe ProcessInternal there, natives have their own; FunctionFlags +0x54,
  UFunction size 0x70) with `ReadBoolHook`: calls the original, and for that markup (the ProcessEvent parms are
  `{FString markup; UBOOL ret}`, so the FString sits 0x0C before the result pointer; read under `__try`) answers true
  while VR runs and `ButtonHints=1`. The profile is never written. Seen: the store prompt reads "Нажмите (X) чтобы войти
  в Магазин" with the pad X glyph (overlay1 dump); log `hints: UI asked PreferGamepad -> pad glyphs`.
- **The store keeps its PC button bar** (text buttons, no glyphs). `HmButtonHints` picks PC buttons when
  `HmUtility.Platform == "WIN"`, which comes from Scaleform's `$version`; `PCUseConsoleIcons` (instance flag,
  `setUseConsoleIcons(true)`) changed nothing visible. Faking the platform would also switch the movies' keyboard /
  mouse handling - not done. The store's VR buttons are A = buy/equip, X = upgrade, Y/grips = page, B = close.
- **The glyphs are the pad's, not VR names** (pad X = right grip in VR, etc.). They are attached clips from
  `ButtonIcons.swf` (`UI_GFxButtonIcons_p.Gamepad_*` textures), not text, so TWFC's text rewrite (`hints.cpp`) does
  not apply. Remapping would mean swapping those clips/textures - open.
- Snapshot note: the HUD panel is dumped as `overlay1` (`snap.sh <png> 1000 overlay1`), the store as `quad`.

### Shell session (2026-11-11, afternoon): the store, equipment, bug list items 3, 4, 6

Session with a real shell (`_vrmod\build.bat`, `_vrmod/tools/*.sh`). **Built, MockXR only, nothing seen in the
headset, nothing committed** (branch `main`, the user wants the work on the checked-out branch). The game is stopped,
the saves restored, `tfocvr_guns.txt` / `tfocvr_headset.txt` put back from `_vrmod\backup\dev_20261111_shell`.

- **The Teletraan store could not be used in VR - fixed** (`xinput_proxy.cpp` `Merged`, `gfx.cpp` `GfxStoreCall`).
  It is a PC menu here (mouse-click hint buttons; mouse and keys are blocked in VR; of the pad it took only the
  d-pad / stick, and A switched the item tab): nothing could be bought. While `StoreInUse()` the pad buttons now call
  the movie's own ActionScript globals (found with a memory scan, no arguments needed): A =
  `_global.buttonEquipSelectedItem` (buy / equip), X = `_global.buttonUpgradeSelectedItem`, Y / LB / RB (the grips are
  bumpers in menus) = `_global.cycleStoreItems` (next item page), B = `_global.buttonCloseStore`. Those buttons are
  stripped from the pad meanwhile; presses in the first 0.7 s are ignored (the grip that opened the store). Other
  globals seen, unused: `buttonBack`, `buttonUpgradeSelectedNode`, `buttonRateSelectedItem/Node`, `buttonBuyDLC`.
  Checked: A bought the attack drone (credits 2175 -> 1375, "Активно"), Y showed the next item, B closed it. **Not
  checked: X (upgrade), the weapon pages, the perks page.** The store's hints still show PC icons (the "F" key, mouse
  buttons) - no pad glyphs (see `[HUD] ButtonHints`, still unused).
- **B leaked out of the store - fixed.** The game's B is `ChangeHandedness`: the B that closed the store reached the
  game and moved the gun to the left hand (then the left grip at the body was the gun hand's "use" and reopened the
  store). B is now stripped while the store is open and after it until let go (`storeB`).
- **`GfxTick()` now also runs from the pad poll while the store is open** (no camera update runs under it, so the
  `gfx*` debug commands printed nothing there).
- **(6) Equipment re-thought.** This game has no grenades: T.E.C.H. items are one-use abilities that start at once
  (d-pad left = OffensiveEquipment, right = DefensiveEquipment). D-pad left with the bought drone spawned
  `TnWeaponAttackDrone` beside the player; no projectile appears, `grenades.cpp` has nothing to catch. Classes:
  `TnAttackDroneCharacter`, `TnBuffMinePooper` (`PoopMine`: mines dropped behind over time),
  `TnKillstreak[Activated]MinePooper`, `TnAbilityBarrier`, `TnEquipmentPickup*`. New gesture (`vr.cpp` UpdateInput):
  the left grip squeezed at the body takes the item (haptic), **let go with the hand brought >= 0.25 m away from
  where it was taken (or thrown forward, ThrowSpeed) uses it, let go in place puts it back** - a one-use 800-credit
  item is not spent by a stray squeeze. The left trigger does nothing meanwhile. Defensive: unchanged (a squeeze at
  the head, at once). `GrenadeGrab=0`: taken anywhere, used only by a throw forward. `grenades.cpp` is dormant now
  (`GrenadeGrab()` is never called; `GrenadesUpdate` still runs idle); `GrenadeThrowScale` / `GrenadeGravity` are out
  of the settings menu, `ThrowGesture` is labelled "Equipment by the left hand's gesture". Checked on MockXR: take +
  let go in place -> `vr: equipment put back`, no drone; take, hand 0.45 m forward, let go -> `vr: offensive
  equipment used`, pad 0004, the drone spawned. **Not checked: the defensive item, the Decimator, the mine layer
  (credits), any of it in the headset.** The user's `BinariesVR\tfocvr.ini` still has the old grenade comments (not
  rewritten: only new installs get `default_ini.h`'s text).
- **(3) confirmed on MockXR:** gun in the left hand (`press B`), `left_trigger 1` fired (`HmWeapon._AmmoClipCount`
  11 -> 5), `right_trigger 1` did not.
- **(4) partly confirmed:** `fakescene 3` with the body 116 deg off the scene's direction: the body yaw moved 11 deg
  in the first frame and went on from there (the exponential glide of CutsceneTurnTime=0.5), no one-frame turn.
  `fakescene` on the player's own view makes "scene look" spin the pawn, so the rest of that run says nothing; a real
  cutscene in the headset is still the test.
- **Recipes.** The store reachable from the user's checkpoint (chapter II, OBJ10): `TnInteractStore` at
  116864 -43520 2048: `god 1; tp 116464 -43520 2251; wait 1500; face 116864 -43520`, then
  `vrpose.sh "right_grip 1" 900` (log `pull: store ... in use`), `press DOWN` x2 = "Боевой модуль", `vrpose.sh
  "button_a 1" 300` buys. A second store: 134016 512 -128. A hand gesture in phases: write
  `mockxr_pose.txt` directly (`head 0 0 0 0 0` + `left_grip_pose -0.1 -0.4 -0.15 0 0 0` + `left_grip 1`, then the
  next phase) - `vrpose.sh` holds one pose only. The whole run: `C:\tmp_vr\equiptest.sh` (outside the repo, may be
  gone). Ammo for a fire test: `props TnWeaponAssaultRifle_<n> Ammo` -> `_AmmoClipCount` (the instance name from
  `objs TnWeaponAssaultRifle`).
- **Notes.** `exception: C0000005 at TFOC.exe+15432C` at start is old (in the 2026-11-06/07 logs too), like the
  `80000003`. `[Debug] Automation` is read but not needed: `tfocvr_cmd.txt` works with 0. A MockXR run adds an `@L`
  line to `tfocvr_guns.txt` and rewrites `tfocvr_headset.txt` - restore both.
- **Next:** pad glyphs / hints in the store and the HUD (`[HUD] ButtonHints`), the weapon setup page, contact
  melee, turret handrails, chapters other than II; in the headset: items 1, 2, the store, the equipment gesture.

### Earlier that day (no shell)

Session with file access to the two game folders plus File Explorer clicks only (no shell). **Built with MSVC and
smoke-tested on MockXR** (see the loop below); nothing here was seen in the headset, nothing is committed to git.
The DLL the user had before these edits: `_vrmod\backup\dev_20261111_before_blind_edits\xinput1_3.dll` (+ `tfocvr.ini`).

**The build / test loop without a shell** (new files): double-click `_vrmod\build_log.bat` (build.bat, output in
`_vrmod\build_out.log`, cp866); `_vrmod\tools\test_start.bat` (run_test.ps1 -NoContinue; `backup\test_start.out`);
then drive the game by writing `BinariesVR\tfocvr_cmd.txt` (needs `[Debug] Automation=1` in `tfocvr.ini` - put it
back to 0 afterwards) and `mockxr_pose.txt`, read `tfocvr.log` and the `mockxr_<frame>_eye0.bmp` dumps (1280x1280,
the last frame number is at the end of `mockxr.log`); `_vrmod\tools\test_stop.bat` (test_stop.ps1: kills the test PID,
restores the saves with a hash check, deletes the dumps, resets the pose; `backup\test_stop.out`). A file written and
used at once can still be the old one: wait a few seconds after writing, check the size in the listing.
MockXR gives both hands the same fixed pose unless `left_aim_pose` / `right_aim_pose` are in the pose file.
After a MockXR run restore `BinariesVR\tfocvr_headset.txt` (its first line is the last headset: Meta Quest 3).

MockXR run 2026-11-11 01:18-01:24 (chapter II, the user's checkpoint, OBJ10): title -> Continue -> first person, gun
on the right controller; `press B` (ChangeHandedness): `body: the gun's aim map (TnWeaponAssaultRifle@L) mirrored from
the right hand's`, `vr: the gun is in the left hand: the controllers swap roles`, the reticle quad moved to the left
controller, and the eye dump shows the gun in the left hand pointing forward and the free right hand on the right
controller, arms whole (ArmJoin=2). No new exception. Not tested: firing with the left trigger, the cutscene glide.

- **Ported from TWFC-VR 1.0.2: the 32-bit OpenXR runtime fallback** (`vr.cpp`: `RegString`, `DirOf`,
  `Is32BitRuntimeManifest`, `SteamVRFolder`, `UseA32BitRuntime`, `Find32BitRuntime`, copied unchanged). When
  `xrCreateInstance` returns `XR_ERROR_RUNTIME_UNAVAILABLE` and no `XR_RUNTIME_JSON` is set, a 32-bit runtime manifest
  is looked for (next to the 64-bit active one, the 32-bit view's AvailableRuntimes, SteamVR's `steamxr_win32.json`)
  and given to the loader. Nothing changes when a 32-bit runtime is registered (Virtual Desktop here) or under MockXR
  (`XR_RUNTIME_JSON` is set). Expected log lines only on machines without one: `vr: no OpenXR runtime for 32-bit apps`.
- **The user's bug list (2026-11-11, from the headset)** - work through it in this order:
  1. hands / gun do not sit where the real controllers are;
  2. thinner arms leave gaps at the joints - the arm should keep its length;
  3. the gun moved to the left hand (VR Y): the binds stay (left trigger still aims, right still fires) and the gun
     is drawn turned half round;
  4. cutscenes: the view snaps to some direction on entering one instead of going over smoothly;
  5. turrets: they "shoot into themselves" instead of along the barrel, and the turret blocks the whole view;
  6. this game has no grenades: equipment / abilities took their place - the grenade code (grab, arm, throw) is TWFC's
     mechanic and has to be re-thought for TFOC's items;
  7. the goal: plays like the Titanfall 2 VR mod - whole campaign, nothing to get stuck on, cutscenes, gameplay and UI
     adapted. The user works unattended: do not ask, write down decisions here.
- **(3) Gun in the left hand - built, MockXR-checked (see above).** `[Input] SwapHands=1` (new, default on):
  - `body.cpp` exports `BodyGunSide()` (`_CurrentHandedness`, read whether or not a weapon is out; 1 when the robot
    was not posed for 0.5 s). `vr.cpp ApplyHandSwap` (from `UpdateInput`, gameplay + robot form only) swaps the
    *handles* of the two hands in `xr` (trigger, grip, aim/grip pose actions and spaces, touch actions, the haptic
    subaction path): index 1 is then the left controller = the gun hand, index 0 the right = the free hand. So all of
    vr.cpp's hand logic mirrors by itself: left trigger fires, right trigger is fine aim, the aim/reticle/wheel are
    on the left controller, equipment / two-handed hold / pulling / melee on the right. Sticks and face buttons stay.
    Log: `vr: the gun is in the left hand: the controllers swap roles ...`.
  - `body.cpp`: each arm still follows its own controller (`ctl = swapped ? 1 - s : s` for `CameraHandPose` /
    `VRFingerCurls`); `g_rightGun` / `putAway` go by the gun hand's role (`gunCtl`).
  - The half-turned gun: `tfocvr_guns.txt` maps were keyed by weapon class only, and the right hand's map was applied
    to the left weapon bone. The left arm's bones are the right's with every local axis reversed (seen in the log:
    hold `-36.5 14.2 6.2` right, `36.4 -14.2 -6.2` left), so the left map = the right one with rows 0 and 2 negated
    (`MirrorGunMap`). Left maps are now kept as `<class>@L`; without one the mirrored right map is used until the
    first fine aim in the left hand takes the exact one. **If the gun is still wrong in the left hand before the first
    LT, the mirror rule is wrong - check `body: weapon bone in the aim's frame (fine aim)` for both hands.**
  - Mirrored for the left hand as well: `GunGrip` (quat y, z and shift x negated), `Foregrip` x, `StockShoulder` /
    `StockButt` x; the grip adjustment saves right-hand values.
- **(2) Arm joints - built; one MockXR picture looks whole, not judged in the headset.** `[VR] ArmJoin` (new): `2` (default) = the arm keeps its length: every bone
  of a segment keeps its place along the segment's line, comes in towards the line by the size and shrinks there
  (`SizeLimbs`); `1` = segments shrink whole about their body-side joint and `SolveArm` solves with the shorter
  lengths, so elbow and wrist join and a far reach lifts the arm off the shoulder. **Needs eyes:** with `2`, geometry
  skinned straight to the `_XB` bones still shrinks about the joint (a gap could remain at the far end of a segment);
  if it looks worse than before, try `ArmJoin=1`. `SolveArm` also fixed: the forearm's turn used the solved elbow,
  not where the elbow was.
- **(4) Cutscenes - built, not tested.** `[VR] CutsceneTurnTime=0.5` (new): entering a scripted view the body yaw
  glides to the scene's direction (it was set in one frame), and it starts from first person's last yaw when the scene
  begins within 1.5 s of it (it restarted from the game camera's yaw). Still there: the ~3 eye frames of the game's
  own camera before `g_sceneFrames >= 3`.
- **(5) Turrets - built and checked on MockXR (chapter II OBJ06, 2026-11-11 10:40-12:05).**
  - `camera.cpp`: on a mounted turret the eyes go up by `[VR] TurretEyeUp` (0.35 m; it was read and never used), and
    their forward / up offset turns and pitches with the pawn (= the gun; "seat", 0.25 s glide): turned 90 deg and
    aimed down the robot leans over the gun, and the eyes used to stay behind its shoulder. Dumps: the horizon is
    clear over the gun, straight and turned.
  - "Shoots into itself": the line check from the hand never meets the turret (aim hits 57-62 m), so TWFC's clearance
    is not the cure here. The cause is the turret's reach: the ion turret turns 90 deg to each side and 20 down
    (`DesiredAimRotation` stops there), while the game fires at the *aim's* target - with the controller 150 deg right
    / 45 down the aim hit the floor 4.6 m behind the turret and the shots left the barrels towards it. The turret
    follows the game's aim (PC rotation), not the look stick: with the aim set to the turret's own direction it stood
    still. Fix: the game's aim = the turret's direction + at most 3 deg towards the controller (`lead`). Checked: the
    turret still comes round to its stops (-20 / +90), and firing there the shots go along the barrels.
    (The log line "turret aim X Y deg off" printed radians; degrees now. `aim hits` in `state` is still the
    controller's ray, not the barrels'.)
  - Also written, never triggered: the aim's start walks past turret parts the ray meets (`WeaponsIsTurretPart`).
  - Not done: the view does not turn with the turret (the player turns the head), no handrails, the reticle is drawn
    along the controller's ray, not the barrels'.
  - Mount recipe - works on a FRESH start only (retries after a failed lever did not): `tools\test_start_obj06.bat`
    (the OBJ06 save `backup\saves_20261108_221857`; the user's checkpoint is past it), MockXR pose aiming straight
    (the pawn faces where the controller aims), then: `press UP 200`, `wait 1000`, `press A 200`, `wait 22000`,
    `god 1`, `tp 104512 -80976 715`, `wait 800`, `face TnInteractLever_4173`, `wait 1200`, `press X 900`, `wait 2500`,
    `stick LY -1 6000`, `wait 4000`, `tp 105728 -81328 715`, `wait 1000`, `face TnMountableTurretIonicDisplacer_12106`,
    `wait 1500`, `press X 2000`. Then change the pose (`right_aim_pose 0.25 -0.28 -0.40 -150 -45 0` = far right / down;
    MockXR yaw: negative = right).
- **(1) Hands / gun vs the controllers - built, cannot be seen on MockXR.** `camera.cpp` took the hand's orientation
  from the *grip* pose; TWFC-VR uses the grip pose's place and the *aim* pose's orientation ("the weapon points along
  the aim ray"). On real controllers the two differ by tens of degrees, on MockXR they are the same - so the robot's
  hands and the gun were tilted against the real controller and the gun did not point where it shot. Now as in TWFC.
  Also: `HandOffset*` are centimetres now (they were added as raw units), the free hand's palm sits on the grip after
  `HandScale`. **Needs the headset.** If the hands now look pitched the other way, the per-weapon grip (`GunGrip`,
  the ini) is the place to trim, not this.
- **Never leave a test running at the end of a turn**: the Explorer grant lapses after 30 idle minutes and nobody can
  stop the game (it ran 5 hours on 2026-11-11 and wrote 11665 MockXR dumps, ~45 GB).
- Not started: (6) equipment instead of grenades, button hints, the weapon setup page, chapters other than II.
  `CameraTurret*` / `WeaponsTurret*` (the eyes seated on the gun, the view lifted over it).
- Parity audit against the TWFC sources (by ini keys and function names). Still absent here: button hints
  (`hints.cpp`: `[HUD] ButtonHints` is read and shown in the VR menu but nothing uses it - the game shows its pad
  buttons, which differ from the VR layout for B / RB / LB / Y / RS / LS), contact melee (`melee.cpp`), the turret
  handrails, the belt grenade, the setup / camera-placement pages of the menu. `[VR] SyncEyeTime*` is read but unused.
- From the user's Quest 3 session log (2026-11-09 01:01-01:11, Virtual Desktop, chapter II): no mod exception during
  play; the session ended with the player's death and a quit from the death menu. `exception: C0000005 at DEDEDEDE`
  2 s after `exit:` (inside process teardown) and a second instance that crashed at start (`tfocvr_2.log`,
  `TFOC.exe+4D5E22`, started 8 s after the first) are not explained yet.

## Development update (2026-11-08)

- Baseline re-checked on MockXR with the current sources: isolated build OK, then a live run at the current
  chapter II checkpoint (`L02a_DefendTheArk_OBJ06`): first person, stereo pairs drawn, HUD/subs/reticle layers
  split, `TnWeaponBurstRifle` in the right hand, aim trace 68.8 m. Saves restored and hash-checked after the run.
- **Fixed: the gun turned up when LT (fine aim) was pressed.** Root cause found: TFOC animates the weapon mesh in
  the hand (`TnWeaponMesh.FineAimPose`), and `body.cpp` took the gun's cloud pieces from the game's live pose every
  frame, so the rebuilt gun followed that animation - measured 9-11 deg and up to 12 uu of piece movement during
  fine aim. Now `FreezeGunShape` takes the shape once per weapon and hand from a still, non-fine-aiming pose and
  `PlaceGunPieces` rebuilds the gun from that frozen shape (log: `gun: shape frozen ...`, `gun: the game's pose
  moved the gun's pieces ... deg`). MockXR eye dumps with LT held: the gun no longer moves.
- Verified while doing it: `TnWeapon._IsFineAiming` is still +0x310 (bit 0x80), the map/hold logic is unchanged.
- Still open from the older list: turret support (not ported at all - only `TurretEyeUp` is read), muzzle flash
  scale (`MuzzleFlashScale` read, unused), the grenade belt model, installer rebuild.
- **Ported: PhysicalAim.** While the gun is held two-handed and raised to the ready position (the gun hand within
  0.45 m of the eyes, at most 0.30 m below them, the barrel within ~37 deg of the gaze) the mod presses LT itself,
  so fine aim needs no button (TWFC-VR's rule). `g_raised` is computed in `LocateEyes` from the eye pose and the
  gun hand; a grenade in the hand and the weapon wheel do not count. MockXR-verified: `vr: two-handed hold` then
  `vr: physical aim on (LT held by the mod)` and the game's own fine-aim pose on the gun's pieces; off again as soon
  as the pose went back. The option stays 0 by default (the user's `tfocvr.ini` was restored after the test).
- **Ported: `Gunstock=1` (the virtual stock at the shoulder).** Two-handed, the gun turns about its grip so that its
  butt point (`StockButt`) meets the gun hand's shoulder (`StockShoulder`) and the barrel runs from the shoulder
  through the front hand; the turn is blended in as the butt gets to the shoulder and dropped otherwise.
  `GunPoseApply` now takes the eye pose for this. MockXR-verified with `Gunstock=1`: `vr: two-handed: stock 1,
  2.9 deg from the one-hand aim` (aim turned by the stock); the user's `tfocvr.ini` (`Gunstock=2`) was restored afterwards.

### Turret, campaign and packaging (2026-11-08, later)

- **The lever puzzle works through VR input** (chapter II OBJ06, the first end-to-end interaction test in this
  session): `goto TnInteractLever_4173 1.5` -> `right_grip 1` for 700 ms (the game logs `GrabLever`, the lever's
  `Users` becomes 1) -> `left_stick 0 -1` for 4.5 s -> `TnInteractActionInteractiveLeverPull._Succeeded = 1`.
- **The turret mounts and follows the controller** (corrected 2026-11-08). After the lever the turret's `_Disabled`
  is 0; standing at the documented point (105728,-81328,715), facing it and squeezing the right grip mounts it:
  `TnMountableTurretBase.MountedWeapon = TnWeaponMountedHeavyIonBlaster_...`, the state shows it in hand and the eye
  image is a proper over-the-turret view. The earlier note "does not follow the controller" was wrong: that test's
  pose never reached MockXR (see the tools note below). `DesiredAimRotation` (+0x394) tracks the aim - both read as
  the same angle, their values differing by 65536 (360 deg). The turret's own view is fine without `TurretEyeUp`
  (read but unused).
- **Turret aim servo** (new): `camera.cpp` compares the aim with `TnMountableTurretBase.DesiredAimRotation`
  (`weapons.cpp` `WeaponsTurretAim`: the turret is found by `MountedWeapon` +0x384, read at +0x394) and feeds the
  difference as the game's look stick (`g_turretStickX/Y`); `xinput_proxy.cpp` passes it through after zeroing the
  stick (the mod owns turning). It acts only while a `TnWeaponMounted*` weapon is in hand and the error is non-zero,
  so the turret converges even if the game's own follow lags or clamps at its `YawRange`/`PitchRange`. Log every 3 s:
  `camera: turret aim <pitch> <yaw> deg off -> look stick <x> <y> (aim p/y, turret p/y)`.
  MockXR check (2026-11-08): the aim turned 60 deg on the hand, the turret's DesiredAimRotation followed it
  (aim yaw 49152, turret -16384 - the same angle), the servo read 0.0 deg off, and after dismounting (X) the right
  stick turned the view normally, so the servo stays out of the way when not on a turret.
- **Test-tool lesson:** `vrpose.sh` must be run in the foreground or as a background job. Launched with PowerShell's
  `Start-Process -ArgumentList 'script','line with spaces',...` the quoted pose line is split, the script gets a
  wrong argument and the pose never reaches MockXR - a whole round of "the turret ignores the hand" came from that.
- **Muzzle flash scaling (`[VR] MuzzleFlashScale`) - implemented 2026-11-08.** The flash is a
  `HmParticleSystemComponent` spawned under the pawn by its `HmParticleEffectManagerComponent` (it is in none of the
  actor's component arrays); its `ParticleSystemComponent.Template` (+0x1E4) is named `Photon_<Weapon>_MuzzleFlash_Fx`.
  `weapons.cpp` `FlashScan` walks the object list in slices (128 objects per camera update, ~15 s a round, only while
  the scale is not 1 and in robot form), takes the components whose outer is the player's pawn and whose template name
  contains "Muzzle"/"Flash", and sets `PrimitiveComponent.Scale` (+0x1A8) once - the component keeps the scale.
  MockXR-verified: `weapons: muzzle flash Photon_BurstRifle_MuzzleFlash_Fx: scale 1.00 -> 0.35` 18 s after the first
  shots; the scan then pauses for 30 s and finds a re-created flash again after that. A `Template`/`Scale` offset
  line is logged when the scan starts. (An earlier note here said there was no component to scale - it was in the
  object list, outered to the pawn, and `objs HmParticleSystemComponent` shows it while firing.)- **Installer rebuilt** (`_vrmod/dist/TFOC-VR-Setup.exe`, 2026-11-08 21:13, 4.16 MB, embeds the current DLL) and
  smoke-tested on a full copy of the game in `%TEMP%`: `/install` created `BinariesVR` with the expected 12 files
  (the Steam exe already has the LAA flag, so no `.noLAA`), `/uninstall` removed everything and left `Binaries`
  untouched. Both exit 0; no shortcuts were created (no `/shortcut`).
- The native grenade regressions still pass (`_vrmod/tests/run_grenades_test.bat`).
### The settings menu writes and applies (2026-11-08, round 6)

- Functional check of the menu plumbing (not just the picture): with the panel open, `button_a` through `vrpose.sh`
  toggled the row under the pointing hand - `HUD.ButtonHints` went 1 -> 0 in `BinariesVR\tfocvr.ini`, and
  `config reloaded: ...` followed on the next 0.5 s. So the new rows really write the ini and are applied live.
  (The row is picked by the right hand's ray, not by the left stick; the panel opens scrolled to that row.)
- The test's ini was backed up and restored afterwards (`ButtonHints=1` again).
### AFR fallback: the HUD stayed in the eyes (fixed 2026-11-08, round 8)

- With `StereoPerFrame=0` (the alternate-eye fallback) the game's HUD was painted into the eye image - the panel and
  the reticle layers were never made. Cause: the HUD split (`hud.cpp`) only redirects the HUD's target while
  `VRDrawEye() >= 0`, and that was set only inside the stereo **pair** draw (`camera.cpp HookViewportDraw`); in AFR
  there is no pair, so the eye stayed -1 (an `rttrace` run showed `hud: rt eye -1 frame: ... 1FB674 ...`).
- Fix: the AFR camera update now keeps `VRSetDrawEye(<the frame's eye>)` for the whole frame (the HUD here is drawn
  outside the viewport draw), the menu/cutscene path clears it again, and `HudEndFrame` hands its layer out on every
  present in AFR instead of only on the right eye's (there is one eye a frame).
- Verified both ways with MockXR on the cleaned build: AFR - `camera: one eye per frame`, then `hud: layer 0/2/1
  2392x2392` and `hud: pair 1: HUD drawn into the layer`; the eye dump has no HUD in it any more. Stereo
  (`StereoPerFrame=1`) unchanged: `camera: first stereo pair drawn`, the same layers, `2 binds, reticle 1`.
- The temporary diagnostics used to find it were removed; the debug `rttrace <n>` command stays.
### Regression sweep (2026-11-08, round 7)

- One MockXR run through the main paths: Continue -> gameplay -> fire (RT) -> transform to the vehicle form
  (`left_stick_click`, state then shows `TnWeaponRocketVehicle`) -> the vehicle died in the cramped checkpoint area
  (the death menu appeared; restarting from it was not attempted - the run was restarted instead). No mod exceptions:
  the only `exception:` line is the pre-existing `80000003` at start. No `xrEndFrame failed`, no `VR disabled`.
- Frame hitches in the run: 52-117 ms and one 250 ms, all with the watchdog inside `mockxr.dll` - the known MockXR
  BMP dump artefact, not the mod.
- Regression tests all pass on the current sources: `_vrmod/tests/run_grenades_test.bat` ("grenades regression tests
  passed"), and the shell fixtures `vrcmd_test.sh`, `vraim_test.sh`, `vrdrive_test.sh`, `vrfight_test.sh`
  ("... tests passed", including the drive_failed / drive_exhausted cases).
- The installer (`_vrmod/dist/TFOC-VR-Setup.exe`, 21:52) is newer than the built DLL (21:49), so it carries the current
  code; no rebuild was needed this round.
### Chapter I on MockXR (2026-11-08, round 6)

- Chapter I (`L01_TheExodus`) loads and runs with the mod: chapter select at the title menu (`press A` twice - I is
  highlighted - then the checkpoint warning), first person on, stereo pairs drawn, HUD layers made, objective
  `L01_Exodus_OBJ01`. Started at the level's first checkpoint (8382 16301 6971).
- **Equipment is not available at the start of chapter I either**: no `TnEquipmentPickup` instances, and the class is
  not even loaded; the game has `TransGame.TnDebugManager.GiveEquipment` (a debug function; this build has no
  ProcessEvent), `TnGrenadeBag` and `TnGrenadeAmmoPickupFactory` only as class defaults. So TWFC-VR's belt model
  (which attaches one of the grenade weapon's own components to the hips bone, `grenades.cpp UpdateBelt`) still has
  nothing to attach in the reachable content.
- The chapter's opening shows a large allied robot right in front of the eyes (the head-first-person rule is doing
  what `CutsceneFirstPerson=1` asks); not a rendering fault.
- `exception: code 80000003` (`EXCEPTION_BREAKPOINT`, `TFOC.exe+98D71F`) appears exactly once at start in every log
  since 2026-11-06 - a pre-existing game artefact, harmless; the game runs on.
### Equipment, the belt and the wheel (2026-11-08, round 5)

- **The belt grenade is still not implemented, and it cannot be tested at the reachable checkpoints.** Fall of
  Cybertron has the equipment classes (`TnEquipmentPickup*`, `TnGrenadeBag`, `TnGrenadeAmmoPickupFactory`), but at
  chapter II OBJ06 only the class defaults exist - no instance of any of them, and no `TnInteractStore` class at all
  in this build (the "Teletraan store" in the older notes and in `gfx.cpp` is a Scaleform movie, not this level's
  actor). To test a grenade in the hand or on the belt, first find a level/checkpoint that actually gives equipment.
- **The weapon wheel** opens from VR input (`button_b` held: `vr: weapon wheel open (2 slots)`), but the eye dump is
  taken every ~7.5 s and the wheel closes when B is let go, so a picture of it needs a longer hold; the layer index
  for the dump shifts with the number of submitted quads (`overlay1` HUD, `overlay2` the next one).
- **The defense at OBJ06** starts when the player walks into the area (allies take damage: `near 80 AiPawn` showed
  team-0 pawns at 45-139 HP). `vrfight.sh 60 3 500` found an enemy at 39.6 m (`TnHtnAiPawn_4941`, 150 HP) and two
  bursts did no damage - cover or an empty magazine; the fight needs the approach (`CLOSE=`) or the turret.
### VR settings menu: the missing TWFC options (2026-11-08, round 4)

- Ten settings that TWFC-VR's panel had and this port did not were added to `kSettings` (`vr.cpp`, before "Exit"):
  `Input.TwoHanded`, `Input.Gunstock` (0..2), `Input.WeaponSmoothing` (0..10), `Input.GrenadeThrowScale`,
  `Input.GrenadeGravity`, `VR.MuzzleFlashScale`, `VR.Cutscenes3D`, `HUD.Minimal`, `HUD.MarkersInEyes`,
  `HUD.ButtonHints`. All ten keys are read by `config.cpp`, so a change applies on the next reload (the menu writes the
  ini at once). The list is 44 items now and scrolls; nothing else changed.
- MockXR-verified: `settings 1` opens the panel ("vr: settings menu open", swapchain 640x500), the right stick scrolls
  it, and the last page shows the new rows with the values from `tfocvr.ini` (`Приклад ... 2`, `Сглаживание 3.00`,
  `Размер вспышки 0.35`, ... ). The panel is the `_overlay3` MockXR dump (`_overlay1` is the HUD panel, `_overlay2` the
  reticle); convert with `tools/topng.ps1`.
- Still absent from the panel (TWFC has them, the ini keys work): `VR.SyncEyeTime`, `Input.MeleeContact`,
  `Input.MeleeReach`, and the temporary `ElbowInGun*` calibration (TFOC does not have those keys at all).
## Development update (2026-11-07)

- Current native grenade lifetime fix: validate actors every frame before use, with direct
  Rotation/RotationRate access guarded as well. A regression failed against the baseline;
  all 11 grenade tests now pass. DLL rebuilt and deployed. Live grenade capture remains pending.
- Current live session: PID 16632, backup `dev_20261107_161057`; testing is ongoing.
  Saves have NOT yet been claimed restored for this session.
- Corrected lever route, verified live: face the lever from the documented approach, use
  `right_grip` for 600 ms, wait 1200 ms, then `left_stick 0 -1` for 4500 ms.
  Actual completion is confirmed by `_Succeeded=1` and `_PercentComplete=1`.
  `button_y` cancels the lever (`_Cancelled=1`); it is not a successful scripted-view skip.
  Event `triggered 1` alone cannot distinguish Begin Use from Minigame Success.
- After successful lever completion, turret `_Disabled` flips to 0. Stand at
  `(105728,-81328,715)`, face the turret, and use `right_grip` for 1500 ms:
  mounting `TnWeaponMountedHeavyIonBlaster` was verified. Earlier disabled-turret observations
  below describe the incomplete lever state, not a permanent restriction.

- Automation error handling follow-up: `vrcmd.sh` now exits 2 if no readable log or command
  publication fails, and 124 on timeout. `vraim.sh` propagates query/fire failures and rejects pose
  write failures. `vrdrive.sh` propagates failures including recovery commands and state reads,
  validates recovery state before further input, and exits 4 on step exhaustion. `vrfight.sh` requires completed nearby responses, numeric teams and successful
  command statuses; it stops on failed location, approach, aiming or post-fire state queries.
  A bounded approach exhausting its steps is allowed to proceed to aiming; transport failures are not.
- Isolated shell regression fixtures are under `tests/vrcmd_test.sh`, `tests/vraim_test.sh`,
  `tests/vrfight_test.sh` (15 fight cases), and `tests/vrdrive_test.sh`. They use fake commands and temporary pose files,
  never the game or real MockXR pose. These passed. No live game was launched in this batch;
  open-store and live grenade verification remain pending. No DLL rebuild required for shell edits.

- Follow-up test (backup `dev_20261107_023010`, log `test_after_fight.log`): the earlier claim of lever
  Minigame Success from TnSeqEvent_Interact_11583 `triggered 1` was incorrect: Begin Use also triggers it. The turret
  TnMountableTurretIonicDisplacer_12106 has `_Disabled=1` and MountedWeapon=none; do not diagnose failed
  mounting here as a VR input bug. TacticalDefense nodes seen so far primarily assign AI behavior, rather
  than directly describing enemy-wave completion.
- Found a false-success condition in the battle helper: after loss of the player pawn it printed
  `no enemy within ...` and returned success. `vrfight.sh` now exits 2 on missing pawn/nearby response,
  exits 3 after two bursts with no health decrease for the same target, and exits 4 on round exhaustion.
  It also preserves the approach's `arrived`/`not there` diagnostics. Temporary isolated fixtures verified
  static health (two bursts), truly empty enemy list, no pawn and missing response. The missing-pawn
  branch was also verified against the live death menu (exit 2, no combat inputs sent).
- The twelve-round approach/fire run stopped early after player loss, so the old `no enemy` output is NOT
  evidence of clearing the encounter. Damage and enemy changes were observed, but progression to Teletraan
  and live grenade checks remain pending. Saves and runtime config restored and hash-checked again;
  test PID 36452 stopped, session markers and generated images cleared. No native DLL change in this follow-up.

- `gfx.cpp`: Store_GFX debug commands now fall back to a recently drawn store view, identified by
  `_global.buttonCloseStore`, when its GFxMoviePlayer is absent from UIMoviePlayers. The lookup is shared with
  GfxCloseStore and retains the original 500 ms freshness check and managed-value release. Built and deployed.
  Live checks: Hud_GFX variable reads still work; querying Store_GFX while closed reports no movie without a crash.
  An open store was not reached, so successful store introspection/purchase remains to be tested.
- `tools/vrfight.sh`: replaced literal bytes 01/02 in the CLOSE branch's sed replacement with `\1 \2`.
  Scanned the other shell scripts: no further unexpected control bytes. bash -n passed; a live CLOSE=20,
  one-round run obtained enemy coordinates and invoked movement (two pushes, target not reached), then fired.
- Rebuilt DLL; all nine grenade regressions passed again. Native grenade capture still unverified because
  the current checkpoint has no offensive equipment and Teletraan is not loaded in its initial region.
- Live route from chapter II OBJ06: lever TnInteractLever_4173 at (104512,-81376,512), rotation yaw49152.
  Stand at (104512,-80976), face lever, right_grip 1600ms. This starts a scripted view and tactical defense.
  Correction: VR button_y (game B) cancels the lever, rather than completing/skipping it successfully.
  Use the verified lever-completion sequence above. Checkpoint_2966 near (105994,-75826,688)
  is reachable, but Checkpoint_9823 near (110285,-63860,1456) has no streamed floor yet. Do not jump directly
  to the later store coordinates: finish the intervening gameplay/streaming conditions first.
- Test PID 9032 was stopped. Both saves restored to the SHA-256 baseline from dev_20261106_213645, plus
  original INI, guns calibration, headset cache and MockXR pose. Session markers cleared. 791 accumulated
  MockXR BMPs removed. Log: `_vrmod/backup/dev_20261106_213645/test_20261107_after_gfx.log`.
- Still pending: open-store fallback validation, acquiring offensive equipment and live grenade checks,
  then further campaign regression and headset validation. No installer rebuild, commit or push in this batch.

## Current development update (2026-11-06, evening)

- Fixed `grenades.cpp`: invalid/nonfinite hand poses cannot start a grab; losing tracking while waiting cancels
  the pending equipment request. A held armed grenade drops from its actual actor position with zero throw
  velocity; an unarmed one goes back to the pouch. Failed actor-position reads never move it to invented
  coordinates. Tracking reacquisition and reset clear the previous throw velocity.
- Nine native regression tests exercise the actual GrenadesUpdate with mocked engine/hand access, including
  missing/NaN poses, armed/unarmed loss, failed ActorPos, waiting cancellation and release before arrival.
  Run `_vrmod/tests/run_grenades_test.bat` (MSVC x86; output under TEMP). All passed.
- Built and deployed the fix, then tested off screen in MockXR at the user's current chapter II checkpoint,
  `L02a_DefendTheArk_OBJ06`. Movement and firing through VR actions, death/checkpoint reload, and robot/vehicle
  transformations worked. No CRASH, VRFrame exception or xrEndFrame failure was found in this test log.
- **Correction to the old pull notes below:** existing code recognizes real FOC pickups. This checkpoint had
  19 pickups across 6 levels. A left-controller grip pulled TnHealthPickupFactory and TnAmmoCratePickupFactory.
  Health was full, so the health factory returned untaken. The second ammo pull logged `landed, taken, factory
  moved back`, bPickupHidden became 1, and total gun ammunition rose from 114 to 117 (clip/reserve 12/102 ->
  15/102). Thus at least this ammo pickup's full VR-input path works; other pickup classes remain to be tested.
- This checkpoint still had no offensive equipment: the body-grip action logged `the game threw none`.
  Real equipment capture, fuse/damage and tracking loss with a live in-game grenade remain unverified.
- Test window bounds were (-6000,100)-(-3602,2168), outside the virtual desktop, and it was not foreground.
  Stopped only test PID 28180. Both save files restored and checked against their original SHA-256 hashes;
  original INI and MockXR pose restored; test session markers and 163 generated BMPs removed.
- Evidence: `_vrmod/backup/dev_20261106_212940/test_after_fix.log`, original DLL/INI/log and save hashes in the
  same backup folder. Save backup: `_vrmod/backup/saves_20261106_212957`. Current working DLL contains the fix;
  installer has not been rebuilt. No Git commit or push made for this development batch.

The remaining sections are historical notes; use the update above when statements conflict.

Port of TWFC-VR (`C:\Games\Transformers - War for Cybertron`, github.com/liper76/TWFC-VR) to Fall of Cybertron.
The TWFC sources (`_vrmod\src\` there) are the reference for the OpenXR renderer, input and the dgVoodoo setup.

## Rules for this folder

- Never touch `Binaries\` or `_DLSS5_Backup\`: they hold the user's own ReShade / DLSS feeder / dgVoodoo setup for normal play.
  Everything of the mod lives in `BinariesVR\` and `_vrmod\`.
- Back up `TransGame\SaveData` before tests (`_vrmod\backup\saves_<time>\`).
- Test runs: start `BinariesVR\TFOC.exe`, then right away
  `powershell -NoProfile -ExecutionPolicy Bypass -File _vrmod\tools\offscreen.ps1` (moves the window to x=-4000).
- Removing the frame cap is known to break vehicles in this game: keep the game tick capped and pace the
  headset from the mod (as TWFC does with xrWaitFrame); test vehicle sections after any timing change.

## The executable

- `TFOC.exe`: 32-bit UE3 licensee build, PE timestamp 1347326875 (2012-09-11), md5 5c17d8024bc3f09b6f312088f9e7e133,
  already large-address-aware, no SteamStub. The mod logs a warning on any other build.
- DYNAMIC_BASE is set (ASLR), so addresses must be relative to the exe base or found by scanning, unlike TWFC's fixed ones.
  So far it has loaded at its preferred base 0xBD0000 every run (VA = 0xBD0000 + rva).
- Imports: XINPUT1_3 (ordinals 2, 3), d3d9 `Direct3DCreate9`, d3dx9_43, DINPUT8, steam_api, MSVCR100.
- `BinariesVR\steam_appid.txt` (213120) stops `SteamAPI_RestartAppIfNecessary` from relaunching the original exe; Steam must run.
- The game checks its own code at startup: code changed then (hooks, patches) made it crash in its first 0.2 s now and
  then (an access violation in MSVCR100 memcpy, then exe+363ED2 - it looked like a Steam problem). main.cpp's
  InitThread therefore waits for the first Direct3DCreate9 before CameraStart / BodyStart / InputBlockInstall.
- The exe on disk can't be disassembled as is: `python -I _vrmod/tools/codedump.py C:/tmp/tfoc_mem.exe` (game running)
  writes the image from memory as a PE file; then `dumpbin /disasm /range:<va>,<va>` on it.
- Config is cooked into `TransGame\Config\PC\Cooked\Coalesced.ini` (no loose ini overrides like TWFC).
- dgVoodoo: `BinariesVR\D3D9.dll` + `dgVoodoo.conf` are copied from TWFC's BinariesVR (not the user's dgVoodoo from `Binaries\`).

## Engine tables (found by `_vrmod\src\engine.cpp` at runtime)

- **GNames** at exe+0x15B1D20: TArray<FNameEntry*>, ansi string at entry+8. ~10k names at start, ~79k at the menu.
- **GObjects** at exe+0x15B1D5C: TArray<UObject*>, ~70k objects at the main menu.
- The UObject header is packed (High Moon change), decoded and checked for all ~70k objects at the main menu:
  - +0x00 vtable; +0x04 Name: FName = name index << 14 | number (number n > 0 = suffix "_<n-1>");
  - +0x14 = (archetype index + 1) << 13 | class id; class = class table[+0x14 & 0x1FFF], table at exe+0x15465C4
    (static array in .data; entry 3 must be the class "Class", checked at startup);
  - +0x18: low 18 bits = own index + 1; +0x24 = (outer index + 1) << 4.
  - A second vtable sits at +0x10: native member functions take this = object + 0x10 (offsets below are from the
    GObjects pointer unless they say "this").
- GNames and GObjects are reallocated as they grow (the old buffer is freed): `engine.cpp` re-reads both headers
  (names on every lookup, objects every 50 ms). Reading a stale buffer gave garbage names.
- API in `common.h`: ObjCount / ObjAt / ObjClass / ObjOuter / ObjArchetype / ObjName / ObjPath / FindObject / IsA.

## Camera (found in gameplay, chapter I, 2026-11-03)

- Live camera: `L01_TheExodus_BASE_m.TheWorld.PersistentLevel.TnCamera_<n>` (class TnCamera; the main menu has its own
  TnCamera). No live TnPlayerController instance (the player controller is some other class - not found yet).
- Camera object layout (from the GObjects pointer): actor Location +0xE4; CameraCache: TimeStamp +0x31C, POV +0x320
  (Location 3 floats, Rotation pitch/yaw/roll ints at +0x32C, FOV +0x338); ViewTarget (FTViewTarget) at +0x33C with
  its POV at +0x344 (FOV +0x35C). TWFC had CameraCache.POV at +0x300.
- `exe+0x28CEA0` FillCameraCache(const FTPOV&): __thiscall (this = camera + 0x10), ret 4 - the only writer of
  CameraCache.POV (watchpoint).
- `exe+0x912ED0` ACamera::UpdateCamera(float DeltaTime) (this = camera + 0x10, ret 4): calls the virtual
  UpdateViewTarget(FTViewTarget& OutVT, float DeltaTime) = vtable(+0x10)[0x26C / 4], ret 8, then FillCameraCache.
  For TnCamera that entry is `exe+0x3BE780`. This is the equivalent of TWFC's UpdateViewTarget hook.

## Head tracking and stereo (`camera.cpp` + `vr.cpp`), stage 1

- `camera.cpp` hooks FillCameraCache (code bytes checked first): for a camera whose path contains `.PersistentLevel.`
  (not `UI_FrontEnd...`; the menu camera is transient, e.g. plain `TnCamera_458`) it asks `VRBeginGameFrame` for the
  next eye and puts the eye pose on top of the game's view: the game's yaw stays, head rotation / position (x200 UU/m)
  and the eye render FOV are applied ("head only", TWFC's classic mode). Third person camera for now.
- Alternate-eye (AFR) stereo: each game frame is one eye; the located eye frames queue up (max 4) and each Present
  takes the oldest one, so its image goes into that eye's swapchain; both eyes' latest images form a projection layer
  (one symmetric frustum covering both eyes at the back buffer's aspect). No game-camera frame for 250 ms (menus,
  loading) -> theater quad again.
- Verified on MockXR in chapter I: two different eye images with parallax, 60 fps, menu stays on the theater screen.

## VR controllers (`vr.cpp` -> `xinput_proxy.cpp`), stage 2

- OpenXR action set (TWFC-VR's: sticks, triggers, grips, A/B/X/Y, stick clicks, menu, hand poses, haptics) turned into
  an Xbox pad and merged into XInput user 0, which is reported connected from the start. Layout (comment above
  `kStickDeadzone` in `vr.cpp`): LS walk, RS X turn, RS flick up/down = game Y (next weapon), RT fire, LT fine aim /
  boost, A jump, X use/reload, B tap = RB (main ability), B held = weapon wheel (not ported), RS click = LB, VR Y = game
  B (in TFOC that is ChangeHandedness / interact / skip cutscene - reconsider), LS click = transform, menu short = Start,
  held 0.6 s = Back. Menus: plain pad, grips = bumpers. Pad rumble -> controller haptics.
- **Keyboard/mouse profile option.** The profile setting "Active controls" (TnProfileSettings PSI 78, 0 = keyboard)
  makes gameplay ignore the pad completely (menus still work: Scaleform reads the pad itself). TnPlayerInput builds
  `Bindings` (Engine.Input +6C, KeyBind {FName Name, FString Command, bits Control/Shift/Alt}, 0x14 bytes) from
  `KbdBindings` (+204) unless `PrefersGamepad` (+1C4 mask 4) is set, and rebuilds only when the option or the control
  mode changes. `camera.cpp` therefore sets PrefersGamepad / bUsingGamepad / _IsControllerConnected each camera frame
  and, when PrefersGamepad was clear, calls the game's own routines (`this` = TnPlayerInput + 0x10, prologue bytes
  checked): exe+5CCD40 `SetPrimaryControlMode(mode)` ((de)activates the pad or keyboard schemes in
  ActiveControlSchemes +1B4, {ModeType byte, SchemeID int, Active bit}) and exe+7D9A20 `RebuildBindings()` (defaults,
  minus keyboard keys (+1F4 list), plus PadBindings (+210), then each active scheme's edits; exe+68D510 does the
  Kbd/Pad pick). Logged as "pad bindings built". The profile is never written - normal play keeps the option.
  Found via `TnDebugManager.ApplyControlScheme` (native thunk at exe+80CD10 -> exe+4A3F0 -> exe+241E10).
- Verified on MockXR in L02a (Optimus): drive in vehicle form, turn, transform, fire (ammo 50 -> 46); B tap visibly
  changed the pose (ability effect not confirmed). Not tested on a real headset.
- Testing: `_vrmod\tools\vrpose.sh "<line>; <line>" <ms> [vrcmd cmds]` feeds the VR player's own controller input
  through MockXR (adds lines like `button_x 1`, `right_grip 1`, `button_b 1`, `left_trigger 1`,
  `right_stick_click 1`, `menu 1`, `left_stick 0 1`, `vel_right 0 0 -4` to the pose file for <ms>, then restores it).
  Unlike `vrcmd.sh "press X"` it goes through vr.cpp's VR->pad mapping, so it shows what a headset player can really
  do. Rule: test scenes (use prompts, stores, melee) with vrpose, not debug press.

## First person and controller aim (`camera.cpp`), stage 3

- Design (TWFC-VR's): eye = pawn location + 190 up + 30 forward along our own body yaw; the view = body yaw x head
  pose (positions x WorldScale 200). The right stick turns the body yaw (smooth 225 deg/s); the game no longer sees
  RX/RY in first person. The left stick is rotated by (head yaw - aim yaw) so walking follows the head (MoveByHead).
  The aim = the right controller's aim pose (body yaw x pose, roll 0), origin at the hand. `eyes <up> <fwd>` changes
  the eye offsets. First person is on when Camera.ViewTarget == Controller.Pawn (fields by PropOffset, logged).
- Where the view goes:
  - FillCameraCache (exe+28CEA0): the head POV goes into the camera cache (cam+0x320) - but that is not what draws.
  - SetLocationRotationFromPOV (exe+7E1530, this = PC+0x10, (const TPOV*), ret 4; delegate after UpdateCamera):
    copies the POV into PC.Location/Rotation (+E4/+F0). Hooked: the PC gets the **aim** -> pawn and weapons turn
    with the controller.
  - GetPlayerViewPoint (exe+3B04E0, PC vtable +2C4, this = PC+0x10, (FVector*, FRotator*), ret 8) returns
    PC.Location/Rotation, i.e. the aim. **The render asks it from script once per frame**, stack
    `+59CE3E <- +697168 <- +1DC2FC <- +3C5A32` (exe-relative return addresses, heuristic stack scan); that stack
    gets the head POV (`g_headStacks`, `headstack <slot> <ret> [<rva>...]` adds more). Weapons call it from script
    too (other stacks), so only the full stack is matched. Without this the image followed the aim.
  - Other callers (logged as "GetPlayerViewPoint callers" / "GetCameraViewPoint callers"): +376A6A (PC function
    exe+376A30 writes the result back into the PC, then vtable +550), +659843 (a rotation difference only),
    GetCameraViewPoint (exe+64F400, this = cam+0x10) from +1B10E5, +45189C, +1CA81, +2B4FC5. `vpsub <rva>` gives
    one GetCameraViewPoint caller the aim (debug).
- Verified on MockXR (L02a): the head turns the view, the aim (60 deg) turns the pawn without moving the view, the
  left stick walks where the head looks. Not on a headset. To do: hide the pawn's own head/body (a red glow at the
  bottom of the view), check that shots go along the aim, vehicles in first person (TWFC: third person in vehicles).
- The VR reticle sits on what the gun points at (TWFC-VR's way, 2026-11-05): `UpdateAimHit` traces the controller's
  ray from the hand (pull.cpp `WorldLineHit` = UWorld::SingleLineCheck, ~30 times a second, 15000 units = 75 m); the
  reticle quad (vr.cpp BuildReticle) goes to that distance, 0.4..75 m, ReticleDistance only while no trace is fresh.
  "camera: aim hits N m away" is logged on big changes. MockXR (L01): floor 2.1 m, ceiling 22.2 m. `World()` sets
  g_exe itself - the trace runs before InitOffsets (it crashed at exe+0 = 0005C7B0 once).
- Test run: `tools\run_test.ps1 -NoContinue`, ~75 s, then `wait 1 / press UP 200 / wait 800 / press A 300` into
  `tfocvr_cmd.txt` (Continue on the title menu; the plain Continue press of the script is unreliable). Never pick the
  "delete checkpoint" item. Saves are backed up to `_vrmod\backup\saves_*` by the script - compare after the run.

## Own body in first person (`body.cpp`), stage 3b

- Transparency: the game fades the pawn when the camera is close. Fix = `TransGame.TnDebugManager.
  DisablePawnTransparency` (+0xD4, mask 8) on the live (non-Default) TnDebugManager instance, set while first person
  is active (`CameraFirstPersonPawn()`), cleared otherwise. Log: "body: own body solid (pawn transparency off)".
  Verified on MockXR (the body is opaque). Did NOT help: TnCamera.PawnFadeStartDistance (+4FC), HmCameraStrategy.
  PlayerFadeStartDistance (+1B0), PrimitiveComponent.SemiTransparentRenderingOpacity (+128, stays 1.0).
- Forms: TnPawn._RobotForm +59C, _CurrentForm +5A0, _AltForm +5A4. Each form has its own SkeletalMeshComponent
  (Outer = the form). Pawn.Mesh (+3E8) is the TRUCK form's (`TR_OptimusPrime_VEH_p.VH_Optimus_SKEL`, 88 bones
  C_BodyRobo*/wheels). The robot form's is the shared robot skeleton `TR_Skeletons_p.RB_Iconic_SKEL` (208 bones, a
  SkeletalMeshSkeleton, same bone names as TWFC: C_Spine04_Head_XB = 13, C_Spine00_Hips_XB, L/R_Arm0x_*, ...). The
  visible robot is TnMeshPart child components (RB_OptimusPrime_CHARSKEL_Head / Chest / ArmUp/Lo L/R / Legs / Cap)
  that take the parent's pose (their own SpaceBases are empty). The L02a checkpoint starts in TRUCK form (press LS
  to transform); only the current form's mesh is composed - the other one keeps a static bind pose.
- SkeletalMeshComponent: SkeletalMesh +208, SpaceBases +268, LocalAtoms +274, RequiredBones +28C/+290. FBoneAtom =
  0x20 bytes (quat xyzw, pos xyz, scale +0x1C), component space after ComposeSpaceBases.
- Bones: SkeletalMesh.RefSkeletonIndex +0x68, RefSkeletonBoneCount +0x6C; table `*(exe+0x1601A60) + idx*0x20 + 8`
  = TArray<FMeshBone> (getter exe+4A1D60). FMeshBone = 0x30: quat +0, pos +0x10, FName +0x20, parent +0x28,
  children +0x2C.
- ComposeSpaceBases = exe+5C9080 (__thiscall comp, one float arg, ret 4; prologue `6A FF 68 imm32 64 A1 00 00 00 00
  50 83 EC 28`), hooked; atom multiply exe+4BEE40, skeletal controls exe+783A30. After the original, for the robot
  form's component (found by the body thread every 100 ms): the head bone and all its children collapse onto it
  (scale x0.01). Verified on MockXR: no head in the view; looking down shows arms, legs, shield. Torso / IK / slim
  limbs (TWFC ik.cpp) not ported yet. In truck form the cab's hood is in the view (TWFC: third person in vehicles).
- Debug: `skel`, `bones <SkeletalMesh> <off> <stride>`, `reftable <idx> <count>`, `refs <addr|pawn> [bytes hex]
  [depth]` (objects an object points to), `composelog` (components composed in 2 s). Also worth a look:
  `CAM_Strategies_p.FirstPerson_STRATEGY` (HmCameraStrategy) exists in the game.

- The gun (2026-11-05): HmWeapon._WeaponMeshes (+2B4) -> TnWeaponMesh.AnimatedMesh (+74, an HmAnimatedMesh, a
  wrapper) -> HmAnimatedMesh.Mesh (+30) = the SkeletalMeshComponent (e.g. WEP_HeavyPistol_p.SkelMesh.RB_HeavyPistolR_SKEL,
  an R and an L one), UseParentAnimComponent -> the robot's component: the gun has the whole robot skeleton and is
  skinned to the arm's cloud pieces, `<side>_CloudA/B_ElbowRobo01..19_XT` (R: bones 119-156, under the elbow 108) -
  NOT to the weapon bone R_Weapon01_Wpn_XW (118). (`hidebones 118 118` leaves the pistol, `hidebones 119 156` makes
  it vanish.) So ArmSize (the forearm) used to resize the gun and the solved forearm carried it. Now (ArmsIK:
  TakeGunPieces / PlaceGunPieces) the gun side's cloud bones keep the game's pose relative to the weapon bone, which
  goes on the controller, at WeaponScale / component scale about it (WeaponScale = the gun's size in the world, as in
  TWFC-VR); SizeLimbs skips them; the gun components' own Scale is left alone (it scaled about the component origin,
  moving the gun) except the put-away 0.001. The gun's back end reaches back along the forearm (TFOC's arm guns).
  `gunskel <weapon>` logs the gun's components and skeleton. The shoulder pads (`*ClavRobo*`, `*PadRobo*`: children
  of the clavicle, 85-97 left / 163-175 right) were a big red block at the left edge of the view; they now hide with
  the torso (ShowBody < 2). Turning them half as far as the upper arm (TWFC-VR's g_padFrame) was tried: they sit above
  the shoulder joint, so the turn swung them further in front when the arm went down. The `*_Cloud*_ShoulderRobo`
  shell (children of the upper arm) stays and follows the arm. `hidebones <lo> <hi>` finds such parts.
- Chapter II with the pistol from the title: `vrstart.sh --no-load`, then `vrch2.sh` (twice if the first call times
  out). The chapter select ignores presses for a few seconds after it opens (an early RIGHT loads chapter I).

## Debug commands (`_vrmod\src\debug.cpp`)

Write lines into `BinariesVR	focvr_cmd.txt` (read every 200 ms, `#` = comment): `press <A|B|X|Y|...> <ms>`,
`stick <L|R...> <x> <y> <ms>`, `pad ...`, `wait <ms>`, `release`, `watch|watchrw <addr|exe+rva>`, `watchseq[w]`,
`unwatch`, `dump <addr> <bytes>`, `objs <Class> [max]`, `find <name|path>`, `countexec <exe+rva>`, `countlog`,
`poke <addr> <hex>` / `setbits <addr> <hex>`, `members <Pkg.Class[.Struct]>` (properties with offsets, size, bool
masks; functions), `grep <text> [max]` (objects whose path contains a text). Make the first line `wait 1`: the first
line of a new batch is sometimes lost. FName values (dword: name index = value >> 14) decode with `tfocvr_names.txt`.
Property objects: +0x30 packs ArrayDim (bits 0-9), ElementSize (10-19), Offset (20-31); bool mask +0x40. UFunction
+0x68 = native function pointer.
Results go to `tfocvr.log` (watchpoints log exe-relative stacks). The debug pad is merged into XInput user 0.

Testing without pictures (2026-11-05): `state` (place, yaw, health, view, weapon, the objectives Kismet has set: text
ids such as `L01_Exodus_OBJ03`), `near <m> [filter|*filter] [max]` (actors by distance and bearing, + = right; `*` =
static ones too), `markers`, `tp x y z` / `step <m> [m right]` / `goto <actor> [m short]` (put on the floor under the
target, faces it) / `face <actor|x y|<deg>d>`, `kismet 1` (logs each Kismet op that runs: `kismet: <class> <name> in
<sequence> ran (n) //comment "strings"`, ambience ops quiet, muted after 5). Scripts in `_vrmod\tools`:
`vrstart.sh` (saves backup, game off screen, Campaign > Continue, returns in first person), `vrcmd.sh "cmd; cmd"
[timeout] [all]` (runs and prints the new log lines), `vrstop.sh` (kills the test PID, restores the first run's saves
and diffs them, clears the MockXR dumps). `goto` far away can find no floor (area not streamed in): go via a marker.
In the game X = interact (the fuse into the fuse box). Coalesced.RUS is packed: objective texts are not readable.
`_vrmod\tools\snap.sh <out.png> [size]` waits for the next MockXR eye dump and
converts it; the output path must be Windows-style, e.g. `C:/tmp_vr/x.png`.

Interact prompts (e.g. the Teletraan store TnInteractStore) need the player in front of the object, facing it:
conditions WithinDistance 500, WithinAngle 45, AngleToUser with AngleFromLocationOffset (500 0 0) and
AcceptableAngle (-1, -0.5), DesiredLocationOffset (-700 0 0). Example: a store at 116864 -43520 2048 rotation 0 ->
`tp 116464 -43520 2251` and face +X; then `right_grip 1` (vrpose) opens it. A `goto` that leaves you at the side
won't open it.

Kismet probing (2026-11-05): `triggers <m> [filter]` (events that can still fire - Touch volumes, WalkToLocation,
checkpoints - by distance, with the ops they lead to: where to go next), `op <name|hex>` (an op's outputs, variables
and the ops leading to it), `ops <text> [max]` (by name / class / comment / remote event name), `opsof <actor>` (the
ops using an actor), `props <obj> [filter]` (all field values; takes an object name, e.g. TnPlayerPawn_10962, or a
hex address, not a class name; `Location` finds Actor.Location for pawns too, the
filter `Actor.Location` does not), `what <hex>`, `probe <hex> <nargs>`, `pos` (place, velocity, physics, what it
stands on), `binds` (the game's pad bindings). Judge whether a Kismet event fired by "triggered N" in the log, not
"ran" (an op's own activation count). Tools: `vraim.sh <actor> [fire ms]` (MockXR head + right hand pitch to
an actor, faces it, fires with RT taps - semi-automatic guns fire each tap too; `--reset` levels the pose),
`vrdrive.sh <x> <y> [near m] [steps]` (drives or walks
there in short pushes; when stuck it first tries a running jump - low cover - then backs up and tries 45 deg aside),
`vrfight.sh [m] [rounds] [fire ms]` (shoots the nearest living enemy - `near` filter "AiPawn", team 1 - round after
round until none is left; `CLOSE=<m>` walks closer first for a target farther than that). `triggers` prints a volume's brush bounds centre (BrushComponent + Bounds), not its pivot:
pivots can sit tens of metres away. Over cover: `stick LY 1 300; press A 30; stick LY 1 1200`. In the game Y swaps
the weapon (a close enemy can stand inside the rocket launcher's safety range). The "mission failed" menu: UP / DOWN
pick, A confirms ("Начать с последнего сохранения" = restart at the checkpoint; never "delete checkpoint"; LEFT /
RIGHT on the difficulty line change it). MockXR writes eye dumps only every ~900 frames: wait for a new file.
Hitches of ~220 ms every ~7.7 s (~57 ms while a store is open) are MockXR writing those BMP eye dumps, a test
artifact, not a mod bug.

The game's pad bindings (`binds`): RB Ability0, LB Ability1, B ChangeHandedness/InteractCommand1/SkipMatinee, X
interact/assassinate/pickup/reload, Y NextWeapon, RS Melee, LS Transform, DPad left/right = offensive/defensive
equipment, RT Fire, LT FineAim/Boost, Back Focus. In VR: right grip (or left grip away from the body) = use (X) in
robot form, and at a pickup pulls it; B tap = RB (main ability, sent on release), held 0.35 s = weapon wheel; Y =
the game's B; right stick click = LB; right stick up/down = previous/next weapon; a hand swing (vel_right) = melee
(RS); left grip at the body = grenade (d-pad left), at the head = defensive equipment. In menus/store the
controllers are a plain pad (grips = bumpers); B in the Teletraan store closes it. Tutorial prompts (TnSeqAct_DisplayMessage, CaptureCommand) wait for that game command: "SprintMelee"
wants Ability1 (LB = VR right stick click), "Nitro" Ability0 (RB = B tap), "VehicleJump" A. Teams: TnHtnAiPawn
CachedTeamNum 1 = enemy, 0 = ally. Physics 1 walking, 2 falling, 7 interpolating (matinee), 10 rigid body (vehicle).

Chapter I replay in MockXR (the checkpoint before the fuse box, about 35 s to the lift top): `wait 2000; goto
TnInteractFuseBox_557 3; tp 2048 40780 6950; face TnInteractFuseBox_557; wait 1500; press X 1200; wait 13000; goto
TnStaticDestructibleActor_2064 2; face TnStaticDestructibleActor_2064; press RS 200; wait 2500; goto
TnStaticDestructibleActor_12041 2; face TnStaticDestructibleActor_12041; press RS 200; wait 400; tp 2160 44544 7100;
wait 500; tp 2056 45150 7100; wait 26000`. Pitfall: never teleport past Touch volumes - TriggerVolume_5473 opens the
lift's top hatch (StreamLift -> OpenElevatorTopHatch); skipped, the player falls down the shaft. (tp *into* a touch
volume fires it - useful to trigger one on purpose.) Then: `face 2048
48377; stick LY 1 5000` (WalkToLocation scene), enemies with vraim.sh, `goto TnWalkToLocationActor_14820 3`, `press LB
200` / `press RS 200` (prompts), `press LS 200` (transform, OBJ06), `press A 200` (the ChangeSettingsTutorial dialog;
the vehicle stays in cinematic mode until it is answered), drive `stick LY 1 3000`, boost `pad 0 1 0 0 1 0 2500`.
In vehicle form the vehicle steers towards the right controller's aim: MockXR needs `right_aim_pose 0.2 -0.3 -0.3 0 0
0` (straight ahead) or it veers into walls. Vehicle shots break the barriers (HmDestructibleSpawnedChunk appear).
Chapter I played to its end in MockXR (2026-11-05), no hang: the Bunker (OBJ07) - the way on is west to x -3300
along the corridor, then north; the real TriggerVolume_763 (centre 479 141316) brings the allies; X at the weapon rack
marker (510 144014) gives the rocket launcher and OBJ08 (after a reload press it again); north over cover to
Checkpoint_5499 (505 172202) and the bridge fights; at about 369 191325 the Bumblebee crawl (the game's own camera,
"L01_TutorialText_BumblebeeCrawl", stick forward) ends the chapter and chapter II (L02a_DefendTheArk) loads in first
person.
MockXR dumps pile up (about 9 GB per hour): delete all but the newest set during long runs.

Chapter II route notes (2026-11-05, MockXR, loaded via chapter select): the gun courtyard objective is OBJ10 ->
OBJ11 - the enemies there must be killed before it advances.

## Window focus (`focus.cpp`, from TWFC)

UE3 ignores pad input while its window is not focused (off-screen tests, VR). The game window (class
LaunchUnrealUWindowsClient) is subclassed to swallow deactivation, GetForegroundWindow / GetActiveWindow / GetFocus
report it, and cross-thread SetWindowPos / ShowWindow / MoveWindow are made async (dgVoodoo deadlock fix).
Verified: menu navigation and gameplay by the debug pad with the window at x=-4000.

The desktop mouse is muted for the game (the player is in VR; whoever uses the desktop must not steer the menu):
DirectInput8 mouse devices return no data, GetCursorPos reports the window's top-left corner, SetCursorPos /
ClipCursor are dropped, WM_MOUSEMOVE and raw mouse input are swallowed. Without that, desktop mouse movement hovered
menu items and overrode the pad's selection.

Test runs: start with `TFOCVR_OFFSCREEN=1` too. The game window is then created off screen and kept there (every
WM_WINDOWPOSCHANGING is rewritten, plus a 100 ms check) - the game itself resizes it to the full monitor after the
intro, which `offscreen.ps1` alone does not survive. Activation messages are re-posted every 2 s, because a window
that never was the real foreground window got none from Windows.

The debug pad stays "connected" after the first script (idle when no command runs) and is plugged in 1.5 s before
the first command: the game looks for a newly connected pad only now and then and missed short presses.

## Coalesced.ini

Decrypt / encrypt with TWFC's `TOOLS\TFGames_Util_4.0.exe D|E <in> <out>` (decoded copy: `C:	mp_vr\coaloc_coalesced.txt`). Relevant: bSmoothFrameRate=TRUE,
MaxSmoothedFrameRate=30 (yet the game runs at 60), OneFrameThreadLag, MotionBlur / DepthOfField on, Fov 75,
TextureStreaming PoolSize. The file is shared with normal play: do not edit it in place; plan is to redirect the
game's read of it to a mod copy.

## Dumps

`BinariesVR\tfocvr_names.txt` and `tfocvr_objects.txt` are written at startup and after 60 s; creating
`BinariesVR\tfocvr_dump.txt` asks for a new dump. The objects dump lists index, address, vtable RVA, class and full path.

## OpenXR output (`_vrmod\src\vr.cpp`): theater screen (menus)

- Hooks IDXGISwapChain::Present / Present1 (dummy D3D11 swapchain + MinHook, from a worker thread); the session is
  created on the first Present with dgVoodoo's D3D11 device; the back buffer is blitted into an OpenXR swapchain and
  shown as a 3 m wide quad 2.5 m ahead (LOCAL space) while no gameplay camera runs. No controller input yet.
- While the session runs Present gets sync 0 and xrWaitFrame paces the frames; the game's own cap stays
  (MockXR run: 85-90 fps during the intro videos, 60 fps once the game's cap applied).
- `registry.cpp`: the game's read of `HKCU\Software\Activision\Transformers Fall of Cybertron\ScreenResolution` is
  answered with `Fullscreen:0` (size kept) and its writes of that value are dropped, so the registry never changes.
  Fullscreen made the window impossible to move off screen.
- Testing on MockXR: start the game with `XR_RUNTIME_JSON=C:\Games\Transformers - War for Cybertron\_vrmod\tools\mockxr\mockxr.json`
  and `TFOCVR_OFFSCREEN=1` in its environment (only that process); MockXR writes `mockxr_<frame>_quad.bmp` (or `_eye0/1.bmp` in stereo) every 450 frames or when
  `mockxr_dump.txt` is created next to it. Tested only on MockXR so far, never on a real headset.

## Pitfall: no __try memory probing

dgVoodoo installs a vectored exception handler; an access violation in any thread (the engine scan probing bad
pointers with __try) went to it first once the D3D device existed and hung the game (render thread spinning in
USER32 via the Steam overlay). `engine.cpp` reads through ReadProcessMemory on its own process instead.

## VR settings menu and pulling from afar (2026-11-04)
- Menu + A in gameplay opens the settings panel (`SettingsOpen` .. `BuildSettings` in `vr.cpp`, a 5th quad layer).
  Changes go to `tfocvr.ini` at once; `ConfigReloadIfChanged` (called from `UpdateInput` every 0.5 s) applies them,
  keeping the startup-only values (render size, VR mode, threading). Debug: `settings 1|0`.
- Pulling from afar (TWFC-VR's `pull.cpp`) is not ported. TFOC has no world pickups in the tested checkpoint: only
  `TnDroppedPickupWeapon` (enemies' weapons) and `TnAmmoCratePickup(Factory)` exist as classes, with no instances
  there. A port needs `UWorld::FarMoveActor` (or ProcessEvent + `Actor.SetLocation`) found in this exe and a
  checkpoint with enemies or ammo crates to test it.

## The bug list after the other agent (2026-11-04, MockXR-tested in chapter II)
- Tests: chapter II (L02a_DefendTheArk). Title -> A -> Campaign (A) -> RIGHT (II) -> A -> the "erases the last
  checkpoint" warning (A, saves backed up first and restored after). In the level: walk forward-left (left stick
  -0.25 1, ~8 s) up to the HeavyPistol; a cutscene, then grip (right_grip) takes it, another short scene, free play.
- The gun on the controller (`body.cpp` ArmsIK): the hold (weapon bone in the hand's frame) is taken only while the
  bone is in the palm (< 40 units from the wrist; during the pickup it was 130 away). The aim map: TFOC's weapon bones
  are ~45 degrees off the barrel, so whole-axis snapping can pick the wrong axis; the first fine aim (LT) takes the
  exact map and writes it to `BinariesVR\tfocvr_guns.txt` per weapon class (later sessions start with it). A hip map
  from a poor pose is re-taken when a better pose comes. Seen: the gun drawn in the right hand, barrel forward, before
  and after LT. During LT the gun turned up ~20 degrees (fixed 2026-11-08: the game animates the weapon mesh on LT and the gun was rebuilt on its live pose; the shape is frozen now - see the update at the top).
- Sizes: every *_XB segment's pieces (the *_XT armour) shrink about the segment's middle - not seen in the headset yet.
- Melee: the right hand swings too when it holds no gun (the wheel's empty hand, or a left-handed gun) - not tested.
- Pulling: TFOC's pickups are not PickupFactory/DroppedPickup classes ("pull 1" found 0 in L02a) - to find.
- Two-handed hold (`vr.cpp` GunPoseApply / LeftAtForegrip, TWFC-VR's): a new left grip squeeze within TwoHandRadius
  of TwoHandReach in front of the right controller holds the gun with both hands while squeezed (> 0.35): the right
  aim and grip turn about the grip so the barrel points at the left hand (Gunstock=2: the right hand's sideways shake
  damped). The left grip then gives no equipment / use / pull, the left hand no punch. WeaponSmoothing filters the
  gun's turn always (robot form, gun in hand). MockXR chapter II: 25.9 deg turn toward the left hand, as computed;
  released on let go. Not done from TWFC: the per-weapon foregrip point and the sight-at-eye pull (Gunstock=1 came later - see the 2026-11-08 update).

## Grenades in the hand (`grenades.cpp`, TWFC's GrenadeGrab, simplified)

- GrenadeGrab=1: the left grip squeezed at the body presses the game's offensive equipment (d-pad left) and catches
  the first new projectile the pawn instigates within 1.5 s (class name with Grenade/Mine/Flash/Emp/Bomb/Equip, not
  Launcher) into the left hand (moved there each frame, velocity 0, mesh scaled to GrenadeScale). LT arms it; let go
  armed = thrown with the hand's velocity x GrenadeThrowScale along a gravity arc (GrenadeGravity) until it hits
  something, then the game's physics; let go unarmed = parked far below as a spare for the next grab.
- Offsets by reflection (log: "grenades: Velocity +0xFC, Instigator +0xA0, ..."). pull.cpp exports ActorPos /
  ActorMoveTo / WorldLineClear / HandWorldPose / ForEachActor for it.
- Tested on MockXR in chapter II: the grab and release run without errors, but Optimus has no equipment there
  (d-pad left does nothing; "grenades: the game threw none"). TFOC's equipment projectile class names are still
  unknown - check the "grenades: new projectile <class>" log once equipment is bought at Teletraan. Not ported: the
  belt model (a grenade shown at the belt).

## Scope lens: removed (superseded 2026-11-16)

- The lens over a sniper gun (TWFC-VR's Scope / ScopeWeapons) was ported and then removed (2026-11-04): the user did
  not want it then (it was off in the old mod). Superseded: the user's wish list of 2026-11-15 asks for it, only under
  LT - see "The sniper's lens" (2026-11-16).

## Subtitles on the HUD panel (2026-11-05)

- The subtitles (and chapter titles) are not GFx: the engine canvas draws them into the eye image. Each eye's frame has
  three canvas flushes (the canvas's render target set, exe+10B0E0, called from exe+3DC4BB before the HUD, exe+169E2A
  right after it, exe+405E29 last). The one from exe+169E2A holds the subtitles; hud.cpp redirects its frame-target
  bind to a layer of its own (hud.cpp layer 2, return address rva 0x169E2F). No fade was seen in it (chapter II load
  and scenes, MockXR); fades and the letterbox stay in the eyes.
- They were tiny in the headset (one line ~8 px of the 2392 px layer, the user's video 2026-11-05). vr.cpp CopyHud
  draws the subtitles' layer over the panel scaled by [HUD] SubtitleScale (default 2) about (0.5, 0.93) of the
  panel: the line (0.895) rises to ~0.86, between the button hints (0.78) and the bars. A long line would leave the
  panel, so its width is measured on the GPU (PSExtent: 256 columns, read back 2 pairs later) and the scale drops to
  what fits (0.97 of the width). The game's own wrap width was not found: this engine has no GetSubtitleRegion event,
  and the SubtitleManager (GEngine+0x564) is not read each frame with no subtitle showing.
- Debug: `rttrace <n>` logs the next n SetRenderTarget calls with their callers; `hudwatch <n>` saves the panel, the
  reticle and the subtitles' layers every 30 pairs as BinariesVR\hud_w<k>.bmp, hud_r<k>.bmp, hud_s<k>.bmp;
  `hudsave` once as hud_panel.bmp, hud_reticle.bmp, hud_subs.bmp.

## The reticle layer: only the crosshair (2026-11-05)

- The button hints ("Hold X to pick up ...") showed twice in the headset, once tilted: the reticle pass (gfx.cpp
  kHudReticle, drawn on a quad along the right controller's ray) hid only the first 64 depths of hud_mc. hud_mc's
  children (`gfxkids _root.hud_mc 400`): instance21 (1), modalHudManager_mc (3), scopeManager_mc (5), topLeft_mc (7),
  bottomLeft_mc (13), topRight_mc (27), bottomRight_mc (43), midCenter_mc (61), topCenter_mc (81), midLeft_mc (103),
  midRight_mc (105), bottomCenter_mc (107: the hints), lowGlowBottomRight_mc (121), lowGlowBottomLeft_mc (123),
  instance22 (125). The reticle pass now hides all but midCenter_mc's crosshair.


## Round 10: Bruticus Full VR Physicality, Native Weapon Transform Animations, Half-Life: Alyx Physical Wall Hands & Map Physics Props (2026-11-22)

- **Direct Native `EngineTakeDamage` (engine.cpp, pull.cpp)**:
  - Verified TFOC's nativized UnrealScript `AActor::TakeDamage` vtable slot `+0x14C` on `VfTranslatedScriptObject` (`UObject+0x10`) and `HmDestructibleComponent::ApplyDamage` (`exe+0x442C20`), which matches `FTraceHitInfo.HitComponent` (`+0x14`) against each piece's own `StaticMeshComponent`/`MeshComponent` (`0x7aace0`).
  - `EngineTakeDamage(...)` calls `vtable[+0x14C]` directly with `TransGame.TnDamageTypeBruticusMelee` and each affected piece's visible `MeshComponent`, triggering native shattering, debris chunk spawning (`HmDestructibleSpawnedChunk`), sparks, audio, and kill credits without invoking canned melee animations (`XboxTypeS_B`).
- **Bruticus Full VR Physicality (pull.cpp, vr.cpp, body.cpp)**:
  - **Physical contact hand smashing**: moving either hand into destructibles (bunkers, bridges, pillars, cover) or enemies calls `EngineTakeDamage` directly on contact — zero canned `B` melee animation. Verified visually in MockXR (`TnStaticDestructibleActor_10774`: `ReplicatedPieceStates 0 -> 1`, bunker obliterated into `HmDestructibleSpawnedChunk`).
  - **Vortex Rotor Shield on Left Trigger (`LT`)**: activates native `TnBlockController` (`LT`) + compensates `Heliblade_Shield_FX` scale + mounts a high-res 512x512 dual-sided 3D stereo spinning 4-blade helicopter rotor shield (`BuildBruticusRotorShield` in vr.cpp) on Bruticus's physical left forearm (`g_handsSwapped ? 1 : 0`, outer face `-X`), spinning at ~7 rev/s with glowing violet Energon cutting edges; continuously chops destructibles & enemies on contact via `EngineTakeDamage` (verified visually in MockXR: bunkers `D2`+`D3` sliced to `ReplicatedPieceStates = 1`).
  - **Dedicated under-foot Stomp-Kick (`R3` / `L3`)**: 3-phase under-foot leg stomp animation in `body.cpp` synced with `PullKickImpulse()` at impact — shatters destructibles (`ReplicatedPieceStates 0 -> 1`) and launches nearby enemies/debris underfoot with zero hand animation.
  - **Physical Grab & Throw**: grab running NPCs (`TnHtnAiPawn`), spawned debris chunks (`HmDestructibleSpawnedChunk`), and small/medium destructibles with Grip and hurl them; thrown objects track ballistics and call `EngineTakeDamage` on impact (verified live in MockXR).
  - **Right-hand 2 states**: custom fiery-orange VR flamethrower reticle (`CreateFlameReticle`), hidden on Empty Hand; 2-slot holo weapon wheel (`Flamethrower` <-> `Empty Hand`) with custom procedural vector icons (no Assault Rifle fallback).
- **Native Weapon-Switch & Empty-Hand Transform Animations (weapons.cpp, engine.cpp, body.cpp)**:
  - `EngineProcessEvent` (`UObject::ProcessEvent` at `exe+0x328C60`, `UFunction::ParmsSize` at `+0x5E`) drives `Engine.InventoryManager.SetCurrentWeapon` and `TransGame.TnInventoryManager.ForceNoWeapon` (`+0x20C/1`); `body.cpp` reads `TransGame.TnArmAttachmentManager._IsPlayingAnimation` (`+0x174/1`), letting the game's real 38-panel Cybertronian transformation animation play cleanly and deferring `FreezeGunShape` until completion (verified live on Swindle).
- **Half-Life: Alyx Physical Wall Hands + Universal Map Physics Props (camera.cpp, pull.cpp, body.cpp, vr.cpp)**:
  - `WorldWallSweep` (pull.cpp) combines swept-box + radius-padded zero-extent ray trace with `0x228BE` (`TRACE_ComplexCollision` without pawns) to hit both BSP/blocking volumes and per-poly `StaticMesh` walls while ignoring movable physics props (`KActor`, chunks, pickups) and Bruticus destructibles.
  - `WallStop` (camera.cpp) replaced with persistent 3-iteration 3D `MoveAndSlide` collider + natural gun-barrel normal deflection + Alyx contact/slide haptics + `CameraHandWallContact(hand, normalWorld, pressDepthM)`.
  - `ArmsIK` / `PoseFingers` (body.cpp) smoothly conforms free palms flat onto the wall normal and splays fingers proportionally to press depth (verified live & visually on Swindle's 45-deg hangar bulkhead: `N=(0.00,-0.71,0.71)`, palm flat & fingers splayed cleanly with zero clipping).
  - All characters in robot form can passively push small map physics props (`KActor`, `HmDestructibleSpawnedChunk`, `FracturedStaticMeshPart`, `DroppedPickup`, `TnThrowable`, `RB_`) with free hands (no button) and grab, lift, rotate in 3D, and throw them via Grip (`VRPhysPropGrip` / `PullHoldingProp`, suppressing `X` interact while holding).
  - OBJ06 lever pull verified intact (`0.00 -> 1.00`) and user `TransGame\SaveData` MD5 verified untouched.
