# Giants: Grimlock and Bruticus

## Scenes

| Giant | Map | Checkpoint | What is there |
|---|---|---|---|
| Grimlock (dino) | `L08b_GrimlockSmash_BASE_m` | `Checkpoint_6152` | Bug Royale: Insecticons (`VH_Swarmer_SKEL`) to grab, throw, stab |
| Bruticus | `L04c_FlyingFortress_BASE_m` | `Checkpoint_3023` | soldiers (`RB_NpcAi_SKEL`) and breakable debris chunks |

Load: `switchlevel <Map>; wait 45000` (timeout 70), then `checkpoint <tag>; wait 30000; god 1; near 40 AiPawn 5`
(timeout 60). Grimlock's right hand holds the sword: grab with the left hand, stab with the right.

## Units

Three scales meet here; mixing them is the usual reason a hand lands next to the enemy.
- `near` distances are 3D metres of uu / NS: NS = 200 (`[VR] WorldScale`) for Grimlock, 660 in Bruticus' level.
  `near`'s "up" uses the same NS. `goto <actor> <m>` uses the same metres.
- The camera's world scale WS (uu per real metre; log "camera: floor-matched VR scale N uu/m"): Grimlock 436,
  Bruticus 897. Pose-file metres x WS = uu in game. Grip logs measure in "ws" = this unit (one real metre).
- The eyes sit EF forward / EU up from the pawn (`state`: "the eyes F forward, R right, U up"): Grimlock 45 / 335,
  Bruticus 85 / 520 uu.

From a `near` row (m, bearing deg, up) to a hand pose aimed at the actor's location:
```
hd = sqrt((m*NS)^2 - (up*NS)^2)            # horizontal uu
x = sin(deg)*hd / WS                       # right
y = (up*NS - EU) / WS                      # up
z = -(cos(deg)*hd - EF) / WS               # forward is -z
```
Within reach: |(x,y,z)| < 1.7 and forward > 0.15 WS. An actor's location is near its feet / pelvis, not its chest:
a Swarmer's sits ~0.5 ws below the body, so aim from the grip log's axis (below), not from the location.

## Scripts (`$G/_vrmod/tools`)

Defaults are Bruticus (WS 897, EF 85, EU 520, NS 660). For Grimlock prefix `WS=436 EF=45 EU=335 NS=200`
(grabseek also `GOTO=1.4 DY=0.4`; Bruticus `GOTO=0.95`).

| Script | Does |
|---|---|
| `grabat.sh <hand> x y z [hold s]` | reach to a pose, close the grip, lift to the chest, hold, release. `HOLD_SHOT=C:/x.png` dumps mid-hold; `KEEP=1` keeps holding |
| `grabnear.sh <hand> [name] [hold]` | face the nearest living AiPawn (or name), grab at its location |
| `grabloop.sh <hand> <name> [tries]` | re-read `near` each try, step closer (GOTO m short) when out of reach |
| `grabseek.sh <hand> <name> [tries]` | as grabloop, and after a miss moves the hand by the log's bone axis - a player correcting the reach. `OX/OY/OZ` (m right / up / back) offset each try for air-grip tests |
| `grabthrow.sh <hand> [m/s]`, `grabdrop.sh <hand>` | grab in front, then throw with that speed / open the hand still |
| `stabnear.sh [action] [hold] [shot.png]` | Grimlock: face the nearest AiPawn, sword thrust at its height (blade forward: pitch PIT -80) |
| `thrust.sh [action] [hold] [m/s]`, `shotthrust.sh` | right-hand thrust along -z; action none / fling / pull / floor / wait6 after the hold |
| `swing.sh <m/s>` | right-hand slash across the chest (sword melee) |

## Reading the grip log

Every giant grip at an enemy logs (pull.cpp):
`pull: <hand> grip at enemy <addr>: box B ws, body surface D ws off at bone 'N' (axis F fwd R right U up from the
palm; fist .., core .., limb .., size ..; torso T ws from the palm) -> touch | miss (air) | miss (a limb far from the body)`
- D is the palm's distance to that bone's capsule surface; it grabs when D <= the fist (Grimlock 0.10, Bruticus 0.08).
- The axis is where that bone runs, from the palm, in the body's frame: move the hand by (R, U, -F) to touch it.
- A limb only counts with the torso within 0.55 ws (Bruticus 0.45) of the palm.
- "(walked into the fist)": a touch in the 200 ms after the grip press (the enemy or hand moved in) - a real touch.
- "grip closed on nothing" names the nearest enemy and where it was.
- Success: "pull: <Giant> grabbed <class> <addr> by its '<bone>' bone (was X ws from the hand, moves M ws into the
  fist)"; the victim plays `Grapple_Grab_Victim` -> `Grapple_Held_Loop`. A good grab moves 0.1-0.3 ws; a long move
  means it was taken from the air. "no grip bone ... held by its offset": the skeleton was unreadable.
- Sword: "pull: Grimlock sword thrust (along A, S m/s, hit H ws out) -> ... -> IMPALED | stab killed it | plain hit";
  the blade axis is logged once per mesh as "body: Grimlock sword bone axes in the controller frame: ...".

Debris chunks next to an enemy compete for a Bruticus grip (score: deeper into a body wins). A missed left grip
far from the body also sends pad X.
