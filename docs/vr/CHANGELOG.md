# Changelog

What each public build of TimeSplitters 2 VR changes. It starts with the
first public build; the history before it is not published.

## Quest 2 test (1.4.1-quest2-test1)

A preliminary test for the Quest 2 and the Quest Pro. It has not been run on
either headset yet; a short run on a Quest 3 set to draw the same way worked.

- The game can draw on the Quest 2 and the Quest Pro. Their graphics driver is
  Vulkan 1.1 and the game needed 1.3, so there was sound and no picture. On these
  headsets it now draws in a way their driver supports. The Quest 3 and Quest 3S
  draw as before.
- No anti-aliasing on the Quest 2 and the Quest Pro: their driver lacks what it
  is made with.
- If the graphics cannot start, the game closes and says so, instead of playing
  on with only sound.

## 1.4.1

- Button presses are no longer missed when the game is drawn faster than its 60
  steps a second. Reload, the quick weapon switch, crouch and a gamepad's buttons
  could be read in a frame that only draws and be over by the next step: about
  half of all presses at 120 Hz, a third at 90 Hz. On PC VR this happened with
  the default settings; on Quest only with Frame rate on Full or Auto.

## 1.4.0

- **Wild West**, **Notre Dame**, **Chicago** and **NeoTokyo** join local Arcade Custom
  on both platforms, with no unlock required, in every mode but Assault: Capture
  the Bag, BagTag, Zones, Flame Tag, Virus and the rest. See arena details: [Wild West](wild-west.md), [Notre Dame](notre-dame.md),
  [Chicago](chicago.md), [NeoTokyo](neotokyo.md).
- **Siberia Dam** can be played in every mode but Assault too.
- Quest: in Arcade matches with many bots, only the nearest are drawn in full
  detail, which takes work off the graphics chip.
- **Randomizer and MapMaker**: seeds from 1 to 999999, typed on a keypad. The
  last eight runs of each are kept with all their settings, to use again.
- **MapMaker maps**: a **Giant** size, up to 100 tiles, and **Best of** three or
  ten layouts. Making a map no longer replaces a different one of the same
  name: the old one is set aside in Deleted on the Saves page.
- MapMaker's editor takes bigger maps before its memory meter is full, and
  counts what the game never checked. In System Link, everyone needs this
  version to play a map past the old limit.
- Liquid from shot barrels, such as Chicago's whisky, stays in the world and no
  longer follows the view.
- **Gun angle**: tips the gun up or down in your hand, up to 45 degrees each
  way, for guns that point too high with the wrist held straight:
  Weapons > Position in hand. Shots, laser and scopes follow it. 0 is as before.
- **Mounted guns** can be aimed with the turning stick while you look around
  freely: Weapons > Mounted guns > Turret control.
- Getting on a **mounted gun** no longer hangs with the stick still turning you.
  Before, it only worked if you were already facing the way the gun wanted.
- **VR menu**: once you use a stick, it keeps the highlight until you point
  somewhere else or pull a trigger. On PC VR the pointer is steadier. Aiming
  guns is unchanged.
- Arenas made from Story levels, **Siberia Dam** included, now default to that
  level's own weapons.
- PC VR: **Smooth movement** (Graphics page, on by default). At 72 Hz and
  above, characters, doors and your own walking and turning are drawn between
  the game's 60 steps a second. Before, only your head and hands moved in
  every frame.
- PC VR: **Extra CPU threads** (Graphics page, on by default) share the
  game's drawing work between more processor cores, for a steadier 90 or 120.
- PC VR: **Show on monitor** (Menu & screen page, on by default) shows what your
  left eye sees in the game's window, for recording or for people watching.
- PC VR: ray traced shadows, reflections and bounced light fade in and out
  instead of switching, and one slow frame no longer turns them off. When they
  do not fit, they wait longer before each new try.
- PC VR: ray traced reflections and bounced light no longer draw pale streaks
  and smudges on walls and ceilings near lamps and lit windows, as in Chicago.
- PC VR: starting the game no longer stalls while the headset is off or not
  showing it.
- [Full release notes](../../release/notes/v1.4.0.md)

## 1.3.0

- **Siberia Dam** joins local Arcade Custom Deathmatch and Team Deathmatch
  on both platforms, with no unlock required. See [arena details](siberia-dam.md).
- The VR menu keeps tracking head movement while single-player levels are paused.
- Quest saves graphics settings more reliably and shows Robot Factory
  cutaways on a virtual screen.
- PC VR adds directional lighting, shadows, optional ray tracing and High,
  Ultra and Cinematic presets. The Windows launcher has a new layout and icon.
- [Full release notes](../../release/notes/v1.3.0.md)

- Both builds reuse recent Vulkan pipelines and save pipeline cache
  snapshots on the virtual screen. Level reports show how many frames
  arrived one refresh apart at full rate, how many ran at the held rate,
  and how many extra display intervals were lost.
- Quest queues repeated HUD passes and skips redundant rendering commands.
  At 120 Hz, automatic clocks respond to short bursts of work and keep
  more CPU capacity in reserve. Manual clocks and thermal limits still apply.
- PC VR prepares lighting shaders in the background in the front end.
  At 120 Hz, a nearly ready frame can still reach the headset when the
  GPU has room. Auto retries full rate sooner after a long stable run.
- A 120 Hz display can show either native frames or a combination of game
  frames and synthesized frames. Quest's Steady 60 with SpaceWarp targets
  60 game frames per second at 120 Hz.

## 1.2.1

- PC VR: while the game works on its next frame, a thread of its own keeps
  giving the headset a frame on every refresh (the last images again, turned
  with the head by the compositor) and hands the refresh the game's frame is
  due in back to the game. A game frame takes longer than one refresh at
  120 Hz on a PC, so refreshes went empty and the game's 60 frames a second
  were shown unevenly. `vr_frame_pump 0` turns it off.
- PC VR: the Vulkan queue shared with the OpenXR runtime is held by one lock
  round submits, presents, xrBeginFrame and xrEndFrame.
- PC VR: the log reports how many frames a second the runtime really gives,
  and warns when that is not the rate it reports (for example a streaming
  app whose video encoder cannot keep up).
- Quest: no changes.

## 1.2.0

- PC VR: the game runs on Windows with a PC VR headset through OpenXR
  (tested with Virtual Desktop and SteamVR), with the same VR menu, controls and
  settings as on the Quest. The Quest APK and the PC download share one
  release and one version number from now on.
- PC VR has its own Graphics presets (Low, High, Ultra: eye resolution
  1.0x, 1.4x and 1.8x), NVIDIA anti-aliasing, and an Auto frame rate that
  matches the headset while the PC keeps up and holds an even 60 when it
  cannot.
- PC VR draws the game's own lights; the LIGHTS choice is hidden there
  until the VR lights are ready on the PC.
- PC VR keeps its files beside the program: `saves\`, `mapmaker\`,
  `settings\` and `cache\`. On the first start it copies anything an
  earlier run kept in AppData. MapMaker's copies are named with when the
  map was made (`<name> yy-mm-dd-hh-mm-ss.mkr`).
- PC VR: the menus name the PC where they named the Quest (KEEP ON PC,
  PC Storage).
- WHAT'S NEW: the update notice and ABOUT's Update to latest open a window
  over the menu with the notes of every release since the installed one.
  Nothing is downloaded until INSTALL; NOT NOW (or B) closes it, the stick
  scrolls. On the PC, INSTALL saves the PC download into `updates\`
  beside the program.

## 1.1.13

- Gameplay AMMO defaults to Normal again. It was kept in the menu's
  settings file as `title_ammo`, the name MapMaker's ITEMS AMMO is kept
  under too, so MapMaker's Normal (2) was read back as Endless: every
  saved menu gave endless ammo. Its row is now kept as
  `title_gameplay_ammo` (an earlier choice of No reload or Endless has to
  be made again).
- The Randomizer's MUSIC shared `title_music` with MapMaker's MUSIC and is
  now kept as `title_randomizer_music`.
- The toolkit lets a title give a row its own saved name
  (`xbox_vr_row_saved_as`), and says in the log when two rows are kept
  under one name.

## 1.1.12

- Faster frames on the busiest maps (Ice Station with the most bots). The
  extra faces drawn on held guns were looked for in every gun draw every
  frame; each draw is now searched once and the answer kept. The VR
  lights stay queued when the game copies the screen, so they no longer
  split the frame into extra passes.
- The laser sight follows the gun as the game moves it about the hand (a
  reload's dip and return, a draw), from where the gun rests. With a pair,
  each laser follows its own gun.
- Story: the red the game puts over the view at a death is left out in
  VR. Drawn through the game's 2D batch it reached the headset only in the
  odd frame, so it flashed instead of fading in. Arcade is unchanged.
- Android: a disc image may be deleted after the first build. When the
  chosen `.iso` is gone, the game starts from the files unpacked from it,
  and a rebuild after an update builds from them; setup comes back only if
  those are missing too.
- Sound through walls: each sound is checked every 250 ms instead of every
  100 ms (the change glides over 200 ms anyway).
- Ambient occlusion is removed from the graphics menu.

## 1.1.11

- Story cutscenes keep in step with their sound. In VR the picture was
  stepped by the game's own frame count, which ran fast against the
  headset's timing (worst at 72 and 90 Hz), so it drifted ahead of the
  soundtrack. Cutscenes, the front end and the pause menu are now stepped
  60 times a second by the clock, as gameplay already was.
- The VR menu's "Update available" notice is placed between the controls
  along the foot instead of over them.

## 1.1.10

- The Minigun's rod under the barrels and its ammo feed are closed, as are
  its grip, carrying handle and side rails.
- Sounds behind walls are muffled and quieter, with their echo still heard
  round the corner. Outdoors the muffling is gentler, as low ground and
  open space let more through.
- Distant sounds fade out more gently, so gunfire and voices across a level
  stay audible at mid range; nearby sounds are no louder than before.
- Moving between rooms changes the echo smoothly, with no clicks.
- The pause menu's OPTIONS page has its three entries evenly spaced and
  centred, as the game spaces its other pause pages.
- In VR the game's own messages name the Quest: saves go to "Quest
  Storage", memory card messages read "Quest Storage (Cards)".
- The Soviet S47 is held at three quarters of the game's size, as it was
  far too large in the hand.
- The Minigun's right side is complete, mirrored from its left.
- After a death in Arcade and multiplayer, the triggers no longer skip the
  death camera, so firing as you die no longer respawns you before you see
  who killed you. A or X still skip it, after the first second and a half.
- The end-of-level screen opens straight onto the virtual screen, instead
  of sliding in over the 3D world first.
- The "VR" under the logo no longer peeks over the top of the menus as a
  menu screen changes.
- Your own character's sounds, such as pain and death cries, now follow
  your head instead of staying where they started.
- 3D sound is always on: the setting is gone and every sound is heard
  through the measured ears. Far sounds are duller and echo more, volume
  changes no longer click, and sounds stay put as you lean or turn your
  head.
- Your gunfire comes from the gun in your hand, and each gun of a pair from
  its own hand.
- The echo changes with the room you are in: small rooms sound tight, open
  areas and huge spaces nearly dry, and it fades smoothly between rooms.

## 1.1.9

- Held guns are more solid: the grip covers now match the game's own
  drawing, gaps on several guns are closed, fifteen barrels have a dark
  bore, and the Temporal Uplink's case is closed at the back.
- The build screen says the translation step takes a few minutes.

- Updates build the game again much faster. The headset keeps the last
  build's translation and compiled files, and only redoes what changed: an
  update that changes no game code starts straight away, a change to the
  game's hand-written code takes about ten seconds instead of about five
  minutes, and one that adds or removes a hook skips the first stages of
  the translation. The first build after installing this one is a full
  build.

## 1.1.8

- The update notice on the VR menu's foot is a link button: selected, it
  downloads and installs the newer release (the headset asks to confirm),
  and the menu goes to ABOUT, where Update to latest shows the download.
- Hits on objects are no longer written to the log.

## 1.1.7

- The VR menu says when an update is out: the app asks GitHub for the
  latest release as it starts, and a newer one shows in orange along the
  menu's foot, pointing at ABOUT's Update to latest.

## 1.1.6

- **Update to latest** on the VR menu's ABOUT page: it checks GitHub for a
  newer release and, pressed again, downloads it and installs it over
  this one (the headset asks to confirm). Saves and settings stay.

## 1.1.5

- Neo Tokyo's switch that eliminates the Timesplitter works: it made its
  sound and stayed on, so the level could not be finished (a game function
  it calls had not been translated).

## 1.1.4

- Gun size is 0.75 by default (it was 1). A size already saved from the
  menu is kept; the Weapons page's Defaults sets 0.75.

## 1.1.3

- The VR menu tidied: no line under each page's name; the Screenshot
  button is gone, and Quit game is in its place in the top bar.
- The scope's lens rows (size, up, back) are off the Weapons page for now.
- Weather on lens, Off, also leaves out the weather's mist: in rain and
  snow it was painted flat across the view and turned with the head.

## 1.1.2

- The project's address on GitHub along the VR menu's foot, between the
  controls.

## 1.1.1

- Security cameras and the security guns turn by the stick only; turning
  them by pointing at the picture is off until it is reworked.

## 1.1.0

**Looks**
- "VR" under the 2 of the front end's logo, laid over the game's own logo
  as it loads (`RECOMP_TS2_LOGO_VR=0` leaves it as the disc has it).
- The VR menu redesigned: pages regrouped, page actions pinned, a taller
  panel, the system font, the game's mark in the top bar, and a grab bar
  to move the panel.

**Playing in VR**
- The Homing Launcher's lock-on markers drawn at their targets, with their
  opacity on the HUD page.
- Screens on props and the Uplink's map drawn in place and kept sharp.
- First-person cutscenes and phone scenes wait for you to be in place.
- The death camera can be skipped with A, X or either trigger.
- Crouch and use can be swapped (GAME page, HANDS).
- System Link: your head and hands go to this console's player; the pause
  menu works with the controllers, and the guns are held still while it is
  open.

**Fixes**
- Two USA functions the game called but the lift had missed: the flying
  Splitters' and one of the characters' AI.

**Performance and tools**
- Foveation only on passes that begin with a clear.
- Crash reports and Collect logs on the menu, and a frame-rate line per
  level.

## 1.0.0

The first public build. TimeSplitters 2 (the USA Xbox release, from your
own disc) in stereo on the Meta Quest 3 and Quest 2, built on the headset
from your disc.

**Playing in VR**
- Levels and their in-engine scenes in stereo, drawn in one pass for both
  eyes; menus, loading screens and cutscenes on a large virtual screen that
  opens where you are looking.
- The gun in your hand, aimed by the controller; two guns, one in each
  hand, each with its own trigger, second fire and reload.
- Two hands on the gun, flick to reload, a laser sight, punching with your
  own hands, and hitting with the gun in hand.
- Mines, TNT and bricks thrown by the arm, at the hand's own speed.
- Gun effects at the gun in your hand: its muzzle flash, its particles,
  and the plasma autorifle's overheat steam at the end of its barrel.
- The sniper rifle's, Vintage Rifle's and Crossbow's scopes as lenses on
  the gun; the SBP90's screen sight and the Lasergun's dot sight.
- A hand weapon wheel (hold A).
- The HUD on the guns (ammo), on the wrist (health and the radar) and ahead,
  on a layer of its own so it stays sharp.
- Snap or smooth turning, a comfort vignette, crouching by crouching, and
  stepping in the room moving you in the game.
- 3D sound heard through a measured dummy head's ears (above, below,
  ahead and behind), with each level's own room echo.
- Haptics: each shot's kick, and both hands when you are hit.

**The VR menu** (click both sticks, or the VR MENU card beside the
virtual screen)
- GENERAL, GUN, HUD, GRAPHICS, GAMEPLAY, RANDOMIZER, MAPMAKER, NETWORK,
  SAVES and ABOUT pages, with a pointer and the sticks; every change kept
  for the next start. Page Lock and Page Defaults on every page.
- Presets for the Quest 3 and Quest 2, picked for the headset at the first
  start: 120 Hz with the game held to a steady 60, SpaceWarp and dynamic
  resolution.
- Lighting drawn for VR: each light's glow at the lamp in the world, light
  pools, screen-space shadows and ambient occlusion, cut back by a governor
  when the GPU cannot hold 60.
- GAMEPLAY: game speed, damage, ammo, enemies' health, reactions and aim,
  and the game's own cheats without unlocking.
- A Story randomizer: weapon sets, weapons and pickups shuffled,
  enemies from other levels, their numbers and toughness, supplies,
  a level twist (one of the game's own cheats, or every enemy one
  character) and shuffled music; Mild, Wild and Chaos presets.
- A MapMaker arena generator whose maps play in Arcade with bots:
  presets for a kind of game and a number of players, mirrored maps,
  fair starts, and one-player Story missions (hunt, fetch, or both).
  Every map is checked for places one cannot walk back from.
- Saves managed from the menu: delete, restore and back up.

**Fixes**
- The pause menu's face-button icons the right way up (the game's
  button sheet has them upside down).
- The game runs in a process of its own, apart from the setup and
  build screens: started straight after the first build, it was
  sometimes silent until it was restarted.

**Not yet**
- The PAL release: a PAL disc is told it is not supported yet.
- System Link with a headset is built but not yet tried (experimental).
