# TimeSplitters 2 (USA): game-side hooks for a VR port

What the game does and where, for the engine-side VR layer (OpenXR, stereo,
controllers). Every address is in the USA `default.xbe`
(SHA-1 `3ec95fe3…`); "PAL" is not checked. Offsets inside the game's
structures (player +0x148 and so on) come from code that is the same in both
releases as far as anyone has seen, but were checked in USA only.

The prototype hooks are in `src/recomp_manual.c` (section "TimeSplitters 2:
VR research hooks") and attach in `config/us/overrides.inc`
(`k_ts2_vr` and the wrappers after it). Each one passes straight through
unless its `RECOMP_TS2_VR_*` switch is set, so with no switch nothing a frame
does changes (checked: a plain scripted story run with the hooks built in).

Names like `view_sway` are names given here, by what the function does.

## How it was found

- **Static:** the lifter's disassembly (`.pipeline/us/disasm/asm/text.asm`),
  read function by function from the camera (`camera_setup`, `sub_00032D90`)
  outwards.
- **Runs:** scripted runs (muted, background window, fresh save folder each
  time) with `RECOMP_TS2_VR_DUMP=<file>`, which appends player 1's record,
  its camera, its character and three globals pages every frame; an offline
  script diffed them against the input script's steps. Two scripts:
  - **Story, Siberia** (the usual script) plus stick steps after 112 s.
  - **Arcade Custom, Deathmatch, Mexican Mission, dual Luger pistols**, which
    has weapons and bots at once:
    `RECOMP_INPUT_SEQ=12000:start,16000:start,20000:start,24000:start,28000:a,32000:down,36000:a,40000:down,44000:a,48000:a,52000:a,56000:a,60000:a,64000:a,68000:a,72000:a`
    then the test steps (match starts about 66 s after the first pad read).
    About one run in three stalls somewhere in the front end; rerun.
- `RECOMP_TS2_VR_TRACE=1` prints what the hooks see (state changes, shots,
  weapon switches); `RECOMP_TS2_VR_SNAP=<prefix>` + `_SNAP_AT=<s,…>` dumps
  `.data`/`.bss` at given seconds into a level (how the pause flags were
  found); `RECOMP_TS2_VR_STRINGS=<file>` writes the game's strings.
- `RECOMP_WATCH_WRITE` was tried on the ammo fields and crashed the run on a
  memset across the watched page (heap records at `0x817A….`), so the fire
  path was found by reading the code from the hand records instead.

## The records

Globals (USA):

| Address | What |
| --- | --- |
| `[0x00497028]` | player records, `0xD3C` bytes each |
| `[0x004A46F0]` | number of local players |
| `[0x00497100]` | the player being updated (the frame loop `sub_000220A0` walks them; it is left on the last one) |
| `[0x004B2F60]` | the camera being worked on (= player+8 while that player is updated) |
| `[0x004B2F6C]` | camera records, `0xF84` bytes each; `[0x004B2F68]` how many |
| `[0x004B2F70]` | camera mode (below) |
| `[0x004AD818]` | game flags (below) |
| `[0x003488A4]` | float: game ticks this frame (1.0 at 60 fps, **0.0 while paused**) |
| `[0x0034889C]` | int: the same as a count (1, **0 while paused**); the fire code tests it |
| `[0x00497104]` | pitch limit, degrees (40 in story Siberia, 50 in an arcade match) |
| `[0x00497138]`, `[0x0049713C]` | yaw and pitch rate at full stick, degrees/s (160/80 story, 200/100 arcade) |
| `0x002C3468` | weapon table, `0x240` bytes per weapon id; +0x10 ammo type; +0x60 + mode × `0xB0` the fire modes (+8 pellets, +0x20 spread) |
| `0x002C9BE8` | weapon slot ("loadout") table, `0x24` × 42: +8 weapon in hand 0, +0xC weapon in hand 1 (−1 none) |
| `0x002CADA0` | the 42-entry order next/previous weapon cycles through |
| `[0x00335EA8 + 4 × [0x003864FC]]` | the loaded string table of the language in use; text id × 4 |
| text 2408 | "Xbox hard disk" (French "Disque dur Xbox", German "Festplatte", Italian "Disco rigido Xbox", the fifth table "Disco de memoria"): the storage's name, read only by sub_001C2530 (called from seven places in the front end's menus, 0x0009E69E to 0x0011DBD2); VR points every language's entry at "Quest Storage" (`ts2_vr_storage_name`) |

Player record (`0xD3C`):

| Offset | What |
| --- | --- |
| +0x000 | pad index (in System Link, the player's place in the session) |
| +0x004 | this console's player number: 0 for its first; -1 for a player on another console (System Link) |
| +0x008 | camera record |
| +0x00C | control flags (bit 8: normal first-person control) |
| +0x014 | → control settings (byte +2: bit 1 invert look, bit 8 look-spring) |
| +0x018 | action bindings, one game button mask per action (below) |
| +0x0F0 | feet position x, y, z (y is up) |
| +0x0FC | eye position (feet + 1.62 standing) |
| +0x108 | forward, unit: `(sin yaw·cos pitch, sin pitch, cos yaw·cos pitch)` with yaw/pitch including sway |
| +0x124 / +0x130 | up and the view's **left** (derived; measured facing yaw 180: forward (0,0,−1), up (0,1,0), +0x130 (−1,0,0), while right is forward × up = (+1,0,0)) |
| **+0x148** | **yaw, degrees, 0..360**; increasing turns left, forward = +z at 0 |
| **+0x14C** | **pitch, degrees, + looks up**, clamped to ±`[0x497104]` |
| +0x150 | look-spring state (0..2) |
| +0x158 | movement state (0 normal; 7, 8, 9, 0xE special: ladders, turrets, vehicles…) |
| +0x188 / +0x18C | yaw / pitch **sway** added on top each frame (bob, about ±0.6°) |
| +0x1BC | character (→ +0x124 "arms" record, below) |
| +0x1D4 / +0x528 | **hand 0 / hand 1**, `0x354` each (below) |
| +0x87C | room the eye is in |
| +0x884 | aim mode on |
| +0x88C / +0x890 | crosshair target, x/y in −1..1 of the view |
| +0x894 / +0x898 | crosshair, smoothed: what is drawn and shot through |
| +0x8A0 | auto-aim target |
| +0x8C0 / +0x8C4 | aim point valid / aim point (world), from the aim-mode trace |

Hand record (player+0x1D4 hand 0, +0x528 hand 1): +0x00 muzzle position
(world, used as the shot origin with an aim point); +0x34 animation state
(4 raising, 5 recoil, 6 lowering…); +0x44 model instance; +0x48 fire mode;
+0x4C trigger; **+0x54 = 1 on the frame it fired**; +0x98 muzzle flash timer;
+0xC4 the object shots leave from (its +0x58 is the world position);
+0xD0 shots since the last reload.

"Arms" record (character+0x124): **+0xC8 weapon slot wanted, +0xCC weapon
slot held**; +0xD0 / +0x408 **gun 0 / gun 1** (`0x338` each: +0x30 weapon id,
+0x34 + 4 × ammo type rounds in the clip, +0xA4 model instance, +0xDC shots
fired); +0x984 + 4 × slot slot owned; +0xA2C + 4 × ammo type ammo in reserve;
+0x10 armour (float, taken before health); +0xA9C the nearest AI path point
(sub_0012F6F0; **not** health, as this page once said); +0x1324 the
character's difficulty value (story: per type and difficulty, table
0x2A9C40 + type × 0x44, +0x30/+0x34/+0x38; lower is harder); +0x1390 an
enemy's aim error (added to its gun's spread, sub_000B1040); +0x1370 shots
fired in all; **+0x1394 aim direction** (unit, the way a shot goes without
an aim point); +0x13A0 a point along it. Health is the character's float
+0x19C, its most +0x1A0 (story player: 70 / 40 / 15 by difficulty).

Camera record (`0xF84`, `[0x4B2F60]`):

| Offset | What |
| --- | --- |
| +0x000..0x1FF | 8 matrices, double-buffered: pair n is `camera + (2n + [camera+0x200]) × 0x40` |
| +0x200 | buffer index, flips each frame |
| +0x204 | → projection (row-vector D3D: `[2][3] = −1`, `[3][2] = −near`, near 0.15, far 1000) |
| +0x208 | → **view** (world→view, rows: right, up, back in columns; translation in row 3) |
| +0x20C | → view × projection (what the culling and projections use) |
| +0x210 | → camera→world (rows right, up, −forward, eye) |
| +0x218 | camera sub-mode (0 first person) |
| +0x27C | **eye position** (copied from player+0xFC in first person) |
| +0x288 / +0x2F0 | last frame's eye and forward |
| +0x294 | room |
| +0x2E4 | **forward** (from player+0x108) |
| +0x304 | up |
| +0x268 | pixels a unit makes at distance 1: a constant / +0x324 × the screen's height, worked out by `camera_update` `sub_00035930` at 0x00036D90 after its `camera_setup`; sprites, glows and muzzle flashes are sized by it (read at 0x00133589-0x0013921D, 0x000AF5E3 and more) |
| +0x31C / +0x320 | tan(fovy/2), aspect × tan(fovy/2) (widescreen sets these, `ts2_camera_setup`); read only by the aim (0x001449E3-0x00144B9D), not by culling |
| +0x324 | field of view, degrees (60) |

**The VR camera and the sprites' size.** `camera_setup`
`sub_00032D90(…, aspect, fov)` builds the projection (+0x204, through
`sub_000E6A00`) from its arguments, and culling and the sprites' screen
positions go through view × projection (+0x20C). Widened to 170 degrees for
VR (so the eyes' edges are not culled) the projection is 20 times narrower in
scale (c60 0.066 for 1.299), but +0x268 still came from +0x324's 60 degrees:
the sprites were placed through the wide camera and sized for the normal one.
On a flat screen that is a wide view with large sprites; put back in the world
for each eye they were as large as rooms. `ts2_camera_update` scales +0x268
by tan(fov/2) / tan(wide/2) after a widened update.

Game buttons (the masks in the action bindings): RT 0x2, LT 0x1, A 0x40,
B 0x20, X 0x80, Y 0x10, black 0x8, white 0x4, d-pad up/down/left/right
0x1000/0x4000/0x8000/0x2000, start 0x800, back 0x100, left/right stick click
0x200/0x400 (tables at `0x348BD0`, `0x348C10`, built in `sub_001B9E80`, the
only caller of `XInputGetState`). Actions with the default bindings: 0 fire
(RT), 1 (LT; fires as well with the pistols), 2 A, 3 Y, 0x10/0x11 previous /
next weapon (d-pad left/right), 0x1E/0x1F move x/y, 0x20/0x21 look,
0x26/0x27 crosshair in aim mode. `sub_00140770(player, action)` reads any
action as −1..1.

Traced (USA, Arcade, `RECOMP_TS2_VR_TRACE` "action bindings"): 00=RT 01=LT
02=A 03=Y 04=right stick click 05=left stick click, 0E-11 and 1A-1D the
d-pad, 1E/1F and 24/25 the left stick, 20/21 and 26/27 the right. X and B are
bound to nothing. **Y reloads**: pressed with two Lugers partly fired, hand
1's shots since reload went to 0 and the reserve from 46 to 39, half a second
later; A did nothing visible there.

## 1. View angles — verified

- **Yaw** player+0x148, **pitch** +0x14C, degrees. Forward and the camera
  follow them in the same frame. *Verified:* story run, right stick right
  1 s took yaw 61 → 261 (−160°/s, = `[0x497138]`); up held pitch at −40
  (`[0x497104]`); forward and camera+0x2E4 matched
  `(sin yaw cos p, sin p, cos yaw cos p)` to three decimals.
- **Stick to view:** `stick_look` `sub_00148A60(look, move, out)`, called
  from the player update `sub_001463D0`. Look x/y after a dead zone:
  `yaw += [0x497138] × player+0x8A8 × fov/60 × x × dt/60`, likewise pitch with
  `[0x49713C]`; yaw wrapped to 0..360, pitch clamped to ±`[0x497104]`.
  The sticks come from `read_sticks` `sub_00148160(look_out, move_out)`.
- **Look-spring:** in `stick_look`, when player+0x150 is 2 and the settings
  byte has bit 8, pitch decays toward 0 (seen: walking forward brought pitch
  40 → 0.5 in a second). **Sway:** `view_sway` `sub_00140E10` sets
  +0x188/+0x18C, which the update adds before building forward.
- **Where to write:** straight after `view_sway` returns. The player update
  then builds forward from yaw/pitch (+ sway), and everything (camera,
  culling, aim) is derived from that. Writing there also skips the pitch
  clamp. *Prototype, verified:* `RECOMP_TS2_VR_VIEW=sweep` swings yaw ±30°
  and pitch ±20° every frame; in the dump yaw and pitch followed the
  formula, camera+0x2E4 followed them, and a right-stick step had no effect.

```c
/* view_sway: write the tracked view after the game's sway (recomp_manual.c) */
static void ts2_vr_view_sway(void (*view_sway)(void))
{
    uint32_t player = TS2_MEM32(0x00497100);   /* k_ts2_vr.current */
    view_sway();
    if (vr_active && player == player_1)
        ts2_vr_set_view(player, body_yaw + hmd_yaw, hmd_pitch); /* zeroes sway */
}
/* read_sticks: no stick look while the head drives the view */
static void ts2_vr_sticks(void (*read_sticks)(void))
{
    uint32_t look = TS2_MEM32(g_esp + 4);
    read_sticks();
    if (vr_active) { TS2_MEMF(look) = 0; TS2_MEMF(look + 4) = 0; }
}
```

Snap or smooth turning is then the VR layer's own `body_yaw`. Roll and the
head's position are not part of the game's view; for those see 2. Pitch
beyond ±90° would flip the up vector (the right vector is forward × world
up), so clamp to ±89°.

## 2. Position, eye, scale, view matrix — verified

- Feet player+0xF0, eye player+0xFC (y up). The eye stood 1.62 above the
  feet in both the story and arcade runs, and walking moved 5.6 units a
  second: **1 game unit ≈ 1 metre**. Cutscene keyframes are stored in
  centimetres and scaled by 0.01 (`sub_00034520`), which agrees.
- **Walking** (read from the code): in the normal movement state
  (+0x158 = 0) the player update calls the walk step
  `sub_00144EB0(out, ?, side, side_dir, fwd_dir, forward)`, returning to
  `0x00147047`. The caller hands the stick's step already in world units:
  forward = stance speed (+0xC0 + 4 × [+0x15C]) × `[0x21BC64]` × stick ×
  ticks, side the same from a sideways table (`0x227F30`..`0x227F48`);
  fwd_dir → (sin yaw, cos yaw), side_dir → its right (−cos yaw, sin yaw),
  level (x, z) pairs. The step scales (side, forward) down to the stance's
  speed for the frame, sets out = feet + forward × fwd_dir + side ×
  side_dir (+ the player's push, +0x13C), and moves the feet there through
  the level's walls (`sub_00121710`, `sub_00121220`). VR adds the head's
  step across the room to (side, forward): `ts2_vr_walk`.
- **View matrix** is built in the camera update `sub_00035930` near its end
  (`0x00036D47`): a look-at `sub_000E67F0(camera+0x208, eye +0x27C, target,
  up +0x304)`, then +0x20C = view × projection (`sub_000E6AA0`) and +0x210 =
  inverse (`sub_000E6E60`). Layout above; matrices are row-vector (D3D)
  4×4 floats, translation in row 3. Checked against the dump: the
  camera→world rows were right `(−cos yaw, 0, sin yaw)`, up, −forward and the
  eye exactly.
- **Proposed hook** for the renderer: wrap `sub_00035930` and, when it
  returns in first person (camera mode 0, sub-mode 0), recompute the three
  matrices of the current buffer from the HMD pose (eye + head offset ×
  1 unit/m, full orientation with roll); the game's culling keeps using
  +0x27C/+0x2E4 and +0x31C/+0x320 (widen those for the eye's FOV the way
  `ts2_camera_setup` does). The shaders get these as c64–c67 (model-view)
  and c60 (projection), which is where stereo can also be done per eye.
  Not prototyped.

## 3. Aim and shooting — verified (normal mode); aim mode not reached

- `aim_update` `sub_00144890` (once a frame, player update): picks the
  crosshair — the auto-aim target projected through the view
  (`sub_001444B0` finds it, +0x8A0), or in normal play the look stick × 0.33,
  or in aim mode the crosshair the stick moves (`sub_00141260`) — smooths it
  into +0x894/+0x898, then
  **aim direction** arms+0x1394 = forward + x·tan(fovx/2)·right +
  y·tan(fovy/2)·up. In aim mode it then traces that ray from the eye
  (`sub_00020160`, the level ray cast) into +0x8C4 with +0x8C0 = hit.
- `fire` `sub_000B0670`: per pellet, the direction is
  normalize(aim point − muzzle) + spread when +0x8C0 is set, otherwise
  arms+0x1394 + spread (spread from the fire mode +0x20, times right/up);
  then `spawn_shot` `sub_000AC650(hand+0xC4, gun, …, &dir, …, arms, pellet)`
  sends it from the hand object's position (+0x58).
- **Auto-aim** is `sub_001444B0` (also used without player+0xC bit 8); to
  turn it off for VR, overwrite the result as below, or wrap `sub_001444B0`
  to return 0.
- **Override, prototyped and verified:** after `aim_update`, write the
  controller direction into arms+0x1394 and clear +0x8C0.
  `RECOMP_TS2_VR_AIM=20` sent every shot 20.0° to the right of the view
  (trace: view `(0.003, 0.340, −0.940)`, shot `(0.329, 0.343, −0.881)`).
  With dual guns, set it per hand inside `fire` (eax = the hand) instead:
  both hands share arms+0x1394.
- The **origin** stays the game's gun muzzle (hand+0xC4's +0x58), not the
  controller. To shoot from the controller, also write that object's +0x58
  (untested), or set an aim point (+0x8C0 = 1, +0x8C4 = where the
  controller ray hits) so the game's muzzle aims at it.
- Crosshair on screen: +0x894/+0x898 (−1..1). The game draws no crosshair
  in normal play: draw_crosshair sub_000C83B0 (called by the in-level draw
  at 0x000DE8A3 in first person) draws the aim mode's reticle at site
  `0x000C87EC` while +0x884 is set (its picture by the weapon's HUD type),
  and weapon 14's lock-on reticle at `0x000C89C6` (both not drawn in VR,
  `k_ts2_vr_reticle`). (`0x000BC2AC` draws text
  and `0x00058610` a room's sprites: earlier taken for the crosshair.)
- **Aim mode, found later**: sub_00140B00, called by the player update at
  0x001468FC, driven by action 4 (R3): player+0xC bit 2 on, bit 4 zoomed,
  bit 0x10 kept while unarmed; taken unarmed only in state 8 (a camera
  view). The update writes +0x884 from bit 2 at 0x00146A40. Turned off at
  0x00140C8E: the camera's +0x32C and +0x324 from +0x328, +0x328 = 60.
  The HUD mode (player+0xD24, sub_00142210): state 9 0xA, state 8 9, state
  7 (the mounted gun) 8, else the weapon's HUD type (4 and 6 become 5 and
  7 when zoomed).
- **The boss's bar**: the in-level HUD draws it in Story for
  [player+0x924], by its type: sub_000C8F00 (name, panel, 20 segments from
  its +0x218 record, top right) and, for the helicopter (0x1C9,
  ob/dam/apache.xbr), sub_000C5AC0. The helicopter's update (sub_0001A580)
  sets the pointer as the fight starts (not on Easy; every player in its
  box), and clears it when it is destroyed.
- **Aim mode** was not entered in any run: LT fires (with the pistols, LT
  fired the gun too), and no binding with the default settings reached
  player+0x884. The code above reads it; what turns it on is the next thing
  to find (`sub_001463D0` near `0x00146A44` sets +0x884).

## 4. Fire event — verified

`fire` `sub_000B0670`, one call per shot per hand: **eax = the hand**
(player+0x1D4 hand 0, +0x528 hand 1), **[esp+4] = the gun** (arms+0xD0 /
+0x408; its +0x30 is the weapon id). It sets hand+0x54 = 1. Callers:
`sub_000B35C0`, `sub_000B3E10` (the hand's animation reaching the fire
frame). *Verified:* `RECOMP_TS2_VR_TRACE=1`, dual Lugers, RT held: shots
alternated hand 1, hand 0 every 0.28 s, weapon 2; with one Luger only
hand 1, every 0.58 s; reloads took 7 from the reserve (arms+0xA30).
Bots fire through the same function, so filter by player 1's hand addresses.
The hook (`ts2_vr_fire`) is where haptics and recoil go:

```c
static void ts2_vr_fire(void (*fire)(void))
{
    uint32_t hand = g_eax, gun = TS2_MEM32(g_esp + 4);
    fire();
    if (hand == player_1 + 0x1D4 || hand == player_1 + 0x528)
        /* the hand's rumble, just set from the fire mode's +0x6C (section 9) */
        shot_pulse(hand == player_1 + 0x1D4 ? LEFT : RIGHT, TS2_MEMF(hand + 0xD4));
}
```

Hand 1 holds the single weapon; hand 0 is the second gun of a pair, so hand
1 is the right hand and hand 0 the left.

**Which gun of a pair fires (read from the code, USA).** There is
no trigger per hand. `player_weapons` `sub_000B72F0` runs `hand_update`
`sub_000B6450(hand, number)` for hand 1 (+0x528, 1) and then hand 0
(+0x1D4, 0) each frame. Both read the same fire actions, action 0
(player+0x18, RT) and action 1 (+0x1C, LT), through two pad queries that
take the pad (player+0) and return a game button mask: **held**
`sub_000DA2D0` and **newly pressed** `sub_000DA280` (current & ~previous).
A hand fires (`sub_000B63E0`, which starts the firing animation through
`sub_000B35C0`) only when a turn value equals its number (0x000B6C9A,
0x000B6D03, 0x000B6D69, 0x000B6DE6). The turn is 1 unless, with hand 0
holding a gun (player+0x208, hand 0's +0x34, = 1) and able to fire, hand
0's timer is ahead, or hand 1 is not holding (player+0x55C, hand 1's +0x34,
≠ 1), or hand 1 cannot fire (0x000B6B24-0x000B6BD8). Those two +0x34 reads
are all the rule reads of the other hand. So every press fires whichever
gun's turn it is.

VR (`ts2_vr_hand_update`, `ts2_vr_pad_held`, `ts2_vr_pad_pressed`): while
`hand_update` runs for player 1 with two guns, the pad queries answer both
fire actions from that hand's own controller trigger, as action 0, and the
other hand's +0x34 reads 0 if it was 1, so the turn is always the running
hand's. Restored when it returns. One gun: untouched.

## 5. Inventory and switching — verified

- **Owned:** arms+0x984 + 4 × slot (slot 0, empty hands, always). Ammo:
  clip gun+0x34 + 4 × type, reserve arms+0xA2C + 4 × type, type = weapon
  table +0x10.
- **Held:** arms+0xCC (slot), guns' +0x30 (weapon id per hand).
- **Names:** slot n's name is the text id at **0x2CA1D0 + 0x48 n** (+0 of
  the slot's record, right after the slot table; read through the
  language's table at 0x335EA8, Latin-1). The game uses it for its pickup
  message (`sub_000B5E90`: "Got the ..."), its weapon list
  (`sub_000D8120`) and the front end's weapon menus. Slot 0 "Unarmed",
  5 "Luger Pistol", 9 "Tactical 12-Gauge", 10 "Minigun" (weapon 5),
  36 "Temporal Uplink" (weapon 35). (An earlier reading, text 1584 + n,
  held for the first few slots only and named slot 36 "Minigun".)
- **Switch:** next/previous weapon (d-pad right/left by default, in
  `sub_000B72F0`) call `sub_000B3130` / `sub_000B3250`, which return the
  next owned slot with ammo in the order at `0x2CADA0`, and store it in
  **arms+0xC8**; the hands lower, swap and raise (`sub_000B6450`, per hand),
  then arms+0xCC = +0xC8. **Writing arms+0xC8 with an owned slot does the
  same animated switch.** *Verified:* `RECOMP_TS2_VR_GIVE=5,20`
  `RECOMP_TS2_VR_SELECT=6:5`: wanted 5 at 74.04 s, held 5 at 74.43 s, guns
  became (−1, 2); d-pad right then went 5 → 6 and 6 → 0 (slot 20 owned but
  without ammo was skipped), d-pad left 0 → 6. Ask only when +0xC8 equals
  +0xCC (no switch running), as `ts2_vr_select_weapon` does.

For the wheel: list slots with arms+0x984 set (and ammo, as the game's
cycle does: `sub_000B2DA0(arms, slot, 1)` is its check), name them by
the slot's record (above), and write the chosen one to arms+0xC8.

## 6. First-person weapon model — verified (dual and single Luger, Minigun)

- **`view_model` `sub_000AF8A0`** draws the first-person weapon, and only
  that. The in-level draw `sub_000DE610` calls it after the scene
  (`sub_0001DA30`) and before the HUD, when camera+0x21C has bit 4 and
  flags `[0x4AD818]` have neither 0x20000000 nor 0x40000000; it skips its
  body when `sub_000C4680` returns 0, and on a test of the field of view
  (camera+0x324) against a constant (presumably a zoomed scope; not run). For the player being drawn
  (`[0x497100]`) it saves the viewport state (`sub_001B4B30`), narrows the
  depth range (`sub_001B4B00`, applied by `sub_001B4CF0`) so the weapon is
  drawn in front of everything, draws **list 0xC9 + player+4** through
  `sub_0014E6F0(list, layer)` for layers 0, 2, 1 (the level's rooms are
  0..0xC8; 0xDE is the list drawn everywhere, not the weapon), then
  `sub_000AF440(hand, gun)` for hand 0 / gun 0 and hand 1 / gun 1 — a
  screen sprite only weapon id 15 has — and restores the viewport.
- `sub_0014E6F0` draws each object of a list with one call of
  **`draw_instance` `sub_0012A5F0(object+0x3C, layer, flag, 0)`**, which
  draws that model instance (and one attached through +0x138 → +0x1C8, none
  for the weapons seen). Its model-view (c64–c67) is set inside that call:
  the draws are made there, not deferred.
- **What is in the list:** one object per hand that holds a gun, the
  hand's own object **hand+0x44**, which is the arm, the glove and the gun
  as one model (hiding it takes all three away). The gun slot's object
  gun+0xA4 is not in the list and is not drawn by the view model (it is
  where the muzzle bone is read for the flash, gun+0xA4 → +0x3C). Both are
  made by `sub_00152D40` during a switch and freed by `sub_00154D90` when
  the gun is lowered (`sub_000B6450`, `0x000B7123`..).
- **Dual guns are two calls**, one per hand, told apart by the instance:
  hand n's is `[[player + 0x1D4 / 0x528] + 0x44] + 0x3C`. A single gun is
  hand 1 only (the list has one object; hand+0x44 of hand 0 is 0).
- **Where it sits:** the game puts each hand's model at a point given by its
  weapon, **weapon table +0x38, +0x3C, +0x40** (x right, y up, z; camera
  space, right-handed, −z ahead), mirrored in x for hand 0, and moves it
  from there only to animate (raising/lowering, recoil). Luger (2): 0.15,
  −0.21, −0.39 (hand 0 −0.15); weapon 35 (the Temporal Uplink; recorded as the Minigun by the old name rule): 0.15, −0.59, −0.39. So the
  gun is about 0.4 m ahead, 0.2 m down and 0.15 m to the side of the eye.
  The model's z axis is the view's −z (barrel straight ahead), tilting a
  few degrees with bob and recoil; its x axis is the view's −x (the model
  is turned 180° about y).
- **The hook** (`ts2_vr_view_model`, `ts2_vr_instance_draw` in
  `src/recomp_manual.c`, attached in `config/us/overrides.inc`): while
  `view_model` runs for player 1 in VR, draws are tagged
  `XBOX_VR_TAG_GUN_RIGHT`; inside it, the hand-0 instance's draws
  `XBOX_VR_TAG_GUN_LEFT` (hand 1, the main gun, right; hand 0, the second
  of a pair, left; anything else in the list, none seen, right). Before
  the pass each hand's anchor is set from its weapon's point
  (`xbox_vr_set_gun_anchor(RIGHT, x, y, z)`, `(LEFT, −x, y, z)`), so the
  raise and recoil animations still play in the hand. Tagged draws are not
  taken by the renderer's near-plane gun detection, so the title's anchor
  is the one used.
- *Verified* (Arcade, Mexican Mission, dual Lugers; scripted, PC, frame
  dumps every 4 s) with `RECOMP_TS2_VR_GUN_TEST`: `hide` took both guns and
  arms away and nothing else (world, HUD, crosshair unchanged); `hide0`
  only the left-hand one, `hide1` only the right-hand one; `hideother`
  nothing. `trace` logged, every 2 s, the list's objects, each
  `draw_instance` call's hand, tag (1 right, 2 left) and the model-view it
  left: translation (±0.150, −0.210, −0.390) every time, (−0.150, −0.553,
  −0.390) while raising; single Luger (slot 5 asked through
  `RECOMP_TS2_VR_SELECT`) one object, hand 1 at (0.150, −0.210, −0.390);
  story Siberia's Minigun (0.150, −0.590, −0.390). Layers 2 and 1 drew
  nothing for these weapons (the model-view was set in layer 0 only).
- Not checked: other weapons' layers 2/1 (transparent parts would be drawn
  there, still inside the same per-hand call); weapon 15's sprite
  (`sub_000AF440`, 2D through the batch, tagged right with the pass);
  split screen (only player 1 is tagged).
- Story Siberia: asking for the Luger there (`RECOMP_TS2_VR_GIVE=5`,
  `_SELECT`) loads `ob\guns\luger_ph.xbr`, which that level does not have,
  and the run died of a stack overflow. Unrelated to these hooks (the same
  with them passing through); test other guns in a level that has them.
- Registers (from frame interpolation): c60–c63 projection, c64–c67
  model-view (columns: translation in their w), c68–c75 the extra bone
  matrices of a skinned piece.
- Ruled out: `sub_00058510(room)` and `sub_00059380` (called from
  `sub_0001DA30`) build a projection (near 0.15, far 1005) and draw a
  room's sprites through the 2D helper `sub_00058300`; they are not the
  weapon.

## 7. Game state — verified (except death and loading in detail)

| State | How to tell |
| --- | --- |
| Front end | camera mode `[0x4B2F70]` = 8; player 1's character (player+0x1BC) is 0 (the front end keeps a player record without one) |
| Loading screen | `[0x353520]` ≠ 0 makes the frame function `sub_00168E60` take its loading path (static; not timed) |
| In-level play | camera mode 0, `[0x4AD818]` bit 0x20000000 clear, character set, `[0x34889C]` = 1 |
| In-engine cutscene | camera mode 9 (keyframed camera `sub_00034520`); the story intro showed flags bit 0x40000000 and camera mode 1 until play |
| Paused (start menu) | `[0x34889C]` 1 → 0 and `[0x3488A4]` 1.0 → 0.0; `[0x38C194]`/`[0x38C198]` 0 → 1 (the menu's effect, `sub_000EADF0`). Snapshots before, during (twice) and after; nothing else small flipped that cleanly |
| Dead | player+0x158 became 4 and the held slot 0 (no guns) when bots killed player 1 (two runs); the respawn was not followed |

Flags seen in `[0x4AD818]`: story play `0x00080008`, story intro
`0x40080008`, arcade deathmatch `0x020F8422`, front end 0. Bit 0x20000000:
no player is simulated (cameras only).

## 8. Ammo, damage, enemies, cut-away scenes — read from the code

**Ammo.** A weapon's record (0x2C3468 + 0x240 × w): +0x10 ammo type, +0x14
its clip's size, +0x18 a second type, +0x1C its clip (0: none). In a gun:
gun+0x34 + 4 × type; carried: arms+0xA2C + 4 × type (both guns of a pair
share it). A clip of 0 or 1 fires from what is carried (sub_000AB410).
Reload sub_000AB9F0 (eax the gun, [esp+4] the arms); the player's ammo used
sub_000B0540(arms, gun, hand, type, count, clip); pickups sub_000B04D0, up
to the type's most (0x2C1678 + 0xD0 × type, +0). The HUD's counter for a
hand is sub_000BF0A0(arms, 0, hand, gun, side): hand 0 (player+0x1D4) with
gun 0 (arms+0xD0), hand 1 (+0x528) with gun 1 (+0x408); the left one only
as the second of a pair (sub_000AB820). Type 0 (the Temporal Uplink,
unarmed): no ammo. The counters are drawn by the in-level HUD sub_000C92F0
(returning to 0x000C99A1 for hand 0 and 0x000C99CA for hand 1; the HUD's
overlays, sub_000C8A20, are another function), laid out from a corner: side
0 from the viewport's left ([[0x483F28]+0]) plus the left inset (0x4A8D00),
side 1 from its right (+4) less the right inset (0x4A8D08), rows centred 14
px above its bottom (+0x18) less the bottom inset (0x4A8D0C); the insets are
48 px with one player. What a type shows is data: four pieces a type at
0x2C1680 + 0xD0 × type (number, icon, gauge, clip bars, clip number,
overheat, spacer). Spent rounds: a ring of 8 a player at 0x362040 (0x28
each, +0 time left as a float), its cursor at 0x364310, made by sub_000BDD80
(from the clip's bars) and drawn and counted down by every counter's call
(its tail, sub_000BDE20). The zoomed sight (sub_000C2CB0) moves the counter
into its frame by rewriting the insets.

**Damage.** Every hit goes through deal_damage sub_000540C0(msg): msg +0
target, +4 attacker, +8 the player responsible, +0x18 kind, +0x1C amount
(float), +0x20 where (-1 none). A character's goes on to sub_00053E60:
armour first, then health; in story an AI's hit on an AI ×0.3, a player's
on a team-1 character ([[target+0x124]+8] == 1) ×0.25 -- not a friendly, as
first read, but the undead and zombies whose heads kill them (section 10). Falls take health
themselves (sub_00145950). A non-player's +0x128 is 0.

**Difficulty.** [0x4AD814] 0 Easy, 1 Normal, 2 Hard; [0x4AD80C] the mode
(4 story, as every use reads). Enemy health at spawn sub_00052550 (×1.6 /
2.0 / 2.4 for ordinary types); an enemy's delay before it acts
sub_0005D800 (seconds: 0.5 × table 0x2B8A8C by its difficulty value, +1.0 /
0.5 / 0 by the story's: Normal about 1-2 s, Hard 0.5-1, Easy 2-3.75).

**Moving.** The player's forward step is speed (player+0xC0, +0xC4 by
stance; 6.25 in story) × stick × ticks / 60, the sideways step a table's
(6 or 3) × stick; the walk (sub_00144EB0) caps the step at the speed and
tests the walls.

**Cut-away scenes.** A Chicago phone (booths, objects 0x65-0x69, type
0x316) starts its call in sub_0018C230 (esi the character, edi the booth):
player state 9 (the game reads neither stick), and the player's own camera
given a timed sequence (sub-mode 0x11 at camera+0x218, the sequence at
+0x26C: 0x331470 for booth 0x66, 0x331540 0x68, 0x331610 0x65, 0x3316E0
0x67, 0x3317B0 0x69). Its step is sub_00035340 (camera_update's sub-mode
0x11, called only at 0x000363F1); at its end sub_00035020 gives the camera
back (descriptor 0x2A16E0) and the state 0. The HUD draws letterbox bars in
mode 0xA (state 9: player+0xD24, from sub_00142210) at sites 0x000C8A96,
0x000C8AAE, 0x000C8AC1, 0x000C8AD7. A security camera the player looks
through is state 8 (sub_00030640, the consoles' use), the monitor's frame
(sub_000C2180). The level's number is [0x4A46EC] (Chicago 0x14).

## 9. Crouch, rumble, the HUD's ring and radar — read from the code

USA addresses. Read from the lifted code and checked by a second reading;
the PC switches below confirm the rest.

**Crouch.** Action 5 (the left stick click). The player update
sub_001463D0 decides it once a frame, 0x0014677D-0x0014681B: not at all
(and cleared) when the state +0x158 is 4 (dead), 6, 7, 8, 9 (a phone call)
or 0xE, or [0x35680C] == 1; else in the profile's toggle mode
([player+0x14]+2 & 4) a press flips player+0xC bit 0, from sub_000DA2D0
called at 0x001467C7 (returning to 0x001467CC), or it is held, from
sub_000DA280 called at 0x001467E8 (returning to 0x001467ED), each against
action 5's mask (player+0x2C). The crouch block reads sub_000DA2D0 as the
edge and sub_000DA280 as the level: the opposite of the labels on the pad
hooks (overrides.inc), which need a PC trace. Eye heights come from the
model at spawn (C8 standing, CC crouched, D4 the model's offset); each
update sets the target +0xDC (C8-D4 standing, CC-D4 crouched, more when
moving crouched) and eases +0xD8 toward it; eye y = feet + bob (+0xE0)
+ D8 (+ a decaying +0xE4). Crouched, the move stick is scaled by
[0x22014C] (0x00148D62, 0x00149358) and the collision height is DC+D4,
with no head-room test standing up.

**Rumble.** The pad's motors: pad record +0x44 (the heavy motor) and
+0x45, set only through sub_000DA570, cleared each frame (0x00022110),
sent at 0x001BA13A. Three sources: a hand's +0xD4 (fire sub_000B0670 sets
it from the fire mode's +0x6C at 0x000B0AE9; the hand's fire frame
sub_000B3E10 adds it to +0x44 with the profile's 0x50 bits and decays it
by +0x70 x 0.9 a tick; weapon 15's branch of sub_000B35C0 ramps it toward
0.8 while held); player+0x8F4/+0x8F8 (a hit: sub_00051BC0 from the
damage kind's row of 0x2A0BB8, 0x34 each; a landing: sub_00145950), added
to +0x45 with the profile's 0x30 bits; arms+0xF4 (sub_0015C110, decays
x0.72). A fire mode (weapons + 0x240 x id + 0x60 + 0xB0 x mode): +0 flags
(2: its own spread, the shotguns), +8 pellets, +0x20 spread, +0x6C rumble,
+0x70 its decay, +0x9C recoil kick. A damage message: +0x18 kind, +0x20
where (-1 none), +0x2C a pointer to the push's direction (away from the
source); the view's left is player+0x130. The hand's own reload is
sub_000ACA70(arms, hand, gun), calling sub_000AB9F0 at 0x000ACA83
(returning to 0x000ACA88); a weapon given or picked up fills its clip
through the same function from sub_000B27C0 and sub_000B2A60.

Weapon ids (USA, `RECOMP_TS2_SLOT_NAMES=1`): 0 Silenced Pistol, 1 Silenced
Luger, 2 Luger, 3 Garrett Revolver, 4 Tactical 12-Gauge, 5 Minigun, 6
Sniper Rifle, 7 Vintage Rifle, 8 Flamethrower, 9 Fire Extinguisher, 10
Soviet S47, 11 ElectroTool, 12 Scifi Handgun, 13 Rocket Launcher, 14
Homing Launcher, 15 Lasergun, 16 Plasma Autorifle, 17 Grenade Launcher, 19
Proximity Mine, 20 Remote Mine, 21 Timed Mine, 22 TNT, 23 Tommy Gun, 24
SBP90, 25 Shotgun, 26 Brick, 34 Digital Camera, 35 Temporal Uplink, 36
Crossbow, 37 Gun Powder, 40 Scifi Handgun, 45 Unarmed. Slot 0 is
"Unarmed".

**The ring.** sub_000C9250 (no arguments), called by the HUD sub_000C92F0
at 0x000C9496 (returning to 0x000C949B): the character's ring record
(+0x218) drawn through the arc helper sub_000C4F10 (site 0x000C92DF;
the helper also draws the pause menu's ring), only while the record's
+0x140 (seconds, float) is above 0 -- sub_000C4D60 sets it to 2.0 when a
health or armour segment changes -- at alpha min(1, 1.2 sqrt(t/2)). One
2:1 ellipse round the viewport's middle (vp+8, vp+0x1C), 337.2 x 170 px a
side with one player.

**The radar.** sub_000BF8F0, called at 0x000C993E (returning to
0x000C9943) when the state is not 4 or 8 and [0x4AD818] & 2 (Arcade, not
Story). R = 35 px (30 with vp+0x30); its middle 1.1 R in from the
viewport's right less the HUD's right inset, R below its top (vp+0x14)
and the top inset; six sites (0x000BFD4E-0x000C03CF). The call keeps each
player's blips (0x4A8D20 + 0x1254 a player): hide it, never skip it.

**Weather.** The module at 0x001AF0E0-0x001B49A5. A level's record
(the level table at 0x002D0F48, 0x20 each, +0x14) gives its weather records
at +0x64/+0x68 (0x8C each; +0 type: 1/2 rain, 3 snow, 4 another); Siberia
(0x23) has one, at 0x002F8A68, type 3, with 21 doorway quads at +0x28.
At load sub_001B1260 (called at 0x000DD4D0) sets [0x0040BDEC] for snow
([0x0040BDC8] rain) and loads the textures (snowflake2 0xA6, camsnow1b-4b
0xA7-0xAA); sub_001B40C0 runs the snow's setup sub_001AFB80 (it draws the
main random numbers, sub_00166F80). Each frame sub_001B4890 updates the wind
(read by others) and the snow (sub_001B41D0); the world draw sub_001B4160
calls the snow's sub_001B1550 (flakes, a reserve each at site 0x001B1C68,
world-space billboards; the mist; Siberia's doorway haze), and the overlay
sub_001B48F0 calls sub_001B4740 (the lens's spray and flakes, a white tint,
the view's post-effect record 0x00365398 + 0x94 a view, +0x54 = 2 the
glare). Game logic reads the record's type only (sub_001B1530: a status bit
in sub_000473C0). The SNOW row leaves the two draws out.

Rain (types 1/2, [0x0040BDC8]) has the same two halves: the world draw
calls sub_001B2FD0, and the overlay calls sub_001B3FD0 (at 0x001B4920, the
only call), which takes no arguments and is the lens: with the view's
[0x00488184 + 4 * view] set (the view is [[0x004B2F60] + 0x214]) it draws
the drops and streaks (sub_001B3AC0, one argument, then sub_001B0A80);
it turns [0x004881C4 + 4 * view] (how wet the lens is) into an alpha and,
above 0, draws a sheet of colour 0x737A7F over the whole viewport
(sub_001B7450, the viewport's rectangle from [0x00483F28]); and it sets the
view's post-effect record (sub_000C9F10 returns it) +0x54 = 1, the rain's
glare, and steps the record's +0x18 (the glare's phase). The lens code
draws only the cosmetic random numbers (0x003EF8D4: sub_00166FF0,
sub_00167010), not the main ones. The WEATHER ON LENS row leaves
sub_001B3FD0 and sub_001B4740 out while the game is in stereo.

## 10. Story level data, for a randomizer — read from the code and the XBE

USA addresses. From a read-only trace of the disassembly and `default.xbe`,
the main points checked a second time against the XBE (Siberia's set,
spawners and pickups; the call sites). Not yet seen running.

**Where a story level is described.** The level table at `0x2D0F48` (0x20
each: +4 the level number, +0x10 the story descriptor, +0x14 the arcade
one; Siberia, level 35, story `0x2F8E70`). A descriptor, in writable
.data: +4 the weapon set's index, +8 the character list's record,
+0x14/+0x18 the pickups (0x20 each), +0x24/+0x28 the player starts (0x14
each), +0x3C/+0x40 per-frame functions, **+0x44/+0x48 the spawners (0x50
each: Siberia 113, Chicago 82, Notre Dame 99)**, +0x94 the objectives,
+0xA4/+0xA8/+0xAC the level's own code (preload, init, per frame). The
level's pak holds only the positions (`pad/data/levelNN.raw`: a 3-word
header, then pads of 8 words -- id, ?, room, x, y, z, angle, type -- and
the links between them: the AI's navigation graph).

**Weapon sets.** `0x2CF858 + 0x44 x set` (+0 a name's text id, +4 the
count, +8 up to 15 slots). The story levels use sets 1-13 (Siberia 1:
Silenced Pistol, Tactical 12-Gauge, Soviet S47, Sniper Rifle, Timed Mine,
Flamethrower, Fire Extinguisher, Temporal Uplink -- exactly the guns in
`l_35_ST.pak`); the Arcade's named sets are 14-22 (Assorted, Plasma,
Conventional, Explosives, Firestarter, Retro, Neon, Rockets, MapMaker),
then the arcade levels' own. A level loads every slot of its set at load
(sub_000DD430 -> sub_000B03F0 at 0x000DD51C: each slot record's `_cl` and
`_promo` objects, each hand's weapon `_ph` and `_cl`, and its sounds). A
story level mounts only its own pak (docs/formats/roster.md), so a gun
outside the set has no files: the Garrett Revolver given in Siberia
(`magnum_*.xbr`) crashed for that reason.

**Characters.** The level's list: count at `0x2CE4E0 + 0x7C x record`, ids
at `0x2CE4E4 + ...` (sub_000DFB30 the count, sub_000DFB70 an entry); the
definitions `0x2A9C40 + 0x44 x chr` (+0 name, +4 sound set, +8 model,
+0xC LOD, +0x30/+0x34/+0x38 the story skill by difficulty). The list's
models are loaded at load (sub_0005C740 at 0x000DD526, through
sub_00042860).

**A spawner (0x50 bytes).** +0 role (-1 none; level code recognises
characters by it), +4 filters (0x80/0x100/0x200 Easy/Normal/Hard, 0x40000
one player, 0x80000 two players, stage gates), +8 the pad, **+0xC the
index in the level's character list, +0x10 the index in its weapon set
(-1 unarmed)**, +0x18/+0x1C the AI's starting state, +0x20 a path, +0x28
flags, +0x2C/+0x30/+0x34 most alive at once / how many in all / the
interval, +0x3C an activation test. Every story spawn passes through
sub_0005EF80(record, pad, chr, chr, -1) (the spawner manager sub_00073970
at 0x00073BB6; also sub_00072D30 and the reinforcements sub_00080500),
which makes the model (sub_00044DA0 at 0x0005F028: chr at arms+4/+6, a
team at arms+8); on placement sub_00067190 runs the level's on-spawn hook
sub_0012DAE0 (0x0006723A), then sub_0005EE00 (0x00067257: the gun from
the set, ai+0xC8, and its ammo), then the health (sub_00052550).

**Who must not change.** Characters with a role (bosses: Chicago's Big
Tony, role 60; Atom Smasher's Khallos, 48; Notre Dame's Jacque, 25; the
level's kill counters); the boss AIs that set player+0x924. Siberia counts
its Hybrid Mutants (chr 0x2D) by character: changing one breaks objective
7. **arms+8 is not "friendly"**: sub_00044DA0 sets 1 for chr 0x16, 0x1B,
0x21, 0x27, 0x2C, 0x2D, 0x36, 0x5D, 0x87 (the undead soldiers, the Hybrid
Mutant, the zombies: a player's hit on one does a quarter, the head
kills), 2 for the Splitters, 3 for the Barrel Robot.

**Pickups (0x20 bytes).** +0 filters, +4 type, +8 index, +0x10 ammo, +0x18
the pad. Types: 2 a weapon (an index in the set), 0x40 its ammo, 8 health
and armour, 0x10 armour, 4 keys, **0x200 mission items (the disk, the Time
Crystal): never touched**, and others. Created in sub_000E0750 (by
sub_001404E0 at 0x000E0A7C). **There are no starting weapons as such**: in
every story level the player's first guns and the Temporal Uplink are
type-2 pickups on (or, in Siberia, beside) player 1's start pad; Siberia's
carry flag 0x800, as the Timed Mine's does.

Used by the Story randomizer (`ts2_rando_*` in src/recomp_manual.c, the
RANDOMIZER page), which changes these records at level load and puts them
back first each time.

**The paks a level opens.** sub_00086560 (USA; PAL sub_000865C0 in
docs/formats/roster.md), from sub_000A71F0 and sub_000DD3B0 (the latter
just before level load in the level's loop), closes what was open and opens
each with sub_00085D50(path, 0, 1): in Story only `l_NN_ST.pak`, elsewhere
the level pak, `sounds.pak`, `gun.pak`, `chr.pak`, `demos.pak` (paths
`host0:data/...` at 0x221F00, 0x221EB0, 0x221E9C, 0x221E84). A file is found
in the first pak that has it. A gun whose files come from a pak opened
after the level's loads on demand when given (tried with the SBP90 in
Siberia).

## 11. MapMaker maps, for a map randomizer -- read from the code and data

USA addresses, from a read-only trace (the chunk format checked against the
seven built-in maps, `mapmaker/builtinmaps/001-007.dat` in `l_101.pak` and
`l_102.pak`; the save folder hash and signature against the player's
profile saves). Tried on the PC: a map written by
`tools/ts2mapgen.py` is listed, loads, plays as Deathmatch with bots and
opens in the editor (below).

**One buffer.** A map is its serialized chunks at `[0x39968C]` (0x1FF0
allocated once by sub_001163F0, 0x1FE0 used). Played, level 100 (`l_100.pak`,
the tile sets) builds everything from it at load -- each tile type's model
and pads (sub_0001D2E0), the geometry, rooms and portals (sub_00021380), the
items and spawns (sub_000E2760, sub_000E38B0), the bots' navigation, the
tiles' pads joined across tiles (sub_00130720). Edited (level 102), the
editor deserializes it on entry (sub_00116430 -> sub_001158D0(buffer, 0)) into
its own lists and writes it back on save or test (sub_00116700).

**Chunks.** Tag 0x013246xx, a size dword, the data: 26 the version
({0x01324626, 0x7C}, required), 27 settings (0x364: +0 the modes it supports
(derived, sub_00115600), +4 tile count, +8 u16 tile set 0-4, +0xA music, +0xC
character set, +0xE ten bot characters, +0x24 five gun ids (Gun 1-5, the
Arcade "MapMaker" weapon set), +0x42 name, +0x62 description, +0x162
briefing, +0x362 mode byte), 2A doors and windows (16 each, optional), 28
tiles (20 bytes each: +0 type 0-29, +4 x, +5 z (signed bytes), +6 level, +7
rotation 0-3, +8 u16 doorways left open (derived, sub_00115440), +0xA item
count, +0xC light colour, then the tile's items, 12 bytes each: +0 type, +2
spot id 9001+ in that tile's pad file, +4 a parameter), 2B story enemy types
(all built-ins carry ten), 2C-2E logic, triggers, actions, 2F a light palette
(if not the default), 29 the end (its own offset). A cell is 6 units wide, a
level 5 high.

**Catalogues.** Tiles: 0x3476C8, 30 of 0x98 (+0/+4/+8 width, depth, levels
in cells; +0xC per-cell occupancy; +0x2C the file number; +0x30-+0x3C four
memory costs; +0x40 doorway count, 5-byte doorways from +0x44: side 1-4, x,
z, level, width), the same shapes in all five sets (`ob/tileS_N/tileS_N.xbr`,
pads `pad/data/tileS_N.raw`, item spots 9001..); names texts 1819-1848.
Items: 0x3458B0, 61 of 20 bytes (0-2 starts, 3-7 teleports, 8-9 bag bases,
10-14 Gun 1-5, 15-19 Ammo 1-5, 20-23 keycards, 24-25 bags, 26-29 health and
armour, 30-33 power-ups, 34-36 crate, turret, auto gun, 37-46 NPCs, 47-58
story objects, 59 zone, 60 location). The editor's limits (0x345848): 32
starts, 32 guns, 32 ammo, 16 health, 16 armour, 12 power-ups, 2 a teleport
colour, ...; its memory meter (sub_00114FB0) sums the tiles' costs against
0x960, 0x1130 and 0xDAC. A spot id a tile's pad file does not have hits an
`int3` (sub_001CB27C).

**The items, one by one (USA).** Each of the 61 records: +0
u16 its text (1-based in the item texts: 1 Start All, 2-3 Start Team
RED/BLUE, 6-7 Bag Base RED/BLUE, 10-19 the teleports' colours), +2 u16 the
limit it counts against (an index into 0x345848), +4 a colour (RGBA), +8 a
team or colour index (0x80000000 none). So: 0 Start All, 1 Start Team
RED, 2 Start Team BLUE (all three against one limit of 32); 3-7 a
teleport, red, green, blue, yellow, cyan (each its own limit of 2: a
pair's two ends); 8 Bag Base RED, 9 Bag Base BLUE (one each); 24 the Bag
Tag bag (one), 25 a Knockout bag (16); 30-33 the power-ups (12 together);
59 a zone (4). An item's +4 in the built-in arenas is 4, but for starts
and teleports, 0-7 (seemingly which way they face); +8 is left over from
the editor's memory and can be 0.

**The modes a map supports** (settings +0), worked out by the editor when
it saves (sub_00115600, counting items by type, sub_0011E940): 0x100
always; 0x24 with any starts; 0x01 with exactly one Bag Tag bag (24); 0x02
with both bag bases (8 and 9); 0x40 with any zone (59); 0x80 with starts
when the settings' +0x362 byte is set (the editor's [0x49D3C0], read from
it by sub_001158D0; built-in 1 has 0, the others 1). Built-in 1 is 0x125,
3 (bag, bases, zones) 0x1E7, 4 (bases, zones, four teleport pairs) 0x1E6.

**Music** (settings +0xA): a track id; MapMaker's list is 49 of them at
0x2D3010 (USA), the first 0 (built-ins 1-3 have it), and sub_0011A5F0
finds a map's track in that list when the map is read.

**Saves.** Each map is a save of its own: `UDATA/4553000a/<12 hex>/`, the
name a hash of "MapMaker: <name>" (h = h * 65536 + each UTF-16 unit, mod
2^48 - 59; XAPI sub_001CD06B), `SaveMeta.xbx` (UTF-16LE, `Name=MapMaker:
<name>`), `saveimage.xbx` (the XBE's `mapmakersave` section, VA 0x4C6D00,
4096 bytes) and `anicemap.mkr`: the chunks, a CRC-32 (zlib's), and a 20-byte
HMAC-SHA1 with a key of 16 zero bytes (the port's XboxSignatureKey).
Written by sub_0011CF60 / sub_0011F830; read by sub_0011F6B0 (over 0x1FE0
bytes or a bad signature: "may be corrupted"), the CRC by sub_000486E0. The
lists (MapMaker's Load and Arcade's, sub_000A1F50) add the seven built-ins
(sub_0011F200) and every save named "MapMaker:..." (sub_0011F530, up to 300),
found afresh each time a list is built.

**Doorways and rotation (confirmed).** A doorway lies on a tile's
edge: side 1 north (its z is the edge line, x the first column), 2 east (x
the line = width, z the first row), 3 south (z = depth), 4 west (x = 0);
width 1 is a door, 3 a wide opening; the level is a signed byte. A rotation
turns the tile a quarter clockwise, width and depth swapped and the doorways
kept in order: north column c -> east (x = d) row c; east row r -> south
(z = w) column d-1-r-(width-1); south column c -> west (x = 0) row c; west
row r -> north (z = 0) column d-1-r-(width-1). A tile record's x, z is the
corner of its turned footprint. Checked against the game's own turned
definitions (all 30 types, 4 rotations, read with `RECOMP_TS2_MM_DUMP`: the
four of each type are chained from `[0x49A460 + 4*type]` through +0x94) and
against the built-in maps' stored open-doorway masks: bit k of a tile's
mask is set when no other tile has the opposite side's doorway on the same
level, line, first cell and width (251 of 251 tiles exact).

**Item spots.** A tile's pad file (`pad/data/tile{set+1}_{file}.raw` in
`l_100.pak`): a header (2, the pad count n, the link count), n pads of 8
words, the links of 5 words, then a spot count and spots of 8 words (id 9001
and up, 0x801, the nav pad, x, y, z, angle, a type). An item's spot id is
one of these.

**Guns.** The settings' five guns (+0x24) are weapon slot ids, as in the
Arcade weapon sets; items 10-14 and 15-19 are Gun 1-5 and their ammo.

**Tile sets.** Settings +8, 0-4: Virtual, Industrial, Victorian, Alien,
Gothic, the editor's list (texts 2007-2011, 0x7D7 + the set). Tile names are
texts 1819-1848.

**The memory meter** (sub_00114FB0, the editor's FREE bar; the largest of
four shares): the tiles' +0x30 summed against 2400, +0x34 against 4400,
+0x38 against 200, and sub_00114E80's sum against 3500 -- each tile's +0x3C
(a third of it for a type already placed), and per item 50 for the first of
its kind (300 an auto gun, 250 a turret, 0 a location) and 1 for each more.
(The costs are indexed by the file number, type + 1, from 0x3476C8 - 0x98.)
The built-in maps sit at 61-90% of the last with 32-48 tiles of 6-11
types; it is the one that limits a map, and a new type costs most.

**Floors and cells.** A tile fills its whole box, width x depth x floors
(+0xC points at a byte a cell, floor by floor: the low four bits the sides
open to the next cell, N 1, E 2, S 4, W 8; 0x10 a solid cell). Tiles need
nothing under them: the built-ins float upper tiles freely, on floors -2 to
2, and reach x -11..8, z -13..9.

**Walking between doorways.** A tile's pads say which of its doorways one
can walk between, floors included: in its pad file (`pad/data/tile{set+1}_
{file}.raw`) the pads (8 words: id, kind -- 1 at a doorway, 17 inside --,
..., x, y, z in units, 6 a cell and 5 a floor) and the links (5 words:
flags, from, to, ...). The pads by a doorway (its edge's middle, its floor's
height) joined through the links give its walkable group; a doorway with
no pad by it is a drop. Most types are one group over all their floors
(Stair Room, Big Room, Core, Ramp, the bridges and trenches, Double Height
Room); Large Open's upper openings have no pads; a few bunkers and the wide
ramp are partly split, and tile sets differ a little (Bunker Wall). The
links' flags say which way: 0x10000 both ways, 0x10002 a drop, from -> to
only (every one goes down a floor or more: 68 in tile set 1, of 678). So
the groups are strongly connected components of the directed graph (a
doorway is a node joined both ways to the pads by it), and a group with a
drop out of it to another is not "closed": the generator enters a tile only
by a closed group, joins two doorways only when both are in their tiles'
reached groups, builds on only from the reached group, and walks the whole
map both ways before saving it.

**The bots' graph.** Grouping by the pads near a doorway is not what the
level gets: two floor areas that meet only at a doorway (type 26's far side,
below a ledge off its raised floor) are apart once that doorway is capped.
The level's own graph (sub_0012E440 loads each tile's pads into the runtime
array at [0x3a2f28], 32 bytes each: id, flags, tile, x, y, z, angle, with
the angle less 90 a turn of the tile, then plus 360 if below 0; a turn takes
a pad's (u, v) in a tile w by d cells to (6d - v, u)): a table of 30
pointers at 0x347650 (USA), one a tile type, lists its doorway pads, each
entry a pad id (int16), the doorway bits it serves (uint16) and a flag
(int32; set, the pad gets 0x80000000, a drop target). A listed pad of a
capped doorway (the tile's mask, the save's +8) gets 0x100000 (tied, never
looked at again); the others get a facing from their angle, exactly 0
0x40000, 90 0x20000, 180 0x10000, 270 0x80000. Then sub_00130720, in load
order, ties each faced pad not yet tied to the nearest pad facing the other
way (0x10000 with 0x40000, 0x20000 with 0x80000) in another tile, nearer
than 3.5 (sub_0012E2E0), both ways (link flags 0x10000); failing that, one
way to the nearest 0x80000000 pad in another tile nearer than 3.5 and
further than 0.75 to the point 5.0 below it (sub_0012E380; flags 0x10002,
the bots' drop, where a wide doorway's floor does not reach across the
other tile); both pads get 0x100000. Teleports are paired after
(0x10010). One table quirk: type 25's entries for doorways 4 and 5 are
swapped against the catalogue's (its upper floor, which the generator never
joins). The generator's last check (ts2_mg_walk_check) is this graph; items
go only on spots (an item spot's third word is its pad) whose pad it can walk
to and back.

**Lights.** A tile record's +0xC is its light, red, green, blue and 0xFF
(the editor's white is 0xFEFEFEFF; the built-ins use reds, greens, blues,
oranges and greys); +0x10 its effect, mode * 4 + speed (the editor's
FIXED, FLICKER, SWITCH, PULSE and SLOW, MEDIUM, FAST, texts 1753-1759; the
built-ins' 9, 12 and 13 are Switch medium, Pulse slow and Pulse medium);
+0x11 its phase (0, 4 and 6 in the built-ins); +0x12 0. Chunk 0x2F is a
64-colour palette (4 bytes each, 0x80 then three 7-bit levels), the
editor's to pick from.

**The FATX time the map list needs.** The list entry copies the save's
folder path (`U:\<12 hex>\`, 16 characters) with its terminating zero into
a 16-byte field and then writes the save's last-write time over the byte
after it, so on the Xbox, where FATX times are in 2-second steps (the low
byte 0), the zero survives. With host times the path ran into the time
bytes and the load failed (`u:\...\??????anicemap.mkr`, error 123); the
toolkit now reports every file time rounded to 2 seconds
(`xboxrecomp/src/kernel/kernel_file.c`, `fatx_time`).

## 12. Cheats -- read from the code and the XBE

USA. The game's cheats are a table of 13 at 0x2BDC18, 0x1C each: +0 the
name's text, +4 the modes it is allowed in (a mask; 0 none), +8.. the
challenge that unlocks it. In order: Gun Sounds (allowed in none), Big
Heads, Small Heads, Big Hands, Infinite Ammo, Paintball, Fat Characters,
Skating, All Characters Cloaked, Slow Motion Deaths, Cardboard
Characters, Rotating Heads, Silly Hats (texts 1419-1424, 1435, 1436 and
2650-2653, 2692). One is in force when its bit (1 << entry) is in all of:
0x4AD690, switched on (the Cheats menu; sub_000A9990 sets a bit,
sub_000A99B0 clears one, sub_000A99D0 clears both words); 0x4AD694,
allowed in this game (sub_000A29D0 at a level's start: sub_000A9940 &
sub_000A9930, the table's mode masks against the game's mode); and the
unlocked mask, sub_000A9900, a bit for each entry the profile's
challenges have unlocked (sub_001AE9D0). The game tests all three where a
cheat acts (e.g. sub_00089130, the "Cheats active" line, text 2657).

The challenges' rules -- Invincible, Enemies have Rockets / Bricks, All
enemies are Impersonators / Gingerbread's / Ducks / Robofish / Handymen /
Monkeys, All Characters Headless, All Heads Detachable, All Enemies Small
(texts 1418, 1425-1434, 1437) -- are not cheats: they are the challenges'
own set-ups (records of 0x50 from about 0x2E9F00, the rule's text at
+0x30 and flags at +0x40, e.g. 0x20004000), and nothing switches them
on outside a challenge. Characters by name (the definitions at 0x2A9C40,
0x44 each, +0 the name's text): Monkey 2, Handyman 30, the Impersonator
151, Duckman Drake 154, Gingerbread Man 155, Robofish 157.

## 13. Options -- read from the code

USA. What the game's Audio/Video Options, Controls and Preferences set, for
the VR menu's OPTIONS page (recomp_manual.c, "Options").

- **Audio/Video** keeps globals the game reads as it plays: music on
  0x2BB85C and sound on 0x2BB860 (0 off, 1 on), music volume 0x2BB864 and
  sound volume 0x2BB868 (0 to 16), subtitles 0x35F0AC (0 off, 1 on), HUD
  border 0x35F0B0 (0 normal, 1 small). A change on the page marks 0x35BE30;
  the music's two call sub_001BA400, which sets the music's volume (music on
  ? volume * 0x3FFF >> 4 : 0, halved when [0x4A46EC] is 0x65) through
  sub_001B81D0 on 0x42DEF8. The profile's game block (sub_00195AE0:
  [0x493144] + [0x3F4E90] * 0x20D8 + 0xE0) keeps a copy at +0xDC, +0xE0,
  +0xE4, +0xE8, +0xF0, +0xF4, read into the globals by sub_0008E340 and
  sub_0008F1E0 (with +0xD8 to 0x35F0A0 and +0xEC to 0x35F0A8, not on the
  page) and stored from them by sub_0009FD20.
- **Profiles**: 0x20D8 bytes each from [0x493144]; front-end player n's is
  [0x3F4E90 + 4n] (sub_00195540).
- **Controls and Preferences** set the profile's control block (profile +
  0x20, 0xC0 bytes), which a player in a level reads at [player+0x14] (set
  at 0x00143289). +2, 16 bits of flags: 0x01 inverse look, 0x02 aim mode,
  0x04 crouch mode (set: Toggle, the page's first choice; clear: Hold),
  0x08 auto lookahead, 0x10 vibration, 0x60 vibration mode, 0x80 auto aim
  (sub_000D0600 sets the Preferences items from the front end's copy,
  below). +0xB4 weapon change: 0 Always, 1 Never, 2 Best, 3 If New, 4 If
  New and Best.
- **The front end's players**: records of 0x7AC from 0x4AE680, the one in
  hand at [0x4AE668] (sub_00087060(n)). +0x59C is a copy of the control
  block, filled from the profile as Controls or Preferences opens
  (sub_00096FE0, sub_000975C0, sub_00097620) and, when left changed,
  copied back (sub_000A0CF0 compares; sub_000A0C80 copies and starts the
  save, sub_0009AE60, with 0x35C404 | 0x10000).
- **Menu items**: sub_000F0EC0(window, height, flags) takes a free item from
  the pool at [0x4A41A4] (0x8C bytes each, +0 in use, [0x38C148] of them),
  clears it, sets +0x14 to 1, +0x18 and +0x54 to -1, +0x28 flags, +0x70
  height, counts it (window +0x390, +0x394) and links it last (head
  window+0x38C, next +4; +8 of the head, or of the last item after it with
  +0x14 set, points to it); its place, +0x68, is the window's +0x14 grown by
  the height when flags & 0x100, else +0x20. Its caller then sets the item
  up (its text at +0x20, its handler at +0x30) before the next is made. The
  items that open the screens above, by the return address of their
  making: Options > Audio/Video Options 0x00096044 (handler 0x95F20),
  Player Options > Controls 0x00097C2E (0x975C0) and Preferences
  0x00097C73 (0x97620), the pause menu's Controls 0x000D7143 and
  Preferences 0x000D71F0.
- **Where the items go**: a front-end page's item is drawn at its +0x68
  (with +0x70, its height: sub_000EFDA0), the window's running height when
  it was made. The pause menu's OPTIONS page (sub_000D6FB0, reached through
  the game's table of functions) makes its items with no height: each has
  a slab in the window, window + 0x3B0 + k * 0x3B4 for slot k (the item's
  +0x5C), whose top +0x2D8 and bottom +0x2DC, and the item's +0x58, come
  from three tables of [7][6] floats at 0x2CCAA8, 0x2CCB50 and 0x2CCBF8,
  indexed [slots][slot]: 6 slots with Quit, 5 without (the title, Continue,
  Controls, Preferences, Restart game, Quit). Rows 1 to 4 are there too
  (the same tops as row 5, their own +0x58). The slab's width follows from
  its height on the menu's oval (sub_000F0700). The page sets the window's
  +0x20 and +0x28 from its +0x14 when it is done.
- **When the places are used**: once, at the end of the builder. Its last
  calls are the menus' layout, sub_000F1160(window) (the call at
  0x000D7438), then sub_000F02C0(window, 1) and sub_000874C0(page, 0). The
  layout walks the window's items (and each one's +0x10 chain): for an item
  with a slab it writes the slab's middle, +0x2E0 = (top + bottom) / 2, and
  the item's own place, +0x60 = that plus 0.03, 0.06 or 0.05 by
  sub_00121900's answer; then it has the slabs' shapes made
  (sub_000F0700) and the selection set again (sub_000F02C0 with the
  window's +0x398). A top or bottom changed after the builder has returned
  moves nothing (seen in the headset); changed before the layout
  runs, it is what the page is laid out from. The tables, USA
  ([slots][slot], tops / bottoms / the item's +0x58): 6 slots 0.52 0.32
  0.16 -0.01 -0.17 -0.33 / 0.40 0.20 0.04 -0.13 -0.29 -0.45 / 0 -0.40
  -0.46 -0.45 -0.37 -0.13; 5 slots 0.52 0.25 0.07 -0.12 -0.30 / 0.40 0.13
  -0.05 -0.24 -0.42 / 0 -0.40 -0.46 -0.43 -0.37. An item's +0x58 is the
  end of something the menu's tick moves its +0x54 towards (sub_000F1900).

## 14. System Link: the network game -- read from the code, seen on the PC

USA addresses.

- **The driver.** Choosing System Link's screen (sub_0009D4F0, the seed)
  builds rows whose actions (0x0009D2C0, 0x0009D310) call
  `sub_00127560(0)`, which installs the network driver: sixteen function
  pointers at 0x0049A250-0x0049A32C (most of them the transport at
  0x001B8C90-0x001B9B70, which is what calls XNet's sockets; two the
  game's own) and `[0x0039B074] = 1`.
- **A network game is up: `[0x0039A798]`** (with a twin at 0x0049A274).
  Set to 1 by `sub_00123670`, the driver's start (stored at 0x0049A264 and
  0x0049A270; called from sub_000D9990), cleared at start-up by
  `sub_00121A70` and by `sub_00126A80`, which ends a network game (from the
  menus sub_0009D210 and sub_0009DBD0, and sub_00128200).
  `sub_00127620` is "if there is a network game, end it". The code refers
  to the flag in 81 places.
- **Seen** (two copies on the PC): 1 as a host's lobby opens ("Players in
  Game") and as a joiner picks Join Game, through the lobby and the match;
  0 again when the host cancels its lobby. It does not follow the card's
  traffic: a host alone in its lobby sends one frame and then nothing until
  somebody looks for it, and a lobby with two in it about two a second, a
  match about eleven.
- **The player records hold everyone in the session.** `[0x004A46F0]`
  counts every player in the level, and the records are in the
  session's order, so on a console that joined, the first record is the
  host's player. The level's setup (`sub_001430A0`) sets each record's
  +4 to -1, then gives this console's players their numbers there (0 for
  the first) and a camera at +8. The per-player update (`sub_00126E30`)
  moves a record whose +4 is below 0 by what the network sends. VR's
  player (`ts2_vr_player`) is the record whose +4 is 0; offline that is
  the first.
- **The pause menu does not pause a network game.** The game's clock runs
  behind it (`[0x34889C]` stays 1), so VR's test for play
  (`ts2_vr_playing`) stays true and the view stays in stereo with the menu
  over the world. Its sign is its ring of health and armour arcs,
  `sub_000D1DD0`, which every page of the menu draws each frame it is up
  (its callers are the thirteen page functions from `0x000D27F0` to
  `0x000D92D0`; nothing else calls it). VR hooks it (`ts2_pause_ring`) and,
  while it is up in stereo, tells the toolkit the game's menu is up
  (`xbox_vr_set_title_menu`): the controllers are the plain pad (in play,
  A tapped is the d-pad's right, the next weapon, which in the menu is its
  next page, and the game's A, its Select, is on X), and the guns are
  drawn where the game puts them. The menu's bars are 3D drawn through a
  near plane far nearer than the world's, which the renderer's near-plane
  rule takes for the gun, so in play they went to the hand and turned with
  it; held where the game puts the gun, they are where the game draws
  them.
- **XNet is never shut down.** After leaving System Link for the main menu
  the card's registers are not touched again (the receiver stays on), so
  "the card is in use" says nothing about where the game is.
- **Used for** (`k_ts2_net`, `ts2_play_note`): the GAMEPLAY rows, the
  cheats and limb loss off while it is 1, and the VR menu not holding the
  game (`xbox_vr_network_game`). PAL's flag is not found; the card's
  traffic stands in there.

## 15. Sound: where the game places it -- read from the code

USA addresses. TimeSplitters 2 uses DirectSound's own 3D voices, but not
its listener: it places every sound relative to a camera itself.

- **The listener** is set once, at start-up (in `sub_001C65E0`):
  `IDirectSound_SetPosition` (0, 0, 0) and `IDirectSound_SetOrientation`
  front (0, 0, 1), top (0, 1, 0). Nothing moves it again.
- **A sound's place** (`sub_001C6090`): the active camera nearest the
  sound (squared distance to each camera's position; the cameras walked
  with `sub_00121900`/`sub_00121930`), then the sound minus that camera's
  eye (+0x27C), turned into the camera's view (+0x208, through
  `sub_000E6D70`), and `IDirectSoundBuffer_SetPosition(x, y, -z,
  DS3D_DEFERRED)`. The view has -z ahead (section 2), so the negation puts
  a sound ahead at +z, DirectSound's front. A sound within 0.32 m of the
  camera (squared distance at most 0.1, `[0x21BC84]`) is placed at
  (0, 0, -0.1): 10 cm straight behind the listener. No camera
  (`[0x21FF54]`, FLT_MAX): not placed.
- **When:** at a sound's start (`sub_001C6210`, from the play functions at
  0x001BA5xx-0x001BAAxx) and every frame for each sound playing
  (`sub_001C7330`, called from `sub_000220A0` and three times from
  `sub_000DDC10`, which the main loop reaches: it walks the list at
  `0x4518B4` and calls `sub_001C67C0`),
  committed with `IDirectSound_CommitDeferredSettings`.
- **Used for** 3D SOUND (the toolkit's head model,
  `xboxrecomp/src/hle/hle_dsound_3d.c`): in VR the camera's yaw and pitch
  are the head's (section 1), so the ears follow the head with no hook
  here; the toolkit adds the head's roll, and fades its model out inside
  half a metre so the sounds at the camera stay in the middle.
- **The room:** `IDirectSound_SetI3DL2Listener` with room -10000 (none),
  seen four times in the headset's log: every level is dry. Every
  3D voice still sends to the room through the XDK's default 3D mix bins.
  ROOM ECHO gives each level a room of its own by its number (`[0x4A46EC]`,
  USA): `k_ts2_level_rooms` in `src/recomp_manual.c`, checked once a frame
  (`ts2_rooms_frame`, from `ts2_present`), through `xbox_DSoundSetRoom`.
- **The levels' numbers and names** (USA, read from `default.xbe`): the
  level table at `0x2D0F48`, 0x20 each, +0 the name's text id, +4 the
  number, +0x10 the story descriptor, +0x14 the arcade one; the English
  text at `0x335EC0` (the five languages' tables listed at `0x335EA8`).
  Story and Arcade: 10 Compound, 11 Streets, 20 Warehouse (Chicago), 31
  Atom Smasher, 32 Wild West, 34 Notre Dame, 35 Dam (Siberia), 38 NeoTokyo,
  39 Spacestation, 40 Planet X, 41 Robot Factory, 45 Hospital, 46
  Scrapyard, 47 Circus; Story only, 48 Pyramid (Aztec Ruins); Arcade only,
  13 Site, 21 Chinese, 29 Pyramid, 33 Hangar, 36 Ice Station, 42 Mexican
  Mission, 43 Nightclub, 50 Ufopia, 55 Training Ground, 56 Chasm, 64 Robot
  Factory, 65 Scrapyard; then 100 MapMaker's maps (`tileset`), 101 the
  front end, 102 MapMaker's editor, 103 loading, 104 the credits, 105 the
  story's front end, 106 the intro.
- **Through walls** (SOUND OCCLUSION, `ts2_sound_occlusion`, USA): the
  toolkit asks, from inside the game's DirectSound calls, how much level
  lies between listener and sound. The points it has are DirectSound's
  (above: against the camera, z negated), so they are taken back into the
  world through the camera's view 3x3 ([+0x208]) and eye (+0x27C). The test
  is the level ray cast `sub_00020160(room, from, step, endless, hit,
  normal, room_out, skip, flags, list)`: a wrapper of
  `sub_0001FE80(1, ...)`, which walks the rooms the segment crosses
  (`sub_0001F8D0`) and in each tests the room's walls and the objects
  listed in it (`sub_00154DF0`; lists at `0x496920`/`0x496CA0` by room,
  rebuilt each frame by `sub_0014A230`). `endless` 0 makes it a segment;
  `skip` leaves out objects whose kind (+0xC) shares a bit with it (8 is
  characters, sent to `sub_00040F30`; the AI's casts to path points pass
  0x78, the camera's -3); `flags` matters only for characters; the return
  is the record hit, or 0. No material is read: the mesh test
  (`sub_0012AFA0`) tests collision groups 0 and 2 of each model, never
  group 1, with one-sided faces (`sub_000B9E20`: hit from the front only;
  group 2 of a kind-0x10000 object from both), and its hit record is
  model, part, group, cell, face. So nothing marks a surface see-through;
  a fence in a model's group 1 is not met, one in group 0 is a wall.
  Globals it writes:
  the last hit's two 0x14-byte records from `0x39B11C` (`sub_0012AFA0`,
  `sub_0012AF40`; read back with `sub_0012AF80`), and with characters
  tested `0x35666C`/`0x356670`; an object's stale rotation is rebuilt into
  it (`sub_0014D830`). Four segments a sound (eye, both ears, crown, to
  points round the sound), weighted 0.4/0.2/0.2/0.2; nothing within 1 m,
  fading out from 24 to 30 m, at most 64 segments a frame. Outdoors (open
  sky over the listener by the same cast straight up, or a room the echo
  calls open or vast) the sound end is raised 1.1 m and the answer halved.
  `RECOMP_TS2_SOUND_OCCLUSION=0` off; `RECOMP_TS2_SOUND_OCCLUSION_TRACE=1`
  logs what the segments meet (record, kind, type, room, group, distance).

## Prototype switches (all off by default)

| Switch | Does |
| --- | --- |
| `RECOMP_TS2_VR_DUMP=<file>` | per-frame records for offline diffing |
| `RECOMP_TS2_VR_TRACE=1` | state, shots per hand, weapon slot changes, owned slots |
| `RECOMP_TS2_VR_VIEW=sweep` | drive yaw/pitch with a test pattern, stick look off |
| `RECOMP_TS2_VR_AIM=<deg>` | shots go `<deg>` right of the view |
| `RECOMP_TS2_VR_SELECT=<s>:<slot>,…` | ask for a weapon slot `<s>` seconds into a level |
| `RECOMP_TS2_VR_GIVE=<slot>,…` | test: mark slots owned at level start |
| `RECOMP_TS2_VR_SNAP=<prefix>`, `_SNAP_AT=<s>,…` | dump `.data`/`.bss` |
| `RECOMP_TS2_VR_STRINGS=<file>` | write the game's strings |
| `RECOMP_TS2_VR_GUN_TEST=trace\|hide\|hide0\|hide1\|hideother` | first-person weapon: log its draws, or leave out all of it, one hand's, or the rest (6) |
| `RECOMP_TS2_VR_WRIST_TEST=1\|2` | the ring and radar under the wrist placements without a headset (2: the ring kept lit) (9) |
| `RECOMP_TS2_VR_CROUCH_TEST=1` | a fake head, 3 s low and 3 s up: the crouch pressed and the eye's lift logged (9) |
| `RECOMP_TS2_VR_HAPTIC_TEST=1` | haptics without a headset: each pulse and level change logged (9) |
| `RECOMP_TS2_MM_DUMP=<file>` | write MapMaker's 30 tile definitions in their 4 rotations (4-byte address + 0x98 each) at the first present (11) |

## Open

- Aim mode: what turns player+0x884 on (no default binding reached it).
- The first-person weapon in split screen, and weapons whose models draw in
  layers 2/1 (6).
- Split screen: everything above is player 1; the records repeat per player.
- PAL: none of the addresses; the struct offsets are expected to hold.
