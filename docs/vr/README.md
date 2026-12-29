# TimeSplitters 2 VR (Meta Quest 3)

TimeSplitters 2 on the Meta Quest 3, in stereo, with the gun in your hand
and a weapon wheel at the hand (as in Half-Life: Alyx). It is built on split2-recomp (the
game statically recompiled from your own disc) and its toolkit,
xboxrecomp, which is vendored in `xboxrecomp/` so the VR changes to the
renderer live in this repository.

**Bring your own game.** Nothing here contains game code or data. The APK
asks for your own disc image or folder on the headset and builds the game
there, as the upstream Android release does.

## How it works

| Piece | Where | What it does |
| --- | --- | --- |
| OpenXR runtime | `xboxrecomp/src/vr/vr_openxr.c` | The Khronos loader, a Vulkan session (`XR_KHR_vulkan_enable2`), the Touch controllers, swap chains, 120 Hz with the game at 60, the composition layers |
| Vulkan hooks | `xboxrecomp/src/d3d/rhi_vulkan.c`, `rhi_vulkan_xr.h` | The runtime makes the renderer's instance and device; no window swap chain; XR images wrapped as render targets |
| Stereo (single pass, the default) | `xboxrecomp/src/d3d/d3d8_device.c` ("Single pass"), `d3d8_vr_eyes.h`, `src/vr/vr_core.c` (`vr_core_eye_clip`) | The eyes are located before the game draws, and the game's own frame draws both: the scene is a two-layer image drawn with Vulkan multiview, and each draw's vertex stage carries its clip position into each eye's (`K = P'eye * eye * [gun] * P^-1`, from the draw's own c60-c63). The HUD's 2D goes onto its own layer (below); other 2D is the same in both eyes |
| Stereo (`vr_single_pass 0`) | `xboxrecomp/src/hle/hle_d3d8_interp.c`, `src/vr/vr_core.c` | Every frame's draws are kept (the frame-interpolation recorder) and drawn again for each eye, with the projection register (c60) replaced by the eye's lens frustum and every model-view (c64-c75) moved into the eye. The game's own frame is not drawn |
| The HUD's own layer | `xboxrecomp/src/d3d/d3d8_device.c` ("The HUD's own layer"), `src/vr/vr_core.c` (`vr_core_hud_layer_draw`), `src/vr/vr_openxr.c` (`hud_layer_next`), `rhi_vulkan.c` ("the side list") | Each piece of the game's HUD (ahead, each gun's ammo counter, the wrist's two slots) is drawn into its part of one 2048x1024 image of the runtime's instead of the eyes' pictures, on a secondary command buffer played as the frame is shown, and shown as a quad: ahead fixed to the head (the view's space), the others in the room where their planes are. The compositor places them for every headset frame, so the HUD stays sharp under reprojection, SpaceWarp, dynamic resolution and foveation. `vr_hud_layer 0` draws it into the eyes, as before |
| Passes (`vr_single_pass 0`) | `xboxrecomp/src/d3d/d3d8_device.c` | Eye passes skip the HUD's 2D; a HUD pass draws only it, onto its own head-locked panel; the crosshair is not drawn |
| Panels | `xboxrecomp/src/d3d/vr_draw.c` | The HUD panel's transparency; the hand wheel |
| Controls | `xboxrecomp/src/vr/vr_core.c` | The Touch controllers as the Xbox pad, rumble as haptics, the wheel |
| TS2's part | `src/recomp_manual.c` ("TimeSplitters 2 in VR"), `config/<region>/overrides.inc` | Which frames are a level (stereo) and which the front end (virtual screen), the camera culling wide enough for the headset, which 2D is HUD and which is hidden |

Menus, loading screens and cinematics use the virtual screen by default.
Gameplay is in stereo. Robot Factory's scripted third-person cutaway
uses the screen even though the game reports the gameplay camera.
The experimental SCENES setting can still keep a supported shot in
first person.

## Controls (in a level)

The scheme follows GoldenEye VR's.

| Touch | Does |
| --- | --- |
| Right trigger | Fire |
| Left trigger | With two guns, fires the left gun; with one, nothing (the left hand steadies the gun) |
| Left stick | Move |
| Right stick | Turn (the game's own turn, or snap: `vr_snap_turn`) |
| Turning stick while mounted | In **Weapons > Mounted guns > Turret control**, choose **Stick** to aim independently of where you look. The gun hand's stick moves the red dot. Release it to hold aim. Adjust **Turret speed %** and **Invert turret Y** under **Turret stick**. **Head** keeps the original controls and is the default. |
| A | Next weapon: the game's d-pad right (`vr_bind_a_tap`) |
| B | Reload: the game's Y (`vr_bind_b`); with two guns, the right gun's (WEAPONS page: TWO-GUN RELOAD on Both on B, both) |
| X | Activate / use: the game's A (`vr_bind_x`) |
| Y | With two guns, reloads the left gun (unless TWO-GUN RELOAD is on Both on B); otherwise nothing (`vr_bind_y`: TimeSplitters 2 gives it no pad button) |
| Right grip | Second fire (the S47's grenades): the right gun's with two guns (`vr_bind_rgrip`) |
| Left stick click | Crouch (`vr_bind_lclick`) |
| Menu | Start (pause) |
| Both sticks clicked | The VR menu: pauses the game (below) |
| Hold the Meta button | Recentre |
| Left grip, two guns | The left gun's second fire (the left S47's grenades) |
| Left grip on the barrel | Two hands on the gun: it points from your gun hand through your other hand, for a steadier aim (GUN page: TWO HANDS) |
| Flick the gun down | Reload, the right gun's with two (GUN page: FLICK RELOAD). With PUNCH on Motion, a tenth of a second later, and not when the flick is a hit coming down (the hand moving faster than 1.8 m/s, or a punch or swing within 0.3 s) |
| Hold the trigger, throw, let go (a mine, TNT or a brick in hand) | Thrown at the hand's own speed and direction as it is let go (TimeSplitters 2, WEAPONS page: THROWING, By hand or Trigger). Let go without throwing, and it goes the game's way, where the hand points; a remote mine still goes off with the grip |
| Unarmed, throw a punch | PUNCH MOTION (the default): a fist is on each hand all the time, and a punch thrown with either hand punches with that arm and lands where the fist goes; the triggers do not punch. PUNCH NATIVE (GUN page): the game's own punching, from the trigger |
| Gun in hand, jab it forward or swing it across | GUN MELEE (GUN page, on by default, with PUNCH MOTION): a jab (as fast as a punch) or a swing any way in front of you (faster: 2.5 m/s, so bringing the gun round to aim is not one) -- the gun hits what it meets as a punch would -- the game's own hit and damage, double from behind, and in Story an enemy that cannot see you is knocked out |

With one gun, only the right hand fires: the trigger, and the grip for the
gun's second fire (the S47's grenades); the left hand only steadies it. With
two, each hand does the same for its own gun -- its trigger fires it, its
grip fires that gun's second fire -- from the pair's shared ammo -- and
B (or a flick) reloads the right gun, Y the left (or B both: GAMEPLAY,
TWO-GUN RELOAD). A and B follow the profile's own buttons for the game's
next weapon and reload, whatever control setup it uses.

The Touch controllers have no d-pad and no Back, and in a level the face
buttons are the shooter's. The game's own screens that take only the d-pad
-- the handheld's retro games (hold B with the handheld: Anaconda) and
MapMaker -- are on the virtual screen, where the left stick is the d-pad.
Nothing presses Back. (In earlier builds the left grip held was a "plain
pad" for these screens: its stick the d-pad, the buttons the pad's own,
Menu as Back.)

### The game's menus

On the game's own menus (the screen in front of you), point with the gun
hand: a white dot shows where. On a list, the highlight follows it row by
row, and the trigger picks the row (the game's A). The buttons and sticks work as before. Only lists with a
highlight bar follow the dot; elsewhere the trigger is the game's own.
In MapMaker's editor the game's own cursor goes where the gun hand points
(no dot), and the trigger is A there (Place Tile), held while held. The
other hand's stick is the d-pad there: left and right change the category
(Tile, Item, Light ...), up and down move through lists, held it repeats.

Looking through a camera (Siberia's security consoles, the security guns),
its picture is on a screen in front of you, fixed in the room. The stick
turns the camera, as on the console, and the trigger fires. (Turning it by
pointing the gun hand at the picture is off for now while it is reworked;
`RECOMP_TS2_VR_CAM_POINT=1` turns it back on.)

The GUN page also has LASER SIGHT (off by default): a red beam from the gun's
muzzle along its aim. It moves with the gun as the game moves it in the hand
(a reload's dip and return, a draw), and with a gun in each hand each beam
follows its own gun. Shots kick each hand by the gun's size, and being hit
buzzes both hands. A muzzle flash the game draws at its own gun goes with
the gun in your hand (only a batch of sprites that is all at the muzzle: a
fire whose middle happens to be there stays where it burns).

### The VR menu

Click both sticks, or point at the VR MENU card to the right of the
virtual screen and pull the trigger. A wide panel opens in front of you.

On Quest in single-player gameplay, the world and sound pause while
both eyes keep drawing the level as you look around. The panel stays
where you opened it. Select Resume to continue. During level startup,
scripted views and other special cameras, the menu holds the last
picture. System Link matches keep running. To compare with the old pause,
set `RECOMP_TS2_VR_PAUSE_REDRAW=0` in `files/recomp_env.txt`.

To move the panel, point at the bar under it and hold the trigger or grip.
The panel follows your hand and turns to face you. Release it to save
its new position relative to where you look. Recentre puts it back ahead. The top bar's mark at the left is the title's own
(`xbox_vr_menu_icon`; TimeSplitters 2 passes its app icon, made by
`scripts/make_menu_icon.py`), or a clock without one.
Its pages are down its left
side, the current one in cyan, with Resume at the foot; the page's title
is at the top, and its rows are in cards under their headings, in two
columns where they fit, each with its own control: a switch, the choices
side by side (the one set filled), a slider with its value, or the value
between arrows where there are too many choices to show. The column on
the right says what the highlighted row does and what it is set to now
(ABOUT THIS SETTING), or what the page is for; a page with a picture (the
MAPMAKER page's last map) shows it there, above. GENERAL, MENU PANEL sets the
panel's size, and (advanced) its distance and shape (Flat, or Curved round
you where the headset can show one). Once a stick is used the pointer's dot goes, and the stick keeps the
highlight until you point somewhere else or pull a trigger (that pull only
brings the dot back). On PC VR the pointer is steadied
(`RECOMP_VR_POINTER_STEADY`, 60 by default, 0 for none); aiming guns is not.
Either stick up and down picks a row (the
picked one is ringed in cyan; a long page scrolls to keep it in view), a
firm push left or right changes it (well to the side, more sideways than
up or down, the stick not pressed in), A acts on it, B (or both sticks
again) closes it. With the pointer, the trigger on a row's own control (its
switch, choices, arrows or slider) changes it, and on its name only picks it
out; a button row acts on its name too. A trigger pulled pointing away from
the panel only closes the menu from Resume, and for half a second after the
menu opens nothing changes, so a row is not changed by accident. Each
change in the log says what made it, as `[VR] menu: Preset: Quest 2 (A)`.
The first row is the page list (left and right change the page) and the
last is Resume, which is picked when the menu opens; the grips flip pages
from any row. A page longer than the panel has a wide scroll
bar at its right: point at it and hold the trigger or the grip to grab
it, then move the hand up and down (grabbed by its thumb it moves from
where you took it; grabbed on its track the thumb comes to the hand). The
rows stay where you leave them until the stick moves the highlight. The
text is the headset's own system font.

The pages are in three groups down the rail, a line between them: setting
up VR (GENERAL, GUN, HUD, GRAPHICS), the game's own (GAMEPLAY, the title's
pages, NETWORK, SAVES), and DEVELOPER, which has a tab only with
`vr_dev_menu=1` in `vr_menu.conf`. A game's rows can sit on the toolkit's
own pages beside the rows they belong with (`XBOX_VR_PAGE_GENERAL`, `_HUD`,
`_GAMEPLAY`, `_SAVES` in `xbox_vr.h`): TimeSplitters 2's sound, crouch
button, HUD border, weapon change and cheats are, rather than on tabs of
their own.

**Advanced settings.** The finer rows (most of the
lighting and the picture's grade, the clocks, MapMaker's layout and more)
are hidden on a fresh install. GENERAL's Advanced settings shows them on
every page (`vr_menu_advanced`), and every page that has any ends with a
row that does the same: "Show 12 advanced settings", or "Hide advanced
settings" once they are shown. A game marks its own rows so with
`xbox_vr_page_advanced`, and shows rows only in one mode of a choice with
`xbox_vr_page_shown_when` (NETWORK's hosting and joining rows).

Without a headset, `RECOMP_VR_MENU_PREVIEW=<folder>` on the PC build writes
every page as a picture (`menu_<page>_<r|f|l|p|g>.bmp`: Resume, the first
row, the last row and the page list picked, and the scroll bar held
halfway; `RECOMP_VR_MENU_PREVIEW_DOT=<x>,<y>[,held]` moves the first-row
picture's pointer, in the panel's 1440 x 900 units, and `held` draws the
arrow button under it as a trigger holds it) about five seconds in, and
the rail of pages with more tabs than
fit (`menu_rail_e.bmp`, `menu_rail_h.bmp`: scrolled to the last tab, and
its scroll bar held). The rail scrolls, with a scroll bar of its own
beside the tabs, once there are more pages than fit (thirteen do).

**The panel's layout.** A bar across the top holds the game's name, where
you are (the page's group and name) and three buttons: Recentre, Quit game
(red) and Resume (orange; the menu opens on it). The rail of pages down the left
is in three groups: SETUP (Comfort, Controls, Weapons, HUD, Graphics, Audio,
Menu & screen), GAME (Rules, the title's own pages -- in TimeSplitters 2
Cheats, Randomizer and MapMaker -- and Network) and INFO (Saves, About,
and Developer when it is on). Over the page, a bar that does not scroll
holds **Lock page** and **Page defaults**. The page's name comes first, then
its rows in one column, in sections under orange headings. A section's
less-used rows are folded under a "Show N more" button at its foot ("Show
fewer" folds them again; a section opened stays open until the game closes). The
column at the right says what the highlighted row does, what it is now
and, for a row of choices, every choice, the one set in orange. Orange
marks what is set or chosen (a switch on, a picked option, a slider's
fill, the page shown); the cyan ring is only the highlight. The controls
are along the foot, with the project's address on GitHub between them.

**Update available.** As the app starts it asks GitHub for the latest
release, in the background (the release page's address, no more than any
browser's request; it never holds up the start). When the release is newer
than the app, the foot says so with an orange link button ("Update
available: v1.1.8 - select to install", underlined, filling as the pointer
goes over it), before the address, which gives way where both do not fit.
Point at it and pull the trigger: the menu goes to ABOUT, where
Update to latest shows the download, and the headset asks to confirm the
install. No answer -- no
network, or the repository not public -- shows nothing. A build made
with `TS2VR_UPDATE_CHECK=` (empty) never asks.

**Lock page and Page defaults.** Lock page turned on (the button turns
amber and reads Unlock page) keeps every row of that page as it is: the
stick, A, a row's trigger, the arrow buttons and the sliders change
nothing, and the hand buzzes once (`[VR] menu: page ... is locked: ...
left as it is`). Turning pages, Show N more, Recentre, Quit and
the save pickers still work. Page defaults puts every row of the page back
as the start had it before the menu's own choices were read: the settings
file, `recomp_env.txt` and the environment still count, `vr_menu.conf` does
not. Folded rows and the wrist's are included. "Locked" shows beside it
while the page is locked, and "N changed" for a few seconds after a press.
Each page's lock is kept in `vr_menu.conf` (`vr_page_locks2`, a bit a page
in the rail's order; an older `vr_page_locks` is read once and carried
over, GENERAL's lock going to each page made from it). The lock keeps a
setting such as heat haze from being turned off by accident.

The table below still names the pages as they were before the split:
GENERAL's rows are now on **Comfort** (turning, moving, crouching),
**Controls** (hands, haptics, the button test and controls reset),
**Audio** (the game's volumes and subtitles, sound around you) and **Menu &
screen** (this menu's and the big screen's place and size); GUN is
**Weapons**, with Throwing and Two-gun reload; GAMEPLAY is **Rules**; the
game's cheats have a page of their own, **Cheats**.

| Page | Rows |
| --- | --- |
| GENERAL | MOVEMENT & COMFORT: Snap turn (off, 30, 45, 90 degrees); Turn speed (smooth turning, degrees a second); Comfort vignette (off, low, high: the edges of the view darken while you smooth-turn or move with the stick); Steps move you (on, the default: stepping or leaning in the room moves you in the game, through the game's own walls, so your head stops at a wall instead of going into it; off: the head moves freely about where you stand, as it did in earlier builds, and can look through walls); Crouch by crouching (on: crouching down crouches in the game; recentre standing up); the game's Crouch button (TimeSplitters 2, USA: Toggle, Hold, the left stick's click); Crouch depth (advanced: 15 to 60 cm, with how low the head is now). HANDS: Gun hand (right, left: `vr_left_handed`, the buttons swapping with it); Haptics (off, low, normal, strong). SOUND: 3D sound has no row: it is always on in the headset, through measured ears (each sound reaches each ear through a real dummy head's measured ears, which tell above and below and ahead and behind; the far ear hears it a moment later; tilting the head tilts the ears). A saved `vr_3d_sound` of 0 or 2 from an older build is read as 1, and 1 is what is saved; `RECOMP_VR_3D_SOUND=0` (left and right by loudness) or `=2` (the round head) in the environment brings the others back for comparison only. With it: a far sound loses its highs (a low-pass open at the sound's minimum distance, about 4 kHz at its maximum; `RECOMP_DS3D_DISTANCE_LOWPASS=0` for comparison), sends a little more of itself to the room echo than its dry sound falls (`RECOMP_DS3D_DISTANCE_WET=0`), and, with one player on the console, is placed by the head as it is when heard, its lean and its latest turn and tilt included (`RECOMP_DS3D_HEAD_NOW=0`); the Quest's own sound only, not the PC's. Room echo (`vr_room_echo`, on: each level the echo of its kind of place, which the game itself does not have; off: dry, as the game was made), then the game's own sound rows (TimeSplitters 2, USA: the game's own values kept in its profile: Music volume and Sound volume, 0 to 16, heard as they change; Subtitles; and, advanced, Game music and Game sounds, off or on). MENU PANEL: Size (70 to 130%, 90 at first); Distance (advanced: 0.6 to 1.6 m, 0.9 at first); Shape (advanced: Flat; Curved, a part of a cylinder round you at its distance, where the headset can show one, "not supported" beside it where not). VIRTUAL SCREEN (advanced), where the game's menus and cutscenes are shown: Screen distance (1 to 6 m, `vr_screen_distance`) and Screen size (30 to 110 degrees across, `vr_screen_width`). Then Advanced settings (hidden, shown), Recentre view and Quit game (buttons; Quit game asks to be pressed again) |
| GUN | POSITION: Gun size (0.5 to 2 times, 0.75 by default); Gun angle (45 degrees down to 45 up, a degree a step, 0 by default: tips the gun in the hand, for a wrist held straight; shots, laser and scope follow it, fists and the wrist HUD do not; `vr_gun_angle`); Gun back / up / right (a centimetre a step). HANDLING: Two hands; Hold breath (off, 3, 5 or 8 s rest: with a scope up, the gun hand's stick held in steadies the aim); Laser sight (from each gun of a pair); Flick reload; Punch (Motion: punch with your hand; Button: the game's own punch); Gun melee (needs Punch on Motion); and, advanced, Shot spread (auto, aimed, game, none), Gun sway and Arm sway (the game's own bob as you walk). |
| HUD | ON THE GUNS: Ammo on gun (off, on gun), Ammo counter size (50 to 200%); ON THE WRIST (the game's health ring and, in Arcade, its radar, on the off hand's wrist): Wrist HUD (off, raised to look, always), Health size and Radar size (50 to 200%), Health wrist and Radar wrist (off hand, left, right: the radar can go on the gun hand's wrist), When lowered (hidden, in view), and, advanced, Along the arm, Above the wrist, Wrist side (back, inside); AHEAD: HUD distance, and the game's HUD border (TimeSplitters 2, USA: Normal, Small) |
| GRAPHICS | PRESET: Preset (Quest 3 and Quest 2, the headsets' own: the one for the headset the game runs on is what a first start uses, and each sets how the frames are paced as well as the picture -- 120 Hz, FRAME RATE Steady 60, SpaceWarp On, dynamic resolution on; then battery, balanced, quality, which leave the pacing as it is; custom once a row below is changed; mine once a slot is loaded). FRAMES: Last gameplay (new game frames per second and display Hz during the last full second of stereo play), Refresh rate (the headset's own rates); the game's Frame rate (TimeSplitters 2: Steady 60, Full, Auto); SpaceWarp (`vr_spacewarp`, off or on here: at 120 Hz with the game held to 60, the headset makes every other frame; the motion-vector modes are on the DEVELOPER page; turned on in a session that began without it, it says "next start"); Dynamic resolution (`vr_dynres`, on by default: the eyes' scene drawn smaller, down to 0.85 of each side (`vr_dynres_min`; 0.75 can be asked for), when the GPU falls behind the game's 60 frames, and larger again when it has room; "now 85%" beside it while it is smaller; only while the eyes are drawn straight to the headset, so whole with the scope up or the menu open). SHARPNESS: Eye resolution (`vr_eye_scale`, 0.6 to 1.5 of the headset's recommended size; above 1 is supersampling, the antialiasing the eyes get; takes effect at the next start); Anti-aliasing (`vr_msaa_v2`, off / 2x / 4x, off by default (4x cost the frame rate in the headset): the eyes' scene drawn with that many samples a pixel and smoothed in the GPU's tile memory as each pass ends, so it costs little memory traffic; takes effect at the next start; "not supported" beside it where the headset's driver cannot); and, advanced, Texture filter (anisotropic, off to 16x), Foveation (Off / Low / Medium / High / Auto, the edges of each eye shaded at half and a quarter of the resolution, through a fragment density map; NOT SUPPORTED beside it where the headset's GPU cannot), Supersampling and Sharpening (off / normal / quality). Sharpening also offers Auto on Quest, which uses normal sharpening during reduced-resolution stereo play when the compositor and headset have headroom. LIGHTING: Lights (VR / GAME: VR draws each light's glow itself, at the lamp in the world, in each eye and hidden behind walls; GAME uses the game's own flat glows); and, advanced, Light glows (on / off), Light pools (on / off: with LIGHTS VR, each light also lights the walls, floor and ceiling around it), Light shadows (on / off: what stands between a light and a surface keeps it dark, screen-space). PICTURE (the old VISUALS page): Look (default, bright, vivid, cinematic, warm, cool; custom once a value below is changed); Brightness; Gamma (above 1 lifts the dark); and, advanced, Contrast, Colour (saturation), Warmth (cool to warm), Heat haze (`vr_haze`: VR, the default -- each flame, burning body or hot barrel shimmers at its own place in the world, sharp in each eye and hidden behind walls -- or Game, the game's own grid of screen cells, or Off). The colour rows apply to everything the headset shows, after the game's own gamma. Advanced: MY PRESETS, slot 1 to 4 with Load and Save these to slot (every row of the page kept in the slot); NOW, the eye size and rate now, the last 5 seconds' game frame and wait for the headset, and the GPU's time and how the frames are paced |
| RULES | HEALTH & DAMAGE (1x normal) groups Damage taken, Damage dealt and Enemy health. Page defaults resets all multipliers to 1x. Valid saved choices persist across restarts. WORLD: Game speed, Snow (on, off: the falling snow of Siberia and any snowy level), Weather on lens (off, on: the rain drops and snow that land on the screen as on a camera's lens, and the weather's mist across the view, left out while you play in stereo; the rain and snow in the world stay); YOU: Ammo (normal, no reload, endless), Move speed, and the game's Weapon change (USA: Always, Never, Best, If new, New & best: whether a gun picked up is switched to, kept in the profile); ENEMIES: Reaction time, Aim error; WEAPONS: Throwing (by hand, trigger), Two-gun reload (Per gun: B the right gun, Y the left; Both on B: B reloads both, as the game does, and Y does nothing). CHEATS: The game's own cheats, each Off or On, with no unlocking needed and nothing saved: Big heads, Small heads, Big hands, Infinite ammo, Paintball, Fat characters, Skating, All cloaked, Slow-mo deaths, Cardboard, Rotating heads, Silly hats (each works in the modes the game allows it in; the game's own Cheats menu still works for the rest). All enemies are (Off, Monkeys, Ducks, Robofish, Gingerbread, Impersonators, Handymen: every ordinary enemy becomes that character from the next level start; bosses and the characters a level needs keep theirs) |
| RANDOMIZER | Story only, from the next level start (a restart is the same again): Randomizer (off, on), Preset (Mild: things trade places, enemies as tough as usual; Wild: enemies from other levels, more of them, mixed toughness, a twist a level and shuffled music; Chaos: a new weapon set every start, tougher enemies, fewer supplies and two twists a level; picking one turns the randomizer on, and a row changed after it makes it Custom), Seed type (Fixed: the Seed row's; Random: a new seed at every level start, a restart too) and Seed (1 to 999999, typed on a keypad while the type is Fixed: the same seed gives each level the same changes); This level (what was done to the Story level now loaded: its seed, its weapon set and its twists). WHAT CHANGES: Weapon set (Random, the default: each level one of the Arcade's named sets, by the seed; Each time: the same, drawn afresh at every level start, a restart too; or Own, the level's own guns; or a set by name -- Assorted, Plasma, Classic, Explosives, Firestarter, Retro, Neon, Rockets, MapMaker -- or Custom 1-5, your own Arcade custom sets from the profile (Random uses those you have set up and skips the blank ones; a blank one chosen by name picks at random): each of the level's guns becomes one of that set's, a pistol for a pistol, a rifle for a rifle where it has one; Siberia with Neon guns), Weapons (the guns lying in the level trade places, each with its ammo, your first guns by the start included), Pickup spots (guns, ammo, health and armour trade spots; what you start the level with stays where it is), Supplies (Fewer: about half the rounds, and each armour half what it was; More: about half as many rounds again, and half armour three quarters; what you start with and what enemies drop stay), Enemies (Shuffle: each ordinary armed enemy becomes another of the level's own; Any level: four of the other story levels' enemies join the level's cast as well -- Chicago's gangsters in Siberia), Enemy guns (another of the level's guns that enemies carry), Enemy numbers (fewer: some lone guards gone, waves smaller and slower; more: some guards with a second coming later out of sight, waves bigger and faster), Toughness (Mixed: each enemy tougher or weaker, 0.66x to 1.5x, quicker and steadier as it is tougher; Weaker or Tougher: every one somewhat so; Same), Level twist (One or Two, picked by the seed: one of the game's own cheats that Story allows -- big heads, paintball, cardboard characters, slow-motion deaths and more -- or every ordinary enemy a monkey, a duck, a robofish, a gingerbread man, an impersonator or a handyman; a cheat already on in the CHEATS rows is not picked), Music (Shuffle: each level plays another Story level's music, both its tracks where it changes midway; cutscenes keep their own). Never changed: bosses and the characters a level's own code knows, the undead and zombies, mission items, keys, the Temporal Uplink, mines, tools. Only what the level itself carries is used |
| MAPMAKER | Makes a multiplayer arena as a MapMaker map save, from this tab's settings, the last one drawn on the right (each floor from above, north up, its tiles in their lights' colours, its items as dots: white starts, red and blue team starts and bag bases, yellow the bag, purple zones, cyan teleports, orange guns and ammo, green health and armour, pink power-ups). Every row says what it does in the column on the right. Generate (made while the menu stays open, in steps: Progress shows a bar and what it is doing -- reading the tile set, laying out, checking the ways back, items, lights and name, saving -- then Done); Last map (its name: a word or two from the game's own text -- a character, a place, a story item -- and a kind of place the game's text uses, such as "Duckman Drake's Citadel" or "Scrapyard Outpost"; the same seed gives the same name, and a name another seed's map already has gets II, III...); Made of (its tiles and floors); Find it in (MapMaker, Load Map, Quest Storage: play it from Play Map, open it with Edit, or pick it for Arcade). THE MAP: Map seed type (Random: a new seed at every press; Fixed: the Map seed row's, the same map again) and Map seed (1 to 999999, typed on a keypad while the type is Fixed); Recent runs (the last eight, each with its seed and every setting, to use or make again; the RANDOMIZER tab has them too); Theme (Random, or the editor's tile sets: Virtual, Industrial, Victorian, Alien, Gothic); Style (Mixed: each map its own mix; Corridors: twisting, branching corridors with loops; Open areas: big rooms joined into open spaces; Maze: blocks of single-cell passages with loops; Rooms); Floors (Random, One, Two, Three: upper floors reached by ramps, stair rooms and the two-storey rooms and areas, each floor reachable both ways); Size (Small, Medium, Large: about 24, 38 or 54 tiles, fewer where the editor's memory would run out; Huge: as many as the editor's old memory limit allows; Giant: up to 100, as many as the bigger one allows); Made for (sets the game-mode rows for one kind of game: Deathmatch, starts only; Team games, team starts and mirrored; Capture the Bag, bases too; Bag Tag, the bag; Zones, zones and team starts, mirrored; Everything; or Story, a mission); Players (2 to 4: a small map with 8 starts; 5 to 8: a medium one with 16; 9 to 16: a large one with 24); Mirrored (Off, On: the map's two halves the same, one turned half round and joined in the middle, so each team's end, base, starts and items match the other's); Fair starts (Off, On: the lightest guns beside the starts, the heaviest halfway between the two teams' ends, or as far from every start as they can be); Story mission (Off; Hunt: kill every enemy, then get to the exit; Fetch: find one to three guarded story items, then get to the exit; Hunt and fetch; Random: one of the three. A one-player mission played from Arcade's MapMaker maps as Story, the exit the room far from the start where a green light pulses; the map has one start and no team starts, bases, bag or zones). Made for and Players say Custom once a row they set is changed. LAYOUT: Best of (First, Three, Ten: how many layouts are made for a seed, the best to play kept); Loops (By style, Few, Some, Many: corridors joining open doorways at the end, more ways round); Dead ends (Keep; Shorter: each dead-end corridor cut back a piece; None: cut back until none is left); Twisting and Branching (Random, Low, Medium, High: how often corridors turn and split); Maze loops (Random, None, Some, Lots: a maze's dead ends opened into loops); Spread (Usual; Compact: built close round the middle; Wide: built outwards); Climbing (Rare, Normal, Often: ramps and stairs between floors); Big hall (Off, On: the map grown from the editor's huge three-storey hall, nine cells across; two floors or more). LIGHTS: Lighting (each tile's light, the map in zones of colour: Plain white, Theme -- by the tile set: Virtual neon cyan, magenta and blue, Industrial sodium and cold white, Victorian gaslight, Alien green and purple, Gothic candle and moonlight --, Warm, Cold, Dim, Horror reds, Neon, Random); Floor lighting (Same; Per floor, the first choice: the ground floor in Lighting's scheme, each floor above in a different one); Light zones (One, Few, Many patches of colour); Light effects (None, Some, Lots: tiles that flicker, switch or pulse, as the editor's light settings); Effect kind (Mixed: Horror flickers, Neon switches and pulses, the rest any; or Flicker, Pulse, Switch); Effect speed (Mixed, Slow, Medium, Fast); Brightness % (50 to 150); Corridor light (single-cell pieces: a bit dimmer, as before, the same, dimmer, brighter). ITEMS: Map weapons (Random set: one of the Arcade's sets and your custom sets that are not blank; Any guns: five different guns; or a set by name, Assorted to MapMaker, or Custom 1-5); Gun pickups, Ammo, Health packs, Armour (None, Fewer, Normal, More); Power-ups (None, Fewer: two of the four kinds, Normal: all four, More: two of each); Item places (Spread; In rooms: rooms and open areas before corridors; High up: the top floor first). GAME MODES: Player starts (8, 16, 24, 32, spread as far apart as they can be; the editor allows 32 starts in all, so 24 with team starts); Team starts (Off, On: four red and four blue, at the map's two far ends); Bag bases (Off, On: a red and a blue base at the two ends, for Capture the Bag); Bag tag bag (Off, On: one bag in the middle, for Bag Tag); Teleport pairs (0 to 5, each pair a colour, its ends far apart); Zones (Off, On: four, spread over the bigger tiles). The map is saved with the modes it can be played in, as the editor works them out. AFTER MAKING: Music (Tile set: the music the built-in arenas have; Random: a track from MapMaker's list); Name style (Mixed, Characters, Places, Story items, Seed: "Random <seed>"); Make several (One, Three, Five maps a press, each from the next seed); Keep on Quest (Off, On: each new map also copied to the maps folder below). Every map is checked so that nowhere you can get to is a place you cannot walk back from (no drop into a dead end); the floor of a hall with a bridge across it needs a way out at floor level, never only the ramp up beside the bridge, and a place with no way back is joined to the map with corridors, or the map laid out again. With its sections folded it shows Generate, Progress, Last map and Find it in; Theme, Style, Floors and Size; Lighting; Map weapons. Its maps in storage are on the SAVES page |
| NETWORK | System Link, below. The hosting and joining rows are shown only in that mode; Open router is advanced |
| SAVES | ON THE HEADSET: the title's saves on the hard disk (`E:\UDATA\<title id>`), by the names the dashboard shows: Save (left and right go through them; its last-saved time and folder below); Delete this save (pressed twice: moved aside to `E:\VRSAVES\<title id>\deleted`, not erased). DELETED: Deleted and Restore it (back to the folder it came from, unless a save is there). BACKUPS: Back up all saves now (the whole `UDATA\<title id>` to `E:\VRSAVES\<title id>\backups\<date>`); Backup and Restore this backup (pressed twice; what is there now is backed up first). The game's own cards next (TimeSplitters 2: MAPMAKER MAPS (the game's saves, its "Xbox hard disk", which the game's own menus call Quest Storage in VR too): Map (every MapMaker map saved, yours and the generated ones, by name between arrows), Copy to folder (a copy to the folder below as <name>.mkr), Delete map (press twice: the map is set aside, and can be restored from Deleted). MAPS FOLDER: Copy (the maps in the folder), Put in storage (the copy back as a map save, signed again so a map from a console or another player loads too; a save folder holding anicemap.mkr is taken as well), Delete copy (press twice), Folder (TS2VR/Maps in the headset's own storage, reachable over USB; Documents/TS2VR/Maps on a PC)). The game reads its saves again after a restart. No copy or rename: a save's folder is named by XAPI from the save's name, and TimeSplitters 2 signs its files |
| ABOUT | THIS BUILD: its name and whose it is ("TimeSplitters 2 VR", by "koolandfresh": `TS2VR_MENU_NAME` and `TS2VR_BY` to the build script change them), version, the commit it was built from and when, as `scripts/build_quest_apk.sh` stamps every APK (the toolkit's `config/recomp_build.c`). The same in one line at the foot of every page, at the right. A build nobody stamped says "Not stamped" and has no line |
| DEVELOPER | Only with `vr_dev_menu=1` in `vr_menu.conf` (or `RECOMP_VR_DEV_MENU=1`); a release has no tab for it. TOOLS: Button test (below); Reset controls (forgets controls remapped from the menu by earlier builds: the CONTROLS page is gone, and `vr_bind_*` lines in the settings file still apply); Measure settings (in play once the menu closes, each lighting and display setting tried for 5 s and its GPU time logged, `[VR] measure`; about a minute, a buzz at each end). THE GAME'S TESTS (TimeSplitters 2: Scenes; Cutscenes, Screen or 1st person, experimental: a cutscene once the player is in play seen from where the player stands, in stereo; a level's opening stays on the screen; Limb loss: Undead, as the game has it, only its undead and zombies lose heads and arms; All, any enemy killed by a shot to the head or a forearm loses it -- it vanishes, as nothing flies off for characters the game made no part models for; players, bosses and the undead's own way untouched; View width, 60 to 170 degrees, the game camera's field of view; wider keeps what the eyes see at the edges from being culled, 60 is the game's own; Glow size; S47 size, 0.3 to 1.5 of the game's own, 0.75 by default, for a rifle drawn too large in the hand). RENDERER: SpaceWarp mode (off / on / motion / motion B: motion gives the headset each pixel's motion -- the head's, and the camera's walking and turning -- and motion B is the same with the vectors' up and down the other way, until the headset shows which it reads); Other 2D (`vr_loose_2d`): 2D the game placed nowhere, such as a turret's sight, on the HUD's plane (the default) or flat on the view; Glow distance (`vr_glow_distance`, 1 to 30 m): how far away the lights' glows are put; Hide gun piece (one piece of a gun's model hidden at a time, to find which is which). SETTLED (rows that were on the players' pages for A/B tests, moved here once settled; a saved choice still applies): Half-res lights (`vr_lights_half`, on: the pools and their shadows at half resolution, "not supported" beside it where its shaders or images could not be made); HUD drawn (`vr_hud_layer`: Own layer, the default, or Scene); Render thread and Device thread (on by default on a Quest, from the next start). CLOCKS: CPU and GPU level (power save, low, high, boost, Auto; Auto, the default, follows the load: a level up when the game's frames run near their budget, down after ten seconds with room to spare, never below low; "now high" beside it says where it is) |

**Button test:** every Touch control you press is named, with its OpenXR
path, the Xbox pad button it presses, that button's id (`BUTTON 0x0008`
for the digital ones, `ANALOG n` for the pressure-sensitive ones) and what
it does in the game. The triggers, grips and sticks are shown live. Hold
any control for a second and a half to leave the test (a bar fills). Each
press is also logged (`[VR] button test: ...`).

Changes are written to the log (`[VR] menu: ...`) and kept: when the menu
closes after a change, its choices go to `vr_menu.conf` in the user folder
(on the headset `files/user/vr_menu.conf`, beside the settings file), which
is read at the next start over the settings file (once the user folder is
known: the first try comes before it is). Controls remapped from the menu
by earlier builds are kept there too, as `vr_bind_*` lines, and still apply
(DEVELOPER's Reset controls forgets them). Delete it to forget everything;
an environment variable still wins over it.

**NETWORK** (`xboxrecomp/src/vr/vr_net.c`, for a title with System Link:
`xbox_vr_network_page`) sets a System Link session from inside the game,
since a headset has no launcher and no keyboard. One machine hosts and the
others join its address; nothing sits in between.

- SYSTEM LINK: Off, Host or Join. STATUS says what the session is doing:
  hosting and how many consoles are in, joined and the round trip, looking
  for the host, refused and why.
- To host on the headset: Host. THIS HEADSET is the address the others
  join (a PC types it in its launcher's System Link tab). OPEN ROUTER asks
  the router to forward the port, for friends outside the house.
- To join: Join, and the host's address in ADDRESS 1 to 4, a number each
  (192.168.0.20 is 192, 168, 0, 20). They start from the headset's own
  network, so at home only the last usually needs setting. Each number is
  a slider with an arrow button at each end of its bar: drag the bar for
  the rough number, then an arrow for the exact one. A press changes it
  by 1, and a trigger held on an arrow keeps it going (slowly at first,
  then faster). The stick's left and right change it by 1 too. The bar
  alone could not be pointed to one value in 256
  (`xbox_vr_page_number_at` gives any title's slider the same arrows).
- The session follows the rows when the menu closes, or at once with
  CONNECT NOW, which lets STATUS answer while the menu is still open. It
  can be set at any time before the game's own Arcade, System Link menu is
  opened; set after that with the card off, it waits for the next start,
  and STATUS says so.
- Then everyone opens System Link in the game's Arcade menu, as on
  consoles: one starts a game, the others join it. A flat copy can seat
  four players in split screen in the same game.

`RECOMP_SYSLINK` in the environment (`files/recomp_env.txt`) sets a run's
session from outside and the rows then show it.

**In a network game the VR menu does not pause.** Everywhere else the game
is held while the menu is open. Held in a System Link lobby or match, it
would stop answering the other consoles: they would see this player stand
still and then drop out, and if this headset is the one that started the
game, everyone's would stop. So when the game's network code is at work as
the menu opens, the game goes on behind the panel -- nothing is pressed for
you, but you can be shot -- and the top of the page list reads GAME RUNNING
instead of VR MENU. `RECOMP_VR_MENU_LIVE=1` in `files/recomp_env.txt` makes
every opening like that, to see it without anyone to play against.

**In a network game the game's own pause menu does not pause either.** It
opens over the world in stereo, and while it is up the controllers are a
plain pad for it: A chooses, B goes back, the left stick moves through it
(as a d-pad), the menu button closes it. The triggers, grips and the
weapon wheel do nothing, and the guns stay still where the game draws
them, so moving your hands moves nothing. After it closes, firing waits
until both triggers have been let go.

**In a network game the GAMEPLAY rows and the cheats are off.** Game speed,
damage, ammo, move speed, the enemies' rows, GAMEPLAY's cheats and
LIMB LOSS change the game on this headset only, and everyone in a System
Link game has to be playing the same one. From the moment a lobby opens
until the game is left, those rows read "Off: network game" and the game
runs as it is for everybody. Your choices are kept and come back by
themselves afterwards. SNOW, WEATHER ON LENS and THROWING stay yours.

On the virtual screen the controllers are simply the pad: A, B, X, Y,
triggers, sticks, Menu as Start, the grips as White and Black.

### The sniper's scope

Hold the sniper rifle: the lens on its eyepiece shows the zoomed view, at
the weapon's own zoom (the sniper starts about 3.5 times and goes from 2
to 16 times). No button: it is up whenever a gun that zooms is in hand.
Your own view never zooms. Push the gun hand's stick up or down to zoom in
or out (it only turns side to side). The red dot is where the shot goes.
The lens sits on the model's eyepiece and moves with the gun (its size and
place are not on the menu for now; `vr_lens_scale`, `vr_lens_up` and
`vr_lens_back` in `vr_menu.conf` still apply). The game's own flat sight is
never drawn in VR.

The other guns that zoom have sights of their own. The Vintage Rifle and
the Crossbow have round scopes as the sniper rifle does. The SBP90
Machinegun's sight is a square screen: the zoomed view fills it, with a
thin cyan frame and bracket cross hairs. The Lasergun has a dot sight:
nothing is magnified, and a red dot shows far off along the gun's aim,
where the shots go, whenever you look through its glass. The Soviet S47's
zoom is over iron sights, so it has none.

How: the scene has a third layer, drawn in the same pass as the eyes from
the gun hand's aim, through a projection narrowed so the lens magnifies as
the game's zoom does; while no scope is up (or the sight is a dot sight)
that view draws nothing. The runtime shows the layer in a disc or a
rounded square on the gun's eyepiece (`vr_scope 0` leaves the third layer
out altogether); a dot sight's dot is drawn into each eye 30 m along the
aim, only while that eye's line along the aim passes through the glass.

### The weapon wheel

A tapped is the next weapon and A held opens the wheel, always (the
menu's choice of what A held opens, and `vr_wheel`, have been removed).

**The hand wheel** (as in Half-Life: Alyx and the HL2 VR mod; it replaced
the GoldenEye VR style wheel). Hold **A** for a third of a second: a ring
of your weapons opens round the gun hand, facing you, and stays where it
opened in the room.

- **Move the gun hand** about a hand's width (5 cm or more) towards a
  weapon: its wedge lifts and lights in cyan, with a tick on the controller.
- **Let go of A** to switch to it. Let go with the hand back in the middle
  and nothing changes.
- The weapons are in the game's own order, so each keeps its direction;
  Unarmed is always at the bottom. The one you hold is marked HOLDING; one
  with no ammo is dimmed. More than eight: a second ring round the first,
  reached by moving the hand farther out (past about 13 cm).
- You keep walking and turning with the sticks while it is open; the
  triggers do not fire, and firing waits until both are let go after it
  closes. If the gun hand is not tracked, the left stick points at the inner
  ring's wedges instead.

## Settings

Each is a line in the settings file
(`files/user/.../titles/4553000A.conf` on the headset; the launcher's
folder on a PC) or an environment variable `RECOMP_<NAME>` in upper case.

| Setting | Default | |
| --- | --- | --- |
| `vr` | auto | `1` always, `0` never, auto on a Quest |
| `vr_refresh` | 120 on a Quest (its preset's), else 90 | 72, 90 or 120 Hz. The game runs at 60, which only 120 holds evenly: at 72 and 90 Hz a title frame is shown for one headset frame and for two by turns. A headset that does not list 120 Hz has it switched off in its own settings (the log says so) |
| `vr_eye_scale` | 1.0 on a Quest (its preset's), else 1.2 | Of the runtime's recommended eye size |
| `RECOMP_VR_DEVICE` | (found) | `quest2`, `quest3` or `none`: which headset's preset is this one's own. Found from the headset's model otherwise (`[VR] headset:` in the log): a Quest Pro goes with the Quest 2, a Quest 3S and any newer Meta headset with the Quest 3 |
| `RECOMP_VK_API11` | 0 | `1` draws the way the Quest 2 and the Quest Pro are drawn (Vulkan 1.1 and extensions, in render passes) on any headset, to try it there |
| `RECOMP_VK_REFUSE` | 0 | `1` makes the graphics fail to start, to see the game close and say so |
| `vr_single_pass` | 1 | The game's own frame draws both eyes (multiview); 0 draws the frame again for each eye and for the HUD |
| `vr_rerender` | 0 | (`vr_single_pass 0` only) Draw both eyes again for every headset frame instead of letting the compositor re-project the second |
| `vr_gun_detect` | 1 | Take 3D draws through a much nearer near plane than the world's as the gun (the game's own gun tags work either way) |
| `resolution_scale` | 3 | The scene each eye is drawn at, times 640x480 |
| `vr_units_per_metre` | (the game's) | World scale |
| `vr_loose_2d` | 1 | 2D the game placed nowhere (short of the whole screen) goes on the HUD's plane in stereo; 0 leaves it flat on the view |
| `vr_cpu_level`, `vr_gpu_level` | 4 | 0 power saving, 1 low, 2 high, 3 boost, 4 Auto (follows the load) |
| `vr_dynres`, `vr_dynres_min` | 1, 0.85 | Dynamic resolution on; the smallest of each side it goes to |
| `vr_lights_half` | 1 | 1: the light pools and their shadows at half resolution (`d3d8_lights.c`, "Half resolution"; DEVELOPER's Half-res lights). `RECOMP_VR_AB=lights_half` in `recomp_env.txt` draws them half and whole in turn, a 5-second window each, and logs the GPU's time for each (`[VR] vr_ab:`; turn Dynamic resolution off for it, since a window it moved in is not counted) |
| `RECOMP_D3D8_GLOWS_HALF` | (the governor's) | 1: the lights' glows always at half resolution (into an image of their own against the halved depth, added onto the picture with one filtered read; `d3d8_lights.c`, "Half resolution"); 0: never. Unset, only while the governor has them there (`vr_governor`, below). For an A/B in `recomp_env.txt` |
| `vr_sharpen` | 3 on Quest 3 | Auto (3) requests normal compositor sharpening only for a reduced scene, with a pause during thermal or compositor warnings. Existing saved values for Off (0), Normal (1) and Quality (2) still apply. |
| `render_cache_binds` | 1 on Quest | Skip repeated shader and uniform bindings on the render thread. Set to 0 to compare the same scene without caching. |
| `vr_dynres_sw` | 1 | Dynamic resolution at work under SpaceWarp's Motion modes too (the vectors are made over the part drawn); 0 holds the frame whole there, as earlier builds did |
| `vr_grade_direct` | 1 | The GRAPHICS page's Brightness, Contrast and Warmth blended onto a frame drawn straight to the headset, where it lies (no copy onto the headset's images for them: the copy cost 2.8 ms of the GPU a title frame on a Quest 3). Colour and Gamma off none, and a title's gamma ramp, are still made by the copy. 0: any colour setting copies every frame, as earlier builds did. `RECOMP_D3D8_GRADE_IN_PLACE=1` with `RECOMP_D3D8_GRADE=b,c,1,1,w` does the same on the PC's flat picture, to compare with the copy's |
| `render_thread` | 1 on a Quest, else 0 | 1: the Vulkan renderer's work on a thread of its own, from the next start (DEVELOPER, SETTLED: Render thread) |
| `device_thread` | 1 on a Quest, else 0 | 1: the title's device calls queued and run on a thread of their own (`hle_d3d8_record.c`), from the next start (DEVELOPER, SETTLED: Device thread). Not with frame interpolation, nor with the eyes drawn from a kept frame (`vr_single_pass 0`) |
| `vr_dynres_copies` | 1 | Dynamic resolution at work on a frame that is copied onto the headset's images too (a GRAPHICS page colour setting off neutral, the scope, a title's gamma ramp): the part is copied onto the same part of each eye's image and shown as a part drawn straight is. Not with supersampling. 0 holds a copied frame whole, as earlier builds did |
| `vr_governor` | 1 | While the GPU cannot hold the game's 60 frames a second with dynamic resolution able to do no more (at its floor, off, or held whole), the dearest light still on is left out -- shadows, then the pools, and last the glows are drawn at half resolution ("half for now" beside LIGHT GLOWS) -- and each comes back, the last out first, after ten seconds with room to spare ("off for now" beside its row; `[VR] governor:` in the log). Only with the game held to 60 (FRAME RATE Steady 60). Each level starts over with every light on (the game says when a level is loaded, `xbox_vr_new_level`; `[VR] governor: every light back (level N loaded)`). 0: never |
| `RECOMP_READ_LOG` | 0 on Android, 1 elsewhere | A line in the log for every file read. Off on the headset: a level streams its music a sector at a time, and the lines were over half of a session's log. A read that fails is always said |
| `ts2_vr_rooms_from_head` | 1 | TimeSplitters 2: the rooms the game draws found from where the head is, not the player's eye; 0 from the game's camera |
| `vr_supersample` | 0 | Compositor supersampling (0 off, 1 normal, 2 quality) |
| `vr_glows` | 1 | 0 leaves the glows of lights out |
| `vr_own_lights` | 1 | 1 draws the lights' glows as geometry at each lamp (LIGHTS: VR); 0 uses the game's own flat glows |
| `vr_light_pools` | 1 | With LIGHTS VR, 1 also lights what is around each light (LIGHT POOLS) |
| `vr_light_shadows` | 1 | With LIGHT POOLS, 1 keeps a light off what something stands in front of (screen-space shadows) |
| `vr_ao` | 1 | Ambient occlusion, taken out for now: never drawn and not on the menu, whatever this says (kept for when it returns; 0 off, 1 low, 2 high) |
| `vr_haze` | 1 | Heat haze: 1 VR's own (each hot spot's shimmer, d3d8_haze.c), 2 the game's, 0 none |
| `vr_foveation` | 4 on Quest 3 | 0 Off, 1 Low, 2 Medium, 3 High, 4 Auto |
| `RECOMP_VR_KEEP_COPIES` | 0 | 1 makes every copy of the screen, even one nothing drawn reads |
| `vr_scope` | 1 | 0: no third layer, no scope lens |
| `vr_lens_scale`, `vr_lens_up`, `vr_lens_back` | 1, 0, 0 | The lens: of the eyepiece's width; metres along the aim |
| `vr_glow_distance` | 6 | Metres: where the glows of lights (which the game draws with no depth) are put along their ray |
| `vr_snap_turn` | 0 | Degrees per snap; 0 for the game's own smooth turn |
| `vr_vignette` | 0 | Comfort vignette: 0 off, 1 low, 2 high |
| `vr_preset` | 0 | GRAPHICS, PICTURE's Look: 0 default, 1 bright, 2 vivid, 3 cinematic, 4 warm, 5 cool, 6 custom |
| `vr_brightness`, `vr_contrast`, `vr_colour` | 1.0 | The grade: 1 is none |
| `vr_gamma` | 1.0 | Above 1 lifts the dark |
| `vr_warmth` | 0 | -1 cool .. 1 warm |
| `vr_turn_speed` | 120 | Degrees a second, when the game takes turns from the headset |
| `vr_left_handed` | 0 | The gun in the left hand (GENERAL, Gun hand) |
| `vr_menu_advanced` | 0 | 1 shows the menu's advanced settings (GENERAL, Advanced settings) |
| `vr_dev_menu` | 0 | 1 gives the menu its DEVELOPER page: the tests, the button test, the renderer's experiments. Set by hand; `RECOMP_VR_DEV_MENU=1` in `files/recomp_env.txt` does the same |
| `vr_hud_distance`, `vr_hud_height` | 1.4 m, 40° | The HUD's plane |
| `vr_hud_layer` | 1 | The HUD on its own layer, shown as quads the headset keeps sharp (HUD, HUD drawn); 0 draws it into the eyes' pictures |
| `vr_screen_distance`, `vr_screen_width` | 2.5 m, 60° | The virtual screen |
| `vr_bind_a_tap`, `vr_bind_b`, `vr_bind_x`, `vr_bind_y`, `vr_bind_ltrigger`, `vr_bind_lgrip`, `vr_bind_rgrip`, `vr_bind_lclick`, `vr_bind_rclick`, `vr_bind_menu` | | What each Touch control presses: `a b x y black white lt rt start back lthumb rthumb up down left right none` |
| `ts2_vr_cull_fov` | 140 | The field of view the game culls by (VIEW WIDTH); 140 holds a Quest 3's eyes with the head rolled |

### Checking Quest pacing

At 120 Hz the Quest 3 preset targets 60 new game frames per second with SpaceWarp filling alternate refreshes. Check **Graphics → Last gameplay** and compare the same route in Ice Station with bots, a busy MapMaker match and Siberia's outdoor yard. Repeat after 20 minutes of play. Use the headset's compositor metrics to check dropped frames. The game's [PERF] log measures game submissions and reports the current thermal flags and resolution scale. It cannot confirm delivery of every display frame.

Auto clocks limit boost on the affected processor during an OpenXR thermal warning and for 20 seconds after it clears. The default GPU target drops from 80% to 74% of the frame budget during GPU thermal pressure. With sustained spare capacity for 24 GPU samples, resolution can recover a step early. Repeated misses at the normal floor can unlock 80% and 75% scales after optional lights have been reduced. The Quest 3 preset uses Auto foveation.

## Building the APK

On Windows, in WSL (Ubuntu) with the Android SDK and NDK 27, a JDK 17 and
Python 3:

```sh
bash scripts/build_quest_apk.sh            # build/quest/ts2vr-<version>.apk
bash scripts/build_quest_apk.sh --install  # and adb install -r it
```

The first run fetches the device's toolchain (Python, zig, Capstone, DXC
for Android, which takes about 15 minutes to build, and the OpenXR loader).

Install it on the headset in developer mode (`adb install -r`, or
SideQuest), open **TimeSplitters 2 VR** from the library's Unknown
Sources, and pick your disc image. The first start builds the game on the
headset, which takes a few minutes; after that it starts straight into
the game.

## When something goes wrong

**A crash on the headset.** The game writes `crash_last.txt` in its files
folder (`Android/data/org.ts2vr.timesplitters2/files`) as it dies: the
build, the level it was in, and the log's last lines, the crash's own
report among them (the log is let finish writing first). The next start
keeps it as `crash_<date>_<time>.txt` and the VR menu's ABOUT page shows
**Last run: Crashed** (amber), naming the report and the run's log
(`xboxrecomp.1.log`).

**Collect logs** (ABOUT) copies the log now and the last run's, every crash
report, `recomp_env.txt` and `vr_menu.conf` into a new folder,
`reports/<date>_<time>`, in the files folder, to copy off the headset with
a report of a problem. Nothing is sent anywhere.

**Update to latest** (ABOUT, under THIS BUILD) updates the game from the
headset. Press it once and it asks GitHub for the latest release; it
shows **Up to date** or the newer version. Press it again and it
downloads that release's APK (into `updates/` in the files folder) and
hands it to the headset's installer, which asks you to confirm. It
installs over this one and keeps your saves and settings; the game is
rebuilt on the next start, as after any update. It needs the internet.

## Quest 3 rendering at 120 Hz

The Quest 3 preset pairs Steady 60 with SpaceWarp, 1.0× eye resolution
and 1× anti-aliasing. In Graphics, Auto foveation preserves central
detail and progressively reduces peripheral shading up to Medium as GPU
load rises. After two seconds of sustained headroom at 60 fps it starts
restoring detail. Fixed choices and Off remain available. The default
MSAA path disables foveation above 1×.

Light pools use one depth-aware screen blend when ambient occlusion is
off. Small glows draw at full resolution to avoid the extra passes
needed for half-resolution glows. A scope near either eye keeps its full
resolution. Lowering the gun reduces the lens workload and moving it
outside both eyes skips the third view.

With View width at 140 degrees the game can cull rooms and objects at
132 degrees after 12 stable views. Both eyes and a visible scope must
fit with a safety margin. A sharp turn, a large lean or a wider view
restores 140 degrees immediately. To compare, set
`RECOMP_TS2_VR_FIT_CULL=0` in `files/recomp_env.txt`.

## The frame rate, level by level

The VR build logs [PERF] at level changes, every minute, on suspension
and on a menu quit. Lines marked timing=display use the OpenXR predicted
display times of fresh stereo frames. Repeats, generated frames and time
in the menu are excluded. This measures submission cadence. It cannot
detect dropped frames after submission, including during PC streaming.

At 120 Hz a new game frame is due every 8.33 ms in Full or 16.67 ms in
Steady 60. A gap of three refresh intervals in Steady 60 counts as late.
Auto uses its current mode. The table reports intervals, GPU work and the
slowest second with the player's position. Legacy CPU timings are shown
separately. Set vr_level_stats to 0 to disable the log.

A test round: install the build, pick the Quest 3 preset, play each level
for a few minutes (its heavy places too), then on the PC

    py -3 scripts/perf_table.py pull

copies the logs off the headset into `build/quest/perf/<time>/` and prints
a table, one row a level, slowest first. `table <folder>` prints it again,
and `diff <before> <after>` compares two rounds, marking a level 5% or
0.5 ms worse.

## A CPU profile from the headset

With the game running on the headset and a level being played (the open
parts of Siberia cost most), on the PC:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\quest_profile.ps1
```

It waits until the log shows a level in stereo with the VR menu closed,
lets it settle for 15 seconds, records the game's CPU for 25 seconds with
the headset's own simpleperf (the APK is built profileable), and writes
into `build\quest\profiles\<date-time>`: the time by thread and library,
by function (alone, and with what each calls), inside the graphics driver,
every thread's name with the cores it may run on, the settings and frame
pacing the log had then, the recording itself and the game's log. On the
headset it runs simpleperf and reads the log; its one file there
(`/data/local/tmp/ts2prof.data`) is removed once copied. It installs
nothing and never starts or stops the game. `-Now` records at once,
`-Seconds` and `-Device` say how long and which headset.

## Status

What each build changed is in [CHANGELOG.md](CHANGELOG.md).
