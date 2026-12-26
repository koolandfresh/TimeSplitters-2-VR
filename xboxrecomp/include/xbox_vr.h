/*
 * xbox_vr.h -- VR for a recompiled title (src/vr): what a title calls.
 *
 * On a Meta Quest (Android, OpenXR, Vulkan) the toolkit draws the title's
 * frame once for each eye, shows its 2D as a HUD panel, turns the Touch
 * controllers into the title's pad, and offers a weapon wheel at the hand.
 * Everywhere else every function here is a no-op that reports VR as off, so
 * a title may call them unconditionally.
 *
 * Spaces. Two are used, and every pose here is in one of them:
 *
 *   tracking  OpenXR's floor-level stage: metres, x right, y up, -z forward
 *             (right-handed), fixed to the room.
 *   camera    the title's own camera at the moment its frame was drawn,
 *             in the title's view-space axes (x right, y up, z forward:
 *             Direct3D's left-handed view space) and the title's units
 *             (xbox_vr_set_world_scale). What a title needs to turn a hand
 *             into a ray in its own world: multiply by its camera's inverse
 *             view matrix.
 *
 * By default the title's camera is the "body": the head's direction at the
 * last recentre, turned only by the title itself (stick turning). A title
 * that drives its own camera from the head (it knows its view angles) says
 * so each frame with xbox_vr_set_camera_from_head(1), and the stereo views
 * are then built relative to the head pose it was given.
 */
#ifndef XBOX_VR_H
#define XBOX_VR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XboxVrPose {
    float q[4];         /* rotation, x y z w */
    float p[3];         /* position */
    int   valid;
} XboxVrPose;

enum {
    XBOX_VR_MODE_SCREEN = 0,    /* the frame on a big virtual screen: menus, cutscenes */
    XBOX_VR_MODE_STEREO = 1     /* first person in stereo: playing */
};

enum { XBOX_VR_HAND_LEFT = 0, XBOX_VR_HAND_RIGHT = 1 };

/* Draw tags: what the title's next draws are, until changed. A GUN draw
 * (the first-person weapon and the arms that hold it) is moved from where
 * the title put it in front of its camera to the controller. */
enum {
    XBOX_VR_TAG_WORLD = 0,
    XBOX_VR_TAG_GUN_RIGHT,
    XBOX_VR_TAG_GUN_LEFT,
    /* A part of that hand's gun the title draws apart from the gun itself
     * (in its world pass, through the world's camera, where the gun would
     * be on a flat screen): moved with the gun, but never taken as where
     * the gun's root is (the gun's own first draw is). */
    XBOX_VR_TAG_GUN_RIGHT_PART,
    XBOX_VR_TAG_GUN_LEFT_PART
};

/* Non-zero while a VR session is running and frames go to the headset. */
int  xbox_vr_active(void);
/* Non-zero when this run is a VR one at all (a headset was found), even
 * while the session is paused. */
int  xbox_vr_enabled(void);

/* Per frame, from the title: how this frame should be shown. Holds until
 * changed. Stereo is only used for frames whose draws were all kept. */
void xbox_vr_set_mode(int mode);
int  xbox_vr_mode(void);

/* Title units in a metre (TimeSplitters 2: see its recomp_manual.c). Moves
 * the head's position, the eyes' separation and the hands into the
 * title's scale. */
void  xbox_vr_set_world_scale(float units_per_metre);
float xbox_vr_world_scale(void);

/* The head, in tracking space, as predicted for the frame being drawn. */
void xbox_vr_head(XboxVrPose *out);
/* The head's yaw and pitch relative to the body (radians; yaw positive to
 * the left, as a turn of the head; pitch positive up). For a title that
 * steers its camera by the head. */
void xbox_vr_head_angles(float *yaw, float *pitch);
/* This frame's camera follows the head (see the top of this file). */
void xbox_vr_set_camera_from_head(int on);
/* Conservative square culling width in degrees for a 140-degree title camera.
 * Includes both eyes and the current scope, without changing either projection. */
float xbox_vr_cull_width(void);
/* The head's position in camera space, title units (x right, y up, z
 * forward, as xbox_vr_hand_aim): what the eyes are drawn from relative to
 * the title's camera -- a step or lean since the last recentre. Returns 0
 * when the head is not tracked. */
int  xbox_vr_head_point(float out[3]);
/* 3D SOUND: while VR runs, a 3D voice is heard through the head model
 * (src/hle/hle_dsound_3d.c) instead of the left/right pan. Always 1,
 * measured ears: the menu has no choice for it, and a saved vr_3d_sound
 * from an older build is read as 1. RECOMP_VR_3D_SOUND in the environment
 * gives the others for comparison: 2 the round head, 0 off (the pan).
 * *roll is the head's tilt about where it faces, radians, + with the right
 * ear up (the title's camera turns with the head but does not tilt with
 * it). Safe from the sound's own thread. */
int  xbox_vr_ears(float *roll);
/* ROOM ECHO (the GENERAL page, on unless turned off): 1 while VR runs with
 * it on, when the room a title gives for its level (xbox_DSoundSetRoom) is
 * heard in place of its own. */
int  xbox_vr_room_echo(void);
/* The head now against the camera of the frame being drawn: its axes and
 * where it is, in that camera's frame (x right, y up, z forward, as
 * xbox_vr_hand_aim), metres. A title places its 3D sounds from its camera
 * once a frame, and in VR that camera has the head's turn as it was when
 * the frame began and nothing of its lean or roll; the mixer places each
 * 3D voice again from this as the device plays it (hle_dsound_3d.c,
 * "head now"). Returns 1 only while VR runs, the head is tracked, the
 * camera follows the head (xbox_vr_set_camera_from_head) and the title has
 * said there is one player on this console (xbox_vr_set_local_players):
 * with more, a sound may be placed from another player's camera. Never
 * waits: safe from the audio device's own thread. */
typedef struct XboxVrSoundHead {
    float right[3], up[3], ahead[3];
    float pos[3];
} XboxVrSoundHead;
int  xbox_vr_sound_head(XboxVrSoundHead *out);
/* How many players this console has (split screen), 0 for not known (the
 * start). The toolkit cannot see it; a title says so whenever it may have
 * changed (once a frame is fine). Today it decides only whether 3D sound
 * follows the head (xbox_vr_sound_head), which needs exactly one. */
void xbox_vr_set_local_players(int count);
/* A title's own room for where its player is (DSI3DL2LISTENER's fields, in
 * its units: hundredths of a dB, seconds, percent, Hz), heard in place of
 * the room the title sets itself (IDirectSound_SetI3DL2Listener) while
 * ROOM ECHO is on; NULL gives the title's own back. Every 3D voice already
 * sends to the room (its default mix bins); this is what the room is. For
 * a title that set none, or none worth hearing (TimeSplitters 2 sets every
 * level's room to -10000, none). */
typedef struct XboxDSoundRoom {
    int32_t room, room_hf;
    float   room_rolloff_factor, decay_time, decay_hf_ratio;
    int32_t reflections;
    float   reflections_delay;
    int32_t reverb;
    float   reverb_delay, diffusion, density, hf_reference;
} XboxDSoundRoom;
void xbox_DSoundSetRoom(const XboxDSoundRoom *room);
/* STEPS MOVE YOU (the GENERAL page, on unless turned off): the head's step
 * across the floor since the last call, in the camera's own axes turned
 * about up alone (out[0] right, out[1] forward), title units; and the body
 * put under the head, so the eyes stay over the title's camera. A title
 * that adds the step to its player's walk, through its own collision, has
 * its walls stop the head as they stop the stick. Returns 0, and moves
 * nothing, while the setting is off or the head is not tracked. */
int  xbox_vr_take_head_step(float out[2]);
/* The title's camera for the frame being built, in its world and units:
 * where it is and its axes (right, up, forward; NULLs: none). SpaceWarp's
 * motion vectors then carry the camera's own motion -- walking, turning by
 * the stick -- as well as the head's. */
void xbox_vr_set_title_camera(const float pos[3], const float right[3], const float up[3], const float fwd[3]);
/* How many screenshots the VR menu has saved this run (each logged by the
 * title as it likes, for what the picture shows). */
unsigned xbox_vr_shots_taken(void);

/* A hand: its grip (where the controller is held) and its aim (the ray
 * out of the controller's front), in camera space. Origin and unit
 * direction of the aim ray. Returns 0 when the hand is not tracked. */
int  xbox_vr_hand_aim(int hand, float origin[3], float dir[3]);
int  xbox_vr_hand_grip(int hand, XboxVrPose *camera_space);
/* How far that hand's trigger is pulled, 0..1: for a title that fires each
 * of a pair of guns from its own hand's trigger. 0 when not playing in
 * stereo, while the weapon wheel is open, and until both triggers are let
 * go after it. */
float xbox_vr_hand_trigger(int hand);
/* Whether the Touch control a vr_bind_* setting names (e.g. "vr_bind_rgrip")
 * is held now in stereo play, for a title that must tell which control
 * pressed a pad button two of them share. */
int   xbox_vr_control_down(const char *control);

/* The title's own default button for a Touch control in stereo play
 * (control: a vr_bind_* setting's name, e.g. "vr_bind_b"; button: one of
 * its values, e.g. "y"), for a game whose buttons the player can rebind:
 * the title says which pad button its action is on now. The player's own
 * vr_bind_* setting wins. Returns 1 when taken. */
int xbox_vr_title_bind(const char *control, const char *button);

/* A point of the title's first-person gun, in its view space where the
 * title placed the gun (title units; the gun's own draws go through the
 * same), moved to where the hand holds it: what a title fires from, so a
 * shot leaves the barrel the player sees. 0 when the hand is not tracked
 * (out is then the point unmoved). */
int  xbox_vr_gun_point(int hand, const float in[3], float out[3]);

/* A gun's scope (a sniper rifle's zoom), told by the title each frame: on
 * while its zoom is up, at `zoom_fov` degrees against its `normal_fov`. The
 * headset's view never zooms: the scene is drawn a third time from the gun
 * hand's aim, narrowed so the lens on the gun's eyepiece magnifies as the
 * title's zoom does (vr_core.c, "the scope"). */
void  xbox_vr_set_scope(int on, float zoom_fov, float normal_fov);
/* Where the scope's eyepiece is on the gun model (the lens is put there):
 * a point in the title's view space where the title places its gun, and the
 * eyepiece's width, title units. Moved with the gun as its draws are. Until
 * the title gives one the lens sits above the grip. */
void  xbox_vr_set_scope_eyepiece(float x, float y, float z, float width);
/* The kind of sight at that eyepiece: a round scope (the default), a square
 * sight screen (a science-fiction gun's), or a dot sight -- a red dot far
 * along the aim, seen by an eye only while it looks through the sight's
 * glass at the eyepiece, with nothing magnified (no third view is drawn,
 * and the stick does not zoom). Told with the eyepiece. */
enum { XBOX_VR_SIGHT_ROUND = 0, XBOX_VR_SIGHT_SQUARE = 1, XBOX_VR_SIGHT_DOT = 2 };
void  xbox_vr_set_scope_sight(int kind);
/* Where the scoped gun's shots leave (the muzzle), in the same space as the
 * eyepiece: the scope's view is drawn from there along the aim, so the
 * middle of the lens is where a shot goes at any range. Until the title
 * gives one, the view starts at the controller's aim. */
void  xbox_vr_set_scope_muzzle(int set, float x, float y, float z);
/* Whether the laser sight (the VR menu's GUN page) may show: the title says
 * 0 while what is in hand is not a gun (fists, a thrown weapon, a gadget)
 * or nothing is in play. Until a title says, it shows whenever it is on. */
void  xbox_vr_set_laser_allowed(int allowed);
/* Whether the hands are bare (the title draws fists on them, not guns): the
 * VR menu's GUN ANGLE tips guns in the hand, and leaves fists as they are.
 * 0 until a title says. */
void  xbox_vr_set_bare_hands(int bare);

/* The title's own HUD counter for a gun (its ammo), drawn on that gun in
 * the hand (the HUD page's AMMO ON GUN): the title draws it as it always
 * does, under XBOX_D3D8_2D_GUN_LEFT/RIGHT, and its screen is put on a small
 * plane beside the gun, facing the head. xbox_vr_gun_hud_wanted: 1 while
 * the setting asks for it and the eyes are drawn in stereo.
 * xbox_vr_set_gun_hud: before the title draws it, which of its screen's
 * points (its pixels) goes where on the gun (`at`, in the title's gun space
 * as xbox_vr_gun_point takes it); 1 if it will be drawn there now, 0 if it
 * cannot be (the hand untracked, the VR menu or the wheel open, the gun up
 * at the eye): then the title draws it in its HUD as before. */
int   xbox_vr_gun_hud_wanted(void);
/* The title's HUD on the off hand's wrist (the HUD page's WRIST HUD): up to
 * two slots, each a piece of the title's own HUD drawn under
 * XBOX_D3D8_2D_WRIST_A + slot. xbox_vr_wrist_slot names a slot for the
 * menu's size and wrist rows and gives its width across at 100%, once.
 * The player picks each slot's wrist (the off hand's, the left, the right);
 * each wrist is raised to look at on its own.
 * xbox_vr_set_wrist_hud, before the title draws the slot: which of its
 * screen's pixels (x, y) goes to the wrist's point and how many pixels
 * across the slot is; it answers 1 to draw it on the wrist, 0 to draw it as
 * before (WRIST HUD off, or lowered with WHEN LOWERED "In view"), -1 to
 * leave it out (lowered, "Hidden"). Raised: the back of the wrist turned to
 * the eyes and in view, as one looks at a watch (or always: "Always"). */
enum { XBOX_VR_WRIST_SLOTS = 2 };
void  xbox_vr_wrist_slot(int slot, const char *label, float width_mm);
int   xbox_vr_wrist_hud_wanted(void);
int   xbox_vr_set_wrist_hud(int slot, float x, float y, float width_px);
/* Crouching by crouching (the GENERAL page's CROUCH BY CROUCHING): 1 while the
 * player's head is lower than standing -- its height at the last recentre,
 * raised if the head is seen higher for a second -- by more than the CROUCH
 * DEPTH (on past it for 0.12 s, off 8 cm above it). The title presses its
 * own crouch from it. 0 off or untracked; held while the menu is open.
 * Followed in screen mode too (the title asks only in play), so a pause or a
 * cutscene does not drop a crouch the head is still holding. */
int   xbox_vr_head_crouched(void);
/* The head's drop below standing, metres (the menu's note, logs). */
float xbox_vr_head_drop(void);
/* The title's camera is this far (title units) below where it would be
 * but for a crouch the head made: the head's own position already shows
 * that drop, so the eyes, hands and guns are drawn that much higher, and
 * the view goes down with the head and no further. 0 to stop. */
void  xbox_vr_set_camera_lift(float title_units);
int   xbox_vr_set_gun_hud(int hand, float x, float y, const float at[3]);

/* The depth (title units along the view) of the light whose glow is drawn
 * next (a XBOX_D3D8_2D_GLOW draw): it is put back along its ray there
 * instead of at the VR menu's glow distance. 0: the menu's. */
void  xbox_vr_set_glow_depth(float units);
/* ... and its middle on the title's screen, in its pixels (on 0: measured
 * from the draw's vertices), which the glow is shrunk about by the sprite
 * scale. A draw through a program that maps its own positions cannot be
 * measured, and a glow shrunk about some other draw's middle lands
 * between the two. */
void  xbox_vr_set_glow_mid(int on, float x, float y);
int   xbox_vr_glow_mid(float *x, float *y);
/* The frame's glows as the title queues them (index 0 starts a new frame):
 * each one's middle on its screen (pixels), its depth (units, 0 none) and
 * the sprite scale to shrink it by. The renderer measures each glow draw's
 * own middle and takes the entry there (xbox_vr_glow_find), whatever was
 * set last: a glow drawn after the next one's values were handed over is
 * still placed as itself. */
void  xbox_vr_glow_register(int index, float x, float y, float depth, float shrink);
int   xbox_vr_glow_find(float x, float y, float *depth, float *shrink);
/* The menu pointer, on the virtual screen (the title's own menus): the 2D
 * placement tags (xbox_D3D8SetTwoDPlacement) of the draw that is the
 * title's highlight -- the bar behind the item picked -- and of its items'
 * text (0: not known; it bounds the list). Where the gun hand points at
 * the screen a dot is drawn, the highlight is stepped up or down with the
 * d-pad until it is on the row pointed at, and the trigger is A there.
 * Only while a highlight is on the screen: elsewhere the controls are the
 * pad's as before. Up and down only, since left and right change an
 * option's value. Always on (the VR menu's switch for it went). */
void  xbox_vr_set_menu_tags(uint32_t highlight, uint32_t items);
/* A title's own cursor on the virtual screen (an editor's pointer): where the
 * gun hand points, in the title's pixels (0..width, 0..height). 1 while it
 * points at the screen (the screen shown, the VR menu shut), and then the
 * title moves its cursor there. Asking also says the cursor is the pointer
 * for the next moment: the dot is not drawn (the title's cursor is it) and
 * the gun hand's trigger is the pad's A, held while held. Called from the
 * title's thread, once a frame. */
int   xbox_vr_screen_cursor(float *x, float *y);
/* A view on the virtual screen that the title steers by where the gun hand
 * points (a camera turned towards it): u, v where the hand's aim meets the
 * screen, from its top left (0..1). 1 while it points at the screen (the
 * screen shown, the VR menu shut), and no dot is drawn: the hand is pointed
 * at the picture. Asking also leaves the triggers the pad's triggers for the
 * next moment -- the gun hand's the right one, as in play -- not A. Called
 * from the title's thread, once a frame. */
int   xbox_vr_screen_aim(float *u, float *v);
/* While the title's frames are on the virtual screen: 1 makes the off
 * hand's stick its d-pad (pushed it presses once, held it repeats; the
 * stick itself reads as at rest), for screens that take only the d-pad,
 * which the Touch controllers do not have. Set by the title each frame;
 * also on while a title's cursor is on the hand (xbox_vr_screen_cursor). */
void  xbox_vr_set_screen_dpad(int on);
/* The title's own menu is up over the stereo view, on a frame that keeps
 * running (a menu that does not pause the game: TimeSplitters 2's in a
 * network game). While it is, the controllers are the plain pad, as on the
 * virtual screen but with no pointer: A, B, X and Y the pad's own, the off
 * hand's stick the d-pad, the menu button Start; no weapon wheel, no flick,
 * no triggers, grips or stick clicks, no laser. And each gun is drawn
 * where the title puts it in front of its camera, not on the hand, so the
 * hands move nothing. Fire waits for both triggers to be let go after it,
 * as after the wheel, and the A that closed it changes no weapon. Set by
 * the title each frame. */
void  xbox_vr_set_title_menu(int on);
/* The GUN page's SHOT SPREAD: how much of a weapon's own random spread its
 * shots keep. AUTO: the title decides per weapon (aimed for the precise
 * ones, its own for the rest); AIMED: as the title's own aiming (its aim
 * mode) has them; GAME: as fired from the hip; NONE: none. The title
 * applies it. */
enum { XBOX_VR_SPREAD_AUTO = 0, XBOX_VR_SPREAD_AIMED = 1, XBOX_VR_SPREAD_GAME = 2,
       XBOX_VR_SPREAD_NONE = 3 };
int   xbox_vr_shot_spread(void);
/* The GUN page's PUNCH: MOTION (the default) or NATIVE. In MOTION, while
 * unarmed, the title shows a fist on each hand and punches by them: a hand
 * thrown forward from the head, fast, is a punch with that hand, and its
 * hit goes where the fist goes; NATIVE leaves the title's own punching (a
 * button, its own arm animation). 1 while MOTION applies (in stereo, the
 * VR menu shut). */
int   xbox_vr_punch_motion(void);
/* The GUN page's GUN MELEE (on by default): with MOTION, a hand holding a
 * gun thrown forward as a punch is (xbox_vr_take_punch) hits what the gun
 * meets, the title's own hit. 1 while it applies. */
int   xbox_vr_gun_melee(void);
/* The VR menu's LIGHTS (GRAPHICS page): VR (the default) or GAME. 1 while
 * VR applies (in stereo, LIGHT GLOWS on): the title draws its lights' glows
 * itself as geometry in the world (xbox_D3D8DrawGlows, below) instead of
 * its own flat sprites, which in stereo have to be guessed back into the
 * world and were not. */
int   xbox_vr_own_lights(void);
/* The VR menu's LIGHT POOLS (GRAPHICS page, ON by default): with LIGHTS
 * VR, each light also lights what is around it (d3d8_lights.c), as well as
 * glowing. 1 while that applies. */
int   xbox_vr_light_pools(void);
/* The VR menu's LIGHT SHADOWS (GRAPHICS page, ON by default): with LIGHT
 * POOLS, what stands between a light and a surface it lights keeps it dark
 * (screen-space, d3d8_lights.c). 1 while that applies. */
int   xbox_vr_light_shadows(void);
/* The VR menu's AMBIENT OCCLUSION (GRAPHICS page; OFF, LOW, HIGH): 0, 1 or
 * 2 while in stereo. Drawn by the light pass (d3d8_lights.c), so a title
 * that wants it calls xbox_D3D8DrawGlows every frame, lights or none.
 * RECOMP_VR_AO_TEST=<1|2> (research) gives it without a headset. */
int   xbox_vr_ao(void);
/* The VR menu's HALF-RES LIGHTS (GRAPHICS page, on by default; vr_lights_half,
 * RECOMP_VR_LIGHTS_HALF): the light pools, their shadows and the ambient
 * occlusion worked out at half the scene's width and height (d3d8_lights.c).
 * 1 while asked for, with or without a headset. */
int   xbox_vr_lights_half(void);
/* 1 while the lights' glows are drawn at half the scene's width and height
 * too: the governor's last step (vr_openxr.c governor_frame), after the
 * shadows, the ambient occlusion and the pools have gone. No row of its own. */
int   xbox_vr_glows_half(void);
/* How much of the view the lights' glows cover, in eyes' pictures, followed
 * over the last second or so of light passes (d3d8_lights.c). The governor
 * draws the glows at half the size only where they cover enough for that to
 * pay (vr_core_shed_next). Any thread. */
void  xbox_vr_set_glow_cover(float eyes);
/* A title says another level has been loaded (TimeSplitters 2: when its
 * level number changes, recomp_manual.c). The governor (vr_openxr.c
 * governor_frame) puts back every light it left out and starts over, since
 * what one level needed says nothing of the next. Any thread; nothing
 * without a headset. */
void  xbox_vr_new_level(unsigned level);
/* The same for a level the title knows to be among its heaviest for the GPU
 * (TimeSplitters 2: Siberia outdoors). The governor starts it with every
 * light it could leave out already out, each back after ten seconds with
 * room to spare as usual, instead of all on and taken out one at a time
 * over the level's first seconds, which were the late ones. Called in place
 * of xbox_vr_new_level, not after it. */
void  xbox_vr_heavy_level(unsigned level);
/* The level's name, for the frame-rate summary a level (the [PERF] lines,
 * vr_openxr.c level_stats): called with xbox_vr_new_level, NULL or "" for
 * a level without one (its number alone is written). */
void  xbox_vr_level_name(const char *name);
/* The VR menu's mark, at the top bar's left before the title's name: a
 * square image, size x size RGBA with the colour multiplied by alpha, kept
 * by the caller for the run. Without one, the toolkit's clock is drawn. */
void  xbox_vr_menu_icon(const unsigned char *rgba, int size);
/* A line in the middle of the VR menu's foot, between the controls (where
 * the project lives, say), kept by the caller for the run; drawn only
 * where it fits. NULL or "" for none. */
void  xbox_vr_menu_link(const char *text);
/* Where the player is now (the feet, in the title's units), for the
 * summary's worst moment: called each frame the title knows it. */
void  xbox_vr_note_pos(float x, float y, float z);
/* 1 while the headset's layered passes are foveated (the VR menu's
 * FOVEATION, where the renderer can): the density map is made for a pass's
 * size, so a layered pass of another size has it made again. */
int   xbox_vr_foveated(void);
/* The VR menu's RENDER THREAD (GRAPHICS page, CLOCKS; off by default;
 * render_thread, RECOMP_RHI_THREAD): the renderer's backend on a thread of
 * its own from the next start (src/d3d/rhi_thread.c). 1 while asked for. */
int   xbox_vr_render_thread(void);
/* The VR menu's DEVICE THREAD (GRAPHICS page, CLOCKS; off by default;
 * device_thread, RECOMP_D3D8_DEVICE_THREAD): the device layer -- the
 * title's draws turned into the renderer's -- on a thread of its own from
 * the next start (src/hle/hle_d3d8_record.c). 1 while asked for. */
int   xbox_vr_device_thread(void);
/* The VR menu's HEAT HAZE (GRAPHICS page, PICTURE): 1 VR's own (the title hands each
 * hot spot to xbox_D3D8DrawHaze, below, and leaves its own out), 2 the
 * title's own, 0 none. 2 whenever not in stereo. RECOMP_VR_HAZE_TEST=<n>
 * (research) gives n without a headset. */
int   xbox_vr_haze(void);
/* The VR menu's ANTI-ALIASING (GRAPHICS page; OFF, 2X, 4X, 4X by
 * default): the samples the eyes' scene is drawn with, 1, 2 or 4, read when
 * the device makes it (d3d8_device.c), so a change takes effect at the next
 * start; and what the renderer could give (1 where the GPU cannot), for the
 * menu. */
int   xbox_vr_msaa(void);
void  xbox_vr_msaa_now(int samples);

/* Glows drawn as 3D geometry (src/hle/hle_d3d8_glows.c): a soft round glow
 * for each light, facing the camera, in its colour, through the title's own
 * view x projection (row vectors: clip = (world, 1) view_proj) and its
 * projection alone in the shader's rows, so the renderer puts it into each
 * eye as it does the world, tested against the world's depth. Call at the
 * point in the frame the title would draw its own. Everything it sets on the
 * device is set back. */
typedef struct XboxD3D8Glow {
    float    pos[3];        /* the light, in the world */
    float    radius;        /* the glow's radius, in world units */
    float    rgb[3];        /* its colour at the middle, 0..1 */
    float    glow;          /* how much of its glow is drawn: 1 all, 0 none (a light
                             * that only lights what is round it: a muzzle's flash) */
    float    pool;          /* its pool of light's range, world units; 0 the default
                             * (the glow's radius, capped) */
    float    pool_gain;     /* its pool's strength against the pass's; 0 is 1 */
} XboxD3D8Glow;
void  xbox_D3D8DrawGlows(const float view_proj[16], const float proj[16],
                         const XboxD3D8Glow *glows, int count);
/* The renderer's own light pass (src/d3d/d3d8_lights.c), which
 * xbox_D3D8DrawGlows uses where it can: soft glows that fade into what is
 * near behind them, and pools of light (range: pool_range times a light's
 * radius, at most pool_max world units; pool_strength how much of the light
 * is screened onto the picture at its middle, so bright surfaces do not go
 * past white). The view and projection are row-vector matrices (clip = p
 * view proj). 0 where it cannot draw (no sampleable depth, not drawing to
 * the screen). */
int   d3d8_lights_draw(const float view_rv[16], const float proj_rv[16], const float right[3],
                       const float up[3], const XboxD3D8Glow *lights, int count, int pools,
                       float pool_range, float pool_strength, float pool_max, int shadows,
                       int ao);
/* Heat haze drawn by the renderer (src/d3d/d3d8_haze.c): for each hot spot
 * -- a flame, someone burning, a hot barrel -- the picture behind it bent
 * by a soft, rising shimmer, at its point in the world in each eye, sharp
 * (each eye's own picture, copied whole), hidden by what is in front of it.
 * The matrices as xbox_D3D8DrawGlows takes them. Call at the point in the
 * frame the title would draw its own haze; everything set is set back. */
typedef struct XboxD3D8Haze {
    float    pos[3];        /* the hot spot, in the world */
    float    radius;        /* how far round it the air shimmers, world units; 0: heat at the viewer
                             * (on fire), a shimmer round the edges of the whole view */
    float    strength;      /* 0..1: how much */
    float    pad[3];
} XboxD3D8Haze;
int   xbox_D3D8DrawHaze(const float view_proj[16], const float proj[16],
                        const XboxD3D8Haze *haze, int count);   /* 0: could not draw (draw your own) */
int   d3d8_haze_draw(const float view_rv[16], const float proj_rv[16], const float right[3],
                     const float up[3], const XboxD3D8Haze *haze, int count);
/* Every visibility test answered as all seen (its points' count, or this
 * many when it drew none) instead of counted; 0 counts again. For a title
 * whose glows are drawn by xbox_D3D8DrawGlows, which does its own hiding. */
void  xbox_D3D8SetVisibilityAnswer(uint32_t pixels);
/* The GUN page's GUN SWAY and ARM SWAY (both OFF by default): whether the
 * title's own bob and sway of its first-person gun, and of its fists, are
 * kept. With a gun or a fist on the hand, the title's sway moves it about
 * the hand that holds it. 1 kept, 0 the title takes it out. */
int   xbox_vr_gun_sway(void);
int   xbox_vr_arm_sway(void);
/* In MOTION: the last punch not yet taken, as XBOX_VR_HAND_LEFT + 1 or
 * XBOX_VR_HAND_RIGHT + 1 (0 none, or older than a quarter of a second);
 * taking it clears it. */
int   xbox_vr_take_punch(void);
/* The same for a swing: a hand moving fast any way in front of the head
 * (faster than a punch), for a title's hit with what the hand holds. */
int   xbox_vr_take_swing(void);
/* While the scope is up: the gun hand's stick up (+1) or down (-1), for the
 * title's zoom (that stick only turns, side to side). 0 otherwise. */
float xbox_vr_scope_stick(void);

/* How much smaller a sprite the title sizes in pixels for its own camera
 * comes out through the camera the title builds for VR (a widened one):
 * tan(own fov / 2) / tan(VR fov / 2), 1 when it is not widened. Glows
 * (XBOX_D3D8_2D_GLOW) are drawn at their size for the title's own camera. */
void xbox_vr_set_sprite_scale(float scale);

/* What a pad button does in the game, shown by the VR menu's button test (button: a vr_bind_* value, e.g. "y"; action: up
 * to 15 characters, e.g. "RELOAD"). NULL, NULL forgets them all, for a
 * title whose bindings changed. */
void xbox_vr_title_action(const char *button, const char *action);

/* A row of the title's own in the VR menu (both sticks clicked): a number,
 * changed by `step` within lo..hi with the stick, read by the title from
 * *value whenever it needs it. Label: up to 15 characters. Up to four; one
 * whose range is 0..1 in steps of 1 shows as OFF / ON. On the DEVELOPER page (vr_dev_menu=1). */
void xbox_vr_menu_option(const char *label, float *value, float lo, float hi, float step);
/* The same, as a choice of `count` names (2 to 6, each up to 11 characters,
 * kept by the caller): *value is which, 0 to count - 1. */
void xbox_vr_menu_choice(const char *label, float *value, const char *const *names, int count);
/* The same on the GAMEPLAY page (the title's own rules: speed, damage,
 * ammo, ...), under a heading of the title's (kept by the caller; a
 * heading equal to the row before's is not repeated). Up to 16 rows. */
void xbox_vr_play_choice(const char *heading, const char *label, float *value,
                         const char *const *names, int count);
/* The title's own page of the VR menu, after GAMEPLAY: its name (up to 13
 * characters, e.g. "Randomizer") and a line on what it holds. Until a title
 * names it, the page is EXTRAS with nothing on it. */
void xbox_vr_title_page(const char *name, const char *about);
/* Rows on that page, under headings of the title's (kept by the caller): a
 * choice of `count` names, as xbox_vr_play_choice (up to 20: more than six
 * show as the name between arrows); or a number from lo to
 * hi by `step`, drawn as a slider with its value. Kept between runs as the
 * GAMEPLAY rows are. Up to 16 rows. */
void xbox_vr_page_choice(const char *heading, const char *label, float *value,
                         const char *const *names, int count);
void xbox_vr_page_option(const char *heading, const char *label, float *value,
                         float lo, float hi, float step);
/* More pages of the title's (pages 1 to 3; page 0 is the one above), each
 * with a tab of its own after the first, shown only once it is named here. The
 * _at forms put rows on any page; the plain ones are page 0's. A label
 * is a row's key in vr_menu.conf, so the pages' labels differ.
 * The _at forms also put a title's rows on the toolkit's own pages, with one
 * of these for `page` (not for xbox_vr_title_page_at or a canvas): a
 * title's own settings beside the VR ones they belong with. A heading the
 * page already has puts the row in that section (COMFORT: "CROUCHING";
 * HUD: "AHEAD"; AUDIO: "VOLUME"); any other heading is a section of its own,
 * after the toolkit's. GENERAL is COMFORT (the page it was split from);
 * GAMEPLAY is the RULES page. */
#define XBOX_VR_PAGE_GENERAL  100
#define XBOX_VR_PAGE_HUD      101
#define XBOX_VR_PAGE_GAMEPLAY 102
#define XBOX_VR_PAGE_SAVES    103
#define XBOX_VR_PAGE_COMFORT  XBOX_VR_PAGE_GENERAL
#define XBOX_VR_PAGE_CONTROLS 104
#define XBOX_VR_PAGE_WEAPONS  105
#define XBOX_VR_PAGE_AUDIO    106
#define XBOX_VR_PAGE_SCREEN   107
void xbox_vr_title_page_at(int page, const char *name, const char *about);
/* The name a row is kept under in vr_menu.conf, where its label alone
 * would be another page's row's too: the row with this heading and label,
 * registered after this call, is kept as `key` (up to 47 characters, kept
 * by the caller) and not as title_<label>. Up to 16. Two rows kept under one
 * name read each other's value -- a choice of 2 on one page could be the
 * other's third -- and are said in the log when the second is added. */
void xbox_vr_row_saved_as(const char *heading, const char *label, const char *key);
void xbox_vr_page_choice_at(int page, const char *heading, const char *label, float *value,
                            const char *const *names, int count);
void xbox_vr_page_option_at(int page, const char *heading, const char *label, float *value,
                            float lo, float hi, float step);
/* The same for a setting the title keeps itself (the game's own, saved in
 * its profile): not kept in vr_menu.conf, so *value is only ever what the
 * title or the player puts there. The title reads its setting into *value
 * and applies a change the menu makes to it. */
void xbox_vr_page_choice_live(int page, const char *heading, const char *label, float *value,
                              const char *const *names, int count);
void xbox_vr_page_option_live(int page, const char *heading, const char *label, float *value,
                              float lo, float hi, float step);
/* A number that has to be exact (a part of an address): the slider of
 * xbox_vr_page_option_at with an arrow button at each end of its bar. The
 * bar is a few inches long in the headset and cannot be pointed to one
 * value in 256: it gets the number roughly right, and an arrow then takes
 * one `step` a press, and goes on stepping while a trigger is held on it.
 * Kept between runs as xbox_vr_page_option_at's. */
void xbox_vr_page_number_at(int page, const char *heading, const char *label, float *value,
                            float lo, float hi, float step);
/* A button on a title's page: each press adds one to *presses, for the
 * title to act on in its own time (the menu runs on the headset's thread);
 * `text` (the title's, NUL-terminated, may change) is shown beside it -- what
 * the last press did. And a line of the title's text, not picked. Neither
 * is kept between runs. */
void xbox_vr_page_button(int page, const char *heading, const char *label, int *presses,
                         const char *text);
void xbox_vr_page_text(int page, const char *heading, const char *label, const char *text);
/* A picker on a title's page: the title's `text` between arrows; each
 * step left or right (the stick, or the arrows pointed at) adds -1 or +1
 * to *moves for the title to act on, as a button's presses. Not kept. */
void xbox_vr_page_picker(int page, const char *heading, const char *label, int *moves,
                         const char *text);
/* A progress bar on a title's page: filled to *frac (0..1), the title's
 * `text` beside it (what is being done); not picked. */
void xbox_vr_page_progress(int page, const char *heading, const char *label, const float *frac,
                           const char *text);
/* Whether the VR menu is open now: a title's page can refresh what it
 * shows (a list of files, say) only then. */
int  xbox_vr_menu_is_open(void);
/* Opt into redrawing a frozen level under the panel for this frame.
 * Check redrawing before stepping the next frame. A live network game
 * never requests frozen draws. Withdrawing readiness restores the normal
 * blocking pause until the panel closes. */
void xbox_vr_menu_allow_redraw(int ready);
int  xbox_vr_menu_redrawing(void);
/* Called on the title thread while the menu is open for work requested
 * by its pages, including when the title itself is held. */
void xbox_vr_set_menu_tick(void (*fn)(void));
/* The NETWORK page: System Link set from inside the game -- off, host or
 * join, and the host's address without a keyboard (src/vr/vr_net.c). For a
 * title that has System Link: call it once, where the title's own pages are
 * named. The page is the toolkit's, beside the title's three. */
void xbox_vr_network_page(void);
/* Whether the title is in a network game now (a lobby, a match), said by a
 * title that knows, as often as it likes: the VR menu then does not hold
 * the title while it is open (its panel is drawn over the running game),
 * since a title held stops answering the other consoles. A title that never
 * says is judged by its card's traffic instead. */
void xbox_vr_network_game(int on);
/* What a row of the title's does, in a sentence or three (the caller's,
 * kept), shown beside the rows while it is highlighted. By its label, on
 * whichever page it is. */
void xbox_vr_row_help(const char *label, const char *text);
/* A row of the title's that is out of use while `*locked` is not 0 (read
 * each frame): it shows `text` in place of its value and cannot be changed,
 * and its choice is kept for when it is in use again. By its label, as
 * xbox_vr_row_help; for a value, a choice or a switch (not a button or a
 * line). For rows that would change the rules of a game others are in. */
void xbox_vr_row_lock(const char *label, const int *locked, const char *text);
/* The same for the rows of that label on one page (as for the _at forms;
 * rows already added), not on every page: where two pages each have a row
 * of one label, each with its own text or lock. A row's own text is shown
 * in place of its label's. */
void xbox_vr_row_help_at(int page, const char *label, const char *text);
void xbox_vr_row_lock_at(int page, const char *label, const int *locked, const char *text);
/* What a row of the title's is called in the menu, in place of its label
 * (the caller's, kept; up to 32 characters): the label stays its key in
 * vr_menu.conf, so a row can be renamed without losing what was kept. */
void xbox_vr_row_name(const char *label, const char *name);
/* Rows of the title's already added to `page` (as for the _at forms) that
 * are folded away under their section's "Show N more" button: those under
 * `heading` (NULL: any) called `label` (NULL: all of them). A finer setting
 * most players never need. */
void xbox_vr_page_advanced(int page, const char *heading, const char *label);
/* Rows already added to `page` under `heading` that are shown only while
 * *value is `equals` (the caller's, read as the menu draws): rows that only
 * mean something in one mode of a choice above them. */
void xbox_vr_page_shown_when(int page, const char *heading, const float *value, float equals);
/* A picture on a title's page, beside its rows (a map, say): `*count`
 * shapes of the caller's, each a box in 0..1 of a square canvas (x right,
 * y down) filled in rgb (0xRRGGBB) at alpha, its corners rounded by
 * `round` of the canvas. Read each frame while the page shows, so the
 * caller may change them between frames; *count 0 draws an empty canvas.
 * `heading` and `caption` (the caller's, may change) above and below it. */
typedef struct XboxVrShape {
    float    x0, y0, x1, y1;
    uint32_t rgb;
    float    alpha, round;
} XboxVrShape;
void xbox_vr_page_canvas(int page, const char *heading, const XboxVrShape *shapes,
                         const int *count, const char *caption);

/* Files for a title's pages, by UTF-8 host paths (vr_saves.c). The title's
 * saves folder (E:\UDATA\<title id> on the host); one save folder of it
 * (its name, 12 hex digits) set aside as the SAVES page deletes one, to be
 * restored from there (1 done); a folder the player can reach and keep,
 * <root>/<sub> made if missing, the root the device's shared storage on
 * Android (the app reads its game from there, with all-files access), the
 * user's Documents elsewhere, the per-user folder if neither can be
 * written (1 found). Then a folder's entries, one file opened, one file
 * removed. */
int  xbox_vr_saves_dir(char *out, size_t n);
int  xbox_vr_saves_trash(const char *folder);
int  xbox_vr_player_dir(const char *sub, char *out, size_t n);
typedef void (*xbox_vr_file_fn)(void *ctx, const char *name, int is_dir, long long mtime);
int  xbox_vr_files_list(const char *dir, xbox_vr_file_fn fn, void *ctx);
void *xbox_vr_files_open(const char *path, const char *mode);    /* a FILE * */
int  xbox_vr_files_remove(const char *path);

/* Where the title draws its first-person gun in camera space when it is
 * not in VR, and its size there: the gun is moved from that spot onto the
 * hand. Title units. */
void xbox_vr_set_gun_anchor(int hand, float x, float y, float z);
/* Whether the gun hand's gun rests where the title holds it (not in a
 * reload, a draw, a put-away or a shot's kick), each title frame, and which
 * weapon it is: the laser follows the gun's moves from there. */
void xbox_vr_set_gun_rest(int at_rest, int weapon);
/* The title's own size for the gun in `hand`, times the GUN page's GUN SIZE
 * (a weapon whose model is drawn too large in the hand): 1 as drawn. Its
 * muzzle, shots, laser and ammo counter go with it. */
void xbox_vr_set_gun_scale(int hand, float k);
void xbox_vr_set_draw_tag(int tag);
int  xbox_vr_draw_tag(void);
/* While on, a draw tagged for a hand goes with that hand whatever gun its
 * model sits nearer: the title knows each draw's hand (TimeSplitters 2's
 * fists, each arm drawn under its own tag). Off (the default), with both
 * hands' anchors set a draw goes with the nearer one -- a title that draws
 * a gun's first piece before that gun's model-view. */
void xbox_vr_set_draw_hand_exact(int on);
/* While on, the screen-space sprites drawn under a gun's tag belong at that
 * gun's muzzle (a charge's glow): each goes onto the hand with its middle
 * at the muzzle the title reported (xbox_vr_set_scope_muzzle), whether or
 * not it tests depth and at whatever depth it was drawn. Off (the default),
 * only a sprite depth-tested at the world's depths goes with the gun, from
 * where it is. */
void xbox_vr_set_gun_sprites_at_muzzle(int on);
/* While on, the screen-space sprites the title draws are the world's (its
 * particles, which it has put in the world itself, a gun's own at the gun
 * in the hand): none is taken for a muzzle flash at the title's own gun and
 * moved with the gun, however near that muzzle it is. Off (the default), a
 * batch all near the title's muzzle goes with the gun. */
void xbox_vr_set_world_sprites(int on);
/* Faces a title adds to one of its held guns, where its own camera never
 * looked and the model was left open (TimeSplitters 2: the undersides of
 * nine guns' grips). The key is one of the model's index lists, as its
 * file stores it: `key_count` indices whose first three are head0-head2,
 * and whose bytes, each index taken minus head0 (16 bits, wrapped), hash
 * to `key_fnv` (FNV-1a, 32 bits). Wherever a gun-tagged indexed
 * triangle-list draw holds that list, at any triangle and with any
 * constant added to every index (a title may batch several lists into one
 * draw, each moved to its place in the vertex buffer), a draw of `faces`
 * follows: `count` indices in the file's numbering, moved by the same
 * constant, a triangle list into the same vertex buffer at the same base
 * vertex, in the same state (texture, shader, culling). With
 * XBOX_VR_GUN_FACES_WHOLE_DRAW in `flags` the list must be the whole draw
 * (for a list so plain that it also sits inside other models' longer
 * lists). With XBOX_VR_GUN_FACES_DARK the faces are drawn black, whatever
 * the draw's texture and lighting: the inside of a barrel, which the
 * title's model never had and which must read as a hole, not as more of
 * the gun's metal. `faces` stays the title's and must outlive the run. Up to 128,
 * set before the title draws; nothing else is changed. Each distinct
 * gun-tagged draw is logged once ("[VR] gun draw"), up to 256, unless
 * RECOMP_VR_GUN_DRAW_LOG=0. */
#define XBOX_VR_GUN_FACES_WHOLE_DRAW 1u
#define XBOX_VR_GUN_FACES_DARK       2u
void xbox_vr_add_gun_faces(uint32_t key_fnv, uint32_t key_count, uint16_t head0, uint16_t head1,
                           uint16_t head2, uint32_t flags, const uint16_t *faces, uint32_t count);

/* The same, with vertices of its own: for a piece that cannot be made from
 * the model's vertices where they are (a barrel's inside set a little in
 * from its wall, so it never lies in the wall's own plane; a cover with
 * texture coordinates of its own). A face index with XBOX_VR_GUN_NEW_VERTEX
 * set names verts[index - XBOX_VR_GUN_NEW_VERTEX]; any other is the model's
 * vertex, as in xbox_vr_add_gun_faces. A new vertex is the model's vertex
 * `from` (in the file's numbering) with its position and its first two
 * texture coordinates replaced; everything else the title's program reads
 * stays that vertex's. `pos_reg` and `uv_reg` are the vertex registers the
 * title's program reads the position (three floats) and the texture
 * coordinates (two floats or more) from: the toolkit finds them in the
 * vertex through the draw's own declaration, and draws nothing (and says
 * so once, "[VR] gun mesh: not drawn") where it cannot, or where the draw
 * came from pushed arrays. `verts` and `faces` stay the title's. Entries
 * share xbox_vr_add_gun_faces's table. */
#define XBOX_VR_GUN_NEW_VERTEX 0x8000u
typedef struct {
    uint16_t from;       /* the model's vertex it is copied from */
    float pos[3];
    float uv[2];
} XboxVrGunVertex;
void xbox_vr_add_gun_mesh(uint32_t key_fnv, uint32_t key_count, uint16_t head0, uint16_t head1,
                          uint16_t head2, uint32_t flags, int pos_reg, int uv_reg,
                          const XboxVrGunVertex *verts, uint32_t vert_count,
                          const uint16_t *faces, uint32_t count);

/* The gun in `hand` fired: haptics and recoil. strength 0..1. (Recoil
 * only once the title feels its own hands, xbox_vr_set_title_haptics.) */
void xbox_vr_gun_fired(int hand, float strength);
/* A buzz: mixed with the others playing on that hand (the loudest is
 * felt), not in place of them. Scaled by the GENERAL page's HAPTICS. */
void xbox_vr_haptic(int hand, float amplitude, float seconds, float frequency_hz);
/* A held level on a hand, as a pad's motor is: renewed by the title each
 * frame it lasts (0.1 s unrenewed is 0). One a channel and hand; the
 * loudest of them and of the buzzes is felt. */
enum { XBOX_VR_HAPTIC_GUN, XBOX_VR_HAPTIC_HIT, XBOX_VR_HAPTIC_BODY, XBOX_VR_HAPTIC_LEVELS };
void xbox_vr_haptic_level(int hand, int channel, float level, float frequency_hz);
/* The title says what each hand feels (its shots, its rumble by hand):
 * xbox_vr_gun_fired then makes no buzz and the pad's motors
 * (xbox_vr_rumble) are not spread onto the hands. */
void xbox_vr_set_title_haptics(int on);

/* ── The weapon wheel ───────────────────────────────────────────────────
 *
 * Opened by holding A (the gun hand's lower face button) and steered with
 * the other hand's stick, as GoldenEye VR's: five wedges by kind, the guns
 * of the highlighted kind listed in it, the triggers stepping through them,
 * and the choice taken when A is let go. The title lists what the player
 * holds whenever it changes (cheap to call every frame) and takes the
 * choice when one is made. */
enum {
    XBOX_VR_WHEEL_PISTOLS = 0,
    XBOX_VR_WHEEL_RIFLES,
    XBOX_VR_WHEEL_HEAVY,
    XBOX_VR_WHEEL_GADGETS,
    XBOX_VR_WHEEL_THROWN,
    XBOX_VR_WHEEL_KINDS
};
#define XBOX_VR_WHEEL_MAX 48
typedef struct XboxVrWheelItem {
    int  id;            /* the title's own weapon number */
    int  kind;          /* XBOX_VR_WHEEL_* */
    int  ammo;          /* -1 when it has none to show */
    char name[24];
} XboxVrWheelItem;
void xbox_vr_wheel_set_items(const XboxVrWheelItem *items, int count, int current_id);
/* The id chosen since the last call, or -1. */
int  xbox_vr_wheel_take_choice(void);
/* An item the hand wheel always puts at its bottom: TimeSplitters 2's
 * Unarmed. -1 none. */
void xbox_vr_wheel_set_pinned(int id);
int  xbox_vr_wheel_open(void);

/* For a title that turns its own camera (it knows its view angles): the
 * turn the player asked for since the last call, radians, positive to the
 * left (snap or smooth, as set). Once a title calls this, the turning
 * stick is no longer handed to it as its own right stick. */
float xbox_vr_take_turn(void);
/* A fixed gun uses the unsnapped turning stick. Sight angles in radians
 * relative to the body's forward, positive left and up. */
void xbox_vr_turn_stick(float *x, float *y);
void xbox_vr_set_mounted_sight(int on, float yaw, float pitch);

/* For a title that keeps its world at the console's pace itself while it
 * is drawn faster (an Xbox title steps its world at least once a frame it
 * draws, so drawn at the headset's rate it runs fast): it draws a frame
 * between steps with the world as it was, the camera from the head as it
 * is now. Said once it does so: the runtime then shows each frame as soon
 * as it is ready, not held to vr_title_rate (vr_openxr.c). */
void  xbox_vr_set_world_paced(int on);
int   xbox_vr_world_paced(void);
/* For such a title, asked once a frame while it could draw at the
 * headset's rate (in a level, playing): whether that rate is holding. 1:
 * draw at it. 0: frames have been coming unevenly -- some a headset frame
 * apart, some two -- and the title does better stepping its world every
 * frame, held to an even 60 (xbox_vr_set_world_paced(0)); the runtime says
 * 1 again once a frame's work fits the headset's rate with room to spare.
 * Always 1 off the headset, and where the held rate is not a whole
 * division of the display's (60 in 90 Hz: nothing even to fall back to). */
int   xbox_vr_full_rate_holds(void);
/* For such a title that leaves the choice to the player (a row of its own,
 * given to xbox_vr_menu_choice): which row it is -- `value`, the row's own --
 * and the values that mean an even held rate, the headset's full rate, and
 * automatic. The GRAPHICS page's presets for a headset then set it with
 * the rest (a preset is how the frames are paced as well as the picture),
 * a slot of the player's keeps it, and the log's settings line names it. */
void  xbox_vr_menu_rate_choice(float *value, float steady, float full, float automatic);
/* While on, the pad the title reads (controller 1) is the one it read last:
 * a frame that does not step its world reads no new press, and the press
 * is not lost either -- the next step sees it. */
void  xbox_vr_hold_pad(int on);

#ifdef __cplusplus
}
#endif

#endif
